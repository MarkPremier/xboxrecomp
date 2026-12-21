/* The Direct3D 12 layer's own classes (see nv2a_d3d12.h). */
#pragma once
#include "nv2a_d3d12.h"
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <typeinfo>
#include <unordered_map>
#include <vector>

#include "nv2a_d3d12_stubs.inc"

/* Asked of a device to learn whether it is this layer's: a real Direct3D 11
 * device answers E_NOINTERFACE (dynamic_cast cannot be used on it). */
struct __declspec(uuid("6f4d2b8e-91c3-4a57-b0e2-3d8a5c71f904")) INv2aD3D12Device : public IUnknown {};

namespace d12 {

using Microsoft::WRL::ComPtr;

class Device;
class Context;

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

/* ── Objects the renderer holds ─────────────────────────────────────── */

uint64_t NextId();

/* Reference counting, QueryInterface and GetDevice for a device child. */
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

/* What a buffer or texture is on Direct3D 12. */
struct ResourceData {
    ComPtr<ID3D12Resource> resource;      /* null for dynamic buffers and staging resources */
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_DESC desc = {};
    uint32_t subresources = 1;
    /* A dynamic buffer: its contents live in upload memory, a new slice at
     * each discard. Direct3D 11 keeps what was written until the next
     * discard, for as many frames as that takes, so the slices are the
     * buffer's own (chunks of upload memory, `slot_count` slices each) and
     * not the upload ring's, which is reclaimed as soon as a list is done. */
    bool dynamic = false;
    /* An immutable buffer in a slot of a shared page (Engine::AllocatePooled):
     * `current` is where, `resource` null, never transitioned. */
    bool pooled = false;
    Engine::PoolSlot pool_slot;
    Upload current;
    struct Chunk {
        ComPtr<ID3D12Resource> resource;
        uint8_t *cpu = nullptr;
        uint64_t fence = 0;               /* the GPU is done with it past this */
    };
    std::vector<Chunk> chunks;
    int chunk = -1;
    uint64_t slot_size = 0, slot_count = 0, slot = 0;
    /* A dynamic texture: written in an upload slice laid out as `footprints`
     * say, copied into the texture at Unmap. */
    bool dynamic_texture = false;
    uint64_t footprint_total = 0;
    /* A staging resource: a buffer in an upload or read-back heap laid out as
     * the resource's subresources are for a copy. */
    bool staging = false, readback = false;
    ComPtr<ID3D12Resource> staging_buffer;
    uint8_t *mapped = nullptr;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;
    std::vector<UINT> rows;
    std::vector<UINT64> row_bytes;
    uint64_t copy_fence = 0;              /* a copy into it the GPU has yet to finish */
    /* A staging buffer decays to COMMON after each submission and is
     * promoted by its first copy; a second copy the other way in the same
     * list needs a barrier. */
    D3D12_RESOURCE_STATES staging_state = D3D12_RESOURCE_STATE_COMMON;
    uint64_t staging_list = 0;
    /* Depth with stencil is two planes on Direct3D 12, depth then stencil,
     * each copied on its own, where D3D11 packs both into one texel. Such a
     * resource's subresources number `subresources` per plane; a staging one
     * keeps both planes in its buffer (plane 1's footprints after plane 0's)
     * and maps a packed copy, filled at Map and written back at Unmap. */
    UINT planes = 1;
    std::vector<uint8_t> packed;
    std::vector<UINT64> packed_offset;
    std::vector<UINT> packed_pitch;
    std::vector<bool> packed_dirty;
    /* A swap chain's back buffer: its buffers by index. */
    class SwapChain *chain = nullptr;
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
    D3D12_GPU_VIRTUAL_ADDRESS Address() const;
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

/* The ResourceData of one of this layer's resources (null for anything else),
 * a swap chain's back buffer brought up to the buffer to draw now. */
ResourceData *DataOf(ID3D11Resource *resource);
uint64_t HashBytes(const void *data, size_t size, uint64_t seed = 0xCBF29CE484222325ull);
/* A dynamic buffer's next slice (a discard): `current` is fresh memory. */
bool RenameDynamic(Engine &engine, ResourceData &data);

template <class Stub, class Desc> class View : public Child<Stub> {
public:
    View(Device *device, ID3D11Resource *resource, const Desc &desc)
        : Child<Stub>(device), resource_(resource), desc_(desc), data_(DataOf(resource)) {}
    void STDMETHODCALLTYPE GetResource(ID3D11Resource **out) override { *out = resource_.Get(); resource_->AddRef(); }
    void STDMETHODCALLTYPE GetDesc(Desc *out) override { *out = desc_; }
    ID3D11Resource *resource() const { return resource_.Get(); }
    const Desc &desc() const { return desc_; }
    /* DataOf(resource()), found once (a draw asks for a dozen); a back
     * buffer's still brought up to the buffer to draw now. */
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
    D3D12_CPU_DESCRIPTOR_HANDLE handle = {};
protected:
    bool Implements(REFIID iid) const override
    { return iid == __uuidof(ID3D11View) || iid == __uuidof(ID3D11ShaderResourceView); }
};

class RenderTargetView : public View<StubID3D11RenderTargetView, D3D11_RENDER_TARGET_VIEW_DESC> {
public:
    RenderTargetView(Device *device, ID3D11Resource *resource, const D3D11_RENDER_TARGET_VIEW_DESC &desc);
    ~RenderTargetView() override;
    /* Its descriptor, for a back buffer the one of the buffer to draw now. */
    D3D12_CPU_DESCRIPTOR_HANDLE Handle();
    std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> handles;   /* one, or one per back buffer */
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
protected:
    bool Implements(REFIID iid) const override
    { return iid == __uuidof(ID3D11View) || iid == __uuidof(ID3D11RenderTargetView); }
};

class DepthStencilView : public View<StubID3D11DepthStencilView, D3D11_DEPTH_STENCIL_VIEW_DESC> {
public:
    DepthStencilView(Device *device, ID3D11Resource *resource, const D3D11_DEPTH_STENCIL_VIEW_DESC &desc);
    ~DepthStencilView() override;
    D3D12_CPU_DESCRIPTOR_HANDLE handle = {};
protected:
    bool Implements(REFIID iid) const override
    { return iid == __uuidof(ID3D11View) || iid == __uuidof(ID3D11DepthStencilView); }
};

/* Only structured-buffer views: bound as a root UAV. */
class UnorderedAccessView : public View<StubID3D11UnorderedAccessView, D3D11_UNORDERED_ACCESS_VIEW_DESC> {
public:
    using View::View;
protected:
    bool Implements(REFIID iid) const override
    { return iid == __uuidof(ID3D11View) || iid == __uuidof(ID3D11UnorderedAccessView); }
};

/* A state object: its description, and a hash of it for pipeline keys. */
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
    D3D12_CPU_DESCRIPTOR_HANDLE handle = {};
protected:
    bool Implements(REFIID iid) const override { return iid == __uuidof(ID3D11SamplerState); }
};

template <class Stub> class Shader : public Child<Stub> {
public:
    Shader(Device *device, const void *code, SIZE_T size)
        : Child<Stub>(device), bytecode((const uint8_t *)code, (const uint8_t *)code + size) {}
    std::vector<uint8_t> bytecode;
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
    ComPtr<ID3D12PipelineState> pipeline;
protected:
    bool Implements(REFIID iid) const override { return iid == __uuidof(ID3D11ComputeShader); }
};

class InputLayout : public Child<StubID3D11InputLayout> {
public:
    InputLayout(Device *device, const D3D11_INPUT_ELEMENT_DESC *elements, UINT count);
    std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
    std::vector<std::string> names;   /* the semantic names the elements point to */
protected:
    bool Implements(REFIID iid) const override { return iid == __uuidof(ID3D11InputLayout); }
};

class Query : public Child<StubID3D11Query> {
public:
    Query(Device *device, const D3D11_QUERY_DESC &desc) : Child(device), desc_(desc) {}
    void STDMETHODCALLTYPE GetDesc(D3D11_QUERY_DESC *out) override { *out = desc_; }
    UINT STDMETHODCALLTYPE GetDataSize() override;
    D3D11_QUERY_DESC desc_;
    uint64_t fence = 0;   /* an event: the fence value its End reaches */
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
    ComPtr<ID3D12RootSignature> graphics_root, compute_root;
    /* The DLSS bridge's view of this device. */
    Nv2aD3D12Access access = {};
    /* The renderer's direct path (nv2a_direct.h). */
    Nv2aDirect direct = {};

    /* IUnknown, shared by both interfaces */
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override;
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override;

    /* ID3D11Device: what the renderer uses */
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

    /* IDXGIDevice1: the adapter and frame latency */
    HRESULT STDMETHODCALLTYPE GetAdapter(IDXGIAdapter **out) override;
    HRESULT STDMETHODCALLTYPE GetParent(REFIID iid, void **out) override;
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT latency) override { max_latency = latency ? latency : 3; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT *latency) override { *latency = max_latency; return S_OK; }

    /* Resource creation shared by the Create* methods. */
    HRESULT CreateResource(ResourceData &data, const D3D12_RESOURCE_DESC &desc, D3D11_USAGE usage, UINT cpu_access,
                           const D3D11_SUBRESOURCE_DATA *initial, D3D12_RESOURCE_STATES initial_state);
private:
    bool CreateRootSignatures();
    std::atomic<ULONG> refs_{1};
};

/* The swap chain (nv2a_d3d12_create_swap_chain). */
class SwapChain : public StubIDXGISwapChain1 {
public:
    SwapChain(Device *device, ComPtr<IDXGISwapChain3> chain, const DXGI_SWAP_CHAIN_DESC1 &desc);
    ~SwapChain();
    bool Buffers();
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override;
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override;
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT index, REFIID iid, void **out) override;
    HRESULT STDMETHODCALLTYPE Present(UINT interval, UINT flags) override;
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags) override;
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1 *out) override { *out = desc_; return S_OK; }

    Device *device;
    ComPtr<IDXGISwapChain3> chain;
    DXGI_SWAP_CHAIN_DESC1 desc_;
    std::vector<ComPtr<ID3D12Resource>> buffers;
    std::vector<D3D12_RESOURCE_STATES> states;
    Texture2D *back = nullptr;   /* the renderer's view of the buffer to draw: GetBuffer(0) */
    uint64_t present_fences[8] = {};
    unsigned presents = 0;
    UINT Current() const { return chain->GetCurrentBackBufferIndex(); }
private:
    std::atomic<ULONG> refs_{1};
};

/* Helpers */
DXGI_FORMAT TypedDepthFormat(DXGI_FORMAT format);
}  // namespace d12
d12::Device *nv2a_d3d12_device(ID3D11Device *device);   /* null unless one of these */
namespace d12 {
extern bool g_trace;   /* RECOMP_D3D12_TRACE */
extern std::atomic<int64_t> g_live_children;   /* objects the renderer holds, for the stats */
/* The same by kind (Child's interface), a list made as kinds first appear. */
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
/* Between a depth-stencil subresource's two planes (footprints relative to
 * `base`) and D3D11's packed texels at `packed` rows of `pitch` bytes. */
void ConvertPlanes(DXGI_FORMAT format, uint8_t *base, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT &depth,
                   const D3D12_PLACED_SUBRESOURCE_FOOTPRINT &stencil, UINT rows, uint8_t *packed, UINT pitch,
                   bool to_packed);
UINT PackedTexelBytes(DXGI_FORMAT format);

}  // namespace d12
