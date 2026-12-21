/* The Direct3D 12 layer's immediate context: the renderer's Direct3D 11
 * state and calls, recorded on the engine's command list. */
#include "nv2a_d3d12_context.h"
#include <algorithm>
#include <vector>
#include <thread>
#include <condition_variable>
#include <chrono>
#include <cstdio>

namespace d12 {

ID3D11DeviceContext *ContextInterface(Context *context) { return context; }

/* Bytes in a block of `format` and the block's width (4 for BC, else 1). */
static void format_layout(DXGI_FORMAT format, UINT &block, UINT &bytes)
{
    block = 1;
    switch (format) {
    case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB: block = 4; bytes = 8; return;
    case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB: block = 4; bytes = 16; return;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_UINT: bytes = 16; return;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R32G32_FLOAT: bytes = 8; return;
    case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_D16_UNORM: case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_B5G6R5_UNORM: case DXGI_FORMAT_B5G5R5A1_UNORM: case DXGI_FORMAT_B4G4R4A4_UNORM:
    case DXGI_FORMAT_R8G8_UNORM: bytes = 2; return;
    case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_A8_UNORM: bytes = 1; return;
    default: bytes = 4; return;
    }
}

static bool writable_state(D3D12_RESOURCE_STATES state)
{
    return (state & (D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
                     D3D12_RESOURCE_STATE_DEPTH_WRITE | D3D12_RESOURCE_STATE_COPY_DEST |
                     D3D12_RESOURCE_STATE_RESOLVE_DEST | D3D12_RESOURCE_STATE_STREAM_OUT)) != 0 ||
           state == D3D12_RESOURCE_STATE_COMMON;
}

Context::Context(Device *owner) : device(owner), engine(owner->engine)
{
    engine.on_new_list = NewList;
    engine.on_new_list_arg = this;
    /* A sampler for unbound slots, and 256 zero bytes for unbound constant buffers. */
    default_sampler_ = engine.cpu_samplers.Allocate();
    D3D12_SAMPLER_DESC sampler = {};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    engine.device()->CreateSampler(&sampler, default_sampler_);
    D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; desc.Width = 65536; desc.Height = 1; desc.DepthOrArraySize = 1;
    desc.MipLevels = 1; desc.SampleDesc.Count = 1; desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (SUCCEEDED(engine.device()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                           D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                           IID_PPV_ARGS(&zero_constants_)))) {
        void *bytes = nullptr;
        if (SUCCEEDED(zero_constants_->Map(0, nullptr, &bytes))) std::memset(bytes, 0, 65536);
    }
    NewList(this);
}

void Context::NewList(void *self)
{
    Context *c = (Context *)self;
    c->views_dirty_ = c->samplers_dirty_ = c->targets_dirty_ = c->viewports_dirty_ = true;
    c->graphics_root_ = false;
    c->bound_pipeline_ = nullptr;
    c->sent_.valid = false;
    c->view_tables_.clear();
}

HRESULT Context::QueryInterface(REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    if (iid == __uuidof(IUnknown) || iid == __uuidof(ID3D11DeviceChild) || iid == __uuidof(ID3D11DeviceContext) ||
            iid == __uuidof(ID3D11DeviceContext1)) {
        *out = static_cast<ID3D11DeviceContext1 *>(this);
        AddRef();
        return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
}

/* The context lives as long as its device: it counts on the device's references. */
ULONG Context::AddRef() { ++refs_; return static_cast<ID3D11Device *>(device)->AddRef(); }
ULONG Context::Release() { --refs_; return static_cast<ID3D11Device *>(device)->Release(); }

void Context::GetDevice(ID3D11Device **out)
{
    *out = device;
    (*out)->AddRef();
}

/* ── Barriers ───────────────────────────────────────────────────────── */

void Context::Transition(ResourceData *data, D3D12_RESOURCE_STATES state)
{
    if (!data || data->dynamic || data->pooled) return;
    if (data->staging) {
        if (data->staging_list != engine.pending()) {
            data->staging_list = engine.pending();
            data->staging_state = state;   /* implicit promotion from COMMON */
        } else if (data->staging_state != state) {
            D3D12_RESOURCE_BARRIER barrier = {};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = data->staging_buffer.Get();
            barrier.Transition.StateBefore = data->staging_state;
            barrier.Transition.StateAfter = state;
            barriers_.push_back(barrier);
            data->staging_state = state;
        }
        return;
    }
    if (!data->resource) return;
    if (data->state == state) return;
    /* A read state already held covers a read state asked for. */
    if (!writable_state(state) && !writable_state(data->state) && (data->state & state) == state) return;
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = data->resource.Get();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = data->state;
    barrier.Transition.StateAfter = state;
    barriers_.push_back(barrier);
    data->state = state;
    if (data->chain) data->chain->states[data->chain->Current()] = state;
}

void Context::Restore()
{
    engine.SetHeaps();
    NewList(this);
}

void Context::FlushBarriers()
{
    if (barriers_.empty()) return;
    counts.barriers += barriers_.size();
    engine.list()->ResourceBarrier((UINT)barriers_.size(), barriers_.data());
    barriers_.clear();
}

/* ── State ──────────────────────────────────────────────────────────── */

static D3D12_PRIMITIVE_TOPOLOGY_TYPE topology_type(D3D11_PRIMITIVE_TOPOLOGY topology)
{
    switch (topology) {
    case D3D11_PRIMITIVE_TOPOLOGY_POINTLIST: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
    case D3D11_PRIMITIVE_TOPOLOGY_LINELIST: case D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
    default: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    }
}

/* The renderer sets every piece of state before each draw, mostly to what it
 * was: a setter takes a reference, and marks what depends on it as changed,
 * only when the value is new. */
template <class T, class U> static bool change(ComPtr<T> &slot, U *value)
{
    if (slot.Get() == value) return false;
    slot = value;
    return true;
}

void Context::VSSetShader(ID3D11VertexShader *shader, ID3D11ClassInstance *const *, UINT)
{ if (change(vs_, shader)) pipeline_dirty_ = true; }
void Context::PSSetShader(ID3D11PixelShader *shader, ID3D11ClassInstance *const *, UINT)
{ if (change(ps_, shader)) pipeline_dirty_ = true; }
void Context::GSSetShader(ID3D11GeometryShader *shader, ID3D11ClassInstance *const *, UINT)
{ if (change(gs_, shader)) pipeline_dirty_ = true; }
void Context::CSSetShader(ID3D11ComputeShader *shader, ID3D11ClassInstance *const *, UINT) { change(cs_, shader); }
void Context::IASetInputLayout(ID3D11InputLayout *layout) { if (change(layout_, layout)) pipeline_dirty_ = true; }

void Context::IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY topology)
{
    if (topology == topology_) return;
    if (topology_type(topology) != topology_type(topology_)) pipeline_dirty_ = true;
    topology_ = topology;
}

void Context::IASetVertexBuffers(UINT start, UINT count, ID3D11Buffer *const *buffers, const UINT *strides,
                                 const UINT *offsets)
{
    if (start != 0 || !count) return;   /* the renderer uses slot 0 alone */
    direct_vertices_ = false;
    change(vertex_buffer_, buffers[0]);
    vertex_stride_ = strides ? strides[0] : 0;
    vertex_offset_ = offsets ? offsets[0] : 0;
}

void Context::IASetIndexBuffer(ID3D11Buffer *buffer, DXGI_FORMAT format, UINT offset)
{
    direct_indices_ = false;
    change(index_buffer_, buffer);
    index_format_ = format;
    index_offset_ = offset;
}

static void set_constants(Context::ConstantSlot *slots, UINT capacity, UINT start, UINT count,
                          ID3D11Buffer *const *buffers, const UINT *first)
{
    for (UINT i = 0; i < count && start + i < capacity; i++) {
        change(slots[start + i].buffer, buffers ? buffers[i] : nullptr);
        slots[start + i].first = first ? first[i] : 0;
        slots[start + i].direct = 0;
    }
}

Nv2aDirectMemory Context::Current(const Nv2aDirectMemory &memory)
{
    if (memory.serial == engine.pending()) return memory;
    /* Allocated before a list was submitted: its bytes into this list's
     * memory (a slow read of write-combined memory, but rare). */
    Upload upload = engine.Allocate(memory.size, 256);
    if (!upload.cpu) return memory;
    std::memcpy(upload.cpu, memory.cpu, memory.size);
    counts.direct_copies++;
    return {upload.cpu, upload.gpu, 0, upload.offset, engine.pending(), memory.size};
}

void Context::DirectConstants(uint32_t slot, uint32_t stages, Nv2aDirectMemory memory)
{
    memory = Current(memory);
    ConstantSlot *bound[3] = {(stages & 1) && slot < 3 ? &vs_constants_[slot] : nullptr,
                              (stages & 2) && slot < 3 ? &ps_constants_[slot] : nullptr,
                              (stages & 4) && slot < 1 ? &gs_constants_[slot] : nullptr};
    for (ConstantSlot *s : bound)
        if (s) {
            change(s->buffer, (ID3D11Buffer *)nullptr);
            s->first = 0;
            s->direct = memory.gpu;
        }
}

void Context::DirectGeometry(Nv2aDirectMemory memory, uint32_t stride, uint32_t index_at)
{
    memory = Current(memory);
    change(vertex_buffer_, (ID3D11Buffer *)nullptr);
    direct_vertices_ = true;
    uint32_t vertex_bytes = index_at != UINT32_MAX && index_at < memory.size ? index_at : memory.size;
    direct_vertex_view_ = {memory.gpu, vertex_bytes, stride};
    if (index_at != UINT32_MAX && index_at < memory.size) {
        change(index_buffer_, (ID3D11Buffer *)nullptr);
        direct_indices_ = true;
        direct_index_view_ = {memory.gpu + index_at, memory.size - index_at, DXGI_FORMAT_R32_UINT};
    } else {
        change(index_buffer_, (ID3D11Buffer *)nullptr);
        direct_indices_ = false;
    }
}

void Context::VSSetConstantBuffers(UINT start, UINT count, ID3D11Buffer *const *buffers)
{ set_constants(vs_constants_, 3, start, count, buffers, nullptr); }
void Context::PSSetConstantBuffers(UINT start, UINT count, ID3D11Buffer *const *buffers)
{ set_constants(ps_constants_, 3, start, count, buffers, nullptr); }
void Context::GSSetConstantBuffers(UINT start, UINT count, ID3D11Buffer *const *buffers)
{ set_constants(gs_constants_, 1, start, count, buffers, nullptr); }
void Context::CSSetConstantBuffers(UINT start, UINT count, ID3D11Buffer *const *buffers)
{ set_constants(cs_constants_, 2, start, count, buffers, nullptr); }
void Context::VSSetConstantBuffers1(UINT start, UINT count, ID3D11Buffer *const *buffers, const UINT *first, const UINT *)
{ set_constants(vs_constants_, 3, start, count, buffers, first); }
void Context::PSSetConstantBuffers1(UINT start, UINT count, ID3D11Buffer *const *buffers, const UINT *first, const UINT *)
{ set_constants(ps_constants_, 3, start, count, buffers, first); }
void Context::GSSetConstantBuffers1(UINT start, UINT count, ID3D11Buffer *const *buffers, const UINT *first, const UINT *)
{ set_constants(gs_constants_, 1, start, count, buffers, first); }

bool Context::BoundAsTarget(ID3D11Resource *resource) const
{
    for (UINT i = 0; i < target_count_; i++)
        if (targets_[i] && static_cast<RenderTargetView *>(targets_[i].Get())->resource() == resource) return true;
    return depth_ && static_cast<DepthStencilView *>(depth_.Get())->resource() == resource;
}

/* Direct3D 11 unbinds a shader resource whose resource becomes a target. */
void Context::ForgetShaderResource(ID3D11Resource *resource)
{
    for (auto &view : views_)
        if (view && static_cast<ShaderResourceView *>(view.Get())->resource() == resource) {
            view = nullptr;
            views_dirty_ = true;
        }
}

void Context::PSSetShaderResources(UINT start, UINT count, ID3D11ShaderResourceView *const *views)
{
    for (UINT i = 0; i < count && start + i < 12; i++) {
        ID3D11ShaderResourceView *view = views ? views[i] : nullptr;
        /* One bound already is not a target (binding a target unbinds it). */
        if (views_[start + i].Get() == view) continue;
        /* and refuses one whose resource is a target now */
        if (view && BoundAsTarget(static_cast<ShaderResourceView *>(view)->resource())) view = nullptr;
        if (views_[start + i].Get() != view) { views_[start + i] = view; views_dirty_ = true; }
    }
}

void Context::PSSetSamplers(UINT start, UINT count, ID3D11SamplerState *const *samplers)
{
    for (UINT i = 0; i < count && start + i < 4; i++) {
        ID3D11SamplerState *sampler = samplers ? samplers[i] : nullptr;
        if (samplers_[start + i].Get() != sampler) { samplers_[start + i] = sampler; samplers_dirty_ = true; }
    }
}

void Context::CSSetUnorderedAccessViews(UINT start, UINT count, ID3D11UnorderedAccessView *const *views, const UINT *)
{
    if (start == 0 && count) uav_ = views ? views[0] : nullptr;
}

void Context::OMSetRenderTargets(UINT count, ID3D11RenderTargetView *const *targets, ID3D11DepthStencilView *depth)
{
    bool same = count == target_count_ && depth == depth_.Get();
    for (UINT i = 0; i < 8 && same; i++)
        same = targets_[i].Get() == (i < count && targets ? targets[i] : nullptr);
    if (same) return;   /* their shader resources were unbound when they were bound */
    pipeline_dirty_ = true;
    for (UINT i = 0; i < 8; i++) change(targets_[i], i < count && targets ? targets[i] : nullptr);
    target_count_ = count;
    change(depth_, depth);
    for (UINT i = 0; i < count; i++)
        if (targets_[i]) ForgetShaderResource(static_cast<RenderTargetView *>(targets_[i].Get())->resource());
    if (depth_) ForgetShaderResource(static_cast<DepthStencilView *>(depth_.Get())->resource());
    targets_dirty_ = true;
}

void Context::OMSetBlendState(ID3D11BlendState *state, const FLOAT factor[4], UINT mask)
{
    if (change(blend_, state)) pipeline_dirty_ = true;
    if (factor) std::memcpy(blend_factor_, factor, sizeof blend_factor_);
    else for (float &f : blend_factor_) f = 1.0f;
    if (mask != sample_mask_) { sample_mask_ = mask; pipeline_dirty_ = true; }
}

void Context::OMSetDepthStencilState(ID3D11DepthStencilState *state, UINT reference)
{
    if (change(depth_state_, state)) pipeline_dirty_ = true;
    stencil_ref_ = reference;
}

void Context::RSSetState(ID3D11RasterizerState *state)
{
    if (!change(raster_, state)) return;
    pipeline_dirty_ = true;
    viewports_dirty_ = true;   /* the scissor test may have changed */
}

void Context::RSSetViewports(UINT count, const D3D11_VIEWPORT *viewports)
{
    count = std::min(count, 8u);
    if (count == viewport_count_ && !std::memcmp(viewports_, viewports, count * sizeof *viewports)) return;
    viewport_count_ = count;
    std::memcpy(viewports_, viewports, viewport_count_ * sizeof *viewports);   /* the same layout */
    viewports_dirty_ = true;
}

void Context::RSSetScissorRects(UINT count, const D3D11_RECT *rects)
{
    count = std::min(count, 8u);
    if (count == scissor_count_ && !std::memcmp(scissors_, rects, count * sizeof *rects)) return;
    scissor_count_ = count;
    std::memcpy(scissors_, rects, scissor_count_ * sizeof *rects);
    viewports_dirty_ = true;
}

void Context::ClearState()
{
    vs_ = nullptr; ps_ = nullptr; gs_ = nullptr; cs_ = nullptr; layout_ = nullptr;
    vertex_buffer_ = nullptr; index_buffer_ = nullptr;
    direct_vertices_ = direct_indices_ = false;
    for (auto &s : vs_constants_) s = ConstantSlot();
    for (auto &s : ps_constants_) s = ConstantSlot();
    for (auto &s : gs_constants_) s = ConstantSlot();
    for (auto &s : cs_constants_) s = ConstantSlot();
    for (auto &v : views_) v = nullptr;
    for (auto &s : samplers_) s = nullptr;
    for (auto &t : targets_) t = nullptr;
    uav_ = nullptr; depth_ = nullptr; blend_ = nullptr; depth_state_ = nullptr; raster_ = nullptr;
    target_count_ = viewport_count_ = scissor_count_ = 0;
    topology_ = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    pipeline_dirty_ = true;
    NewList(this);
}

/* ── Pipelines ──────────────────────────────────────────────────────── */

static D3D11_BLEND_DESC default_blend()
{
    D3D11_BLEND_DESC d = {};
    for (auto &t : d.RenderTarget) {
        t.SrcBlend = t.SrcBlendAlpha = D3D11_BLEND_ONE;
        t.DestBlend = t.DestBlendAlpha = D3D11_BLEND_ZERO;
        t.BlendOp = t.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        t.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    }
    return d;
}

static D3D11_RASTERIZER_DESC default_raster()
{
    D3D11_RASTERIZER_DESC d = {};
    d.FillMode = D3D11_FILL_SOLID; d.CullMode = D3D11_CULL_BACK; d.DepthClipEnable = TRUE;
    return d;
}

static D3D11_DEPTH_STENCIL_DESC default_depth()
{
    D3D11_DEPTH_STENCIL_DESC d = {};
    d.DepthEnable = TRUE; d.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL; d.DepthFunc = D3D11_COMPARISON_LESS;
    d.StencilReadMask = d.StencilWriteMask = 0xFF;
    d.FrontFace.StencilFailOp = d.FrontFace.StencilDepthFailOp = d.FrontFace.StencilPassOp = D3D11_STENCIL_OP_KEEP;
    d.FrontFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
    d.BackFace = d.FrontFace;
    return d;
}

/* Pipeline states made on threads of their own: a new one costs the driver a
 * compile of its shaders, tens of milliseconds, which on the renderer's
 * thread was a hitch whenever the game drew something new. */
namespace {
struct PipelineJob {
    uint64_t hash = 0, ids[3] = {};   /* its shaders, for a report */
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
    /* What `desc` points into, alive until it is made. */
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11GeometryShader> gs;
    ComPtr<ID3D11InputLayout> layout;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12PipelineState> made;
    HRESULT result = S_OK;
    double seconds = 0;
};

class PipelineThreads {
public:
    void Add(std::unique_ptr<PipelineJob> job)
    {
        {
            std::lock_guard<std::mutex> hold(lock_);
            if (!started_) {
                started_ = true;
                unsigned count = std::clamp(std::thread::hardware_concurrency() / 4, 1u, 3u);
                for (unsigned i = 0; i < count; i++) std::thread([this] { Run(); }).detach();
            }
            queue_.push_back(std::move(job));
        }
        wake_.notify_one();
    }
    /* Those made since the last call. */
    void Take(std::vector<std::unique_ptr<PipelineJob>> &out)
    {
        if (!done_count_.load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> hold(lock_);
        for (auto &job : done_) out.push_back(std::move(job));
        done_.clear();
        done_count_.store(0, std::memory_order_release);
    }
private:
    void Run()
    {
        for (;;) {
            std::unique_ptr<PipelineJob> job;
            {
                std::unique_lock<std::mutex> hold(lock_);
                wake_.wait(hold, [this] { return !queue_.empty(); });
                job = std::move(queue_.front());
                queue_.pop_front();
            }
            auto started = std::chrono::steady_clock::now();
            job->result = job->device->CreateGraphicsPipelineState(&job->desc, IID_PPV_ARGS(&job->made));
            job->seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
            std::lock_guard<std::mutex> hold(lock_);
            done_.push_back(std::move(job));
            done_count_.store(done_.size(), std::memory_order_release);
        }
    }
    std::mutex lock_;
    std::condition_variable wake_;
    bool started_ = false;
    std::deque<std::unique_ptr<PipelineJob>> queue_;
    std::vector<std::unique_ptr<PipelineJob>> done_;
    std::atomic<size_t> done_count_{0};
};

PipelineThreads &pipeline_threads()
{
    static PipelineThreads *threads = new PipelineThreads();   /* never destroyed: its threads outlive exit */
    return *threads;
}
}  // namespace

static void report_pipeline_failure(HRESULT result, uint64_t vs, uint64_t ps, uint64_t gs, UINT targets, int depth)
{
    static int reported;
    if (reported++ < 20)
        std::fprintf(stderr, "[D3D12] pipeline state failed 0x%08X (vs %llu ps %llu gs %llu, %u targets, depth %d)\n",
                     (unsigned)result, (unsigned long long)vs, (unsigned long long)ps, (unsigned long long)gs, targets,
                     depth);
}

ID3D12PipelineState *Context::Pipeline()
{
    struct Key {
        uint64_t vs, ps, gs, layout, blend, raster, depth;
        UINT mask, type, targets, samples, quality;
        DXGI_FORMAT formats[8], depth_format;
    } key;
    std::memset(&key, 0, sizeof key);
    static const D3D11_BLEND_DESC blend_default = default_blend();
    static const D3D11_RASTERIZER_DESC raster_default = default_raster();
    static const D3D11_DEPTH_STENCIL_DESC depth_default = default_depth();
    static const uint64_t blend_default_hash = HashBytes(&blend_default, sizeof blend_default);
    static const uint64_t raster_default_hash = HashBytes(&raster_default, sizeof raster_default);
    static const uint64_t depth_default_hash = HashBytes(&depth_default, sizeof depth_default);
    BlendState *blend_state = static_cast<BlendState *>(blend_.Get());
    RasterizerState *raster_state = static_cast<RasterizerState *>(raster_.Get());
    DepthStencilState *depth_stencil = static_cast<DepthStencilState *>(depth_state_.Get());
    const D3D11_BLEND_DESC &blend = blend_state ? blend_state->desc() : blend_default;
    const D3D11_RASTERIZER_DESC &raster = raster_state ? raster_state->desc() : raster_default;
    const D3D11_DEPTH_STENCIL_DESC &depth = depth_stencil ? depth_stencil->desc() : depth_default;
    key.vs = vs_ ? static_cast<VertexShader *>(vs_.Get())->id : 0;
    key.ps = ps_ ? static_cast<PixelShader *>(ps_.Get())->id : 0;
    key.gs = gs_ ? static_cast<GeometryShader *>(gs_.Get())->id : 0;
    key.layout = layout_ ? static_cast<InputLayout *>(layout_.Get())->id : 0;
    key.blend = blend_state ? blend_state->hash : blend_default_hash;
    key.raster = raster_state ? raster_state->hash : raster_default_hash;   /* without the scissor test */
    key.depth = depth_stencil ? depth_stencil->hash : depth_default_hash;
    key.mask = sample_mask_;
    key.type = topology_type(topology_);
    key.samples = 1;
    for (UINT i = 0; i < target_count_ && i < 8; i++)
        if (targets_[i]) {
            RenderTargetView *view = static_cast<RenderTargetView *>(targets_[i].Get());
            key.formats[i] = view->format;
            key.targets = i + 1;
            D3D11_TEXTURE2D_DESC t;
            static_cast<ID3D11Texture2D *>(view->resource())->GetDesc(&t);
            key.samples = t.SampleDesc.Count; key.quality = t.SampleDesc.Quality;
        }
    if (depth_) {
        DepthStencilView *view = static_cast<DepthStencilView *>(depth_.Get());
        key.depth_format = view->desc().Format;
        D3D11_TEXTURE2D_DESC t;
        static_cast<ID3D11Texture2D *>(view->resource())->GetDesc(&t);
        key.samples = t.SampleDesc.Count; key.quality = t.SampleDesc.Quality;
    }
    uint64_t hash = HashBytes(&key, sizeof key);
    auto found = pipelines_.find(hash);
    if (found != pipelines_.end()) return found->second.Get();
    /* Any the threads have made, into the cache. */
    std::vector<std::unique_ptr<PipelineJob>> made;
    pipeline_threads().Take(made);
    for (auto &job : made) {
        if (FAILED(job->result))
            report_pipeline_failure(job->result, job->ids[0], job->ids[1], job->ids[2], job->desc.NumRenderTargets,
                                    (int)job->desc.DSVFormat);
        pipelines_[job->hash] = job->made;
        pipelines_pending_.erase(job->hash);
        counts.pipelines_made++;
        counts.pipeline_seconds += job->seconds;
        counts.pipeline_longest = std::max(counts.pipeline_longest, job->seconds);
    }
    if (!made.empty() && g_trace)
        std::fprintf(stderr, "[D3D12] %llu pipeline states made in the background, %llu draws waited for one\n",
                     (unsigned long long)pipelines_background_, (unsigned long long)draws_waited_);
    found = pipelines_.find(hash);
    if (found != pipelines_.end()) return found->second.Get();
    bool pending = pipelines_pending_.count(hash) != 0;
    if (pending && background_) { draws_waited_++; counts.draws_waited++; return nullptr; }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
    d.pRootSignature = device->graphics_root.Get();
    if (vs_) { auto &b = static_cast<VertexShader *>(vs_.Get())->bytecode; d.VS = {b.data(), b.size()}; }
    if (ps_) { auto &b = static_cast<PixelShader *>(ps_.Get())->bytecode; d.PS = {b.data(), b.size()}; }
    if (gs_) { auto &b = static_cast<GeometryShader *>(gs_.Get())->bytecode; d.GS = {b.data(), b.size()}; }
    d.BlendState.AlphaToCoverageEnable = blend.AlphaToCoverageEnable;
    d.BlendState.IndependentBlendEnable = blend.IndependentBlendEnable;
    for (int i = 0; i < 8; i++) {
        const D3D11_RENDER_TARGET_BLEND_DESC &s = blend.RenderTarget[i];
        D3D12_RENDER_TARGET_BLEND_DESC &t = d.BlendState.RenderTarget[i];
        t.BlendEnable = s.BlendEnable; t.LogicOpEnable = FALSE;
        t.SrcBlend = (D3D12_BLEND)s.SrcBlend; t.DestBlend = (D3D12_BLEND)s.DestBlend; t.BlendOp = (D3D12_BLEND_OP)s.BlendOp;
        t.SrcBlendAlpha = (D3D12_BLEND)s.SrcBlendAlpha; t.DestBlendAlpha = (D3D12_BLEND)s.DestBlendAlpha;
        t.BlendOpAlpha = (D3D12_BLEND_OP)s.BlendOpAlpha; t.LogicOp = D3D12_LOGIC_OP_NOOP;
        t.RenderTargetWriteMask = s.RenderTargetWriteMask;
    }
    d.SampleMask = sample_mask_;
    d.RasterizerState.FillMode = (D3D12_FILL_MODE)raster.FillMode;
    d.RasterizerState.CullMode = (D3D12_CULL_MODE)raster.CullMode;
    d.RasterizerState.FrontCounterClockwise = raster.FrontCounterClockwise;
    d.RasterizerState.DepthBias = raster.DepthBias;
    d.RasterizerState.DepthBiasClamp = raster.DepthBiasClamp;
    d.RasterizerState.SlopeScaledDepthBias = raster.SlopeScaledDepthBias;
    d.RasterizerState.DepthClipEnable = raster.DepthClipEnable;
    d.RasterizerState.MultisampleEnable = raster.MultisampleEnable;
    d.RasterizerState.AntialiasedLineEnable = raster.AntialiasedLineEnable;
    d.DepthStencilState.DepthEnable = depth.DepthEnable;
    d.DepthStencilState.DepthWriteMask = (D3D12_DEPTH_WRITE_MASK)depth.DepthWriteMask;
    d.DepthStencilState.DepthFunc = (D3D12_COMPARISON_FUNC)depth.DepthFunc;
    d.DepthStencilState.StencilEnable = depth.StencilEnable;
    d.DepthStencilState.StencilReadMask = depth.StencilReadMask;
    d.DepthStencilState.StencilWriteMask = depth.StencilWriteMask;
    std::memcpy(&d.DepthStencilState.FrontFace, &depth.FrontFace, sizeof depth.FrontFace);
    std::memcpy(&d.DepthStencilState.BackFace, &depth.BackFace, sizeof depth.BackFace);
    if (!depth_) { d.DepthStencilState.DepthEnable = FALSE; d.DepthStencilState.StencilEnable = FALSE; }
    if (layout_) {
        auto &elements = static_cast<InputLayout *>(layout_.Get())->elements;
        d.InputLayout = {elements.data(), (UINT)elements.size()};
    }
    d.PrimitiveTopologyType = (D3D12_PRIMITIVE_TOPOLOGY_TYPE)key.type;
    d.NumRenderTargets = key.targets;
    for (UINT i = 0; i < key.targets; i++) d.RTVFormats[i] = key.formats[i];
    d.DSVFormat = key.depth_format;
    d.SampleDesc.Count = key.samples; d.SampleDesc.Quality = key.quality;
    if (background_ && !pending) {
        std::unique_ptr<PipelineJob> job(new PipelineJob());
        job->hash = hash;
        job->desc = d;
        job->vs = static_cast<ID3D11VertexShader *>(vs_.Get());
        job->ps = static_cast<ID3D11PixelShader *>(ps_.Get());
        job->gs = static_cast<ID3D11GeometryShader *>(gs_.Get());
        job->layout = static_cast<ID3D11InputLayout *>(layout_.Get());
        job->root = device->graphics_root;
        job->device = engine.device();
        job->ids[0] = key.vs; job->ids[1] = key.ps; job->ids[2] = key.gs;
        pipelines_pending_.insert(hash);
        pipelines_background_++;
        draws_waited_++;
        counts.draws_waited++;
        pipeline_threads().Add(std::move(job));
        return nullptr;
    }
    /* Here and now (a pass of the renderer's own, which must not be
     * skipped: made again even when the threads have it in hand). */
    ComPtr<ID3D12PipelineState> pipeline;
    auto started = std::chrono::steady_clock::now();
    HRESULT result = engine.device()->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pipeline));
    double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    counts.pipelines_made++;
    counts.pipeline_seconds += seconds;
    counts.pipeline_longest = std::max(counts.pipeline_longest, seconds);
    if (FAILED(result)) report_pipeline_failure(result, key.vs, key.ps, key.gs, key.targets, (int)key.depth_format);
    pipelines_[hash] = pipeline;
    if (g_trace && pipelines_.size() % 100 == 0)
        std::fprintf(stderr, "[D3D12] %zu pipeline states\n", pipelines_.size());
    return pipeline.Get();
}

/* ── Draws ──────────────────────────────────────────────────────────── */

static D3D12_GPU_VIRTUAL_ADDRESS constants_at(const Context::ConstantSlot &slot, D3D12_GPU_VIRTUAL_ADDRESS zero)
{
    if (slot.direct) return slot.direct;
    if (!slot.buffer) return zero;
    D3D12_GPU_VIRTUAL_ADDRESS at = static_cast<Buffer *>(slot.buffer.Get())->Address();
    return at ? at + (UINT64)slot.first * 16 : zero;
}

bool Context::PrepareDraw()
{
    ID3D12GraphicsCommandList *list = engine.list();
    /* Every resource the draw touches, in the state it needs. */
    for (UINT i = 0; i < target_count_; i++)
        if (targets_[i])
            Transition(static_cast<RenderTargetView *>(targets_[i].Get())->data(), D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (depth_) {
        DepthStencilView *view = static_cast<DepthStencilView *>(depth_.Get());
        Transition(view->data(), (view->desc().Flags & D3D11_DSV_READ_ONLY_DEPTH)
                                     ? D3D12_RESOURCE_STATE_DEPTH_READ : D3D12_RESOURCE_STATE_DEPTH_WRITE);
    }
    for (auto &view : views_)
        if (view)
            Transition(static_cast<ShaderResourceView *>(view.Get())->data(),
                       D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    /* Buffers in one read state for any use: the renderer keeps vertices and
     * indices in one buffer. */
    const D3D12_RESOURCE_STATES buffer_read = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER |
                                              D3D12_RESOURCE_STATE_INDEX_BUFFER;
    if (vertex_buffer_) Transition(&static_cast<Buffer *>(vertex_buffer_.Get())->data, buffer_read);
    if (index_buffer_) Transition(&static_cast<Buffer *>(index_buffer_.Get())->data, buffer_read);
    for (auto *slots : {vs_constants_, ps_constants_})
        for (int i = 0; i < 3; i++)
            if (slots[i].buffer) Transition(&static_cast<Buffer *>(slots[i].buffer.Get())->data, buffer_read);
    if (gs_constants_[0].buffer) Transition(&static_cast<Buffer *>(gs_constants_[0].buffer.Get())->data, buffer_read);
    FlushBarriers();

    counts.draws++;
    if (pipeline_dirty_ || !current_pipeline_) {
        counts.pipeline_lookups++;
        current_pipeline_ = Pipeline();
        pipeline_dirty_ = false;
    }
    ID3D12PipelineState *pipeline = current_pipeline_;
    if (!pipeline) return false;
    /* The descriptor tables first: making room for one can submit the list
     * and begin another, which forgets everything set on the old one. The
     * samplers before the views: starting the sampler heap over waits for
     * the GPU, which begins a new list and asks for the views again. */
    if (samplers_dirty_) {
        counts.sampler_tables++;
        uint64_t ids[4];
        for (int i = 0; i < 4; i++) ids[i] = samplers_[i] ? static_cast<SamplerState *>(samplers_[i].Get())->id : 0;
        uint64_t hash = HashBytes(ids, sizeof ids);
        auto found = sampler_tables_.find(hash);
        uint32_t at;
        if (found != sampler_tables_.end()) at = found->second;
        else {
            if (sampler_next_ + 4 > 2048) {   /* full: start over once the GPU is done with them */
                engine.WaitIdle();
                sampler_tables_.clear();
                sampler_next_ = 0;
            }
            at = sampler_next_;
            sampler_next_ += 4;
            for (int i = 0; i < 4; i++) {
                D3D12_CPU_DESCRIPTOR_HANDLE to = engine.sampler_heap()->GetCPUDescriptorHandleForHeapStart();
                to.ptr += (SIZE_T)(at + i) * engine.sampler_step();
                engine.device()->CopyDescriptorsSimple(
                    1, to, samplers_[i] ? static_cast<SamplerState *>(samplers_[i].Get())->handle : default_sampler_,
                    D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
            }
            sampler_tables_[hash] = at;
        }
        sampler_table_ = engine.sampler_heap()->GetGPUDescriptorHandleForHeapStart();
        sampler_table_.ptr += (UINT64)at * engine.sampler_step();
        samplers_dirty_ = false;
    }
    if (views_dirty_) {
        uint64_t ids[12];
        for (int i = 0; i < 12; i++) ids[i] = views_[i] ? static_cast<ShaderResourceView *>(views_[i].Get())->id : 0;
        uint64_t hash = HashBytes(ids, sizeof ids);
        auto found = view_tables_.find(hash);
        if (found != view_tables_.end()) view_table_ = found->second;
        else {
            counts.view_tables++;
            /* Making room can begin a new list, which forgets the tables. */
            uint32_t at = engine.AllocateViews(12);
            D3D12_CPU_DESCRIPTOR_HANDLE sources[12];
            UINT ones[12];
            for (int i = 0; i < 12; i++) {
                sources[i] = views_[i] ? static_cast<ShaderResourceView *>(views_[i].Get())->handle : engine.null_views[i];
                ones[i] = 1;
            }
            D3D12_CPU_DESCRIPTOR_HANDLE target = engine.ViewCpu(at);
            UINT twelve = 12;
            engine.device()->CopyDescriptors(1, &target, &twelve, 12, sources, ones, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            view_table_ = engine.ViewGpu(at);
            view_tables_[hash] = view_table_;
        }
        views_dirty_ = false;
    }
    if (!graphics_root_) {
        list->SetGraphicsRootSignature(device->graphics_root.Get());
        graphics_root_ = true;
    }
    if (pipeline != bound_pipeline_) { list->SetPipelineState(pipeline); bound_pipeline_ = pipeline; }
    /* What the list has not been given yet (all of it on a new list). A
     * buffer's address is found each draw: a dynamic one moves when mapped. */
    const bool fresh = !sent_.valid;
    const D3D12_GPU_VIRTUAL_ADDRESS zero = zero_constants_->GetGPUVirtualAddress();
    const ConstantSlot *slots[7] = {&vs_constants_[0], &vs_constants_[1], &vs_constants_[2],
                                    &ps_constants_[0], &ps_constants_[1], &ps_constants_[2], &gs_constants_[0]};
    for (UINT i = 0; i < 7; i++) {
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
        for (UINT i = 0; i < target_count_ && i < 8; i++)
            if (targets_[i]) handles[count++] = static_cast<RenderTargetView *>(targets_[i].Get())->Handle();
        D3D12_CPU_DESCRIPTOR_HANDLE depth = depth_ ? static_cast<DepthStencilView *>(depth_.Get())->handle
                                                   : D3D12_CPU_DESCRIPTOR_HANDLE{};
        list->OMSetRenderTargets(count, count ? handles : nullptr, FALSE, depth_ ? &depth : nullptr);
        targets_dirty_ = false;
    }
    if (viewports_dirty_) {
        list->RSSetViewports(viewport_count_, viewports_);
        bool scissor = raster_ && static_cast<RasterizerState *>(raster_.Get())->desc().ScissorEnable;
        if (scissor && scissor_count_) list->RSSetScissorRects(scissor_count_, scissors_);
        else {
            D3D12_RECT all[8];
            UINT n = std::max(viewport_count_, 1u);
            for (UINT i = 0; i < n; i++) all[i] = {0, 0, D3D12_VIEWPORT_BOUNDS_MAX, D3D12_VIEWPORT_BOUNDS_MAX};
            list->RSSetScissorRects(n, all);
        }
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
    if (fresh || topology_ != sent_.topology) {
        list->IASetPrimitiveTopology((D3D12_PRIMITIVE_TOPOLOGY)topology_);
        sent_.topology = topology_;
    }
    if (vertex_buffer_ || direct_vertices_) {
        D3D12_VERTEX_BUFFER_VIEW view = direct_vertex_view_;
        if (!direct_vertices_) {
            Buffer *buffer = static_cast<Buffer *>(vertex_buffer_.Get());
            view = {buffer->Address() + vertex_offset_, buffer->desc_.ByteWidth - vertex_offset_, vertex_stride_};
        }
        if (fresh || std::memcmp(&view, &sent_.vertices, sizeof view)) {
            list->IASetVertexBuffers(0, 1, &view);
            sent_.vertices = view;
        }
    }
    if (index_buffer_ || direct_indices_) {
        D3D12_INDEX_BUFFER_VIEW view = direct_index_view_;
        if (!direct_indices_) {
            Buffer *buffer = static_cast<Buffer *>(index_buffer_.Get());
            view = {buffer->Address() + index_offset_, buffer->desc_.ByteWidth - index_offset_, index_format_};
        }
        if (fresh || std::memcmp(&view, &sent_.indices, sizeof view)) {
            list->IASetIndexBuffer(&view);
            sent_.indices = view;
        }
    }
    sent_.valid = true;
    return true;
}

void Context::Draw(UINT count, UINT start)
{
    if (PrepareDraw()) engine.list()->DrawInstanced(count, 1, start, 0);
}

void Context::DrawIndexed(UINT count, UINT start, INT base)
{
    if (PrepareDraw()) engine.list()->DrawIndexedInstanced(count, 1, start, base, 0);
}

void Context::Dispatch(UINT x, UINT y, UINT z)
{
    ComputeShader *shader = static_cast<ComputeShader *>(cs_.Get());
    if (!shader) return;
    if (!shader->pipeline) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
        d.pRootSignature = device->compute_root.Get();
        d.CS = {shader->bytecode.data(), shader->bytecode.size()};
        if (FAILED(engine.device()->CreateComputePipelineState(&d, IID_PPV_ARGS(&shader->pipeline)))) return;
    }
    UnorderedAccessView *uav = static_cast<UnorderedAccessView *>(uav_.Get());
    Buffer *target = uav ? static_cast<Buffer *>(static_cast<ID3D11Buffer *>(uav->resource())) : nullptr;
    if (target) Transition(&target->data, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    for (auto &slot : cs_constants_)
        if (slot.buffer) Transition(&static_cast<Buffer *>(slot.buffer.Get())->data,
                                    D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER);
    FlushBarriers();
    ID3D12GraphicsCommandList *list = engine.list();
    list->SetComputeRootSignature(device->compute_root.Get());
    list->SetPipelineState(shader->pipeline.Get());
    bound_pipeline_ = nullptr;   /* the graphics one is set again at the next draw */
    D3D12_GPU_VIRTUAL_ADDRESS zero = zero_constants_->GetGPUVirtualAddress();
    for (int i = 0; i < 2; i++) list->SetComputeRootConstantBufferView(i, constants_at(cs_constants_[i], zero));
    if (target)
        list->SetComputeRootUnorderedAccessView(2, target->Address() + (UINT64)uav->desc().Buffer.FirstElement *
                                                                          target->desc_.StructureByteStride);
    list->Dispatch(x, y, z);
}

/* ── Clears, copies, resolves ───────────────────────────────────────── */

void Context::ClearRenderTargetView(ID3D11RenderTargetView *target, const FLOAT color[4])
{
    if (!target) return;
    RenderTargetView *view = static_cast<RenderTargetView *>(target);
    Transition(DataOf(view->resource()), D3D12_RESOURCE_STATE_RENDER_TARGET);
    FlushBarriers();
    engine.list()->ClearRenderTargetView(view->Handle(), color, 0, nullptr);
}

void Context::ClearDepthStencilView(ID3D11DepthStencilView *depth, UINT flags, FLOAT value, UINT8 stencil)
{
    if (!depth) return;
    DepthStencilView *view = static_cast<DepthStencilView *>(depth);
    Transition(DataOf(view->resource()), D3D12_RESOURCE_STATE_DEPTH_WRITE);
    FlushBarriers();
    engine.list()->ClearDepthStencilView(view->handle, (D3D12_CLEAR_FLAGS)flags, value, stencil, 0, nullptr);
}

/* A subresource of a texture, or of a staging resource's buffer by its footprint. */
D3D12_TEXTURE_COPY_LOCATION Context::Location(ResourceData *data, UINT sub, UINT plane)
{
    D3D12_TEXTURE_COPY_LOCATION location = {};
    sub += plane * data->subresources;
    if (data->staging) {
        location.pResource = data->staging_buffer.Get();
        location.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        location.PlacedFootprint = data->footprints[sub];
    } else {
        location.pResource = data->resource.Get();
        location.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        location.SubresourceIndex = sub;
    }
    return location;
}

void Context::CopyResource(ID3D11Resource *to, ID3D11Resource *from)
{
    ResourceData *t = DataOf(to), *f = DataOf(from);
    if (!t || !f) return;
    ID3D12GraphicsCommandList *list = engine.list();
    Transition(t, D3D12_RESOURCE_STATE_COPY_DEST);
    Transition(f, D3D12_RESOURCE_STATE_COPY_SOURCE);
    FlushBarriers();
    if (t->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        bool sliced = f->dynamic || f->pooled;
        ID3D12Resource *source = sliced ? f->current.resource : f->staging ? f->staging_buffer.Get() : f->resource.Get();
        UINT64 source_offset = sliced ? f->current.offset : 0;
        ID3D12Resource *target = t->staging ? t->staging_buffer.Get() : t->resource.Get();
        list->CopyBufferRegion(target, 0, source, source_offset, std::min(t->desc.Width, f->desc.Width));
    } else if (!t->staging && !f->staging) {
        list->CopyResource(t->resource.Get(), f->resource.Get());
    } else {
        for (UINT plane = 0; plane < std::min(t->planes, f->planes); plane++)
            for (UINT s = 0; s < t->subresources; s++) {
                D3D12_TEXTURE_COPY_LOCATION a = Location(t, s, plane), b = Location(f, s, plane);
                list->CopyTextureRegion(&a, 0, 0, 0, &b, nullptr);
            }
    }
    if (t->staging) t->copy_fence = engine.pending();
    if (f->staging) f->copy_fence = engine.pending();
}

void Context::CopySubresourceRegion(ID3D11Resource *to, UINT to_sub, UINT x, UINT y, UINT z, ID3D11Resource *from,
                                    UINT from_sub, const D3D11_BOX *box)
{
    ResourceData *t = DataOf(to), *f = DataOf(from);
    if (!t || !f) return;
    Transition(t, D3D12_RESOURCE_STATE_COPY_DEST);
    Transition(f, D3D12_RESOURCE_STATE_COPY_SOURCE);
    FlushBarriers();
    ID3D12GraphicsCommandList *list = engine.list();
    if (t->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        bool sliced = f->dynamic || f->pooled;
        ID3D12Resource *source = sliced ? f->current.resource : f->staging ? f->staging_buffer.Get() : f->resource.Get();
        UINT64 base = sliced ? f->current.offset : 0, start = box ? box->left : 0;
        UINT64 size = box ? box->right - box->left : f->desc.Width;
        list->CopyBufferRegion(t->staging ? t->staging_buffer.Get() : t->resource.Get(), x, source, base + start, size);
    } else {
        for (UINT plane = 0; plane < std::min(t->planes, f->planes); plane++) {
            D3D12_TEXTURE_COPY_LOCATION a = Location(t, to_sub, plane), b = Location(f, from_sub, plane);
            list->CopyTextureRegion(&a, x, y, z, &b, (const D3D12_BOX *)box);
        }
    }
    if (t->staging) t->copy_fence = engine.pending();
    if (f->staging) f->copy_fence = engine.pending();
}

void Context::UpdateSubresource(ID3D11Resource *to, UINT sub, const D3D11_BOX *box, const void *data, UINT row_pitch,
                                UINT depth_pitch)
{
    ResourceData *t = DataOf(to);
    if (!t || !data) return;
    ID3D12GraphicsCommandList *list = engine.list();
    if (t->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        UINT64 start = box ? box->left : 0, size = box ? box->right - box->left : t->desc.Width;
        if (t->dynamic) { std::memcpy(t->current.cpu + start, data, (size_t)size); return; }
        Upload up = engine.Allocate(size);
        std::memcpy(up.cpu, data, (size_t)size);
        Transition(t, D3D12_RESOURCE_STATE_COPY_DEST);
        FlushBarriers();
        list->CopyBufferRegion(t->resource.Get(), start, up.resource, up.offset, size);
        return;
    }
    /* The region's size: the box, or the whole subresource. */
    UINT mips = t->desc.MipLevels ? t->desc.MipLevels : 1, mip = sub % mips;
    UINT width = std::max((UINT)(t->desc.Width >> mip), 1u), height = std::max(t->desc.Height >> mip, 1u), depth = 1;
    if (t->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) depth = std::max((UINT)t->desc.DepthOrArraySize >> mip, 1u);
    UINT left = 0, top = 0, front = 0;
    if (box) {
        left = box->left; top = box->top; front = box->front;
        width = box->right - box->left; height = box->bottom - box->top; depth = box->back - box->front;
    }
    UINT block, bytes;
    format_layout(t->desc.Format, block, bytes);
    UINT columns = (width + block - 1) / block, rows = (height + block - 1) / block;
    UINT row_bytes = columns * bytes, pitch = (row_bytes + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) &
                                               ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    Upload up = engine.Allocate((UINT64)pitch * rows * depth, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    for (UINT zz = 0; zz < depth; zz++)
        for (UINT r = 0; r < rows; r++)
            std::memcpy(up.cpu + ((UINT64)zz * rows + r) * pitch,
                        (const uint8_t *)data + (UINT64)zz * depth_pitch + (UINT64)r * row_pitch, row_bytes);
    Transition(t, D3D12_RESOURCE_STATE_COPY_DEST);
    FlushBarriers();
    D3D12_TEXTURE_COPY_LOCATION target = Location(t, sub);
    D3D12_TEXTURE_COPY_LOCATION source = {up.resource, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    source.PlacedFootprint.Offset = up.offset;
    source.PlacedFootprint.Footprint = {t->desc.Format, columns * block, rows * block, depth, pitch};
    list->CopyTextureRegion(&target, left, top, front, &source, nullptr);
}

void Context::ResolveSubresource(ID3D11Resource *to, UINT to_sub, ID3D11Resource *from, UINT from_sub, DXGI_FORMAT format)
{
    ResourceData *t = DataOf(to), *f = DataOf(from);
    if (!t || !f) return;
    Transition(t, D3D12_RESOURCE_STATE_RESOLVE_DEST);
    Transition(f, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
    FlushBarriers();
    engine.list()->ResolveSubresource(t->resource.Get(), to_sub, f->resource.Get(), from_sub, format);
}

/* ── Map, queries, flush ────────────────────────────────────────────── */

HRESULT Context::Map(ID3D11Resource *resource, UINT sub, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE *out)
{
    ResourceData *data = DataOf(resource);
    if (!data || !out) return E_INVALIDARG;
    if (data->dynamic) {
        if ((type == D3D11_MAP_WRITE_DISCARD || !data->current.cpu) && !RenameDynamic(engine, *data)) return E_OUTOFMEMORY;
        out->pData = data->current.cpu;
        out->RowPitch = out->DepthPitch = (UINT)data->desc.Width;
        return S_OK;
    }
    if (data->dynamic_texture) {
        if (sub >= data->footprints.size()) return E_INVALIDARG;
        /* Always a new slice: the last one belonged to a list that may be
         * done, and the ring hands it out again. (Direct3D 11 maps a dynamic
         * texture with discard alone.) */
        data->current = engine.Allocate(data->footprint_total, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
        out->pData = data->current.cpu + data->footprints[sub].Offset;
        out->RowPitch = data->footprints[sub].Footprint.RowPitch;
        out->DepthPitch = out->RowPitch * data->rows[sub];
        return S_OK;
    }
    if (data->staging) {
        if (data->copy_fence > engine.completed()) {
            if (flags & D3D11_MAP_FLAG_DO_NOT_WAIT) {
                if (data->copy_fence > engine.submitted()) engine.Submit();
                return DXGI_ERROR_WAS_STILL_DRAWING;
            }
            engine.Wait(data->copy_fence);
        }
        if (sub >= data->subresources) return E_INVALIDARG;
        if (data->planes == 2) {
            /* D3D11's packed texels, from the two planes; written back at
             * Unmap (a WRITE map keeps what was there, so it is filled too). */
            uint8_t *packed = data->packed.data() + data->packed_offset[sub];
            ConvertPlanes(data->desc.Format, data->mapped, data->footprints[sub],
                          data->footprints[sub + data->subresources], data->rows[sub], packed, data->packed_pitch[sub], true);
            data->packed_dirty[sub] = type != D3D11_MAP_READ;
            out->pData = packed;
            out->RowPitch = data->packed_pitch[sub];
            out->DepthPitch = out->RowPitch * data->rows[sub];
            return S_OK;
        }
        out->pData = data->mapped + data->footprints[sub].Offset;
        out->RowPitch = data->footprints[sub].Footprint.RowPitch;
        out->DepthPitch = out->RowPitch * data->rows[sub];
        return S_OK;
    }
    static int reported;
    if (reported++ < 5) std::fprintf(stderr, "[D3D12] Map of a default-usage resource is not supported\n");
    return E_INVALIDARG;
}

/* A dynamic texture's writes go to the texture now. */
void Context::Unmap(ID3D11Resource *resource, UINT sub)
{
    ResourceData *data = DataOf(resource);
    if (data && data->staging && data->planes == 2 && sub < data->subresources && data->packed_dirty[sub]) {
        ConvertPlanes(data->desc.Format, data->mapped, data->footprints[sub], data->footprints[sub + data->subresources],
                      data->rows[sub], data->packed.data() + data->packed_offset[sub], data->packed_pitch[sub], false);
        data->packed_dirty[sub] = false;
        return;
    }
    if (!data || !data->dynamic_texture || !data->current.cpu || sub >= data->footprints.size()) return;
    Transition(data, D3D12_RESOURCE_STATE_COPY_DEST);
    FlushBarriers();
    D3D12_TEXTURE_COPY_LOCATION to = {data->resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    to.SubresourceIndex = sub;
    D3D12_TEXTURE_COPY_LOCATION from = {data->current.resource, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    from.PlacedFootprint = data->footprints[sub];
    from.PlacedFootprint.Offset += data->current.offset;
    engine.list()->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
}

void Context::End(ID3D11Asynchronous *async)
{
    Query *query = static_cast<Query *>(static_cast<ID3D11Query *>(async));
    if (query && query->desc_.Query == D3D11_QUERY_EVENT) query->fence = engine.pending();
}

HRESULT Context::GetData(ID3D11Asynchronous *async, void *data, UINT size, UINT flags)
{
    Query *query = static_cast<Query *>(static_cast<ID3D11Query *>(async));
    if (!query) return E_INVALIDARG;
    switch (query->desc_.Query) {
    case D3D11_QUERY_EVENT:
        if (query->fence > engine.submitted()) {
            if (flags & D3D11_ASYNC_GETDATA_DONOTFLUSH) return S_FALSE;
            engine.Submit();
        }
        if (engine.completed() < query->fence) return S_FALSE;
        if (data && size >= sizeof(BOOL)) *(BOOL *)data = TRUE;
        return S_OK;
    case D3D11_QUERY_TIMESTAMP_DISJOINT:   /* profiling only: always "disjoint" */
        if (data && size >= sizeof(D3D11_QUERY_DATA_TIMESTAMP_DISJOINT)) {
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT *d = (D3D11_QUERY_DATA_TIMESTAMP_DISJOINT *)data;
            d->Frequency = 1000000000ull;
            d->Disjoint = TRUE;
        }
        return S_OK;
    default:
        if (data) std::memset(data, 0, size);
        return S_OK;
    }
}

void Context::Flush() { engine.Submit(); }

}  // namespace d12
