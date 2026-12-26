/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Copyright (C) 2026 theofficialgman
 */
/* Shared by the parts of the vkvideofix layer */
#ifndef VKVIDEOFIX_H
#define VKVIDEOFIX_H
#include <stdint.h>
#include <stdio.h>
#include <vulkan/vulkan.h>

#define LOG(...) do { if (verbose) fprintf(stderr, "vkvideofix: " __VA_ARGS__); } while (0)

#define U64(p, o) (*(uint64_t *)((char *)(p) + (o)))
#define PTR(p, o) (*(void **)((char *)(p) + (o)))
#define I32(p, o) (*(int32_t *)((char *)(p) + (o)))

#pragma GCC visibility push(hidden)

extern int verbose;

/* A device's functions, below this layer */
#define DEVICE_FUNCTIONS(F) \
    F(CreateImage) F(CreateBuffer) F(CreateQueryPool) F(CreateFence) F(DestroyFence) F(WaitForFences) \
    F(ResetFences) F(CreateVideoSessionKHR) F(DestroyVideoSessionKHR) F(CreateVideoSessionParametersKHR) \
    F(DestroyVideoSessionParametersKHR) F(GetVideoSessionMemoryRequirementsKHR) F(BeginCommandBuffer) \
    F(FreeCommandBuffers) F(CmdBeginVideoCodingKHR) F(CmdDecodeVideoKHR) F(QueueSubmit) F(QueueSubmit2) \
    F(QueueSubmit2KHR) F(GetDeviceImageMemoryRequirements) F(GetDeviceImageMemoryRequirementsKHR) \
    F(GetDeviceBufferMemoryRequirements) F(GetDeviceBufferMemoryRequirementsKHR)
struct vp9_device {
    VkDevice device;
#define F(name) PFN_vk##name name;
    DEVICE_FUNCTIONS(F)
#undef F
};

PFN_vkVoidFunction next_instance(void *handle, const char *name);
struct vp9_device *device_vp9(void *handle); /* of a device, queue or command buffer; NULL: no VP9 */
int affected(VkPhysicalDevice dev);
int patch(uintptr_t addr, const uint32_t *expect, const uint32_t *code, int n);
void jump(uint32_t code[4], void *to);

/* vp9_vulkan.c */
int vp9_patch(uintptr_t base); /* 0: the driver can do VP9 now */
PFN_vkVoidFunction vp9_device_function(const char *name);
PFN_vkVoidFunction vp9_instance_function(const char *name);

#pragma GCC visibility pop
#endif
