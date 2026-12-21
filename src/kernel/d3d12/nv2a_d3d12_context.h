/* The Direct3D 12 layer's immediate context (see nv2a_d3d12.h). */
#pragma once
#include "nv2a_d3d12_internal.h"
#include <unordered_set>

namespace d12 {

class Context : public StubID3D11DeviceContext1 {
public:
    /* A buffer bound through Direct3D 11, or memory bound directly (`direct`,
     * its GPU address). */
    struct ConstantSlot { ComPtr<ID3D11Buffer> buffer; UINT first = 0; D3D12_GPU_VIRTUAL_ADDRESS direct = 0; };
    explicit Context(Device *device);
    Device *device;
    Engine &engine;

    /* IUnknown and ID3D11DeviceChild */
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;
    void STDMETHODCALLTYPE GetDevice(ID3D11Device **out) override;

    /* Pipeline state */
    void STDMETHODCALLTYPE VSSetShader(ID3D11VertexShader *shader, ID3D11ClassInstance *const *, UINT) override;
    void STDMETHODCALLTYPE PSSetShader(ID3D11PixelShader *shader, ID3D11ClassInstance *const *, UINT) override;
    void STDMETHODCALLTYPE GSSetShader(ID3D11GeometryShader *shader, ID3D11ClassInstance *const *, UINT) override;
    void STDMETHODCALLTYPE CSSetShader(ID3D11ComputeShader *shader, ID3D11ClassInstance *const *, UINT) override;
    void STDMETHODCALLTYPE IASetInputLayout(ID3D11InputLayout *layout) override;
    void STDMETHODCALLTYPE IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY topology) override;
    void STDMETHODCALLTYPE IASetVertexBuffers(UINT start, UINT count, ID3D11Buffer *const *buffers, const UINT *strides,
                                              const UINT *offsets) override;
    void STDMETHODCALLTYPE IASetIndexBuffer(ID3D11Buffer *buffer, DXGI_FORMAT format, UINT offset) override;
    void STDMETHODCALLTYPE VSSetConstantBuffers(UINT start, UINT count, ID3D11Buffer *const *buffers) override;
    void STDMETHODCALLTYPE PSSetConstantBuffers(UINT start, UINT count, ID3D11Buffer *const *buffers) override;
    void STDMETHODCALLTYPE GSSetConstantBuffers(UINT start, UINT count, ID3D11Buffer *const *buffers) override;
    void STDMETHODCALLTYPE CSSetConstantBuffers(UINT start, UINT count, ID3D11Buffer *const *buffers) override;
    void STDMETHODCALLTYPE VSSetConstantBuffers1(UINT start, UINT count, ID3D11Buffer *const *buffers, const UINT *first,
                                                 const UINT *number) override;
    void STDMETHODCALLTYPE PSSetConstantBuffers1(UINT start, UINT count, ID3D11Buffer *const *buffers, const UINT *first,
                                                 const UINT *number) override;
    void STDMETHODCALLTYPE GSSetConstantBuffers1(UINT start, UINT count, ID3D11Buffer *const *buffers, const UINT *first,
                                                 const UINT *number) override;
    void STDMETHODCALLTYPE PSSetShaderResources(UINT start, UINT count, ID3D11ShaderResourceView *const *views) override;
    void STDMETHODCALLTYPE PSSetSamplers(UINT start, UINT count, ID3D11SamplerState *const *samplers) override;
    void STDMETHODCALLTYPE CSSetUnorderedAccessViews(UINT start, UINT count, ID3D11UnorderedAccessView *const *views,
                                                     const UINT *counts) override;
    void STDMETHODCALLTYPE OMSetRenderTargets(UINT count, ID3D11RenderTargetView *const *targets,
                                              ID3D11DepthStencilView *depth) override;
    void STDMETHODCALLTYPE OMSetBlendState(ID3D11BlendState *state, const FLOAT factor[4], UINT mask) override;
    void STDMETHODCALLTYPE OMSetDepthStencilState(ID3D11DepthStencilState *state, UINT reference) override;
    void STDMETHODCALLTYPE RSSetState(ID3D11RasterizerState *state) override;
    void STDMETHODCALLTYPE RSSetViewports(UINT count, const D3D11_VIEWPORT *viewports) override;
    void STDMETHODCALLTYPE RSSetScissorRects(UINT count, const D3D11_RECT *rects) override;

    /* Work */
    void STDMETHODCALLTYPE Draw(UINT count, UINT start) override;
    void STDMETHODCALLTYPE DrawIndexed(UINT count, UINT start, INT base) override;
    void STDMETHODCALLTYPE Dispatch(UINT x, UINT y, UINT z) override;
    void STDMETHODCALLTYPE ClearRenderTargetView(ID3D11RenderTargetView *target, const FLOAT color[4]) override;
    void STDMETHODCALLTYPE ClearDepthStencilView(ID3D11DepthStencilView *depth, UINT flags, FLOAT value, UINT8 stencil) override;
    void STDMETHODCALLTYPE CopyResource(ID3D11Resource *to, ID3D11Resource *from) override;
    void STDMETHODCALLTYPE CopySubresourceRegion(ID3D11Resource *to, UINT to_sub, UINT x, UINT y, UINT z,
                                                 ID3D11Resource *from, UINT from_sub, const D3D11_BOX *box) override;
    void STDMETHODCALLTYPE UpdateSubresource(ID3D11Resource *to, UINT sub, const D3D11_BOX *box, const void *data,
                                             UINT row_pitch, UINT depth_pitch) override;
    void STDMETHODCALLTYPE ResolveSubresource(ID3D11Resource *to, UINT to_sub, ID3D11Resource *from, UINT from_sub,
                                              DXGI_FORMAT format) override;
    HRESULT STDMETHODCALLTYPE Map(ID3D11Resource *resource, UINT sub, D3D11_MAP type, UINT flags,
                                  D3D11_MAPPED_SUBRESOURCE *out) override;
    void STDMETHODCALLTYPE Unmap(ID3D11Resource *resource, UINT sub) override;
    void STDMETHODCALLTYPE Begin(ID3D11Asynchronous *query) override {}
    void STDMETHODCALLTYPE End(ID3D11Asynchronous *query) override;
    HRESULT STDMETHODCALLTYPE GetData(ID3D11Asynchronous *query, void *data, UINT size, UINT flags) override;
    void STDMETHODCALLTYPE Flush() override;
    void STDMETHODCALLTYPE ClearState() override;

    /* The renderer's direct path (nv2a_direct.h). */
    void DirectConstants(uint32_t slot, uint32_t stages, Nv2aDirectMemory memory);
    void DirectGeometry(Nv2aDirectMemory memory, uint32_t stride, uint32_t index_at);

    /* For the swap chain and the DLSS bridge. */
    void Transition(ResourceData *data, D3D12_RESOURCE_STATES state);
    void FlushBarriers();
    /* Someone else recorded on the list (DLSS): its descriptor heaps, root
     * signature and pipeline are not ours any more; set ours again. */
    void Restore();
    /* Pipeline states this context has yet to make, made on threads of
     * their own while `on`, the draws that need one skipped until it is made
     * (the renderer's game draws: their shaders do the same); made then and
     * there otherwise. */
    void BackgroundPipelines(bool on) { background_ = on; }
    size_t pipeline_count() const { return pipelines_.size(); }
    size_t sampler_table_count() const { return sampler_tables_.size(); }
    /* Per-draw work, for the stats (RECOMP_D3D12_STATS). */
    struct Counts {
        uint64_t draws, pipeline_lookups, view_tables, sampler_tables, barriers, direct_copies;
        uint64_t pipelines_made, draws_waited;
        double pipeline_seconds, pipeline_longest;   /* making them, all threads */
    } counts = {};

private:
    static void NewList(void *self);
    bool PrepareDraw();
    ID3D12PipelineState *Pipeline();
    void ForgetShaderResource(ID3D11Resource *resource);
    bool BoundAsTarget(ID3D11Resource *resource) const;
    D3D12_TEXTURE_COPY_LOCATION Location(ResourceData *data, UINT sub, UINT plane = 0);

    std::vector<D3D12_RESOURCE_BARRIER> barriers_;
    /* What the renderer has bound. */
    ComPtr<ID3D11VertexShader> vs_;
    ComPtr<ID3D11PixelShader> ps_;
    ComPtr<ID3D11GeometryShader> gs_;
    ComPtr<ID3D11ComputeShader> cs_;
    ComPtr<ID3D11InputLayout> layout_;
    D3D11_PRIMITIVE_TOPOLOGY topology_ = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ComPtr<ID3D11Buffer> vertex_buffer_;
    UINT vertex_stride_ = 0, vertex_offset_ = 0;
    ComPtr<ID3D11Buffer> index_buffer_;
    DXGI_FORMAT index_format_ = DXGI_FORMAT_R16_UINT;
    UINT index_offset_ = 0;
    /* Vertices and indices bound directly, in place of the buffers. */
    bool direct_vertices_ = false, direct_indices_ = false;
    D3D12_VERTEX_BUFFER_VIEW direct_vertex_view_ = {};
    D3D12_INDEX_BUFFER_VIEW direct_index_view_ = {};
    /* Direct memory of an earlier list, copied to this one. */
    Nv2aDirectMemory Current(const Nv2aDirectMemory &memory);
    ConstantSlot vs_constants_[3], ps_constants_[3], gs_constants_[1], cs_constants_[2];
    ComPtr<ID3D11ShaderResourceView> views_[12];
    ComPtr<ID3D11SamplerState> samplers_[4];
    ComPtr<ID3D11UnorderedAccessView> uav_;
    ComPtr<ID3D11RenderTargetView> targets_[8];
    UINT target_count_ = 0;
    ComPtr<ID3D11DepthStencilView> depth_;
    ComPtr<ID3D11BlendState> blend_;
    FLOAT blend_factor_[4] = {1, 1, 1, 1};
    UINT sample_mask_ = 0xFFFFFFFF;
    ComPtr<ID3D11DepthStencilState> depth_state_;
    UINT stencil_ref_ = 0;
    ComPtr<ID3D11RasterizerState> raster_;
    D3D12_VIEWPORT viewports_[8] = {};
    UINT viewport_count_ = 0;
    D3D12_RECT scissors_[8] = {};
    UINT scissor_count_ = 0;
    /* What the list being recorded has. */
    bool views_dirty_ = true, samplers_dirty_ = true, targets_dirty_ = true, viewports_dirty_ = true;
    bool graphics_root_ = false;
    ID3D12PipelineState *bound_pipeline_ = nullptr;
    /* The pipeline state for what is bound, found again only once something
     * in its key changed. */
    bool pipeline_dirty_ = true;
    ID3D12PipelineState *current_pipeline_ = nullptr;
    /* What the list being recorded was given, so a draw sends only what
     * changed (`valid` false: a new list, everything sent). */
    struct Sent {
        bool valid = false;
        D3D12_GPU_VIRTUAL_ADDRESS constants[7] = {};
        D3D12_GPU_DESCRIPTOR_HANDLE views = {}, samplers = {};
        FLOAT blend_factor[4] = {};
        UINT stencil_ref = 0;
        D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
        D3D12_VERTEX_BUFFER_VIEW vertices = {};
        D3D12_INDEX_BUFFER_VIEW indices = {};
    } sent_;
    D3D12_GPU_DESCRIPTOR_HANDLE view_table_ = {}, sampler_table_ = {};
    /* Pipeline states by key; sampler tables by their samplers. */
    std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> pipelines_;
    std::unordered_set<uint64_t> pipelines_pending_;
    bool background_ = false;
    uint64_t pipelines_background_ = 0, draws_waited_ = 0;
    std::unordered_map<uint64_t, uint32_t> sampler_tables_;
    /* View tables made on the list being recorded, by their views' ids: the
     * renderer unbinds its textures after each draw and binds the same ones
     * again, and its slots stay unused until the list is done. */
    std::unordered_map<uint64_t, D3D12_GPU_DESCRIPTOR_HANDLE> view_tables_;
    uint32_t sampler_next_ = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE default_sampler_ = {};
    ComPtr<ID3D12Resource> zero_constants_;
    std::atomic<ULONG> refs_{1};
};

ID3D11DeviceContext *ContextInterface(Context *context);

}  // namespace d12
