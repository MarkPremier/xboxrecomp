/* nv2a_gfx_d3d11.cpp -- nv2a_gfx.h on Direct3D 11.
 *
 * A thin backend: each call is the Direct3D 11 call it names. State objects
 * are made once per description and kept; per-draw memory comes from three
 * dynamic buffers (vertices, indices, constants) filled with NO_OVERWRITE
 * and started over with DISCARD, mapped while uploads are taken and unmapped
 * before anything else reaches the context. Fences and timers are queries. */
#include "nv2a_gfx_d3d11.h"
#include <d3d11_1.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "d3d12/nv2a_d3d12.h"
#include "vulkan/nv2a_vulkan.h"

using Microsoft::WRL::ComPtr;

namespace gfx {
namespace {

/* ---- formats ------------------------------------------------------------- */

/* The resource's format: a depth format is typeless (its depth and sample
 * views give the type), so that copies between depth, sampled and staging
 * textures of one format are always allowed. */
DXGI_FORMAT resource_format(Format format, uint32_t usage)
{
    bool typeless = usage != 0;   /* 0: the typed colour format itself (views) */
    switch (format) {
    case Format::BGRA8: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case Format::RGBA8: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case Format::RGBA8_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case Format::R16: return DXGI_FORMAT_R16_UNORM;
    case Format::R32F: return DXGI_FORMAT_R32_FLOAT;
    case Format::R32U: return DXGI_FORMAT_R32_UINT;
    case Format::RG16F: return DXGI_FORMAT_R16G16_FLOAT;
    case Format::RGBA16F: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case Format::RGBA32F: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case Format::BC1: return DXGI_FORMAT_BC1_UNORM;
    case Format::BC2: return DXGI_FORMAT_BC2_UNORM;
    case Format::BC3: return DXGI_FORMAT_BC3_UNORM;
    case Format::D16: return typeless ? DXGI_FORMAT_R16_TYPELESS : DXGI_FORMAT_D16_UNORM;
    case Format::D24S8: return typeless ? DXGI_FORMAT_R24G8_TYPELESS : DXGI_FORMAT_D24_UNORM_S8_UINT;
    case Format::D32F: return typeless ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_D32_FLOAT;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

DXGI_FORMAT view_format(Format format)
{
    switch (format) {
    case Format::D16: return DXGI_FORMAT_R16_UNORM;
    case Format::D24S8: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case Format::D32F: return DXGI_FORMAT_R32_FLOAT;
    default: return resource_format(format, 0);   /* colour formats are typed either way */
    }
}

DXGI_FORMAT depth_format(Format format)
{
    switch (format) {
    case Format::D16: return DXGI_FORMAT_D16_UNORM;
    case Format::D24S8: return DXGI_FORMAT_D24_UNORM_S8_UINT;
    case Format::D32F: return DXGI_FORMAT_D32_FLOAT;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

Format from_dxgi(DXGI_FORMAT format)
{
    switch (format) {
    case DXGI_FORMAT_B8G8R8A8_UNORM: return Format::BGRA8;
    case DXGI_FORMAT_R8G8B8A8_UNORM: return Format::RGBA8;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return Format::RGBA8_SRGB;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return Format::RGBA16F;
    default: return Format::Unknown;
    }
}

/* ---- objects ------------------------------------------------------------- */

class D11Texture final : public Texture {
public:
    explicit D11Texture(const TextureDesc &desc) { desc_ = desc; }
    ComPtr<ID3D11Resource> resource;
    ComPtr<ID3D11ShaderResourceView> view;
    ComPtr<ID3D11RenderTargetView> target;
    ComPtr<ID3D11DepthStencilView> depth;
};

class D11Buffer final : public Buffer {
public:
    explicit D11Buffer(const BufferDesc &desc) { desc_ = desc; }
    ComPtr<ID3D11Buffer> buffer;
    ComPtr<ID3D11UnorderedAccessView> storage;
};

class D11Sampler final : public Sampler {
public:
    ComPtr<ID3D11SamplerState> state;
};

class D11Shader final : public Shader {
public:
    explicit D11Shader(Stage stage) { stage_ = stage; }
    ComPtr<ID3D11PixelShader> pixel;
    ComPtr<ID3D11GeometryShader> geometry;
    ComPtr<ID3D11ComputeShader> compute;
};

class D11VertexInput final : public VertexInput {
public:
    ComPtr<ID3D11VertexShader> shader;
    ComPtr<ID3D11InputLayout> layout;
};

D11Texture *of(Texture *texture) { return static_cast<D11Texture *>(texture); }
D11Buffer *of(Buffer *buffer) { return static_cast<D11Buffer *>(buffer); }

bool make_views(ID3D11Device *device, D11Texture &texture)
{
    const TextureDesc &desc = texture.desc();
    bool multisampled = desc.samples > 1;
    if (desc.usage & Sampled) {
        D3D11_SHADER_RESOURCE_VIEW_DESC view = {};
        view.Format = view_format(desc.format);
        if (desc.type == TextureType::Volume) {
            view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
            view.Texture3D.MipLevels = desc.mips;
        } else if (desc.type == TextureType::Cube) {
            view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
            view.TextureCube.MipLevels = desc.mips;
        } else if (multisampled) {
            view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
        } else {
            view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            view.Texture2D.MipLevels = desc.mips;
        }
        if (FAILED(device->CreateShaderResourceView(texture.resource.Get(), &view, &texture.view))) return false;
    }
    if (desc.usage & RenderTarget) {
        D3D11_RENDER_TARGET_VIEW_DESC view = {};
        view.Format = resource_format(desc.format, 0);
        view.ViewDimension = multisampled ? D3D11_RTV_DIMENSION_TEXTURE2DMS : D3D11_RTV_DIMENSION_TEXTURE2D;
        if (FAILED(device->CreateRenderTargetView(texture.resource.Get(), &view, &texture.target))) return false;
    }
    if (desc.usage & DepthStencil) {
        D3D11_DEPTH_STENCIL_VIEW_DESC view = {};
        view.Format = depth_format(desc.format);
        view.ViewDimension = multisampled ? D3D11_DSV_DIMENSION_TEXTURE2DMS : D3D11_DSV_DIMENSION_TEXTURE2D;
        if (FAILED(device->CreateDepthStencilView(texture.resource.Get(), &view, &texture.depth))) return false;
    }
    return true;
}

/* ---- state descriptions to Direct3D 11 ----------------------------------- */

D3D11_BLEND blend_of(Blend blend)
{
    static const D3D11_BLEND table[] = {
        D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_SRC_COLOR, D3D11_BLEND_INV_SRC_COLOR,
        D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_DEST_ALPHA, D3D11_BLEND_INV_DEST_ALPHA,
        D3D11_BLEND_DEST_COLOR, D3D11_BLEND_INV_DEST_COLOR, D3D11_BLEND_SRC_ALPHA_SAT, D3D11_BLEND_BLEND_FACTOR,
        D3D11_BLEND_INV_BLEND_FACTOR,
    };
    return table[(int)blend];
}

D3D11_BLEND_OP blend_op_of(BlendOp op)
{
    static const D3D11_BLEND_OP table[] = {
        D3D11_BLEND_OP_ADD, D3D11_BLEND_OP_SUBTRACT, D3D11_BLEND_OP_REV_SUBTRACT, D3D11_BLEND_OP_MIN, D3D11_BLEND_OP_MAX,
    };
    return table[(int)op];
}

D3D11_COMPARISON_FUNC compare_of(Compare compare)
{
    return (D3D11_COMPARISON_FUNC)((int)compare + 1);   /* NEVER = 1 .. ALWAYS = 8 */
}

D3D11_STENCIL_OP stencil_of(StencilOp op)
{
    return (D3D11_STENCIL_OP)((int)op + 1);   /* KEEP = 1 .. DECR = 8 */
}

D3D11_TEXTURE_ADDRESS_MODE address_of(Address address)
{
    return (D3D11_TEXTURE_ADDRESS_MODE)((int)address + 1);   /* WRAP = 1 .. MIRROR_ONCE = 5 */
}

/* A description's bytes as a map key (each is built field by field, so the
 * padding is never part of it). */
template <class... T> std::string key_of(const T &...fields)
{
    std::string key;
    (key.append((const char *)&fields, sizeof fields), ...);
    return key;
}

std::string blend_key(const BlendDesc &d)
{
    return key_of(d.alpha_to_coverage, d.enable, d.source, d.destination, d.operation, d.source_alpha,
                  d.destination_alpha, d.operation_alpha, d.write_mask);
}

std::string raster_key(const RasterDesc &d)
{
    return key_of(d.cull, d.front_counter_clockwise, d.wireframe, d.depth_clip, d.scissor, d.multisample,
                  d.line_antialias, d.depth_bias, d.slope_scaled_depth_bias, d.depth_bias_clamp);
}

std::string depth_key(const DepthDesc &d)
{
    return key_of(d.depth_enable, d.depth_write, d.depth_compare, d.stencil_enable, d.stencil_read_mask,
                  d.stencil_write_mask, d.front.fail, d.front.depth_fail, d.front.pass, d.front.compare,
                  d.back.fail, d.back.depth_fail, d.back.pass, d.back.compare);
}

/* ---- the context --------------------------------------------------------- */

class D11Context final : public Context {
public:
    D11Context(ID3D11Device *device, ID3D11DeviceContext *context) : device_(device), context_(context)
    {
        if (SUCCEEDED(context_.As(&context1_))) {
            D3D11_FEATURE_DATA_D3D11_OPTIONS options = {};
            if (FAILED(device_->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &options, sizeof options)) ||
                    !options.ConstantBufferOffsetting)
                context1_.Reset();
            else
                constants_no_overwrite_ = options.MapNoOverwriteOnDynamicConstantBuffer != FALSE;
        }
        rings_[0].bind = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER;   /* set_geometry: both in one */
        rings_[1].bind = D3D11_BIND_INDEX_BUFFER;
        rings_[2].bind = D3D11_BIND_CONSTANT_BUFFER;
    }

    bool constant_offsets() const { return context1_ != nullptr; }
    bool constants_appended() const { return constants_no_overwrite_; }

    void set_targets(Texture *color, Texture *depth) override
    {
        before_gpu();
        ID3D11RenderTargetView *target = color ? of(color)->target.Get() : nullptr;
        context_->OMSetRenderTargets(target ? 1 : 0, target ? &target : nullptr, depth ? of(depth)->depth.Get() : nullptr);
    }

    void set_targets(Texture *const *colors, uint32_t count, Texture *depth) override
    {
        before_gpu();
        ID3D11RenderTargetView *targets[8] = {};
        count = std::min<uint32_t>(count, 8);
        for (uint32_t i = 0; i < count; i++) targets[i] = colors[i] ? of(colors[i])->target.Get() : nullptr;
        context_->OMSetRenderTargets(count, targets, depth ? of(depth)->depth.Get() : nullptr);
    }

    void set_viewport(const Viewport &v) override
    {
        D3D11_VIEWPORT viewport = {v.x, v.y, v.width, v.height, v.min_depth, v.max_depth};
        context_->RSSetViewports(1, &viewport);
    }

    void set_scissor(const Rect &r) override
    {
        D3D11_RECT rect = {r.left, r.top, r.right, r.bottom};
        context_->RSSetScissorRects(1, &rect);
    }

    void set_input(VertexInput *input) override
    {
        auto *in = static_cast<D11VertexInput *>(input);
        context_->IASetInputLayout(in ? in->layout.Get() : nullptr);
        context_->VSSetShader(in ? in->shader.Get() : nullptr, nullptr, 0);
    }

    void set_shader(Stage stage, Shader *shader) override
    {
        auto *s = static_cast<D11Shader *>(shader);
        switch (stage) {
        case Stage::Geometry: context_->GSSetShader(s ? s->geometry.Get() : nullptr, nullptr, 0); break;
        case Stage::Pixel: context_->PSSetShader(s ? s->pixel.Get() : nullptr, nullptr, 0); break;
        case Stage::Compute: context_->CSSetShader(s ? s->compute.Get() : nullptr, nullptr, 0); break;
        default: break;
        }
    }

    void set_topology(Topology topology) override
    {
        static const D3D11_PRIMITIVE_TOPOLOGY table[] = {
            D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST, D3D11_PRIMITIVE_TOPOLOGY_LINELIST, D3D11_PRIMITIVE_TOPOLOGY_POINTLIST,
        };
        context_->IASetPrimitiveTopology(table[(int)topology]);
    }

    void set_blend(const BlendDesc &blend, const float factor[4]) override
    {
        static const float ones[4] = {1, 1, 1, 1};
        context_->OMSetBlendState(blend_state(blend), factor ? factor : ones, UINT_MAX);
    }

    void set_raster(const RasterDesc &raster) override { context_->RSSetState(raster_state(raster)); }

    void set_depth(const DepthDesc &depth, uint32_t reference) override
    {
        context_->OMSetDepthStencilState(depth_state(depth), reference);
    }

    void set_textures(uint32_t first, uint32_t count, Texture *const *textures) override
    {
        ID3D11ShaderResourceView *views[16] = {};
        count = std::min<uint32_t>(count, 16);
        for (uint32_t i = 0; i < count; i++) views[i] = textures && textures[i] ? of(textures[i])->view.Get() : nullptr;
        context_->PSSetShaderResources(first, count, views);
    }

    void set_samplers(uint32_t first, uint32_t count, Sampler *const *samplers) override
    {
        ID3D11SamplerState *states[16] = {};
        count = std::min<uint32_t>(count, 16);
        for (uint32_t i = 0; i < count; i++)
            states[i] = samplers && samplers[i] ? static_cast<D11Sampler *>(samplers[i])->state.Get() : nullptr;
        context_->PSSetSamplers(first, count, states);
    }

    void set_constants(uint32_t stages, uint32_t slot, Buffer *buffer) override
    {
        ID3D11Buffer *b = buffer ? of(buffer)->buffer.Get() : nullptr;
        if (stages & VertexStage) context_->VSSetConstantBuffers(slot, 1, &b);
        if (stages & GeometryStage) context_->GSSetConstantBuffers(slot, 1, &b);
        if (stages & PixelStage) context_->PSSetConstantBuffers(slot, 1, &b);
        if (stages & ComputeStage) context_->CSSetConstantBuffers(slot, 1, &b);
    }

    void set_constants(uint32_t stages, uint32_t slot, const Upload &memory) override
    {
        if (is_direct(memory)) {
            Nv2aDirectMemory place = direct_memory(memory);
            direct_->constants(direct_->self, slot, ((stages & VertexStage) ? 1u : 0u) | ((stages & PixelStage) ? 2u : 0u) |
                                                    ((stages & GeometryStage) ? 4u : 0u), &place);
            return;
        }
        ID3D11Buffer *b = (ID3D11Buffer *)memory.buffer;
        if (!context1_) {   /* no offsets: the whole buffer, mapped with DISCARD for each upload */
            set_constants_whole(stages, slot, b);
            return;
        }
        UINT first = memory.offset / 16, count = ((memory.size + 255u) & ~255u) / 16;
        if (stages & VertexStage) context1_->VSSetConstantBuffers1(slot, 1, &b, &first, &count);
        if (stages & GeometryStage) context1_->GSSetConstantBuffers1(slot, 1, &b, &first, &count);
        if (stages & PixelStage) context1_->PSSetConstantBuffers1(slot, 1, &b, &first, &count);
        if (stages & ComputeStage) context1_->CSSetConstantBuffers1(slot, 1, &b, &first, &count);
    }

    void set_vertices(Buffer *buffer, uint32_t stride, uint32_t offset) override
    {
        ID3D11Buffer *b = buffer ? of(buffer)->buffer.Get() : nullptr;
        UINT s = stride, o = offset;
        context_->IASetVertexBuffers(0, 1, &b, &s, &o);
    }

    void set_indices(Buffer *buffer, uint32_t offset) override
    {
        context_->IASetIndexBuffer(buffer ? of(buffer)->buffer.Get() : nullptr, DXGI_FORMAT_R32_UINT, offset);
    }

    void set_geometry(const Upload &memory, uint32_t stride, uint32_t index_offset) override
    {
        if (is_direct(memory)) {
            Nv2aDirectMemory place = direct_memory(memory);
            direct_->geometry(direct_->self, &place, stride, index_offset);
            return;
        }
        ID3D11Buffer *b = (ID3D11Buffer *)memory.buffer;
        UINT s = stride, o = memory.offset;
        context_->IASetVertexBuffers(0, 1, &b, &s, &o);
        context_->IASetIndexBuffer(index_offset == UINT32_MAX ? nullptr : b, DXGI_FORMAT_R32_UINT,
                                   index_offset == UINT32_MAX ? 0 : memory.offset + index_offset);
    }

    void draw(uint32_t vertices, uint32_t first) override
    {
        before_gpu();
        context_->Draw(vertices, first);
    }

    void draw_indexed(uint32_t indices, uint32_t first, int32_t base_vertex) override
    {
        before_gpu();
        context_->DrawIndexed(indices, first, base_vertex);
    }

    void set_storage(Buffer *buffer) override
    {
        ID3D11UnorderedAccessView *view = buffer ? of(buffer)->storage.Get() : nullptr;
        context_->CSSetUnorderedAccessViews(0, 1, &view, nullptr);
    }

    void dispatch(uint32_t x, uint32_t y, uint32_t z) override
    {
        before_gpu();
        context_->Dispatch(x, y, z);
    }

    void clear_color(Texture *target, const float rgba[4]) override
    {
        before_gpu();
        if (target && of(target)->target) context_->ClearRenderTargetView(of(target)->target.Get(), rgba);
    }

    void clear_depth(Texture *target, uint32_t flags, float depth, uint8_t stencil) override
    {
        before_gpu();
        UINT clear = ((flags & ClearDepth) ? D3D11_CLEAR_DEPTH : 0) | ((flags & ClearStencil) ? D3D11_CLEAR_STENCIL : 0);
        if (target && of(target)->depth && clear) context_->ClearDepthStencilView(of(target)->depth.Get(), clear, depth, stencil);
    }

    void copy(Texture *destination, Texture *source) override
    {
        before_gpu();
        context_->CopyResource(of(destination)->resource.Get(), of(source)->resource.Get());
    }

    void copy(Buffer *destination, Buffer *source) override
    {
        before_gpu();
        context_->CopyResource(of(destination)->buffer.Get(), of(source)->buffer.Get());
    }

    void copy_region(Texture *destination, uint32_t x, uint32_t y, uint32_t z, Texture *source, const Box *box) override
    {
        before_gpu();
        D3D11_BOX region = {};
        if (box) region = {box->left, box->top, box->front, box->right, box->bottom, box->back};
        context_->CopySubresourceRegion(of(destination)->resource.Get(), 0, x, y, z, of(source)->resource.Get(), 0,
                                        box ? &region : nullptr);
    }

    void resolve(Texture *destination, Texture *source) override
    {
        before_gpu();
        context_->ResolveSubresource(of(destination)->resource.Get(), 0, of(source)->resource.Get(), 0,
                                     resource_format(source->desc().format, 0));
    }

    void update(Texture *texture, uint32_t subresource, const Box *box, const void *data, uint32_t row_pitch,
                uint32_t depth_pitch) override
    {
        before_gpu();
        D3D11_BOX region = {};
        if (box) region = {box->left, box->top, box->front, box->right, box->bottom, box->back};
        context_->UpdateSubresource(of(texture)->resource.Get(), subresource, box ? &region : nullptr, data, row_pitch,
                                    depth_pitch);
    }

    void update(Buffer *buffer, const void *data, uint32_t) override
    {
        before_gpu();
        context_->UpdateSubresource(of(buffer)->buffer.Get(), 0, nullptr, data, 0, 0);
    }

    bool map(Texture *texture, MapMode mode, Mapped &mapped) override
    {
        before_gpu();
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (FAILED(context_->Map(of(texture)->resource.Get(), 0, map_type(mode), 0, &m))) return false;
        mapped.data = m.pData; mapped.row_pitch = m.RowPitch; mapped.depth_pitch = m.DepthPitch;
        return true;
    }

    bool map(Buffer *buffer, MapMode mode, Mapped &mapped) override
    {
        before_gpu();
        D3D11_MAPPED_SUBRESOURCE m = {};
        if (FAILED(context_->Map(of(buffer)->buffer.Get(), 0, map_type(mode), 0, &m))) return false;
        mapped.data = m.pData; mapped.row_pitch = m.RowPitch; mapped.depth_pitch = m.DepthPitch;
        return true;
    }

    void unmap(Texture *texture) override { context_->Unmap(of(texture)->resource.Get(), 0); }
    void unmap(Buffer *buffer) override { context_->Unmap(of(buffer)->buffer.Get(), 0); }

    Upload upload(UploadKind kind, uint32_t bytes, uint32_t alignment) override
    {
        if (direct_) {
            /* The layer's own upload memory, bound by place; a ring's when it has no room. */
            Nv2aDirectMemory place = {};
            if (direct_->allocate(direct_->self, bytes, std::max<uint32_t>(alignment, kind == UploadKind::Constants ? 256u : 16u),
                                  &place)) {
                Upload memory;
                memory.cpu = place.cpu;
                memory.gpu = place.gpu;
                memory.handle = place.buffer;
                memory.offset = (uint32_t)place.offset;
                memory.size = bytes;
                memory.serial = place.serial;
                memory.kind = kind;
                return memory;
            }
        }
        Ring &ring = rings_[(int)kind];
        alignment = std::max<uint32_t>(alignment, kind == UploadKind::Constants ? 256u : 4u);
        uint32_t offset = (ring.used + alignment - 1) & ~(alignment - 1);
        bool discard = !ring.buffer || offset + bytes > ring.capacity ||
                       (kind == UploadKind::Constants && !(context1_ && constants_no_overwrite_));
        if (!ring.buffer || bytes > ring.capacity) {
            if (ring.mapped) context_->Unmap(ring.buffer.Get(), 0);
            ring.mapped = nullptr;
            ring.buffer.Reset();
            ring.capacity = std::max<uint32_t>(std::max<uint32_t>(ring.capacity * 2, bytes),
                                               kind == UploadKind::Constants ? 1u << 20 : 4u << 20);
            if (kind == UploadKind::Constants && !context1_)   /* bound whole: one upload's size */
                ring.capacity = (bytes + 255u) & ~255u;
            D3D11_BUFFER_DESC desc = {};
            desc.ByteWidth = ring.capacity; desc.Usage = D3D11_USAGE_DYNAMIC; desc.BindFlags = ring.bind;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(device_->CreateBuffer(&desc, nullptr, &ring.buffer))) {
                ring.capacity = 0;
                return {};
            }
            discard = true;
        }
        if (discard) {
            if (ring.mapped) context_->Unmap(ring.buffer.Get(), 0);
            ring.mapped = nullptr;
            offset = 0;
            ring.generation++;
        }
        if (!ring.mapped) {
            D3D11_MAPPED_SUBRESOURCE m = {};
            if (FAILED(context_->Map(ring.buffer.Get(), 0, discard ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE,
                                     0, &m)))
                return {};
            ring.mapped = (uint8_t *)m.pData;
            mapped_rings_ = true;
        }
        ring.used = offset + bytes;
        Upload memory;
        memory.cpu = ring.mapped + offset;
        memory.buffer = ring.buffer.Get();
        memory.offset = offset;
        memory.size = bytes;
        memory.serial = direct_ ? UINT64_MAX : ring.generation;   /* beside direct memory: never reused */
        memory.kind = kind;
        return memory;
    }

    bool reserve(uint32_t bytes) override { return !direct_ || direct_->reserve(direct_->self, bytes); }
    uint64_t serial(UploadKind kind) const override
    {
        return direct_ ? direct_->serial(direct_->self) : rings_[(int)kind].generation;
    }

    void use_direct(const Nv2aDirect *direct) { direct_ = direct; }

    void flush() override
    {
        before_gpu();
        context_->Flush();
    }

    uint64_t fence() override
    {
        before_gpu();
        ComPtr<ID3D11Query> query;
        if (!spare_events_.empty()) {
            query = spare_events_.back();
            spare_events_.pop_back();
        } else {
            D3D11_QUERY_DESC desc = {D3D11_QUERY_EVENT, 0};
            if (FAILED(device_->CreateQuery(&desc, &query))) return passed_;
        }
        context_->End(query.Get());
        fences_.push_back({++fence_serial_, query});
        return fence_serial_;
    }

    bool fence_passed(uint64_t fence) override
    {
        while (!fences_.empty() && fences_.front().serial <= fence) {
            HRESULT result = context_->GetData(fences_.front().query.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (result == S_FALSE) return false;
            retire_fence();
        }
        return true;
    }

    void wait(uint64_t fence) override
    {
        before_gpu();
        context_->Flush();
        while (!fences_.empty() && fences_.front().serial <= fence) {
            while (context_->GetData(fences_.front().query.Get(), nullptr, 0, 0) == S_FALSE) SwitchToThread();
            retire_fence();
        }
    }

    uint32_t timer_begin() override
    {
        Timer timer;
        if (!spare_timers_.empty()) {
            timer = std::move(spare_timers_.back());
            spare_timers_.pop_back();
        } else {
            D3D11_QUERY_DESC desc = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
            if (FAILED(device_->CreateQuery(&desc, &timer.disjoint))) return 0;
            desc.Query = D3D11_QUERY_TIMESTAMP;
            if (FAILED(device_->CreateQuery(&desc, &timer.begin)) || FAILED(device_->CreateQuery(&desc, &timer.end))) return 0;
            desc.Query = D3D11_QUERY_PIPELINE_STATISTICS;
            if (FAILED(device_->CreateQuery(&desc, &timer.statistics))) return 0;
        }
        context_->Begin(timer.disjoint.Get());
        context_->Begin(timer.statistics.Get());
        context_->End(timer.begin.Get());
        uint32_t id = ++timer_serial_;
        timers_[id] = timer;
        return id;
    }

    void timer_end(uint32_t id) override
    {
        auto found = timers_.find(id);
        if (found == timers_.end()) return;
        context_->End(found->second.end.Get());
        context_->End(found->second.statistics.Get());
        context_->End(found->second.disjoint.Get());
    }

    bool timer_result(uint32_t id, TimerResult &result) override
    {
        auto found = timers_.find(id);
        if (found == timers_.end()) return false;
        Timer &timer = found->second;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT frequency = {};
        UINT64 begin = 0, end = 0;
        D3D11_QUERY_DATA_PIPELINE_STATISTICS statistics = {};
        const UINT flag = D3D11_ASYNC_GETDATA_DONOTFLUSH;
        if (context_->GetData(timer.disjoint.Get(), &frequency, sizeof frequency, flag) != S_OK ||
            context_->GetData(timer.begin.Get(), &begin, sizeof begin, flag) != S_OK ||
            context_->GetData(timer.end.Get(), &end, sizeof end, flag) != S_OK ||
            context_->GetData(timer.statistics.Get(), &statistics, sizeof statistics, flag) != S_OK)
            return false;
        result.seconds = frequency.Disjoint || !frequency.Frequency || end < begin
                       ? -1.0 : (double)(end - begin) / (double)frequency.Frequency;
        result.vertices = statistics.VSInvocations;
        result.primitives = statistics.GSInvocations;
        result.pixels = statistics.PSInvocations;
        return true;
    }

    void timer_free(uint32_t id) override
    {
        auto found = timers_.find(id);
        if (found == timers_.end()) return;
        if (spare_timers_.size() < 8192) spare_timers_.push_back(std::move(found->second));
        timers_.erase(found);
    }

    /* The immediate context, for code that records on it itself: the rings unmapped first. */
    ID3D11DeviceContext *native()
    {
        before_gpu();
        return context_.Get();
    }

    /* Before anything but uploads reaches the context: the rings unmapped. */
    void before_gpu()
    {
        if (!mapped_rings_) return;
        for (Ring &ring : rings_)
            if (ring.mapped) {
                context_->Unmap(ring.buffer.Get(), 0);
                ring.mapped = nullptr;
            }
        mapped_rings_ = false;
    }

    ID3D11BlendState *blend_state(const BlendDesc &d)
    {
        auto &slot = blend_states_[blend_key(d)];
        if (!slot) {
            D3D11_BLEND_DESC desc = {};
            desc.AlphaToCoverageEnable = d.alpha_to_coverage;
            auto &t = desc.RenderTarget[0];
            t.BlendEnable = d.enable;
            t.SrcBlend = blend_of(d.source); t.DestBlend = blend_of(d.destination); t.BlendOp = blend_op_of(d.operation);
            t.SrcBlendAlpha = blend_of(d.source_alpha); t.DestBlendAlpha = blend_of(d.destination_alpha);
            t.BlendOpAlpha = blend_op_of(d.operation_alpha);
            t.RenderTargetWriteMask = d.write_mask;
            device_->CreateBlendState(&desc, &slot);
        }
        return slot.Get();
    }

    ID3D11RasterizerState *raster_state(const RasterDesc &d)
    {
        auto &slot = raster_states_[raster_key(d)];
        if (!slot) {
            D3D11_RASTERIZER_DESC desc = {};
            desc.FillMode = d.wireframe ? D3D11_FILL_WIREFRAME : D3D11_FILL_SOLID;
            desc.CullMode = d.cull == Cull::Front ? D3D11_CULL_FRONT : d.cull == Cull::Back ? D3D11_CULL_BACK : D3D11_CULL_NONE;
            desc.FrontCounterClockwise = d.front_counter_clockwise;
            desc.DepthBias = d.depth_bias;
            desc.DepthBiasClamp = d.depth_bias_clamp;
            desc.SlopeScaledDepthBias = d.slope_scaled_depth_bias;
            desc.DepthClipEnable = d.depth_clip;
            desc.ScissorEnable = d.scissor;
            desc.MultisampleEnable = d.multisample;
            desc.AntialiasedLineEnable = d.line_antialias;
            device_->CreateRasterizerState(&desc, &slot);
        }
        return slot.Get();
    }

    ID3D11DepthStencilState *depth_state(const DepthDesc &d)
    {
        auto &slot = depth_states_[depth_key(d)];
        if (!slot) {
            D3D11_DEPTH_STENCIL_DESC desc = {};
            desc.DepthEnable = d.depth_enable;
            desc.DepthWriteMask = d.depth_write ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
            desc.DepthFunc = compare_of(d.depth_compare);
            desc.StencilEnable = d.stencil_enable;
            desc.StencilReadMask = d.stencil_read_mask;
            desc.StencilWriteMask = d.stencil_write_mask;
            desc.FrontFace = {stencil_of(d.front.fail), stencil_of(d.front.depth_fail), stencil_of(d.front.pass),
                              compare_of(d.front.compare)};
            desc.BackFace = {stencil_of(d.back.fail), stencil_of(d.back.depth_fail), stencil_of(d.back.pass),
                             compare_of(d.back.compare)};
            device_->CreateDepthStencilState(&desc, &slot);
        }
        return slot.Get();
    }

private:
    bool is_direct(const Upload &memory) const { return direct_ && memory.cpu && !memory.buffer; }

    static Nv2aDirectMemory direct_memory(const Upload &memory)
    {
        Nv2aDirectMemory place = {};
        place.cpu = (uint8_t *)memory.cpu;
        place.gpu = memory.gpu;
        place.buffer = memory.handle;
        place.offset = memory.offset;
        place.serial = memory.serial;
        place.size = memory.size;
        return place;
    }

    struct Ring {
        ComPtr<ID3D11Buffer> buffer;
        UINT bind = 0;
        uint32_t capacity = 0, used = 0;
        uint8_t *mapped = nullptr;
        uint64_t generation = 0;
    };
    struct Fence {
        uint64_t serial;
        ComPtr<ID3D11Query> query;
    };
    struct Timer {
        ComPtr<ID3D11Query> disjoint, begin, end, statistics;
    };

    static D3D11_MAP map_type(MapMode mode)
    {
        switch (mode) {
        case MapMode::Read: return D3D11_MAP_READ;
        case MapMode::Write: return D3D11_MAP_WRITE;
        case MapMode::ReadWrite: return D3D11_MAP_READ_WRITE;
        default: return D3D11_MAP_WRITE_DISCARD;
        }
    }

    void set_constants_whole(uint32_t stages, uint32_t slot, ID3D11Buffer *b)
    {
        if (stages & VertexStage) context_->VSSetConstantBuffers(slot, 1, &b);
        if (stages & GeometryStage) context_->GSSetConstantBuffers(slot, 1, &b);
        if (stages & PixelStage) context_->PSSetConstantBuffers(slot, 1, &b);
        if (stages & ComputeStage) context_->CSSetConstantBuffers(slot, 1, &b);
    }

    void retire_fence()
    {
        passed_ = fences_.front().serial;
        if (spare_events_.size() < 64) spare_events_.push_back(fences_.front().query);
        fences_.pop_front();
    }

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11DeviceContext1> context1_;
    bool constants_no_overwrite_ = false;
    const Nv2aDirect *direct_ = nullptr;
    Ring rings_[3];
    bool mapped_rings_ = false;
    std::deque<Fence> fences_;
    std::vector<ComPtr<ID3D11Query>> spare_events_;
    uint64_t fence_serial_ = 0, passed_ = 0;
    std::unordered_map<uint32_t, Timer> timers_;
    std::vector<Timer> spare_timers_;   /* finished timers' queries, used again */
    uint32_t timer_serial_ = 0;
    std::unordered_map<std::string, ComPtr<ID3D11BlendState>> blend_states_;
    std::unordered_map<std::string, ComPtr<ID3D11RasterizerState>> raster_states_;
    std::unordered_map<std::string, ComPtr<ID3D11DepthStencilState>> depth_states_;
};

/* ---- the swap chain ------------------------------------------------------ */

class D11SwapChain final : public SwapChain {
public:
    ComPtr<ID3D11Device> device;
    ComPtr<IDXGISwapChain1> chain;
    UINT flags = 0;
    Ref<Texture> back;

    bool make_back()
    {
        ComPtr<ID3D11Texture2D> buffer;
        if (FAILED(chain->GetBuffer(0, IID_PPV_ARGS(&buffer)))) return false;
        back = d3d11::adopt(buffer.Get(), RenderTarget);
        return back != nullptr;
    }

    Texture *back_buffer() override { return back.get(); }

    bool resize(uint32_t width, uint32_t height) override
    {
        back.reset();
        if (FAILED(chain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, flags))) return false;
        return make_back();
    }

    bool present(int interval) override
    {
        UINT present_flags = interval == 0 && (flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) ? DXGI_PRESENT_ALLOW_TEARING : 0;
        HRESULT result = chain->Present((UINT)interval, present_flags);
        return result != DXGI_ERROR_DEVICE_REMOVED && result != DXGI_ERROR_DEVICE_RESET;   /* false: the device is lost */
    }

    void set_maximum_latency(uint32_t frames) override
    {
        ComPtr<IDXGIDevice1> dxgi;
        if (SUCCEEDED(device.As(&dxgi))) dxgi->SetMaximumFrameLatency(frames);
    }
};

/* ---- the device ---------------------------------------------------------- */

class D11Device final : public Device {
public:
    D11Device(ID3D11Device *device, ID3D11DeviceContext *context) : device_(device), context_(device, context)
    {
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        DXGI_ADAPTER_DESC desc = {};
        if (SUCCEEDED(device_.As(&dxgi)) && SUCCEEDED(dxgi->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&desc))) {
            capabilities_.vendor = desc.VendorId;
            capabilities_.device = desc.DeviceId;
            capabilities_.video_memory = desc.DedicatedVideoMemory;
            WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, capabilities_.name, sizeof capabilities_.name - 1,
                                nullptr, nullptr);
        }
        /* Colour and the 24-bit depth both, as the targets are made. */
        auto multisampled = [&](UINT samples) {
            UINT levels = 0;
            if (FAILED(device_->CheckMultisampleQualityLevels(DXGI_FORMAT_B8G8R8A8_UNORM, samples, &levels)) || !levels)
                return false;
            levels = 0;
            return SUCCEEDED(device_->CheckMultisampleQualityLevels(DXGI_FORMAT_R24G8_TYPELESS, samples, &levels)) && levels;
        };
        capabilities_.msaa_2x = multisampled(2);
        capabilities_.msaa_4x = multisampled(4);
        capabilities_.msaa_8x = multisampled(8);
        capabilities_.constant_offsets = context_.constant_offsets() && context_.constants_appended();
        api_ = nv2a_d3d12_is_device(device) ? Api::D3D12 : nv2a_vulkan_is_device(device) ? Api::Vulkan : Api::D3D11;
    }

    Api api() const override { return api_; }
    const Capabilities &capabilities() const override { return capabilities_; }
    Context &context() override { return context_; }

    Ref<Texture> create_texture(const TextureDesc &desc, const SubresourceData *data) override
    {
        auto texture = Ref<D11Texture>::adopt(new D11Texture(desc));
        D3D11_USAGE usage = (desc.usage & Immutable) ? D3D11_USAGE_IMMUTABLE : (desc.usage & Dynamic) ? D3D11_USAGE_DYNAMIC
                          : (desc.usage & Staging) ? D3D11_USAGE_STAGING : D3D11_USAGE_DEFAULT;
        UINT bind = ((desc.usage & Sampled) ? D3D11_BIND_SHADER_RESOURCE : 0) |
                    ((desc.usage & RenderTarget) ? D3D11_BIND_RENDER_TARGET : 0) |
                    ((desc.usage & DepthStencil) ? D3D11_BIND_DEPTH_STENCIL : 0) |
                    ((desc.usage & Storage) ? D3D11_BIND_UNORDERED_ACCESS : 0);
        UINT cpu = (desc.usage & Dynamic) ? D3D11_CPU_ACCESS_WRITE
                 : (desc.usage & Staging) ? D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE : 0;
        UINT faces = desc.type == TextureType::Cube ? 6 : 1;
        std::vector<D3D11_SUBRESOURCE_DATA> initial;
        if (data) {
            initial.resize((size_t)faces * desc.mips);
            for (size_t i = 0; i < initial.size(); i++)
                initial[i] = {data[i].data, data[i].row_pitch, data[i].slice_pitch};
        }
        HRESULT result;
        if (desc.type == TextureType::Volume) {
            D3D11_TEXTURE3D_DESC d = {};
            d.Width = desc.width; d.Height = desc.height; d.Depth = desc.depth; d.MipLevels = desc.mips;
            d.Format = resource_format(desc.format, desc.usage); d.Usage = usage; d.BindFlags = bind; d.CPUAccessFlags = cpu;
            ComPtr<ID3D11Texture3D> made;
            result = device_->CreateTexture3D(&d, data ? initial.data() : nullptr, &made);
            texture->resource = made;
        } else {
            D3D11_TEXTURE2D_DESC d = {};
            d.Width = desc.width; d.Height = desc.height; d.MipLevels = desc.mips; d.ArraySize = faces;
            d.Format = resource_format(desc.format, desc.usage); d.SampleDesc.Count = desc.samples;
            d.Usage = usage; d.BindFlags = bind; d.CPUAccessFlags = cpu;
            d.MiscFlags = desc.type == TextureType::Cube ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0;
            ComPtr<ID3D11Texture2D> made;
            result = device_->CreateTexture2D(&d, data ? initial.data() : nullptr, &made);
            texture->resource = made;
        }
        if (FAILED(result) || !make_views(device_.Get(), *texture)) return nullptr;
        return texture;
    }

    Ref<Buffer> create_buffer(const BufferDesc &desc, const void *data) override
    {
        auto buffer = Ref<D11Buffer>::adopt(new D11Buffer(desc));
        D3D11_BUFFER_DESC d = {};
        d.ByteWidth = desc.bytes;
        if (desc.usage & StagingBuffer) {
            d.Usage = D3D11_USAGE_STAGING;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        } else {
            d.Usage = data && !(desc.usage & (StorageBuffer | ConstantBuffer)) ? D3D11_USAGE_IMMUTABLE : D3D11_USAGE_DEFAULT;
            d.BindFlags = ((desc.usage & VertexBuffer) ? D3D11_BIND_VERTEX_BUFFER : 0) |
                          ((desc.usage & IndexBuffer) ? D3D11_BIND_INDEX_BUFFER : 0) |
                          ((desc.usage & ConstantBuffer) ? D3D11_BIND_CONSTANT_BUFFER : 0) |
                          ((desc.usage & StorageBuffer) ? D3D11_BIND_UNORDERED_ACCESS : 0);
            if (desc.usage & StorageBuffer) {
                d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
                d.StructureByteStride = desc.stride;
            }
        }
        D3D11_SUBRESOURCE_DATA initial = {data, 0, 0};
        if (FAILED(device_->CreateBuffer(&d, data ? &initial : nullptr, &buffer->buffer))) return nullptr;
        if (desc.usage & StorageBuffer) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC view = {};
            view.Format = DXGI_FORMAT_UNKNOWN;
            view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
            view.Buffer.NumElements = desc.stride ? desc.bytes / desc.stride : 0;
            if (FAILED(device_->CreateUnorderedAccessView(buffer->buffer.Get(), &view, &buffer->storage))) return nullptr;
        }
        return buffer;
    }

    Ref<Sampler> create_sampler(const SamplerDesc &s) override
    {
        D3D11_SAMPLER_DESC d = {};
        bool comparison = s.compare != Compare::Never;
        D3D11_FILTER_REDUCTION_TYPE reduction = comparison ? D3D11_FILTER_REDUCTION_TYPE_COMPARISON
                                                           : D3D11_FILTER_REDUCTION_TYPE_STANDARD;
        if (s.anisotropy >= 2) {
            d.Filter = comparison ? D3D11_FILTER_COMPARISON_ANISOTROPIC : D3D11_FILTER_ANISOTROPIC;
            d.MaxAnisotropy = s.anisotropy;
        } else {
            auto type = [](Filter f) { return f == Filter::Linear ? D3D11_FILTER_TYPE_LINEAR : D3D11_FILTER_TYPE_POINT; };
            d.Filter = D3D11_ENCODE_BASIC_FILTER(type(s.min), type(s.mag), type(s.mip), reduction);
            d.MaxAnisotropy = 1;
        }
        d.AddressU = address_of(s.u); d.AddressV = address_of(s.v); d.AddressW = address_of(s.w);
        d.MipLODBias = s.mip_bias;
        d.ComparisonFunc = comparison ? compare_of(s.compare) : D3D11_COMPARISON_NEVER;
        std::memcpy(d.BorderColor, s.border, sizeof d.BorderColor);
        d.MinLOD = s.min_lod; d.MaxLOD = s.max_lod;
        auto sampler = Ref<D11Sampler>::adopt(new D11Sampler());
        if (FAILED(device_->CreateSamplerState(&d, &sampler->state))) return nullptr;
        return sampler;
    }

    Ref<Shader> create_shader(Stage stage, const void *code, size_t size) override
    {
        auto shader = Ref<D11Shader>::adopt(new D11Shader(stage));
        HRESULT result = E_INVALIDARG;
        switch (stage) {
        case Stage::Pixel: result = device_->CreatePixelShader(code, size, nullptr, &shader->pixel); break;
        case Stage::Geometry: result = device_->CreateGeometryShader(code, size, nullptr, &shader->geometry); break;
        case Stage::Compute: result = device_->CreateComputeShader(code, size, nullptr, &shader->compute); break;
        default: break;
        }
        if (FAILED(result)) return nullptr;
        return shader;
    }

    Ref<VertexInput> create_input(const void *code, size_t size, const VertexAttribute *attributes, uint32_t count,
                                  uint32_t) override
    {
        auto input = Ref<D11VertexInput>::adopt(new D11VertexInput());
        if (FAILED(device_->CreateVertexShader(code, size, nullptr, &input->shader))) return nullptr;
        if (count) {
            std::vector<D3D11_INPUT_ELEMENT_DESC> elements(count);
            static const DXGI_FORMAT formats[] = {DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32G32_FLOAT,
                                                  DXGI_FORMAT_R32G32B32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT};
            for (uint32_t i = 0; i < count; i++)
                elements[i] = {attributes[i].semantic, attributes[i].index,
                               formats[std::min<uint32_t>(std::max<uint32_t>(attributes[i].components, 1), 4) - 1], 0,
                               attributes[i].offset, D3D11_INPUT_PER_VERTEX_DATA, 0};
            if (FAILED(device_->CreateInputLayout(elements.data(), count, code, size, &input->layout))) return nullptr;
        }
        return input;
    }

    Ref<SwapChain> create_swap_chain(void *window, uint32_t width, uint32_t height) override
    {
        ComPtr<IDXGIDevice1> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory;
        if (FAILED(device_.As(&dxgi)) || FAILED(dxgi->GetAdapter(&adapter)) || FAILED(adapter->GetParent(IID_PPV_ARGS(&factory))))
            return nullptr;
        auto chain = Ref<D11SwapChain>::adopt(new D11SwapChain());
        chain->device = device_;
        DXGI_SWAP_CHAIN_DESC1 desc = {};
        desc.Width = width; desc.Height = height;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; desc.BufferCount = 2;
        desc.Scaling = DXGI_SCALING_STRETCH; desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        ComPtr<IDXGIFactory5> factory5;
        BOOL tearing = FALSE;
        if (SUCCEEDED(factory.As(&factory5)) &&
                SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof tearing)) && tearing)
            chain->flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        desc.Flags = chain->flags;
        HWND hwnd = (HWND)window;
        HRESULT result = api_ == Api::Vulkan ? nv2a_vulkan_create_swap_chain(device_.Get(), hwnd, &desc, &chain->chain)
                       : api_ == Api::D3D12 ? nv2a_d3d12_create_swap_chain(device_.Get(), factory.Get(), hwnd, &desc, &chain->chain)
                       : factory->CreateSwapChainForHwnd(device_.Get(), hwnd, &desc, nullptr, nullptr, &chain->chain);
        if (FAILED(result)) return nullptr;
        /* The window toggles its own borderless fullscreen; DXGI's exclusive
         * mode switch would fight it. */
        factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
        if (!chain->make_back()) return nullptr;
        return chain;
    }

    void background_pipelines(bool on) override
    {
        if (api_ == Api::D3D12) nv2a_d3d12_background_pipelines(device_.Get(), on);
        else if (api_ == Api::Vulkan) nv2a_vulkan_background_pipelines(device_.Get(), on);
    }

    void stats(char *text, size_t size) override { if (size) *text = 0; }

    bool lost() override { return FAILED(device_->GetDeviceRemovedReason()); }

    ID3D11Device *native() const { return device_.Get(); }
    ID3D11DeviceContext *native_context() { return context_.native(); }
    void use_direct(const Nv2aDirect *direct) { context_.use_direct(direct); }

private:
    ComPtr<ID3D11Device> device_;
    D11Context context_;
    Capabilities capabilities_;
    Api api_ = Api::D3D11;
};

}  /* namespace */

namespace d3d11 {

Device *wrap(ID3D11Device *device, ID3D11DeviceContext *context)
{
    return device && context ? new D11Device(device, context) : nullptr;
}

void use_direct(Device *device, const Nv2aDirect *direct)
{
    if (device) static_cast<D11Device *>(device)->use_direct(direct);
}

ID3D11DeviceContext *immediate(Device *device)
{
    return device ? static_cast<D11Device *>(device)->native_context() : nullptr;
}

ID3D11Resource *resource(Texture *texture) { return texture ? of(texture)->resource.Get() : nullptr; }
ID3D11ShaderResourceView *view(Texture *texture) { return texture ? of(texture)->view.Get() : nullptr; }
ID3D11RenderTargetView *target(Texture *texture) { return texture ? of(texture)->target.Get() : nullptr; }
ID3D11DepthStencilView *depth_target(Texture *texture) { return texture ? of(texture)->depth.Get() : nullptr; }
ID3D11Buffer *buffer(Buffer *buffer) { return buffer ? of(buffer)->buffer.Get() : nullptr; }
ID3D11Buffer *buffer(const Upload &memory) { return (ID3D11Buffer *)memory.buffer; }
ID3D11SamplerState *sampler(Sampler *sampler) { return sampler ? static_cast<D11Sampler *>(sampler)->state.Get() : nullptr; }
ID3D11PixelShader *pixel_shader(Shader *shader) { return shader ? static_cast<D11Shader *>(shader)->pixel.Get() : nullptr; }
ID3D11GeometryShader *geometry_shader(Shader *shader) { return shader ? static_cast<D11Shader *>(shader)->geometry.Get() : nullptr; }
ID3D11ComputeShader *compute_shader(Shader *shader) { return shader ? static_cast<D11Shader *>(shader)->compute.Get() : nullptr; }
ID3D11VertexShader *vertex_shader(VertexInput *input) { return input ? static_cast<D11VertexInput *>(input)->shader.Get() : nullptr; }
ID3D11InputLayout *input_layout(VertexInput *input) { return input ? static_cast<D11VertexInput *>(input)->layout.Get() : nullptr; }

Ref<Texture> adopt(ID3D11Texture2D *texture, uint32_t usage)
{
    if (!texture) return nullptr;
    D3D11_TEXTURE2D_DESC d = {};
    texture->GetDesc(&d);
    TextureDesc desc;
    desc.width = d.Width; desc.height = d.Height; desc.mips = d.MipLevels; desc.samples = d.SampleDesc.Count;
    desc.format = from_dxgi(d.Format);
    desc.usage = usage;
    auto made = Ref<D11Texture>::adopt(new D11Texture(desc));
    made->resource = texture;
    ComPtr<ID3D11Device> device;
    texture->GetDevice(&device);
    if (!make_views(device.Get(), *made)) return nullptr;
    return made;
}

}  /* namespace d3d11 */
}  /* namespace gfx */
