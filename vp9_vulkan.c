/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Copyright (C) 2026 theofficialgman
 */
/*
 * VK_KHR_video_decode_vp9 for the Tegra X1. The chip decodes VP9 (profile 0), but the driver only
 * offers H.264 and HEVC. VP9 sessions, images and pictures are passed to the driver as HEVC Main
 * ones, so that it does everything but the codec: memory, layouts, queries, synchronisation. The
 * driver's function that writes the commands for a picture (it runs in vkQueueSubmit) is hooked to
 * write VP9 commands.
 *
 * VP9 also needs work per frame that the application leaves to the driver: reading the compressed
 * header, and adapting the probabilities to what the chip counted in the previous frame (vp9.c).
 * That happens in vkQueueSubmit, which waits for the previous frame if it has to.
 *
 * Limits: at most one frame per VkSubmitInfo if frames adapt probabilities (FFmpeg does that);
 * no output separate from the reference pictures (the driver has none either).
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "vkvideofix.h"
#pragma GCC visibility push(hidden)
#include "vp9.h"
#pragma GCC visibility pop

#define OFF_WRITER 0x17fe940 /* writes the commands of one picture */
#define OFF_SLICE  0x17fdee0 /* reads the header of an HEVC slice */

#define N(a) ((int)(sizeof(a) / sizeof(*(a))))
#define ALIGN(x, a) (((x) + (a) - 1) & ~((uint64_t)(a) - 1))
#define SLOTS 3 /* frames that can be queued */
#define DPB   16

/* Where things are in a slot */
#define AT_SETUP  0
#define AT_PROBS  0x1000
#define AT_TILES  0x2000
#define AT_COUNTS 0x3000
#define AT_STREAM 0x8000
_Static_assert(sizeof(nvdec_vp9_pic_s) <= AT_PROBS - AT_SETUP, "setup");
_Static_assert(sizeof(nvdec_vp9EntropyProbs_t) <= AT_TILES - AT_PROBS, "probabilities");
_Static_assert(sizeof(nvdec_vp9EntropyCounts_t) <= AT_STREAM - AT_COUNTS, "counts");

struct picture { void *mem[2]; uint64_t offset[2]; uint16_t width, height, stride[2]; };

/* A recorded frame */
struct frame {
    struct session *s;
    VkExtent2D size;
    int reset;           /* doesn't depend on earlier frames */
    uint32_t uncompressed, compressed, tile_data, end; /* offsets in the bitstream */
    int refs[3], target; /* DPB slots, or -1 */
    int slot;            /* where it was written, or -1 */
};

struct session {
    struct session *next;
    VkVideoSessionKHR handle;
    VkVideoSessionParametersKHR params;
    struct vp9_device *d;
    pthread_mutex_t lock;
    /* layout of our part of the session memory */
    uint32_t base, slot_size, stream_max, maps, map_size, motion, motion_size, filter, filter_ctrl, size;
    uint8_t *cpu;
    /* state, in order of submission */
    struct picture dpb[DPB];
    uint32_t count;
    int map, last_key, last_show, last_width, last_height;
    struct vp9_state state;
    VkFence fence[SLOTS];
    int busy[SLOTS], pending; /* pending: slot whose counts are still to be used, or -1 */
    struct vp9_frame last;
};

struct commands { struct commands *next; VkCommandBuffer handle; struct session *s; struct frame *frames; int n, capacity; };

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct session *sessions;
static struct commands *commands[256];

/* the frames of the batch that this thread is submitting */
#define MAX_BATCH 16
static __thread struct { struct frame *f[MAX_BATCH]; int n, next; } batch;

/* ---- the driver's side ---- */

#define VCALL(o, off, T) ((T)(*(void ***)(o))[(off) / 8])
struct emitter { uint32_t count, pad; void *obj; };

static void data(struct emitter *e, uint32_t method, uint32_t value)
{
    e->count += VCALL(e->obj, 80, uint32_t (*)(void *, uint32_t, uint32_t))(e->obj, method, value);
}

static void address(struct emitter *e, uint32_t method, void *mem, uint64_t offset)
{
    e->count += VCALL(e->obj, 64, uint32_t (*)(void *, uint32_t, void *, uint64_t))(e->obj, method, mem, offset);
}

static uint8_t *map(void *mem)
{
    return VCALL(mem, 32, void *(*)(void *, uint64_t, uint64_t))(mem, 0, ~0ull);
}

static void unmap(void *mem)
{
    VCALL(mem, 40, void (*)(void *))(mem);
}

/* The memory is cached, and the chip doesn't see the cache: write back and invalidate */
static void flush(const void *p, size_t n)
{
    for (uintptr_t a = (uintptr_t)p & ~63ul; a < (uintptr_t)p + n; a += 64)
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

__attribute__((visibility("hidden"))) uintptr_t vp9_writer_resume;
int vp9_original_writer(void *dec, void *desc, void *surf, struct emitter *e) __attribute__((visibility("hidden")));
__asm__(
"   .text\n   .p2align 4\n   .hidden vp9_original_writer\n"
"   .globl vp9_original_writer\nvp9_original_writer:\n"
"   stp x19, x20, [sp, #-160]!\n  mov x20, x1\n"
"   stp x27, x28, [sp, #64]\n     add x27, x0, #0xf8\n"
"   adrp x16, vp9_writer_resume\n  ldr x16, [x16, :lo12:vp9_writer_resume]\n"
"   br  x16\n");

__attribute__((visibility("hidden"))) uintptr_t vp9_slice_resume;
int vp9_original_slice(void *reader, void *slice) __attribute__((visibility("hidden")));
__asm__(
"   .text\n   .p2align 4\n   .hidden vp9_original_slice\n"
"   .globl vp9_original_slice\nvp9_original_slice:\n"
"   stp x19, x20, [sp, #-32]!\n  add x2, x0, #0x4c\n"
"   mov w20, #1\n                stp x21, x30, [sp, #16]\n"
"   adrp x16, vp9_slice_resume\n  ldr x16, [x16, :lo12:vp9_slice_resume]\n"
"   br  x16\n");

/* vkCmdDecodeVideoKHR reads the bitstream as HEVC. "Not a slice" does no harm. */
static __thread int recording; /* a VP9 frame */
static int slice(void *reader, void *slice)
{
    return recording ? 0 : vp9_original_slice(reader, slice);
}

static int fail(const char *why)
{
    fprintf(stderr, "vkvideofix: VP9: %s\n", why);
    return -3;
}

static uint8_t *slot_memory(struct session *s, int slot)
{
    return s->cpu + s->base + slot * s->slot_size;
}

static void wait_slot(struct session *s, int slot)
{
    VkResult r;

    if (!s->busy[slot])
        return;
    if ((r = s->d->WaitForFences(s->d->device, 1, &s->fence[slot], VK_TRUE, 2000000000ull)) != VK_SUCCESS)
        fprintf(stderr, "vkvideofix: VP9: waiting for a frame failed: %d\n", r);
    s->busy[slot] = 0;
}

/* What the chip needs to know about a frame, apart from the commands. setup and tiles are from its header. */
static int prepare(struct frame *f, struct vp9_frame *h, nvdec_vp9_pic_s *setup, const uint16_t *tile_sizes,
                   const uint8_t *in, int new_size)
{
    struct session *s = f->s;
    uint8_t *m = slot_memory(s, f->slot);
    uint32_t tiles = f->end - f->tile_data;

    if (tiles > s->stream_max)
        return fail("frame too big");
    memcpy(m + AT_STREAM, in + f->tile_data, tiles);
    flush(m + AT_STREAM, tiles);

    if (s->pending >= 0) {
        const uint8_t *counts = slot_memory(s, s->pending) + AT_COUNTS;
        flush(counts, sizeof(nvdec_vp9EntropyCounts_t));
        vp9_end(&s->state, &s->last, (const void *)counts);
        s->pending = -1;
    }
    if (h->key || h->intra_only || h->error_res || new_size) {
        memset(s->cpu + s->maps, 0, 2 * s->map_size);
        flush(s->cpu + s->maps, 2 * s->map_size);
    }

    s->last = *h;
    if (vp9_begin(&s->state, &s->last, in + f->compressed, f->tile_data - f->compressed))
        LOG("VP9: broken compressed header\n");
    setup->transform_mode = s->last.tx_mode;
    setup->comp_pred_mode = s->last.ref_mode;
    setup->stream_len     = tiles;
    memcpy(m + AT_SETUP, setup, sizeof(*setup));
    vp9_fill_table(&s->last, (void *)(m + AT_PROBS));
    memcpy(m + AT_TILES, tile_sizes, VP9_TILES * sizeof(*tile_sizes));
    memset(m + AT_COUNTS, 0, sizeof(nvdec_vp9EntropyCounts_t));
    flush(m, AT_STREAM);
    if (vp9_adapts(&s->last))
        s->pending = f->slot;
    else
        vp9_end(&s->state, &s->last, NULL);
    return 0;
}

static int writer(char *dec, char *desc, char *surf, struct emitter *e)
{
    struct frame *f;
    struct session *s;
    struct picture p = { 0 }, pics[4];
    void *mem = PTR(dec, 528), *out = surf + 680, *status = PTR(surf, 672), *pool = PTR(dec, 232);
    uint8_t *in;
    uint32_t slot, parity;
    nvdec_vp9_pic_s setup, *t = &setup;
    uint16_t tiles[VP9_TILES];
    struct vp9_frame h;
    int new_size, index;

    if (batch.next >= batch.n)
        return vp9_original_writer(dec, desc, surf, e);
    f = batch.f[batch.next++];
    s = f->s;

    if (!s->cpu) {
        if ((uint32_t)I32(dec, 368) > s->base)
            return fail("unexpected session layout");
        if (!(s->cpu = map(mem)))
            return fail("cannot map the session memory");
        memset(s->cpu + s->base, 0, s->size - s->base);
        flush(s->cpu + s->base, s->size - s->base);
    }
    if (!PTR(surf, 352) || !(in = map(PTR(surf, 352))))
        return fail("cannot map the bitstream");
    in += (uint32_t)I32(desc, 24);
    /* The application passes the header's contents too, but FFmpeg 8.0 gets some of them wrong */
    if (vp9_read_header(&s->state, &h, in + f->uncompressed, f->compressed - f->uncompressed, f->size.width,
                        f->size.height, t, tiles) < 0)
        return fail("bad frame header");

    /* what the driver prepared for HEVC has the picture's layout */
    const nvdec_hevc_pic_s *hevc = (void *)(map(surf + 0x30) + (uint32_t)I32(desc, 44));
    p.width       = t->width;
    p.height      = t->height;
    p.stride[0]   = hevc->framestride[0];
    p.stride[1]   = hevc->framestride[1];
    t->tileformat = hevc->tileformat;
    t->gob_height = hevc->gob_height;
    unmap(surf + 0x30);
    for (int i = 0; i < 2; i++) {
        p.mem[i]    = VCALL(out, 112, void *(*)(void *, uint32_t))(out, i);
        p.offset[i] = VCALL(out, 144, uint64_t (*)(void *, uint32_t))(out, i);
    }
    for (int i = 0; i < 3; i++) {
        int k = f->refs[i];
        pics[i] = !h.key && !h.intra_only && k >= 0 && k < DPB && s->dpb[k].mem[0] ? s->dpb[k] : p;
    }
    pics[3] = p;
#define SIZE(field, q) (t->field##_width = (q).width, t->field##_height = (q).height, \
                        t->field##_stride[0] = (q).stride[0], t->field##_stride[1] = (q).stride[1])
    SIZE(ref0, pics[0]);
    SIZE(ref1, pics[1]);
    SIZE(ref2, pics[2]);
    new_size            = s->last_width != p.width || s->last_height != p.height;
    t->framestride[0]   = p.stride[0];
    t->framestride[1]   = p.stride[1];
    t->Vp9BsdCtrlOffset = s->filter_ctrl >> 8;
    t->prevIsKeyFrame   = s->last_key;
    t->prevShowFrame    = s->last_show;
    t->resolutionChange = new_size;

    index = s->count % SLOTS;
    f->slot = index;
    if (prepare(f, &h, t, tiles, in, new_size)) {
        f->slot = -1;
        return -3;
    }

    if (status) {
        uint8_t *q = map(status);
        if (q)
            memset(q + (uint32_t)I32(desc, 48), 0, 56);
        unmap(status);
    }

    parity = s->count & 1;
    slot   = s->base + index * s->slot_size;
    data(e, 0x200, 9); /* VP9 */
    data(e, 0x400, 9 | 0x50);
    address(e, 0x404, mem, slot + AT_SETUP);
    address(e, 0x408, mem, slot + AT_STREAM);
    for (int i = 0; i < 4; i++) {
        address(e, 0x430 + 4 * i, pics[i].mem[0], pics[i].offset[0]);
        address(e, 0x474 + 4 * i, pics[i].mem[1], pics[i].offset[1]);
    }
    if (status)
        address(e, 0x424, status, (uint32_t)I32(desc, 48));
    data(e, 0x40c, *(volatile uint32_t *)(dec + 0x200));
    address(e, 0x5c0, mem, slot + AT_PROBS);
    address(e, 0x5c4, mem, slot + AT_COUNTS);
    address(e, 0x5c8, mem, s->maps + s->map * s->map_size);
    address(e, 0x5cc, mem, s->maps + !s->map * s->map_size);
    address(e, 0x5d0, mem, slot + AT_TILES);
    address(e, 0x5d4, mem, s->motion + parity * s->motion_size);
    address(e, 0x5d8, mem, s->motion + !parity * s->motion_size);
    address(e, 0x5dc, mem, s->filter);
    data(e, 0x300, VCALL(pool, 152, int (*)(void *))(pool) & 0xff ? 0x100 : 0);
    __sync_fetch_and_add((int *)(dec + 0x200), 1);

    s->count++;
    if (t->segmentEnabled && t->segmentMapUpdate)
        s->map ^= 1;
    if (f->target >= 0 && f->target < DPB)
        s->dpb[f->target] = p;
    s->last_key    = h.key;
    s->last_show   = h.show;
    s->last_width  = p.width;
    s->last_height = p.height;
    return 0;
}

int vp9_patch(uintptr_t base)
{
    static const uint32_t writer_old[] = { 0xa9b653f3, 0xaa0103f4, 0xa90473fb, 0x9103e01b };
    static const uint32_t slice_old[]  = { 0xa9be53f3, 0x91013002, 0x52800034, 0xa9017bf5 };
    uint32_t code[4];

    if (memcmp((void *)(base + OFF_WRITER), writer_old, 16) || memcmp((void *)(base + OFF_SLICE), slice_old, 16))
        return -1;
    vp9_writer_resume = base + OFF_WRITER + 16;
    vp9_slice_resume  = base + OFF_SLICE + 16;
    jump(code, slice);
    if (patch(base + OFF_SLICE, slice_old, code, 4))
        return -1;
    jump(code, writer);
    return patch(base + OFF_WRITER, writer_old, code, 4);
}

/* ---- VP9 profiles as HEVC profiles ---- */

struct hevc_profile { VkVideoDecodeH265ProfileInfoKHR h265; VkVideoDecodeUsageInfoKHR usage; };

static const void *find(const void *chain, VkStructureType type)
{
    const VkBaseInStructure *p = chain;
    while (p && p->sType != type)
        p = p->pNext;
    return p;
}

static int is_vp9(const VkVideoProfileInfoKHR *p)
{
    return p && p->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
}

static VkResult to_hevc(const VkVideoProfileInfoKHR *in, VkVideoProfileInfoKHR *out, struct hevc_profile *h)
{
    const VkVideoDecodeVP9ProfileInfoKHR *p = find(in->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PROFILE_INFO_KHR);
    const VkVideoDecodeUsageInfoKHR *u = find(in->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_USAGE_INFO_KHR);

    if (!p || p->stdProfile != STD_VIDEO_VP9_PROFILE_0)
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    if (in->chromaSubsampling != VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR ||
        in->lumaBitDepth != VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR ||
        in->chromaBitDepth != VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR)
        return VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
    h->h265 = (VkVideoDecodeH265ProfileInfoKHR){ VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PROFILE_INFO_KHR, NULL,
                                                 STD_VIDEO_H265_PROFILE_IDC_MAIN };
    if (u) {
        h->usage       = *u;
        h->usage.pNext = NULL;
        h->h265.pNext  = &h->usage;
    }
    *out       = *in;
    out->pNext = &h->h265;
    out->videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
    return VK_SUCCESS;
}

/* A copy of a pNext chain with HEVC in place of VP9 */
#define MAX_PROFILES 8
struct chain {
    uint64_t copies[8][16];
    VkVideoProfileInfoKHR profiles[MAX_PROFILES];
    struct hevc_profile h[MAX_PROFILES];
    VkVideoProfileListInfoKHR list;
};

static size_t struct_size(VkStructureType t)
{
    switch (t) {
#define S(name, type) case VK_STRUCTURE_TYPE_##name: return sizeof(type)
    S(EXTERNAL_MEMORY_IMAGE_CREATE_INFO, VkExternalMemoryImageCreateInfo);
    S(EXTERNAL_MEMORY_BUFFER_CREATE_INFO, VkExternalMemoryBufferCreateInfo);
    S(IMAGE_FORMAT_LIST_CREATE_INFO, VkImageFormatListCreateInfo);
    S(IMAGE_STENCIL_USAGE_CREATE_INFO, VkImageStencilUsageCreateInfo);
    S(IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT, VkImageDrmFormatModifierListCreateInfoEXT);
    S(IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT, VkImageDrmFormatModifierExplicitCreateInfoEXT);
    S(IMAGE_COMPRESSION_CONTROL_EXT, VkImageCompressionControlEXT);
    S(BUFFER_USAGE_FLAGS_2_CREATE_INFO, VkBufferUsageFlags2CreateInfo);
    S(BUFFER_OPAQUE_CAPTURE_ADDRESS_CREATE_INFO, VkBufferOpaqueCaptureAddressCreateInfo);
    S(PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO, VkPhysicalDeviceExternalImageFormatInfo);
    S(PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT, VkPhysicalDeviceImageDrmFormatModifierInfoEXT);
    S(PHYSICAL_DEVICE_IMAGE_VIEW_IMAGE_FORMAT_INFO_EXT, VkPhysicalDeviceImageViewImageFormatInfoEXT);
#undef S
    default: return 0;
    }
}

static VkResult hevc_chain(const void **head, struct chain *c)
{
    const VkBaseInStructure *p = *head;
    const VkVideoProfileListInfoKHR *l = find(p, VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR);
    const void **link = head;
    uint32_t i;
    int n = 0;

    for (i = 0; l && i < l->profileCount && !is_vp9(&l->pProfiles[i]); i++)
        ;
    if (!l || i == l->profileCount)
        return VK_SUCCESS;
    if (l->profileCount > MAX_PROFILES)
        return VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    for (; (const void *)p != l; p = p->pNext) {
        size_t size = struct_size(p->sType);
        if (!size || size > sizeof(c->copies[0]) || n == N(c->copies)) {
            LOG("VP9: unknown structure %d before the video profiles\n", p->sType);
            return VK_ERROR_UNKNOWN;
        }
        memcpy(c->copies[n], p, size);
        *link = c->copies[n];
        link  = (const void **)&((VkBaseOutStructure *)c->copies[n++])->pNext;
    }
    c->list = *l;
    c->list.pProfiles = c->profiles;
    *link = &c->list;
    for (i = 0; i < l->profileCount; i++) {
        c->profiles[i] = l->pProfiles[i];
        if (is_vp9(&l->pProfiles[i])) {
            VkResult r = to_hevc(&l->pProfiles[i], &c->profiles[i], &c->h[i]);
            if (r != VK_SUCCESS)
                return r;
        }
    }
    return VK_SUCCESS;
}

/* ---- physical device ---- */

#define NEXT(handle, name) ((PFN_vk##name)next_instance(handle, "vk" #name))

static VKAPI_ATTR VkResult VKAPI_CALL
GetPhysicalDeviceVideoCapabilitiesKHR(VkPhysicalDevice dev, const VkVideoProfileInfoKHR *profile,
                                      VkVideoCapabilitiesKHR *caps)
{
    static const VkExtensionProperties std = { VK_STD_VULKAN_VIDEO_CODEC_VP9_DECODE_EXTENSION_NAME,
                                               VK_STD_VULKAN_VIDEO_CODEC_VP9_DECODE_SPEC_VERSION };
    VkVideoDecodeH265CapabilitiesKHR h265 = { VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR };
    VkVideoDecodeCapabilitiesKHR decode = { VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR, &h265 };
    VkVideoCapabilitiesKHR c = { VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR, &decode };
    VkVideoProfileInfoKHR p;
    struct hevc_profile h;
    void *next = caps->pNext;
    VkResult r;

    if ((r = to_hevc(profile, &p, &h)) != VK_SUCCESS ||
        (r = NEXT(dev, GetPhysicalDeviceVideoCapabilitiesKHR)(dev, &p, &c)) != VK_SUCCESS)
        return r;
    c.pNext = next;
    c.stdHeaderVersion = std;
    c.maxActiveReferencePictures = 3;
    if (c.maxCodedExtent.height > 2304) /* what an HEVC session can have (fix 6) */
        c.maxCodedExtent.height = 2304;
    if (c.maxDpbSlots > DPB)
        c.maxDpbSlots = DPB;
    *caps = c;
    for (VkBaseOutStructure *o = next; o; o = o->pNext)
        if (o->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR)
            ((VkVideoDecodeCapabilitiesKHR *)o)->flags = decode.flags;
        else if (o->sType == VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_CAPABILITIES_KHR)
            ((VkVideoDecodeVP9CapabilitiesKHR *)o)->maxLevel = STD_VIDEO_VP9_LEVEL_5_2;
    LOG("VP9: up to %ux%u, from %ux%u, granularity %ux%u, %u slots, offset %u, flags %#x\n", c.maxCodedExtent.width,
        c.maxCodedExtent.height, c.minCodedExtent.width, c.minCodedExtent.height, c.pictureAccessGranularity.width,
        c.pictureAccessGranularity.height, c.maxDpbSlots, (unsigned)c.minBitstreamBufferOffsetAlignment, decode.flags);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL
GetPhysicalDeviceVideoFormatPropertiesKHR(VkPhysicalDevice dev, const VkPhysicalDeviceVideoFormatInfoKHR *info,
                                          uint32_t *n, VkVideoFormatPropertiesKHR *out)
{
    VkPhysicalDeviceVideoFormatInfoKHR i = *info;
    struct chain c;
    VkResult r = affected(dev) ? hevc_chain(&i.pNext, &c) : VK_SUCCESS;
    return r == VK_SUCCESS ? NEXT(dev, GetPhysicalDeviceVideoFormatPropertiesKHR)(dev, &i, n, out) : r;
}

static VkResult image_format(PFN_vkGetPhysicalDeviceImageFormatProperties2 f, VkPhysicalDevice dev,
                             const VkPhysicalDeviceImageFormatInfo2 *info, VkImageFormatProperties2 *out)
{
    VkPhysicalDeviceImageFormatInfo2 i = *info;
    struct chain c;
    VkResult r = affected(dev) ? hevc_chain(&i.pNext, &c) : VK_SUCCESS;
    return r == VK_SUCCESS ? f(dev, &i, out) : r;
}

static VKAPI_ATTR VkResult VKAPI_CALL
GetPhysicalDeviceImageFormatProperties2(VkPhysicalDevice dev, const VkPhysicalDeviceImageFormatInfo2 *info,
                                        VkImageFormatProperties2 *out)
{
    return image_format(NEXT(dev, GetPhysicalDeviceImageFormatProperties2), dev, info, out);
}

static VKAPI_ATTR VkResult VKAPI_CALL
GetPhysicalDeviceImageFormatProperties2KHR(VkPhysicalDevice dev, const VkPhysicalDeviceImageFormatInfo2 *info,
                                           VkImageFormatProperties2 *out)
{
    return image_format(NEXT(dev, GetPhysicalDeviceImageFormatProperties2KHR), dev, info, out);
}

static void add_family(VkPhysicalDevice dev, uint32_t n, VkQueueFamilyProperties2 *out)
{
    for (uint32_t i = 0; out && i < n; i++) {
        VkQueueFamilyVideoPropertiesKHR *v = (void *)find(out[i].pNext, VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR);
        if (v && v->videoCodecOperations & VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR && affected(dev))
            v->videoCodecOperations |= VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
    }
}

static VKAPI_ATTR void VKAPI_CALL
GetPhysicalDeviceQueueFamilyProperties2(VkPhysicalDevice dev, uint32_t *n, VkQueueFamilyProperties2 *out)
{
    NEXT(dev, GetPhysicalDeviceQueueFamilyProperties2)(dev, n, out);
    add_family(dev, *n, out);
}

static VKAPI_ATTR void VKAPI_CALL
GetPhysicalDeviceQueueFamilyProperties2KHR(VkPhysicalDevice dev, uint32_t *n, VkQueueFamilyProperties2 *out)
{
    NEXT(dev, GetPhysicalDeviceQueueFamilyProperties2KHR)(dev, n, out);
    add_family(dev, *n, out);
}

static void add_feature(VkPhysicalDevice dev, VkPhysicalDeviceFeatures2 *out)
{
    VkPhysicalDeviceVideoDecodeVP9FeaturesKHR *v =
        (void *)find(out->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_DECODE_VP9_FEATURES_KHR);
    if (v && affected(dev))
        v->videoDecodeVP9 = VK_TRUE;
}

static VKAPI_ATTR void VKAPI_CALL
GetPhysicalDeviceFeatures2(VkPhysicalDevice dev, VkPhysicalDeviceFeatures2 *out)
{
    NEXT(dev, GetPhysicalDeviceFeatures2)(dev, out);
    add_feature(dev, out);
}

static VKAPI_ATTR void VKAPI_CALL
GetPhysicalDeviceFeatures2KHR(VkPhysicalDevice dev, VkPhysicalDeviceFeatures2 *out)
{
    NEXT(dev, GetPhysicalDeviceFeatures2KHR)(dev, out);
    add_feature(dev, out);
}

/* ---- objects with a profile ---- */

static VKAPI_ATTR VkResult VKAPI_CALL
CreateImage(VkDevice dev, const VkImageCreateInfo *info, const VkAllocationCallbacks *alloc, VkImage *out)
{
    VkImageCreateInfo i = *info;
    struct chain c;
    VkResult r = hevc_chain(&i.pNext, &c);
    return r == VK_SUCCESS ? device_vp9(dev)->CreateImage(dev, &i, alloc, out) : r;
}

static VKAPI_ATTR VkResult VKAPI_CALL
CreateBuffer(VkDevice dev, const VkBufferCreateInfo *info, const VkAllocationCallbacks *alloc, VkBuffer *out)
{
    VkBufferCreateInfo i = *info;
    struct chain c;
    VkResult r = hevc_chain(&i.pNext, &c);
    return r == VK_SUCCESS ? device_vp9(dev)->CreateBuffer(dev, &i, alloc, out) : r;
}

#define REQUIREMENTS(name, What) \
static VKAPI_ATTR void VKAPI_CALL \
name(VkDevice dev, const VkDevice##What##MemoryRequirements *info, VkMemoryRequirements2 *out) \
{ \
    VkDevice##What##MemoryRequirements i = *info; \
    Vk##What##CreateInfo ci = *info->pCreateInfo; \
    struct chain c; \
    hevc_chain(&ci.pNext, &c); \
    i.pCreateInfo = &ci; \
    device_vp9(dev)->name(dev, &i, out); \
}
REQUIREMENTS(GetDeviceImageMemoryRequirements, Image)
REQUIREMENTS(GetDeviceImageMemoryRequirementsKHR, Image)
REQUIREMENTS(GetDeviceBufferMemoryRequirements, Buffer)
REQUIREMENTS(GetDeviceBufferMemoryRequirementsKHR, Buffer)

static VKAPI_ATTR VkResult VKAPI_CALL
CreateQueryPool(VkDevice dev, const VkQueryPoolCreateInfo *info, const VkAllocationCallbacks *alloc, VkQueryPool *out)
{
    const VkVideoProfileInfoKHR *p = find(info->pNext, VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR);
    VkQueryPoolCreateInfo i = *info;
    VkVideoProfileInfoKHR hevc;
    struct hevc_profile h;
    VkResult r;

    if (is_vp9(p)) {
        if ((r = to_hevc(p, &hevc, &h)) != VK_SUCCESS)
            return r;
        i.pNext = &hevc;
    }
    return device_vp9(dev)->CreateQueryPool(dev, &i, alloc, out);
}

/* ---- sessions ---- */

static struct session *session(VkVideoSessionKHR handle)
{
    struct session *s;

    pthread_mutex_lock(&lock);
    for (s = sessions; s && s->handle != handle; s = s->next)
        ;
    pthread_mutex_unlock(&lock);
    return s;
}

static void destroy(struct session *s)
{
    for (int i = 0; i < SLOTS; i++)
        if (s->fence[i])
            s->d->DestroyFence(s->d->device, s->fence[i], NULL);
    if (s->params)
        s->d->DestroyVideoSessionParametersKHR(s->d->device, s->params, NULL);
    pthread_mutex_destroy(&s->lock);
    free(s);
}

/* Parameter sets that no picture needs, but the driver wants some */
static VkResult create_params(struct session *s, uint32_t width, uint32_t height)
{
    static const StdVideoH265DecPicBufMgr dpb = { .max_dec_pic_buffering_minus1 = { 1 } };
    static const StdVideoH265ProfileTierLevel level = { .flags.general_progressive_source_flag = 1,
        .general_profile_idc = STD_VIDEO_H265_PROFILE_IDC_MAIN, .general_level_idc = STD_VIDEO_H265_LEVEL_IDC_5_1 };
    const StdVideoH265VideoParameterSet vps = { .pDecPicBufMgr = &dpb, .pProfileTierLevel = &level };
    const StdVideoH265SequenceParameterSet sps = { .chroma_format_idc = STD_VIDEO_H265_CHROMA_FORMAT_IDC_420,
        .pic_width_in_luma_samples = width, .pic_height_in_luma_samples = height,
        .log2_max_pic_order_cnt_lsb_minus4 = 4, .log2_diff_max_min_luma_coding_block_size = 3,
        .log2_diff_max_min_luma_transform_block_size = 3, .pProfileTierLevel = &level, .pDecPicBufMgr = &dpb };
    const StdVideoH265PictureParameterSet pps = { 0 };
    const VkVideoDecodeH265SessionParametersAddInfoKHR add = {
        VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_SESSION_PARAMETERS_ADD_INFO_KHR, NULL, 1, &vps, 1, &sps, 1, &pps };
    const VkVideoDecodeH265SessionParametersCreateInfoKHR h265 = {
        VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_SESSION_PARAMETERS_CREATE_INFO_KHR, NULL, 1, 1, 1, &add };
    const VkVideoSessionParametersCreateInfoKHR info = {
        VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR, &h265, 0, VK_NULL_HANDLE, s->handle };
    return s->d->CreateVideoSessionParametersKHR(s->d->device, &info, NULL, &s->params);
}

static VKAPI_ATTR VkResult VKAPI_CALL
CreateVideoSessionKHR(VkDevice dev, const VkVideoSessionCreateInfoKHR *info, const VkAllocationCallbacks *alloc,
                      VkVideoSessionKHR *out)
{
    static const VkExtensionProperties std = { VK_STD_VULKAN_VIDEO_CODEC_H265_DECODE_EXTENSION_NAME,
                                               VK_STD_VULKAN_VIDEO_CODEC_H265_DECODE_SPEC_VERSION };
    struct vp9_device *d = device_vp9(dev);
    VkVideoSessionCreateInfoKHR i = *info;
    VkVideoProfileInfoKHR p;
    struct hevc_profile h;
    pthread_mutexattr_t recursive;
    struct session *s;
    VkResult r;

    if (!is_vp9(info->pVideoProfile))
        return d->CreateVideoSessionKHR(dev, info, alloc, out);
    if ((r = to_hevc(info->pVideoProfile, &p, &h)) != VK_SUCCESS)
        return r;
    i.pVideoProfile          = &p;
    i.pStdHeaderVersion      = &std;
    i.maxCodedExtent.width   = ALIGN(info->maxCodedExtent.width, 16);
    i.maxCodedExtent.height  = ALIGN(info->maxCodedExtent.height, 16);
    if (!i.maxDpbSlots)
        i.maxDpbSlots = 1; /* see CmdDecodeVideoKHR */
    if ((r = d->CreateVideoSessionKHR(dev, &i, alloc, out)) != VK_SUCCESS)
        return r;
    if (!(s = calloc(1, sizeof(*s)))) {
        d->DestroyVideoSessionKHR(dev, *out, alloc);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    pthread_mutexattr_init(&recursive); /* a submit may have several frames */
    pthread_mutexattr_settype(&recursive, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&s->lock, &recursive);
    pthread_mutexattr_destroy(&recursive);
    s->d       = d;
    s->handle  = *out;
    s->pending = -1;

    uint32_t w = ALIGN(i.maxCodedExtent.width, 64), ht = ALIGN(i.maxCodedExtent.height, 64), sb = w / 64 * (ht / 64);
    s->stream_max  = ALIGN(w * ht * 3 / 2 + 4096, 4096); /* as big as the picture itself */
    s->slot_size   = AT_STREAM + s->stream_max;
    s->map_size    = ALIGN(sb * 32, 256);
    s->motion_size = sb * 1024;
    s->filter_ctrl = ht * 912;
    s->size        = 0; /* laid out when the driver's part is known */

    r = create_params(s, i.maxCodedExtent.width, i.maxCodedExtent.height);
    for (int k = 0; k < SLOTS && r == VK_SUCCESS; k++) {
        const VkFenceCreateInfo f = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        r = d->CreateFence(dev, &f, NULL, &s->fence[k]);
    }
    if (r != VK_SUCCESS) {
        LOG("VP9: session setup failed: %d\n", r);
        destroy(s);
        d->DestroyVideoSessionKHR(dev, *out, alloc);
        return r;
    }
    pthread_mutex_lock(&lock);
    s->next  = sessions;
    sessions = s;
    pthread_mutex_unlock(&lock);
    LOG("VP9: session for up to %ux%u\n", i.maxCodedExtent.width, i.maxCodedExtent.height);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL
DestroyVideoSessionKHR(VkDevice dev, VkVideoSessionKHR handle, const VkAllocationCallbacks *alloc)
{
    struct vp9_device *d = device_vp9(dev);
    struct session *s, **p;

    pthread_mutex_lock(&lock);
    for (p = &sessions; (s = *p) && s->handle != handle; p = &s->next)
        ;
    if (s) {
        *p = s->next;
        for (int i = 0; i < N(commands); i++)
            for (struct commands *c = commands[i]; c; c = c->next)
                if (c->s == s) {
                    c->s = NULL;
                    c->n = 0;
                }
    }
    pthread_mutex_unlock(&lock);
    if (s)
        destroy(s);
    d->DestroyVideoSessionKHR(dev, handle, alloc);
}

/* The last of the driver's bindings is ours to enlarge, if it is where the CPU can write */
static VKAPI_ATTR VkResult VKAPI_CALL
GetVideoSessionMemoryRequirementsKHR(VkDevice dev, VkVideoSessionKHR handle, uint32_t *n,
                                     VkVideoSessionMemoryRequirementsKHR *out)
{
    struct vp9_device *d = device_vp9(dev);
    struct session *s = session(handle);
    uint32_t total = 0;
    VkResult r = d->GetVideoSessionMemoryRequirementsKHR(dev, handle, n, out);

    if (!s || !out || r < 0)
        return r;
    d->GetVideoSessionMemoryRequirementsKHR(dev, handle, &total, NULL);
    if (*n == total && total) {
        VkMemoryRequirements *m = &out[total - 1].memoryRequirements;
        s->base   = ALIGN(m->size, 4096);
        s->maps   = s->base + SLOTS * s->slot_size;
        s->motion = s->maps + 2 * s->map_size;
        s->filter = s->motion + 2 * s->motion_size;
        s->size   = ALIGN(s->filter + s->filter_ctrl / 912 * 988, 4096);
        m->size   = s->size;
        m->memoryTypeBits = 4;
        LOG("VP9: session memory: %u kB, %u kB of it the driver's\n", s->size >> 10, s->base >> 10);
    }
    return r;
}

/* ---- recording ---- */

static struct commands *find_commands(VkCommandBuffer cb, int create)
{
    struct commands **b = &commands[((uintptr_t)cb >> 4) * 2654435761u % N(commands)], *c;

    pthread_mutex_lock(&lock);
    for (c = *b; c && c->handle != cb; c = c->next)
        ;
    if (!c && create && (c = calloc(1, sizeof(*c)))) {
        c->handle = cb;
        c->next   = *b;
        *b        = c;
    }
    pthread_mutex_unlock(&lock);
    return c;
}

static VKAPI_ATTR VkResult VKAPI_CALL
BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *info)
{
    struct commands *c = find_commands(cb, 0);

    if (c) {
        c->n = 0;
        c->s = NULL;
    }
    return device_vp9(cb)->BeginCommandBuffer(cb, info);
}

static VKAPI_ATTR void VKAPI_CALL
FreeCommandBuffers(VkDevice dev, VkCommandPool pool, uint32_t n, const VkCommandBuffer *cbs)
{
    for (uint32_t i = 0; cbs && i < n; i++) {
        struct commands *c = cbs[i] ? find_commands(cbs[i], 0) : NULL;
        if (c) {
            c->n = 0;
            c->s = NULL;
        }
    }
    device_vp9(dev)->FreeCommandBuffers(dev, pool, n, cbs);
}

static VKAPI_ATTR void VKAPI_CALL
CmdBeginVideoCodingKHR(VkCommandBuffer cb, const VkVideoBeginCodingInfoKHR *info)
{
    struct session *s = session(info->videoSession);
    struct commands *c = find_commands(cb, s != NULL);
    VkVideoBeginCodingInfoKHR i = *info;

    if (c)
        c->s = s;
    if (s)
        i.videoSessionParameters = s->params;
    device_vp9(cb)->CmdBeginVideoCodingKHR(cb, &i);
}

static VKAPI_ATTR void VKAPI_CALL
CmdDecodeVideoKHR(VkCommandBuffer cb, const VkVideoDecodeInfoKHR *info)
{
    static const uint32_t offset = 0;
    static const StdVideoDecodeH265PictureInfo std = { .flags = { .IrapPicFlag = 1, .IdrPicFlag = 1, .IsReference = 1 },
        .RefPicSetStCurrBefore = { 255, 255, 255, 255, 255, 255, 255, 255 },
        .RefPicSetStCurrAfter  = { 255, 255, 255, 255, 255, 255, 255, 255 },
        .RefPicSetLtCurr       = { 255, 255, 255, 255, 255, 255, 255, 255 } };
    static const StdVideoDecodeH265ReferenceInfo ref = { 0 };
    static const VkVideoDecodeH265PictureInfoKHR pic = {
        VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PICTURE_INFO_KHR, NULL, &std, 1, &offset };
    static const VkVideoDecodeH265DpbSlotInfoKHR dpb = {
        VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_DPB_SLOT_INFO_KHR, NULL, &ref };
    const VkVideoDecodeVP9PictureInfoKHR *vp9 = find(info->pNext, VK_STRUCTURE_TYPE_VIDEO_DECODE_VP9_PICTURE_INFO_KHR);
    struct vp9_device *d = device_vp9(cb);
    struct commands *c = find_commands(cb, 0);
    VkVideoDecodeInfoKHR i = *info;
    VkVideoReferenceSlotInfoKHR setup;
    struct session *s;
    struct frame *f;

    if (!vp9 || !c || !(s = c->s)) {
        d->CmdDecodeVideoKHR(cb, info);
        return;
    }
    if (vp9->uncompressedHeaderOffset >= vp9->compressedHeaderOffset ||
        vp9->compressedHeaderOffset >= vp9->tilesOffset || vp9->tilesOffset >= info->srcBufferRange) {
        fail("bad offsets");
        return;
    }
    if (c->n == c->capacity) {
        int n = c->capacity ? 2 * c->capacity : 1;
        if (!(f = realloc(c->frames, n * sizeof(*f)))) {
            fail("out of memory");
            return;
        }
        memset(f + c->capacity, 0, (n - c->capacity) * sizeof(*f));
        c->frames   = f;
        c->capacity = n;
    }
    f = &c->frames[c->n++];
    f->s            = s;
    f->slot         = -1;
    f->uncompressed = vp9->uncompressedHeaderOffset;
    f->compressed   = vp9->compressedHeaderOffset;
    f->tile_data    = vp9->tilesOffset;
    f->end          = info->srcBufferRange;
    f->target       = -1;
    memcpy(f->refs, vp9->referenceNameSlotIndices, sizeof(f->refs));
    f->size         = info->dstPictureResource.codedExtent;
    f->reset        = vp9->pStdPictureInfo->frame_type == STD_VIDEO_VP9_FRAME_TYPE_KEY ||
                      vp9->pStdPictureInfo->flags.intra_only || vp9->pStdPictureInfo->flags.error_resilient_mode;

    i.pNext              = &pic;
    i.referenceSlotCount = 0;
    i.pReferenceSlots    = NULL;
    if (info->pSetupReferenceSlot) {
        f->target   = info->pSetupReferenceSlot->slotIndex;
        setup       = *info->pSetupReferenceSlot;
        setup.pNext = &dpb;
        i.pSetupReferenceSlot = &setup;
    } else {
        /* a frame that is never referenced needs no slot, but the driver silently skips it without one */
        setup = (VkVideoReferenceSlotInfoKHR){ VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, &dpb, 0,
                                               &info->dstPictureResource };
        i.pSetupReferenceSlot = &setup;
    }
    recording = 1;
    d->CmdDecodeVideoKHR(cb, &i);
    recording = 0;
}

/* ---- submitting ---- */

/* Wait here for what a frame depends on: the driver holds locks when it calls the writer */
static void before(VkCommandBuffer cb)
{
    struct commands *c = find_commands(cb, 0);

    for (int i = 0; c && i < c->n; i++) {
        struct frame *f = &c->frames[i];
        struct session *s = f->s;
        int ahead = 0;

        pthread_mutex_lock(&s->lock);
        for (int k = 0; k < batch.n; k++)
            ahead += batch.f[k]->s == s;
        wait_slot(s, (s->count + ahead) % SLOTS);
        if (s->pending >= 0)
            wait_slot(s, s->pending);
        if (f->reset || (int)f->size.width != s->last_width || (int)f->size.height != s->last_height)
            for (int k = 0; k < SLOTS; k++)
                wait_slot(s, k);
        if (batch.n < MAX_BATCH)
            batch.f[batch.n++] = f;
        else
            fail("too many frames in a batch");
    }
}

static void after(VkQueue q, VkCommandBuffer cb, VkResult r)
{
    struct commands *c = find_commands(cb, 0);

    for (int i = 0; c && i < c->n; i++) {
        struct frame *f = &c->frames[i];
        struct session *s = f->s;

        if (f->slot < 0)
            fail("a frame was not written");
        else if (r == VK_SUCCESS && s->d->ResetFences(s->d->device, 1, &s->fence[f->slot]) == VK_SUCCESS &&
                 s->d->QueueSubmit(q, 0, NULL, s->fence[f->slot]) == VK_SUCCESS)
            s->busy[f->slot] = 1;
        else if (s->pending == f->slot)
            s->pending = -1;
        pthread_mutex_unlock(&s->lock);
    }
}

static int has_frames(VkCommandBuffer cb)
{
    struct commands *c = find_commands(cb, 0);
    return c && c->n;
}

/* Submit batches one by one if there are VP9 frames in them */
#define SUBMIT(name, Info, count, buffer) \
static VKAPI_ATTR VkResult VKAPI_CALL \
name(VkQueue q, uint32_t n, const Info *info, VkFence fence) \
{ \
    PFN_vk##name f = device_vp9(q)->name; \
    VkResult r = VK_SUCCESS; \
    int vp9 = 0; \
    for (uint32_t i = 0; i < n; i++) \
        for (uint32_t k = 0; k < info[i].count; k++) \
            vp9 |= has_frames(info[i].buffer); \
    if (!vp9) \
        return f(q, n, info, fence); \
    for (uint32_t i = 0; i < n && r == VK_SUCCESS; i++) { \
        for (uint32_t k = 0; k < info[i].count; k++) \
            before(info[i].buffer); \
        r = f(q, 1, &info[i], i == n - 1 ? fence : VK_NULL_HANDLE); \
        for (uint32_t k = 0; k < info[i].count; k++) \
            after(q, info[i].buffer, r); \
        batch.n = batch.next = 0; \
    } \
    return r; \
}
SUBMIT(QueueSubmit, VkSubmitInfo, commandBufferCount, pCommandBuffers[k])
SUBMIT(QueueSubmit2, VkSubmitInfo2, commandBufferInfoCount, pCommandBufferInfos[k].commandBuffer)
SUBMIT(QueueSubmit2KHR, VkSubmitInfo2, commandBufferInfoCount, pCommandBufferInfos[k].commandBuffer)

PFN_vkVoidFunction vp9_device_function(const char *name)
{
#define F(f) if (!strcmp(name, "vk" #f)) return (PFN_vkVoidFunction)f;
    F(CreateImage) F(CreateBuffer) F(CreateQueryPool) F(GetDeviceImageMemoryRequirements)
    F(GetDeviceImageMemoryRequirementsKHR) F(GetDeviceBufferMemoryRequirements) F(GetDeviceBufferMemoryRequirementsKHR)
    F(CreateVideoSessionKHR) F(DestroyVideoSessionKHR) F(GetVideoSessionMemoryRequirementsKHR)
    F(BeginCommandBuffer) F(FreeCommandBuffers) F(CmdBeginVideoCodingKHR) F(CmdDecodeVideoKHR)
    F(QueueSubmit) F(QueueSubmit2) F(QueueSubmit2KHR)
    return NULL;
}

/* GetPhysicalDeviceVideoCapabilitiesKHR is only right for VP9 profiles */
PFN_vkVoidFunction vp9_instance_function(const char *name)
{
    F(GetPhysicalDeviceVideoCapabilitiesKHR) F(GetPhysicalDeviceVideoFormatPropertiesKHR)
    F(GetPhysicalDeviceImageFormatProperties2) F(GetPhysicalDeviceImageFormatProperties2KHR)
    F(GetPhysicalDeviceQueueFamilyProperties2) F(GetPhysicalDeviceQueueFamilyProperties2KHR)
    F(GetPhysicalDeviceFeatures2) F(GetPhysicalDeviceFeatures2KHR)
#undef F
    return NULL;
}
