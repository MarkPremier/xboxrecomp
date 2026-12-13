/* The renderer's Direct3D 11 calls, run on Vulkan.
 *
 * Like d3d12/nv2a_d3d12.h: nv2a_vulkan_create_device gives the renderer an
 * ID3D11Device and context that are this layer's own classes, doing the work
 * on Vulkan (RECOMP_RENDERER=vulkan). vulkan-1.dll is loaded at run time, so a
 * PC without it still starts on Direct3D.
 *
 * Shaders are the one thing the renderer must do differently: Vulkan takes
 * SPIR-V, not Direct3D bytecode, so while this layer is in use every HLSL
 * compile goes through nv2a_vulkan_compile (Microsoft's DXC, dxcompiler.dll
 * beside the program), which lays the registers out as the layer binds them.
 * The Create*Shader methods take what it makes. */
#pragma once
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <cstddef>
#include <cstdint>
#include <string>

/* A Direct3D 11 device and immediate context on a Vulkan device, on the GPU
 * `adapter` is (null: the first discrete one). */
HRESULT nv2a_vulkan_create_device(IDXGIAdapter1 *adapter, ID3D11Device **device, ID3D11DeviceContext **context);

/* Whether `device` is one of these. */
bool nv2a_vulkan_is_device(ID3D11Device *device);

/* A swap chain for `window` on such a device, as nv2a_d3d12_create_swap_chain's. */
HRESULT nv2a_vulkan_create_swap_chain(ID3D11Device *device, HWND window, const DXGI_SWAP_CHAIN_DESC1 *description,
                                      IDXGISwapChain1 **chain);

/* As nv2a_d3d12_background_pipelines. */
void nv2a_vulkan_background_pipelines(ID3D11Device *device, int on);

/* HLSL to SPIR-V, the arguments D3DCompile's (`profile` vs_5_0, ps_5_0, gs_5_0
 * or cs_5_0; flags D3DCOMPILE_*). Registers become bindings of set 0:
 *   vertex b0-b2 -> 0-2, pixel b0-b2 -> 3-5, geometry b0 -> 6,
 *   t0-t11 -> 7-18, s0-s3 -> 19-22; compute b0-b1 -> 0-1, u0 -> 2.
 * Stage inputs and outputs get locations by semantic (the same in every
 * shader), so a vertex shader and a pixel shader meet as Direct3D's do. */
HRESULT nv2a_vulkan_compile(const void *source, size_t size, const char *name, const D3D_SHADER_MACRO *defines,
                            const char *entry, const char *profile, unsigned flags, ID3DBlob **code,
                            ID3DBlob **errors);

/* Whether `code` is SPIR-V (rather than Direct3D bytecode). */
bool nv2a_vulkan_is_spirv(const void *code, size_t size);

/* RECOMP_SPIRV_CHECK=1, on any renderer: each shader the renderer compiles is
 * also compiled to SPIR-V, and whether it compiled and its resources' bindings
 * agree with Direct3D's (`dxbc`, from D3DCompile) is logged. */
bool nv2a_vulkan_check_enabled();
void nv2a_vulkan_check(const void *source, size_t size, const char *name, const D3D_SHADER_MACRO *defines,
                       const char *entry, const char *profile, unsigned flags, ID3DBlob *dxbc);

/* A SPIR-V module's entry point name. */
std::string nv2a_spirv_entry_name(const void *code, size_t size);
