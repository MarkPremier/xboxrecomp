/* The Direct3D 12 engine (nv2a_d3d12_engine.h). */
#include "nv2a_d3d12_engine.h"
#include <intrin.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace d12 {

uint64_t HashBytes(const void *data, size_t size, uint64_t seed)
{
    const uint8_t *bytes = (const uint8_t *)data;
    for (size_t i = 0; i < size; i++) seed = (seed ^ bytes[i]) * 0x100000001B3ull;
    return seed;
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
        bool found = SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)));
        if (found) debug->EnableDebugLayer();
        std::fprintf(stderr, "[D3D12] debug layer: %s\n", found ? "on" : "not installed (Windows' Graphics Tools has it)");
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
    for (int slot = 0; slot < 14; slot++) {
        D3D12_SHADER_RESOURCE_VIEW_DESC null_desc = {};
        null_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        null_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (slot < 4 || slot >= 12) { null_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; null_desc.Texture2D.MipLevels = 1; }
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
