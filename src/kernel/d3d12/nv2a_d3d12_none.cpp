/* Built in place of the Direct3D 12 backend where there is no Direct3D 12
 * (Linux): no device, and the renderer starts on Direct3D 11. */
#include "../nv2a_gfx_d3d12.h"

namespace gfx {
Device *create_d3d12(void *) { return nullptr; }
namespace d3d12 {
bool is(Device *) { return false; }
const Nv2aD3D12Access *access(Device *) { return nullptr; }
ID3D11Resource *handle(Texture *texture) { return reinterpret_cast<ID3D11Resource *>(texture); }
}  /* namespace d3d12 */
}  /* namespace gfx */
