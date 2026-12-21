/* The Direct3D 12 engine: the queue and its fence, the command lists, the
 * upload ring, the shader-visible descriptor rings, pooled buffer pages and
 * what the GPU still reads. Shared by the renderer's native Direct3D 12
 * backend (nv2a_gfx_d3d12.cpp) and the Direct3D 11-on-12 layer. */
#pragma once
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <utility>
#include <vector>

namespace d12 {

using Microsoft::WRL::ComPtr;

/* ── The Direct3D 12 engine ─────────────────────────────────────────── */

/* A slice of the upload ring (or of a buffer of its own when large), mapped. */
struct Upload {
    ID3D12Resource *resource = nullptr;
    uint64_t offset = 0;
    D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
    uint8_t *cpu = nullptr;
};

/* CPU-only descriptors of one type, handed out and back by index. */
class DescriptorPool {
public:
    bool Init(ID3D12Device *device, D3D12_DESCRIPTOR_HEAP_TYPE type, uint32_t count);
    D3D12_CPU_DESCRIPTOR_HANDLE Allocate();
    void Free(D3D12_CPU_DESCRIPTOR_HANDLE handle);
private:
    std::mutex lock_;
    ComPtr<ID3D12DescriptorHeap> heap_;
    D3D12_CPU_DESCRIPTOR_HANDLE start_ = {};
    uint32_t step_ = 0, next_ = 0, count_ = 0;
    std::vector<uint32_t> free_;
};

/* The queue, its fence, the command list being recorded and what the GPU
 * still reads from (upload ring slices, descriptor ring slices, resources
 * the title has let go of): all on the renderer's thread, as the context is. */
class Engine {
public:
    bool Init(IDXGIAdapter1 *adapter);
    ID3D12Device *device() const { return device_.Get(); }
    ID3D12CommandQueue *queue() const { return queue_.Get(); }
    ID3D12GraphicsCommandList *list() const { return list_.Get(); }

    /* The list recorded so far submitted, and a new one begun. */
    void Submit();
    /* The fence value the next Submit signals; the last one completed. */
    uint64_t pending() const { return fence_value_ + 1; }
    uint64_t completed() const { return fence_->GetCompletedValue(); }
    uint64_t submitted() const { return fence_value_; }
    /* Until the GPU is past `value` (submitting first when it is the pending one). */
    void Wait(uint64_t value);
    void WaitIdle() { Submit(); Wait(fence_value_); }
    /* The shader-visible descriptor heaps, set on the list again. */
    void SetHeaps();
    size_t retired_count() const { return retired_.size(); }

    /* A list Submit runs before the one being recorded: copies into pooled
     * buffers. Their pages are never transitioned: each list promotes them
     * from COMMON to the read states it uses, and they decay between
     * ExecuteCommandLists, so this list may write what the next one reads. */
    ID3D12GraphicsCommandList *InitList();
    /* Small immutable buffers in slots of shared pages (a committed
     * resource each is 64 KB of video memory and costs ~0.2 ms to make
     * and as much to destroy: the renderer's geometry cache holds 32768).
     * A slot freed is reused once the GPU is past what is recorded now. */
    struct PoolSlot { int page = -1; uint32_t offset = 0; int size_class = 0; };
    static const uint64_t kPoolLargest = 64 * 1024;
    bool AllocatePooled(uint64_t bytes, PoolSlot &slot, Upload &where);
    void FreePooled(const PoolSlot &slot);
    size_t pool_pages() const { return pool_pages_.size(); }
    /* Called after each new list starts: the context rebinds everything. */
    void (*on_new_list)(void *) = nullptr;
    void *on_new_list_arg = nullptr;

    /* `size` bytes of upload memory for the list being recorded. */
    Upload Allocate(uint64_t size, uint64_t align = 256);
    /* Room in the ring for `size` bytes of Allocate calls (256-byte aligned at
     * most) that then do not wait: any waiting is done here. */
    void Reserve(uint64_t size);
    uint64_t ring_size() const { return ring_size_; }
    /* Kept alive until the GPU is past what is recorded now. */
    void Retire(ComPtr<ID3D12Resource> resource);

    /* Shader-visible descriptors: `count` in a row for the list being recorded. */
    uint32_t AllocateViews(uint32_t count);
    D3D12_CPU_DESCRIPTOR_HANDLE ViewCpu(uint32_t index) const;
    D3D12_GPU_DESCRIPTOR_HANDLE ViewGpu(uint32_t index) const;
    ID3D12DescriptorHeap *view_heap() const { return view_heap_.Get(); }
    ID3D12DescriptorHeap *sampler_heap() const { return sampler_heap_.Get(); }
    uint32_t view_step() const { return view_step_; }
    uint32_t sampler_step() const { return sampler_step_; }

    DescriptorPool cpu_views, cpu_targets, cpu_depths, cpu_samplers;
    /* Null shader resource views for unbound slots, of the slot's kind in
     * the renderer's shader (t0-3 2D, t4-7 cube, t8-11 3D): Direct3D 12
     * leaves a null view of the wrong kind undefined. */
    D3D12_CPU_DESCRIPTOR_HANDLE null_views[12] = {};

private:
    void Begin();
    void Release(uint64_t completed);
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<ID3D12Fence> fence_;
    HANDLE event_ = nullptr;
    uint64_t fence_value_ = 0;
    static const int kLists = 8;
    ComPtr<ID3D12CommandAllocator> allocators_[kLists];
    uint64_t allocator_fence_[kLists] = {};
    int current_ = 0;
    ComPtr<ID3D12GraphicsCommandList> list_;
    /* The upload ring and where each submitted list's use of it ended. */
    ComPtr<ID3D12Resource> ring_;
    uint8_t *ring_cpu_ = nullptr;
    uint64_t ring_size_ = 0, ring_head_ = 0, ring_tail_ = 0;
    std::deque<std::pair<uint64_t, uint64_t>> ring_marks_;   /* (fence, head then) */
    /* The shader-visible view ring, likewise. */
    ComPtr<ID3D12DescriptorHeap> view_heap_, sampler_heap_;
    uint32_t view_step_ = 0, sampler_step_ = 0, view_count_ = 0, view_head_ = 0, view_tail_ = 0;
    std::deque<std::pair<uint64_t, uint32_t>> view_marks_;
    std::deque<std::pair<uint64_t, ComPtr<ID3D12Resource>>> retired_;
    ComPtr<ID3D12CommandAllocator> init_allocators_[kLists];
    ComPtr<ID3D12GraphicsCommandList> init_list_;
    bool init_open_ = false;
    static const int kPoolClasses = 9;   /* slots of 256 B << class, up to 64 KB */
    std::vector<ComPtr<ID3D12Resource>> pool_pages_;
    std::vector<std::pair<int, uint32_t>> pool_free_[kPoolClasses];
    std::deque<std::pair<uint64_t, PoolSlot>> pool_retired_;
};

uint64_t HashBytes(const void *data, size_t size, uint64_t seed = 0xCBF29CE484222325ull);

/* Between a depth-stencil subresource's two planes (footprints relative to
 * `base`) and D3D11's packed texels at `packed` rows of `pitch` bytes. */
void ConvertPlanes(DXGI_FORMAT format, uint8_t *base, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT &depth,
                   const D3D12_PLACED_SUBRESOURCE_FOOTPRINT &stencil, UINT rows, uint8_t *packed, UINT pitch,
                   bool to_packed);
UINT PackedTexelBytes(DXGI_FORMAT format);

}  // namespace d12
