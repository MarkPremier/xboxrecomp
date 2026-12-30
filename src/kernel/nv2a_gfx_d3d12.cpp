/* nv2a_gfx_d3d12.cpp -- nv2a_gfx.h on Direct3D 12.
 *
 * The renderer's calls recorded straight onto a Direct3D 12 command list,
 * on the engine in d3d12/nv2a_d3d12_engine.h: its upload ring holds every
 * draw's vertices, indices and constants (bound by GPU address), its
 * shader-visible rings the descriptor tables, its queue's fence the fences.
 *
 * Fixed-function state and shaders become pipeline states, cached by key and
 * made on worker threads while the renderer asks for that around the game's
 * draws (draws waiting on one are skipped, as the game's shaders already
 * are); the renderer's own passes make theirs at once. Those earlier runs
 * used are made ahead (nv2a_gfx_pipelines.h). Resource states are
 * tracked per resource and changed by barriers before the work that needs
 * them. One root signature serves every draw: vertex b0-b2, pixel b0-b2 and
 * geometry b0 as root constant buffers, the pixel shader's t0-t15 and s0-s3
 * as tables; compute has b0-b1 and u0 at the root. */
#include "nv2a_gfx_d3d12.h"
#include "nv2a_gfx_occlusion.h"
#include "nv2a_gfx_pipelines.h"
#include "d3d12/nv2a_d3d12_engine.h"
#include <psapi.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>
#include <thread>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;

extern "C" const wchar_t *nv2a_shader_cache_directory(void);   /* nv2a_gpu.cpp */

namespace gfx {
namespace {

std::atomic<uint64_t> next_id{1};

/* ---- formats ------------------------------------------------------------- */

/* As on Direct3D 11: a depth resource is typeless, its views typed. */
DXGI_FORMAT resource_format(Format format, bool typeless)
{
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
    case Format::BC7: return DXGI_FORMAT_BC7_UNORM;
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
    default: return resource_format(format, false);
    }
}

/* Bytes in a block of `format` and the block's width (4 for BC, else 1). */
void format_layout(Format format, uint32_t &block, uint32_t &bytes)
{
    block = 1;
    switch (format) {
    case Format::BC1: block = 4; bytes = 8; return;
    case Format::BC2: case Format::BC3: case Format::BC7: block = 4; bytes = 16; return;
    case Format::RGBA32F: bytes = 16; return;
    case Format::RGBA16F: bytes = 8; return;
    case Format::R16: case Format::D16: bytes = 2; return;
    default: bytes = 4; return;
    }
}

D3D12_RESOURCE_DESC buffer_desc(uint64_t bytes, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE)
{
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes; desc.Height = 1; desc.DepthOrArraySize = 1; desc.MipLevels = 1;
    desc.SampleDesc.Count = 1; desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; desc.Flags = flags;
    return desc;
}

/* ---- state descriptions to Direct3D 12 ----------------------------------- */

D3D12_BLEND blend_of(Blend blend)
{
    static const D3D12_BLEND table[] = {
        D3D12_BLEND_ZERO, D3D12_BLEND_ONE, D3D12_BLEND_SRC_COLOR, D3D12_BLEND_INV_SRC_COLOR,
        D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_DEST_ALPHA, D3D12_BLEND_INV_DEST_ALPHA,
        D3D12_BLEND_DEST_COLOR, D3D12_BLEND_INV_DEST_COLOR, D3D12_BLEND_SRC_ALPHA_SAT, D3D12_BLEND_BLEND_FACTOR,
        D3D12_BLEND_INV_BLEND_FACTOR,
    };
    return table[(int)blend];
}

D3D12_BLEND_OP blend_op_of(BlendOp op)
{
    static const D3D12_BLEND_OP table[] = {
        D3D12_BLEND_OP_ADD, D3D12_BLEND_OP_SUBTRACT, D3D12_BLEND_OP_REV_SUBTRACT, D3D12_BLEND_OP_MIN, D3D12_BLEND_OP_MAX,
    };
    return table[(int)op];
}

D3D12_COMPARISON_FUNC compare_of(Compare compare) { return (D3D12_COMPARISON_FUNC)((int)compare + 1); }
D3D12_STENCIL_OP stencil_of(StencilOp op) { return (D3D12_STENCIL_OP)((int)op + 1); }
D3D12_TEXTURE_ADDRESS_MODE address_of(Address address) { return (D3D12_TEXTURE_ADDRESS_MODE)((int)address + 1); }

StateKey blend_key(const BlendDesc &d)
{
    return StateKey::of(d.alpha_to_coverage, d.enable, d.source, d.destination, d.operation, d.source_alpha,
                  d.destination_alpha, d.operation_alpha, d.write_mask);
}

/* Without the scissor test: that is set per draw, not in the pipeline. */
StateKey raster_key(const RasterDesc &d)
{
    return StateKey::of(d.cull, d.front_counter_clockwise, d.wireframe, d.depth_clip, d.multisample, d.line_antialias,
                  d.depth_bias, d.slope_scaled_depth_bias, d.depth_bias_clamp);
}

StateKey depth_key(const DepthDesc &d)
{
    return StateKey::of(d.depth_enable, d.depth_write, d.depth_compare, d.stencil_enable, d.stencil_read_mask,
                  d.stencil_write_mask, d.front.fail, d.front.depth_fail, d.front.pass, d.front.compare,
                  d.back.fail, d.back.depth_fail, d.back.pass, d.back.compare);
}

uint64_t hash_of(const StateKey &key) { return d12::HashBytes(key.data(), key.size()); }

bool writable_state(D3D12_RESOURCE_STATES state)
{
    return (state & (D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
                     D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_COPY_DEST |
                     D3D12_RESOURCE_STATE_RESOLVE_DEST)) != 0 ||
           state == D3D12_RESOURCE_STATE_COMMON;
}

/* Vertices, indices and constants: one read state for any of them (the
 * renderer keeps vertices and indices in one buffer). */
const D3D12_RESOURCE_STATES kBufferRead = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER |
                                          D3D12_RESOURCE_STATE_INDEX_BUFFER;
const D3D12_RESOURCE_STATES kShaderRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

/* ---- objects ------------------------------------------------------------- */

/* A resource's state, and how a staging one (a buffer in system memory laid
 * out as the texture's subresources are for a copy) is promoted. */
struct Tracked {
    ComPtr<ID3D12Resource> resource;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    /* A staging resource decays to COMMON after each submission and is
     * promoted by its first copy; a second copy the other way in the same
     * list needs a barrier. Pooled buffers are never transitioned. */
    bool staging = false, pooled = false;
    D3D12_RESOURCE_STATES staging_state = D3D12_RESOURCE_STATE_COMMON;
    uint64_t staging_list = 0;
    uint64_t copy_fence = 0;   /* a copy into or out of it the GPU has yet to finish */
};

class D12Texture final : public Texture {
public:
    D12Texture(d12::Engine *engine, const TextureDesc &desc) : engine(engine) { desc_ = desc; }
    ~D12Texture() override
    {
        engine->cpu_views.Free(srv);
        engine->cpu_targets.Free(rtv);
        engine->cpu_depths.Free(dsv);
        engine->Retire(tracked.resource);
    }
    d12::Engine *engine;
    const uint64_t id = next_id++;
    Tracked tracked;   /* its resource: the texture, or a staging one's buffer */
    D3D12_RESOURCE_DESC resource_desc = {};
    uint32_t subresources = 1, planes = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE srv = {}, rtv = {}, dsv = {};
    DXGI_FORMAT rtv_format = DXGI_FORMAT_UNKNOWN, dsv_format = DXGI_FORMAT_UNKNOWN;
    /* Staging: the buffer's layout, mapped for good. Depth with stencil is
     * two planes on Direct3D 12, each copied on its own; mapped, it is the
     * packed texels Direct3D 11 has (filled at map, written back at unmap). */
    uint8_t *mapped = nullptr;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;
    std::vector<UINT> rows;
    std::vector<UINT64> row_bytes;
    std::vector<uint8_t> packed;
    bool packed_dirty = false;
    UINT packed_pitch = 0;
    /* Dynamic: written in an upload slice laid out as `footprints` say, copied
     * into the texture at unmap. */
    uint64_t footprint_total = 0;
    d12::Upload current;
};

class D12Buffer final : public Buffer {
public:
    D12Buffer(d12::Engine *engine, const BufferDesc &desc) : engine(engine) { desc_ = desc; }
    ~D12Buffer() override
    {
        if (tracked.pooled) engine->FreePooled(slot);
        engine->Retire(tracked.resource);
    }
    D3D12_GPU_VIRTUAL_ADDRESS address() const
    {
        return tracked.pooled ? where.gpu : tracked.resource ? tracked.resource->GetGPUVirtualAddress() : 0;
    }
    d12::Engine *engine;
    Tracked tracked;
    uint64_t bytes = 0;   /* the resource's size (constant buffers rounded to 256) */
    d12::Engine::PoolSlot slot;
    d12::Upload where;    /* pooled: its slot */
    uint8_t *mapped = nullptr;   /* staging */
};

class D12Sampler final : public Sampler {
public:
    explicit D12Sampler(d12::Engine *engine) : engine(engine) {}
    ~D12Sampler() override { engine->cpu_samplers.Free(handle); }
    d12::Engine *engine;
    const uint64_t id = next_id++;
    D3D12_CPU_DESCRIPTOR_HANDLE handle = {};
};

class D12Shader final : public Shader {
public:
    D12Shader(Stage stage, const void *code, size_t size)
        : bytecode((const uint8_t *)code, (const uint8_t *)code + size), content(d12::HashBytes(code, size)) { stage_ = stage; }
    std::vector<uint8_t> bytecode;
    const uint64_t content;   /* of its bytecode: the same in every run */
    ComPtr<ID3D12PipelineState> compute;   /* a compute shader's, made at its first dispatch */
};

class D12VertexInput final : public VertexInput {
public:
    uint64_t content = 0;   /* of its bytecode and elements: the same in every run */
    std::vector<uint8_t> bytecode;
    std::vector<std::string> names;   /* what the elements' semantics point to */
    std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
};

D12Texture *of(Texture *texture) { return static_cast<D12Texture *>(texture); }
D12Buffer *of(Buffer *buffer) { return static_cast<D12Buffer *>(buffer); }

/* ---- pipeline states on worker threads ----------------------------------- */

/* A new pipeline state costs the driver a compile of its shaders, tens of
 * milliseconds: on the renderer's thread, a hitch whenever the game drew
 * something new. */
/* What a pipeline state is made of, by content: the same in every run. */
struct PipelineKey {
    uint64_t input, pixel, geometry, blend, raster, depth;
    uint32_t type, targets, samples;
    DXGI_FORMAT formats[8], depth_format;
};

/* The same with the state itself: a pipeline to note, and to make again. */
struct PipelineRecord {
    uint64_t hash;
    PipelineKey key;
    BlendDesc blend;
    RasterDesc raster;
    DepthDesc depth;
};

struct PipelineJob {
    uint64_t hash = 0;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
    /* What `desc` points into, alive until it is made. */
    Ref<D12VertexInput> input;
    Ref<D12Shader> pixel, geometry;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12PipelineState> made;
    HRESULT result = S_OK;
    double seconds = 0;

    void make()
    {
        auto started = std::chrono::steady_clock::now();
        result = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&made));
        seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    }
};

PipelineThreads<PipelineJob> &pipeline_threads()
{
    static auto *threads = new PipelineThreads<PipelineJob>();   /* never destroyed: its threads outlive exit */
    return *threads;
}

void report_pipeline_failure(HRESULT result, uint32_t targets, int depth)
{
    static int reported;
    if (reported++ < 20)
        std::fprintf(stderr, "[D3D12] pipeline state failed 0x%08X (%u targets, depth format %d)\n", (unsigned)result,
                     targets, depth);
}

/* ---- the context --------------------------------------------------------- */

class D12Context final : public Context {
public:
    D12Context(d12::Engine &engine, ID3D12RootSignature *graphics, ID3D12RootSignature *compute)
        : engine_(engine), graphics_root_sig_(graphics), compute_root_sig_(compute)
    {
        engine_.on_new_list = new_list;
        engine_.on_new_list_arg = this;
        /* A sampler for unbound slots, and zeros for unbound constant buffers. */
        default_sampler_ = engine_.cpu_samplers.Allocate();
        D3D12_SAMPLER_DESC sampler = {};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        engine_.device()->CreateSampler(&sampler, default_sampler_);
        D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC desc = buffer_desc(65536);
        if (SUCCEEDED(engine_.device()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                                IID_PPV_ARGS(&zero_constants_)))) {
            void *bytes = nullptr;
            if (SUCCEEDED(zero_constants_->Map(0, nullptr, &bytes))) std::memset(bytes, 0, 65536);
        }
        new_list(this);
    }

    /* ---- binding ---- */

    void set_targets(Texture *color, Texture *depth) override { set_targets(&color, color ? 1 : 0, depth); }

    void set_targets(Texture *const *colors, uint32_t count, Texture *depth) override
    {
        count = std::min<uint32_t>(count, 8);
        bool same = count == target_count_ && depth == depth_.get();
        for (uint32_t i = 0; i < 8 && same; i++) same = targets_[i].get() == (i < count ? colors[i] : nullptr);
        if (same) return;
        for (uint32_t i = 0; i < 8; i++) targets_[i] = i < count ? of(colors[i]) : nullptr;
        target_count_ = count;
        depth_ = depth ? of(depth) : nullptr;
        /* A texture can not be read and written at once: Direct3D 11 unbinds
         * one that becomes a target, and so does this. */
        for (auto &texture : textures_)
            if (texture && bound_as_target(texture.get())) { texture = nullptr; views_dirty_ = true; }
        pipeline_dirty_ = targets_dirty_ = true;
    }

    void set_viewport(const Viewport &v) override
    {
        D3D12_VIEWPORT viewport = {v.x, v.y, v.width, v.height, v.min_depth, v.max_depth};
        if (std::memcmp(&viewport, &viewport_, sizeof viewport)) { viewport_ = viewport; viewports_dirty_ = true; }
    }

    void set_scissor(const Rect &r) override
    {
        D3D12_RECT rect = {r.left, r.top, r.right, r.bottom};
        if (std::memcmp(&rect, &scissor_, sizeof rect)) { scissor_ = rect; viewports_dirty_ = true; }
    }

    void set_input(VertexInput *input) override
    {
        if (input_.get() == input) return;
        input_ = static_cast<D12VertexInput *>(input);
        pipeline_dirty_ = true;
    }

    void set_shader(Stage stage, Shader *shader) override
    {
        D12Shader *s = static_cast<D12Shader *>(shader);
        Ref<D12Shader> &slot = stage == Stage::Pixel ? pixel_ : stage == Stage::Geometry ? geometry_ : compute_;
        if (slot.get() == s) return;
        slot = s;
        if (stage != Stage::Compute) pipeline_dirty_ = true;
    }

    void set_topology(Topology topology) override
    {
        if (topology == topology_) return;
        topology_ = topology;
        pipeline_dirty_ = true;   /* its type is part of the pipeline */
    }

    void set_blend(const BlendDesc &blend, const float factor[4]) override
    {
        StateKey key = blend_key(blend);
        if (key != blend_key_) { blend_key_ = key; blend_ = blend; blend_hash_ = hash_of(blend_key_); pipeline_dirty_ = true; }
        static const float ones[4] = {1, 1, 1, 1};
        std::memcpy(blend_factor_, factor ? factor : ones, sizeof blend_factor_);
    }

    void set_raster(const RasterDesc &raster) override
    {
        StateKey key = raster_key(raster);
        if (key != raster_key_) { raster_key_ = key; raster_hash_ = hash_of(raster_key_); pipeline_dirty_ = true; }
        if (raster.scissor != raster_.scissor) viewports_dirty_ = true;
        raster_ = raster;
    }

    void set_depth(const DepthDesc &depth, uint32_t reference) override
    {
        StateKey key = depth_key(depth);
        if (key != depth_key_) { depth_key_ = key; depth_state_ = depth; depth_hash_ = hash_of(depth_key_); pipeline_dirty_ = true; }
        stencil_ref_ = reference;
    }

    void set_textures(uint32_t first, uint32_t count, Texture *const *textures) override
    {
        for (uint32_t i = 0; i < count && first + i < kTextureSlots; i++) {
            D12Texture *texture = textures && textures[i] ? of(textures[i]) : nullptr;
            if (texture && bound_as_target(texture)) texture = nullptr;   /* a target now: not readable */
            if (textures_[first + i].get() != texture) { textures_[first + i] = texture; views_dirty_ = true; }
        }
    }

    void set_samplers(uint32_t first, uint32_t count, Sampler *const *samplers) override
    {
        for (uint32_t i = 0; i < count && first + i < 4; i++) {
            D12Sampler *sampler = samplers && samplers[i] ? static_cast<D12Sampler *>(samplers[i]) : nullptr;
            if (samplers_[first + i].get() != sampler) { samplers_[first + i] = sampler; samplers_dirty_ = true; }
        }
    }

    void set_constants(uint32_t stages, uint32_t slot, Buffer *buffer) override
    {
        for (ConstantSlot *s : slots_of(stages, slot)) {
            s->buffer = buffer ? of(buffer) : nullptr;
            s->direct = 0;
        }
    }

    void set_constants(uint32_t stages, uint32_t slot, const Upload &memory) override
    {
        D3D12_GPU_VIRTUAL_ADDRESS at = current(memory).gpu;
        for (ConstantSlot *s : slots_of(stages, slot)) {
            s->buffer = nullptr;
            s->direct = at;
        }
    }

    void set_vertices(Buffer *buffer, uint32_t stride, uint32_t offset) override
    {
        vertex_buffer_ = buffer ? of(buffer) : nullptr;
        vertex_view_ = {};
        if (vertex_buffer_)
            vertex_view_ = {vertex_buffer_->address() + offset, (UINT)(vertex_buffer_->bytes - offset), stride};
    }

    void set_indices(Buffer *buffer, uint32_t offset) override
    {
        index_buffer_ = buffer ? of(buffer) : nullptr;
        index_view_ = {};
        has_indices_ = buffer != nullptr;
        if (index_buffer_)
            index_view_ = {index_buffer_->address() + offset, (UINT)(index_buffer_->bytes - offset), DXGI_FORMAT_R32_UINT};
    }

    void set_geometry(const Upload &upload, uint32_t stride, uint32_t index_offset) override
    {
        Upload memory = current(upload);
        vertex_buffer_ = nullptr;
        index_buffer_ = nullptr;
        bool indexed = index_offset != UINT32_MAX && index_offset < memory.size;
        vertex_view_ = {memory.gpu, indexed ? index_offset : memory.size, stride};
        has_indices_ = indexed;
        index_view_ = {};
        if (indexed) index_view_ = {memory.gpu + index_offset, memory.size - index_offset, DXGI_FORMAT_R32_UINT};
    }

    /* ---- work ---- */

    void draw(uint32_t vertices, uint32_t first) override
    {
        if (prepare_draw()) {
            start_timer();
            uint32_t slot;
            bool counted = start_occlusion(slot);
            engine_.list()->DrawInstanced(vertices, 1, first, 0);
            if (counted) stop_occlusion(slot);
        }
    }

    void draw_indexed(uint32_t indices, uint32_t first, int32_t base_vertex) override
    {
        if (prepare_draw()) {
            start_timer();
            uint32_t slot;
            bool counted = start_occlusion(slot);
            engine_.list()->DrawIndexedInstanced(indices, 1, first, base_vertex, 0);
            if (counted) stop_occlusion(slot);
        }
    }

    void set_storage(Buffer *buffer) override { storage_ = buffer ? of(buffer) : nullptr; }

    void dispatch(uint32_t x, uint32_t y, uint32_t z) override
    {
        D12Shader *shader = compute_.get();
        if (!shader) return;
        if (!shader->compute) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
            d.pRootSignature = compute_root_sig_;
            d.CS = {shader->bytecode.data(), shader->bytecode.size()};
            if (FAILED(engine_.device()->CreateComputePipelineState(&d, IID_PPV_ARGS(&shader->compute)))) return;
        }
        if (storage_) transition(storage_->tracked, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        for (auto &slot : compute_constants_)
            if (slot.buffer) transition(slot.buffer->tracked, kBufferRead);
        flush_barriers();
        ID3D12GraphicsCommandList *list = engine_.list();
        list->SetComputeRootSignature(compute_root_sig_);
        list->SetPipelineState(shader->compute.Get());
        bound_pipeline_ = nullptr;   /* the graphics one is set again at the next draw */
        D3D12_GPU_VIRTUAL_ADDRESS zero = zero_constants_->GetGPUVirtualAddress();
        for (int i = 0; i < 2; i++) list->SetComputeRootConstantBufferView(i, constants_at(compute_constants_[i], zero));
        if (storage_) list->SetComputeRootUnorderedAccessView(2, storage_->address());
        list->Dispatch(x, y, z);
    }

    void clear_color(Texture *target, const float rgba[4]) override
    {
        D12Texture *t = target ? of(target) : nullptr;
        if (!t || !t->rtv.ptr) return;
        transition(t->tracked, D3D12_RESOURCE_STATE_RENDER_TARGET);
        flush_barriers();
        engine_.list()->ClearRenderTargetView(t->rtv, rgba, 0, nullptr);
    }

    void clear_depth(Texture *target, uint32_t flags, float depth, uint8_t stencil) override
    {
        D12Texture *t = target ? of(target) : nullptr;
        D3D12_CLEAR_FLAGS clear = (D3D12_CLEAR_FLAGS)(((flags & ClearDepth) ? D3D12_CLEAR_FLAG_DEPTH : 0) |
                                                      ((flags & ClearStencil) ? D3D12_CLEAR_FLAG_STENCIL : 0));
        if (!t || !t->dsv.ptr || !clear) return;
        transition(t->tracked, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        flush_barriers();
        engine_.list()->ClearDepthStencilView(t->dsv, clear, depth, stencil, 0, nullptr);
    }

    void copy(Texture *destination, Texture *source) override
    {
        D12Texture *t = of(destination), *f = of(source);
        if (!t || !f) return;
        transition(t->tracked, D3D12_RESOURCE_STATE_COPY_DEST);
        transition(f->tracked, D3D12_RESOURCE_STATE_COPY_SOURCE);
        flush_barriers();
        if (!t->tracked.staging && !f->tracked.staging) {
            engine_.list()->CopyResource(t->tracked.resource.Get(), f->tracked.resource.Get());
        } else {
            for (uint32_t plane = 0; plane < std::min(t->planes, f->planes); plane++)
                for (uint32_t s = 0; s < t->subresources; s++) {
                    D3D12_TEXTURE_COPY_LOCATION a = location(t, s, plane), b = location(f, s, plane);
                    engine_.list()->CopyTextureRegion(&a, 0, 0, 0, &b, nullptr);
                }
        }
        copied(t->tracked);
        copied(f->tracked);
    }

    void copy(Buffer *destination, Buffer *source) override
    {
        D12Buffer *t = of(destination), *f = of(source);
        if (!t || !f || !t->tracked.resource) return;
        transition(t->tracked, D3D12_RESOURCE_STATE_COPY_DEST);
        transition(f->tracked, D3D12_RESOURCE_STATE_COPY_SOURCE);
        flush_barriers();
        ID3D12Resource *from = f->tracked.pooled ? f->where.resource : f->tracked.resource.Get();
        uint64_t at = f->tracked.pooled ? f->where.offset : 0;
        engine_.list()->CopyBufferRegion(t->tracked.resource.Get(), 0, from, at,
                                         std::min<uint64_t>(t->desc().bytes, f->desc().bytes));
        copied(t->tracked);
        copied(f->tracked);
    }

    void copy_region(Texture *destination, uint32_t x, uint32_t y, uint32_t z, Texture *source, const Box *box) override
    {
        D12Texture *t = of(destination), *f = of(source);
        if (!t || !f) return;
        transition(t->tracked, D3D12_RESOURCE_STATE_COPY_DEST);
        transition(f->tracked, D3D12_RESOURCE_STATE_COPY_SOURCE);
        flush_barriers();
        D3D12_BOX region = {};
        if (box) region = {box->left, box->top, box->front, box->right, box->bottom, box->back};
        for (uint32_t plane = 0; plane < std::min(t->planes, f->planes); plane++) {
            D3D12_TEXTURE_COPY_LOCATION a = location(t, 0, plane), b = location(f, 0, plane);
            engine_.list()->CopyTextureRegion(&a, x, y, z, &b, box ? &region : nullptr);
        }
        copied(t->tracked);
        copied(f->tracked);
    }

    void resolve(Texture *destination, Texture *source) override
    {
        D12Texture *t = of(destination), *f = of(source);
        if (!t || !f) return;
        transition(t->tracked, D3D12_RESOURCE_STATE_RESOLVE_DEST);
        transition(f->tracked, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
        flush_barriers();
        engine_.list()->ResolveSubresource(t->tracked.resource.Get(), 0, f->tracked.resource.Get(), 0,
                                           resource_format(source->desc().format, false));
    }

    void update(Texture *texture, uint32_t subresource, const Box *box, const void *data, uint32_t row_pitch,
                uint32_t depth_pitch) override
    {
        D12Texture *t = of(texture);
        if (!t || !data || !t->tracked.resource || t->tracked.staging) return;
        const TextureDesc &desc = t->desc();
        uint32_t mips = std::max<uint32_t>(t->resource_desc.MipLevels, 1), mip = subresource % mips;
        uint32_t width = std::max<uint32_t>((uint32_t)(t->resource_desc.Width >> mip), 1u);
        uint32_t height = std::max<uint32_t>(t->resource_desc.Height >> mip, 1u), depth = 1;
        if (desc.type == TextureType::Volume) depth = std::max<uint32_t>((uint32_t)t->resource_desc.DepthOrArraySize >> mip, 1u);
        uint32_t left = 0, top = 0, front = 0;
        if (box) {
            left = box->left; top = box->top; front = box->front;
            width = box->right - box->left; height = box->bottom - box->top; depth = box->back - box->front;
        }
        uint32_t block, bytes;
        format_layout(desc.format, block, bytes);
        uint32_t columns = (width + block - 1) / block, rows = (height + block - 1) / block;
        uint32_t line = columns * bytes;
        uint32_t pitch = (line + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
        d12::Upload up = engine_.Allocate((uint64_t)pitch * rows * depth, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
        if (!up.cpu) return;
        for (uint32_t zz = 0; zz < depth; zz++)
            for (uint32_t r = 0; r < rows; r++)
                std::memcpy(up.cpu + ((uint64_t)zz * rows + r) * pitch,
                            (const uint8_t *)data + (uint64_t)zz * depth_pitch + (uint64_t)r * row_pitch, line);
        transition(t->tracked, D3D12_RESOURCE_STATE_COPY_DEST);
        flush_barriers();
        D3D12_TEXTURE_COPY_LOCATION to = location(t, subresource, 0);
        D3D12_TEXTURE_COPY_LOCATION from = {up.resource, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        from.PlacedFootprint.Offset = up.offset;
        from.PlacedFootprint.Footprint = {t->resource_desc.Format, columns * block, rows * block, depth, pitch};
        engine_.list()->CopyTextureRegion(&to, left, top, front, &from, nullptr);
    }

    void update(Buffer *buffer, const void *data, uint32_t bytes) override
    {
        D12Buffer *b = of(buffer);
        if (!b || !data || !b->tracked.resource || b->tracked.staging) return;
        bytes = (uint32_t)std::min<uint64_t>(bytes ? bytes : b->desc().bytes, b->bytes);
        d12::Upload up = engine_.Allocate(bytes);
        if (!up.cpu) return;
        std::memcpy(up.cpu, data, bytes);
        transition(b->tracked, D3D12_RESOURCE_STATE_COPY_DEST);
        flush_barriers();
        engine_.list()->CopyBufferRegion(b->tracked.resource.Get(), 0, up.resource, up.offset, bytes);
    }

    bool map(Texture *texture, MapMode mode, Mapped &out) override
    {
        D12Texture *t = of(texture);
        if (!t) return false;
        if (mode == MapMode::Discard) {
            if (!t->footprint_total) return false;
            /* A new slice each time: the last one belonged to a list that may be
             * done, and the ring hands it out again. */
            t->current = engine_.Allocate(t->footprint_total, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
            if (!t->current.cpu) return false;
            out.data = t->current.cpu + t->footprints[0].Offset;
            out.row_pitch = t->footprints[0].Footprint.RowPitch;
            out.depth_pitch = out.row_pitch * t->rows[0];
            return true;
        }
        if (!t->tracked.staging || !t->mapped) return false;
        wait_copies(t->tracked);
        if (t->planes == 2) {
            d12::ConvertPlanes(t->resource_desc.Format, t->mapped, t->footprints[0], t->footprints[t->subresources],
                               t->rows[0], t->packed.data(), t->packed_pitch, true);
            t->packed_dirty = mode != MapMode::Read;
            out.data = t->packed.data();
            out.row_pitch = t->packed_pitch;
            out.depth_pitch = out.row_pitch * t->rows[0];
            return true;
        }
        out.data = t->mapped + t->footprints[0].Offset;
        out.row_pitch = t->footprints[0].Footprint.RowPitch;
        out.depth_pitch = out.row_pitch * t->rows[0];
        return true;
    }

    bool map(Buffer *buffer, MapMode, Mapped &out) override
    {
        D12Buffer *b = of(buffer);
        if (!b || !b->tracked.staging || !b->mapped) return false;
        wait_copies(b->tracked);
        out.data = b->mapped;
        out.row_pitch = out.depth_pitch = (uint32_t)b->bytes;
        return true;
    }

    void unmap(Texture *texture) override
    {
        D12Texture *t = of(texture);
        if (!t) return;
        if (t->tracked.staging && t->planes == 2 && t->packed_dirty) {
            d12::ConvertPlanes(t->resource_desc.Format, t->mapped, t->footprints[0], t->footprints[t->subresources],
                               t->rows[0], t->packed.data(), t->packed_pitch, false);
            t->packed_dirty = false;
            return;
        }
        if (!t->footprint_total || !t->current.cpu) return;
        /* A dynamic texture's writes go to the texture now. */
        transition(t->tracked, D3D12_RESOURCE_STATE_COPY_DEST);
        flush_barriers();
        D3D12_TEXTURE_COPY_LOCATION to = {t->tracked.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        to.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION from = {t->current.resource, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        from.PlacedFootprint = t->footprints[0];
        from.PlacedFootprint.Offset += t->current.offset;
        engine_.list()->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        t->current = {};
    }

    void unmap(Buffer *) override {}

    Upload upload(UploadKind kind, uint32_t bytes, uint32_t alignment) override
    {
        uint32_t align = std::max<uint32_t>(alignment, kind == UploadKind::Constants ? 256u : 16u);
        d12::Upload up = engine_.Allocate(bytes, align);
        Upload memory;
        if (!up.cpu) return memory;
        memory.cpu = up.cpu;
        memory.gpu = up.gpu;
        memory.buffer = up.resource;
        memory.offset = (uint32_t)up.offset;
        memory.size = bytes;
        memory.serial = engine_.pending();
        memory.kind = kind;
        return memory;
    }

    bool reserve(uint32_t bytes) override
    {
        if (bytes > engine_.ring_size() / 8) return false;
        engine_.Reserve(bytes);
        return true;
    }

    uint64_t serial(UploadKind) const override { return engine_.pending(); }

    void flush() override { engine_.Submit(); }
    uint64_t fence() override { return engine_.pending(); }
    bool fence_passed(uint64_t fence) override { return engine_.completed() >= fence; }
    void wait(uint64_t fence) override { engine_.Wait(fence); }

    /* GPU timers: two timestamps and pipeline statistics around one draw,
     * resolved into a readback buffer. The renderer times single draws, so the
     * queries start just before the next draw is recorded (inside one command
     * list, as pipeline statistics must be); a timer whose draw was skipped
     * (its pipeline state still being made) reads as disjoint. */
    uint32_t timer_begin() override
    {
        if (!timers_ready() || free_timers_.empty()) return 0;
        uint32_t id = free_timers_.back();
        free_timers_.pop_back();
        timers_[id] = {TimerState::Armed, 0};
        armed_.push_back(id);
        return id + 1;
    }

    void timer_end(uint32_t id) override
    {
        if (!id || id > timers_.size()) return;
        Timer &timer = timers_[--id];
        if (timer.state == TimerState::Begun) {
            Query &query = queries_[timer.query];
            if (query.open) {   /* the first of the draw's timers to end ends them all */
                end_queries(timer.query);
                query.open = false;
                query.serial = engine_.pending();
            }
            timer.state = TimerState::Ended;
        } else if (timer.state == TimerState::Armed) {
            timer.state = TimerState::Missed;
            armed_.erase(std::remove(armed_.begin(), armed_.end(), id), armed_.end());
        }
    }

    bool timer_result(uint32_t id, TimerResult &result) override
    {
        if (!id || id > timers_.size()) return false;
        const Timer &timer = timers_[id - 1];
        if (timer.state == TimerState::Missed) {
            result = {-1.0, 0, 0, 0};
            return true;
        }
        if (timer.state != TimerState::Ended || engine_.completed() < queries_[timer.query].serial) return false;
        return read_queries(timer.query, result);
    }

    void timer_free(uint32_t id) override
    {
        if (!id || id > timers_.size()) return;
        Timer &timer = timers_[--id];
        if (timer.state == TimerState::Free) return;
        if (timer.state == TimerState::Armed) armed_.erase(std::remove(armed_.begin(), armed_.end(), id), armed_.end());
        if (timer.state == TimerState::Begun || timer.state == TimerState::Ended) {
            Query &query = queries_[timer.query];
            if (--query.timers == 0 && !query.open) {   /* (one still open is never used again) */
                release_queries(timer.query);
                free_queries_.push_back(timer.query);
            }
        }
        timer.state = TimerState::Free;
        free_timers_.push_back(id);
    }

    uint32_t occlusion_begin() override
    {
        occlusion_retired_.collect(engine_.completed(), [&](uint32_t id) { release_occlusion(id); });
        return occlusion_ready() ? occlusion_slots_.arm() : 0;
    }

    void occlusion_end(uint32_t id) override { occlusion_slots_.end(id); }

    bool occlusion_result(uint32_t id, uint64_t &samples) override
    {
        samples = kOcclusionUnknown;
        switch (occlusion_slots_.answer(id, engine_.completed())) {
        case OcclusionSlots::Answer::Waiting: return false;
        case OcclusionSlots::Answer::Unknown: return true;
        default: return read_occlusion(id - 1, samples);
        }
    }

    void occlusion_free(uint32_t id) override
    {
        uint64_t serial;
        if (occlusion_slots_.counted(id, serial) && engine_.completed() < serial) occlusion_retired_.push(id, serial);
        else release_occlusion(id);
    }

    /* ---- the backend's own ---- */

    bool start_occlusion(uint32_t &slot)
    {
        if (!occlusion_slots_.take(slot)) return false;
        engine_.list()->BeginQuery(occlusion_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, slot);
        return true;
    }

    void stop_occlusion(uint32_t slot)
    {
        ID3D12GraphicsCommandList *list = engine_.list();
        list->EndQuery(occlusion_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, slot);
        list->ResolveQueryData(occlusion_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, slot, 1, occlusion_readback_.Get(),
                               (UINT64)slot * 8);
        occlusion_slots_.recorded(slot, engine_.pending());
    }

    bool read_occlusion(uint32_t slot, uint64_t &samples)
    {
        std::memcpy(&samples, occlusion_bytes_ + (size_t)slot * 8, 8);
        return true;
    }

    void release_occlusion(uint32_t id) { occlusion_slots_.release(id); }

    bool occlusion_ready()
    {
        if (occlusion_bytes_) return true;
        if (occlusion_failed_) return false;
        occlusion_failed_ = true;
        ID3D12Device *device = engine_.device();
        D3D12_QUERY_HEAP_DESC heap = {D3D12_QUERY_HEAP_TYPE_OCCLUSION, OcclusionSlots::kSlots, 0};
        if (FAILED(device->CreateQueryHeap(&heap, IID_PPV_ARGS(&occlusion_heap_)))) return false;
        D3D12_HEAP_PROPERTIES properties = {D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC desc = {};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = (UINT64)OcclusionSlots::kSlots * 8;
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        void *mapped = nullptr;
        if (FAILED(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&occlusion_readback_))) ||
                FAILED(occlusion_readback_->Map(0, nullptr, &mapped)))
            return false;
        occlusion_bytes_ = (const uint8_t *)mapped;
        return true;
    }

    /* The timers armed since the last draw, started for the draw about to be
     * recorded: one set of queries, however many timers (Vulkan allows one
     * statistics query at a time). */
    void start_timer()
    {
        if (armed_.empty()) return;
        if (free_queries_.empty()) {
            for (uint32_t id : armed_) timers_[id].state = TimerState::Missed;
            armed_.clear();
            return;
        }
        uint32_t slot = free_queries_.back();
        free_queries_.pop_back();
        begin_queries(slot);
        Query &query = queries_[slot];
        query.open = true;
        query.timers = 0;
        for (uint32_t id : armed_) {
            timers_[id] = {TimerState::Begun, slot};
            query.timers++;
        }
        armed_.clear();
    }

    void begin_queries(uint32_t slot)
    {
        ID3D12GraphicsCommandList *list = engine_.list();
        list->EndQuery(timestamp_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2);
        list->BeginQuery(statistics_heap_.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, slot);
    }

    void end_queries(uint32_t slot)
    {
        ID3D12GraphicsCommandList *list = engine_.list();
        list->EndQuery(statistics_heap_.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, slot);
        list->EndQuery(timestamp_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
        list->ResolveQueryData(timestamp_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2, timer_readback_.Get(),
                               (UINT64)slot * 16);
        list->ResolveQueryData(statistics_heap_.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, slot, 1, timer_readback_.Get(),
                               (UINT64)kTimers * 16 + (UINT64)slot * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS));
    }

    bool read_queries(uint32_t slot, TimerResult &result)
    {
        const uint64_t *stamps = (const uint64_t *)(timer_bytes_ + (size_t)slot * 16);
        D3D12_QUERY_DATA_PIPELINE_STATISTICS statistics;
        std::memcpy(&statistics,
                    timer_bytes_ + (size_t)kTimers * 16 + (size_t)slot * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS),
                    sizeof statistics);
        result.seconds = stamps[1] < stamps[0] || !timer_frequency_ ? -1.0
                       : (double)(stamps[1] - stamps[0]) / (double)timer_frequency_;
        result.vertices = statistics.VSInvocations;
        result.primitives = statistics.GSInvocations;
        result.pixels = statistics.PSInvocations;
        return true;
    }

    void release_queries(uint32_t) {}

    /* The query heaps and readback buffer, made at the first timer. */
    bool timers_ready()
    {
        if (timers_failed_) return false;
        if (timer_readback_) return true;
        timers_failed_ = true;
        ID3D12Device *device = engine_.device();
        if (FAILED(engine_.queue()->GetTimestampFrequency(&timer_frequency_)) || !timer_frequency_) return false;
        D3D12_QUERY_HEAP_DESC heap = {D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kTimers * 2, 0};
        if (FAILED(device->CreateQueryHeap(&heap, IID_PPV_ARGS(&timestamp_heap_)))) return false;
        heap = {D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, kTimers, 0};
        if (FAILED(device->CreateQueryHeap(&heap, IID_PPV_ARGS(&statistics_heap_)))) return false;
        D3D12_HEAP_PROPERTIES properties = {D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC desc = {};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = (UINT64)kTimers * (16 + sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS));
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&timer_readback_))))
            return false;
        void *mapped = nullptr;
        if (FAILED(timer_readback_->Map(0, nullptr, &mapped))) {
            timer_readback_.Reset();
            return false;
        }
        timer_bytes_ = (const uint8_t *)mapped;
        timers_.assign(kTimers, Timer());
        queries_.assign(kTimers, Query());
        free_timers_.reserve(kTimers);
        free_queries_.reserve(kTimers);
        for (uint32_t i = kTimers; i-- > 0;) {
            free_timers_.push_back(i);
            free_queries_.push_back(i);
        }
        timers_failed_ = false;
        return true;
    }

    void transition(Tracked &data, D3D12_RESOURCE_STATES state)
    {
        if (data.pooled || !data.resource) return;
        if (data.staging) {
            if (data.staging_list != engine_.pending()) {
                data.staging_list = engine_.pending();
                data.staging_state = state;   /* implicit promotion from COMMON */
            } else if (data.staging_state != state) {
                barrier(data.resource.Get(), data.staging_state, state);
                data.staging_state = state;
            }
            return;
        }
        if (data.state == state) return;
        /* A read state already held covers a read state asked for. */
        if (!writable_state(state) && !writable_state(data.state) && (data.state & state) == state) return;
        barrier(data.resource.Get(), data.state, state);
        data.state = state;
    }

    void flush_barriers()
    {
        if (barriers_.empty()) return;
        counts.barriers += barriers_.size();
        engine_.list()->ResourceBarrier((UINT)barriers_.size(), barriers_.data());
        barriers_.clear();
    }

    /* Someone else recorded on the list (DLSS): its heaps, root signature
     * and pipeline are not ours any more. */
    void restore()
    {
        engine_.SetHeaps();
        new_list(this);
    }

    /* A texture going away that may be bound (a swap chain's buffers). */
    void forget(Texture *texture)
    {
        for (auto &target : targets_) if (target.get() == texture) { target = nullptr; targets_dirty_ = pipeline_dirty_ = true; }
        if (depth_.get() == texture) { depth_ = nullptr; targets_dirty_ = pipeline_dirty_ = true; }
        for (auto &bound : textures_) if (bound.get() == texture) { bound = nullptr; views_dirty_ = true; }
    }

    void background(bool on) { background_ = on; }
    bool left_out() const override { return left_out_; }
    void set_stand_in(gfx::Shader *shader) override
    {
        if (stand_in_.get() != shader) stand_in_ = static_cast<D12Shader *>(shader);
    }
    /* Those earlier runs used, made ahead: before any shader is created. */
    void open_notes()
    {
        notes_.open(nv2a_shader_cache_directory(), L"d3d12", "D3D12",
                    [this](const PipelineRecord &r, const Ref<D12VertexInput> &input, const Ref<D12Shader> &pixel,
                           const Ref<D12Shader> &geometry) { pipeline_threads().add(pipeline_job(r, input, pixel, geometry), gfx::PipelineTurn::Ahead); });
    }
    template <class Object> void arrived(const Ref<Object> &object) { notes_.arrived(object->content, object); }
    size_t pipeline_count() const { return pipelines_.size(); }
    size_t sampler_table_count() const { return sampler_tables_.size(); }

    struct Counts {
        uint64_t draws, pipeline_lookups, view_tables, sampler_tables, barriers, upload_copies;
        uint64_t pipelines_made, draws_waited;
        double pipeline_seconds, pipeline_longest;
    } counts = {};

private:
    struct ConstantSlot {
        Ref<D12Buffer> buffer;
        D3D12_GPU_VIRTUAL_ADDRESS direct = 0;
    };

    enum class TimerState : uint8_t { Free, Armed, Begun, Ended, Missed };
    struct Timer {
        TimerState state = TimerState::Free;
        uint32_t query = 0;   /* its queries, once begun */
    };
    struct Query {
        uint64_t serial = 0;   /* the submission its end is in */
        uint32_t timers = 0;   /* timers sharing it, not yet freed */
        bool open = false;
    };
    static constexpr uint32_t kTimers = 16384;   /* the profiler keeps up to 8192 in flight */
    ComPtr<ID3D12QueryHeap> timestamp_heap_, statistics_heap_;
    ComPtr<ID3D12Resource> timer_readback_;
    const uint8_t *timer_bytes_ = nullptr;
    UINT64 timer_frequency_ = 0;
    std::vector<Timer> timers_;
    std::vector<Query> queries_;
    std::vector<uint32_t> free_timers_, free_queries_, armed_;
    bool timers_failed_ = false;
    ComPtr<ID3D12QueryHeap> occlusion_heap_;
    ComPtr<ID3D12Resource> occlusion_readback_;
    const uint8_t *occlusion_bytes_ = nullptr;
    OcclusionSlots occlusion_slots_;
    OcclusionRetired occlusion_retired_;
    bool occlusion_failed_ = false;

    static void new_list(void *self)
    {
        D12Context *c = (D12Context *)self;
        c->views_dirty_ = c->samplers_dirty_ = c->targets_dirty_ = c->viewports_dirty_ = true;
        c->graphics_root_ = false;
        c->bound_pipeline_ = nullptr;
        c->sent_ = {};   /* all of it: a draw without buffers sends none, and is valid after */
        c->view_tables_.clear();
    }

    void barrier(ID3D12Resource *resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
    {
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = resource;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = before;
        b.Transition.StateAfter = after;
        barriers_.push_back(b);
    }

    void copied(Tracked &data) { if (data.staging) data.copy_fence = engine_.pending(); }

    /* Until the GPU is done with the copies into or out of a staging resource. */
    void wait_copies(Tracked &data)
    {
        if (data.copy_fence > engine_.completed()) engine_.Wait(data.copy_fence);
    }

    /* Upload memory of a list submitted since: its bytes into this list's
     * (a slow read of write-combined memory, but rare). */
    Upload current(const Upload &memory)
    {
        if (memory.serial == engine_.pending() || !memory.cpu) return memory;
        d12::Upload up = engine_.Allocate(memory.size, 256);
        if (!up.cpu) return memory;
        std::memcpy(up.cpu, memory.cpu, memory.size);
        counts.upload_copies++;
        Upload moved = memory;
        moved.cpu = up.cpu;
        moved.gpu = up.gpu;
        moved.buffer = up.resource;
        moved.offset = (uint32_t)up.offset;
        moved.serial = engine_.pending();
        return moved;
    }

    struct Slots {
        ConstantSlot *at[4];
        uint32_t count = 0;
        ConstantSlot **begin() { return at; }
        ConstantSlot **end() { return at + count; }
    };
    Slots slots_of(uint32_t stages, uint32_t slot)
    {
        Slots slots;
        if ((stages & VertexStage) && slot < 3) slots.at[slots.count++] = &vertex_constants_[slot];
        if ((stages & PixelStage) && slot < 3) slots.at[slots.count++] = &pixel_constants_[slot];
        if ((stages & GeometryStage) && slot < 1) slots.at[slots.count++] = &geometry_constants_[slot];
        if ((stages & ComputeStage) && slot < 2) slots.at[slots.count++] = &compute_constants_[slot];
        return slots;
    }

    static D3D12_GPU_VIRTUAL_ADDRESS constants_at(const ConstantSlot &slot, D3D12_GPU_VIRTUAL_ADDRESS zero)
    {
        if (slot.direct) return slot.direct;
        if (!slot.buffer) return zero;
        D3D12_GPU_VIRTUAL_ADDRESS at = slot.buffer->address();
        return at ? at : zero;
    }

    bool bound_as_target(D12Texture *texture) const
    {
        for (uint32_t i = 0; i < target_count_; i++) if (targets_[i].get() == texture) return true;
        return depth_.get() == texture;
    }

    /* A subresource of a texture, or of a staging texture's buffer by its footprint. */
    static D3D12_TEXTURE_COPY_LOCATION location(D12Texture *t, uint32_t sub, uint32_t plane)
    {
        D3D12_TEXTURE_COPY_LOCATION at = {};
        sub += plane * t->subresources;
        at.pResource = t->tracked.resource.Get();
        if (t->tracked.staging) {
            at.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            at.PlacedFootprint = t->footprints[sub];
        } else {
            at.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            at.SubresourceIndex = sub;
        }
        return at;
    }

    D3D12_PRIMITIVE_TOPOLOGY_TYPE topology_type() const
    {
        return topology_ == Topology::Points ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
             : topology_ == Topology::Lines ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    }

    /* A pipeline's description from its record and shaders. */
    std::unique_ptr<PipelineJob> pipeline_job(const PipelineRecord &r, const Ref<D12VertexInput> &input,
                                              const Ref<D12Shader> &pixel, const Ref<D12Shader> &geometry) const
    {
        const PipelineKey &key = r.key;
        std::unique_ptr<PipelineJob> job(new PipelineJob());
        job->hash = own_hash(r.hash);
        job->input = input;
        job->pixel = pixel;
        job->geometry = geometry;
        job->root = graphics_root_sig_;
        job->device = engine_.device();
        D3D12_GRAPHICS_PIPELINE_STATE_DESC &d = job->desc;
        d.pRootSignature = graphics_root_sig_;
        if (input) {
            d.VS = {input->bytecode.data(), input->bytecode.size()};
            d.InputLayout = {input->elements.data(), (UINT)input->elements.size()};
        }
        if (pixel) d.PS = {pixel->bytecode.data(), pixel->bytecode.size()};
        if (geometry) d.GS = {geometry->bytecode.data(), geometry->bytecode.size()};
        d.BlendState.AlphaToCoverageEnable = r.blend.alpha_to_coverage;
        for (int i = 0; i < 8; i++) {
            D3D12_RENDER_TARGET_BLEND_DESC &t = d.BlendState.RenderTarget[i];
            t.BlendEnable = r.blend.enable;
            t.SrcBlend = blend_of(r.blend.source); t.DestBlend = blend_of(r.blend.destination);
            t.BlendOp = blend_op_of(r.blend.operation);
            t.SrcBlendAlpha = blend_of(r.blend.source_alpha); t.DestBlendAlpha = blend_of(r.blend.destination_alpha);
            t.BlendOpAlpha = blend_op_of(r.blend.operation_alpha);
            t.LogicOp = D3D12_LOGIC_OP_NOOP;
            t.RenderTargetWriteMask = r.blend.write_mask;
        }
        d.SampleMask = UINT_MAX;
        d.RasterizerState.FillMode = r.raster.wireframe ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = r.raster.cull == Cull::Front ? D3D12_CULL_MODE_FRONT
                                   : r.raster.cull == Cull::Back ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
        d.RasterizerState.FrontCounterClockwise = r.raster.front_counter_clockwise;
        d.RasterizerState.DepthBias = r.raster.depth_bias;
        d.RasterizerState.DepthBiasClamp = r.raster.depth_bias_clamp;
        d.RasterizerState.SlopeScaledDepthBias = r.raster.slope_scaled_depth_bias;
        d.RasterizerState.DepthClipEnable = r.raster.depth_clip;
        d.RasterizerState.MultisampleEnable = r.raster.multisample;
        d.RasterizerState.AntialiasedLineEnable = r.raster.line_antialias;
        if (key.depth_format != DXGI_FORMAT_UNKNOWN) {
            d.DepthStencilState.DepthEnable = r.depth.depth_enable;
            d.DepthStencilState.DepthWriteMask = r.depth.depth_write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
            d.DepthStencilState.DepthFunc = compare_of(r.depth.depth_compare);
            d.DepthStencilState.StencilEnable = r.depth.stencil_enable;
            d.DepthStencilState.StencilReadMask = r.depth.stencil_read_mask;
            d.DepthStencilState.StencilWriteMask = r.depth.stencil_write_mask;
            const StencilFace *faces[2] = {&r.depth.front, &r.depth.back};
            D3D12_DEPTH_STENCILOP_DESC *to[2] = {&d.DepthStencilState.FrontFace, &d.DepthStencilState.BackFace};
            for (int i = 0; i < 2; i++)
                *to[i] = {stencil_of(faces[i]->fail), stencil_of(faces[i]->depth_fail), stencil_of(faces[i]->pass),
                          compare_of(faces[i]->compare)};
        }
        d.PrimitiveTopologyType = (D3D12_PRIMITIVE_TOPOLOGY_TYPE)key.type;
        d.NumRenderTargets = key.targets;
        for (uint32_t i = 0; i < key.targets; i++) d.RTVFormats[i] = key.formats[i];
        d.DSVFormat = key.depth_format;
        d.SampleDesc.Count = key.samples;
        return job;
    }

    /* The worker threads serve every device there is, each with its own. */
    uint64_t own_hash(uint64_t hash) const { return hash ^ (serial_ * 0x9E3779B97F4A7C15ull); }

    ID3D12PipelineState *pipeline()
    {
        PipelineKey key;
        std::memset(&key, 0, sizeof key);
        key.input = input_ ? input_->content : 0;
        key.pixel = pixel_ ? pixel_->content : 0;
        key.geometry = geometry_ ? geometry_->content : 0;
        key.blend = blend_hash_; key.raster = raster_hash_; key.depth = depth_hash_;
        key.type = topology_type();
        key.samples = 1;
        for (uint32_t i = 0; i < target_count_; i++)
            if (targets_[i]) {
                key.formats[i] = targets_[i]->rtv_format;
                key.targets = i + 1;
                key.samples = targets_[i]->desc().samples;
            }
        if (depth_) { key.depth_format = depth_->dsv_format; key.samples = depth_->desc().samples; }
        const uint64_t content = d12::HashBytes(&key, sizeof key), hash = own_hash(content);
        const uint64_t stand_in = stand_in_ ? stand_in_->content : 0;
        const bool stands_in = stand_in && key.pixel == stand_in;
        standing_in_ = false;
        auto record = [&] {
            PipelineRecord r;
            std::memset((void *)&r, 0, sizeof r);
            r.hash = content; r.key = key;
            r.blend = blend_; r.raster = raster_; r.depth = depth_state_;
            return r;
        };
        auto use = [&](MadePipeline &one) {
            /* A stand-in's is not made ahead: by the next run the draw's
             * own shader is on disk, and it takes far longer. */
            if (!one.noted && one.state) { one.noted = true; if (!stands_in) notes_.note(record()); }
            return one.state.Get();
        };
        /* Any the threads have made, into the cache. */
        auto collect = [&] {
            std::vector<std::unique_ptr<PipelineJob>> made;
            pipeline_threads().take(made);
            for (auto &job : made) {
                if (FAILED(job->result)) report_pipeline_failure(job->result, job->desc.NumRenderTargets, (int)job->desc.DSVFormat);
                pipelines_.emplace(job->hash, MadePipeline{job->made});   /* kept, one made here meanwhile: the GPU may be at it */
                count_made(job->seconds);
            }
        };
        /* One the driver would not make: the stand-in's for good, not a draw
         * left out for good. */
        auto settled = [&](MadePipeline &one) -> ID3D12PipelineState * {
            const bool replaceable = background_ && stand_in && !stands_in && gfx::stand_ins_made();
            if (!replaceable || (one.state && !gfx::pipelines_refused_for_test())) return use(one);
            if (!one.noted) { one.noted = true; gfx::report_replaced("D3D12"); }
            PipelineRecord other = record();
            other.key.pixel = stand_in;
            other.hash = d12::HashBytes(&other.key, sizeof other.key);
            auto drawn = pipelines_.find(own_hash(other.hash));
            if (drawn == pipelines_.end()) { collect(); drawn = pipelines_.find(own_hash(other.hash)); }
            if (drawn == pipelines_.end()) {
                if (!pipeline_threads().want(own_hash(other.hash)))
                    pipeline_threads().add(pipeline_job(other, input_, stand_in_, geometry_), gfx::PipelineTurn::Wanted);
                counts.draws_waited++;
            }
            standing_in_ = true;   /* looked for again at the next draw */
            return drawn == pipelines_.end() ? nullptr : drawn->second.state.Get();
        };
        auto found = pipelines_.find(hash);
        if (found != pipelines_.end()) return settled(found->second);
        collect();
        found = pipelines_.find(hash);
        if (found != pipelines_.end()) return settled(found->second);
        if (background_ && gfx::pipelines_in_background()) {
            if (stands_in && !gfx::stand_ins_made()) { counts.draws_waited++; return nullptr; }
            if (!pipeline_threads().want(hash)) pipeline_threads().add(pipeline_job(record(), input_, pixel_, geometry_),
                                                                        stands_in ? gfx::PipelineTurn::StandIn : gfx::PipelineTurn::Wanted);
            /* Meanwhile the stand-in's, which has drawn it until now. */
            if (stand_in && !stands_in) {
                PipelineKey other = key;
                other.pixel = stand_in;
                auto drawn = pipelines_.find(own_hash(d12::HashBytes(&other, sizeof other)));
                if (drawn != pipelines_.end() && drawn->second.state) {
                    standing_in_ = true;
                    return drawn->second.state.Get();
                }
            }
            counts.draws_waited++;
            return nullptr;
        }
        /* Here and now (a pass of the renderer's own, which must not be
         * skipped: made again even when the threads have it in hand). */
        auto job = pipeline_job(record(), input_, pixel_, geometry_);
        job->make();
        count_made(job->seconds);
        if (FAILED(job->result)) report_pipeline_failure(job->result, key.targets, (int)key.depth_format);
        return use(pipelines_[hash] = MadePipeline{job->made});
    }

    void count_made(double seconds)
    {
        counts.pipelines_made++;
        counts.pipeline_seconds += seconds;
        counts.pipeline_longest = std::max(counts.pipeline_longest, seconds);
    }

    bool prepare_draw()
    {
        /* Every resource the draw touches, in the state it needs. */
        for (uint32_t i = 0; i < target_count_; i++)
            if (targets_[i]) transition(targets_[i]->tracked, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (depth_) transition(depth_->tracked, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        for (auto &texture : textures_) if (texture) transition(texture->tracked, kShaderRead);
        if (vertex_buffer_) transition(vertex_buffer_->tracked, kBufferRead);
        if (index_buffer_) transition(index_buffer_->tracked, kBufferRead);
        for (ConstantSlot *slots : {vertex_constants_, pixel_constants_})
            for (int i = 0; i < 3; i++) if (slots[i].buffer) transition(slots[i].buffer->tracked, kBufferRead);
        if (geometry_constants_[0].buffer) transition(geometry_constants_[0].buffer->tracked, kBufferRead);
        flush_barriers();

        counts.draws++;
        left_out_ = false;
        if (pipeline_dirty_ || !current_pipeline_) {
            counts.pipeline_lookups++;
            current_pipeline_ = pipeline();
            pipeline_dirty_ = standing_in_;   /* looked for again at the next draw */
        }
        ID3D12PipelineState *state = current_pipeline_;
        if (!state) {
            pipeline_dirty_ = true;   /* a background one may be ready by the next draw */
            left_out_ = true;
            return false;
        }
        ID3D12GraphicsCommandList *list = engine_.list();
        /* The descriptor tables first: making room for one can submit the
         * list and begin another, which forgets everything set on the old
         * one. The samplers before the views: starting the sampler heap over
         * waits for the GPU, which begins a new list and asks for the views
         * again. */
        if (samplers_dirty_) {
            counts.sampler_tables++;
            uint64_t ids[4];
            for (int i = 0; i < 4; i++) ids[i] = samplers_[i] ? samplers_[i]->id : 0;
            uint64_t hash = d12::HashBytes(ids, sizeof ids);
            auto found = sampler_tables_.find(hash);
            uint32_t at;
            if (found != sampler_tables_.end()) at = found->second;
            else {
                if (sampler_next_ + 4 > 2048) {   /* full: start over once the GPU is done with them */
                    engine_.WaitIdle();
                    sampler_tables_.clear();
                    sampler_next_ = 0;
                }
                at = sampler_next_;
                sampler_next_ += 4;
                for (int i = 0; i < 4; i++) {
                    D3D12_CPU_DESCRIPTOR_HANDLE to = engine_.sampler_heap()->GetCPUDescriptorHandleForHeapStart();
                    to.ptr += (SIZE_T)(at + i) * engine_.sampler_step();
                    engine_.device()->CopyDescriptorsSimple(1, to, samplers_[i] ? samplers_[i]->handle : default_sampler_,
                                                            D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
                }
                sampler_tables_[hash] = at;
            }
            sampler_table_ = engine_.sampler_heap()->GetGPUDescriptorHandleForHeapStart();
            sampler_table_.ptr += (UINT64)at * engine_.sampler_step();
            samplers_dirty_ = false;
        }
        if (views_dirty_) {
            uint64_t ids[kTextureSlots];
            for (uint32_t i = 0; i < kTextureSlots; i++) ids[i] = textures_[i] ? textures_[i]->id : 0;
            uint64_t hash = d12::HashBytes(ids, sizeof ids);
            auto found = view_tables_.find(hash);
            if (found != view_tables_.end()) view_table_ = found->second;
            else {
                counts.view_tables++;
                uint32_t at = engine_.AllocateViews(kTextureSlots);   /* may begin a new list, which forgets the tables */
                D3D12_CPU_DESCRIPTOR_HANDLE sources[kTextureSlots];
                UINT ones[kTextureSlots];
                for (uint32_t i = 0; i < kTextureSlots; i++) {
                    sources[i] = textures_[i] && textures_[i]->srv.ptr ? textures_[i]->srv : engine_.null_views[i];
                    ones[i] = 1;
                }
                D3D12_CPU_DESCRIPTOR_HANDLE target = engine_.ViewCpu(at);
                UINT all = kTextureSlots;
                engine_.device()->CopyDescriptors(1, &target, &all, kTextureSlots, sources, ones, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                view_table_ = engine_.ViewGpu(at);
                view_tables_[hash] = view_table_;
            }
            views_dirty_ = false;
        }
        list = engine_.list();
        if (!graphics_root_) {
            list->SetGraphicsRootSignature(graphics_root_sig_);
            graphics_root_ = true;
        }
        if (state != bound_pipeline_) { list->SetPipelineState(state); bound_pipeline_ = state; }
        /* What the list has not been given yet (all of it on a new list). */
        const bool fresh = !sent_.valid;
        const D3D12_GPU_VIRTUAL_ADDRESS zero = zero_constants_->GetGPUVirtualAddress();
        const ConstantSlot *slots[7] = {&vertex_constants_[0], &vertex_constants_[1], &vertex_constants_[2],
                                        &pixel_constants_[0], &pixel_constants_[1], &pixel_constants_[2],
                                        &geometry_constants_[0]};
        for (uint32_t i = 0; i < 7; i++) {
            D3D12_GPU_VIRTUAL_ADDRESS at = constants_at(*slots[i], zero);
            if (fresh || at != sent_.constants[i]) {
                list->SetGraphicsRootConstantBufferView(i, at);
                sent_.constants[i] = at;
            }
        }
        if (fresh || view_table_.ptr != sent_.views.ptr) {
            list->SetGraphicsRootDescriptorTable(7, view_table_);
            sent_.views = view_table_;
        }
        if (fresh || sampler_table_.ptr != sent_.samplers.ptr) {
            list->SetGraphicsRootDescriptorTable(8, sampler_table_);
            sent_.samplers = sampler_table_;
        }
        if (targets_dirty_) {
            D3D12_CPU_DESCRIPTOR_HANDLE handles[8];
            UINT count = 0;
            for (uint32_t i = 0; i < target_count_; i++)
                if (targets_[i]) handles[count++] = targets_[i]->rtv;
            D3D12_CPU_DESCRIPTOR_HANDLE depth = depth_ ? depth_->dsv : D3D12_CPU_DESCRIPTOR_HANDLE{};
            list->OMSetRenderTargets(count, count ? handles : nullptr, FALSE, depth_ ? &depth : nullptr);
            targets_dirty_ = false;
        }
        if (viewports_dirty_) {
            list->RSSetViewports(1, &viewport_);
            D3D12_RECT all = {0, 0, D3D12_VIEWPORT_BOUNDS_MAX, D3D12_VIEWPORT_BOUNDS_MAX};
            list->RSSetScissorRects(1, raster_.scissor ? &scissor_ : &all);
            viewports_dirty_ = false;
        }
        if (fresh || std::memcmp(blend_factor_, sent_.blend_factor, sizeof blend_factor_)) {
            list->OMSetBlendFactor(blend_factor_);
            std::memcpy(sent_.blend_factor, blend_factor_, sizeof blend_factor_);
        }
        if (fresh || stencil_ref_ != sent_.stencil_ref) {
            list->OMSetStencilRef(stencil_ref_);
            sent_.stencil_ref = stencil_ref_;
        }
        D3D12_PRIMITIVE_TOPOLOGY topology = topology_ == Topology::Points ? D3D_PRIMITIVE_TOPOLOGY_POINTLIST
                                          : topology_ == Topology::Lines ? D3D_PRIMITIVE_TOPOLOGY_LINELIST
                                          : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        if (fresh || topology != sent_.topology) {
            list->IASetPrimitiveTopology(topology);
            sent_.topology = topology;
        }
        if (vertex_view_.BufferLocation && (fresh || std::memcmp(&vertex_view_, &sent_.vertices, sizeof vertex_view_))) {
            list->IASetVertexBuffers(0, 1, &vertex_view_);
            sent_.vertices = vertex_view_;
        }
        if (has_indices_ && (fresh || std::memcmp(&index_view_, &sent_.indices, sizeof index_view_))) {
            list->IASetIndexBuffer(&index_view_);
            sent_.indices = index_view_;
        }
        sent_.valid = true;
        return true;
    }

    d12::Engine &engine_;
    ID3D12RootSignature *graphics_root_sig_, *compute_root_sig_;
    std::vector<D3D12_RESOURCE_BARRIER> barriers_;
    /* What the renderer has bound. */
    Ref<D12Texture> targets_[8], depth_;
    uint32_t target_count_ = 0;
    Ref<D12VertexInput> input_;
    Ref<D12Shader> pixel_, geometry_, compute_;
    Topology topology_ = Topology::Triangles;
    BlendDesc blend_;
    RasterDesc raster_;
    DepthDesc depth_state_;
    StateKey blend_key_ = blend_key(BlendDesc()), raster_key_ = raster_key(RasterDesc()),
                depth_key_ = depth_key(DepthDesc());
    uint64_t blend_hash_ = hash_of(blend_key_), raster_hash_ = hash_of(raster_key_), depth_hash_ = hash_of(depth_key_);
    float blend_factor_[4] = {1, 1, 1, 1};
    uint32_t stencil_ref_ = 0;
    Ref<D12Texture> textures_[kTextureSlots];
    Ref<D12Sampler> samplers_[4];
    ConstantSlot vertex_constants_[3], pixel_constants_[3], geometry_constants_[1], compute_constants_[2];
    Ref<D12Buffer> vertex_buffer_, index_buffer_, storage_;
    D3D12_VERTEX_BUFFER_VIEW vertex_view_ = {};
    D3D12_INDEX_BUFFER_VIEW index_view_ = {};
    bool has_indices_ = false;
    D3D12_VIEWPORT viewport_ = {};
    D3D12_RECT scissor_ = {};
    /* What the list being recorded has. */
    bool views_dirty_ = true, samplers_dirty_ = true, targets_dirty_ = true, viewports_dirty_ = true;
    bool graphics_root_ = false;
    ID3D12PipelineState *bound_pipeline_ = nullptr;
    bool pipeline_dirty_ = true;
    ID3D12PipelineState *current_pipeline_ = nullptr;
    struct Sent {
        bool valid = false;
        D3D12_GPU_VIRTUAL_ADDRESS constants[7] = {};
        D3D12_GPU_DESCRIPTOR_HANDLE views = {}, samplers = {};
        float blend_factor[4] = {};
        uint32_t stencil_ref = 0;
        D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
        D3D12_VERTEX_BUFFER_VIEW vertices = {};
        D3D12_INDEX_BUFFER_VIEW indices = {};
    } sent_;
    D3D12_GPU_DESCRIPTOR_HANDLE view_table_ = {}, sampler_table_ = {};
    struct MadePipeline {
        ComPtr<ID3D12PipelineState> state;
        bool noted = false;   /* used in this run, and in its notes */
    };
    std::unordered_map<uint64_t, MadePipeline> pipelines_;
    const uint64_t serial_ = next_id++;
    PipelineNotes<PipelineRecord, D12VertexInput, D12Shader> notes_;
    bool background_ = false;
    gfx::Ref<D12Shader> stand_in_;
    bool left_out_ = false;
    bool standing_in_ = false;   /* the current pipeline is the stand-in's */
    std::unordered_map<uint64_t, uint32_t> sampler_tables_;
    /* View tables made on the list being recorded, by their textures' ids. */
    std::unordered_map<uint64_t, D3D12_GPU_DESCRIPTOR_HANDLE> view_tables_;
    uint32_t sampler_next_ = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE default_sampler_ = {};
    ComPtr<ID3D12Resource> zero_constants_;
};

/* ---- the swap chain ------------------------------------------------------ */

class D12Device;
void report_stats(D12Device *device);

class D12SwapChain final : public SwapChain {
public:
    D12SwapChain(D12Device *device, d12::Engine &engine, D12Context &context) : device_(device), engine_(engine), context_(context) {}
    ~D12SwapChain() override { release_buffers(); }

    ComPtr<IDXGISwapChain3> chain;
    UINT flags = 0;

    bool make_buffers()
    {
        DXGI_SWAP_CHAIN_DESC1 d = {};
        chain->GetDesc1(&d);
        buffers_.clear();
        for (UINT i = 0; i < d.BufferCount; i++) {
            ComPtr<ID3D12Resource> resource;
            if (FAILED(chain->GetBuffer(i, IID_PPV_ARGS(&resource)))) return false;
            TextureDesc desc;
            desc.width = d.Width; desc.height = d.Height; desc.format = Format::BGRA8; desc.usage = RenderTarget;
            auto texture = Ref<D12Texture>::adopt(new D12Texture(&engine_, desc));
            texture->tracked.resource = resource;
            texture->tracked.state = D3D12_RESOURCE_STATE_PRESENT;
            texture->resource_desc = resource->GetDesc();
            texture->rtv = engine_.cpu_targets.Allocate();
            texture->rtv_format = DXGI_FORMAT_B8G8R8A8_UNORM;
            D3D12_RENDER_TARGET_VIEW_DESC view = {};
            view.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            engine_.device()->CreateRenderTargetView(resource.Get(), &view, texture->rtv);
            buffers_.push_back(texture);
        }
        return true;
    }

    Texture *back_buffer() override
    {
        UINT index = chain->GetCurrentBackBufferIndex();
        return index < buffers_.size() ? buffers_[index].get() : nullptr;
    }

    bool resize(uint32_t width, uint32_t height) override
    {
        release_buffers();
        if (FAILED(chain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, flags))) return false;
        return make_buffers();
    }

    bool present(int interval) override
    {
        report_stats(device_);
        D12Texture *back = static_cast<D12Texture *>(back_buffer());
        if (back) context_.transition(back->tracked, D3D12_RESOURCE_STATE_PRESENT);
        context_.flush_barriers();
        engine_.Submit();
        UINT present_flags = interval == 0 && (flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) ? DXGI_PRESENT_ALLOW_TEARING : 0;
        ULONGLONG started = GetTickCount64();
        HRESULT result = chain->Present((UINT)interval, present_flags);
        ULONGLONG took = GetTickCount64() - started;
        if (took >= 100) {
            static unsigned reported;
            if (reported++ < 32)
                std::fprintf(stderr, "[D3D12] the swap chain's Present took %llu ms (0x%08X)\n", (unsigned long long)took,
                             (unsigned)result);
        }
        /* No more frames ahead of the GPU than the renderer asked for. */
        present_fences_[presents_ % 8] = engine_.submitted();
        presents_++;
        uint32_t latency = std::min<uint32_t>(max_latency_, 7);
        if (presents_ > latency) engine_.Wait(present_fences_[(presents_ - 1 - latency) % 8]);
        return result != DXGI_ERROR_DEVICE_REMOVED && result != DXGI_ERROR_DEVICE_RESET;
    }

    void set_maximum_latency(uint32_t frames) override { max_latency_ = frames ? frames : 3; }

private:
    /* The buffers let go of everywhere, so that the chain can resize. */
    void release_buffers()
    {
        engine_.WaitIdle();
        for (auto &buffer : buffers_) context_.forget(buffer.get());
        buffers_.clear();
        engine_.WaitIdle();   /* their resources retired, now released */
    }

    D12Device *device_;
    d12::Engine &engine_;
    D12Context &context_;
    std::vector<Ref<D12Texture>> buffers_;
    uint64_t present_fences_[8] = {};
    uint32_t presents_ = 0, max_latency_ = 3;
};

/* ---- the device ---------------------------------------------------------- */

class D12Device final : public Device {
public:
    bool init(IDXGIAdapter1 *chosen)
    {
        adapter_ = chosen;
        if (!adapter_) {
            ComPtr<IDXGIFactory1> factory;
            if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumAdapters1(0, &adapter_)))
                return false;
        }
        if (!engine_.Init(adapter_.Get()) || !make_root_signatures()) return false;
        context_.reset(new D12Context(engine_, graphics_root_.Get(), compute_root_.Get()));
        context_->open_notes();
        DXGI_ADAPTER_DESC1 desc = {};
        if (SUCCEEDED(adapter_->GetDesc1(&desc))) {
            capabilities_.vendor = desc.VendorId;
            capabilities_.device = desc.DeviceId;
            capabilities_.video_memory = desc.DedicatedVideoMemory;
            WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, capabilities_.name, sizeof capabilities_.name - 1,
                                nullptr, nullptr);
        }
        auto multisampled = [&](UINT samples) {
            for (DXGI_FORMAT format : {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_D24_UNORM_S8_UINT}) {
                D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS data = {format, samples};
                if (FAILED(engine_.device()->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &data, sizeof data)) ||
                        !data.NumQualityLevels)
                    return false;
            }
            return true;
        };
        capabilities_.msaa_2x = multisampled(2);
        capabilities_.msaa_4x = multisampled(4);
        capabilities_.msaa_8x = multisampled(8);
        capabilities_.constant_offsets = true;
        make_access();
        return true;
    }

    Api api() const override { return Api::D3D12; }
    const Capabilities &capabilities() const override { return capabilities_; }
    Context &context() override { return *context_; }

    Ref<Texture> create_texture(const TextureDesc &desc, const SubresourceData *data) override
    {
        ID3D12Device *d = engine_.device();
        auto texture = Ref<D12Texture>::adopt(new D12Texture(&engine_, desc));
        uint32_t faces = desc.type == TextureType::Cube ? 6 : 1;
        uint32_t mips = desc.mips;
        if (!mips) {   /* the full chain */
            uint32_t size = std::max(desc.width, desc.height);
            for (mips = 1; size > 1; size >>= 1) mips++;
        }
        D3D12_RESOURCE_DESC r = {};
        r.Dimension = desc.type == TextureType::Volume ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        r.Width = desc.width; r.Height = desc.height;
        r.DepthOrArraySize = (UINT16)(desc.type == TextureType::Volume ? desc.depth : faces);
        r.MipLevels = (UINT16)mips;
        r.Format = resource_format(desc.format, true);
        r.SampleDesc.Count = std::max<uint32_t>(desc.samples, 1);
        r.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        if (desc.usage & RenderTarget) r.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (desc.usage & DepthStencil) r.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        if (desc.usage & Storage) r.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        texture->resource_desc = r;
        texture->subresources = desc.type == TextureType::Volume ? mips : mips * faces;
        D3D12_FEATURE_DATA_FORMAT_INFO info = {r.Format, 0};
        if (SUCCEEDED(d->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &info, sizeof info)) && info.PlaneCount > 1)
            texture->planes = info.PlaneCount;
        uint32_t count = texture->subresources * texture->planes;

        if (desc.usage & Staging) {
            /* A buffer laid out as the texture's subresources are for a copy,
             * in system memory the CPU reads cached; a buffer in COMMON
             * promotes to either copy state on its own. */
            r.Flags = D3D12_RESOURCE_FLAG_NONE;
            texture->resource_desc = r;
            UINT64 total = 0;
            texture->footprints.resize(count);
            texture->rows.resize(count);
            texture->row_bytes.resize(count);
            d->GetCopyableFootprints(&r, 0, count, 0, texture->footprints.data(), texture->rows.data(),
                                     texture->row_bytes.data(), &total);
            if (texture->planes == 2) {
                texture->packed_pitch = texture->footprints[0].Footprint.Width * d12::PackedTexelBytes(r.Format);
                texture->packed.resize((size_t)texture->packed_pitch * texture->rows[0]);
            }
            D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK, D3D12_MEMORY_POOL_L0};
            D3D12_RESOURCE_DESC buffer = buffer_desc(total);
            if (FAILED(d->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                  IID_PPV_ARGS(&texture->tracked.resource))) ||
                    FAILED(texture->tracked.resource->Map(0, nullptr, (void **)&texture->mapped)))
                return nullptr;
            texture->tracked.staging = true;
            return texture;
        }

        D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_STATES state = data ? D3D12_RESOURCE_STATE_COPY_DEST
                                    : (desc.usage & DepthStencil) ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_COMMON;
        HRESULT result = d->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &r, state, nullptr,
                                                    IID_PPV_ARGS(&texture->tracked.resource));
        if (FAILED(result)) {
            std::fprintf(stderr, "[D3D12] texture %ux%u format %d: 0x%08X\n", desc.width, desc.height, (int)r.Format,
                         (unsigned)result);
            return nullptr;
        }
        texture->tracked.state = state;
        if (desc.usage & Dynamic) {   /* its upload layout, for map */
            texture->footprints.resize(texture->subresources);
            texture->rows.resize(texture->subresources);
            texture->row_bytes.resize(texture->subresources);
            d->GetCopyableFootprints(&r, 0, texture->subresources, 0, texture->footprints.data(), texture->rows.data(),
                                     texture->row_bytes.data(), &texture->footprint_total);
        }
        if (data) upload_initial(*texture, data);
        make_views(*texture);
        return texture;
    }

    Ref<Buffer> create_buffer(const BufferDesc &desc, const void *data) override
    {
        ID3D12Device *d = engine_.device();
        auto buffer = Ref<D12Buffer>::adopt(new D12Buffer(&engine_, desc));
        uint64_t bytes = desc.bytes;
        if (desc.usage & ConstantBuffer) bytes = (bytes + 255) & ~255ull;
        buffer->bytes = bytes;
        if (desc.usage & StagingBuffer) {
            D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK, D3D12_MEMORY_POOL_L0};
            D3D12_RESOURCE_DESC r = buffer_desc(bytes);
            if (FAILED(d->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &r, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                  IID_PPV_ARGS(&buffer->tracked.resource))) ||
                    FAILED(buffer->tracked.resource->Map(0, nullptr, (void **)&buffer->mapped)))
                return nullptr;
            buffer->tracked.staging = true;
            return buffer;
        }
        /* Small, immutable vertices and indices (the geometry cache holds
         * thousands): a slot in a shared page, filled by the init list. */
        if (data && !(desc.usage & (ConstantBuffer | StorageBuffer)) && bytes <= d12::Engine::kPoolLargest &&
                engine_.AllocatePooled(bytes, buffer->slot, buffer->where)) {
            buffer->tracked.pooled = true;
            d12::Upload up = engine_.Allocate(bytes);
            if (!up.cpu) return nullptr;
            std::memcpy(up.cpu, data, desc.bytes);
            engine_.InitList()->CopyBufferRegion(buffer->where.resource, buffer->where.offset, up.resource, up.offset,
                                                 desc.bytes);
            return buffer;
        }
        D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC r = buffer_desc(bytes, (desc.usage & StorageBuffer) ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
                                                                                : D3D12_RESOURCE_FLAG_NONE);
        D3D12_RESOURCE_STATES state = data ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON;
        if (FAILED(d->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &r, state, nullptr,
                                              IID_PPV_ARGS(&buffer->tracked.resource))))
            return nullptr;
        buffer->tracked.state = state;
        if (data) {
            d12::Upload up = engine_.Allocate(desc.bytes);
            if (!up.cpu) return nullptr;
            std::memcpy(up.cpu, data, desc.bytes);
            context_->flush_barriers();
            engine_.list()->CopyBufferRegion(buffer->tracked.resource.Get(), 0, up.resource, up.offset, desc.bytes);
        }
        return buffer;
    }

    Ref<Sampler> create_sampler(const SamplerDesc &s) override
    {
        D3D12_SAMPLER_DESC d = {};
        bool comparison = s.compare != Compare::Never;
        D3D12_FILTER_REDUCTION_TYPE reduction = comparison ? D3D12_FILTER_REDUCTION_TYPE_COMPARISON
                                                           : D3D12_FILTER_REDUCTION_TYPE_STANDARD;
        if (s.anisotropy >= 2) {
            d.Filter = comparison ? D3D12_FILTER_COMPARISON_ANISOTROPIC : D3D12_FILTER_ANISOTROPIC;
            d.MaxAnisotropy = s.anisotropy;
        } else {
            auto type = [](Filter f) { return f == Filter::Linear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT; };
            d.Filter = D3D12_ENCODE_BASIC_FILTER(type(s.min), type(s.mag), type(s.mip), reduction);
            d.MaxAnisotropy = 1;
        }
        d.AddressU = address_of(s.u); d.AddressV = address_of(s.v); d.AddressW = address_of(s.w);
        d.MipLODBias = s.mip_bias;
        d.ComparisonFunc = comparison ? compare_of(s.compare) : D3D12_COMPARISON_FUNC_NEVER;
        std::memcpy(d.BorderColor, s.border, sizeof d.BorderColor);
        d.MinLOD = s.min_lod; d.MaxLOD = s.max_lod;
        auto sampler = Ref<D12Sampler>::adopt(new D12Sampler(&engine_));
        sampler->handle = engine_.cpu_samplers.Allocate();
        engine_.device()->CreateSampler(&d, sampler->handle);
        return sampler;
    }

    Ref<Shader> create_shader(Stage stage, const void *code, size_t size) override
    {
        if (!code || !size) return nullptr;
        auto shader = Ref<D12Shader>::adopt(new D12Shader(stage, code, size));
        if (stage != Stage::Compute) context_->arrived(shader);
        return shader;
    }

    Ref<VertexInput> create_input(const void *code, size_t size, const VertexAttribute *attributes, uint32_t count,
                                  uint32_t) override
    {
        if (!code || !size) return nullptr;
        auto input = Ref<D12VertexInput>::adopt(new D12VertexInput());
        input->bytecode.assign((const uint8_t *)code, (const uint8_t *)code + size);
        input->names.reserve(count);
        for (uint32_t i = 0; i < count; i++) input->names.emplace_back(attributes[i].semantic);
        static const DXGI_FORMAT formats[] = {DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32G32B32_FLOAT,
                                              DXGI_FORMAT_R32G32B32A32_FLOAT};
        for (uint32_t i = 0; i < count; i++) {
            D3D12_INPUT_ELEMENT_DESC e = {};
            e.SemanticName = input->names[i].c_str();
            e.SemanticIndex = attributes[i].index;
            e.Format = formats[std::min<uint32_t>(std::max<uint32_t>(attributes[i].components, 1), 4) - 1];
            e.AlignedByteOffset = attributes[i].offset;
            e.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
            input->elements.push_back(e);
        }
        input->content = d12::HashBytes(code, size);
        for (const D3D12_INPUT_ELEMENT_DESC &e : input->elements) {
            const uint32_t layout[] = {e.SemanticIndex, (uint32_t)e.Format, e.AlignedByteOffset};
            input->content = d12::HashBytes(e.SemanticName, std::strlen(e.SemanticName) + 1, input->content);
            input->content = d12::HashBytes(layout, sizeof layout, input->content);
        }
        context_->arrived(input);
        return input;
    }

    Ref<SwapChain> create_swap_chain(void *window, uint32_t width, uint32_t height) override
    {
        ComPtr<IDXGIFactory2> factory;
        if (FAILED(adapter_->GetParent(IID_PPV_ARGS(&factory)))) return nullptr;
        auto chain = Ref<D12SwapChain>::adopt(new D12SwapChain(this, engine_, *context_));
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
        ComPtr<IDXGISwapChain1> chain1;
        if (FAILED(factory->CreateSwapChainForHwnd(engine_.queue(), hwnd, &desc, nullptr, nullptr, &chain1)) ||
                FAILED(chain1.As(&chain->chain)))
            return nullptr;
        /* The window toggles its own borderless fullscreen; DXGI's exclusive
         * mode switch would fight it. */
        factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
        if (!chain->make_buffers()) return nullptr;
        return chain;
    }

    void background_pipelines(bool on) override { context_->background(on); }

    void stats(char *text, size_t size) override
    {
        if (!size) return;
        std::snprintf(text, size, "%zu pipeline states, %zu sampler tables, %zu resources to let go, %zu buffer pages",
                      context_->pipeline_count(), context_->sampler_table_count(), engine_.retired_count(),
                      engine_.pool_pages());
    }

    bool lost() override { return FAILED(engine_.device()->GetDeviceRemovedReason()); }
    uint32_t lost_code() override { return (uint32_t)engine_.device()->GetDeviceRemovedReason(); }
    void lose() override
    {
        ComPtr<ID3D12Device5> device;
        if (SUCCEEDED(engine_.device()->QueryInterface(IID_PPV_ARGS(&device)))) device->RemoveDevice();
    }

    const Nv2aD3D12Access *access() const { return &access_; }
    IDXGIAdapter1 *adapter() const { return adapter_.Get(); }
    D12Context &own_context() { return *context_; }

private:
    bool make_root_signatures()
    {
        /* Graphics: vertex b0-b2, pixel b0-b2, geometry b0 as root constant
         * buffers; the pixel shader's t0-t15 and s0-s3 as tables. */
        static_assert(std::extent_v<decltype(engine_.null_views)> == kTextureSlots, "an empty view for each");
        D3D12_DESCRIPTOR_RANGE views = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kTextureSlots, 0, 0, 0};
        D3D12_DESCRIPTOR_RANGE samplers = {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 4, 0, 0, 0};
        D3D12_ROOT_PARAMETER parameters[9] = {};
        const D3D12_SHADER_VISIBILITY stages[] = {D3D12_SHADER_VISIBILITY_VERTEX, D3D12_SHADER_VISIBILITY_VERTEX,
                                                  D3D12_SHADER_VISIBILITY_VERTEX, D3D12_SHADER_VISIBILITY_PIXEL,
                                                  D3D12_SHADER_VISIBILITY_PIXEL, D3D12_SHADER_VISIBILITY_PIXEL,
                                                  D3D12_SHADER_VISIBILITY_GEOMETRY};
        const UINT registers[] = {0, 1, 2, 0, 1, 2, 0};
        for (int i = 0; i < 7; i++) {
            parameters[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            parameters[i].Descriptor.ShaderRegister = registers[i];
            parameters[i].ShaderVisibility = stages[i];
        }
        parameters[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[7].DescriptorTable = {1, &views};
        parameters[7].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        parameters[8].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[8].DescriptorTable = {1, &samplers};
        parameters[8].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC graphics = {9, parameters, 0, nullptr,
                                              D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
        /* Compute: b0-b1 and u0, all at the root. */
        D3D12_ROOT_PARAMETER compute_parameters[3] = {};
        for (int i = 0; i < 2; i++) {
            compute_parameters[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            compute_parameters[i].Descriptor.ShaderRegister = (UINT)i;
        }
        compute_parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        D3D12_ROOT_SIGNATURE_DESC compute = {3, compute_parameters, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        for (int which = 0; which < 2; which++) {
            ComPtr<ID3DBlob> blob, errors;
            if (FAILED(D3D12SerializeRootSignature(which ? &compute : &graphics, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors)) ||
                    FAILED(engine_.device()->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                                 IID_PPV_ARGS(which ? &compute_root_ : &graphics_root_)))) {
                std::fprintf(stderr, "[D3D12] root signature: %s\n", errors ? (const char *)errors->GetBufferPointer() : "failed");
                return false;
            }
        }
        return true;
    }

    /* A new texture's contents, through the upload ring, on the list. */
    void upload_initial(D12Texture &texture, const SubresourceData *data)
    {
        ID3D12Device *d = engine_.device();
        const D3D12_RESOURCE_DESC &r = texture.resource_desc;
        uint32_t count = texture.subresources * texture.planes;
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> prints(count);
        std::vector<UINT> rows(count);
        std::vector<UINT64> row_bytes(count);
        UINT64 total = 0;
        d->GetCopyableFootprints(&r, 0, count, 0, prints.data(), rows.data(), row_bytes.data(), &total);
        d12::Upload up = engine_.Allocate(total, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
        if (!up.cpu) return;
        context_->flush_barriers();
        ID3D12GraphicsCommandList *list = engine_.list();
        for (uint32_t s = 0; s < texture.subresources && texture.planes == 2; s++)
            d12::ConvertPlanes(r.Format, up.cpu, prints[s], prints[s + texture.subresources], rows[s],
                               (uint8_t *)data[s].data, data[s].row_pitch, false);
        for (uint32_t s = 0; s < count; s++) {
            if (texture.planes != 2) {
                uint32_t slices = prints[s].Footprint.Depth;
                for (uint32_t z = 0; z < slices; z++)
                    for (uint32_t row = 0; row < rows[s]; row++)
                        std::memcpy(up.cpu + prints[s].Offset + ((UINT64)z * rows[s] + row) * prints[s].Footprint.RowPitch,
                                    (const uint8_t *)data[s].data + (UINT64)z * data[s].slice_pitch +
                                        (UINT64)row * data[s].row_pitch,
                                    (size_t)row_bytes[s]);
            }
            D3D12_TEXTURE_COPY_LOCATION to = {texture.tracked.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            to.SubresourceIndex = s;
            D3D12_TEXTURE_COPY_LOCATION from = {up.resource, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            from.PlacedFootprint = prints[s];
            from.PlacedFootprint.Offset += up.offset;
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        }
    }

    void make_views(D12Texture &texture)
    {
        ID3D12Device *d = engine_.device();
        const TextureDesc &desc = texture.desc();
        bool multisampled = desc.samples > 1;
        uint32_t mips = texture.resource_desc.MipLevels;
        if (desc.usage & Sampled) {
            D3D12_SHADER_RESOURCE_VIEW_DESC view = {};
            view.Format = view_format(desc.format);
            view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            if (desc.type == TextureType::Volume) {
                view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
                view.Texture3D.MipLevels = mips;
            } else if (desc.type == TextureType::Cube) {
                view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
                view.TextureCube.MipLevels = mips;
            } else if (multisampled) {
                view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
            } else {
                view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                view.Texture2D.MipLevels = mips;
            }
            texture.srv = engine_.cpu_views.Allocate();
            d->CreateShaderResourceView(texture.tracked.resource.Get(), &view, texture.srv);
        }
        if (desc.usage & RenderTarget) {
            D3D12_RENDER_TARGET_VIEW_DESC view = {};
            view.Format = texture.rtv_format = resource_format(desc.format, false);
            view.ViewDimension = multisampled ? D3D12_RTV_DIMENSION_TEXTURE2DMS : D3D12_RTV_DIMENSION_TEXTURE2D;
            texture.rtv = engine_.cpu_targets.Allocate();
            d->CreateRenderTargetView(texture.tracked.resource.Get(), &view, texture.rtv);
        }
        if (desc.usage & DepthStencil) {
            D3D12_DEPTH_STENCIL_VIEW_DESC view = {};
            view.Format = texture.dsv_format = resource_format(desc.format, false);
            view.ViewDimension = multisampled ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
            texture.dsv = engine_.cpu_depths.Allocate();
            d->CreateDepthStencilView(texture.tracked.resource.Get(), &view, texture.dsv);
        }
    }

    /* DLSS's view (nv2a_gfx_d3d12.h). */
    void make_access()
    {
        access_.device = engine_.device();
        access_.queue = engine_.queue();
        access_.self = this;
        access_.list = [](void *self) -> ID3D12GraphicsCommandList * {
            D12Device *device = (D12Device *)self;
            device->context_->flush_barriers();
            return device->engine_.list();
        };
        access_.resource = [](void *self, ID3D11Resource *handle, unsigned state) -> ID3D12Resource * {
            D12Device *device = (D12Device *)self;
            D12Texture *texture = of(reinterpret_cast<Texture *>(handle));
            if (!texture || !texture->tracked.resource || texture->tracked.staging) return nullptr;
            device->context_->transition(texture->tracked, (D3D12_RESOURCE_STATES)state);
            device->context_->flush_barriers();
            return texture->tracked.resource.Get();
        };
        access_.restore = [](void *self) { ((D12Device *)self)->context_->restore(); };
        access_.idle = [](void *self) { ((D12Device *)self)->engine_.WaitIdle(); };
    }

    ComPtr<IDXGIAdapter1> adapter_;
    d12::Engine engine_;
    ComPtr<ID3D12RootSignature> graphics_root_, compute_root_;
    std::unique_ptr<D12Context> context_;
    Capabilities capabilities_;
    Nv2aD3D12Access access_ = {};

    friend void report_stats(D12Device *device);
};

/* RECOMP_D3D12_STATS=<seconds>: every so often, what the process and the
 * backend hold -- a soak's way to see a leak -- and the per-draw work. */
void report_stats(D12Device *device)
{
    static const ULONGLONG period = [] {
        const char *text = std::getenv("RECOMP_D3D12_STATS");
        int seconds = text ? std::atoi(text) : 0;
        return seconds > 0 ? (ULONGLONG)seconds * 1000 : 0;
    }();
    if (!period) return;
    static ULONGLONG next = 0;
    ULONGLONG now = GetTickCount64();
    if (now < next) return;
    next = now + period;
    PROCESS_MEMORY_COUNTERS_EX memory = {};
    memory.cb = sizeof memory;
    GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&memory, sizeof memory);
    DXGI_QUERY_VIDEO_MEMORY_INFO local = {}, shared = {};
    ComPtr<IDXGIAdapter3> adapter;
    if (device->adapter() && SUCCEEDED(device->adapter()->QueryInterface(IID_PPV_ARGS(&adapter)))) {
        adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local);
        adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared);
    }
    char held[256];
    device->stats(held, sizeof held);
    const double mb = 1024.0 * 1024.0;
    std::fprintf(stderr, "[D3D12] stats: process %.0f MB, video %.0f of %.0f MB (+%.0f MB shared), %s\n",
                 memory.PrivateUsage / mb, local.CurrentUsage / mb, local.Budget / mb, shared.CurrentUsage / mb, held);
    static D12Context::Counts before = {};
    D12Context::Counts &counts = device->own_context().counts;
    std::fprintf(stderr, "[D3D12]   per period: %llu draws, %llu pipeline lookups, %llu view tables, %llu sampler tables, "
                 "%llu barriers, %llu upload copies; %llu pipeline states made in %.0f ms (longest %.0f ms), "
                 "%llu draws waited for one\n",
                 (unsigned long long)(counts.draws - before.draws),
                 (unsigned long long)(counts.pipeline_lookups - before.pipeline_lookups),
                 (unsigned long long)(counts.view_tables - before.view_tables),
                 (unsigned long long)(counts.sampler_tables - before.sampler_tables),
                 (unsigned long long)(counts.barriers - before.barriers),
                 (unsigned long long)(counts.upload_copies - before.upload_copies),
                 (unsigned long long)(counts.pipelines_made - before.pipelines_made),
                 (counts.pipeline_seconds - before.pipeline_seconds) * 1e3, counts.pipeline_longest * 1e3,
                 (unsigned long long)(counts.draws_waited - before.draws_waited));
    counts.pipeline_longest = 0;
    before = counts;
    std::fflush(stderr);
}

}  /* namespace */

Device *create_d3d12(void *adapter)
{
    D12Device *device = new D12Device();
    if (!device->init((IDXGIAdapter1 *)adapter)) {
        delete device;
        return nullptr;
    }
    return device;
}

namespace d3d12 {

bool is(Device *device) { return dynamic_cast<D12Device *>(device) != nullptr; }

const Nv2aD3D12Access *access(Device *device)
{
    D12Device *ours = dynamic_cast<D12Device *>(device);
    return ours ? ours->access() : nullptr;
}

ID3D11Resource *handle(Texture *texture) { return reinterpret_cast<ID3D11Resource *>(texture); }

}  /* namespace d3d12 */
}  /* namespace gfx */
