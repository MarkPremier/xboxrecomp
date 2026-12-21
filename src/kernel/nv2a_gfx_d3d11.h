/* nv2a_gfx_d3d11.h -- the Direct3D 11 backend's own objects.
 *
 * For the renderer's code that still calls Direct3D 11 itself while it moves
 * onto nv2a_gfx.h, and for DLSS. Only valid for a device from wrap(). */
#pragma once

#include "nv2a_gfx.h"
#include "nv2a_direct.h"
#include <d3d11.h>

namespace gfx {
namespace d3d11 {

/* A gfx device on an existing Direct3D 11 device and its immediate context. */
Device *wrap(ID3D11Device *device, ID3D11DeviceContext *context);

/* The immediate context, ready for commands recorded on it directly (the
 * backend's mapped upload memory unmapped first). Call it again after any
 * gfx call before recording more. */
ID3D11DeviceContext *immediate(Device *device);

/* Uploads into a Direct3D 12 or Vulkan layer's own memory, bound by place
 * (nv2a_direct.h); null: the dynamic buffers. */
void use_direct(Device *device, const Nv2aDirect *direct);

ID3D11Resource *resource(Texture *texture);
ID3D11ShaderResourceView *view(Texture *texture);
ID3D11RenderTargetView *target(Texture *texture);
ID3D11DepthStencilView *depth_target(Texture *texture);
ID3D11Buffer *buffer(Buffer *buffer);
ID3D11Buffer *buffer(const Upload &memory);
ID3D11SamplerState *sampler(Sampler *sampler);
ID3D11PixelShader *pixel_shader(Shader *shader);
ID3D11GeometryShader *geometry_shader(Shader *shader);
ID3D11ComputeShader *compute_shader(Shader *shader);
ID3D11VertexShader *vertex_shader(VertexInput *input);
ID3D11InputLayout *input_layout(VertexInput *input);

/* A gfx texture for an existing Direct3D 11 texture (its views made as for
 * `usage`). */
Ref<Texture> adopt(ID3D11Texture2D *texture, uint32_t usage);

}  /* namespace d3d11 */
}  /* namespace gfx */
