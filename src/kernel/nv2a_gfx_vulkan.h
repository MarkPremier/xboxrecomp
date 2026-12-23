/* The renderer's own Vulkan backend (nv2a_gfx_vulkan.cpp), and what DLSS
 * (dlss_bridge.dll) needs of it. */
#pragma once
#include "nv2a_gfx.h"
#include <d3d11.h>

/* For NVIDIA DLSS (dlss_bridge.dll, which declares the same structs: keep the
 * two alike), as Nv2aD3D12Access: its work recorded in the renderer's own
 * command buffer. Vulkan's handles and functions are passed as pointers, so
 * that this header needs no Vulkan one; formats are VkFormat.
 *   begin     the scene's textures (colour, depth, motion, then the output,
 *             made with unordered access) ready for DLSS: every write to them
 *             done, the inputs in SHADER_READ_ONLY_OPTIMAL and the output in
 *             GENERAL, as NVIDIA asks; 0 if one cannot be used
 *   list      the VkCommandBuffer recording now: ask again after `idle`,
 *             which submits it
 *   end       after recording: the textures as the backend keeps them, and
 *             its own bindings set again
 *   idle      the GPU done with everything recorded so far
 * Each takes `self`. All on the renderer's thread but the handles, which any
 * thread may use. */
typedef struct Nv2aVulkanImage {
    void *view, *image;
    int format;
    unsigned width, height;
} Nv2aVulkanImage;
typedef struct Nv2aVulkanAccess {
    void *instance, *physical, *device;
    void *get_instance_proc, *get_device_proc;
    /* What the instance and the device were made with. */
    const char *const *instance_extensions, *const *device_extensions;
    unsigned instance_extension_count, device_extension_count;
    void *self;
    int (*begin)(void *self, ID3D11Resource *const textures[4], Nv2aVulkanImage images[4]);
    void *(*list)(void *self);
    void (*end)(void *self);
    void (*idle)(void *self);
} Nv2aVulkanAccess;

namespace gfx {
namespace vulkan {

/* Whether `device` is this backend. */
bool is(Device *device);
/* Its view for DLSS; null when `device` is not this backend. */
const Nv2aVulkanAccess *access(Device *device);
/* A texture as DLSS's handle for it (what Nv2aVulkanAccess::begin takes). */
ID3D11Resource *handle(Texture *texture);

}  /* namespace vulkan */
}  /* namespace gfx */
