/* nv2a_gfx_d3d12.h -- the Direct3D 12 backend's own calls (nv2a_gfx_d3d12.cpp).
 *
 * gfx::create_d3d12 makes the device; these are for what works on Direct3D
 * 12 itself: NVIDIA DLSS, which records on the backend's command list. */
#pragma once
#include "nv2a_gfx.h"
#include <d3d11.h>

/* For NVIDIA DLSS (dlss_bridge.dll, which declares the same struct: keep the
 * two alike), to record its work on the renderer's own list: the Direct3D 12
 * device and queue; the list recording now; a texture's Direct3D 12 resource,
 * put in `state` (a D3D12_RESOURCE_STATES) on that list first; after
 * recording, `restore` (the backend sets its descriptor heaps and bindings
 * again); `idle`, the GPU done with everything recorded so far. Each function
 * takes `self`. All on the renderer's thread. The bridge names textures and
 * the device by Direct3D 11's types, its first interface: here they are only
 * handles (gfx::d3d12::handle). */
struct ID3D12Device;
struct ID3D12CommandQueue;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;
typedef struct Nv2aD3D12Access {
    ID3D12Device *device;
    ID3D12CommandQueue *queue;
    void *self;
    ID3D12GraphicsCommandList *(*list)(void *self);
    ID3D12Resource *(*resource)(void *self, ID3D11Resource *resource, unsigned state);
    void (*restore)(void *self);
    void (*idle)(void *self);
} Nv2aD3D12Access;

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
