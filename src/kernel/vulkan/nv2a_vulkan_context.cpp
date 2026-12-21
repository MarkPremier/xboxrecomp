/* The Vulkan layer's immediate context: the renderer's Direct3D 11 state and
 * calls, recorded on the engine's command buffer. Draws go in dynamic
 * rendering instances, begun when the targets change and ended before any
 * copy, clear of something else, dispatch or barrier. */
#include "nv2a_vulkan_context.h"
#include <algorithm>
#include <climits>
#include <condition_variable>
#include <cstdio>
#include <thread>
#include <vector>

namespace vkl {

ID3D11DeviceContext *ContextInterface(Context *context) { return context; }

Context::Context(Device *owner) : device(owner), engine(owner->engine)
{
    engine.on_end = OnEnd;
    engine.on_begin = OnBegin;
    engine.callback_arg = this;
    OnBegin(this);
}

void Context::OnEnd(void *self)
{
    Context *c = (Context *)self;
    c->EndRendering();
    c->FlushBarriers();
}

void Context::OnBegin(void *self)
{
    Context *c = (Context *)self;
    c->rendering_ = false;
    c->targets_dirty_ = c->viewports_dirty_ = c->dynamic_dirty_ = true;
    c->bound_pipeline_ = VK_NULL_HANDLE;
    c->pushed_valid_ = false;
    c->sent_.valid = false;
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

ULONG Context::AddRef() { ++refs_; return static_cast<ID3D11Device *>(device)->AddRef(); }
ULONG Context::Release() { --refs_; return static_cast<ID3D11Device *>(device)->Release(); }

void Context::GetDevice(ID3D11Device **out)
{
    *out = device;
    (*out)->AddRef();
}

/* ── Barriers ───────────────────────────────────────────────────────── */

void Context::Transition(ResourceData *data, Use use)
{
    if (!data || data->dynamic || data->pooled) return;
    Use old = data->use;
    data->use = use;
    if (old == kNone) return;
    /* Reads after reads, and attachment writes after their own kind, need nothing. */
    if (old == use && (use == kRead || use == kCopySource || use == kColor || use == kDepth)) return;
    VkPipelineStageFlags2 stages;
    VkAccessFlags2 access;
    UseMasks(old, stages, access, true);
    src_stages_ |= stages;
    src_access_ |= access;
    UseMasks(use, stages, access, false);
    dst_stages_ |= stages;
    dst_access_ |= access;
}

void Context::FlushBarriers()
{
    if (!src_stages_ && !dst_stages_) return;
    EndRendering();
    VkMemoryBarrier2 barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, src_stages_, src_access_, dst_stages_,
                                dst_access_};
    VkDependencyInfo dependency = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.memoryBarrierCount = 1;
    dependency.pMemoryBarriers = &barrier;
    vkCmdPipelineBarrier2(engine.cmd(), &dependency);
    src_stages_ = dst_stages_ = 0;
    src_access_ = dst_access_ = 0;
}

void Context::EndRendering()
{
    if (!rendering_) return;
    vkCmdEndRendering(engine.cmd());
    rendering_ = false;
}

/* ── State ──────────────────────────────────────────────────────────── */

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
    if (topology != topology_) { topology_ = topology; pipeline_dirty_ = true; }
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
                          ID3D11Buffer *const *buffers, const UINT *first, const UINT *number)
{
    for (UINT i = 0; i < count && start + i < capacity; i++) {
        change(slots[start + i].buffer, buffers ? buffers[i] : nullptr);
        slots[start + i].first = first ? first[i] : 0;
        slots[start + i].count = number ? number[i] : 0;
        slots[start + i].direct = VK_NULL_HANDLE;
    }
}

Nv2aDirectMemory Context::Current(const Nv2aDirectMemory &memory)
{
    if (memory.serial == engine.pending()) return memory;
    /* Allocated before the command buffer was submitted: its bytes into this
     * one's memory (a slow read of write-combined memory, but rare). */
    Upload upload = engine.Allocate(memory.size, 256);
    if (!upload.cpu) return memory;
    std::memcpy(upload.cpu, memory.cpu, memory.size);
    direct_copies++;
    return {upload.cpu, 0, (uint64_t)upload.buffer, upload.offset, engine.pending(), memory.size};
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
            s->first = s->count = 0;
            s->direct = (VkBuffer)memory.buffer;
            s->direct_offset = memory.offset;
            s->direct_size = memory.size;
        }
}

void Context::DirectGeometry(Nv2aDirectMemory memory, uint32_t stride, uint32_t index_at)
{
    memory = Current(memory);
    change(vertex_buffer_, (ID3D11Buffer *)nullptr);
    direct_vertices_ = true;
    direct_buffer_ = (VkBuffer)memory.buffer;
    direct_vertex_offset_ = memory.offset;
    direct_stride_ = stride;
    if (index_at != UINT32_MAX && index_at < memory.size) {
        change(index_buffer_, (ID3D11Buffer *)nullptr);
        direct_indices_ = true;
        direct_index_offset_ = memory.offset + index_at;
    } else {
        change(index_buffer_, (ID3D11Buffer *)nullptr);
        direct_indices_ = false;
    }
}

void Context::VSSetConstantBuffers(UINT start, UINT count, ID3D11Buffer *const *buffers)
{ set_constants(vs_constants_, 3, start, count, buffers, nullptr, nullptr); }
void Context::PSSetConstantBuffers(UINT start, UINT count, ID3D11Buffer *const *buffers)
{ set_constants(ps_constants_, 3, start, count, buffers, nullptr, nullptr); }
void Context::GSSetConstantBuffers(UINT start, UINT count, ID3D11Buffer *const *buffers)
{ set_constants(gs_constants_, 1, start, count, buffers, nullptr, nullptr); }
void Context::CSSetConstantBuffers(UINT start, UINT count, ID3D11Buffer *const *buffers)
{ set_constants(cs_constants_, 2, start, count, buffers, nullptr, nullptr); }
void Context::VSSetConstantBuffers1(UINT start, UINT count, ID3D11Buffer *const *buffers, const UINT *first, const UINT *number)
{ set_constants(vs_constants_, 3, start, count, buffers, first, number); }
void Context::PSSetConstantBuffers1(UINT start, UINT count, ID3D11Buffer *const *buffers, const UINT *first, const UINT *number)
{ set_constants(ps_constants_, 3, start, count, buffers, first, number); }
void Context::GSSetConstantBuffers1(UINT start, UINT count, ID3D11Buffer *const *buffers, const UINT *first, const UINT *number)
{ set_constants(gs_constants_, 1, start, count, buffers, first, number); }

bool Context::BoundAsTarget(ID3D11Resource *resource) const
{
    for (UINT i = 0; i < target_count_; i++)
        if (targets_[i] && static_cast<RenderTargetView *>(targets_[i].Get())->resource() == resource) return true;
    return depth_ && static_cast<DepthStencilView *>(depth_.Get())->resource() == resource;
}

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
        if (view && BoundAsTarget(static_cast<ShaderResourceView *>(view)->resource())) view = nullptr;
        if (change(views_[start + i], view)) views_dirty_ = true;
    }
}

void Context::PSSetSamplers(UINT start, UINT count, ID3D11SamplerState *const *samplers)
{
    for (UINT i = 0; i < count && start + i < 4; i++)
        if (change(samplers_[start + i], samplers ? samplers[i] : nullptr)) samplers_dirty_ = true;
}

void Context::CSSetUnorderedAccessViews(UINT start, UINT count, ID3D11UnorderedAccessView *const *views, const UINT *)
{
    if (start == 0 && count) uav_ = views ? views[0] : nullptr;
}

void Context::OMSetRenderTargets(UINT count, ID3D11RenderTargetView *const *targets, ID3D11DepthStencilView *depth)
{
    /* The same again: rendering goes on (their shader resources were
     * unbound when they were bound). */
    bool same = std::min(count, 8u) == target_count_ && depth == depth_.Get();
    for (UINT i = 0; i < 8 && same; i++)
        same = targets_[i].Get() == (i < count && targets ? targets[i] : nullptr);
    if (same) return;
    pipeline_dirty_ = true;
    for (UINT i = 0; i < 8; i++) change(targets_[i], i < count && targets ? targets[i] : nullptr);
    target_count_ = std::min(count, 8u);
    change(depth_, depth);
    for (UINT i = 0; i < target_count_; i++)
        if (targets_[i]) ForgetShaderResource(static_cast<RenderTargetView *>(targets_[i].Get())->resource());
    if (depth_) ForgetShaderResource(static_cast<DepthStencilView *>(depth_.Get())->resource());
    targets_dirty_ = true;
}

void Context::OMSetBlendState(ID3D11BlendState *state, const FLOAT factor[4], UINT mask)
{
    if (change(blend_, state)) pipeline_dirty_ = true;
    FLOAT wanted[4] = {1, 1, 1, 1};
    if (factor) std::memcpy(wanted, factor, sizeof wanted);
    if (std::memcmp(wanted, blend_factor_, sizeof wanted)) {
        std::memcpy(blend_factor_, wanted, sizeof wanted);
        dynamic_dirty_ = true;
    }
    if (mask != sample_mask_) { sample_mask_ = mask; pipeline_dirty_ = true; }
}

void Context::OMSetDepthStencilState(ID3D11DepthStencilState *state, UINT reference)
{
    if (change(depth_state_, state)) pipeline_dirty_ = true;
    if (reference != stencil_ref_) { stencil_ref_ = reference; dynamic_dirty_ = true; }
}

void Context::RSSetState(ID3D11RasterizerState *state)
{
    if (!change(raster_, state)) return;
    pipeline_dirty_ = true;
    viewports_dirty_ = true;   /* the scissor test may have changed */
}

void Context::RSSetViewports(UINT count, const D3D11_VIEWPORT *viewports)
{
    UINT wanted = count ? 1 : 0;   /* the renderer uses one */
    if (wanted == viewport_count_ && (!count || !std::memcmp(&viewport_, viewports, sizeof viewport_))) return;
    viewport_count_ = wanted;
    if (count) viewport_ = viewports[0];
    viewports_dirty_ = true;
}

void Context::RSSetScissorRects(UINT count, const D3D11_RECT *rects)
{
    UINT wanted = count ? 1 : 0;
    if (wanted == scissor_count_ && (!count || !std::memcmp(&scissor_, rects, sizeof scissor_))) return;
    scissor_count_ = wanted;
    if (count) scissor_ = rects[0];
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
    targets_dirty_ = viewports_dirty_ = dynamic_dirty_ = true;
    pipeline_dirty_ = views_dirty_ = samplers_dirty_ = true;
    pushed_valid_ = false;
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

static VkBlendFactor blend_factor(D3D11_BLEND blend)
{
    switch (blend) {
    case D3D11_BLEND_ZERO: return VK_BLEND_FACTOR_ZERO;
    case D3D11_BLEND_ONE: return VK_BLEND_FACTOR_ONE;
    case D3D11_BLEND_SRC_COLOR: return VK_BLEND_FACTOR_SRC_COLOR;
    case D3D11_BLEND_INV_SRC_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case D3D11_BLEND_SRC_ALPHA: return VK_BLEND_FACTOR_SRC_ALPHA;
    case D3D11_BLEND_INV_SRC_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case D3D11_BLEND_DEST_ALPHA: return VK_BLEND_FACTOR_DST_ALPHA;
    case D3D11_BLEND_INV_DEST_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case D3D11_BLEND_DEST_COLOR: return VK_BLEND_FACTOR_DST_COLOR;
    case D3D11_BLEND_INV_DEST_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case D3D11_BLEND_SRC_ALPHA_SAT: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case D3D11_BLEND_BLEND_FACTOR: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case D3D11_BLEND_INV_BLEND_FACTOR: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case D3D11_BLEND_SRC1_COLOR: return VK_BLEND_FACTOR_SRC1_COLOR;
    case D3D11_BLEND_INV_SRC1_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    case D3D11_BLEND_SRC1_ALPHA: return VK_BLEND_FACTOR_SRC1_ALPHA;
    case D3D11_BLEND_INV_SRC1_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    default: return VK_BLEND_FACTOR_ONE;
    }
}

static VkStencilOpState stencil_face(const D3D11_DEPTH_STENCILOP_DESC &d, UINT8 read, UINT8 write)
{
    VkStencilOpState s = {};
    s.failOp = (VkStencilOp)(d.StencilFailOp - 1);
    s.depthFailOp = (VkStencilOp)(d.StencilDepthFailOp - 1);
    s.passOp = (VkStencilOp)(d.StencilPassOp - 1);
    s.compareOp = (VkCompareOp)(d.StencilFunc - 1);
    s.compareMask = read;
    s.writeMask = write;
    return s;
}

static bool topology_of(D3D11_PRIMITIVE_TOPOLOGY t, VkPrimitiveTopology &out)
{
    switch (t) {
    case D3D11_PRIMITIVE_TOPOLOGY_POINTLIST: out = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; return true;
    case D3D11_PRIMITIVE_TOPOLOGY_LINELIST: out = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; return true;
    case D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP: out = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; return true;
    case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST: out = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; return true;
    case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP: out = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; return true;
    default: return false;
    }
}

namespace {

/* Everything a graphics pipeline's creation points to, in one place that
 * does not move (made on the heap, never copied). */
struct PipelineBuild {
    uint64_t hash = 0;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11GeometryShader> gs;
    ComPtr<ID3D11InputLayout> layout;
    VkPipelineShaderStageCreateInfo stages[3] = {};
    uint32_t stage_count = 0;
    VkVertexInputBindingDescription binding = {};
    std::vector<VkVertexInputAttributeDescription> attributes;
    VkPipelineVertexInputStateCreateInfo vertex_input = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    VkPipelineViewportStateCreateInfo viewport = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    VkPipelineRasterizationStateCreateInfo raster = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    VkSampleMask mask = 0xFFFFFFFF;
    VkPipelineMultisampleStateCreateInfo multisample = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    VkPipelineDepthStencilStateCreateInfo depth = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState blends[8] = {};
    VkPipelineColorBlendStateCreateInfo blend = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    VkDynamicState dynamics[5] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
                                  VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE};
    VkPipelineDynamicStateCreateInfo dynamic = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    VkFormat colors[8] = {};
    VkPipelineRenderingCreateInfo rendering = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    VkGraphicsPipelineCreateInfo info = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    VkDevice device = VK_NULL_HANDLE;
    VkPipelineCache cache = VK_NULL_HANDLE;
    VkPipeline made = VK_NULL_HANDLE;
    VkResult result = VK_SUCCESS;
    uint64_t ids[3] = {};

    VkResult Make()
    {
        ULONGLONG started = GetTickCount64();
        result = vkCreateGraphicsPipelines(device, cache, 1, &info, nullptr, &made);
        if (result != VK_SUCCESS) made = VK_NULL_HANDLE;
        ULONGLONG took = GetTickCount64() - started;
        static std::atomic<int> reported{0};
        if (took >= 50 && reported++ < 20)
            std::fprintf(stderr, "[VULKAN] a pipeline took %llu ms to make (thread %lu)\n", (unsigned long long)took,
                         GetCurrentThreadId());
        return result;
    }
};

class PipelineThreads {
public:
    void Add(std::unique_ptr<PipelineBuild> job)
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
    void Take(std::vector<std::unique_ptr<PipelineBuild>> &out)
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
            std::unique_ptr<PipelineBuild> job;
            {
                std::unique_lock<std::mutex> hold(lock_);
                wake_.wait(hold, [this] { return !queue_.empty(); });
                job = std::move(queue_.front());
                queue_.pop_front();
            }
            job->Make();
            std::lock_guard<std::mutex> hold(lock_);
            done_.push_back(std::move(job));
            done_count_.store(done_.size(), std::memory_order_release);
        }
    }
    std::mutex lock_;
    std::condition_variable wake_;
    bool started_ = false;
    std::deque<std::unique_ptr<PipelineBuild>> queue_;
    std::vector<std::unique_ptr<PipelineBuild>> done_;
    std::atomic<size_t> done_count_{0};
};

PipelineThreads &pipeline_threads()
{
    static PipelineThreads *threads = new PipelineThreads();
    return *threads;
}

}  // namespace

static void report_pipeline_failure(VkResult result, const uint64_t ids[3])
{
    static int reported;
    if (reported++ < 20)
        std::fprintf(stderr, "[VULKAN] pipeline failed: %s (vs %llu ps %llu gs %llu)\n", ResultName(result),
                     (unsigned long long)ids[0], (unsigned long long)ids[1], (unsigned long long)ids[2]);
}

VkPipeline Context::Pipeline()
{
    VkPrimitiveTopology topology;
    if (!topology_of(topology_, topology)) return VK_NULL_HANDLE;
    VertexShader *vs = static_cast<VertexShader *>(vs_.Get());
    if (!vs || !vs->module) return VK_NULL_HANDLE;
    struct Key {
        uint64_t vs, ps, gs, layout, blend, raster, depth;
        UINT mask, topology, targets, samples, depth_read_only;
        VkFormat formats[8], depth_format;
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
    key.vs = vs->id;
    key.ps = ps_ ? static_cast<PixelShader *>(ps_.Get())->id : 0;
    key.gs = gs_ ? static_cast<GeometryShader *>(gs_.Get())->id : 0;
    key.layout = layout_ ? static_cast<InputLayout *>(layout_.Get())->id : 0;
    key.blend = blend_state ? blend_state->hash : blend_default_hash;
    key.raster = raster_state ? raster_state->hash : raster_default_hash;   /* without the scissor test */
    key.depth = depth_stencil ? depth_stencil->hash : depth_default_hash;
    key.mask = sample_mask_;
    key.topology = (UINT)topology;
    key.samples = 1;
    for (UINT i = 0; i < target_count_; i++)
        if (targets_[i]) {
            RenderTargetView *view = static_cast<RenderTargetView *>(targets_[i].Get());
            key.formats[i] = view->format;
            key.samples = view->samples;
        }
    key.targets = target_count_;
    DepthStencilView *dsv = static_cast<DepthStencilView *>(depth_.Get());
    if (dsv) {
        key.depth_format = dsv->format;
        key.samples = dsv->samples;
        key.depth_read_only = dsv->desc().Flags & D3D11_DSV_READ_ONLY_DEPTH;
    }
    uint64_t hash = HashBytes(&key, sizeof key);
    auto found = pipelines_.find(hash);
    if (found != pipelines_.end()) return found->second;
    std::vector<std::unique_ptr<PipelineBuild>> made;
    pipeline_threads().Take(made);
    for (auto &job : made) {
        if (job->result != VK_SUCCESS) report_pipeline_failure(job->result, job->ids);
        pipelines_pending_.erase(job->hash);
        if (pipelines_.count(job->hash)) {   /* made here meanwhile */
            if (job->made) vkDestroyPipeline(engine.device, job->made, nullptr);
            continue;
        }
        pipelines_[job->hash] = job->made;
        pipelines_pending_.erase(job->hash);
    }
    found = pipelines_.find(hash);
    if (found != pipelines_.end()) return found->second;
    bool pending = pipelines_pending_.count(hash) != 0;
    if (pending && background_) { draws_waited_++; return VK_NULL_HANDLE; }

    std::unique_ptr<PipelineBuild> b(new PipelineBuild());
    b->hash = hash;
    b->device = engine.device;
    b->cache = engine.pipeline_cache;
    b->vs = vs;
    b->ps = static_cast<ID3D11PixelShader *>(ps_.Get());
    b->gs = static_cast<ID3D11GeometryShader *>(gs_.Get());
    b->layout = static_cast<ID3D11InputLayout *>(layout_.Get());
    b->ids[0] = key.vs; b->ids[1] = key.ps; b->ids[2] = key.gs;
    auto stage = [&](VkShaderStageFlagBits kind, VkShaderModule module, const std::string &entry) {
        VkPipelineShaderStageCreateInfo &s = b->stages[b->stage_count++];
        s = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        s.stage = kind;
        s.module = module;
        s.pName = entry.c_str();
    };
    stage(VK_SHADER_STAGE_VERTEX_BIT, vs->module, vs->entry);
    if (GeometryShader *gs = static_cast<GeometryShader *>(gs_.Get()))
        if (gs->module) stage(VK_SHADER_STAGE_GEOMETRY_BIT, gs->module, gs->entry);
    if (PixelShader *ps = static_cast<PixelShader *>(ps_.Get()))
        if (ps->module) stage(VK_SHADER_STAGE_FRAGMENT_BIT, ps->module, ps->entry);
    if (InputLayout *layout = static_cast<InputLayout *>(layout_.Get())) {
        b->attributes = layout->attributes;
        b->binding = {0, 0, VK_VERTEX_INPUT_RATE_VERTEX};
        b->vertex_input.vertexBindingDescriptionCount = 1;
        b->vertex_input.pVertexBindingDescriptions = &b->binding;
        b->vertex_input.vertexAttributeDescriptionCount = (uint32_t)b->attributes.size();
        b->vertex_input.pVertexAttributeDescriptions = b->attributes.data();
    }
    b->assembly.topology = topology;
    /* Direct3D 11 always cuts strips at an index of all ones. */
    b->assembly.primitiveRestartEnable = topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP ||
                                         topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    b->viewport.viewportCount = 1;
    b->viewport.scissorCount = 1;
    b->raster.depthClampEnable = !raster.DepthClipEnable;
    b->raster.polygonMode = raster.FillMode == D3D11_FILL_WIREFRAME ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
    b->raster.cullMode = (VkCullModeFlags)(raster.CullMode - 1);
    b->raster.frontFace = raster.FrontCounterClockwise ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    b->raster.depthBiasEnable = raster.DepthBias != 0 || raster.SlopeScaledDepthBias != 0.0f;
    b->raster.depthBiasConstantFactor = (float)raster.DepthBias;
    b->raster.depthBiasClamp = raster.DepthBiasClamp;
    b->raster.depthBiasSlopeFactor = raster.SlopeScaledDepthBias;
    b->raster.lineWidth = 1.0f;
    b->mask = sample_mask_;
    b->multisample.rasterizationSamples = (VkSampleCountFlagBits)key.samples;
    b->multisample.pSampleMask = &b->mask;
    b->multisample.alphaToCoverageEnable = blend.AlphaToCoverageEnable;
    bool have_depth = dsv != nullptr;
    b->depth.depthTestEnable = have_depth && depth.DepthEnable;
    b->depth.depthWriteEnable = have_depth && depth.DepthEnable && depth.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL &&
                                !key.depth_read_only;
    b->depth.depthCompareOp = (VkCompareOp)(depth.DepthFunc - 1);
    b->depth.stencilTestEnable = have_depth && dsv->stencil && depth.StencilEnable;
    b->depth.front = stencil_face(depth.FrontFace, depth.StencilReadMask, depth.StencilWriteMask);
    b->depth.back = stencil_face(depth.BackFace, depth.StencilReadMask, depth.StencilWriteMask);
    for (UINT i = 0; i < key.targets; i++) {
        const D3D11_RENDER_TARGET_BLEND_DESC &s = blend.RenderTarget[blend.IndependentBlendEnable ? i : 0];
        VkPipelineColorBlendAttachmentState &t = b->blends[i];
        t.blendEnable = s.BlendEnable;
        t.srcColorBlendFactor = blend_factor(s.SrcBlend);
        t.dstColorBlendFactor = blend_factor(s.DestBlend);
        t.colorBlendOp = (VkBlendOp)(s.BlendOp - 1);
        t.srcAlphaBlendFactor = blend_factor(s.SrcBlendAlpha);
        t.dstAlphaBlendFactor = blend_factor(s.DestBlendAlpha);
        t.alphaBlendOp = (VkBlendOp)(s.BlendOpAlpha - 1);
        t.colorWriteMask = s.RenderTargetWriteMask & 15;
        b->colors[i] = key.formats[i];
    }
    b->blend.attachmentCount = key.targets;
    b->blend.pAttachments = b->blends;
    b->dynamic.dynamicStateCount = 5;
    b->dynamic.pDynamicStates = b->dynamics;
    b->rendering.colorAttachmentCount = key.targets;
    b->rendering.pColorAttachmentFormats = b->colors;
    b->rendering.depthAttachmentFormat = key.depth_format;
    b->rendering.stencilAttachmentFormat = dsv && dsv->stencil ? key.depth_format : VK_FORMAT_UNDEFINED;
    VkGraphicsPipelineCreateInfo &info = b->info;
    info.pNext = &b->rendering;
    info.stageCount = b->stage_count;
    info.pStages = b->stages;
    info.pVertexInputState = &b->vertex_input;
    info.pInputAssemblyState = &b->assembly;
    info.pViewportState = &b->viewport;
    info.pRasterizationState = &b->raster;
    info.pMultisampleState = &b->multisample;
    info.pDepthStencilState = &b->depth;
    info.pColorBlendState = &b->blend;
    info.pDynamicState = &b->dynamic;
    info.layout = device->graphics_layout;
    if (background_ && !pending) {
        pipelines_pending_.insert(hash);
        pipelines_background_++;
        draws_waited_++;
        pipeline_threads().Add(std::move(b));
        return VK_NULL_HANDLE;
    }
    if (b->Make() != VK_SUCCESS) report_pipeline_failure(b->result, b->ids);
    pipelines_[hash] = b->made;
    if (g_trace && pipelines_.size() % 100 == 0) std::fprintf(stderr, "[VULKAN] %zu pipelines\n", pipelines_.size());
    return b->made;
}

/* ── Draws ──────────────────────────────────────────────────────────── */

void Context::BeginRendering()
{
    EndRendering();
    VkRenderingAttachmentInfo colors[8] = {};
    UINT width = UINT_MAX, height = UINT_MAX;
    for (UINT i = 0; i < target_count_; i++) {
        VkRenderingAttachmentInfo &a = colors[i];
        a = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        a.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        RenderTargetView *view = static_cast<RenderTargetView *>(targets_[i].Get());
        render_views_[i] = view ? view->Handle() : VK_NULL_HANDLE;
        a.imageView = render_views_[i];
        if (view) { width = std::min(width, view->width); height = std::min(height, view->height); }
    }
    for (UINT i = target_count_; i < 8; i++) render_views_[i] = VK_NULL_HANDLE;
    VkRenderingAttachmentInfo depth = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    DepthStencilView *dsv = static_cast<DepthStencilView *>(depth_.Get());
    render_depth_ = dsv ? dsv->view : VK_NULL_HANDLE;
    if (dsv) {
        depth.imageView = dsv->view;
        depth.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        width = std::min(width, dsv->width);
        height = std::min(height, dsv->height);
    }
    if (width == UINT_MAX) width = height = 1;
    render_extent_ = {width, height};
    VkRenderingInfo info = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    info.renderArea = {{0, 0}, render_extent_};
    info.layerCount = 1;
    info.colorAttachmentCount = target_count_;
    info.pColorAttachments = colors;
    info.pDepthAttachment = dsv ? &depth : nullptr;
    info.pStencilAttachment = dsv && dsv->stencil ? &depth : nullptr;
    vkCmdBeginRendering(engine.cmd(), &info);
    rendering_ = true;
    targets_dirty_ = false;
}

static VkDescriptorBufferInfo constants_info(const Context::ConstantSlot &slot, Engine &engine)
{
    VkDeviceSize limit = engine.properties.limits.maxUniformBufferRange;
    if (slot.direct) return {slot.direct, slot.direct_offset, std::min(slot.direct_size, limit)};
    Buffer *buffer = static_cast<Buffer *>(slot.buffer.Get());
    if (!buffer) return {engine.zero_buffer, 0, 65536};
    VkDeviceSize base = 0;
    VkBuffer handle = buffer->Handle(base);
    if (!handle) return {engine.zero_buffer, 0, 65536};
    VkDeviceSize first = (VkDeviceSize)slot.first * 16, size = buffer->data.bytes;
    VkDeviceSize range = first < size ? size - first : 16;
    if (slot.count) range = std::min<VkDeviceSize>(range, (VkDeviceSize)slot.count * 16);
    return {handle, base + first, std::min(range, limit)};
}

void Context::PushDescriptors()
{
    /* A buffer's place is found each draw: a dynamic one moves when mapped. */
    VkDescriptorBufferInfo buffers[7];
    for (int i = 0; i < 3; i++) buffers[i] = constants_info(vs_constants_[i], engine);
    for (int i = 0; i < 3; i++) buffers[3 + i] = constants_info(ps_constants_[i], engine);
    buffers[6] = constants_info(gs_constants_[0], engine);
    bool changed = !pushed_valid_ || views_dirty_ || samplers_dirty_;
    if (views_dirty_) {
        for (int i = 0; i < 12; i++) {
            ShaderResourceView *view = static_cast<ShaderResourceView *>(views_[i].Get());
            images_[i] = {VK_NULL_HANDLE, view && view->view ? view->view : engine.null_views[i], VK_IMAGE_LAYOUT_GENERAL};
        }
        views_dirty_ = false;
    }
    if (samplers_dirty_) {
        for (int i = 0; i < 4; i++) {
            SamplerState *s = static_cast<SamplerState *>(samplers_[i].Get());
            sampler_infos_[i] = {s && s->sampler ? s->sampler : engine.default_sampler, VK_NULL_HANDLE,
                                 VK_IMAGE_LAYOUT_UNDEFINED};
        }
        samplers_dirty_ = false;
    }
    if (!changed && !std::memcmp(buffers, pushed_buffers_, sizeof buffers)) return;
    VkDescriptorImageInfo *images = images_, *samplers = sampler_infos_;
    VkWriteDescriptorSet writes[3] = {};
    for (auto &w : writes) w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].dstBinding = 0;
    writes[0].descriptorCount = 7;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    writes[0].pBufferInfo = buffers;
    writes[1].dstBinding = 7;
    writes[1].descriptorCount = 12;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    writes[1].pImageInfo = images;
    writes[2].dstBinding = 19;
    writes[2].descriptorCount = 4;
    writes[2].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    writes[2].pImageInfo = samplers;
    vkCmdPushDescriptorSetKHR(engine.cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, device->graphics_layout, 0, 3, writes);
    std::memcpy(pushed_buffers_, buffers, sizeof buffers);
    pushed_valid_ = true;
}

bool Context::PrepareDraw()
{
    if (!viewport_count_ || viewport_.Width <= 0 || viewport_.Height <= 0 || (!target_count_ && !depth_)) {
        skipped_state++;
        return false;
    }
    for (UINT i = 0; i < target_count_; i++)
        if (targets_[i]) Transition(static_cast<RenderTargetView *>(targets_[i].Get())->data(), kColor);
    if (depth_) Transition(static_cast<DepthStencilView *>(depth_.Get())->data(), kDepth);
    for (auto &view : views_)
        if (view) Transition(static_cast<ShaderResourceView *>(view.Get())->data(), kRead);
    if (vertex_buffer_) Transition(&static_cast<Buffer *>(vertex_buffer_.Get())->data, kRead);
    if (index_buffer_) Transition(&static_cast<Buffer *>(index_buffer_.Get())->data, kRead);
    for (auto *slots : {vs_constants_, ps_constants_})
        for (int i = 0; i < 3; i++)
            if (slots[i].buffer) Transition(&static_cast<Buffer *>(slots[i].buffer.Get())->data, kRead);
    if (gs_constants_[0].buffer) Transition(&static_cast<Buffer *>(gs_constants_[0].buffer.Get())->data, kRead);

    if (pipeline_dirty_ || !current_pipeline_) {
        current_pipeline_ = Pipeline();
        pipeline_dirty_ = false;
    }
    VkPipeline pipeline = current_pipeline_;
    if (!pipeline) { skipped_pipeline++; return false; }
    draws++;
    FlushBarriers();
    if (!rendering_ || targets_dirty_) BeginRendering();
    VkCommandBuffer cmd = engine.cmd();
    if (pipeline != bound_pipeline_) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        bound_pipeline_ = pipeline;
    }
    if (viewports_dirty_) {
        /* Direct3D's y runs down: a viewport of negative height flips it. */
        VkViewport v = {viewport_.TopLeftX, viewport_.TopLeftY + viewport_.Height, viewport_.Width, -viewport_.Height,
                        viewport_.MinDepth, viewport_.MaxDepth};
        vkCmdSetViewport(cmd, 0, 1, &v);
        bool scissor = raster_ && static_cast<RasterizerState *>(raster_.Get())->desc().ScissorEnable;
        VkRect2D rect = {{0, 0}, {32768, 32768}};
        if (scissor && scissor_count_) {
            LONG left = std::max(scissor_.left, 0L), top = std::max(scissor_.top, 0L);
            LONG right = std::max(scissor_.right, left), bottom = std::max(scissor_.bottom, top);
            rect = {{(int32_t)left, (int32_t)top}, {(uint32_t)(right - left), (uint32_t)(bottom - top)}};
        }
        vkCmdSetScissor(cmd, 0, 1, &rect);
        viewports_dirty_ = false;
    }
    if (dynamic_dirty_) {
        vkCmdSetBlendConstants(cmd, blend_factor_);
        vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, stencil_ref_);
        dynamic_dirty_ = false;
    }
    PushDescriptors();
    /* The buffers, when they differ from what the command buffer has (a
     * dynamic one's place found each draw). */
    const bool fresh = !sent_.valid;
    VkBuffer vertices = VK_NULL_HANDLE;
    VkDeviceSize vertex_offset = 0, vertex_stride = 0;
    if (direct_vertices_) {
        vertices = direct_buffer_;
        vertex_offset = direct_vertex_offset_;
        vertex_stride = direct_stride_;
    } else if (vertex_buffer_) {
        vertices = static_cast<Buffer *>(vertex_buffer_.Get())->Handle(vertex_offset);
        vertex_offset += vertex_offset_;
        vertex_stride = vertex_stride_;
    } else if (layout_) vertices = engine.zero_buffer;
    if (vertices && (fresh || vertices != sent_.vertices || vertex_offset != sent_.vertex_offset ||
                     vertex_stride != sent_.vertex_stride)) {
        vkCmdBindVertexBuffers2(cmd, 0, 1, &vertices, &vertex_offset, nullptr, &vertex_stride);
        sent_.vertices = vertices;
        sent_.vertex_offset = vertex_offset;
        sent_.vertex_stride = vertex_stride;
    }
    if (index_buffer_ || direct_indices_) {
        VkDeviceSize offset = 0;
        VkBuffer handle;
        VkIndexType type;
        if (direct_indices_) {
            handle = direct_buffer_;
            offset = direct_index_offset_;
            type = VK_INDEX_TYPE_UINT32;
        } else {
            handle = static_cast<Buffer *>(index_buffer_.Get())->Handle(offset);
            offset += index_offset_;
            type = index_format_ == DXGI_FORMAT_R32_UINT ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
        }
        if (handle && (fresh || handle != sent_.indices || offset != sent_.index_offset || type != sent_.index_type)) {
            vkCmdBindIndexBuffer(cmd, handle, offset, type);
            sent_.indices = handle;
            sent_.index_offset = offset;
            sent_.index_type = type;
        }
    }
    sent_.valid = true;
    return true;
}

void Context::Draw(UINT count, UINT start)
{
    if (PrepareDraw()) vkCmdDraw(engine.cmd(), count, 1, start, 0);
}

void Context::DrawIndexed(UINT count, UINT start, INT base)
{
    if ((index_buffer_ || direct_indices_) && PrepareDraw()) vkCmdDrawIndexed(engine.cmd(), count, 1, start, base, 0);
}

void Context::Dispatch(UINT x, UINT y, UINT z)
{
    ComputeShader *shader = static_cast<ComputeShader *>(cs_.Get());
    if (!shader || !shader->module) return;
    if (!shader->pipeline) {
        VkComputePipelineCreateInfo info = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        info.stage.module = shader->module;
        info.stage.pName = shader->entry.c_str();
        info.layout = device->compute_layout;
        if (vkCreateComputePipelines(engine.device, engine.pipeline_cache, 1, &info, nullptr, &shader->pipeline) !=
            VK_SUCCESS) {
            shader->pipeline = VK_NULL_HANDLE;
            return;
        }
    }
    EndRendering();
    UnorderedAccessView *uav = static_cast<UnorderedAccessView *>(uav_.Get());
    Buffer *target = uav ? static_cast<Buffer *>(static_cast<ID3D11Buffer *>(uav->resource())) : nullptr;
    if (target) Transition(&target->data, kStorage);
    for (auto &slot : cs_constants_)
        if (slot.buffer) Transition(&static_cast<Buffer *>(slot.buffer.Get())->data, kRead);
    FlushBarriers();
    VkCommandBuffer cmd = engine.cmd();
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, shader->pipeline);
    VkDescriptorBufferInfo buffers[3] = {constants_info(cs_constants_[0], engine), constants_info(cs_constants_[1], engine),
                                         {engine.zero_buffer, 0, 16}};
    if (target) {
        VkDeviceSize base = 0;
        VkBuffer handle = target->Handle(base);
        VkDeviceSize first = (VkDeviceSize)uav->desc().Buffer.FirstElement * target->desc_.StructureByteStride;
        buffers[2] = {handle, base + first, VK_WHOLE_SIZE};
    }
    VkWriteDescriptorSet writes[2] = {};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    writes[0].dstBinding = 0;
    writes[0].descriptorCount = 2;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    writes[0].pBufferInfo = buffers;
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    writes[1].dstBinding = 2;
    writes[1].descriptorCount = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[1].pBufferInfo = &buffers[2];
    vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, device->compute_layout, 0, 2, writes);
    vkCmdDispatch(cmd, x, y, z);
}

/* ── Clears ─────────────────────────────────────────────────────────── */

void Context::ClearRenderTargetView(ID3D11RenderTargetView *target, const FLOAT color[4])
{
    if (!target) return;
    RenderTargetView *view = static_cast<RenderTargetView *>(target);
    VkImageView handle = view->Handle();
    ResourceData *data = DataOf(view->resource());
    if (!data || !handle) return;
    /* One of the targets being drawn to: cleared where it is. */
    if (rendering_ && !targets_dirty_) {
        for (UINT i = 0; i < target_count_; i++)
            if (render_views_[i] == handle) {
                VkClearAttachment clear = {VK_IMAGE_ASPECT_COLOR_BIT, i};
                std::memcpy(clear.clearValue.color.float32, color, sizeof(float) * 4);
                VkClearRect rect = {{{0, 0}, render_extent_}, 0, 1};
                vkCmdClearAttachments(engine.cmd(), 1, &clear, 1, &rect);
                return;
            }
    }
    Transition(data, kCopyTarget);
    EndRendering();
    FlushBarriers();
    VkClearColorValue value;
    std::memcpy(value.float32, color, sizeof(float) * 4);
    UINT mip = view->desc().ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D ? view->desc().Texture2D.MipSlice : 0;
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 1, 0, 1};
    vkCmdClearColorImage(engine.cmd(), data->image, VK_IMAGE_LAYOUT_GENERAL, &value, 1, &range);
}

void Context::ClearDepthStencilView(ID3D11DepthStencilView *target, UINT flags, FLOAT value, UINT8 stencil)
{
    if (!target) return;
    DepthStencilView *view = static_cast<DepthStencilView *>(target);
    ResourceData *data = DataOf(view->resource());
    if (!data || !view->view) return;
    VkImageAspectFlags aspects = 0;
    if (flags & D3D11_CLEAR_DEPTH) aspects |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if ((flags & D3D11_CLEAR_STENCIL) && view->stencil) aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
    if (!aspects) return;
    if (rendering_ && !targets_dirty_ && render_depth_ == view->view) {
        VkClearAttachment clear = {aspects, 0};
        clear.clearValue.depthStencil = {value, stencil};
        VkClearRect rect = {{{0, 0}, render_extent_}, 0, 1};
        vkCmdClearAttachments(engine.cmd(), 1, &clear, 1, &rect);
        return;
    }
    Transition(data, kCopyTarget);
    EndRendering();
    FlushBarriers();
    VkClearDepthStencilValue clear = {value, stencil};
    UINT mip = view->desc().ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2D ? view->desc().Texture2D.MipSlice : 0;
    VkImageSubresourceRange range = {aspects, mip, 1, 0, 1};
    vkCmdClearDepthStencilImage(engine.cmd(), data->image, VK_IMAGE_LAYOUT_GENERAL, &clear, 1, &range);
}

/* ── Copies ─────────────────────────────────────────────────────────── */

static VkBuffer buffer_of(ResourceData *d, VkDeviceSize &offset)
{
    offset = 0;
    if (d->dynamic || d->pooled) { offset = d->current.offset; return d->current.buffer; }
    return d->staging ? d->staging_buffer : d->buffer;
}

void Context::CopyRegion(ResourceData *t, UINT to_sub, UINT x, UINT y, UINT z, ResourceData *f, UINT from_sub,
                         const D3D11_BOX *box)
{
    VkCommandBuffer cmd = engine.cmd();
    if (!t->is_image) {
        VkDeviceSize source_offset, target_offset;
        VkBuffer source = buffer_of(f, source_offset), target = buffer_of(t, target_offset);
        VkDeviceSize start = box ? box->left : 0, size = box ? box->right - box->left : std::min(t->bytes, f->bytes);
        if (!box && f->bytes < size) size = f->bytes;
        VkBufferCopy region = {source_offset + start, target_offset + x, size};
        if (source && target && size) vkCmdCopyBuffer(cmd, source, target, 1, &region);
        return;
    }
    UINT planes = std::min(t->planes, f->planes);
    for (UINT plane = 0; plane < planes; plane++) {
        /* Footprints when a side is staging; the subresource otherwise. */
        auto sub_of = [](ResourceData *d, UINT sub, UINT &mip, UINT &layer) {
            mip = d->three_d ? sub : sub % d->mips;
            layer = d->three_d ? 0 : sub / d->mips;
        };
        UINT fmip, flayer, tmip, tlayer;
        sub_of(f, from_sub, fmip, flayer);
        sub_of(t, to_sub, tmip, tlayer);
        UINT fw = std::max(f->width >> fmip, 1u), fh = std::max(f->height >> fmip, 1u);
        UINT fd = f->three_d ? std::max(f->depth >> fmip, 1u) : 1;
        UINT left = 0, top = 0, front = 0, w = fw, h = fh, d = fd;
        if (box) {
            left = box->left; top = box->top; front = box->front;
            w = box->right - box->left; h = box->bottom - box->top; d = box->back - box->front;
        }
        ResourceData *img = t->staging ? f : t;   /* the image side decides the aspect */
        VkImageAspectFlags aspect = img->planes == 2 ? (plane ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT)
                                  : (img->format.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT);
        if (!t->staging && !f->staging) {
            if (t->planes == 2 && plane) break;   /* both aspects in one copy */
            VkImageAspectFlags both = t->planes == 2 ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) : aspect;
            VkImageCopy region = {};
            region.srcSubresource = {both, fmip, flayer, 1};
            region.srcOffset = {(int32_t)left, (int32_t)top, (int32_t)front};
            region.dstSubresource = {both, tmip, tlayer, 1};
            region.dstOffset = {(int32_t)x, (int32_t)y, (int32_t)z};
            region.extent = {w, h, d};
            vkCmdCopyImage(cmd, f->image, VK_IMAGE_LAYOUT_GENERAL, t->image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
            continue;
        }
        if (t->staging && f->staging) {
            const Footprint &a = t->footprints[to_sub + plane * t->subresources];
            const Footprint &b = f->footprints[from_sub + plane * f->subresources];
            VkBufferCopy region = {b.offset, a.offset, std::min((VkDeviceSize)a.pitch * a.rows * a.depth,
                                                                 (VkDeviceSize)b.pitch * b.rows * b.depth)};
            vkCmdCopyBuffer(cmd, f->staging_buffer, t->staging_buffer, 1, &region);
            continue;
        }
        bool to_buffer = t->staging;
        ResourceData *staged = to_buffer ? t : f;
        const Footprint &fp = staged->footprints[(to_buffer ? to_sub : from_sub) + plane * staged->subresources];
        UINT block = staged->format.block;
        UINT bx = to_buffer ? x : left, by = to_buffer ? y : top, bz = to_buffer ? z : front;
        VkBufferImageCopy region = {};
        region.bufferOffset = fp.offset + (VkDeviceSize)bz * fp.rows * fp.pitch + (VkDeviceSize)(by / block) * fp.pitch +
                              (VkDeviceSize)(bx / block) * fp.texel_bytes;
        region.bufferRowLength = fp.pitch / fp.texel_bytes * block;
        region.bufferImageHeight = fp.rows * block;
        if (to_buffer) {
            region.imageSubresource = {aspect, fmip, flayer, 1};
            region.imageOffset = {(int32_t)left, (int32_t)top, (int32_t)front};
            region.imageExtent = {w, h, d};
            vkCmdCopyImageToBuffer(cmd, f->image, VK_IMAGE_LAYOUT_GENERAL, t->staging_buffer, 1, &region);
        } else {
            region.imageSubresource = {aspect, tmip, tlayer, 1};
            region.imageOffset = {(int32_t)x, (int32_t)y, (int32_t)z};
            region.imageExtent = {w, h, d};
            vkCmdCopyBufferToImage(cmd, f->staging_buffer, t->image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
        }
    }
}

void Context::CopyResource(ID3D11Resource *to, ID3D11Resource *from)
{
    ResourceData *t = DataOf(to), *f = DataOf(from);
    if (!t || !f) return;
    Transition(t, kCopyTarget);
    Transition(f, kCopySource);
    EndRendering();
    FlushBarriers();
    if (!t->is_image) CopyRegion(t, 0, 0, 0, 0, f, 0, nullptr);
    else
        for (UINT s = 0; s < std::min(t->subresources, f->subresources); s++) CopyRegion(t, s, 0, 0, 0, f, s, nullptr);
    if (t->staging) t->copy_value = engine.pending();
    if (f->staging) f->copy_value = engine.pending();
}

void Context::CopySubresourceRegion(ID3D11Resource *to, UINT to_sub, UINT x, UINT y, UINT z, ID3D11Resource *from,
                                    UINT from_sub, const D3D11_BOX *box)
{
    ResourceData *t = DataOf(to), *f = DataOf(from);
    if (!t || !f) return;
    Transition(t, kCopyTarget);
    Transition(f, kCopySource);
    EndRendering();
    FlushBarriers();
    CopyRegion(t, to_sub, x, y, z, f, from_sub, box);
    if (t->staging) t->copy_value = engine.pending();
    if (f->staging) f->copy_value = engine.pending();
}

void Context::UpdateSubresource(ID3D11Resource *to, UINT sub, const D3D11_BOX *box, const void *data, UINT row_pitch,
                                UINT depth_pitch)
{
    ResourceData *t = DataOf(to);
    if (!t || !data) return;
    if (!t->is_image) {
        VkDeviceSize start = box ? box->left : 0, size = box ? box->right - box->left : t->bytes;
        if (t->dynamic) { std::memcpy(t->current.cpu + start, data, (size_t)size); return; }
        if (t->staging) { std::memcpy(t->staging_memory.cpu + start, data, (size_t)size); return; }
        Upload up = engine.Allocate(size);
        if (!up.cpu) return;
        std::memcpy(up.cpu, data, (size_t)size);
        Transition(t, kCopyTarget);
        EndRendering();
        FlushBarriers();
        VkDeviceSize offset;
        VkBuffer target = buffer_of(t, offset);
        VkBufferCopy region = {up.offset, offset + start, size};
        vkCmdCopyBuffer(engine.cmd(), up.buffer, target, 1, &region);
        return;
    }
    UINT mip = t->three_d ? sub : sub % t->mips, layer = t->three_d ? 0 : sub / t->mips;
    UINT width = std::max(t->width >> mip, 1u), height = std::max(t->height >> mip, 1u);
    UINT depth = t->three_d ? std::max(t->depth >> mip, 1u) : 1;
    UINT left = 0, top = 0, front = 0;
    if (box) {
        left = box->left; top = box->top; front = box->front;
        width = box->right - box->left; height = box->bottom - box->top; depth = box->back - box->front;
    }
    UINT block = t->format.block, bytes = t->format.bytes;
    UINT columns = (width + block - 1) / block, rows = (height + block - 1) / block;
    UINT row_bytes = columns * bytes, pitch = (row_bytes + 255) & ~255u;
    Upload up = engine.Allocate((VkDeviceSize)pitch * rows * depth, 512);
    if (!up.cpu) return;
    for (UINT zz = 0; zz < depth; zz++)
        for (UINT r = 0; r < rows; r++)
            std::memcpy(up.cpu + ((VkDeviceSize)zz * rows + r) * pitch,
                        (const uint8_t *)data + (VkDeviceSize)zz * depth_pitch + (VkDeviceSize)r * row_pitch, row_bytes);
    Transition(t, kCopyTarget);
    EndRendering();
    FlushBarriers();
    VkBufferImageCopy region = {};
    region.bufferOffset = up.offset;
    region.bufferRowLength = pitch / bytes * block;
    region.bufferImageHeight = rows * block;
    region.imageSubresource = {(VkImageAspectFlags)(t->format.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), mip, layer, 1};
    region.imageOffset = {(int32_t)left, (int32_t)top, (int32_t)front};
    region.imageExtent = {width, height, depth};
    if (t->staging) return;   /* not used by the renderer */
    vkCmdCopyBufferToImage(engine.cmd(), up.buffer, t->image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
}

void Context::ResolveSubresource(ID3D11Resource *to, UINT to_sub, ID3D11Resource *from, UINT from_sub, DXGI_FORMAT)
{
    ResourceData *t = DataOf(to), *f = DataOf(from);
    if (!t || !f || !t->image || !f->image) return;
    Transition(t, kCopyTarget);
    Transition(f, kCopySource);
    EndRendering();
    FlushBarriers();
    VkImageResolve region = {};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, from_sub % f->mips, from_sub / f->mips, 1};
    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, to_sub % t->mips, to_sub / t->mips, 1};
    region.extent = {std::min(t->width, f->width), std::min(t->height, f->height), 1};
    vkCmdResolveImage(engine.cmd(), f->image, VK_IMAGE_LAYOUT_GENERAL, t->image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
}

/* ── Map, queries, flush ────────────────────────────────────────────── */

HRESULT Context::Map(ID3D11Resource *resource, UINT sub, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE *out)
{
    ResourceData *data = DataOf(resource);
    if (!data || !out) return E_INVALIDARG;
    if (data->dynamic) {
        if ((type == D3D11_MAP_WRITE_DISCARD || !data->current.cpu) && !RenameDynamic(engine, *data)) return E_OUTOFMEMORY;
        out->pData = data->current.cpu;
        out->RowPitch = out->DepthPitch = (UINT)data->bytes;
        return S_OK;
    }
    if (data->dynamic_texture) {
        if (sub >= data->footprints.size()) return E_INVALIDARG;
        data->current = engine.Allocate(data->footprint_total, 512);
        if (!data->current.cpu) return E_OUTOFMEMORY;
        out->pData = data->current.cpu + data->footprints[sub].offset;
        out->RowPitch = data->footprints[sub].pitch;
        out->DepthPitch = out->RowPitch * data->footprints[sub].rows;
        return S_OK;
    }
    if (data->staging) {
        if (data->copy_value > engine.completed()) {
            if (flags & D3D11_MAP_FLAG_DO_NOT_WAIT) {
                if (data->copy_value > engine.submitted()) engine.Submit();
                return DXGI_ERROR_WAS_STILL_DRAWING;
            }
            engine.Wait(data->copy_value);
        }
        if (sub >= data->subresources) return E_INVALIDARG;
        uint8_t *mapped = data->staging_memory.cpu;
        if (data->planes == 2) {
            uint8_t *packed = data->packed.data() + data->packed_offset[sub];
            ConvertPlanes(data->dxgi, data->float_depth, mapped, data->footprints[sub],
                          data->footprints[sub + data->subresources], packed, data->packed_pitch[sub], true);
            data->packed_dirty[sub] = type != D3D11_MAP_READ;
            out->pData = packed;
            out->RowPitch = data->packed_pitch[sub];
            out->DepthPitch = out->RowPitch * data->footprints[sub].rows;
            return S_OK;
        }
        out->pData = mapped + data->footprints[sub].offset;
        out->RowPitch = data->footprints[sub].pitch;
        out->DepthPitch = out->RowPitch * data->footprints[sub].rows;
        return S_OK;
    }
    static int reported;
    if (reported++ < 5) std::fprintf(stderr, "[VULKAN] Map of a default-usage resource is not supported\n");
    return E_INVALIDARG;
}

void Context::Unmap(ID3D11Resource *resource, UINT sub)
{
    ResourceData *data = DataOf(resource);
    if (data && data->staging && data->planes == 2 && sub < data->subresources && data->packed_dirty[sub]) {
        ConvertPlanes(data->dxgi, data->float_depth, data->staging_memory.cpu, data->footprints[sub],
                      data->footprints[sub + data->subresources], data->packed.data() + data->packed_offset[sub],
                      data->packed_pitch[sub], false);
        data->packed_dirty[sub] = false;
        return;
    }
    if (!data || !data->dynamic_texture || !data->current.cpu || sub >= data->footprints.size()) return;
    Transition(data, kCopyTarget);
    EndRendering();
    FlushBarriers();
    const Footprint &fp = data->footprints[sub];
    VkBufferImageCopy region = {};
    region.bufferOffset = data->current.offset + fp.offset;
    region.bufferRowLength = fp.pitch / fp.texel_bytes * data->format.block;
    region.bufferImageHeight = fp.rows * data->format.block;
    region.imageSubresource = {fp.aspect, fp.mip, fp.layer, 1};
    region.imageExtent = {fp.width, fp.height, fp.depth};
    vkCmdCopyBufferToImage(engine.cmd(), data->current.buffer, data->image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
}

void Context::End(ID3D11Asynchronous *async)
{
    Query *query = static_cast<Query *>(static_cast<ID3D11Query *>(async));
    if (query && query->desc_.Query == D3D11_QUERY_EVENT) query->value = engine.pending();
}

HRESULT Context::GetData(ID3D11Asynchronous *async, void *data, UINT size, UINT flags)
{
    Query *query = static_cast<Query *>(static_cast<ID3D11Query *>(async));
    if (!query) return E_INVALIDARG;
    switch (query->desc_.Query) {
    case D3D11_QUERY_EVENT:
        if (query->value > engine.submitted()) {
            if (flags & D3D11_ASYNC_GETDATA_DONOTFLUSH) return S_FALSE;
            engine.Submit();
        }
        if (engine.completed() < query->value) return S_FALSE;
        if (data && size >= sizeof(BOOL)) *(BOOL *)data = TRUE;
        return S_OK;
    case D3D11_QUERY_TIMESTAMP_DISJOINT:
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

}  // namespace vkl
