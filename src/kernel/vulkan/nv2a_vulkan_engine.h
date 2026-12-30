/* The Vulkan engine under the renderer's Vulkan backend
 * (nv2a_gfx_vulkan.cpp): it records on one command buffer at a time, its memory, upload ring and
 * buffer pool, and what a resource is on Vulkan.
 *
 * Every image lives in VK_IMAGE_LAYOUT_GENERAL (swap chain images too, but for
 * presenting), so a change of use needs no layout transition: the barriers
 * are global memory barriers, gathered from each resource's last use and
 * issued together before the next command that needs them. */
#pragma once
#include "nv2a_vulkan_api.h"
#include <dxgi1_6.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#ifdef _WIN32
#include <wrl/client.h>
#else
#include "../nv2a_gpu_native.h"
#endif

namespace vkl {

class SwapChain;

extern bool g_trace;
/* Identity swizzle. */
extern const VkComponentMapping kIdentity;
/* NVIDIA's presentation started early, on a thread (nv2a_vulkan_engine.cpp). */
void WarmPresentation(IDXGIAdapter1 *adapter);
uint64_t NextId();
uint64_t HashBytes(const void *data, size_t size, uint64_t seed = 0xCBF29CE484222325ull);

/* ── Formats ────────────────────────────────────────────────────────── */

struct FormatInfo {
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkComponentMapping swizzle = {};    /* identity unless the DXGI format needs one (A8, B8G8R8X8) */
    UINT block = 1, bytes = 4;          /* block width (4 for BC) and bytes per block or texel */
    bool depth = false, stencil = false, typeless = false;
};
/* A DXGI format on Vulkan. `depth_bound`: a typeless format for a depth
 * buffer (R24G8, R16, R32), which is the depth format. */
FormatInfo Format(DXGI_FORMAT format, bool depth_bound = false);
/* The aspect a view of an image of `image` (depth/stencil) in `view` reads. */
VkImageAspectFlags ViewAspect(DXGI_FORMAT view, const FormatInfo &image);

/* ── Memory ─────────────────────────────────────────────────────────── */

struct Allocation {
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize offset = 0, size = 0;
    uint8_t *cpu = nullptr;           /* mapped, for host-visible memory */
    int block = -1;                   /* -1: a dedicated allocation */
    uint32_t type = 0;
};

/* Blocks of device memory, by memory type and by kind (buffers apart from
 * images, so their granularity never matters), handed out first fit. Vulkan
 * caps allocations at a few thousand; the renderer holds tens of thousands
 * of resources. */
class Memory {
public:
    void Init(VkPhysicalDevice physical, VkDevice device);
    /* `wanted` property flags required, `preferred` tried first. */
    bool Allocate(const VkMemoryRequirements &needs, VkMemoryPropertyFlags wanted, VkMemoryPropertyFlags preferred,
                  bool image, Allocation &out);
    void Free(const Allocation &allocation);
    size_t blocks() const { return blocks_.size(); }
    VkDeviceSize bytes() const { return bytes_; }
    bool coherent(uint32_t type) const;
private:
    struct Block {
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize size = 0;
        uint8_t *cpu = nullptr;
        uint32_t type = 0;
        bool image = false;
        std::map<VkDeviceSize, VkDeviceSize> free;   /* offset -> size */
    };
    bool Carve(Block &block, VkDeviceSize size, VkDeviceSize align, VkDeviceSize &offset);
    std::mutex lock_;
    VkDevice device_ = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties properties_ = {};
    std::vector<Block> blocks_;
    VkDeviceSize bytes_ = 0;
};

/* ── The engine ─────────────────────────────────────────────────────── */

/* A slice of upload memory, mapped. */
struct Upload {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
    uint8_t *cpu = nullptr;
};

/* What a resource was last used for, which decides the barrier before its
 * next use. */
enum Use : uint8_t { kNone, kRead, kColor, kDepth, kCopySource, kCopyTarget, kStorage };

class Engine {
public:
    bool Init(IDXGIAdapter1 *adapter);
    void Shutdown();
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkPhysicalDeviceProperties properties = {};
    VkPipelineCache pipeline_cache = VK_NULL_HANDLE;
    /* The pipeline cache on disk (RECOMP_VULKAN_PIPELINE_CACHE=0: not):
     * loaded at Init, saved now and then once `pipelines` has grown, and at
     * Shutdown. */
    void SavePipelineCache(size_t pipelines, bool now);
    Memory memory;
    bool custom_border = false, maintenance5 = false, d24s8 = false, a4r4g4b4 = false;
    /* Pipelines put together from parts made earlier, quickly (the generic
     * pixel shader's: nv2a_gfx_vulkan.cpp). RECOMP_VULKAN_PIPELINE_LIBRARY=0: not. */
    bool pipeline_library = false;
    float max_anisotropy = 1.0f;
    /* For GPU timers: the queue's timestamp bits (0: none), and whether
     * pipeline statistics and resetting queries from the CPU are on. */
    uint32_t timestamp_bits = 0;
    bool pipeline_statistics = false, host_query_reset = false, occlusion_precise = false;
    std::string device_name;
    bool lost = false;
    /* What the instance and the device were made with. */
    std::vector<const char *> instance_extensions, device_extensions;

    VkCommandBuffer cmd() const { return cmd_; }
    /* What is recorded so far submitted, and a new command buffer begun. */
    void Submit(VkSemaphore signal = VK_NULL_HANDLE);
    uint64_t pending() const { return value_ + 1; }
    uint64_t completed();
    uint64_t submitted() const { return value_; }
    void Wait(uint64_t value);
    void WaitIdle() { Submit(); Wait(value_); }
    size_t retired_count() const { return retired_.size(); }

    /* The next submission waits on `semaphore` (a swap chain image acquired),
     * and makes `image` GENERAL first. */
    void WaitFor(VkSemaphore semaphore, VkImage image);

    /* A command buffer submitted before the one being recorded: uploads of
     * resources' initial contents, and anything else that must come first.
     * It ends in a barrier making its writes visible to everything after. */
    VkCommandBuffer InitCmd();

    /* `size` bytes of upload memory for what is recorded now. */
    Upload Allocate(VkDeviceSize size, VkDeviceSize align = 256);
    /* Room in the ring for `size` bytes of Allocate calls (256-byte aligned at
     * most) that then do not wait: any waiting is done here. */
    void Reserve(VkDeviceSize size);
    VkDeviceSize ring_size() const { return ring_size_; }
    /* Run once the GPU is past what is recorded now (a destroy). */
    void Retire(std::function<void()> release);

    /* Small immutable buffers in slots of shared 4 MB buffers. */
    struct PoolSlot { int page = -1; uint32_t offset = 0; int size_class = 0; };
    static const VkDeviceSize kPoolLargest = 64 * 1024;
    bool AllocatePooled(VkDeviceSize bytes, PoolSlot &slot, Upload &where);
    void FreePooled(const PoolSlot &slot);
    size_t pool_pages() const { return pool_pages_.size(); }

    /* A buffer of its own in memory of `flags`, mapped when host-visible. */
    bool CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags flags,
                      VkMemoryPropertyFlags preferred, VkBuffer &buffer, Allocation &memory);
    void DestroyBuffer(VkBuffer buffer, const Allocation &memory);   /* now */

    /* Called before a command buffer is ended (the context ends rendering and
     * issues its barriers) and after a new one begins (it rebinds). */
    void (*on_end)(void *) = nullptr;
    void (*on_begin)(void *) = nullptr;
    void *callback_arg = nullptr;

    /* Unbound slots: t0-3 2D, t4-7 cube, t8-11 3D (as the renderer's shaders
     * declare them); a 64 KB buffer of zeros for unbound constants. */
    VkImageView null_views[16] = {};
    VkBuffer zero_buffer = VK_NULL_HANDLE;
    VkSampler default_sampler = VK_NULL_HANDLE;

private:
    bool PickDevice(IDXGIAdapter1 *adapter);
    bool CreateDevice();
    bool CreateNullResources();
    void Begin();
    void Release(uint64_t done);
    VkSemaphore timeline_ = VK_NULL_HANDLE;
    uint64_t value_ = 0;
    static const int kLists = 8;
    VkCommandPool pools_[kLists] = {};
    VkCommandBuffer cmds_[kLists] = {}, init_cmds_[kLists] = {};
    uint64_t list_value_[kLists] = {};
    int current_ = 0;
    VkCommandBuffer cmd_ = VK_NULL_HANDLE;
    bool init_open_ = false;
    VkSemaphore wait_semaphore_ = VK_NULL_HANDLE;
    VkImage wait_image_ = VK_NULL_HANDLE;
    /* The upload ring. */
    VkBuffer ring_ = VK_NULL_HANDLE;
    Allocation ring_memory_;
    VkDeviceSize ring_size_ = 0, ring_head_ = 0, ring_tail_ = 0;
    std::deque<std::pair<uint64_t, VkDeviceSize>> ring_marks_;
    std::deque<std::pair<uint64_t, std::function<void()>>> retired_;
    static const int kPoolClasses = 9;
    struct Page { VkBuffer buffer; Allocation memory; };
    std::vector<Page> pool_pages_;
    std::vector<std::pair<int, uint32_t>> pool_free_[kPoolClasses];
    std::deque<std::pair<uint64_t, PoolSlot>> pool_retired_;
    std::vector<std::pair<VkImage, Allocation>> null_images_;
    Allocation zero_memory_;
    VkDebugUtilsMessengerEXT messenger_ = VK_NULL_HANDLE;
};

/* Where a subresource (and plane: depth, then stencil) sits in a buffer laid
 * out for copies to and from an image. */
struct Footprint {
    VkDeviceSize offset = 0;
    UINT pitch = 0, rows = 0, row_bytes = 0;   /* rows of blocks */
    UINT width = 0, height = 0, depth = 1;     /* texels */
    UINT texel_bytes = 4;
    UINT mip = 0, layer = 0;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
};

/* What a buffer or texture is on Vulkan. */
struct ResourceData {
    VkBuffer buffer = VK_NULL_HANDLE;   /* a buffer: its own (null for dynamic and pooled ones) */
    VkImage image = VK_NULL_HANDLE;
    Allocation memory;
    Use use = kNone;
    bool is_image = false;
    VkDeviceSize bytes = 0;             /* a buffer's size */
    FormatInfo format;
    DXGI_FORMAT dxgi = DXGI_FORMAT_UNKNOWN;
    UINT width = 1, height = 1, depth = 1, mips = 1, layers = 1, samples = 1;
    bool three_d = false;
    UINT subresources = 1;
    /* A dynamic buffer: slices of chunks of its own, a new one at each discard. */
    bool dynamic = false;
    bool pooled = false;
    Engine::PoolSlot pool_slot;
    Upload current;
    struct Chunk {
        VkBuffer buffer = VK_NULL_HANDLE;
        Allocation memory;
        uint64_t value = 0;
    };
    std::vector<Chunk> chunks;
    int chunk = -1;
    VkDeviceSize slot_size = 0, slot_count = 0, slot = 0;
    /* A dynamic texture: written in an upload slice laid out by `footprints`,
     * copied into the image at Unmap. */
    bool dynamic_texture = false;
    VkDeviceSize footprint_total = 0;
    /* A staging resource: a host-visible buffer laid out by `footprints`
     * (planes after one another, as Direct3D 12's). */
    bool staging = false, readback = false;
    VkBuffer staging_buffer = VK_NULL_HANDLE;
    Allocation staging_memory;
    std::vector<Footprint> footprints;
    uint64_t copy_value = 0;
    UINT planes = 1;
    bool float_depth = false;           /* D32S8 standing in for D24S8 */
    /* Depth with stencil: D3D11 packs both in one texel; Vulkan copies each
     * aspect on its own. A staging one maps a packed copy. */
    std::vector<uint8_t> packed;
    std::vector<VkDeviceSize> packed_offset;
    std::vector<UINT> packed_pitch;
    std::vector<bool> packed_dirty;
    /* A swap chain's back buffer. */
    class SwapChain *chain = nullptr;
    /* All of it, for DLSS (Device::DlssBegin); made when first asked for. */
    VkImageView dlss_view = VK_NULL_HANDLE;
};

/* A dynamic buffer's next slice (a new one at each discard). */
bool RenameDynamic(Engine &engine, ResourceData &data);

/* The footprints of `data`'s subresources (planes after one another) in a
 * buffer laid out for copies; their total size. */
VkDeviceSize LayOut(const ResourceData &data, std::vector<Footprint> &footprints);
/* Between a depth-stencil subresource's two planes and D3D11's packed texels.
 * `float_depth`: the image is D32S8 standing in for D24S8. */
void ConvertPlanes(DXGI_FORMAT format, bool float_depth, uint8_t *base, const Footprint &depth,
                   const Footprint &stencil, uint8_t *packed, UINT pitch, bool to_packed);
UINT PackedTexelBytes(DXGI_FORMAT format);
/* The stage and access masks of a use, for a barrier. */
void UseMasks(Use use, VkPipelineStageFlags2 &stages, VkAccessFlags2 &access, bool as_source);


/* An image's (or a staging texture's) initial contents: D3D11_SUBRESOURCE_DATA's
 * layout, and gfx::SubresourceData's. */
struct ImageInit {
    const void *data;
    UINT pitch, slice;
};
enum ImageFlags : UINT {
    kImageDepthBound = 1u << 0,     /* a depth buffer (a typeless format is its depth format) */
    kImageRenderTarget = 1u << 1,
    kImageStorage = 1u << 2,
    kImageCube = 1u << 3,
    kImageStaging = 1u << 4,        /* a host-visible buffer laid out by footprints */
    kImageReadback = 1u << 5,       /* ... read by the CPU (cached memory) */
    kImageDynamic = 1u << 6,        /* rewritten whole through upload slices */
};
/* `data` made an image (or staging buffer) of `dxgi`, in GENERAL, its initial
 * contents copied in ahead of what is recorded next. */
HRESULT CreateImage(Engine &engine, ResourceData &data, VkImageType type, DXGI_FORMAT dxgi, UINT width, UINT height,
                    UINT depth, UINT mips, UINT layers, UINT samples, UINT flags, const ImageInit *initial);
/* What `data` holds, let go once the GPU is past what is recorded now. */
void RetireData(Engine &engine, ResourceData &data);
VkImageView MakeView(Engine &engine, VkImage image, VkImageViewType type, VkFormat format, VkComponentMapping swizzle,
                     VkImageSubresourceRange range);

}  // namespace vkl
