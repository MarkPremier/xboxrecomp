/* The Vulkan layer: the loader, formats, memory, the engine, the device and
 * the objects it makes. */
#include "nv2a_vulkan_internal.h"
#include "nv2a_vulkan_context.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <d3d12.h>
#include <intrin.h>
#include <mutex>
#include <thread>

namespace vkl {

/* ── Bookkeeping of the objects the renderer holds ─────────────────── */

std::atomic<int64_t> g_live_children{0};
static std::atomic<LiveKind *> g_kinds{nullptr};

LiveKind *RegisterKind(LiveKind *kind)
{
    LiveKind *head = g_kinds.load();
    do kind->next = head; while (!g_kinds.compare_exchange_weak(head, kind));
    return kind;
}

LiveKind *KindList() { return g_kinds.load(); }

/* ── Children ───────────────────────────────────────────────────────── */

template <class Stub> Child<Stub>::Child(Device *device) : device_(device)
{
    static_cast<ID3D11Device *>(device_)->AddRef();
    g_live_children++;
    KindOf<Stub>().count++;
}

template <class Stub> Child<Stub>::~Child()
{
    g_live_children--;
    KindOf<Stub>().count--;
    static_cast<ID3D11Device *>(device_)->Release();
}

template <class Stub> void Child<Stub>::GetDevice(ID3D11Device **out)
{
    *out = device_;
    (*out)->AddRef();
}

Buffer::~Buffer() { RetireData(device_->engine, data); }
Texture2D::~Texture2D() { RetireData(device_->engine, data); }
Texture3D::~Texture3D() { RetireData(device_->engine, data); }

VkBuffer Buffer::Handle(VkDeviceSize &offset) const
{
    if (data.dynamic || data.pooled) { offset = data.current.offset; return data.current.buffer; }
    offset = 0;
    return data.staging ? data.staging_buffer : data.buffer;
}

ResourceData *DataOf(ID3D11Resource *resource)
{
    if (!resource) return nullptr;
    if (Buffer *buffer = dynamic_cast<Buffer *>(resource)) return &buffer->data;
    if (Texture2D *texture = dynamic_cast<Texture2D *>(resource)) {
        ResourceData &data = texture->data;
        if (data.chain) data.image = data.chain->images.empty() ? VK_NULL_HANDLE : data.chain->images[data.chain->index];
        return &data;
    }
    if (Texture3D *texture = dynamic_cast<Texture3D *>(resource)) return &texture->data;
    return nullptr;
}

static void retire_view(Engine &engine, VkImageView view)
{
    if (view) engine.Retire([&engine, view] { vkDestroyImageView(engine.device, view, nullptr); });
}

ShaderResourceView::ShaderResourceView(Device *device, ID3D11Resource *resource, const D3D11_SHADER_RESOURCE_VIEW_DESC &desc)
    : View(device, resource, desc)
{
    ResourceData *data = DataOf(resource);
    if (!data || !data->image) {
        std::fprintf(stderr, "[VULKAN] shader resource view of a buffer or a staging resource is not supported\n");
        return;
    }
    FormatInfo f = data->format.depth ? data->format : Format(desc.Format);
    if (!data->format.depth && !f.format) f = data->format;
    if (data->format.depth) f.swizzle = kIdentity;
    VkImageSubresourceRange range = {ViewAspect(desc.Format, data->format), 0, VK_REMAINING_MIP_LEVELS, 0, 1};
    VkImageViewType type = VK_IMAGE_VIEW_TYPE_2D;
    auto mips = [](UINT first, UINT count, VkImageSubresourceRange &r) {
        r.baseMipLevel = first;
        r.levelCount = count == (UINT)-1 || !count ? VK_REMAINING_MIP_LEVELS : count;
    };
    switch (desc.ViewDimension) {
    case D3D11_SRV_DIMENSION_TEXTURE2D: mips(desc.Texture2D.MostDetailedMip, desc.Texture2D.MipLevels, range); break;
    case D3D11_SRV_DIMENSION_TEXTURE2DMS: range.levelCount = 1; break;
    case D3D11_SRV_DIMENSION_TEXTURE2DARRAY:
        type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        mips(desc.Texture2DArray.MostDetailedMip, desc.Texture2DArray.MipLevels, range);
        range.baseArrayLayer = desc.Texture2DArray.FirstArraySlice;
        range.layerCount = desc.Texture2DArray.ArraySize;
        break;
    case D3D11_SRV_DIMENSION_TEXTURECUBE:
        type = VK_IMAGE_VIEW_TYPE_CUBE;
        mips(desc.TextureCube.MostDetailedMip, desc.TextureCube.MipLevels, range);
        range.layerCount = 6;
        break;
    case D3D11_SRV_DIMENSION_TEXTURE3D:
        type = VK_IMAGE_VIEW_TYPE_3D;
        mips(desc.Texture3D.MostDetailedMip, desc.Texture3D.MipLevels, range);
        break;
    default:
        std::fprintf(stderr, "[VULKAN] shader resource view dimension %d not handled\n", (int)desc.ViewDimension);
        return;
    }
    view = MakeView(device->engine, data->image, type, f.format, f.swizzle, range);
}

ShaderResourceView::~ShaderResourceView() { retire_view(device_->engine, view); }

RenderTargetView::RenderTargetView(Device *device, ID3D11Resource *resource, const D3D11_RENDER_TARGET_VIEW_DESC &desc)
    : View(device, resource, desc)
{
    Rebuild();
    Texture2D *texture = dynamic_cast<Texture2D *>(resource);
    if (texture && texture->data.chain) texture->data.chain->views.push_back(this);
}

void RenderTargetView::Rebuild()
{
    for (VkImageView v : views) retire_view(device_->engine, v);
    views.clear();
    Texture2D *texture = dynamic_cast<Texture2D *>(resource_.Get());
    if (!texture) return;
    ResourceData &data = texture->data;
    FormatInfo f = Format(desc_.Format);
    if (!f.format) f = data.format;
    UINT mip = desc_.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D ? desc_.Texture2D.MipSlice : 0;
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 1, 0, 1};
    width = std::max(data.width >> mip, 1u);
    height = std::max(data.height >> mip, 1u);
    samples = data.samples;
    if (data.chain) {
        format = data.chain->format;
        for (VkImage image : data.chain->images)
            views.push_back(MakeView(device_->engine, image, VK_IMAGE_VIEW_TYPE_2D, format, kIdentity, range));
        return;
    }
    format = f.format;
    views.push_back(MakeView(device_->engine, data.image, VK_IMAGE_VIEW_TYPE_2D, f.format, kIdentity, range));
}

RenderTargetView::~RenderTargetView()
{
    Texture2D *texture = dynamic_cast<Texture2D *>(resource_.Get());
    if (texture && texture->data.chain) {
        auto &list = texture->data.chain->views;
        list.erase(std::remove(list.begin(), list.end(), this), list.end());
    }
    for (VkImageView v : views) retire_view(device_->engine, v);
}

VkImageView RenderTargetView::Handle()
{
    if (views.size() > 1) {
        Texture2D *texture = static_cast<Texture2D *>(static_cast<ID3D11Texture2D *>(resource_.Get()));
        if (texture->data.chain) return views[std::min<size_t>(texture->data.chain->index, views.size() - 1)];
    }
    return views.empty() ? VK_NULL_HANDLE : views[0];
}

DepthStencilView::DepthStencilView(Device *device, ID3D11Resource *resource, const D3D11_DEPTH_STENCIL_VIEW_DESC &desc)
    : View(device, resource, desc)
{
    ResourceData *data = DataOf(resource);
    if (!data || !data->image) return;
    UINT mip = desc.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2D ? desc.Texture2D.MipSlice : 0;
    format = data->format.format;
    stencil = data->format.stencil;
    width = std::max(data->width >> mip, 1u);
    height = std::max(data->height >> mip, 1u);
    samples = data->samples;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_DEPTH_BIT | (stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    view = MakeView(device->engine, data->image, VK_IMAGE_VIEW_TYPE_2D, format, kIdentity, {aspect, mip, 1, 0, 1});
}

DepthStencilView::~DepthStencilView() { retire_view(device_->engine, view); }

static VkSamplerAddressMode address_mode(D3D11_TEXTURE_ADDRESS_MODE mode)
{
    switch (mode) {
    case D3D11_TEXTURE_ADDRESS_WRAP: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case D3D11_TEXTURE_ADDRESS_MIRROR: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case D3D11_TEXTURE_ADDRESS_BORDER: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    case D3D11_TEXTURE_ADDRESS_MIRROR_ONCE: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}

SamplerState::SamplerState(Device *device, const D3D11_SAMPLER_DESC &desc) : StateObject(device, desc)
{
    Engine &engine = device->engine;
    VkSamplerCreateInfo info = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    UINT filter = (UINT)desc.Filter;
    bool anisotropic = (filter & 0x40) != 0;
    info.minFilter = (anisotropic || ((filter >> 4) & 1)) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    info.magFilter = (anisotropic || ((filter >> 2) & 1)) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    info.mipmapMode = (anisotropic || (filter & 1)) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    info.addressModeU = address_mode(desc.AddressU);
    info.addressModeV = address_mode(desc.AddressV);
    info.addressModeW = address_mode(desc.AddressW);
    info.mipLodBias = std::clamp(desc.MipLODBias, -engine.properties.limits.maxSamplerLodBias,
                                 engine.properties.limits.maxSamplerLodBias);
    info.anisotropyEnable = anisotropic && engine.max_anisotropy > 1.0f;
    info.maxAnisotropy = std::clamp((float)desc.MaxAnisotropy, 1.0f, engine.max_anisotropy);
    info.compareEnable = ((filter >> 7) & 3) == 1;
    info.compareOp = (VkCompareOp)(desc.ComparisonFunc ? desc.ComparisonFunc - 1 : 0);   /* D3D11 NEVER=1 .. ALWAYS=8 */
    info.minLod = desc.MinLOD;
    info.maxLod = desc.MaxLOD >= 1000.0f ? VK_LOD_CLAMP_NONE : desc.MaxLOD;
    const float *c = desc.BorderColor;
    VkSamplerCustomBorderColorCreateInfoEXT custom = {VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
    if (c[0] == 0 && c[1] == 0 && c[2] == 0 && c[3] == 0) info.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    else if (c[0] == 0 && c[1] == 0 && c[2] == 0 && c[3] == 1) info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    else if (c[0] == 1 && c[1] == 1 && c[2] == 1 && c[3] == 1) info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    else if (engine.custom_border) {
        info.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
        std::memcpy(custom.customBorderColor.float32, c, sizeof(float) * 4);
        custom.format = VK_FORMAT_UNDEFINED;
        info.pNext = &custom;
    } else info.borderColor = c[3] > 0.5f ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    if (vkCreateSampler(engine.device, &info, nullptr, &sampler) != VK_SUCCESS) sampler = VK_NULL_HANDLE;
}

SamplerState::~SamplerState()
{
    Engine &engine = device_->engine;
    VkSampler s = sampler;
    if (s) engine.Retire([&engine, s] { vkDestroySampler(engine.device, s, nullptr); });
}

template <class Stub> Shader<Stub>::Shader(Device *device, const void *code, SIZE_T size) : Child<Stub>(device)
{
    if (!nv2a_vulkan_is_spirv(code, size)) {
        static int reported;
        if (reported++ < 5) std::fprintf(stderr, "[VULKAN] a shader that is not SPIR-V (compiled before the layer?)\n");
        return;
    }
    entry = nv2a_spirv_entry_name(code, size);
    VkShaderModuleCreateInfo info = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    info.codeSize = size;
    info.pCode = (const uint32_t *)code;
    if (vkCreateShaderModule(device->engine.device, &info, nullptr, &module) != VK_SUCCESS) module = VK_NULL_HANDLE;
}

template <class Stub> Shader<Stub>::~Shader()
{
    Engine &engine = this->device_->engine;
    VkShaderModule m = module;
    if (m) engine.Retire([&engine, m] { vkDestroyShaderModule(engine.device, m, nullptr); });
}

ComputeShader::~ComputeShader()
{
    Engine &engine = device_->engine;
    VkPipeline p = pipeline;
    if (p) engine.Retire([&engine, p] { vkDestroyPipeline(engine.device, p, nullptr); });
}

InputLayout::InputLayout(Device *device, const D3D11_INPUT_ELEMENT_DESC *source, UINT count) : Child(device)
{
    UINT offset = 0;
    for (UINT i = 0; i < count; i++) {
        FormatInfo f = Format(source[i].Format);
        UINT at = source[i].AlignedByteOffset == D3D11_APPEND_ALIGNED_ELEMENT ? offset : source[i].AlignedByteOffset;
        offset = at + f.bytes;
        int location = nv2a_spirv_location(source[i].SemanticName, source[i].SemanticIndex);
        if (location < 0 || !f.format) {
            std::fprintf(stderr, "[VULKAN] input element %s%u (format %d) has no place\n", source[i].SemanticName,
                         source[i].SemanticIndex, (int)source[i].Format);
            continue;
        }
        attributes.push_back({(uint32_t)location, source[i].InputSlot, f.format, at});
    }
}

UINT Query::GetDataSize()
{
    switch (desc_.Query) {
    case D3D11_QUERY_EVENT: return sizeof(BOOL);
    case D3D11_QUERY_TIMESTAMP: return sizeof(UINT64);
    case D3D11_QUERY_TIMESTAMP_DISJOINT: return sizeof(D3D11_QUERY_DATA_TIMESTAMP_DISJOINT);
    case D3D11_QUERY_PIPELINE_STATISTICS: return sizeof(D3D11_QUERY_DATA_PIPELINE_STATISTICS);
    default: return 0;
    }
}

/* ── The device ─────────────────────────────────────────────────────── */

Device::Device() {}

Device::~Device()
{
    delete context;
    engine.Shutdown();
}

ULONG Device::Release()
{
    ULONG left = --refs_;
    if (!left) delete this;
    return left;
}

bool Device::Init(IDXGIAdapter1 *chosen)
{
    adapter = chosen;
    if (!adapter) {
        ComPtr<IDXGIFactory1> factory;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) factory->EnumAdapters1(0, &adapter);
    }
    if (!engine.Init(adapter.Get()) || !CreateLayouts()) return false;
    context = new Context(this);
    access.instance = engine.instance;
    access.physical = engine.physical;
    access.device = engine.device;
    access.get_instance_proc = (void *)InstanceProc();
    access.get_device_proc = (void *)vkGetDeviceProcAddr;
    access.instance_extensions = engine.instance_extensions.data();
    access.device_extensions = engine.device_extensions.data();
    access.instance_extension_count = (unsigned)engine.instance_extensions.size();
    access.device_extension_count = (unsigned)engine.device_extensions.size();
    access.self = this;
    access.begin = [](void *self, ID3D11Resource *const textures[4], Nv2aVulkanImage images[4]) -> int {
        return ((Device *)self)->DlssBegin(textures, images) ? 1 : 0;
    };
    access.list = [](void *self) -> void * { return ((Device *)self)->engine.cmd(); };
    access.end = [](void *self) { ((Device *)self)->DlssEnd(); };
    access.idle = [](void *self) { ((Device *)self)->engine.WaitIdle(); };
    direct.self = this;
    direct.reserve = [](void *self, uint32_t bytes) -> int {
        Engine &engine = ((Device *)self)->engine;
        if (bytes > engine.ring_size() / 8) return 0;
        engine.Reserve(bytes);
        return 1;
    };
    direct.allocate = [](void *self, uint32_t bytes, uint32_t align, Nv2aDirectMemory *out) -> int {
        Engine &engine = ((Device *)self)->engine;
        if (!bytes || bytes > engine.ring_size() / 8) return 0;   /* the ring's own buffer, which binds as anything */
        Upload upload = engine.Allocate(bytes, align < 16 ? 16 : align);
        if (!upload.cpu) return 0;
        *out = {upload.cpu, 0, (uint64_t)upload.buffer, upload.offset, engine.pending(), bytes};
        return 1;
    };
    direct.serial = [](void *self) -> uint64_t { return ((Device *)self)->engine.pending(); };
    direct.constants = [](void *self, uint32_t slot, uint32_t stages, const Nv2aDirectMemory *memory) {
        ((Device *)self)->context->DirectConstants(slot, stages, *memory);
    };
    direct.geometry = [](void *self, const Nv2aDirectMemory *memory, uint32_t stride, uint32_t index_at) {
        ((Device *)self)->context->DirectGeometry(*memory, stride, index_at);
    };
    return true;
}

bool Device::DlssBegin(ID3D11Resource *const textures[4], Nv2aVulkanImage images[4])
{
    for (int i = 0; i < 4; i++) {
        Texture2D *texture = dynamic_cast<Texture2D *>(textures[i]);
        if (!texture) return false;
        ResourceData &data = texture->data;
        if (!data.image || data.staging || data.chain || data.format.depth || data.samples != 1) return false;
        if (i == 3 && !(texture->desc_.BindFlags & D3D11_BIND_UNORDERED_ACCESS)) return false;
        if (!data.dlss_view)
            data.dlss_view = MakeView(engine, data.image, VK_IMAGE_VIEW_TYPE_2D, data.format.format, kIdentity,
                                       {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1});
        if (!data.dlss_view) return false;
        dlss_[i] = &data;
        images[i] = {(void *)data.dlss_view, (void *)data.image, (int)data.format.format, data.width, data.height};
    }
    context->EndRendering();
    context->FlushBarriers();
    DlssBarriers(true);
    return true;
}

void Device::DlssEnd()
{
    DlssBarriers(false);
    for (ResourceData *&data : dlss_) {
        if (data) data->use = kNone;   /* the barrier waited for everything */
        data = nullptr;
    }
    context->Restore();
}

/* The DLSS textures from GENERAL, where the layer keeps every image, to the
 * layouts NVIDIA asks for, or back. */
void Device::DlssBarriers(bool to_dlss)
{
    VkImageMemoryBarrier2 barriers[4] = {};
    for (int i = 0; i < 4; i++) {
        VkImageLayout layout = i == 3 ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barriers[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        barriers[i].srcStageMask = barriers[i].dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        barriers[i].srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        barriers[i].dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        barriers[i].oldLayout = to_dlss ? VK_IMAGE_LAYOUT_GENERAL : layout;
        barriers[i].newLayout = to_dlss ? layout : VK_IMAGE_LAYOUT_GENERAL;
        barriers[i].srcQueueFamilyIndex = barriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barriers[i].image = dlss_[i]->image;
        barriers[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    }
    VkDependencyInfo dependency = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.imageMemoryBarrierCount = 4;
    dependency.pImageMemoryBarriers = barriers;
    vkCmdPipelineBarrier2(engine.cmd(), &dependency);
}

bool Device::CreateLayouts()
{
    VkDescriptorSetLayoutBinding bindings[23] = {};
    for (uint32_t i = 0; i < 23; i++) {
        bindings[i].binding = i;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_ALL_GRAPHICS;
        bindings[i].descriptorType = i < 7 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                                   : i < 19 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER;
    }
    VkDescriptorSetLayoutCreateInfo set = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    set.bindingCount = 23;
    set.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(engine.device, &set, nullptr, &graphics_set) != VK_SUCCESS) return false;
    VkDescriptorSetLayoutBinding compute[3] = {};
    for (uint32_t i = 0; i < 3; i++) {
        compute[i].binding = i;
        compute[i].descriptorCount = 1;
        compute[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        compute[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    }
    set.bindingCount = 3;
    set.pBindings = compute;
    if (vkCreateDescriptorSetLayout(engine.device, &set, nullptr, &compute_set) != VK_SUCCESS) return false;
    VkPipelineLayoutCreateInfo layout = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.setLayoutCount = 1;
    layout.pSetLayouts = &graphics_set;
    if (vkCreatePipelineLayout(engine.device, &layout, nullptr, &graphics_layout) != VK_SUCCESS) return false;
    layout.pSetLayouts = &compute_set;
    return vkCreatePipelineLayout(engine.device, &layout, nullptr, &compute_layout) == VK_SUCCESS;
}

HRESULT Device::QueryInterface(REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    if (iid == __uuidof(IUnknown) || iid == __uuidof(ID3D11Device) || iid == __uuidof(INv2aVulkanDevice))
        *out = static_cast<ID3D11Device *>(this);
    else if (iid == __uuidof(IDXGIObject) || iid == __uuidof(IDXGIDevice) || iid == __uuidof(IDXGIDevice1))
        *out = static_cast<IDXGIDevice1 *>(this);
    else { *out = nullptr; return E_NOINTERFACE; }
    AddRef();
    return S_OK;
}

HRESULT Device::GetAdapter(IDXGIAdapter **out)
{
    if (!adapter) return E_FAIL;
    *out = adapter.Get();
    (*out)->AddRef();
    return S_OK;
}

HRESULT Device::GetParent(REFIID iid, void **out)
{
    return adapter ? adapter->QueryInterface(iid, out) : E_FAIL;
}

HRESULT Device::GetDeviceRemovedReason() { return engine.lost ? DXGI_ERROR_DEVICE_REMOVED : S_OK; }

void Device::GetImmediateContext(ID3D11DeviceContext **out)
{
    *out = ContextInterface(context);
    (*out)->AddRef();
}

HRESULT Device::CheckMultisampleQualityLevels(DXGI_FORMAT format, UINT samples, UINT *levels)
{
    FormatInfo f = Format(format, true);
    VkSampleCountFlags counts = f.depth ? engine.properties.limits.framebufferDepthSampleCounts
                                        : engine.properties.limits.framebufferColorSampleCounts;
    *levels = (samples & (samples - 1)) == 0 && (counts & samples) ? 1 : 0;
    return S_OK;
}

HRESULT Device::CheckFeatureSupport(D3D11_FEATURE feature, void *data, UINT size)
{
    if (feature == D3D11_FEATURE_D3D11_OPTIONS && size == sizeof(D3D11_FEATURE_DATA_D3D11_OPTIONS)) {
        D3D11_FEATURE_DATA_D3D11_OPTIONS *options = (D3D11_FEATURE_DATA_D3D11_OPTIONS *)data;
        std::memset(options, 0, sizeof *options);
        options->ConstantBufferOffsetting = TRUE;
        options->ConstantBufferPartialUpdate = TRUE;
        options->MapNoOverwriteOnDynamicConstantBuffer = TRUE;
        options->MapNoOverwriteOnDynamicBufferSRV = TRUE;
        return S_OK;
    }
    return E_NOTIMPL;
}

HRESULT Device::CheckFormatSupport(DXGI_FORMAT format, UINT *support)
{
    FormatInfo f = Format(format);
    if (!f.format) { *support = 0; return E_FAIL; }
    VkFormatProperties p = {};
    vkGetPhysicalDeviceFormatProperties(engine.physical, f.format, &p);
    UINT bits = 0;
    VkFormatFeatureFlags o = p.optimalTilingFeatures;
    if (o & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)
        bits |= D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_TEXTURE3D | D3D11_FORMAT_SUPPORT_TEXTURECUBE |
                D3D11_FORMAT_SUPPORT_SHADER_SAMPLE | D3D11_FORMAT_SUPPORT_SHADER_LOAD | D3D11_FORMAT_SUPPORT_MIP;
    if (o & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)
        bits |= D3D11_FORMAT_SUPPORT_RENDER_TARGET | D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET |
                D3D11_FORMAT_SUPPORT_MULTISAMPLE_RESOLVE;
    if (o & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) bits |= D3D11_FORMAT_SUPPORT_BLENDABLE;
    if (o & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) bits |= D3D11_FORMAT_SUPPORT_DEPTH_STENCIL;
    if (p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) bits |= D3D11_FORMAT_SUPPORT_IA_VERTEX_BUFFER;
    if (format == DXGI_FORMAT_R16_UINT || format == DXGI_FORMAT_R32_UINT) bits |= D3D11_FORMAT_SUPPORT_IA_INDEX_BUFFER;
    bits |= D3D11_FORMAT_SUPPORT_CPU_LOCKABLE;
    *support = bits;
    return S_OK;
}

HRESULT Device::CreateImage(ResourceData &data, VkImageType type, DXGI_FORMAT dxgi, UINT width, UINT height, UINT depth,
                            UINT mips, UINT layers, UINT samples, UINT bind, UINT misc, D3D11_USAGE usage,
                            UINT cpu_access, const D3D11_SUBRESOURCE_DATA *initial)
{
    static_assert(sizeof(ImageInit) == sizeof(D3D11_SUBRESOURCE_DATA), "ImageInit is D3D11_SUBRESOURCE_DATA's layout");
    UINT flags = 0;
    if (bind & D3D11_BIND_DEPTH_STENCIL) flags |= kImageDepthBound;
    if (bind & D3D11_BIND_RENDER_TARGET) flags |= kImageRenderTarget;
    if (bind & D3D11_BIND_UNORDERED_ACCESS) flags |= kImageStorage;
    if (misc & D3D11_RESOURCE_MISC_TEXTURECUBE) flags |= kImageCube;
    if (usage == D3D11_USAGE_STAGING) flags |= kImageStaging;
    if (cpu_access & D3D11_CPU_ACCESS_READ) flags |= kImageReadback;
    if (usage == D3D11_USAGE_DYNAMIC) flags |= kImageDynamic;
    return vkl::CreateImage(engine, data, type, dxgi, width, height, depth, mips, layers, samples, flags,
                            (const ImageInit *)initial);
}

HRESULT Device::CreateBuffer(const D3D11_BUFFER_DESC *desc, const D3D11_SUBRESOURCE_DATA *initial, ID3D11Buffer **out)
{
    if (!out) return S_FALSE;
    Buffer *buffer = new Buffer(this, *desc);
    ResourceData &data = buffer->data;
    VkDeviceSize bytes = desc->ByteWidth;
    if (desc->BindFlags & D3D11_BIND_CONSTANT_BUFFER) bytes = (bytes + 255) & ~255ull;
    data.bytes = bytes;
    static const bool pool = [] {
        const char *text = std::getenv("RECOMP_VULKAN_POOL");
        return !text || *text != '0';
    }();
    const UINT poolable = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER | D3D11_BIND_CONSTANT_BUFFER;
    if (pool && desc->Usage == D3D11_USAGE_IMMUTABLE && initial && initial->pSysMem && bytes <= Engine::kPoolLargest &&
        !(desc->BindFlags & ~poolable) && !desc->MiscFlags && engine.AllocatePooled(bytes, data.pool_slot, data.current)) {
        data.pooled = true;
        Upload up = engine.Allocate(desc->ByteWidth);
        std::memcpy(up.cpu, initial->pSysMem, desc->ByteWidth);
        VkBufferCopy region = {up.offset, data.current.offset, desc->ByteWidth};
        vkCmdCopyBuffer(engine.InitCmd(), up.buffer, data.current.buffer, 1, &region);
        *out = buffer;
        return S_OK;
    }
    const VkBufferUsageFlags all = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                   VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                   VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    HRESULT result = S_OK;
    if (desc->Usage == D3D11_USAGE_STAGING) {
        data.staging = true;
        data.readback = (desc->CPUAccessFlags & D3D11_CPU_ACCESS_READ) != 0;
        if (!engine.CreateBuffer(bytes, all, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                 data.readback ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT : 0, data.staging_buffer,
                                 data.staging_memory))
            result = E_OUTOFMEMORY;
        else {
            Footprint fp;
            fp.pitch = fp.row_bytes = (UINT)bytes;
            fp.rows = 1;
            data.footprints.push_back(fp);
            if (initial) std::memcpy(data.staging_memory.cpu, initial->pSysMem, desc->ByteWidth);
        }
    } else if (desc->Usage == D3D11_USAGE_DYNAMIC) {
        data.dynamic = true;
        if (!RenameDynamic(engine, data)) result = E_OUTOFMEMORY;
        else if (initial) std::memcpy(data.current.cpu, initial->pSysMem, desc->ByteWidth);
    } else if (!engine.CreateBuffer(bytes, all, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, data.buffer, data.memory)) {
        result = E_OUTOFMEMORY;
    } else if (initial) {
        Upload up = engine.Allocate(desc->ByteWidth);
        std::memcpy(up.cpu, initial->pSysMem, desc->ByteWidth);
        VkBufferCopy region = {up.offset, 0, desc->ByteWidth};
        vkCmdCopyBuffer(engine.InitCmd(), up.buffer, data.buffer, 1, &region);
    }
    if (FAILED(result)) { buffer->Release(); *out = nullptr; return result; }
    *out = buffer;
    return S_OK;
}

HRESULT Device::CreateTexture2D(const D3D11_TEXTURE2D_DESC *desc, const D3D11_SUBRESOURCE_DATA *initial,
                                ID3D11Texture2D **out)
{
    if (!out) return S_FALSE;
    Texture2D *texture = new Texture2D(this, *desc);
    UINT mips = desc->MipLevels;
    if (!mips) {
        UINT size = std::max(desc->Width, desc->Height);
        for (mips = 1; size > 1; size >>= 1) mips++;
        texture->desc_.MipLevels = mips;
    }
    HRESULT result = CreateImage(texture->data, VK_IMAGE_TYPE_2D, desc->Format, desc->Width, desc->Height, 1, mips,
                                 desc->ArraySize, desc->SampleDesc.Count ? desc->SampleDesc.Count : 1, desc->BindFlags,
                                 desc->MiscFlags, desc->Usage, desc->CPUAccessFlags, initial);
    if (FAILED(result)) { texture->Release(); *out = nullptr; return result; }
    *out = texture;
    return S_OK;
}

HRESULT Device::CreateTexture3D(const D3D11_TEXTURE3D_DESC *desc, const D3D11_SUBRESOURCE_DATA *initial,
                                ID3D11Texture3D **out)
{
    if (!out) return S_FALSE;
    Texture3D *texture = new Texture3D(this, *desc);
    HRESULT result = CreateImage(texture->data, VK_IMAGE_TYPE_3D, desc->Format, desc->Width, desc->Height, desc->Depth,
                                 desc->MipLevels ? desc->MipLevels : 1, 1, 1, desc->BindFlags, desc->MiscFlags,
                                 desc->Usage, desc->CPUAccessFlags, initial);
    if (FAILED(result)) { texture->Release(); *out = nullptr; return result; }
    *out = texture;
    return S_OK;
}

HRESULT Device::CreateShaderResourceView(ID3D11Resource *resource, const D3D11_SHADER_RESOURCE_VIEW_DESC *desc,
                                         ID3D11ShaderResourceView **out)
{
    if (!resource) return E_INVALIDARG;
    D3D11_SHADER_RESOURCE_VIEW_DESC d = {};
    if (desc) d = *desc;
    else {
        D3D11_RESOURCE_DIMENSION type;
        resource->GetType(&type);
        if (type == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
            D3D11_TEXTURE2D_DESC t;
            static_cast<ID3D11Texture2D *>(resource)->GetDesc(&t);
            d.Format = t.Format;
            if (t.SampleDesc.Count > 1) d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
            else if (t.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) {
                d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
                d.TextureCube.MipLevels = t.MipLevels;
            } else { d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; d.Texture2D.MipLevels = t.MipLevels; }
        } else if (type == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
            D3D11_TEXTURE3D_DESC t;
            static_cast<ID3D11Texture3D *>(resource)->GetDesc(&t);
            d.Format = t.Format; d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D; d.Texture3D.MipLevels = t.MipLevels;
        } else return E_INVALIDARG;
    }
    if (!out) return S_FALSE;
    *out = new ShaderResourceView(this, resource, d);
    return S_OK;
}

HRESULT Device::CreateUnorderedAccessView(ID3D11Resource *resource, const D3D11_UNORDERED_ACCESS_VIEW_DESC *desc,
                                          ID3D11UnorderedAccessView **out)
{
    if (!resource || !desc || desc->ViewDimension != D3D11_UAV_DIMENSION_BUFFER) return E_NOTIMPL;
    *out = new UnorderedAccessView(this, resource, *desc);
    return S_OK;
}

HRESULT Device::CreateRenderTargetView(ID3D11Resource *resource, const D3D11_RENDER_TARGET_VIEW_DESC *desc,
                                       ID3D11RenderTargetView **out)
{
    if (!resource) return E_INVALIDARG;
    D3D11_RENDER_TARGET_VIEW_DESC d = {};
    if (desc) d = *desc;
    else {
        D3D11_TEXTURE2D_DESC t;
        static_cast<ID3D11Texture2D *>(resource)->GetDesc(&t);
        d.Format = t.Format;
        d.ViewDimension = t.SampleDesc.Count > 1 ? D3D11_RTV_DIMENSION_TEXTURE2DMS : D3D11_RTV_DIMENSION_TEXTURE2D;
    }
    if (!out) return S_FALSE;
    *out = new RenderTargetView(this, resource, d);
    return S_OK;
}

HRESULT Device::CreateDepthStencilView(ID3D11Resource *resource, const D3D11_DEPTH_STENCIL_VIEW_DESC *desc,
                                       ID3D11DepthStencilView **out)
{
    if (!resource) return E_INVALIDARG;
    D3D11_DEPTH_STENCIL_VIEW_DESC d = {};
    if (desc) d = *desc;
    else {
        D3D11_TEXTURE2D_DESC t;
        static_cast<ID3D11Texture2D *>(resource)->GetDesc(&t);
        d.Format = t.Format;
        d.ViewDimension = t.SampleDesc.Count > 1 ? D3D11_DSV_DIMENSION_TEXTURE2DMS : D3D11_DSV_DIMENSION_TEXTURE2D;
    }
    if (!out) return S_FALSE;
    *out = new DepthStencilView(this, resource, d);
    return S_OK;
}

HRESULT Device::CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC *elements, UINT count, const void *, SIZE_T,
                                  ID3D11InputLayout **out)
{
    if (!out) return S_FALSE;
    *out = new InputLayout(this, elements, count);
    return S_OK;
}

#define CREATE_SHADER(Method, Interface, Class)                                                          \
    HRESULT Device::Method(const void *code, SIZE_T size, ID3D11ClassLinkage *, Interface **out)        \
    {                                                                                                    \
        if (!code || !size) return E_INVALIDARG;                                                         \
        if (!out) return S_FALSE;                                                                        \
        Class *made = new Class(this, code, size);                                                       \
        if (!made->module) { made->Release(); *out = nullptr; return E_INVALIDARG; }                     \
        *out = made;                                                                                     \
        return S_OK;                                                                                     \
    }
CREATE_SHADER(CreateVertexShader, ID3D11VertexShader, VertexShader)
CREATE_SHADER(CreatePixelShader, ID3D11PixelShader, PixelShader)
CREATE_SHADER(CreateGeometryShader, ID3D11GeometryShader, GeometryShader)
CREATE_SHADER(CreateComputeShader, ID3D11ComputeShader, ComputeShader)
#undef CREATE_SHADER

HRESULT Device::CreateBlendState(const D3D11_BLEND_DESC *desc, ID3D11BlendState **out)
{
    if (!out) return S_FALSE;
    *out = new BlendState(this, *desc);
    return S_OK;
}

HRESULT Device::CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC *desc, ID3D11DepthStencilState **out)
{
    if (!out) return S_FALSE;
    *out = new DepthStencilState(this, *desc);
    return S_OK;
}

HRESULT Device::CreateRasterizerState(const D3D11_RASTERIZER_DESC *desc, ID3D11RasterizerState **out)
{
    if (!out) return S_FALSE;
    *out = new RasterizerState(this, *desc);
    return S_OK;
}

HRESULT Device::CreateSamplerState(const D3D11_SAMPLER_DESC *desc, ID3D11SamplerState **out)
{
    if (!out) return S_FALSE;
    *out = new SamplerState(this, *desc);
    return S_OK;
}

HRESULT Device::CreateQuery(const D3D11_QUERY_DESC *desc, ID3D11Query **out)
{
    if (!out) return S_FALSE;
    *out = new Query(this, *desc);
    return S_OK;
}

template class Child<StubID3D11Buffer>;
template class Child<StubID3D11Texture2D>;
template class Child<StubID3D11Texture3D>;
template class Child<StubID3D11ShaderResourceView>;
template class Child<StubID3D11RenderTargetView>;
template class Child<StubID3D11DepthStencilView>;
template class Child<StubID3D11UnorderedAccessView>;
template class Child<StubID3D11BlendState>;
template class Child<StubID3D11DepthStencilState>;
template class Child<StubID3D11RasterizerState>;
template class Child<StubID3D11SamplerState>;
template class Child<StubID3D11VertexShader>;
template class Child<StubID3D11PixelShader>;
template class Child<StubID3D11GeometryShader>;
template class Child<StubID3D11ComputeShader>;
template class Child<StubID3D11InputLayout>;
template class Child<StubID3D11Query>;
template class Shader<StubID3D11VertexShader>;
template class Shader<StubID3D11PixelShader>;
template class Shader<StubID3D11GeometryShader>;
template class Shader<StubID3D11ComputeShader>;

}  // namespace vkl

/* ── The C entry points ─────────────────────────────────────────────── */

HRESULT nv2a_vulkan_create_device(IDXGIAdapter1 *adapter, ID3D11Device **device, ID3D11DeviceContext **context)
{
    if (!nv2a_vulkan_compiler_present()) return E_FAIL;
    vkl::WarmPresentation(adapter);
    vkl::Device *created = new vkl::Device();
    if (!created->Init(adapter)) {
        static_cast<ID3D11Device *>(created)->Release();
        return E_FAIL;
    }
    *device = created;
    created->GetImmediateContext(context);
    return S_OK;
}

vkl::Device *nv2a_vulkan_device(ID3D11Device *device)
{
    IUnknown *ours = nullptr;
    if (!device || FAILED(device->QueryInterface(__uuidof(INv2aVulkanDevice), (void **)&ours))) return nullptr;
    ours->Release();
    return static_cast<vkl::Device *>(device);
}

bool nv2a_vulkan_is_device(ID3D11Device *device) { return nv2a_vulkan_device(device) != nullptr; }

const Nv2aVulkanAccess *nv2a_vulkan_access(ID3D11Device *device)
{
    vkl::Device *ours = nv2a_vulkan_device(device);
    return ours ? &ours->access : nullptr;
}

void nv2a_vulkan_background_pipelines(ID3D11Device *device, int on)
{
    if (vkl::Device *ours = nv2a_vulkan_device(device)) ours->context->BackgroundPipelines(on != 0);
}

const Nv2aDirect *nv2a_vulkan_direct(ID3D11Device *device)
{
    vkl::Device *ours = nv2a_vulkan_device(device);
    return ours ? &ours->direct : nullptr;
}
