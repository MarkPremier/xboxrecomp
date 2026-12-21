/* The Vulkan layer's own classes (see nv2a_vulkan.h). The shape follows the
 * Direct3D 12 layer's (d3d12/nv2a_d3d12_internal.h): an engine that records
 * on one command buffer at a time, and the Direct3D 11 objects the renderer
 * holds as this layer's classes.
 *
 * Every image lives in VK_IMAGE_LAYOUT_GENERAL (swap chain images too, but for
 * presenting), so a change of use needs no layout transition: the barriers
 * are global memory barriers, gathered from each resource's last use and
 * issued together before the next command that needs them. */
#pragma once
#include "nv2a_vulkan.h"
#include "nv2a_vulkan_engine.h"
#include <wrl/client.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <typeinfo>
#include <unordered_map>
#include <vector>

#include "../d3d12/nv2a_d3d12_stubs.inc"

/* Asked of a device to learn whether it is this layer's. */
struct __declspec(uuid("2b7e5a90-4c1d-4f63-9a8e-6d0c3b17e5f2")) INv2aVulkanDevice : public IUnknown {};

namespace vkl {

using Microsoft::WRL::ComPtr;

class Device;
class Context;

/* ── Objects the renderer holds ─────────────────────────────────────── */


template <class Stub> class Child : public Stub {
public:
    explicit Child(Device *device);
    virtual ~Child();
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override
    {
        if (!out) return E_POINTER;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(ID3D11DeviceChild) || Implements(iid)) {
            *out = static_cast<Stub *>(this);
            this->AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG left = --refs_;
        if (!left) delete this;
        return left;
    }
    void STDMETHODCALLTYPE GetDevice(ID3D11Device **out) override;
    const uint64_t id = NextId();
protected:
    virtual bool Implements(REFIID iid) const = 0;
    std::atomic<ULONG> refs_{1};
    Device *device_;
};

class Buffer : public Child<StubID3D11Buffer> {
public:
    Buffer(Device *device, const D3D11_BUFFER_DESC &desc) : Child(device), desc_(desc) {}
    ~Buffer() override;
    void STDMETHODCALLTYPE GetType(D3D11_RESOURCE_DIMENSION *out) override { *out = D3D11_RESOURCE_DIMENSION_BUFFER; }
    void STDMETHODCALLTYPE GetDesc(D3D11_BUFFER_DESC *out) override { *out = desc_; }
    D3D11_BUFFER_DESC desc_;
    ResourceData data;
    /* Where the buffer's bytes are for the GPU now. */
    VkBuffer Handle(VkDeviceSize &offset) const;
protected:
    bool Implements(REFIID iid) const override
    { return iid == __uuidof(ID3D11Resource) || iid == __uuidof(ID3D11Buffer); }
};

class Texture2D : public Child<StubID3D11Texture2D> {
public:
    Texture2D(Device *device, const D3D11_TEXTURE2D_DESC &desc) : Child(device), desc_(desc) {}
    ~Texture2D() override;
    void STDMETHODCALLTYPE GetType(D3D11_RESOURCE_DIMENSION *out) override { *out = D3D11_RESOURCE_DIMENSION_TEXTURE2D; }
    void STDMETHODCALLTYPE GetDesc(D3D11_TEXTURE2D_DESC *out) override { *out = desc_; }
    D3D11_TEXTURE2D_DESC desc_;
    ResourceData data;
protected:
    bool Implements(REFIID iid) const override
    { return iid == __uuidof(ID3D11Resource) || iid == __uuidof(ID3D11Texture2D); }
};

class Texture3D : public Child<StubID3D11Texture3D> {
public:
    Texture3D(Device *device, const D3D11_TEXTURE3D_DESC &desc) : Child(device), desc_(desc) {}
    ~Texture3D() override;
    void STDMETHODCALLTYPE GetType(D3D11_RESOURCE_DIMENSION *out) override { *out = D3D11_RESOURCE_DIMENSION_TEXTURE3D; }
    void STDMETHODCALLTYPE GetDesc(D3D11_TEXTURE3D_DESC *out) override { *out = desc_; }
    D3D11_TEXTURE3D_DESC desc_;
    ResourceData data;
protected:
    bool Implements(REFIID iid) const override
    { return iid == __uuidof(ID3D11Resource) || iid == __uuidof(ID3D11Texture3D); }
};

ResourceData *DataOf(ID3D11Resource *resource);

template <class Stub, class Desc> class View : public Child<Stub> {
public:
    View(Device *device, ID3D11Resource *resource, const Desc &desc)
        : Child<Stub>(device), resource_(resource), desc_(desc), data_(DataOf(resource)) {}
    void STDMETHODCALLTYPE GetResource(ID3D11Resource **out) override { *out = resource_.Get(); resource_->AddRef(); }
    void STDMETHODCALLTYPE GetDesc(Desc *out) override { *out = desc_; }
    ID3D11Resource *resource() const { return resource_.Get(); }
    const Desc &desc() const { return desc_; }
    /* DataOf(resource()), found once (a draw asks for a dozen); a back
     * buffer's still brought up to the image to draw now. */
    ResourceData *data() { return data_ && data_->chain ? DataOf(resource_.Get()) : data_; }
protected:
    ComPtr<ID3D11Resource> resource_;
    Desc desc_;
    ResourceData *data_;
};

class ShaderResourceView : public View<StubID3D11ShaderResourceView, D3D11_SHADER_RESOURCE_VIEW_DESC> {
public:
    ShaderResourceView(Device *device, ID3D11Resource *resource, const D3D11_SHADER_RESOURCE_VIEW_DESC &desc);
    ~ShaderResourceView() override;
    VkImageView view = VK_NULL_HANDLE;
protected:
    bool Implements(REFIID iid) const override
    { return iid == __uuidof(ID3D11View) || iid == __uuidof(ID3D11ShaderResourceView); }
};

class RenderTargetView : public View<StubID3D11RenderTargetView, D3D11_RENDER_TARGET_VIEW_DESC> {
public:
    RenderTargetView(Device *device, ID3D11Resource *resource, const D3D11_RENDER_TARGET_VIEW_DESC &desc);
    ~RenderTargetView() override;
    /* Its view, for a back buffer the one of the image to draw now. */
    VkImageView Handle();
    std::vector<VkImageView> views;   /* one, or one per swap chain image */
    VkFormat format = VK_FORMAT_UNDEFINED;
    UINT width = 0, height = 0, samples = 1;
    void Rebuild();                   /* a back buffer's, after the swap chain is made again */
protected:
    bool Implements(REFIID iid) const override
    { return iid == __uuidof(ID3D11View) || iid == __uuidof(ID3D11RenderTargetView); }
};

class DepthStencilView : public View<StubID3D11DepthStencilView, D3D11_DEPTH_STENCIL_VIEW_DESC> {
public:
    DepthStencilView(Device *device, ID3D11Resource *resource, const D3D11_DEPTH_STENCIL_VIEW_DESC &desc);
    ~DepthStencilView() override;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    bool stencil = false;
    UINT width = 0, height = 0, samples = 1;
protected:
    bool Implements(REFIID iid) const override
    { return iid == __uuidof(ID3D11View) || iid == __uuidof(ID3D11DepthStencilView); }
};

class UnorderedAccessView : public View<StubID3D11UnorderedAccessView, D3D11_UNORDERED_ACCESS_VIEW_DESC> {
public:
    using View::View;
protected:
    bool Implements(REFIID iid) const override
    { return iid == __uuidof(ID3D11View) || iid == __uuidof(ID3D11UnorderedAccessView); }
};

template <class Stub, class Desc> class StateObject : public Child<Stub> {
public:
    StateObject(Device *device, const Desc &desc) : Child<Stub>(device), desc_(desc), hash(HashBytes(&desc, sizeof desc)) {}
    void STDMETHODCALLTYPE GetDesc(Desc *out) override { *out = desc_; }
    const Desc &desc() const { return desc_; }
protected:
    Desc desc_;
public:
    uint64_t hash;   /* of the description, for pipeline keys */
};

class BlendState : public StateObject<StubID3D11BlendState, D3D11_BLEND_DESC> {
public:
    using StateObject::StateObject;
protected:
    bool Implements(REFIID iid) const override { return iid == __uuidof(ID3D11BlendState); }
};
class DepthStencilState : public StateObject<StubID3D11DepthStencilState, D3D11_DEPTH_STENCIL_DESC> {
public:
    using StateObject::StateObject;
protected:
    bool Implements(REFIID iid) const override { return iid == __uuidof(ID3D11DepthStencilState); }
};
class RasterizerState : public StateObject<StubID3D11RasterizerState, D3D11_RASTERIZER_DESC> {
public:
    /* Its hash leaves out the scissor test, which is set per draw. */
    RasterizerState(Device *device, const D3D11_RASTERIZER_DESC &desc) : StateObject(device, desc)
    {
        D3D11_RASTERIZER_DESC keyed = desc;
        keyed.ScissorEnable = FALSE;
        hash = HashBytes(&keyed, sizeof keyed);
    }
protected:
    bool Implements(REFIID iid) const override { return iid == __uuidof(ID3D11RasterizerState); }
};
class SamplerState : public StateObject<StubID3D11SamplerState, D3D11_SAMPLER_DESC> {
public:
    SamplerState(Device *device, const D3D11_SAMPLER_DESC &desc);
    ~SamplerState() override;
    VkSampler sampler = VK_NULL_HANDLE;
protected:
    bool Implements(REFIID iid) const override { return iid == __uuidof(ID3D11SamplerState); }
};

template <class Stub> class Shader : public Child<Stub> {
public:
    Shader(Device *device, const void *code, SIZE_T size);
    ~Shader() override;
    VkShaderModule module = VK_NULL_HANDLE;
    std::string entry;
};
class VertexShader : public Shader<StubID3D11VertexShader> {
public:
    using Shader::Shader;
protected:
    bool Implements(REFIID iid) const override { return iid == __uuidof(ID3D11VertexShader); }
};
class PixelShader : public Shader<StubID3D11PixelShader> {
public:
    using Shader::Shader;
protected:
    bool Implements(REFIID iid) const override { return iid == __uuidof(ID3D11PixelShader); }
};
class GeometryShader : public Shader<StubID3D11GeometryShader> {
public:
    using Shader::Shader;
protected:
    bool Implements(REFIID iid) const override { return iid == __uuidof(ID3D11GeometryShader); }
};
class ComputeShader : public Shader<StubID3D11ComputeShader> {
public:
    using Shader::Shader;
    ~ComputeShader() override;
    VkPipeline pipeline = VK_NULL_HANDLE;
protected:
    bool Implements(REFIID iid) const override { return iid == __uuidof(ID3D11ComputeShader); }
};

class InputLayout : public Child<StubID3D11InputLayout> {
public:
    InputLayout(Device *device, const D3D11_INPUT_ELEMENT_DESC *elements, UINT count);
    std::vector<VkVertexInputAttributeDescription> attributes;
protected:
    bool Implements(REFIID iid) const override { return iid == __uuidof(ID3D11InputLayout); }
};

class Query : public Child<StubID3D11Query> {
public:
    Query(Device *device, const D3D11_QUERY_DESC &desc) : Child(device), desc_(desc) {}
    void STDMETHODCALLTYPE GetDesc(D3D11_QUERY_DESC *out) override { *out = desc_; }
    UINT STDMETHODCALLTYPE GetDataSize() override;
    D3D11_QUERY_DESC desc_;
    uint64_t value = 0;
protected:
    bool Implements(REFIID iid) const override
    { return iid == __uuidof(ID3D11Asynchronous) || iid == __uuidof(ID3D11Query); }
};

/* ── The device ─────────────────────────────────────────────────────── */

class Device : public StubID3D11Device, public StubIDXGIDevice1 {
public:
    Device();
    ~Device();
    bool Init(IDXGIAdapter1 *adapter);
    Engine engine;
    Context *context = nullptr;
    ComPtr<IDXGIAdapter1> adapter;
    UINT max_latency = 3;
    VkDescriptorSetLayout graphics_set = VK_NULL_HANDLE, compute_set = VK_NULL_HANDLE;
    VkPipelineLayout graphics_layout = VK_NULL_HANDLE, compute_layout = VK_NULL_HANDLE;
    /* The DLSS bridge's view of this device. */
    Nv2aVulkanAccess access = {};
    /* The renderer's direct path (nv2a_direct.h). */
    Nv2aDirect direct = {};

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override;
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override;

    HRESULT STDMETHODCALLTYPE CreateBuffer(const D3D11_BUFFER_DESC *desc, const D3D11_SUBRESOURCE_DATA *data,
                                           ID3D11Buffer **out) override;
    HRESULT STDMETHODCALLTYPE CreateTexture2D(const D3D11_TEXTURE2D_DESC *desc, const D3D11_SUBRESOURCE_DATA *data,
                                              ID3D11Texture2D **out) override;
    HRESULT STDMETHODCALLTYPE CreateTexture3D(const D3D11_TEXTURE3D_DESC *desc, const D3D11_SUBRESOURCE_DATA *data,
                                              ID3D11Texture3D **out) override;
    HRESULT STDMETHODCALLTYPE CreateShaderResourceView(ID3D11Resource *resource, const D3D11_SHADER_RESOURCE_VIEW_DESC *desc,
                                                       ID3D11ShaderResourceView **out) override;
    HRESULT STDMETHODCALLTYPE CreateUnorderedAccessView(ID3D11Resource *resource,
                                                        const D3D11_UNORDERED_ACCESS_VIEW_DESC *desc,
                                                        ID3D11UnorderedAccessView **out) override;
    HRESULT STDMETHODCALLTYPE CreateRenderTargetView(ID3D11Resource *resource, const D3D11_RENDER_TARGET_VIEW_DESC *desc,
                                                     ID3D11RenderTargetView **out) override;
    HRESULT STDMETHODCALLTYPE CreateDepthStencilView(ID3D11Resource *resource, const D3D11_DEPTH_STENCIL_VIEW_DESC *desc,
                                                     ID3D11DepthStencilView **out) override;
    HRESULT STDMETHODCALLTYPE CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC *elements, UINT count, const void *code,
                                                SIZE_T size, ID3D11InputLayout **out) override;
    HRESULT STDMETHODCALLTYPE CreateVertexShader(const void *code, SIZE_T size, ID3D11ClassLinkage *,
                                                 ID3D11VertexShader **out) override;
    HRESULT STDMETHODCALLTYPE CreateGeometryShader(const void *code, SIZE_T size, ID3D11ClassLinkage *,
                                                   ID3D11GeometryShader **out) override;
    HRESULT STDMETHODCALLTYPE CreatePixelShader(const void *code, SIZE_T size, ID3D11ClassLinkage *,
                                                ID3D11PixelShader **out) override;
    HRESULT STDMETHODCALLTYPE CreateComputeShader(const void *code, SIZE_T size, ID3D11ClassLinkage *,
                                                  ID3D11ComputeShader **out) override;
    HRESULT STDMETHODCALLTYPE CreateBlendState(const D3D11_BLEND_DESC *desc, ID3D11BlendState **out) override;
    HRESULT STDMETHODCALLTYPE CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC *desc,
                                                      ID3D11DepthStencilState **out) override;
    HRESULT STDMETHODCALLTYPE CreateRasterizerState(const D3D11_RASTERIZER_DESC *desc, ID3D11RasterizerState **out) override;
    HRESULT STDMETHODCALLTYPE CreateSamplerState(const D3D11_SAMPLER_DESC *desc, ID3D11SamplerState **out) override;
    HRESULT STDMETHODCALLTYPE CreateQuery(const D3D11_QUERY_DESC *desc, ID3D11Query **out) override;
    HRESULT STDMETHODCALLTYPE CheckMultisampleQualityLevels(DXGI_FORMAT format, UINT samples, UINT *levels) override;
    HRESULT STDMETHODCALLTYPE CheckFeatureSupport(D3D11_FEATURE feature, void *data, UINT size) override;
    HRESULT STDMETHODCALLTYPE CheckFormatSupport(DXGI_FORMAT format, UINT *support) override;
    D3D_FEATURE_LEVEL STDMETHODCALLTYPE GetFeatureLevel() override { return D3D_FEATURE_LEVEL_11_0; }
    HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override;
    void STDMETHODCALLTYPE GetImmediateContext(ID3D11DeviceContext **out) override;

    HRESULT STDMETHODCALLTYPE GetAdapter(IDXGIAdapter **out) override;
    HRESULT STDMETHODCALLTYPE GetParent(REFIID iid, void **out) override;
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT latency) override { max_latency = latency ? latency : 3; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT *latency) override { *latency = max_latency; return S_OK; }

    HRESULT CreateImage(ResourceData &data, VkImageType type, DXGI_FORMAT format, UINT width, UINT height, UINT depth,
                        UINT mips, UINT layers, UINT samples, UINT bind, UINT misc, D3D11_USAGE usage, UINT cpu_access,
                        const D3D11_SUBRESOURCE_DATA *initial);
private:
    bool DlssBegin(ID3D11Resource *const textures[4], Nv2aVulkanImage images[4]);
    void DlssEnd();
    void DlssBarriers(bool to_dlss);
    ResourceData *dlss_[4] = {};
    bool CreateLayouts();
    std::atomic<ULONG> refs_{1};
};

/* The swap chain (nv2a_vulkan_create_swap_chain). */
class SwapChain : public StubIDXGISwapChain1 {
public:
    SwapChain(Device *device, HWND window, const DXGI_SWAP_CHAIN_DESC1 &desc);
    ~SwapChain();
    bool Create(UINT width, UINT height, VkPresentModeKHR mode);
    bool Acquire();
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override;
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override;
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT index, REFIID iid, void **out) override;
    HRESULT STDMETHODCALLTYPE Present(UINT interval, UINT flags) override;
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags) override;
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1 *out) override { *out = desc_; return S_OK; }

    Device *device;
    HWND window;
    DXGI_SWAP_CHAIN_DESC1 desc_;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR chain = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
    VkColorSpaceKHR color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    std::vector<VkImage> images;
    std::vector<VkSemaphore> acquired, rendered;   /* acquired: a ring one longer than the images */
    unsigned acquire_next = 0;
    uint32_t index = 0;
    bool have_image = false;
    Texture2D *back = nullptr;
    std::vector<RenderTargetView *> views;   /* the renderer's views of `back`, rebuilt with the chain */
    uint64_t present_values[8] = {};
    unsigned presents = 0;
private:
    std::atomic<ULONG> refs_{1};
};

/* Helpers */
extern std::atomic<int64_t> g_live_children;
struct LiveKind {
    explicit LiveKind(const char *kind_name) : name(kind_name) {}
    const char *name;
    std::atomic<int64_t> count{0};
    LiveKind *next = nullptr;
};
LiveKind *RegisterKind(LiveKind *kind);
LiveKind *KindList();
template <class Stub> LiveKind &KindOf()
{
    static LiveKind kind(typeid(Stub).name());
    static LiveKind *registered = RegisterKind(&kind);
    return *registered;
}

}  // namespace vkl

vkl::Device *nv2a_vulkan_device(ID3D11Device *device);
/* A stage input's location by semantic (nv2a_vulkan_shader.cpp). */
int nv2a_spirv_location(const char *semantic, UINT index);
