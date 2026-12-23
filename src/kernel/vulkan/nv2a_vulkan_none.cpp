/* Built in place of the Vulkan backend when Vulkan-Headers and DXC are not
 * under XBOXRECOMP_DEPS_DIR: there is no Vulkan device, and the renderer
 * starts on Direct3D 11. */
#include "nv2a_vulkan_shader.h"
#include "../nv2a_gfx_vulkan.h"

HRESULT nv2a_vulkan_compile(const void *, size_t, const char *, const D3D_SHADER_MACRO *, const char *, const char *,
                            unsigned, ID3DBlob **, ID3DBlob **)
{
    return E_NOTIMPL;
}
bool nv2a_vulkan_compiler_present() { return false; }
bool nv2a_vulkan_is_spirv(const void *, size_t) { return false; }
bool nv2a_vulkan_check_enabled() { return false; }
void nv2a_vulkan_check(const void *, size_t, const char *, const D3D_SHADER_MACRO *, const char *, const char *,
                       unsigned, ID3DBlob *) {}
std::string nv2a_spirv_entry_name(const void *, size_t) { return std::string(); }

namespace gfx {
Device *create_vulkan(void *) { return nullptr; }
namespace vulkan {
bool is(Device *) { return false; }
const Nv2aVulkanAccess *access(Device *) { return nullptr; }
ID3D11Resource *handle(Texture *texture) { return reinterpret_cast<ID3D11Resource *>(texture); }
}  /* namespace vulkan */
}  /* namespace gfx */
