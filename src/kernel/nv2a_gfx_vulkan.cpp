/* nv2a_gfx_vulkan.cpp -- nv2a_gfx.h on Vulkan.
 *
 * The renderer's calls recorded straight onto a Vulkan command buffer, on the
 * engine in vulkan/nv2a_vulkan_engine.h: its upload ring holds every draw's
 * vertices, indices and constants, its timeline semaphore the fences. Shaders
 * are SPIR-V from DXC (nv2a_vulkan_compile), their registers laid out as
 * vulkan/nv2a_vulkan_shader.h says.
 *
 * Every image lives in GENERAL (a swap chain image but for presenting), so a
 * change of use is a global memory barrier, gathered from each resource's
 * last use and issued before the next command that needs it. Draws go in
 * dynamic rendering instances, begun when the targets change and ended before
 * any copy, clear of something else, dispatch or barrier. Descriptors are
 * pushed (one set: vertex b0-b2, pixel b0-b2, geometry b0 at 0-6, t0-t15 at
 * 7-22, s0-s3 at 23-26; compute b0-b1 at 0-1, u0 at 2). Pipelines are cached
 * by key and made on worker threads while the renderer asks for that. */
#include "nv2a_gfx_vulkan.h"
#include "nv2a_gfx_occlusion.h"
#include "nv2a_gfx_pipelines.h"
#include "vulkan/nv2a_vulkan_engine.h"
#include "vulkan/nv2a_vulkan_shader.h"
#ifdef _WIN32
#include <psapi.h>
#endif
#include <algorithm>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <type_traits>
#include <thread>
#include <unordered_map>
#include <vector>

int nv2a_spirv_location(const char *semantic, UINT index);

extern "C" const wchar_t *nv2a_shader_cache_directory(void);   /* nv2a_gpu.cpp */

namespace vkl {
namespace native {

/* ---- formats and state --------------------------------------------------- */

/* As on Direct3D: a depth texture's format is typeless; the engine takes it as
 * its depth format. */
DXGI_FORMAT dxgi_of(gfx::Format format)
{
    switch (format) {
    case gfx::Format::BGRA8: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case gfx::Format::RGBA8: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case gfx::Format::RGBA8_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case gfx::Format::R16: return DXGI_FORMAT_R16_UNORM;
    case gfx::Format::R32F: return DXGI_FORMAT_R32_FLOAT;
    case gfx::Format::R32U: return DXGI_FORMAT_R32_UINT;
    case gfx::Format::RG16F: return DXGI_FORMAT_R16G16_FLOAT;
    case gfx::Format::RGBA16F: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case gfx::Format::RGBA32F: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case gfx::Format::BC1: return DXGI_FORMAT_BC1_UNORM;
    case gfx::Format::BC2: return DXGI_FORMAT_BC2_UNORM;
    case gfx::Format::BC3: return DXGI_FORMAT_BC3_UNORM;
    case gfx::Format::BC7: return DXGI_FORMAT_BC7_UNORM;
    case gfx::Format::D16: return DXGI_FORMAT_R16_TYPELESS;
    case gfx::Format::D24S8: return DXGI_FORMAT_R24G8_TYPELESS;
    case gfx::Format::D32F: return DXGI_FORMAT_R32_TYPELESS;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

VkBlendFactor blend_of(gfx::Blend blend)
{
    static const VkBlendFactor table[] = {
        VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
        VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA,
        VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
        VK_BLEND_FACTOR_SRC_ALPHA_SATURATE, VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
    };
    return table[(int)blend];
}

/* gfx's Compare, StencilOp, BlendOp and Cull are in Vulkan's order. */
VkCompareOp compare_of(gfx::Compare compare) { return (VkCompareOp)compare; }
VkStencilOp stencil_of(gfx::StencilOp op) { return (VkStencilOp)op; }

VkSamplerAddressMode address_of(gfx::Address address)
{
    switch (address) {
    case gfx::Address::Wrap: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case gfx::Address::Mirror: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case gfx::Address::Border: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    case gfx::Address::MirrorOnce: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}

gfx::StateKey blend_key(const gfx::BlendDesc &d)
{
    return gfx::StateKey::of(d.alpha_to_coverage, d.enable, d.source, d.destination, d.operation, d.source_alpha,
                  d.destination_alpha, d.operation_alpha, d.write_mask);
}

/* Without the scissor test, which is set per draw. */
gfx::StateKey raster_key(const gfx::RasterDesc &d)
{
    return gfx::StateKey::of(d.cull, d.front_counter_clockwise, d.wireframe, d.depth_clip, d.multisample, d.line_antialias,
                  d.depth_bias, d.slope_scaled_depth_bias, d.depth_bias_clamp);
}

gfx::StateKey depth_key(const gfx::DepthDesc &d)
{
    return gfx::StateKey::of(d.depth_enable, d.depth_write, d.depth_compare, d.stencil_enable, d.stencil_read_mask,
                  d.stencil_write_mask, d.front.fail, d.front.depth_fail, d.front.pass, d.front.compare,
                  d.back.fail, d.back.depth_fail, d.back.pass, d.back.compare);
}

uint64_t hash_of(const gfx::StateKey &key) { return HashBytes(key.data(), key.size()); }

void retire_view(Engine &engine, VkImageView view)
{
    if (view) engine.Retire([&engine, view] { vkDestroyImageView(engine.device, view, nullptr); });
}

/* ---- objects ------------------------------------------------------------- */

class VTexture final : public gfx::Texture {
public:
    VTexture(Engine *engine, const gfx::TextureDesc &desc) : engine(engine) { desc_ = desc; }
    ~VTexture() override
    {
        retire_view(*engine, srv);
        retire_view(*engine, rtv);
        retire_view(*engine, dsv);
        if (swap_image) data.image = VK_NULL_HANDLE;   /* the swap chain's */
        RetireData(*engine, data);
    }
    Engine *engine;
    const uint64_t id = NextId();
    ResourceData data;
    VkImageView srv = VK_NULL_HANDLE, rtv = VK_NULL_HANDLE, dsv = VK_NULL_HANDLE;
    bool stencil = false, swap_image = false;
};

class VBuffer final : public gfx::Buffer {
public:
    VBuffer(Engine *engine, const gfx::BufferDesc &desc) : engine(engine) { desc_ = desc; }
    ~VBuffer() override { RetireData(*engine, data); }
    /* Where its bytes are for the GPU. */
    VkBuffer handle(VkDeviceSize &offset) const
    {
        if (data.pooled) { offset = data.current.offset; return data.current.buffer; }
        offset = 0;
        return data.staging ? data.staging_buffer : data.buffer;
    }
    Engine *engine;
    ResourceData data;
};

class VSampler final : public gfx::Sampler {
public:
    explicit VSampler(Engine *engine) : engine(engine) {}
    ~VSampler() override
    {
        VkSampler s = sampler;
        Engine *e = engine;
        if (s) e->Retire([e, s] { vkDestroySampler(e->device, s, nullptr); });
    }
    Engine *engine;
    VkSampler sampler = VK_NULL_HANDLE;
};

/* A shader module, or a vertex input (the vertex shader's module and its
 * attributes). */
class VModule {
public:
    explicit VModule(Engine *engine) : engine_(engine) {}
    ~VModule()
    {
        Engine *e = engine_;
        VkShaderModule m = module;
        VkPipeline p = compute;
        if (m) e->Retire([e, m] { vkDestroyShaderModule(e->device, m, nullptr); });
        if (p) e->Retire([e, p] { vkDestroyPipeline(e->device, p, nullptr); });
    }
    bool make(const void *code, size_t size)
    {
        if (!nv2a_vulkan_is_spirv(code, size)) {
            static int reported;
            if (reported++ < 5) std::fprintf(stderr, "[VULKAN] a shader that is not SPIR-V\n");
            return false;
        }
        entry = nv2a_spirv_entry_name(code, size);
        content = HashBytes(code, size);
        VkShaderModuleCreateInfo info = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        info.codeSize = size;
        info.pCode = (const uint32_t *)code;
        return vkCreateShaderModule(engine_->device, &info, nullptr, &module) == VK_SUCCESS;
    }
    uint64_t content = 0;   /* of its SPIR-V (and a vertex input's attributes): the same in every run */
    VkShaderModule module = VK_NULL_HANDLE;
    std::string entry;
    VkPipeline compute = VK_NULL_HANDLE;   /* a compute shader's, made at its first dispatch */
private:
    Engine *engine_;
};

class VShader final : public gfx::Shader {
public:
    VShader(Engine *engine, gfx::Stage stage) : code(engine) { stage_ = stage; }
    VModule code;
};

class VInput final : public gfx::VertexInput {
public:
    explicit VInput(Engine *engine) : code(engine) {}
    VModule code;
    std::vector<VkVertexInputAttributeDescription> attributes;
};

VTexture *of(gfx::Texture *texture) { return static_cast<VTexture *>(texture); }
VBuffer *of(gfx::Buffer *buffer) { return static_cast<VBuffer *>(buffer); }

/* ---- pipelines on worker threads ----------------------------------------- */

/* What a pipeline is made of, by content: the same in every run. */
struct PipelineKey {
    uint64_t input, pixel, geometry, blend, raster, depth;
    uint32_t topology, targets, samples, stencil;
    VkFormat formats[8], depth_format;
};

/* The same with the state itself: a pipeline to note, and to make again. */
struct PipelineRecord {
    uint64_t hash;
    PipelineKey key;
    gfx::BlendDesc blend;
    gfx::RasterDesc raster;
    gfx::DepthDesc depth;
};

/* The stand-in's pixel shader (Context::set_stand_in) as a pipeline library:
 * compiled by the driver once -- most of a second, as it is every combiner
 * setup at once -- and linked into each draw's own state in milliseconds,
 * where every stand-in pipeline had it compiled again. Its depth and stencil
 * state is dynamic, so the one serves them all (set_dynamic_depth). */
struct StandInLibrary {
    std::mutex lock;   /* held while it is made: the others wait for it */
    VkPipeline pipeline = VK_NULL_HANDLE;
    bool failed = false;
};
constexpr VkDynamicState kDynamicDepth[] = {
    VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
    VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
    VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
};

/* Everything a pipeline's creation points to, in one place that does not
 * move (made on the heap, never copied). */
struct PipelineBuild {
    uint64_t hash = 0;
    gfx::Ref<VInput> input;
    gfx::Ref<VShader> pixel, geometry;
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
    double seconds = 0;
    /* A stand-in's, made from the library; `library_only`: the library alone. */
    std::shared_ptr<StandInLibrary> library;
    bool library_only = false, dynamic_depth = false;

    /* The fragment shader part, for any state. */
    bool have_library()
    {
        std::lock_guard<std::mutex> hold(library->lock);
        if (library->pipeline || library->failed) return library->pipeline != VK_NULL_HANDLE;
        VkPipelineShaderStageCreateInfo fragment = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        fragment.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        fragment.module = pixel->code.module;
        fragment.pName = pixel->code.entry.c_str();
        VkPipelineRenderingCreateInfo views = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        VkGraphicsPipelineLibraryCreateInfoEXT part = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT, &views};
        part.flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT;
        VkPipelineDepthStencilStateCreateInfo any = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        VkPipelineDynamicStateCreateInfo states = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        states.dynamicStateCount = (uint32_t)std::size(kDynamicDepth);
        states.pDynamicStates = kDynamicDepth;
        VkGraphicsPipelineCreateInfo create = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &part};
        create.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
        create.stageCount = 1;
        create.pStages = &fragment;
        create.pDepthStencilState = &any;
        create.pDynamicState = &states;
        create.layout = info.layout;
        auto started = std::chrono::steady_clock::now();
        VkResult r = vkCreateGraphicsPipelines(device, cache, 1, &create, nullptr, &library->pipeline);
        if (r != VK_SUCCESS) { library->pipeline = VK_NULL_HANDLE; library->failed = true; }
        std::fprintf(stderr, "[VULKAN] pipeline library for stand-ins: %s, %.0f ms\n", ResultName(r),
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
        return r == VK_SUCCESS;
    }

    /* This one's other parts, and the library. */
    VkResult link()
    {
        VkPipelineLibraryCreateInfoKHR libraries = {VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, &rendering};
        libraries.libraryCount = 1;
        libraries.pLibraries = &library->pipeline;
        VkGraphicsPipelineLibraryCreateInfoEXT parts = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT, &libraries};
        parts.flags = VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT |
                      VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT |
                      VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;
        VkDynamicState all[std::size(dynamics) + std::size(kDynamicDepth)];
        uint32_t count = 0;
        for (uint32_t i = 0; i < dynamic.dynamicStateCount; i++)
            if (dynamics[i] != VK_DYNAMIC_STATE_STENCIL_REFERENCE) all[count++] = dynamics[i];
        for (VkDynamicState state : kDynamicDepth) all[count++] = state;
        VkPipelineDynamicStateCreateInfo states = dynamic;
        states.dynamicStateCount = count;
        states.pDynamicStates = all;
        VkGraphicsPipelineCreateInfo create = info;
        create.pNext = &parts;
        create.pDynamicState = &states;
        create.stageCount = 0;   /* the fragment stage is last (pipeline_build), and the library's */
        while (create.stageCount < stage_count && stages[create.stageCount].stage != VK_SHADER_STAGE_FRAGMENT_BIT) create.stageCount++;
        return vkCreateGraphicsPipelines(device, cache, 1, &create, nullptr, &made);
    }

    VkResult make()
    {
        if (library_only) { have_library(); return result; }
        bool parts = library && have_library();   /* made at the first use, unless its own job is */
        auto started = std::chrono::steady_clock::now();
        if (parts && link() == VK_SUCCESS) dynamic_depth = true;
        else result = vkCreateGraphicsPipelines(device, cache, 1, &info, nullptr, &made);
        if (result != VK_SUCCESS) made = VK_NULL_HANDLE;
        seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        return result;
    }
};

gfx::PipelineThreads<PipelineBuild> &pipeline_threads()
{
    static auto *threads = new gfx::PipelineThreads<PipelineBuild>();   /* never destroyed: its threads outlive exit */
    return *threads;
}

void report_pipeline_failure(VkResult result, uint64_t input, uint64_t pixel)
{
    static int reported;
    if (reported++ < 20)
        std::fprintf(stderr, "[VULKAN] pipeline failed: %s (input %llu, pixel %llu)\n", ResultName(result),
                     (unsigned long long)input, (unsigned long long)pixel);
}

/* ---- the context --------------------------------------------------------- */

class VContext final : public gfx::Context {
public:
    VContext(Engine &engine, VkPipelineLayout graphics, VkPipelineLayout compute)
        : engine_(engine), graphics_layout_(graphics), compute_layout_(compute)
    {
        engine_.on_end = on_end;
        engine_.on_begin = on_begin;
        engine_.callback_arg = this;
        on_begin(this);
    }

    /* ---- binding ---- */

    void set_targets(gfx::Texture *color, gfx::Texture *depth) override { set_targets(&color, color ? 1 : 0, depth); }

    void set_targets(gfx::Texture *const *colors, uint32_t count, gfx::Texture *depth) override
    {
        count = std::min<uint32_t>(count, 8);
        bool same = count == target_count_ && depth == depth_.get();
        for (uint32_t i = 0; i < 8 && same; i++) same = targets_[i].get() == (i < count ? colors[i] : nullptr);
        if (same) return;
        for (uint32_t i = 0; i < 8; i++) targets_[i] = i < count ? of(colors[i]) : nullptr;
        target_count_ = count;
        depth_ = depth ? of(depth) : nullptr;
        /* A texture can not be read and written at once: one that becomes a
         * target is unbound, as Direct3D 11 does. */
        for (auto &texture : textures_)
            if (texture && bound_as_target(texture.get())) { texture = nullptr; views_dirty_ = true; }
        pipeline_dirty_ = targets_dirty_ = true;
    }

    void set_viewport(const gfx::Viewport &v) override
    {
        if (have_viewport_ && !std::memcmp(&v, &viewport_, sizeof v)) return;
        viewport_ = v;
        have_viewport_ = true;
        viewports_dirty_ = true;
    }

    void set_scissor(const gfx::Rect &r) override
    {
        if (!std::memcmp(&r, &scissor_, sizeof r)) return;
        scissor_ = r;
        viewports_dirty_ = true;
    }

    void set_input(gfx::VertexInput *input) override
    {
        if (input_.get() == input) return;
        input_ = static_cast<VInput *>(input);
        pipeline_dirty_ = true;
    }

    void set_shader(gfx::Stage stage, gfx::Shader *shader) override
    {
        VShader *s = static_cast<VShader *>(shader);
        gfx::Ref<VShader> &slot = stage == gfx::Stage::Pixel ? pixel_ : stage == gfx::Stage::Geometry ? geometry_ : compute_;
        if (slot.get() == s) return;
        slot = s;
        if (stage != gfx::Stage::Compute) pipeline_dirty_ = true;
    }

    void set_topology(gfx::Topology topology) override
    {
        if (topology == topology_) return;
        topology_ = topology;
        pipeline_dirty_ = true;
    }

    void set_blend(const gfx::BlendDesc &blend, const float factor[4]) override
    {
        gfx::StateKey key = blend_key(blend);
        if (key != blend_key_) { blend_key_ = key; blend_ = blend; blend_hash_ = hash_of(blend_key_); pipeline_dirty_ = true; }
        static const float ones[4] = {1, 1, 1, 1};
        const float *wanted = factor ? factor : ones;
        if (std::memcmp(wanted, blend_factor_, sizeof blend_factor_)) {
            std::memcpy(blend_factor_, wanted, sizeof blend_factor_);
            dynamic_dirty_ = true;
        }
    }

    void set_raster(const gfx::RasterDesc &raster) override
    {
        gfx::StateKey key = raster_key(raster);
        if (key != raster_key_) { raster_key_ = key; raster_hash_ = hash_of(raster_key_); pipeline_dirty_ = true; }
        if (raster.scissor != raster_.scissor) viewports_dirty_ = true;
        raster_ = raster;
    }

    void set_depth(const gfx::DepthDesc &depth, uint32_t reference) override
    {
        gfx::StateKey key = depth_key(depth);
        if (key != depth_key_) { depth_key_ = key; depth_state_ = depth; depth_hash_ = hash_of(depth_key_); pipeline_dirty_ = true; }
        if (reference != stencil_ref_) { stencil_ref_ = reference; dynamic_dirty_ = true; }
    }

    void set_textures(uint32_t first, uint32_t count, gfx::Texture *const *textures) override
    {
        for (uint32_t i = 0; i < count && first + i < gfx::kTextureSlots; i++) {
            VTexture *texture = textures && textures[i] ? of(textures[i]) : nullptr;
            if (textures_[first + i].get() == texture) continue;
            if (texture && bound_as_target(texture)) texture = nullptr;   /* a target now: not readable */
            if (textures_[first + i].get() != texture) { textures_[first + i] = texture; views_dirty_ = true; }
        }
    }

    void set_samplers(uint32_t first, uint32_t count, gfx::Sampler *const *samplers) override
    {
        for (uint32_t i = 0; i < count && first + i < 4; i++) {
            VSampler *sampler = samplers && samplers[i] ? static_cast<VSampler *>(samplers[i]) : nullptr;
            if (samplers_[first + i].get() != sampler) { samplers_[first + i] = sampler; samplers_dirty_ = true; }
        }
    }

    void set_constants(uint32_t stages, uint32_t slot, gfx::Buffer *buffer) override
    {
        for (ConstantSlot *s : slots_of(stages, slot)) {
            s->buffer = buffer ? of(buffer) : nullptr;
            s->direct = VK_NULL_HANDLE;
        }
    }

    void set_constants(uint32_t stages, uint32_t slot, const gfx::Upload &upload) override
    {
        gfx::Upload memory = current(upload);
        for (ConstantSlot *s : slots_of(stages, slot)) {
            s->buffer = nullptr;
            s->direct = (VkBuffer)memory.buffer;
            s->direct_offset = memory.offset;
            s->direct_size = memory.size;
        }
    }

    void set_vertices(gfx::Buffer *buffer, uint32_t stride, uint32_t offset) override
    {
        vertex_buffer_ = buffer ? of(buffer) : nullptr;
        vertex_stride_ = stride;
        vertex_offset_ = offset;
        direct_vertices_ = false;
    }

    void set_indices(gfx::Buffer *buffer, uint32_t offset) override
    {
        index_buffer_ = buffer ? of(buffer) : nullptr;
        index_offset_ = offset;
        direct_indices_ = false;
    }

    void set_geometry(const gfx::Upload &upload, uint32_t stride, uint32_t index_offset) override
    {
        gfx::Upload memory = current(upload);
        vertex_buffer_ = nullptr;
        index_buffer_ = nullptr;
        direct_vertices_ = true;
        direct_buffer_ = (VkBuffer)memory.buffer;
        direct_vertex_offset_ = memory.offset;
        direct_stride_ = stride;
        direct_indices_ = index_offset != UINT32_MAX && index_offset < memory.size;
        direct_index_offset_ = memory.offset + (direct_indices_ ? index_offset : 0);
    }

    /* ---- work ---- */

    void draw(uint32_t vertices, uint32_t first) override
    {
        if (prepare_draw()) {
            start_timer();
            uint32_t slot;
            bool counted = start_occlusion(slot);
            vkCmdDraw(engine_.cmd(), vertices, 1, first, 0);
            if (counted) stop_occlusion(slot);
        }
    }

    void draw_indexed(uint32_t indices, uint32_t first, int32_t base_vertex) override
    {
        if ((index_buffer_ || direct_indices_) && prepare_draw()) {
            start_timer();
            uint32_t slot;
            bool counted = start_occlusion(slot);
            vkCmdDrawIndexed(engine_.cmd(), indices, 1, first, base_vertex, 0);
            if (counted) stop_occlusion(slot);
        }
    }

    void set_storage(gfx::Buffer *buffer) override { storage_ = buffer ? of(buffer) : nullptr; }

    void dispatch(uint32_t x, uint32_t y, uint32_t z) override
    {
        VShader *shader = compute_.get();
        if (!shader || !shader->code.module) return;
        VModule &code = shader->code;
        if (!code.compute) {
            VkComputePipelineCreateInfo info = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
            info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            info.stage.module = code.module;
            info.stage.pName = code.entry.c_str();
            info.layout = compute_layout_;
            if (vkCreateComputePipelines(engine_.device, engine_.pipeline_cache, 1, &info, nullptr, &code.compute) !=
                    VK_SUCCESS) {
                code.compute = VK_NULL_HANDLE;
                return;
            }
        }
        end_rendering();
        if (storage_) transition(&storage_->data, kStorage);
        for (auto &slot : compute_constants_)
            if (slot.buffer) transition(&slot.buffer->data, kRead);
        flush_barriers();
        VkCommandBuffer cmd = engine_.cmd();
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, code.compute);
        VkDescriptorBufferInfo buffers[3] = {constants_info(compute_constants_[0]), constants_info(compute_constants_[1]),
                                             {engine_.zero_buffer, 0, 16}};
        if (storage_) {
            VkDeviceSize base = 0;
            VkBuffer handle = storage_->handle(base);
            buffers[2] = {handle, base, VK_WHOLE_SIZE};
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
        vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, compute_layout_, 0, 2, writes);
        vkCmdDispatch(cmd, x, y, z);
        bound_pipeline_ = VK_NULL_HANDLE;   /* compute's binding point is apart, but be plain about it */
        pushed_valid_ = false;
    }

    void clear_color(gfx::Texture *target, const float rgba[4]) override
    {
        VTexture *t = target ? of(target) : nullptr;
        if (!t || !t->rtv || !t->data.image) return;
        /* One of the targets being drawn to: cleared where it is. */
        if (rendering_ && !targets_dirty_)
            for (uint32_t i = 0; i < target_count_; i++)
                if (render_views_[i] == t->rtv) {
                    VkClearAttachment clear = {VK_IMAGE_ASPECT_COLOR_BIT, i};
                    std::memcpy(clear.clearValue.color.float32, rgba, sizeof(float) * 4);
                    VkClearRect rect = {{{0, 0}, render_extent_}, 0, 1};
                    vkCmdClearAttachments(engine_.cmd(), 1, &clear, 1, &rect);
                    return;
                }
        transition(&t->data, kCopyTarget);
        end_rendering();
        flush_barriers();
        VkClearColorValue value;
        std::memcpy(value.float32, rgba, sizeof(float) * 4);
        VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(engine_.cmd(), t->data.image, VK_IMAGE_LAYOUT_GENERAL, &value, 1, &range);
    }

    void clear_depth(gfx::Texture *target, uint32_t flags, float depth, uint8_t stencil) override
    {
        VTexture *t = target ? of(target) : nullptr;
        if (!t || !t->dsv) return;
        VkImageAspectFlags aspects = 0;
        if (flags & gfx::ClearDepth) aspects |= VK_IMAGE_ASPECT_DEPTH_BIT;
        if ((flags & gfx::ClearStencil) && t->stencil) aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
        if (!aspects) return;
        if (rendering_ && !targets_dirty_ && render_depth_ == t->dsv) {
            VkClearAttachment clear = {aspects, 0};
            clear.clearValue.depthStencil = {depth, stencil};
            VkClearRect rect = {{{0, 0}, render_extent_}, 0, 1};
            vkCmdClearAttachments(engine_.cmd(), 1, &clear, 1, &rect);
            return;
        }
        transition(&t->data, kCopyTarget);
        end_rendering();
        flush_barriers();
        VkClearDepthStencilValue value = {depth, stencil};
        VkImageSubresourceRange range = {aspects, 0, 1, 0, 1};
        vkCmdClearDepthStencilImage(engine_.cmd(), t->data.image, VK_IMAGE_LAYOUT_GENERAL, &value, 1, &range);
    }

    void copy(gfx::Texture *destination, gfx::Texture *source) override
    {
        VTexture *t = of(destination), *f = of(source);
        if (!t || !f) return;
        begin_copy(&t->data, &f->data);
        for (uint32_t s = 0; s < std::min(t->data.subresources, f->data.subresources); s++)
            copy_region(&t->data, s, 0, 0, 0, &f->data, s, nullptr);
        end_copy(&t->data, &f->data);
    }

    void copy(gfx::Buffer *destination, gfx::Buffer *source) override
    {
        VBuffer *t = of(destination), *f = of(source);
        if (!t || !f) return;
        begin_copy(&t->data, &f->data);
        copy_region(&t->data, 0, 0, 0, 0, &f->data, 0, nullptr);
        end_copy(&t->data, &f->data);
    }

    void copy_region(gfx::Texture *destination, uint32_t x, uint32_t y, uint32_t z, gfx::Texture *source,
                     const gfx::Box *box) override
    {
        VTexture *t = of(destination), *f = of(source);
        if (!t || !f) return;
        begin_copy(&t->data, &f->data);
        copy_region(&t->data, 0, x, y, z, &f->data, 0, box);
        end_copy(&t->data, &f->data);
    }

    void resolve(gfx::Texture *destination, gfx::Texture *source) override
    {
        VTexture *t = of(destination), *f = of(source);
        if (!t || !f || !t->data.image || !f->data.image) return;
        transition(&t->data, kCopyTarget);
        transition(&f->data, kCopySource);
        end_rendering();
        flush_barriers();
        VkImageResolve region = {};
        region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.extent = {std::min(t->data.width, f->data.width), std::min(t->data.height, f->data.height), 1};
        vkCmdResolveImage(engine_.cmd(), f->data.image, VK_IMAGE_LAYOUT_GENERAL, t->data.image, VK_IMAGE_LAYOUT_GENERAL,
                          1, &region);
    }

    void update(gfx::Texture *texture, uint32_t sub, const gfx::Box *box, const void *bytes, uint32_t row_pitch,
                uint32_t depth_pitch) override
    {
        VTexture *texture_of = of(texture);
        if (!texture_of || !bytes || texture_of->data.staging || !texture_of->data.image) return;
        ResourceData *t = &texture_of->data;
        UINT mip = t->three_d ? sub : sub % t->mips, layer = t->three_d ? 0 : sub / t->mips;
        UINT width = std::max(t->width >> mip, 1u), height = std::max(t->height >> mip, 1u);
        UINT depth = t->three_d ? std::max(t->depth >> mip, 1u) : 1;
        UINT left = 0, top = 0, front = 0;
        if (box) {
            left = box->left; top = box->top; front = box->front;
            width = box->right - box->left; height = box->bottom - box->top; depth = box->back - box->front;
        }
        UINT block = t->format.block, texel = t->format.bytes;
        UINT columns = (width + block - 1) / block, rows = (height + block - 1) / block;
        UINT row_bytes = columns * texel, pitch = (row_bytes + 255) & ~255u;
        Upload up = engine_.Allocate((VkDeviceSize)pitch * rows * depth, 512);
        if (!up.cpu) return;
        for (UINT zz = 0; zz < depth; zz++)
            for (UINT r = 0; r < rows; r++)
                std::memcpy(up.cpu + ((VkDeviceSize)zz * rows + r) * pitch,
                            (const uint8_t *)bytes + (VkDeviceSize)zz * depth_pitch + (VkDeviceSize)r * row_pitch, row_bytes);
        transition(t, kCopyTarget);
        end_rendering();
        flush_barriers();
        VkBufferImageCopy region = {};
        region.bufferOffset = up.offset;
        region.bufferRowLength = pitch / texel * block;
        region.bufferImageHeight = rows * block;
        region.imageSubresource = {(VkImageAspectFlags)(t->format.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT),
                                   mip, layer, 1};
        region.imageOffset = {(int32_t)left, (int32_t)top, (int32_t)front};
        region.imageExtent = {width, height, depth};
        vkCmdCopyBufferToImage(engine_.cmd(), up.buffer, t->image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    }

    void update(gfx::Buffer *buffer, const void *bytes, uint32_t size) override
    {
        VBuffer *b = of(buffer);
        if (!b || !bytes) return;
        ResourceData *t = &b->data;
        VkDeviceSize length = std::min<VkDeviceSize>(size ? size : b->desc().bytes, t->bytes);
        if (t->staging) { std::memcpy(t->staging_memory.cpu, bytes, (size_t)length); return; }
        Upload up = engine_.Allocate(length);
        if (!up.cpu) return;
        std::memcpy(up.cpu, bytes, (size_t)length);
        transition(t, kCopyTarget);
        end_rendering();
        flush_barriers();
        VkDeviceSize offset = 0;
        VkBuffer target = b->handle(offset);
        VkBufferCopy region = {up.offset, offset, length};
        vkCmdCopyBuffer(engine_.cmd(), up.buffer, target, 1, &region);
    }

    bool map(gfx::Texture *texture, gfx::MapMode mode, gfx::Mapped &out) override
    {
        VTexture *t = of(texture);
        if (!t) return false;
        ResourceData *data = &t->data;
        if (mode == gfx::MapMode::Discard) {
            if (!data->dynamic_texture || data->footprints.empty()) return false;
            data->current = engine_.Allocate(data->footprint_total, 512);
            if (!data->current.cpu) return false;
            out.data = data->current.cpu + data->footprints[0].offset;
            out.row_pitch = data->footprints[0].pitch;
            out.depth_pitch = out.row_pitch * data->footprints[0].rows;
            return true;
        }
        if (!data->staging) return false;
        wait_copies(data);
        uint8_t *mapped = data->staging_memory.cpu;
        if (data->planes == 2) {
            uint8_t *packed = data->packed.data() + data->packed_offset[0];
            ConvertPlanes(data->dxgi, data->float_depth, mapped, data->footprints[0], data->footprints[data->subresources],
                          packed, data->packed_pitch[0], true);
            data->packed_dirty[0] = mode != gfx::MapMode::Read;
            out.data = packed;
            out.row_pitch = data->packed_pitch[0];
            out.depth_pitch = out.row_pitch * data->footprints[0].rows;
            return true;
        }
        out.data = mapped + data->footprints[0].offset;
        out.row_pitch = data->footprints[0].pitch;
        out.depth_pitch = out.row_pitch * data->footprints[0].rows;
        return true;
    }

    bool map(gfx::Buffer *buffer, gfx::MapMode, gfx::Mapped &out) override
    {
        VBuffer *b = of(buffer);
        if (!b || !b->data.staging) return false;
        wait_copies(&b->data);
        out.data = b->data.staging_memory.cpu;
        out.row_pitch = out.depth_pitch = (uint32_t)b->data.bytes;
        return true;
    }

    void unmap(gfx::Texture *texture) override
    {
        VTexture *t = of(texture);
        if (!t) return;
        ResourceData *data = &t->data;
        if (data->staging && data->planes == 2 && data->packed_dirty[0]) {
            ConvertPlanes(data->dxgi, data->float_depth, data->staging_memory.cpu, data->footprints[0],
                          data->footprints[data->subresources], data->packed.data() + data->packed_offset[0],
                          data->packed_pitch[0], false);
            data->packed_dirty[0] = false;
            return;
        }
        if (!data->dynamic_texture || !data->current.cpu || data->footprints.empty()) return;
        transition(data, kCopyTarget);
        end_rendering();
        flush_barriers();
        const Footprint &fp = data->footprints[0];
        VkBufferImageCopy region = {};
        region.bufferOffset = data->current.offset + fp.offset;
        region.bufferRowLength = fp.pitch / fp.texel_bytes * data->format.block;
        region.bufferImageHeight = fp.rows * data->format.block;
        region.imageSubresource = {fp.aspect, fp.mip, fp.layer, 1};
        region.imageExtent = {fp.width, fp.height, fp.depth};
        vkCmdCopyBufferToImage(engine_.cmd(), data->current.buffer, data->image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
        data->current = {};
    }

    void unmap(gfx::Buffer *) override {}

    gfx::Upload upload(gfx::UploadKind kind, uint32_t bytes, uint32_t alignment) override
    {
        gfx::Upload memory;
        if (!bytes || bytes > engine_.ring_size() / 8) return memory;   /* the ring's own buffer, which binds as anything */
        VkDeviceSize align = std::max<VkDeviceSize>(alignment, kind == gfx::UploadKind::Constants
                                                                   ? std::max<VkDeviceSize>(engine_.properties.limits.minUniformBufferOffsetAlignment, 16)
                                                                   : 16);
        Upload up = engine_.Allocate(bytes, align);
        if (!up.cpu) return memory;
        memory.cpu = up.cpu;
        memory.gpu = up.offset;
        memory.buffer = (void *)up.buffer;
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

    uint64_t serial(gfx::UploadKind) const override { return engine_.pending(); }

    void flush() override { engine_.Submit(); }
    uint64_t fence() override { return engine_.pending(); }
    bool fence_passed(uint64_t value) override { return engine_.completed() >= value; }
    void wait(uint64_t value) override { engine_.Wait(value); }

    /* GPU timers: two timestamps and pipeline statistics around one draw.
     * The renderer times single draws, so the queries start just before the
     * next draw is recorded (inside its rendering instance, where a
     * statistics query must begin and end); a timer whose draw was skipped
     * (its pipeline still being made) reads as disjoint. Queries are reset
     * from the CPU once read. */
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
        case gfx::OcclusionSlots::Answer::Waiting: return false;
        case gfx::OcclusionSlots::Answer::Unknown: return true;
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

    /* Inside the draw's rendering instance, where the query must also end. */
    bool start_occlusion(uint32_t &slot)
    {
        if (!occlusion_slots_.take(slot)) return false;
        vkCmdBeginQuery(engine_.cmd(), occlusion_pool_, slot, engine_.occlusion_precise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
        return true;
    }

    void stop_occlusion(uint32_t slot)
    {
        vkCmdEndQuery(engine_.cmd(), occlusion_pool_, slot);
        occlusion_slots_.recorded(slot, engine_.pending());
    }

    bool read_occlusion(uint32_t slot, uint64_t &samples)
    {
        uint64_t counted = 0;
        VkResult result = vkGetQueryPoolResults(engine_.device, occlusion_pool_, slot, 1, sizeof counted, &counted,
                                                sizeof counted, VK_QUERY_RESULT_64_BIT);
        if (result == VK_NOT_READY) return false;
        if (result == VK_SUCCESS) samples = counted;
        return true;
    }

    void release_occlusion(uint32_t id)
    {
        uint64_t serial;
        if (occlusion_slots_.counted(id, serial)) vkResetQueryPool(engine_.device, occlusion_pool_, id - 1, 1);
        occlusion_slots_.release(id);
    }

    bool occlusion_ready()
    {
        if (occlusion_pool_) return true;
        if (occlusion_failed_) return false;
        occlusion_failed_ = true;
        if (!engine_.host_query_reset) return false;
        VkQueryPoolCreateInfo info = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        info.queryType = VK_QUERY_TYPE_OCCLUSION;
        info.queryCount = gfx::OcclusionSlots::kSlots;
        if (vkCreateQueryPool(engine_.device, &info, nullptr, &occlusion_pool_) != VK_SUCCESS) {
            occlusion_pool_ = VK_NULL_HANDLE;
            return false;
        }
        vkResetQueryPool(engine_.device, occlusion_pool_, 0, info.queryCount);
        return true;
    }

    ~VContext()
    {
        Engine *e = &engine_;
        VkQueryPool pools[3] = {timestamp_pool_, statistics_pool_, occlusion_pool_};
        for (VkQueryPool pool : pools)
            if (pool) e->Retire([e, pool] { vkDestroyQueryPool(e->device, pool, nullptr); });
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
        VkCommandBuffer cmd = engine_.cmd();
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, timestamp_pool_, slot * 2);
        if (statistics_pool_) vkCmdBeginQuery(cmd, statistics_pool_, slot, 0);
    }

    void end_queries(uint32_t slot)
    {
        VkCommandBuffer cmd = engine_.cmd();
        if (statistics_pool_) vkCmdEndQuery(cmd, statistics_pool_, slot);
        vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, timestamp_pool_, slot * 2 + 1);
    }

    bool read_queries(uint32_t slot, TimerResult &result)
    {
        uint64_t stamps[2] = {}, statistics[3] = {};
        if (vkGetQueryPoolResults(engine_.device, timestamp_pool_, slot * 2, 2, sizeof stamps, stamps, sizeof stamps[0],
                                  VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
            return false;
        if (statistics_pool_ &&
                vkGetQueryPoolResults(engine_.device, statistics_pool_, slot, 1, sizeof statistics, statistics,
                                      sizeof statistics, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
            return false;
        uint32_t bits = engine_.timestamp_bits;
        uint64_t mask = bits >= 64 ? ~0ull : (1ull << bits) - 1;
        result.seconds = (double)((stamps[1] - stamps[0]) & mask) * engine_.properties.limits.timestampPeriod * 1e-9;
        result.vertices = statistics[0];   /* in the order of the bits asked for */
        result.primitives = statistics[1];
        result.pixels = statistics[2];
        return true;
    }

    /* Read (or never begun), so the GPU is done with them: reset for reuse. */
    void release_queries(uint32_t slot)
    {
        vkResetQueryPool(engine_.device, timestamp_pool_, slot * 2, 2);
        if (statistics_pool_) vkResetQueryPool(engine_.device, statistics_pool_, slot, 1);
    }

    /* The query pools, made at the first timer (none without timestamps on
     * the queue or resetting from the CPU). */
    bool timers_ready()
    {
        if (timers_failed_) return false;
        if (timestamp_pool_) return true;
        timers_failed_ = true;
        if (!engine_.timestamp_bits || !engine_.host_query_reset) return false;
        VkQueryPoolCreateInfo info = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        info.queryType = VK_QUERY_TYPE_TIMESTAMP;
        info.queryCount = kTimers * 2;
        if (vkCreateQueryPool(engine_.device, &info, nullptr, &timestamp_pool_) != VK_SUCCESS) {
            timestamp_pool_ = VK_NULL_HANDLE;
            return false;
        }
        vkResetQueryPool(engine_.device, timestamp_pool_, 0, kTimers * 2);
        if (engine_.pipeline_statistics) {
            info.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
            info.queryCount = kTimers;
            info.pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT |
                                      VK_QUERY_PIPELINE_STATISTIC_GEOMETRY_SHADER_INVOCATIONS_BIT |
                                      VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT;
            if (vkCreateQueryPool(engine_.device, &info, nullptr, &statistics_pool_) == VK_SUCCESS)
                vkResetQueryPool(engine_.device, statistics_pool_, 0, kTimers);
            else
                statistics_pool_ = VK_NULL_HANDLE;
        }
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

    void transition(ResourceData *data, Use use)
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

    void flush_barriers()
    {
        if (!src_stages_ && !dst_stages_) return;
        end_rendering();
        VkMemoryBarrier2 barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, src_stages_, src_access_, dst_stages_,
                                    dst_access_};
        VkDependencyInfo dependency = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dependency.memoryBarrierCount = 1;
        dependency.pMemoryBarriers = &barrier;
        vkCmdPipelineBarrier2(engine_.cmd(), &dependency);
        counts.barriers++;
        src_stages_ = dst_stages_ = 0;
        src_access_ = dst_access_ = 0;
    }

    void end_rendering()
    {
        if (!rendering_) return;
        vkCmdEndRendering(engine_.cmd());
        rendering_ = false;
    }

    /* Someone else recorded in the command buffer (DLSS): everything bound
     * again before the next draw. */
    void restore() { on_begin(this); }

    /* A texture going away that may be bound (a swap chain's images). */
    void forget(gfx::Texture *texture)
    {
        for (auto &target : targets_) if (target.get() == texture) { target = nullptr; targets_dirty_ = pipeline_dirty_ = true; }
        if (depth_.get() == texture) { depth_ = nullptr; targets_dirty_ = pipeline_dirty_ = true; }
        for (auto &bound : textures_) if (bound.get() == texture) { bound = nullptr; views_dirty_ = true; }
    }

    void background(bool on) { background_ = on; }
    bool left_out() const override { return left_out_; }
    void set_stand_in(gfx::Shader *shader) override
    {
        if (stand_in_.get() == shader) return;
        stand_in_ = static_cast<VShader *>(shader);
        if (!shader || library_ || !engine_.pipeline_library || !stand_in_->code.module || !gfx::stand_ins_made()) return;
        /* The generic shader is made once and for good, so is its library: now, before a draw needs it. */
        library_ = std::make_shared<StandInLibrary>();
        std::unique_ptr<PipelineBuild> b(new PipelineBuild());
        b->hash = own_hash(HashBytes("stand-in library", 16));
        b->device = engine_.device;
        b->cache = engine_.pipeline_cache;
        b->pixel = stand_in_;
        b->info.layout = graphics_layout_;
        b->library = library_;
        b->library_only = true;
        pipeline_threads().add(std::move(b), gfx::PipelineTurn::StandIn);
    }
    /* Those earlier runs used, made ahead: before any shader is created. */
    void open_notes()
    {
        notes_.open(nv2a_shader_cache_directory(), L"vulkan", "VULKAN",
                    [this](const PipelineRecord &r, const gfx::Ref<VInput> &input, const gfx::Ref<VShader> &pixel,
                           const gfx::Ref<VShader> &geometry) { pipeline_threads().add(pipeline_build(r, input, pixel, geometry), gfx::PipelineTurn::Ahead); });
    }
    template <class Object> void arrived(const gfx::Ref<Object> &object) { notes_.arrived(object->code.content, object); }
    size_t pipeline_count() const { return pipelines_.size(); }

    struct Counts {
        uint64_t draws, skipped_state, pipeline_lookups, pushes, barriers, upload_copies;
        uint64_t pipelines_made, draws_waited;
        double pipeline_seconds, pipeline_longest;
    } counts = {};

private:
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
    VkQueryPool timestamp_pool_ = VK_NULL_HANDLE, statistics_pool_ = VK_NULL_HANDLE;
    std::vector<Timer> timers_;
    std::vector<Query> queries_;
    std::vector<uint32_t> free_timers_, free_queries_, armed_;
    bool timers_failed_ = false;
    VkQueryPool occlusion_pool_ = VK_NULL_HANDLE;
    gfx::OcclusionSlots occlusion_slots_;
    gfx::OcclusionRetired occlusion_retired_;
    bool occlusion_failed_ = false;

    struct ConstantSlot {
        gfx::Ref<VBuffer> buffer;
        VkBuffer direct = VK_NULL_HANDLE;
        VkDeviceSize direct_offset = 0, direct_size = 0;
    };

    static void on_end(void *self)
    {
        VContext *c = (VContext *)self;
        c->end_rendering();
        c->flush_barriers();
    }

    static void on_begin(void *self)
    {
        VContext *c = (VContext *)self;
        c->rendering_ = false;
        c->targets_dirty_ = c->viewports_dirty_ = c->dynamic_dirty_ = true;
        c->bound_pipeline_ = VK_NULL_HANDLE;
        c->pushed_valid_ = false;
        c->sent_ = {};   /* all of it: a draw without buffers sends none, and is valid after */
    }

    void begin_copy(ResourceData *t, ResourceData *f)
    {
        transition(t, kCopyTarget);
        transition(f, kCopySource);
        end_rendering();
        flush_barriers();
    }

    void end_copy(ResourceData *t, ResourceData *f)
    {
        if (t->staging) t->copy_value = engine_.pending();
        if (f->staging) f->copy_value = engine_.pending();
    }

    /* Until the GPU is done with the copies into or out of a staging resource. */
    void wait_copies(ResourceData *data)
    {
        if (data->copy_value > engine_.completed()) engine_.Wait(data->copy_value);
    }

    /* Upload memory of a command buffer submitted since: its bytes into this
     * one's (a slow read of write-combined memory, but rare). */
    gfx::Upload current(const gfx::Upload &memory)
    {
        if (memory.serial == engine_.pending() || !memory.cpu) return memory;
        Upload up = engine_.Allocate(memory.size, 256);
        if (!up.cpu) return memory;
        std::memcpy(up.cpu, memory.cpu, memory.size);
        counts.upload_copies++;
        gfx::Upload moved = memory;
        moved.cpu = up.cpu;
        moved.gpu = up.offset;
        moved.buffer = (void *)up.buffer;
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
        if ((stages & gfx::VertexStage) && slot < 3) slots.at[slots.count++] = &vertex_constants_[slot];
        if ((stages & gfx::PixelStage) && slot < 3) slots.at[slots.count++] = &pixel_constants_[slot];
        if ((stages & gfx::GeometryStage) && slot < 1) slots.at[slots.count++] = &geometry_constants_[slot];
        if ((stages & gfx::ComputeStage) && slot < 2) slots.at[slots.count++] = &compute_constants_[slot];
        return slots;
    }

    VkDescriptorBufferInfo constants_info(const ConstantSlot &slot)
    {
        VkDeviceSize limit = engine_.properties.limits.maxUniformBufferRange;
        if (slot.direct) return {slot.direct, slot.direct_offset, std::min(slot.direct_size, limit)};
        VBuffer *buffer = slot.buffer.get();
        if (!buffer) return {engine_.zero_buffer, 0, 65536};
        VkDeviceSize base = 0;
        VkBuffer handle = buffer->handle(base);
        if (!handle) return {engine_.zero_buffer, 0, 65536};
        return {handle, base, std::min(buffer->data.bytes, limit)};
    }

    bool bound_as_target(VTexture *texture) const
    {
        for (uint32_t i = 0; i < target_count_; i++) if (targets_[i].get() == texture) return true;
        return depth_.get() == texture;
    }

    static VkBuffer buffer_of(ResourceData *d, VkDeviceSize &offset)
    {
        offset = 0;
        if (d->dynamic || d->pooled) { offset = d->current.offset; return d->current.buffer; }
        return d->staging ? d->staging_buffer : d->buffer;
    }

    /* One subresource (both planes of depth with stencil) from `f` to `t`,
     * `box` of it (null: all) to (x, y, z). */
    void copy_region(ResourceData *t, UINT to_sub, UINT x, UINT y, UINT z, ResourceData *f, UINT from_sub,
                     const gfx::Box *box)
    {
        VkCommandBuffer cmd = engine_.cmd();
        if (!t->is_image) {
            VkDeviceSize source_offset, target_offset;
            VkBuffer source = buffer_of(f, source_offset), target = buffer_of(t, target_offset);
            VkDeviceSize start = box ? box->left : 0, size = box ? box->right - box->left : std::min(t->bytes, f->bytes);
            VkBufferCopy region = {source_offset + start, target_offset + x, size};
            if (source && target && size) vkCmdCopyBuffer(cmd, source, target, 1, &region);
            return;
        }
        UINT planes = std::min(t->planes, f->planes);
        for (UINT plane = 0; plane < planes; plane++) {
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

    VkPrimitiveTopology topology_of() const
    {
        return topology_ == gfx::Topology::Points ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST
             : topology_ == gfx::Topology::Lines ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }

    /* A pipeline's description from its record and shaders. */
    std::unique_ptr<PipelineBuild> pipeline_build(const PipelineRecord &r, const gfx::Ref<VInput> &input,
                                                  const gfx::Ref<VShader> &pixel, const gfx::Ref<VShader> &geometry) const
    {
        const PipelineKey &key = r.key;
        std::unique_ptr<PipelineBuild> b(new PipelineBuild());
        b->hash = own_hash(r.hash);
        b->device = engine_.device;
        b->cache = engine_.pipeline_cache;
        b->input = input;
        b->pixel = pixel;
        b->geometry = geometry;
        auto stage = [&](VkShaderStageFlagBits kind, const VModule &code) {
            VkPipelineShaderStageCreateInfo &s = b->stages[b->stage_count++];
            s = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
            s.stage = kind;
            s.module = code.module;
            s.pName = code.entry.c_str();
        };
        stage(VK_SHADER_STAGE_VERTEX_BIT, input->code);
        if (geometry && geometry->code.module) stage(VK_SHADER_STAGE_GEOMETRY_BIT, geometry->code);
        if (pixel && pixel->code.module) stage(VK_SHADER_STAGE_FRAGMENT_BIT, pixel->code);
        if (!input->attributes.empty()) {
            b->attributes = input->attributes;
            b->binding = {0, 0, VK_VERTEX_INPUT_RATE_VERTEX};
            b->vertex_input.vertexBindingDescriptionCount = 1;
            b->vertex_input.pVertexBindingDescriptions = &b->binding;
            b->vertex_input.vertexAttributeDescriptionCount = (uint32_t)b->attributes.size();
            b->vertex_input.pVertexAttributeDescriptions = b->attributes.data();
        }
        b->assembly.topology = (VkPrimitiveTopology)key.topology;
        b->viewport.viewportCount = 1;
        b->viewport.scissorCount = 1;
        b->raster.depthClampEnable = !r.raster.depth_clip;
        b->raster.polygonMode = r.raster.wireframe ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
        b->raster.cullMode = (VkCullModeFlags)r.raster.cull;
        b->raster.frontFace = r.raster.front_counter_clockwise ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
        b->raster.depthBiasEnable = r.raster.depth_bias != 0 || r.raster.slope_scaled_depth_bias != 0.0f;
        b->raster.depthBiasConstantFactor = (float)r.raster.depth_bias;
        b->raster.depthBiasClamp = r.raster.depth_bias_clamp;
        b->raster.depthBiasSlopeFactor = r.raster.slope_scaled_depth_bias;
        b->raster.lineWidth = 1.0f;
        b->multisample.rasterizationSamples = (VkSampleCountFlagBits)key.samples;
        b->multisample.pSampleMask = &b->mask;
        b->multisample.alphaToCoverageEnable = r.blend.alpha_to_coverage;
        bool have_depth = key.depth_format != VK_FORMAT_UNDEFINED;
        b->depth.depthTestEnable = have_depth && r.depth.depth_enable;
        b->depth.depthWriteEnable = have_depth && r.depth.depth_enable && r.depth.depth_write;
        b->depth.depthCompareOp = compare_of(r.depth.depth_compare);
        b->depth.stencilTestEnable = have_depth && key.stencil && r.depth.stencil_enable;
        const gfx::StencilFace *faces[2] = {&r.depth.front, &r.depth.back};
        VkStencilOpState *to[2] = {&b->depth.front, &b->depth.back};
        for (int i = 0; i < 2; i++) {
            to[i]->failOp = stencil_of(faces[i]->fail);
            to[i]->depthFailOp = stencil_of(faces[i]->depth_fail);
            to[i]->passOp = stencil_of(faces[i]->pass);
            to[i]->compareOp = compare_of(faces[i]->compare);
            to[i]->compareMask = r.depth.stencil_read_mask;
            to[i]->writeMask = r.depth.stencil_write_mask;
        }
        for (uint32_t i = 0; i < key.targets; i++) {
            VkPipelineColorBlendAttachmentState &t = b->blends[i];
            t.blendEnable = r.blend.enable;
            t.srcColorBlendFactor = blend_of(r.blend.source);
            t.dstColorBlendFactor = blend_of(r.blend.destination);
            t.colorBlendOp = (VkBlendOp)r.blend.operation;
            t.srcAlphaBlendFactor = blend_of(r.blend.source_alpha);
            t.dstAlphaBlendFactor = blend_of(r.blend.destination_alpha);
            t.alphaBlendOp = (VkBlendOp)r.blend.operation_alpha;
            t.colorWriteMask = r.blend.write_mask & 15;
            b->colors[i] = key.formats[i];
        }
        b->blend.attachmentCount = key.targets;
        b->blend.pAttachments = b->blends;
        b->dynamic.dynamicStateCount = b->attributes.empty() ? 4 : 5;   /* no vertex buffer: no stride to set */
        b->dynamic.pDynamicStates = b->dynamics;
        b->rendering.colorAttachmentCount = key.targets;
        b->rendering.pColorAttachmentFormats = b->colors;
        b->rendering.depthAttachmentFormat = key.depth_format;
        b->rendering.stencilAttachmentFormat = key.stencil ? key.depth_format : VK_FORMAT_UNDEFINED;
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
        info.layout = graphics_layout_;
        if (library_ && pixel && stand_in_ == pixel) b->library = library_;
        return b;
    }

    /* The worker threads serve every device there is, each with its own. */
    uint64_t own_hash(uint64_t hash) const { return hash ^ (serial_ * 0x9E3779B97F4A7C15ull); }

    VkPipeline pipeline()
    {
        VInput *input = input_.get();
        if (!input || !input->code.module) return VK_NULL_HANDLE;
        PipelineKey key;
        std::memset(&key, 0, sizeof key);
        key.input = input->code.content;
        key.pixel = pixel_ ? pixel_->code.content : 0;
        key.geometry = geometry_ ? geometry_->code.content : 0;
        key.blend = blend_hash_; key.raster = raster_hash_; key.depth = depth_hash_;
        key.topology = (uint32_t)topology_of();
        key.samples = 1;
        for (uint32_t i = 0; i < target_count_; i++)
            if (targets_[i]) {
                key.formats[i] = targets_[i]->data.format.format;
                key.samples = targets_[i]->data.samples;
            }
        key.targets = target_count_;
        if (depth_) {
            key.depth_format = depth_->data.format.format;
            key.samples = depth_->data.samples;
            key.stencil = depth_->stencil;
        }
        const uint64_t content = HashBytes(&key, sizeof key), hash = own_hash(content);
        const uint64_t stand_in = stand_in_ ? stand_in_->code.content : 0;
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
            if (!one.noted && one.pipeline) { one.noted = true; if (!stands_in) notes_.note(record()); }
            dynamic_depth_ = one.dynamic_depth;
            return one.pipeline;
        };
        /* Any the threads have made, into the cache. */
        auto collect = [&] {
            std::vector<std::unique_ptr<PipelineBuild>> made;
            pipeline_threads().take(made);
            for (auto &job : made) {
                if (job->result != VK_SUCCESS) report_pipeline_failure(job->result, job->input ? job->input->code.content : 0,
                                                                       job->pixel ? job->pixel->code.content : 0);
                count_made(job->seconds);
                if (job->library_only) continue;
                if (!pipelines_.emplace(job->hash, MadePipeline{job->made, job->dynamic_depth}).second && job->made)   /* made here meanwhile */
                    vkDestroyPipeline(engine_.device, job->made, nullptr);
            }
        };
        /* One the driver would not make: the stand-in's for good, not a draw
         * left out for good. */
        auto settled = [&](MadePipeline &one) -> VkPipeline {
            const bool replaceable = background_ && stand_in && !stands_in && gfx::stand_ins_made();
            if (!replaceable || (one.pipeline && !gfx::pipelines_refused_for_test())) return use(one);
            if (!one.noted) { one.noted = true; gfx::report_replaced("VULKAN"); }
            PipelineRecord other = record();
            other.key.pixel = stand_in;
            other.hash = HashBytes(&other.key, sizeof other.key);
            auto drawn = pipelines_.find(own_hash(other.hash));
            if (drawn == pipelines_.end()) { collect(); drawn = pipelines_.find(own_hash(other.hash)); }
            if (drawn == pipelines_.end()) {
                if (!pipeline_threads().want(own_hash(other.hash)))
                    pipeline_threads().add(pipeline_build(other, input_, stand_in_, geometry_), gfx::PipelineTurn::Wanted);
                counts.draws_waited++;
            }
            standing_in_ = true;   /* looked for again at the next draw */
            if (drawn == pipelines_.end()) return VK_NULL_HANDLE;
            dynamic_depth_ = drawn->second.dynamic_depth;
            return drawn->second.pipeline;
        };
        auto found = pipelines_.find(hash);
        if (found != pipelines_.end()) return settled(found->second);
        collect();
        found = pipelines_.find(hash);
        if (found != pipelines_.end()) return settled(found->second);
        if (background_ && gfx::pipelines_in_background()) {
            if (stands_in && !gfx::stand_ins_made()) { counts.draws_waited++; return VK_NULL_HANDLE; }
            if (!pipeline_threads().want(hash)) pipeline_threads().add(pipeline_build(record(), input_, pixel_, geometry_),
                                                                        stands_in ? gfx::PipelineTurn::StandIn : gfx::PipelineTurn::Wanted);
            /* Meanwhile the stand-in's, which has drawn it until now. */
            if (stand_in && !stands_in) {
                PipelineKey other = key;
                other.pixel = stand_in;
                auto drawn = pipelines_.find(own_hash(HashBytes(&other, sizeof other)));
                if (drawn != pipelines_.end() && drawn->second.pipeline) {
                    standing_in_ = true;
                    dynamic_depth_ = drawn->second.dynamic_depth;
                    return drawn->second.pipeline;
                }
            }
            counts.draws_waited++;
            return VK_NULL_HANDLE;
        }
        /* Here and now (a pass of the renderer's own, which must not be
         * skipped: made again even when the threads have it in hand). */
        auto b = pipeline_build(record(), input_, pixel_, geometry_);
        if (b->make() != VK_SUCCESS) report_pipeline_failure(b->result, key.input, key.pixel);
        count_made(b->seconds);
        return use(pipelines_[hash] = MadePipeline{b->made, b->dynamic_depth});
    }

    /* What a stand-in's pipeline leaves to be set, as pipeline_build sets it
     * in the others: at each of its draws, as binding one of those (or a new
     * command buffer) forgets it, and there are few. */
    void set_dynamic_depth(VkCommandBuffer cmd)
    {
        const bool have = depth_ != nullptr, stencil = have && depth_->stencil && depth_state_.stencil_enable;
        vkCmdSetDepthTestEnable(cmd, have && depth_state_.depth_enable);
        vkCmdSetDepthWriteEnable(cmd, have && depth_state_.depth_enable && depth_state_.depth_write);
        vkCmdSetDepthCompareOp(cmd, compare_of(depth_state_.depth_compare));
        vkCmdSetStencilTestEnable(cmd, stencil);
        const gfx::StencilFace *faces[2] = {&depth_state_.front, &depth_state_.back};
        const VkStencilFaceFlagBits sides[2] = {VK_STENCIL_FACE_FRONT_BIT, VK_STENCIL_FACE_BACK_BIT};
        for (int i = 0; i < 2; i++)
            vkCmdSetStencilOp(cmd, sides[i], stencil_of(faces[i]->fail), stencil_of(faces[i]->pass),
                              stencil_of(faces[i]->depth_fail), compare_of(faces[i]->compare));
        vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, depth_state_.stencil_read_mask);
        vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, depth_state_.stencil_write_mask);
        vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, stencil_ref_);
    }

    void count_made(double seconds)
    {
        counts.pipelines_made++;
        counts.pipeline_seconds += seconds;
        counts.pipeline_longest = std::max(counts.pipeline_longest, seconds);
    }

    void begin_rendering()
    {
        end_rendering();
        VkRenderingAttachmentInfo colors[8] = {};
        uint32_t width = UINT_MAX, height = UINT_MAX;
        for (uint32_t i = 0; i < target_count_; i++) {
            VkRenderingAttachmentInfo &a = colors[i];
            a = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            a.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VTexture *t = targets_[i].get();
            render_views_[i] = t ? t->rtv : VK_NULL_HANDLE;
            a.imageView = render_views_[i];
            if (t) { width = std::min(width, t->data.width); height = std::min(height, t->data.height); }
        }
        for (uint32_t i = target_count_; i < 8; i++) render_views_[i] = VK_NULL_HANDLE;
        VkRenderingAttachmentInfo depth = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        VTexture *d = depth_.get();
        render_depth_ = d ? d->dsv : VK_NULL_HANDLE;
        if (d) {
            depth.imageView = d->dsv;
            depth.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            depth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            width = std::min(width, d->data.width);
            height = std::min(height, d->data.height);
        }
        if (width == UINT_MAX) width = height = 1;
        render_extent_ = {width, height};
        VkRenderingInfo info = {VK_STRUCTURE_TYPE_RENDERING_INFO};
        info.renderArea = {{0, 0}, render_extent_};
        info.layerCount = 1;
        info.colorAttachmentCount = target_count_;
        info.pColorAttachments = colors;
        info.pDepthAttachment = d ? &depth : nullptr;
        info.pStencilAttachment = d && d->stencil ? &depth : nullptr;
        vkCmdBeginRendering(engine_.cmd(), &info);
        rendering_ = true;
        targets_dirty_ = false;
    }

    void push_descriptors()
    {
        /* A buffer's place is found each draw. */
        VkDescriptorBufferInfo buffers[7];
        for (int i = 0; i < 3; i++) buffers[i] = constants_info(vertex_constants_[i]);
        for (int i = 0; i < 3; i++) buffers[3 + i] = constants_info(pixel_constants_[i]);
        buffers[6] = constants_info(geometry_constants_[0]);
        bool changed = !pushed_valid_ || views_dirty_ || samplers_dirty_;
        if (views_dirty_) {
            for (uint32_t i = 0; i < gfx::kTextureSlots; i++) {
                VTexture *t = textures_[i].get();
                images_[i] = {VK_NULL_HANDLE, t && t->srv ? t->srv : engine_.null_views[i], VK_IMAGE_LAYOUT_GENERAL};
            }
            views_dirty_ = false;
        }
        if (samplers_dirty_) {
            for (int i = 0; i < 4; i++) {
                VSampler *s = samplers_[i].get();
                sampler_infos_[i] = {s && s->sampler ? s->sampler : engine_.default_sampler, VK_NULL_HANDLE,
                                     VK_IMAGE_LAYOUT_UNDEFINED};
            }
            samplers_dirty_ = false;
        }
        if (!changed && !std::memcmp(buffers, pushed_buffers_, sizeof buffers)) return;
        VkWriteDescriptorSet writes[3] = {};
        for (auto &w : writes) w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[0].dstBinding = 0;
        writes[0].descriptorCount = 7;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        writes[0].pBufferInfo = buffers;
        writes[1].dstBinding = 7;
        writes[1].descriptorCount = gfx::kTextureSlots;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        writes[1].pImageInfo = images_;
        writes[2].dstBinding = 7 + gfx::kTextureSlots;
        writes[2].descriptorCount = 4;
        writes[2].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        writes[2].pImageInfo = sampler_infos_;
        vkCmdPushDescriptorSetKHR(engine_.cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, graphics_layout_, 0, 3, writes);
        counts.pushes++;
        std::memcpy(pushed_buffers_, buffers, sizeof buffers);
        pushed_valid_ = true;
    }

    bool prepare_draw()
    {
        bool targets_ready = depth_ ? depth_->dsv != VK_NULL_HANDLE : target_count_ != 0;
        for (uint32_t i = 0; i < target_count_; i++)
            if (targets_[i] && !targets_[i]->rtv) targets_ready = false;
        if (!have_viewport_ || viewport_.width <= 0 || viewport_.height <= 0 || !targets_ready) {
            counts.skipped_state++;
            return false;
        }
        for (uint32_t i = 0; i < target_count_; i++)
            if (targets_[i]) transition(&targets_[i]->data, kColor);
        if (depth_) transition(&depth_->data, kDepth);
        for (auto &texture : textures_) if (texture) transition(&texture->data, kRead);
        if (vertex_buffer_) transition(&vertex_buffer_->data, kRead);
        if (index_buffer_) transition(&index_buffer_->data, kRead);
        for (ConstantSlot *slots : {vertex_constants_, pixel_constants_})
            for (int i = 0; i < 3; i++) if (slots[i].buffer) transition(&slots[i].buffer->data, kRead);
        if (geometry_constants_[0].buffer) transition(&geometry_constants_[0].buffer->data, kRead);

        left_out_ = false;
        if (pipeline_dirty_ || !current_pipeline_) {
            counts.pipeline_lookups++;
            current_pipeline_ = pipeline();
            pipeline_dirty_ = standing_in_;   /* looked for again at the next draw */
        }
        VkPipeline state = current_pipeline_;
        if (!state) {
            pipeline_dirty_ = true;   /* a background one may be ready by the next draw */
            left_out_ = true;
            return false;
        }
        counts.draws++;
        flush_barriers();
        if (!rendering_ || targets_dirty_) begin_rendering();
        VkCommandBuffer cmd = engine_.cmd();
        if (state != bound_pipeline_) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, state);
            bound_pipeline_ = state;
        }
        if (viewports_dirty_) {
            /* Direct3D's y runs down: a viewport of negative height flips it. */
            VkViewport v = {viewport_.x, viewport_.y + viewport_.height, viewport_.width, -viewport_.height,
                            viewport_.min_depth, viewport_.max_depth};
            vkCmdSetViewport(cmd, 0, 1, &v);
            VkRect2D rect = {{0, 0}, {32768, 32768}};
            if (raster_.scissor) {
                int32_t left = std::max(scissor_.left, 0), top = std::max(scissor_.top, 0);
                int32_t right = std::max(scissor_.right, left), bottom = std::max(scissor_.bottom, top);
                rect = {{left, top}, {(uint32_t)(right - left), (uint32_t)(bottom - top)}};
            }
            vkCmdSetScissor(cmd, 0, 1, &rect);
            viewports_dirty_ = false;
        }
        if (dynamic_dirty_) {
            vkCmdSetBlendConstants(cmd, blend_factor_);
            vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, stencil_ref_);
            dynamic_dirty_ = false;
        }
        push_descriptors();
        if (dynamic_depth_) set_dynamic_depth(cmd);
        const bool fresh = !sent_.valid;
        VkBuffer vertices = VK_NULL_HANDLE;
        VkDeviceSize vertex_offset = 0, vertex_stride = 0;
        if (direct_vertices_) {
            vertices = direct_buffer_;
            vertex_offset = direct_vertex_offset_;
            vertex_stride = direct_stride_;
        } else if (vertex_buffer_) {
            vertices = vertex_buffer_->handle(vertex_offset);
            vertex_offset += vertex_offset_;
            vertex_stride = vertex_stride_;
        } else if (!input_->attributes.empty()) {
            vertices = engine_.zero_buffer;
        }
        if (vertices && !input_->attributes.empty() &&
                (fresh || vertices != sent_.vertices || vertex_offset != sent_.vertex_offset ||
                 vertex_stride != sent_.vertex_stride)) {
            vkCmdBindVertexBuffers2(cmd, 0, 1, &vertices, &vertex_offset, nullptr, &vertex_stride);
            sent_.vertices = vertices;
            sent_.vertex_offset = vertex_offset;
            sent_.vertex_stride = vertex_stride;
        }
        if (index_buffer_ || direct_indices_) {
            VkDeviceSize offset = 0;
            VkBuffer handle;
            if (direct_indices_) {
                handle = direct_buffer_;
                offset = direct_index_offset_;
            } else {
                handle = index_buffer_->handle(offset);
                offset += index_offset_;
            }
            if (handle && (fresh || handle != sent_.indices || offset != sent_.index_offset)) {
                vkCmdBindIndexBuffer(cmd, handle, offset, VK_INDEX_TYPE_UINT32);
                sent_.indices = handle;
                sent_.index_offset = offset;
            }
        }
        sent_.valid = true;
        return true;
    }

    Engine &engine_;
    VkPipelineLayout graphics_layout_, compute_layout_;
    VkPipelineStageFlags2 src_stages_ = 0, dst_stages_ = 0;
    VkAccessFlags2 src_access_ = 0, dst_access_ = 0;
    /* What the renderer has bound. */
    gfx::Ref<VTexture> targets_[8], depth_;
    uint32_t target_count_ = 0;
    gfx::Ref<VInput> input_;
    gfx::Ref<VShader> pixel_, geometry_, compute_;
    gfx::Topology topology_ = gfx::Topology::Triangles;
    gfx::BlendDesc blend_;
    gfx::RasterDesc raster_;
    gfx::DepthDesc depth_state_;
    gfx::StateKey blend_key_ = blend_key(gfx::BlendDesc()), raster_key_ = raster_key(gfx::RasterDesc()),
                depth_key_ = depth_key(gfx::DepthDesc());
    uint64_t blend_hash_ = hash_of(blend_key_), raster_hash_ = hash_of(raster_key_), depth_hash_ = hash_of(depth_key_);
    float blend_factor_[4] = {1, 1, 1, 1};
    uint32_t stencil_ref_ = 0;
    gfx::Ref<VTexture> textures_[gfx::kTextureSlots];
    gfx::Ref<VSampler> samplers_[4];
    ConstantSlot vertex_constants_[3], pixel_constants_[3], geometry_constants_[1], compute_constants_[2];
    gfx::Ref<VBuffer> vertex_buffer_, index_buffer_, storage_;
    uint32_t vertex_stride_ = 0, vertex_offset_ = 0, index_offset_ = 0;
    bool direct_vertices_ = false, direct_indices_ = false;
    VkBuffer direct_buffer_ = VK_NULL_HANDLE;
    VkDeviceSize direct_vertex_offset_ = 0, direct_index_offset_ = 0;
    uint32_t direct_stride_ = 0;
    gfx::Viewport viewport_ = {};
    bool have_viewport_ = false;
    gfx::Rect scissor_ = {};
    /* What the command buffer being recorded has. */
    bool rendering_ = false, targets_dirty_ = true, viewports_dirty_ = true, dynamic_dirty_ = true;
    VkExtent2D render_extent_ = {};
    VkImageView render_views_[8] = {}, render_depth_ = VK_NULL_HANDLE;
    VkPipeline bound_pipeline_ = VK_NULL_HANDLE;
    bool pipeline_dirty_ = true;
    VkPipeline current_pipeline_ = VK_NULL_HANDLE;
    bool views_dirty_ = true, samplers_dirty_ = true, pushed_valid_ = false;
    VkDescriptorImageInfo images_[gfx::kTextureSlots] = {}, sampler_infos_[4] = {};
    VkDescriptorBufferInfo pushed_buffers_[7] = {};
    struct Sent {
        bool valid = false;
        VkBuffer vertices = VK_NULL_HANDLE, indices = VK_NULL_HANDLE;
        VkDeviceSize vertex_offset = 0, vertex_stride = 0, index_offset = 0;
    } sent_;
    struct MadePipeline {
        VkPipeline pipeline = VK_NULL_HANDLE;
        bool dynamic_depth = false;   /* made with StandInLibrary */
        bool noted = false;   /* used in this run, and in its notes */
    };
    std::unordered_map<uint64_t, MadePipeline> pipelines_;
    const uint64_t serial_ = NextId();
    gfx::PipelineNotes<PipelineRecord, VInput, VShader> notes_;
    bool background_ = false;
    gfx::Ref<VShader> stand_in_;
    std::shared_ptr<StandInLibrary> library_;
    bool dynamic_depth_ = false;   /* the current pipeline leaves the depth state to be set */
    bool left_out_ = false;
    bool standing_in_ = false;   /* the current pipeline is the stand-in's */
};

/* ---- the swap chain ------------------------------------------------------ */

class VDevice;
void report_stats(VDevice *device);

/* A VkSwapchainKHR on the window. One image is acquired as soon as the last
 * is presented; the submission that draws it waits for it. Each image is a
 * texture of its own; until one is acquired (a minimised window) the back
 * buffer is a texture with no image, which draws skip. */
class VSwapChain final : public gfx::SwapChain {
public:
    VSwapChain(VDevice *device, Engine &engine, VContext &context, HWND window)
        : device_(device), engine_(engine), context_(context), window_(window)
    {
        gfx::TextureDesc desc;
        desc.usage = gfx::RenderTarget;
        desc.format = gfx::Format::BGRA8;
        none_ = gfx::Ref<VTexture>::adopt(new VTexture(&engine_, desc));
    }
    ~VSwapChain() override
    {
        engine_.WaitIdle();
        vkDeviceWaitIdle(engine_.device);
        drop_images();
        if (chain_) vkDestroySwapchainKHR(engine_.device, chain_, nullptr);
        for (VkSemaphore s : acquired_) vkDestroySemaphore(engine_.device, s, nullptr);
        for (VkSemaphore s : rendered_) vkDestroySemaphore(engine_.device, s, nullptr);
        if (surface_) vkDestroySurfaceKHR(engine_.instance, surface_, nullptr);
    }

    bool create(uint32_t width, uint32_t height, VkPresentModeKHR wanted)
    {
        ULONGLONG started = GetTickCount64();
        if (!surface_) {
#ifdef _WIN32
            VkWin32SurfaceCreateInfoKHR info = {VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
            info.hinstance = GetModuleHandleW(nullptr);
            info.hwnd = window_;
            VkResult result = vkCreateWin32SurfaceKHR(engine_.instance, &info, nullptr, &surface_);
#else
            VkResult result = SDL_Vulkan_CreateSurface(reinterpret_cast<SDL_Window *>(window_), engine_.instance, &surface_)
                                  ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED;
            if (result != VK_SUCCESS) std::fprintf(stderr, "[VULKAN] SDL: %s\n", SDL_GetError());
#endif
            if (result != VK_SUCCESS) {
                std::fprintf(stderr, "[VULKAN] no surface for the window: %s\n", ResultName(result));
                return false;
            }
            VkBool32 supported = VK_FALSE;
            vkGetPhysicalDeviceSurfaceSupportKHR(engine_.physical, engine_.family, surface_, &supported);
            if (!supported) {
                std::fprintf(stderr, "[VULKAN] the graphics queue cannot present to the window\n");
                return false;
            }
            uint32_t count = 0;
            vkGetPhysicalDeviceSurfaceFormatsKHR(engine_.physical, surface_, &count, nullptr);
            std::vector<VkSurfaceFormatKHR> formats(count);
            vkGetPhysicalDeviceSurfaceFormatsKHR(engine_.physical, surface_, &count, formats.data());
            VkFormat want = VK_FORMAT_B8G8R8A8_UNORM;
            bool found = false;
            for (auto &f : formats)
                if (f.format == want && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) found = true;
            if (!found)
                for (auto &f : formats)
                    if (f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) {
                        want = f.format;
                        found = true;
                        break;
                    }
            if (!found && !formats.empty()) want = formats[0].format;
            format_ = want;
        }
        VkSurfaceCapabilitiesKHR caps = {};
        vkGetPhysicalDeviceSurfaceCapabilitiesKHR(engine_.physical, surface_, &caps);
        VkExtent2D extent = caps.currentExtent;
        if (extent.width == 0xFFFFFFFF) extent = {width, height};
        if (!extent.width || !extent.height) return false;   /* minimised */
        uint32_t count = 3;
        count = std::max(count, caps.minImageCount);
        if (caps.maxImageCount) count = std::min(count, caps.maxImageCount);
        drop_images();
        VkSwapchainKHR old = chain_;
        VkSwapchainCreateInfoKHR info = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        info.surface = surface_;
        info.minImageCount = count;
        info.imageFormat = format_;
        info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        info.imageExtent = extent;
        info.imageArrayLayers = 1;
        info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                          VK_IMAGE_USAGE_TRANSFER_SRC_BIT | (caps.supportedUsageFlags & VK_IMAGE_USAGE_SAMPLED_BIT);
        info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
                                ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform;
        info.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
                                  ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
        info.presentMode = wanted;
        info.clipped = VK_TRUE;
        info.oldSwapchain = old;
        VkResult result = vkCreateSwapchainKHR(engine_.device, &info, nullptr, &chain_);
        PresentationReady();
        if (old) vkDestroySwapchainKHR(engine_.device, old, nullptr);
        if (result != VK_SUCCESS) {
            chain_ = VK_NULL_HANDLE;
            std::fprintf(stderr, "[VULKAN] swap chain %ux%u: %s\n", extent.width, extent.height, ResultName(result));
            return false;
        }
        mode_ = wanted;
        vkGetSwapchainImagesKHR(engine_.device, chain_, &count, nullptr);
        images_.resize(count);
        vkGetSwapchainImagesKHR(engine_.device, chain_, &count, images_.data());
        for (VkSemaphore s : acquired_) vkDestroySemaphore(engine_.device, s, nullptr);
        for (VkSemaphore s : rendered_) vkDestroySemaphore(engine_.device, s, nullptr);
        acquired_.assign(count + 1, VK_NULL_HANDLE);
        rendered_.assign(count, VK_NULL_HANDLE);
        VkSemaphoreCreateInfo semaphore = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        for (auto &s : acquired_) vkCreateSemaphore(engine_.device, &semaphore, nullptr, &s);
        for (auto &s : rendered_) vkCreateSemaphore(engine_.device, &semaphore, nullptr, &s);
        for (VkImage image : images_) {
            gfx::TextureDesc desc;
            desc.width = extent.width; desc.height = extent.height;
            desc.format = gfx::Format::BGRA8; desc.usage = gfx::RenderTarget;
            auto texture = gfx::Ref<VTexture>::adopt(new VTexture(&engine_, desc));
            texture->swap_image = true;
            ResourceData &data = texture->data;
            data.image = image;
            data.is_image = true;
            data.format = Format(DXGI_FORMAT_B8G8R8A8_UNORM);
            data.format.format = format_;
            data.dxgi = DXGI_FORMAT_B8G8R8A8_UNORM;
            data.width = extent.width;
            data.height = extent.height;
            texture->rtv = MakeView(engine_, image, VK_IMAGE_VIEW_TYPE_2D, format_, kIdentity,
                                    {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1});
            textures_.push_back(texture);
        }
        acquire_next_ = 0;
        have_image_ = false;
        width_ = extent.width;
        height_ = extent.height;
        std::fprintf(stderr, "[VULKAN] swap chain %ux%u, %u images, %s, %llu ms\n", extent.width, extent.height, count,
                     wanted == VK_PRESENT_MODE_FIFO_KHR ? "vsync" : wanted == VK_PRESENT_MODE_IMMEDIATE_KHR ? "immediate"
                                                                                                             : "mailbox",
                     (unsigned long long)(GetTickCount64() - started));
        return acquire();
    }

    bool acquire()
    {
        if (!chain_) return false;
        VkSemaphore semaphore = acquired_[acquire_next_];
        VkResult result = vkAcquireNextImageKHR(engine_.device, chain_, UINT64_MAX, semaphore, VK_NULL_HANDLE, &index_);
        if (result == VK_ERROR_OUT_OF_DATE_KHR) {
            /* Once, not for as long as the system says so (a window in the
             * middle of a change): the next present tries again. */
            if (remaking_) return false;
            remaking_ = true;
            settle();
            bool made = create(width_, height_, mode_);
            remaking_ = false;
            return made;
        }
        if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) {
            std::fprintf(stderr, "[VULKAN] acquire: %s\n", ResultName(result));
            return false;
        }
        acquire_next_ = (acquire_next_ + 1) % (unsigned)acquired_.size();
        have_image_ = true;
        textures_[index_]->data.use = kNone;   /* made GENERAL afresh by the submission's first command buffer */
        engine_.WaitFor(semaphore, images_[index_]);
        return true;
    }

    gfx::Texture *back_buffer() override
    {
        return have_image_ && index_ < textures_.size() ? textures_[index_].get() : none_.get();
    }

    bool resize(uint32_t width, uint32_t height) override
    {
        settle();
        /* The image acquired is given up with the chain it came from: a new
         * chain, from scratch. */
        drop_images();
        if (chain_) {
            vkDestroySwapchainKHR(engine_.device, chain_, nullptr);
            chain_ = VK_NULL_HANDLE;
        }
        have_image_ = false;
        width_ = width;
        height_ = height;
        create(width, height, mode_);
        return true;
    }

    bool present(int interval) override;

    void set_maximum_latency(uint32_t frames) override { max_latency_ = frames ? frames : 3; }

    VkSurfaceKHR surface() const { return surface_; }

private:
    static VkPresentModeKHR pick_mode(Engine &engine, VkSurfaceKHR surface, int interval)
    {
        if (interval) return VK_PRESENT_MODE_FIFO_KHR;
        uint32_t count = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(engine.physical, surface, &count, nullptr);
        std::vector<VkPresentModeKHR> modes(count);
        vkGetPhysicalDeviceSurfacePresentModesKHR(engine.physical, surface, &count, modes.data());
        bool immediate = false, mailbox = false;
        for (VkPresentModeKHR m : modes) {
            immediate |= m == VK_PRESENT_MODE_IMMEDIATE_KHR;
            mailbox |= m == VK_PRESENT_MODE_MAILBOX_KHR;
        }
        return immediate ? VK_PRESENT_MODE_IMMEDIATE_KHR : mailbox ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_FIFO_KHR;
    }

    /* Before a chain goes: all work done, and its last present too, which
     * still waits on a semaphore that goes with it. */
    void settle()
    {
        engine_.WaitIdle();
        vkDeviceWaitIdle(engine_.device);
    }

    /* Whether the chain is another size than the window by now. */
    bool outgrown() const
    {
        VkSurfaceCapabilitiesKHR caps = {};
        if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(engine_.physical, surface_, &caps) != VK_SUCCESS) return true;
        return caps.currentExtent.width != 0xFFFFFFFF && caps.currentExtent.width && caps.currentExtent.height &&
               (caps.currentExtent.width != width_ || caps.currentExtent.height != height_);
    }

    /* The images' textures let go of everywhere (the chain is about to go). */
    void drop_images()
    {
        for (auto &texture : textures_) context_.forget(texture.get());
        textures_.clear();
    }

    VDevice *device_;
    Engine &engine_;
    VContext &context_;
    HWND window_;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkSwapchainKHR chain_ = VK_NULL_HANDLE;
    VkFormat format_ = VK_FORMAT_B8G8R8A8_UNORM;
    VkPresentModeKHR mode_ = VK_PRESENT_MODE_FIFO_KHR, wanted_ = VK_PRESENT_MODE_FIFO_KHR;
    int interval_ = -1;        /* the setting wanted_ is for */
    bool remaking_ = false;
    std::vector<VkImage> images_;
    std::vector<gfx::Ref<VTexture>> textures_;
    gfx::Ref<VTexture> none_;
    std::vector<VkSemaphore> acquired_, rendered_;   /* acquired: a ring one longer than the images */
    unsigned acquire_next_ = 0;
    uint32_t index_ = 0, width_ = 0, height_ = 0;
    bool have_image_ = false;
    uint64_t present_values_[8] = {};
    unsigned presents_ = 0;
    uint32_t max_latency_ = 3;
};

/* ---- the device ---------------------------------------------------------- */

class VDevice final : public gfx::Device {
public:
    ~VDevice() override
    {
        context_.reset();
        engine_.Shutdown();
    }

    bool init(IDXGIAdapter1 *chosen)
    {
        adapter_ = chosen;
#ifdef _WIN32
        if (!adapter_) {
            Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
            if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) factory->EnumAdapters1(0, &adapter_);
        }
#endif
        if (!engine_.Init(adapter_.Get()) || !make_layouts()) return false;
        context_.reset(new VContext(engine_, graphics_layout_, compute_layout_));
        context_->open_notes();
        capabilities_.vendor = engine_.properties.vendorID;
        capabilities_.device = engine_.properties.deviceID;
        std::snprintf(capabilities_.name, sizeof capabilities_.name, "%s", engine_.device_name.c_str());
        DXGI_ADAPTER_DESC1 desc = {};
        if (adapter_ && SUCCEEDED(adapter_->GetDesc1(&desc))) capabilities_.video_memory = desc.DedicatedVideoMemory;
#ifndef _WIN32
        VkPhysicalDeviceMemoryProperties heaps = {};
        vkGetPhysicalDeviceMemoryProperties(engine_.physical, &heaps);
        for (uint32_t i = 0; i < heaps.memoryHeapCount; i++)
            if (heaps.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                capabilities_.video_memory = std::max<uint64_t>(capabilities_.video_memory, heaps.memoryHeaps[i].size);
#endif
        const VkPhysicalDeviceLimits &limits = engine_.properties.limits;
        VkSampleCountFlags both = limits.framebufferColorSampleCounts & limits.framebufferDepthSampleCounts;
        capabilities_.msaa_2x = (both & VK_SAMPLE_COUNT_2_BIT) != 0;
        capabilities_.msaa_4x = (both & VK_SAMPLE_COUNT_4_BIT) != 0;
        capabilities_.msaa_8x = (both & VK_SAMPLE_COUNT_8_BIT) != 0;
        capabilities_.constant_offsets = true;
        make_access();
        return true;
    }

    gfx::Api api() const override { return gfx::Api::Vulkan; }
    const gfx::Capabilities &capabilities() const override { return capabilities_; }
    gfx::Context &context() override { return *context_; }

    gfx::Ref<gfx::Texture> create_texture(const gfx::TextureDesc &desc, const gfx::SubresourceData *initial) override
    {
        auto texture = gfx::Ref<VTexture>::adopt(new VTexture(&engine_, desc));
        uint32_t mips = desc.mips;
        if (!mips) {   /* the full chain */
            uint32_t size = std::max(desc.width, desc.height);
            for (mips = 1; size > 1; size >>= 1) mips++;
        }
        bool volume = desc.type == gfx::TextureType::Volume, cube = desc.type == gfx::TextureType::Cube;
        UINT flags = 0;
        if (gfx::is_depth(desc.format)) flags |= kImageDepthBound;
        if (desc.usage & gfx::RenderTarget) flags |= kImageRenderTarget;
        if (desc.usage & gfx::Storage) flags |= kImageStorage;
        if (cube) flags |= kImageCube;
        if (desc.usage & gfx::Staging) flags |= kImageStaging | kImageReadback;
        if (desc.usage & gfx::Dynamic) flags |= kImageDynamic;
        static_assert(sizeof(ImageInit) == sizeof(gfx::SubresourceData), "ImageInit is gfx::SubresourceData's layout");
        HRESULT result = CreateImage(engine_, texture->data, volume ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D,
                                     dxgi_of(desc.format), desc.width, desc.height, volume ? desc.depth : 1, mips,
                                     cube ? 6 : 1, std::max<uint32_t>(desc.samples, 1), flags,
                                     (const ImageInit *)initial);
        if (FAILED(result)) return nullptr;
        if (texture->data.staging) return texture;
        ResourceData &data = texture->data;
        if (desc.usage & gfx::Sampled) {
            VkImageViewType type = volume ? VK_IMAGE_VIEW_TYPE_3D : cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
            VkImageSubresourceRange range = {
                (VkImageAspectFlags)(data.format.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0,
                VK_REMAINING_MIP_LEVELS, 0, cube ? 6u : 1u};
            texture->srv = MakeView(engine_, data.image, type, data.format.format,
                                    data.format.depth ? kIdentity : data.format.swizzle, range);
        }
        if (desc.usage & gfx::RenderTarget)
            texture->rtv = MakeView(engine_, data.image, VK_IMAGE_VIEW_TYPE_2D, data.format.format, kIdentity,
                                    {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1});
        if (desc.usage & gfx::DepthStencil) {
            texture->stencil = data.format.stencil;
            VkImageAspectFlags aspect = VK_IMAGE_ASPECT_DEPTH_BIT | (texture->stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
            texture->dsv = MakeView(engine_, data.image, VK_IMAGE_VIEW_TYPE_2D, data.format.format, kIdentity,
                                    {aspect, 0, 1, 0, 1});
        }
        return texture;
    }

    gfx::Ref<gfx::Buffer> create_buffer(const gfx::BufferDesc &desc, const void *initial) override
    {
        auto buffer = gfx::Ref<VBuffer>::adopt(new VBuffer(&engine_, desc));
        ResourceData &data = buffer->data;
        VkDeviceSize bytes = desc.bytes;
        if (desc.usage & gfx::ConstantBuffer) bytes = (bytes + 255) & ~255ull;
        data.bytes = bytes;
        static const bool pool = [] {
            const char *text = std::getenv("RECOMP_VULKAN_POOL");
            return !text || *text != '0';
        }();
        const VkBufferUsageFlags all = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                       VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                       VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (desc.usage & gfx::StagingBuffer) {
            data.staging = true;
            data.readback = true;
            if (!engine_.CreateBuffer(bytes, all, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                      VK_MEMORY_PROPERTY_HOST_CACHED_BIT, data.staging_buffer, data.staging_memory))
                return nullptr;
            Footprint fp;
            fp.pitch = fp.row_bytes = (UINT)bytes;
            fp.rows = 1;
            data.footprints.push_back(fp);
            if (initial) std::memcpy(data.staging_memory.cpu, initial, desc.bytes);
            return buffer;
        }
        /* Small, immutable vertices and indices (the geometry cache holds
         * thousands): a slot in a shared buffer, filled by the init commands. */
        const uint32_t poolable = gfx::VertexBuffer | gfx::IndexBuffer;
        if (pool && initial && !(desc.usage & ~poolable) && bytes <= Engine::kPoolLargest &&
                engine_.AllocatePooled(bytes, data.pool_slot, data.current)) {
            data.pooled = true;
            Upload up = engine_.Allocate(desc.bytes);
            if (!up.cpu) return nullptr;
            std::memcpy(up.cpu, initial, desc.bytes);
            VkBufferCopy region = {up.offset, data.current.offset, desc.bytes};
            vkCmdCopyBuffer(engine_.InitCmd(), up.buffer, data.current.buffer, 1, &region);
            return buffer;
        }
        if (!engine_.CreateBuffer(bytes, all, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, data.buffer, data.memory))
            return nullptr;
        if (initial) {
            Upload up = engine_.Allocate(desc.bytes);
            if (!up.cpu) return nullptr;
            std::memcpy(up.cpu, initial, desc.bytes);
            VkBufferCopy region = {up.offset, 0, desc.bytes};
            vkCmdCopyBuffer(engine_.InitCmd(), up.buffer, data.buffer, 1, &region);
        }
        return buffer;
    }

    gfx::Ref<gfx::Sampler> create_sampler(const gfx::SamplerDesc &s) override
    {
        VkSamplerCreateInfo info = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        bool anisotropic = s.anisotropy >= 2;
        auto filter = [&](gfx::Filter f) { return anisotropic || f == gfx::Filter::Linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST; };
        info.minFilter = filter(s.min);
        info.magFilter = filter(s.mag);
        info.mipmapMode = anisotropic || s.mip == gfx::Filter::Linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR
                                                                      : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        info.addressModeU = address_of(s.u);
        info.addressModeV = address_of(s.v);
        info.addressModeW = address_of(s.w);
        info.mipLodBias = std::clamp(s.mip_bias, -engine_.properties.limits.maxSamplerLodBias,
                                     engine_.properties.limits.maxSamplerLodBias);
        info.anisotropyEnable = anisotropic && engine_.max_anisotropy > 1.0f;
        info.maxAnisotropy = std::clamp((float)s.anisotropy, 1.0f, engine_.max_anisotropy);
        info.compareEnable = s.compare != gfx::Compare::Never;
        info.compareOp = compare_of(s.compare);
        info.minLod = s.min_lod;
        info.maxLod = s.max_lod >= 1000.0f ? VK_LOD_CLAMP_NONE : s.max_lod;
        const float *c = s.border;
        VkSamplerCustomBorderColorCreateInfoEXT custom = {VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
        if (c[0] == 0 && c[1] == 0 && c[2] == 0 && c[3] == 0) info.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        else if (c[0] == 0 && c[1] == 0 && c[2] == 0 && c[3] == 1) info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        else if (c[0] == 1 && c[1] == 1 && c[2] == 1 && c[3] == 1) info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        else if (engine_.custom_border) {
            info.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
            std::memcpy(custom.customBorderColor.float32, c, sizeof(float) * 4);
            custom.format = VK_FORMAT_UNDEFINED;
            info.pNext = &custom;
        } else info.borderColor = c[3] > 0.5f ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        auto sampler = gfx::Ref<VSampler>::adopt(new VSampler(&engine_));
        if (vkCreateSampler(engine_.device, &info, nullptr, &sampler->sampler) != VK_SUCCESS) return nullptr;
        return sampler;
    }

    gfx::Ref<gfx::Shader> create_shader(gfx::Stage stage, const void *code, size_t size) override
    {
        if (!code || !size) return nullptr;
        auto shader = gfx::Ref<VShader>::adopt(new VShader(&engine_, stage));
        if (!shader->code.make(code, size)) return nullptr;
        if (stage != gfx::Stage::Compute) context_->arrived(shader);
        return shader;
    }

    gfx::Ref<gfx::VertexInput> create_input(const void *code, size_t size, const gfx::VertexAttribute *attributes,
                                            uint32_t count, uint32_t) override
    {
        if (!code || !size) return nullptr;
        auto input = gfx::Ref<VInput>::adopt(new VInput(&engine_));
        if (!input->code.make(code, size)) return nullptr;
        static const VkFormat formats[] = {VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT,
                                           VK_FORMAT_R32G32B32A32_SFLOAT};
        for (uint32_t i = 0; i < count; i++) {
            int location = nv2a_spirv_location(attributes[i].semantic, attributes[i].index);
            if (location < 0) {
                std::fprintf(stderr, "[VULKAN] input element %s%u has no place\n", attributes[i].semantic,
                             attributes[i].index);
                continue;
            }
            uint32_t components = std::min<uint32_t>(std::max<uint32_t>(attributes[i].components, 1), 4);
            input->attributes.push_back({(uint32_t)location, 0, formats[components - 1], attributes[i].offset});
        }
        for (const VkVertexInputAttributeDescription &a : input->attributes)
            input->code.content = HashBytes(&a, sizeof a, input->code.content);
        context_->arrived(input);
        return input;
    }

    gfx::Ref<gfx::SwapChain> create_swap_chain(void *window, uint32_t width, uint32_t height) override
    {
        auto chain = gfx::Ref<VSwapChain>::adopt(new VSwapChain(this, engine_, *context_, (HWND)window));
        if (!chain->create(width, height, VK_PRESENT_MODE_FIFO_KHR) && !chain->surface()) return nullptr;
        return chain;
    }

    void background_pipelines(bool on) override { context_->background(on); }

    void stats(char *text, size_t size) override
    {
        if (!size) return;
        std::snprintf(text, size, "device memory %.0f MB in %zu blocks, %zu pipelines, %zu to let go, %zu buffer pages",
                      engine_.memory.bytes() / (1024.0 * 1024.0), engine_.memory.blocks(), context_->pipeline_count(),
                      engine_.retired_count(), engine_.pool_pages());
    }

    bool lost() override { return engine_.lost; }
    uint32_t lost_code() override { return (uint32_t)VK_ERROR_DEVICE_LOST; }
    void lose() override { engine_.lost = true; }   /* Vulkan cannot be made to */

    const Nv2aVulkanAccess *access() const { return &access_; }
    Engine &engine() { return engine_; }
    VContext &own_context() { return *context_; }

private:
    bool make_layouts()
    {
        constexpr uint32_t kBindings = 7 + gfx::kTextureSlots + 4;   /* pushed: a device may stop at 32 */
        static_assert(kBindings <= 32, "push descriptors");
        static_assert(gfx::kTextureSlots == 16 && std::extent_v<decltype(engine_.null_views)> == 16,
                      "the shaders' shifts (nv2a_vulkan_shader.cpp) and the empty views");
        VkDescriptorSetLayoutBinding bindings[kBindings] = {};
        for (uint32_t i = 0; i < kBindings; i++) {
            bindings[i].binding = i;
            bindings[i].descriptorCount = 1;
            bindings[i].stageFlags = VK_SHADER_STAGE_ALL_GRAPHICS;
            bindings[i].descriptorType = i < 7 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                                       : i < 7 + gfx::kTextureSlots ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER;
        }
        VkDescriptorSetLayoutCreateInfo set = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        set.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        set.bindingCount = kBindings;
        set.pBindings = bindings;
        if (vkCreateDescriptorSetLayout(engine_.device, &set, nullptr, &graphics_set_) != VK_SUCCESS) return false;
        VkDescriptorSetLayoutBinding compute[3] = {};
        for (uint32_t i = 0; i < 3; i++) {
            compute[i].binding = i;
            compute[i].descriptorCount = 1;
            compute[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            compute[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        }
        set.bindingCount = 3;
        set.pBindings = compute;
        if (vkCreateDescriptorSetLayout(engine_.device, &set, nullptr, &compute_set_) != VK_SUCCESS) return false;
        VkPipelineLayoutCreateInfo layout = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        layout.setLayoutCount = 1;
        layout.pSetLayouts = &graphics_set_;
        if (vkCreatePipelineLayout(engine_.device, &layout, nullptr, &graphics_layout_) != VK_SUCCESS) return false;
        layout.pSetLayouts = &compute_set_;
        return vkCreatePipelineLayout(engine_.device, &layout, nullptr, &compute_layout_) == VK_SUCCESS;
    }

    /* DLSS's view (nv2a_gfx_vulkan.h). */
    void make_access()
    {
        access_.instance = engine_.instance;
        access_.physical = engine_.physical;
        access_.device = engine_.device;
        access_.get_instance_proc = (void *)InstanceProc();
        access_.get_device_proc = (void *)vkGetDeviceProcAddr;
        access_.instance_extensions = engine_.instance_extensions.data();
        access_.device_extensions = engine_.device_extensions.data();
        access_.instance_extension_count = (unsigned)engine_.instance_extensions.size();
        access_.device_extension_count = (unsigned)engine_.device_extensions.size();
        access_.self = this;
        access_.begin = [](void *self, ID3D11Resource *const textures[4], Nv2aVulkanImage images[4]) -> int {
            return ((VDevice *)self)->dlss_begin(textures, images) ? 1 : 0;
        };
        access_.list = [](void *self) -> void * { return ((VDevice *)self)->engine_.cmd(); };
        access_.end = [](void *self) { ((VDevice *)self)->dlss_end(); };
        access_.idle = [](void *self) { ((VDevice *)self)->engine_.WaitIdle(); };
    }

    bool dlss_begin(ID3D11Resource *const handles[4], Nv2aVulkanImage images[4])
    {
        for (int i = 0; i < 4; i++) {
            VTexture *texture = of(reinterpret_cast<gfx::Texture *>(handles[i]));
            if (!texture) return false;
            ResourceData &data = texture->data;
            if (!data.image || data.staging || texture->swap_image || data.format.depth || data.samples != 1) return false;
            if (i == 3 && !(texture->desc().usage & gfx::Storage)) return false;
            if (!data.dlss_view)
                data.dlss_view = MakeView(engine_, data.image, VK_IMAGE_VIEW_TYPE_2D, data.format.format, kIdentity,
                                          {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1});
            if (!data.dlss_view) return false;
            dlss_[i] = &data;
            images[i] = {(void *)data.dlss_view, (void *)data.image, (int)data.format.format, data.width, data.height};
        }
        context_->end_rendering();
        context_->flush_barriers();
        dlss_barriers(true);
        return true;
    }

    void dlss_end()
    {
        dlss_barriers(false);
        for (ResourceData *&data : dlss_) {
            if (data) data->use = kNone;   /* the barrier waited for everything */
            data = nullptr;
        }
        context_->restore();
    }

    /* The DLSS textures from GENERAL to the layouts NVIDIA asks for, or back. */
    void dlss_barriers(bool to_dlss)
    {
        VkImageMemoryBarrier2 barriers[4] = {};
        for (int i = 0; i < 4; i++) {
            VkImageLayout layout = i == 3 ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            barriers[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
            barriers[i].srcStageMask = barriers[i].dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            barriers[i].srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
            barriers[i].dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            barriers[i].oldLayout = to_dlss ? VK_IMAGE_LAYOUT_GENERAL : layout;
            barriers[i].newLayout = to_dlss ? layout : VK_IMAGE_LAYOUT_GENERAL;
            barriers[i].srcQueueFamilyIndex = barriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barriers[i].image = dlss_[i]->image;
            barriers[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0,
                                            VK_REMAINING_ARRAY_LAYERS};
        }
        VkDependencyInfo dependency = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dependency.imageMemoryBarrierCount = 4;
        dependency.pImageMemoryBarriers = barriers;
        vkCmdPipelineBarrier2(engine_.cmd(), &dependency);
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter_;
    Engine engine_;
    VkDescriptorSetLayout graphics_set_ = VK_NULL_HANDLE, compute_set_ = VK_NULL_HANDLE;
    VkPipelineLayout graphics_layout_ = VK_NULL_HANDLE, compute_layout_ = VK_NULL_HANDLE;
    std::unique_ptr<VContext> context_;
    gfx::Capabilities capabilities_;
    Nv2aVulkanAccess access_ = {};
    ResourceData *dlss_[4] = {};
};

bool VSwapChain::present(int interval)
{
    report_stats(device_);
    if (engine_.lost) return false;
    engine_.SavePipelineCache(context_.pipeline_count(), false);
    /* Asked for when the setting changes, not each frame: on Linux it is a
     * question to the window system. */
    if (interval != interval_) {
        interval_ = interval;
        wanted_ = pick_mode(engine_, surface_, interval);
    }
    VkPresentModeKHR wanted = wanted_;
    if (!have_image_) {   /* minimised, or the chain could not be made */
        engine_.Submit();
        if (wanted != mode_ || !chain_) { settle(); create(width_, height_, wanted); }
        else acquire();
        Sleep(interval ? 16 : 1);
        return true;
    }
    context_.end_rendering();
    context_.flush_barriers();
    VkImageMemoryBarrier2 barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    barrier.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;   /* before the semaphore that present waits for */
    barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = images_[index_];
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo dependency = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.imageMemoryBarrierCount = 1;
    dependency.pImageMemoryBarriers = &barrier;
    vkCmdPipelineBarrier2(engine_.cmd(), &dependency);
    VkSemaphore done = rendered_[index_];
    engine_.Submit(done);
    have_image_ = false;
    VkPresentInfoKHR info = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    info.waitSemaphoreCount = 1;
    info.pWaitSemaphores = &done;
    info.swapchainCount = 1;
    info.pSwapchains = &chain_;
    info.pImageIndices = &index_;
    ULONGLONG started = GetTickCount64();
    VkResult result = vkQueuePresentKHR(engine_.queue, &info);
    ULONGLONG took = GetTickCount64() - started;
    if (took >= 100) {
        static unsigned reported;
        if (reported++ < 32)
            std::fprintf(stderr, "[VULKAN] present took %llu ms (%s)\n", (unsigned long long)took, ResultName(result));
    }
    /* No more frames ahead of the GPU than the renderer asked for. */
    present_values_[presents_ % 8] = engine_.submitted();
    presents_++;
    uint32_t latency = std::min<uint32_t>(max_latency_, 7);
    if (presents_ > latency) engine_.Wait(present_values_[(presents_ - 1 - latency) % 8]);
    /* "Suboptimal" is often for good (a compositor that scales or turns the
     * picture, as the Steam Deck's may): a new chain would be so too, and was
     * made every frame. Only one of another size helps. */
    if (result == VK_ERROR_OUT_OF_DATE_KHR || wanted != mode_ || (result == VK_SUBOPTIMAL_KHR && outgrown())) {
        settle();
        create(width_, height_, wanted);
    } else if (result == VK_ERROR_DEVICE_LOST) {
        engine_.lost = true;
        return false;
    } else {
        acquire();
    }
    return true;
}

/* RECOMP_VULKAN_STATS=<seconds>: every so often, what the process and the
 * backend hold -- a soak's way to see a leak -- and the per-draw work. */
void report_stats(VDevice *device)
{
    static const ULONGLONG period = [] {
        const char *text = std::getenv("RECOMP_VULKAN_STATS");
        int seconds = text ? std::atoi(text) : 0;
        return seconds > 0 ? (ULONGLONG)seconds * 1000 : 0;
    }();
    if (!period) return;
    static ULONGLONG next = 0;
    ULONGLONG now = GetTickCount64();
    if (now < next) return;
    next = now + period;
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX memory = {};
    memory.cb = sizeof memory;
    GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&memory, sizeof memory);
    double process = memory.PrivateUsage / (1024.0 * 1024.0);
#else
    double process = 0;
    if (FILE *file = std::fopen("/proc/self/statm", "r")) {
        long total = 0, resident = 0, shared = 0;
        if (std::fscanf(file, "%ld %ld %ld", &total, &resident, &shared) == 3)
            process = (resident - shared) * (double)sysconf(_SC_PAGESIZE) / (1024.0 * 1024.0);
        std::fclose(file);
    }
#endif
    char held[256];
    device->stats(held, sizeof held);
    std::fprintf(stderr, "[VULKAN] stats: process %.0f MB, %s\n", process, held);
    static VContext::Counts before = {};
    VContext::Counts &counts = device->own_context().counts;
    std::fprintf(stderr, "[VULKAN]   per period: %llu draws, %llu skipped (state), %llu pipeline lookups, "
                 "%llu descriptor pushes, %llu barriers, %llu upload copies; %llu pipelines made in %.0f ms "
                 "(longest %.0f ms), %llu draws waited for one\n",
                 (unsigned long long)(counts.draws - before.draws),
                 (unsigned long long)(counts.skipped_state - before.skipped_state),
                 (unsigned long long)(counts.pipeline_lookups - before.pipeline_lookups),
                 (unsigned long long)(counts.pushes - before.pushes),
                 (unsigned long long)(counts.barriers - before.barriers),
                 (unsigned long long)(counts.upload_copies - before.upload_copies),
                 (unsigned long long)(counts.pipelines_made - before.pipelines_made),
                 (counts.pipeline_seconds - before.pipeline_seconds) * 1e3, counts.pipeline_longest * 1e3,
                 (unsigned long long)(counts.draws_waited - before.draws_waited));
    counts.pipeline_longest = 0;
    before = counts;
    std::fflush(stderr);
}

}  /* namespace native */
}  /* namespace vkl */

namespace gfx {

Device *create_vulkan(void *adapter)
{
    if (!nv2a_vulkan_compiler_present()) return nullptr;   /* no DXC: no SPIR-V */
    vkl::WarmPresentation((IDXGIAdapter1 *)adapter);
    vkl::native::VDevice *device = new vkl::native::VDevice();
    if (!device->init((IDXGIAdapter1 *)adapter)) {
        delete device;
        return nullptr;
    }
    return device;
}

namespace vulkan {

bool is(Device *device) { return dynamic_cast<vkl::native::VDevice *>(device) != nullptr; }

const Nv2aVulkanAccess *access(Device *device)
{
    vkl::native::VDevice *ours = dynamic_cast<vkl::native::VDevice *>(device);
    return ours ? ours->access() : nullptr;
}

ID3D11Resource *handle(Texture *texture) { return reinterpret_cast<ID3D11Resource *>(texture); }

}  /* namespace vulkan */
}  /* namespace gfx */
