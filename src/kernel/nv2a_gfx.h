/* nv2a_gfx.h -- the renderer's GPU interface.
 *
 * The NV2A renderer (nv2a_gpu.cpp) draws through this, not through a
 * graphics API: three backends implement it -- Direct3D 11, Direct3D 12 and
 * Vulkan -- each on its own API. It is shaped by what the renderer needs:
 *
 *  - textures own their views (every view the renderer uses is of the whole
 *    resource); a depth format given Usage::Sampled is read as its colour
 *    twin (D16 as R16, D24S8 as R24X8, D32F as R32F);
 *  - fixed-function state is plain descriptions (BlendDesc, RasterDesc,
 *    DepthDesc, SamplerDesc) that a backend turns into its own objects or
 *    pipeline keys, cached by value;
 *  - per-draw memory (vertices, indices, constants) is taken from the
 *    backend's upload ring (Context::upload) and bound where it lies;
 *  - every vertex attribute is a float4 and every index 32 bits.
 *
 * Objects are reference counted (Ref<T>); a backend keeps an object the GPU
 * may still read alive until the GPU is done with it. All calls are made on
 * the render thread unless noted. */
#pragma once

#include <cstddef>
#include <cstring>
#include <cstdint>
#include <atomic>
#include <utility>

namespace gfx {

/* ---- reference counting -------------------------------------------------- */

class Object {
public:
    void retain() { references_.fetch_add(1, std::memory_order_relaxed); }
    void release() { if (references_.fetch_sub(1, std::memory_order_acq_rel) == 1) delete this; }
protected:
    virtual ~Object() = default;
private:
    std::atomic<uint32_t> references_{1};
};

/* An owning pointer: Ref<T>::adopt takes a new object's first reference. */
template <class T> class Ref {
public:
    Ref() = default;
    Ref(std::nullptr_t) {}
    Ref(T *object) : object_(object) { if (object_) object_->retain(); }
    Ref(const Ref &other) : object_(other.object_) { if (object_) object_->retain(); }
    Ref(Ref &&other) noexcept : object_(other.object_) { other.object_ = nullptr; }
    template <class U> Ref(const Ref<U> &other) : object_(other.get()) { if (object_) object_->retain(); }
    ~Ref() { if (object_) object_->release(); }
    Ref &operator=(Ref other) noexcept { std::swap(object_, other.object_); return *this; }
    static Ref adopt(T *object) { Ref result; result.object_ = object; return result; }
    T *get() const { return object_; }
    T *operator->() const { return object_; }
    T &operator*() const { return *object_; }
    explicit operator bool() const { return object_ != nullptr; }
    void reset() { if (object_) object_->release(); object_ = nullptr; }
    bool operator==(const Ref &other) const { return object_ == other.object_; }
    bool operator!=(const Ref &other) const { return object_ != other.object_; }
private:
    T *object_ = nullptr;
};

/* ---- resources ----------------------------------------------------------- */

enum class Format : uint8_t {
    Unknown,
    BGRA8, RGBA8, RGBA8_SRGB,
    R16, R32F, R32U, RG16F, RGBA16F, RGBA32F,
    BC1, BC2, BC3, BC7,
    D16, D24S8, D32F,   /* depth; sampled as R16, R24X8, R32F */
};

inline bool is_depth(Format format) { return format >= Format::D16; }

enum Usage : uint32_t {
    Sampled      = 1u << 0,   /* read by shaders */
    RenderTarget = 1u << 1,
    DepthStencil = 1u << 2,
    Dynamic      = 1u << 3,   /* the CPU rewrites it whole (Context::map, Map::Discard) */
    Staging      = 1u << 4,   /* the CPU reads and writes it (Context::map); copies only */
    Immutable    = 1u << 5,   /* given its contents at creation, never written */
    Storage      = 1u << 6,   /* written by compute work (a texture: by DLSS) */
};

enum class TextureType : uint8_t { Flat, Cube, Volume };

struct TextureDesc {
    TextureType type = TextureType::Flat;
    uint32_t width = 1, height = 1, depth = 1;   /* depth: a volume's slices */
    uint32_t mips = 1, samples = 1;
    Format format = Format::Unknown;
    uint32_t usage = Sampled;
};

/* Initial contents: one per subresource, faces outermost (face * mips + mip). */
struct SubresourceData {
    const void *data;
    uint32_t row_pitch, slice_pitch;
};

class Texture : public Object {
public:
    const TextureDesc &desc() const { return desc_; }
protected:
    TextureDesc desc_;
};

enum BufferUsage : uint32_t {
    VertexBuffer   = 1u << 0,
    IndexBuffer    = 1u << 1,
    ConstantBuffer = 1u << 2,
    StorageBuffer  = 1u << 3,   /* a structured buffer the compute shader writes */
    StagingBuffer  = 1u << 4,   /* the CPU reads it (Context::map); copies only */
};

struct BufferDesc {
    uint32_t bytes = 0;
    uint32_t usage = 0;
    uint32_t stride = 0;   /* StorageBuffer: the structure's size */
};

class Buffer : public Object {
public:
    const BufferDesc &desc() const { return desc_; }
protected:
    BufferDesc desc_;
};

/* ---- shaders ------------------------------------------------------------- */

enum class Stage : uint8_t { Vertex, Geometry, Pixel, Compute };
enum StageMask : uint32_t {
    VertexStage = 1u << 0, GeometryStage = 1u << 1, PixelStage = 1u << 2, ComputeStage = 1u << 3,
};

class Shader : public Object {
public:
    Stage stage() const { return stage_; }
protected:
    Stage stage_ = Stage::Vertex;
};

/* Every attribute floats (1 to 4 of them) from one vertex buffer. */
struct VertexAttribute {
    const char *semantic;
    uint32_t index;
    uint32_t offset;
    uint32_t components = 4;
};

/* A vertex shader and the vertex layout it reads. */
class VertexInput : public Object {};

/* ---- fixed-function state ------------------------------------------------ */

enum class Blend : uint8_t {
    Zero, One, SrcColor, InvSrcColor, SrcAlpha, InvSrcAlpha, DestAlpha, InvDestAlpha,
    DestColor, InvDestColor, SrcAlphaSat, Factor, InvFactor,
};
enum class BlendOp : uint8_t { Add, Subtract, RevSubtract, Min, Max };
enum class Compare : uint8_t { Never, Less, Equal, LessEqual, Greater, NotEqual, GreaterEqual, Always };
enum class StencilOp : uint8_t { Keep, Zero, Replace, IncrSat, DecrSat, Invert, Incr, Decr };
enum class Cull : uint8_t { None, Front, Back };
enum class Topology : uint8_t { Triangles, Lines, Points };
enum class Address : uint8_t { Wrap, Mirror, Clamp, Border, MirrorOnce };
enum class Filter : uint8_t { Point, Linear };

struct BlendDesc {
    bool alpha_to_coverage = false;
    bool enable = false;
    Blend source = Blend::One, destination = Blend::Zero;
    BlendOp operation = BlendOp::Add;
    Blend source_alpha = Blend::One, destination_alpha = Blend::Zero;
    BlendOp operation_alpha = BlendOp::Add;
    uint8_t write_mask = 0xF;   /* 1 red, 2 green, 4 blue, 8 alpha */
};

struct RasterDesc {
    Cull cull = Cull::None;
    bool front_counter_clockwise = false;
    bool wireframe = false;
    bool depth_clip = true;
    bool scissor = false;
    bool multisample = false;
    bool line_antialias = false;
    int32_t depth_bias = 0;
    float slope_scaled_depth_bias = 0.0f, depth_bias_clamp = 0.0f;
};

struct StencilFace {
    StencilOp fail = StencilOp::Keep, depth_fail = StencilOp::Keep, pass = StencilOp::Keep;
    Compare compare = Compare::Always;
};

struct DepthDesc {
    bool depth_enable = false;
    bool depth_write = false;
    Compare depth_compare = Compare::Less;
    bool stencil_enable = false;
    uint8_t stencil_read_mask = 0xFF, stencil_write_mask = 0xFF;
    StencilFace front, back;
};

struct SamplerDesc {
    Filter min = Filter::Point, mag = Filter::Point, mip = Filter::Point;
    uint32_t anisotropy = 0;   /* 2..16: anisotropic, the filters ignored */
    Address u = Address::Clamp, v = Address::Clamp, w = Address::Clamp;
    float mip_bias = 0.0f;
    float min_lod = 0.0f, max_lod = 3.402823466e38f;
    Compare compare = Compare::Never;   /* not Never: a comparison sampler */
    float border[4] = {0, 0, 0, 0};
};

class Sampler : public Object {};

/* A state description's fields as a key, compared and hashed by its bytes.
 * Made for every draw, so it has no memory of its own to ask for. */
class StateKey {
public:
    template <class... T> static StateKey of(const T &...fields)
    {
        static_assert((sizeof(T) + ...) <= kRoom, "StateKey::kRoom");
        StateKey key;
        ((std::memcpy(key.bytes_ + key.size_, &fields, sizeof fields), key.size_ += (uint32_t)sizeof fields), ...);
        return key;
    }
    const char *data() const { return bytes_; }
    size_t size() const { return size_; }
    bool operator==(const StateKey &other) const
    {
        return size_ == other.size_ && !std::memcmp(bytes_, other.bytes_, size_);
    }
    bool operator!=(const StateKey &other) const { return !(*this == other); }

private:
    static constexpr size_t kRoom = 60;
    char bytes_[kRoom];
    uint32_t size_ = 0;
};

/* ---- per-draw memory ----------------------------------------------------- */

/* Memory from the upload ring: written by the CPU, read by the GPU where it
 * lies, valid until the GPU has finished the work submitted after it. Its
 * kind is what it will be bound as (Direct3D 11 keeps a ring for each); bind
 * it before taking more of the same kind. */
enum class UploadKind : uint8_t { Vertices, Indices, Constants };

struct Upload {
    void *cpu = nullptr;
    uint64_t gpu = 0;      /* backend-defined position */
    void *buffer = nullptr;   /* backend-defined */
    uint64_t handle = 0;      /* backend-defined */
    uint32_t offset = 0, size = 0;
    uint64_t serial = 0;   /* the work it belongs to (Context::serial) */
    UploadKind kind = UploadKind::Vertices;
    explicit operator bool() const { return cpu != nullptr; }
};

/* ---- the context --------------------------------------------------------- */

struct Box { uint32_t left, top, front, right, bottom, back; };
struct Rect { int32_t left, top, right, bottom; };
struct Viewport { float x, y, width, height, min_depth, max_depth; };

enum Clear : uint32_t { ClearDepth = 1u, ClearStencil = 2u };

enum class MapMode : uint8_t { Read, Write, ReadWrite, Discard };

struct Mapped {
    void *data = nullptr;
    uint32_t row_pitch = 0, depth_pitch = 0;
};

/* Pixel-shader texture slots: the title's four stages as 2D, cube and volume
 * textures, and four of the renderer's own (the shadow limit, the shadow map
 * itself, the finer one near the player and the casters' blocks). 16 is the
 * least a Vulkan device must allow a stage. */
constexpr uint32_t kTextureSlots = 16;

class Context {
public:
    virtual ~Context() = default;

    /* Targets: up to one colour target and one depth target (either may be
     * null). Changing them ends whatever pass the backend had open. */
    virtual void set_targets(Texture *color, Texture *depth) = 0;
    /* Several colour targets (at most 8), all blended alike. */
    virtual void set_targets(Texture *const *colors, uint32_t count, Texture *depth) = 0;
    virtual void set_viewport(const Viewport &viewport) = 0;
    virtual void set_scissor(const Rect &rect) = 0;

    virtual void set_input(VertexInput *input) = 0;   /* the vertex shader and its layout */
    virtual void set_shader(Stage stage, Shader *shader) = 0;   /* Geometry/Pixel/Compute; null unbinds */
    /* The pixel shader that draws as any of the title's do, only slower (null:
     * none for this draw). With pipelines made in the background, a draw whose
     * own is not ready keeps the one made with this shader, if there is one,
     * rather than being left out. */
    virtual void set_stand_in(Shader *) {}
    /* Whether the last draw was left out, its pipeline not made yet. */
    virtual bool left_out() const { return false; }
    virtual void set_topology(Topology topology) = 0;
    virtual void set_blend(const BlendDesc &blend, const float factor[4] = nullptr) = 0;   /* null: 1,1,1,1 */
    virtual void set_raster(const RasterDesc &raster) = 0;
    virtual void set_depth(const DepthDesc &depth, uint32_t stencil_reference) = 0;

    /* Pixel-shader textures and samplers, t0..t15 and s0..s3; null unbinds.
     * A depth texture is read as its colour twin, a multisampled one as a
     * Texture2DMS. */
    virtual void set_textures(uint32_t first, uint32_t count, Texture *const *textures) = 0;
    virtual void set_samplers(uint32_t first, uint32_t count, Sampler *const *samplers) = 0;

    /* Constant buffer `slot` (b0..) of the stages in `stages`: a buffer, or
     * upload memory. */
    virtual void set_constants(uint32_t stages, uint32_t slot, Buffer *buffer) = 0;
    virtual void set_constants(uint32_t stages, uint32_t slot, const Upload &memory) = 0;

    virtual void set_vertices(Buffer *buffer, uint32_t stride, uint32_t offset) = 0;
    virtual void set_indices(Buffer *buffer, uint32_t offset) = 0;   /* 32-bit; null: none */
    /* Vertex buffer 0 from an upload of kind Vertices (`stride` apart, from
     * its start) and 32-bit indices `index_offset` bytes into the same upload
     * (UINT32_MAX: none). */
    virtual void set_geometry(const Upload &memory, uint32_t stride, uint32_t index_offset) = 0;

    virtual void draw(uint32_t vertices, uint32_t first) = 0;
    virtual void draw_indexed(uint32_t indices, uint32_t first, int32_t base_vertex) = 0;

    /* The compute shader's one storage buffer, u0. */
    virtual void set_storage(Buffer *buffer) = 0;
    virtual void dispatch(uint32_t x, uint32_t y, uint32_t z) = 0;

    virtual void clear_color(Texture *target, const float rgba[4]) = 0;
    virtual void clear_depth(Texture *target, uint32_t flags, float depth, uint8_t stencil) = 0;

    virtual void copy(Texture *destination, Texture *source) = 0;
    virtual void copy(Buffer *destination, Buffer *source) = 0;
    /* A region of mip 0 / face 0 (or a slice range of a volume). */
    virtual void copy_region(Texture *destination, uint32_t x, uint32_t y, uint32_t z, Texture *source,
                             const Box *box) = 0;
    virtual void resolve(Texture *destination, Texture *source) = 0;   /* multisampled into single */
    /* Writes a region of one subresource (face * mips + mip) from CPU memory
     * (null box: all of it). */
    virtual void update(Texture *texture, uint32_t subresource, const Box *box, const void *data, uint32_t row_pitch,
                        uint32_t depth_pitch) = 0;
    virtual void update(Buffer *buffer, const void *data, uint32_t bytes) = 0;

    /* A Staging texture or buffer (Read, Write, ReadWrite: waits for the GPU
     * work using it), or a Dynamic texture's new contents (Discard). */
    virtual bool map(Texture *texture, MapMode mode, Mapped &mapped) = 0;
    virtual bool map(Buffer *buffer, MapMode mode, Mapped &mapped) = 0;
    virtual void unmap(Texture *texture) = 0;
    virtual void unmap(Buffer *buffer) = 0;

    /* Upload memory, for this draw and those after it in the same work. */
    virtual Upload upload(UploadKind kind, uint32_t bytes, uint32_t alignment) = 0;
    /* Makes room for `bytes` more of uploads, so that taking them does not
     * submit work (which ends earlier uploads' reuse); false: no room. */
    virtual bool reserve(uint32_t bytes) = 0;
    /* An Upload of this kind taken earlier can still be bound while its
     * serial is this. */
    virtual uint64_t serial(UploadKind kind) const = 0;

    /* Work: flush submits what was recorded. A fence is a point in the work
     * recorded so far; it passes once the GPU has done all before it (after
     * a flush). fence_passed does not flush; wait does. */
    virtual void flush() = 0;
    virtual uint64_t fence() = 0;
    virtual bool fence_passed(uint64_t fence) = 0;
    virtual void wait(uint64_t fence) = 0;

    /* GPU timing for the profiler: the work between begin and end. */
    struct TimerResult { double seconds; uint64_t vertices, primitives, pixels; };
    virtual uint32_t timer_begin() = 0;   /* 0: none (no timers on this backend) */
    virtual void timer_end(uint32_t timer) = 0;
    virtual bool timer_result(uint32_t timer, TimerResult &result) = 0;   /* false: not yet */
    virtual void timer_free(uint32_t timer) = 0;

    /* Occlusion: how many samples of one draw pass the depth and stencil
     * tests (and are not discarded by its shader). begin, the draw, end: a
     * counter covers one draw, as a query may span neither command lists nor
     * passes. The answer comes once the GPU has done the draw (after a
     * flush); kOcclusionUnknown for a draw that was left out. */
    static constexpr uint64_t kOcclusionUnknown = ~0ull;
    virtual uint32_t occlusion_begin() = 0;   /* 0: none (no queries on this backend, or none free) */
    virtual void occlusion_end(uint32_t counter) = 0;
    virtual bool occlusion_result(uint32_t counter, uint64_t &samples) = 0;   /* false: not yet */
    virtual void occlusion_free(uint32_t counter) = 0;
};

/* ---- the swap chain ------------------------------------------------------ */

class SwapChain : public Object {
public:
    virtual Texture *back_buffer() = 0;   /* this frame's; valid until present */
    virtual bool resize(uint32_t width, uint32_t height) = 0;
    virtual bool present(int interval) = 0;
    virtual void set_maximum_latency(uint32_t frames) = 0;
};

/* ---- the device ---------------------------------------------------------- */

enum class Api : uint8_t { D3D11, D3D12, Vulkan };

struct Capabilities {
    uint32_t vendor = 0, device = 0;
    uint64_t video_memory = 0;
    char name[128] = {};
    bool msaa_2x = false, msaa_4x = false, msaa_8x = false;   /* colour and depth targets alike */
    /* Several constant uploads alive at once, each bound at its own place
     * (Direct3D 11 without 11.1's offsets binds a whole buffer: one at a time). */
    bool constant_offsets = true;
};

class Device {
public:
    virtual ~Device() = default;
    virtual Api api() const = 0;
    virtual const Capabilities &capabilities() const = 0;
    virtual Context &context() = 0;

    virtual Ref<Texture> create_texture(const TextureDesc &desc, const SubresourceData *data = nullptr) = 0;
    virtual Ref<Buffer> create_buffer(const BufferDesc &desc, const void *data = nullptr) = 0;
    virtual Ref<Sampler> create_sampler(const SamplerDesc &desc) = 0;

    /* From compiled code (any thread): DXBC for Direct3D 11 and 12, SPIR-V
     * for Vulkan; the renderer compiles HLSL for api(). */
    virtual Ref<Shader> create_shader(Stage stage, const void *code, size_t size) = 0;
    virtual Ref<VertexInput> create_input(const void *code, size_t size, const VertexAttribute *attributes,
                                          uint32_t count, uint32_t stride) = 0;

    virtual Ref<SwapChain> create_swap_chain(void *window, uint32_t width, uint32_t height) = 0;

    /* Builds pipelines a draw needs on worker threads while on (draws that
     * would wait for one are skipped); see the backends. */
    virtual void background_pipelines(bool on) = 0;
    /* A string for the log: memory, objects, pipelines... */
    virtual void stats(char *text, size_t size) = 0;
    virtual bool lost() = 0;   /* the device was removed */
    virtual uint32_t lost_code() { return 0; }   /* why, in the API's own number */
    virtual void lose() = 0;   /* DIAG: as if the driver had been reset */
};

/* The backends. adapter: an IDXGIAdapter1 (null: the default). Null when the
 * API is unavailable. */
Device *create_d3d11(void *adapter);
Device *create_d3d12(void *adapter);
Device *create_vulkan(void *adapter);

}  /* namespace gfx */
