/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Copyright (C) 2026 theofficialgman
 */
/*
 * vkvideofix: Vulkan layer that makes Vulkan Video decode (H.264, HEVC) work on
 * the Tegra X1 (GM20B) with the L4T 36.5.2 driver (libnvidia-glcore.so.540.5.0).
 *
 * The driver advertises VK_KHR_video_decode_{h264,h265} on this chip, but:
 *
 * 1. When a buffer object is bound to memory, its nvmap handle is fetched
 *    using obj->memory (+256) before that field is set: NULL dereference in
 *    vkCreateQueryPool and vkBindVideoSessionMemoryKHR. The right pointer is
 *    in x20, so the load becomes "mov x1, x20".
 *
 * 2. The handle lookup for pictures expects the bound memory in plane+400.
 *    The bind code only stores it for images that share the address mapping
 *    of their memory. Tiled images on pre-Volta chips have a mapping of their
 *    own, so handle 0 ended up in the submit. (plane+392 is that mapping, not
 *    memory: it cannot be exported.) The function that maps an image is hooked
 *    to remember the memory, and the lookup is replaced by one that uses it.
 *    Images that do share the mapping (FFmpeg 8's) are looked up as before.
 *
 * 3. vkCmdDecodeVideoKHR maps the slice memory to read it and then unmaps it,
 *    even if the application had mapped it. The application then crashes, or
 *    writes its slices into whatever was mapped there next. The unmap is
 *    skipped; vkUnmapMemory and vkFreeMemory still do it.
 *
 * 4. The driver submits plain nvmap handles where libnvrm_host1x wants buffers
 *    registered with the channel. The library's fallback registers a buffer
 *    again for every reference, each time under a new id, so the kernel can't
 *    match relocations to their command buffer and leaves GPU addresses in
 *    the commands. NvRmHost1xChannelSubmitPRIVATE is wrapped to register each
 *    distinct buffer once per submit.
 *
 * 5. Not in this layer any more: it hid VK_EXT_external_memory_host, which the
 *    driver offers with "coherent" memory that isn't. aliasfix corrects that.
 *
 * 6. HEVC sessions are limited by their number of macroblocks, but the driver
 *    reports a maximum of 4096x4096, which it then refuses to create. A size
 *    that works is reported instead.
 *
 * 7. For images with a DRM format modifier, vkGetImageSubresourceLayout answers
 *    questions about memory plane 1 with the layout of plane 0. Firefox then
 *    reads the colours from the brightness plane. The driver gives the right
 *    answer for the format's plane 1, so that is asked instead.
 *
 * 8. The graphics and the video queue share one "wait for this first" fence. A
 *    video submit closes it and only forgets it 1-2 ms later, so a graphics
 *    submit or a wait for idle in another thread uses it after it was freed and
 *    crashes. Submits and waits for idle take turns. Seen with mpv 0.41,
 *    libplacebo 6.338 and FFmpeg 8, not with mpv 0.42, libplacebo 7.387 and
 *    FFmpeg 9.1.
 *
 * 9. The driver has 8 command buffers for video. To reuse one it waits for the
 *    last picture submitted instead of the one that used the buffer, so from
 *    the ninth on pictures are decoded one at a time. The wait is corrected.
 *
 * 10. The memory of decode status queries is cached by the CPU, which can't see
 *    what the decoder writes on this chip, and the driver doesn't invalidate it.
 *    A program that waits for the status hangs. The memory type is replaced by
 *    the uncached one.
 *
 * 11. Reading a decode status maps the query's memory and unmaps it again, and
 *    so does recording a decode, to clear it. There is only one mapping, so a
 *    thread that reads a status while another submits takes it away from the
 *    other, and one of them crashes. Status reads take turns with submits.
 *    Seen with NVIDIA's VA-API driver on top of Vulkan Video.
 *
 * It also adds VK_KHR_video_decode_vp9: see vp9_vulkan.c.
 *
 * 1-4, 10 and 11 are patched in memory, when a device with VK_KHR_video_queue is created,
 * and only if the original code is found. Other drivers and GPUs are left alone.
 *
 * VKVIDEOFIX_DEBUG=1 prints what it does; DISABLE_VKVIDEOFIX=1 turns it off.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>
#include "vkvideofix.h"

#define DRIVER       "libnvidia-glcore.so.540.5.0"
#define OFF_BIND     0x17f2bd0  /* ldr x1, [x19, #256] */
#define OFF_UNMAPSLICE 0x17f3e90 /* unmap after vkCmdDecodeVideoKHR read the slices */
#define OFF_QUERYTYPE 0x17f6340 /* picks the memory type of decode status queries */
#define OFF_STATUS   0x17ee900  /* map, read and unmap a decode status */
#define OFF_MAPIMAGE 0x17928d0  /* map memory into the image's own range */
#define OFF_LOOKUP   0x17f3b90  /* picture handle lookup */
#define OFF_GETHANDLE 0x178d740 /* handle of a memory object */
#define OFF_WAIT     0x222b9c8  /* jump slot of NvRmChannelSyncPointWaitmexTimeout */
#define OFF_WAITRET  0x17fcf28  /* where it returns to when waiting for a command buffer */
#define OFF_SUBMIT   0x222b718  /* jump slot of NvRmHost1xChannelSubmitPRIVATE */

int verbose;
static uintptr_t base;
static int have_vp9; /* the driver was patched for it */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int (*get_handle)(void *dev, void *mem, int *out, int dmabuf);

/* image and plane -> memory object and offset, recorded when it is mapped */
struct bound { struct bound *next; void *image, *mem; uint64_t offset; uint32_t plane; };
#define BUCKETS 4096
static struct bound *table[BUCKETS];

static struct bound **bucket(void *image)
{
    return &table[((uintptr_t)image >> 4) * 2654435761u % BUCKETS];
}

static struct bound *lookup(void *image, uint32_t plane)
{
    struct bound *e;
    for (e = *bucket(image); e; e = e->next)
        if (e->image == image && e->plane == plane)
            break;
    return e;
}

__attribute__((used, visibility("hidden")))
void vkvideofix_record(void *image, void *x1, uint32_t plane, uint64_t x3,
                       uint64_t size, void *mem, uint64_t offset)
{
    struct bound *e;

    pthread_mutex_lock(&lock);
    if (!(e = lookup(image, plane)) && (e = calloc(1, sizeof(*e)))) {
        e->image = image;
        e->plane = plane;
        e->next  = *bucket(image);
        *bucket(image) = e;
    }
    if (e) {
        e->mem    = mem;
        e->offset = offset;
    }
    pthread_mutex_unlock(&lock);
}

/* Record the arguments, run the four replaced instructions, continue. */
__attribute__((visibility("hidden"))) uintptr_t vkvideofix_resume;
extern char vkvideofix_map_hook[] __attribute__((visibility("hidden")));
__asm__(
"   .text\n   .p2align 4\n   .hidden vkvideofix_map_hook\n"
"   .globl vkvideofix_map_hook\nvkvideofix_map_hook:\n"
"   stp x0, x1, [sp, #-80]!\n   stp x2, x3, [sp, #16]\n"
"   stp x4, x5, [sp, #32]\n     stp x6, x7, [sp, #48]\n"
"   str x30, [sp, #64]\n        bl  vkvideofix_record\n"
"   ldr x30, [sp, #64]\n        ldp x6, x7, [sp, #48]\n"
"   ldp x4, x5, [sp, #32]\n     ldp x2, x3, [sp, #16]\n"
"   ldp x0, x1, [sp], #80\n"
"   adrp x16, vkvideofix_resume\n  ldr x16, [x16, :lo12:vkvideofix_resume]\n"
"   ldr w8, [x0, #304]\n  cmp w2, #0\n  ldr w9, [sp]\n  ccmp w8, #1, #0, ne\n"
"   br  x16\n");

static int picture_handle(void *pic, uint32_t plane, uint64_t *offset)
{
    void *image = PTR(pic, 240), *mem = NULL, *a, *b;
    uint64_t start = 0;
    struct bound *e;
    int *slot, ret = 0;

    if (!image || plane > 3)
        return 0;
    slot = &I32(pic, 252 + 4 * plane);

    pthread_mutex_lock(&lock);
    if ((a = PTR(image, 832)) && (b = PTR((char *)a + 480 * plane, 400))) {
        /* shares its memory's mapping: the driver knows */
        mem   = PTR(b, 240);
        start = U64((char *)a + 480 * plane, 448);
    } else if ((e = lookup(image, plane))) {
        mem   = e->mem;
        start = e->offset;
    }
    if (mem && (a = PTR(mem, 80)) && (a = PTR(a, 0)) && (b = PTR(a, 32))) {
        *offset = U64(mem, 96) - U64(b, 0) + start;
        if (*slot < 0) {
            ret = get_handle(PTR(pic, 232), mem, slot, 0);
            LOG("picture %p plane %u: ret %d handle %d offset %#lx (rm %#x)\n",
                pic, plane, ret, *slot, (unsigned long)*offset, I32(b, 36));
        }
        ret = *slot < 0 ? 0 : *slot;
    } else {
        LOG("picture %p image %p plane %u: memory unknown\n", pic, image, plane);
    }
    pthread_mutex_unlock(&lock);
    return ret;
}

static int find(struct dl_phdr_info *i, size_t s, void *d)
{
    const char *n = strrchr(i->dlpi_name, '/');
    if (strcmp(n ? n + 1 : i->dlpi_name, DRIVER))
        return 0;
    base = i->dlpi_addr;
    return 1;
}

int patch(uintptr_t addr, const uint32_t *expect, const uint32_t *code, int n)
{
    long pg = sysconf(_SC_PAGESIZE);
    uintptr_t s = addr & ~(pg - 1), e = (addr + n * 4 + pg - 1) & ~(pg - 1);

    if (memcmp((void *)addr, expect, n * 4))
        return -1;
    if (mprotect((void *)s, e - s, PROT_READ | PROT_WRITE | PROT_EXEC))
        return -1;
    memcpy((void *)addr, code, n * 4);
    mprotect((void *)s, e - s, PROT_READ | PROT_EXEC);
    __builtin___clear_cache((char *)addr, (char *)addr + n * 4);
    return 0;
}

void jump(uint32_t code[4], void *to)
{
    code[0] = 0x58000050; /* ldr x16, .+8 */
    code[1] = 0xd61f0200; /* br  x16 */
    memcpy(code + 2, &to, 8);
}

static void *next(const char *name)
{
    void *p = NULL, *h;
    if ((h = dlopen("libnvrm_host1x.so", RTLD_NOW)))
        p = dlsym(h, name);
    if (!p && (h = dlopen("libnvrm_mem.so", RTLD_NOW)))
        p = dlsym(h, name);
    return p;
}

struct register_buffer { int32_t fd; uint32_t id, flags, pad; };
#define REGISTER_BUFFER _IOWR('H', 32, struct register_buffer)
#define PINNED          0x40000000u /* marks a registered id for the library */
#define MAX_BUFFERS     64

struct pins { int fd, n; uint32_t handle[MAX_BUFFERS], id[MAX_BUFFERS]; };

struct cmd   { uint32_t w0, w1, mem, offset, words, w5, w6; };
struct reloc { uint32_t cmd_mem, cmd_offset, mem, offset; uint64_t address; };

static int (*get_fd)(uint32_t);
static int (*channel_fd)(void *);
static int (*real_submit)(void *, const struct cmd *, uint32_t, void *, void *,
                          const struct reloc *, void *, void *, uint32_t, void *,
                          void *, uint32_t, void *);

/* Fix 8: what the last submits of a video queue set the chip's counter to when they are done */
#define RING 16
static struct video_queue { VkQueue queue; uint32_t id, n, done[RING]; } video_queues[8];
static __thread VkQueue submitting; /* set while submit_lock is held for a submit */

static void submitted(uint32_t id, uint32_t done)
{
    struct video_queue *v = NULL;
    for (int i = 0; i < 8 && !v; i++)
        if (!video_queues[i].queue || video_queues[i].queue == submitting)
            v = &video_queues[i];
    if (!submitting || !v)
        return;
    if (!v->queue || v->id != id)
        *v = (struct video_queue){ submitting, id };
    v->done[v->n++ % RING] = done;
}

/* Fix 9: x20 of the caller is the driver's channel object: +300 the counter, +304 what the last submit sets it to, +388 the
 * number of command buffers, +1436 the one it wants to use, +392 (32 bytes apart) what their last submits set the counter to */
static int (*real_wait)(void *, uint32_t, uint32_t, void *, uint32_t, void *, void *);
__asm__(".text\n.type vkvideofix_wait, %function\nvkvideofix_wait: mov x7, x20\n b vkvideofix_wait_c\n");
extern void vkvideofix_wait(void) __attribute__((visibility("hidden")));

__attribute__((used, visibility("hidden"))) int
vkvideofix_wait_c(void *ch, uint32_t id, uint32_t thresh, void *a3, uint32_t timeout, void *value, void *time, const uint32_t *obj)
{
    if ((uintptr_t)__builtin_return_address(0) == base + OFF_WAITRET &&
        obj[300 / 4] == id && obj[304 / 4] == thresh && obj[1436 / 4] < obj[388 / 4])
        thresh = obj[392 / 4 + obj[1436 / 4] * 8];
    return real_wait(ch, id, thresh, a3, timeout, value, time);
}

static uint32_t pin(struct pins *p, uint32_t handle)
{
    struct register_buffer r = { 0 };
    int i;

    if (handle & PINNED)
        return handle;
    for (i = 0; i < p->n; i++)
        if (p->handle[i] == handle)
            return p->id[i] | PINNED;
    if (p->n == MAX_BUFFERS || (r.fd = get_fd(handle)) < 0)
        return handle;
    i = ioctl(p->fd, REGISTER_BUFFER, &r);
    close(r.fd);
    if (i < 0)
        return handle; /* leave it to the library's fallback */
    p->handle[p->n] = handle;
    p->id[p->n++]   = r.id;
    return r.id | PINNED;
}

static int submit(void *ch, const struct cmd *cmds, uint32_t ncmds, void *a3, void *a4,
                  const struct reloc *relocs, void *a6, void *a7, uint32_t nrelocs,
                  void *thresholds, void *syncpts, uint32_t nsyncpts, void *s4)
{
    struct cmd c[ncmds + 1];
    struct reloc r[nrelocs + 1];
    struct pins p = { 0 };
    uint32_t i;
    int ret;

    p.fd = channel_fd(ch);
    memcpy(c, cmds, ncmds * sizeof(*c));
    memcpy(r, relocs, nrelocs * sizeof(*r));
    for (i = 0; i < ncmds; i++)
        c[i].mem = pin(&p, c[i].mem);
    for (i = 0; i < nrelocs; i++) {
        r[i].cmd_mem = pin(&p, r[i].cmd_mem);
        r[i].mem     = pin(&p, r[i].mem);
    }

    ret = real_submit(ch, c, ncmds, a3, a4, r, a6, a7, nrelocs,
                      thresholds, syncpts, nsyncpts, s4);
    if (!ret && nsyncpts)
        submitted(*(uint32_t *)syncpts, *(uint32_t *)thresholds);
    LOG("submit: %u commands, %u relocs, %d buffers: ret %#x\n", ncmds, nrelocs, p.n, ret);

    /* running jobs hold their own references */
    for (i = 0; i < p.n; i++) {
        struct register_buffer u = { .id = p.id[i], .flags = 1 };
        ioctl(p.fd, REGISTER_BUFFER, &u);
    }
    return ret;
}

/* Fix 11 */
static pthread_mutex_t submit_lock = PTHREAD_MUTEX_INITIALIZER;
static __thread int locked; /* this thread holds submit_lock */
__attribute__((visibility("hidden"))) uintptr_t vkvideofix_status_resume;
int vkvideofix_driver_status(void *dec, void *mem, uint32_t offset, void *out, uint32_t full) __attribute__((visibility("hidden")));
__asm__(
"   .text\n   .p2align 4\n   .hidden vkvideofix_driver_status\n"
"   .globl vkvideofix_driver_status\nvkvideofix_driver_status:\n"
"   stp x19, x20, [sp, #-64]!\n  str x30, [sp, #56]\n  str x25, [sp, #48]\n"
"   adrp x16, vkvideofix_status_resume\n  ldr x16, [x16, :lo12:vkvideofix_status_resume]\n"
"   br  x16\n");

static int read_status(void *dec, void *mem, uint32_t offset, void *out, uint32_t full)
{
    int r;

    if (!mem)
        return -1;
    if (locked)
        return vkvideofix_driver_status(dec, mem, offset, out, full);
    pthread_mutex_lock(&submit_lock);
    r = vkvideofix_driver_status(dec, mem, offset, out, full);
    pthread_mutex_unlock(&submit_lock);
    return r;
}

static void apply(void)
{
    static const uint32_t bind_old[] = { 0xf9408261 }, bind_new[] = { 0xaa1403e1 };
    /* slice memory: do not unmap what the app may have mapped */
    static const uint32_t unmap_old[] = { 0x17fe68d0 }, unmap_new[] = { 0xd65f03c0 };
    /* memory type 1: visible to the CPU, coherent, not cached */
    static const uint32_t query_old[] = { 0x97fe05d0 }, query_new[] = { 0x52800020 };
    static const uint32_t look_old[] = { 0xaa0003e3, 0xf9407800, 0xb40003a0, 0xf941a000 };
    static const uint32_t map_old[]  = { 0xb9413008, 0x7100005f, 0xb94003e9, 0x7a411900 };
    /* cbz x1 is the third: read_status() does that */
    static const uint32_t status_old[] = { 0xa9bc53f3, 0xf9001ffe, 0xb4000ba1, 0xf9001bf9 };
    uint32_t look_new[4], map_new[4], status_new[4];

    if (!dl_iterate_phdr(find, NULL))
        return;
    if (memcmp((void *)(base + OFF_BIND), bind_old, sizeof(bind_old)) ||
        memcmp((void *)(base + OFF_UNMAPSLICE), unmap_old, sizeof(unmap_old)) ||
        memcmp((void *)(base + OFF_QUERYTYPE), query_old, sizeof(query_old)) ||
        memcmp((void *)(base + OFF_STATUS), status_old, sizeof(status_old)) ||
        memcmp((void *)(base + OFF_LOOKUP), look_old, sizeof(look_old)) ||
        memcmp((void *)(base + OFF_MAPIMAGE), map_old, sizeof(map_old))) {
        LOG("unexpected driver code, not patching\n");
        return;
    }
    if (!(channel_fd = next("NvRmHost1xChannelGetFdPRIVATE")) ||
        !(real_wait = next("NvRmChannelSyncPointWaitmexTimeout")) ||
        !(real_submit = next("NvRmHost1xChannelSubmitPRIVATE")) ||
        !(get_fd = next("NvRmMemGetFd"))) {
        LOG("host1x functions not found, not patching\n");
        return;
    }
    get_handle        = (void *)(base + OFF_GETHANDLE);
    vkvideofix_resume = base + OFF_MAPIMAGE + 16;
    vkvideofix_status_resume = base + OFF_STATUS + 16;
    jump(look_new, picture_handle);
    jump(status_new, read_status);
    jump(map_new, vkvideofix_map_hook);
    if (patch(base + OFF_MAPIMAGE, map_old, map_new, 4) ||
        patch(base + OFF_LOOKUP, look_old, look_new, 4) ||
        patch(base + OFF_STATUS, status_old, status_new, 4) ||
        patch(base + OFF_UNMAPSLICE, unmap_old, unmap_new, 1) ||
        patch(base + OFF_QUERYTYPE, query_old, query_new, 1) ||
        patch(base + OFF_BIND, bind_old, bind_new, 1))
        LOG("patching failed\n");
    else
        LOG("driver patched\n");
    if (!(have_vp9 = !vp9_patch(base)))
        LOG("no VP9: unexpected driver code\n");
    *(void **)(base + OFF_SUBMIT) = submit;
    *(void **)(base + OFF_WAIT)   = vkvideofix_wait;
}

/* ---- the layer ---- */

#define EXPORT __attribute__((visibility("default")))
/* libnvrm_gpu makes the device ID from the chip and its revision: 0x92ba03d7 for GM20B a1. Without the revision: */
#define CHIP(id)    ((id) & 0x8ff00fffu)
#define TEGRA_X1    0x82b003d7u /* GM20B */
#define TEGRA_X1_B  0x82e003d7u /* GM21B, the Tegra X1+ */
#define HEVC_MAX_WIDTH  4096
#define HEVC_MAX_HEIGHT 2304

/* Instances and their physical devices share the loader's dispatch table. */
static struct { void *key; VkInstance instance; PFN_vkGetInstanceProcAddr next; } *instances; /* these two grow as needed */
static int n_instances, n_devices;
static struct {
    void *key;
    PFN_vkGetDeviceProcAddr next;
    int below;                              /* other layers come after this one */
    int video, has_vp9;                     /* the device needs the fixes; VP9 decoding is enabled */
    /* The functions below are set for all devices: some programs (the conformance tests) use the functions of one
     * device with another, so ours can be called for a device that does not need them. */
    PFN_vkGetImageSubresourceLayout layout;
    struct vp9_device *vp9;
    PFN_vkQueueSubmit submit;
    PFN_vkQueueSubmit2 submit2, submit2khr;
    PFN_vkQueueWaitIdle queue_idle;
    PFN_vkDeviceWaitIdle device_idle;
} *devices;
static pthread_mutex_t layer_lock = PTHREAD_MUTEX_INITIALIZER;

/* Double a table, the new half empty. 0: no memory. Call with layer_lock held. */
static int grow(void *table, int *n, size_t size)
{
    void **t = table, *p = realloc(*t, (*n ? *n * 2 : 16) * size);

    if (!p)
        return 0;
    memset((char *)p + *n * size, 0, (*n ? *n : 16) * size);
    *t = p;
    *n = *n ? *n * 2 : 16;
    return 1;
}

#define KEY(handle) (*(void **)(handle))

PFN_vkVoidFunction next_instance(void *handle, const char *name)
{
    PFN_vkGetInstanceProcAddr f = NULL;
    VkInstance instance = VK_NULL_HANDLE;

    pthread_mutex_lock(&layer_lock);
    for (int i = 0; i < n_instances; i++)
        if (instances[i].next && instances[i].key == KEY(handle)) {
            f        = instances[i].next;
            instance = instances[i].instance;
        }
    pthread_mutex_unlock(&layer_lock);
    return f ? f(instance, name) : NULL;
}

/* A Tegra X1 or X1+, driven by the driver version we know? */
int affected(VkPhysicalDevice dev)
{
    PFN_vkGetPhysicalDeviceProperties f = (void *)next_instance(dev, "vkGetPhysicalDeviceProperties");
    VkPhysicalDeviceProperties p;

    if (!f)
        return 0;
    f(dev, &p);
    return p.vendorID == 0x10de && (CHIP(p.deviceID) == TEGRA_X1 || CHIP(p.deviceID) == TEGRA_X1_B) &&
            dl_iterate_phdr(find, NULL);
}

static VKAPI_ATTR VkResult VKAPI_CALL
CreateInstance(const VkInstanceCreateInfo *info, const VkAllocationCallbacks *alloc, VkInstance *out)
{
    VkLayerInstanceCreateInfo *l = (void *)info->pNext;
    PFN_vkGetInstanceProcAddr gipa;
    VkResult r;

    while (l && !(l->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && l->function == VK_LAYER_LINK_INFO))
        l = (void *)l->pNext;
    if (!l)
        return VK_ERROR_INITIALIZATION_FAILED;
    verbose = getenv("VKVIDEOFIX_DEBUG") != NULL;
    gipa    = l->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    l->u.pLayerInfo = l->u.pLayerInfo->pNext;

    r = ((PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance"))(info, alloc, out);
    if (r != VK_SUCCESS)
        return r;
    pthread_mutex_lock(&layer_lock);
    int i = 0;
    while (i < n_instances && instances[i].next && instances[i].key != KEY(*out))
        i++;
    if (i < n_instances || grow(&instances, &n_instances, sizeof(*instances))) {
        instances[i].key      = KEY(*out);
        instances[i].instance = *out;
        instances[i].next     = gipa;
    } else {
        r = VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    pthread_mutex_unlock(&layer_lock);
    if (r != VK_SUCCESS) {
        ((PFN_vkDestroyInstance)gipa(*out, "vkDestroyInstance"))(*out, alloc);
        *out = VK_NULL_HANDLE;
    }
    return r;
}

static VKAPI_ATTR void VKAPI_CALL
DestroyInstance(VkInstance instance, const VkAllocationCallbacks *alloc)
{
    PFN_vkDestroyInstance f;

    if (!instance)
        return;
    f = (void *)next_instance(instance, "vkDestroyInstance");
    pthread_mutex_lock(&layer_lock);
    for (int i = 0; i < n_instances; i++)
        if (instances[i].next && instances[i].key == KEY(instance))
            memset(&instances[i], 0, sizeof(instances[i]));
    pthread_mutex_unlock(&layer_lock);
    if (f)
        f(instance, alloc);
}

/* Offer VP9 next to HEVC */
static uint32_t edit_extensions(VkExtensionProperties *e, uint32_t n)
{
    uint32_t kept = 0;
    int hevc = 0, vp9 = 0;

    for (uint32_t i = 0; i < n; i++) {
        hevc |= !strcmp(e[i].extensionName, VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME);
        vp9  |= !strcmp(e[i].extensionName, VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME);
        e[kept++] = e[i];
    }
    if (hevc && !vp9)
        e[kept++] = (VkExtensionProperties){ VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME,
                                             VK_KHR_VIDEO_DECODE_VP9_SPEC_VERSION };
    return kept;
}

static VKAPI_ATTR VkResult VKAPI_CALL
EnumerateDeviceExtensionProperties(VkPhysicalDevice dev, const char *layer, uint32_t *count,
                                   VkExtensionProperties *out)
{
    PFN_vkEnumerateDeviceExtensionProperties f;
    VkExtensionProperties *all;
    uint32_t n = 0;
    VkResult r;

    if (layer && !strcmp(layer, "VK_LAYER_SWITCHROOT_vkvideofix")) {
        *count = 0;
        return VK_SUCCESS;
    }
    f = (void *)next_instance(dev, "vkEnumerateDeviceExtensionProperties");
    if (!f)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (layer || !affected(dev))
        return f(dev, layer, count, out);

    if ((r = f(dev, NULL, &n, NULL)) != VK_SUCCESS)
        return r;
    if (!(all = calloc(n + 2, sizeof(*all))))
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    if ((r = f(dev, NULL, &n, all)) == VK_SUCCESS) {
        n = edit_extensions(all, n);
        if (out && *count < n) {
            n = *count;
            r = VK_INCOMPLETE;
        }
        if (out)
            memcpy(out, all, n * sizeof(*all));
        *count = n;
    }
    free(all);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL
GetPhysicalDeviceVideoCapabilitiesKHR(VkPhysicalDevice dev, const VkVideoProfileInfoKHR *profile,
                                      VkVideoCapabilitiesKHR *caps)
{
    PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR f =
        (void *)next_instance(dev, "vkGetPhysicalDeviceVideoCapabilitiesKHR");
    VkResult r;

    if (profile->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR && affected(dev))
        return ((PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR)vp9_instance_function(
                    "vkGetPhysicalDeviceVideoCapabilitiesKHR"))(dev, profile, caps);
    r = f(dev, profile, caps);
    if (r == VK_SUCCESS && profile->videoCodecOperation == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR &&
        affected(dev)) {
        if (caps->maxCodedExtent.width > HEVC_MAX_WIDTH)
            caps->maxCodedExtent.width = HEVC_MAX_WIDTH;
        if (caps->maxCodedExtent.height > HEVC_MAX_HEIGHT)
            caps->maxCodedExtent.height = HEVC_MAX_HEIGHT;
    }
    return r;
}

/* Fix 8: one submit or wait for idle at a time (not presenting: that costs 4K60 frames and isn't needed) */

/* When all command buffers are in use the driver waits for one inside vkQueueSubmit. With the lock held that would stop
 * the display too, so wait here first, until few enough pictures are waiting. Not many more than the decoder needs to stay
 * busy: FFmpeg would then wait in vkWaitForFences, where the driver uses a whole CPU core. */
#define MAX_WAITING 3
static void wait_for_room(VkQueue q)
{
    struct { uint32_t id, thresh; int32_t timeout; uint32_t value; } w = { .timeout = 200 };
    static int fd = -1;
    int wait = 0;

    pthread_mutex_lock(&submit_lock);
    if (fd < 0)
        fd = open("/dev/nvhost-ctrl", O_RDWR | O_CLOEXEC);
    for (int i = 0; i < 8; i++) {
        struct video_queue *v = &video_queues[i];
        if (v->queue == q && v->n > MAX_WAITING) {
            w.id     = v->id;
            w.thresh = v->done[(v->n - 1 - MAX_WAITING) % RING];
            wait     = 1;
        }
    }
    pthread_mutex_unlock(&submit_lock);
    if (wait && fd >= 0)
        ioctl(fd, _IOWR('H', 6, w), &w); /* NVHOST_IOCTL_CTRL_SYNCPT_WAITEX */
}

#define LOCKED(name, field, params, args, queue) \
static VKAPI_ATTR VkResult VKAPI_CALL \
name params \
{ \
    PFN_vk##name f = NULL; \
    VkResult r; \
    pthread_mutex_lock(&layer_lock); \
    for (int i = 0; i < n_devices && !f; i++) \
        if (devices[i].next && devices[i].key == KEY(q)) \
            f = devices[i].field; \
    pthread_mutex_unlock(&layer_lock); \
    if (queue) \
        wait_for_room(queue); \
    pthread_mutex_lock(&submit_lock); \
    submitting = queue; \
    locked = 1; \
    r = f args; \
    locked = 0; \
    submitting = NULL; \
    pthread_mutex_unlock(&submit_lock); \
    return r; \
}
LOCKED(QueueSubmit, submit, (VkQueue q, uint32_t n, const VkSubmitInfo *s, VkFence f_), (q, n, s, f_), q)
LOCKED(QueueSubmit2, submit2, (VkQueue q, uint32_t n, const VkSubmitInfo2 *s, VkFence f_), (q, n, s, f_), q)
LOCKED(QueueSubmit2KHR, submit2khr, (VkQueue q, uint32_t n, const VkSubmitInfo2 *s, VkFence f_), (q, n, s, f_), q)
LOCKED(QueueWaitIdle, queue_idle, (VkQueue q), (q), NULL)
LOCKED(DeviceWaitIdle, device_idle, (VkDevice q), (q), NULL)

/* A layer below this one may submit by itself, as vk_layer_tegra_dc_present does to show a picture. So the lock goes
 * between the last layer and the driver: the last link of the loader's chain is pointed here while the device is made. */
static PFN_vkGetDeviceProcAddr driver_gdpa; /* the loader's, the same for all devices */

static PFN_vkVoidFunction locked_function(const char *name)
{
#define F(f) if (!strcmp(name, "vk" #f)) return (PFN_vkVoidFunction)f;
    F(QueueSubmit) F(QueueSubmit2) F(QueueSubmit2KHR)
    F(QueueWaitIdle) F(DeviceWaitIdle)
#undef F
    return NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
bottom_gdpa(VkDevice dev, const char *name)
{
    PFN_vkVoidFunction n = driver_gdpa(dev, name), f = n ? locked_function(name) : NULL;
    return f ? f : n;
}

static VKAPI_ATTR VkResult VKAPI_CALL
CreateDevice(VkPhysicalDevice dev, const VkDeviceCreateInfo *info, const VkAllocationCallbacks *alloc,
             VkDevice *out)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    PFN_vkCreateDevice f = (void *)next_instance(dev, "vkCreateDevice");
    VkLayerDeviceCreateInfo *l = (void *)info->pNext;
    VkLayerDeviceLink *last;
    PFN_vkGetDeviceProcAddr gdpa, driver;
    VkDeviceCreateInfo ci = *info;
    const char *names[info->enabledExtensionCount + 1];
    struct vp9_device *v = NULL;
    VkResult r;
    int i, video = 0, vp9 = 0, hevc = 0;

    while (l && !(l->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && l->function == VK_LAYER_LINK_INFO))
        l = (void *)l->pNext;
    if (!l || !f)
        return VK_ERROR_INITIALIZATION_FAILED;
    gdpa = l->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    for (last = l->u.pLayerInfo; last->pNext; last = last->pNext)
        ;
    driver = last->pfnNextGetDeviceProcAddr;
    l->u.pLayerInfo = l->u.pLayerInfo->pNext;

    for (uint32_t e = 0; e < info->enabledExtensionCount; e++)
        if (!strcmp(info->ppEnabledExtensionNames[e], VK_KHR_VIDEO_QUEUE_EXTENSION_NAME) && affected(dev)) {
            pthread_once(&once, apply);
            video = 1;
        }

    /* the driver knows HEVC, not VP9 */
    ci.ppEnabledExtensionNames = names;
    ci.enabledExtensionCount   = 0;
    for (uint32_t e = 0; e < info->enabledExtensionCount; e++) {
        const char *name = info->ppEnabledExtensionNames[e];
        if (video && !strcmp(name, VK_KHR_VIDEO_DECODE_VP9_EXTENSION_NAME)) {
            vp9 = 1;
            continue;
        }
        hevc |= !strcmp(name, VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME);
        names[ci.enabledExtensionCount++] = name;
    }
    if (vp9 && !have_vp9)
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    if (vp9 && !hevc)
        names[ci.enabledExtensionCount++] = VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME;

    if (video && gdpa != driver) {
        driver_gdpa = driver;
        last->pfnNextGetDeviceProcAddr = bottom_gdpa;
    }
    r = f(dev, &ci, alloc, out);
    last->pfnNextGetDeviceProcAddr = driver;
    if (r != VK_SUCCESS)
        return r;
    if ((v = calloc(1, sizeof(*v)))) {
        v->device = *out;
#define F(name) v->name = (void *)gdpa(*out, "vk" #name);
        DEVICE_FUNCTIONS(F)
#undef F
        if (vp9)
            v->QueueSubmit = QueueSubmit;
        if (vp9 && v->QueueSubmit2)
            v->QueueSubmit2 = QueueSubmit2;
        if (vp9 && v->QueueSubmit2KHR)
            v->QueueSubmit2KHR = QueueSubmit2KHR;
    }
    pthread_mutex_lock(&layer_lock);
    for (i = 0; i < n_devices; i++)
        if (!devices[i].next || devices[i].key == KEY(*out))
            break;
    if (v && (i < n_devices || grow(&devices, &n_devices, sizeof(*devices)))) {
        devices[i].key  = KEY(*out);
        devices[i].next = gdpa;
        devices[i].below = gdpa != driver;
        devices[i].video      = video;
        devices[i].has_vp9    = vp9;
        devices[i].layout     = (void *)gdpa(*out, "vkGetImageSubresourceLayout");
        devices[i].vp9        = v;
        devices[i].submit     = (void *)driver(*out, "vkQueueSubmit");
        devices[i].submit2    = (void *)driver(*out, "vkQueueSubmit2");
        devices[i].submit2khr = (void *)driver(*out, "vkQueueSubmit2KHR");
        devices[i].queue_idle  = (void *)driver(*out, "vkQueueWaitIdle");
        devices[i].device_idle = (void *)driver(*out, "vkDeviceWaitIdle");
    } else {
        r = VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    pthread_mutex_unlock(&layer_lock);
    if (r != VK_SUCCESS) {
        free(v);
        ((PFN_vkDestroyDevice)gdpa(*out, "vkDestroyDevice"))(*out, alloc);
        *out = VK_NULL_HANDLE;
    }
    return r;
}

struct vp9_device *device_vp9(void *handle)
{
    struct vp9_device *v = NULL;

    pthread_mutex_lock(&layer_lock);
    for (int i = 0; i < n_devices && !v; i++)
        if (devices[i].next && devices[i].key == KEY(handle))
            v = devices[i].vp9;
    /* Another layer's own command buffer may lack the loader's mark (it needs vkSetDeviceLoaderData;
     * vk_layer_tegra_dc_present omits it). With one device there is no doubt whose it is. */
    if (!v) {
        int n = 0, known = 0;
        for (int i = 0; i < n_devices; i++)
            if (devices[i].next) {
                n++;
                known |= devices[i].key == KEY(handle);
                v = devices[i].vp9;
            }
        if (n != 1 || known)
            v = NULL;
    }
    pthread_mutex_unlock(&layer_lock);
    return v;
}

static PFN_vkVoidFunction next_device(VkDevice dev, const char *name, int forget)
{
    PFN_vkGetDeviceProcAddr f = NULL;

    pthread_mutex_lock(&layer_lock);
    for (int i = 0; i < n_devices && !f; i++)
        if (devices[i].next && devices[i].key == KEY(dev)) {
            f = devices[i].next;
            if (forget) {
                free(devices[i].vp9);
                devices[i].vp9  = NULL;
                devices[i].next = NULL;
            }
        }
    pthread_mutex_unlock(&layer_lock);
    return f ? f(dev, name) : NULL;
}

static VKAPI_ATTR void VKAPI_CALL
DestroyDevice(VkDevice dev, const VkAllocationCallbacks *alloc)
{
    PFN_vkDestroyDevice f;

    if (dev && (f = (void *)next_device(dev, "vkDestroyDevice", 1)))
        f(dev, alloc);
}

static PFN_vkGetImageSubresourceLayout next_layout(VkDevice dev)
{
    PFN_vkGetImageSubresourceLayout f = NULL;

    pthread_mutex_lock(&layer_lock);
    for (int i = 0; i < n_devices && !f; i++)
        if (devices[i].next && devices[i].key == KEY(dev))
            f = devices[i].layout;
    pthread_mutex_unlock(&layer_lock);
    return f;
}

static VKAPI_ATTR void VKAPI_CALL
GetImageSubresourceLayout(VkDevice dev, VkImage image, const VkImageSubresource *sub, VkSubresourceLayout *out)
{
    VkImageSubresource s = *sub;

    if (s.aspectMask == VK_IMAGE_ASPECT_MEMORY_PLANE_1_BIT_EXT)
        s.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
    else if (s.aspectMask == VK_IMAGE_ASPECT_MEMORY_PLANE_2_BIT_EXT)
        s.aspectMask = VK_IMAGE_ASPECT_PLANE_2_BIT;
    next_layout(dev)(dev, image, &s, out);
}

static void device_needs(VkDevice dev, int *video, int *vp9, int *below)
{
    *video = *vp9 = *below = 0;
    pthread_mutex_lock(&layer_lock);
    for (int i = 0; i < n_devices; i++)
        if (devices[i].next && devices[i].key == KEY(dev)) {
            *video = devices[i].video;
            *vp9   = devices[i].has_vp9;
            *below = devices[i].below;
        }
    pthread_mutex_unlock(&layer_lock);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
layer_gdpa(VkDevice dev, const char *name)
{
    PFN_vkVoidFunction f;
    int video, vp9, below;

    if (!strcmp(name, "vkGetDeviceProcAddr"))
        return (PFN_vkVoidFunction)layer_gdpa;
    if (!strcmp(name, "vkDestroyDevice"))
        return (PFN_vkVoidFunction)DestroyDevice;
    device_needs(dev, &video, &vp9, &below);
    if (video && !strcmp(name, "vkGetImageSubresourceLayout"))
        return (PFN_vkVoidFunction)GetImageSubresourceLayout;
    if (vp9 && (f = vp9_device_function(name)) && next_device(dev, name, 0))
        return f;
    if (video && !below && next_device(dev, name, 0) && (f = locked_function(name)))
        return f;
    return next_device(dev, name, 0);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
layer_gipa(VkInstance instance, const char *name)
{
    PFN_vkVoidFunction n;

#define F(f) if (!strcmp(name, "vk" #f)) return (PFN_vkVoidFunction)f;
    F(CreateInstance) F(DestroyInstance) F(CreateDevice) F(EnumerateDeviceExtensionProperties)
    if (!strcmp(name, "vkGetInstanceProcAddr"))
        return (PFN_vkVoidFunction)layer_gipa;
    if (!strcmp(name, "vkGetDeviceProcAddr"))
        return (PFN_vkVoidFunction)layer_gdpa;
    if (!instance || !(n = next_instance(instance, name)))
        return NULL;
    F(GetPhysicalDeviceVideoCapabilitiesKHR)
    PFN_vkVoidFunction v = vp9_instance_function(name);
    return v ? v : n;
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL
vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *v)
{
    if (v->loaderLayerInterfaceVersion < 2)
        return VK_ERROR_INITIALIZATION_FAILED;
    v->loaderLayerInterfaceVersion   = 2;
    v->pfnGetInstanceProcAddr        = layer_gipa;
    v->pfnGetDeviceProcAddr          = layer_gdpa;
    v->pfnGetPhysicalDeviceProcAddr  = NULL;
    return VK_SUCCESS;
}
