/* The Vulkan layer's immediate context (see nv2a_vulkan.h). */
#pragma once
#include "nv2a_vulkan_internal.h"
#include <unordered_set>

namespace vkl {

class Context : public StubID3D11DeviceContext1 {
public:
    /* A buffer bound through Direct3D 11, or memory bound directly
     * (`direct`, at `direct_offset`, `direct_size` bytes). */
    struct ConstantSlot {
        ComPtr<ID3D11Buffer> buffer;
        UINT first = 0, count = 0;
        VkBuffer direct = VK_NULL_HANDLE;
        VkDeviceSize direct_offset = 0, direct_size = 0;
    };
    explicit Context(Device *device);
    Device *device;
    Engine &engine;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;
    void STDMETHODCALLTYPE GetDevice(ID3D11Device **out) override;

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
    void STDMETHODCALLTYPE Begin(ID3D11Asynchronous *) override {}
    void STDMETHODCALLTYPE End(ID3D11Asynchronous *query) override;
    HRESULT STDMETHODCALLTYPE GetData(ID3D11Asynchronous *query, void *data, UINT size, UINT flags) override;
    void STDMETHODCALLTYPE Flush() override;
    void STDMETHODCALLTYPE ClearState() override;

    /* A resource about to be used as `use`: the barrier it needs, gathered. */
    void Transition(ResourceData *data, Use use);
    /* The gathered barrier recorded (outside rendering). */
    void FlushBarriers();
    void EndRendering();
    /* Someone else recorded in the command buffer (DLSS): everything is bound
     * again before the next draw. */
    void Restore() { OnBegin(this); }
    void BackgroundPipelines(bool on) { background_ = on; }
    /* The renderer's direct path (nv2a_direct.h). */
    void DirectConstants(uint32_t slot, uint32_t stages, Nv2aDirectMemory memory);
    void DirectGeometry(Nv2aDirectMemory memory, uint32_t stride, uint32_t index_at);
    uint64_t direct_copies = 0;   /* memory of an earlier list copied to this one */
    size_t pipeline_count() const { return pipelines_.size(); }
    /* Draws recorded, and skipped: no viewport or target, no pipeline (yet). */
    uint64_t draws = 0, skipped_state = 0, skipped_pipeline = 0;

private:
    static void OnEnd(void *self);
    static void OnBegin(void *self);
    bool PrepareDraw();
    VkPipeline Pipeline();
    void BeginRendering();
    void PushDescriptors();
    void ForgetShaderResource(ID3D11Resource *resource);
    bool BoundAsTarget(ID3D11Resource *resource) const;
    /* One subresource (both planes of depth with stencil) from `f` to `t`,
     * `box` of it (null: all) to (x, y, z). */
    void CopyRegion(ResourceData *t, UINT to_sub, UINT x, UINT y, UINT z, ResourceData *f, UINT from_sub,
                    const D3D11_BOX *box);

    VkPipelineStageFlags2 src_stages_ = 0, dst_stages_ = 0;
    VkAccessFlags2 src_access_ = 0, dst_access_ = 0;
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
    VkBuffer direct_buffer_ = VK_NULL_HANDLE;
    VkDeviceSize direct_vertex_offset_ = 0, direct_index_offset_ = 0;
    UINT direct_stride_ = 0;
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
    D3D11_VIEWPORT viewport_ = {};
    UINT viewport_count_ = 0;
    D3D11_RECT scissor_ = {};
    UINT scissor_count_ = 0;
    /* What the command buffer being recorded has. */
    bool rendering_ = false, targets_dirty_ = true, viewports_dirty_ = true, dynamic_dirty_ = true;
    VkExtent2D render_extent_ = {};
    VkImageView render_views_[8] = {}, render_depth_ = VK_NULL_HANDLE;
    VkPipeline bound_pipeline_ = VK_NULL_HANDLE;
    /* The pipeline for what is bound, found again only once something in its
     * key changed. */
    bool pipeline_dirty_ = true;
    VkPipeline current_pipeline_ = VK_NULL_HANDLE;
    /* The descriptors: images and samplers made again only when their
     * bindings change; all pushed when any differs from the last push. */
    bool views_dirty_ = true, samplers_dirty_ = true, pushed_valid_ = false;
    VkDescriptorImageInfo images_[12] = {}, sampler_infos_[4] = {};
    VkDescriptorBufferInfo pushed_buffers_[7] = {};
    /* The vertex and index buffers the command buffer has. */
    struct Sent {
        bool valid = false;
        VkBuffer vertices = VK_NULL_HANDLE, indices = VK_NULL_HANDLE;
        VkDeviceSize vertex_offset = 0, vertex_stride = 0, index_offset = 0;
        VkIndexType index_type = VK_INDEX_TYPE_UINT16;
    } sent_;
    std::unordered_map<uint64_t, VkPipeline> pipelines_;
    std::unordered_set<uint64_t> pipelines_pending_;
    bool background_ = false;
    uint64_t pipelines_background_ = 0, draws_waited_ = 0;
    std::atomic<ULONG> refs_{1};
};

ID3D11DeviceContext *ContextInterface(Context *context);

}  // namespace vkl
