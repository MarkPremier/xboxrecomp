/* Built in place of the Direct3D 11 backend where there is no Direct3D 11
 * (Linux, which draws on Vulkan alone): no device is ever wrapped. */
#include "nv2a_gpu_native.h"
#include "nv2a_gfx_d3d11.h"

namespace gfx {
namespace d3d11 {
Device *wrap(ID3D11Device *, ID3D11DeviceContext *) { return nullptr; }
ID3D11DeviceContext *immediate(Device *) { return nullptr; }
ID3D11Resource *resource(Texture *texture) { return reinterpret_cast<ID3D11Resource *>(texture); }
}  /* namespace d3d11 */
}  /* namespace gfx */
