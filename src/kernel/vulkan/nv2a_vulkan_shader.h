/* HLSL to SPIR-V for the renderer's Vulkan backend (nv2a_gfx_vulkan.cpp).
 *
 * Shaders are the one thing the renderer must do differently there: Vulkan
 * takes SPIR-V, not Direct3D bytecode, so while that backend is in use every
 * HLSL compile goes through nv2a_vulkan_compile (Microsoft's DXC,
 * dxcompiler.dll beside the program), which lays the registers out as the
 * backend binds them. */
#pragma once
#include <d3dcompiler.h>
#include <cstddef>
#include <cstdint>
#include <string>

/* HLSL to SPIR-V, the arguments D3DCompile's (`profile` vs_5_0, ps_5_0, gs_5_0
 * or cs_5_0; flags D3DCOMPILE_*). Registers become bindings of set 0:
 *   vertex b0-b2 -> 0-2, pixel b0-b2 -> 3-5, geometry b0 -> 6,
 *   t0-t11 -> 7-18, s0-s3 -> 19-22; compute b0-b1 -> 0-1, u0 -> 2.
 * Stage inputs and outputs get locations by semantic (the same in every
 * shader), so a vertex shader and a pixel shader meet as Direct3D's do. */
HRESULT nv2a_vulkan_compile(const void *source, size_t size, const char *name, const D3D_SHADER_MACRO *defines,
                            const char *entry, const char *profile, unsigned flags, ID3DBlob **code,
                            ID3DBlob **errors);

/* Whether DXC is there to make them: without it there is no Vulkan backend, and
 * the renderer starts on Direct3D 11. */
bool nv2a_vulkan_compiler_present();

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
