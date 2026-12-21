/* The renderer's own Vulkan backend (nv2a_gfx_vulkan.cpp), and what DLSS
 * (dlss_bridge.dll) needs of it: the same view nv2a_vulkan_access gives of the
 * Vulkan layer, its textures passed as handles. */
#pragma once
#include "nv2a_gfx.h"
#include "vulkan/nv2a_vulkan.h"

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
