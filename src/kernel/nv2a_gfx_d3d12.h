/* nv2a_gfx_d3d12.h -- the Direct3D 12 backend's own calls (nv2a_gfx_d3d12.cpp).
 *
 * gfx::create_d3d12 makes the device; these are for what works on Direct3D
 * 12 itself: NVIDIA DLSS, which records on the backend's command list. */
#pragma once
#include "nv2a_gfx.h"
#include "d3d12/nv2a_d3d12.h"

namespace gfx {
namespace d3d12 {

/* Whether `device` is this backend's. */
bool is(Device *device);

/* DLSS's view of the device (dlss_bridge_init_layer): its Direct3D 12
 * device, queue and list. The bridge's ID3D11Resource handles are this
 * backend's textures (handle()); its ID3D11Device and context, anything not
 * null. */
const Nv2aD3D12Access *access(Device *device);
ID3D11Resource *handle(Texture *texture);

}  /* namespace d3d12 */
}  /* namespace gfx */
