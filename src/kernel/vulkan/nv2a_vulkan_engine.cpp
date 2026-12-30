/* The Vulkan engine (nv2a_vulkan_engine.h): the loader, formats, memory,
 * the command buffers, the upload ring and the buffer pool. */
#include "nv2a_vulkan_engine.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#ifdef _WIN32
#include <d3d12.h>
#include <intrin.h>
#endif
#include <mutex>
#include <thread>

/* ── The loader ─────────────────────────────────────────────────────── */

namespace vkl {

#define VKL_DEFINE(name) PFN_##name name = nullptr;
VKL_GLOBAL(VKL_DEFINE)
VKL_INSTANCE(VKL_DEFINE)
VKL_INSTANCE_OPTIONAL(VKL_DEFINE)
VKL_DEVICE(VKL_DEFINE)
#undef VKL_DEFINE

static PFN_vkGetInstanceProcAddr get_instance_proc;

bool LoadGlobal()
{
    static bool loaded, tried;
    if (tried) return loaded;
    tried = true;
#ifdef _WIN32
    HMODULE module = LoadLibraryW(L"vulkan-1.dll");
#else
    HMODULE module = LoadLibraryW(L"libvulkan.so.1");
#endif
    if (!module) return false;
    get_instance_proc = (PFN_vkGetInstanceProcAddr)GetProcAddress(module, "vkGetInstanceProcAddr");
    if (!get_instance_proc) return false;
#define VKL_LOAD(name) name = (PFN_##name)get_instance_proc(nullptr, #name); if (!name) return false;
    VKL_GLOBAL(VKL_LOAD)
#undef VKL_LOAD
    loaded = true;
    return true;
}

bool LoadInstance(VkInstance instance)
{
    bool all = true;
#define VKL_LOAD(name) name = (PFN_##name)get_instance_proc(instance, #name); \
    if (!name) { std::fprintf(stderr, "[VULKAN] no %s\n", #name); all = false; }
    VKL_INSTANCE(VKL_LOAD)
#undef VKL_LOAD
#define VKL_LOAD(name) name = (PFN_##name)get_instance_proc(instance, #name);
    VKL_INSTANCE_OPTIONAL(VKL_LOAD)
#undef VKL_LOAD
    return all;
}

PFN_vkGetInstanceProcAddr InstanceProc() { return get_instance_proc; }

bool LoadDevice(VkDevice device)
{
    bool all = true;
#define VKL_LOAD(name) name = (PFN_##name)vkGetDeviceProcAddr(device, #name); \
    if (!name) { std::fprintf(stderr, "[VULKAN] no %s\n", #name); all = false; }
    VKL_DEVICE(VKL_LOAD)
#undef VKL_LOAD
    return all;
}

const char *ResultName(VkResult result)
{
    switch (result) {
    case VK_SUCCESS: return "success";
    case VK_NOT_READY: return "not ready";
    case VK_TIMEOUT: return "timeout";
    case VK_SUBOPTIMAL_KHR: return "suboptimal";
    case VK_ERROR_OUT_OF_HOST_MEMORY: return "out of host memory";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "out of device memory";
    case VK_ERROR_INITIALIZATION_FAILED: return "initialization failed";
    case VK_ERROR_DEVICE_LOST: return "device lost";
    case VK_ERROR_EXTENSION_NOT_PRESENT: return "extension not present";
    case VK_ERROR_FEATURE_NOT_PRESENT: return "feature not present";
    case VK_ERROR_INCOMPATIBLE_DRIVER: return "incompatible driver";
    case VK_ERROR_FORMAT_NOT_SUPPORTED: return "format not supported";
    case VK_ERROR_OUT_OF_DATE_KHR: return "out of date";
    case VK_ERROR_SURFACE_LOST_KHR: return "surface lost";
    default: return "error";
    }
}

/* ── Bookkeeping ────────────────────────────────────────────────────── */

bool g_trace = std::getenv("RECOMP_VULKAN_TRACE") != nullptr;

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

/* ── Formats ────────────────────────────────────────────────────────── */

const VkComponentMapping kIdentity = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                             VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};

FormatInfo Format(DXGI_FORMAT format, bool depth_bound)
{
    FormatInfo f;
    f.swizzle = kIdentity;
    auto set = [&](VkFormat v, UINT bytes) { f.format = v; f.bytes = bytes; };
    switch (format) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: f.typeless = true; [[fallthrough]];
    case DXGI_FORMAT_R32G32B32A32_FLOAT: set(VK_FORMAT_R32G32B32A32_SFLOAT, 16); break;
    case DXGI_FORMAT_R32G32B32A32_UINT: set(VK_FORMAT_R32G32B32A32_UINT, 16); break;
    case DXGI_FORMAT_R32G32B32A32_SINT: set(VK_FORMAT_R32G32B32A32_SINT, 16); break;
    case DXGI_FORMAT_R32G32B32_FLOAT: set(VK_FORMAT_R32G32B32_SFLOAT, 12); break;
    case DXGI_FORMAT_R32G32B32_UINT: set(VK_FORMAT_R32G32B32_UINT, 12); break;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: f.typeless = true; [[fallthrough]];
    case DXGI_FORMAT_R16G16B16A16_FLOAT: set(VK_FORMAT_R16G16B16A16_SFLOAT, 8); break;
    case DXGI_FORMAT_R16G16B16A16_UNORM: set(VK_FORMAT_R16G16B16A16_UNORM, 8); break;
    case DXGI_FORMAT_R16G16B16A16_SNORM: set(VK_FORMAT_R16G16B16A16_SNORM, 8); break;
    case DXGI_FORMAT_R16G16B16A16_UINT: set(VK_FORMAT_R16G16B16A16_UINT, 8); break;
    case DXGI_FORMAT_R16G16B16A16_SINT: set(VK_FORMAT_R16G16B16A16_SINT, 8); break;
    case DXGI_FORMAT_R32G32_TYPELESS: f.typeless = true; [[fallthrough]];
    case DXGI_FORMAT_R32G32_FLOAT: set(VK_FORMAT_R32G32_SFLOAT, 8); break;
    case DXGI_FORMAT_R32G32_UINT: set(VK_FORMAT_R32G32_UINT, 8); break;
    case DXGI_FORMAT_R32G32_SINT: set(VK_FORMAT_R32G32_SINT, 8); break;
    case DXGI_FORMAT_R32G8X24_TYPELESS: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
        set(VK_FORMAT_D32_SFLOAT_S8_UINT, 8); f.depth = f.stencil = true; break;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: f.typeless = true; [[fallthrough]];
    case DXGI_FORMAT_R10G10B10A2_UNORM: set(VK_FORMAT_A2B10G10R10_UNORM_PACK32, 4); break;
    case DXGI_FORMAT_R10G10B10A2_UINT: set(VK_FORMAT_A2B10G10R10_UINT_PACK32, 4); break;
    case DXGI_FORMAT_R11G11B10_FLOAT: set(VK_FORMAT_B10G11R11_UFLOAT_PACK32, 4); break;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: f.typeless = true; [[fallthrough]];
    case DXGI_FORMAT_R8G8B8A8_UNORM: set(VK_FORMAT_R8G8B8A8_UNORM, 4); break;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: set(VK_FORMAT_R8G8B8A8_SRGB, 4); break;
    case DXGI_FORMAT_R8G8B8A8_UINT: set(VK_FORMAT_R8G8B8A8_UINT, 4); break;
    case DXGI_FORMAT_R8G8B8A8_SNORM: set(VK_FORMAT_R8G8B8A8_SNORM, 4); break;
    case DXGI_FORMAT_R8G8B8A8_SINT: set(VK_FORMAT_R8G8B8A8_SINT, 4); break;
    case DXGI_FORMAT_R16G16_TYPELESS: f.typeless = true; [[fallthrough]];
    case DXGI_FORMAT_R16G16_FLOAT: set(VK_FORMAT_R16G16_SFLOAT, 4); break;
    case DXGI_FORMAT_R16G16_UNORM: set(VK_FORMAT_R16G16_UNORM, 4); break;
    case DXGI_FORMAT_R16G16_UINT: set(VK_FORMAT_R16G16_UINT, 4); break;
    case DXGI_FORMAT_R16G16_SNORM: set(VK_FORMAT_R16G16_SNORM, 4); break;
    case DXGI_FORMAT_R16G16_SINT: set(VK_FORMAT_R16G16_SINT, 4); break;
    case DXGI_FORMAT_R32_TYPELESS:
        if (depth_bound) { set(VK_FORMAT_D32_SFLOAT, 4); f.depth = true; }
        else { set(VK_FORMAT_R32_SFLOAT, 4); f.typeless = true; }
        break;
    case DXGI_FORMAT_D32_FLOAT: set(VK_FORMAT_D32_SFLOAT, 4); f.depth = true; break;
    case DXGI_FORMAT_R32_FLOAT: set(VK_FORMAT_R32_SFLOAT, 4); break;
    case DXGI_FORMAT_R32_UINT: set(VK_FORMAT_R32_UINT, 4); break;
    case DXGI_FORMAT_R32_SINT: set(VK_FORMAT_R32_SINT, 4); break;
    case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        set(VK_FORMAT_D24_UNORM_S8_UINT, 4); f.depth = f.stencil = true; break;
    case DXGI_FORMAT_R8G8_TYPELESS: f.typeless = true; [[fallthrough]];
    case DXGI_FORMAT_R8G8_UNORM: set(VK_FORMAT_R8G8_UNORM, 2); break;
    case DXGI_FORMAT_R8G8_UINT: set(VK_FORMAT_R8G8_UINT, 2); break;
    case DXGI_FORMAT_R8G8_SNORM: set(VK_FORMAT_R8G8_SNORM, 2); break;
    case DXGI_FORMAT_R8G8_SINT: set(VK_FORMAT_R8G8_SINT, 2); break;
    case DXGI_FORMAT_R16_TYPELESS:
        if (depth_bound) { set(VK_FORMAT_D16_UNORM, 2); f.depth = true; }
        else { set(VK_FORMAT_R16_UNORM, 2); f.typeless = true; }
        break;
    case DXGI_FORMAT_D16_UNORM: set(VK_FORMAT_D16_UNORM, 2); f.depth = true; break;
    case DXGI_FORMAT_R16_FLOAT: set(VK_FORMAT_R16_SFLOAT, 2); break;
    case DXGI_FORMAT_R16_UNORM: set(VK_FORMAT_R16_UNORM, 2); break;
    case DXGI_FORMAT_R16_UINT: set(VK_FORMAT_R16_UINT, 2); break;
    case DXGI_FORMAT_R16_SNORM: set(VK_FORMAT_R16_SNORM, 2); break;
    case DXGI_FORMAT_R16_SINT: set(VK_FORMAT_R16_SINT, 2); break;
    case DXGI_FORMAT_R8_TYPELESS: f.typeless = true; [[fallthrough]];
    case DXGI_FORMAT_R8_UNORM: set(VK_FORMAT_R8_UNORM, 1); break;
    case DXGI_FORMAT_R8_UINT: set(VK_FORMAT_R8_UINT, 1); break;
    case DXGI_FORMAT_R8_SNORM: set(VK_FORMAT_R8_SNORM, 1); break;
    case DXGI_FORMAT_R8_SINT: set(VK_FORMAT_R8_SINT, 1); break;
    case DXGI_FORMAT_A8_UNORM:
        set(VK_FORMAT_R8_UNORM, 1);
        f.swizzle = {VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R};
        break;
    case DXGI_FORMAT_BC1_TYPELESS: f.typeless = true; [[fallthrough]];
    case DXGI_FORMAT_BC1_UNORM: set(VK_FORMAT_BC1_RGBA_UNORM_BLOCK, 8); f.block = 4; break;
    case DXGI_FORMAT_BC1_UNORM_SRGB: set(VK_FORMAT_BC1_RGBA_SRGB_BLOCK, 8); f.block = 4; break;
    case DXGI_FORMAT_BC2_TYPELESS: f.typeless = true; [[fallthrough]];
    case DXGI_FORMAT_BC2_UNORM: set(VK_FORMAT_BC2_UNORM_BLOCK, 16); f.block = 4; break;
    case DXGI_FORMAT_BC2_UNORM_SRGB: set(VK_FORMAT_BC2_SRGB_BLOCK, 16); f.block = 4; break;
    case DXGI_FORMAT_BC3_TYPELESS: f.typeless = true; [[fallthrough]];
    case DXGI_FORMAT_BC3_UNORM: set(VK_FORMAT_BC3_UNORM_BLOCK, 16); f.block = 4; break;
    case DXGI_FORMAT_BC3_UNORM_SRGB: set(VK_FORMAT_BC3_SRGB_BLOCK, 16); f.block = 4; break;
    case DXGI_FORMAT_BC7_UNORM: set(VK_FORMAT_BC7_UNORM_BLOCK, 16); f.block = 4; break;
    case DXGI_FORMAT_BC4_UNORM: set(VK_FORMAT_BC4_UNORM_BLOCK, 8); f.block = 4; break;
    case DXGI_FORMAT_BC5_UNORM: set(VK_FORMAT_BC5_UNORM_BLOCK, 16); f.block = 4; break;
    case DXGI_FORMAT_B5G6R5_UNORM: set(VK_FORMAT_R5G6B5_UNORM_PACK16, 2); break;
    case DXGI_FORMAT_B5G5R5A1_UNORM: set(VK_FORMAT_A1R5G5B5_UNORM_PACK16, 2); break;
    case DXGI_FORMAT_B4G4R4A4_UNORM: set(VK_FORMAT_A4R4G4B4_UNORM_PACK16, 2); break;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: f.typeless = true; [[fallthrough]];
    case DXGI_FORMAT_B8G8R8A8_UNORM: set(VK_FORMAT_B8G8R8A8_UNORM, 4); break;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: set(VK_FORMAT_B8G8R8A8_SRGB, 4); break;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: f.typeless = true; [[fallthrough]];
    case DXGI_FORMAT_B8G8R8X8_UNORM:
        set(VK_FORMAT_B8G8R8A8_UNORM, 4);
        f.swizzle.a = VK_COMPONENT_SWIZZLE_ONE;
        break;
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        set(VK_FORMAT_B8G8R8A8_SRGB, 4);
        f.swizzle.a = VK_COMPONENT_SWIZZLE_ONE;
        break;
    default: break;
    }
    return f;
}

VkImageAspectFlags ViewAspect(DXGI_FORMAT view, const FormatInfo &image)
{
    if (!image.depth) return VK_IMAGE_ASPECT_COLOR_BIT;
    if (view == DXGI_FORMAT_X24_TYPELESS_G8_UINT || view == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT)
        return VK_IMAGE_ASPECT_STENCIL_BIT;
    return VK_IMAGE_ASPECT_DEPTH_BIT;
}

/* D24S8: depth in a texel's low 3 bytes, stencil in its top byte. D32S8: a
 * float, then the stencil byte, then 3 unused. */
static bool depth32_stencil(DXGI_FORMAT format)
{
    return format == DXGI_FORMAT_R32G8X24_TYPELESS || format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
           format == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS || format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
}

UINT PackedTexelBytes(DXGI_FORMAT format) { return depth32_stencil(format) ? 8 : 4; }

void ConvertPlanes(DXGI_FORMAT format, bool float_depth, uint8_t *base, const Footprint &depth, const Footprint &stencil,
                   uint8_t *packed, UINT pitch, bool to_packed)
{
    bool wide = depth32_stencil(format);
    UINT texel = wide ? 8 : 4, depth_bytes = wide ? 4 : 3;
    for (UINT y = 0; y < depth.rows; y++) {
        uint8_t *d = base + depth.offset + (VkDeviceSize)y * depth.pitch;
        uint8_t *s = base + stencil.offset + (VkDeviceSize)y * stencil.pitch;
        uint8_t *p = packed + (VkDeviceSize)y * pitch;
        for (UINT x = 0; x < depth.width; x++, p += texel, d += 4, s++) {
            if (float_depth && !wide) {   /* a float depth plane standing in for 24-bit unorm */
                if (to_packed) {
                    float value;
                    std::memcpy(&value, d, 4);
                    uint32_t unorm = (uint32_t)std::lround(std::clamp(value, 0.0f, 1.0f) * 16777215.0);
                    std::memcpy(p, &unorm, 3);
                    p[3] = *s;
                } else {
                    uint32_t unorm = 0;
                    std::memcpy(&unorm, p, 3);
                    float value = (float)(unorm / 16777215.0);
                    std::memcpy(d, &value, 4);
                    *s = p[3];
                }
                continue;
            }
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

VkDeviceSize LayOut(const ResourceData &data, std::vector<Footprint> &footprints)
{
    footprints.clear();
    VkDeviceSize total = 0;
    for (UINT plane = 0; plane < data.planes; plane++)
        for (UINT s = 0; s < data.subresources; s++) {
            Footprint f;
            f.mip = data.three_d ? s : s % data.mips;
            f.layer = data.three_d ? 0 : s / data.mips;
            f.width = std::max(data.width >> f.mip, 1u);
            f.height = std::max(data.height >> f.mip, 1u);
            f.depth = data.three_d ? std::max(data.depth >> f.mip, 1u) : 1;
            UINT block = data.format.block;
            if (data.planes == 2) {
                f.aspect = plane ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
                f.texel_bytes = plane ? 1 : 4;
            } else {
                f.aspect = data.format.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
                f.texel_bytes = data.format.bytes;
            }
            UINT columns = (f.width + block - 1) / block;
            f.rows = (f.height + block - 1) / block;
            f.row_bytes = columns * f.texel_bytes;
            f.pitch = (f.row_bytes + 255) & ~255u;
            f.offset = (total + 511) & ~511ull;
            total = f.offset + (VkDeviceSize)f.pitch * f.rows * f.depth;
            footprints.push_back(f);
        }
    return total;
}

void UseMasks(Use use, VkPipelineStageFlags2 &stages, VkAccessFlags2 &access, bool as_source)
{
    switch (use) {
    case kRead:
        stages = VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                 VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                 VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        access = as_source ? 0 : (VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_UNIFORM_READ_BIT |
                                  VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT);
        return;
    case kColor:
        stages = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        access = as_source ? VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT
                           : (VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        return;
    case kDepth:
        stages = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        access = as_source ? VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                           : (VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        return;
    case kCopySource:
        stages = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        access = as_source ? 0 : VK_ACCESS_2_TRANSFER_READ_BIT;
        return;
    case kCopyTarget:
        stages = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        access = as_source ? VK_ACCESS_2_TRANSFER_WRITE_BIT : (VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT);
        return;
    case kStorage:
        stages = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        access = as_source ? VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT
                           : (VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        return;
    default:
        stages = 0;
        access = 0;
        return;
    }
}

/* ── Memory ─────────────────────────────────────────────────────────── */

void Memory::Init(VkPhysicalDevice physical, VkDevice device)
{
    device_ = device;
    vkGetPhysicalDeviceMemoryProperties(physical, &properties_);
}

bool Memory::coherent(uint32_t type) const
{
    return (properties_.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
}

bool Memory::Carve(Block &block, VkDeviceSize size, VkDeviceSize align, VkDeviceSize &offset)
{
    for (auto it = block.free.begin(); it != block.free.end(); ++it) {
        VkDeviceSize start = it->first, length = it->second;
        VkDeviceSize at = (start + align - 1) / align * align;
        if (at + size > start + length) continue;
        block.free.erase(it);
        if (at > start) block.free[start] = at - start;
        if (at + size < start + length) block.free[at + size] = start + length - (at + size);
        offset = at;
        return true;
    }
    return false;
}

bool Memory::Allocate(const VkMemoryRequirements &needs, VkMemoryPropertyFlags wanted, VkMemoryPropertyFlags preferred,
                      bool image, Allocation &out)
{
    std::lock_guard<std::mutex> hold(lock_);
    bool host = (wanted & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
    VkDeviceSize block_size = host ? (16ull << 20) : (64ull << 20);
    VkDeviceSize align = std::max<VkDeviceSize>(needs.alignment, 16);
    for (int pass = 0; pass < 2; pass++) {
        VkMemoryPropertyFlags flags = pass ? wanted : (wanted | preferred);
        if (pass && !preferred) break;
        for (uint32_t type = 0; type < properties_.memoryTypeCount; type++) {
            if (!(needs.memoryTypeBits & (1u << type))) continue;
            if ((properties_.memoryTypes[type].propertyFlags & flags) != flags) continue;
            /* Large ones on their own. */
            if (needs.size > block_size / 2) {
                VkMemoryAllocateInfo info = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, needs.size, type};
                VkDeviceMemory memory;
                if (vkAllocateMemory(device_, &info, nullptr, &memory) != VK_SUCCESS) continue;
                out = Allocation();
                out.memory = memory; out.size = needs.size; out.type = type; out.block = -1;
                if (host && vkMapMemory(device_, memory, 0, VK_WHOLE_SIZE, 0, (void **)&out.cpu) != VK_SUCCESS) {
                    vkFreeMemory(device_, memory, nullptr);
                    continue;
                }
                bytes_ += needs.size;
                return true;
            }
            for (int index = 0; index < (int)blocks_.size(); index++) {
                Block &b = blocks_[index];
                if (b.type != type || b.image != image || !b.memory) continue;
                /* A GPU with one kind of memory for everything (integrated ones,
                 * software) has blocks of this type made for the GPU alone. */
                if (host && !b.cpu) continue;
                VkDeviceSize offset;
                if (Carve(b, needs.size, align, offset)) {
                    out = Allocation();
                    out.memory = b.memory; out.offset = offset; out.size = needs.size; out.block = index; out.type = type;
                    out.cpu = b.cpu ? b.cpu + offset : nullptr;
                    return true;
                }
            }
            VkMemoryAllocateInfo info = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, block_size, type};
            Block b;
            if (vkAllocateMemory(device_, &info, nullptr, &b.memory) != VK_SUCCESS) continue;
            if (host && vkMapMemory(device_, b.memory, 0, VK_WHOLE_SIZE, 0, (void **)&b.cpu) != VK_SUCCESS) {
                vkFreeMemory(device_, b.memory, nullptr);
                continue;
            }
            b.size = block_size; b.type = type; b.image = image;
            b.free[0] = block_size;
            bytes_ += block_size;
            int index = -1;
            for (int i = 0; i < (int)blocks_.size(); i++)
                if (!blocks_[i].memory) { index = i; break; }
            if (index < 0) { index = (int)blocks_.size(); blocks_.push_back(Block()); }
            blocks_[index] = std::move(b);
            VkDeviceSize offset = 0;
            Carve(blocks_[index], needs.size, align, offset);
            out = Allocation();
            out.memory = blocks_[index].memory; out.offset = offset; out.size = needs.size; out.block = index;
            out.type = type;
            out.cpu = blocks_[index].cpu ? blocks_[index].cpu + offset : nullptr;
            return true;
        }
    }
    std::fprintf(stderr, "[VULKAN] no memory for %llu bytes (types 0x%X, flags 0x%X)\n",
                 (unsigned long long)needs.size, needs.memoryTypeBits, (unsigned)wanted);
    return false;
}

void Memory::Free(const Allocation &a)
{
    if (!a.memory) return;
    std::lock_guard<std::mutex> hold(lock_);
    if (a.block < 0) {
        vkFreeMemory(device_, a.memory, nullptr);
        bytes_ -= a.size;
        return;
    }
    Block &b = blocks_[a.block];
    VkDeviceSize start = a.offset, size = a.size;
    auto next = b.free.lower_bound(start);
    if (next != b.free.end() && start + size == next->first) {
        size += next->second;
        next = b.free.erase(next);
    }
    if (next != b.free.begin()) {
        auto previous = std::prev(next);
        if (previous->first + previous->second == start) {
            start = previous->first;
            size += previous->second;
            b.free.erase(previous);
        }
    }
    b.free[start] = size;
}

/* ── The engine ─────────────────────────────────────────────────────── */

static const VkDeviceSize kRingSize = 128ull << 20;

static VKAPI_ATTR VkBool32 VKAPI_CALL debug_message(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                                     VkDebugUtilsMessageTypeFlagsEXT,
                                                     const VkDebugUtilsMessengerCallbackDataEXT *data, void *)
{
    static std::atomic<int> shown{0};
    if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT && shown++ < 300)
        std::fprintf(stderr, "[VULKAN-DEBUG] %s\n", data->pMessage);
    return VK_FALSE;
}

static bool has_extension(const std::vector<VkExtensionProperties> &list, const char *name)
{
    for (auto &e : list)
        if (!std::strcmp(e.extensionName, name)) return true;
    return false;
}

/* What NVIDIA DLSS asks of a Vulkan instance and device (dlss_bridge.dll
 * checks it against NVIDIA's own list, and names anything missing). Asked for
 * where the GPU has them, and on NVIDIA alone. */
#ifdef _WIN32
static const char *const k_dlss_instance_extensions[] = {
    VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME,
    VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME};
static const char *const k_dlss_device_extensions[] = {
    VK_NVX_BINARY_IMPORT_EXTENSION_NAME, VK_NVX_IMAGE_VIEW_HANDLE_EXTENSION_NAME,
    VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
    "VK_KHR_external_memory_win32", VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME, "VK_KHR_external_semaphore_win32",
    VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME, VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME};
#endif   /* no DLSS on Linux */
static const uint32_t kNvidia = 0x10DE;

/* The pipeline cache's file: in the shader cache folder, one per kind of
 * GPU. The driver checks a cache it is given, but one of another GPU or
 * driver is left out here before it gets that far. */
extern "C" const wchar_t *nv2a_shader_cache_directory(void);

static std::wstring pipeline_cache_path(const VkPhysicalDeviceProperties &properties)
{
    const char *setting = std::getenv("RECOMP_VULKAN_PIPELINE_CACHE");
    const wchar_t *directory = nv2a_shader_cache_directory();
    if ((setting && *setting == '0') || !directory || !*directory) return std::wstring();
    wchar_t name[64];
    std::swprintf(name, 64, L"\\vulkan_pipelines_%04x_%04x.bin", properties.vendorID, properties.deviceID);
    return std::wstring(directory) + name;
}

static std::vector<uint8_t> load_pipeline_cache(const VkPhysicalDeviceProperties &properties)
{
    std::vector<uint8_t> data;
    std::wstring path = pipeline_cache_path(properties);
    if (path.empty()) return data;
    FILE *file = _wfopen(path.c_str(), L"rb");
    if (!file) return data;
    std::fseek(file, 0, SEEK_END);
    long size = std::ftell(file);
    std::fseek(file, 0, SEEK_SET);
    if (size >= 32 && size < (256l << 20)) {
        data.resize((size_t)size);
        if (std::fread(data.data(), 1, data.size(), file) != data.size()) data.clear();
    }
    std::fclose(file);
    /* Its header: length, version 1, vendor, device, the driver's cache UUID. */
    uint32_t header[4] = {};
    if (data.size() >= 32) std::memcpy(header, data.data(), sizeof header);
    if (data.size() < 32 || header[0] < 32 || header[1] != VK_PIPELINE_CACHE_HEADER_VERSION_ONE ||
            header[2] != properties.vendorID || header[3] != properties.deviceID ||
            std::memcmp(data.data() + 16, properties.pipelineCacheUUID, VK_UUID_SIZE)) {
        if (!data.empty()) std::fprintf(stderr, "[VULKAN] the saved pipeline cache is another GPU's or driver's; not used\n");
        data.clear();
        return data;
    }
    std::fprintf(stderr, "[VULKAN] pipeline cache: %zu KB loaded\n", data.size() / 1024);
    return data;
}

void Engine::SavePipelineCache(size_t pipelines, bool now)
{
    static std::atomic<bool> saving{false};
    static size_t saved_pipelines = 0;
    static ULONGLONG next = 0;
    if (!pipeline_cache || !device) return;
    if (!now) {
        ULONGLONG tick = GetTickCount64();
        if (pipelines == saved_pipelines || tick < next) return;
        next = tick + 10000;
    }
    std::wstring path = pipeline_cache_path(properties);
    if (path.empty() || saving.exchange(true)) return;
    saved_pipelines = pipelines;
    /* The cache may be read while pipelines are made from it (the driver
     * guards it); the writing is on a thread of its own, but for the last. */
    VkDevice owner = device;
    VkPipelineCache cache = pipeline_cache;
    auto write = [owner, cache, path]() {
        size_t size = 0;
        std::vector<uint8_t> data;
        if (vkGetPipelineCacheData(owner, cache, &size, nullptr) == VK_SUCCESS && size) {
            data.resize(size);
            if (vkGetPipelineCacheData(owner, cache, &size, data.data()) != VK_SUCCESS) data.clear();
            else data.resize(size);
        }
        if (!data.empty()) {
            std::wstring temporary = path + L".tmp";
            FILE *file = _wfopen(temporary.c_str(), L"wb");
            bool written = file && std::fwrite(data.data(), 1, data.size(), file) == data.size();
            if (file) written = std::fclose(file) == 0 && written;
            if (written) MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
            else DeleteFileW(temporary.c_str());
        }
        saving = false;
    };
    if (now) write();
    else std::thread(write).detach();
}

bool Engine::Init(IDXGIAdapter1 *adapter)
{
    if (!LoadGlobal()) { std::fprintf(stderr, "[VULKAN] no Vulkan loader\n"); return false; }
    uint32_t version = VK_API_VERSION_1_0;
    vkEnumerateInstanceVersion(&version);
    if (version < VK_API_VERSION_1_3) {
        std::fprintf(stderr, "[VULKAN] the loader is Vulkan %u.%u: 1.3 is needed\n", VK_API_VERSION_MAJOR(version),
                     VK_API_VERSION_MINOR(version));
        return false;
    }
    bool debug = std::getenv("RECOMP_VULKAN_DEBUG") != nullptr;
    uint32_t count = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> present(count);
    vkEnumerateInstanceExtensionProperties(nullptr, &count, present.data());
    std::vector<const char *> &extensions = instance_extensions;
#ifdef _WIN32
    extensions = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
    for (const char *name : k_dlss_instance_extensions)
#else
    extensions = {VK_KHR_SURFACE_EXTENSION_NAME};
    /* Whichever the window's surface turns out to need (SDL's choice). */
    for (const char *name : {"VK_KHR_xlib_surface", "VK_KHR_xcb_surface", "VK_KHR_wayland_surface", "VK_KHR_display"})
#endif
        if (has_extension(present, name)) extensions.push_back(name);
    std::vector<const char *> layers;
    if (debug) {
        if (has_extension(present, VK_EXT_DEBUG_UTILS_EXTENSION_NAME))
            extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        vkEnumerateInstanceLayerProperties(&count, nullptr);
        std::vector<VkLayerProperties> available(count);
        vkEnumerateInstanceLayerProperties(&count, available.data());
        bool found = false;
        for (auto &l : available)
            if (!std::strcmp(l.layerName, "VK_LAYER_KHRONOS_validation")) found = true;
        if (found) layers.push_back("VK_LAYER_KHRONOS_validation");
        std::fprintf(stderr, "[VULKAN] validation layer: %s\n", found ? "on" : "not installed (the Vulkan SDK has it)");
    }
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "xboxrecomp";
    app.pEngineName = "xboxrecomp nv2a";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo info = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    info.pApplicationInfo = &app;
    info.enabledExtensionCount = (uint32_t)extensions.size();
    info.ppEnabledExtensionNames = extensions.data();
    info.enabledLayerCount = (uint32_t)layers.size();
    info.ppEnabledLayerNames = layers.data();
    VkResult result = vkCreateInstance(&info, nullptr, &instance);
    if (result != VK_SUCCESS) {
        std::fprintf(stderr, "[VULKAN] no instance: %s\n", ResultName(result));
        return false;
    }
    if (!LoadInstance(instance)) return false;
    if (debug && vkCreateDebugUtilsMessengerEXT) {
        VkDebugUtilsMessengerCreateInfoEXT m = {VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
        m.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        m.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                        VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        m.pfnUserCallback = debug_message;
        vkCreateDebugUtilsMessengerEXT(instance, &m, nullptr, &messenger_);
    }
    if (!PickDevice(adapter) || !CreateDevice()) return false;
    memory.Init(physical, device);
    VkSemaphoreTypeCreateInfo timeline = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    VkSemaphoreCreateInfo semaphore = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &timeline};
    if (vkCreateSemaphore(device, &semaphore, nullptr, &timeline_) != VK_SUCCESS) return false;
    for (int i = 0; i < kLists; i++) {
        VkCommandPoolCreateInfo pool = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pool.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        pool.queueFamilyIndex = family;
        if (vkCreateCommandPool(device, &pool, nullptr, &pools_[i]) != VK_SUCCESS) return false;
        VkCommandBuffer two[2];
        VkCommandBufferAllocateInfo allocate = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pools_[i],
                                                VK_COMMAND_BUFFER_LEVEL_PRIMARY, 2};
        if (vkAllocateCommandBuffers(device, &allocate, two) != VK_SUCCESS) return false;
        cmds_[i] = two[0];
        init_cmds_[i] = two[1];
    }
    VkPipelineCacheCreateInfo cache = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    std::vector<uint8_t> saved = load_pipeline_cache(properties);
    cache.initialDataSize = saved.size();
    cache.pInitialData = saved.empty() ? nullptr : saved.data();
    if (vkCreatePipelineCache(device, &cache, nullptr, &pipeline_cache) != VK_SUCCESS && !saved.empty()) {
        std::fprintf(stderr, "[VULKAN] the saved pipeline cache was refused; starting a new one\n");
        cache.initialDataSize = 0;
        cache.pInitialData = nullptr;
        vkCreatePipelineCache(device, &cache, nullptr, &pipeline_cache);
    }
    if (!CreateBuffer(kRingSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                     VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0, ring_, ring_memory_))
        return false;
    ring_size_ = kRingSize;
    Begin();
    if (!CreateNullResources()) return false;
    return true;
}

bool Engine::PickDevice(IDXGIAdapter1 *adapter)
{
    DXGI_ADAPTER_DESC1 wanted = {};
    bool have_luid = adapter && SUCCEEDED(adapter->GetDesc1(&wanted));
    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(instance, &count, devices.data());
#ifndef _WIN32
    /* No DXGI adapter here: RECOMP_GPU_ADAPTER=<part of its name>, else a
     * discrete GPU, an integrated one, and a software renderer last. */
    const char *part = std::getenv("RECOMP_GPU_ADAPTER");
    auto rank = [part](VkPhysicalDevice d) {
        VkPhysicalDeviceProperties p = {};
        vkGetPhysicalDeviceProperties(d, &p);
        for (const char *at = p.deviceName; part && *part && *at; at++)
            if (!_strnicmp(at, part, std::strlen(part))) return 0;
        return p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 1
             : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2
             : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ? 4 : 3;
    };
    std::stable_sort(devices.begin(), devices.end(),
                     [&rank](VkPhysicalDevice a, VkPhysicalDevice b) { return rank(a) < rank(b); });
#endif
    VkPhysicalDevice by_luid = VK_NULL_HANDLE, discrete = VK_NULL_HANDLE, any = VK_NULL_HANDLE;
    for (VkPhysicalDevice d : devices) {
        VkPhysicalDeviceIDProperties id = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 p = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
        vkGetPhysicalDeviceProperties2(d, &p);
        if (p.properties.apiVersion < VK_API_VERSION_1_3) continue;
        if (have_luid && id.deviceLUIDValid && !std::memcmp(id.deviceLUID, &wanted.AdapterLuid, VK_LUID_SIZE)) by_luid = d;
        if (p.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU && !discrete) discrete = d;
        if (!any) any = d;
    }
#ifdef _WIN32
    physical = by_luid ? by_luid : discrete ? discrete : any;
#else
    (void)discrete;
    physical = by_luid ? by_luid : any;   /* the best of them, sorted above */
#endif
    if (!physical) { std::fprintf(stderr, "[VULKAN] no GPU with Vulkan 1.3\n"); return false; }
    vkGetPhysicalDeviceProperties(physical, &properties);
    device_name = properties.deviceName;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
    for (family = 0; family < count; family++)
        if ((families[family].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
            (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))
            break;
    if (family == count) { std::fprintf(stderr, "[VULKAN] no graphics queue\n"); return false; }
    timestamp_bits = families[family].timestampValidBits;
    std::fprintf(stderr, "[VULKAN] GPU: %s, Vulkan %u.%u.%u, driver 0x%X\n", properties.deviceName,
                 VK_API_VERSION_MAJOR(properties.apiVersion), VK_API_VERSION_MINOR(properties.apiVersion),
                 VK_API_VERSION_PATCH(properties.apiVersion), properties.driverVersion);
    return true;
}

bool Engine::CreateDevice()
{
    uint32_t count = 0;
    vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> available(count);
    vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, available.data());
    std::vector<const char *> &extensions = device_extensions;
    extensions = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
    for (const char *name : extensions)
        if (!has_extension(available, name)) {
            std::fprintf(stderr, "[VULKAN] the GPU lacks %s\n", name);
            return false;
        }
    custom_border = has_extension(available, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    maintenance5 = has_extension(available, VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
    const char *library_setting = std::getenv("RECOMP_VULKAN_PIPELINE_LIBRARY");
    pipeline_library = !(library_setting && *library_setting == '0') &&
                       has_extension(available, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME) &&
                       has_extension(available, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);

    VkPhysicalDeviceCustomBorderColorFeaturesEXT border = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    VkPhysicalDeviceMaintenance5FeaturesKHR m5 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR};
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT library = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    VkPhysicalDeviceVulkan13Features v13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features v12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &v13};
    VkPhysicalDeviceVulkan11Features v11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &v12};
    VkPhysicalDeviceFeatures2 features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &v11};
    void **tail = &v13.pNext;
    if (custom_border) { *tail = &border; tail = &border.pNext; }
    if (maintenance5) { *tail = &m5; tail = &m5.pNext; }
    if (pipeline_library) { *tail = &library; tail = &library.pNext; }
    vkGetPhysicalDeviceFeatures2(physical, &features);
    if (!v13.dynamicRendering || !v13.synchronization2 || !v12.timelineSemaphore || !features.features.geometryShader) {
        std::fprintf(stderr, "[VULKAN] the GPU lacks dynamic rendering, synchronization2, timeline semaphores or geometry shaders\n");
        return false;
    }
    custom_border = custom_border && border.customBorderColors && border.customBorderColorWithoutFormat;
    maintenance5 = maintenance5 && m5.maintenance5;
    if (custom_border) extensions.push_back(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    if (maintenance5) extensions.push_back(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
    pipeline_library = pipeline_library && library.graphicsPipelineLibrary;
    if (pipeline_library) {
        extensions.push_back(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
        extensions.push_back(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
    }
#ifdef _WIN32
    bool nvidia = properties.vendorID == kNvidia;
    if (nvidia)
        for (const char *name : k_dlss_device_extensions)
            if (has_extension(available, name)) extensions.push_back(name);
#else
    const bool nvidia = false;   /* no DLSS */
#endif

    /* What the renderer's Direct3D 11 use needs, as far as the GPU has it. */
    VkPhysicalDeviceFeatures have = features.features, on = {};
    on.geometryShader = VK_TRUE;
    on.independentBlend = have.independentBlend;
    on.depthClamp = have.depthClamp;
    on.depthBiasClamp = have.depthBiasClamp;
    on.fillModeNonSolid = have.fillModeNonSolid;
    on.samplerAnisotropy = have.samplerAnisotropy;
    on.textureCompressionBC = have.textureCompressionBC;
    on.dualSrcBlend = have.dualSrcBlend;
    on.sampleRateShading = have.sampleRateShading;
    on.shaderImageGatherExtended = have.shaderImageGatherExtended;
    on.shaderClipDistance = have.shaderClipDistance;
    on.pipelineStatisticsQuery = have.pipelineStatisticsQuery;   /* the GPU profiler's (RECOMP_GPU_PROFILE) */
    pipeline_statistics = have.pipelineStatisticsQuery;
    on.occlusionQueryPrecise = have.occlusionQueryPrecise;   /* a count, not just "some" (Context::occlusion_begin) */
    occlusion_precise = have.occlusionQueryPrecise;
    /* Off: points a geometry shader emits are then 1 pixel without it writing PointSize. */
    on.fragmentStoresAndAtomics = have.fragmentStoresAndAtomics;
    on.imageCubeArray = have.imageCubeArray;
    features.features = on;
    VkPhysicalDeviceVulkan11Features e11 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    e11.shaderDrawParameters = v11.shaderDrawParameters;
    VkPhysicalDeviceVulkan12Features e12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    e12.timelineSemaphore = VK_TRUE;
    e12.samplerMirrorClampToEdge = v12.samplerMirrorClampToEdge;
    e12.scalarBlockLayout = v12.scalarBlockLayout;
    e12.uniformBufferStandardLayout = v12.uniformBufferStandardLayout;
    e12.hostQueryReset = v12.hostQueryReset;
    host_query_reset = v12.hostQueryReset;
    VkPhysicalDeviceVulkan13Features e13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    e13.dynamicRendering = VK_TRUE;
    e13.synchronization2 = VK_TRUE;
    e13.maintenance4 = v13.maintenance4;
    if (nvidia) {   /* DLSS's kernels */
        features.features.shaderInt16 = have.shaderInt16;
        features.features.shaderInt64 = have.shaderInt64;
        features.features.shaderStorageImageReadWithoutFormat = have.shaderStorageImageReadWithoutFormat;
        features.features.shaderStorageImageWriteWithoutFormat = have.shaderStorageImageWriteWithoutFormat;
        e11.storageBuffer16BitAccess = v11.storageBuffer16BitAccess;
        e12.bufferDeviceAddress = v12.bufferDeviceAddress;
        e12.descriptorIndexing = v12.descriptorIndexing;
        e12.shaderFloat16 = v12.shaderFloat16;
        e12.shaderInt8 = v12.shaderInt8;
        e12.storageBuffer8BitAccess = v12.storageBuffer8BitAccess;
        e13.subgroupSizeControl = v13.subgroupSizeControl;
        e13.computeFullSubgroups = v13.computeFullSubgroups;
    }
    VkPhysicalDeviceCustomBorderColorFeaturesEXT e_border = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    e_border.customBorderColors = VK_TRUE;
    e_border.customBorderColorWithoutFormat = VK_TRUE;
    VkPhysicalDeviceMaintenance5FeaturesKHR e_m5 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR};
    e_m5.maintenance5 = VK_TRUE;
    features.pNext = &e11;
    e11.pNext = &e12;
    e12.pNext = &e13;
    tail = &e13.pNext;
    if (custom_border) { *tail = &e_border; tail = &e_border.pNext; }
    if (maintenance5) { *tail = &e_m5; tail = &e_m5.pNext; }
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT e_library = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    e_library.graphicsPipelineLibrary = VK_TRUE;
    if (pipeline_library) { *tail = &e_library; tail = &e_library.pNext; }
    max_anisotropy = on.samplerAnisotropy ? properties.limits.maxSamplerAnisotropy : 1.0f;

    float priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queue_info.queueFamilyIndex = family;
    queue_info.queueCount = 1;
    queue_info.pQueuePriorities = &priority;
    VkDeviceCreateInfo info = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &features};
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &queue_info;
    info.enabledExtensionCount = (uint32_t)extensions.size();
    info.ppEnabledExtensionNames = extensions.data();
    VkResult result = vkCreateDevice(physical, &info, nullptr, &device);
    if (result != VK_SUCCESS) {
        std::fprintf(stderr, "[VULKAN] no device: %s\n", ResultName(result));
        return false;
    }
    if (!LoadDevice(device)) return false;
    vkGetDeviceQueue(device, family, 0, &queue);
    VkFormatProperties format = {};
    vkGetPhysicalDeviceFormatProperties(physical, VK_FORMAT_D24_UNORM_S8_UINT, &format);
    d24s8 = (format.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0;
    vkGetPhysicalDeviceFormatProperties(physical, VK_FORMAT_A4R4G4B4_UNORM_PACK16, &format);
    a4r4g4b4 = (format.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
    std::fprintf(stderr, "[VULKAN] device ready: D24S8 %s, custom border colours %s, maintenance5 %s, pipeline libraries %s\n",
                 d24s8 ? "yes" : "no (D32S8 instead)", custom_border ? "yes" : "no", maintenance5 ? "yes" : "no",
                 pipeline_library ? "yes" : "no");
    return true;
}

bool Engine::CreateNullResources()
{
    /* Zeros for unbound constant buffers. */
    if (!CreateBuffer(65536, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0, zero_buffer,
                      zero_memory_))
        return false;
    std::memset(zero_memory_.cpu, 0, 65536);
    VkCommandBuffer init = InitCmd();
    for (int kind = 0; kind < 3; kind++) {
        VkImageCreateInfo info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.imageType = kind == 2 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
        info.format = VK_FORMAT_R8G8B8A8_UNORM;
        info.extent = {1, 1, 1};
        info.mipLevels = 1;
        info.arrayLayers = kind == 1 ? 6 : 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        info.flags = kind == 1 ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
        VkImage image;
        if (vkCreateImage(device, &info, nullptr, &image) != VK_SUCCESS) return false;
        VkMemoryRequirements needs;
        vkGetImageMemoryRequirements(device, image, &needs);
        Allocation memory_of;
        if (!memory.Allocate(needs, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, true, memory_of)) return false;
        vkBindImageMemory(device, image, memory_of.memory, memory_of.offset);
        null_images_.emplace_back(image, memory_of);
        VkImageMemoryBarrier2 barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        barrier.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, info.arrayLayers};
        VkDependencyInfo dependency = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &barrier;
        vkCmdPipelineBarrier2(init, &dependency);
        VkClearColorValue zero = {};
        vkCmdClearColorImage(init, image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &barrier.subresourceRange);
        VkImageViewCreateInfo view = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = image;
        view.viewType = kind == 0 ? VK_IMAGE_VIEW_TYPE_2D : kind == 1 ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_3D;
        view.format = VK_FORMAT_R8G8B8A8_UNORM;
        view.components = kIdentity;
        view.subresourceRange = barrier.subresourceRange;
        VkImageView made;
        if (vkCreateImageView(device, &view, nullptr, &made) != VK_SUCCESS) return false;
        for (int slot = kind * 4; slot < kind * 4 + 4; slot++) null_views[slot] = made;
        if (kind == 0) for (int slot = 12; slot < 16; slot++) null_views[slot] = made;
    }
    VkSamplerCreateInfo sampler = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler.magFilter = sampler.minFilter = VK_FILTER_LINEAR;
    sampler.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler.maxLod = VK_LOD_CLAMP_NONE;
    return vkCreateSampler(device, &sampler, nullptr, &default_sampler) == VK_SUCCESS;
}

void Engine::Shutdown()
{
    if (!device) return;
    SavePipelineCache(0, true);
    vkDeviceWaitIdle(device);
    Release(~0ull);
}

bool Engine::CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags flags,
                          VkMemoryPropertyFlags preferred, VkBuffer &buffer, Allocation &memory_of)
{
    VkBufferCreateInfo info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.size = size ? size : 16;
    info.usage = usage;
    if (vkCreateBuffer(device, &info, nullptr, &buffer) != VK_SUCCESS) return false;
    VkMemoryRequirements needs;
    vkGetBufferMemoryRequirements(device, buffer, &needs);
    if (!memory.Allocate(needs, flags, preferred, false, memory_of)) {
        vkDestroyBuffer(device, buffer, nullptr);
        buffer = VK_NULL_HANDLE;
        return false;
    }
    vkBindBufferMemory(device, buffer, memory_of.memory, memory_of.offset);
    return true;
}

void Engine::DestroyBuffer(VkBuffer buffer, const Allocation &memory_of)
{
    if (buffer) vkDestroyBuffer(device, buffer, nullptr);
    memory.Free(memory_of);
}

void Engine::Begin()
{
    cmd_ = cmds_[current_];
    VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd_, &begin);
    if (on_begin) on_begin(callback_arg);
}

VkCommandBuffer Engine::InitCmd()
{
    if (!init_open_) {
        VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(init_cmds_[current_], &begin);
        init_open_ = true;
    }
    return init_cmds_[current_];
}

void Engine::WaitFor(VkSemaphore semaphore, VkImage image)
{
    wait_semaphore_ = semaphore;
    wait_image_ = image;
    VkImageMemoryBarrier2 barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo dependency = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.imageMemoryBarrierCount = 1;
    dependency.pImageMemoryBarriers = &barrier;
    vkCmdPipelineBarrier2(InitCmd(), &dependency);
}

static void global_barrier(VkCommandBuffer cmd, VkPipelineStageFlags2 src_stages, VkAccessFlags2 src_access,
                           VkPipelineStageFlags2 dst_stages, VkAccessFlags2 dst_access)
{
    VkMemoryBarrier2 barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, src_stages, src_access, dst_stages, dst_access};
    VkDependencyInfo dependency = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.memoryBarrierCount = 1;
    dependency.pMemoryBarriers = &barrier;
    vkCmdPipelineBarrier2(cmd, &dependency);
}

void Engine::Submit(VkSemaphore signal)
{
    if (on_end) on_end(callback_arg);
    /* What the GPU wrote, visible to the CPU once the work is done (staging reads). */
    global_barrier(cmd_, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
                   VK_ACCESS_2_HOST_READ_BIT);
    vkEndCommandBuffer(cmd_);
    VkCommandBufferSubmitInfo cmds[2] = {};
    uint32_t cmd_count = 0;
    if (init_open_) {
        VkCommandBuffer init = init_cmds_[current_];
        global_barrier(init, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                       VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
        vkEndCommandBuffer(init);
        cmds[cmd_count++] = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, init, 0};
        init_open_ = false;
    }
    cmds[cmd_count++] = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cmd_, 0};
    VkSemaphoreSubmitInfo waits = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, wait_semaphore_, 0,
                                   VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
    VkSemaphoreSubmitInfo signals[2] = {
        {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, timeline_, ++value_, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0},
        {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, signal, 0, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0}};
    VkSubmitInfo2 submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    submit.waitSemaphoreInfoCount = wait_semaphore_ ? 1 : 0;
    submit.pWaitSemaphoreInfos = &waits;
    submit.commandBufferInfoCount = cmd_count;
    submit.pCommandBufferInfos = cmds;
    submit.signalSemaphoreInfoCount = signal ? 2 : 1;
    submit.pSignalSemaphoreInfos = signals;
    VkResult result = vkQueueSubmit2(queue, 1, &submit, VK_NULL_HANDLE);
    if (result != VK_SUCCESS && !lost) {
        std::fprintf(stderr, "[VULKAN] submit failed: %s\n", ResultName(result));
        if (result == VK_ERROR_DEVICE_LOST) lost = true;
    }
    wait_semaphore_ = VK_NULL_HANDLE;
    wait_image_ = VK_NULL_HANDLE;
    list_value_[current_] = value_;
    ring_marks_.emplace_back(value_, ring_head_);
    current_ = (current_ + 1) % kLists;
    if (list_value_[current_] > completed()) Wait(list_value_[current_]);
    vkResetCommandPool(device, pools_[current_], 0);
    Release(completed());
    Begin();
}

uint64_t Engine::completed()
{
    uint64_t done = 0;
    if (vkGetSemaphoreCounterValue(device, timeline_, &done) == VK_ERROR_DEVICE_LOST) {
        lost = true;
        return value_;
    }
    return done;
}

void Engine::Wait(uint64_t value)
{
    if (value > value_) Submit();
    if (completed() >= value) { Release(completed()); return; }
    ULONGLONG started = GetTickCount64();
    VkSemaphoreWaitInfo info = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    info.semaphoreCount = 1;
    info.pSemaphores = &timeline_;
    info.pValues = &value;
    VkResult result = vkWaitSemaphores(device, &info, 10ull * 1000 * 1000 * 1000);
    if (result != VK_SUCCESS) {
        std::fprintf(stderr, "[VULKAN] GPU wait for %llu: %s\n", (unsigned long long)value, ResultName(result));
        if (result == VK_ERROR_DEVICE_LOST) lost = true;
    }
    ULONGLONG waited = GetTickCount64() - started;
    if (waited >= 100) {
        static unsigned reported;
        if (reported++ < 32)
            std::fprintf(stderr, "[VULKAN] waited %llu ms for the GPU (%llu, %llu submitted, from +0x%llX)\n",
                         (unsigned long long)waited, (unsigned long long)value, (unsigned long long)value_,
#ifdef _WIN32
                         (unsigned long long)((uintptr_t)_ReturnAddress() - (uintptr_t)GetModuleHandleW(nullptr)));
#else
                         (unsigned long long)(uintptr_t)__builtin_return_address(0));
#endif
    }
    Release(completed());
}

void Engine::Release(uint64_t done)
{
    while (!ring_marks_.empty() && ring_marks_.front().first <= done) {
        ring_tail_ = ring_marks_.front().second;
        ring_marks_.pop_front();
    }
    while (!retired_.empty() && retired_.front().first <= done) {
        auto release = std::move(retired_.front().second);
        retired_.pop_front();
        release();
    }
    while (!pool_retired_.empty() && pool_retired_.front().first <= done) {
        const PoolSlot &slot = pool_retired_.front().second;
        pool_free_[slot.size_class].emplace_back(slot.page, slot.offset);
        pool_retired_.pop_front();
    }
}

void Engine::Retire(std::function<void()> release)
{
    retired_.emplace_back(pending(), std::move(release));
}

Upload Engine::Allocate(VkDeviceSize size, VkDeviceSize align)
{
    Upload out;
    if (!size) size = 1;
    if (size > ring_size_ / 4) {   /* a buffer of its own, released once used */
        VkBuffer buffer;
        Allocation memory_of;
        if (!CreateBuffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0, buffer,
                          memory_of)) {
            std::fprintf(stderr, "[VULKAN] upload of %llu bytes failed\n", (unsigned long long)size);
            return out;
        }
        out.buffer = buffer;
        out.cpu = memory_of.cpu;
        Retire([this, buffer, memory_of] { DestroyBuffer(buffer, memory_of); });
        return out;
    }
    for (;;) {
        VkDeviceSize position = ring_head_ % ring_size_;
        VkDeviceSize pad = (align - position % align) % align;
        if (position + pad + size > ring_size_) pad = ring_size_ - position;
        VkDeviceSize need = pad + size;
        if (ring_size_ - (ring_head_ - ring_tail_) >= need) {
            VkDeviceSize at = (position + pad) % ring_size_;
            ring_head_ += need;
            out.buffer = ring_;
            out.offset = at;
            out.cpu = ring_memory_.cpu + at;
            return out;
        }
        if (ring_marks_.empty()) { Submit(); continue; }
        Wait(ring_marks_.front().first);
    }
}

void Engine::Reserve(VkDeviceSize size)
{
    for (;;) {
        VkDeviceSize position = ring_head_ % ring_size_;
        /* Its pieces' alignment, and a wrap to the start. */
        VkDeviceSize need = size + 4 * 256;
        if (position + need > ring_size_) need += ring_size_ - position;
        if (ring_size_ - (ring_head_ - ring_tail_) >= need) return;
        if (ring_marks_.empty()) { Submit(); continue; }
        Wait(ring_marks_.front().first);
    }
}

bool Engine::AllocatePooled(VkDeviceSize bytes, PoolSlot &slot, Upload &where)
{
    if (!bytes || bytes > kPoolLargest) return false;
    int size_class = 0;
    while ((256ull << size_class) < bytes) size_class++;
    auto &free = pool_free_[size_class];
    if (free.empty()) {
        static const VkDeviceSize kPage = 4ull << 20;
        Page page;
        if (!CreateBuffer(kPage, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                     VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                     VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                          VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, page.buffer, page.memory))
            return false;
        int index = (int)pool_pages_.size();
        pool_pages_.push_back(page);
        uint32_t size = 256u << size_class;
        for (VkDeviceSize at = kPage; at >= size; at -= size) free.emplace_back(index, (uint32_t)(at - size));
    }
    slot.page = free.back().first;
    slot.offset = free.back().second;
    slot.size_class = size_class;
    free.pop_back();
    where.buffer = pool_pages_[slot.page].buffer;
    where.offset = slot.offset;
    where.cpu = nullptr;
    return true;
}

void Engine::FreePooled(const PoolSlot &slot)
{
    if (slot.page >= 0) pool_retired_.emplace_back(pending(), slot);
}

bool RenameDynamic(Engine &engine, ResourceData &data)
{
    if (!data.slot_size) {
        data.slot_size = (data.bytes + 255) & ~255ull;
        data.slot_count = std::max<VkDeviceSize>(1, (256u << 10) / data.slot_size);
    }
    if (data.chunk >= 0 && data.slot + 1 < data.slot_count) {
        data.slot++;
    } else {
        if (data.chunk >= 0) data.chunks[data.chunk].value = engine.pending();
        int pick = -1;
        uint64_t done = engine.completed();
        for (int i = 0; i < (int)data.chunks.size() && pick < 0; i++)
            if (i != data.chunk && data.chunks[i].value <= done) pick = i;
        VkDeviceSize chunk_bytes = data.slot_size * data.slot_count;
        size_t most = (size_t)std::min<VkDeviceSize>(16, std::max<VkDeviceSize>(3, (128ull << 20) / chunk_bytes));
        if (pick < 0 && data.chunks.size() < most) {
            ResourceData::Chunk chunk;
            if (engine.CreateBuffer(chunk_bytes,
                                    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                        VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, chunk.buffer, chunk.memory)) {
                data.chunks.push_back(chunk);
                pick = (int)data.chunks.size() - 1;
            } else {
                std::fprintf(stderr, "[VULKAN] dynamic buffer of %llu bytes: no memory\n", (unsigned long long)chunk_bytes);
            }
        }
        if (pick < 0) {
            for (int i = 0; i < (int)data.chunks.size(); i++)
                if (i != data.chunk && (pick < 0 || data.chunks[i].value < data.chunks[pick].value)) pick = i;
            if (pick < 0) return false;
            engine.Wait(data.chunks[pick].value);
        }
        data.chunk = pick;
        data.chunks[pick].value = UINT64_MAX;
        data.slot = 0;
    }
    ResourceData::Chunk &chunk = data.chunks[data.chunk];
    data.current.buffer = chunk.buffer;
    data.current.offset = data.slot * data.slot_size;
    data.current.cpu = chunk.memory.cpu + data.current.offset;
    return true;
}


/* ── Images ─────────────────────────────────────────────────────────── */

VkImageView MakeView(Engine &engine, VkImage image, VkImageViewType type, VkFormat format,
                             VkComponentMapping swizzle, VkImageSubresourceRange range)
{
    VkImageViewCreateInfo info = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    info.image = image;
    info.viewType = type;
    info.format = format;
    info.components = swizzle;
    info.subresourceRange = range;
    VkImageView view = VK_NULL_HANDLE;
    VkResult result = vkCreateImageView(engine.device, &info, nullptr, &view);
    if (result != VK_SUCCESS)
        std::fprintf(stderr, "[VULKAN] image view (format %d, type %d): %s\n", (int)format, (int)type, ResultName(result));
    return view;
}

void RetireData(Engine &engine, ResourceData &data)
{
    if (data.pooled) engine.FreePooled(data.pool_slot);
    VkBuffer buffer = data.buffer, staging = data.staging_buffer;
    VkImage image = data.chain ? VK_NULL_HANDLE : data.image;
    VkImageView view = data.dlss_view;
    Allocation memory = data.memory, staging_memory = data.staging_memory;
    std::vector<ResourceData::Chunk> chunks = data.chunks;
    if (!buffer && !staging && !image && chunks.empty()) return;
    engine.Retire([&engine, buffer, staging, image, view, memory, staging_memory, chunks] {
        if (view) vkDestroyImageView(engine.device, view, nullptr);
        if (buffer) vkDestroyBuffer(engine.device, buffer, nullptr);
        if (staging) vkDestroyBuffer(engine.device, staging, nullptr);
        if (image) vkDestroyImage(engine.device, image, nullptr);
        engine.memory.Free(memory);
        engine.memory.Free(staging_memory);
        for (auto &chunk : chunks) engine.DestroyBuffer(chunk.buffer, chunk.memory);
    });
}

HRESULT CreateImage(Engine &engine, ResourceData &data, VkImageType type, DXGI_FORMAT dxgi, UINT width, UINT height,
                    UINT depth, UINT mips, UINT layers, UINT samples, UINT flags, const ImageInit *initial)
{
    const bool staging = (flags & kImageStaging) != 0;
    const bool depth_bound = (flags & kImageDepthBound) != 0;
    FormatInfo f = Format(dxgi, depth_bound || staging);
    /* Staging copies of a depth buffer are typeless; anything else of R16/R32 typeless is colour. */
    if (staging && !depth_bound && (dxgi == DXGI_FORMAT_R16_TYPELESS || dxgi == DXGI_FORMAT_R32_TYPELESS))
        f = Format(dxgi, false);
    if (!f.format) {
        std::fprintf(stderr, "[VULKAN] texture format %d is not supported\n", (int)dxgi);
        return E_INVALIDARG;
    }
    bool float_depth = false;
    if (f.format == VK_FORMAT_D24_UNORM_S8_UINT && !engine.d24s8) { f.format = VK_FORMAT_D32_SFLOAT_S8_UINT; float_depth = true; }
    if (f.format == VK_FORMAT_A4R4G4B4_UNORM_PACK16 && !engine.a4r4g4b4) {
        std::fprintf(stderr, "[VULKAN] B4G4R4A4 textures are not supported on this GPU\n");
        return E_INVALIDARG;
    }
    data.is_image = true;
    data.format = f;
    data.dxgi = dxgi;
    data.width = width; data.height = height; data.depth = depth;
    data.mips = mips; data.layers = layers; data.samples = samples;
    data.three_d = type == VK_IMAGE_TYPE_3D;
    data.subresources = data.three_d ? mips : mips * layers;
    data.planes = f.depth && f.stencil ? 2 : 1;
    data.float_depth = float_depth;
    if (staging) {
        data.staging = true;
        data.readback = (flags & kImageReadback) != 0;
        VkDeviceSize total = LayOut(data, data.footprints);
        if (!engine.CreateBuffer(total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                 data.readback ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT : 0, data.staging_buffer,
                                 data.staging_memory))
            return E_OUTOFMEMORY;
        uint8_t *mapped = data.staging_memory.cpu;
        if (data.planes == 2) {
            VkDeviceSize bytes = 0;
            UINT texel = PackedTexelBytes(dxgi);
            for (UINT s = 0; s < data.subresources; s++) {
                data.packed_offset.push_back(bytes);
                data.packed_pitch.push_back(data.footprints[s].width * texel);
                bytes += (VkDeviceSize)data.packed_pitch[s] * data.footprints[s].rows;
            }
            data.packed.resize((size_t)bytes);
            data.packed_dirty.assign(data.subresources, false);
        }
        if (initial)
            for (UINT s = 0; s < data.subresources; s++) {
                const Footprint &fp = data.footprints[s];
                if (data.planes == 2) {
                    ConvertPlanes(dxgi, float_depth, mapped, fp, data.footprints[s + data.subresources],
                                  (uint8_t *)initial[s].data, initial[s].pitch, false);
                    continue;
                }
                for (UINT z = 0; z < fp.depth; z++)
                    for (UINT row = 0; row < fp.rows; row++)
                        std::memcpy(mapped + fp.offset + ((VkDeviceSize)z * fp.rows + row) * fp.pitch,
                                    (const uint8_t *)initial[s].data + (VkDeviceSize)z * initial[s].slice +
                                        (VkDeviceSize)row * initial[s].pitch,
                                    fp.row_bytes);
            }
        return S_OK;
    }
    VkImageCreateInfo info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = type;
    info.format = f.format;
    info.extent = {width, height, depth};
    info.mipLevels = mips;
    info.arrayLayers = layers;
    info.samples = (VkSampleCountFlagBits)samples;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (flags & kImageRenderTarget) info.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (f.depth) info.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (flags & kImageStorage) info.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    if (f.typeless && !f.depth) info.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    if (flags & kImageCube) info.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    VkResult result = vkCreateImage(engine.device, &info, nullptr, &data.image);
    if (result != VK_SUCCESS) {
        std::fprintf(stderr, "[VULKAN] image %ux%u format %d: %s\n", width, height, (int)dxgi, ResultName(result));
        data.image = VK_NULL_HANDLE;
        return E_FAIL;
    }
    VkMemoryRequirements needs;
    vkGetImageMemoryRequirements(engine.device, data.image, &needs);
    if (!engine.memory.Allocate(needs, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, true, data.memory)) return E_OUTOFMEMORY;
    vkBindImageMemory(engine.device, data.image, data.memory.memory, data.memory.offset);
    if (flags & kImageDynamic) {
        data.dynamic_texture = true;
        data.footprint_total = LayOut(data, data.footprints);
    }
    /* GENERAL from the start, and the initial contents, before anything the
     * renderer records next. */
    VkCommandBuffer init = engine.InitCmd();
    VkImageMemoryBarrier2 barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = data.image;
    VkImageAspectFlags aspects = f.depth ? (VK_IMAGE_ASPECT_DEPTH_BIT | (f.stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0))
                                         : VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange = {aspects, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    VkDependencyInfo dependency = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.imageMemoryBarrierCount = 1;
    dependency.pImageMemoryBarriers = &barrier;
    vkCmdPipelineBarrier2(init, &dependency);
    if (initial) {
        std::vector<Footprint> prints;
        VkDeviceSize total = LayOut(data, prints);
        Upload up = engine.Allocate(total, 512);
        if (!up.cpu) return E_OUTOFMEMORY;
        std::vector<VkBufferImageCopy> regions;
        for (UINT s = 0; s < (UINT)prints.size(); s++) {
            const Footprint &fp = prints[s];
            if (data.planes == 2 && s < data.subresources)
                ConvertPlanes(dxgi, float_depth, up.cpu, fp, prints[s + data.subresources], (uint8_t *)initial[s].data,
                              initial[s].pitch, false);
            else if (data.planes == 1)
                for (UINT z = 0; z < fp.depth; z++)
                    for (UINT row = 0; row < fp.rows; row++)
                        std::memcpy(up.cpu + fp.offset + ((VkDeviceSize)z * fp.rows + row) * fp.pitch,
                                    (const uint8_t *)initial[s].data + (VkDeviceSize)z * initial[s].slice +
                                        (VkDeviceSize)row * initial[s].pitch,
                                    fp.row_bytes);
            VkBufferImageCopy region = {};
            region.bufferOffset = up.offset + fp.offset;
            region.bufferRowLength = fp.pitch / fp.texel_bytes * f.block;
            region.bufferImageHeight = fp.rows * f.block;
            region.imageSubresource = {fp.aspect, fp.mip, fp.layer, 1};
            region.imageExtent = {fp.width, fp.height, fp.depth};
            regions.push_back(region);
        }
        vkCmdCopyBufferToImage(init, up.buffer, data.image, VK_IMAGE_LAYOUT_GENERAL, (uint32_t)regions.size(),
                               regions.data());
    }
    return S_OK;
}

}  // namespace vkl

/* NVIDIA's driver shows a Vulkan window through a Direct3D 12 device of its
 * own, and starts Direct3D 12 for it inside the first vkCreateSwapchainKHR:
 * 0.18 s (loading it, checking its driver's signatures) with the first frame
 * waiting. A Direct3D 12 device made here, on a thread, while the Vulkan
 * device is made and the title loads, has most of that done by then. It is
 * let go once the swap chain is there. RECOMP_VULKAN_WARM=0: not made. */
namespace vkl {

#ifdef _WIN32
static std::mutex warm_lock;
static Microsoft::WRL::ComPtr<ID3D12Device> warm_device;
static bool warm_over;

void WarmPresentation(IDXGIAdapter1 *adapter)
{
    DXGI_ADAPTER_DESC1 description = {};
    const char *setting = std::getenv("RECOMP_VULKAN_WARM");
    if (setting && *setting == '0') return;
    if (!adapter || FAILED(adapter->GetDesc1(&description)) || description.VendorId != kNvidia) return;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> on(adapter);
    std::thread([on] {
        Microsoft::WRL::ComPtr<ID3D12Device> made;
        if (FAILED(D3D12CreateDevice(on.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&made)))) return;
        std::lock_guard<std::mutex> hold(warm_lock);
        if (!warm_over) warm_device = made;
    }).detach();
}

void PresentationReady()
{
    Microsoft::WRL::ComPtr<ID3D12Device> done;
    std::lock_guard<std::mutex> hold(warm_lock);
    warm_over = true;
    done.Swap(warm_device);
}
#else
void WarmPresentation(IDXGIAdapter1 *) {}
void PresentationReady() {}
#endif

}  // namespace vkl
