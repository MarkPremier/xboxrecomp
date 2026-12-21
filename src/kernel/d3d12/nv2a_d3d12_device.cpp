/* The Direct3D 12 layer: engine, device, resources, views and states. */
#include "nv2a_d3d12_internal.h"
#include "nv2a_d3d12_context.h"
#include <algorithm>
#include <intrin.h>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace d12 {

bool g_trace = std::getenv("RECOMP_D3D12_TRACE") != nullptr;
std::atomic<int64_t> g_live_children{0};
static std::atomic<LiveKind *> g_kinds{nullptr};

LiveKind *RegisterKind(LiveKind *kind)
{
    LiveKind *head = g_kinds.load();
    do kind->next = head; while (!g_kinds.compare_exchange_weak(head, kind));
    return kind;
}

LiveKind *KindList() { return g_kinds.load(); }

uint64_t NextId()
{
    static std::atomic<uint64_t> next{1};
    return next++;
}

uint64_t HashBytes(const void *data, size_t size, uint64_t seed)
{
    const uint8_t *bytes = (const uint8_t *)data;
    for (size_t i = 0; i < size; i++) seed = (seed ^ bytes[i]) * 0x100000001B3ull;
    return seed;
}

/* A typeless depth format's depth-stencil format (for the DSV), else itself. */
DXGI_FORMAT TypedDepthFormat(DXGI_FORMAT format)
{
    switch (format) {
    case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_D24_UNORM_S8_UINT;
    case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_D16_UNORM;
    case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_D32_FLOAT;
    default: return format;
    }
}

/* ── Descriptor pools ───────────────────────────────────────────────── */

bool DescriptorPool::Init(ID3D12Device *device, D3D12_DESCRIPTOR_HEAP_TYPE type, uint32_t count)
{
    D3D12_DESCRIPTOR_HEAP_DESC desc = {type, count, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap_)))) return false;
    start_ = heap_->GetCPUDescriptorHandleForHeapStart();
    step_ = device->GetDescriptorHandleIncrementSize(type);
    count_ = count;
    return true;
}

D3D12_CPU_DESCRIPTOR_HANDLE DescriptorPool::Allocate()
{
    std::lock_guard<std::mutex> hold(lock_);
    uint32_t index;
    if (!free_.empty()) { index = free_.back(); free_.pop_back(); }
    else if (next_ < count_) index = next_++;
    else { std::fprintf(stderr, "[D3D12] out of CPU descriptors\n"); index = 0; }
    D3D12_CPU_DESCRIPTOR_HANDLE handle = start_;
    handle.ptr += (SIZE_T)index * step_;
    return handle;
}

void DescriptorPool::Free(D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    if (!handle.ptr) return;
    std::lock_guard<std::mutex> hold(lock_);
    free_.push_back((uint32_t)((handle.ptr - start_.ptr) / step_));
}

/* ── Engine ─────────────────────────────────────────────────────────── */

static const uint64_t kRingSize = 128ull << 20;
static const uint32_t kViewRing = 262144;
static const uint32_t kSamplerHeap = 2048;

bool Engine::Init(IDXGIAdapter1 *adapter)
{
    if (std::getenv("RECOMP_D3D12_DEBUG")) {
        ComPtr<ID3D12Debug> debug;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
    }
    if (FAILED(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device_)))) return false;
    D3D12_COMMAND_QUEUE_DESC queue = {};
    queue.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(device_->CreateCommandQueue(&queue, IID_PPV_ARGS(&queue_))) ||
            FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_))) ||
            !(event_ = CreateEventA(nullptr, FALSE, FALSE, nullptr)))
        return false;
    for (int i = 0; i < kLists; i++)
        if (FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocators_[i]))))
            return false;
    if (FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators_[0].Get(), nullptr,
                                          IID_PPV_ARGS(&list_))))
        return false;
    for (int i = 0; i < kLists; i++)
        if (FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&init_allocators_[i]))))
            return false;
    if (FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, init_allocators_[0].Get(), nullptr,
                                          IID_PPV_ARGS(&init_list_))))
        return false;
    init_list_->Close();
    /* The upload ring, mapped for good. */
    D3D12_HEAP_PROPERTIES upload = {D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC ring = {};
    ring.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; ring.Width = kRingSize; ring.Height = 1;
    ring.DepthOrArraySize = 1; ring.MipLevels = 1; ring.SampleDesc.Count = 1; ring.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device_->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &ring, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                nullptr, IID_PPV_ARGS(&ring_))) ||
            FAILED(ring_->Map(0, nullptr, (void **)&ring_cpu_)))
        return false;
    ring_size_ = kRingSize;
    D3D12_DESCRIPTOR_HEAP_DESC views = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kViewRing,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    D3D12_DESCRIPTOR_HEAP_DESC samplers = {D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, kSamplerHeap,
                                           D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (FAILED(device_->CreateDescriptorHeap(&views, IID_PPV_ARGS(&view_heap_))) ||
            FAILED(device_->CreateDescriptorHeap(&samplers, IID_PPV_ARGS(&sampler_heap_))))
        return false;
    view_step_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    sampler_step_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    view_count_ = kViewRing;
    if (!cpu_views.Init(device_.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 65536) ||
            !cpu_targets.Init(device_.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4096) ||
            !cpu_depths.Init(device_.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1024) ||
            !cpu_samplers.Init(device_.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2048))
        return false;
    for (int slot = 0; slot < 12; slot++) {
        D3D12_SHADER_RESOURCE_VIEW_DESC null_desc = {};
        null_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        null_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (slot < 4) { null_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; null_desc.Texture2D.MipLevels = 1; }
        else if (slot < 8) { null_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE; null_desc.TextureCube.MipLevels = 1; }
        else { null_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D; null_desc.Texture3D.MipLevels = 1; }
        null_views[slot] = cpu_views.Allocate();
        device_->CreateShaderResourceView(nullptr, &null_desc, null_views[slot]);
    }
    Begin();
    return true;
}

void Engine::SetHeaps()
{
    ID3D12DescriptorHeap *heaps[] = {view_heap_.Get(), sampler_heap_.Get()};
    list_->SetDescriptorHeaps(2, heaps);
}

void Engine::Begin()
{
    SetHeaps();
    if (on_new_list) on_new_list(on_new_list_arg);
}

/* RECOMP_D3D12_DEBUG=1: the debug layer's messages, into the log (the first 200). */
static void debug_messages(ID3D12Device *device)
{
    static ComPtr<ID3D12InfoQueue> queue;
    static bool tried;
    static int shown;
    if (!tried) { tried = true; device->QueryInterface(IID_PPV_ARGS(&queue)); }
    if (!queue) return;
    UINT64 count = queue->GetNumStoredMessages();
    for (UINT64 i = 0; i < count && shown < 200; i++) {
        SIZE_T size = 0;
        if (FAILED(queue->GetMessage(i, nullptr, &size)) || !size) continue;
        std::vector<char> bytes(size);
        D3D12_MESSAGE *message = (D3D12_MESSAGE *)bytes.data();
        /* What Direct3D 11-style use always draws, and is harmless. */
        static const char *const expected[] = {"did not pass any clear value", "generic program indicates",
                                               "is not a comparison filter", "Ignoring InitialState"};
        bool skip = false;
        if (SUCCEEDED(queue->GetMessage(i, message, &size)))
            for (const char *text : expected)
                if (std::strstr(message->pDescription, text)) skip = true;
        if (!skip && message->Severity <= D3D12_MESSAGE_SEVERITY_WARNING) {
            std::fprintf(stderr, "[D3D12-DEBUG] %.*s\n", (int)message->DescriptionByteLength, message->pDescription);
            shown++;
        }
    }
    queue->ClearStoredMessages();
}

void Engine::Submit()
{
    if (std::getenv("RECOMP_D3D12_DEBUG")) debug_messages(device_.Get());
    HRESULT closed = list_->Close();
    if (FAILED(closed)) {
        static unsigned reports;
        if (reports++ < 8)
            std::fprintf(stderr, "[D3D12] command list rejected 0x%08X: a call in it was invalid (RECOMP_D3D12_DEBUG=1 names it)\n",
                         (unsigned)closed);
    }
    /* Executing a list that failed to close removes the device: drop its
     * work instead, a glitch rather than the end of the game. */
    if (init_open_) {
        init_open_ = false;
        ID3D12CommandList *init[] = {init_list_.Get()};
        if (SUCCEEDED(init_list_->Close())) queue_->ExecuteCommandLists(1, init);
    }
    ID3D12CommandList *lists[] = {list_.Get()};
    if (SUCCEEDED(closed)) queue_->ExecuteCommandLists(1, lists);
    queue_->Signal(fence_.Get(), ++fence_value_);
    allocator_fence_[current_] = fence_value_;
    ring_marks_.emplace_back(fence_value_, ring_head_);
    view_marks_.emplace_back(fence_value_, view_head_);
    current_ = (current_ + 1) % kLists;
    if (allocator_fence_[current_] > completed()) Wait(allocator_fence_[current_]);
    allocators_[current_]->Reset();
    list_->Reset(allocators_[current_].Get(), nullptr);
    Release(completed());
    Begin();
}

void Engine::Wait(uint64_t value)
{
    if (value > fence_value_) Submit();
    if (completed() >= value) { Release(completed()); return; }
    fence_->SetEventOnCompletion(value, event_);
    ULONGLONG started = GetTickCount64();
    if (WaitForSingleObject(event_, 10000) == WAIT_TIMEOUT)
        std::fprintf(stderr, "[D3D12] GPU wait for fence %llu timed out (device 0x%08X)\n",
                     (unsigned long long)value, (unsigned)device_->GetDeviceRemovedReason());
    /* A wait long enough to be a visible pause: how long, behind how many
     * lists, and who waited (an address in the program, for its map). */
    ULONGLONG waited = GetTickCount64() - started;
    if (waited >= 100) {
        static unsigned reported;
        if (reported++ < 32)
            std::fprintf(stderr, "[D3D12] waited %llu ms for the GPU (fence %llu, %llu submitted, from +0x%llX)\n",
                         (unsigned long long)waited, (unsigned long long)value, (unsigned long long)fence_value_,
                         (unsigned long long)((uintptr_t)_ReturnAddress() - (uintptr_t)GetModuleHandleW(nullptr)));
    }
    Release(completed());
}

void Engine::Release(uint64_t done)
{
    while (!ring_marks_.empty() && ring_marks_.front().first <= done) {
        ring_tail_ = ring_marks_.front().second;
        ring_marks_.pop_front();
    }
    while (!view_marks_.empty() && view_marks_.front().first <= done) {
        view_tail_ = view_marks_.front().second;
        view_marks_.pop_front();
    }
    while (!retired_.empty() && retired_.front().first <= done) retired_.pop_front();
    while (!pool_retired_.empty() && pool_retired_.front().first <= done) {
        const PoolSlot &slot = pool_retired_.front().second;
        pool_free_[slot.size_class].emplace_back(slot.page, slot.offset);
        pool_retired_.pop_front();
    }
}

ID3D12GraphicsCommandList *Engine::InitList()
{
    if (!init_open_) {
        /* The allocator of the list being recorded: Submit waited for the
         * GPU to be done with it before this list began. */
        init_allocators_[current_]->Reset();
        init_list_->Reset(init_allocators_[current_].Get(), nullptr);
        init_open_ = true;
    }
    return init_list_.Get();
}

bool Engine::AllocatePooled(uint64_t bytes, PoolSlot &slot, Upload &where)
{
    if (!bytes || bytes > kPoolLargest) return false;
    int size_class = 0;
    while ((256ull << size_class) < bytes) size_class++;
    auto &free = pool_free_[size_class];
    if (free.empty()) {
        static const uint64_t kPage = 4ull << 20;
        D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC desc = {};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; desc.Width = kPage; desc.Height = 1;
        desc.DepthOrArraySize = 1; desc.MipLevels = 1; desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> page;
        if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                                                    nullptr, IID_PPV_ARGS(&page))))
            return false;
        int index = (int)pool_pages_.size();
        pool_pages_.push_back(page);
        uint32_t size = 256u << size_class;
        for (uint64_t at = kPage; at >= size; at -= size) free.emplace_back(index, (uint32_t)(at - size));
    }
    slot.page = free.back().first;
    slot.offset = free.back().second;
    slot.size_class = size_class;
    free.pop_back();
    ID3D12Resource *page = pool_pages_[slot.page].Get();
    where.resource = page;
    where.offset = slot.offset;
    where.gpu = page->GetGPUVirtualAddress() + slot.offset;
    where.cpu = nullptr;
    return true;
}

void Engine::FreePooled(const PoolSlot &slot)
{
    if (slot.page >= 0) pool_retired_.emplace_back(pending(), slot);
}

void Engine::Retire(ComPtr<ID3D12Resource> resource)
{
    if (resource) retired_.emplace_back(pending(), std::move(resource));
}

/* ring_head_/ring_tail_ count bytes ever allocated and ever freed; the ring
 * position is their remainder. */
Upload Engine::Allocate(uint64_t size, uint64_t align)
{
    Upload out;
    if (!size) size = 1;
    if (size > ring_size_ / 4) {   /* a buffer of its own, released once used */
        D3D12_HEAP_PROPERTIES upload = {D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC desc = {};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; desc.Width = size; desc.Height = 1;
        desc.DepthOrArraySize = 1; desc.MipLevels = 1; desc.SampleDesc.Count = 1; desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> buffer;
        if (FAILED(device_->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &desc,
                                                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&buffer))) ||
                FAILED(buffer->Map(0, nullptr, (void **)&out.cpu))) {
            std::fprintf(stderr, "[D3D12] upload of %llu bytes failed\n", (unsigned long long)size);
            return out;
        }
        out.resource = buffer.Get();
        out.gpu = buffer->GetGPUVirtualAddress();
        Retire(buffer);
        return out;
    }
    for (;;) {
        uint64_t position = ring_head_ % ring_size_;
        uint64_t pad = (align - position % align) % align;
        if (position + pad + size > ring_size_) pad = ring_size_ - position;   /* to the start */
        uint64_t need = pad + size;
        if (ring_size_ - (ring_head_ - ring_tail_) >= need) {
            uint64_t at = (position + pad) % ring_size_;
            ring_head_ += need;
            out.resource = ring_.Get();
            out.offset = at;
            out.gpu = ring_->GetGPUVirtualAddress() + at;
            out.cpu = ring_cpu_ + at;
            return out;
        }
        /* Full: wait for the oldest use to finish (this list's own: submit it). */
        if (ring_marks_.empty()) Submit();
        Wait(ring_marks_.front().first);
    }
}

void Engine::Reserve(uint64_t size)
{
    for (;;) {
        uint64_t position = ring_head_ % ring_size_;
        /* Its pieces' alignment, and a wrap to the start. */
        uint64_t need = size + 4 * 256;
        if (position + need > ring_size_) need += ring_size_ - position;
        if (ring_size_ - (ring_head_ - ring_tail_) >= need) return;
        if (ring_marks_.empty()) Submit();
        Wait(ring_marks_.front().first);
    }
}

uint32_t Engine::AllocateViews(uint32_t count)
{
    for (;;) {
        uint32_t position = view_head_ % view_count_;
        uint32_t pad = position + count > view_count_ ? view_count_ - position : 0;
        if (view_count_ - (view_head_ - view_tail_) >= pad + count) {
            view_head_ += pad + count;
            return (position + pad) % view_count_;
        }
        if (view_marks_.empty()) Submit();
        Wait(view_marks_.front().first);
    }
}

D3D12_CPU_DESCRIPTOR_HANDLE Engine::ViewCpu(uint32_t index) const
{
    D3D12_CPU_DESCRIPTOR_HANDLE handle = view_heap_->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += (SIZE_T)index * view_step_;
    return handle;
}

D3D12_GPU_DESCRIPTOR_HANDLE Engine::ViewGpu(uint32_t index) const
{
    D3D12_GPU_DESCRIPTOR_HANDLE handle = view_heap_->GetGPUDescriptorHandleForHeapStart();
    handle.ptr += (UINT64)index * view_step_;
    return handle;
}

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

static void retire_data(Device *device, ResourceData &data)
{
    if (data.pooled) device->engine.FreePooled(data.pool_slot);
    device->engine.Retire(data.resource);
    device->engine.Retire(data.staging_buffer);
    for (auto &chunk : data.chunks) device->engine.Retire(chunk.resource);
}

static D3D12_RESOURCE_DESC buffer_desc(UINT64 bytes, D3D12_RESOURCE_FLAGS flags);

bool RenameDynamic(Engine &engine, ResourceData &data)
{
    if (!data.slot_size) {
        /* Small buffers (constants, rewritten every draw) get many slices to
         * a chunk; large ones (the vertex streams) one. */
        data.slot_size = (data.desc.Width + 255) & ~255ull;
        data.slot_count = std::max<uint64_t>(1, (256u << 10) / data.slot_size);
    }
    if (data.chunk >= 0 && data.slot + 1 < data.slot_count) {
        data.slot++;
    } else {
        if (data.chunk >= 0) data.chunks[data.chunk].fence = engine.pending();
        int pick = -1;
        uint64_t done = engine.completed();
        for (int i = 0; i < (int)data.chunks.size() && pick < 0; i++)
            if (i != data.chunk && data.chunks[i].fence <= done) pick = i;
        /* Up to 16 chunks, or fewer large ones (the 32 MB streams: 4). */
        uint64_t chunk_bytes = data.slot_size * data.slot_count;
        size_t most = (size_t)std::min<uint64_t>(16, std::max<uint64_t>(3, (128ull << 20) / chunk_bytes));
        if (pick < 0 && data.chunks.size() < most) {
            D3D12_HEAP_PROPERTIES upload = {D3D12_HEAP_TYPE_UPLOAD};
            D3D12_RESOURCE_DESC desc = buffer_desc(chunk_bytes, D3D12_RESOURCE_FLAG_NONE);
            ResourceData::Chunk chunk;
            if (SUCCEEDED(engine.device()->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &desc,
                                                                   D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                                   IID_PPV_ARGS(&chunk.resource))) &&
                    SUCCEEDED(chunk.resource->Map(0, nullptr, (void **)&chunk.cpu))) {
                data.chunks.push_back(std::move(chunk));
                pick = (int)data.chunks.size() - 1;
            } else {
                std::fprintf(stderr, "[D3D12] dynamic buffer of %llu bytes: no upload memory\n",
                             (unsigned long long)desc.Width);
            }
        }
        if (pick < 0) {   /* all in use: wait for the one the GPU finishes first */
            for (int i = 0; i < (int)data.chunks.size(); i++)
                if (i != data.chunk && (pick < 0 || data.chunks[i].fence < data.chunks[pick].fence)) pick = i;
            if (pick < 0) return false;
            engine.Wait(data.chunks[pick].fence);
        }
        data.chunk = pick;
        data.chunks[pick].fence = UINT64_MAX;   /* current: in use until the next rename */
        data.slot = 0;
    }
    ResourceData::Chunk &chunk = data.chunks[data.chunk];
    data.current.resource = chunk.resource.Get();
    data.current.offset = data.slot * data.slot_size;
    data.current.gpu = chunk.resource->GetGPUVirtualAddress() + data.current.offset;
    data.current.cpu = chunk.cpu + data.current.offset;
    return true;
}

Buffer::~Buffer() { retire_data(device_, data); }
Texture2D::~Texture2D() { retire_data(device_, data); }
Texture3D::~Texture3D() { retire_data(device_, data); }

D3D12_GPU_VIRTUAL_ADDRESS Buffer::Address() const
{
    if (data.dynamic || data.pooled) return data.current.gpu;
    return data.resource ? data.resource->GetGPUVirtualAddress() : 0;
}

ResourceData *DataOf(ID3D11Resource *resource)
{
    if (!resource) return nullptr;
    if (Buffer *buffer = dynamic_cast<Buffer *>(resource)) return &buffer->data;
    if (Texture2D *texture = dynamic_cast<Texture2D *>(resource)) {
        ResourceData &data = texture->data;
        if (data.chain) {   /* the back buffer to draw now */
            UINT index = data.chain->Current();
            data.resource = data.chain->buffers[index];
            data.state = data.chain->states[index];
        }
        return &data;
    }
    if (Texture3D *texture = dynamic_cast<Texture3D *>(resource)) return &texture->data;
    return nullptr;
}

ShaderResourceView::ShaderResourceView(Device *device, ID3D11Resource *resource, const D3D11_SHADER_RESOURCE_VIEW_DESC &desc)
    : View(device, resource, desc)
{
    handle = device->engine.cpu_views.Allocate();
    ResourceData *data = DataOf(resource);
    D3D12_SHADER_RESOURCE_VIEW_DESC view = {};
    view.Format = desc.Format;
    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    switch (desc.ViewDimension) {
    case D3D11_SRV_DIMENSION_TEXTURE2D:
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Texture2D.MostDetailedMip = desc.Texture2D.MostDetailedMip;
        view.Texture2D.MipLevels = desc.Texture2D.MipLevels;
        break;
    case D3D11_SRV_DIMENSION_TEXTURE2DMS:
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
        break;
    case D3D11_SRV_DIMENSION_TEXTURE2DARRAY:
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        view.Texture2DArray.MostDetailedMip = desc.Texture2DArray.MostDetailedMip;
        view.Texture2DArray.MipLevels = desc.Texture2DArray.MipLevels;
        view.Texture2DArray.FirstArraySlice = desc.Texture2DArray.FirstArraySlice;
        view.Texture2DArray.ArraySize = desc.Texture2DArray.ArraySize;
        break;
    case D3D11_SRV_DIMENSION_TEXTURECUBE:
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        view.TextureCube.MostDetailedMip = desc.TextureCube.MostDetailedMip;
        view.TextureCube.MipLevels = desc.TextureCube.MipLevels;
        break;
    case D3D11_SRV_DIMENSION_TEXTURE3D:
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        view.Texture3D.MostDetailedMip = desc.Texture3D.MostDetailedMip;
        view.Texture3D.MipLevels = desc.Texture3D.MipLevels;
        break;
    case D3D11_SRV_DIMENSION_BUFFER:
        view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        view.Buffer.FirstElement = desc.Buffer.FirstElement;
        view.Buffer.NumElements = desc.Buffer.NumElements;
        break;
    default:
        std::fprintf(stderr, "[D3D12] shader resource view dimension %d not handled\n", (int)desc.ViewDimension);
        return;
    }
    if (data && data->resource) device->engine.device()->CreateShaderResourceView(data->resource.Get(), &view, handle);
}

ShaderResourceView::~ShaderResourceView() { device_->engine.cpu_views.Free(handle); }

RenderTargetView::RenderTargetView(Device *device, ID3D11Resource *resource, const D3D11_RENDER_TARGET_VIEW_DESC &desc)
    : View(device, resource, desc)
{
    format = desc.Format;
    D3D12_RENDER_TARGET_VIEW_DESC view = {};
    view.Format = desc.Format;
    if (desc.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMS) view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
    else { view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D; view.Texture2D.MipSlice = desc.Texture2D.MipSlice; }
    Texture2D *texture = dynamic_cast<Texture2D *>(resource);
    if (texture && texture->data.chain) {   /* one per back buffer */
        for (auto &buffer : texture->data.chain->buffers) {
            D3D12_CPU_DESCRIPTOR_HANDLE h = device->engine.cpu_targets.Allocate();
            device->engine.device()->CreateRenderTargetView(buffer.Get(), &view, h);
            handles.push_back(h);
        }
        return;
    }
    ResourceData *data = DataOf(resource);
    D3D12_CPU_DESCRIPTOR_HANDLE h = device->engine.cpu_targets.Allocate();
    if (data && data->resource) device->engine.device()->CreateRenderTargetView(data->resource.Get(), &view, h);
    handles.push_back(h);
}

RenderTargetView::~RenderTargetView()
{
    for (auto h : handles) device_->engine.cpu_targets.Free(h);
}

D3D12_CPU_DESCRIPTOR_HANDLE RenderTargetView::Handle()
{
    if (handles.size() > 1) {
        Texture2D *texture = static_cast<Texture2D *>(static_cast<ID3D11Texture2D *>(resource_.Get()));
        return handles[texture->data.chain->Current()];
    }
    return handles.empty() ? D3D12_CPU_DESCRIPTOR_HANDLE{} : handles[0];
}

DepthStencilView::DepthStencilView(Device *device, ID3D11Resource *resource, const D3D11_DEPTH_STENCIL_VIEW_DESC &desc)
    : View(device, resource, desc)
{
    handle = device->engine.cpu_depths.Allocate();
    D3D12_DEPTH_STENCIL_VIEW_DESC view = {};
    view.Format = desc.Format;
    view.Flags = (D3D12_DSV_FLAGS)desc.Flags;
    if (desc.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMS) view.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
    else { view.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D; view.Texture2D.MipSlice = desc.Texture2D.MipSlice; }
    ResourceData *data = DataOf(resource);
    if (data && data->resource) device->engine.device()->CreateDepthStencilView(data->resource.Get(), &view, handle);
}

DepthStencilView::~DepthStencilView() { device_->engine.cpu_depths.Free(handle); }

SamplerState::SamplerState(Device *device, const D3D11_SAMPLER_DESC &desc) : StateObject(device, desc)
{
    handle = device->engine.cpu_samplers.Allocate();
    D3D12_SAMPLER_DESC sampler = {};
    sampler.Filter = (D3D12_FILTER)desc.Filter;
    sampler.AddressU = (D3D12_TEXTURE_ADDRESS_MODE)desc.AddressU;
    sampler.AddressV = (D3D12_TEXTURE_ADDRESS_MODE)desc.AddressV;
    sampler.AddressW = (D3D12_TEXTURE_ADDRESS_MODE)desc.AddressW;
    sampler.MipLODBias = desc.MipLODBias;
    sampler.MaxAnisotropy = desc.MaxAnisotropy;
    sampler.ComparisonFunc = (D3D12_COMPARISON_FUNC)desc.ComparisonFunc;
    std::memcpy(sampler.BorderColor, desc.BorderColor, sizeof sampler.BorderColor);
    sampler.MinLOD = desc.MinLOD;
    sampler.MaxLOD = desc.MaxLOD;
    device->engine.device()->CreateSampler(&sampler, handle);
}

SamplerState::~SamplerState() { device_->engine.cpu_samplers.Free(handle); }

InputLayout::InputLayout(Device *device, const D3D11_INPUT_ELEMENT_DESC *source, UINT count) : Child(device)
{
    names.reserve(count);
    for (UINT i = 0; i < count; i++) names.emplace_back(source[i].SemanticName);
    for (UINT i = 0; i < count; i++) {
        D3D12_INPUT_ELEMENT_DESC e = {};
        e.SemanticName = names[i].c_str();
        e.SemanticIndex = source[i].SemanticIndex;
        e.Format = source[i].Format;
        e.InputSlot = source[i].InputSlot;
        e.AlignedByteOffset = source[i].AlignedByteOffset;
        e.InputSlotClass = (D3D12_INPUT_CLASSIFICATION)source[i].InputSlotClass;
        e.InstanceDataStepRate = source[i].InstanceDataStepRate;
        elements.push_back(e);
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

/* ── Device ─────────────────────────────────────────────────────────── */

Device::Device() {}

Device::~Device() {}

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
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumAdapters1(0, &adapter))) return false;
    }
    if (!engine.Init(adapter.Get()) || !CreateRootSignatures()) return false;
    context = new Context(this);
    access.device = engine.device();
    access.queue = engine.queue();
    access.self = this;
    access.list = [](void *self) -> ID3D12GraphicsCommandList * {
        Device *d = (Device *)self;
        d->context->FlushBarriers();
        return d->engine.list();
    };
    access.resource = [](void *self, ID3D11Resource *resource, unsigned state) -> ID3D12Resource * {
        Device *d = (Device *)self;
        ResourceData *data = DataOf(resource);
        if (!data || !data->resource || data->dynamic || data->staging) return nullptr;
        d->context->Transition(data, (D3D12_RESOURCE_STATES)state);
        d->context->FlushBarriers();
        return data->resource.Get();
    };
    access.restore = [](void *self) { ((Device *)self)->context->Restore(); };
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
        if (!bytes || bytes > engine.ring_size() / 8) return 0;
        Upload upload = engine.Allocate(bytes, align < 16 ? 16 : align);
        if (!upload.cpu) return 0;
        *out = {upload.cpu, upload.gpu, 0, upload.offset, engine.pending(), bytes};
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

bool Device::CreateRootSignatures()
{
    /* Graphics: vertex b0-b2, pixel b0-b2, geometry b0 as root constant
     * buffers; the pixel shader's t0-t11 and s0-s3 as tables. */
    D3D12_DESCRIPTOR_RANGE views = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 12, 0, 0, 0};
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
                FAILED(engine.device()->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                            IID_PPV_ARGS(which ? &compute_root : &graphics_root)))) {
            std::fprintf(stderr, "[D3D12] root signature: %s\n", errors ? (const char *)errors->GetBufferPointer() : "failed");
            return false;
        }
    }
    return true;
}

HRESULT Device::QueryInterface(REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    if (iid == __uuidof(IUnknown) || iid == __uuidof(ID3D11Device) || iid == __uuidof(INv2aD3D12Device))
        *out = static_cast<ID3D11Device *>(this);
    else if (iid == __uuidof(IDXGIObject) || iid == __uuidof(IDXGIDevice) || iid == __uuidof(IDXGIDevice1))
        *out = static_cast<IDXGIDevice1 *>(this);
    else { *out = nullptr; return E_NOINTERFACE; }
    AddRef();
    return S_OK;
}

HRESULT Device::GetAdapter(IDXGIAdapter **out)
{
    *out = adapter.Get();
    (*out)->AddRef();
    return S_OK;
}

HRESULT Device::GetParent(REFIID iid, void **out)
{
    return adapter->QueryInterface(iid, out);
}

HRESULT Device::GetDeviceRemovedReason()
{
    return engine.device()->GetDeviceRemovedReason();
}

void Device::GetImmediateContext(ID3D11DeviceContext **out)
{
    *out = ContextInterface(context);
    (*out)->AddRef();
}

HRESULT Device::CheckMultisampleQualityLevels(DXGI_FORMAT format, UINT samples, UINT *levels)
{
    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS data = {format, samples};
    if (FAILED(engine.device()->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &data, sizeof data))) {
        *levels = 0;
        return S_OK;
    }
    *levels = data.NumQualityLevels;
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
    D3D12_FEATURE_DATA_FORMAT_SUPPORT data = {format};
    if (FAILED(engine.device()->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &data, sizeof data))) return E_FAIL;
    *support = (UINT)data.Support1;   /* the D3D11 bits are D3D12's */
    return S_OK;
}

/* A 2D or 3D texture's or a buffer's Direct3D 12 description. */
static D3D12_RESOURCE_DESC buffer_desc(UINT64 bytes, D3D12_RESOURCE_FLAGS flags)
{
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes; desc.Height = 1; desc.DepthOrArraySize = 1; desc.MipLevels = 1;
    desc.SampleDesc.Count = 1; desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; desc.Flags = flags;
    return desc;
}

static D3D12_RESOURCE_FLAGS bind_flags(UINT bind)
{
    D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE;
    if (bind & D3D11_BIND_RENDER_TARGET) flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (bind & D3D11_BIND_DEPTH_STENCIL) flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    if (bind & D3D11_BIND_UNORDERED_ACCESS) flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return flags;
}

HRESULT Device::CreateResource(ResourceData &data, const D3D12_RESOURCE_DESC &desc, D3D11_USAGE usage, UINT cpu_access,
                               const D3D11_SUBRESOURCE_DATA *initial, D3D12_RESOURCE_STATES initial_state)
{
    ID3D12Device *d = engine.device();
    data.desc = desc;
    data.subresources = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? desc.MipLevels
                                                                             : desc.MipLevels * desc.DepthOrArraySize;
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
        D3D12_FEATURE_DATA_FORMAT_INFO info = {desc.Format, 0};
        if (SUCCEEDED(d->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &info, sizeof info)) && info.PlaneCount > 1)
            data.planes = info.PlaneCount;
    }
    if (usage == D3D11_USAGE_STAGING) {
        /* A buffer laid out as the resource's subresources are for a copy. */
        UINT64 total = 0;
        UINT count = data.subresources * data.planes;
        data.footprints.resize(count);
        data.rows.resize(count);
        data.row_bytes.resize(count);
        d->GetCopyableFootprints(&desc, 0, count, 0, data.footprints.data(), data.rows.data(),
                                 data.row_bytes.data(), &total);
        if (data.planes == 2) {
            UINT64 bytes = 0;
            UINT texel = PackedTexelBytes(desc.Format);
            for (UINT s = 0; s < data.subresources; s++) {
                data.packed_offset.push_back(bytes);
                data.packed_pitch.push_back(data.footprints[s].Footprint.Width * texel);
                bytes += (UINT64)data.packed_pitch[s] * data.rows[s];
            }
            data.packed.resize((size_t)bytes);
            data.packed_dirty.assign(data.subresources, false);
        }
        data.staging = true;
        data.readback = (cpu_access & D3D11_CPU_ACCESS_READ) != 0;
        /* D3D11 lets a staging resource be the source and the destination of
         * copies whatever its CPU access (the depth refresh writes one and
         * copies it into the depth texture), but a READBACK heap is copy
         * destination only and an UPLOAD heap copy source only. A custom heap
         * in system memory, cached for the CPU, is both; a buffer in COMMON
         * promotes to either copy state on its own. */
        D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_CUSTOM,
                                      data.readback ? D3D12_CPU_PAGE_PROPERTY_WRITE_BACK : D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE,
                                      D3D12_MEMORY_POOL_L0};
        D3D12_RESOURCE_DESC buffer = buffer_desc(total, D3D12_RESOURCE_FLAG_NONE);
        HRESULT result = d->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COMMON,
                                                    nullptr, IID_PPV_ARGS(&data.staging_buffer));
        if (FAILED(result)) return result;
        data.staging_buffer->Map(0, nullptr, (void **)&data.mapped);
        if (initial && data.planes == 2)
            for (UINT s = 0; s < data.subresources; s++)
                ConvertPlanes(desc.Format, data.mapped, data.footprints[s], data.footprints[s + data.subresources],
                              data.rows[s], (uint8_t *)initial[s].pSysMem, initial[s].SysMemPitch, false);
        else if (initial)
            for (UINT s = 0; s < data.subresources; s++)
                for (UINT row = 0; row < data.rows[s]; row++)
                    std::memcpy(data.mapped + data.footprints[s].Offset + (UINT64)row * data.footprints[s].Footprint.RowPitch,
                                (const uint8_t *)initial[s].pSysMem + (UINT64)row * initial[s].SysMemPitch,
                                (size_t)data.row_bytes[s]);
        return S_OK;
    }
    if (usage == D3D11_USAGE_DYNAMIC && desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        data.dynamic = true;
        if (!RenameDynamic(engine, data)) return E_OUTOFMEMORY;
        if (initial) std::memcpy(data.current.cpu, initial->pSysMem, (size_t)desc.Width);
        return S_OK;
    }
    D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_STATES state = initial ? D3D12_RESOURCE_STATE_COPY_DEST : initial_state;
    HRESULT result = d->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                                IID_PPV_ARGS(&data.resource));
    if (FAILED(result)) {
        std::fprintf(stderr, "[D3D12] resource %llux%u format %d: 0x%08X\n", (unsigned long long)desc.Width, desc.Height,
                     (int)desc.Format, (unsigned)result);
        return result;
    }
    data.state = state;
    data.desc = data.resource->GetDesc();
    data.subresources = data.desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
                            ? data.desc.MipLevels : data.desc.MipLevels * data.desc.DepthOrArraySize;
    if (usage == D3D11_USAGE_DYNAMIC) {   /* a texture: its upload layout for Map */
        data.dynamic_texture = true;
        data.footprints.resize(data.subresources);
        data.rows.resize(data.subresources);
        data.row_bytes.resize(data.subresources);
        d->GetCopyableFootprints(&data.desc, 0, data.subresources, 0, data.footprints.data(), data.rows.data(),
                                 data.row_bytes.data(), &data.footprint_total);
    }
    if (initial) {
        ID3D12GraphicsCommandList *list = engine.list();
        if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
            Upload up = engine.Allocate(desc.Width);
            std::memcpy(up.cpu, initial->pSysMem, (size_t)desc.Width);
            list->CopyBufferRegion(data.resource.Get(), 0, up.resource, up.offset, desc.Width);
        } else {
            UINT count = data.subresources * data.planes;
            std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> prints(count);
            std::vector<UINT> rows(count);
            std::vector<UINT64> row_bytes(count);
            UINT64 total = 0;
            d->GetCopyableFootprints(&data.desc, 0, count, 0, prints.data(), rows.data(), row_bytes.data(), &total);
            Upload up = engine.Allocate(total, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
            for (UINT s = 0; s < data.subresources && data.planes == 2; s++)
                ConvertPlanes(data.desc.Format, up.cpu, prints[s], prints[s + data.subresources], rows[s],
                              (uint8_t *)initial[s].pSysMem, initial[s].SysMemPitch, false);
            for (UINT s = 0; s < count; s++) {
                if (data.planes == 2) {
                    D3D12_TEXTURE_COPY_LOCATION to = {data.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                    to.SubresourceIndex = s;
                    D3D12_TEXTURE_COPY_LOCATION from = {up.resource, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
                    from.PlacedFootprint = prints[s];
                    from.PlacedFootprint.Offset += up.offset;
                    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
                    continue;
                }
                UINT depth = prints[s].Footprint.Depth;
                for (UINT z = 0; z < depth; z++)
                    for (UINT row = 0; row < rows[s]; row++)
                        std::memcpy(up.cpu + prints[s].Offset + ((UINT64)z * rows[s] + row) * prints[s].Footprint.RowPitch,
                                    (const uint8_t *)initial[s].pSysMem + (UINT64)z * initial[s].SysMemSlicePitch +
                                        (UINT64)row * initial[s].SysMemPitch,
                                    (size_t)row_bytes[s]);
                D3D12_TEXTURE_COPY_LOCATION to = {data.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                to.SubresourceIndex = s;
                D3D12_TEXTURE_COPY_LOCATION from = {up.resource, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
                from.PlacedFootprint = prints[s];
                from.PlacedFootprint.Offset += up.offset;
                list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            }
        }
    }
    return S_OK;
}

HRESULT Device::CreateBuffer(const D3D11_BUFFER_DESC *desc, const D3D11_SUBRESOURCE_DATA *initial, ID3D11Buffer **out)
{
    if (!out) return S_FALSE;
    Buffer *buffer = new Buffer(this, *desc);
    UINT64 bytes = desc->ByteWidth;
    if (desc->BindFlags & D3D11_BIND_CONSTANT_BUFFER) bytes = (bytes + 255) & ~255ull;
    /* Small, immutable, bound only as vertices, indices or constants: a
     * slot in a shared page, its contents copied by the init list.
     * RECOMP_D3D12_POOL=0: each its own resource. */
    static const bool pool = [] {
        const char *text = std::getenv("RECOMP_D3D12_POOL");
        return !text || *text != '0';
    }();
    const UINT poolable = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER | D3D11_BIND_CONSTANT_BUFFER;
    if (pool && desc->Usage == D3D11_USAGE_IMMUTABLE && initial && initial->pSysMem && bytes <= Engine::kPoolLargest &&
        !(desc->BindFlags & ~poolable) && !desc->MiscFlags) {
        ResourceData &data = buffer->data;
        if (engine.AllocatePooled(bytes, data.pool_slot, data.current)) {
            data.pooled = true;
            data.desc = buffer_desc(bytes, D3D12_RESOURCE_FLAG_NONE);
            Upload up = engine.Allocate(desc->ByteWidth);
            std::memcpy(up.cpu, initial->pSysMem, desc->ByteWidth);
            engine.InitList()->CopyBufferRegion(data.current.resource, data.current.offset, up.resource, up.offset,
                                                desc->ByteWidth);
            *out = buffer;
            return S_OK;
        }
    }
    HRESULT result = CreateResource(buffer->data, buffer_desc(bytes, bind_flags(desc->BindFlags)), desc->Usage,
                                    desc->CPUAccessFlags, initial, D3D12_RESOURCE_STATE_COMMON);
    if (FAILED(result)) { buffer->Release(); *out = nullptr; return result; }
    *out = buffer;
    return S_OK;
}

HRESULT Device::CreateTexture2D(const D3D11_TEXTURE2D_DESC *desc, const D3D11_SUBRESOURCE_DATA *initial,
                                ID3D11Texture2D **out)
{
    if (!out) return S_FALSE;
    Texture2D *texture = new Texture2D(this, *desc);
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = desc->Width; d.Height = desc->Height;
    d.DepthOrArraySize = (UINT16)desc->ArraySize; d.MipLevels = (UINT16)desc->MipLevels;
    d.Format = desc->Format; d.SampleDesc = desc->SampleDesc; d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.Flags = bind_flags(desc->BindFlags);
    if (desc->Usage == D3D11_USAGE_STAGING) d.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (!d.MipLevels) {   /* the full chain */
        UINT size = desc->Width > desc->Height ? desc->Width : desc->Height;
        for (d.MipLevels = 1; size > 1; size >>= 1) d.MipLevels++;
        texture->desc_.MipLevels = d.MipLevels;
    }
    HRESULT result = CreateResource(texture->data, d, desc->Usage, desc->CPUAccessFlags, initial,
                                    (desc->BindFlags & D3D11_BIND_DEPTH_STENCIL) ? D3D12_RESOURCE_STATE_DEPTH_WRITE
                                                                                : D3D12_RESOURCE_STATE_COMMON);
    if (FAILED(result)) { texture->Release(); *out = nullptr; return result; }
    *out = texture;
    return S_OK;
}

HRESULT Device::CreateTexture3D(const D3D11_TEXTURE3D_DESC *desc, const D3D11_SUBRESOURCE_DATA *initial,
                                ID3D11Texture3D **out)
{
    if (!out) return S_FALSE;
    Texture3D *texture = new Texture3D(this, *desc);
    D3D12_RESOURCE_DESC d = {};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    d.Width = desc->Width; d.Height = desc->Height; d.DepthOrArraySize = (UINT16)desc->Depth;
    d.MipLevels = (UINT16)(desc->MipLevels ? desc->MipLevels : 1);
    d.Format = desc->Format; d.SampleDesc.Count = 1; d.Flags = bind_flags(desc->BindFlags);
    HRESULT result = CreateResource(texture->data, d, desc->Usage, desc->CPUAccessFlags, initial,
                                    D3D12_RESOURCE_STATE_COMMON);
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
    else {   /* the whole resource, in its own format */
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
        d.Format = TypedDepthFormat(t.Format);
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
        *out = new Class(this, code, size);                                                              \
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

}  // namespace d12

/* ── The C entry points ─────────────────────────────────────────────── */

namespace d12 {

/* D24S8: depth in a texel's low 3 bytes, stencil in its top byte. D32S8: a
 * float, then the stencil byte, then 3 unused. */
static bool depth32_stencil(DXGI_FORMAT format)
{
    return format == DXGI_FORMAT_R32G8X24_TYPELESS || format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
           format == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS || format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
}

UINT PackedTexelBytes(DXGI_FORMAT format) { return depth32_stencil(format) ? 8 : 4; }

void ConvertPlanes(DXGI_FORMAT format, uint8_t *base, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT &depth,
                   const D3D12_PLACED_SUBRESOURCE_FOOTPRINT &stencil, UINT rows, uint8_t *packed, UINT pitch,
                   bool to_packed)
{
    bool wide = depth32_stencil(format);
    UINT texel = wide ? 8 : 4, depth_bytes = wide ? 4 : 3, width = depth.Footprint.Width;
    for (UINT y = 0; y < rows; y++) {
        uint8_t *d = base + depth.Offset + (UINT64)y * depth.Footprint.RowPitch;
        uint8_t *s = base + stencil.Offset + (UINT64)y * stencil.Footprint.RowPitch;
        uint8_t *p = packed + (UINT64)y * pitch;
        for (UINT x = 0; x < width; x++, p += texel, d += 4, s++) {
            if (to_packed) {
                std::memcpy(p, d, depth_bytes);
                p[depth_bytes] = *s;
                if (wide) p[5] = p[6] = p[7] = 0;
            } else {
                std::memcpy(d, p, depth_bytes);
                if (!wide) d[3] = 0;
                *s = p[depth_bytes];
            }
        }
    }
}

}  // namespace d12

HRESULT nv2a_d3d12_create_device(IDXGIAdapter1 *adapter, ID3D11Device **device, ID3D11DeviceContext **context)
{
    d12::Device *created = new d12::Device();
    if (!created->Init(adapter)) {
        static_cast<ID3D11Device *>(created)->Release();
        return E_FAIL;
    }
    *device = created;
    created->GetImmediateContext(context);
    return S_OK;
}

/* `device` as this layer's Device, or null for any other. */
d12::Device *nv2a_d3d12_device(ID3D11Device *device)
{
    IUnknown *ours = nullptr;
    if (!device || FAILED(device->QueryInterface(__uuidof(INv2aD3D12Device), (void **)&ours))) return nullptr;
    ours->Release();
    return static_cast<d12::Device *>(device);
}

bool nv2a_d3d12_is_device(ID3D11Device *device)
{
    return nv2a_d3d12_device(device) != nullptr;
}

const Nv2aD3D12Access *nv2a_d3d12_access(ID3D11Device *device)
{
    d12::Device *ours = nv2a_d3d12_device(device);
    return ours ? &ours->access : nullptr;
}

void nv2a_d3d12_background_pipelines(ID3D11Device *device, int on)
{
    if (d12::Device *ours = nv2a_d3d12_device(device)) ours->context->BackgroundPipelines(on != 0);
}

const Nv2aDirect *nv2a_d3d12_direct(ID3D11Device *device)
{
    d12::Device *ours = nv2a_d3d12_device(device);
    return ours ? &ours->direct : nullptr;
}
