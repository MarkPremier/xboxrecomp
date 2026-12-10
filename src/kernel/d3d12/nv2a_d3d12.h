/* The renderer's Direct3D 11 calls, run on Direct3D 12.
 *
 * nv2a_gpu_d3d11.cpp draws through the part of Direct3D 11 it uses: about 57
 * device and context methods, the descriptor structs and a DXGI swap chain.
 * nv2a_d3d12_create_device gives it an ID3D11Device and context that are this
 * file's own classes, doing that work on Direct3D 12: the renderer's logic is
 * the same on either (RECOMP_RENDERER=d3d12 picks this one).
 *
 * Only what the renderer uses is implemented; every other method answers
 * E_NOTIMPL, or does nothing where it returns nothing. The design follows
 * TGP482/XboxXBERecomp's Direct3D 12 renderer (MIT): an upload ring, a cache
 * of pipeline states by key, and a ring of shader-visible descriptors. */
#pragma once
#include <d3d11_1.h>
#include <dxgi1_6.h>

/* A Direct3D 11 device and immediate context on a Direct3D 12 device made on
 * `adapter` (null: the default). */
HRESULT nv2a_d3d12_create_device(IDXGIAdapter1 *adapter, ID3D11Device **device, ID3D11DeviceContext **context);

/* Whether `device` is one of these. */
bool nv2a_d3d12_is_device(ID3D11Device *device);

/* A flip-model swap chain for `window` on such a device: its GetBuffer(0)
 * gives an ID3D11Texture2D that is always the buffer to draw next, Present
 * presents it, ResizeBuffers resizes; nothing else is implemented. */
HRESULT nv2a_d3d12_create_swap_chain(ID3D11Device *device, IDXGIFactory2 *factory, HWND window,
                                     const DXGI_SWAP_CHAIN_DESC1 *description, IDXGISwapChain1 **chain);

/* For NVIDIA DLSS (dlss_bridge.dll): the Direct3D 12 device, queue and the
 * command list recording now, and a resource's Direct3D 12 resource in a
 * state the caller asks for. Null when `device` is not one of these. */
struct ID3D12Device;
struct ID3D12CommandQueue;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;
typedef struct Nv2aD3D12Access {
    ID3D12Device *device;
    ID3D12CommandQueue *queue;
    ID3D12GraphicsCommandList *(*list)(void);
    ID3D12Resource *(*resource)(ID3D11Resource *resource, unsigned state);
} Nv2aD3D12Access;
const Nv2aD3D12Access *nv2a_d3d12_access(ID3D11Device *device);
