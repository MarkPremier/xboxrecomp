#include "nv2a_gpu.h"
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_6.h>
#ifdef _WIN32
#include <wrl/client.h>
#else
#include "nv2a_gpu_native.h"
#endif
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <d3dcompiler.h>
#ifdef _WIN32
#include <tlhelp32.h>
#endif
#include "nv2a_gpu_shader.h"
#include "nv2a_shader_specialize.h"
#include "nv2a_gfx_d3d11.h"
#include "nv2a_gfx_d3d12.h"
#include "nv2a_gfx_vulkan.h"
#include "nv2a_gfx_pipelines.h"   /* compile_threads */
#include "vulkan/nv2a_vulkan_shader.h"
#include "../d3d/d3d8_swizzle.h"
#include "texture_loader.h"
#include <vector>
#include <array>
#include <cstring>
#include <string>
#include <cstddef>
#include <chrono>
#include <algorithm>
#include <set>
#include <map>
#include <atomic>
#include <unordered_map>
#include <deque>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <thread>
#if defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#endif

using Microsoft::WRL::ComPtr;

/* The HLSL compiler. Proton's d3dcompiler_47 (vkd3d-shader) rejects these
 * shaders -- isnan, isfinite and an array size it cannot evaluate -- so on
 * the Steam Deck nothing 3D drew. Microsoft's compiler beside the executable
 * as d3dcompiler_ms.dll (the Windows SDK's redistributable d3dcompiler_47.dll
 * under a name Wine has no builtin for, so it cannot be swapped out) is used
 * when there; otherwise the system's. Every compile here goes through it. */
typedef HRESULT (WINAPI *ShaderCompiler)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *,
                                         LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);

/* The device is the Vulkan backend's (RECOMP_RENDERER=vulkan): every shader is
 * SPIR-V from DXC (vulkan/nv2a_vulkan_shader.h), cached on disk apart from Direct3D's. */
static bool vulkan_shaders;
/* Set while compile_shader_cached compiles, so the compile below does not
 * go back to it. */
static thread_local bool compiling_cached;
static HRESULT compile_shader_cached(const char *source, size_t size, const char *name, const D3D_SHADER_MACRO *defines,
                                     const char *entry, const char *profile, UINT flags,
                                     Microsoft::WRL::ComPtr<ID3DBlob> &code, Microsoft::WRL::ComPtr<ID3DBlob> &errors,
                                     bool compile = true);

/* Shaders made from source, not from the disk cache. */
static std::atomic<uint64_t> shader_source_compiles{0};

static HRESULT shader_compile(LPCVOID source, SIZE_T size, LPCSTR name, const D3D_SHADER_MACRO *defines,
                              ID3DInclude *include, LPCSTR entry, LPCSTR profile, UINT flags1, UINT flags2,
                              ID3DBlob **code, ID3DBlob **errors)
{
    /* The renderer's own shaders (present, clear, TAA...) come from the disk
     * cache too, as the game's do. */
    if (!compiling_cached && !include && !flags2) {
        Microsoft::WRL::ComPtr<ID3DBlob> made, said;
        HRESULT result = compile_shader_cached((const char *)source, size, name, defines, entry, profile, flags1,
                                               made, said, true);
        if (code) *code = made.Detach();
        if (errors) *errors = said.Detach();
        return result;
    }
    shader_source_compiles.fetch_add(1, std::memory_order_relaxed);
    if (vulkan_shaders) return nv2a_vulkan_compile(source, size, name, defines, entry, profile, flags1, code, errors);
#ifndef _WIN32
    return E_NOTIMPL;   /* Vulkan alone here: every shader is DXC's, above */
#else
    static ShaderCompiler bundled;
    static std::once_flag once;
    std::call_once(once, []() {
        wchar_t path[MAX_PATH];
        DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
        wchar_t *slash = length && length < MAX_PATH ? wcsrchr(path, L'\\') : nullptr;
        if (slash && (size_t)(slash - path) + 20 < MAX_PATH) {
            wcscpy(slash + 1, L"d3dcompiler_ms.dll");
            HMODULE module = LoadLibraryW(path);
            if (module) bundled = (ShaderCompiler)GetProcAddress(module, "D3DCompile");
        }
        std::fprintf(stderr, "[GPU] shader compiler: %s\n",
                     bundled ? "d3dcompiler_ms.dll beside the program" : "the system's d3dcompiler_47");
    });
    HRESULT result = bundled ? bundled(source, size, name, defines, include, entry, profile, flags1, flags2, code, errors)
                             : D3DCompile(source, size, name, defines, include, entry, profile, flags1, flags2, code, errors);
    /* RECOMP_SPIRV_CHECK=1: whether the Vulkan backend could take it too. */
    if (SUCCEEDED(result) && code && *code && nv2a_vulkan_check_enabled())
        nv2a_vulkan_check(source, size, name, defines, entry, profile, flags1, *code);
    return result;
#endif
}

/* Clear the NV2A WC-flush/idle handshake bits the guest spins on (KickOff).
 * Called from the GPU-wait spins so a long wait inside one packet does not
 * hold up the guest's next kick. Register write only, so any thread may call. */
extern "C" void xbox_Nv2aAcknowledgeHandshakes(void);

/* Cloak ability marker. The cloak vertex/pixel shaders are only ever loaded
 * when the effect engages, so their load is a definitive "the cloak is on".
 * kernel_path.c invokes g_xbox_path_hook for every opened Xbox path; install a
 * hook that edge-latches a "[CLOAK] active" log line a test can wait for. */
extern "C" void xbox_CloakMarker(const char *what);
extern "C" void (*g_xbox_path_hook)(const char *xbox_path);

static void nv2a_cloak_path_hook(const char *xbox_path)
{
    if (!xbox_path) return;
    if (!std::strstr(xbox_path, "cloak") && !std::strstr(xbox_path, "Cloak")) return;
    if (!std::strstr(xbox_path, ".xvu") && !std::strstr(xbox_path, ".xpu")) return;
    xbox_CloakMarker(xbox_path);
}

static struct {
    double draw, texture, hash, upload, sync, state;
    double sync_copy, sync_wait, sync_publish, sync_unmap;
    double color_publish, depth_publish;
    double sync_event_wait;
    double constants;
    double draw_setup, draw_textures, draw_streams, draw_shaders, draw_submit, draw_bookkeeping;
    double vertex_compile, pixel_compile;
    uint64_t vertex_shader_hits, vertex_shader_misses, pixel_shader_hits, pixel_shader_misses, shader_evictions;
    uint64_t vertex_shader_failures, pixel_shader_failures, shader_disk_hits, pixel_async_compiles, pixel_generic_draws, vertex_async_compiles, vertex_skipped_draws;
    uint64_t hash_bytes;
    uint64_t blend_created, depth_created, sampler_created;
    uint64_t color_created, depth_surface_created, color_refreshed, depth_refreshed;
    uint64_t color_refresh_reused, depth_refresh_reused;
    uint64_t color_readbacks, depth_readbacks, color_masked_draws, completion_waits;
    uint64_t constant_uploads, constant_reuses;
    uint64_t geometry_cache_hits, geometry_cache_stores;
    uint64_t color_copy_bytes, color_publish_bytes, depth_publish_bytes, depth_convert_bytes;
    uint64_t coverage_mask_updates, coverage_mask_rows;
    uint64_t color_refresh_bytes, color_refresh_full_bytes;
    uint64_t color_bulk_readbacks;
    uint64_t color_clear_publications, depth_clear_publications, clear_readback_bytes_avoided;
    uint64_t texture_created, texture_updated, texture_update_bytes;
    uint64_t texture_evicted, texture_cache_entries, texture_cache_bytes;
    uint64_t texture_decode_failures, texture_create_failures;
    uint64_t fixed_draws, lit_draws, skinned_draws, texgen_draws, texture_matrix_draws;
    uint64_t signed_texture_stages, packed_texture_stages;
    uint64_t window_clip_draws, window_scissor_draws, window_shader_draws, window_exclusive_draws;
    uint64_t line_primitives, point_primitives;
    uint64_t sync_calls, target_evictions;
    uint64_t native_clears, clear_fallbacks;
    uint64_t stream_discards, stream_appends;
    uint64_t alias_copies, alias_copy_bytes, alias_copy_reuses, texture_alias_syncs;
    uint64_t compatible_target_views, partial_target_clears, target_layout_syncs;
    uint64_t memcmp_bytes, scan_fallbacks, scan_steps;
    uint64_t texture_calls, surface_scan_iters, surface_count, depth_surface_count;
    uint64_t async_resolved_flip, async_resolved_publish, async_resolved_sync, async_flip_syncs;
    double resize, present, dlss, preload, limit, title;
    uint64_t textures_preloaded;
} gpu_timing;

extern "C" void nv2a_gpu_waited(double limit, double title)
{
    gpu_timing.limit += limit;
    gpu_timing.title += title;
}

/* The phase timings feed the hitch log (RECOMP_HITCH_MS) and the periodic
 * report (RECOMP_PB_REPORT_MS), or RECOMP_GPU_TIMING asks for them alone.
 * Otherwise no clock is read: a draw passes a dozen timers, and the reads
 * were a few percent of the GPU thread for numbers nobody printed. */
static bool gpu_timing_wanted()
{
    static int wanted = -1;
    if (wanted < 0)
        wanted = std::getenv("RECOMP_HITCH_MS") || std::getenv("RECOMP_PB_REPORT_MS") ||
                 std::getenv("RECOMP_GPU_TIMING");
    return wanted != 0;
}

struct GpuTimer {
    double *total;
    std::chrono::steady_clock::time_point start;
    explicit GpuTimer(double &target) : total(gpu_timing_wanted() ? &target : nullptr) {
        if (total) start = std::chrono::steady_clock::now();
    }
    void next_phase(double &target) {
        if (!total) return;
        auto now = std::chrono::steady_clock::now();
        *total += std::chrono::duration<double>(now - start).count();
        total = &target;
        start = now;
    }
    ~GpuTimer() {
        if (total) *total += std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    }
};

static void report_gpu_samples();

/* RECOMP_HITCH_MS: what the backend did since the previous flip -- the time
 * in the costly one-off kinds of work -- for the hitch log. Called every
 * flip; writes only when asked. */
extern "C" void nv2a_gpu_frame_summary(char *text, size_t size, int write)
{
    static decltype(gpu_timing) previous;
    const auto &now = gpu_timing;
    if (write && text && size)
        std::snprintf(text, size,
                      "gpu: draw %.1f ms (setup %.1f, textures %.1f, streams %.1f, shaders %.1f, submit %.1f, after %.1f), compile vs %llu/%.1f ms ps %llu/%.1f ms, "
                      "textures %llu new %llu updated %.2f MiB, hash %.1f ms, sync %.1f ms (%llu), targets %llu+%llu new, generic draws %llu, skipped draws %llu, "
                      "resize %.1f ms, present %.1f ms, DLSS %.1f ms, preload %llu/%.1f ms, limit %.1f ms, waiting for the game %.1f ms",
                      (now.draw - previous.draw) * 1e3, (now.draw_setup - previous.draw_setup) * 1e3,
                      (now.draw_textures - previous.draw_textures) * 1e3, (now.draw_streams - previous.draw_streams) * 1e3,
                      (now.draw_shaders - previous.draw_shaders) * 1e3, (now.draw_submit - previous.draw_submit) * 1e3,
                      (now.draw_bookkeeping - previous.draw_bookkeeping) * 1e3,
                      (unsigned long long)(now.vertex_shader_misses - previous.vertex_shader_misses),
                      (now.vertex_compile - previous.vertex_compile) * 1e3,
                      (unsigned long long)(now.pixel_shader_misses - previous.pixel_shader_misses),
                      (now.pixel_compile - previous.pixel_compile) * 1e3,
                      (unsigned long long)(now.texture_created - previous.texture_created),
                      (unsigned long long)(now.texture_updated - previous.texture_updated),
                      (double)(now.texture_update_bytes - previous.texture_update_bytes) / 1048576.0,
                      (now.hash - previous.hash) * 1e3, (now.sync - previous.sync) * 1e3,
                      (unsigned long long)(now.sync_calls - previous.sync_calls),
                      (unsigned long long)(now.color_created - previous.color_created),
                      (unsigned long long)(now.depth_surface_created - previous.depth_surface_created),
                      (unsigned long long)(now.pixel_generic_draws - previous.pixel_generic_draws),
                      (unsigned long long)(now.vertex_skipped_draws - previous.vertex_skipped_draws),
                      (now.resize - previous.resize) * 1e3, (now.present - previous.present) * 1e3,
                      (now.dlss - previous.dlss) * 1e3,
                      (unsigned long long)(now.textures_preloaded - previous.textures_preloaded),
                      (now.preload - previous.preload) * 1e3, (now.limit - previous.limit) * 1e3,
                      (now.title - previous.title) * 1e3);
    previous = now;
}

extern "C" void nv2a_gpu_report(void)
{
    report_gpu_samples();
    std::fprintf(stderr, "[GPU] time: draw %.3fs texture %.3fs hash %.3fs upload %.3fs sync %.3fs state %.3fs; hashed %.3f GiB\n",
                 gpu_timing.draw, gpu_timing.texture, gpu_timing.hash, gpu_timing.upload, gpu_timing.sync, gpu_timing.state,
                 (double)gpu_timing.hash_bytes / 1073741824.0);
    std::fprintf(stderr, "[GPU] draw phases: setup %.3fs textures %.3fs streams %.3fs shaders %.3fs submit %.3fs bookkeeping %.3fs\n",
                 gpu_timing.draw_setup, gpu_timing.draw_textures, gpu_timing.draw_streams,
                 gpu_timing.draw_shaders, gpu_timing.draw_submit, gpu_timing.draw_bookkeeping);
    std::fprintf(stderr, "[GPU] get_texture: %llu calls, %llu surface-scan iters; %llu surfaces, %llu depth surfaces\n",
                 (unsigned long long)gpu_timing.texture_calls, (unsigned long long)gpu_timing.surface_scan_iters,
                 (unsigned long long)gpu_timing.surface_count, (unsigned long long)gpu_timing.depth_surface_count);
    std::fprintf(stderr, "[GPU] states created: %llu blend, %llu depth, %llu sampler\n",
                 (unsigned long long)gpu_timing.blend_created, (unsigned long long)gpu_timing.depth_created,
                 (unsigned long long)gpu_timing.sampler_created);
    std::fprintf(stderr, "[GPU] texture uploads: %llu created, %llu updated; %.3f GiB updated; %llu decode failures, %llu create failures\n",
                 (unsigned long long)gpu_timing.texture_created, (unsigned long long)gpu_timing.texture_updated,
                 (double)gpu_timing.texture_update_bytes / 1073741824.0,
                 (unsigned long long)gpu_timing.texture_decode_failures,
                 (unsigned long long)gpu_timing.texture_create_failures);
    std::fprintf(stderr, "[GPU] texture cache: %llu entries, %.1f MiB, %llu evictions\n",
                 (unsigned long long)gpu_timing.texture_cache_entries,
                 (double)gpu_timing.texture_cache_bytes / 1048576.0,
                 (unsigned long long)gpu_timing.texture_evicted);
    std::fprintf(stderr, "[GPU] surfaces: %llu color created, %llu depth created; %llu color refreshed, %llu depth refreshed\n",
                 (unsigned long long)gpu_timing.color_created, (unsigned long long)gpu_timing.depth_surface_created,
                 (unsigned long long)gpu_timing.color_refreshed, (unsigned long long)gpu_timing.depth_refreshed);
    std::fprintf(stderr, "[GPU] target cache: %llu evictions; %llu synchronization calls\n",
                 (unsigned long long)gpu_timing.target_evictions, (unsigned long long)gpu_timing.sync_calls);
    std::fprintf(stderr, "[GPU] clears: %llu native, %llu CPU-path requests\n",
                 (unsigned long long)gpu_timing.native_clears, (unsigned long long)gpu_timing.clear_fallbacks);
    std::fprintf(stderr, "[GPU] streams: %llu discard maps, %llu append maps\n",
                 (unsigned long long)gpu_timing.stream_discards, (unsigned long long)gpu_timing.stream_appends);
    std::fprintf(stderr, "[GPU] texture validate: %.3f GiB memcmp, %llu scan fallbacks, %llu scan steps\n",
                 (double)gpu_timing.memcmp_bytes / 1073741824.0,
                 (unsigned long long)gpu_timing.scan_fallbacks, (unsigned long long)gpu_timing.scan_steps);
    std::fprintf(stderr, "[GPU] source aliases: %llu GPU copies, %.3f GiB, %llu reused; %llu CPU synchronization fallbacks\n",
                 (unsigned long long)gpu_timing.alias_copies, (double)gpu_timing.alias_copy_bytes / 1073741824.0,
                 (unsigned long long)gpu_timing.alias_copy_reuses, (unsigned long long)gpu_timing.texture_alias_syncs);
    std::fprintf(stderr, "[GPU] compatible targets: %llu reused views, %llu rectangle clears, %llu layout synchronizations\n",
                 (unsigned long long)gpu_timing.compatible_target_views,
                 (unsigned long long)gpu_timing.partial_target_clears,
                 (unsigned long long)gpu_timing.target_layout_syncs);
    std::fprintf(stderr, "[GPU] unchanged refreshes: %llu color, %llu depth\n",
                 (unsigned long long)gpu_timing.color_refresh_reused, (unsigned long long)gpu_timing.depth_refresh_reused);
    std::fprintf(stderr, "[GPU] readback: copy %.3fs wait %.3fs publish %.3fs unmap %.3fs\n",
                 gpu_timing.sync_copy, gpu_timing.sync_wait, gpu_timing.sync_publish, gpu_timing.sync_unmap);
    std::fprintf(stderr, "[GPU] publication: color %.3fs depth %.3fs\n",
                 gpu_timing.color_publish, gpu_timing.depth_publish);
    std::fprintf(stderr, "[GPU] bulk color readbacks: %llu\n",
                 (unsigned long long)gpu_timing.color_bulk_readbacks);
    std::fprintf(stderr, "[GPU] known clears: %llu color, %llu depth; %.3f GiB readback avoided\n",
                 (unsigned long long)gpu_timing.color_clear_publications,
                 (unsigned long long)gpu_timing.depth_clear_publications,
                 (double)gpu_timing.clear_readback_bytes_avoided / 1073741824.0);
    std::fprintf(stderr, "[GPU] completion: %.3fs in %llu event waits; %llu color-masked draws; readbacks %llu color, %llu depth\n",
                 gpu_timing.sync_event_wait, (unsigned long long)gpu_timing.completion_waits,
                 (unsigned long long)gpu_timing.color_masked_draws, (unsigned long long)gpu_timing.color_readbacks,
                 (unsigned long long)gpu_timing.depth_readbacks);
    std::fprintf(stderr, "[GPU] async flip: staged frame resolved by flip %llu, targeted publish %llu, full sync %llu; synchronous flips %llu\n",
                 (unsigned long long)gpu_timing.async_resolved_flip,
                 (unsigned long long)gpu_timing.async_resolved_publish,
                 (unsigned long long)gpu_timing.async_resolved_sync,
                 (unsigned long long)gpu_timing.async_flip_syncs);
    std::fprintf(stderr, "[GPU] constants: %llu uploads, %llu unchanged reuses, %.3fs\n",
                 (unsigned long long)gpu_timing.constant_uploads,
                 (unsigned long long)gpu_timing.constant_reuses, gpu_timing.constants);
    std::fprintf(stderr, "[GPU] shaders: vertex %llu hits/%llu misses/%llu failures, %.3fs compile; pixel %llu hits/%llu misses/%llu failures, %.3fs compile; %llu evictions\n",
                 (unsigned long long)gpu_timing.vertex_shader_hits, (unsigned long long)gpu_timing.vertex_shader_misses,
                 (unsigned long long)gpu_timing.vertex_shader_failures,
                 gpu_timing.vertex_compile, (unsigned long long)gpu_timing.pixel_shader_hits,
                 (unsigned long long)gpu_timing.pixel_shader_misses,
                 (unsigned long long)gpu_timing.pixel_shader_failures, gpu_timing.pixel_compile,
                 (unsigned long long)gpu_timing.shader_evictions);
    std::fprintf(stderr, "[GPU] shader disk cache: %llu loaded, %llu source compiles; background compiles: %llu pixel (%llu draws with the generic shader meanwhile), %llu vertex (%llu draws skipped meanwhile)\n",
                 (unsigned long long)gpu_timing.shader_disk_hits,
                 (unsigned long long)shader_source_compiles.load(std::memory_order_relaxed),
                 (unsigned long long)gpu_timing.pixel_async_compiles,
                 (unsigned long long)gpu_timing.pixel_generic_draws, (unsigned long long)gpu_timing.vertex_async_compiles,
                 (unsigned long long)gpu_timing.vertex_skipped_draws);
    std::fprintf(stderr, "[GPU] fixed function: %llu draws, %llu lit, %llu skinned, %llu texgen, %llu texture-matrix\n",
                 (unsigned long long)gpu_timing.fixed_draws, (unsigned long long)gpu_timing.lit_draws,
                 (unsigned long long)gpu_timing.skinned_draws, (unsigned long long)gpu_timing.texgen_draws,
                 (unsigned long long)gpu_timing.texture_matrix_draws);
    std::fprintf(stderr, "[GPU] texture state: %llu signed-channel stages, %llu expanded-format stages\n",
                 (unsigned long long)gpu_timing.signed_texture_stages, (unsigned long long)gpu_timing.packed_texture_stages);
    std::fprintf(stderr, "[GPU] native primitives: %llu lines, %llu points\n",
                 (unsigned long long)gpu_timing.line_primitives, (unsigned long long)gpu_timing.point_primitives);
    std::fprintf(stderr, "[GPU] window clip: %llu configured draws, %llu scissor-only, %llu pixel-union, %llu exclusive\n",
                 (unsigned long long)gpu_timing.window_clip_draws, (unsigned long long)gpu_timing.window_scissor_draws,
                 (unsigned long long)gpu_timing.window_shader_draws, (unsigned long long)gpu_timing.window_exclusive_draws);
    std::fprintf(stderr, "[GPU] surface bytes: color copied %.3f GiB published %.3f GiB; depth published %.3f GiB converted %.3f GiB\n",
                 (double)gpu_timing.color_copy_bytes / 1073741824.0, (double)gpu_timing.color_publish_bytes / 1073741824.0,
                 (double)gpu_timing.depth_publish_bytes / 1073741824.0, (double)gpu_timing.depth_convert_bytes / 1073741824.0);
    std::fprintf(stderr, "[GPU] coverage: %llu bitmap updates, %llu bitmap publication rows\n",
                 (unsigned long long)gpu_timing.coverage_mask_updates, (unsigned long long)gpu_timing.coverage_mask_rows);
    std::fprintf(stderr, "[GPU] color refresh: %.3f GiB submitted, %.3f GiB full-surface equivalent\n",
                 (double)gpu_timing.color_refresh_bytes / 1073741824.0,
                 (double)gpu_timing.color_refresh_full_bytes / 1073741824.0);
}

static ComPtr<ID3D11Device> device;
static ComPtr<ID3D11DeviceContext> context;
/* The GPU interface (nv2a_gfx.h) the renderer moves onto: the Direct3D 11
 * backend on `device` for now, whichever API that device runs on. */
static gfx::Device *gpu;
static gfx::Context *gctx;

/* A shader from HLSL, compiled for the device's API (shader_compile: DXBC,
 * or SPIR-V on Vulkan); null, logged, if it cannot be made. */
static gfx::Ref<gfx::Shader> make_shader(gfx::Stage stage, const char *text, size_t size, const char *name,
                                         const char *entry, UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3,
                                         const D3D_SHADER_MACRO *defines = nullptr)
{
    static const char *const profiles[] = {"vs_5_0", "gs_5_0", "ps_5_0", "cs_5_0"};
    ComPtr<ID3DBlob> code, errors;
    HRESULT result = shader_compile(text, size, name, defines, nullptr, entry, profiles[(int)stage], flags, 0, &code, &errors);
    gfx::Ref<gfx::Shader> shader = SUCCEEDED(result) ? gpu->create_shader(stage, code->GetBufferPointer(), code->GetBufferSize())
                                                     : nullptr;
    if (!shader)
        std::fprintf(stderr, "[GPU] %s (%s): %s 0x%08X %s\n", name, entry, FAILED(result) ? "compile" : "create",
                     (unsigned)result, errors ? (const char *)errors->GetBufferPointer() : "");
    return shader;
}

/* A vertex shader from HLSL, with the vertex layout it reads (none: it makes
 * its vertices from SV_VertexID). */
static gfx::Ref<gfx::VertexInput> make_vertex_input(const char *text, size_t size, const char *name, const char *entry,
                                                    UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3,
                                                    const gfx::VertexAttribute *attributes = nullptr, uint32_t count = 0,
                                                    uint32_t stride = 0, const D3D_SHADER_MACRO *defines = nullptr)
{
    ComPtr<ID3DBlob> code, errors;
    HRESULT result = shader_compile(text, size, name, defines, nullptr, entry, "vs_5_0", flags, 0, &code, &errors);
    gfx::Ref<gfx::VertexInput> input = SUCCEEDED(result)
        ? gpu->create_input(code->GetBufferPointer(), code->GetBufferSize(), attributes, count, stride) : nullptr;
    if (!input)
        std::fprintf(stderr, "[GPU] %s (%s): %s 0x%08X %s\n", name, entry, FAILED(result) ? "compile" : "create",
                     (unsigned)result, errors ? (const char *)errors->GetBufferPointer() : "");
    return input;
}
static bool pending_draws;

struct GpuDrawSample {
    uint32_t timer = 0;   /* gfx::Context timer, while pending */
    uint32_t kind = 0;
    bool pending = false;
};

static std::array<GpuDrawSample,16> gpu_draw_samples;
struct GpuSampleBucket {
    uint64_t samples = 0, vertex_invocations = 0, geometry_invocations = 0, pixel_invocations = 0;
    double seconds = 0;
};
static struct {
    std::array<GpuSampleBucket,8> buckets;
    uint64_t draws = 0, busy = 0, disjoint = 0;
    uint32_t next = 0;
} gpu_samples;

static bool gpu_sampling_enabled()
{
    static const bool enabled = []() {
        const char *value = std::getenv("RECOMP_NV2A_GPU_TIMING");
        return value && *value && std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

static void gpu_sample_failed(const char *operation)
{
    std::fprintf(stderr, "[GPU] GPU profiling %s failed%s\n", operation, gpu->lost() ? "; device removed" : "");
    std::fflush(stderr);
    std::exit(EXIT_FAILURE);
}

static bool collect_gpu_sample(GpuDrawSample &sample)
{
    if (!sample.pending) return true;
    gfx::Context::TimerResult result;
    if (!gctx->timer_result(sample.timer, result)) {
        if (gpu->lost()) gpu_sample_failed("read");
        return false;
    }
    gctx->timer_free(sample.timer);
    sample.timer = 0;
    sample.pending = false;
    if (result.seconds < 0) {
        gpu_samples.disjoint++;
        return true;
    }
    auto &bucket = gpu_samples.buckets[sample.kind];
    bucket.samples++;
    bucket.seconds += result.seconds;
    bucket.vertex_invocations += result.vertices;
    bucket.geometry_invocations += result.primitives;
    bucket.pixel_invocations += result.pixels;
    return true;
}

static GpuDrawSample *begin_gpu_sample(const Nv2aGpuDraw &state)
{
    if (!gpu_sampling_enabled() || (++gpu_samples.draws % 128) != 0) return nullptr;
    auto &sample = gpu_draw_samples[gpu_samples.next++ % gpu_draw_samples.size()];
    if (!collect_gpu_sample(sample)) {
        gpu_samples.busy++;
        return nullptr;
    }
    sample.kind = (state.vertex_program ? 1u : 0u) |
                  (state.fixed_transform && state.lighting_enable ? 2u : 0u) |
                  (state.control0 & 0x10000u ? 4u : 0u);
    if (!(sample.timer = gctx->timer_begin())) return nullptr;   /* no timers (none free, or none on this GPU) */
    return &sample;
}

static void end_gpu_sample(GpuDrawSample *sample)
{
    if (!sample) return;
    gctx->timer_end(sample->timer);
    sample->pending = true;
}

/* RECOMP_GPU_PROFILE=<seconds>: GPU time per kind of draw. Every draw that
 * finds a free slot in a ring of timestamp queries is timed on the GPU and
 * added to a bucket for what it is -- combiner stages, its first two
 * textures' formats and sizes, blending, topology -- and every <seconds> the
 * ten costliest buckets are logged with their draws, GPU milliseconds and
 * pixels shaded, and the buckets start over. For finding what makes a scene
 * slow on the GPU; off, it costs nothing. */
struct ProfileSample {
    uint32_t timer = 0;   /* gfx::Context timer, while pending */
    uint64_t key = 0;
    bool pending = false;
};
struct ProfileBucket {
    uint64_t draws = 0, pixels = 0;
    double seconds = 0;
    std::string what;
};
static std::vector<ProfileSample> profile_ring;
static std::unordered_map<uint64_t, ProfileBucket> profile_buckets;
static std::unordered_map<uint64_t, std::string> profile_names;
static uint32_t profile_next;
static uint64_t profile_busy, profile_timed;

static int gpu_profile_seconds()
{
    static const int seconds = []() {
        const char *value = std::getenv("RECOMP_GPU_PROFILE");
        return value ? std::atoi(value) : 0;
    }();
    return seconds;
}

static bool collect_profile_sample(ProfileSample &sample)
{
    if (!sample.pending) return true;
    gfx::Context::TimerResult result;
    if (!gctx->timer_result(sample.timer, result)) return false;
    gctx->timer_free(sample.timer);
    sample.timer = 0;
    sample.pending = false;
    if (result.seconds < 0) return true;
    auto &bucket = profile_buckets[sample.key];
    bucket.draws++;
    bucket.seconds += result.seconds;
    bucket.pixels += result.pixels;
    if (bucket.what.empty()) bucket.what = profile_names[sample.key];
    profile_timed++;
    return true;
}

static ProfileSample *begin_profile_sample(const Nv2aGpuDraw &state, uint32_t count)
{
    if (!gpu_profile_seconds() || !gctx) return nullptr;
    if (profile_ring.empty()) profile_ring.resize(8192);
    auto &sample = profile_ring[profile_next++ % profile_ring.size()];
    if (!collect_profile_sample(sample)) { profile_busy++; return nullptr; }
    const auto &t0 = state.textures[0], &t1 = state.textures[1];
    uint64_t key = 1469598103934665603ull;
    auto mix = [&](uint64_t v) { key = (key ^ v) * 1099511628211ull; };
    mix(state.stage_program); mix(state.combiners.control); mix(state.vertex_program ? 1 : 0);
    mix(t0.format); mix(t0.width); mix(t0.height); mix(t1.format); mix(t1.width); mix(t1.height);
    mix(state.blend_enable); mix(state.blend_source); mix(state.blend_destination);
    mix(state.topology); mix(state.depth_mask); mix(state.color ? 1 : 0);
    if (!profile_names.count(key)) {
        char text[256];
        std::snprintf(text, sizeof text,
                      "stages %X comb %X %s tex0 %02X %ux%u tex1 %02X %ux%u blend %u %X/%X topo %u zwrite %u target %ux%u%s",
                      state.stage_program, state.combiners.control, state.vertex_program ? "vp" : "ff",
                      t0.format, t0.width, t0.height, t1.format, t1.width, t1.height,
                      state.blend_enable, state.blend_source, state.blend_destination, state.topology, state.depth_mask,
                      state.width, state.height, state.color ? "" : " depth-only");
        profile_names[key] = text;
    }
    (void)count;
    sample.key = key;
    if (!(sample.timer = gctx->timer_begin())) return nullptr;
    return &sample;
}

static void end_profile_sample(ProfileSample *sample)
{
    if (!sample) return;
    gctx->timer_end(sample->timer);
    sample->pending = true;
}

/* Called every flip. */
static void report_gpu_profile()
{
    static DWORD last;
    int seconds = gpu_profile_seconds();
    if (!seconds || !gctx) return;
    DWORD now = GetTickCount();
    if (!last) last = now;
    if (now - last < (DWORD)seconds * 1000u) return;
    last = now;
    for (auto &sample : profile_ring) collect_profile_sample(sample);
    std::vector<std::pair<uint64_t, ProfileBucket>> sorted(profile_buckets.begin(), profile_buckets.end());
    std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) { return a.second.seconds > b.second.seconds; });
    double total = 0;
    for (auto &entry : sorted) total += entry.second.seconds;
    std::fprintf(stderr, "[GPU-PROFILE] %.1f ms GPU over %d s in %llu timed draws (%llu not timed: ring busy)\n",
                 total * 1e3, seconds, (unsigned long long)profile_timed, (unsigned long long)profile_busy);
    for (size_t i = 0; i < sorted.size() && i < 10; i++)
        std::fprintf(stderr, "[GPU-PROFILE]   %6.1f ms %5.1f%% %6llu draws %7.1f Mpix  %s\n",
                     sorted[i].second.seconds * 1e3, total > 0 ? 100.0 * sorted[i].second.seconds / total : 0.0,
                     (unsigned long long)sorted[i].second.draws, sorted[i].second.pixels / 1e6, sorted[i].second.what.c_str());
    profile_buckets.clear();
    profile_timed = profile_busy = 0;
}

static void report_gpu_samples()
{
    if (!gpu_sampling_enabled() || !gctx) return;
    for (auto &sample : gpu_draw_samples) collect_gpu_sample(sample);
    static std::array<GpuSampleBucket,8> previous;
    for (uint32_t kind = 0; kind < gpu_samples.buckets.size(); kind++) {
        const auto &bucket = gpu_samples.buckets[kind];
        uint64_t samples = bucket.samples - previous[kind].samples;
        if (!samples) continue;
        std::fprintf(stderr, "[GPU] GPU sample: program=%u lit=%u wdepth=%u interval samples=%llu draw=%.3fus mean; VS=%llu GS=%llu PS=%llu invocations\n",
                     kind & 1u, (kind >> 1) & 1u, (kind >> 2) & 1u,
                     (unsigned long long)samples,
                     (bucket.seconds - previous[kind].seconds) * 1000000 / samples,
                     (unsigned long long)(bucket.vertex_invocations - previous[kind].vertex_invocations),
                     (unsigned long long)(bucket.geometry_invocations - previous[kind].geometry_invocations),
                     (unsigned long long)(bucket.pixel_invocations - previous[kind].pixel_invocations));
        previous[kind] = bucket;
    }
    std::fprintf(stderr, "[GPU] GPU sampling: every 128th draw; %llu busy skips, %llu disjoint samples discarded\n",
                 (unsigned long long)gpu_samples.busy, (unsigned long long)gpu_samples.disjoint);
}
/* The fixed-function vertex shader and its layout (initialize_pipeline). */
static gfx::Ref<gfx::VertexInput> fixed_vertex;
static ComPtr<ID3DBlob> vertex_code;
static gfx::Ref<gfx::Shader> geometry_shader;
static gfx::Ref<gfx::Shader> line_geometry_shader, point_geometry_shader;
/* gs_main for a draw lit per pixel: its vertices carry pixel_lighting's registers. */
static gfx::Ref<gfx::Shader> lit_geometry_shader;
static gfx::Ref<gfx::Shader> uncombined_shader;

struct TargetExtent {
    uint32_t width = 0, height = 0;
};

/* A target's width and height are the title's (guest RAM's); texture_width
 * and texture_height are its texture's, larger by RECOMP_RENDER_SCALE. A scaled
 * target reaches guest RAM through `resolve` (its guest-size copy, drawn down
 * from the texture before a publish) and takes guest RAM through `upload`
 * (drawn up into the texture by a refresh). */
struct Surface {
    uint8_t *memory;
    uint32_t width, height, pitch;
    uint32_t bytes;   /* a guest pixel's: 4, or 2 for R5G6B5 (kept as BGRA8 here, packed when published) */
    uint32_t texture_width, texture_height;
    gfx::Ref<gfx::Texture> resolve, upload;
    bool dirty, needs_refresh, snapshot_valid;
    bool clear_value_valid;
    uint32_t clear_value;
    uint64_t last_used, content_serial, alias_copy_serial;
    uint64_t used_frame;   /* surface_frame_serial when last bound or sampled */
    /* Without a snapshot: a hash of guest RAM when the GPU took the target
     * over (it turned dirty), for abandoned_surface. */
    uint64_t ram_print;
    bool ram_print_valid;
    gfx::Box written_region;
    std::vector<uint64_t> written_mask;
    std::vector<uint8_t> source_snapshot;
    gfx::Ref<gfx::Texture> texture, staging;
    /* MSAA (nv2a_gpu_set_msaa): draws go to the multisampled twin; `texture`
     * is resolved from it before anything reads it (ms_newer), and drawn back
     * into it after anything else writes `texture` (ms_stale). */
    gfx::Ref<gfx::Texture> ms_texture;
    bool ms_newer, ms_stale;
};

struct CachedTexture {
    const uint8_t *source;
    uint32_t width, height, format, cube, pitch, linear, face_stride, depth;
    uint32_t mip_levels;
    uint64_t bytes;
    uint64_t validated_serial;   /* frame serial this entry's memcmp last matched */
    bool force_validate;         /* a GPU blit overwrote this image; re-check now */
    std::vector<uint8_t> source_snapshot;
    gfx::Ref<gfx::Texture> image;
    bool replaced;               /* `image` is not made from the snapshot */
    struct FileTexture *file;    /* the player's file for it (nv2a_gpu_set_texture_files), read or not */
};

struct DepthSurface {
    uint8_t *memory;
    uint32_t width, height, pitch, format;
    uint32_t texture_width, texture_height;   /* as Surface */
    gfx::Ref<gfx::Texture> resolve, upload;
    bool dirty, needs_refresh, snapshot_valid;
    bool clear_value_valid;
    uint32_t clear_value;
    uint64_t last_used, content_serial;
    uint64_t used_frame;   /* as Surface */
    uint64_t ram_print;    /* as Surface */
    bool ram_print_valid;
    gfx::Box written_region;
    std::vector<uint64_t> written_mask;
    std::vector<uint8_t> source_snapshot;
    gfx::Ref<gfx::Texture> texture, staging;   /* texture is also sampled: shadow-map stages */
    gfx::Ref<gfx::Texture> ms_texture;         /* as Surface */
    bool ms_newer, ms_stale;
    bool exact;   /* a shadow map kept as float depth (see exact_shadow_depth) */
    uint64_t drawn;   /* when it was last a target (depth_drawn_serial) */
    uint64_t drawn_before;   /* and when before that */
    bool scene_owned;   /* drawn with colour: a colour-masked pass over it is no shadow map */
};
static uint64_t depth_drawn_serial;

/* RECOMP_RENDER_SCALE=<n> (1 to 8, may be fractional): colour targets, and
 * the depth targets drawn with them, are n times the title's size on each
 * axis. Vertex positions arrive in the title's pixels and are mapped through
 * its viewport size, so geometry fills the larger target by itself; scissors,
 * window clips and target-to-target copies are scaled where they are set. A
 * depth target only ever drawn without colour (a shadow map) keeps its size.
 *
 * Unset or "auto": the primary monitor's own height (1.5 on 720p, 2.25 on
 * 1080p, 3 on 1440p, 4.5 on 4K; at least 1). It was the whole multiple of
 * 480 lines that covered the height: on a 720p laptop that rendered 960
 * lines and shrank them, at half the frame rate of 480p on an Intel UHD 620
 * class GPU (issue #37); on a Steam Deck, 960 for its 800.
 *
 * nv2a_gpu_set_render_scale changes it while the title runs; the change waits
 * for the next flip, where every target is redrawn at the new size. */
static float automatic_render_scale()
{
    DEVMODEA mode = {};
    mode.dmSize = sizeof mode;
    if (!EnumDisplaySettingsA(nullptr, ENUM_CURRENT_SETTINGS, &mode) || !mode.dmPelsHeight) return 1.0f;
    float automatic = std::min(std::max(mode.dmPelsHeight / 480.0f, 1.0f), 8.0f);
    std::fprintf(stderr, "[GPU] render scale %gx (monitor %lux%lu)\n", automatic,
                 (unsigned long)mode.dmPelsWidth, (unsigned long)mode.dmPelsHeight);
    return automatic;
}

static float requested_render_scale(float requested)
{
    if (requested == 0.0f) return automatic_render_scale();
    return requested >= 1.0f && requested <= 8.0f ? requested : 1.0f;
}

static float current_render_scale;
/* Set by any thread, taken at a flip: the scale asked for (0 automatic), or -1
 * for no change. */
static std::atomic<float> pending_render_scale{-1.0f};

static float render_scale()
{
    if (current_render_scale == 0.0f) {
        const char *value = std::getenv("RECOMP_RENDER_SCALE");
        current_render_scale = requested_render_scale(
            !value || !*value || !_stricmp(value, "auto") ? 0.0f : (float)std::atof(value));
    }
    return current_render_scale;
}

/* Widescreen (nv2a_gpu_set_wide_factor): screen-shaped targets -- the
 * display mode's size, or twice it on an axis for an anti-aliased surface --
 * are wider than the title made them by `wide_factor` (16:9 is 4/3 of 4:3).
 * Positions still arrive in the title's 4:3 pixels, so the picture is
 * stretched across the target; the draw undoes the stretch:
 *
 *   - a 3D draw has the x row of its projection divided by the factor, which
 *     widens the view instead (Hor+). Turok's rigid programs project through
 *     c[96], its skinned ones through c[187] (their bone palette is at
 *     c[96] + a0), and the fixed-function transform through c[0], about its
 *     view's centre (scale_fixed_projection);
 *   - a 2D draw (a program that projects through neither) is squeezed back to
 *     the middle 4:3 by the geometry shader, triangle by triangle, unless the
 *     triangle reaches the left or right edge: backdrops, fades and edge
 *     effects span the screen, the HUD and text keep their shape. A draw
 *     that reaches both edges is left whole (nv2a_pb_exec_batch_spans), so
 *     a full-screen effect drawn in strips stays in one piece.
 *
 * A frame with no 3D draw on the screen (a loading screen, a menu) is a 2D
 * picture made for 4:3: two in a row and the targets go back to 4:3 until a
 * 3D draw comes back. Not in a wide layout, whose 2D is placed for it: black
 * frames between a page and a level are no 4:3 picture.
 *
 * What is asked for applies from the next flip, or at once while nothing is
 * drawn on the screen in this frame (wide_at_frame_start): a title that asks
 * as it starts a frame has that frame in its new shape already. */
/* MSAA: samples per pixel of the screen-shaped targets, 1 for none. */
static UINT msaa_samples = 1;
static std::atomic<int> pending_msaa{-1};

static float wide_factor = 1.0f;
static std::atomic<float> pending_wide_factor{-1.0f};
static bool wide_layout;                    /* nv2a_gpu_set_wide_layout */
static std::atomic<int> pending_wide_layout{-1};
static bool wide_frames = true;             /* this frame's targets are wide */
static unsigned frames_without_3d, screen_3d_draws;
static unsigned screen_draws;               /* in this frame, 2D ones too */

extern "C" void xbox_FramebufferSize(uint32_t *width, uint32_t *height);

static bool screen_shaped(uint32_t width, uint32_t height)
{
    uint32_t screen_width = 640, screen_height = 480;
    xbox_FramebufferSize(&screen_width, &screen_height);
    return screen_height && (height == screen_height || height == 2 * screen_height) &&
           (width == screen_width || width == 2 * screen_width);
}

/* Heat haze (nv2a_gpu_set_heat_haze): 0 as the console draws it; 1 smooth,
 * the offsets of a bump stage read filtered (bump_source_smoothing); 2 sharp,
 * full-resolution scene refraction with feathered particle edges; 3 off;
 * 4 as the GameCube release draws it (heat_haze_sharp, and the shader's
 * gamecube_heat_offset). RECOMP_SMOOTH_BUMP=1 starts at 1. */
static int heat_haze = -1;
static std::atomic<int> pending_heat_haze{-1};

static int heat_haze_mode()
{
    if (heat_haze < 0) {
        const char *value = std::getenv("RECOMP_SMOOTH_BUMP");
        heat_haze = value && *value && *value != '0' ? 1 : 0;
    }
    return heat_haze;
}

/* Enhanced and GameCube: both refract the current full-resolution scene
 * rather than the title's 256x256 copy of it. */
static bool heat_haze_sharp()
{
    return heat_haze_mode() == 2 || heat_haze_mode() == 4;
}

/* How much finer than the render scale a target is drawn: with a sharp heat
 * haze, one well under the screen's size gets the screen's density, up to 4x. */
static UINT extent_at(uint32_t size, float factor)
{
    if (factor == 1.0f) return size;
    return std::min<UINT>((UINT)((float)size * factor + 0.5f), 16384u);
}

/* Screen-width 3D (scene_half_width): a title that draws its 3D view twice
 * the screen's width (Turok Evolution: 1280x480, squeezed to 640 for the
 * screen -- two samples per pixel across, its own anti-aliasing) has those
 * targets drawn at half that density across: the screen's own width, so
 * every 3D draw (and DLAA or TAA) covers half the pixels, and the render
 * scale, MSAA or temporal AA take the place of the title's two samples.
 * 1, or 0.5 while it applies (apply_target_sizes). */
static float double_width_density = 1.0f;

/* The size of a screen target drawn `wide` times 4:3's width. */
static void screen_target_size(uint32_t width, uint32_t height, float wide, UINT &texture_width, UINT &texture_height)
{
    uint32_t screen_width = 640, screen_height = 480;
    if (double_width_density != 1.0f) {
        xbox_FramebufferSize(&screen_width, &screen_height);
        if (width == 2 * screen_width) wide *= double_width_density;
    }
    texture_width = extent_at(width, render_scale() * wide);
    texture_height = extent_at(height, render_scale());
}

/* A target's texture size: `scaled` false for a depth-only target. */
static void texture_size(uint32_t width, uint32_t height, bool scaled, UINT &texture_width, UINT &texture_height)
{
    if (scaled && screen_shaped(width, height)) {
        screen_target_size(width, height, wide_frames ? wide_factor : 1.0f, texture_width, texture_height);
        return;
    }
    float scale = scaled ? render_scale() : 1.0f;
    texture_width = extent_at(width, scale);
    texture_height = extent_at(height, scale);
}

template<typename Target>
static bool is_scaled(const Target &target)
{
    return target.texture_width != target.width || target.texture_height != target.height;
}

/* An exact shadow map's texture is float depth, so like a scaled one it
 * reaches guest RAM (16-bit) through its resolve and upload. */
static bool is_scaled(const DepthSurface &target)
{
    return target.exact || target.texture_width != target.width || target.texture_height != target.height;
}

/* Depth targets seen in a depth-only draw: those stay at the title's size. */
static std::set<const uint8_t *> depth_only_targets;

static bool depth_scaled(const uint8_t *memory)
{
    return !depth_only_targets.count(memory);
}

/* Exact shadow maps. A 16-bit shadow map stores whole depth steps, and with
 * Turok Evolution's light camera (near plane 0.1, about 200 units out) one
 * step is several units deep -- deeper than a creature. A wall up to a step
 * in front of a body (between it and the light) then compares as behind it
 * and takes its shadow: the streaks up walls and buildings near bodies. So a
 * depth target once read as a shadow map (and only ever drawn without
 * colour) is drawn as float depth, unrounded and without the title's polygon
 * offset (a tenth of a step, there for the rounding; exact, it would lift a
 * body lying flat off its own shadow). Guest RAM still gets 16-bit depth.
 * nv2a_gpu_set_shadow_mode switches it (a map changes kind at its next
 * draw, get_depth); RECOMP_SHADOW_EXACT=0/1 overrides that. Off is the 16-bit
 * map, as the Xbox draws it. */
static std::set<const uint8_t *> shadow_map_targets;
static std::atomic<int> shadow_mode{1};
static std::atomic<bool> shadow_indoor{false};

extern "C" void nv2a_gpu_set_shadow_mode(int mode)
{
    shadow_mode.store(mode, std::memory_order_relaxed);
}

extern "C" void nv2a_gpu_set_shadow_indoor(int indoor)
{
    shadow_indoor.store(indoor != 0, std::memory_order_relaxed);
}

/* The level's own surfaces (nv2a_gpu_set_shadow_level), as triangles in the
 * world: kept until the title hands over others. */
static std::mutex shadow_level_lock;
static std::vector<float> shadow_level_positions;
static std::atomic<uint32_t> shadow_level_serial{0};

extern "C" void nv2a_gpu_set_shadow_level(const float *positions, uint32_t vertices)
{
    std::lock_guard<std::mutex> hold(shadow_level_lock);
    if (positions && vertices) shadow_level_positions.assign(positions, positions + (size_t)vertices * 3);
    else shadow_level_positions.clear();
    shadow_level_serial.fetch_add(1, std::memory_order_relaxed);
}

/* The level is asked for with enhanced shadows; RECOMP_SHADOW_LEVEL=0: never. */
static bool shadow_limit_wanted()
{
    static const bool off = []() {
        const char *value = std::getenv("RECOMP_SHADOW_LEVEL");
        return value && *value == '0';
    }();
    return !off && shadow_mode.load(std::memory_order_relaxed) != 0;
}

extern "C" int nv2a_gpu_shadow_level_wanted(void) { return shadow_limit_wanted(); }

static bool exact_shadow_depth()
{
    static const int forced = []() {
        const char *value = std::getenv("RECOMP_SHADOW_EXACT");
        return value ? (std::strcmp(value, "0") != 0 ? 1 : 0) : -1;
    }();
    return forced >= 0 ? forced != 0 : shadow_mode.load(std::memory_order_relaxed) != 0;
}

static bool balcony_shadow_fade(bool exact, uint32_t stage, uint32_t format)
{
    return exact && stage == 3 && format == 0x30 && shadow_mode.load(std::memory_order_relaxed) != 0 &&
           shadow_indoor.load(std::memory_order_relaxed);
}

static bool wants_exact_depth(const uint8_t *memory, uint32_t format)
{
    return format == 1 && exact_shadow_depth() && !depth_scaled(memory) && shadow_map_targets.count(memory);
}

/* Shadow maps (depth-only targets) drawn 1, 2 or 4 times the title's size on
 * each axis, apart from the render scale: the title keeps its own map in
 * guest RAM, the GPU draws and samples a finer one (the shadow compare's
 * four-tap filter reads the texture's own size), so shadow edges are sharper
 * and less blocky. nv2a_gpu_set_shadow_scale changes it at the next flip;
 * RECOMP_SHADOW_SCALE sets the start. */
static float current_shadow_scale = 0.0f;
static std::atomic<int> pending_shadow_scale{-1};

static float shadow_scale()
{
    if (current_shadow_scale == 0.0f) {
        const char *value = std::getenv("RECOMP_SHADOW_SCALE");
        int factor = value ? std::atoi(value) : 1;
        current_shadow_scale = factor >= 4 ? 4.0f : factor >= 2 ? 2.0f : 1.0f;
    }
    return current_shadow_scale;
}

/* A depth target's texture size: the render scale's, or a shadow map's own. */
static void depth_texture_size(const uint8_t *memory, uint32_t width, uint32_t height, UINT &texture_width, UINT &texture_height)
{
    if (depth_scaled(memory)) {
        texture_size(width, height, true, texture_width, texture_height);
        return;
    }
    texture_width = extent_at(width, shadow_scale());
    texture_height = extent_at(height, shadow_scale());
}

/* One edge of a rectangle, from one target's pixels to another's. */
static LONG scale_edge(LONG value, uint32_t from, uint32_t to)
{
    return from == to ? value : (LONG)(((int64_t)value * to + from / 2) / from);
}

struct Constants {
    uint32_t control[4], misc[4], stages[8][4], final_input[4];
    uint32_t texture_control[4];
    float factors[18][4], fog[4], viewport[4], texture_info[4][4];
    float bump_matrix[4][4], bump_luminance[4][4];
    float fog_parameters[4];
    uint32_t fog_control[4];
    float fog_plane[4];
    uint32_t texture_key[4][4];
    float depth_range[4];
    float depth_offset[4];
    float shader_eye_vector[4];
    float vertex_constants[192][4];
    /* Fixed-function lighting. */
    uint32_t light_state[4];     /* x=lighting_enable, y=specular_enable, z=light_enable_mask, w=color_material */
    uint32_t light_control[4];   /* flags, normalization, skin mode, texgen viewer */
    float material[4];           /* xyz=emission, w=alpha */
    float scene_ambient[4];      /* xyz */
    float specular_power[4];     /* x=specular exponent */
    float light_ambient[8][4];
    float light_diffuse[8][4];
    float light_specular[8][4];
    float light_local_position[8][4];    /* xyz=position, w=range */
    float light_local_attenuation[8][4]; /* xyz=constant/linear/quadratic */
    float light_infinite_direction[8][4];
    float light_infinite_half_vector[8][4];
    float light_spot_direction[8][4];    /* xyz=direction, w=spot parameter */
    uint32_t texgen[4][4], texture_matrix_enable[4];
    uint32_t window_clip_control[4], window_clip_rects[8][4];
    float heat_transform[4][4];
    float taa[4];   /* temporal AA: jitter in clip units, previous constants valid */
    float shadow_light[4];   /* shadow_light_of, for the shadow map a stage reads */
    float level_shadow[3][4];   /* level_shadow_rows */
    float shadow_near[4];       /* near_shadow.part */
};

static_assert(sizeof(Constants) % 16 == 0 && sizeof(Constants) <= 65536, "D3D11 constant-buffer extent");

static std::vector<Surface> surfaces;
static std::vector<DepthSurface> depth_surfaces;
static uint64_t surface_use_serial;
static uint64_t surface_frame_serial = 1;   /* advances on every flip */
static uint64_t target_content_serial;
static std::vector<CachedTexture> textures;
/* Bind-time lookup is limited to entries with the same guest source address.
 * Rebuild after insertion, even when eviction keeps the cache size unchanged. */
static std::unordered_multimap<const void *, size_t> texture_index_by_source;
static size_t texture_index_count = (size_t)-1;
static void rebuild_texture_index()
{
    texture_index_by_source.clear();
    for (size_t i = 0; i < textures.size(); i++)
        texture_index_by_source.emplace(textures[i].source, i);
    texture_index_count = textures.size();
}
static bool pipeline_ready;
/* The last draw constants uploaded, and where: a draw with the same constants
 * binds that memory again while it is still there (Context::serial). */
static Constants uploaded_constants;
static bool uploaded_constants_valid;
static gfx::Upload uploaded_memory;
/* The device is the Direct3D 12 or Vulkan backend's, with fences of its own. */
static bool own_fences;
/* One Constants upload, 256-byte aligned as constant buffer offsets require. */
static constexpr UINT kConstantSlot = (UINT)((sizeof(Constants) + 255u) & ~255u);

struct SamplerVariant {
    std::array<uint32_t,10> key;
    gfx::Ref<gfx::Sampler> state;
};
static std::vector<SamplerVariant> sampler_cache;

struct ShaderVariant {
    std::array<uint32_t,45> key;
    gfx::Ref<gfx::Shader> shader;
    uint64_t last_used, bytecode_bytes;
    bool noted;   /* in this run's notes (the preload list) */
};
static std::vector<ShaderVariant> shader_variants;

struct VertexVariant {
    std::vector<uint32_t> key;
    gfx::Ref<gfx::VertexInput> input;
    uint32_t input_mask = 0;   /* the packed attributes its layout reads */
    uint64_t last_used, bytecode_bytes;
    bool noted = false;   /* in this run's notes (the preload list) */
};
static std::vector<VertexVariant> vertex_variants;

static uint64_t shader_use_serial;

template<typename Variant>
static Variant *cache_shader_variant(std::vector<Variant> &cache, Variant &&variant)
{
    constexpr uint64_t budget = 16 * 1024 * 1024;
    constexpr size_t maximum_entries = 512;
    if (variant.bytecode_bytes > budget) {
        std::fprintf(stderr, "[GPU] shader exceeds bytecode cache budget: %llu bytes\n",
                     (unsigned long long)variant.bytecode_bytes);
        return nullptr;
    }
    uint64_t bytes = 0;
    for (const auto &entry : cache) bytes += entry.bytecode_bytes;
    while (!cache.empty() && (cache.size() >= maximum_entries || bytes + variant.bytecode_bytes > budget)) {
        auto oldest = std::min_element(cache.begin(), cache.end(),
            [](const Variant &left, const Variant &right) { return left.last_used < right.last_used; });
        bytes -= oldest->bytecode_bytes;
        cache.erase(oldest);
        gpu_timing.shader_evictions++;
    }
    variant.last_used = ++shader_use_serial;
    cache.push_back(std::move(variant));
    return &cache.back();
}

static std::string vertex_mask(uint32_t mask)
{
    std::string result;
    const char components[] = "xyzw";
    for (uint32_t component = 0; component < 4; component++)
        if (mask & (8u >> component)) result += components[component];
    return result;
}

static std::string vertex_source(uint32_t mux, uint32_t temporary, uint32_t swizzle,
                                 uint32_t negate, uint32_t input, uint32_t constant, bool relative)
{
    std::string result;
    switch (mux) {
    case 1:
        if (temporary > 12) return {};
        result = temporary == 12 ? "outputs[0]" : "temporary[" + std::to_string(temporary) + "]";
        break;
    case 2: result = "input.attribute" + std::to_string(input); break;
    case 3:
        if (!relative && constant >= 192) return {};
        result = "vertexConstants[" + std::to_string(constant) + (relative ? "+address]" : "]");
        break;
    default: return {};
    }
    result += ".";
    const char components[] = "xyzw";
    for (uint32_t component = 0; component < 4; component++) result += components[(swizzle >> (6 - component * 2)) & 3];
    return negate ? "-(" + result + ")" : result;
}

static uint32_t vertex_program_word_count_scan(const Nv2aGpuDraw &state)
{
    if (!state.vertex_program || !state.vertex_valid || !state.vertex_constants || state.vertex_start >= 136) return 0;
    for (uint32_t slot = state.vertex_start; slot < 136; slot++) {
        if (state.vertex_valid[slot] != 15) return 0;
        if (state.vertex_program[slot][3] & 1u) return (slot - state.vertex_start + 1) * 4;
    }
    return 0;
}

/* A draw asks for this four times over and the program rarely changes from
 * one draw to the next: kept for the last (program, serial, start). */
static uint32_t vertex_program_word_count(const Nv2aGpuDraw &state)
{
    static thread_local const void *cached_program;
    static thread_local uint64_t cached_serial;
    static thread_local uint32_t cached_start, cached_words;
    if (!state.vertex_serial || !state.vertex_constants) return vertex_program_word_count_scan(state);
    if (state.vertex_serial != cached_serial || state.vertex_start != cached_start ||
            (const void *)state.vertex_program != cached_program) {
        cached_words = vertex_program_word_count_scan(state);
        cached_serial = state.vertex_serial;
        cached_start = state.vertex_start;
        cached_program = state.vertex_program;
    }
    return cached_words;
}

static bool vertex_program_key(const Nv2aGpuDraw &state, std::vector<uint32_t> &key)
{
    uint32_t words = vertex_program_word_count(state);
    if (!words) return false;
    key.resize(words);
    std::memcpy(key.data(), state.vertex_program + state.vertex_start, words * sizeof(uint32_t));
    return true;
}

/* A program's instructions in HLSL, one block each; false when it has one
 * the translation cannot take. */
static bool vertex_program_blocks(const std::vector<uint32_t> &key, bool state_program, std::vector<std::string> &blocks)
{
    blocks.clear();
    for (size_t instruction = 0; instruction < key.size(); instruction += 4) {
        std::string source;
        const uint32_t *words = key.data() + instruction;
        uint32_t mac = (words[1] >> 21) & 15, ilu = (words[1] >> 25) & 7;
        uint32_t input = (words[1] >> 9) & 15, constant = (words[1] >> 13) & 255;
        uint32_t destination = (words[3] >> 20) & 15, output = (words[3] >> 3) & 255;
        uint32_t mac_mask = (words[3] >> 24) & 15, ilu_mask = (words[3] >> 16) & 15, output_mask = (words[3] >> 12) & 15;
        bool relative = (words[3] & 2) != 0;
        if (mac > 13) return false;
        uint32_t usage = nv_cpu_vp_operand_usage(mac, ilu);
        std::string operand_a = usage & 1u ? vertex_source((words[2] >> 26) & 3, words[2] >> 28, words[1] & 255, (words[1] >> 8) & 1, input, constant, relative) : "float4(0,0,0,0)";
        std::string operand_b = usage & 2u ? vertex_source((words[2] >> 11) & 3, (words[2] >> 13) & 15, (words[2] >> 17) & 255, (words[2] >> 25) & 1, input, constant, relative) : "float4(0,0,0,0)";
        std::string operand_c = usage & 4u ? vertex_source((words[3] >> 28) & 3, ((words[2] & 3) << 2) | (words[3] >> 30), (words[2] >> 2) & 255, (words[2] >> 10) & 1, input, constant, relative) : "float4(0,0,0,0)";
        if (operand_a.empty() || operand_b.empty() || operand_c.empty()) return false;
        source += "{ float4 aa=" + operand_a + ",bb=" + operand_b + ",cc=" + operand_c + "; precise float4 macResult=0; float4 iluResult=0;\n";
        switch (mac) {
        case 0: case 13: break;
        case 1: source += "macResult=aa;\n"; break;
        case 2: source += "macResult=guest_multiply(aa,bb);\n"; break;
        case 3: source += "macResult=aa+cc;\n"; break;
        case 4: source += "macResult=guest_multiply(aa,bb)+cc;\n"; break;
        case 5: case 6: case 7:
            source += "float4 product=guest_multiply(aa,bb); macResult=product.x+product.y+product.z";
            source += mac == 6 ? "+bb.w;\n" : mac == 7 ? "+product.w;\n" : ";\n";
            break;
        case 8: source += "macResult=float4(1,guest_multiply(aa,bb).y,aa.z,bb.w);\n"; break;
        case 9: source += "macResult=min(aa,bb);\n"; break;
        case 10: source += "macResult=max(aa,bb);\n"; break;
        case 11: source += "macResult=float4(aa<bb);\n"; break;
        case 12: source += "macResult=float4(aa>=bb);\n"; break;
        }
        switch (ilu) {
        case 0: break;
        case 1: source += "iluResult=cc;\n"; break;
        case 2: source += "iluResult=1/cc.x;\n"; break;
        case 3: source += "float reciprocal=1/cc.x; iluResult=(reciprocal<0?-1:1)*clamp(abs(reciprocal),5.421010862427522e-20,1.8446744073709552e19);\n"; break;
        case 4: source += "iluResult=1/sqrt(abs(cc.x));\n"; break;
        case 5: source += "iluResult=float4(exp2(floor(cc.x)),cc.x-floor(cc.x),exp2(cc.x),1);\n"; break;
        case 6: source += "float scalar=abs(cc.x); float exponent=log2(scalar); iluResult=float4(floor(exponent),scalar==0?1:scalar/exp2(floor(exponent)),exponent,1);\n"; break;
        case 7: source += "iluResult=float4(1,max(cc.x,0),cc.x>0?pow(max(cc.y,0),clamp(cc.w,-127.99609375,127.99609375)):0,1);\n"; break;
        }
        auto write = [&](const std::string &target, const std::string &result, uint32_t mask) {
            std::string components = vertex_mask(mask);
            source += target + "." + components + "=" + result + "." + components + ";\n";
        };
        bool selected_ilu = (words[3] & 4) != 0;
        if (output_mask && (selected_ilu ? ilu : mac)) {
            std::string result = selected_ilu ? "iluResult" : "macResult";
            if (!(words[3] & 0x800)) {
                if (!state_program || output >= 192) return false;
                write("vertexConstants[" + std::to_string(output) + "]", result, output_mask);
            }
            else if ((output & 15) == 15) source += "address=(int)floor(" + result + ".x);\n";
            else if ((output & 15) == 5) source += "outputs[5].x=" + result + "." + vertex_mask(output_mask).substr(0,1) + ";\n";
            else write("outputs[" + std::to_string(output & 15) + "]", result, output_mask);
        }
        if (mac == 13) source += "address=(int)floor(aa.x);\n";
        else if (mac && mac_mask && !(ilu && destination == 1)) {
            if (destination > 12) return false;
            write(destination == 12 ? "outputs[0]" : "temporary[" + std::to_string(destination) + "]", "macResult", mac_mask);
        }
        if (ilu && ilu_mask) {
            uint32_t ilu_destination = mac ? 1 : destination;
            if (ilu_destination > 12) return false;
            write(ilu_destination == 12 ? "outputs[0]" : "temporary[" + std::to_string(ilu_destination) + "]", "iluResult", ilu_mask);
        }
        source += "}\n";
        blocks.push_back(std::move(source));
    }
    return true;
}

/* Per-pixel lighting (nv2a_gpu_set_pixel_lighting). A vertex program lights
 * its vertices -- Turok's run up to four point lights, distance falloff and
 * a specular term through `lit` -- and the colour is interpolated across the
 * triangle: on a low-polygon character large areas share three values,
 * which jump together as it moves or a light comes into range. Here the
 * pixel shader runs the program again for each pixel and takes the colours
 * it ends with. The rest of the program -- position, texture coordinates,
 * fog -- stays per vertex, as does whatever the colours need that cannot be
 * interpolated: a skinning program picks its bone matrices with a0 from the
 * vertex's indices, so the pixel shader takes over after the last
 * instruction those colours depend on that uses a0, from the registers the
 * vertices hold at that point (the blended position and normal),
 * interpolated. A program that does not reach that point, or whose colours
 * follow its inputs linearly (plain vertex colour: interpolation is exact
 * already), stays as it is. */
namespace pixel_lighting {

enum : uint32_t { kOutputs = 32, kAddress = 48, kRegisters = 49, kCarried = 8 };

/* One half of an instruction: the MAC or the ILU operation. Registers: 0-12
 * temporaries (12 the position output, as the program reads it), 16+n the
 * inputs, 32+n the outputs, 48 a0; reads are register*4+component. */
struct Part {
    uint32_t op = 0;
    bool ilu = false, varying_product = false;
    std::vector<uint32_t> reads;
    std::vector<uint32_t> operands;   /* the registers it reads */
    std::vector<uint32_t> factors;    /* of those, a's and b's: what a product multiplies */
    std::vector<std::pair<uint32_t, uint32_t>> writes;   /* register, lanes (bit n: component n) */
};

static uint32_t lanes(uint32_t nv_mask)   /* the NV2A's x is bit 3 */
{
    return ((nv_mask >> 3) & 1) | ((nv_mask >> 1) & 2) | ((nv_mask << 1) & 4) | ((nv_mask << 3) & 8);
}

/* The components of operand `which` (0 a, 1 b, 2 c) an operation uses. */
static uint32_t operand_lanes(uint32_t op, bool ilu, uint32_t which, uint32_t written)
{
    if (ilu) return op == 7 ? 0xBu : op == 1 ? written : 1u;
    switch (op) {
    case 5: return 7;
    case 6: return which == 0 ? 7u : 15u;
    case 7: return 15;
    case 8: return which == 0 ? 6u : 10u;
    case 13: return 1;
    default: return written;
    }
}

static void decode(const uint32_t *words, Part &mac_part, Part &ilu_part)
{
    uint32_t mac = (words[1] >> 21) & 15, ilu = (words[1] >> 25) & 7;
    uint32_t input = (words[1] >> 9) & 15;
    uint32_t destination = (words[3] >> 20) & 15, output = (words[3] >> 3) & 255;
    uint32_t mac_mask = (words[3] >> 24) & 15, ilu_mask = (words[3] >> 16) & 15, output_mask = (words[3] >> 12) & 15;
    bool relative = (words[3] & 2) != 0, selected_ilu = (words[3] & 4) != 0;
    uint32_t usage = nv_cpu_vp_operand_usage(mac, ilu);
    struct Operand { bool used; uint32_t mux, temporary, swizzle; } operands[3] = {
        {(usage & 1u) != 0, (words[2] >> 26) & 3, words[2] >> 28, words[1] & 255},
        {(usage & 2u) != 0, (words[2] >> 11) & 3, (words[2] >> 13) & 15, (words[2] >> 17) & 255},
        {(usage & 4u) != 0, (words[3] >> 28) & 3, ((words[2] & 3) << 2) | (words[3] >> 30), (words[2] >> 2) & 255},
    };
    mac_part = Part(); ilu_part = Part();
    mac_part.op = mac; ilu_part.op = ilu; ilu_part.ilu = true;
    if (output_mask && (selected_ilu ? ilu : mac) && (words[3] & 0x800)) {
        uint32_t index = output & 15;
        uint32_t reg = index == 15 ? (uint32_t)kAddress : index == 0 ? 12u : kOutputs + index;
        (selected_ilu ? ilu_part : mac_part).writes.emplace_back(reg, index == 15 || index == 5 ? 1u : lanes(output_mask));
    }
    if (mac == 13) mac_part.writes.emplace_back(kAddress, 1u);
    else if (mac && mac_mask && !(ilu && destination == 1)) mac_part.writes.emplace_back(destination, lanes(mac_mask));
    if (ilu && ilu_mask) ilu_part.writes.emplace_back(mac ? 1u : destination, lanes(ilu_mask));
    auto written = [](const Part &part) {
        uint32_t all = 0;
        for (const auto &write : part.writes) all |= write.second;
        return all;
    };
    auto read = [&](Part &part, uint32_t which) {
        const Operand &operand = operands[which];
        uint32_t reg = operand.mux == 1 ? operand.temporary : operand.mux == 2 ? 16 + input : (uint32_t)kRegisters;
        if (operand.mux == 3 && relative) part.reads.push_back(kAddress * 4);
        if (reg >= kRegisters) return;
        part.operands.push_back(reg);
        if (which < 2) part.factors.push_back(reg);
        uint32_t use = operand_lanes(part.op, part.ilu, which, written(part));
        for (uint32_t lane = 0; lane < 4; lane++)
            if (use & (1u << lane)) part.reads.push_back(reg * 4 + ((operand.swizzle >> (6 - lane * 2)) & 3));
    };
    if (mac) {
        if (operands[0].used) read(mac_part, 0);
        if (operands[1].used) read(mac_part, 1);
        if (mac == 3 || mac == 4) read(mac_part, 2);
    }
    if (ilu) read(ilu_part, 2);
}

struct Cut {
    bool skinned = false;             /* picks its matrices with a0: a character's */
    uint32_t at = 0;                  /* the instruction the pixel shader starts at */
    std::vector<uint32_t> carried;    /* the registers it takes from the vertices */
    bool diffuse = false, specular = false;
};

/* Where a program's colours can be taken over per pixel, if anywhere. */
static bool analyse(const std::vector<uint32_t> &key, Cut &cut)
{
    size_t count = key.size() / 4;
    if (!count) return false;
    std::vector<std::array<Part, 2>> parts(count);
    for (size_t index = 0; index < count; index++) decode(key.data() + index * 4, parts[index][0], parts[index][1]);
    cut.skinned = false;
    for (const auto &instruction : parts)
        for (const auto &write : instruction[0].writes) if (write.first == kAddress) cut.skinned = true;
    /* Forward: which registers vary from vertex to vertex, and which do so
     * other than linearly -- a product of two varying values, a minimum,
     * maximum, comparison or any ILU function of one. */
    std::array<bool, kRegisters> varies{}, curved{};
    for (uint32_t input = 16; input < 32; input++) varies[input] = true;
    for (auto &instruction : parts) for (Part &part : instruction) {
        if (!part.op || part.writes.empty()) continue;
        bool varying = false, bent = false;
        uint32_t varying_factors = 0;
        for (uint32_t reg : part.operands) if (varies[reg]) varying = true;
        for (uint32_t reg : part.factors) if (varies[reg]) varying_factors++;
        for (uint32_t reg : part.operands) if (curved[reg]) bent = true;
        if (varying) {
            if (part.ilu) part.varying_product = part.op != 1;
            else if (part.op >= 9 && part.op <= 12) part.varying_product = true;
            else if (part.op == 2 || part.op == 4 || (part.op >= 5 && part.op <= 8)) part.varying_product = varying_factors > 1;
            bent = bent || part.varying_product;
        }
        for (const auto &write : part.writes) {
            if (varying) varies[write.first] = true;
            if (bent) curved[write.first] = true;
        }
    }
    cut.diffuse = curved[kOutputs + 3];
    cut.specular = curved[kOutputs + 4];
    if (!cut.diffuse && !cut.specular) return false;
    /* Backward, component by component: what the colours depend on from
     * instruction `from` on. */
    auto slice = [&](size_t from, std::vector<bool> &used) {
        std::vector<bool> live(kRegisters * 4, false);
        for (uint32_t lane = 0; lane < 4; lane++) {
            if (cut.diffuse) live[(kOutputs + 3) * 4 + lane] = true;
            if (cut.specular) live[(kOutputs + 4) * 4 + lane] = true;
        }
        used.assign(count, false);
        for (size_t index = count; index-- > from;) {
            /* Both halves read before either writes. */
            bool needed[2] = {};
            for (int half = 0; half < 2; half++) {
                const Part &part = parts[index][half];
                if (!part.op) continue;
                for (const auto &write : part.writes)
                    for (uint32_t lane = 0; lane < 4; lane++)
                        if ((write.second & (1u << lane)) && live[write.first * 4 + lane]) needed[half] = true;
            }
            for (int half = 0; half < 2; half++) {
                if (!needed[half]) continue;
                used[index] = true;
                for (const auto &write : parts[index][half].writes)
                    for (uint32_t lane = 0; lane < 4; lane++)
                        if (write.second & (1u << lane)) live[write.first * 4 + lane] = false;
            }
            for (int half = 0; half < 2; half++)
                if (needed[half]) for (uint32_t component : parts[index][half].reads) live[component] = true;
        }
        return live;
    };
    std::vector<bool> used;
    slice(0, used);
    cut.at = 0;
    for (size_t index = 0; index < count; index++) {
        if (!used[index]) continue;
        for (const Part &part : parts[index]) {
            bool address = false;
            for (uint32_t component : part.reads) if (component / 4 == kAddress) address = true;
            for (const auto &write : part.writes) if (write.first == kAddress) address = true;
            if (part.op && address) cut.at = (uint32_t)index + 1;
        }
    }
    std::vector<bool> live = slice(cut.at, used);
    /* It must still bend there: otherwise the vertices' colours are as good. */
    bool bends = false;
    for (size_t index = cut.at; index < count; index++)
        if (used[index] && (parts[index][0].varying_product || parts[index][1].varying_product)) bends = true;
    if (!bends) return false;
    /* What the registers hold at the cut: a register not written before it
     * holds what the program starts with, as it will in the pixel shader. */
    std::array<bool, kRegisters> written{};
    for (size_t index = 0; index < cut.at; index++)
        for (const Part &part : parts[index]) for (const auto &write : part.writes) written[write.first] = true;
    cut.carried.clear();
    for (uint32_t reg = 0; reg < kRegisters; reg++) {
        bool needed = false;
        for (uint32_t lane = 0; lane < 4; lane++) if (live[reg * 4 + lane]) needed = true;
        if (!needed || (reg < 16 || reg >= kOutputs ? !written[reg] : false)) continue;
        if (reg == kAddress || (reg > 12 && reg < 16)) return false;
        cut.carried.push_back(reg);
    }
    return cut.carried.size() <= kCarried;
}

static std::string register_name(uint32_t reg)
{
    if (reg < 12) return "temporary[" + std::to_string(reg) + "]";
    if (reg == 12) return "outputs[0]";
    if (reg < kOutputs) return "input.attribute" + std::to_string(reg - 16);
    return "outputs[" + std::to_string(reg - kOutputs) + "]";
}

}   /* namespace pixel_lighting */

static const char vertex_program_reset[] =
    "[unroll]for(uint index=0;index<13;index++)temporary[index]=0; [unroll]for(uint index=0;index<16;index++)outputs[index]=float4(0,0,0,1);\n";

/* The pixel shader's half of a program lit per pixel: its instructions from
 * the cut on, from the registers carried to it, ending with the colours. */
static std::string pixel_lighting_function(const std::vector<uint32_t> &key)
{
    pixel_lighting::Cut cut;
    std::vector<std::string> blocks;
    if (!vertex_program_blocks(key, false, blocks) || !pixel_lighting::analyse(key, cut)) return {};
    std::string source = "\nstruct GuestVertex {";
    for (uint32_t attribute = 0; attribute < 16; attribute++) source += "float4 attribute" + std::to_string(attribute) + ";";
    source += "};\nvoid pixel_lighting(inout Pixel pixel) {\nGuestVertex input=(GuestVertex)0; float4 temporary[13]; float4 outputs[16]; int address=0;\n";
    source += vertex_program_reset;
    for (size_t index = 0; index < cut.carried.size(); index++)
        source += pixel_lighting::register_name(cut.carried[index]) + "=pixel.lightCut[" + std::to_string(index) + "];\n";
    for (size_t index = cut.at; index < blocks.size(); index++) source += blocks[index];
    if (cut.diffuse) source += "pixel.diffuse=saturate(outputs[3]);\n";
    if (cut.specular) source += "pixel.specular=saturate(outputs[4]);\n";
    source += "}\n";
    return source;
}

/* lit: the program's vertex half for per-pixel lighting, which also hands
 * the pixel shader the registers it carries (pixel_lighting::analyse). */
static std::string vertex_program_source(const std::vector<uint32_t> &key, bool state_program, bool lit = false)
{
    std::vector<std::string> blocks;
    if (!vertex_program_blocks(key, state_program, blocks)) return {};
    pixel_lighting::Cut cut;
    if (lit && (state_program || !pixel_lighting::analyse(key, cut))) return {};
    std::string source = state_program ? "" : "#define NV_FIXED_TRANSFORM 0\n";
    if (lit) source += "#define NV_PIXEL_LIGHTING 1\n";
    source += nv2a_gpu_shader_source;
    source += "\nstruct GuestVertex {\n";
    for (uint32_t attribute = 0; attribute < 16; attribute++)
        source += "float4 attribute" + std::to_string(attribute) + ":TEXCOORD" + std::to_string(attribute) + ";\n";
    source += "};\n";
    if (state_program) {
        source += "RWStructuredBuffer<float4> stateConstants:register(u0); cbuffer Attributes:register(b1) {float4 stateAttributes[16];};\n#define vertexConstants stateConstants\n[numthreads(1,1,1)]void cs_guest(uint3 dispatch:SV_DispatchThreadID) { GuestVertex input;\n";
        for (uint32_t attribute = 0; attribute < 16; attribute++)
            source += "input.attribute" + std::to_string(attribute) + "=stateAttributes[" + std::to_string(attribute) + "];\n";
    } else source += "Pixel vs_guest(GuestVertex input) {\n";
    source += "float4 temporary[13]; float4 outputs[16]; int address=0;\n";
    if (lit) source += "float4 lightCut[8]; [unroll]for(uint cut=0;cut<8;cut++)lightCut[cut]=0;\n";
    const std::string reset = vertex_program_reset;
    source += reset;
    std::string body;
    for (size_t index = 0; index <= blocks.size(); index++) {
        if (lit && index == cut.at)
            for (size_t carried = 0; carried < cut.carried.size(); carried++)
                source += "lightCut[" + std::to_string(carried) + "]=" + pixel_lighting::register_name(cut.carried[carried]) + ";\n";
        if (index < blocks.size()) { source += blocks[index]; body += blocks[index]; }
    }
    if (state_program) { source += "}\n"; return source; }
    /* Temporal AA: the program again with the frame before's constants, for
     * where this vertex was then (vs_core's previous). */
    std::string previous_body;
    previous_body.reserve(body.size() + body.size() / 8);
    for (size_t at = 0;;) {
        size_t found = body.find("vertexConstants[", at);
        previous_body += body.substr(at, found == std::string::npos ? std::string::npos : found - at);
        if (found == std::string::npos) break;
        previous_body += "previousConstants[";
        at = found + 16;
    }
    source += "Vertex bridge=(Vertex)0; bridge.position=outputs[0]; bridge.diffuse=saturate(outputs[3]); bridge.specular=saturate(outputs[4]); bridge.tex0=outputs[9]; bridge.tex1=outputs[10]; bridge.tex2=outputs[11]; bridge.tex3=outputs[12]; bridge.fogCoordinate=outputs[5].x;\n";
    source += "float fogCoordinate=outputs[5].x; float4 previous=outputs[0];\n";
    source += "[branch]if(taa.z!=0) { address=0;\n" + reset + previous_body + "previous=outputs[0]; }\n";
    source += "Pixel result=vs_core(bridge,previous); result.fog=fog_factor(fogCoordinate);\n";
    if (lit) source += "[unroll]for(uint carried=0;carried<8;carried++)result.lightCut[carried]=lightCut[carried];\n";
    source += "return result; }\n";
    return source;
}

/* The title's projection registers, most specific first
 * (nv2a_gpu_set_projection_registers): D3D's c0 by default. */
static int projection_registers[4] = {96};
static int projection_register_count = 1;
static uint32_t projection_registers_serial = 1;

extern "C" void nv2a_gpu_set_projection_registers(const int *registers, int count)
{
    projection_registers_serial++;
    projection_register_count = 0;
    for (int index = 0; index < count && index < 4; index++)
        if (registers[index] >= 0 && registers[index] < 192)
            projection_registers[projection_register_count++] = registers[index];
}

/* The register a draw projects x through, read directly (not through a0): -1
 * for a draw in screen space. The fixed-function transform's is c[0]. */
static int projection_register_scan(const Nv2aGpuDraw &state)
{
    uint32_t words = vertex_program_word_count(state), found = 0;
    for (uint32_t slot = state.vertex_start; slot < state.vertex_start + words / 4; slot++) {
        const uint32_t *word = state.vertex_program[slot];
        if (word[3] & 2) continue;
        uint32_t usage = nv_cpu_vp_operand_usage((word[1] >> 21) & 15, (word[1] >> 25) & 7);
        bool reads = (usage & 1 && ((word[2] >> 26) & 3) == 3) || (usage & 2 && ((word[2] >> 11) & 3) == 3) ||
                     (usage & 4 && ((word[3] >> 28) & 3) == 3);
        uint32_t constant = (word[1] >> 13) & 255;
        for (int index = 0; reads && index < projection_register_count; index++)
            if ((int)constant == projection_registers[index]) found |= 1u << index;
    }
    for (int index = 0; index < projection_register_count; index++)
        if (found & (1u << index)) return projection_registers[index];
    return -1;
}

/* Kept like vertex_program_word_count's answer, and for the same registers. */
static int projection_register(const Nv2aGpuDraw &state)
{
    if (!state.vertex_program) return state.fixed_transform ? 0 : -1;
    static thread_local const void *cached_program;
    static thread_local uint64_t cached_serial;
    static thread_local uint32_t cached_start, cached_registers;
    static thread_local int cached_projection;
    if (!state.vertex_serial || !state.vertex_constants) return projection_register_scan(state);
    if (state.vertex_serial != cached_serial || state.vertex_start != cached_start ||
            (const void *)state.vertex_program != cached_program || projection_registers_serial != cached_registers) {
        cached_projection = projection_register_scan(state);
        cached_serial = state.vertex_serial;
        cached_start = state.vertex_start;
        cached_program = state.vertex_program;
        cached_registers = projection_registers_serial;
    }
    return cached_projection;
}

/* Widescreen on a fixed-function draw. Its composite matrix ends in the
 * title's pixels, the viewport's centre already in it (x = right * scale + cx
 * * w), where a vertex program's row is the bare projection, the centre added
 * after. Scaling the whole row moved the picture towards the left edge (Turok
 * Evolution's bullet sparks: 3/8 across the screen instead of at the
 * crosshair), so only the part beside the centre is scaled. `axis` 0 is x, 1
 * is y. The centre is the row's component along the w row, where the view's
 * right and up are square to its forward; a matrix that is not such a view
 * takes the screen's. */
static void scale_fixed_projection(float (*rows)[4], int axis, float factor, const float *viewport)
{
    const float *w = rows[3];
    const auto dot = [](const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
    float forward = dot(w, w), centre[2], beside[2][3];
    bool view = forward > 0.0f;
    for (int row = 0; row < 2 && view; row++) {
        centre[row] = dot(rows[row], w) / forward;
        for (int component = 0; component < 3; component++)
            beside[row][component] = rows[row][component] - centre[row] * w[component];
        float at = centre[row] + rows[59][row];
        view = std::isfinite(at) && at >= 0.0f && at <= viewport[row];
    }
    if (view) {
        float across = dot(beside[0], beside[0]), up = dot(beside[1], beside[1]), skew = dot(beside[0], beside[1]);
        view = across > 0.0f && up > 0.0f && skew * skew <= 1e-4f * across * up;
    }
    float middle = view ? centre[axis] : viewport[axis] * 0.5f - rows[59][axis];
    static bool logged;
    if (!logged) {
        logged = true;
        std::fprintf(stderr, "[GPU] widescreen: first fixed-function draw, centre %.2f of %.0f (%s), factor %.3f\n",
                     middle + rows[59][axis], viewport[axis], view ? "its view's" : "the screen's", factor);
    }
    for (int component = 0; component < 4; component++)
        rows[axis][component] = (rows[axis][component] - middle * w[component]) * factor + middle * w[component];
}

/* Compiled shaders persist on disk: each guest shader variant costs fxc
 * 50-200 ms, paid on the frame that first draws with it -- the stutter the
 * first time a scene shows a new material. With the cache that happens once
 * per machine, not once per session. The key covers the source, the
 * definitions, entry point, profile and flags, so a changed shader simply
 * misses. Directory: RECOMP_SHADER_CACHE, default
 * %LOCALAPPDATA%\xboxrecomp\shadercache; RECOMP_SHADER_CACHE=0 turns it off. */
static const std::wstring &shader_cache_directory()
{
    static const std::wstring directory = [] {
        std::wstring path;
        const char *setting = std::getenv("RECOMP_SHADER_CACHE");
        if (setting && !std::strcmp(setting, "0")) return path;
        if (setting && *setting) {
            int length = MultiByteToWideChar(CP_UTF8, 0, setting, -1, nullptr, 0);
            path.resize(length > 0 ? length - 1 : 0);
            if (length > 1) MultiByteToWideChar(CP_UTF8, 0, setting, -1, &path[0], length);
        } else {
            wchar_t base[MAX_PATH];
            DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
            if (!length || length >= MAX_PATH) return path;
            path = std::wstring(base) + L"\\xboxrecomp";
            CreateDirectoryW(path.c_str(), nullptr);
            path += L"\\shadercache";
        }
        CreateDirectoryW(path.c_str(), nullptr);
        DWORD attributes = GetFileAttributesW(path.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY)) path.clear();
        return path;
    }();
    return directory;
}

/* The same folder for the other renderers' caches (empty: none). */
extern "C" const wchar_t *nv2a_shader_cache_directory(void)
{
    return shader_cache_directory().c_str();
}

static void shader_key_mix(uint64_t key[2], const void *data, size_t size)
{
    const unsigned char *bytes = (const unsigned char *)data;
    for (size_t index = 0; index < size; index++) {
        key[0] = (key[0] ^ bytes[index]) * 0x100000001B3ull;
        key[1] = (key[1] ^ bytes[index]) * 0x9E3779B97F4A7C15ull + 0x632BE59BD9B4E019ull;
    }
    key[0] = (key[0] ^ size) * 0x100000001B3ull;   /* separates the fields */
}

static HRESULT compile_shader_cached(const char *source, size_t size, const char *name, const D3D_SHADER_MACRO *defines,
                                     const char *entry, const char *profile, UINT flags,
                                     ComPtr<ID3DBlob> &code, ComPtr<ID3DBlob> &errors, bool compile)
{
    /* RECOMP_DEPTH_INTERP=screen: the pixel's z from a noperspective
     * interpolant, as before (see finish_pixel); for comparing. It goes in
     * front of the source, so the shader cache keeps the variants apart. */
    static const std::string switches = [] {
        std::string text;
        const char *depth = std::getenv("RECOMP_DEPTH_INTERP");
        if (depth && !std::strcmp(depth, "screen")) text += "#define NV_DEPTH_SCREEN 1\n";
        /* RECOMP_SHADOW_LEVEL=show: a hole where the shadow limit ended a shadow. */
        const char *limit = std::getenv("RECOMP_SHADOW_LEVEL");
        if (limit && !std::strcmp(limit, "show")) text += "#define NV_SHADOW_LIMIT_SHOW 1\n";
        return text;
    }();
    std::string prefixed;
    if (!switches.empty()) {
        prefixed.assign(switches).append(source, size);
        source = prefixed.data(); size = prefixed.size();
    }
    const std::wstring &directory = shader_cache_directory();
    std::wstring path;
    if (!directory.empty()) {
        uint64_t key[2] = {0xCBF29CE484222325ull, 0x84222325CBF29CE4ull};
        shader_key_mix(key, source, size);
        if (vulkan_shaders && nv2a_specialize::wanted(defines)) {
            static const char written_out[] = "written-out-v2";   /* nv2a_shader_specialize.h */
            shader_key_mix(key, written_out, sizeof written_out);
        }
        if (vulkan_shaders) {   /* where a slot's binding is (nv2a_vulkan_shader.h) */
            static const char bindings[] = "t7-s23";
            shader_key_mix(key, bindings, sizeof bindings);
        }
        shader_key_mix(key, entry, std::strlen(entry));
        shader_key_mix(key, profile, std::strlen(profile));
        shader_key_mix(key, &flags, sizeof flags);
        for (const D3D_SHADER_MACRO *macro = defines; macro && macro->Name; macro++) {
            shader_key_mix(key, macro->Name, std::strlen(macro->Name));
            shader_key_mix(key, macro->Definition, std::strlen(macro->Definition));
        }
        wchar_t file[40];
        swprintf(file, 40, vulkan_shaders ? L"\\%016llx%016llx.spv" : L"\\%016llx%016llx.dxbc",
                 (unsigned long long)key[0], (unsigned long long)key[1]);
        path = directory + file;
        HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (handle != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER length = {};
            DWORD read = 0;
            bool loaded = GetFileSizeEx(handle, &length) && length.QuadPart > 0 && length.QuadPart < (64 << 20) &&
                          SUCCEEDED(D3DCreateBlob((SIZE_T)length.QuadPart, &code)) &&
                          ReadFile(handle, code->GetBufferPointer(), (DWORD)length.QuadPart, &read, nullptr) &&
                          read == (DWORD)length.QuadPart && read >= 4 &&
                          (vulkan_shaders ? nv2a_vulkan_is_spirv(code->GetBufferPointer(), read)
                                          : !std::memcmp(code->GetBufferPointer(), "DXBC", 4));
            CloseHandle(handle);
            if (loaded && !vulkan_shaders && nv2a_vulkan_check_enabled())
                nv2a_vulkan_check(source, size, name, defines, entry, profile, flags, code.Get());
            if (loaded) { gpu_timing.shader_disk_hits++; return S_OK; }
            code.Reset();
        }
    }
    if (!compile) return E_PENDING;
    compiling_cached = true;
    HRESULT result = shader_compile(source, size, name, defines, nullptr, entry, profile, flags, 0, &code, &errors);
    compiling_cached = false;
    if (SUCCEEDED(result) && !path.empty()) {
        /* Written under a unique name and renamed into place, so a reader
         * (or a second compile of the same shader) never sees half a file. */
        wchar_t suffix[32];
        swprintf(suffix, 32, L".%lu.%lu.tmp", (unsigned long)GetCurrentProcessId(), (unsigned long)GetCurrentThreadId());
        std::wstring temporary = path + suffix;
        HANDLE handle = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (handle != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            bool complete = WriteFile(handle, code->GetBufferPointer(), (DWORD)code->GetBufferSize(), &written, nullptr) &&
                            written == code->GetBufferSize();
            CloseHandle(handle);
            if (!complete || !MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
                DeleteFileW(temporary.c_str());
        }
    }
    return result;
}

extern "C" int nv2a_gpu_execute_state(const uint32_t program[136][4], const uint32_t valid[136], uint32_t start,
                                      const float attributes[16][4], float constants[192][4])
{
    GpuTimer state_timer(gpu_timing.state);
    struct StateVariant {
        std::vector<uint32_t> key;
        gfx::Ref<gfx::Shader> shader;
    };
    static std::vector<StateVariant> variants;
    if (!program || !valid || !attributes || !constants || !nv2a_gpu_available()) return 0;
    Nv2aGpuDraw state = {};
    state.vertex_program = program; state.vertex_valid = valid; state.vertex_start = start; state.vertex_constants = constants;
    StateVariant variant;
    if (!vertex_program_key(state, variant.key)) return 0;
    gfx::Ref<gfx::Shader> shader;
    for (auto &cached : variants) if (cached.key == variant.key) { shader = cached.shader; break; }
    if (!shader) {
        std::string source = vertex_program_source(variant.key, true);
        if (source.empty()) return 0;
        ComPtr<ID3DBlob> code, errors;
        HRESULT result = compile_shader_cached(source.data(), source.size(), "NV2A-state", nullptr, "cs_guest", "cs_5_0",
                                   D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_IEEE_STRICTNESS, code, errors);
        if (FAILED(result)) {
            std::fprintf(stderr, "[GPU] state compile: %s\n", errors ? (const char *)errors->GetBufferPointer() : "failed");
            return 0;
        }
        if (!(variant.shader = gpu->create_shader(gfx::Stage::Compute, code->GetBufferPointer(), code->GetBufferSize()))) return 0;
        shader = variant.shader;
        if (variants.size() >= 128) variants.erase(variants.begin());
        variants.push_back(std::move(variant));
    }
    gfx::BufferDesc description;
    description.bytes = 192 * 4 * sizeof(float);
    description.usage = gfx::StorageBuffer; description.stride = 4 * sizeof(float);
    gfx::Ref<gfx::Buffer> storage = gpu->create_buffer(description, constants);
    description.usage = gfx::StagingBuffer; description.stride = 0;
    gfx::Ref<gfx::Buffer> staging = gpu->create_buffer(description);
    description.bytes = 16 * 4 * sizeof(float); description.usage = gfx::ConstantBuffer;
    gfx::Ref<gfx::Buffer> attribute_buffer = gpu->create_buffer(description, attributes);
    if (!storage || !staging || !attribute_buffer) return 0;
    gctx->set_shader(gfx::Stage::Compute, shader.get());
    gctx->set_constants(gfx::ComputeStage, 1, attribute_buffer.get());
    gctx->set_storage(storage.get());
    gctx->dispatch(1, 1, 1);
    gctx->set_storage(nullptr);
    gctx->set_constants(gfx::ComputeStage, 1, (gfx::Buffer *)nullptr);
    gctx->set_shader(gfx::Stage::Compute, nullptr);
    gctx->copy(staging.get(), storage.get());
    gfx::Mapped mapped;
    if (!gctx->map(staging.get(), gfx::MapMode::Read, mapped)) return 0;
    std::memcpy(constants, mapped.data, 192 * 4 * sizeof(float));
    gctx->unmap(staging.get());
    return 1;
}

/* A pixel shader variant neither in memory nor on disk compiles on worker
 * threads; meanwhile its draws use the generic shader -- the same source
 * without NV_COMPILED, reading the combiner setup from the constant buffer
 * every draw already fills. Slower per pixel, so it only bridges the few
 * frames a compile takes, but it never stalls the frame. RECOMP_SHADER_ASYNC=0
 * compiles in the draw instead, as before. */
struct PixelCompileJob {
    std::array<uint32_t,45> key;
    std::array<std::string,8> values;
    ComPtr<ID3DBlob> code, errors;
    gfx::Ref<gfx::Shader> shader;
    bool generic = false;
    /* A vertex program instead: its words, HLSL and the objects made from it. */
    bool vertex = false;
    std::vector<uint32_t> vertex_key;
    std::string vertex_source;
    gfx::Ref<gfx::VertexInput> vertex_input;
    uint32_t vertex_mask = 0;
    bool preload = false;   /* from the preload list, not a draw's (see preload_shader_variants) */
    std::chrono::steady_clock::time_point queued, started;   /* a draw's: see report_late_shader */
    /* key[44] set: per-pixel lighting, this the program's pixel half (pixel_lighting_function). */
    std::string light_source;
};
static std::mutex pixel_jobs_lock;
static std::condition_variable pixel_jobs_signal;
static std::deque<std::shared_ptr<PixelCompileJob>> pixel_jobs_queued;
/* Vertex programs go first: until one is ready its draws are left out, while
 * a pixel shader's are drawn with the generic one. */
static std::deque<std::shared_ptr<PixelCompileJob>> vertex_jobs_queued;
/* Preloads: taken only when no draw's compile is queued. */
static std::deque<std::shared_ptr<PixelCompileJob>> pixel_jobs_preload;
static std::vector<std::shared_ptr<PixelCompileJob>> pixel_jobs_done;
static std::vector<std::array<uint32_t,45>> pixel_jobs_pending;
/* The same program can read differently packed attributes on another draw. */
using VertexCompileKey = std::pair<std::vector<uint32_t>, uint32_t>;
static std::vector<VertexCompileKey> vertex_jobs_pending;
/* A deterministic compiler/device failure is remembered for this run. Without
 * this, every draw of an unsupported shader can start the same failed job. */
static std::set<VertexCompileKey> vertex_jobs_failed;
static std::set<std::array<uint32_t,45>> pixel_jobs_failed;
static std::atomic<int> pixel_jobs_finished{0};
static gfx::Ref<gfx::Shader> generic_pixel_shader;
static bool generic_pixel_requested;

static bool pixel_compiles_async()
{
    static const bool enabled = [] {
        const char *setting = std::getenv("RECOMP_SHADER_ASYNC");
        return !(setting && *setting == '0');
    }();
    return enabled;
}

/* RECOMP_SHADOW_TOLERANCE=<units>: the exact shadow map's touching tolerance
 * (NV_SHADOW_TOLERANCE in the shader; 0.25 when unset). A diagnostic. */
static const char *shadow_tolerance()
{
    static std::string value = []() {
        const char *setting = std::getenv("RECOMP_SHADOW_TOLERANCE");
        double units = setting && *setting ? std::atof(setting) : 0.25;
        if (!(units >= 0.0 && units <= 64.0)) units = 0.25;
        char text[32];
        std::snprintf(text, sizeof text, "%.6g", units);
        if (setting && *setting) std::fprintf(stderr, "[GPU] shadow tolerance %s units\n", text);
        return std::string(text);
    }();
    return value.c_str();
}

/* RECOMP_SHADOW_GROUNDED=0: the balcony fade takes every shadow from more than a
 * guard's height above, as before its grounded-caster check (a diagnostic,
 * to weigh that check's cost; NV_SHADOW_GROUNDED in the shader). */
static const char *shadow_grounded()
{
    static const char *value = []() {
        const char *setting = std::getenv("RECOMP_SHADOW_GROUNDED");
        bool off = setting && *setting == '0';
        if (off) std::fprintf(stderr, "[GPU] balcony fade: grounded-caster check off\n");
        return off ? "0" : "1";
    }();
    return value;
}

static const char *const see_through_digits[16] = {"0", "1", "2", "3", "4", "5", "6", "7",
                                                 "8", "9", "10", "11", "12", "13", "14", "15"};
/* RECOMP_SEE_THROUGH_DEBUG=1: pixels the see-through fade would fade drawn
 * magenta instead (NV_SEE_DEBUG). */
static bool see_through_debug()
{
    static const bool on = [] {
        const char *value = std::getenv("RECOMP_SEE_THROUGH_DEBUG");
        return value && *value == '1';
    }();
    return on;
}

/* In a pixel variant's key[42], above the see-through mode: the draw takes
 * the shadow its stages have no room for (level_shadow). */
static constexpr uint32_t kLevelShadowKey = 0x1000u;
/* And here its water, better than its own (water_scene): 1 or 2. */
static constexpr uint32_t kWaterKey = 0x2000u;

static HRESULT compile_pixel_variant(const PixelCompileJob &job, ComPtr<ID3DBlob> &code, ComPtr<ID3DBlob> &errors,
                                     bool compile = true)
{
    const D3D_SHADER_MACRO generic_definitions[] = {{"NV_SHADOW_TOLERANCE", shadow_tolerance()}, {"NV_SHADOW_GROUNDED", shadow_grounded()}, {nullptr, nullptr}};
    if (job.generic)
        return compile_shader_cached(nv2a_gpu_shader_source, sizeof nv2a_gpu_shader_source - 1, "NV2A-generic", generic_definitions,
                                     "ps_main", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_IEEE_STRICTNESS,
                                     code, errors, compile);
    const auto &values = job.values;
    D3D_SHADER_MACRO definitions[] = {
        {"NV_COMPILED","1"}, {"NV_STAGE_COUNT",values[0].c_str()}, {"NV_COMBINER_CONTROL",values[1].c_str()},
        {"NV_STAGE_PROGRAM",values[2].c_str()}, {"NV_FINAL0",values[3].c_str()}, {"NV_FINAL1",values[4].c_str()},
        {"NV_STAGE_WORDS",values[5].c_str()}, {"NV_W_DEPTH",job.key[36] ? "1" : "0"},
        {"NV_TEXTURE_SIGNS",values[6].c_str()},
        {"NV_WINDOW_CLIP_MODE",values[7].c_str()},
        {"NV_DEPTH_ENABLED",job.key[37] ? "1" : "0"},
        {"NV_DEPTH_SEMANTIC",job.key[36] || job.key[43] ? "SV_DepthGreaterEqual" : "SV_DEPTH"},
        {"NV_SHADOW_TOLERANCE",shadow_tolerance()}, {"NV_SHADOW_GROUNDED",shadow_grounded()},
        /* key[42] above the window clip: the see-through mode (see_through_mode), only when set, so
         * every other variant keeps its cached code */
        {nullptr,nullptr}, {nullptr,nullptr}, {nullptr,nullptr}, {nullptr,nullptr}, {nullptr,nullptr}
    };
    size_t extra = sizeof definitions / sizeof *definitions - 5;
    if ((job.key[42] >> 8) & 15u) {
        definitions[extra++] = {"NV_SEE_THROUGH", see_through_digits[(job.key[42] >> 8) & 15u]};
        if (see_through_debug()) definitions[extra++] = {"NV_SEE_DEBUG", "1"};
    }
    if (job.key[42] & kLevelShadowKey) definitions[extra++] = {"NV_LEVEL_SHADOW", "1"};
    if (job.key[42] / kWaterKey & 3u) definitions[extra++] = {"NV_WATER", see_through_digits[job.key[42] / kWaterKey & 3u]};
    if (job.key[44]) {
        if (job.light_source.empty()) return E_FAIL;
        std::string source = std::string("#define NV_PIXEL_LIGHTING 1\n") + nv2a_gpu_shader_source + job.light_source;
        return compile_shader_cached(source.data(), source.size(), "NV2A-guest-lit", definitions,
                                     "ps_main", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_IEEE_STRICTNESS,
                                     code, errors, compile);
    }
    return compile_shader_cached(nv2a_gpu_shader_source, sizeof nv2a_gpu_shader_source - 1, "NV2A-guest", definitions,
                                 "ps_main", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_IEEE_STRICTNESS,
                                 code, errors, compile);
}

/* A vertex variant's input mask has this bit when it is a program's half for
 * per-pixel lighting (vertex_program_source's lit): the bit goes wherever the
 * mask does -- the variant cache, the compile queue, the preload notes. */
static constexpr uint32_t kLitVertexMask = 0x80000000u;

static HRESULT compile_vertex_variant(const PixelCompileJob &job, ComPtr<ID3DBlob> &code, ComPtr<ID3DBlob> &errors,
                                      bool compile = true)
{
    return compile_shader_cached(job.vertex_source.data(), job.vertex_source.size(), "NV2A-vertex", nullptr, "vs_guest",
                                 "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_IEEE_STRICTNESS, code, errors, compile);
}

/* The layout reads the attributes in `mask` packed in order (nv2a_gpu_draw
 * uploads only those); the rest -- inputs the program never reads -- alias
 * the first, as elements may overlap. */
static bool create_vertex_objects(ID3DBlob *code, gfx::Ref<gfx::VertexInput> &input, uint32_t mask)
{
    gfx::VertexAttribute elements[16];
    uint32_t packed = 0;
    for (uint32_t attribute = 0; attribute < 16; attribute++) {
        elements[attribute].semantic = "TEXCOORD";
        elements[attribute].index = attribute;
        elements[attribute].offset = (mask & (1u << attribute)) ? 16 * packed++ : 0;
    }
    input = gpu->create_input(code->GetBufferPointer(), code->GetBufferSize(), elements, 16, std::max(packed, 1u) * 16);
    return (bool)input;
}

static void pixel_compile_worker()
{
    for (;;) {
        std::shared_ptr<PixelCompileJob> job;
        {
            std::unique_lock<std::mutex> hold(pixel_jobs_lock);
            pixel_jobs_signal.wait(hold, [] {
                return !vertex_jobs_queued.empty() || !pixel_jobs_queued.empty() || !pixel_jobs_preload.empty();
            });
            auto &queue = !vertex_jobs_queued.empty() ? vertex_jobs_queued :
                          !pixel_jobs_queued.empty() ? pixel_jobs_queued : pixel_jobs_preload;
            job = queue.front();
            queue.pop_front();
        }
        job->started = std::chrono::steady_clock::now();
        if (job->preload) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        /* The device is free-threaded: the driver's own compile of the
         * bytecode (long for the generic shader) happens here too. */
        if (job->vertex) {
            if (SUCCEEDED(compile_vertex_variant(*job, job->code, job->errors)))
                create_vertex_objects(job->code.Get(), job->vertex_input, job->vertex_mask);
        } else if (SUCCEEDED(compile_pixel_variant(*job, job->code, job->errors)))
            job->shader = gpu->create_shader(gfx::Stage::Pixel, job->code->GetBufferPointer(), job->code->GetBufferSize());
        if (job->preload) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
        std::lock_guard<std::mutex> hold(pixel_jobs_lock);
        pixel_jobs_done.push_back(job);
        pixel_jobs_finished++;
    }
}

static void start_compile_workers()
{
    static std::once_flag started;
    std::call_once(started, [] {
        for (unsigned index = 0, threads = gfx::compile_threads(); index < threads; index++) std::thread(pixel_compile_worker).detach();
    });
}

static void queue_pixel_compile(std::shared_ptr<PixelCompileJob> job)
{
    start_compile_workers();
    std::lock_guard<std::mutex> hold(pixel_jobs_lock);
    if (job->vertex) vertex_jobs_pending.emplace_back(job->vertex_key, job->vertex_mask);
    else if (!job->generic) pixel_jobs_pending.push_back(job->key);
    job->queued = std::chrono::steady_clock::now();
    if (job->vertex) vertex_jobs_queued.push_back(job);
    else if (job->generic) pixel_jobs_queued.push_front(job);
    else pixel_jobs_queued.push_back(job);
    pixel_jobs_signal.notify_one();
}

/* Something new to the screen came late by this much: a vertex program's
 * draws were left out, a pixel shader's drawn with the generic one. Those
 * over a quarter of a second, for reading a player's log. */
static void report_late_shader(const PixelCompileJob &job)
{
    using ms = std::chrono::duration<double, std::milli>;
    static int shown;
    double all = ms(std::chrono::steady_clock::now() - job.queued).count(), waited = ms(job.started - job.queued).count();
    if (all < 250 || shown++ >= 40) return;
    std::fprintf(stderr, "[GPU] late %s shader: ready after %.0f ms, %.0f of them in the queue\n",
                 job.vertex ? "vertex" : job.generic ? "generic" : "pixel", all, waited);
}

/* How late something new came on screen: from the first draw left out for want
 * of its vertex shader or its pipeline to the first one made, by its programs
 * and first texture. Those over a quarter of a second are reported, and all of
 * them with RECOMP_LATE_LOG=1. Costs nothing while no draw is being left out. */
static void track_late_draw(const Nv2aGpuDraw &state, bool left_out)
{
    struct Late { std::chrono::steady_clock::time_point first, last; };
    static std::map<uint64_t, Late> outstanding;
    static const bool all = std::getenv("RECOMP_LATE_LOG") != nullptr;
    static int shown;
    if (!left_out && outstanding.empty()) return;
    using ms = std::chrono::duration<double, std::milli>;
    uint64_t hash = 0xCBF29CE484222325ull;
    auto add = [&hash](uint64_t value) { hash = (hash ^ value) * 0x100000001B3ull; hash ^= hash >> 29; };
    if (state.vertex_program)
        for (uint32_t i = 0, words = vertex_program_word_count(state); i < words; i++) add(state.vertex_program[state.vertex_start][i]);
    add(state.combiners.control); add(state.stage_program); add(state.combiners.rgb_input[0]);
    add((uint64_t)(uintptr_t)state.textures[0].source);
    auto now = std::chrono::steady_clock::now();
    auto found = outstanding.find(hash);
    if (left_out) {
        if (found == outstanding.end()) outstanding.emplace(hash, Late{now, now});
        else found->second.last = now;
    } else if (found != outstanding.end()) {
        double late = ms(now - found->second.first).count();
        if (all || (late >= 250 && shown++ < 40))
            std::fprintf(stderr, "[GPU] late draw: on screen %.0f ms after it was first wanted\n", late);
        outstanding.erase(found);
    }
    /* Gone from view before it was ready. */
    for (auto one = outstanding.begin(); one != outstanding.end();)
        if (ms(now - one->second.last).count() > 3000) one = outstanding.erase(one); else ++one;
}

/* Shader preloading. Each variant this machine creates is noted in
 * <shader cache>\\<executable>.variants, and a preloaded one again when a draw
 * first uses it, so the file lists them most recently used last. At the first
 * draw a thread reads it (keeping each key's last note, and writing that back
 * so the file stays short) and queues the newest 256 pixel and 256 vertex
 * variants behind any compile a draw is waiting for: the workers load (or,
 * with a changed shader source, compile) them and they are installed between
 * draws, so a level's shaders are ready before it draws them -- not made in
 * its first frame (11 ms of Turok Evolution's level start) or compiled while
 * it plays. A preloaded variant takes a free place in the cache, never one in
 * use, and is the first to go. RECOMP_SHADER_PRELOAD=0: none (still noted). */
static std::mutex manifest_lock;
static FILE *manifest_file;
enum : uint32_t { MANIFEST_PIXEL = 0x31584950u /* PIX1 */, MANIFEST_VERTEX = 0x31585456u /* VTX1 */ };
static constexpr size_t preload_limit = 256, manifest_limit = 1024, preload_room = 448;
static std::atomic<int> preload_queued{-1}, preload_finished{0}, preload_installed{0};
static std::chrono::steady_clock::time_point preload_started;

static const std::wstring &manifest_path()
{
    static const std::wstring path = [] {
        const std::wstring &directory = shader_cache_directory();
        if (directory.empty()) return std::wstring();
        wchar_t module[MAX_PATH];
        DWORD length = GetModuleFileNameW(nullptr, module, MAX_PATH);
        if (!length || length >= MAX_PATH) return std::wstring();
        std::wstring name(module, length);
        size_t slash = name.find_last_of(L"\\/");
        if (slash != std::wstring::npos) name.erase(0, slash + 1);
        size_t dot = name.find_last_of(L'.');
        if (dot != std::wstring::npos) name.erase(dot);
        return directory + L"\\" + name + L".variants";
    }();
    return path;
}

static void manifest_note(uint32_t tag, const std::vector<uint32_t> &words)
{
    const std::wstring &path = manifest_path();
    if (path.empty()) return;
    std::lock_guard<std::mutex> hold(manifest_lock);
    if (!manifest_file) manifest_file = _wfopen(path.c_str(), L"ab");
    if (!manifest_file) return;
    uint32_t header[2] = {tag, (uint32_t)words.size()};
    std::fwrite(header, sizeof header, 1, manifest_file);
    if (!words.empty()) std::fwrite(words.data(), sizeof(uint32_t), words.size(), manifest_file);
    std::fflush(manifest_file);
}

static void note_pixel_variant(ShaderVariant &variant)
{
    if (variant.noted) return;
    variant.noted = true;
    if (variant.key[44]) return;
    manifest_note(MANIFEST_PIXEL, std::vector<uint32_t>(variant.key.begin(), variant.key.end()));
}

static void note_vertex_variant(VertexVariant &variant)
{
    if (variant.noted) return;
    variant.noted = true;
    std::vector<uint32_t> words;
    words.reserve(variant.key.size() + 1);
    words.push_back(variant.input_mask);
    words.insert(words.end(), variant.key.begin(), variant.key.end());
    manifest_note(MANIFEST_VERTEX, words);
}

/* The definitions a pixel variant compiles with, from its key. */
static void pixel_job_values(PixelCompileJob &job)
{
    const auto &key = job.key;
    std::array<std::string,8> &values = job.values;
    values[0] = std::to_string(key[0] & 255u) + "u";
    values[1] = std::to_string(key[0]) + "u"; values[2] = std::to_string(key[1]) + "u";
    values[3] = std::to_string(key[2]) + "u"; values[4] = std::to_string(key[3]) + "u";
    values[5] = "{";
    for (uint32_t stage = 0; stage < 8; stage++) {
        if (stage) values[5] += ",";
        values[5] += "uint4(";
        for (uint32_t component = 0; component < 4; component++) {
            if (component) values[5] += ",";
            values[5] += std::to_string(key[4+stage*4+component]) + "u";
        }
        values[5] += ")";
    }
    values[5] += "}";
    values[6] = "uint4(";
    for (uint32_t stage = 0; stage < 4; stage++) {
        if (stage) values[6] += ",";
        values[6] += std::to_string(key[38 + stage]) + "u";
    }
    values[6] += ")";
    values[7] = std::to_string(key[42] & 255u) + "u";
}

static const uint32_t *shader_seed;
static uint32_t shader_seed_words;

extern "C" void nv2a_gpu_set_shader_seed(const uint32_t *pixel_shaders, uint32_t words)
{
    const char *setting = std::getenv("RECOMP_SHADER_SEED");
    if (setting && *setting == '0') return;
    shader_seed = pixel_shaders;
    shader_seed_words = words;
}

static void preload_shader_variants()
{
    const std::wstring &path = manifest_path();
    if (path.empty()) return;
    struct Note { uint32_t tag; std::vector<uint32_t> words; };
    std::vector<Note> notes;
    {
        std::lock_guard<std::mutex> hold(manifest_lock);
        if (manifest_file) { std::fclose(manifest_file); manifest_file = nullptr; }
        std::vector<uint32_t> data;
        if (FILE *file = _wfopen(path.c_str(), L"rb")) {
            uint32_t chunk[4096];
            size_t read;
            while ((read = std::fread(chunk, sizeof(uint32_t), 4096, file)) > 0) data.insert(data.end(), chunk, chunk + read);
            std::fclose(file);
        }
        /* Each key once, where it was last noted. */
        std::vector<Note> all;
        for (size_t at = 0; at + 2 <= data.size();) {
            uint32_t tag = data[at], count = data[at + 1];
            if ((tag != MANIFEST_PIXEL && tag != MANIFEST_VERTEX) || count > 4096 || at + 2 + count > data.size()) break;
            all.push_back({tag, std::vector<uint32_t>(data.begin() + at + 2, data.begin() + at + 2 + count)});
            at += 2 + count;
        }
        std::set<std::pair<uint32_t, std::vector<uint32_t>>> seen;
        size_t pixels = 0, vertices = 0;
        for (size_t index = all.size(); index-- > 0;) {
            auto &note = all[index];
            size_t &kept = note.tag == MANIFEST_PIXEL ? pixels : vertices;
            if (kept >= manifest_limit || !seen.insert({note.tag, note.words}).second) continue;
            kept++;
            notes.push_back(std::move(note));
        }
        std::reverse(notes.begin(), notes.end());
        std::wstring temporary = path + L".tmp";
        if (FILE *file = _wfopen(temporary.c_str(), L"wb")) {
            bool complete = true;
            for (const auto &note : notes) {
                uint32_t header[2] = {note.tag, (uint32_t)note.words.size()};
                complete = complete && std::fwrite(header, sizeof header, 1, file) == 1 &&
                           (note.words.empty() ||
                            std::fwrite(note.words.data(), sizeof(uint32_t), note.words.size(), file) == note.words.size());
            }
            complete = std::fclose(file) == 0 && complete;
            if (!complete || !MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) DeleteFileW(temporary.c_str());
        }
    }
    const char *setting = std::getenv("RECOMP_SHADER_PRELOAD");
    if (setting && *setting == '0') return;
    /* The title's own list goes in front of the machine's, as if used before
     * all of it: made last, and not written to the file. */
    std::set<std::vector<uint32_t>> listed;
    for (const auto &note : notes) {
        if (note.tag != MANIFEST_PIXEL) continue;
        auto words = note.words;
        words.resize(std::tuple_size<decltype(PixelCompileJob::key)>::value);   /* an older list's are a word short */
        listed.insert(std::move(words));
    }
    std::vector<Note> seeds;
    for (uint32_t at = 0; at < shader_seed_words && shader_seed[at] < shader_seed_words - at; at += 1 + shader_seed[at]) {
        std::vector<uint32_t> words(shader_seed + at + 1, shader_seed + at + 1 + shader_seed[at]);
        if (listed.insert(words).second) seeds.push_back({MANIFEST_PIXEL, std::move(words)});
    }
    notes.insert(notes.begin(), std::make_move_iterator(seeds.begin()), std::make_move_iterator(seeds.end()));
    std::vector<std::shared_ptr<PixelCompileJob>> jobs;
    size_t pixels = 0, vertices = 0;
    for (size_t index = notes.size(); index-- > 0;) {   /* newest first */
        const auto &note = notes[index];
        auto job = std::make_shared<PixelCompileJob>();
        job->preload = true;
        if (note.tag == MANIFEST_PIXEL) {
            if (pixels >= preload_limit || (note.words.size() != job->key.size() && note.words.size() != 44)) continue;
            job->key.fill(0);
            std::copy(note.words.begin(), note.words.end(), job->key.begin());
            pixel_job_values(*job);
            pixels++;
        } else {
            if (vertices >= preload_limit || note.words.size() < 2) continue;
            job->vertex = true;
            job->vertex_mask = note.words[0];
            job->vertex_key.assign(note.words.begin() + 1, note.words.end());
            job->vertex_source = vertex_program_source(job->vertex_key, false, (job->vertex_mask & kLitVertexMask) != 0);
            if (job->vertex_source.empty()) continue;
            vertices++;
        }
        jobs.push_back(std::move(job));
    }
    preload_started = std::chrono::steady_clock::now();
    preload_queued = (int)jobs.size();
    if (jobs.empty()) return;
    std::fprintf(stderr, "[GPU] preloading %zu pixel and %zu vertex shaders\n", pixels, vertices);
    start_compile_workers();
    std::lock_guard<std::mutex> hold(pixel_jobs_lock);
    for (auto &job : jobs) pixel_jobs_preload.push_back(std::move(job));
    pixel_jobs_signal.notify_all();
}

static void start_shader_preload()
{
    static std::once_flag started;
    std::call_once(started, [] { std::thread(preload_shader_variants).detach(); });
}

/* A preload the workers finished: counted, and reported when it was the last. */
static void preload_done(bool installed)
{
    if (installed) preload_installed++;
    if (++preload_finished == preload_queued.load())
        std::fprintf(stderr, "[GPU] preloaded %d of %d shaders in %.2f s\n", preload_installed.load(), preload_queued.load(),
                     std::chrono::duration<double>(std::chrono::steady_clock::now() - preload_started).count());
}

/* Variants the workers finished since the last draw, into the cache. */
static void install_compiled_pixel_shaders()
{
    if (!pixel_jobs_finished.load(std::memory_order_relaxed)) return;
    std::vector<std::shared_ptr<PixelCompileJob>> done;
    {
        std::lock_guard<std::mutex> hold(pixel_jobs_lock);
        done.swap(pixel_jobs_done);
        pixel_jobs_finished = 0;
        for (const auto &job : done) {
            if (job->vertex)
                vertex_jobs_pending.erase(std::remove(vertex_jobs_pending.begin(), vertex_jobs_pending.end(),
                                                     VertexCompileKey{job->vertex_key, job->vertex_mask}),
                                          vertex_jobs_pending.end());
            else
                pixel_jobs_pending.erase(std::remove(pixel_jobs_pending.begin(), pixel_jobs_pending.end(), job->key),
                                         pixel_jobs_pending.end());
        }
    }
    for (const auto &job : done) {
        if (!job->preload) report_late_shader(*job);
        if (job->vertex) {
            bool present = std::any_of(vertex_variants.begin(), vertex_variants.end(), [&](const VertexVariant &variant) {
                return variant.input_mask == job->vertex_mask && variant.key == job->vertex_key;
            });
            if (job->preload) {
                bool install = job->vertex_input && !present && vertex_variants.size() < preload_room;
                if (install) {
                    VertexVariant variant;
                    variant.key = job->vertex_key;
                    variant.input = job->vertex_input;
                    variant.input_mask = job->vertex_mask;
                    variant.bytecode_bytes = job->code->GetBufferSize();
                    if (auto *cached = cache_shader_variant(vertex_variants, std::move(variant))) cached->last_used = 0;
                    else install = false;
                }
                preload_done(install);
                continue;
            }
            if (present) continue;
            if (!job->vertex_input) {
                vertex_jobs_failed.emplace(job->vertex_key, job->vertex_mask);
                gpu_timing.vertex_shader_failures++;
                std::fprintf(stderr, "[GPU] vertex compile: %s\n",
                             job->errors ? (const char *)job->errors->GetBufferPointer() : "failed");
                continue;
            }
            VertexVariant variant;
            variant.key = job->vertex_key;
            variant.input = job->vertex_input;
            variant.input_mask = job->vertex_mask;
            variant.bytecode_bytes = job->code->GetBufferSize();
            gpu_timing.vertex_async_compiles++;
            if (auto *cached = cache_shader_variant(vertex_variants, std::move(variant))) note_vertex_variant(*cached);
            else vertex_jobs_failed.emplace(job->vertex_key, job->vertex_mask);
            continue;
        }
        if (job->preload) {
            bool present = std::any_of(shader_variants.begin(), shader_variants.end(),
                                       [&](const ShaderVariant &variant) { return variant.key == job->key; });
            bool install = job->shader && !present && shader_variants.size() < preload_room;
            if (install) {
                ShaderVariant variant = {};
                variant.key = job->key;
                variant.shader = job->shader;
                variant.bytecode_bytes = job->code->GetBufferSize();
                if (auto *cached = cache_shader_variant(shader_variants, std::move(variant))) cached->last_used = 0;
                else install = false;
            }
            preload_done(install);
            continue;
        }
        if (!job->shader) {
            if (!job->generic) pixel_jobs_failed.insert(job->key);
            gpu_timing.pixel_shader_failures++;
            std::fprintf(stderr, "[GPU] %s shader compile: %s\n", job->generic ? "generic" : "guest",
                         job->errors ? (const char *)job->errors->GetBufferPointer() : "failed");
            continue;
        }
        if (job->generic) {
            generic_pixel_shader = job->shader;
            continue;
        }
        ShaderVariant variant = {};
        variant.key = job->key;
        variant.shader = job->shader;
        variant.bytecode_bytes = job->code->GetBufferSize();
        gpu_timing.pixel_async_compiles++;
        if (std::any_of(shader_variants.begin(), shader_variants.end(),
                        [&](const ShaderVariant &cached) { return cached.key == job->key; })) continue;
        if (auto *cached = cache_shader_variant(shader_variants, std::move(variant))) note_pixel_variant(*cached);
        else pixel_jobs_failed.insert(job->key);
    }
}

/* Per-pixel lighting's programs: slot n (a pixel variant's key[44]) is
 * lighting_programs[n - 1]; lighting_slots remembers every program asked
 * about, 0 for one that stays per vertex. Draw thread only. */
struct LightingProgram {
    std::vector<uint32_t> words;
    std::string function;
    bool skinned;
};
static std::vector<LightingProgram> lighting_programs;
static std::map<std::vector<uint32_t>, uint32_t> lighting_slots;
static std::atomic<int> pixel_lighting_mode{0};

/* 0 per vertex (the console), 1 characters: programs that skin (Turok's
 * creatures and people). Any thread; the next draw sees it.
 * RECOMP_PIXEL_LIGHTING=0/1 overrides, and =2 (a diagnostic) lights the
 * scenery too: its lights were placed for per-vertex lighting across large
 * polygons, so per pixel a light's pool ends partway across a wall, unlike
 * the game, and in the Chapter 1 jungle the 2160p frame rate fell from 180
 * to 97. */
extern "C" void nv2a_gpu_set_pixel_lighting(int mode)
{
    pixel_lighting_mode.store(mode <= 0 ? 0 : 1);
}

/* The draw's lighting slot: 0 to light it per vertex, as the program does. */
static uint32_t lighting_slot(const Nv2aGpuDraw &state)
{
    static const int forced = [] {
        const char *value = std::getenv("RECOMP_PIXEL_LIGHTING");
        return value && *value ? std::atoi(value) : -1;
    }();
    int mode = forced >= 0 ? forced : pixel_lighting_mode.load(std::memory_order_relaxed);
    if (mode <= 0 || !state.vertex_program || !state.vertex_serial || !state.vertex_constants) return 0;
    auto chosen = [mode](uint32_t slot) { return slot && (mode >= 2 || lighting_programs[slot - 1].skinned) ? slot : 0u; };
    static const void *cached_program;
    static uint64_t cached_serial;
    static uint32_t cached_start, cached_slot;
    if (state.vertex_serial == cached_serial && state.vertex_start == cached_start &&
            (const void *)state.vertex_program == cached_program)
        return chosen(cached_slot);
    std::vector<uint32_t> key;
    uint32_t slot = 0;
    if (vertex_program_key(state, key)) {
        auto found = lighting_slots.find(key);
        if (found != lighting_slots.end()) slot = found->second;
        else {
            std::string function = pixel_lighting_function(key);
            pixel_lighting::Cut cut;
            bool lit = pixel_lighting::analyse(key, cut);
            if (!function.empty()) {
                lighting_programs.push_back({key, std::move(function), cut.skinned});
                slot = (uint32_t)lighting_programs.size();
            }
            std::fprintf(stderr, "[GPU] per-pixel lighting: %s program of %zu instructions %s",
                         cut.skinned ? "skinning" : "unskinned", key.size() / 4,
                         slot ? "can be lit per pixel" : "stays per vertex");
            if (lit) std::fprintf(stderr, " from instruction %u, %zu registers carried", cut.at, cut.carried.size());
            std::fprintf(stderr, "\n");
            lighting_slots.emplace(std::move(key), slot);
        }
    }
    cached_program = state.vertex_program;
    cached_serial = state.vertex_serial;
    cached_start = state.vertex_start;
    cached_slot = slot;
    return chosen(slot);
}

/* A vertex program not in memory or on disk compiles on the workers too.
 * There is no generic vertex shader to stand in, so its draws are skipped
 * (*pending) until it is ready: an object missing for a few frames the
 * first time this machine ever sees it, instead of a frame frozen for the
 * compile. */
static VertexVariant *get_vertex_shader(const Nv2aGpuDraw &state, bool *pending, bool lit = false)
{
    const uint32_t mask = state.attribute_mask | (lit ? kLitVertexMask : 0u);
    *pending = false;
    if (!shader_variants.empty()) start_shader_preload();
    uint32_t words = vertex_program_word_count(state);
    if (!words) return nullptr;
    /* Finished compiles are installed by get_pixel_shader, which runs first:
     * installing here could evict the pixel shader this draw just took. */
    const auto matches = [&](const VertexVariant &cached) {
        return cached.input_mask == mask && cached.key.size() == words &&
            !std::memcmp(cached.key.data(), state.vertex_program + state.vertex_start, words * sizeof(uint32_t));
    };
    /* The one the draw before used, then each. */
    static size_t last = 0;
    if (last < vertex_variants.size() && !matches(vertex_variants[last])) last = vertex_variants.size();
    for (size_t at = last < vertex_variants.size() ? last : 0; at < vertex_variants.size(); at++) if (matches(vertex_variants[at])) {
        auto &cached = vertex_variants[at];
        last = at;
        cached.last_used = ++shader_use_serial;
        gpu_timing.vertex_shader_hits++;
        note_vertex_variant(cached);
        return &cached;
    }
    std::vector<uint32_t> key(state.vertex_program[state.vertex_start], state.vertex_program[state.vertex_start] + words);
    VertexCompileKey compile_key{key, mask};
    if (vertex_jobs_failed.count(compile_key)) return nullptr;
    bool async = pixel_compiles_async();
    if (async) {
        std::lock_guard<std::mutex> hold(pixel_jobs_lock);
        if (std::any_of(vertex_jobs_pending.begin(), vertex_jobs_pending.end(), [&](const VertexCompileKey &pending_key) {
                return pending_key.second == mask && pending_key.first == key;
            })) {
            gpu_timing.vertex_skipped_draws++;
            *pending = true;
            return nullptr;
        }
    }
    gpu_timing.vertex_shader_misses++;
    GpuTimer compile_timer(gpu_timing.vertex_compile);
    auto job = std::make_shared<PixelCompileJob>();
    job->vertex = true;
    job->vertex_source = vertex_program_source(key, false, lit);
    if (job->vertex_source.empty()) {
        vertex_jobs_failed.insert(std::move(compile_key));
        return nullptr;
    }
    job->vertex_key = std::move(key);
    job->vertex_mask = mask;
    ComPtr<ID3DBlob> code, errors;
    if (FAILED(compile_vertex_variant(*job, code, errors, !async))) {
        if (async && !errors) {
            queue_pixel_compile(job);
            gpu_timing.vertex_skipped_draws++;
            *pending = true;
            return nullptr;
        }
        gpu_timing.vertex_shader_failures++;
        vertex_jobs_failed.insert(std::move(compile_key));
        std::fprintf(stderr, "[GPU] vertex compile: %s\n", errors ? (const char *)errors->GetBufferPointer() : "failed");
        return nullptr;
    }
    VertexVariant variant;
    variant.key = std::move(job->vertex_key);
    if (!create_vertex_objects(code.Get(), variant.input, mask)) {
        vertex_jobs_failed.insert(std::move(compile_key));
        return nullptr;
    }
    variant.input_mask = mask;
    variant.bytecode_bytes = code->GetBufferSize();
    auto *cached = cache_shader_variant(vertex_variants, std::move(variant));
    if (!cached) vertex_jobs_failed.insert(std::move(compile_key));
    else note_vertex_variant(*cached);
    return cached;
}

static gfx::Shader *get_pixel_shader(const Nv2aGpuDraw &state, uint32_t window_clip_mode, bool conservative_depth,
                                           uint32_t light_slot = 0)
{
    ShaderVariant variant = {};
    variant.key[0] = state.combiners.control; variant.key[1] = state.stage_program;
    variant.key[2] = state.combiners.final_input[0]; variant.key[3] = state.combiners.final_input[1];
    variant.key[36] = (state.control0 & 0x10000) != 0;
    variant.key[37] = state.depth_enable != 0;
    variant.key[42] = window_clip_mode;
    variant.key[43] = conservative_depth;
    variant.key[44] = light_slot;
    for (uint32_t stage = 0; stage < 4; stage++)
        if (nv2a_gpu_texture_mode_samples((state.stage_program >> (stage * 5)) & 31u))
            variant.key[38 + stage] = state.textures[stage].filter >> 28;
    for (uint32_t stage = 0; stage < (state.combiners.control & 255u); stage++) {
        variant.key[4+stage*4] = state.combiners.rgb_input[stage]; variant.key[5+stage*4] = state.combiners.alpha_input[stage];
        variant.key[6+stage*4] = state.combiners.rgb_output[stage]; variant.key[7+stage*4] = state.combiners.alpha_output[stage];
    }
    if (!shader_variants.empty()) start_shader_preload();   /* not while the first draw waits for its own */
    install_compiled_pixel_shaders();
    /* RECOMP_SHADER_GENERIC=1: every draw with the generic shader, to check it
     * against the compiled variants. */
    static const bool generic_only = std::getenv("RECOMP_SHADER_GENERIC") && *std::getenv("RECOMP_SHADER_GENERIC") == '1';
    if (generic_only && generic_pixel_shader) return generic_pixel_shader.get();
    /* The one the draw before used, then each. */
    static size_t last = 0;
    if (last < shader_variants.size() && !(shader_variants[last].key == variant.key)) last = shader_variants.size();
    for (size_t at = last < shader_variants.size() ? last : 0; at < shader_variants.size(); at++) if (shader_variants[at].key == variant.key) {
        auto &cached = shader_variants[at];
        last = at;
        cached.last_used = ++shader_use_serial;
        gpu_timing.pixel_shader_hits++;
        note_pixel_variant(cached);
        return cached.shader.get();
    }
    if (pixel_jobs_failed.count(variant.key)) return generic_pixel_shader.get();
    bool async = pixel_compiles_async();
    if (async && generic_pixel_shader) {
        std::lock_guard<std::mutex> hold(pixel_jobs_lock);
        if (std::find(pixel_jobs_pending.begin(), pixel_jobs_pending.end(), variant.key) != pixel_jobs_pending.end()) {
            gpu_timing.pixel_generic_draws++;
            return generic_pixel_shader.get();
        }
    }
    gpu_timing.pixel_shader_misses++;
    GpuTimer compile_timer(gpu_timing.pixel_compile);
    auto job = std::make_shared<PixelCompileJob>();
    job->key = variant.key;
    if (light_slot) job->light_source = lighting_programs[light_slot - 1].function;
    pixel_job_values(*job);
    if (async && !generic_pixel_requested) {
        /* The generic shader itself, first in the workers' queue (from disk
         * after the first run); until it exists, misses compile in the draw. */
        generic_pixel_requested = true;
        auto generic = std::make_shared<PixelCompileJob>();
        generic->generic = true;
        queue_pixel_compile(generic);
    }
    if (async && generic_pixel_shader) {
        ComPtr<ID3DBlob> code, errors;
        if (FAILED(compile_pixel_variant(*job, code, errors, false))) {
            queue_pixel_compile(job);
            gpu_timing.pixel_generic_draws++;
            return generic_pixel_shader.get();
        }
        job->code = code;
    }
    ComPtr<ID3DBlob> code = job->code, errors;
    if (!code && FAILED(compile_pixel_variant(*job, code, errors))) {
        gpu_timing.pixel_shader_failures++;
        pixel_jobs_failed.insert(variant.key);
        std::fprintf(stderr, "[GPU] guest shader compile: %s\n", errors ? (const char *)errors->GetBufferPointer() : "failed");
        return generic_pixel_shader.get();
    }
    if (!(variant.shader = gpu->create_shader(gfx::Stage::Pixel, code->GetBufferPointer(), code->GetBufferSize()))) {
        pixel_jobs_failed.insert(variant.key);
        return generic_pixel_shader.get();
    }
    variant.bytecode_bytes = code->GetBufferSize();
    auto *cached = cache_shader_variant(shader_variants, std::move(variant));
    if (!cached) pixel_jobs_failed.insert(job->key);
    else note_pixel_variant(*cached);
    return cached ? cached->shader.get() : generic_pixel_shader.get();
}

template<typename SurfaceType>
static void mark_written_mask(SurfaceType &surface, const gfx::Box &region)
{
    gpu_timing.coverage_mask_updates++;
    for (uint32_t row = region.top; row < region.bottom; row++) {
        size_t first = (size_t)row * surface.width + region.left;
        size_t end = (size_t)row * surface.width + region.right;
        size_t first_word = first / 64, last_word = (end - 1) / 64;
        uint64_t leading = ~uint64_t(0) << (first % 64);
        uint64_t trailing = end % 64 ? (uint64_t(1) << (end % 64)) - 1 : ~uint64_t(0);
        if (first_word == last_word) surface.written_mask[first_word] |= leading & trailing;
        else {
            surface.written_mask[first_word] |= leading;
            std::fill(surface.written_mask.begin() + first_word + 1, surface.written_mask.begin() + last_word, ~uint64_t(0));
            surface.written_mask[last_word] |= trailing;
        }
    }
}

static uint32_t target_bytes(const Surface &surface) { return surface.bytes; }
static uint32_t target_bytes(const DepthSurface &surface) { return surface.format == 1 ? 2 : 4; }

/* A hash of the guest RAM a target covers (FNV-1a over 8-byte words, the
 * row's tail bytewise). */
template<typename SurfaceType>
static uint64_t ram_fingerprint(const SurfaceType &surface)
{
    uint64_t hash = 0xCBF29CE484222325ull;
    size_t row_bytes = (size_t)surface.width * target_bytes(surface);
    for (uint32_t row = 0; row < surface.height; row++) {
        const uint8_t *bytes = surface.memory + (size_t)row * surface.pitch;
        size_t at = 0;
        for (; at + 8 <= row_bytes; at += 8) {
            uint64_t word;
            std::memcpy(&word, bytes + at, 8);
            hash = (hash ^ word) * 0x100000001B3ull;
        }
        for (; at < row_bytes; at++) hash = (hash ^ bytes[at]) * 0x100000001B3ull;
    }
    return hash;
}

template<typename SurfaceType>
static void mark_written_region(SurfaceType &surface, const gfx::Box &region)
{
    surface.clear_value_valid = false;
    if (!surface.dirty) {
        surface.written_region = region;
        surface.written_mask.clear();
        /* What guest RAM holds as the GPU takes the target over, when there
         * is no snapshot to say so: see abandoned_surface. */
        surface.ram_print_valid = !surface.snapshot_valid;
        if (surface.ram_print_valid) surface.ram_print = ram_fingerprint(surface);
    }
    else {
        auto &written = surface.written_region;
        bool contains = region.left <= written.left && region.top <= written.top &&
                        region.right >= written.right && region.bottom >= written.bottom;
        bool contained = written.left <= region.left && written.top <= region.top &&
                         written.right >= region.right && written.bottom >= region.bottom;
        bool rectangle = (written.left == region.left && written.right == region.right &&
                          region.top <= written.bottom && written.top <= region.bottom) ||
                         (written.top == region.top && written.bottom == region.bottom &&
                          region.left <= written.right && written.left <= region.right);
        if (contains) surface.written_mask.clear();
        else if (!surface.written_mask.empty()) mark_written_mask(surface, region);
        else if (!contained && !rectangle) {
            surface.written_mask.assign(((size_t)surface.width * surface.height + 63) / 64, 0);
            mark_written_mask(surface, written);
            mark_written_mask(surface, region);
        }
        if (region.left < written.left) written.left = region.left;
        if (region.top < written.top) written.top = region.top;
        if (region.right > written.right) written.right = region.right;
        if (region.bottom > written.bottom) written.bottom = region.bottom;
    }
    surface.dirty = true;
    surface.content_serial = ++target_content_serial;
}

template<typename SurfaceType, typename Publish>
static void for_each_written_span(const SurfaceType &surface, uint32_t row, const Publish &publish)
{
    const auto &region = surface.written_region;
    if (row < region.top || row >= region.bottom) return;
    if (surface.written_mask.empty()) { publish(region.left, region.right); return; }
    gpu_timing.coverage_mask_rows++;
    uint32_t column = region.left;
    auto covered = [&](uint32_t offset) {
        size_t bit = (size_t)row * surface.width + offset;
        return (surface.written_mask[bit / 64] >> (bit % 64)) & 1;
    };
    while (column < region.right) {
        while (column < region.right && !covered(column)) column++;
        uint32_t first = column;
        while (column < region.right && covered(column)) column++;
        if (first != column) publish(first, column);
    }
}

template<bool ToGuest>
static void rotate_depth_row(const uint8_t *source, uint8_t *destination, uint32_t columns)
{
    uint32_t column = 0;
#if defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
    for (; columns - column >= 4; column += 4) {
        __m128i value = _mm_loadu_si128(reinterpret_cast<const __m128i *>(source + (size_t)column * 4));
        if constexpr (ToGuest) value = _mm_or_si128(_mm_slli_epi32(value, 8), _mm_srli_epi32(value, 24));
        else value = _mm_or_si128(_mm_srli_epi32(value, 8), _mm_slli_epi32(value, 24));
        _mm_storeu_si128(reinterpret_cast<__m128i *>(destination + (size_t)column * 4), value);
    }
#endif
    for (; column < columns; column++) {
        uint32_t value;
        std::memcpy(&value, source + (size_t)column * 4, 4);
        if constexpr (ToGuest) value = (value << 8) | (value >> 24);
        else value = (value >> 8) | (value << 24);
        std::memcpy(destination + (size_t)column * 4, &value, 4);
    }
}

static void decode_depth_row(uint32_t format, const uint8_t *source, uint8_t *destination, uint32_t columns)
{
    if (format == 1) {
        if (source != destination) std::memcpy(destination, source, (size_t)columns * 2);
    } else rotate_depth_row<true>(source, destination, columns);
}

static void encode_depth_row(uint32_t format, const uint8_t *source, uint8_t *destination, uint32_t columns)
{
    if (format == 1) {
        if (source != destination) std::memcpy(destination, source, (size_t)columns * 2);
    } else rotate_depth_row<false>(source, destination, columns);
}

template<typename SurfaceType>
static bool prepare_surface_snapshot(SurfaceType &surface, uint32_t bytes)
{
    if (!surface.source_snapshot.empty()) return true;
    const size_t budget = 64 * 1024 * 1024;
    size_t required = (size_t)surface.width * surface.height * bytes;
    size_t allocated = 0;
    for (const auto &entry : surfaces) allocated += entry.source_snapshot.size();
    for (const auto &entry : depth_surfaces) allocated += entry.source_snapshot.size();
    if (required > budget - allocated) return false;
    surface.source_snapshot.resize(required);
    return true;
}

template<typename SurfaceType>
static bool surface_memory_matches(const SurfaceType &surface, uint32_t bytes)
{
    if (!surface.snapshot_valid || surface.dirty) return false;
    size_t row_bytes = (size_t)surface.width * bytes;
    for (uint32_t row = 0; row < surface.height; row++)
        if (std::memcmp(surface.memory + (size_t)row * surface.pitch,
                        surface.source_snapshot.data() + (size_t)row * row_bytes, row_bytes)) return false;
    return true;
}

/* Draw `source` onto a target of another size, nearest texel: colour onto a
 * render target, or depth (the source's red channel, as SV_Depth) onto a depth
 * view. Only `box` (target pixels) is written when one is given. This is the
 * bridge between a scaled target and guest RAM's size, both ways. */
static bool scale_blit(gfx::Texture *source, gfx::Texture *color, gfx::Texture *depth, UINT width, UINT height,
                       const gfx::Box *box = nullptr)
{
    struct BlitPipeline {
        gfx::Ref<gfx::VertexInput> vertex;
        gfx::Ref<gfx::Shader> color, depth;
        gfx::Ref<gfx::Sampler> sampler;
    };
    static BlitPipeline pipeline;
    static bool failed;
    if (failed || !source || (!color && !depth)) return false;
    if (!pipeline.vertex) {
        static const char text[] =
            "Texture2D<float4> image:register(t0);SamplerState nearest:register(s0);"
            "struct V{float4 position:SV_Position;float2 uv:TEXCOORD0;};"
            "V vs(uint id:SV_VertexID){V v;float2 t=float2((id<<1)&2,id&2);"
            "v.position=float4(t*float2(2,-2)+float2(-1,1),0,1);v.uv=t;return v;}"
            "float4 color_ps(V v):SV_Target{return image.SampleLevel(nearest,v.uv,0);}"
            "float depth_ps(V v):SV_Depth{return image.SampleLevel(nearest,v.uv,0).r;}";
        BlitPipeline created;
        created.vertex = make_vertex_input(text, sizeof text - 1, "NV2A scale blit", "vs");
        created.color = make_shader(gfx::Stage::Pixel, text, sizeof text - 1, "NV2A scale blit", "color_ps");
        created.depth = make_shader(gfx::Stage::Pixel, text, sizeof text - 1, "NV2A scale blit", "depth_ps");
        created.sampler = gpu->create_sampler(gfx::SamplerDesc{});
        if (!created.vertex || !created.color || !created.depth || !created.sampler) {
            std::fprintf(stderr, "[GPU] scale blit unavailable\n");
            failed = true;
            return false;
        }
        pipeline = std::move(created);
    }
    gfx::Rect clip = {0, 0, (int32_t)width, (int32_t)height};
    if (box) clip = {(int32_t)box->left, (int32_t)box->top, (int32_t)box->right, (int32_t)box->bottom};
    gfx::Texture *none[12] = {};
    gctx->set_textures(0, 12, none);
    gctx->set_targets(color, depth);
    gctx->set_blend(gfx::BlendDesc{});
    gfx::DepthDesc depth_state;
    if (depth) { depth_state.depth_enable = depth_state.depth_write = true; depth_state.depth_compare = gfx::Compare::Always; }
    gctx->set_depth(depth_state, 0);
    gctx->set_input(pipeline.vertex.get());
    gctx->set_topology(gfx::Topology::Triangles);
    gctx->set_shader(gfx::Stage::Geometry, nullptr);
    gctx->set_shader(gfx::Stage::Pixel, color ? pipeline.color.get() : pipeline.depth.get());
    gctx->set_textures(0, 1, &source);
    gfx::Sampler *sampler = pipeline.sampler.get();
    gctx->set_samplers(0, 1, &sampler);
    gfx::RasterDesc raster;
    raster.depth_clip = false; raster.scissor = true;
    gctx->set_raster(raster);
    gctx->set_viewport({0, 0, (float)width, (float)height, 0, 1});
    gctx->set_scissor(clip);
    gctx->draw(3, 0);
    gctx->set_textures(0, 1, none);
    gctx->set_targets(nullptr, nullptr);
    return true;
}

/* MSAA twins (with get_depth below). */
static bool create_ms_color(Surface &surface);
static void resolve_color(Surface &surface);
static void resolve_depth(DepthSurface &surface);

/* A box of guest pixels as the scaled texture's pixels, rounded outward. */
template<typename Target>
static gfx::Box texture_box(const Target &target, const gfx::Box &box)
{
    gfx::Box scaled = box;
    scaled.left = (UINT)((uint64_t)box.left * target.texture_width / target.width);
    scaled.top = (UINT)((uint64_t)box.top * target.texture_height / target.height);
    scaled.right = (UINT)(((uint64_t)box.right * target.texture_width + target.width - 1) / target.width);
    scaled.bottom = (UINT)(((uint64_t)box.bottom * target.texture_height + target.height - 1) / target.height);
    return scaled;
}

static uint16_t pack_rgb565(uint32_t color)
{
    return (uint16_t)(((color >> 8) & 0xF800u) | ((color >> 5) & 0x07E0u) | ((color >> 3) & 31u));
}

/* A read-back R5G6B5 target's written pixels into guest RAM. */
template<typename Coverage>
static void publish_rgb565(Surface &surface, const gfx::Mapped &mapped, const Coverage &coverage, bool keep_snapshot)
{
    bool snapshot = keep_snapshot && prepare_surface_snapshot(surface, 2);
    const size_t row_bytes = (size_t)surface.width * 2;
    if (snapshot && !surface.snapshot_valid)
        for (uint32_t row = 0; row < surface.height; row++)
            std::memcpy(surface.source_snapshot.data() + row * row_bytes,
                        surface.memory + (size_t)row * surface.pitch, row_bytes);
    for (uint32_t row = coverage.written_region.top; row < coverage.written_region.bottom; row++) {
        const uint32_t *source = (const uint32_t *)((const uint8_t *)mapped.data + (size_t)row * mapped.row_pitch);
        uint16_t *destination = (uint16_t *)(surface.memory + (size_t)row * surface.pitch);
        uint16_t *cached = snapshot ? (uint16_t *)(surface.source_snapshot.data() + row * row_bytes) : nullptr;
        for_each_written_span(coverage, row, [&](uint32_t first, uint32_t end) {
            for (uint32_t x = first; x < end; x++) {
                destination[x] = pack_rgb565(source[x]);
                if (cached) cached[x] = destination[x];
            }
            gpu_timing.color_publish_bytes += (uint64_t)(end - first) * 2;
        });
    }
    surface.snapshot_valid = snapshot;
}

/* Guest RAM's pixels (`box` of them, or all) into a colour target. */
static void upload_surface(Surface &surface, const gfx::Box *box, const void *data, UINT row_pitch)
{
    resolve_color(surface);      /* a partial upload keeps the rest */
    surface.content_serial = ++target_content_serial;  /* CPU writes also invalidate scene snapshots */
    if (surface.ms_texture) surface.ms_stale = true;
    if (!is_scaled(surface)) {
        gctx->update(surface.texture.get(), 0, box, data, row_pitch, 0);
        return;
    }
    gctx->update(surface.upload.get(), 0, box, data, row_pitch, 0);
    gfx::Box all = {0, 0, 0, surface.width, surface.height, 1};
    gfx::Box target = texture_box(surface, box ? *box : all);
    scale_blit(surface.upload.get(), surface.texture.get(), nullptr, surface.texture_width, surface.texture_height, &target);
}

/* What a guest-size staging copy reads: the target itself, or for a scaled
 * one its resolve, drawn down from the texture first. */
static gfx::Texture *publish_source(Surface &surface)
{
    resolve_color(surface);
    if (!is_scaled(surface)) return surface.texture.get();
    scale_blit(surface.texture.get(), surface.resolve.get(), nullptr, surface.width, surface.height);
    return surface.resolve.get();
}

static gfx::Texture *publish_source(DepthSurface &surface)
{
    resolve_depth(surface);
    if (!is_scaled(surface)) return surface.texture.get();
    scale_blit(surface.texture.get(), nullptr, surface.resolve.get(), surface.width, surface.height);
    return surface.resolve.get();
}

static void refresh_surface(Surface &surface)
{
    if (!surface.needs_refresh) return;
    /* A dirty surface holds GPU content newer than guest RAM (it has been drawn
     * into but not published). Uploading RAM here would overwrite the rendered
     * image with the previous publish -- the corruption seen when publication
     * went lazy. Keep the GPU copy; the surface is published at the next real
     * fence, and the texture path samples the GPU view while it is dirty. */
    if (surface.dirty) { surface.needs_refresh = false; return; }
    if (surface.bytes == 2) {
        /* The snapshot is in the guest's format, so that what is compared
         * with guest RAM is the same bytes. */
        if (surface_memory_matches(surface, 2)) {
            surface.needs_refresh = false;
            gpu_timing.color_refresh_reused++;
            return;
        }
        std::vector<uint32_t> pixels((size_t)surface.width * surface.height);
        for (uint32_t row = 0; row < surface.height; row++) {
            const uint16_t *source = (const uint16_t *)(surface.memory + (size_t)row * surface.pitch);
            for (uint32_t x = 0; x < surface.width; x++) {
                uint32_t r = (source[x] >> 11) & 31u, g = (source[x] >> 5) & 63u, b = source[x] & 31u;
                pixels[(size_t)row * surface.width + x] = 0xFF000000u |
                    (((r << 3) | (r >> 2)) << 16) | (((g << 2) | (g >> 4)) << 8) | (b << 3) | (b >> 2);
            }
        }
        upload_surface(surface, nullptr, pixels.data(), surface.width * 4);
        surface.clear_value_valid = false;
        surface.alias_copy_serial = 0;
        surface.needs_refresh = false;
        surface.snapshot_valid = false;
        gpu_timing.color_refresh_bytes += (uint64_t)surface.width * surface.height * 4;
        gpu_timing.color_refresh_full_bytes += (uint64_t)surface.width * surface.height * 4;
        gpu_timing.color_refreshed++;
        return;
    }
    if (surface.snapshot_valid && !surface.dirty) {
        size_t row_bytes = (size_t)surface.width * 4;
        gfx::Box changed = {surface.width, surface.height, 0, 0, 0, 1};
        for (uint32_t row = 0; row < surface.height; row++) {
            const uint8_t *source = surface.memory + (size_t)row * surface.pitch;
            const uint8_t *cached = surface.source_snapshot.data() + (size_t)row * row_bytes;
            if (!std::memcmp(source, cached, row_bytes)) continue;
            uint32_t first = 0, end = surface.width;
            while (first < end && !std::memcmp(source + first * 4, cached + first * 4, 4)) first++;
            while (end > first && !std::memcmp(source + (end - 1) * 4, cached + (end - 1) * 4, 4)) end--;
            if (first < changed.left) changed.left = first;
            if (end > changed.right) changed.right = end;
            if (row < changed.top) changed.top = row;
            changed.bottom = row + 1;
        }
        if (changed.left < changed.right) {
            surface.clear_value_valid = false;
            for (uint32_t row = changed.top; row < changed.bottom; row++)
                std::memcpy(surface.source_snapshot.data() + (size_t)row * row_bytes + changed.left * 4,
                            surface.memory + (size_t)row * surface.pitch + changed.left * 4,
                            (size_t)(changed.right - changed.left) * 4);
            upload_surface(surface, &changed,
                           surface.source_snapshot.data() + (size_t)changed.top * row_bytes + changed.left * 4,
                           (UINT)row_bytes);
            surface.alias_copy_serial = 0;
            gpu_timing.color_refreshed++;
            gpu_timing.color_refresh_bytes += (uint64_t)(changed.right - changed.left) * (changed.bottom - changed.top) * 4;
            gpu_timing.color_refresh_full_bytes += (uint64_t)surface.width * surface.height * 4;
        } else gpu_timing.color_refresh_reused++;
        surface.needs_refresh = false;
        return;
    }
    upload_surface(surface, nullptr, surface.memory, surface.pitch);
    surface.clear_value_valid = false;
    surface.alias_copy_serial = 0;
    gpu_timing.color_refresh_bytes += (uint64_t)surface.width * surface.height * 4;
    gpu_timing.color_refresh_full_bytes += (uint64_t)surface.width * surface.height * 4;
    surface.needs_refresh = false;
    surface.snapshot_valid = false;
    gpu_timing.color_refreshed++;
}

static bool target_operation_succeeded(const char *kind, const char *operation, bool succeeded)
{
    if (succeeded) return true;
    std::fprintf(stderr, "[GPU] %s target %s failed%s\n", kind, operation, gpu->lost() ? "; device removed" : "");
    std::fflush(stderr);
    return false;
}

/* A target's texture, or a failure logged. */
static bool target_made(const char *kind, const char *operation, gfx::Ref<gfx::Texture> &slot,
                        const gfx::TextureDesc &desc, const gfx::SubresourceData *data = nullptr)
{
    slot = gpu->create_texture(desc, data);
    return target_operation_succeeded(kind, operation, slot != nullptr);
}

static bool refresh_depth(DepthSurface &surface)
{
    if (!surface.needs_refresh) return true;
    if (surface_memory_matches(surface, surface.format == 1 ? 2 : 4)) {
        surface.needs_refresh = false;
        gpu_timing.depth_refresh_reused++;
        return true;
    }
    gfx::Mapped mapped;
    if (!target_operation_succeeded("depth", "upload map", gctx->map(surface.staging.get(), gfx::MapMode::Write, mapped)))
        return false;
    for (uint32_t row = 0; row < surface.height; row++) {
        const uint8_t *source = surface.memory + (size_t)row * surface.pitch;
        uint8_t *destination = (uint8_t *)mapped.data + (size_t)row * mapped.row_pitch;
        encode_depth_row(surface.format, source, destination, surface.width);
    }
    gctx->unmap(surface.staging.get());
    if (surface.ms_texture) { surface.ms_newer = false; surface.ms_stale = true; }
    if (is_scaled(surface)) {
        gctx->copy(surface.upload.get(), surface.staging.get());
        scale_blit(surface.upload.get(), nullptr, surface.texture.get(), surface.texture_width, surface.texture_height);
    } else {
        gctx->copy(surface.texture.get(), surface.staging.get());
    }
    surface.clear_value_valid = false;
    surface.needs_refresh = false;
    surface.snapshot_valid = false;
    gpu_timing.depth_refreshed++;
    return true;
}

/* A colour target's texture at its texture size, and for a scaled one the
 * guest-size resolve and upload; `data` fills an unscaled texture. */
static bool create_color_textures(Surface &surface, const gfx::SubresourceData *data)
{
    surface.texture.reset(); surface.resolve.reset(); surface.upload.reset();
    bool scaled = is_scaled(surface);
    gfx::TextureDesc description;
    description.width = surface.texture_width; description.height = surface.texture_height;
    description.format = gfx::Format::BGRA8;
    description.usage = gfx::RenderTarget | gfx::Sampled;
    if (!target_made("color", "create texture", surface.texture, description, scaled ? nullptr : data)) return false;
    if (!scaled) return true;
    description.width = surface.width; description.height = surface.height;
    return target_made("color", "create resolve", surface.resolve, description) &&
           target_made("color", "create upload", surface.upload, description);
}

static bool matches_color_target(const Surface &surface, const Nv2aGpuDraw &state, TargetExtent extent)
{
    return surface.memory == state.color && surface.width == extent.width &&
        surface.height == extent.height && surface.pitch == state.pitch &&
        surface.bytes == state.bytes_per_pixel;
}

static Surface *get_surface(const Nv2aGpuDraw &state, bool preserve = true, TargetExtent extent = {})
{
    if (!extent.width) extent = {state.width, state.height};
    for (auto &surface : surfaces)
        if (matches_color_target(surface, state, extent)) {
            surface.last_used = ++surface_use_serial;
            surface.used_frame = surface_frame_serial;
            if (preserve) refresh_surface(surface);
            else surface.needs_refresh = false;
            return &surface;
        }
    Surface surface = {};
    surface.memory = state.color; surface.width = extent.width; surface.height = extent.height; surface.pitch = state.pitch;
    surface.bytes = state.bytes_per_pixel;
    texture_size(extent.width, extent.height, true, surface.texture_width, surface.texture_height);
    surface.last_used = ++surface_use_serial;
    surface.used_frame = surface_frame_serial;
    bool scaled = is_scaled(surface);
    gfx::SubresourceData data = {state.color, state.pitch, 0};
    if (!create_color_textures(surface, preserve && surface.bytes == 4 ? &data : nullptr) || !create_ms_color(surface)) return nullptr;
    gfx::TextureDesc description;
    description.width = extent.width; description.height = extent.height;
    description.format = gfx::Format::BGRA8;
    description.usage = gfx::Staging;
    if (!target_made("color", "create staging", surface.staging, description)) return nullptr;
    surfaces.push_back(std::move(surface));
    gpu_timing.color_created++;
    Surface &created = surfaces.back();
    if (preserve && (scaled || created.bytes == 2)) {
        created.needs_refresh = true;
        refresh_surface(created);
    }
    return &created;
}

/* A depth target's texture, its depth and sample views, and for a scaled one
 * the guest-size resolve and upload. */
static bool create_depth_textures(DepthSurface &surface)
{
    surface.texture.reset(); surface.resolve.reset(); surface.upload.reset();
    bool wide = surface.format != 1;
    gfx::TextureDesc description;
    description.width = surface.texture_width; description.height = surface.texture_height;
    description.format = wide ? gfx::Format::D24S8 : surface.exact ? gfx::Format::D32F : gfx::Format::D16;
    description.usage = gfx::DepthStencil | gfx::Sampled;
    if (!target_made("depth", "create texture", surface.texture, description)) return false;
    if (!is_scaled(surface)) return true;
    /* The guest-size resolve and upload hold what guest RAM does. */
    description.format = wide ? gfx::Format::D24S8 : gfx::Format::D16;
    description.width = surface.width; description.height = surface.height;
    description.usage = gfx::DepthStencil;
    if (!target_made("depth", "create resolve", surface.resolve, description)) return false;
    description.usage = gfx::Sampled;
    return target_made("depth", "create upload", surface.upload, description);
}

/* The multisampled twins, for a screen-shaped target drawn with colour when
 * MSAA is on; none otherwise. A new twin is stale: `texture` is drawn into it
 * before the first draw. */
static bool create_ms_color(Surface &surface)
{
    surface.ms_texture.reset();
    surface.ms_newer = surface.ms_stale = false;
    if (msaa_samples <= 1 || !screen_shaped(surface.width, surface.height)) return true;
    gfx::TextureDesc description;
    description.width = surface.texture_width; description.height = surface.texture_height;
    description.format = gfx::Format::BGRA8; description.samples = msaa_samples;
    description.usage = gfx::RenderTarget;
    if (!target_made("color", "create MSAA texture", surface.ms_texture, description)) return false;
    surface.ms_stale = true;
    return true;
}

static bool create_ms_depth(DepthSurface &surface)
{
    surface.ms_texture.reset();
    surface.ms_newer = surface.ms_stale = false;
    if (msaa_samples <= 1 || !depth_scaled(surface.memory) || !screen_shaped(surface.width, surface.height)) return true;
    bool wide = surface.format != 1;
    gfx::TextureDesc description;
    description.width = surface.texture_width; description.height = surface.texture_height;
    description.samples = msaa_samples;
    description.format = wide ? gfx::Format::D24S8 : gfx::Format::D16;
    description.usage = gfx::DepthStencil | gfx::Sampled;
    if (!target_made("depth", "create MSAA texture", surface.ms_texture, description)) return false;
    surface.ms_stale = true;
    return true;
}

/* `texture` up to date with what was drawn into the twin. */
static void resolve_color(Surface &surface)
{
    if (!surface.ms_texture || !surface.ms_newer) return;
    gctx->resolve(surface.texture.get(), surface.ms_texture.get());
    surface.ms_newer = false;
}

/* Depth has no ResolveSubresource: the first sample of each pixel, drawn as
 * SV_Depth into the single-sampled view. Stencil is not carried. */
static void resolve_depth(DepthSurface &surface)
{
    static gfx::Ref<gfx::VertexInput> vertex;
    static gfx::Ref<gfx::Shader> pixel;
    static bool failed;
    if (!surface.ms_texture || !surface.ms_newer || failed) return;
    if (!pixel) {
        static const char text[] =
            "Texture2DMS<float> image:register(t0);"
            "float4 vs(uint id:SV_VertexID):SV_Position{float2 t=float2((id<<1)&2,id&2);return float4(t*float2(2,-2)+float2(-1,1),0,1);}"
            "float ps(float4 p:SV_Position):SV_Depth{return image.Load(int2(p.xy),0);}";
        vertex = make_vertex_input(text, sizeof text - 1, "MSAA depth resolve", "vs", 0);
        pixel = make_shader(gfx::Stage::Pixel, text, sizeof text - 1, "MSAA depth resolve", "ps", 0);
        if (!vertex || !pixel) {
            std::fprintf(stderr, "[GPU] MSAA depth resolve unavailable\n");
            failed = true; pixel.reset();
            return;
        }
    }
    gfx::Texture *none[12] = {}, *source = surface.ms_texture.get();
    gctx->set_textures(0, 12, none);
    gctx->set_targets(nullptr, surface.texture.get());
    gfx::DepthDesc write;
    write.depth_enable = write.depth_write = true; write.depth_compare = gfx::Compare::Always;
    gctx->set_depth(write, 0);
    gctx->set_input(vertex.get());
    gctx->set_topology(gfx::Topology::Triangles);
    gctx->set_shader(gfx::Stage::Geometry, nullptr);
    gctx->set_shader(gfx::Stage::Pixel, pixel.get());
    gctx->set_textures(0, 1, &source);
    gfx::RasterDesc raster;
    raster.depth_clip = false;
    gctx->set_raster(raster);
    gctx->set_viewport({0, 0, (float)surface.texture_width, (float)surface.texture_height, 0, 1});
    gctx->set_scissor({0, 0, (int32_t)surface.texture_width, (int32_t)surface.texture_height});
    gctx->draw(3, 0);
    gctx->set_textures(0, 1, none);
    gctx->set_targets(nullptr, nullptr);
    surface.ms_newer = false;
}

/* Before drawing into the twins: what was written to `texture` since. */
static void refresh_ms_color(Surface &surface)
{
    if (!surface.ms_texture || !surface.ms_stale) return;
    scale_blit(surface.texture.get(), surface.ms_texture.get(), nullptr, surface.texture_width, surface.texture_height);
    surface.ms_stale = false;
}

static void refresh_ms_depth(DepthSurface &surface)
{
    if (!surface.ms_texture || !surface.ms_stale) return;
    gctx->clear_depth(surface.ms_texture.get(), gfx::ClearDepth | gfx::ClearStencil, 1.0f, 0);
    scale_blit(surface.texture.get(), nullptr, surface.ms_texture.get(), surface.texture_width, surface.texture_height);
    surface.ms_stale = false;
}

/* The views a draw writes: both twins when every target it has has one;
 * otherwise the single-sampled textures, brought up to date first. */
static void bind_draw_targets(Surface *surface, DepthSurface *depth, gfx::Texture *&color, gfx::Texture *&depth_view)
{
    bool multisampled = (surface && surface->ms_texture) || (depth && depth->ms_texture);
    if (multisampled && ((surface && !surface->ms_texture) || (depth && !depth->ms_texture))) multisampled = false;
    if (multisampled) {
        if (surface) { refresh_ms_color(*surface); surface->ms_newer = true; }
        if (depth) { refresh_ms_depth(*depth); depth->ms_newer = true; }
        color = surface ? surface->ms_texture.get() : nullptr;
        depth_view = depth ? depth->ms_texture.get() : nullptr;
        return;
    }
    if (surface) { resolve_color(*surface); if (surface->ms_texture) surface->ms_stale = true; }
    if (depth) { resolve_depth(*depth); if (depth->ms_texture) depth->ms_stale = true; }
    color = surface ? surface->texture.get() : nullptr;
    depth_view = depth ? depth->texture.get() : nullptr;
}

static DepthSurface *get_depth(const Nv2aGpuDraw &state, bool preserve = true, TargetExtent extent = {})
{
    if (!extent.width) extent = {state.width, state.height};
    if (!state.depth || (state.depth_format != 1 && state.depth_format != 2)) {
        std::fprintf(stderr, "[GPU] invalid depth target: memory %p format %u\n",
                     (void *)state.depth, state.depth_format);
        return nullptr;
    }
    uint32_t bytes = state.depth_format == 1 ? 2 : 4;
    if (state.depth_pitch < extent.width * bytes) {
        std::fprintf(stderr, "[GPU] depth target pitch %u cannot hold %u columns of format %u\n",
                     state.depth_pitch, extent.width, state.depth_format);
        return nullptr;
    }
    UINT texture_width, texture_height;
    depth_texture_size(state.depth, extent.width, extent.height, texture_width, texture_height);
    bool exact = wants_exact_depth(state.depth, state.depth_format);
    for (auto &surface : depth_surfaces)
        if (surface.memory == state.depth && surface.width == extent.width && surface.height == extent.height &&
            surface.pitch == state.depth_pitch && surface.format == state.depth_format &&
            surface.texture_width == texture_width && surface.texture_height == texture_height) {
            surface.last_used = ++surface_use_serial;
            surface.used_frame = surface_frame_serial;
            surface.drawn_before = surface.drawn;
            surface.drawn = ++depth_drawn_serial;
            if (surface.exact != exact) {
                /* Now known as a shadow map (or no longer): its texture
                 * changes kind, what it holds carries over. */
                resolve_depth(surface);
                gfx::Ref<gfx::Texture> old = surface.texture;
                surface.exact = exact;
                if (!create_depth_textures(surface)) return nullptr;
                gctx->clear_depth(surface.texture.get(), gfx::ClearDepth, 1.0f, 0);
                if (preserve) scale_blit(old.get(), nullptr, surface.texture.get(), surface.texture_width, surface.texture_height);
                surface.clear_value_valid = false;
                std::fprintf(stderr, "[GPU] shadow map %p: %s depth\n", (void *)surface.memory,
                             exact ? "exact (float)" : "16-bit");
            }
            if (!preserve) { surface.needs_refresh = false; return &surface; }
            return refresh_depth(surface) ? &surface : nullptr;
        }
    DepthSurface surface = {};
    surface.memory = state.depth; surface.width = extent.width; surface.height = extent.height; surface.pitch = state.depth_pitch; surface.format = state.depth_format;
    surface.texture_width = texture_width; surface.texture_height = texture_height;
    surface.last_used = ++surface_use_serial;
    surface.used_frame = surface_frame_serial;
    surface.drawn = ++depth_drawn_serial;
    surface.exact = exact;
    if (!create_depth_textures(surface) || !create_ms_depth(surface)) return nullptr;
    gfx::TextureDesc description;
    description.width = extent.width; description.height = extent.height;
    description.format = bytes == 2 ? gfx::Format::D16 : gfx::Format::D24S8;
    description.usage = gfx::Staging;
    if (!target_made("depth", "create staging", surface.staging, description)) return nullptr;
    // Creation-data uploads can round D24 values; use the bit-preserving refresh path.
    surface.needs_refresh = preserve;
    if (preserve && !refresh_depth(surface)) return nullptr;
    depth_surfaces.push_back(std::move(surface)); gpu_timing.depth_surface_created++;
    return &depth_surfaces.back();
}

/* Every target at the size the scale and widescreen now give it: each is
 * drawn into a texture of its new size, so what it holds -- a frame not yet
 * published, a texture the title renders once -- carries over. A target whose
 * new texture cannot be made is dropped and comes back from guest RAM. */
static void resize_targets(const char *why)
{
    unsigned colors = 0, depths = 0;
    for (size_t index = 0; index < surfaces.size();) {
        Surface &surface = surfaces[index];
        UINT width, height;
        texture_size(surface.width, surface.height, true, width, height);
        if (width == surface.texture_width && height == surface.texture_height) { index++; continue; }
        std::fprintf(stderr, "[GPU]   colour %p %ux%u: %ux%u -> %ux%u, dirty %u snapshot %u, last drawn %llu frames ago\n",
                     (const void *)surface.memory, surface.width, surface.height, surface.texture_width,
                     surface.texture_height, width, height, (unsigned)surface.dirty, (unsigned)surface.snapshot_valid,
                     (unsigned long long)(surface_frame_serial - surface.used_frame));
        resolve_color(surface);
        gfx::Ref<gfx::Texture> old = surface.texture;
        surface.texture_width = width; surface.texture_height = height;
        if (create_color_textures(surface, nullptr) && scale_blit(old.get(), surface.texture.get(), nullptr, width, height) &&
                create_ms_color(surface)) {
            colors++; index++;
        } else {
            surfaces.erase(surfaces.begin() + (ptrdiff_t)index);
        }
    }
    for (size_t index = 0; index < depth_surfaces.size();) {
        DepthSurface &surface = depth_surfaces[index];
        UINT width, height;
        depth_texture_size(surface.memory, surface.width, surface.height, width, height);
        if (width == surface.texture_width && height == surface.texture_height) { index++; continue; }
        std::fprintf(stderr, "[GPU]   depth %p %ux%u format %u: %ux%u -> %ux%u, dirty %u snapshot %u, last drawn %llu frames ago\n",
                     (const void *)surface.memory, surface.width, surface.height, surface.format, surface.texture_width,
                     surface.texture_height, width, height, (unsigned)surface.dirty, (unsigned)surface.snapshot_valid,
                     (unsigned long long)(surface_frame_serial - surface.used_frame));
        resolve_depth(surface);
        gfx::Ref<gfx::Texture> old = surface.texture;
        surface.texture_width = width; surface.texture_height = height;
        bool made = create_depth_textures(surface) && create_ms_depth(surface);
        /* Depth carries over; stencil starts clear. */
        if (made) gctx->clear_depth(surface.texture.get(), gfx::ClearDepth | gfx::ClearStencil, 1.0f, 0);
        if (made && scale_blit(old.get(), nullptr, surface.texture.get(), width, height)) {
            surface.clear_value_valid = false;
            depths++; index++;
        } else {
            depth_surfaces.erase(depth_surfaces.begin() + (ptrdiff_t)index);
        }
    }
    std::fprintf(stderr, "[GPU] %s: %u colour and %u depth targets redrawn\n", why, colors, depths);
}

static bool scene_half_width();
/* Whether the title lets DLAA run (nv2a_gpu_allow_dlaa); on from the next flip. */
static std::atomic<bool> dlaa_allowed{true}, dlaa_wanted{true};

/* Between frames: a scale or widescreen asked for, and the 2D-frame test. */
static void apply_target_sizes()
{
    GpuTimer resize_timer(gpu_timing.resize);
    /* DLAA back on with the frame's new shape, not before it: a cutscene's end
     * asked for both, and the frame between, still 4:3, had DLSS made for a
     * size no other frame has (40 ms). */
    dlaa_allowed.store(dlaa_wanted.load(std::memory_order_relaxed), std::memory_order_relaxed);
    char why[96] = "";
    float density = scene_half_width() ? 0.5f : 1.0f;
    if (density != double_width_density) {
        std::snprintf(why, sizeof why, "3D view at %s width", density < 1.0f ? "the screen's" : "double");
        double_width_density = density;
    }
    float requested = pending_render_scale.exchange(-1.0f);
    if (requested >= 0.0f) {
        float previous = render_scale(), scale = requested_render_scale(requested);
        if (scale != previous) {
            current_render_scale = scale;
            std::snprintf(why + std::strlen(why), sizeof why - std::strlen(why), "%srender scale %gx -> %gx",
                          *why ? ", " : "", previous, scale);
        }
    }
    requested = pending_wide_factor.exchange(-1.0f);
    if (requested > 0.0f && requested != wide_factor) {
        std::snprintf(why + std::strlen(why), sizeof why - std::strlen(why), "%swidescreen %.3g -> %.3g",
                      *why ? ", " : "", wide_factor, requested);
        wide_factor = requested;
    }
    int layout = pending_wide_layout.exchange(-1);
    if (layout >= 0) wide_layout = layout != 0;
    int haze = pending_heat_haze.exchange(-1);
    if (haze >= 0 && haze != heat_haze_mode()) {
        heat_haze = haze;
        std::fprintf(stderr, "[GPU] heat haze %s\n",
                     haze == 4 ? "gamecube" : haze == 3 ? "off" : haze == 2 ? "enhanced" : haze == 1 ? "smooth" : "xbox");
    }
    int shadow = pending_shadow_scale.exchange(-1);
    if (shadow > 0 && (float)shadow != shadow_scale()) {
        std::snprintf(why + std::strlen(why), sizeof why - std::strlen(why), "%sshadow maps %gx -> %dx",
                      *why ? ", " : "", shadow_scale(), shadow);
        current_shadow_scale = (float)shadow;
    }
    int samples = pending_msaa.exchange(-1);
    if (samples > 0 && (UINT)samples != msaa_samples) {
        const gfx::Capabilities &can = gpu->capabilities();
        while (samples > 1 && !(samples == 2 ? can.msaa_2x : samples == 4 ? can.msaa_4x : samples == 8 && can.msaa_8x))
            samples /= 2;
        for (auto &surface : surfaces) resolve_color(surface);
        for (auto &surface : depth_surfaces) resolve_depth(surface);
        std::fprintf(stderr, "[GPU] MSAA %ux -> %dx\n", msaa_samples, samples);
        msaa_samples = (UINT)samples;
        for (auto &surface : surfaces) create_ms_color(surface);
        for (auto &surface : depth_surfaces) create_ms_depth(surface);
    }
    frames_without_3d = screen_3d_draws ? 0 : frames_without_3d + 1;
    screen_3d_draws = screen_draws = 0;
    bool wide = wide_layout || frames_without_3d < 2;
    if (wide != wide_frames) {
        wide_frames = wide;
        if (wide_factor != 1.0f)
            std::snprintf(why + std::strlen(why), sizeof why - std::strlen(why), "%s%s",
                          *why ? ", " : "", wide ? "3D frames, wide" : "2D frames, 4:3");
    }
    if (*why) resize_targets(why);
}

/* Before the first draw on the screen in a frame: a widescreen shape asked for
 * since the flip, and a 3D view after 2D frames, have the whole frame. Only
 * clears came before, and what they left is stretched with the targets. */
static void wide_at_frame_start(bool draws_3d)
{
    float requested = pending_wide_factor.exchange(-1.0f);
    int layout = pending_wide_layout.exchange(-1);
    bool changed = requested > 0.0f && requested != wide_factor;
    if (changed) wide_factor = requested;
    if (layout >= 0) wide_layout = layout != 0;
    if (!wide_frames && (changed || wide_layout || draws_3d)) {
        wide_frames = true;
        frames_without_3d = 0;
        changed = changed || wide_factor != 1.0f;
    }
    if (!changed) return;
    dlaa_allowed.store(dlaa_wanted.load(std::memory_order_relaxed), std::memory_order_relaxed);
    char why[64];
    std::snprintf(why, sizeof why, "a frame starts at widescreen %.3g", wide_factor);
    resize_targets(why);
}

/* Samples per pixel of the screen's targets: 1 (off), 2, 4 or 8, from the next
 * flip; fewer if the adapter cannot. Any thread. */
extern "C" void nv2a_gpu_set_msaa(int samples)
{
    pending_msaa.store(samples >= 8 ? 8 : samples >= 4 ? 4 : samples >= 2 ? 2 : 1);
}

extern "C" void nv2a_gpu_set_heat_haze(int mode)
{
    pending_heat_haze.store(mode == 4 ? 4 : mode >= 3 ? 3 : mode == 2 ? 2 : mode == 1 ? 1 : 0);
}

/* Alpha-tested pixels (grass, leaves, fences) take a share of the MSAA
 * samples by how far past the test they are (alpha_coverage in the shader),
 * so their edges get antialiased too. Only matters with MSAA; costs ~5% of
 * the frame when the GPU is the limit (2160p, 8x, jungle). Live: the next
 * draw sees it. */
static std::atomic<bool> alpha_coverage_on{true};
extern "C" void nv2a_gpu_set_alpha_coverage(int on)
{
    alpha_coverage_on.store(on != 0);
}

/* Shadow maps drawn 1, 2 or 4 times the title's size, from the next flip. */
extern "C" void nv2a_gpu_set_shadow_scale(int factor)
{
    pending_shadow_scale.store(factor >= 4 ? 4 : factor >= 2 ? 2 : 1);
}

extern "C" void nv2a_gpu_set_render_scale(float scale)
{
    pending_render_scale.store(scale > 0.0f ? scale : 0.0f);
}

/* The width of the screen's targets over 4:3's: 1 for 4:3, 4/3 for 16:9.
 * From the next flip; any thread. */
extern "C" void nv2a_gpu_set_wide_factor(float factor)
{
    pending_wide_factor.store(factor >= 1.0f && factor <= 4.0f ? factor : 1.0f);
}

extern "C" void nv2a_gpu_set_wide_layout(int on)
{
    pending_wide_layout.store(on != 0);
}

/* A title that widens its own field of view for the wide targets (Serious
 * Sam's engine culls to its view, so a view widened only here would leave the
 * new edges empty) draws its 3D already squeezed into 4:3: stretching it
 * across the target is then the whole of Hor+, and its projection must not be
 * divided again. 2D draws are still squeezed back. Any thread. */
static std::atomic<bool> wide_title_fov{false};

extern "C" void nv2a_gpu_set_wide_title_fov(int on)
{
    wide_title_fov.store(on != 0);
}

/* Consecutive flips without a 3D draw on the screen: loading screens, menus,
 * briefings and movies, as opposed to play. Any thread (a racy read is fine). */
extern "C" int nv2a_gpu_frames_without_3d(void)
{
    return (int)frames_without_3d;
}

static void readback_failed(const char *kind, HRESULT result, const char *operation = "map")
{
    std::fprintf(stderr, "[GPU] readback failed: %s %s 0x%08X%s\n",
                 kind, operation, (unsigned)result, gpu && gpu->lost() ? "; device removed" : "");
    std::fflush(stderr);
    std::_Exit(EXIT_FAILURE);
}

/* Visible pixels (NV097 ZPASS), counted draw by draw: the reports a title
 * reads to decide whether a lens flare or a model shows. */
struct ZpassSegment {
    uint32_t counter = 0;      /* gfx occlusion counter; 0: none to be had, or its draw was left out */
    double pixels_per_sample = 1.0;
    double pixels = 0;
    bool ready = false;
    bool view_space = false;   /* counted a 3D draw: a model's bounding-box test */
    ZpassSegment() = default;
    ZpassSegment(const ZpassSegment &) = delete;
    ZpassSegment &operator=(const ZpassSegment &) = delete;
    ~ZpassSegment() { if (counter && gctx) gctx->occlusion_free(counter); }
};
static bool zpass_enabled;
static std::vector<std::shared_ptr<ZpassSegment>> zpass_segments;
static double zpass_total;
struct ZpassReport {
    std::vector<std::shared_ptr<ZpassSegment>> segments;
    double total;
    void *context;
    Nv2aGpuZpassCompletion complete;
    double queued_ms;
    uintptr_t key;
};
/* Fences wait for earlier reports (pb_flush_ordering), so a query that never
 * completes would stall the title's BlockOnTime for good. Past this, an
 * unfinished segment counts as a whole 640x480 screen visible -- the fixed
 * answer the runtime gave before real counts -- and that is logged. */
static const double zpass_timeout_ms = 250;
static const double zpass_timeout_pixels = 640.0 * 480.0;
/* A title reads last frame's test and spins until it has it: Serious Sam
 * once per lens flare. The console's GPU always had it by then; a host GPU
 * rendering at several times the resolution can be frames behind, and each
 * wait was a stutter in torch-lit rooms. A keyed report still unfinished
 * after this is answered with its key's last real count (one more frame of
 * latency) and moves to zpass_late, whose counts keep that answer current.
 * Every fence release drains the reports, several times a frame, so the
 * wait is kept short: at 2 ms a frame-limited host GPU (idle, clocked
 * down) used the whole wait at each drain and Tomb of Ramses fell from
 * 120 to 64 fps. RECOMP_ZPASS_WAIT_MS sets it; 0 always waits. */
static double zpass_wait_ms()
{
    static const double wait = [] {
        const char *value = std::getenv("RECOMP_ZPASS_WAIT_MS");
        return value && *value ? std::atof(value) : 0.25;
    }();
    return wait;
}
static double zpass_now_ms()
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
extern "C" FILE *g_nv2a_capture_out;
static std::deque<ZpassReport> zpass_reports;
static std::deque<ZpassReport> zpass_late;
static std::unordered_map<uintptr_t, uint32_t> zpass_last;
static bool zpass_needs_flush;

extern "C" void nv2a_gpu_zpass_enable(int enabled)
{
    zpass_enabled = enabled != 0;
}

extern "C" void nv2a_gpu_zpass_reset(void)
{
    zpass_segments.clear();
    zpass_total = 0;
}

/* Around the draw being counted. `left_out`: it was not drawn (its shader or
 * pipeline is still being made), so what it would have shown is not known. */
static std::shared_ptr<ZpassSegment> zpass_begin_draw(double pixels_per_sample, bool view_space)
{
    if (!zpass_enabled) return nullptr;
    auto segment = std::make_shared<ZpassSegment>();
    segment->pixels_per_sample = pixels_per_sample;
    segment->view_space = view_space;
    segment->counter = gctx->occlusion_begin();
    if (!segment->counter) {
        static bool shown;
        if (!shown) std::fprintf(stderr, "[GPU] no occlusion queries: visibility tests answer visible\n");
        shown = true;
        segment->pixels = zpass_timeout_pixels;
        segment->ready = true;
    }
    return segment;
}

static void zpass_end_draw(std::shared_ptr<ZpassSegment> segment)
{
    if (!segment) return;
    if (segment->counter) gctx->occlusion_end(segment->counter);
    zpass_segments.push_back(std::move(segment));
}

/* A model whose test could not be drawn is shown: drawing a hidden one costs
 * a little, hiding a visible one is wrong. A lens flare waits. */
static double zpass_unknown_pixels(bool view_space) { return view_space ? 1.0 : 0.0; }

static void zpass_skip_draw(bool view_space)
{
    if (!zpass_enabled) return;
    auto segment = std::make_shared<ZpassSegment>();
    segment->view_space = view_space;
    segment->pixels = zpass_unknown_pixels(view_space);
    segment->ready = true;
    zpass_segments.push_back(std::move(segment));
}

static uint32_t zpass_count(double total)
{
    if (total >= 4294967295.0) return UINT32_MAX;
    return total > 0 && total < 1 ? 1 : (uint32_t)(total + 0.5);
}

extern "C" void nv2a_gpu_zpass_queue_report_keyed(void *opaque, Nv2aGpuZpassCompletion complete, uintptr_t key)
{
    if (zpass_segments.empty() && zpass_reports.empty()) { complete(opaque, zpass_count(zpass_total)); return; }
    zpass_reports.push_back({zpass_segments, zpass_total, opaque, complete, zpass_now_ms(), key});
    zpass_needs_flush = true;
}

extern "C" void nv2a_gpu_zpass_queue_report(void *opaque, Nv2aGpuZpassCompletion complete)
{
    nv2a_gpu_zpass_queue_report_keyed(opaque, complete, 0);
}

/* Reads a report's segments that have finished. False while one is still
 * running; then a nonnegative `timeout_ms` past its queueing gives it up as a
 * whole screen visible. */
static bool zpass_collect(ZpassReport &report, double *total, double timeout_ms)
{
    *total = report.total;
    for (auto &segment : report.segments) {
        if (!segment->ready) {
            uint64_t samples = 0;
            if (!gctx->occlusion_result(segment->counter, samples)) {
                if (timeout_ms < 0 || zpass_now_ms() - report.queued_ms < timeout_ms) return false;
                static std::atomic<unsigned> timeouts{0};
                if (timeouts.fetch_add(1) < 5)
                    std::fprintf(stderr, "[GPU] occlusion query unfinished after %.0f ms; "
                                 "reporting it visible so fences can retire\n", timeout_ms);
                segment->pixels = zpass_timeout_pixels;
            } else if (samples == gfx::Context::kOcclusionUnknown) {
                segment->pixels = zpass_unknown_pixels(segment->view_space);
            } else {
                segment->pixels = (double)samples * segment->pixels_per_sample;
            }
            segment->ready = true;
        }
        *total += segment->pixels;
    }
    return true;
}

extern "C" int nv2a_gpu_zpass_poll(void)
{
    if (zpass_needs_flush) { gctx->flush(); zpass_needs_flush = false; }
    double total;
    while (!zpass_late.empty() && zpass_collect(zpass_late.front(), &total, -1)) {
        zpass_last[zpass_late.front().key] = zpass_count(total);
        zpass_late.pop_front();
    }
    while (!zpass_reports.empty()) {
        auto &report = zpass_reports.front();
        if (!zpass_collect(report, &total, zpass_timeout_ms)) {
            auto last = report.key ? zpass_last.find(report.key) : zpass_last.end();
            double wait = zpass_wait_ms();
            if (last == zpass_last.end() || wait <= 0 || zpass_now_ms() - report.queued_ms < wait) return 1;
            uint32_t pixels = last->second;
            /* A model's test answered from its slot's last count can inherit
             * "hidden" from whatever used the slot before, and the title then
             * skips drawing it (a werebull and a biomech stayed invisible).
             * Drawing an occluded model costs a little GPU time; hiding one
             * the console would show is wrong, so a late 3D test is never 0.
             * Lens flares (2D tests) keep the last count: they must not shine
             * through walls. */
            for (auto &segment : report.segments)
                if (segment->view_space && !pixels) pixels = 1;
            if (g_nv2a_capture_out)
                std::fprintf(g_nv2a_capture_out, "[ZPASS] late: slot's last count %u, answering %u\n",
                             last->second, pixels);
            auto complete = report.complete;
            void *opaque = report.context;
            zpass_late.push_back(std::move(report));
            zpass_reports.pop_front();
            complete(opaque, pixels);
            continue;
        }
        if (report.key) zpass_last[report.key] = zpass_count(total);
        auto complete = report.complete;
        void *opaque = report.context;
        zpass_reports.pop_front();
        complete(opaque, zpass_count(total));
    }
    /* Compact completed counter segments; queued reports own independent refs. */
    for (auto it = zpass_segments.begin(); it != zpass_segments.end();) {
        if ((*it)->ready) { zpass_total += (*it)->pixels; it = zpass_segments.erase(it); }
        else ++it;
    }
    return 0;
}

extern "C" void nv2a_gpu_zpass_drain(void)
{
    while (nv2a_gpu_zpass_poll()) {
        xbox_Nv2aAcknowledgeHandshakes();
        SwitchToThread();
    }
}

extern "C" uint32_t nv2a_gpu_zpass_result(void)
{
    uint32_t result = 0;
    nv2a_gpu_zpass_queue_report(&result, [](void *opaque, uint32_t pixels) {
        *static_cast<uint32_t *>(opaque) = pixels;
    });
    nv2a_gpu_zpass_drain();
    return result;
}

static void mark_target_aliases(const void *owner, const uint8_t *memory, size_t bytes)
{
    uintptr_t begin = (uintptr_t)memory, end = begin + bytes;
    auto mark = [&](auto &surface) {
        uintptr_t surface_begin = (uintptr_t)surface.memory;
        uintptr_t surface_end = surface_begin + (size_t)surface.pitch * surface.height;
        if ((const void *)&surface != owner && begin < surface_end && end > surface_begin)
            surface.needs_refresh = true;
    };
    for (auto &surface : surfaces) mark(surface);
    for (auto &surface : depth_surfaces) mark(surface);
}

static void fill_clear_row(uint8_t *destination, uint32_t columns, uint32_t value, uint32_t bytes)
{
    if (bytes == 4) {
        for (uint32_t column = 0; column < columns; column++)
            std::memcpy(destination + (size_t)column * 4, &value, 4);
    } else {
        uint16_t short_value = (uint16_t)value;
        for (uint32_t column = 0; column < columns; column++)
            std::memcpy(destination + (size_t)column * 2, &short_value, 2);
    }
}

template<typename SurfaceType>
static void publish_known_clear(SurfaceType &surface, uint32_t bytes)
{
    bool snapshot = prepare_surface_snapshot(surface, bytes);
    size_t row_bytes = (size_t)surface.width * bytes;
    if (snapshot) fill_clear_row(surface.source_snapshot.data(), surface.width, surface.clear_value, bytes);
    for (uint32_t row = 0; row < surface.height; row++) {
        uint8_t *destination = surface.memory + (size_t)row * surface.pitch;
        if (snapshot) {
            uint8_t *cached = surface.source_snapshot.data() + (size_t)row * row_bytes;
            if (row) std::memcpy(cached, surface.source_snapshot.data(), row_bytes);
            std::memcpy(destination, cached, row_bytes);
        } else fill_clear_row(destination, surface.width, surface.clear_value, bytes);
    }
    surface.snapshot_valid = snapshot;
    gpu_timing.clear_readback_bytes_avoided += row_bytes * surface.height;
    mark_target_aliases(&surface, surface.memory, (size_t)surface.pitch * surface.height);
    surface.dirty = false;
}

/* Texture re-validation pacing.
 *
 * Deciding whether a bound texture changed means memcmp'ing the whole image
 * from guest RAM against its snapshot. The menu bound textures ~2.7x their
 * total size per frame, so the same unchanged image was compared several times
 * a frame; measured, that was 62 GiB and ~24% of runtime for ~1,000 real
 * uploads. Validating each texture at most once per frame keeps the first
 * comparison and reuses its verdict for the rest of the frame.
 *
 * The serial advances on every flip (nv2a_gpu_sync). Disable with
 * RECOMP_TEX_VALIDATE_ONCE=0 if a title writes a texture mid-frame and samples
 * it again -- on hardware that is a race anyway, but a title might rely on it.
 */
static uint64_t s_texture_validate_serial = 1;
static int s_tex_validate_once = -1;
static bool tex_validate_once(void)
{
    if (s_tex_validate_once < 0) {
        const char *value = std::getenv("RECOMP_TEX_VALIDATE_ONCE");
        s_tex_validate_once = (value && value[0] == '0') ? 0 : 1;
    }
    return s_tex_validate_once != 0;
}

/* Depth surfaces are only ever consumed by a guest CPU read of their memory;
 * nothing presents them, and targeted publishes never carry depth anyway. The
 * full-sync publication (CopyResource + Map + de-swizzle) is otherwise pure
 * wall-clock per flip. Default on (other titles may read depth back);
 * RECOMP_DEPTH_PUBLISH=0 skips it, which this game does. */
static bool publish_depth(void)
{
    static int on = -1;
    if (on < 0) {
        const char *value = std::getenv("RECOMP_DEPTH_PUBLISH");
        on = (value && value[0] == '0') ? 0 : 1;
    }
    return on != 0;
}

/* Ordering events (WAIT_FOR_IDLE, semaphore release) only need the GPU to have
 * caught up; they do not read surfaces back. Waiting for every one serialises
 * the guest against the GPU -- ~39 full round trips per frame -- but draining
 * nothing at all was measured a net loss (the guest races ahead and the flip
 * drains a deep backlog). Keep a small ring of event queries and only wait for
 * the one from RECOMP_SYNC_LAG events ago, so the GPU runs a bounded distance
 * ahead. RECOMP_SYNC_LAG=0 restores the per-event wait. The waits are pipeline
 * latency, not GPU throughput: paired ab-perf at 1080p gameplay measured lag 4
 * 31.6/32.4, lag 7 35.1/36.1, lag 16 36.5/37.9 FPS with event-wait time
 * falling ~9 s -> ~3 s -> ~0.4 s per run, so 16 is the default (ring 32). */
static void wait_ordering_completion(void)
{
    static uint64_t ring[32];   /* gfx fences */
    static unsigned produced;
    static int lag = -1;
    if (lag < 0) {
        const char *value = std::getenv("RECOMP_SYNC_LAG");
        /* The Direct3D 12 and Vulkan backends submit and wait on their own
         * fences, cheaply: there the render thread may run further ahead
         * (lag 31, submit each 16th: 336/340/368 -> 345/347/399 fps at the
         * test spot, half the time waited). */
        lag = value ? std::atoi(value) : own_fences ? 31 : 16;
        if (lag < 0) lag = 0;
        if (lag > 31) lag = 31;
    }
    /* Submit the queued commands at every 8th event (RECOMP_SYNC_FLUSH=<n>;
     * 1 = each, as before), and before waiting on one not yet submitted:
     * each Flush is a call into the kernel, ~30 a frame. The GPU thread was
     * the limit, and at Turok's 480p test spot 1/4/8/16/1000 measured
     * 322/397/419/418/421 fps (1440p 340 -> 357, 2160p 181 -> 185 at 8);
     * with the lag at 16, the event waited on is already submitted. */
    static int flush_every = -1;
    static unsigned flushed;   /* events submitted so far */
    if (flush_every < 0) {
        const char *value = std::getenv("RECOMP_SYNC_FLUSH");
        flush_every = value ? std::atoi(value) : own_fences ? 16 : 8;
        if (flush_every < 1) flush_every = 1;
    }
    unsigned slot = produced++ & 31u;
    ring[slot] = gctx->fence();
    if (produced % (unsigned)flush_every == 0) {
        gctx->flush();
        flushed = produced;
    }
    if (produced > (unsigned)lag) {
        uint64_t old = ring[(produced - 1 - (unsigned)lag) & 31u];
        if (flushed < produced - (unsigned)lag) {   /* the one waited on is still queued here */
            gctx->flush();
            flushed = produced;
        }
        while (!gctx->fence_passed(old)) {
            xbox_Nv2aAcknowledgeHandshakes();
            SwitchToThread();
        }
    }
}

/* Publication is lazy: a target that is not presented stays dirty on the GPU
 * until some later full sync, which can come long after the title stopped
 * using it -- after it freed the memory and put something else there. On
 * hardware the GPU wrote that memory when it ran the commands, before the
 * title's fence let it reuse the block; publishing then wrote the old target
 * over the new owner. Turok Evolution's 256x256 shadow-map depth, cleared in
 * one level, was published over the next load's vertex data and recorded
 * pushbuffer: the executor ran the cleared words as commands, skipped to PUT
 * past fence releases, and the game waited on them forever.
 *
 * So a dirty surface not used this frame whose guest RAM no longer holds what
 * was last published there belongs to someone else now: forget its GPU content
 * (the next use uploads RAM) rather than publish it. The last frame's count
 * too: a level change frees the old level's targets and fills their memory
 * between one flip and the next, and the new level's first texture upload from
 * there published the old picture over it. Turok Evolution's heat-haze copy of
 * the level before replaced a texture's record that way, some 17 levels into a
 * run: junk texture pointers, then a crash in the title's heap.
 *
 * A target never published has no snapshot, and used to be published blind.
 * Turok Evolution's 256x256 heat-haze copy is one: drawn and sampled on the
 * GPU only, it was still dirty when the title quit to the front end, and the
 * first full sync there wrote it over the menu's textures and heap (a white
 * panel, black palm crowns, then a heap walk spinning forever). Such a target
 * keeps a hash of guest RAM from when it turned dirty (mark_written_region),
 * compared here instead. */
template<typename SurfaceType>
static bool abandoned_surface(SurfaceType &surface, uint32_t bytes)
{
    if (!surface.dirty || surface_frame_serial == surface.used_frame) return false;
    bool reused = false;
    if (surface.snapshot_valid) {
        size_t row_bytes = (size_t)surface.width * bytes;
        for (uint32_t row = 0; row < surface.height && !reused; row++)
            reused = std::memcmp(surface.memory + (size_t)row * surface.pitch,
                                 surface.source_snapshot.data() + (size_t)row * row_bytes, row_bytes) != 0;
    } else if (surface.ram_print_valid) {
        reused = ram_fingerprint(surface) != surface.ram_print;
    }
    if (!reused) return false;
    static unsigned reported;
    if (reported++ < 16)
        std::fprintf(stderr, "[GPU] %ux%u target %p reused by the title; not published\n",
                     surface.width, surface.height, (const void *)surface.memory);
    surface.dirty = false;
    surface.clear_value_valid = false;
    surface.snapshot_valid = false;
    surface.ram_print_valid = false;
    surface.needs_refresh = true;
    return true;
}

static void gpu_sync_impl(bool publish, const void *only = nullptr, size_t only_bytes = 0)
{
    GpuTimer sync_timer(gpu_timing.sync);
    if (!gctx) return;
    const uintptr_t only_begin = (uintptr_t)only;
    const uintptr_t only_end = only_begin + only_bytes;
    auto wanted = [&](const Surface &surface) {
        if (!only) return true;
        uintptr_t begin = (uintptr_t)surface.memory;
        uintptr_t end = begin + (size_t)surface.pitch * surface.height;
        return only_begin < end && only_end > begin;
    };
    gpu_timing.sync_calls++;
    if (!publish) {
        /* Completion only: wait for the GPU to finish, but do not copy any
         * surface back to guest RAM. WAIT_FOR_IDLE and the semaphore release
         * only need ordering -- the guest is not about to read the surface --
         * and they fire ~50x a frame, so a full readback on each was most of
         * the sync cost. Nothing is marked clean, so the next real publish
         * still writes the final contents. The texture serial is deliberately
         * NOT advanced here: this is not a frame boundary. */
        if (pending_draws) {
            GpuTimer wait_timer(gpu_timing.sync_event_wait);
            gpu_timing.completion_waits++;
            wait_ordering_completion();
            pending_draws = false;
        }
        return;
    }
    for (auto &surface : surfaces) abandoned_surface(surface, surface.bytes);
    for (auto &surface : depth_surfaces) abandoned_surface(surface, surface.format == 1 ? 2 : 4);
    {
        /* Diagnostic (the menu that came back white after a heat haze change):
         * a dirty target the title has not drawn for two frames, with no
         * snapshot or RAM hash for abandoned_surface to compare, is published without
         * knowing whether its memory still belongs to it. */
        static unsigned blind;
        for (auto &surface : surfaces)
            if (blind < 48 && surface.dirty && !surface.snapshot_valid && !surface.ram_print_valid && wanted(surface) &&
                    surface_frame_serial - surface.used_frame >= 2) {
                blind++;
                std::fprintf(stderr, "[GPU] publishing colour %p %ux%u unchecked: last drawn %llu frames ago%s %08X\n",
                             (const void *)surface.memory, surface.width, surface.height,
                             (unsigned long long)(surface_frame_serial - surface.used_frame),
                             surface.clear_value_valid ? ", a clear of" : ", content; first word",
                             surface.clear_value_valid ? surface.clear_value : *(const uint32_t *)surface.memory);
            }
        if (!only && publish_depth())
            for (auto &surface : depth_surfaces)
                if (blind < 48 && surface.dirty && !surface.snapshot_valid && !surface.ram_print_valid &&
                        surface_frame_serial - surface.used_frame >= 2) {
                    blind++;
                    std::fprintf(stderr, "[GPU] publishing depth %p %ux%u format %u unchecked: last drawn %llu frames ago%s %08X\n",
                                 (const void *)surface.memory, surface.width, surface.height, surface.format,
                                 (unsigned long long)(surface_frame_serial - surface.used_frame),
                                 surface.clear_value_valid ? ", a clear of" : "; RAM's first word",
                                 surface.clear_value_valid ? surface.clear_value : *(const uint32_t *)surface.memory);
                }
    }
    gctx->set_targets(nullptr, nullptr);
    bool has_readback = false;
    bool has_known_clear = false;
    {
        GpuTimer copy_timer(gpu_timing.sync_copy);
        for (auto &surface : surfaces)
            if (surface.dirty) {
                if (!wanted(surface)) continue;
                if (surface.clear_value_valid) {
                    has_known_clear = true;
                    continue;
                }
                gfx::Texture *source = publish_source(surface);
                if (surface.snapshot_valid) {
                    const auto &region = surface.written_region;
                    gctx->copy_region(surface.staging.get(), region.left, region.top, 0, source, &region);
                    gpu_timing.color_copy_bytes += (uint64_t)(region.right - region.left) * (region.bottom - region.top) * 4;
                } else {
                    gctx->copy(surface.staging.get(), source);
                    gpu_timing.color_copy_bytes += (uint64_t)surface.width * surface.height * 4;
                }
                has_readback = true;
            }
        if (!only && publish_depth())
        for (auto &surface : depth_surfaces)
            if (surface.dirty) {
                if (surface.clear_value_valid) {
                    has_known_clear = true;
                    continue;
                }
                gctx->copy(surface.staging.get(), publish_source(surface));
                has_readback = true;
            }
    }
    /* Targeted publish with nothing overlapping dirty: nothing to pull back,
     * so don't pay a GPU-completion wait per blit. */
    if (only && !has_readback && !has_known_clear) return;
    if (pending_draws && (!has_readback || has_known_clear)) {
        GpuTimer wait_timer(gpu_timing.sync_event_wait);
        gpu_timing.completion_waits++;
        uint64_t completion = gctx->fence();
        gctx->flush();
        while (!gctx->fence_passed(completion)) {
            xbox_Nv2aAcknowledgeHandshakes();
            SwitchToThread();
        }
    }
    for (auto &surface : surfaces) {
        if (!surface.dirty) continue;
        if (!wanted(surface)) continue;
        if (surface.clear_value_valid) {
            GpuTimer publish_timer(gpu_timing.sync_publish);
            GpuTimer color_timer(gpu_timing.color_publish);
            publish_known_clear(surface, surface.bytes);
            gpu_timing.color_publish_bytes += (uint64_t)surface.width * surface.height * surface.bytes;
            gpu_timing.color_clear_publications++;
            continue;
        }
        gfx::Mapped mapped;
        bool read;
        {
            GpuTimer wait_timer(gpu_timing.sync_wait);
            read = gctx->map(surface.staging.get(), gfx::MapMode::Read, mapped);
        }
        if (!read) readback_failed("color", E_FAIL);
        gpu_timing.color_readbacks++;
        if (surface.bytes == 2) {
            GpuTimer publish_timer(gpu_timing.sync_publish);
            GpuTimer color_timer(gpu_timing.color_publish);
            publish_rgb565(surface, mapped, surface, true);
        } else {
            GpuTimer publish_timer(gpu_timing.sync_publish);
            GpuTimer color_timer(gpu_timing.color_publish);
            bool snapshot = prepare_surface_snapshot(surface, 4);
            bool initialize_snapshot = snapshot && !surface.snapshot_valid;
            const auto &region = surface.written_region;
            size_t row_bytes = (size_t)surface.width * 4;
            uint32_t first_row = initialize_snapshot ? 0 : region.top;
            uint32_t last_row = initialize_snapshot ? surface.height : region.bottom;
            if (surface.written_mask.empty() && region.left == 0 && region.right == surface.width &&
                mapped.row_pitch == row_bytes && surface.pitch == row_bytes) {
                const uint8_t *source = (const uint8_t *)mapped.data;
                size_t offset = (size_t)region.top * row_bytes;
                size_t bytes = (size_t)(region.bottom - region.top) * row_bytes;
                if (snapshot) {
                    if (initialize_snapshot)
                        std::memcpy(surface.source_snapshot.data(), source, row_bytes * surface.height);
                    else
                        std::memcpy(surface.source_snapshot.data() + offset, source + offset, bytes);
                    source = surface.source_snapshot.data();
                }
                std::memcpy(surface.memory + offset, source + offset, bytes);
                gpu_timing.color_publish_bytes += bytes;
                gpu_timing.color_bulk_readbacks++;
            } else for (uint32_t row = first_row; row < last_row; row++) {
                const uint8_t *source = (const uint8_t *)mapped.data + (size_t)row * mapped.row_pitch;
                uint8_t *cached = snapshot ? surface.source_snapshot.data() + (size_t)row * row_bytes : nullptr;
                if (initialize_snapshot) std::memcpy(cached, source, row_bytes);
                for_each_written_span(surface, row, [&](uint32_t first, uint32_t end) {
                    size_t bytes = (size_t)(end - first) * 4;
                    if (cached && !initialize_snapshot) std::memcpy(cached + first * 4, source + first * 4, bytes);
                    std::memcpy(surface.memory + (size_t)row * surface.pitch + first * 4,
                                (cached ? cached : source) + first * 4, bytes);
                    gpu_timing.color_publish_bytes += bytes;
                });
            }
            surface.snapshot_valid = snapshot;
        }
        {
            GpuTimer unmap_timer(gpu_timing.sync_unmap);
            gctx->unmap(surface.staging.get());
        }
        mark_target_aliases(&surface, surface.memory, (size_t)surface.pitch * surface.height);
        surface.dirty = false;
    }
    if (!only && !publish_depth())
        for (auto &surface : depth_surfaces) surface.dirty = false;
    if (!only && publish_depth())
    for (auto &surface : depth_surfaces) {
        if (!surface.dirty) continue;
        if (surface.clear_value_valid) {
            GpuTimer publish_timer(gpu_timing.sync_publish);
            GpuTimer depth_timer(gpu_timing.depth_publish);
            uint32_t bytes = surface.format == 1 ? 2 : 4;
            publish_known_clear(surface, bytes);
            gpu_timing.depth_publish_bytes += (uint64_t)surface.width * surface.height * bytes;
            gpu_timing.depth_clear_publications++;
            continue;
        }
        gfx::Mapped mapped;
        bool read;
        {
            GpuTimer wait_timer(gpu_timing.sync_wait);
            read = gctx->map(surface.staging.get(), gfx::MapMode::Read, mapped);
        }
        if (!read) readback_failed("depth", E_FAIL);
        gpu_timing.depth_readbacks++;
        {
            GpuTimer publish_timer(gpu_timing.sync_publish);
            GpuTimer depth_timer(gpu_timing.depth_publish);
            uint32_t bytes = surface.format == 1 ? 2 : 4;
            bool snapshot = prepare_surface_snapshot(surface, bytes);
            bool initialize_snapshot = snapshot && !surface.snapshot_valid;
            const auto &region = surface.written_region;
            size_t row_bytes = (size_t)surface.width * bytes;
            uint32_t first_row = initialize_snapshot ? 0 : region.top;
            uint32_t last_row = initialize_snapshot ? surface.height : region.bottom;
            for (uint32_t row = first_row; row < last_row; row++) {
                uint8_t *cached = snapshot ? surface.source_snapshot.data() + (size_t)row * row_bytes : nullptr;
                const uint8_t *source = (const uint8_t *)mapped.data + (size_t)row * mapped.row_pitch;
                if (initialize_snapshot) {
                    decode_depth_row(surface.format, source, cached, surface.width);
                    if (surface.format == 2) gpu_timing.depth_convert_bytes += row_bytes;
                }
                for_each_written_span(surface, row, [&](uint32_t first, uint32_t end) {
                    uint8_t *destination = surface.memory + (size_t)row * surface.pitch + first * bytes;
                    uint8_t *decoded = cached ? cached + first * bytes : destination;
                    size_t span_bytes = (size_t)(end - first) * bytes;
                    if (!initialize_snapshot) {
                        decode_depth_row(surface.format, source + first * bytes, decoded, end - first);
                        if (surface.format == 2) gpu_timing.depth_convert_bytes += span_bytes;
                    }
                    if (cached) std::memcpy(destination, decoded, span_bytes);
                    gpu_timing.depth_publish_bytes += span_bytes;
                });
            }
            surface.snapshot_valid = snapshot;
        }
        {
            GpuTimer unmap_timer(gpu_timing.sync_unmap);
            gctx->unmap(surface.staging.get());
        }
        mark_target_aliases(&surface, surface.memory, (size_t)surface.pitch * surface.height);
        surface.dirty = false;
    }
    pending_draws = false;
    if (!only) s_texture_validate_serial++;
}

static uint32_t resolve_pending_flip();
static bool pending_flip_overlaps(const void *addr, size_t bytes);
static bool cloak_debug();

/* Full sync: publish every dirty surface to guest RAM (flips, invalidate). */
extern "C" void nv2a_gpu_sync(void)
{
    if (resolve_pending_flip()) gpu_timing.async_resolved_sync++;
    gpu_sync_impl(true);
}

/* Targeted publish: pull just the source surface a GPU-engine blit is about to
 * read from guest RAM back into guest RAM. A 2D blit reads guest RAM while the
 * renderer may still hold the surface in a D3D11 texture (publish normally only
 * happens on flip), so a mid-frame CopyRects -- the loading-screen back-buffer
 * capture -- read a stale/black image. No texture-serial bump: not a frame
 * boundary. The staged flip only has to land first when it covers these bytes;
 * resolving it for every unrelated publish (the per-frame post-process alias
 * reads) forced a synchronous flip nearly every frame. */
extern "C" void nv2a_gpu_surface_publish(const void *addr, size_t bytes)
{
    if (pending_flip_overlaps(addr, bytes) && resolve_pending_flip())
        gpu_timing.async_resolved_publish++;
    gpu_sync_impl(true, addr, bytes);
}

/* Completion-only sync for ordering events that do not read surfaces back. */
extern "C" void nv2a_gpu_wait(void)
{
    gpu_sync_impl(false);
}

extern "C" void nv2a_gpu_flush(void)
{
    nv2a_gpu_sync();
    for (auto &surface : surfaces) surface.needs_refresh = true;
    for (auto &surface : depth_surfaces) surface.needs_refresh = true;
}

/* Frame boundary (FLIP_STALL): publish only the surface about to be shown,
 * advance the texture-validation serial once for the frame, and mark only CLEAN
 * surfaces for refresh.
 *
 * A flip only needs the presented surface in guest RAM, because that is the
 * only one the window and the title read back here; everything else can stay
 * GPU-resident until a fence that actually reads it. The full flush above
 * read back every dirty surface per flip. Dirty surfaces are deliberately not
 * marked needs_refresh: refreshing one would upload stale RAM over the rendered
 * image (see the guard in refresh_surface). If no surface is named, fall back
 * to the full flush. */

/* ---- Async (pipelined) flip readback -------------------------------------
 *
 * The synchronous flip copies the presented surface to its staging texture and
 * immediately Map()s it, which drains the GPU before the copy resolves -- the
 * ack thread blocks on the GPU once per frame (measured ~4 ms of a 25 ms frame
 * at 1080p, and the frame is CPU-bound on this thread). Instead, stage the copy
 * now and Map it on the *next* flip: the event query has signalled by then, so
 * the Map never waits. The window shows one frame behind, exactly what a real
 * double-buffered swapchain does.
 *
 * The staged copy's coverage and content_serial are frozen at stage time: the
 * title keeps rendering into the surface (the cloak refraction draws, then
 * blits the back buffer mid-frame) before the deferred publish runs, so the
 * publish must not clear dirty for -- or let the flip refresh-from-RAM over --
 * content written after the stage. Measured +19% (31.6 -> 37.5 FPS median at
 * 1080p gameplay). RECOMP_ASYNC_FLIP=0 disables it. */
/* Coverage of the staged copy, frozen at stage time: the live surface keeps
 * accumulating writes for the next frame before the deferred publish runs. */
struct StagedCoverage {
    gfx::Box written_region = {};
    std::vector<uint64_t> written_mask;
    uint32_t width = 0;
};
struct PendingFlip {
    const void *target = nullptr;
    size_t bytes = 0;
    uint32_t va = 0, pitch = 0;
    uint64_t content_serial = 0;
    StagedCoverage coverage;
    uint64_t fence = 0;   /* passes once the staging copy is done */
    bool valid = false;
};
static PendingFlip s_pending_flip;

static bool pending_flip_overlaps(const void *addr, size_t bytes)
{
    if (!s_pending_flip.valid) return false;
    uintptr_t begin = (uintptr_t)addr, target = (uintptr_t)s_pending_flip.target;
    return begin < target + s_pending_flip.bytes && begin + bytes > target;
}

static bool async_flip_enabled()
{
    static const bool enabled = []() {
        const char *value = std::getenv("RECOMP_ASYNC_FLIP");
        return !value || std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

static Surface *surface_for_memory(const void *memory)
{
    for (auto &surface : surfaces)
        if (surface.memory == memory) return &surface;
    return nullptr;
}

/* The presented (front) surface is never CPU-diffed: the guest only reads it
 * back through a lock/fence, which takes the full-upload path. Maintaining its
 * source_snapshot in publish_staged_color therefore costs a second full-surface
 * memcpy every flip (staging -> snapshot -> guest RAM). RECOMP_PRESENT_SNAPSHOT=0
 * skips it, so the publish is one staging -> guest copy; a refresh, if one ever
 * happens, falls back to the full upload. Default on: a cloak/effect that
 * samples the front buffer regressed with it off, so keep the snapshot. */
static bool present_snapshot()
{
    static const bool enabled = []() {
        const char *value = std::getenv("RECOMP_PRESENT_SNAPSHOT");
        return !value || std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

/* Diagnostic: name the large textures that take the memcmp validation path, so
 * the hashing traffic can be attributed. RECOMP_HASHDBG=1. */
static bool hash_debug()
{
    static const bool enabled = []() {
        const char *value = std::getenv("RECOMP_HASHDBG");
        return value && std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

/* Diagnostic: name which path a scene-sized texture binding takes in get_texture
 * (render-target feedback / zero-copy surface view / guest-RAM fallback), for
 * the render-target-as-texture cases. RECOMP_CLOAKDBG=1. */
static bool cloak_debug()
{
    static const bool enabled = []() {
        const char *value = std::getenv("RECOMP_CLOAKDBG");
        return value && std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

/* Publish one colour surface from its staging texture into guest RAM, over the
 * coverage that was staged. Mirrors gpu_sync_impl's publish loop. Clears dirty
 * only when nothing was rendered into the surface after staging (`current`):
 * otherwise the GPU texture is newer than guest RAM and the live content must
 * still be published (and must not be refreshed from RAM). */
static void publish_staged_color(Surface &surface, gfx::Texture *staging,
                                 const StagedCoverage &coverage, bool current)
{
    gfx::Mapped mapped;
    if (!gctx->map(staging, gfx::MapMode::Read, mapped)) return;
    GpuTimer publish_timer(gpu_timing.sync_publish);
    GpuTimer color_timer(gpu_timing.color_publish);
    if (surface.bytes == 2) {
        publish_rgb565(surface, mapped, coverage, present_snapshot());
        gctx->unmap(staging);
        mark_target_aliases(&surface, surface.memory, (size_t)surface.pitch * surface.height);
        if (current) surface.dirty = false;
        return;
    }
    bool snapshot = present_snapshot() && prepare_surface_snapshot(surface, 4);
    bool initialize_snapshot = snapshot && !surface.snapshot_valid;
    const auto &region = coverage.written_region;
    size_t row_bytes = (size_t)surface.width * 4;
    uint32_t first_row = initialize_snapshot ? 0 : region.top;
    uint32_t last_row = initialize_snapshot ? surface.height : region.bottom;
    if (coverage.written_mask.empty() && region.left == 0 && region.right == surface.width &&
        mapped.row_pitch == row_bytes && surface.pitch == row_bytes) {
        const uint8_t *source = (const uint8_t *)mapped.data;
        size_t offset = (size_t)region.top * row_bytes;
        size_t bytes = (size_t)(region.bottom - region.top) * row_bytes;
        if (snapshot) {
            if (initialize_snapshot)
                std::memcpy(surface.source_snapshot.data(), source, row_bytes * surface.height);
            else
                std::memcpy(surface.source_snapshot.data() + offset, source + offset, bytes);
            source = surface.source_snapshot.data();
        }
        std::memcpy(surface.memory + offset, source + offset, bytes);
        gpu_timing.color_publish_bytes += bytes;
        gpu_timing.color_bulk_readbacks++;
    } else for (uint32_t row = first_row; row < last_row; row++) {
        const uint8_t *source = (const uint8_t *)mapped.data + (size_t)row * mapped.row_pitch;
        uint8_t *cached = snapshot ? surface.source_snapshot.data() + (size_t)row * row_bytes : nullptr;
        if (initialize_snapshot) std::memcpy(cached, source, row_bytes);
        for_each_written_span(coverage, row, [&](uint32_t first, uint32_t end) {
            size_t bytes = (size_t)(end - first) * 4;
            if (cached && !initialize_snapshot) std::memcpy(cached + first * 4, source + first * 4, bytes);
            std::memcpy(surface.memory + (size_t)row * surface.pitch + first * 4,
                        (cached ? cached : source) + first * 4, bytes);
            gpu_timing.color_publish_bytes += bytes;
        });
    }
    surface.snapshot_valid = snapshot;
    gctx->unmap(staging);
    mark_target_aliases(&surface, surface.memory, (size_t)surface.pitch * surface.height);
    if (current) surface.dirty = false;
}

/* Finish the deferred publish from the previous flip and return the guest VA
 * that is now displayable (0 if there was none). */
static uint32_t resolve_pending_flip()
{
    if (!s_pending_flip.valid) return 0;
    uint32_t va = s_pending_flip.va;
    Surface *surface = surface_for_memory(s_pending_flip.target);
    if (surface && s_pending_flip.fence) {
        while (!gctx->fence_passed(s_pending_flip.fence)) {
            xbox_Nv2aAcknowledgeHandshakes();
            SwitchToThread();
        }
        publish_staged_color(*surface, surface->staging.get(), s_pending_flip.coverage,
                             surface->content_serial == s_pending_flip.content_serial);
    }
    s_pending_flip.valid = false;
    return va;
}

static bool stage_flip(const void *presented, size_t bytes, uint32_t va, uint32_t pitch)
{
    Surface *surface = surface_for_memory(presented);
    if (!surface) return false;
    gfx::Texture *source = publish_source(*surface);
    if (surface->snapshot_valid) {
        const auto &region = surface->written_region;
        gctx->copy_region(surface->staging.get(), region.left, region.top, 0, source, &region);
    } else {
        gctx->copy(surface->staging.get(), source);
    }
    s_pending_flip.fence = gctx->fence();
    gctx->flush();
    s_pending_flip.target = presented;
    s_pending_flip.bytes = bytes;
    s_pending_flip.va = va;
    s_pending_flip.pitch = pitch;
    s_pending_flip.content_serial = surface->content_serial;
    s_pending_flip.coverage.written_region = surface->written_region;
    s_pending_flip.coverage.written_mask = surface->written_mask;
    s_pending_flip.coverage.width = surface->width;
    s_pending_flip.valid = true;
    return true;
}

/* What a flip does to the caches, whether the frame was published or not. */
static void apply_texture_replacements();

static void dlss_warm_up();

/* A stall: no flip for 700 ms, seen from a thread of its own. Each of the
 * program's threads (the pushbuffer thread that flips, the title's that feed
 * it, the audio's, the driver's) is stopped for a moment and its stack
 * walked, twice, 600 ms apart; threads with a frame in the program are
 * reported as module+offset (the program's against its .map): where a
 * pause mid-play was spent, without a debugger. Six stalls reported at
 * most. RECOMP_STALL_MS sets the time (0: off). Windows only. */
#ifdef _WIN32
static std::atomic<ULONGLONG> stall_last_flip{0};
static DWORD stall_flip_thread = 0;

static void stall_report_thread(DWORD id, unsigned sample, ULONGLONG stalled)
{
    HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE, id);
    if (!thread) return;
    DWORD64 frames[40];
    unsigned count = 0;
    if (SuspendThread(thread) == (DWORD)-1) { CloseHandle(thread); return; }
    CONTEXT regs = {};
    regs.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    if (GetThreadContext(thread, &regs)) {
        while (count < 40 && regs.Rip) {
            frames[count++] = regs.Rip;
            DWORD64 image = 0;
            PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(regs.Rip, &image, nullptr);
            if (!function) {   /* a leaf: the return address on top of the stack */
                if (!regs.Rsp) break;
                regs.Rip = *(DWORD64 *)regs.Rsp;
                regs.Rsp += 8;
            } else {
                void *handler = nullptr;
                DWORD64 establisher = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, regs.Rip, function, &regs, &handler, &establisher, nullptr);
            }
        }
    }
    ResumeThread(thread);
    HMODULE program = GetModuleHandleW(nullptr);
    unsigned ours = 0;
    char line[3072];
    int used = std::snprintf(line, sizeof line, "[STALL] %llu ms, sample %u, thread %lu%s:", (unsigned long long)stalled,
                             sample, (unsigned long)id, id == stall_flip_thread ? " (flips)" : "");
    for (unsigned i = 0; i < count && used < (int)sizeof line - 80; i++) {
        HMODULE module = nullptr;
        char name[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)frames[i], &module) && module) {
            GetModuleFileNameA(module, name, sizeof name);
        }
        if (module == program) ours++;
        const char *base = std::strrchr(name, '\\');
        base = base ? base + 1 : name;
        used += std::snprintf(line + used, sizeof line - used, " %s+0x%llX", base,
                              (unsigned long long)(frames[i] - (DWORD64)(uintptr_t)module));
    }
    CloseHandle(thread);
    /* More than the thread's start in the program, or the thread that flips. */
    if (ours >= 2 || id == stall_flip_thread) std::fprintf(stderr, "%s\n", line);
}

static void stall_report(unsigned sample, ULONGLONG stalled)
{
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return;
    DWORD process = GetCurrentProcessId(), self = GetCurrentThreadId();
    std::vector<DWORD> threads;
    THREADENTRY32 entry = {};
    entry.dwSize = sizeof entry;
    for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry))
        if (entry.th32OwnerProcessID == process && entry.th32ThreadID != self) threads.push_back(entry.th32ThreadID);
    CloseHandle(snapshot);
    for (DWORD id : threads) stall_report_thread(id, sample, stalled);
    std::fflush(stderr);
}

static void stall_watch()
{
    static ULONGLONG threshold = [] {
        const char *text = std::getenv("RECOMP_STALL_MS");
        return text && *text ? (ULONGLONG)std::atoi(text) : 700ull;
    }();
    stall_last_flip.store(GetTickCount64(), std::memory_order_relaxed);
    if (stall_flip_thread || !threshold) return;
    stall_flip_thread = GetCurrentThreadId();
    std::thread([] {
        unsigned stalls = 0;
        ULONGLONG reported_flip = 0;
        while (stalls < 6) {
            Sleep(100);
            ULONGLONG flip = stall_last_flip.load(std::memory_order_relaxed), now = GetTickCount64();
            if (flip == reported_flip || now - flip < threshold) continue;
            reported_flip = flip;
            stalls++;
            stall_report(1, now - flip);
            Sleep(600);
            if (stall_last_flip.load(std::memory_order_relaxed) == flip) stall_report(2, GetTickCount64() - flip);
            while (stall_last_flip.load(std::memory_order_relaxed) == flip) Sleep(50);
            std::fprintf(stderr, "[STALL] flipped again after %llu ms\n", (unsigned long long)(GetTickCount64() - flip));
            std::fflush(stderr);
        }
    }).detach();
}
#else
static void stall_watch() {}
#endif

/* DIAG, RECOMP_DRAW_LOG=1: F9 logs every draw of the next frame, in order
 * ([DRAW] lines: its first texture, blending, depth state). RECOMP_DRAW_LOG=<n> above 1 logs flip n too. */
static uint64_t texture_hash(const void *source, size_t bytes);
static int projection_register(const Nv2aGpuDraw &state);
static int draw_log_frame;   /* 1 while a frame is being logged */
extern "C" { volatile uint32_t g_nv2a_pb_ring_va; }   /* set by nv2a_pb_run */
static volatile LONG draw_log_asked;   /* nv2a_gpu_draw_log_ask */
static uint32_t draw_log_index;
static void draw_log_flip()
{
    static const char *value = std::getenv("RECOMP_DRAW_LOG");
    static const unsigned long at = value ? std::strtoul(value, nullptr, 10) : 0;   /* >1: that flip too */
    static unsigned long flips;
    static bool was_down;
    if (!value) return;
    flips++;
    if (draw_log_frame) {
        std::fprintf(stderr, "[DRAW] end of frame: %u draws\n", draw_log_index);
        draw_log_frame = 0;
    }
#ifdef _WIN32
    bool down = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
#else
    bool down = false;   /* a frame number, or nv2a_gpu_draw_log_ask */
#endif
    bool asked = InterlockedExchange(&draw_log_asked, 0) != 0;
    if ((down && !was_down) || asked || (at > 1 && flips == at)) {
        draw_log_frame = 1;
        draw_log_index = 0;
        std::fprintf(stderr, "[DRAW] frame begins\n");
    }
    was_down = down;
}

extern "C" void nv2a_gpu_draw_log_ask(void)
{
    InterlockedExchange(&draw_log_asked, 1);
}

extern "C" int nv2a_gpu_draw_log_next(void)
{
    return draw_log_frame ? (int)draw_log_index : -1;
}

static void draw_log(const Nv2aGpuDraw &state, uint32_t count)
{
    if (!draw_log_frame) return;
    const Nv2aGpuTexture &t0 = state.textures[0];
    uint64_t hash = 0;
    if (t0.source && !t0.disabled)
        for (const CachedTexture &texture : textures)
            if (texture.source == t0.source && texture.width == t0.width && texture.height == t0.height) {
                hash = texture_hash(texture.source_snapshot.data(), texture.source_snapshot.size());
                break;
            }
    std::fprintf(stderr,
                 "[DRAW] %4u tex0 %p %ux%u %02X %016llX blend %u %X/%X ztest %u func %X zwrite %u alpha %u %X/%u "
                 "cull %u stages %X %s count %u topo %u target %ux%u color %p depth %p fog %u %X gen %u final %08X %08X "
                 "offset %X at %08X clip %u,%u %ux%u\n",
                 draw_log_index++, (const void *)(t0.disabled ? nullptr : t0.source),
                 t0.width, t0.height, t0.format, (unsigned long long)hash, state.blend_enable, state.blend_source,
                 state.blend_destination, state.depth_enable, state.depth_function, state.depth_mask, state.alpha_enable,
                 state.alpha_function, state.alpha_reference, state.cull_enable, state.stage_program,
                 state.vertex_program ? "vp" : "ff", count, state.topology, state.width, state.height,
                 (const void *)state.color, (const void *)state.depth, state.fog_enable, state.fog_mode,
                 state.fog_gen_mode, state.combiners.final_input[0], state.combiners.final_input[1],
                 state.polygon_offset_enable, g_nv2a_pb_ring_va, state.clip_x, state.clip_y, state.clip_width, state.clip_height);
    /* A 3D draw's view: pixels a unit across at distance 1, the centre, and
     * depth (as a part of its range) at distances 1 and 100. */
    const int projection = projection_register(state);
    if (projection < 0 || projection + 4 > 192 || !state.vertex_constants) return;
    const float (*rows)[4] = state.vertex_constants + projection, *w = rows[3];
    const float forward = w[0] * w[0] + w[1] * w[1] + w[2] * w[2];
    if (!(forward > 1e-12f)) return;
    const float scale[3] = {state.vertex_program ? state.vertex_constants[58][0] : 1, state.vertex_program ? state.vertex_constants[58][1] : 1,
                            state.vertex_program ? state.vertex_constants[58][2] : 1};
    const float offset[3] = {state.vertex_program ? state.vertex_constants[59][0] : 0, state.vertex_program ? state.vertex_constants[59][1] : 0,
                             state.vertex_program ? state.vertex_constants[59][2] : 0};
    float centre[3], focal[2];
    for (int row = 0; row < 3; row++) centre[row] = (rows[row][0] * w[0] + rows[row][1] * w[1] + rows[row][2] * w[2]) / forward;
    for (int row = 0; row < 2; row++) {
        float sum = 0;
        for (int component = 0; component < 3; component++) {
            const float beside = rows[row][component] - centre[row] * w[component];
            sum += beside * beside;
        }
        focal[row] = std::sqrt(sum / forward) * scale[row];
    }
    const float most = state.depth_format == 1 ? 65535.0f : 16777215.0f;
    const float ahead = (rows[2][3] - centre[2] * w[3]) * scale[2], along = centre[2] * scale[2] + offset[2];
    std::fprintf(stderr, "[DRAW]      view %.1f x %.1f about %.1f %.1f, depth %.6f at 1, %.6f at 100, zmin/max %g %g\n", focal[0], focal[1],
                 centre[0] * scale[0] + offset[0], centre[1] * scale[1] + offset[1], (along + ahead) / most,
                 (along + ahead / 100) / most, state.depth_clip_min, state.depth_clip_max);
}

static void prepare_scene();
static void update_file_textures();

static void flip_bookkeeping()
{
    draw_log_flip();
    stall_watch();
    dlss_warm_up();
    apply_target_sizes();
    prepare_scene();
    apply_texture_replacements();
    update_file_textures();
    s_texture_validate_serial++;
    surface_frame_serial++;
    report_gpu_profile();
    for (auto &surface : surfaces)
        if (!surface.dirty) surface.needs_refresh = true;
    for (auto &surface : depth_surfaces)
        if (!surface.dirty) surface.needs_refresh = true;
}

/* Returns the guest VA the caller should display this flip. In the default
 * (synchronous) path that is the buffer just published; with RECOMP_ASYNC_FLIP
 * it is the previous frame's buffer, resolved without a GPU wait. */
static void write_depth_pgm(DepthSurface &surface, const char *path, bool wide);
static void taa_end_frame(const void *presented);

extern "C" uint32_t nv2a_gpu_flip(const void *presented, size_t bytes, uint32_t va, uint32_t pitch)
{
    { /* DIAG RECOMP_DEPTH_DUMP=<seconds>: save each 16-bit depth surface once, as a PGM */
        static int at = -2; static ULONGLONG start; static bool done;
        if (at == -2) { const char *e = std::getenv("RECOMP_DEPTH_DUMP"); at = e ? std::atoi(e) : -1; start = GetTickCount64(); }
        if (at >= 0 && !done && GetTickCount64() - start >= (ULONGLONG)at * 1000u) {
            done = true;
            int n = 0;
            for (auto &surface : depth_surfaces) {
                if (surface.format != 1) continue;
                char path[64]; std::snprintf(path, sizeof path, "depth_%d_%ux%u.pgm", n++, surface.width, surface.height);
                write_depth_pgm(surface, path, false);
            }
        }
    }
    taa_end_frame(presented);
    if (!presented) { nv2a_gpu_flush(); return va; }
    uint32_t show = va;
    if (async_flip_enabled()) {
        show = resolve_pending_flip();
        if (show) gpu_timing.async_resolved_flip++;
        else {
            gpu_timing.async_flip_syncs++;
            /* Nothing staged to show: the first frame, or a mid-frame guest
             * readback (cloak refraction blit) already consumed the staged
             * frame and has since published a half-drawn frame into guest RAM.
             * Publish this frame synchronously so the window never shows the
             * mid-frame state; the stage below resumes the pipeline. */
            gpu_sync_impl(true, presented, bytes);
            show = va;
        }
        stage_flip(presented, bytes, va, pitch);
    } else {
        gpu_sync_impl(true, presented, bytes);
    }
    flip_bookkeeping();
    return show;
}

/* ── Window presentation ──────────────────────────────────────────────────
 *
 * A flip reaches the window through a flip-model swap chain on the window
 * fb_present opened: drawn from the presented surface's own texture, scaled
 * into the window at the frame's shape. The other route -- publish the surface
 * to guest RAM, convert it on the CPU, StretchDIBits it -- waits for the GPU
 * and reads the frame back every flip, and pins the window to 640x480. It
 * stays for frames whose pixels have to be in guest RAM (the movie overlay,
 * captures), which come here as CPU pixels instead. */
/* Diagnostic: RECOMP_PRESENT_DUMP=<path.bmp> writes the surface shown on
 * screen, at its render resolution (before any scaling to the window), once
 * RECOMP_PRESENT_DUMP_SEC seconds (default 60) after the first present: for
 * comparing settings' output, which F11/F12 (the console's 640x480) cannot.
 * RECOMP_PRESENT_DUMP_WINDOW=1: the window's image instead, after scaling. */
static void present_dump(gfx::Texture *texture, bool window)
{
    static const char *path = std::getenv("RECOMP_PRESENT_DUMP");
    static const bool want_window = std::getenv("RECOMP_PRESENT_DUMP_WINDOW") &&
                                    std::atoi(std::getenv("RECOMP_PRESENT_DUMP_WINDOW")) != 0;
    static ULONGLONG first;
    static bool done;
    if (!path || !*path || done || !texture || window != want_window) return;
    if (!first) first = GetTickCount64();
    const char *seconds = std::getenv("RECOMP_PRESENT_DUMP_SEC");
    if (GetTickCount64() - first < (ULONGLONG)(seconds ? std::atoi(seconds) : 60) * 1000ull) return;
    done = true;
    const gfx::TextureDesc &desc = texture->desc();
    bool rgba = desc.format == gfx::Format::RGBA8 || desc.format == gfx::Format::RGBA8_SRGB;
    gfx::TextureDesc staging_desc;
    staging_desc.width = desc.width; staging_desc.height = desc.height;
    staging_desc.format = desc.format; staging_desc.usage = gfx::Staging;
    if (desc.samples != 1 || desc.type != gfx::TextureType::Flat) return;
    gfx::Ref<gfx::Texture> staging = gpu->create_texture(staging_desc);
    if (!staging) return;
    gctx->copy_region(staging.get(), 0, 0, 0, texture, nullptr);
    gfx::Mapped mapped;
    if (!gctx->map(staging.get(), gfx::MapMode::Read, mapped)) return;
    FILE *file = std::fopen(path, "wb");
    if (file) {
        uint32_t width = desc.width, height = desc.height, row = width * 3, padded = (row + 3) & ~3u;
        uint8_t header[54] = {'B', 'M'};
        uint32_t size = 54 + padded * height, offset = 54, info = 40, planes_bits = 1 | (24u << 16), image = padded * height;
        std::memcpy(header + 2, &size, 4); std::memcpy(header + 10, &offset, 4); std::memcpy(header + 14, &info, 4);
        std::memcpy(header + 18, &width, 4); std::memcpy(header + 22, &height, 4);
        std::memcpy(header + 26, &planes_bits, 4); std::memcpy(header + 34, &image, 4);
        std::fwrite(header, 1, 54, file);
        std::vector<uint8_t> line(padded, 0);
        for (uint32_t y = height; y-- > 0;) {
            const uint8_t *source = (const uint8_t *)mapped.data + (size_t)y * mapped.row_pitch;
            for (uint32_t x = 0; x < width; x++) {
                line[x * 3 + 0] = source[x * 4 + (rgba ? 2 : 0)];
                line[x * 3 + 1] = source[x * 4 + 1];
                line[x * 3 + 2] = source[x * 4 + (rgba ? 0 : 2)];
            }
            std::fwrite(line.data(), 1, padded, file);
        }
        std::fclose(file);
        std::fprintf(stderr, "[GPU] present dump: %ux%u (format %u) to %s\n", width, height,
                     (unsigned)desc.format, path);
    }
    gctx->unmap(staging.get());
}

static void dlss_recent_report();
static std::atomic<void (*)(const char *)> lost_handler{nullptr};

extern "C" void nv2a_gpu_set_lost_handler(void (*handler)(const char *why))
{
    lost_handler = handler;
}

extern "C" int nv2a_gpu_check_lost(void)
{
    static bool told;
    if (!gpu) return 0;
    /* DIAG RECOMP_GPU_LOSE=<seconds>: lose the device that long after the first check,
     * with a whole frame to be drawn on it before the next. */
    static const int lose_after = [] {
        const char *setting = std::getenv("RECOMP_GPU_LOSE");
        return setting ? std::atoi(setting) : 0;
    }();
    if (lose_after > 0) {
        static const ULONGLONG started = GetTickCount64();
        static bool done;
        if (!done && GetTickCount64() - started >= (ULONGLONG)lose_after * 1000) { done = true; gpu->lose(); return 0; }
    }
    if (!gpu->lost()) return 0;
    if (told) return 1;
    told = true;
    uint32_t code = gpu->lost_code();
    const char *what = code == 0x887A0006u ? "the graphics card stopped answering (hung)"
                     : code == 0x887A0007u ? "the graphics driver was reset"
                     : code == 0x887A0005u ? "the graphics device was removed"
                     : code == 0x887A0020u ? "an error inside the graphics driver" : "the graphics device was lost";
    char why[128];
    std::snprintf(why, sizeof why, "%s, code 0x%08X", what, code);
    std::fprintf(stderr, "[GPU] device lost at frame %llu: %s\n", (unsigned long long)surface_frame_serial, why);
    dlss_recent_report();
    std::fflush(stderr);
    if (auto handler = lost_handler.load()) handler(why);
    return 1;
}

struct Presenter {
    HWND window = nullptr;
    gfx::Ref<gfx::SwapChain> chain;
    UINT width = 0, height = 0;
    gfx::Ref<gfx::VertexInput> vertex;
    gfx::Ref<gfx::Shader> pixel;
    gfx::Ref<gfx::Sampler> sampler;
    gfx::Ref<gfx::Buffer> constants;
    gfx::Ref<gfx::Texture> pixels;
    UINT pixels_width = 0, pixels_height = 0;
    /* The overlay's (present_overlay). */
    gfx::Ref<gfx::VertexInput> overlay_vertex;
    gfx::Ref<gfx::Shader> overlay_pixel, backdrop_pixel;
    gfx::Ref<gfx::Texture> overlay_image;
    uint32_t overlay_serial = 0;
    bool overlay_failed = false;
    bool failed = false;
};
static Presenter presenter;

static bool presenter_failed(const char *what)
{
    std::fprintf(stderr, "[GPU] window presentation unavailable: %s%s\n", what, gpu && gpu->lost() ? " (device removed)" : "");
    dlss_recent_report();
    presenter = Presenter{};
    presenter.failed = true;
    return false;
}

static bool presenter_ready(HWND window)
{
    if (presenter.failed || !gpu) return false;
    if (presenter.chain && presenter.window == window) {
        RECT client = {};
        GetClientRect(window, &client);
        UINT width = (UINT)std::max<LONG>(client.right - client.left, 0);
        UINT height = (UINT)std::max<LONG>(client.bottom - client.top, 0);
        if (!width || !height) return false;   /* minimised: nothing to show */
        if (width != presenter.width || height != presenter.height) {
            if (!presenter.chain->resize(width, height)) return presenter_failed("resize");
            presenter.width = width; presenter.height = height;
        }
        return true;
    }
    RECT client = {};
    GetClientRect(window, &client);
    presenter.width = (UINT)std::max<LONG>(client.right - client.left, 1);
    presenter.height = (UINT)std::max<LONG>(client.bottom - client.top, 1);
    /* Swap chain: flip model, two buffers, tearing allowed when the system
     * has it (without it a window presented with no sync interval still
     * waits on the compositor, so "vsync off" was held to the refresh rate). */
    presenter.chain = gpu->create_swap_chain(window, presenter.width, presenter.height);
    if (!presenter.chain) return presenter_failed("swap chain");
    presenter.chain->set_maximum_latency(1);

    static const char source[] =
        "cbuffer PresentConstants:register(b0){float4 extent;float4 unused;};"
        "Texture2D<float4> image:register(t0);SamplerState smooth:register(s0);"
        "struct V{float4 position:SV_Position;float2 uv:TEXCOORD0;};"
        "V vs(uint id:SV_VertexID){V v;float2 t=float2((id<<1)&2,id&2);"
        "v.position=float4(t*float2(2,-2)+float2(-1,1),0,1);v.uv=t*extent.xy;return v;}"
        /* Larger than the window (1920p on a 1080p screen): each pixel the
         * average of its footprint, n x n bilinear taps across it, n the
         * texels it spans (at most 4). One tap there skipped rows and columns
         * in a beat pattern -- even stripes, and fine texture crawling as
         * "static" (issue #37). Smaller, one tap as before. */
        "float4 ps(V v):SV_Target{float w,h;image.GetDimensions(w,h);float2 span=extent.zw;"
        "float2 texels=span*float2(w,h);"
        "if(max(texels.x,texels.y)<=1.0)return float4(image.SampleLevel(smooth,v.uv,0).rgb,1);"
        "int2 n=clamp((int2)ceil(texels-0.01),1,4);float3 c=0;"
        "[loop]for(int y=0;y<n.y;y++)[loop]for(int x=0;x<n.x;x++)"
        "c+=image.SampleLevel(smooth,v.uv+((float2(x,y)+0.5)/float2(n)-0.5)*span,0).rgb;"
        "return float4(c/(float)(n.x*n.y),1);}";
    presenter.vertex = make_vertex_input(source, sizeof source - 1, "NV2A present", "vs");
    presenter.pixel = make_shader(gfx::Stage::Pixel, source, sizeof source - 1, "NV2A present", "ps");
    gfx::SamplerDesc sampler;
    sampler.min = sampler.mag = sampler.mip = gfx::Filter::Linear;
    presenter.sampler = gpu->create_sampler(sampler);
    gfx::BufferDesc constants;
    constants.bytes = 32; constants.usage = gfx::ConstantBuffer;
    presenter.constants = gpu->create_buffer(constants);
    if (!presenter.vertex || !presenter.pixel || !presenter.sampler || !presenter.constants)
        return presenter_failed("pipeline");
    presenter.window = window;
    std::fprintf(stderr, "[GPU] window presentation: swap chain %ux%u\n", presenter.width, presenter.height);
    return true;
}

/* ---- the graphics card kept awake ---------------------------------------
 *
 * A loading screen asks so little of the graphics card that it slows itself
 * down (255 MHz of 2565 after two seconds), and it takes a third of a second of
 * full work to speed up again: a level's first ten frames came at 30 a second.
 * For the time the title asks, each present has it work for some 6 ms more, on
 * nothing: a small target drawn over and over. How often follows from how long
 * the last present had to wait for it. */
static std::atomic<ULONGLONG> awake_until{0};

extern "C" void nv2a_gpu_keep_awake(uint32_t milliseconds)
{
    awake_until.store(milliseconds ? GetTickCount64() + milliseconds : 0);
}

static void keep_awake(double waited)
{
    static gfx::Ref<gfx::Texture> target;
    static gfx::Ref<gfx::Shader> pixel;
    static gfx::Ref<gfx::VertexInput> vertex;
    static bool failed;
    static float passes = 1.0f;
    if (failed || GetTickCount64() >= awake_until.load(std::memory_order_relaxed)) {
        if (target) target.reset();
        passes = 1.0f;
        return;
    }
    if (!pixel) {
        static const char source[] =
            "float4 vs(uint id:SV_VertexID):SV_Position{float2 t=float2((id<<1)&2,id&2);return float4(t*float2(2,-2)+float2(-1,1),0,1);}"
            "float4 ps(float4 p:SV_Position):SV_Target{float4 v=p*0.001;"
            "[loop]for(int i=0;i<64;i++)v=frac(sin(v.yzwx*12.9898+v)*43758.5453);return v;}";
        pixel = make_shader(gfx::Stage::Pixel, source, sizeof source - 1, "NV2A awake", "ps");
        vertex = make_vertex_input(source, sizeof source - 1, "NV2A awake", "vs");
        if (!pixel || !vertex) { failed = true; return; }
    }
    if (!target) {
        gfx::TextureDesc description;
        description.width = description.height = 512;
        description.format = gfx::Format::BGRA8;
        description.usage = gfx::RenderTarget | gfx::Sampled;
        target = gpu->create_texture(description);
        if (!target) { failed = true; return; }
    }
    passes = std::clamp(waited < 0.004 ? passes * 1.5f : waited > 0.008 ? passes * 0.6f : passes, 1.0f, 200.0f);
    gctx->set_targets(target.get(), nullptr);
    gctx->set_blend(gfx::BlendDesc{});
    gctx->set_depth(gfx::DepthDesc{}, 0);
    gctx->set_input(vertex.get());
    gctx->set_topology(gfx::Topology::Triangles);
    gctx->set_shader(gfx::Stage::Geometry, nullptr);
    gctx->set_shader(gfx::Stage::Pixel, pixel.get());
    gfx::RasterDesc raster;
    raster.depth_clip = false;
    gctx->set_raster(raster);
    gctx->set_viewport({0, 0, 512, 512, 0, 1});
    gctx->set_scissor({0, 0, 512, 512});
    for (int pass = 0; pass < (int)passes; pass++) gctx->draw(3, 0);
    gctx->set_targets(nullptr, nullptr);
}

/* The shape of the last frame shown, width over height (0 before one). */
static volatile float presented_aspect;

extern "C" float nv2a_gpu_presented_aspect(void)
{
    return presented_aspect;
}

/* ---- the overlay --------------------------------------------------------
 *
 * Triangles of the host's own (a game's weapon wheel) over the frame, drawn at
 * the window's resolution after everything the title and the upscalers did.
 * One image for all of them, set once; the triangles are given again each
 * frame they are wanted and go by themselves soon after. Nothing is made
 * until the first call, which may be for none: then the first ones shown do
 * not wait for a shader. Any thread may set them. */
struct OverlayVertex {
    float x, y;        /* from the picture's middle, right and down, in its heights */
    float u, v;        /* across the image, 0 to 1 */
    float color[4];    /* red, green, blue, alpha: multiplies the image */
};
static_assert(sizeof(OverlayVertex) == 32, "nv2a_gpu_overlay's eight floats a vertex");
static std::mutex overlay_lock;
static std::vector<OverlayVertex> overlay_vertices;   /* under overlay_lock, with the rest */
static ULONGLONG overlay_until;
static float overlay_backdrop;
static bool overlay_wanted;
static std::vector<uint32_t> overlay_pixels;
static uint32_t overlay_width, overlay_height, overlay_pixels_serial;

extern "C" void nv2a_gpu_overlay_image(const uint32_t *bgra, uint32_t width, uint32_t height)
{
    std::lock_guard<std::mutex> hold(overlay_lock);
    overlay_pixels.assign(bgra, bgra + (size_t)width * height);
    overlay_width = width; overlay_height = height;
    overlay_pixels_serial++;
}

/* `count` vertices of eight floats (OverlayVertex), three a triangle, shown for
 * `milliseconds` or until the next call; none: the overlay goes. `backdrop`,
 * 0 to 1, is how far the frame behind them is blurred, greyed and darkened. */
extern "C" void nv2a_gpu_overlay(const float *vertices, uint32_t count, uint32_t milliseconds, float backdrop)
{
    std::lock_guard<std::mutex> hold(overlay_lock);
    count -= count % 3;
    overlay_vertices.resize(count);
    if (count) std::memcpy(overlay_vertices.data(), vertices, count * sizeof(OverlayVertex));
    overlay_until = GetTickCount64() + milliseconds;
    overlay_backdrop = std::min(std::max(backdrop, 0.0f), 1.0f);
    overlay_wanted = true;
}

/* The overlay's shaders and image, and whether there is one to draw; how far
 * the frame is to be blurred for it. A failure leaves it out, never the frame. */
static bool overlay_ready(float *backdrop)
{
    std::lock_guard<std::mutex> hold(overlay_lock);
    *backdrop = 0;
    if (!overlay_wanted || overlay_pixels.empty() || presenter.overlay_failed) return false;
    if (!presenter.overlay_vertex) {
        static const char source[] =
            "cbuffer OverlayConstants:register(b0){float4 scale;};"
            "Texture2D<float4> image:register(t0);SamplerState smooth:register(s0);"
            "struct A{float2 position:POSITION;float2 uv:TEXCOORD0;float4 color:COLOR0;};"
            "struct V{float4 position:SV_Position;float2 uv:TEXCOORD0;float4 color:COLOR0;};"
            "V vs(A a){V v;v.position=float4(a.position*scale.xy,0,1);v.uv=a.uv;v.color=a.color;return v;}"
            "float4 ps(V v):SV_Target{return image.SampleLevel(smooth,v.uv,0)*v.color;}";
        static const gfx::VertexAttribute attributes[] = {
            {"POSITION", 0, 0, 2}, {"TEXCOORD", 0, 8, 2}, {"COLOR", 0, 16, 4}};
        presenter.overlay_vertex = make_vertex_input(source, sizeof source - 1, "NV2A overlay", "vs",
                                                     D3DCOMPILE_OPTIMIZATION_LEVEL3, attributes, 3, sizeof(OverlayVertex));
        presenter.overlay_pixel = make_shader(gfx::Stage::Pixel, source, sizeof source - 1, "NV2A overlay", "ps");
        /* The frame as `ps` above draws it, but the average of a disc round
         * each pixel (48 bilinear taps on a spiral, the middle ones weighing
         * more); without it the frame is just left sharp. */
        static const char blurred[] =
            "cbuffer PresentConstants:register(b0){float4 extent;float4 backdrop;};"   /* .x how far, .y the aspect */
            "Texture2D<float4> image:register(t0);SamplerState smooth:register(s0);"
            "struct V{float4 position:SV_Position;float2 uv:TEXCOORD0;};"
            "float4 ps(V v):SV_Target{float3 c=0;float total=0;"
            "float2 reach=0.013*backdrop.x*extent.xy*float2(1/backdrop.y,1),last=extent.xy-0.5*extent.zw;"
            "[loop]for(int i=0;i<48;i++){float r=sqrt((i+0.5)/48),a=i*2.3999632,w=exp(-1.8*r*r);"
            "c+=w*image.SampleLevel(smooth,clamp(v.uv+float2(cos(a),sin(a))*r*reach,0,last),0).rgb;total+=w;}"
            "c/=total;c=lerp(c,dot(c,float3(0.30,0.59,0.11)),0.55*backdrop.x);"
            "return float4(c*(1-0.25*backdrop.x),1);}";
        presenter.backdrop_pixel = make_shader(gfx::Stage::Pixel, blurred, sizeof blurred - 1, "NV2A overlay backdrop", "ps");
    }
    if (presenter.overlay_vertex && presenter.overlay_pixel && presenter.overlay_serial != overlay_pixels_serial) {
        gfx::TextureDesc desc;
        desc.width = overlay_width; desc.height = overlay_height;
        desc.format = gfx::Format::BGRA8; desc.usage = gfx::Sampled | gfx::Immutable;
        gfx::SubresourceData data = {overlay_pixels.data(), overlay_width * 4, overlay_width * overlay_height * 4};
        presenter.overlay_image = gpu->create_texture(desc, &data);
        presenter.overlay_serial = overlay_pixels_serial;
    }
    if (!presenter.overlay_vertex || !presenter.overlay_pixel || !presenter.overlay_image) {
        std::fprintf(stderr, "[GPU] overlay unavailable\n");
        presenter.overlay_failed = true;
        return false;
    }
    if (overlay_vertices.empty()) return false;
    if (GetTickCount64() >= overlay_until) { overlay_vertices.clear(); return false; }
    if (presenter.backdrop_pixel) *backdrop = overlay_backdrop;
    return true;
}

/* Over the picture just drawn: the target, viewport, depth, raster and sampler
 * are present_view's. */
static void present_overlay(float aspect)
{
    std::lock_guard<std::mutex> hold(overlay_lock);
    if (overlay_vertices.empty()) return;
    uint32_t bytes = (uint32_t)(overlay_vertices.size() * sizeof(OverlayVertex));
    gfx::Upload vertices = gctx->upload(gfx::UploadKind::Vertices, bytes, 16);
    if (!vertices) return;
    std::memcpy(vertices.cpu, overlay_vertices.data(), bytes);
    const float scale[4] = {2.0f / aspect, -2.0f, 0, 0};
    gfx::Upload constants = gctx->upload(gfx::UploadKind::Constants, sizeof scale, 256);
    if (!constants) return;
    std::memcpy(constants.cpu, scale, sizeof scale);
    gfx::BlendDesc blend;
    blend.enable = true;
    blend.source = gfx::Blend::SrcAlpha; blend.destination = gfx::Blend::InvSrcAlpha;
    blend.source_alpha = gfx::Blend::Zero; blend.destination_alpha = gfx::Blend::One;
    gctx->set_blend(blend);
    gctx->set_input(presenter.overlay_vertex.get());
    gctx->set_shader(gfx::Stage::Pixel, presenter.overlay_pixel.get());
    gctx->set_constants(gfx::VertexStage | gfx::PixelStage, 0, constants);
    gfx::Texture *image = presenter.overlay_image.get();
    gctx->set_textures(0, 1, &image);
    gctx->set_geometry(vertices, sizeof(OverlayVertex), UINT32_MAX);
    gctx->draw((uint32_t)overlay_vertices.size(), 0);
}

/* Draw `image` (its top-left u x v) letterboxed at `aspect`, then present. */
static bool present_view(gfx::Texture *image, float u, float v, float aspect, int interval)
{
    gfx::Texture *target = presenter.chain->back_buffer();
    const float black[4] = {0, 0, 0, 1};
    gctx->clear_color(target, black);
    float width = (float)presenter.width, height = (float)presenter.height;
    float shown_width = width, shown_height = width / aspect;
    presented_aspect = aspect;
    if (shown_height > height) { shown_height = height; shown_width = height * aspect; }
    /* The shown part's size, and the step one window pixel takes across it. */
    float backdrop;
    const bool overlay = overlay_ready(&backdrop);
    const float extent[8] = {u, v, u / shown_width, v / shown_height, backdrop, shown_width / shown_height, 0, 0};
    gctx->update(presenter.constants.get(), extent, sizeof extent);
    gctx->set_targets(target, nullptr);
    gctx->set_blend(gfx::BlendDesc{});
    gctx->set_depth(gfx::DepthDesc{}, 0);
    gctx->set_input(presenter.vertex.get());
    gctx->set_topology(gfx::Topology::Triangles);
    gctx->set_shader(gfx::Stage::Geometry, nullptr);
    gctx->set_shader(gfx::Stage::Pixel, (backdrop > 0 ? presenter.backdrop_pixel : presenter.pixel).get());
    gctx->set_constants(gfx::VertexStage | gfx::PixelStage, 0, presenter.constants.get());
    present_dump(image, false);
    gctx->set_textures(0, 1, &image);
    gfx::Sampler *sampler = presenter.sampler.get();
    gctx->set_samplers(0, 1, &sampler);
    gfx::RasterDesc raster;
    raster.depth_clip = false;
    gctx->set_raster(raster);
    gctx->set_viewport({(width - shown_width) * 0.5f, (height - shown_height) * 0.5f, shown_width, shown_height, 0.0f, 1.0f});
    gctx->draw(3, 0);
    if (overlay) present_overlay(shown_width / shown_height);
    present_dump(target, true);
    /* The next draw binds its own state; the surface just sampled may be its
     * render target. */
    gfx::Texture *none = nullptr;
    gctx->set_textures(0, 1, &none);
    gctx->set_targets(nullptr, nullptr);
    static double waited;
    keep_awake(waited);
    GpuTimer present_timer(gpu_timing.present);
    auto started = std::chrono::steady_clock::now();
    if (!presenter.chain->present(interval > 0 ? interval : 0)) return presenter_failed("present");
    waited = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    return true;
}

extern "C" int nv2a_gpu_present_surface(void *window, const void *presented, uint32_t pitch, uint32_t rows,
                                        uint32_t aspect_w, uint32_t aspect_h, int interval)
{
    if (!window || !presented || !aspect_w || !aspect_h) return 0;
    taa_end_frame(presented);
    Surface *shown = nullptr;
    for (auto &surface : surfaces)
        if (surface.memory == presented && surface.pitch == pitch && surface.texture &&
                (!shown || surface.last_used > shown->last_used))
            shown = &surface;
    if (!shown) {
        static unsigned misses;
        if (misses++ < 4) {
            std::fprintf(stderr, "[GPU] present: no surface at %p pitch %u; surfaces:", presented, pitch);
            for (auto &surface : surfaces)
                std::fprintf(stderr, " %p/%u/%ux%u", (void *)surface.memory, surface.pitch, surface.width, surface.height);
            std::fprintf(stderr, "\n");
        }
        return 0;
    }
    if (!presenter_ready((HWND)window)) return 0;
    /* Written by the CPU since the GPU last drew it (a loading screen): take
     * guest RAM's copy first, as a texture use would. */
    refresh_surface(*shown);
    resolve_color(*shown);
    uint32_t height = rows && rows < shown->height ? rows : shown->height;
    /* A widescreen target is wider than the title's aspect by its own shape. */
    float aspect = (float)aspect_w / (float)aspect_h *
                   ((float)shown->texture_width / (float)shown->width) / ((float)shown->texture_height / (float)shown->height);
    if (!present_view(shown->texture.get(), 1.0f, (float)height / (float)shown->height, aspect, interval))
        return 0;
    /* RECOMP_ASYNC_FLIP staged an earlier frame for the guest-RAM route;
     * resolving it now would show that old frame on the next such flip. */
    s_pending_flip.valid = false;
    flip_bookkeeping();
    return 1;
}

extern "C" int nv2a_gpu_present_pixels(void *window, const uint32_t *pixels, uint32_t width, uint32_t height,
                                       int interval)
{
    if (!window || !pixels || !width || !height || !presenter_ready((HWND)window)) return 0;
    if (!presenter.pixels || presenter.pixels_width != width || presenter.pixels_height != height) {
        gfx::TextureDesc description;
        description.width = width; description.height = height;
        description.format = gfx::Format::BGRA8;
        description.usage = gfx::Sampled | gfx::Dynamic;
        presenter.pixels = gpu->create_texture(description);
        if (!presenter.pixels) return presenter_failed("frame texture");
        presenter.pixels_width = width; presenter.pixels_height = height;
    }
    gfx::Mapped mapped;
    if (!gctx->map(presenter.pixels.get(), gfx::MapMode::Discard, mapped)) return 0;
    for (uint32_t y = 0; y < height; y++)
        std::memcpy((uint8_t *)mapped.data + (size_t)y * mapped.row_pitch, pixels + (size_t)y * width, (size_t)width * 4);
    gctx->unmap(presenter.pixels.get());
    return present_view(presenter.pixels.get(), 1.0f, 1.0f, (float)width / (float)height, interval) ? 1 : 0;
}

/* A GPU-engine blit wrote guest RAM a cached surface mirrors. Refresh only the
 * surfaces that overlap those bytes from guest RAM; never bump the global
 * texture-validation serial, which would re-upload GPU-only textures (UI). */
extern "C" void nv2a_gpu_surface_modified(const void *addr, size_t bytes)
{
    uintptr_t begin = (uintptr_t)addr, end = begin + bytes;
    for (auto &surface : surfaces) {
        uintptr_t surface_begin = (uintptr_t)surface.memory;
        uintptr_t surface_end = surface_begin + (size_t)surface.pitch * surface.height;
        if (begin < surface_end && end > surface_begin) surface.needs_refresh = true;
    }
    for (auto &texture : textures) {
        uintptr_t texture_begin = (uintptr_t)texture.source;
        uintptr_t texture_end = texture_begin + texture.source_snapshot.size();
        if (begin < texture_end && end > texture_begin) texture.force_validate = true;
    }
}

extern "C" void nv2a_gpu_invalidate(void)
{
    nv2a_gpu_sync();
    surfaces.clear();
    depth_surfaces.clear();
}

static bool matches_depth_target(const DepthSurface &surface, const Nv2aGpuDraw &state, TargetExtent extent)
{
    UINT texture_width, texture_height;
    depth_texture_size(state.depth, extent.width, extent.height, texture_width, texture_height);
    return surface.memory == state.depth && surface.width == extent.width &&
        surface.height == extent.height && surface.pitch == state.depth_pitch && surface.format == state.depth_format &&
        surface.texture_width == texture_width && surface.texture_height == texture_height;
}

static TargetExtent reusable_target_extent(const Nv2aGpuDraw &state)
{
    static const bool enabled = []() {
        const char *value = std::getenv("RECOMP_NV2A_COMPATIBLE_TARGETS");
        return !value || std::strcmp(value, "0") != 0;
    }();
    TargetExtent chosen = {state.width, state.height};
    if (!enabled) return chosen;
    uint64_t area = 0;
    bool needs_depth = state.depth_enable || state.stencil_enable;
    // Keep a covering owner even when an exact smaller alias is already cached.
    auto consider = [&](uint32_t width, uint32_t height) {
        if (width < state.width || height < state.height || (uint64_t)width * height <= area) return;
        TargetExtent candidate = {width, height};
        if (needs_depth && state.color && std::none_of(depth_surfaces.begin(), depth_surfaces.end(),
            [&](const DepthSurface &surface) { return matches_depth_target(surface, state, candidate); })) return;
        chosen = candidate;
        area = (uint64_t)width * height;
    };
    if (state.color) {
        for (const auto &surface : surfaces)
            if (surface.memory == state.color && surface.pitch == state.pitch && surface.bytes == state.bytes_per_pixel)
                consider(surface.width, surface.height);
    } else if (needs_depth) {
        for (const auto &surface : depth_surfaces)
            if (surface.memory == state.depth && surface.pitch == state.depth_pitch && surface.format == state.depth_format)
                consider(surface.width, surface.height);
    }
    if (chosen.width != state.width || chosen.height != state.height)
        gpu_timing.compatible_target_views++;
    return chosen;
}

template<typename Target>
static bool overlaps_draw_target(const Target &surface, const Nv2aGpuDraw &state)
{
    uintptr_t begin = (uintptr_t)surface.memory, end = begin + (size_t)surface.pitch * surface.height;
    uintptr_t color_begin = (uintptr_t)state.color, color_end = color_begin + (size_t)state.pitch * state.height;
    if (state.color && begin < color_end && end > color_begin) return true;
    if (state.depth && (state.depth_enable || state.stencil_enable)) {
        uintptr_t depth_begin = (uintptr_t)state.depth, depth_end = depth_begin + (size_t)state.depth_pitch * state.height;
        if (begin < depth_end && end > depth_begin) return true;
    }
    return false;
}

static void prepare_target_cache(const Nv2aGpuDraw &state, TargetExtent extent = {})
{
    if (!extent.width) extent = {state.width, state.height};
    auto color_conflict = [&](const Surface &surface) {
        return surface.dirty && !matches_color_target(surface, state, extent) && overlaps_draw_target(surface, state);
    };
    auto depth_conflict = [&](const DepthSurface &surface) {
        return surface.dirty && !matches_depth_target(surface, state, extent) && overlaps_draw_target(surface, state);
    };
    bool new_color = state.color && std::none_of(surfaces.begin(), surfaces.end(),
        [&](const Surface &surface) { return matches_color_target(surface, state, extent); });
    bool new_depth = (state.depth_enable || state.stencil_enable) &&
        std::none_of(depth_surfaces.begin(), depth_surfaces.end(),
            [&](const DepthSurface &surface) { return matches_depth_target(surface, state, extent); });
    bool layout_conflict = std::any_of(surfaces.begin(), surfaces.end(), color_conflict) ||
        std::any_of(depth_surfaces.begin(), depth_surfaces.end(), depth_conflict);
    if (!layout_conflict &&
        !(new_color && surfaces.size() >= 64) && !(new_depth && depth_surfaces.size() >= 64)) return;
    if (layout_conflict) gpu_timing.target_layout_syncs++;
    nv2a_gpu_sync();
    size_t old_count = surfaces.size() + depth_surfaces.size();
    if (new_color && surfaces.size() >= 64) {
        auto oldest = std::min_element(surfaces.begin(), surfaces.end(),
            [](const Surface &left, const Surface &right) { return left.last_used < right.last_used; });
        surfaces.erase(oldest);
    }
    if (new_depth && depth_surfaces.size() >= 64) {
        auto oldest = std::min_element(depth_surfaces.begin(), depth_surfaces.end(),
            [](const DepthSurface &left, const DepthSurface &right) { return left.last_used < right.last_used; });
        depth_surfaces.erase(oldest);
    }
    gpu_timing.target_evictions += old_count - surfaces.size() - depth_surfaces.size();
}

static bool clear_target_rectangle(const Nv2aGpuDraw &state, Surface *surface, DepthSurface *depth,
                                   bool clear_depth, bool clear_stencil, uint32_t color, uint32_t depth_value);

/* The shadow map near the player (enhanced shadows). The title's one map
 * covers all its shadows reach, so even four times its size a texel is about a
 * centimetre: ten pixels across where the player looks down at the ground at
 * 4K. What is drawn into it is drawn again here, only the part kNearAcross
 * units wide round the player and so some four times finer, and the compare
 * reads this where it reaches (soft_shadow, nv2a_gpu_shader.h).
 * Where the player is in the map comes from the level's draws, which have
 * both the camera and the light: from the frame before, as the map is drawn
 * first. That is a little behind while the view turns (the light turns with
 * it), which the width allows for; both maps put a shadow in the same place.
 * In split screen each view has its own turn (pass).
 * RECOMP_SHADOW_FINE=0: neither this nor the soft edges, 1: only those. */
static constexpr uint32_t kNearShadowSize = 4096;
static constexpr float kNearAcross = 12.0f, kNearAhead = 3.0f;   /* world units; ahead: of the camera */

static struct {
    gfx::Ref<gfx::Texture> texture;
    gfx::Ref<gfx::Texture> of;   /* the shadow map it goes with, */
    uint64_t drawn;              /* and that one's DepthSurface::drawn it has everything of */
    float part[4];               /* its middle in the map, how many times finer it is spread */
    bool valid, failed;
    uint32_t pass;               /* the map's how-manieth this frame */
    uint64_t frame;
    struct { float part[4]; uint64_t frame; } places[4];
} near_shadow;

static int fine_shadows()
{
    static const int level = [] {
        const char *value = std::getenv("RECOMP_SHADOW_FINE");
        return value && *value ? std::atoi(value) : 2;
    }();
    return level;
}

/* A shadow map was cleared: the near one starts with it. */
static void near_shadow_begin(const DepthSurface &depth, float cleared)
{
    if (!depth.exact || depth.texture_width != depth.texture_height || fine_shadows() < 2) return;
    near_shadow.pass = near_shadow.frame == surface_frame_serial ? near_shadow.pass + 1 : 0;
    near_shadow.frame = surface_frame_serial;
    near_shadow.valid = false;
    const auto &place = near_shadow.places[near_shadow.pass & 3];
    if (near_shadow.failed || !place.frame || place.frame + 8 < surface_frame_serial ||
            place.part[2] * kNearShadowSize < 1.3f * depth.texture_width) return;
    if (!near_shadow.texture) {
        gfx::TextureDesc description;
        description.width = description.height = kNearShadowSize;
        description.format = gfx::Format::D32F;   /* as an exact map's, so the same pipelines draw it */
        description.usage = gfx::DepthStencil | gfx::Sampled;
        near_shadow.texture = gpu->create_texture(description);
        if (!near_shadow.texture) {
            std::fprintf(stderr, "[GPU] near shadow map unavailable\n");
            near_shadow.failed = true;
            return;
        }
        std::fprintf(stderr, "[GPU] near shadow map: %ux%u, %.1f times finer than the %ux%u one\n", kNearShadowSize, kNearShadowSize,
                     place.part[2] * kNearShadowSize / depth.texture_width, depth.texture_width, depth.texture_height);
    }
    std::memcpy(near_shadow.part, place.part, sizeof near_shadow.part);
    near_shadow.of = depth.texture;
    near_shadow.drawn = depth.drawn;
    near_shadow.valid = true;
    gctx->clear_depth(near_shadow.texture.get(), gfx::ClearDepth, cleared, 0);
}

/* A level draw's rows (level_screen_rows) and its light: where the player is
 * in this pass's map, for the next frame's. */
static void near_shadow_place(const float (*rows)[4], const float light[4])
{
    auto &place = near_shadow.places[near_shadow.pass & 3];
    if (place.frame == surface_frame_serial) return;
    float at[3];
    for (int row = 0; row < 3; row++) at[row] = rows[row][2] * kNearAhead + rows[row][3];
    float spread = std::max(light[2], light[3]);
    if (!(at[2] > 1) || !(spread > 0)) return;
    float x = at[0] / at[2], y = at[1] / at[2], finer = std::min(at[2] / (kNearAcross * spread), 16.0f);
    if (!(x > -0.5f && x < 1.5f && y > -0.5f && y < 1.5f && finer > 0)) return;
    place.part[0] = x; place.part[1] = y; place.part[2] = finer;
    place.frame = surface_frame_serial;
}

extern "C" int nv2a_gpu_clear(const Nv2aGpuDraw *state, uint32_t flags, uint32_t color, uint32_t depth_value)
{
    if (draw_log_frame)
        std::fprintf(stderr, "[DRAW] clear %X to %08X, depth %X, color %p depth %p\n", flags, color, depth_value,
                     (const void *)state->color, (const void *)state->depth);
    if (!state) {
        std::fprintf(stderr, "[GPU] native clear has no surface state\n");
        return -1;
    }
    bool clear_color = (flags & 0xF0u) != 0;
    bool clear_depth = (flags & 1u) != 0;
    bool clear_stencil = (flags & 2u) != 0 && state->depth_format == 2;
    uint32_t depth_bytes = state->depth_format == 1 ? 2u : 4u;
    auto cpu_path = []() { gpu_timing.clear_fallbacks++; return 0; };
    if ((flags & ~0xF3u) || !state->width || !state->height || state->width > 4096 || state->height > 4096 ||
        state->clip_x > state->width || state->clip_y > state->height ||
        state->clip_width > state->width - state->clip_x || state->clip_height > state->height - state->clip_y)
        return cpu_path();
    if (clear_color && ((flags & 0xF0u) != 0xF0u || !state->color ||
        (state->bytes_per_pixel != 4 && state->bytes_per_pixel != 2) ||
        state->pitch < state->width * state->bytes_per_pixel)) return cpu_path();
    if ((flags & 3u) && (!state->depth || (state->depth_format != 1 && state->depth_format != 2) ||
        (state->control0 & 0x1000u) || state->depth_pitch < state->width * depth_bytes)) return cpu_path();
    // Arbitrary Z24 integers need a bit-exact CPU clear, not a floating-point clear value.
    if (clear_depth && state->depth_format == 2 && (depth_value >> 8) != 0 && (depth_value >> 8) != 0xFFFFFFu)
        return cpu_path();
    if (!clear_color && !clear_depth && !clear_stencil) return 1;
    if (clear_color && (clear_depth || clear_stencil)) {
        uintptr_t color_begin = (uintptr_t)state->color, depth_begin = (uintptr_t)state->depth;
        if (color_begin < depth_begin + (size_t)state->depth_pitch * state->height &&
            depth_begin < color_begin + (size_t)state->pitch * state->height) return cpu_path();
    }
    if (!nv2a_gpu_available()) return -1;
    Nv2aGpuDraw targets = *state;
    if (!clear_color) targets.color = nullptr;
    targets.depth_enable = clear_depth || clear_stencil;
    targets.stencil_enable = clear_stencil;
    if (!targets.depth_enable) targets.depth = nullptr;
    TargetExtent extent = reusable_target_extent(targets);
    bool partial = extent.width != state->width || extent.height != state->height ||
        state->clip_x || state->clip_y || state->clip_width != state->width || state->clip_height != state->height;
    prepare_target_cache(targets, extent);
    Surface *surface = clear_color ? get_surface(targets, partial, extent) : nullptr;
    if (clear_color && !surface) return -1;
    bool preserve_depth = state->depth_format == 2 && !(clear_depth && clear_stencil);
    DepthSurface *depth = targets.depth_enable ? get_depth(targets, preserve_depth || partial, extent) : nullptr;
    if (targets.depth_enable && !depth) return -1;
    static const bool known_clears = []() {
        const char *value = std::getenv("RECOMP_NV2A_KNOWN_CLEARS");
        return !value || std::strcmp(value, "0") != 0;
    }();
    gfx::Box region = {state->clip_x, state->clip_y, 0,
                       state->clip_x + state->clip_width, state->clip_y + state->clip_height, 1};
    if (partial) {
        if (!clear_target_rectangle(*state, surface, depth, clear_depth, clear_stencil, color, depth_value)) return -1;
        gpu_timing.partial_target_clears++;
    } else if (surface) {
        const float rgba[] = {(float)((color >> 16) & 255u) / 255.0f, (float)((color >> 8) & 255u) / 255.0f,
                              (float)(color & 255u) / 255.0f, (float)(color >> 24) / 255.0f};
        gctx->clear_color(surface->texture.get(), rgba);
        if (surface->ms_texture) {
            gctx->clear_color(surface->ms_texture.get(), rgba);
            surface->ms_newer = surface->ms_stale = false;
        }
    }
    if (depth && !partial) {
        uint32_t clear_flags = (clear_depth ? gfx::ClearDepth : 0u) | (clear_stencil ? gfx::ClearStencil : 0u);
        /* ZSTENCIL_CLEAR_VALUE holds Z16 in its low 16 bits and Z24 above the
         * stencil byte (as xemu reads it). Shifting Z16 too turned Turok's
         * 0xFFFF "far" shadow-map clear into 0x00FF, shadowing everything. */
        float normalized = state->depth_format == 1 ? (float)(depth_value & 65535u) / 65535.0f :
            (float)(depth_value >> 8) / 16777215.0f;
        gctx->clear_depth(depth->texture.get(), clear_flags, normalized, (uint8_t)depth_value);
        if (clear_depth && !surface) near_shadow_begin(*depth, normalized);
        if (depth->ms_texture) {
            /* Both, if both parts were cleared; else the twin is behind. */
            bool whole = (clear_depth && clear_stencil) || depth->format == 1;
            resolve_depth(*depth);
            gctx->clear_depth(depth->texture.get(), clear_flags, normalized, (uint8_t)depth_value);
            if (whole) {
                gctx->clear_depth(depth->ms_texture.get(), clear_flags, normalized, (uint8_t)depth_value);
                depth->ms_newer = depth->ms_stale = false;
            }
            else depth->ms_stale = true;
        }
    }
    if (surface) {
        mark_written_region(*surface, region);
        if (known_clears && !partial) {
            surface->clear_value = surface->bytes == 2 ? pack_rgb565(color) : color;
            surface->clear_value_valid = true;
        }
    }
    if (depth) {
        bool known = known_clears && !partial && (depth->format == 1 ? clear_depth :
            (clear_depth && clear_stencil) || depth->clear_value_valid);
        uint32_t value = depth->format == 1 ? depth_value & 65535u :
            (clear_depth ? depth_value & 0xFFFFFF00u : depth->clear_value & 0xFFFFFF00u) |
            (clear_stencil ? depth_value & 255u : depth->clear_value & 255u);
        mark_written_region(*depth, region);
        depth->clear_value = value;
        depth->clear_value_valid = known;
    }
    pending_draws = true;
    gpu_timing.native_clears++;
    return 1;
}

static bool initialize_pipeline()
{
    if (pipeline_ready) return true;
    if (!nv2a_gpu_compile()) return false;
    uploaded_constants_valid = false;
    pipeline_ready = true;
    return true;
}

/* A draw samples the surface it is rendering to (cloak refraction reads the
 * back buffer). D3D11 forbids one resource being SRV and RTV at once, so the
 * direct view samples as null. Snapshot the target's current content into a
 * scratch texture and sample that. One scratch is enough: in practice one
 * surface per draw feeds back, and the view is consumed immediately. */
static gfx::Ref<gfx::Texture> feedback_texture;

static gfx::Texture *snapshot_color(const Surface &destination, gfx::Ref<gfx::Texture> &snapshot)
{
    if (!gctx || !destination.texture) return nullptr;
    const gfx::TextureDesc &desc = destination.texture->desc();
    if (!snapshot || snapshot->desc().width != desc.width || snapshot->desc().height != desc.height ||
            snapshot->desc().format != desc.format) {
        gfx::TextureDesc made = desc;
        made.usage = gfx::Sampled;
        snapshot = gpu->create_texture(made);
        if (!snapshot) return nullptr;
    }
    resolve_color(const_cast<Surface &>(destination));
    gctx->copy(snapshot.get(), destination.texture.get());
    return snapshot.get();
}

static gfx::Texture *get_feedback_texture(const Surface &destination)
{
    return snapshot_color(destination, feedback_texture);
}

/* Consecutive heat batches share the undistorted scene. Copying the whole
 * 4K target for every particle batch costs bandwidth and feeds earlier haze
 * back into later haze. Any other scene write or flip starts a fresh copy. */
static struct {
    gfx::Ref<gfx::Texture> texture, destination;
    uint64_t serial = 0, frame = 0;
} heat_scene;

static gfx::Texture *get_heat_scene(const Surface &destination)
{
    if (heat_scene.texture && heat_scene.destination == destination.texture &&
        heat_scene.serial == destination.content_serial && heat_scene.frame == surface_frame_serial)
        return heat_scene.texture.get();
    if (!snapshot_color(destination, heat_scene.texture)) return nullptr;
    heat_scene.destination = destination.texture;
    heat_scene.serial = destination.content_serial;
    heat_scene.frame = surface_frame_serial;
    return heat_scene.texture.get();
}

struct HeatCopy {
    const uint8_t *scene = nullptr;
    float transform[4] = {};
    uint64_t frame = 0;
};
static std::unordered_map<const uint8_t *, HeatCopy> heat_copies;

/* The title captures a crop of the screen, not necessarily the whole frame.
 * Recover that crop's UV mapping so full-resolution refraction retains the
 * animated mesh's warp (notably the rocket launcher's barrel heat). */
static void remember_heat_copy(const Nv2aGpuDraw &state, const Nv2aGpuVertex *vertices, uint32_t count, bool trace)
{
    const auto &source = state.textures[0];
    if (!heat_haze_sharp() || !state.color || !source.source || !source.linear ||
        !screen_shaped(source.width, source.height) || state.width > 512 || state.height > 512 ||
        !state.width || !state.height || count < 3 || count > 6 || !state.vertex_program || !state.vertex_constants ||
        (state.stage_program & 31u) != 1 || (source.format != 0x12 && source.format != 0x1E)) return;
    heat_copies.erase(state.color);
    float work[192][4]; std::memcpy(work, state.vertex_constants, sizeof work);
    float point[6][4];
    for (uint32_t v = 0; v < count; v++) {
        Nv2aCpuVertex out;
        if (!nv_cpu_vertex_execute(state.vertex_program, state.vertex_valid, state.vertex_start,
                                   vertices[v].attributes, work, &out) || out.output[9][3] == 0) return;
        point[v][0] = out.output[0][0] / (float)state.width;
        point[v][1] = out.output[0][1] / (float)state.height;
        point[v][2] = out.output[9][0] / out.output[9][3] / (float)source.width;
        point[v][3] = out.output[9][1] / out.output[9][3] / (float)source.height;
        for (float value : point[v]) if (!nv_cpu_finite(value)) return;
    }
    for (uint32_t b = 1; b < count; b++) for (uint32_t c = b + 1; c < count; c++) {
        float dx1 = point[b][0] - point[0][0], dy1 = point[b][1] - point[0][1];
        float dx2 = point[c][0] - point[0][0], dy2 = point[c][1] - point[0][1];
        float determinant = dx1 * dy2 - dx2 * dy1;
        if (std::fabs(determinant) < 1e-6f) continue;
        float du1 = point[b][2] - point[0][2], dv1 = point[b][3] - point[0][3];
        float du2 = point[c][2] - point[0][2], dv2 = point[c][3] - point[0][3];
        float sx = (du1 * dy2 - du2 * dy1) / determinant;
        float sy = (dx1 * dv2 - dx2 * dv1) / determinant;
        float cross_u = (dx1 * du2 - dx2 * du1) / determinant;
        float cross_v = (dv1 * dy2 - dv2 * dy1) / determinant;
        if (std::fabs(cross_u) > 1e-4f || std::fabs(cross_v) > 1e-4f || sx <= 0 || sy <= 0) return;
        HeatCopy copy;
        copy.scene = source.source; copy.frame = surface_frame_serial;
        copy.transform[0] = sx; copy.transform[1] = sy;
        copy.transform[2] = point[0][2] - sx * point[0][0];
        copy.transform[3] = point[0][3] - sy * point[0][1];
        if (heat_copies.size() >= 64) heat_copies.clear();
        heat_copies[state.color] = copy;
        if (trace)
            std::fprintf(stderr,"[HEAT-CROP] %p scale %g,%g bias %g,%g\n",(const void *)state.color,sx,sy,copy.transform[2],copy.transform[3]);
        return;
    }
}

static gfx::Texture *default_white_view()
{
    static gfx::Ref<gfx::Texture> white_texture;
    if (white_texture) return white_texture.get();
    if (!gpu) return nullptr;
    const uint32_t white = 0xFFFFFFFFu;
    gfx::TextureDesc desc;
    desc.format = gfx::Format::RGBA8;
    desc.usage = gfx::Sampled | gfx::Immutable;
    gfx::SubresourceData data = {&white, 4, 4};
    white_texture = gpu->create_texture(desc, &data);
    return white_texture.get();
}

/* Texture replacement: an image of the title's, known by a hash of its bytes
 * in guest memory, drawn as another (a PC version's button icon, say). */
struct TextureReplacement {
    uint32_t width, height;
    std::vector<uint32_t> pixels;   /* B8G8R8A8, each mip level after the one before */
    uint32_t levels = 1;
};
static std::unordered_map<uint64_t, TextureReplacement> texture_replacements;
static bool replacements_on = true;
static std::atomic<int> pending_replacements_on{-1};
/* Overrides (nv2a_gpu_set_texture_override): replacements set or cleared
 * while the title runs, each on its own, whatever replacements_on says. */
static std::unordered_map<uint64_t, TextureReplacement> texture_overrides;
static std::mutex pending_overrides_lock;
static std::vector<std::pair<uint64_t, std::unique_ptr<TextureReplacement>>> pending_overrides;

static uint64_t texture_hash(const void *source, size_t bytes)
{
    const uint8_t *data = (const uint8_t *)source;
    uint64_t hash = 0xCBF29CE484222325ull;
    for (size_t index = 0; index < bytes; index++) hash = (hash ^ data[index]) * 0x100000001B3ull;
    return hash;
}

/* Before the title draws: not safe against a draw in progress. */
extern "C" void nv2a_gpu_replace_texture(uint64_t hash, const uint32_t *bgra, uint32_t width, uint32_t height)
{
    TextureReplacement replacement = {width, height, std::vector<uint32_t>(bgra, bgra + (size_t)width * height)};
    texture_replacements[hash] = std::move(replacement);
}

/* Replacements in use or not, from the next flip; any thread. */
extern "C" void nv2a_gpu_set_texture_replacements(int on)
{
    pending_replacements_on.store(on != 0);
}

/* The image with `hash` drawn as `bgra` (`levels` mip levels of `width` x
 * `height` and down, one after another, each at least 1x1), or as itself
 * again when `bgra` is null; any thread, from the next flip. */
extern "C" void nv2a_gpu_set_texture_override(uint64_t hash, const uint32_t *bgra, uint32_t width, uint32_t height,
                                              uint32_t levels)
{
    std::unique_ptr<TextureReplacement> replacement;
    if (bgra && width && height && levels) {
        size_t pixels = 0;
        for (uint32_t level = 0; level < levels; level++)
            pixels += (size_t)std::max(width >> level, 1u) * std::max(height >> level, 1u);
        replacement.reset(new TextureReplacement{width, height, std::vector<uint32_t>(bgra, bgra + pixels), levels});
    }
    std::lock_guard<std::mutex> hold(pending_overrides_lock);
    pending_overrides.emplace_back(hash, std::move(replacement));
}

/* At a flip: a switch drops the cached images it changes, to be made again. */
static void apply_texture_replacements()
{
    std::set<uint64_t> changed;
    {
        std::lock_guard<std::mutex> hold(pending_overrides_lock);
        for (auto &pending : pending_overrides) {
            if (pending.second) texture_overrides[pending.first] = std::move(*pending.second);
            else texture_overrides.erase(pending.first);
            changed.insert(pending.first);
        }
        pending_overrides.clear();
    }
    int on = pending_replacements_on.exchange(-1);
    if (on >= 0 && (on != 0) != replacements_on) {
        replacements_on = on != 0;
        for (const auto &replacement : texture_replacements) changed.insert(replacement.first);
    }
    if (changed.empty()) return;
    for (size_t index = textures.size(); index-- > 0;) {
        const CachedTexture &texture = textures[index];
        if (texture.cube || texture.depth) continue;
        if (changed.count(texture_hash(texture.source_snapshot.data(), texture.source_snapshot.size())))
            textures.erase(textures.begin() + (ptrdiff_t)index);
    }
    texture_index_count = (size_t)-1;
}

/* ---- the player's image files (nv2a_gpu_set_texture_files) ----
 *
 * Kept apart from the cache of the title's textures, under a budget of their
 * own: one is let go when that is full and it has not been drawn for a while,
 * and read again when it is next drawn. */
struct FileTexture {
    std::string path;
    gfx::Ref<gfx::Texture> image;       /* null: not read (yet) */
    enum { Unread, Asked, Read, Unusable } state = Unread;
    float lod = 0;                      /* how many times finer than the title's, as mip levels */
    uint64_t bytes = 0;
    ULONGLONG used = 0;                 /* when it was last drawn */
};
static std::unordered_map<uint64_t, FileTexture> file_textures;   /* its entries stay where they are */
static uint32_t file_list;              /* which list these are of: a late load of another is dropped */
static uint64_t file_bytes;
static ULONGLONG file_now;              /* the time at the last flip */
static ULONGLONG file_preload;          /* when a texture was last made ahead */
static float bound_lod;                 /* get_texture's last result's FileTexture::lod */
static std::mutex pending_files_lock;
static std::unique_ptr<std::unordered_map<uint64_t, FileTexture>> pending_files;

extern "C" uint64_t nv2a_gpu_texture_hash(const void *bytes, size_t size) { return texture_hash(bytes, size); }
extern "C" uint32_t nv2a_gpu_texture_files_loading(void) { return texture_loader_pending(); }

extern "C" void nv2a_gpu_set_texture_files(const uint64_t *hashes, const char *const *paths, uint32_t count)
{
    std::unique_ptr<std::unordered_map<uint64_t, FileTexture>> list(new std::unordered_map<uint64_t, FileTexture>);
    for (uint32_t index = 0; index < count; index++) (*list)[hashes[index]].path = paths[index];
    std::lock_guard<std::mutex> hold(pending_files_lock);
    pending_files = std::move(list);
}

static uint64_t file_budget()
{
    static uint64_t bytes;
    if (!bytes) {
        const char *setting = std::getenv("RECOMP_TEXTURE_FILES_MB");
        bytes = setting ? std::strtoull(setting, nullptr, 0) << 20
                        : std::min<uint64_t>(std::max<uint64_t>(gpu->capabilities().video_memory / 2, 512ull << 20), 4096ull << 20);
        if (!bytes) bytes = 1;
    }
    return bytes;
}

/* The kinds a file can stand for: the title's pictures, none of its bump maps
 * or of what it draws itself. */
static bool file_kind(const Nv2aGpuTexture &binding)
{
    return !binding.linear && !binding.cube && !binding.depth &&
           (binding.format == 0x06 || binding.format == 0x07 || binding.format == 0x0C || binding.format == 0x0E || binding.format == 0x0F);
}

static FileTexture *file_for(const Nv2aGpuTexture &binding, uint64_t hash)
{
    if (file_textures.empty() || !file_kind(binding)) return nullptr;
    auto found = file_textures.find(hash);
    return found == file_textures.end() || found->second.state == FileTexture::Unusable ? nullptr : &found->second;
}

static void ask_for_file(FileTexture &file, uint64_t hash, const Nv2aGpuTexture &binding, uint32_t levels)
{
    if (file.state != FileTexture::Unread) return;
    size_t bytes = (binding.format == 0x0C || binding.format == 0x0E || binding.format == 0x0F)
        ? (size_t)((binding.width + 3) / 4) * ((binding.height + 3) / 4) * (binding.format == 0x0C ? 8 : 16)
        : (size_t)binding.width * binding.height * 4;
    if (bytes > binding.source_bytes) return;
    file.state = FileTexture::Asked;
    TextureRequest request;
    request.hash = hash; request.list = file_list; request.path = file.path;
    request.width = binding.width; request.height = binding.height; request.levels = levels; request.format = binding.format;
    request.original.assign(binding.source, binding.source + bytes);
    texture_loader_ask(std::move(request));
}

/* What is drawn for a cached texture, noted as drawn. */
static gfx::Texture *drawn_image(const CachedTexture &texture)
{
    if (texture.file && texture.file->image) {
        texture.file->used = file_now;
        bound_lod = texture.file->lod;
    }
    return texture.image.get();
}

/* Those not drawn for three seconds let go, oldest first, until `wanted` more
 * bytes fit; false if they do not. */
static bool file_room(uint64_t wanted)
{
    while (file_bytes + wanted > file_budget()) {
        FileTexture *oldest = nullptr;
        for (auto &entry : file_textures)
            if (entry.second.image && (!oldest || entry.second.used < oldest->used)) oldest = &entry.second;
        if (!oldest || file_now - oldest->used < 3000) return false;
        for (size_t index = textures.size(); index-- > 0;)
            if (textures[index].file == oldest) textures.erase(textures.begin() + (ptrdiff_t)index);
        texture_index_count = (size_t)-1;
        file_bytes -= oldest->bytes;
        oldest->image = nullptr;
        oldest->state = FileTexture::Unread;
    }
    return true;
}

/* At a flip: a new list taken up, and the images read since the last one made,
 * a few at a time. */
static void update_file_textures()
{
    std::unique_ptr<std::unordered_map<uint64_t, FileTexture>> list;
    file_now = GetTickCount64();
    {
        std::lock_guard<std::mutex> hold(pending_files_lock);
        list = std::move(pending_files);
    }
    if (list && (!list->empty() || !file_textures.empty())) {
        texture_loader_forget();
        file_list++;
        for (size_t index = textures.size(); index-- > 0;) {
            const CachedTexture &texture = textures[index];
            if (texture.file || (!texture.cube && !texture.depth && !texture.linear && !list->empty() &&
                                 list->count(texture_hash(texture.source_snapshot.data(), texture.source_snapshot.size()))))
                textures.erase(textures.begin() + (ptrdiff_t)index);
        }
        texture_index_count = (size_t)-1;
        file_textures = std::move(*list);
        file_bytes = 0;
        std::fprintf(stderr, "[TEXTURES] %u of the player's image files in use, %u MB of graphics memory for them\n",
                     (unsigned)file_textures.size(), (unsigned)(file_budget() >> 20));
    }
    if (file_textures.empty() && !texture_loader_pending()) return;
    /* Behind a loading screen, as many as come. */
    uint64_t limit = file_now - file_preload < 500 ? 256ull << 20 : 24ull << 20, made = 0;
    TextureLoad load;
    while (made < limit && texture_loader_take(load)) {
        auto found = load.list == file_list ? file_textures.find(load.hash) : file_textures.end();
        if (found == file_textures.end()) continue;
        FileTexture &file = found->second;
        const TextureImage &image = load.image;
        if (!image.data) { file.state = FileTexture::Unusable; continue; }   /* the loader said why */
        if (!file_room(image.size)) {
            static bool told;
            if (!told) std::fprintf(stderr, "[TEXTURES] the image files drawn at once need more than %u MB: the rest stay the game's own\n",
                                    (unsigned)(file_budget() >> 20));
            told = true;
            file.state = FileTexture::Unread;
            continue;
        }
        static const gfx::Format formats[] = {gfx::Format::BGRA8, gfx::Format::BC1, gfx::Format::BC2, gfx::Format::BC3, gfx::Format::BC7};
        gfx::TextureDesc description;
        description.width = image.width; description.height = image.height;
        description.mips = image.levels; description.format = formats[image.format];
        description.usage = gfx::Sampled;
        std::vector<gfx::SubresourceData> data(image.levels);
        const uint8_t *at = image.data;
        for (uint32_t level = 0; level < image.levels; level++) {
            uint32_t width = std::max(image.width >> level, 1u), height = std::max(image.height >> level, 1u);
            data[level].data = at;
            data[level].row_pitch = (uint32_t)texture_image_level_bytes(image.format, width, 1);
            data[level].slice_pitch = 0;
            at += texture_image_level_bytes(image.format, width, height);
        }
        file.image = gpu->create_texture(description, data.data());
        made += image.size;
        if (!file.image) {
            std::fprintf(stderr, "[TEXTURES] %s: the graphics card did not take it\n", file.path.c_str());
            file.state = FileTexture::Unusable;
            continue;
        }
        file.state = FileTexture::Read;
        file.lod = load.lod;
        file.bytes = image.size;
        file.used = file_now;
        file_bytes += file.bytes;
        for (auto &texture : textures)
            if (texture.file == &file) { texture.image = file.image; texture.replaced = true; }
    }
    static uint64_t read, told;
    read += made;
    if (read - told > 64ull << 20 && !texture_loader_pending()) {
        unsigned held = 0;
        for (const auto &entry : file_textures) held += entry.second.image ? 1u : 0u;
        std::fprintf(stderr, "[TEXTURES] %u image files loaded, %u MB\n", held, (unsigned)(file_bytes >> 20));
        told = read;
    }
}

/* DIAG RECOMP_TEXTURE_DUMP=<dir>: each texture up to 256x256, the first time
 * its bytes are seen, as <hash>_<format>_<w>x<h>[_l].bin -- the guest bytes,
 * for finding a replacement's hash. */
static void dump_texture(const Nv2aGpuTexture &binding, uint64_t hash)
{
    static const char *directory = std::getenv("RECOMP_TEXTURE_DUMP");
    static std::set<uint64_t> dumped;
    if (!directory || binding.width > 256 || binding.height > 256 || !dumped.insert(hash).second) return;
    char path[MAX_PATH];
    std::snprintf(path, sizeof path, "%s\\%016llX_%02X_%ux%u%s.bin", directory, (unsigned long long)hash,
                  binding.format, binding.width, binding.height, binding.linear ? "_l" : "");
    if (FILE *file = std::fopen(path, "wb")) {
        std::fwrite(binding.source, 1, binding.source_bytes, file);
        std::fclose(file);
    }
}

/* The title's pictures out to files as they are first drawn, named by the hash
 * nv2a_gpu_set_texture_files knows them by: <folder>/<hash>_<w>x<h>.png. A
 * thread of its own writes them; one that is there already is left alone. */
static struct TextureExport {
    struct Picture { std::string path; uint32_t format, width, height; std::vector<uint8_t> bytes; };
    std::mutex lock;
    std::condition_variable more;
    std::string folder;
    std::deque<Picture> waiting;
    std::set<uint64_t> seen;
    std::atomic<bool> on{false};
    bool started = false;
} *const texture_export = new TextureExport;   /* never destroyed: its thread may outlive main */

static void texture_export_thread()
{
    for (;;) {
        TextureExport::Picture picture;
        {
            std::unique_lock<std::mutex> hold(texture_export->lock);
            texture_export->more.wait(hold, [] { return !texture_export->waiting.empty(); });
            picture = std::move(texture_export->waiting.front());
            texture_export->waiting.pop_front();
        }
        if (FILE *there = std::fopen(picture.path.c_str(), "rb")) { std::fclose(there); continue; }
        std::vector<uint32_t> pixels((size_t)picture.width * picture.height);
        const bool blocks = picture.format == 0x0C || picture.format == 0x0E || picture.format == 0x0F;
        if (blocks) {
            const uint32_t kind = picture.format == 0x0C ? TEXTURE_IMAGE_BC1 : picture.format == 0x0E ? TEXTURE_IMAGE_BC2 : TEXTURE_IMAGE_BC3;
            if (!texture_image_unblock(kind, picture.bytes.data(), picture.bytes.size(), picture.width, picture.height, pixels.data())) continue;
        } else {
            xbox_unswizzle_rect(pixels.data(), picture.bytes.data(), picture.width, picture.height, 4);
            if (picture.format == 0x07) for (uint32_t &pixel : pixels) pixel |= 0xFF000000u;
        }
        bool alpha = false;
        for (uint32_t pixel : pixels) alpha |= pixel >> 24 != 0xFFu;
        size_t size = 0;
        if (uint8_t *png = texture_image_png(pixels.data(), picture.width, picture.height, alpha, &size)) {
            if (FILE *file = std::fopen(picture.path.c_str(), "wb")) { std::fwrite(png, 1, size, file); std::fclose(file); }
            std::free(png);
        }
    }
}

extern "C" void nv2a_gpu_set_texture_export(const char *folder)
{
    std::lock_guard<std::mutex> hold(texture_export->lock);
    texture_export->folder = folder ? folder : "";
    texture_export->on.store(folder != nullptr);
    if (folder && !texture_export->started) {
        texture_export->started = true;
        std::thread(texture_export_thread).detach();
    }
}

static void export_texture(const Nv2aGpuTexture &binding, uint64_t hash)
{
    if (!texture_export->on.load(std::memory_order_relaxed) || !file_kind(binding)) return;
    const size_t bytes = (binding.format == 0x0C || binding.format == 0x0E || binding.format == 0x0F)
        ? (size_t)((binding.width + 3) / 4) * ((binding.height + 3) / 4) * (binding.format == 0x0C ? 8 : 16)
        : (size_t)binding.width * binding.height * 4;
    if (bytes > binding.source_bytes) return;
    char name[64];
    std::snprintf(name, sizeof name, "/%016llX_%ux%u.png", (unsigned long long)hash, binding.width, binding.height);
    std::lock_guard<std::mutex> hold(texture_export->lock);
    if (!texture_export->seen.insert(hash).second) return;
    texture_export->waiting.push_back({texture_export->folder + name, binding.format, binding.width, binding.height,
                                       std::vector<uint8_t>(binding.source, binding.source + bytes)});
    texture_export->more.notify_one();
}

/* DIAG: a 16-bit depth surface as a PGM (8-bit, or the full 16 bits when
 * `wide`), with its range logged. */
static void write_depth_pgm(DepthSurface &surface, const char *path, bool wide)
{
    gctx->copy(surface.staging.get(), publish_source(surface));
    gfx::Mapped mapped;
    if (!gctx->map(surface.staging.get(), gfx::MapMode::Read, mapped)) return;
    FILE *f = std::fopen(path, "wb");
    unsigned lo = 65535, hi = 0;
    if (f) {
        std::fprintf(f, "P5\n%u %u\n%u\n", surface.width, surface.height, wide ? 65535u : 255u);
        for (uint32_t y = 0; y < surface.height; y++)
            for (uint32_t x = 0; x < surface.width; x++) {
                uint16_t v = ((const uint16_t *)((const uint8_t *)mapped.data + (size_t)y * mapped.row_pitch))[x];
                if (v < lo) lo = v; if (v > hi) hi = v;
                std::fputc(v >> 8, f);
                if (wide) std::fputc(v & 255, f);
            }
        std::fclose(f);
    }
    gctx->unmap(surface.staging.get());
    std::fprintf(stderr, "[DEPTHDUMP] %s memory %p dirty %u range %u..%u\n", path,
                 (void *)surface.memory, (unsigned)surface.dirty, lo, hi);
}

/* Set by the F11 capture to its number while it records a frame: each shadow
 * map that frame reads is saved once, as capture_<n>_shadow_<i>_<w>x<h>.pgm. */
extern "C" volatile LONG g_nv2a_capture_active;
volatile LONG g_nv2a_capture_active;

/* Receivers beyond the shadow light's depth range count as lit where no
 * caster was drawn (see the shader's compare): on with the title's enhanced
 * shadow modes, off with the Xbox settings, where the far sky
 * stays darkened over the map's footprint as on the Xbox.
 * RECOMP_SHADOW_FAR_LIT=0/1 overrides that. */
static bool shadow_far_lit()
{
    static const int forced = [] {
        const char *value = std::getenv("RECOMP_SHADOW_FAR_LIT");
        return value && *value ? (*value != '0' ? 1 : 0) : -1;
    }();
    return forced >= 0 ? forced != 0 : shadow_mode.load(std::memory_order_relaxed) != 0;
}

/* Whether the shadow map get_texture last returned is exact (float depth),
 * its texture's size, and when it was last drawn to. */
static bool shadow_view_exact;
static uint64_t shadow_view_drawn;

/* The light a shadow map is drawn from, out of rows: its s, t, r and q for a
 * point in the world, as the title's terrain programs take them from
 * c144..c147. r/q, the map's 16-bit depth, is a - b/q for near and far planes
 * between b/a and b/(a - 65535), q the distance from the light in units. */
static bool shadow_light_of(const float (*rows)[4], float light[2])
{
    const float *r = rows[2], *q = rows[3];
    float length = q[0] * q[0] + q[1] * q[1] + q[2] * q[2];
    if (!(length > 0.9f && length < 1.1f)) return false;
    light[0] = (r[0] * q[0] + r[1] * q[1] + r[2] * q[2]) / length;
    light[1] = light[0] * q[3] - r[3];
    return light[0] > 65535.0f && light[0] < 6.5e6f && light[1] > 0 && light[1] < 1e12f;
}
/* And how far from its middle, as a share of the map, it puts what stands a
 * unit aside at a unit's distance: across and down. For the angle its light
 * meets a surface at (light_grazing, nv2a_gpu_shader.h); 0 where its middle is
 * not the map's. */
static void shadow_light_spread(const float (*rows)[4], float width, float height, float spread[2])
{
    const float *q = rows[3], size[2] = {width, height};
    spread[0] = spread[1] = 0;
    for (int row = 0; row < 2; row++) {
        float along = rows[row][0] * q[0] + rows[row][1] * q[1] + rows[row][2] * q[2], aside = 0;
        for (int axis = 0; axis < 3; axis++) aside += (rows[row][axis] - along * q[axis]) * (rows[row][axis] - along * q[axis]);
        if (!(size[row] > 0) || std::fabs(along / size[row] - 0.5f) > 0.01f || !(aside > 0)) { spread[0] = spread[1] = 0; return; }
        spread[row] = std::sqrt(aside) / size[row];
    }
}
static float shadow_light[4];   /* the last such light drawn with and its spread, or 0 */

/* The shadow limit (enhanced shadows). The title's shadow map holds only its
 * creatures, so a shadow went on through every floor, balcony and wall behind
 * them. Given the level's own surfaces (nv2a_gpu_set_shadow_level), they are
 * drawn from the light after the creatures, into a map of their own: at each
 * texel the first surface beyond the creature there -- the one its shadow
 * falls on -- put kShadowReach further from the light. A receiver deeper than
 * that has a floor or a wall between, and is lit (nv2a_gpu_shader.h). What
 * lies before the creature, such as the roof the title's light shines
 * through, is passed over.
 *
 * A texel covers a block of the finer shadow map's, each of which the compare
 * holds against its own block's limit. The caster's depth is the farthest in
 * the block, so a surface between two creatures' parts there never ends the
 * lower one's shadow, and what counts as beyond it starts a little before
 * (kShadowTouch), for feet a little in the ground. The blocks are gathered
 * first, once each. The reach is a floor's thickness, more where a surface
 * runs along the light and a texel covers a longer stretch of it. Both allow
 * for the step the map's floats have at that depth: half a unit where a light
 * is a thousand away with its near plane at a tenth. */
static constexpr uint32_t kShadowLimitSize = 2048;
static constexpr float kShadowReach = 1.0f, kShadowTouch = 0.25f;   /* world units */

static struct {
    gfx::Ref<gfx::VertexInput> vertex;
    gfx::Ref<gfx::VertexInput> gather_vertex;
    gfx::Ref<gfx::Shader> pixel, gather;
    gfx::Ref<gfx::Buffer> level;
    gfx::Ref<gfx::Texture> texture, casters;   /* casters: the farthest in each block, 1 none */
    uint32_t vertices, level_serial;
    uint64_t drawn;             /* the shadow map's (DepthSurface::drawn) it was made for */
    float rows[4][4];
    bool failed, valid;
} shadow_limit;

static gfx::Texture *shadow_limit_map(gfx::Texture *casters, uint64_t drawn, const float (*rows)[4], float width, float height)
{
    struct Constants { float rows[4][4]; float size[4]; float light[4]; } constants = {};
    float light[2];
    if (shadow_limit.failed || !casters || casters->desc().width % kShadowLimitSize || casters->desc().height != casters->desc().width ||
            !rows || !shadow_limit_wanted()) return nullptr;
    uint32_t serial = shadow_level_serial.load(std::memory_order_relaxed);
    if (serial != shadow_limit.level_serial) {
        std::lock_guard<std::mutex> hold(shadow_level_lock);
        shadow_limit.level_serial = shadow_level_serial.load(std::memory_order_relaxed);
        shadow_limit.vertices = (uint32_t)(shadow_level_positions.size() / 3);
        shadow_limit.level.reset();
        shadow_limit.valid = false;
        if (shadow_limit.vertices) {
            gfx::BufferDesc description;
            description.bytes = shadow_limit.vertices * 12u;
            description.usage = gfx::VertexBuffer;
            shadow_limit.level = gpu->create_buffer(description, shadow_level_positions.data());
        }
    }
    if (!shadow_limit.level) return nullptr;
    if (shadow_limit.valid && shadow_limit.drawn == drawn && !std::memcmp(shadow_limit.rows, rows, sizeof shadow_limit.rows))
        return shadow_limit.texture.get();
    if (!shadow_light_of(rows, light)) return nullptr;
    if (!shadow_limit.pixel) {
        static const char text[] =
            "cbuffer C:register(b0){float4 s,t,r,q;float4 size;float4 light;};"
            "Texture2D<float> casters:register(t0);"
            "float4 gather_vs(uint id:SV_VertexID):SV_Position{"
            "float2 t=float2((id<<1)&2,id&2);return float4(t*float2(2,-2)+float2(-1,1),0,1);}"
            "float gather_ps(float4 position:SV_Position):SV_Target{float farthest=-1;int block=(int)size.z;"
            "[loop]for(int i=0;i<block*block;i++){"
            "float d=casters.Load(int3(int2(position.xy)*block+int2(i%block,i/block),0));if(d<1)farthest=max(farthest,d);}"
            "return farthest<0?1:farthest;}"
            "struct V{float4 position:SV_Position;float along:TEXCOORD0;};"
            "V vs(float3 p:POSITION){float4 w=float4(p,1);V v;float d=dot(q,w);"
            "v.position=float4(2*dot(s,w)/size.x-d,d-2*dot(t,w)/size.y,dot(r,w)/65535,d);v.along=d;return v;}"
            "float ps(V v):SV_Depth{"
            "float slope=min(fwidth(v.along),3),caster=casters.Load(int3(v.position.xy,0));"
            "if(caster>=1)discard;"
            "float at=light.y/(light.x-caster*65535),step=at*at/light.y/256;"
            "if(v.along<at-light.w-step)discard;"
            "return min((light.x-light.y/(v.along+light.z+slope+step))/65535,1);}";
        static const gfx::VertexAttribute position = {"POSITION", 0, 0, 3};
        shadow_limit.vertex = make_vertex_input(text, sizeof text - 1, "NV2A shadow limit", "vs", D3DCOMPILE_OPTIMIZATION_LEVEL3,
                                                &position, 1, 12);
        shadow_limit.pixel = make_shader(gfx::Stage::Pixel, text, sizeof text - 1, "NV2A shadow limit", "ps");
        shadow_limit.gather_vertex = make_vertex_input(text, sizeof text - 1, "NV2A shadow limit", "gather_vs");
        shadow_limit.gather = make_shader(gfx::Stage::Pixel, text, sizeof text - 1, "NV2A shadow limit", "gather_ps");
        gfx::TextureDesc description;
        description.width = description.height = kShadowLimitSize;
        description.format = gfx::Format::D32F;
        description.usage = gfx::DepthStencil | gfx::Sampled;
        shadow_limit.texture = gpu->create_texture(description);
        description.format = gfx::Format::R32F;
        description.usage = gfx::RenderTarget | gfx::Sampled;
        shadow_limit.casters = gpu->create_texture(description);
        if (!shadow_limit.vertex || !shadow_limit.pixel || !shadow_limit.texture || !shadow_limit.gather_vertex ||
                !shadow_limit.gather || !shadow_limit.casters) {
            std::fprintf(stderr, "[GPU] shadow limit unavailable\n");
            shadow_limit.failed = true;
            return nullptr;
        }
        std::fprintf(stderr, "[GPU] shadow limit: %u level vertices, light %g %g\n", shadow_limit.vertices, light[0], light[1]);
    }
    std::memcpy(constants.rows, rows, sizeof constants.rows);
    constants.size[0] = width; constants.size[1] = height;
    constants.size[2] = (float)std::max(casters->desc().width / kShadowLimitSize, 1u);
    constants.light[0] = light[0]; constants.light[1] = light[1]; constants.light[2] = kShadowReach; constants.light[3] = kShadowTouch;
    gfx::Texture *none[gfx::kTextureSlots] = {};
    gctx->set_textures(0, gfx::kTextureSlots, none);
    gfx::Upload memory = gctx->upload(gfx::UploadKind::Constants, sizeof constants, 256);
    if (!memory) return nullptr;
    std::memcpy(memory.cpu, &constants, sizeof constants);
    gctx->set_constants(gfx::VertexStage | gfx::PixelStage, 0, memory);
    gctx->set_targets(shadow_limit.casters.get(), nullptr);
    gctx->set_blend(gfx::BlendDesc{});
    gctx->set_depth(gfx::DepthDesc{}, 0);
    gctx->set_input(shadow_limit.gather_vertex.get());
    gctx->set_topology(gfx::Topology::Triangles);
    gctx->set_shader(gfx::Stage::Geometry, nullptr);
    gctx->set_shader(gfx::Stage::Pixel, shadow_limit.gather.get());
    gctx->set_textures(0, 1, &casters);
    gctx->set_raster(gfx::RasterDesc{});
    gctx->set_viewport({0, 0, (float)kShadowLimitSize, (float)kShadowLimitSize, 0, 1});
    gctx->set_scissor({0, 0, (int32_t)kShadowLimitSize, (int32_t)kShadowLimitSize});
    gctx->draw(3, 0);
    gctx->set_textures(0, 1, none);
    gctx->clear_depth(shadow_limit.texture.get(), gfx::ClearDepth, 1.0f, 0);
    gctx->set_targets(nullptr, shadow_limit.texture.get());
    gfx::DepthDesc nearest;
    nearest.depth_enable = nearest.depth_write = true; nearest.depth_compare = gfx::Compare::Less;
    gctx->set_depth(nearest, 0);
    gctx->set_input(shadow_limit.vertex.get());
    gctx->set_shader(gfx::Stage::Pixel, shadow_limit.pixel.get());
    gfx::Texture *gathered = shadow_limit.casters.get();
    gctx->set_textures(0, 1, &gathered);
    gctx->set_vertices(shadow_limit.level.get(), 12, 0);
    gctx->set_indices(nullptr, 0);
    gctx->draw(shadow_limit.vertices, 0);
    gctx->set_textures(0, 1, none);
    gctx->set_targets(nullptr, nullptr);
    shadow_limit.drawn = drawn;
    std::memcpy(shadow_limit.rows, rows, sizeof shadow_limit.rows);
    shadow_limit.valid = true;
    return shadow_limit.texture.get();
}

/* Level surfaces with no room for a shadow. The title draws its level with
 * the shadow map in stage 3, but a shiny floor (Halls of Battle's) has its
 * picture, a shine of two more and its light map: all four stages, so
 * creatures there cast none on it, on the console too. With enhanced shadows
 * the renderer looks the shadow up itself, in the map and with the light the
 * frame's other level draws had, and takes half the light as they do. */
static struct {
    gfx::Ref<gfx::Texture> map;
    float rows[4][4], size[2];
    uint64_t drawn, frame;
} level_receiver;

static bool level_screen_rows(const Nv2aGpuDraw &state, const Constants &constants, float rows[3][4], bool placed = false);

/* Such a draw's levelShadow rows, or false where it is not one. */
static bool level_shadow_rows(const Nv2aGpuDraw &state, const Constants &constants, float rows[3][4])
{
    if (state.stage_program != 0x8421u || !level_receiver.map || level_receiver.frame != surface_frame_serial ||
            !shadow_limit_wanted() || !shadow_limit.valid || shadow_limit.drawn != level_receiver.drawn ||
            !state.vertex_program || !state.vertex_constants || !state.color || state.blend_enable ||
            !state.depth_enable || !state.depth_mask) return false;
    /* The light map (t3) plus the vertex light (v0, twice less one): r1. */
    bool lit = false;
    for (uint32_t stage = 0; stage < (state.combiners.control & 255u); stage++)
        lit = lit || (state.combiners.rgb_input[stage] == 0xCB204420u && (state.combiners.rgb_output[stage] & 0xFFFu) == 0xD00u);
    for (uint32_t stage = 0; lit && stage < 4; stage++) lit = !state.textures[stage].shadow && !state.textures[stage].disabled;
    return lit && level_screen_rows(state, constants, rows);
}

/* The rows for a level surface: its place in the world comes back from the
 * screen: c96, c97 and c99 are the world's x, y and w there (c96 as uploaded,
 * so with the widescreen factor), c58 and c59 the console screen's scale and
 * centre. A placed thing's have its own place in the world in c100..c102, and
 * c96.. start from the thing's. */
static bool level_screen_rows(const Nv2aGpuDraw &state, const Constants &constants, float rows[3][4], bool placed)
{
    if (projection_register(state) != 96) return false;
    const float (*c)[4] = constants.vertex_constants;
    for (int row = 0; row < 3 && !placed; row++)   /* a piece at the world's own place */
        for (int column = 0; column < 4; column++)
            if (c[100 + row][column] != (row == column ? 1.0f : 0.0f)) return false;
    double width = constants.viewport[0], height = constants.viewport[1], a[3][4], inverse[3][3];
    if (!(width > 0) || !(height > 0) || c[58][0] == 0 || c[58][1] == 0) return false;
    for (int column = 0; column < 4; column++) { a[0][column] = c[96][column]; a[1][column] = c[97][column]; a[2][column] = c[99][column]; }
    double determinant = 0;
    for (int row = 0; row < 3; row++)
        for (int column = 0; column < 3; column++) {
            int r1 = (column + 1) % 3, r2 = (column + 2) % 3, c1 = (row + 1) % 3, c2 = (row + 2) % 3;
            inverse[row][column] = a[r1][c1] * a[r2][c2] - a[r1][c2] * a[r2][c1];
        }
    for (int column = 0; column < 3; column++) determinant += a[0][column] * inverse[column][0];
    if (!(std::fabs(determinant) > 1e-9)) return false;
    double x_scale = width / (2 * (double)c[58][0]), x_offset = (width / 2 - c[59][0]) / c[58][0];
    double y_scale = -height / (2 * (double)c[58][1]), y_offset = (height / 2 - c[59][1]) / c[58][1];
    static const int from[3] = {0, 1, 3};   /* s, t, q */
    for (int row = 0; row < 3; row++) {
        const float *world = level_receiver.rows[from[row]];
        double light[4] = {world[0], world[1], world[2], world[3]};
        for (int column = 0; placed && column < 4; column++)
            light[column] = (double)world[0] * c[100][column] + (double)world[1] * c[101][column] + (double)world[2] * c[102][column] +
                            (column == 3 ? world[3] : 0.0f);
        double scale = row < 2 ? 1.0 / level_receiver.size[row] : 1.0, g[3] = {};
        for (int column = 0; column < 3; column++)
            for (int axis = 0; axis < 3; axis++) g[column] += scale * light[axis] * inverse[axis][column] / determinant;
        rows[row][0] = (float)(g[0] * x_scale);
        rows[row][1] = (float)(g[1] * y_scale);
        rows[row][2] = (float)(g[0] * x_offset + g[1] * y_offset + g[2]);
        rows[row][3] = (float)(scale * light[3] - g[0] * a[0][3] - g[1] * a[1][3] - g[2] * a[2][3]);
    }
    return true;
}

/* The level's surfaces that do have the shadow map in stage 3. Their vertex
 * programs give a corner turned from the light a place in the map of 0, 0, 0,
 * 0. On a face with such a corner and one turned to the light the place then
 * hardly moves from the lit corner to the other (all four numbers shrink
 * together), so the bit of shadow at the lit one was drawn out into a spike
 * across the whole wall. With enhanced shadows each pixel's place is worked
 * out from the screen's, like a shiny floor's, and what is left of q says how
 * much of the face there is turned to the light (262144 in textureInfo).
 * The things placed in it (the map in stage 2) have their true place in the
 * map everywhere, and need this for which way a face is turned. */
static bool level_shadow_placed(const Nv2aGpuDraw &state, const Constants &constants, const gfx::Texture *map, bool placed, float rows[3][4])
{
    return map && level_receiver.map.get() == map && level_receiver.frame == surface_frame_serial &&
           state.vertex_program && state.vertex_constants &&
           !std::memcmp(level_receiver.rows, state.vertex_constants + 144, sizeof level_receiver.rows) &&
           level_screen_rows(state, constants, rows, placed);
}

static gfx::Texture *get_texture(const Nv2aGpuTexture &binding, const Surface &destination)
{
    GpuTimer texture_timer(gpu_timing.texture);
    shadow_view_exact = false;
    bound_lod = 0;
    gpu_timing.texture_calls++;
    gpu_timing.surface_count = surfaces.size();
    gpu_timing.depth_surface_count = depth_surfaces.size();
    if (binding.shadow) {
        /* A shadow-map stage reads the depth the GPU drew there; no guest
         * round trip. Null when no pass has drawn it yet (the caller lights
         * the stage). The latest drawn of its textures: one made at the
         * render scale before the map was seen drawn without colour (and so
         * kept at the title's size) is left behind, stale. */
        DepthSurface *shadow = nullptr;
        unsigned candidates = 0;
        for (auto &surface : depth_surfaces)
            if (surface.memory == binding.source && surface.width == binding.width &&
                    surface.height == binding.height && surface.pitch == binding.pitch) {
                candidates++;
                if (!shadow || surface.last_used > shadow->last_used) shadow = &surface;
            }
        if (!shadow) return nullptr;
        shadow_map_targets.insert(shadow->memory);   /* drawn exact from the next pass (wants_exact_depth) */
        static std::set<const uint8_t *> reported;
        if (candidates > 1 && reported.insert(shadow->memory).second)
            std::fprintf(stderr, "[GPU] shadow map %p: %u textures, reading the %ux%u one drawn last\n",
                         (const void *)shadow->memory, candidates, shadow->texture_width, shadow->texture_height);
        if (!shadow->dirty && !refresh_depth(*shadow)) return nullptr;
        shadow->last_used = ++surface_use_serial;
        shadow->used_frame = surface_frame_serial;
        resolve_depth(*shadow);
        if (LONG capture = g_nv2a_capture_active) {
            static LONG dumped_capture; static std::set<const uint8_t *> dumped;
            if (dumped_capture != capture) { dumped_capture = capture; dumped.clear(); }
            if (dumped.insert(shadow->memory).second) {
                char path[MAX_PATH + 64];
                DWORD length = GetModuleFileNameA(nullptr, path, MAX_PATH);
                while (length && path[length - 1] != '\\' && path[length - 1] != '/') length--;
                std::snprintf(path + length, sizeof path - length, "capture_%ld_shadow_%u_%ux%u.pgm", (long)capture,
                              (unsigned)dumped.size(), shadow->width, shadow->height);
                write_depth_pgm(*shadow, path, true);
            }
        }
        shadow_view_exact = shadow->exact;
        shadow_view_drawn = shadow->drawn;
        return shadow->texture.get();
    }
    static const bool mirror_aliases = []() {
        const char *setting = std::getenv("RECOMP_NV2A_GPU_ALIAS_COPIES");
        return !setting || std::strcmp(setting, "0") != 0;
    }();
    if (!binding.source || (binding.cube ? !binding.decode_face : !binding.decode) || !binding.width || !binding.height || binding.width > 4096 || binding.height > 4096) return nullptr;
    if (binding.depth && (!binding.decode_volume || binding.cube ||
        std::max({binding.width, binding.height, binding.depth}) > 2048u)) return nullptr;
    uint32_t levels = binding.mip_levels ? binding.mip_levels : 1;
    uint32_t maximum_levels = 1, dimension = std::max(binding.width, binding.height);
    dimension = std::max(dimension, binding.depth);
    while (dimension > 1) { dimension >>= 1; maximum_levels++; }
    if (levels > maximum_levels || (levels > 1 && (!binding.decode_level || binding.linear))) return nullptr;
    if (binding.cube && (binding.width != binding.height || !binding.face_stride ||
        (uint64_t)binding.face_stride * 6 > binding.source_bytes)) return nullptr;
    uintptr_t begin = (uintptr_t)binding.source, end = begin + binding.source_bytes;
    uintptr_t destination_begin = (uintptr_t)destination.memory;
    uintptr_t destination_end = destination_begin + (size_t)destination.pitch * destination.height;
    if (begin < destination_end && end > destination_begin) {
        /* Same surface as the render target (back-buffer feedback). Sample a
         * snapshot of it instead of the illegal SRV+RTV bind. Only the exact
         * full-target case maps cleanly onto the scratch texture. */
        if (binding.width == destination.width && binding.height == destination.height &&
                binding.linear && (binding.format == 0x12 || binding.format == 0x1E))
        {
            if (cloak_debug())
                std::fprintf(stderr, "[CLOAKDBG] feedback src=%p %ux%u fmt=%X linear=%u pitch=%u; dst %ux%u pitch=%u dirty=%u\n",
                             (const void *)binding.source, binding.width, binding.height,
                             binding.format, binding.linear, binding.pitch,
                             destination.width, destination.height, destination.pitch,
                             (unsigned)destination.dirty);
            return get_feedback_texture(destination);
        }
        if (cloak_debug())
            std::fprintf(stderr, "[CLOAKDBG] target-alias-NULL src=%p %ux%u fmt=%X linear=%u; dst %ux%u\n",
                         (const void *)binding.source, binding.width, binding.height,
                         binding.format, binding.linear, destination.width, destination.height);
        std::fprintf(stderr, "[GPU] texture target alias: source %p bytes %llu size %ux%u pitch %u format %X linear %u; target %p size %ux%u pitch %u\n",
                     (const void *)binding.source, (unsigned long long)binding.source_bytes,
                     binding.width, binding.height, binding.pitch, binding.format, binding.linear,
                     (const void *)destination.memory, destination.width, destination.height, destination.pitch);
        return nullptr;
    }
    Surface *direct = nullptr;
    /* A texture whose memory exactly matches a colour surface can be sampled
     * straight from that surface's view. 0x12/0x1E (linear A8R8G8B8/X8R8G8B8)
     * always qualify. 0x07 is the same 32bpp surface sampled as a swizzled
     * texture (the common render-target-as-texture case, e.g. 0x99753000):
     * the surface view already holds the resolved pixels, so the guest-side
     * swizzle is irrelevant and requiring binding.linear would strand it on a
     * full GPU sync every frame. 0x06 (A8R8G8B8) is the same with alpha -- the
     * 512x512 in-mission effect target samples it that way every frame. A
     * swizzled binding has no pitch (binding.pitch is whatever the last linear
     * texture set), so match it against a tightly packed surface instead.
     * RECOMP_SWIZZLED_SURFACE_VIEW=0 restores the old 0x07/pitch-matched rule. */
    static const bool swizzled_views = []() {
        const char *value = std::getenv("RECOMP_SWIZZLED_SURFACE_VIEW");
        return !value || std::strcmp(value, "0") != 0;
    }();
    bool swizzled_view = swizzled_views ? (binding.format == 0x06 || binding.format == 0x07)
                                        : binding.format == 0x07;
    bool rgb565_view = binding.format == 0x05 || (binding.linear && binding.format == 0x11);
    bool surface_viewable = rgb565_view || ((binding.format == 0x12 || binding.format == 0x1E)
                                ? binding.linear : swizzled_view);
    uint32_t want_bytes = rgb565_view ? 2u : 4u;
    uint32_t want_pitch = !binding.linear && (rgb565_view || (swizzled_view && swizzled_views))
                              ? binding.width * want_bytes : binding.pitch;
    if (levels == 1 && !binding.cube && !binding.depth && surface_viewable)
        for (auto &surface : surfaces) {
            gpu_timing.surface_scan_iters++;
            if (surface.memory == binding.source && surface.width == binding.width &&
                surface.height == binding.height && surface.pitch == want_pitch && surface.bytes == want_bytes) {
                direct = &surface;
                break;
            }
        }
    bool dirty_alias = false, copyable_aliases = mirror_aliases && direct && !direct->dirty;
    uint64_t alias_serial = 0;
    for (auto &surface : surfaces) {
        gpu_timing.surface_scan_iters++;
        uintptr_t surface_begin = (uintptr_t)surface.memory, surface_end = surface_begin + (size_t)surface.pitch * surface.height;
        if (begin >= surface_end || end <= surface_begin) continue;
        if (&surface != direct && surface.dirty) {
            dirty_alias = true;
            if (!direct || surface.memory != direct->memory || surface.pitch != direct->pitch || surface.bytes != direct->bytes)
                copyable_aliases = false;
            alias_serial = std::max(alias_serial, surface.content_serial);
        }
    }
    for (auto &surface : depth_surfaces) {
        gpu_timing.surface_scan_iters++;
        uintptr_t surface_begin = (uintptr_t)surface.memory, surface_end = surface_begin + (size_t)surface.pitch * surface.height;
        if (begin < surface_end && end > surface_begin) {
            if (surface.dirty) { dirty_alias = true; copyable_aliases = false; }
        }
    }
    if (dirty_alias && copyable_aliases) {
        if (direct->alias_copy_serial != alias_serial || direct->needs_refresh) {
            direct->needs_refresh = true;
            refresh_surface(*direct);
            if (direct->alias_copy_serial != alias_serial) {
                for (auto &surface : surfaces) {
                    if (&surface == direct || !surface.dirty || surface.memory != direct->memory ||
                        surface.pitch != direct->pitch || surface.bytes != direct->bytes) continue;
                    resolve_color(surface);
                    resolve_color(*direct);
                    if (direct->ms_texture) direct->ms_stale = true;
                    gfx::Box region = surface.written_region;
                    region.right = std::min(region.right, direct->width);
                    region.bottom = std::min(region.bottom, direct->height);
                    if (region.left >= region.right || region.top >= region.bottom) continue;
                    auto copy = [&](const gfx::Box &guest_box) {
                        /* Both are colour targets, so scaled alike: the box in texture pixels. */
                        gfx::Box box = texture_box(*direct, guest_box);
                        box.right = std::min(box.right, std::min(direct->texture_width, surface.texture_width));
                        box.bottom = std::min(box.bottom, std::min(direct->texture_height, surface.texture_height));
                        if (box.left >= box.right || box.top >= box.bottom) return;
                        gctx->copy_region(direct->texture.get(), box.left, box.top, 0, surface.texture.get(),
                                          &box);
                        direct->clear_value_valid = false;
                        gpu_timing.alias_copies++;
                        gpu_timing.alias_copy_bytes += (uint64_t)(box.right - box.left) * (box.bottom - box.top) * 4;
                    };
                    if (surface.written_mask.empty()) copy(region);
                    else for (uint32_t row = region.top; row < region.bottom; row++)
                        for_each_written_span(surface, row, [&](uint32_t first, uint32_t end) {
                            end = std::min(end, direct->width);
                            if (first < end) {
                                gfx::Box span = {first, row, 0, end, row + 1, 1};
                                copy(span);
                            }
                        });
                }
                // Sampling mirrors do not create guest writes; the dirty owner still publishes at real fences.
                direct->alias_copy_serial = alias_serial;
            } else gpu_timing.alias_copy_reuses++;
        } else gpu_timing.alias_copy_reuses++;
    } else if (dirty_alias) {
        gpu_timing.texture_alias_syncs++;
        if (cloak_debug()) {
            std::fprintf(stderr, "[ALIASSYNC] src=%p bytes=%llu %ux%u fmt=%X linear=%u pitch=%u depth=%u levels=%u direct=%p\n",
                         (const void *)binding.source, (unsigned long long)binding.source_bytes,
                         binding.width, binding.height, binding.format, binding.linear, binding.pitch,
                         (unsigned)binding.depth, (unsigned)levels, (void *)direct);
            for (const auto &surface : surfaces)
                if (surface.dirty && (uintptr_t)surface.memory < end &&
                    (uintptr_t)surface.memory + (size_t)surface.pitch * surface.height > begin)
                    std::fprintf(stderr, "[ALIASSYNC]   dirty color %p %ux%u pitch=%u\n",
                                 (const void *)surface.memory, surface.width, surface.height, surface.pitch);
            for (const auto &surface : depth_surfaces)
                if (surface.dirty && (uintptr_t)surface.memory < end &&
                    (uintptr_t)surface.memory + (size_t)surface.pitch * surface.height > begin)
                    std::fprintf(stderr, "[ALIASSYNC]   dirty depth %p %ux%u pitch=%u fmt=%u\n",
                                 (const void *)surface.memory, surface.width, surface.height, surface.pitch,
                                 (unsigned)surface.format);
        }
        /* Pull just this texture's source bytes back to guest RAM. A full sync
         * here republished every dirty surface once per frame, which alone made
         * the lazy flip worthless: the surface it was about to publish had
         * already been published by this call. */
        nv2a_gpu_surface_publish(binding.source, binding.source_bytes);
    }
    if (direct) {
        if (LONG capture = g_nv2a_capture_active) {
            /* Diagnostic: during an F11 capture, each texture sampled from a
             * target's GPU copy rather than from guest RAM, once. */
            static LONG listed_capture;
            static std::set<const uint8_t *> listed;
            if (listed_capture != capture) { listed_capture = capture; listed.clear(); }
            if (listed.insert(direct->memory).second)
                std::fprintf(stderr, "[GPU] capture %ld: texture %p %ux%u format %X read from its target "
                             "(texture %ux%u, dirty %u snapshot %u, last drawn %llu frames ago)\n",
                             (long)capture, (const void *)direct->memory, direct->width, direct->height, binding.format,
                             direct->texture_width, direct->texture_height, (unsigned)direct->dirty,
                             (unsigned)direct->snapshot_valid,
                             (unsigned long long)(surface_frame_serial - direct->used_frame));
        }
        direct->last_used = ++surface_use_serial;
        if (cloak_debug())
            std::fprintf(stderr, "[CLOAKDBG] direct src=%p %ux%u fmt=%X linear=%u pitch=%u; surf %ux%u pitch=%u dirty=%u needs_refresh=%u snapshot_valid=%u\n",
                         (const void *)binding.source, binding.width, binding.height,
                         binding.format, binding.linear, binding.pitch,
                         direct->width, direct->height, direct->pitch,
                         (unsigned)direct->dirty, (unsigned)direct->needs_refresh,
                         (unsigned)direct->snapshot_valid);
        /* A surface marked dirty holds GPU content newer than guest RAM (it has
         * been drawn into but not published). Re-uploading the snapshot would
         * overwrite that with the previous publish, so sample the GPU texture
         * as-is and only refresh from guest RAM when the surface is clean.
         * This is also what lets a sync skip publication without feeding the
         * GPU stale data -- see RECOMP_SYNC_LIGHT. */
        if (!direct->dirty)
            refresh_surface(*direct);
        resolve_color(*direct);
        return direct->texture.get();
    }
    CachedTexture *refresh = nullptr;
    if (cloak_debug() && binding.source_bytes >= 1048576u)
        std::fprintf(stderr, "[CLOAKDBG] fallback src=%p %ux%u fmt=%X linear=%u pitch=%u (guest-RAM upload)\n",
                     (const void *)binding.source, binding.width, binding.height,
                     binding.format, binding.linear, binding.pitch);
    {
        GpuTimer hash_timer(gpu_timing.hash);
        gpu_timing.hash_bytes += binding.source_bytes;
        auto key_matches = [&](const CachedTexture &texture) {
            return texture.source == binding.source && texture.width == binding.width &&
                   texture.height == binding.height && texture.format == binding.format &&
                   texture.cube == binding.cube && texture.depth == binding.depth &&
                   texture.linear == binding.linear &&
                   /* a swizzled texture has none: the binding's is the last linear one's */
                   (texture.pitch == binding.pitch || !binding.linear) &&
                   texture.face_stride == binding.face_stride && texture.mip_levels == levels &&
                   texture.source_snapshot.size() == binding.source_bytes;
        };
        auto check = [&](CachedTexture &texture) -> gfx::Texture * {
            /* Already compared this entry this frame: the verdict still holds -- unless a
             * GPU blit overwrote it since, which forces a fresh compare. */
            if (tex_validate_once() && !texture.force_validate &&
                    texture.validated_serial == s_texture_validate_serial)
                return drawn_image(texture);
            gpu_timing.memcmp_bytes += binding.source_bytes;
            if (hash_debug() && binding.source_bytes >= 262144u) {
                static std::vector<uintptr_t> seen;
                if (seen.size() < 64 && std::find(seen.begin(), seen.end(), (uintptr_t)binding.source) == seen.end()) {
                    seen.push_back((uintptr_t)binding.source);
                    const Surface *match = nullptr;
                    for (const auto &surface : surfaces)
                        if (surface.memory == binding.source) { match = &surface; break; }
                    std::fprintf(stderr, "[HASHDBG] src=0x%08llX bytes=%llu %ux%u fmt=%X linear=%u pitch=%u; surface=%s",
                                 (unsigned long long)(uintptr_t)binding.source,
                                 (unsigned long long)binding.source_bytes,
                                 binding.width, binding.height, binding.format, binding.linear, binding.pitch,
                                 match ? "yes" : "no");
                    if (match)
                        std::fprintf(stderr, " (w%u h%u pitch%u dirty%u)",
                                     match->width, match->height, match->pitch, (unsigned)match->dirty);
                    std::fprintf(stderr, "\n");
                }
            }
            if (std::memcmp(texture.source_snapshot.data(), binding.source, binding.source_bytes) == 0) {
                texture.validated_serial = s_texture_validate_serial;
                texture.force_validate = false;
                return drawn_image(texture);
            }
            refresh = &texture;
            return nullptr;
        };
        if (texture_index_count != textures.size()) rebuild_texture_index();
        /* key_matches includes source equality, so only same-source entries can
         * match: a multimap bounds the search to that bucket instead of the
         * whole cache. */
        auto range = texture_index_by_source.equal_range(binding.source);
        int candidates = 0;
        for (auto it = range.first; it != range.second; ++it) {
            candidates++;
            gpu_timing.scan_steps++;
            if (!key_matches(textures[it->second])) continue;
            if (auto *view = check(textures[it->second])) return view;
            break;
        }
        if (candidates > 1) gpu_timing.scan_fallbacks++;
    }
    /* Its bytes changed, and what is drawn for the old ones or the new is
     * another image: made afresh. */
    if (refresh && (refresh->replaced || refresh->file ||
                    (!file_textures.empty() && file_kind(binding) && file_for(binding, texture_hash(binding.source, binding.source_bytes))))) {
        textures.erase(textures.begin() + (refresh - textures.data()));
        texture_index_count = (size_t)-1;
        refresh = nullptr;
    }
    GpuTimer upload_timer(gpu_timing.upload);
    uint32_t faces = binding.cube ? 6 : 1;
    gfx::Format format = binding.format == 0xC ? gfx::Format::BC1 : binding.format == 0xE ? gfx::Format::BC2 :
                         binding.format == 0xF ? gfx::Format::BC3 : gfx::Format::BGRA8;
    uint32_t block_bytes = binding.format == 0xC ? 8 : 16;
    bool compressed = format != gfx::Format::BGRA8;
    if (compressed && (binding.width % 4 || binding.height % 4)) {
        compressed = false; format = gfx::Format::BGRA8;
    }
    if (binding.depth) {
        // Block-compressed resources are 2D; volumes need decoded texels.
        compressed = false;
        format = gfx::Format::RGBA8;
    }
    std::vector<std::vector<uint32_t>> pixels(faces * levels);
    std::vector<gfx::SubresourceData> data(faces * levels);
    uint64_t resource_bytes = 0;
    for (uint32_t face = 0; face < faces; face++) {
        uint64_t source_offset = (uint64_t)face * binding.face_stride;
        uint32_t width = binding.width, height = binding.height, depth = binding.depth ? binding.depth : 1;
        for (uint32_t level = 0; level < levels; level++) {
            uint32_t subresource = face * levels + level;
            if (compressed) {
                uint32_t row_bytes = ((width + 3) / 4) * block_bytes;
                uint64_t level_bytes = (uint64_t)row_bytes * ((height + 3) / 4);
                if (source_offset + level_bytes > binding.source_bytes ||
                    (binding.cube && source_offset + level_bytes > (uint64_t)(face + 1) * binding.face_stride)) return nullptr;
                data[subresource].data = binding.source + source_offset;
                data[subresource].row_pitch = row_bytes;
                data[subresource].slice_pitch = 0;
                resource_bytes += level_bytes;
                source_offset += level_bytes;
            } else {
                auto &image = pixels[subresource];
                image.resize((size_t)width * height * depth);
                /* Linear 32bpp textures (0x12 A8R8G8B8, 0x1E X8R8G8B8) dominate
                 * the per-frame re-uploads. The generic path calls the decode
                 * callback once per texel; for these the guest bytes are already
                 * in the target layout, so copy whole rows instead (0x1E only
                 * needs alpha forced). Swizzled/compressed/format-shuffled ones
                 * keep the callback. */
                bool bulk = binding.linear && !binding.cube && !binding.depth && levels == 1 &&
                            (binding.format == 0x12 || binding.format == 0x1E);
                /* Swizzled 32bpp (0x06 A8R8G8B8, 0x07 X8R8G8B8) is the largest
                 * per-frame re-upload. The generic path calls the decode callback
                 * per texel; bulk-unswizzle by Morton order instead. */
                bool swizzled32 = !binding.linear && !binding.cube && !binding.depth && levels == 1 &&
                            (binding.format == 0x06 || binding.format == 0x07) &&
                            width && height && !(width & (width - 1)) && !(height & (height - 1)) &&
                            (uint64_t)width * height * 4 <= binding.source_bytes;
                if (bulk) {
                    const uint8_t *base = (const uint8_t *)binding.source;
                    for (uint32_t row = 0; row < height; row++) {
                        const uint32_t *source = (const uint32_t *)(base + (size_t)row * binding.pitch);
                        uint32_t *destination = &image[(size_t)row * width];
                        if (binding.format == 0x12) std::memcpy(destination, source, (size_t)width * 4);
                        else for (uint32_t column = 0; column < width; column++)
                            destination[column] = source[column] | 0xFF000000u;
                    }
                } else if (swizzled32) {
                    xbox_unswizzle_rect(image.data(), binding.source, width, height, 4);
                    if (binding.format == 0x07)
                        for (size_t pixel = 0; pixel < image.size(); pixel++) image[pixel] |= 0xFF000000u;
                } else {
                for (uint32_t slice = 0; slice < depth; slice++)
                 for (uint32_t row = 0; row < height; row++)
                    for (uint32_t column = 0; column < width; column++) {
                        uint32_t *pixel = &image[((size_t)slice * height + row) * width + column];
                        bool decoded = binding.depth ? binding.decode_volume(binding.decode_context, level, column, row, slice, pixel) :
                            binding.decode_level ? binding.decode_level(binding.decode_context, face, level, column, row, pixel) :
                            binding.cube ? binding.decode_face(binding.decode_context, face, column, row, pixel) :
                                           binding.decode(binding.decode_context, column, row, pixel);
                        if (!decoded) {
                            static unsigned logged;
                            if (logged++ < 16)
                                std::fprintf(stderr, "[GPU] texture decode failed: fmt 0x%X %ux%u depth %u face %u level %u linear %u\n",
                                             binding.format, binding.width, binding.height, binding.depth, face, level, binding.linear);
                            gpu_timing.texture_decode_failures++;
                            return nullptr;
                        }
                        if (binding.depth) *pixel = (*pixel & 0xFF00FF00u) | ((*pixel & 255u) << 16) | ((*pixel >> 16) & 255u);
                    }
                }
                data[subresource].data = image.data(); data[subresource].row_pitch = width * 4;
                data[subresource].slice_pitch = width * height * 4;
                resource_bytes += (uint64_t)width * height * depth * 4;
            }
            if (width > 1) width >>= 1;
            if (height > 1) height >>= 1;
            if (depth > 1) depth >>= 1;
        }
    }
    if (refresh) {
        for (uint32_t subresource = 0; subresource < faces * levels; subresource++)
            gctx->update(refresh->image.get(), subresource, nullptr, data[subresource].data, data[subresource].row_pitch,
                         data[subresource].slice_pitch);
        refresh->source_snapshot.assign(binding.source, binding.source + binding.source_bytes);
        refresh->validated_serial = s_texture_validate_serial;
        gpu_timing.texture_updated++;
        gpu_timing.texture_update_bytes += resource_bytes;
        return refresh->image.get();
    }
    gfx::TextureDesc description;
    description.type = binding.depth ? gfx::TextureType::Volume : binding.cube ? gfx::TextureType::Cube : gfx::TextureType::Flat;
    description.width = binding.width; description.height = binding.height;
    description.depth = binding.depth ? binding.depth : 1;
    description.mips = levels; description.format = format;
    description.usage = gfx::Sampled;
    /* A replacement for this image (nv2a_gpu_replace_texture): drawn instead,
     * at its own size. */
    const TextureReplacement *replacement = nullptr;
    FileTexture *file = nullptr;
    if (!binding.cube && !binding.depth) {
        uint64_t hash = texture_hash(binding.source, binding.source_bytes);
        auto overridden = texture_overrides.find(hash);
        auto found = texture_replacements.find(hash);
        if (overridden != texture_overrides.end()) replacement = &overridden->second;
        else if (replacements_on && found != texture_replacements.end()) replacement = &found->second;
        if (replacement) {
            description.width = replacement->width; description.height = replacement->height;
            description.mips = replacement->levels; description.format = gfx::Format::BGRA8;
            data.assign(replacement->levels, gfx::SubresourceData{});
            const uint32_t *pixels = replacement->pixels.data();
            for (uint32_t level = 0; level < replacement->levels; level++) {
                uint32_t width = std::max(replacement->width >> level, 1u), height = std::max(replacement->height >> level, 1u);
                data[level].data = pixels; data[level].row_pitch = width * 4; data[level].slice_pitch = 0;
                pixels += (size_t)width * height;
            }
        }
        else if ((file = file_for(binding, hash)) != nullptr) ask_for_file(*file, hash, binding, levels);
        dump_texture(binding, hash);
        export_texture(binding, hash);
    }
    CachedTexture entry = {};
    entry.source = binding.source; entry.width = binding.width; entry.height = binding.height; entry.format = binding.format;
    entry.pitch = binding.pitch; entry.linear = binding.linear; entry.face_stride = binding.face_stride;
    entry.cube = binding.cube;
    entry.depth = binding.depth;
    entry.mip_levels = levels; entry.bytes = resource_bytes;
    entry.validated_serial = s_texture_validate_serial;
    entry.file = file;
    entry.replaced = replacement || (file && file->image);
    if (file && file->image) entry.image = file->image;
    else entry.image = gpu->create_texture(description, data.data());
    if (!entry.image) {
        gpu_timing.texture_create_failures++;
        return nullptr;
    }
    gpu_timing.texture_created++;
    entry.source_snapshot.assign(binding.source, binding.source + binding.source_bytes);
    entry.bytes += entry.source_snapshot.size();
    uint64_t cache_bytes = entry.bytes;
    for (const auto &cached : textures) cache_bytes += cached.bytes;
    while (!textures.empty() && (textures.size() >= 1024 || cache_bytes > 256ull * 1024 * 1024)) {
        cache_bytes -= textures.front().bytes;
        textures.erase(textures.begin());
        gpu_timing.texture_evicted++;
    }
    textures.push_back(std::move(entry));
    texture_index_count = (size_t)-1;
    gpu_timing.texture_cache_entries = textures.size();
    gpu_timing.texture_cache_bytes = cache_bytes;
    return drawn_image(textures.back());
}

/* A texture the title will draw with, made now (nv2a_pb_exec.c, between
 * frames). Not one that lies in a target: that is read from the target. */
extern "C" int nv2a_gpu_preload_texture(const Nv2aGpuTexture *binding)
{
    GpuTimer timer(gpu_timing.preload);
    uintptr_t begin = (uintptr_t)binding->source, end = begin + binding->source_bytes;
    if (!gpu || binding->shadow) return 0;
    for (auto &surface : surfaces)
        if (begin < (uintptr_t)surface.memory + (size_t)surface.pitch * surface.height && end > (uintptr_t)surface.memory) return 0;
    for (auto &surface : depth_surfaces)
        if (begin < (uintptr_t)surface.memory + (size_t)surface.pitch * surface.height && end > (uintptr_t)surface.memory) return 0;
    file_preload = GetTickCount64();
    /* Room for what the frames themselves need: the cache drops its oldest. */
    if (textures.size() >= 960 || gpu_timing.texture_cache_bytes > 224ull * 1024 * 1024) return 0;
    uint64_t before = gpu_timing.texture_created;
    get_texture(*binding, Surface{});
    if (gpu_timing.texture_created == before) return 0;
    gpu_timing.textures_preloaded++;
    return 1;
}

/* An NV2A blend factor; false when it has none. */
static bool blend_factor(uint32_t value, bool alpha, gfx::Blend &result)
{
    using B = gfx::Blend;
    switch (value) {
    case 0: result = B::Zero; return true;
    case 1: result = B::One; return true;
    case 0x300: result = alpha ? B::SrcAlpha : B::SrcColor; return true;
    case 0x301: result = alpha ? B::InvSrcAlpha : B::InvSrcColor; return true;
    case 0x302: result = B::SrcAlpha; return true;
    case 0x303: result = B::InvSrcAlpha; return true;
    case 0x304: result = B::DestAlpha; return true;
    case 0x305: result = B::InvDestAlpha; return true;
    case 0x306: result = alpha ? B::DestAlpha : B::DestColor; return true;
    case 0x307: result = alpha ? B::InvDestAlpha : B::InvDestColor; return true;
    case 0x308: result = alpha ? B::One : B::SrcAlphaSat; return true;
    case 0x8001: result = B::Factor; return true;
    case 0x8002: result = B::InvFactor; return true;
    default: return false;
    }
}

static bool make_blend(const Nv2aGpuDraw &state, gfx::BlendDesc &target)
{
    target = gfx::BlendDesc{};
    target.enable = state.blend_enable != 0;
    target.write_mask = (uint8_t)(((state.color_mask & 0x10000) ? 1u : 0u) | ((state.color_mask & 0x100) ? 2u : 0u) |
                                  ((state.color_mask & 1) ? 4u : 0u) | ((state.color_mask & 0x1000000) ? 8u : 0u));
    bool source = blend_factor(state.blend_source, false, target.source);
    bool destination = blend_factor(state.blend_destination, false, target.destination);
    blend_factor(state.blend_source, true, target.source_alpha);
    blend_factor(state.blend_destination, true, target.destination_alpha);
    switch (state.blend_equation) {
    case 0x8006: target.operation = gfx::BlendOp::Add; break;
    case 0x800A: target.operation = gfx::BlendOp::Subtract; break;
    case 0x800B: target.operation = gfx::BlendOp::RevSubtract; break;
    case 0x8007: target.operation = gfx::BlendOp::Min; break;
    case 0x8008: target.operation = gfx::BlendOp::Max; break;
    default: if (state.blend_enable) return false; target.operation = gfx::BlendOp::Add;
    }
    if (state.blend_enable && (!source || !destination)) return false;
    if (!state.blend_enable)
        target.source = target.destination = target.source_alpha = target.destination_alpha = gfx::Blend::One;
    target.operation_alpha = target.operation;
    return true;
}

/* An NV2A stencil operation; false when it has none. */
static bool stencil_operation(uint32_t operation, gfx::StencilOp *result = nullptr)
{
    using S = gfx::StencilOp;
    S value;
    switch (operation) {
    case 0x1E00: value = S::Keep; break;
    case 0: value = S::Zero; break;
    case 0x1E01: value = S::Replace; break;
    case 0x1E02: value = S::IncrSat; break;
    case 0x1E03: value = S::DecrSat; break;
    case 0x150A: value = S::Invert; break;
    case 0x8507: value = S::Incr; break;
    case 0x8508: value = S::Decr; break;
    default: return false;
    }
    if (result) *result = value;
    return true;
}

static bool texture_address(uint32_t address, gfx::Address &result)
{
    switch (address) {
    case 0: case 3: result = gfx::Address::Clamp; return true;
    case 1: result = gfx::Address::Wrap; return true;
    case 2: result = gfx::Address::Mirror; return true;
    case 4: case 5: result = gfx::Address::Border; return true;
    default: return false;
    }
}

static std::atomic<UINT> forced_anisotropy{1};

/* Anisotropic filtering, 1 (the title's own) to 16; any thread. */
extern "C" void nv2a_gpu_set_anisotropy(int level)
{
    forced_anisotropy.store(level >= 16 ? 16u : level >= 8 ? 8u : level >= 4 ? 4u : level >= 2 ? 2u : 1u);
}

static bool make_sampler(const Nv2aGpuTexture &binding, gfx::Ref<gfx::Sampler> &result, float finer = 0);

/* Screen refraction particles, rather than bump-mapped water or materials:
 * alpha-blended, no depth writes, reading a small rendered colour copy.
 * Match the copy's live surface as well as its dimensions; a static texture
 * of the same size must never be hidden by the heat-haze setting. */
static uint32_t heat_haze_stages(const Nv2aGpuDraw &state)
{
    if (!state.color || !state.blend_enable || state.depth_mask ||
        state.blend_source != 0x302 || state.blend_destination != 0x303 ||
        state.topology != NV2A_GPU_TOPOLOGY_TRIANGLES) return 0;
    uint32_t result = 0;
    for (uint32_t stage = 1; stage < 4; stage++) {
        uint32_t mode = (state.stage_program >> (stage * 5)) & 31u;
        const auto &binding = state.textures[stage];
        if ((mode != 6 && mode != 7) || binding.disabled || binding.shadow || binding.cube || binding.depth ||
            !binding.source || !binding.width || !binding.height || binding.width > 512 || binding.height > 512 ||
            (binding.format != 0x06 && binding.format != 0x07 && binding.format != 0x12 && binding.format != 0x1E)) continue;
        for (const auto &surface : surfaces)
            if (surface.memory == binding.source && surface.width == binding.width && surface.height == binding.height &&
                surface.pitch == (binding.linear ? binding.pitch : binding.width * 4u)) {
                result |= 1u << stage;
                break;
            }
    }
    return result;
}

/* This legacy black-ring layer exposes an opaque rectangular backdrop at
 * the end of Turok's cube burst. Enhanced omits that layer, including its
 * dark halo; the other burst particles and Xbox mode are retained. */
static bool dark_matter_overlay(const Nv2aGpuDraw &state)
{
    const auto &binding = state.textures[0];
    return heat_haze_sharp() && state.depth_enable && !state.depth_mask &&
        state.blend_enable && state.blend_source == 0x302 && state.blend_destination == 0x303 &&
        binding.format == 0x0E && binding.width == 128 && binding.height == 128 &&
        binding.source && binding.source_bytes >= 16384 &&
        texture_hash(binding.source, 16384) == 0xAEC26B706124FAE3ull;
}

/* A texture whose texels offset a later stage's lookup (BUMPENVMAP, modes 6
 * and 7) read point-sampled: each texel moves a square of the screen by one
 * amount, so a heat haze (Turok Evolution's flamethrower: a 128x128 noise
 * map over a 256x256 copy of the screen) breaks into hard-edged blocks, the
 * sharper the higher the render scale. Read filtered instead, the offsets
 * blend and the haze ripples. That is not the original look -- the console
 * draws the blocks too -- so it is a choice: nv2a_gpu_set_heat_haze. */
static bool bump_source_smoothing(const Nv2aGpuDraw *state, uint32_t stage, const Nv2aGpuTexture &binding,
                                  Nv2aGpuTexture &smoothed)
{
    if (heat_haze_mode() != 1 && !heat_haze_sharp()) return false;
    bool source = false;
    for (uint32_t later = stage + 1; later < 4 && !source; later++) {
        uint32_t mode = (state->stage_program >> (later * 5)) & 31u;
        uint32_t from = later == 1 ? 0 : (state->shader_other_stage_input >> (later * 4 + 8)) & 15u;
        source = (mode == 6 || mode == 7) && from == stage;
    }
    if (!source) return false;
    uint32_t minimum = (binding.filter >> 16) & 255u, maximum = (binding.filter >> 24) & 15u;
    /* point -> linear: MIN 1 -> 2, 3 -> 4, 5 -> 6; MAG 1 -> 2 */
    uint32_t smooth_minimum = minimum == 1 || minimum == 3 || minimum == 5 ? minimum + 1 : minimum;
    uint32_t smooth_maximum = maximum == 1 ? 2u : maximum;
    if (smooth_minimum == minimum && smooth_maximum == maximum) return false;
    smoothed = binding;
    smoothed.filter = (binding.filter & ~0x0FFF0000u) | (smooth_maximum << 24) | (smooth_minimum << 16);
    return true;
}

/* `finer`: the image drawn has this many mip levels above the title's own. */
static bool make_sampler(const Nv2aGpuTexture &binding, gfx::Ref<gfx::Sampler> &result, float finer)
{
    uint32_t minimum = (binding.filter >> 16) & 255u, maximum = (binding.filter >> 24) & 15u;
    if (!minimum) minimum = 1;
    if (!maximum) maximum = 1;
    /* The 2D convolution kernels (MIN 7 CONVOLUTION_2D_LOD0, MAG 4
     * CONVOLUTION_2D) have no D3D11 sampler. Xbox D3D uses them to resolve an
     * anti-aliased surface into the displayed one (Turok Evolution's
     * 1280x480 -> 640x480 present, filter 0x04072000); rejecting them dropped
     * that draw, so nothing reached the screen. Bilinear is the nearest
     * built-in equivalent. */
    if (minimum == 7) minimum = 2;
    if (maximum == 4) maximum = 2;
    if (minimum > 6 || maximum > 2) return false;
    gfx::SamplerDesc description;
    if (!texture_address(binding.address_u, description.u) || !texture_address(binding.address_v, description.v) ||
        !texture_address(binding.address_w, description.w)) return false;
    description.min = minimum == 2 || minimum == 4 || minimum == 6 ? gfx::Filter::Linear : gfx::Filter::Point;
    description.mag = maximum == 2 ? gfx::Filter::Linear : gfx::Filter::Point;
    description.mip = minimum >= 5 ? gfx::Filter::Linear : gfx::Filter::Point;
    int32_t bias = (int32_t)(binding.filter & 0x1FFFu);
    if (bias & 0x1000) bias -= 0x2000;
    description.mip_bias = (float)bias / 256.0f;
    if (description.mip_bias > 15.99f) return false;
    uint32_t anisotropy = binding.control0_valid ? 1u << ((binding.control0 >> 4) & 3u) : 1u;
    /* Anisotropic filtering asked for by the player (nv2a_gpu_set_anisotropy),
     * on mipmapped, linearly filtered textures: the title's, not its 2D. */
    UINT forced = forced_anisotropy.load();
    if (forced > anisotropy && maximum == 2 && minimum == 6) anisotropy = forced;
    if (anisotropy > 1) {
        if (maximum != 2 || (minimum != 2 && minimum != 6)) return false;
        description.anisotropy = anisotropy;
    }
    if (minimum <= 2) {
        description.min_lod = description.max_lod = 0;
    } else if (binding.control0_valid) {
        description.min_lod = (float)((binding.control0 >> 18) & 0xFFFu) / 256.0f;
        description.max_lod = (float)((binding.control0 >> 6) & 0xFFFu) / 256.0f;
        if (description.min_lod > description.max_lod) return false;
    }
    if (finer > 0) {
        /* The title's own levels are that much further down; one it draws
         * without any gets those above its size. */
        if (minimum == 2) description.mip = gfx::Filter::Linear;
        if (minimum != 1) description.max_lod += finer;
        if (description.min_lod > 0) description.min_lod += finer;
    }
    nv_cpu_unpack_argb(binding.border_color, description.border);
    std::array<uint32_t,10> key = {(uint32_t)description.min | (uint32_t)description.mag << 1 | (uint32_t)description.mip << 2,
        (uint32_t)description.u, (uint32_t)description.v, (uint32_t)description.w, binding.filter & 0x1FFFu,
        minimum > 2 && binding.control0_valid ? (binding.control0 >> 18) & 0xFFFu : 0,
        minimum <= 2 ? 0 : binding.control0_valid ? (binding.control0 >> 6) & 0xFFFu : UINT32_MAX,
        binding.border_color, anisotropy, (uint32_t)(finer * 256.0f)};
    for (const auto &entry : sampler_cache)
        if (entry.key == key) { result = entry.state; return true; }
    if (!(result = gpu->create_sampler(description))) return false;
    if (sampler_cache.size() >= 256) sampler_cache.clear();
    sampler_cache.push_back({key, result});
    gpu_timing.sampler_created++;
    return true;
}

static bool make_rasterizer(const Nv2aGpuDraw &state, gfx::RasterDesc &description)
{
    uint32_t front = state.front_face ? state.front_face : 0x900;
    uint32_t front_fill = state.polygon_front ? state.polygon_front : 0x1B02;
    uint32_t back_fill = state.polygon_back ? state.polygon_back : 0x1B02;
    if (front != 0x900 && front != 0x901) return false;
    description = gfx::RasterDesc{};
    description.cull = gfx::Cull::None;
    if (state.cull_enable && state.topology == NV2A_GPU_TOPOLOGY_TRIANGLES) {
        switch (state.cull_face) {
        case 0x404: description.cull = gfx::Cull::Front; break;
        case 0x405: description.cull = gfx::Cull::Back; break;
        case 0x408: break;
        default: return false;
        }
    }
    if (state.topology != NV2A_GPU_TOPOLOGY_TRIANGLES) front_fill = back_fill = 0x1B02;
    uint32_t fill = description.cull == gfx::Cull::Front ? back_fill : front_fill;
    if (description.cull == gfx::Cull::None && front_fill != back_fill && !(state.cull_enable && state.cull_face == 0x408)) return false;
    if (fill != 0x1B01 && fill != 0x1B02) return false;
    description.wireframe = fill == 0x1B01;
    description.front_counter_clockwise = front == 0x901;
    description.scissor = true; description.depth_clip = false;
    return true;
}

static bool rectangle_contains(const gfx::Rect &outer, const gfx::Rect &inner)
{
    return outer.left <= inner.left && outer.top <= inner.top &&
           outer.right >= inner.right && outer.bottom >= inner.bottom;
}

static void configure_window_clip(const Nv2aGpuDraw &state, Constants &constants, gfx::Rect &clip)
{
    if (!state.window_clip_valid || clip.left >= clip.right || clip.top >= clip.bottom) return;
    std::array<gfx::Rect,8> rectangles = {};
    uint32_t count = 0;
    for (uint32_t rectangle = 0; rectangle < 8; rectangle++) {
        uint32_t horizontal = state.window_clip_horizontal[rectangle];
        uint32_t vertical = state.window_clip_vertical[rectangle];
        /* Guest maxima are inclusive; native scissors and shader boxes are half-open. */
        gfx::Rect region = {(LONG)(horizontal & 4095u), (LONG)(vertical & 4095u),
                            (LONG)(((horizontal >> 16) & 4095u) + 1),
                            (LONG)(((vertical >> 16) & 4095u) + 1)};
        region.left = std::max(region.left, clip.left); region.top = std::max(region.top, clip.top);
        region.right = std::min(region.right, clip.right); region.bottom = std::min(region.bottom, clip.bottom);
        if (region.left >= region.right || region.top >= region.bottom) continue;
        bool contained = false;
        for (uint32_t previous = 0; previous < count; previous++)
            contained |= rectangle_contains(rectangles[previous], region);
        if (contained) continue;
        for (uint32_t previous = 0; previous < count;) {
            if (rectangle_contains(region, rectangles[previous])) rectangles[previous] = rectangles[--count];
            else previous++;
        }
        rectangles[count++] = region;
    }
    if (!count) {
        if (!state.window_clip_type) { clip.right = clip.left; clip.bottom = clip.top; }
        return;
    }
    if (!state.window_clip_type && count == 1) { clip = rectangles[0]; return; }
    if (state.window_clip_type && count == 1 && rectangle_contains(rectangles[0], clip)) {
        clip.right = clip.left; clip.bottom = clip.top;
        return;
    }
    constants.window_clip_control[0] = state.window_clip_type ? 2u : 1u;
    constants.window_clip_control[1] = count;
    for (uint32_t rectangle = 0; rectangle < count; rectangle++) {
        const auto &region = rectangles[rectangle];
        constants.window_clip_rects[rectangle][0] = (uint32_t)region.left;
        constants.window_clip_rects[rectangle][1] = (uint32_t)region.top;
        constants.window_clip_rects[rectangle][2] = (uint32_t)region.right;
        constants.window_clip_rects[rectangle][3] = (uint32_t)region.bottom;
    }
    if (!state.window_clip_type) {
        clip = rectangles[0];
        for (uint32_t rectangle = 1; rectangle < count; rectangle++) {
            clip.left = std::min(clip.left, rectangles[rectangle].left);
            clip.top = std::min(clip.top, rectangles[rectangle].top);
            clip.right = std::max(clip.right, rectangles[rectangle].right);
            clip.bottom = std::max(clip.bottom, rectangles[rectangle].bottom);
        }
    }
}

/* Whether a 3D draw's view is as the title makes it for 4:3: of a part of the
 * screen, or with a unit as many pixels across as up. In one widened for the
 * target it is that many fewer across. */
static bool view_not_widened(const Nv2aGpuDraw &state, const float (*constants)[4], int projection, float widened)
{
    if (state.clip_width * 10 < state.width * 9) return true;
    if (projection + 4 > 192) return false;
    const float (*rows)[4] = constants + projection, *w = rows[3];
    const float forward = w[0] * w[0] + w[1] * w[1] + w[2] * w[2];
    if (!(forward > 1e-12f)) return false;
    float focal[2];
    for (int row = 0; row < 2; row++) {
        const float centre = (rows[row][0] * w[0] + rows[row][1] * w[1] + rows[row][2] * w[2]) / forward;
        float sum = 0;
        for (int component = 0; component < 3; component++) {
            const float beside = rows[row][component] - centre * w[component];
            sum += beside * beside;
        }
        focal[row] = std::sqrt(sum) * (state.vertex_program ? std::fabs(constants[58][row]) : 1.0f);
    }
    return focal[0] * widened > focal[1] * (1 + widened) * 0.5f;
}

/* A box in a wide target's pixels, moved to the middle 4:3 with the page laid
 * out there (wide_layout). One as wide as the target stays: what goes on past
 * the middle is to be seen. One at a single edge is a small box that slides
 * in and was cut there; it moves whole, or its contents (a gauge's repeating
 * fill) would run on to the real edge. */
static void layout_box(int32_t &left, int32_t &right, uint32_t target_width, float widened)
{
    const float centre = (float)target_width * 0.5f;
    if (left <= 0 && right >= (int32_t)target_width) return;
    left = (int32_t)std::floor(centre + ((float)left - centre) / widened);
    right = (int32_t)std::ceil(centre + ((float)right - centre) / widened);
}

static bool clear_target_rectangle(const Nv2aGpuDraw &state, Surface *surface, DepthSurface *depth,
                                   bool clear_depth, bool clear_stencil, uint32_t color, uint32_t depth_value)
{
    struct ClearPipeline {
        gfx::Ref<gfx::VertexInput> vertex;
        gfx::Ref<gfx::Shader> pixel;
    };
    static ClearPipeline pipeline;
    if (!pipeline.vertex) {
        static const char source[] =
            "cbuffer ClearConstants:register(b0){float4 clearColor;float4 clearDepth;};"
            "float4 vs(uint id:SV_VertexID):SV_Position{"
            "float2 p=id==0?float2(-1,-1):id==1?float2(-1,3):float2(3,-1);return float4(p,clearDepth.x,1);}"
            "float4 ps():SV_Target{return clearColor;}";
        ClearPipeline created;
        created.vertex = make_vertex_input(source, sizeof source - 1, "NV2A clear", "vs");
        created.pixel = make_shader(gfx::Stage::Pixel, source, sizeof source - 1, "NV2A clear", "ps");
        if (!created.vertex || !created.pixel) {
            std::fprintf(stderr, "[GPU] rectangle clear shaders unavailable\n");
            return false;
        }
        pipeline = std::move(created);
    }
    const float constants[8] = {
        (float)((color >> 16) & 255u) / 255.0f, (float)((color >> 8) & 255u) / 255.0f,
        (float)(color & 255u) / 255.0f, (float)(color >> 24) / 255.0f,
        state.depth_format == 1 ? (float)(depth_value & 65535u) / 65535.0f :
            (float)(depth_value >> 8) / 16777215.0f, 0, 0, 0
    };
    gfx::Upload upload = gctx->upload(gfx::UploadKind::Constants, sizeof constants, 256);
    if (!upload.cpu) return target_operation_succeeded("rectangle clear", "upload constants", false);
    std::memcpy(upload.cpu, constants, sizeof constants);
    gfx::Texture *empty[12] = {};
    gctx->set_textures(0, 12, empty);
    gfx::Texture *target = nullptr, *depth_target = nullptr;
    bind_draw_targets(surface, depth, target, depth_target);
    gctx->set_targets(surface ? target : nullptr, depth_target);
    gfx::BlendDesc blend;
    blend.write_mask = surface ? 0xF : 0;
    gctx->set_blend(blend);
    gfx::DepthDesc depth_state;
    depth_state.depth_enable = depth_state.depth_write = clear_depth;
    depth_state.depth_compare = gfx::Compare::Always;
    depth_state.stencil_enable = clear_stencil;
    depth_state.front.compare = gfx::Compare::Always;
    depth_state.front.pass = gfx::StencilOp::Replace;
    depth_state.back = depth_state.front;
    gctx->set_depth(depth_state, depth_value & 255u);
    gctx->set_input(pipeline.vertex.get());
    gctx->set_topology(gfx::Topology::Triangles);
    gctx->set_shader(gfx::Stage::Pixel, pipeline.pixel.get());
    gctx->set_shader(gfx::Stage::Geometry, nullptr);
    gctx->set_constants(gfx::VertexStage | gfx::PixelStage, 0, upload);
    /* The rectangle is the title's; the target may be larger by the render scale. */
    uint32_t guest_width = surface ? surface->width : depth->width, guest_height = surface ? surface->height : depth->height;
    uint32_t texture_width = surface ? surface->texture_width : depth->texture_width;
    uint32_t texture_height = surface ? surface->texture_height : depth->texture_height;
    gfx::Rect clip = {(int32_t)scale_edge((LONG)state.clip_x, guest_width, texture_width),
                      (int32_t)scale_edge((LONG)state.clip_y, guest_height, texture_height),
                      (int32_t)scale_edge((LONG)(state.clip_x + state.clip_width), guest_width, texture_width),
                      (int32_t)scale_edge((LONG)(state.clip_y + state.clip_height), guest_height, texture_height)};
    const float widened = ((float)texture_width / (float)guest_width) / ((float)texture_height / (float)guest_height);
    if (wide_layout && widened > 1.001f) layout_box(clip.left, clip.right, texture_width, widened);
    gfx::RasterDesc raster;
    raster.scissor = true;
    gctx->set_raster(raster);
    gctx->set_viewport({0, 0, (float)scale_edge((LONG)state.width, guest_width, texture_width),
                        (float)scale_edge((LONG)state.height, guest_height, texture_height), 0, 1});
    gctx->set_scissor(clip);
    gctx->draw(3, 0);
    return true;
}

/* Geometry cache. A vertex-program batch's packed vertices and indices are
 * a pure function of its vertex data, formats and index list, which the
 * executor keys (nv2a_pb_exec.c, gpu_geometry_key). Dense scenes draw the
 * same few meshes -- plants, rocks -- hundreds of times a frame, and each
 * draw converted and uploaded the same vertices again, on one thread. A key
 * seen twice is kept here as an immutable buffer; later draws with that key
 * bind it and skip the conversion and the upload. The executor sets the
 * hint just before nv2a_gpu_draw (same thread); the draw consumes it. */
struct CachedGeometry {
    gfx::Ref<gfx::Buffer> buffer;
    UINT stride = 0, count = 0, index_count = 0, index_offset = 0, bytes = 0;
    uint64_t last_use = 0;
};
static std::unordered_map<uint64_t, CachedGeometry> geometry_cache;
static uint64_t geometry_clock, geometry_cache_bytes;
static uint64_t geometry_hint_key;
static int geometry_hint_mode;   /* 0 none, 1 draw the cached copy, 2 keep this one */
static const uint64_t kGeometryCacheBytes = 384ull << 20;
static const size_t kGeometryCacheEntries = 32768;

static void geometry_cache_trim()
{
    /* Drop what has not been drawn for a while (counted in look-ups, not
     * frames); if that is not enough, start over. */
    uint64_t horizon = geometry_clock > 200000 ? geometry_clock - 200000 : 0;
    for (auto it = geometry_cache.begin(); it != geometry_cache.end();) {
        if (it->second.last_use < horizon) {
            geometry_cache_bytes -= it->second.bytes;
            it = geometry_cache.erase(it);
        } else ++it;
    }
    if (geometry_cache.size() >= kGeometryCacheEntries || geometry_cache_bytes >= kGeometryCacheBytes) {
        geometry_cache.clear();
        geometry_cache_bytes = 0;
    }
}

extern "C" int nv2a_gpu_geometry_find(uint64_t key, uint32_t *count, uint32_t *index_count)
{
    auto it = geometry_cache.find(key);
    geometry_clock++;
    if (it == geometry_cache.end()) return 0;
    it->second.last_use = geometry_clock;
    *count = it->second.count;
    *index_count = it->second.index_count;
    return 1;
}

extern "C" void nv2a_gpu_geometry_hint(uint64_t key, int mode)
{
    geometry_hint_key = key;
    geometry_hint_mode = mode;
}

extern "C" void nv2a_gpu_geometry_stats(uint64_t *hits, uint64_t *stores, uint64_t *entries, uint64_t *bytes)
{
    *hits = gpu_timing.geometry_cache_hits;
    *stores = gpu_timing.geometry_cache_stores;
    *entries = geometry_cache.size();
    *bytes = geometry_cache_bytes;
}

/* ── Temporal anti-aliasing (nv2a_gpu_set_taa) ─────────────────────────────
 *
 * MSAA smooths the edges of triangles and (with alpha coverage) of alpha-tested
 * leaves, but not what flickers inside them: grass blades a pixel wide, thin
 * branches, fine texture detail, which shimmer as the camera moves. Temporal
 * AA spreads each pixel's samples over frames instead: every 3D draw into the
 * scene is moved by a different sub-pixel offset each frame (the jitter), and
 * the finished scene is blended with the frames before, found where each
 * pixel was a frame ago (its motion) and kept within the colours around it
 * now, so what moved or appeared does not leave a trail.
 *
 * The Xbox never made motion vectors, so each draw finds its own: the vertex
 * stage runs again with the constants (matrices, bones) the same draw had the
 * frame before, and the difference of the two positions is written to a
 * second target, the motion target. "The same draw" is the one with the same
 * vertex program and geometry; of several alike (a clump of grass drawn
 * twenty times), the one whose projection was nearest (taa_previous).
 * A draw not found takes the constants of the last frame's first draw with its
 * program, which for the world (all one matrix) is the camera's motion.
 * Blended draws (smoke, fire, glows) write no motion: the surface behind keeps
 * its own.
 *
 * The scene is the first screen-shaped surface a frame draws 3D into (Turok
 * Evolution's is its 1280x480 antialiased back buffer, filtered down into
 * the 640x480 one it presents). Its 3D draws are jittered until the first 2D
 * draw into it (the HUD, text, a fade), the first draw that samples it (the
 * filter down), or the flip; that is where the scene is resolved, so the HUD
 * is drawn sharp over the result and stays out of the history. 3D drawn
 * after that point in the frame is drawn as the title draws it. RECOMP_TAA=1 turns it on at start
 * (the setting from then on); RECOMP_TAA_TRACE=1 reports every 5 s. */
static std::atomic<int> taa_setting{-1};

extern "C" void nv2a_gpu_allow_dlaa(int allowed)
{
    dlaa_wanted.store(allowed != 0, std::memory_order_relaxed);
    if (!allowed) dlaa_allowed.store(false, std::memory_order_relaxed);
}

/* 0 off, 1 the TAA here, 2 NVIDIA DLSS (DLAA) through dlss_bridge.dll,
 * which falls back to the TAA here when it cannot run, 3 SMAA (smaa_resolve):
 * nothing temporal, but done to the scene at the same place, before the HUD. */
extern "C" void nv2a_gpu_set_taa(int mode)
{
    taa_setting.store(mode <= 0 ? 0 : mode == 1 || mode == 3 ? mode : 2);
}

static struct {
    gfx::Ref<gfx::VertexInput> vertex;
    gfx::Ref<gfx::Shader> pixel[2];   /* motion single-sampled, multisampled */
    gfx::Ref<gfx::Shader> sharpen;    /* history to scene */
    gfx::Ref<gfx::Sampler> sampler;
    bool failed = false;
    /* The motion target: R16G16 float, as large as the scene and with its samples. */
    gfx::Ref<gfx::Texture> motion;
    UINT motion_width = 0, motion_height = 0, motion_samples = 0;
    /* The resolved frames, ping-ponged: one read, one written. */
    gfx::Ref<gfx::Texture> history[2];
    UINT history_width = 0, history_height = 0;
    int history_index = 0;
    uint64_t history_frame = 0;   /* surface_frame_serial of the last resolve */
    uint64_t dlaa_frame = 0;      /* last successful DLAA frame, independent of TAA */
    gfx::Ref<gfx::Texture> input;   /* the scene as drawn, read while the scene is written */
} taa;

static struct {
    const uint8_t *scene = nullptr;   /* this frame's scene surface */
    const uint8_t *scene_depth = nullptr;   /* the depth its 3D draws used (DLSS) */
    bool pending = false, resolved = false, motion_ready = false;
    uint32_t jitter_index = 0;
    bool smaa = false;      /* this frame's scene is SMAA's: no jitter, no motion */
    float jitter[2] = {};   /* this frame's offset in target pixels */
    /* trace */
    uint64_t draws = 0, motion_draws = 0, matched = 0, by_program = 0, unmatched = 0, late_3d = 0;
    uint64_t resolves_2d = 0, resolves_sampled = 0, resolves_flip = 0, frames = 0;
} taa_frame;

static int taa_mode()
{
    int setting = taa_setting.load(std::memory_order_relaxed);
    if (setting < 0) {
        const char *value = std::getenv("RECOMP_TAA");
        /* RECOMP_TAA=1 the TAA here, =2 DLSS, =3 SMAA. */
        setting = !value || !*value || std::strcmp(value, "0") == 0 ? 0 : std::atoi(value) == 3 ? 3 : std::atoi(value) >= 2 ? 2 : 1;
        int expected = -1;
        taa_setting.compare_exchange_strong(expected, setting);
        setting = taa_setting.load();
    }
    return setting;
}

static bool taa_active()
{
    int setting = taa_mode();
    /* Each draw's constants of the frame before go beside its own (cbuffer b2). */
    return (setting == 1 || setting == 2) && gpu && gpu->capabilities().constant_offsets && !taa.failed;
}

/* SMAA 1x: its three passes' targets and the two tables it looks areas up in. */
static struct {
    gfx::Ref<gfx::Shader> edge, weight, blend;
    gfx::Ref<gfx::Texture> area, search, input, edges, weights;
    gfx::Ref<gfx::Sampler> linear, point;
    bool failed = false;
} smaa;

static bool smaa_active()
{
    return taa_mode() == 3 && gpu && !smaa.failed;
}

static bool taa_trace()
{
    static const bool trace = std::getenv("RECOMP_TAA_TRACE") != nullptr;
    return trace;
}

static bool taa_scene_surface(const Surface &surface)
{
    return screen_shaped(surface.width, surface.height);
}

/* NVIDIA DLSS as DLAA (input and output the scene's own size), for the
 * setting's value 2. NVIDIA's SDK lives in dlss_bridge.dll beside the program
 * (the game's src/dlss_bridge.cpp, with NVIDIA's nvngx_dlss.dll), loaded the
 * first time DLSS is wanted; without it, or on a GPU that cannot run DLSS,
 * the TAA here runs instead. It takes this TAA's inputs: the scene before the
 * HUD (the snapshot), its jitter, the motion target (texture-coordinate
 * offsets, now minus then, which the scale turns into DLSS's pixels, then
 * minus now) and the scene's depth, copied to R32_FLOAT. Its result goes
 * into the history texture and from there back into the scene, as the TAA's
 * does. Single-sampled only: the settings turn MSAA off with it.
 * RECOMP_DLSS_JITTER_SIGN=-1 flips the jitter handed to it. */
typedef int (*DlssInit)(ID3D11Device *, const wchar_t *);
/* On the Direct3D 12 renderer: the bridge records DLSS on the backend's list. */
typedef int (*DlssInitLayer)(ID3D11Device *, const wchar_t *, const Nv2aD3D12Access *);
/* On the Vulkan renderer: in the backend's command buffer. */
typedef int (*DlssInitVulkan)(ID3D11Device *, const wchar_t *, const Nv2aVulkanAccess *);
typedef int (*DlssEvaluate)(ID3D11DeviceContext *, ID3D11Resource *, ID3D11Resource *, ID3D11Resource *,
                            ID3D11Resource *, unsigned, unsigned, float, float, float, float, int, float);
typedef void (*DlssShutdown)(void);
static struct {
    /* 0 not tried, 2 starting (on a thread of its own), 1 ready, -1 unavailable */
    std::atomic<int> state{0};
    HMODULE module = nullptr;
    DlssEvaluate evaluate = nullptr;
    gfx::Ref<gfx::Shader> depth_copy;
    gfx::Ref<gfx::Texture> depth;
    UINT depth_width = 0, depth_height = 0;
    /* The scene's size at the last frame's resolve, and whether it held */
    UINT scene_width = 0, scene_height = 0;
    unsigned long long scene_frame = 0;
    bool scene_held = false;
    gfx::Ref<gfx::Shader> motion_copy;
    gfx::Ref<gfx::Texture> motion;
    UINT motion_width = 0, motion_height = 0;
    ULONGLONG last_ms = 0;
} dlss;

/* The last DLSS calls, reported when the device is lost or the frames stop
 * (issue #43 was a GPU fault inside DLSS): the frame, where in it the scene
 * was resolved, whether DLSS reset, the scene draws so far and the time. */
static struct {
    struct Call { uint64_t frame; int at, reset, evaluated; uint64_t draws, ms; } calls[48];
    unsigned next = 0, count = 0;
    bool reported = false;
} dlss_recent;

static std::atomic<int> dlss_in_evaluate{0};
static void dlss_recent_dump();

static void dlss_recent_report()
{
    if (dlss_recent.reported || !dlss_recent.count) return;
    dlss_recent.reported = true;
    std::fprintf(stderr, "[DLSS] device lost:\n");
    dlss_recent_dump();
}

/* A hang that never reaches a failed present (the frame stuck inside DLSS):
 * after 2 s without a new frame, with DLSS on the frame before, the same
 * report from a watchdog thread (a racy read; it is only a report). */
static void dlss_watchdog_start()
{
    static std::once_flag started;
    std::call_once(started, [] {
        std::thread([] {
            uint64_t seen = 0, reports = 0;
            ULONGLONG since = GetTickCount64();
            bool reported = false;
            for (;;) {
                Sleep(250);
                uint64_t frame = surface_frame_serial;
                ULONGLONG now = GetTickCount64();
                if (frame != seen) { seen = frame; since = now; reported = false; continue; }
                if (reported || reports >= 3 || now - since < 2000 || !dlss_recent.count) continue;
                const auto &last = dlss_recent.calls[(dlss_recent.next + 47) % 48];
                if (last.frame + 1 < frame) continue;   /* DLSS was not running: a load or a pause */
                reported = true;
                reports++;
                std::fprintf(stderr, "[DLSS] no new frame for %llu ms (frame %llu), %s DLSS:\n",
                             (unsigned long long)(now - since), (unsigned long long)frame,
                             dlss_in_evaluate.load() ? "stuck inside" : "not inside");
                dlss_recent_dump();
            }
        }).detach();
    });
}

static void dlss_recent_dump()
{
    static const char *const at_names[] = {"2D", "sampled", "flip"};
    unsigned count = dlss_recent.count < 48 ? dlss_recent.count : 48;
    std::fprintf(stderr, "[DLSS] the last %u DLSS calls returned (newest last), now frame %llu:\n",
                 count, (unsigned long long)surface_frame_serial);
    for (unsigned i = 0; i < count; i++) {
        const auto &call = dlss_recent.calls[(dlss_recent.next + 48 - count + i) % 48];
        std::fprintf(stderr, "[DLSS]   frame %llu at %s reset %d evaluated %d, scene draw count %llu, tick %llu ms\n",
                     (unsigned long long)call.frame, at_names[call.at < 3 ? call.at : 0], call.reset, call.evaluated,
                     (unsigned long long)call.draws, (unsigned long long)call.ms);
    }
    std::fflush(stderr);
}

/* Loads the bridge and starts NVIDIA's runtime: about 3 s, most of it NGX's
 * own start-up (its models from disk). Stores dlss.state. */
static bool dlss_load()
{
    ULONGLONG started = GetTickCount64();
    bool ready = [&]() -> bool {
        /* On the Direct3D 12 and Vulkan backends the bridge records DLSS on
         * their own list, through these views of them; the handles it gets
         * (device, context, textures) are the backend's own objects. On
         * Direct3D 11 it has its own way. */
        const Nv2aD3D12Access *layer = gfx::d3d12::is(gpu) ? gfx::d3d12::access(gpu) : nullptr;
        const Nv2aVulkanAccess *vulkan = gfx::vulkan::is(gpu) ? gfx::vulkan::access(gpu) : nullptr;
        ID3D11Device *handle = device ? device.Get() : reinterpret_cast<ID3D11Device *>(gpu);
        wchar_t path[MAX_PATH] = {}, directory[MAX_PATH] = {};
        DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
        if (!length || length >= MAX_PATH) return false;
        std::wcsncpy(directory, path, MAX_PATH - 1);
        wchar_t *slash = std::wcsrchr(directory, L'\\');
        if (slash) *slash = 0;
        std::swprintf(path, MAX_PATH, L"%ls\\dlss_bridge.dll", directory);
        dlss.module = LoadLibraryW(path);
        if (!dlss.module) {
            std::fprintf(stderr, "[DLSS] dlss_bridge.dll not found beside the program: using TAA\n");
            return false;
        }
        DlssInit init = (DlssInit)(void *)GetProcAddress(dlss.module, "dlss_bridge_init");
        DlssInitLayer init_layer = (DlssInitLayer)(void *)GetProcAddress(dlss.module, "dlss_bridge_init_layer");
        DlssInitVulkan init_vulkan = (DlssInitVulkan)(void *)GetProcAddress(dlss.module, "dlss_bridge_init_vulkan");
        dlss.evaluate = (DlssEvaluate)(void *)GetProcAddress(dlss.module, "dlss_bridge_evaluate");
        if ((layer && !init_layer) || (vulkan && !init_vulkan)) {
            std::fprintf(stderr, "[DLSS] this dlss_bridge.dll cannot run on the %s renderer: using TAA\n",
                         vulkan ? "Vulkan" : "Direct3D 12");
            dlss.evaluate = nullptr;
            return false;
        }
        if (!dlss.evaluate || !(vulkan ? init_vulkan(handle, directory, vulkan) :
                                layer ? init_layer(handle, directory, layer) : init && init(handle, directory))) {
            std::fprintf(stderr, "[DLSS] unavailable: using TAA\n");
            dlss.evaluate = nullptr;
            return false;
        }
        return true;
    }();
    std::fprintf(stderr, "[DLSS] %s after %llu ms\n", ready ? "started" : "not started",
                 (unsigned long long)(GetTickCount64() - started));
    dlss.state.store(ready ? 1 : -1, std::memory_order_release);
    return ready;
}

/* Starts DLSS once, on a thread of its own, so its seconds of start-up are
 * not a frozen frame: from the first flip with DLSS chosen (the boot screens,
 * or the menu where it is chosen), the renderer's TAA standing in until it is
 * ready. NVIDIA's start-up touches only devices, which are free-threaded --
 * except NGX on Direct3D 11 (RECOMP_DLSS_D3D11=1), which may use the
 * immediate context: that starts here and now, as before. */
static void dlss_start()
{
    int expected = 0;
    if (!gpu || !dlss.state.compare_exchange_strong(expected, 2)) return;
    const char *d3d11 = std::getenv("RECOMP_DLSS_D3D11");
    if (d3d11 && std::atoi(d3d11) > 0) { dlss_load(); return; }
    std::thread(dlss_load).detach();
}

static bool dlss_ready()
{
    int state = dlss.state.load(std::memory_order_acquire);
    if (!state) { dlss_start(); state = dlss.state.load(std::memory_order_acquire); }
    return state == 1;
}

static void dlss_warm_up()
{
    if (taa_setting.load(std::memory_order_relaxed) == 2 && !dlss.state.load(std::memory_order_relaxed)) dlss_start();
}

/* One full-screen pass from `source` (bound at t`slot`) through `shader`
 * into `texture`, made at this size and format when it is not. */
/* The full-screen pass state the TAA's passes share: `shader` into `target`,
 * no blending or depth, the whole of width x height. */
static void taa_pass_state(gfx::Texture *target, gfx::Shader *shader, UINT width, UINT height)
{
    gctx->set_targets(target, nullptr);
    gctx->set_blend(gfx::BlendDesc{});
    gctx->set_depth(gfx::DepthDesc{}, 0);
    gctx->set_input(taa.vertex.get());
    gctx->set_topology(gfx::Topology::Triangles);
    gctx->set_shader(gfx::Stage::Geometry, nullptr);
    gctx->set_shader(gfx::Stage::Pixel, shader);
    gfx::RasterDesc raster;
    raster.depth_clip = false;
    gctx->set_raster(raster);
    gctx->set_viewport({0, 0, (float)width, (float)height, 0, 1});
    gctx->set_scissor({0, 0, (int32_t)width, (int32_t)height});
}

static void taa_unbind_textures(uint32_t count)
{
    gfx::Texture *none[12] = {};
    gctx->set_textures(0, count, none);
}

static gfx::Texture *dlss_copy_pass(gfx::Texture *source, UINT slot, gfx::Shader *shader,
                                    gfx::Ref<gfx::Texture> &texture, UINT &texture_width, UINT &texture_height,
                                    gfx::Format format, UINT width, UINT height)
{
    if (!source || !shader) return nullptr;
    if (!texture || texture_width != width || texture_height != height) {
        gfx::TextureDesc description;
        description.width = width; description.height = height;
        description.format = format;
        description.usage = gfx::RenderTarget | gfx::Sampled;
        texture = gpu->create_texture(description);
        if (!texture) return nullptr;
        texture_width = width; texture_height = height;
    }
    taa_unbind_textures(4);
    taa_pass_state(texture.get(), shader, width, height);
    gctx->set_textures(slot, 1, &source);
    gctx->draw(3, 0);
    taa_unbind_textures(4);
    gctx->set_targets(nullptr, nullptr);
    return texture.get();
}

/* The scene's depth as R32_FLOAT, the size of the scene, within 0..1. */
static gfx::Texture *dlss_depth(gfx::Texture *source, UINT width, UINT height)
{
    return dlss_copy_pass(source, 3, dlss.depth_copy.get(), dlss.depth, dlss.depth_width,
                          dlss.depth_height, gfx::Format::R32F, width, height);
}

/* The scene's motion for DLSS, each vector longer than RECOMP_DLSS_MV_LIMIT
 * (in screens, default 2; 0 none at all) or not finite made zero (issue #43). */
static gfx::Texture *dlss_motion(UINT width, UINT height)
{
    return dlss_copy_pass(taa.motion.get(), 2, dlss.motion_copy.get(), dlss.motion,
                          dlss.motion_width, dlss.motion_height, gfx::Format::RG16F, width, height);
}

/* Halton (2, 3), eight steps, centred on the pixel. */
static void taa_jitter(uint32_t index, float jitter[2])
{
    auto halton = [](uint32_t i, uint32_t base) {
        float f = 1.0f, r = 0.0f;
        for (; i; i /= base) { f /= (float)base; r += f * (float)(i % base); }
        return r;
    };
    uint32_t step = index % 8u + 1u;
    jitter[0] = halton(step, 2) - 0.5f;
    jitter[1] = halton(step, 3) - 0.5f;
}

/* Each draw's constants by identity, this frame's and the frame before's. */
static struct {
    std::vector<std::array<float, 768>> pool[2];
    std::unordered_map<uint64_t, std::vector<uint32_t>> by_draw[2];   /* in draw order */
    std::unordered_map<uint64_t, uint32_t> by_program[2];
    std::unordered_map<uint64_t, uint32_t> seen;
    int now = 0;
} taa_motion;

static uint64_t taa_mix(uint64_t hash, const void *data, size_t bytes)
{
    /* Eight bytes a step: byte by byte, the vertex programs' words made
     * this a seventh of the executor thread. */
    const uint8_t *at = (const uint8_t *)data;
    for (; bytes >= 8; at += 8, bytes -= 8) {
        uint64_t word;
        std::memcpy(&word, at, 8);
        hash = (hash ^ word) * 0x9E3779B97F4A7C15ull;
        hash ^= hash >> 29;
    }
    for (; bytes; bytes--) { hash ^= *at++; hash *= 1099511628211ull; }
    return hash;
}

static float taa_projection_distance(const float *before, const float (*now)[4], int projection)
{
    float distance = 0.0f;
    for (int row = projection; row < projection + 4; row++)
        for (int column = 0; column < 4; column++) distance += std::fabs(before[row * 4 + column] - now[row][column]);
    return distance;
}

static const float (*taa_previous(const Nv2aGpuDraw &state, const Nv2aGpuVertex *vertices, uint32_t count,
                                  int geometry_mode, uint64_t geometry_key, const float (*constants)[4],
                                  int projection))[4]
{
    uint64_t program = 14695981039346656037ull;
    uint32_t words = vertex_program_word_count(state);
    if (state.vertex_program && words) program = taa_mix(program, state.vertex_program + state.vertex_start, words * 4u);
    else {
        uint32_t tag[2] = {state.fixed_transform, state.skin_mode};
        program = taa_mix(program, tag, sizeof tag);
    }
    uint64_t draw = program;
    uint32_t shape[2] = {count, state.indices ? state.index_count : 0u};
    draw = taa_mix(draw, shape, sizeof shape);
    draw = taa_mix(draw, &state.textures[0].source, sizeof state.textures[0].source);
    if (geometry_mode && geometry_key) draw = taa_mix(draw, &geometry_key, sizeof geometry_key);
    else for (uint32_t vertex = 0; vertex < count && vertex < 8; vertex++)
        draw = state.vertex_program ? taa_mix(draw, vertices[vertex].attributes[0], 16)
                                    : taa_mix(draw, vertices[vertex].position, 16);
    uint32_t occurrence = taa_motion.seen[draw]++;

    int now = taa_motion.now, before = now ^ 1;
    const float (*previous)[4] = nullptr;
    auto found = taa_motion.by_draw[before].find(draw);
    if (found != taa_motion.by_draw[before].end()) {
        /* The same place in the frame's order, unless another of the same
         * draws had a projection nearer this one's: when one of twenty alike
         * is culled, the rest move up a place, and each took its neighbour's
         * matrices (a pop of the foliage moving). */
        const auto &list = found->second;
        const auto &pool = taa_motion.pool[before];
        size_t at = occurrence < list.size() ? occurrence : list.size() - 1;
        uint32_t best = list[at];
        if (list.size() > 1 && projection >= 0 && projection + 4 <= 192) {
            float nearest = taa_projection_distance(pool[best].data(), constants, projection);
            size_t from = at > 32 ? at - 32 : 0, to = std::min(list.size(), from + 65);
            for (size_t candidate = from; candidate < to && nearest > 0.0f; candidate++) {
                float distance = taa_projection_distance(pool[list[candidate]].data(), constants, projection);
                if (distance < nearest) { nearest = distance; best = list[candidate]; }
            }
        }
        previous = (const float (*)[4])pool[best].data();
        taa_frame.matched++;
    } else {
        auto fallback = taa_motion.by_program[before].find(program);
        if (fallback != taa_motion.by_program[before].end()) {
            previous = (const float (*)[4])taa_motion.pool[before][fallback->second].data();
            taa_frame.by_program++;
        } else taa_frame.unmatched++;
    }
    auto &pool = taa_motion.pool[now];
    if (pool.size() < 16384) {
        uint32_t index = (uint32_t)pool.size();
        pool.emplace_back();
        std::memcpy(pool.back().data(), constants, sizeof(float) * 768);
        taa_motion.by_draw[now][draw].push_back(index);
        taa_motion.by_program[now].emplace(program, index);
    }
    return previous;
}

static void taa_release()
{
    taa.motion.reset();
    taa.motion_width = taa.motion_height = taa.motion_samples = 0;
    for (int index = 0; index < 2; index++) taa.history[index].reset();
    taa.history_width = taa.history_height = 0;
    taa.input.reset();
}

static bool taa_pipeline()
{
    if (taa.failed) return false;
    if (taa.vertex) return true;
    static const char text[] =
        "Texture2D<float4> current:register(t0);Texture2D<float4> history:register(t1);\n"
        "#if NV_TAA_MS\nTexture2DMS<float2> motion:register(t2);\n#define MOTION(p) motion.Load(p,0)\n"
        "#else\nTexture2D<float2> motion:register(t2);\n#define MOTION(p) motion.Load(int3(p,0))\n#endif\n"
        "SamplerState smooth:register(s0);\n"
        "cbuffer Taa:register(b0){float4 size;float4 params;float4 moving;};\n"
        "float4 vs(uint id:SV_VertexID):SV_Position{float2 t=float2((id<<1)&2,id&2);return float4(t*float2(2,-2)+float2(-1,1),0,1);}\n"
        "float3 ycocg(float3 c){return float3(dot(c,float3(0.25,0.5,0.25)),dot(c,float3(0.5,0,-0.5)),dot(c,float3(-0.25,0.5,-0.25)));}\n"
        "float3 rgb(float3 c){return float3(c.x+c.y-c.z,c.x+c.z,c.x-c.y-c.z);}\n"
        /* Catmull-Rom from five bilinear taps: the history stays sharp
           instead of blurring a little more every frame. */
        "float3 history_sample(float2 uv){\n"
        " float2 position=uv*size.xy,centre=floor(position-0.5)+0.5,f=position-centre;\n"
        " float2 w0=f*(-0.5+f*(1-0.5*f)),w1=1+f*f*(-2.5+1.5*f),w2=f*(0.5+f*(2-1.5*f)),w3=f*f*(-0.5+0.5*f);\n"
        " float2 w12=w1+w2,t0=(centre-1)*size.zw,t3=(centre+2)*size.zw,t12=(centre+w2/w12)*size.zw;\n"
        " float3 sum=history.SampleLevel(smooth,float2(t12.x,t0.y),0).rgb*(w12.x*w0.y)\n"
        "  +history.SampleLevel(smooth,float2(t0.x,t12.y),0).rgb*(w0.x*w12.y)\n"
        "  +history.SampleLevel(smooth,t12,0).rgb*(w12.x*w12.y)\n"
        "  +history.SampleLevel(smooth,float2(t3.x,t12.y),0).rgb*(w3.x*w12.y)\n"
        "  +history.SampleLevel(smooth,float2(t12.x,t3.y),0).rgb*(w12.x*w3.y);\n"
        " float total=w12.x*w0.y+w0.x*w12.y+w12.x*w12.y+w3.x*w12.y+w12.x*w3.y;\n"
        " return max(sum/total,0);\n"
        "}\n"
        "float4 ps(float4 p:SV_Position):SV_Target{\n"
        " int2 pixel=int2(p.xy),last=int2(size.xy)-1;\n"
        " float4 here=current.Load(int3(pixel,0));\n"
        " float3 m1=0,m2=0,low=1e9,high=-1e9; float2 motionHere=0; float longest=-1;\n"
        " [unroll]for(int y=-1;y<=1;y++)[unroll]for(int x=-1;x<=1;x++){\n"
        "  int2 at=clamp(pixel+int2(x,y),0,last);\n"
        "  float3 s=ycocg(current.Load(int3(at,0)).rgb); m1+=s; m2+=s*s; low=min(low,s); high=max(high,s);\n"
        /* the longest motion around: an object's edge moves with it */
        "  float2 m=MOTION(at); float l=dot(m,m); if(l>longest){longest=l;motionHere=m;}\n"
        " }\n"
        " float2 before=p.xy*size.zw-motionHere;\n"
        " if(params.x!=0 || any(before<0) || any(before>1))return here;\n"
        " float3 mean=m1/9,sigma=sqrt(max(m2/9-mean*mean,0));\n"
        " float3 boxLow=max(low,mean-params.z*sigma),boxHigh=min(high,mean+params.z*sigma);\n"
        " float3 h=ycocg(history_sample(before));\n"
        " float movement=saturate(length(motionHere*size.xy)/moving.y);\n"
        /* A grass blade thinner than a pixel can miss all nine samples
           around one in a frame; the box of colours then excludes the blade
           and pulled the settled history to the background, and back the
           frame after: foliage flickering darker and lighter. Held still,
           the box is moving.z times as large. */
        " float3 centre=0.5*(boxHigh+boxLow),extent=(0.5*(boxHigh-boxLow)+1e-5)*lerp(moving.z,1,movement),offset=h-centre,units=abs(offset/extent);\n"
        " float most=max(units.x,max(units.y,units.z)); if(most>1)h=centre+offset/most;\n"
        /* Held still, the history counts for more (the jitter's flicker
           averages out); moving, less, so it stays sharp. */
        " float feedback=lerp(params.y,moving.x,movement);\n"
        " return float4(saturate(rgb(lerp(ycocg(here.rgb),h,feedback))),here.a);\n"
        "}\n"
        /* The history into the scene, sharpened by how much contrast each
           pixel has around it (AMD's CAS, its cross of five): blending frames
           softens what the jitter does not move, and this gives it back
           without sharpening the history itself. params.w: 0 none, 1 most. */
        "Texture2D<float> sceneDepth:register(t3);\n"
        "float depthcopy(float4 p:SV_Position):SV_Target{float d=sceneDepth.Load(int3(p.xy,0));return d>=0&&d<=1?d:1;}\n"
        /* DLSS's motion: each vector is kept, but where it would reach a
           frame ago from outside the image it reaches the nearest pixel at
           the edge (off-screen there is no history to find), and over-long
           or non-finite ones are dropped. Not the cause of issue #43's GPU
           faults (those came with no motion at all too; see the flushes in
           taa_resolve), but no use to DLSS either. */
        "#ifndef NV_MV_LIMIT\n#define NV_MV_LIMIT 2\n#endif\n"
        "#ifndef NV_MV_EDGE\n#define NV_MV_EDGE 1\n#endif\n"
        "#if !NV_TAA_MS\n"
        "float2 motioncopy(float4 p:SV_Position):SV_Target{\n"
        " float2 m=MOTION(int2(p.xy));\n"
        " if(!all(abs(m)<=NV_MV_LIMIT))return 0;\n"
        "#if NV_MV_EDGE\n"
        " uint w,h;motion.GetDimensions(w,h);\n"
        " float2 size=float2(w,h),then=p.xy-m*size,inside=clamp(then,0.5,size-0.5);\n"
        " if(any(then!=inside))m=(p.xy-inside)/size;\n"
        "#endif\n"
        " return m;\n"
        "}\n"
        "#endif\n"
        "float4 sharpen(float4 p:SV_Position):SV_Target{\n"
        " int2 pixel=int2(p.xy),last=int2(size.xy)-1;\n"
        " float4 e=history.Load(int3(pixel,0));\n"
        /* DLAA can retain old dynamic lighting over static geometry.
           Limit its colour to the current frame's local range, with a
           little tolerance for subpixel detail and reconstruction. */
        " if(moving.w!=0){\n"
        "  float4 here=current.Load(int3(pixel,0));\n"
        "  float3 low=ycocg(here.rgb),high=low;\n"
        "  [unroll]for(int y=-1;y<=1;y++)[unroll]for(int x=-1;x<=1;x++){\n"
        "   float3 color=ycocg(current.Load(int3(clamp(pixel+int2(x,y),0,last),0)).rgb);\n"
        "   low=min(low,color);high=max(high,color);\n"
        "  }\n"
        "  return float4(saturate(rgb(clamp(ycocg(e.rgb),low-0.02,high+0.02))),here.a);\n"
        " }\n"
        " if(params.w<=0)return e;\n"
        " float3 b=history.Load(int3(clamp(pixel+int2(0,-1),0,last),0)).rgb,d=history.Load(int3(clamp(pixel+int2(-1,0),0,last),0)).rgb;\n"
        " float3 f=history.Load(int3(clamp(pixel+int2(1,0),0,last),0)).rgb,h=history.Load(int3(clamp(pixel+int2(0,1),0,last),0)).rgb;\n"
        " float3 low=min(min(min(b,d),min(f,h)),e.rgb),high=max(max(max(b,d),max(f,h)),e.rgb);\n"
        " float3 amount=sqrt(saturate(min(low,1-high)/max(high,1e-5)));\n"
        " float3 w=amount*lerp(-0.125,-0.2,saturate(params.w));\n"
        " return float4(saturate((e.rgb+(b+d+f+h)*w)/(1+4*w)),e.a);\n"
        "}\n";
    D3D_SHADER_MACRO single[] = {{"NV_TAA_MS", "0"}, {nullptr, nullptr}}, multi[] = {{"NV_TAA_MS", "1"}, {nullptr, nullptr}};
    const UINT optimize = D3DCOMPILE_OPTIMIZATION_LEVEL3;
    const size_t length = sizeof text - 1;
    taa.pixel[0] = make_shader(gfx::Stage::Pixel, text, length, "NV2A TAA", "ps", optimize, single);
    taa.pixel[1] = make_shader(gfx::Stage::Pixel, text, length, "NV2A TAA", "ps", optimize, multi);
    taa.sharpen = make_shader(gfx::Stage::Pixel, text, length, "NV2A TAA", "sharpen", optimize, single);
    dlss.depth_copy = make_shader(gfx::Stage::Pixel, text, length, "NV2A TAA", "depthcopy", optimize, single);
    bool made = taa.pixel[0] && taa.pixel[1] && taa.sharpen && dlss.depth_copy;
    if (made) {
        static char limit[32] = "2";
        const char *text_limit = std::getenv("RECOMP_DLSS_MV_LIMIT");
        if (text_limit && *text_limit && std::atof(text_limit) >= 0)
            std::snprintf(limit, sizeof limit, "%g", std::atof(text_limit));
        /* RECOMP_DLSS_MV_EDGE=0: the vectors as drawn, past the edge too. */
        const char *edge_text = std::getenv("RECOMP_DLSS_MV_EDGE");
        const char *edge = edge_text && std::atoi(edge_text) == 0 && *edge_text == '0' ? "0" : "1";
        D3D_SHADER_MACRO motion_definitions[] = {{"NV_TAA_MS", "0"}, {"NV_MV_LIMIT", limit}, {"NV_MV_EDGE", edge},
                                                 {nullptr, nullptr}};
        if (edge[0] == '0') std::fprintf(stderr, "[DLSS] motion vectors past the image edge kept\n");
        dlss.motion_copy = make_shader(gfx::Stage::Pixel, text, length, "NV2A TAA", "motioncopy", optimize, motion_definitions);
        made = (bool)dlss.motion_copy;
        if (text_limit) std::fprintf(stderr, "[DLSS] motion vectors over %s screens dropped\n", limit);
    }
    gfx::Ref<gfx::VertexInput> vertex;
    if (made) vertex = make_vertex_input(text, length, "NV2A TAA", "vs", optimize, nullptr, 0, 0, single);
    gfx::SamplerDesc sampler;
    sampler.min = sampler.mag = sampler.mip = gfx::Filter::Linear;
    if (vertex) taa.sampler = gpu->create_sampler(sampler);
    if (!vertex || !taa.sampler) {
        std::fprintf(stderr, "[TAA] unavailable\n");
        taa.failed = true;
        return false;
    }
    taa.vertex = vertex;
    std::fprintf(stderr, "[TAA] on\n");
    return true;
}

/* The motion target for a scene of this size and sample count, cleared once a frame. */
static bool taa_motion_target(UINT width, UINT height, UINT samples)
{
    if (taa.motion && taa.motion_width == width && taa.motion_height == height && taa.motion_samples == samples)
        return true;
    taa.motion.reset();
    taa.motion_width = taa.motion_height = taa.motion_samples = 0;
    gfx::TextureDesc description;
    description.width = width; description.height = height;
    description.format = gfx::Format::RG16F; description.samples = samples;
    description.usage = gfx::RenderTarget | gfx::Sampled;
    taa.motion = gpu->create_texture(description);
    if (!taa.motion) {
        std::fprintf(stderr, "[TAA] motion target %ux%u x%u could not be made\n", width, height, samples);
        return false;
    }
    taa.motion_width = width; taa.motion_height = height; taa.motion_samples = samples;
    return true;
}

static bool taa_history(UINT width, UINT height, bool &fresh)
{
    fresh = false;
    if (taa.history[0] && taa.history_width == width && taa.history_height == height) return true;
    fresh = true;
    for (int index = 0; index < 2; index++) taa.history[index].reset();
    taa.history_width = taa.history_height = 0;
    gfx::TextureDesc description;
    description.width = width; description.height = height;
    description.format = gfx::Format::RGBA16F;
    /* Storage too: DLSS writes its result here. */
    description.usage = gfx::RenderTarget | gfx::Sampled | gfx::Storage;
    for (int index = 0; index < 2; index++)
        if (!(taa.history[index] = gpu->create_texture(description))) {
            std::fprintf(stderr, "[TAA] history %ux%u could not be made\n", width, height);
            for (int other = 0; other < 2; other++) taa.history[other].reset();
            return false;
        }
    taa.history_width = width; taa.history_height = height;
    return true;
}

/* The title's own size of its scene, once it has drawn one. */
static uint32_t scene_width, scene_height;

/* A 3D draw into the scene: its jitter and previous constants. Returns
 * whether it is one (constants.taa set, *previous the constants or null). */
static bool taa_scene_draw(Surface &surface, const Nv2aGpuDraw &state, const Nv2aGpuVertex *vertices, uint32_t count,
                           int geometry_mode, uint64_t geometry_key, int projection, Constants &constants,
                           float viewport_width, float viewport_height, const float (*&previous)[4])
{
    previous = nullptr;
    if (taa_frame.resolved) { taa_frame.late_3d++; return false; }
    if (taa_frame.scene && taa_frame.scene != surface.memory) return false;
    if (!taa_frame.scene) {
        if (!taa_pipeline()) return false;
        taa_frame.scene = surface.memory;
        taa_frame.pending = true;
        scene_width = surface.width; scene_height = surface.height;
        UINT samples = surface.ms_texture ? (UINT)msaa_samples : 1u;
        taa_frame.motion_ready = taa_motion_target(surface.texture_width, surface.texture_height, samples);
        if (taa_frame.motion_ready) {
            const float zero[4] = {};
            gctx->clear_color(taa.motion.get(), zero);
        }
    }
    taa_frame.draws++;
    previous = taa_previous(state, vertices, count, geometry_mode, geometry_key, constants.vertex_constants, projection);
    constants.taa[0] = viewport_width > 0 ? taa_frame.jitter[0] * 2.0f / viewport_width : 0.0f;
    constants.taa[1] = viewport_height > 0 ? -taa_frame.jitter[1] * 2.0f / viewport_height : 0.0f;
    constants.taa[2] = previous ? 1.0f : 0.0f;
    return true;
}

/* The scene so far, blended with the frames before, written back into it. */
static bool dlss_inputs_match(gfx::Texture *color, gfx::Texture *depth, gfx::Texture *motion,
                              gfx::Texture *output, UINT width, UINT height)
{
    gfx::Texture *textures[] = {color, depth, motion, output};
    const gfx::Format formats[] = {gfx::Format::BGRA8, gfx::Format::R32F, gfx::Format::RG16F, gfx::Format::RGBA16F};
    for (unsigned i = 0; i < 4; i++) {
        if (!textures[i]) return false;
        const gfx::TextureDesc &description = textures[i]->desc();
        uint32_t binding = i == 3 ? gfx::Storage : gfx::Sampled;
        if (description.width != width || description.height != height || description.samples != 1 ||
            description.format != formats[i] || description.type != gfx::TextureType::Flat ||
            !(description.usage & binding) || (description.usage & (gfx::Staging | gfx::Dynamic | gfx::Immutable)))
            return false;
    }
    return true;
}

/* Screen-width 3D (double_width_density): asked for by the title
 * (nv2a_gpu_set_scene_width), or RECOMP_SCENE_HALF_WIDTH=1 (the older
 * RECOMP_DLAA_HALF_WIDTH too). Any anti-aliasing: it was DLAA's alone at
 * first. Changing it remakes the targets once, between frames. */
static std::atomic<int> scene_half_width_setting{-1};
extern "C" void nv2a_gpu_set_scene_width(int screen)
{
    scene_half_width_setting.store(screen ? 1 : 0, std::memory_order_relaxed);
}

/* The earlier name, for titles built against it. */
extern "C" void nv2a_gpu_set_dlaa_half_width(int on)
{
    nv2a_gpu_set_scene_width(on);
}

static bool scene_half_width()
{
    int setting = scene_half_width_setting.load(std::memory_order_relaxed);
    if (setting < 0) {
        const char *value = std::getenv("RECOMP_SCENE_HALF_WIDTH");
        if (!value || !*value) value = std::getenv("RECOMP_DLAA_HALF_WIDTH");
        setting = value && *value && *value != '0' ? 1 : 0;
        int expected = -1;
        scene_half_width_setting.compare_exchange_strong(expected, setting);
    }
    return setting == 1;
}

static bool dlss_frame_ready()
{
    return taa_setting.load(std::memory_order_relaxed) == 2 && dlaa_allowed.load(std::memory_order_relaxed) &&
           dlss.state >= 0 && taa.motion_samples == 1 && taa_frame.motion_ready && taa_frame.scene_depth;
}

/* Opt-in fault isolation: on the same immediate context, finish queued
 * commands before the NGX call, then separately wait for NGX to finish.
 * The normal path never waits on these queries. */
static bool dlss_gpu_check(const char *phase)
{
    static const bool enabled = [] {
        const char *value = std::getenv("RECOMP_DLSS_SYNC");
        return value && std::atoi(value) > 0;
    }();
    if (!enabled) return true;
    uint64_t fence = gctx->fence();
    gctx->flush();
    bool passed = false;
    ULONGLONG deadline = GetTickCount64() + 3000;
    do {
        if ((passed = gctx->fence_passed(fence))) break;
        Sleep(1);
    } while (GetTickCount64() < deadline && !gpu->lost());
    if (passed) return true;
    std::fprintf(stderr, "[DLSS] GPU check %s, frame %llu: %s\n", phase, (unsigned long long)surface_frame_serial,
                 gpu->lost() ? "device lost" : "timed out");
    std::fflush(stderr);
    dlss.state = -1;
    return false;
}

/* One run of DLSS, in a command buffer of its own (issue #43). Run in whatever
 * buffer the frame had filled, NVIDIA's D3D11 DLSS kernels faulted the GPU (an
 * MMU fault, Windows resetting the driver) at random, most often in heavy
 * frames: underwater, explosions, multiplayer. With these two flushes the level
 * that faulted within 30-80 s ran 9.5 minutes clean. RECOMP_DLSS_FLUSH=0 leaves
 * them out. */
static int dlss_run(gfx::Texture *color, gfx::Texture *depth, gfx::Texture *motion, gfx::Texture *output,
                    UINT width, UINT height, float jitter_x, float jitter_y, bool reset, float frame_ms)
{
    static const bool flush_around = [] {
        const char *value = std::getenv("RECOMP_DLSS_FLUSH");
        return !value || *value != '0';
    }();
    GpuTimer timer(gpu_timing.dlss);
    if (flush_around) gctx->flush();
    dlss_in_evaluate = 1;
    /* Direct3D 11's own objects, or the native backend's as handles. */
    const bool own = gfx::d3d12::is(gpu) || gfx::vulkan::is(gpu);
    auto handle = [&](gfx::Texture *texture) {
        return own ? gfx::d3d12::handle(texture) : gfx::d3d11::resource(texture);   /* the same handle on Vulkan */
    };
    ID3D11DeviceContext *dlss_context = own ? reinterpret_cast<ID3D11DeviceContext *>(gctx) : gfx::d3d11::immediate(gpu);
    int evaluated = dlss.evaluate(dlss_context, handle(color), handle(depth), handle(motion), handle(output),
                                  width, height, jitter_x, jitter_y, -(float)width, -(float)height, reset ? 1 : 0, frame_ms);
    dlss_in_evaluate = 0;
    if (flush_around) gctx->flush();
    return evaluated;
}

enum { TAA_AT_2D, TAA_AT_SAMPLE, TAA_AT_FLIP };

/* ── SMAA (nv2a_gpu_set_taa(3)) ────────────────────────────────────────────
 *
 * Subpixel Morphological Anti-Aliasing (Jimenez and others, 2012), the
 * authors' own shader (smaa/) at its High preset: the edges of the finished
 * picture are found by brightness, the shape each makes along its length
 * gives how much of a pixel it covers, and the two sides are blended by that.
 * One frame only: no trails and no softening of what is not an edge. */
#include "smaa/smaa_hlsl.h"
#include "smaa/AreaTex.h"
#include "smaa/SearchTex.h"

static gfx::Ref<gfx::Texture> smaa_target(UINT width, UINT height)
{
    gfx::TextureDesc description;
    description.width = width; description.height = height;
    description.format = gfx::Format::BGRA8;
    description.usage = gfx::RenderTarget | gfx::Sampled;
    return gpu->create_texture(description);
}

/* A table of one or two bytes a texel, as the RGBA8 every backend has. */
static gfx::Ref<gfx::Texture> smaa_table(const unsigned char *bytes, UINT width, UINT height, UINT channels)
{
    std::vector<uint32_t> texels((size_t)width * height);
    for (size_t i = 0; i < texels.size(); i++)
        texels[i] = bytes[i * channels] | (channels > 1 ? (uint32_t)bytes[i * channels + 1] << 8 : 0) | 0xFF000000u;
    gfx::TextureDesc description;
    description.width = width; description.height = height;
    description.format = gfx::Format::RGBA8;
    description.usage = gfx::Sampled | gfx::Immutable;
    gfx::SubresourceData data = {texels.data(), width * 4, width * height * 4};
    return gpu->create_texture(description, &data);
}

static bool smaa_pipeline()
{
    if (smaa.failed) return false;
    if (smaa.blend) return true;
    /* The porting macros its header asks for, with registers of our own. */
    std::string text =
        "cbuffer Smaa:register(b0){float4 size;};\n"
        "SamplerState LinearSampler:register(s0);SamplerState PointSampler:register(s1);\n"
        "#define SMAA_RT_METRICS float4(size.zw,size.xy)\n"
        "#define SMAA_PRESET_HIGH 1\n#define SMAA_CUSTOM_SL 1\n"
        "#define SMAATexture2D(tex) Texture2D<float4> tex\n#define SMAATexturePass2D(tex) tex\n"
        "#define SMAASampleLevelZero(tex,c) tex.SampleLevel(LinearSampler,c,0)\n"
        "#define SMAASampleLevelZeroPoint(tex,c) tex.SampleLevel(PointSampler,c,0)\n"
        "#define SMAASampleLevelZeroOffset(tex,c,o) tex.SampleLevel(LinearSampler,c,0,o)\n"
        "#define SMAASample(tex,c) tex.SampleLevel(LinearSampler,c,0)\n"
        "#define SMAASamplePoint(tex,c) tex.SampleLevel(PointSampler,c,0)\n"
        "#define SMAASampleOffset(tex,c,o) tex.SampleLevel(LinearSampler,c,0,o)\n"
        "#define SMAA_FLATTEN [flatten]\n#define SMAA_BRANCH [branch]\n";
    for (const char *piece : smaa_hlsl) text += piece;
    /* What its vertex shaders work out is linear across the screen, so the
     * pixel shaders can: one triangle's vertex shader serves every pass. */
    text +=
        "\nTexture2D<float4> colorTex:register(t0);Texture2D<float4> edgesTex:register(t1);"
        "Texture2D<float4> areaTex:register(t2);Texture2D<float4> searchTex:register(t3);\n"
        "float4 edge_ps(float4 p:SV_Position):SV_Target{float2 uv=p.xy*size.zw;float4 o[3];SMAAEdgeDetectionVS(uv,o);"
        "return float4(SMAALumaEdgeDetectionPS(uv,o,colorTex),0,0);}\n"
        "float4 weight_ps(float4 p:SV_Position):SV_Target{float2 uv=p.xy*size.zw,pixel;float4 o[3];"
        "SMAABlendingWeightCalculationVS(uv,pixel,o);"
        "return SMAABlendingWeightCalculationPS(uv,pixel,o,edgesTex,areaTex,searchTex,float4(0,0,0,0));}\n"
        /* the title's own alpha stays: it may blend with it */
        "float4 blend_ps(float4 p:SV_Position):SV_Target{float2 uv=p.xy*size.zw;float4 o;SMAANeighborhoodBlendingVS(uv,o);"
        "return float4(SMAANeighborhoodBlendingPS(uv,o,colorTex,edgesTex).rgb,colorTex.Load(int3(p.xy,0)).a);}\n";
    ULONGLONG started = GetTickCount64();
    smaa.edge = make_shader(gfx::Stage::Pixel, text.data(), text.size(), "SMAA", "edge_ps");
    smaa.weight = make_shader(gfx::Stage::Pixel, text.data(), text.size(), "SMAA", "weight_ps");
    smaa.area = smaa_table(areaTexBytes, AREATEX_WIDTH, AREATEX_HEIGHT, 2);
    smaa.search = smaa_table(searchTexBytes, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, 1);
    gfx::SamplerDesc sampler;
    sampler.u = sampler.v = sampler.w = gfx::Address::Clamp;
    sampler.min = sampler.mag = sampler.mip = gfx::Filter::Linear;
    smaa.linear = gpu->create_sampler(sampler);
    sampler.min = sampler.mag = sampler.mip = gfx::Filter::Point;
    smaa.point = gpu->create_sampler(sampler);
    if (smaa.edge && smaa.weight && smaa.area && smaa.search && smaa.linear && smaa.point)
        smaa.blend = make_shader(gfx::Stage::Pixel, text.data(), text.size(), "SMAA", "blend_ps");
    if (!smaa.blend) {
        std::fprintf(stderr, "[SMAA] unavailable\n");
        smaa.failed = true;
        return false;
    }
    std::fprintf(stderr, "[SMAA] on, %llu ms\n", (unsigned long long)(GetTickCount64() - started));
    return true;
}

static void smaa_resolve(Surface &surface)
{
    if (!surface.texture || !taa_pipeline() || !smaa_pipeline()) return;   /* taa_pipeline: its triangle over the screen */
    UINT width = surface.texture_width, height = surface.texture_height;
    gfx::Texture *input = snapshot_color(surface, smaa.input);
    if (!input) return;
    if (!smaa.edges || smaa.edges->desc().width != width || smaa.edges->desc().height != height) {
        smaa.edges = smaa_target(width, height);
        smaa.weights = smaa_target(width, height);
    }
    if (!smaa.edges || !smaa.weights) { smaa.edges.reset(); smaa.weights.reset(); return; }
    gfx::Upload parameters = gctx->upload(gfx::UploadKind::Constants, 16, 256);
    if (!parameters.cpu) return;
    const float values[4] = {(float)width, (float)height, 1.0f / width, 1.0f / height};
    std::memcpy(parameters.cpu, values, sizeof values);
    const float zero[4] = {};
    gfx::Sampler *samplers[2] = {smaa.linear.get(), smaa.point.get()};
    auto pass = [&](gfx::Texture *target, gfx::Shader *shader, gfx::Texture *first, gfx::Texture *second) {
        taa_unbind_textures(12);
        taa_pass_state(target, shader, width, height);
        gfx::Texture *sources[4] = {first, second, smaa.area.get(), smaa.search.get()};
        gctx->set_textures(0, 4, sources);
        gctx->set_samplers(0, 2, samplers);
        gctx->set_constants(gfx::PixelStage, 0, parameters);
        gctx->draw(3, 0);
    };
    gctx->clear_color(smaa.edges.get(), zero);   /* pixels with no edge are not written */
    pass(smaa.edges.get(), smaa.edge.get(), input, nullptr);
    pass(smaa.weights.get(), smaa.weight.get(), nullptr, smaa.edges.get());
    pass(surface.texture.get(), smaa.blend.get(), input, smaa.weights.get());
    taa_unbind_textures(4);
    gctx->set_targets(nullptr, nullptr);
    if (surface.ms_texture) { surface.ms_stale = true; surface.ms_newer = false; }
    gfx::Box all = {0, 0, 0, surface.width, surface.height, 1};
    mark_written_region(surface, all);
}

static void taa_resolve(Surface &surface, int at)
{
    taa_frame.pending = false;
    taa_frame.resolved = true;
    if (taa_frame.smaa) { smaa_resolve(surface); return; }
    (at == TAA_AT_FLIP ? taa_frame.resolves_flip : at == TAA_AT_SAMPLE ? taa_frame.resolves_sampled : taa_frame.resolves_2d)++;
    if (!taa_pipeline() || !surface.texture) return;
    UINT width = surface.texture_width, height = surface.texture_height;
    bool fresh = false;
    if (!taa_history(width, height, fresh)) return;
    gfx::Texture *input = snapshot_color(surface, taa.input);
    if (!input) return;
    bool reset = fresh || taa.history_frame + 1 != surface_frame_serial || !taa_frame.motion_ready;
    int read = taa.history_index, write = read ^ 1;
    bool by_dlss = false;
    /* DLSS only at a scene size held since the frame before: a level's first
     * frame is drawn at the 4:3 size and widescreen switches on at its flip,
     * and DLSS made its feature for that one frame and again for the next,
     * tens of ms each. The TAA here covers the frame or two between. */
    if (dlss.scene_frame != surface_frame_serial) {
        dlss.scene_held = dlss.scene_width == width && dlss.scene_height == height &&
                          dlss.scene_frame + 1 == surface_frame_serial;
        dlss.scene_width = width;
        dlss.scene_height = height;
        dlss.scene_frame = surface_frame_serial;
    }
    if (dlss.scene_held && dlss_frame_ready()) {
        DepthSurface *scene_depth = nullptr;
        for (auto &candidate : depth_surfaces)
            if (candidate.memory == taa_frame.scene_depth && candidate.texture &&
                candidate.texture_width == width && candidate.texture_height == height &&
                candidate.used_frame == surface_frame_serial &&
                (!scene_depth || candidate.last_used > scene_depth->last_used))
                scene_depth = &candidate;
        gfx::Texture *depth = scene_depth ? dlss_depth(scene_depth->texture.get(), width, height) : nullptr;
        static float jitter_sign = 0.0f;
        if (jitter_sign == 0.0f) {
            const char *text = std::getenv("RECOMP_DLSS_JITTER_SIGN");
            jitter_sign = text && std::atof(text) < 0 ? -1.0f : 1.0f;
        }
        gfx::Texture *color = input;
        /* Every input the scene's size and single-sampled, or the TAA here
         * this frame: a scene redrawn at another size mid-frame (widescreen
         * switching on as a cutscene ends) could leave the motion target the
         * old size, and DLSS fed mismatched inputs hung the GPU. */
        gfx::Texture *dlss_motion_texture = taa.motion && taa.motion_samples == 1 && taa.motion_width == width && taa.motion_height == height
            ? dlss_motion(width, height) : nullptr;
        bool matching = dlss_inputs_match(color, depth, dlss_motion_texture, taa.history[write].get(), width, height);
        if (!matching) {
            static unsigned reported;
            if (reported++ < 8)
                std::fprintf(stderr, "[DLSS] missing or incompatible scene inputs (%ux%u): TAA this frame\n", width, height);
        }
        bool dlss_reset = reset || taa.dlaa_frame + 1 != surface_frame_serial;
        if (matching && dlss_gpu_check("before evaluation") && dlss_ready()) {
            ULONGLONG now = GetTickCount64();
            float frame_ms = dlss_reset || !dlss.last_ms ? 16.7f :
                             std::clamp((float)(now - dlss.last_ms), 1.0f, 250.0f);
            dlss.last_ms = now;
            dlss_watchdog_start();
            int evaluated = dlss_run(color, depth, dlss_motion_texture, taa.history[write].get(), width, height,
                                     jitter_sign * taa_frame.jitter[0], jitter_sign * taa_frame.jitter[1],
                                     dlss_reset, frame_ms);
            dlss_recent.calls[dlss_recent.next] = {surface_frame_serial, at, dlss_reset ? 1 : 0, evaluated,
                                                   taa_frame.draws, now};
            dlss_recent.next = (dlss_recent.next + 1) % 48;
            dlss_recent.count++;
            if (dlss_gpu_check("after evaluation") && evaluated) {
                by_dlss = true;
                taa.dlaa_frame = surface_frame_serial;
            }
        }
    }
    gfx::Upload parameters;
    {
        /* RECOMP_TAA_FEEDBACK: the history's weight held still (0.98);
         * RECOMP_TAA_FEEDBACK_MOVING: at 4 pixels a frame and more (0.9). */
        static float feedback = -1.0f, feedback_moving = -1.0f, clip = -1.0f, sharpness = -1.0f, still_box = -1.0f;
        if (feedback < 0) {
            const char *text = std::getenv("RECOMP_TAA_FEEDBACK");
            feedback = text && *text ? (float)std::atof(text) : 0.98f;
            if (!(feedback >= 0.0f && feedback < 1.0f)) feedback = 0.98f;
            text = std::getenv("RECOMP_TAA_FEEDBACK_MOVING");
            feedback_moving = text && *text ? (float)std::atof(text) : 0.9f;
            if (!(feedback_moving >= 0.0f && feedback_moving < 1.0f)) feedback_moving = 0.9f;
            text = std::getenv("RECOMP_TAA_CLIP");
            clip = text && *text ? (float)std::atof(text) : 1.25f;
            if (!(clip > 0.0f)) clip = 1.25f;
            text = std::getenv("RECOMP_TAA_SHARPEN");
            sharpness = text && *text ? (float)std::atof(text) : 0.2f;
            if (!(sharpness >= 0.0f)) sharpness = 0.2f;
            text = std::getenv("RECOMP_TAA_STILL_BOX");
            still_box = text && *text ? (float)std::atof(text) : 2.0f;
            if (!(still_box >= 1.0f)) still_box = 2.0f;
        }
        float values[12] = {(float)width, (float)height, 1.0f / width, 1.0f / height,
                            reset ? 1.0f : 0.0f, feedback, clip, by_dlss ? 0.0f : sharpness, feedback_moving, 4.0f,
                            still_box, by_dlss ? 1.0f : 0.0f};
        parameters = gctx->upload(gfx::UploadKind::Constants, sizeof values, 256);
        if (!parameters.cpu) return;
        std::memcpy(parameters.cpu, values, sizeof values);
    }
    taa_unbind_textures(12);
    taa_pass_state(taa.history[write].get(), taa.pixel[taa.motion_samples > 1 ? 1 : 0].get(), width, height);
    gfx::Texture *sources[3] = {input, taa.history[read].get(), taa_frame.motion_ready ? taa.motion.get() : nullptr};
    gctx->set_textures(0, 3, sources);
    gfx::Sampler *sampler = taa.sampler.get();
    gctx->set_samplers(0, 1, &sampler);
    gctx->set_constants(gfx::PixelStage, 0, parameters);
    if (!by_dlss) gctx->draw(3, 0);   /* DLSS has written the history itself */
    taa_unbind_textures(3);
    gctx->set_targets(surface.texture.get(), nullptr);
    gfx::Texture *resolved[2] = {by_dlss ? input : nullptr, taa.history[write].get()};
    gctx->set_textures(0, 2, resolved);
    gctx->set_shader(gfx::Stage::Pixel, taa.sharpen.get());
    gctx->draw(3, 0);
    taa_unbind_textures(3);
    gctx->set_targets(nullptr, nullptr);
    /* The title goes on drawing into the twin: it starts from this. */
    if (surface.ms_texture) { surface.ms_stale = true; surface.ms_newer = false; }
    gfx::Box all = {0, 0, 0, surface.width, surface.height, 1};
    mark_written_region(surface, all);
    taa.history_index = write;
    taa.history_frame = surface_frame_serial;
}

/* The next scene's temporal targets and DLSS's feature, made while a loading
 * screen is up: its first frame made them all, 80 ms at 2160p. */
static std::atomic<float> prepare_wide{0.0f};
extern "C" void nv2a_gpu_prepare_scene(float wide)
{
    prepare_wide.store(wide >= 1.0f && wide <= 4.0f ? wide : 0.0f);
}

static void prepare_scene()
{
    float wide = prepare_wide.load(std::memory_order_relaxed);
    if (wide == 0.0f || taa_frame.scene || !scene_width) return;
    bool by_dlss = taa_setting.load(std::memory_order_relaxed) == 2;
    if (!taa_active() || msaa_samples > 1) { prepare_wide.store(0.0f); return; }
    if (by_dlss && dlss.state.load(std::memory_order_acquire) == 2) return;   /* still starting */
    prepare_wide.store(0.0f);
    ULONGLONG started = GetTickCount64();
    UINT width, height;
    bool fresh;
    screen_target_size(scene_width, scene_height, wide, width, height);
    if (!taa_pipeline() || !taa_history(width, height, fresh) || !taa_motion_target(width, height, 1)) return;
    bool evaluated = false;
    if (by_dlss && dlss_ready()) {
        /* One run on blank pictures: that makes the feature, and all it keeps. */
        const float zero[4] = {};
        gfx::TextureDesc description;
        description.width = width; description.height = height;
        description.format = gfx::Format::BGRA8;
        description.usage = gfx::RenderTarget | gfx::Sampled;
        gfx::Ref<gfx::Texture> color = gpu->create_texture(description);
        description.format = gfx::Format::R32F;
        gfx::Ref<gfx::Texture> blank_depth = gpu->create_texture(description);
        if (!color || !blank_depth) return;
        gctx->clear_color(color.get(), zero);
        gctx->clear_color(blank_depth.get(), zero);
        gctx->clear_color(taa.motion.get(), zero);
        gfx::Texture *depth = dlss_depth(blank_depth.get(), width, height), *motion = dlss_motion(width, height);
        gfx::Texture *output = taa.history[0].get();
        if (dlss_inputs_match(color.get(), depth, motion, output, width, height))
            evaluated = dlss_run(color.get(), depth, motion, output, width, height, 0.0f, 0.0f, true, 16.7f);
    }
    std::fprintf(stderr, "[GPU] the next scene's targets ready at %ux%u%s, in %llu ms\n", width, height,
                 evaluated ? " with DLAA" : "", (unsigned long long)(GetTickCount64() - started));
}

/* At a flip: a scene not resolved yet is now, and the next frame starts. */
static void taa_end_frame(const void *presented)
{
    (void)presented;
    if (taa_frame.pending && taa_frame.scene) {
        Surface *surface = surface_for_memory(taa_frame.scene);
        if (surface) taa_resolve(*surface, TAA_AT_FLIP);
    }
    if (taa_frame.scene) taa_frame.frames++;
    if (taa_trace()) {
        static ULONGLONG last;
        ULONGLONG now = GetTickCount64();
        if (!last) last = now;
        if (now - last >= 5000) {
            last = now;
            std::fprintf(stderr, "[TAA] %llu frames: %llu scene draws (%llu write motion; same draw %llu, by program %llu, "
                         "none %llu), resolved at 2D %llu / sampled %llu / flip %llu, %llu 3D draws after\n",
                         (unsigned long long)taa_frame.frames, (unsigned long long)taa_frame.draws,
                         (unsigned long long)taa_frame.motion_draws, (unsigned long long)taa_frame.matched,
                         (unsigned long long)taa_frame.by_program, (unsigned long long)taa_frame.unmatched,
                         (unsigned long long)taa_frame.resolves_2d, (unsigned long long)taa_frame.resolves_sampled,
                         (unsigned long long)taa_frame.resolves_flip,
                         (unsigned long long)taa_frame.late_3d);
            taa_frame.frames = taa_frame.draws = taa_frame.motion_draws = taa_frame.matched = 0;
            taa_frame.by_program = taa_frame.unmatched = taa_frame.late_3d = 0;
            taa_frame.resolves_2d = taa_frame.resolves_sampled = taa_frame.resolves_flip = 0;
        }
    }
    taa_frame.scene = nullptr;
    taa_frame.scene_depth = nullptr;
    taa_frame.pending = taa_frame.resolved = taa_frame.motion_ready = taa_frame.smaa = false;
    taa_frame.jitter_index++;
    taa_jitter(taa_frame.jitter_index, taa_frame.jitter);
    taa_motion.now ^= 1;
    taa_motion.pool[taa_motion.now].clear();
    taa_motion.by_draw[taa_motion.now].clear();
    taa_motion.by_program[taa_motion.now].clear();
    taa_motion.seen.clear();
    if (!taa_active() && (taa.motion || taa.history[0])) taa_release();
    if (!smaa_active() && smaa.input) { smaa.input.reset(); smaa.edges.reset(); smaa.weights.reset(); }
}

/* Ambient occlusion (nv2a_gpu_set_ambient_occlusion; issue #60): corners,
 * the feet of rocks and walls and what grows from the ground a little darker,
 * where less of the sky and the room around reaches them. Not the console's:
 * off unless asked for.
 *
 * GTAO (Jimenez and others, "Practical Realtime Strategies for Accurate
 * Indirect Occlusion", 2016): around each pixel, in a few directions across
 * the screen, how high the depth buffer rises towards the viewer on either
 * side, and from that how much of the hemisphere over the surface is open.
 * The surface's normal comes from the depth too. The noise of the few
 * directions is taken out by a blur along the surface, and with temporal AA
 * or DLAA on it changes each frame, for them to average as well.
 *
 * The title marks where its solid world is drawn and its water, mist,
 * particles and HUD are still to come (0x5EE00008): there the picture is
 * multiplied by the result, so none of those is darkened. The view is the
 * world's own: each solid draw's projection (rows of the bare projection with
 * the view in them, so their lengths and products give its scale, centre and
 * depth range) and the viewport its program ends with (c58, c59), the last
 * one before the mark used. A view in part of the screen (split screen) is
 * done in its part only.
 *
 * Worked out at the screen's density: a target twice as dense across (the
 * console's antialiased back buffer) takes one result for two pixels. */
static std::atomic<int> occlusion_setting{-1};

extern "C" void nv2a_gpu_set_ambient_occlusion(int level)
{
    occlusion_setting.store(std::clamp(level, 0, 3), std::memory_order_relaxed);
}

/* RECOMP_AO=0..3 wins over the setting. */
extern "C" int nv2a_gpu_ambient_occlusion(void)
{
    static const int forced = [] {
        const char *value = std::getenv("RECOMP_AO");
        return value && *value ? std::clamp(std::atoi(value), 0, 3) : -1;
    }();
    return forced >= 0 ? forced : std::max(occlusion_setting.load(std::memory_order_relaxed), 0);
}

static struct {
    /* the last solid draw's */
    const uint8_t *color = nullptr, *depth = nullptr;
    float rows[4][4], scale[4], offset[4];
    float logical[2], covered[2];   /* the view in the title's pixels, and in the target's */
    uint64_t frame = 0;
    bool seen = false;
    /* the passes' */
    gfx::Ref<gfx::Shader> linear, coarse, occlusion, blur_x, blur_y, apply;
    gfx::Ref<gfx::Texture> distance, distance4, result[2];
    uint32_t width = 0, height = 0;
    uint32_t reported = 0;
    float reported_focal = 0;
    bool failed = false;
    /* The world's fog: how much of a thing is seen 4, 8, 16 ... 512 away. */
    float fog[8] = {1, 1, 1, 1, 1, 1, 1, 1};
    uint64_t fog_frame = 0;
    uint32_t fog_tries = 0;
    /* views done this frame (their centres), without the title's marks */
    float done[8][2];
    uint32_t done_count = 0;
    uint64_t done_frame = 0;
} ao;

/* A title that marks nothing, but draws its layers (sky, world, the weapon in
 * hand) each in a part of the depth range of its own: the world's is the one
 * whose far end is from low to high (nv2a_gpu_set_occlusion_layer). It is
 * drawn when the first draw comes that is flat, of another layer or of another
 * view, or see-through: fixed-function, blended and without writing depth
 * (Serious Sam's particles and water; its walls' later passes write depth, and
 * the highlights on its models come from vertex programs). Once a frame for
 * each view. */
static std::atomic<float> occlusion_layer_low{0}, occlusion_layer_high{0};

extern "C" void nv2a_gpu_set_occlusion_layer(float low, float high)
{
    occlusion_layer_low.store(low);
    occlusion_layer_high.store(high);
}

/* Whether a draw is of that layer and not see-through, and its view's centre in pixels. */
static bool occlusion_world(const Nv2aGpuDraw &state, const float (*constants)[4], int projection, float centre[2])
{
    if (projection < 0 || projection + 4 > 192 || !constants || !state.depth_enable) return false;
    if (state.blend_enable && !state.depth_mask && !state.vertex_program) return false;
    const float *w = constants[projection + 3], forward = w[0] * w[0] + w[1] * w[1] + w[2] * w[2];
    if (!(forward > 1e-12f)) return false;
    float along[3];
    for (int row = 0; row < 3; row++) {
        const float *from = constants[projection + row];
        along[row] = (from[0] * w[0] + from[1] * w[1] + from[2] * w[2]) / forward;
        if (state.vertex_program) along[row] = along[row] * constants[58][row] + constants[59][row];
    }
    along[2] /= state.depth_format == 1 ? 65535.0f : 16777215.0f;
    centre[0] = along[0]; centre[1] = along[1];
    return along[2] >= occlusion_layer_low.load(std::memory_order_relaxed) &&
           along[2] <= occlusion_layer_high.load(std::memory_order_relaxed);
}

static bool occlusion_same_view(const float a[2], const float b[2])
{
    return std::fabs(a[0] - b[0]) < 2 && std::fabs(a[1] - b[1]) < 2;   /* the two paths' centres are half a pixel apart */
}

/* The title's fog comes out of its vertex programs (oFog), so the program is
 * run here for points straight ahead, ever farther. Fog a surface has of its
 * own (its height, its vertices') is not the distance's: what is seen is taken
 * against what is seen up close. False: this draw does not tell. */
static bool occlusion_fog(const Nv2aGpuDraw &state, const float (*constants)[4], int projection, float seen[8])
{
    if (!state.fog_enable || state.fog_mode != 0x2601) return false;
    static float work[192][4];
    std::memcpy(work, constants, sizeof work);
    const float *w = constants[projection + 3], length = w[0] * w[0] + w[1] * w[1] + w[2] * w[2];
    if (!(length > 1e-12f)) return false;
    float close = 0, result[8];
    for (int step = -1; step < 8; step++) {
        const float away = step < 0 ? 1.0f : (float)(4 << step);
        float attributes[16][4] = {};
        for (auto &attribute : attributes) attribute[3] = 1;
        for (int component = 0; component < 3; component++)
            attributes[0][component] = w[component] * (away - w[3]) / length;
        Nv2aCpuVertex vertex;
        if (!nv_cpu_vertex_execute(state.vertex_program, state.vertex_valid, state.vertex_start, attributes, work, &vertex) ||
                !(std::fabs(vertex.output[0][3] - away) < 0.01f * away)) return false;
        float visible = state.fog_parameters[0] + vertex.output[5][0] * state.fog_parameters[1] - 1;
        if (!nv_cpu_finite(visible)) return false;
        visible = std::clamp(visible, 0.0f, 1.0f);
        if (step < 0) { if ((close = visible) < 0.25f) return false; }
        else result[step] = std::min(visible / close, 1.0f);
    }
    std::memcpy(seen, result, sizeof result);
    return true;
}

/* A solid draw of the 3D scene: its view, for the mark after the last. */
static void occlusion_view(const Nv2aGpuDraw &state, const Surface &surface, const DepthSurface &depth,
                           const float (*constants)[4], int projection, const float *logical,
                           float covered_width, float covered_height)
{
    const bool layered = occlusion_layer_high.load(std::memory_order_relaxed) > 0;
    float centre[2] = {};
    if (layered) {
        if (!state.vertex_constants || !occlusion_world(state, constants, projection, centre)) return;
        if (ao.done_frame == surface_frame_serial)
            for (uint32_t view = 0; view < ao.done_count; view++)
                if (occlusion_same_view(ao.done[view], centre)) return;
    }
    if (projection < 0 || projection + 4 > 192 || (!state.vertex_program && !layered) || !state.vertex_constants ||
            state.blend_enable || !state.depth_enable || !state.depth_mask || (state.control0 & 0x10000u) ||
            state.topology != NV2A_GPU_TOPOLOGY_TRIANGLES || !screen_shaped(surface.width, surface.height)) return;
    std::memcpy(ao.rows, constants[projection], sizeof ao.rows);
    if (state.vertex_program) {
        std::memcpy(ao.scale, constants[58], sizeof ao.scale);
        std::memcpy(ao.offset, constants[59], sizeof ao.offset);
    } else {
        /* A fixed-function matrix ends in pixels and depth values: taken apart
         * into a bare projection and a viewport, as far about its centre as
         * the target goes on the nearer side (a part of a split screen too). */
        const float *w = ao.rows[3];
        for (int row = 0; row < 2; row++) {
            const float half = std::min(centre[row], logical[row] - centre[row]);
            if (!(half > 1)) return;
            ao.scale[row] = row ? -half : half;
            ao.offset[row] = centre[row];
            for (int component = 0; component < 4; component++)
                ao.rows[row][component] = (ao.rows[row][component] - centre[row] * w[component]) / ao.scale[row];
        }
        ao.scale[2] = 1; ao.offset[2] = 0;
    }
    ao.logical[0] = logical[0]; ao.logical[1] = logical[1];
    ao.covered[0] = covered_width; ao.covered[1] = covered_height;
    if (ao.fog_frame != surface_frame_serial) {   /* once a frame, from its first draw that tells */
        if (ao.frame != surface_frame_serial) ao.fog_tries = 0;
        if (ao.fog_tries < 8) {
            ao.fog_tries++;
            if (occlusion_fog(state, constants, projection, ao.fog)) ao.fog_frame = surface_frame_serial;
        }
    }
    ao.color = surface.memory; ao.depth = depth.memory;
    ao.frame = surface_frame_serial;
    ao.seen = true;
}

static const char occlusion_source[] = R"(
cbuffer Occlusion:register(b0){
 float4 size;     /* the result's, and one over it */
 float4 view;     /* across and down: position over distance = pixel * .xz + .yw */
 float4 range;    /* distance = y / (stored - x); z target pixels a result pixel across */
 float4 params;   /* radius, strength (a power), the frame's noise, farthest reach in pixels */
 float4 fade;     /* gone from x to y away; z depth tolerance */
 float4 fog[2];   /* what the fog leaves of a thing 4, 8, 16 ... 512 away */
 int4 part;       /* the view: first and last pixel */
};
Texture2D<float> image:register(t0);      /* the depth, then distances */
Texture2D<float> image4:register(t1);     /* distances, one in four each way */
Texture2D<float2> result:register(t2);    /* how open, and the distance */
#define FAR 60000.0
float4 vs(uint id:SV_VertexID):SV_Position{float2 t=float2((id<<1)&2,id&2);return float4(t*float2(2,-2)+float2(-1,1),0,1);}
float linear_ps(float4 p:SV_Position):SV_Target{
 float stored=image.Load(int3(int(p.x)*int(range.z),int(p.y),0));
 float w=range.y/(stored-range.x);
 return stored<1&&w>0&&w<FAR?w:FAR;
}
/* One pixel of each four by four, not their mean: a mean is a surface that
   is not there. Not the same one in each row, or a railing could be lost. */
float coarse_ps(float4 p:SV_Position):SV_Target{
 int2 at=int2(p.xy),from=at*4+int2(1+(at.y&1),1+(at.x&1));
 return image.Load(int3(clamp(from,part.xy,part.zw),0));
}
float3 place(float2 pixel,float w){return float3((pixel*view.xz+view.yw)*w,w);}
float near_at(int2 pixel){return image.Load(int3(clamp(pixel,part.xy,part.zw),0));}
/* The surface's slope one way: of the two sides, the one that goes on as
   the pixel after it does, so an edge takes its own surface's. */
float3 slope(int2 pixel,int2 way,float w){
 float a=near_at(pixel-way),a2=near_at(pixel-2*way),b=near_at(pixel+way),b2=near_at(pixel+2*way);
 float2 centre=float2(pixel)+0.5;
 bool before=abs(2*a-a2-w)<abs(2*b-b2-w);
 return before?place(centre,w)-place(centre-way,a):place(centre+way,b)-place(centre,w);
}
float2 occlusion_ps(float4 p:SV_Position):SV_Target{
 int2 pixel=int2(p.xy);
 float w=image.Load(int3(pixel,0));
 if(w>=fade.y)return float2(1,w);
 float3 normal=cross(slope(pixel,int2(1,0),w),slope(pixel,int2(0,1),w));
 float3 here=place(p.xy,w)*0.9995,towards=normalize(-here);
 float len2=dot(normal,normal);
 if(!(len2>0))return float2(1,w);
 normal*=rsqrt(len2);
 if(dot(normal,towards)<0)normal=-normal;
 float radius=params.x,pixels=radius/(w*abs(view.x));
 if(pixels<1.5)return float2(1,w);
 pixels=min(pixels,params.w);
 float down=abs(view.x)/abs(view.z);   /* a target's pixels need not be square */
 float2 moved=float2(pixel)+5.588238*params.z;
 float turn=frac(52.9829189*frac(dot(moved,float2(0.06711056,0.00583715))));
 float along=frac(turn*7.0+frac(52.9829189*frac(dot(moved.yx+17.0,float2(0.06711056,0.00583715)))));
 float open=0,all=0;
 const int SLICES=3,STEPS=3;
 for(int slice=0;slice<SLICES;slice++){
  float angle=(slice+turn)*(3.14159265/SLICES),s,c;
  sincos(angle,s,c);
  float2 way=float2(c,s*down);
  float3 direction=float3(c*sign(view.x),s*sign(view.z),0);
  float3 across=direction-dot(direction,towards)*towards,axis=normalize(cross(across,towards));
  float3 flat_normal=normal-axis*dot(normal,axis);
  float flat_length=max(length(flat_normal),1e-4);
  float cos_n=saturate(dot(flat_normal,towards)/flat_length);
  float n=(dot(across,flat_normal)<0?-1:1)*acos(cos_n);
  float low0=cos(n+1.57079633),low1=cos(n-1.57079633),high0=low0,high1=low1;
  for(int k=0;k<STEPS;k++){
   float t=(k+along)/STEPS; t*=t;
   float2 reach=way*max(t*pixels,1.25+k);
   bool wide=t*pixels>12;
   [unroll]for(int side=0;side<2;side++){
    int2 at=int2(floor(p.xy+(side?-reach:reach)));
    if(any(at<part.xy)||any(at>part.zw))continue;
    float2 from; float there;
    if(wide){int2 q=at>>2;there=image4.Load(int3(q,0));from=clamp(q*4+int2(1+(q.y&1),1+(q.x&1)),part.xy,part.zw)+0.5;}
    else{there=image.Load(int3(at,0));from=float2(at)+0.5;}
    float3 delta=place(from,there)-here;
    float apart=length(delta),toward=dot(delta,towards);
    /* Full within a third of the radius, nothing from the radius on; what
       stands out towards the viewer counts as farther off. The depth buffer
       has no backs, and a leaf in front is not a wall to its bottom: without
       this a bush was all one dark corner. */
    float weight=saturate((radius-sqrt(apart*apart+3*toward*toward))/(radius*0.65));
    float rise=toward/max(apart,1e-5);
    if(side){rise=lerp(low1,rise,weight);high1=rise>high1?rise:lerp(high1,rise,0.25);}
    else{rise=lerp(low0,rise,weight);high0=rise>high0?rise:lerp(high0,rise,0.25);}
   }
  }
  float h0=-acos(clamp(high1,-1,1)),h1=acos(clamp(high0,-1,1)),sin_n=sin(n);
  open+=flat_length*0.25*((cos_n+2*h0*sin_n-cos(2*h0-n))+(cos_n+2*h1*sin_n-cos(2*h1-n)));
  all+=flat_length*(cos_n+n*sin_n);
 }
 /* Of what these few directions have with nothing around: they do not come to
    the whole on a surface seen from low, and an open floor was darkened. */
 return float2(saturate(open/max(all,1e-4)),w);
}
/* The noise out, along the surface only: a pixel counts by how near it is to
   where the surface here, going on at its slope, would be. */
float2 blur(int2 pixel,int2 way){
 float2 here=result.Load(int3(pixel,0));
 if(here.y>=fade.y)return here;
 float a=result.Load(int3(clamp(pixel-way,part.xy,part.zw),0)).y,b=result.Load(int3(clamp(pixel+way,part.xy,part.zw),0)).y;
 float rate=abs(here.y-a)<abs(b-here.y)?here.y-a:b-here.y,sum=here.x,total=1;
 rate=clamp(rate,-0.05*here.y,0.05*here.y);
 for(int i=-4;i<=4;i++){
  if(i==0)continue;
  int2 at=pixel+way*i;
  if(any(at<part.xy)||any(at>part.zw))continue;
  float2 other=result.Load(int3(at,0));
  float off=abs(other.y-(here.y+rate*i))/(here.y*fade.z);
  float weight=saturate(1.5-off)*exp(-0.09*i*i);
  sum+=other.x*weight; total+=weight;
 }
 return float2(sum/total,here.y);
}
float2 blur_x_ps(float4 p:SV_Position):SV_Target{return blur(int2(p.xy),int2(1,0));}
float2 blur_y_ps(float4 p:SV_Position):SV_Target{return blur(int2(p.xy),int2(0,1));}
float through_fog(float w){
 float octave=clamp(log2(max(w,0.01))-2,0,6.999); int i=int(octave);
 return lerp(fog[i>>2][i&3],fog[(i+1)>>2][(i+1)&3],exp2(octave-i)-1);
}
/* What the picture is multiplied by. A corner is lit by its walls too (the
   paper's fit for light that has bounced, for a middling grey). */
float shade(float4 p){
 float2 here=result.Load(int3(int(p.x)/int(range.z),int(p.y),0));
 float open=here.x,grey=0.4;
 float3 fit=float3(2.0404*grey-0.3324,-4.7951*grey+0.6417,2.7552*grey+0.6903);
 float lit=max(open,((open*fit.x+fit.y)*open+fit.z)*open);
 return lerp(1,pow(saturate(lit),params.y),saturate((fade.y-here.y)/(fade.y-fade.x))*through_fog(here.y));
}
float4 apply_ps(float4 p:SV_Position):SV_Target{return float4(shade(p).xxx,1);}
)";

static bool occlusion_pipeline()
{
    if (ao.failed || !taa_pipeline()) return false;   /* its triangle over the screen */
    if (ao.apply) return true;
    const struct { gfx::Ref<gfx::Shader> &shader; const char *entry; } passes[] = {
        {ao.linear, "linear_ps"}, {ao.coarse, "coarse_ps"}, {ao.occlusion, "occlusion_ps"},
        {ao.blur_x, "blur_x_ps"}, {ao.blur_y, "blur_y_ps"}, {ao.apply, "apply_ps"}};
    for (const auto &pass : passes)
        if (!(pass.shader = make_shader(gfx::Stage::Pixel, occlusion_source, sizeof occlusion_source - 1,
                                        "ambient occlusion", pass.entry, D3DCOMPILE_OPTIMIZATION_LEVEL3))) {
            std::fprintf(stderr, "[GPU] ambient occlusion unavailable\n");
            ao.failed = true;
            ao.apply.reset();
            return false;
        }
    return true;
}

static void occlusion_release()
{
    ao.distance.reset(); ao.distance4.reset();
    ao.result[0].reset(); ao.result[1].reset();
    ao.width = ao.height = 0;
}

static bool occlusion_targets(uint32_t width, uint32_t height)
{
    if (ao.distance && ao.width == width && ao.height == height) return true;
    occlusion_release();
    gfx::TextureDesc description;
    description.usage = gfx::RenderTarget | gfx::Sampled;
    description.width = width; description.height = height;
    description.format = gfx::Format::R32F;
    ao.distance = gpu->create_texture(description);
    description.format = gfx::Format::RG16F;
    for (auto &result : ao.result) result = gpu->create_texture(description);
    description.width = (width + 3) / 4; description.height = (height + 3) / 4;
    description.format = gfx::Format::R32F;
    ao.distance4 = gpu->create_texture(description);
    if (!ao.distance || !ao.distance4 || !ao.result[0] || !ao.result[1]) {
        occlusion_release();
        return false;
    }
    ao.width = width; ao.height = height;
    return true;
}

/* At the title's mark: the solid world is drawn. */
static void occlusion_draw()
{
    const int level = nv2a_gpu_ambient_occlusion();
    if (!level) { if (ao.distance) occlusion_release(); return; }
    if (!ao.seen || ao.frame != surface_frame_serial || !gpu || !gctx) return;
    ao.seen = false;
    Surface *surface = surface_for_memory(ao.color);
    if (!surface || !surface->texture) return;
    DepthSurface *depth = nullptr;
    for (auto &candidate : depth_surfaces)
        if (candidate.memory == ao.depth && candidate.texture && candidate.used_frame == surface_frame_serial &&
                candidate.texture_width == surface->texture_width && candidate.texture_height == surface->texture_height &&
                (!depth || candidate.last_used > depth->last_used)) depth = &candidate;
    if (!depth) return;

    /* The view from its projection's rows: right and up are square to forward. */
    const auto dot = [](const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
    const float *w = ao.rows[3];
    const float forward = dot(w, w);
    if (!(forward > 1e-12f)) return;
    float centre[2], focal[2];
    for (int row = 0; row < 2; row++) {
        centre[row] = dot(ao.rows[row], w) / forward;
        float beside[3];
        for (int component = 0; component < 3; component++)
            beside[component] = ao.rows[row][component] - centre[row] * w[component];
        focal[row] = std::sqrt(dot(beside, beside) / forward);   /* over forward: a model's own scale */
    }
    const float along = dot(ao.rows[2], w) / forward, ahead = ao.rows[2][3] - along * w[3];
    const float most = depth->format == 1 ? 65535.0f : 16777215.0f;
    const float base = (along * ao.scale[2] + ao.offset[2]) / most, span = ahead * ao.scale[2] / most;
    const uint32_t width = surface->texture_width, height = surface->texture_height;
    const float across = ao.logical[0] / ao.covered[0], down = ao.logical[1] / ao.covered[1];
    if (!nv_cpu_finite(base) || !nv_cpu_finite(span) || !(std::fabs(span) > 1e-12f) || !(focal[0] > 0.01f) ||
            !(focal[1] > 0.01f) || !(std::fabs(ao.scale[0]) > 1.0f) || !(std::fabs(ao.scale[1]) > 1.0f)) return;
    /* pixel to position over distance */
    float view[4] = {across / (ao.scale[0] * focal[0]), (-ao.offset[0] / ao.scale[0] - centre[0]) / focal[0],
                     down / (ao.scale[1] * focal[1]), (-ao.offset[1] / ao.scale[1] - centre[1]) / focal[1]};
    const uint32_t dense = std::fabs(view[0]) * 1.5f < std::fabs(view[2]) ? 2 : 1;
    view[0] *= (float)dense;
    const uint32_t result_width = (width + dense - 1) / dense;
    /* The part of the target this view is drawn in. */
    float left = (ao.offset[0] - std::fabs(ao.scale[0])) / across, right = (ao.offset[0] + std::fabs(ao.scale[0])) / across;
    float top = (ao.offset[1] - std::fabs(ao.scale[1])) / down, bottom = (ao.offset[1] + std::fabs(ao.scale[1])) / down;
    gfx::Rect part = {std::clamp((int)std::lround(left), 0, (int)width), std::clamp((int)std::lround(top), 0, (int)height),
                      std::clamp((int)std::lround(right), 0, (int)width), std::clamp((int)std::lround(bottom), 0, (int)height)};
    if (part.right - part.left < 16 || part.bottom - part.top < 16) return;
    if (ao.fog_frame != surface_frame_serial) std::fill(std::begin(ao.fog), std::end(ao.fog), 1.0f);
    if (!occlusion_pipeline() || !occlusion_targets(result_width, height)) return;

    /* How strong, how far around (world units: metres, near enough), and from
     * how far away it is gone. */
    static const float strengths[4] = {0, 1.2f, 2.0f, 3.0f};
    static const auto setting = [](const char *name, float otherwise) {
        const char *value = std::getenv(name);
        return value && *value ? (float)std::atof(value) : otherwise;
    };
    static const float radius = std::clamp(setting("RECOMP_AO_RADIUS", 1.0f), 0.05f, 20.0f);
    static const float strength = setting("RECOMP_AO_STRENGTH", -1.0f);
    static const bool show = setting("RECOMP_AO_SHOW", 0) != 0;
    struct { float size[4], view[4], range[4], params[4], fade[4], fog[8]; int32_t part[4]; } values = {
        {(float)result_width, (float)height, 1.0f / result_width, 1.0f / height},
        {view[0], view[1], view[2], view[3]},
        {base, span, (float)dense, 0},
        {radius, strength >= 0 ? strength : strengths[level],
         taa_active() ? (float)(surface_frame_serial % 64) : 0.0f, height * 0.2f},
        {60, 120, 0.012f, 0},
        {ao.fog[0], ao.fog[1], ao.fog[2], ao.fog[3], ao.fog[4], ao.fog[5], ao.fog[6], ao.fog[7]},
        {part.left / (int)dense, part.top, (part.right - 1) / (int)dense, part.bottom - 1}};
    if (ao.reported < 6 && std::fabs(focal[0] - ao.reported_focal) > 0.02f * focal[0]) {
        ao.reported++;
        ao.reported_focal = focal[0];
        std::fprintf(stderr, "[GPU] ambient occlusion: %ux%u for a %ux%u view at %d,%d of %ux%u, field %.1f x %.1f degrees, "
                     "nearest %.3f, radius %.2f, strength %.2f, seen through the fog 16 away %.2f, 32 %.2f, 64 %.2f\n", result_width, height, part.right - part.left,
                     part.bottom - part.top, part.left, part.top, width, height,
                     2 * std::atan(1 / focal[0]) * 57.29578f, 2 * std::atan(1 / focal[1]) * 57.29578f,
                     span / (0.0f - base), radius, values.params[1], ao.fog[2], ao.fog[3], ao.fog[4]);
    }
    resolve_depth(*depth);
    const gfx::Rect inside = {values.part[0], values.part[1], values.part[2] + 1, values.part[3] + 1};
    gfx::Texture *none[3] = {};
    const auto pass = [&](gfx::Shader *shader, gfx::Texture *target, uint32_t target_width, uint32_t target_height,
                          gfx::Rect scissor, gfx::Texture *t0, gfx::Texture *t1, gfx::Texture *t2) {
        gfx::Upload memory = gctx->upload(gfx::UploadKind::Constants, sizeof values, 256);
        if (!memory) return;
        std::memcpy(memory.cpu, &values, sizeof values);
        taa_pass_state(target, shader, target_width, target_height);
        gfx::Texture *sources[3] = {t0, t1, t2};
        gctx->set_scissor(scissor);
        gfx::RasterDesc raster;
        raster.depth_clip = false;
        raster.scissor = true;
        raster.multisample = target->desc().samples > 1;
        gctx->set_raster(raster);
        gctx->set_textures(0, 3, sources);
        gctx->set_constants(gfx::PixelStage, 0, memory);
        if (shader == ao.apply.get() && !show) {
            gfx::BlendDesc darken;   /* the picture times the result */
            darken.enable = true;
            darken.source = gfx::Blend::Zero;
            darken.destination = gfx::Blend::SrcColor;
            darken.write_mask = 7;
            gctx->set_blend(darken);
        }
        gctx->draw(3, 0);
        gctx->set_textures(0, 3, none);
    };
    gctx->set_targets(nullptr, nullptr);
    taa_unbind_textures(12);
    pass(ao.linear.get(), ao.distance.get(), result_width, height, inside, depth->texture.get(), nullptr, nullptr);
    pass(ao.coarse.get(), ao.distance4.get(), (result_width + 3) / 4, (height + 3) / 4,
         {inside.left / 4, inside.top / 4, (inside.right + 3) / 4, (inside.bottom + 3) / 4},
         ao.distance.get(), nullptr, nullptr);
    pass(ao.occlusion.get(), ao.result[0].get(), result_width, height, inside, ao.distance.get(), ao.distance4.get(), nullptr);
    pass(ao.blur_x.get(), ao.result[1].get(), result_width, height, inside, nullptr, nullptr, ao.result[0].get());
    pass(ao.blur_y.get(), ao.result[0].get(), result_width, height, inside, nullptr, nullptr, ao.result[1].get());
    gfx::Texture *color = nullptr, *unused = nullptr;
    bind_draw_targets(surface, nullptr, color, unused);
    pass(ao.apply.get(), color, width, height, part, nullptr, nullptr, ao.result[0].get());
    gctx->set_targets(nullptr, nullptr);
    /* The part of the picture changed, in the title's pixels. */
    gfx::Box region = {part.left * surface->width / width, part.top * surface->height / height, 0,
                       (part.right * surface->width + width - 1) / width,
                       (part.bottom * surface->height + height - 1) / height, 1};
    mark_written_region(*surface, region);
}

/* Before each draw, for a title without marks. */
static void occlusion_layered(const Nv2aGpuDraw &state)
{
    if (!(occlusion_layer_high.load(std::memory_order_relaxed) > 0) || !ao.seen || ao.frame != surface_frame_serial ||
            state.color != ao.color) return;
    float centre[2];
    const float now[2] = {ao.offset[0], ao.offset[1]};
    if (occlusion_world(state, state.vertex_constants, projection_register(state), centre) && occlusion_same_view(centre, now)) return;
    occlusion_draw();
    ao.seen = false;
    if (ao.done_frame != surface_frame_serial) { ao.done_frame = surface_frame_serial; ao.done_count = 0; }
    if (ao.done_count < 8) { ao.done[ao.done_count][0] = now[0]; ao.done[ao.done_count++][1] = now[1]; }
}

/* See-through fade. The title draws its see-through world (water, mist, the
 * waterfall) and then its particles, none of it writing depth, so a puff of
 * smoke behind the waterfall came out over it, crisp. The title marks where
 * those two parts of its frame start and end in the push buffer (method 0x1FC,
 * nv2a_gpu_host_marker), and here, while the first goes, each see-through draw
 * also records its pixels' distance (w), the nearest kept, and how solid it
 * is there, built up layer over layer, in a target of its own;
 * while the second goes, a particle's pixels behind that by more than a few
 * percent fade (NV_SEE_THROUGH in the shader). What the mist and falls put over
 * the picture, and how much of it they let through, is kept too (tint), so a
 * particle behind them can be blended as if they had come after it. The title draws the first part
 * twice, its water taken the first time and the rest the second (only). */
static struct {
    int window;      /* 1: the see-through world drawing; 2: the particles after it */
    int only;        /* 1: only its water is drawn now; 2: only the rest; 0: all */
    bool written;    /* the target holds this frame's distances */
    gfx::Ref<gfx::Texture> target, tint;
    uint32_t width, height;
    gfx::Ref<gfx::Shader> uncombined[16];
    bool uncombined_failed[16];
    uint64_t recorded, faded;
} see_through;

extern "C" void nv2a_gpu_host_marker(uint32_t value)
{
    switch (value) {
    case 0x5EE00008u: occlusion_draw(); break;   /* the solid world is drawn */
    case 0x5EE00001u: see_through.window = 1; see_through.only = 0; see_through.written = false; break;
    case 0x5EE00006u: see_through.only = 1; break;
    case 0x5EE00007u: see_through.only = 2; break;
    case 0x5EE00005u: see_through.window = 1; break;   /* more of it, recorded with the rest */
    case 0x5EE00003u: see_through.window = see_through.written ? 2 : 0; break;
    case 0x5EE00002u: case 0x5EE00004u: see_through.window = 0; see_through.only = 0; break;
    default: break;
    }
}

static bool see_through_target(uint32_t width, uint32_t height)
{
    if (!see_through.target || see_through.width != width || see_through.height != height) {
        gfx::TextureDesc desc;
        desc.width = width; desc.height = height;
        desc.format = gfx::Format::RGBA16F;   /* the mist and the water, NV_SEE_THROUGH */
        desc.usage = gfx::Sampled | gfx::RenderTarget;
        see_through.target = gpu->create_texture(desc);
        see_through.tint = gpu->create_texture(desc);
        see_through.width = width; see_through.height = height;
        see_through.written = false;
        if (!see_through.target || !see_through.tint) {
            see_through.target = nullptr;
            return false;
        }
    }
    if (!see_through.written) {
        const float far_away[4] = {65504.0f, 65504.0f, 1, 0};
        gctx->clear_color(see_through.target.get(), far_away);
        const float nothing[4] = {0, 0, 0, 1};
        gctx->clear_color(see_through.tint.get(), nothing);
        see_through.written = true;
    }
    return true;
}

static gfx::Shader *see_through_uncombined(uint32_t mode)
{
    if (!see_through.uncombined[mode] && !see_through.uncombined_failed[mode]) {
        const D3D_SHADER_MACRO defines[] = {{"NV_SEE_THROUGH", see_through_digits[mode]},
                                            {see_through_debug() ? "NV_SEE_DEBUG" : nullptr, "1"}, {nullptr, nullptr}};
        ComPtr<ID3DBlob> code, errors;
        if (SUCCEEDED(compile_shader_cached(nv2a_gpu_shader_source, sizeof nv2a_gpu_shader_source - 1, "NV2A", defines,
                                            "ps_uncombined", "ps_5_0", D3DCOMPILE_IEEE_STRICTNESS, code, errors)))
            see_through.uncombined[mode] = gpu->create_shader(gfx::Stage::Pixel, code->GetBufferPointer(),
                                                              code->GetBufferSize());
        if (!see_through.uncombined[mode]) {
            see_through.uncombined_failed[mode] = true;
            std::fprintf(stderr, "[GPU] see-through shader %u: %s\n", mode,
                         errors ? (const char *)errors->GetBufferPointer() : "creation failed");
        }
    }
    return see_through.uncombined[mode].get();
}

/* The title's water, better than its own (nv2a_gpu_set_water; issue #59). Off
 * unless asked for: the console's is a flat sheet with a rippling picture on
 * it, blended over what is below, cut off hard at the shore, mirroring
 * nothing. The title draws all of it one way (water_draw) and in the world's own place,
 * after its solid world, so the picture and the depth behind it are there to
 * be used: they are copied before the first of it in a view (water_scene),
 * and its pixel shader takes its colour from the title's combiners and goes
 * on from there (water_surface in the shader).
 *
 * What a mirrored ray does not meet in the picture -- the sky overhead, most
 * of the time -- comes from a small map of the far world all round, filled in
 * as the view turns (sky).
 *
 * Its sheets do not come far to near, and this replaces the picture where the
 * title's blends over it, so each draw first records its distance and then
 * leaves out what is behind the nearest (nearest). */
static std::atomic<int> water_setting{-1};

extern "C" void nv2a_gpu_set_water(int style)
{
    water_setting.store(std::clamp(style, 0, 2), std::memory_order_relaxed);
}

/* RECOMP_WATER=0..2 wins over the setting. */
static int water_style()
{
    static const int forced = [] {
        const char *value = std::getenv("RECOMP_WATER");
        return value && *value ? std::clamp(std::atoi(value), 0, 2) : -1;
    }();
    return forced >= 0 ? forced : std::max(water_setting.load(std::memory_order_relaxed), 0);
}

static struct {
    struct {
        float screen[3][4], world[3][4], eye[4], part[4], more[4];
    } values;
    gfx::Ref<gfx::Shader> linear, sky_pass, nearest_pass;
    gfx::Ref<gfx::Texture> scene, distance, nearest, sky, waves;
    gfx::Ref<gfx::Sampler> smooth;
    uint32_t width = 0, height = 0;
    uint64_t frame = 0;                 /* the view the copies are of */
    const uint8_t *color = nullptr;
    float view[4] = {};
    uint64_t clock_frame = 0;
    double clock = 0, last = 0, moved = 0;   /* seconds */
    const void *ripple = nullptr;
    bool failed = false, told = false;
} water;

static bool water_draw(const Nv2aGpuDraw &state, int projection)
{
    /* Its picture, the ripples' bump map and the picture again bent by it. */
    if (state.stage_program != 0x1821u || state.textures[1].format != 0x28u || state.textures[0].cube ||
            state.textures[2].cube || projection != 96 || !state.vertex_program || !state.vertex_constants ||
            !state.color || !state.depth || !state.depth_enable || state.depth_mask || (state.control0 & 0x10000u) ||
            !state.blend_enable || state.blend_source != 0x302u || state.blend_destination != 0x303u ||
            state.topology != NV2A_GPU_TOPOLOGY_TRIANGLES || !(state.color_mask & 0x01010101u)) return false;
    for (int row = 0; row < 3; row++)   /* at the world's own place */
        for (int column = 0; column < 4; column++)
            if (state.vertex_constants[100 + row][column] != (row == column ? 1.0f : 0.0f)) return false;
    return true;
}

/* Waves that meet themselves at the edges, 256 across: slopes in red and
 * green, the height in blue and the slope's square in alpha, so a smaller
 * level still says how rough what it averages was. */
static gfx::Ref<gfx::Texture> water_waves()
{
    const int size = 256, waves = 56;
    std::vector<float> texels((size_t)size * size * 4);
    uint32_t seed = 0x2F6E2B1u;
    const auto random = [&seed] { seed = seed * 1664525u + 1013904223u; return (seed >> 8) / 16777216.0f; };
    const float turn = 6.2831853f;
    double total = 0;
    for (int wave = 0; wave < waves; wave++) {
        const float length = 2.0f * std::pow(13.0f, (float)wave / (waves - 1)), way = (random() - 0.5f) * 4.2f;
        const int x = (int)std::lround(length * std::cos(way)), y = (int)std::lround(length * std::sin(way));
        const float k = std::sqrt((float)(x * x + y * y)), phase = random() * turn;
        if (!(k > 0)) continue;
        const float steep = std::pow(k, -0.35f);   /* the slope it adds */
        float across[2][256], down[2][256];
        for (int i = 0; i < size; i++) {
            across[0][i] = std::cos(turn * x * i / size + phase); across[1][i] = std::sin(turn * x * i / size + phase);
            down[0][i] = std::cos(turn * y * i / size); down[1][i] = std::sin(turn * y * i / size);
        }
        for (int row = 0; row < size; row++)
            for (int column = 0; column < size; column++) {
                const float c = across[0][column] * down[0][row] - across[1][column] * down[1][row];
                const float s = across[1][column] * down[0][row] + across[0][column] * down[1][row];
                float *texel = &texels[((size_t)row * size + column) * 4];
                texel[0] -= steep * s * x / k; texel[1] -= steep * s * y / k;
                texel[2] += steep * c / k;
            }
        total += 0.5 * steep * steep;
    }
    const float scale = 0.42f / (float)std::sqrt(total);   /* both ways together, root mean square */
    for (size_t at = 0; at < texels.size(); at += 4) {
        texels[at] *= scale; texels[at + 1] *= scale; texels[at + 2] *= scale * 2;
        texels[at + 3] = texels[at] * texels[at] + texels[at + 1] * texels[at + 1];
    }
    std::vector<uint8_t> bytes;
    gfx::SubresourceData levels[9];
    size_t offsets[9];
    int level = 0;
    for (int side = size; side; side >>= 1, level++) {
        offsets[level] = bytes.size();
        for (size_t at = 0; at < (size_t)side * side * 4; at++) {
            const float value = (at & 3) == 3 ? texels[at] : texels[at] * 0.5f + 0.5f;
            bytes.push_back((uint8_t)std::lround(std::clamp(value, 0.0f, 1.0f) * 255));
        }
        for (int row = 0; row < side / 2; row++)
            for (int column = 0; column < side / 2; column++)
                for (int part = 0; part < 4; part++) {
                    const size_t from = ((size_t)row * 2 * side + column * 2) * 4 + part;
                    texels[((size_t)row * (side / 2) + column) * 4 + part] =
                        (texels[from] + texels[from + 4] + texels[from + side * 4] + texels[from + side * 4 + 4]) / 4;
                }
    }
    for (int i = 0; i < level; i++)
        levels[i] = {bytes.data() + offsets[i], (uint32_t)(size >> i) * 4, (uint32_t)(size >> i) * (uint32_t)(size >> i) * 4};
    gfx::TextureDesc description;
    description.width = description.height = size;
    description.mips = (uint32_t)level;
    description.format = gfx::Format::RGBA8;
    description.usage = gfx::Sampled | gfx::Immutable;
    return gpu->create_texture(description, levels);
}

static const char water_source[] = R"(
cbuffer Water:register(b1){
 float4 screen[3]; float4 world[3]; float4 eye; float4 part; float4 more;
};
Texture2D<float4> scene:register(t0);
Texture2D<float> image:register(t1);      /* the depth, then distances */
float linear_ps(float4 p:SV_Position):SV_Target{
 float stored=image.Load(int3(int2(p.xy),0)),w=screen[0].w/(stored-more.w);
 return stored<1&&w>0&&w<60000?w:60000;
}
/* The far world: a place in the map is a way up from here (water_sky). */
float4 sky_ps(float4 p:SV_Position):SV_Target{
 float2 at=p.xy*more.z*2-1;
 float3 way=float3(at.x+at.y,0,at.x-at.y)*0.5; way.y=1-abs(way.x)-abs(way.z);
 way=normalize(way);
 float3 q=float3(dot(screen[0].xyz,way),dot(screen[1].xyz,way),dot(screen[2].xyz,way));
 if(!(q.z>0.05))discard;
 float2 pixel=q.xy/q.z;
 if(any(pixel<part.xy+4)||any(pixel>part.zw-4))discard;
 int2 middle=int2(pixel);
 if(image.Load(int3(middle,0))<15)discard;
 float3 sum=0; float total=0;
 for(int i=0;i<9;i++){
  int2 near=clamp(middle+(int2(i%3,i/3)-1)*3,int2(part.xy),int2(part.zw));
  float weight=image.Load(int3(near,0))<15?0:1;
  sum+=scene.Load(int3(near,0)).rgb*weight; total+=weight;
 }
 return float4(sum/max(total,1),0.25);
}
)";

static bool water_pipeline()
{
    if (water.failed || !taa_pipeline()) return false;   /* its triangle over the screen */
    if (water.waves) return true;
    water.linear = make_shader(gfx::Stage::Pixel, water_source, sizeof water_source - 1, "water", "linear_ps");
    water.sky_pass = make_shader(gfx::Stage::Pixel, water_source, sizeof water_source - 1, "water", "sky_ps");
    const D3D_SHADER_MACRO defines[] = {{"NV_WATER_NEAREST", "1"}, {nullptr, nullptr}};
    water.nearest_pass = make_shader(gfx::Stage::Pixel, nv2a_gpu_shader_source, sizeof nv2a_gpu_shader_source - 1,
                                     "NV2A", "ps_water_nearest", D3DCOMPILE_OPTIMIZATION_LEVEL3, defines);
    gfx::SamplerDesc smooth;
    smooth.min = smooth.mag = smooth.mip = gfx::Filter::Linear;
    smooth.anisotropy = 8;
    smooth.u = smooth.v = smooth.w = gfx::Address::Wrap;
    water.smooth = gpu->create_sampler(smooth);
    gfx::TextureDesc description;
    description.width = description.height = 96;
    description.format = gfx::Format::RGBA16F;
    description.usage = gfx::RenderTarget | gfx::Sampled;
    water.sky = gpu->create_texture(description);
    if (water.linear && water.sky_pass && water.nearest_pass && water.smooth && water.sky) water.waves = water_waves();
    if (!water.waves) {
        std::fprintf(stderr, "[GPU] water: unavailable, the title's own drawn\n");
        water.failed = true;
        return false;
    }
    return true;
}

static void water_release()
{
    water.scene.reset(); water.distance.reset(); water.nearest.reset();
    water.width = water.height = 0;
    water.frame = 0;
}

static bool water_targets(const gfx::Texture &color)
{
    const uint32_t width = color.desc().width, height = color.desc().height;
    if (water.scene && water.width == width && water.height == height &&
            water.scene->desc().format == color.desc().format) return true;
    water_release();
    gfx::TextureDesc description;
    description.width = width; description.height = height;
    description.format = color.desc().format;
    description.usage = gfx::Sampled;
    water.scene = gpu->create_texture(description);
    description.format = gfx::Format::R32F;
    description.usage = gfx::RenderTarget | gfx::Sampled;
    water.distance = gpu->create_texture(description);
    water.nearest = gpu->create_texture(description);
    if (!water.scene || !water.distance || !water.nearest) { water_release(); return false; }
    water.width = width; water.height = height;
    return true;
}

/* Its waves go on while the title's own ripples do, which change picture many
 * times a second: not while the game is paused. */
static void water_clock(const void *ripple)
{
    if (water.clock_frame == surface_frame_serial) return;
    water.clock_frame = surface_frame_serial;
    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (ripple != water.ripple) { water.ripple = ripple; water.moved = now; }
    if (now - water.moved < 0.35) water.clock += std::clamp(now - water.last, 0.0, 0.1);
    water.last = now;
    if (water.clock > 7200) water.clock -= 7200;
}

/* Before a draw of the title's water: the view it is in, and at the view's
 * first the copies of what is behind. False: drawn as the title draws it. */
static bool water_scene(const Nv2aGpuDraw &state, Surface &surface, DepthSurface &depth, const float (*constants)[4],
                        const float *logical, float covered_width, float covered_height)
{
    if (!screen_shaped(surface.width, surface.height) || !surface.texture || !depth.texture ||
            surface.texture_width != depth.texture_width || surface.texture_height != depth.texture_height) return false;
    const float (*c)[4] = constants;
    /* The world to the target's pixels, times w: the projection and the
     * viewport the title's programs end with (c58, c59). */
    const double across = covered_width / logical[0], down = covered_height / logical[1];
    if (!nv_cpu_finite((float)across) || !nv_cpu_finite((float)down)) return false;
    double rows[3][4], back[3][3];
    for (int column = 0; column < 4; column++) {
        rows[0][column] = ((double)c[96][column] * c[58][0] + (double)c[99][column] * c[59][0]) * across;
        rows[1][column] = ((double)c[97][column] * c[58][1] + (double)c[99][column] * c[59][1]) * down;
        rows[2][column] = c[99][column];
    }
    double determinant = 0;
    for (int row = 0; row < 3; row++)
        for (int column = 0; column < 3; column++) {
            const int r1 = (column + 1) % 3, r2 = (column + 2) % 3, c1 = (row + 1) % 3, c2 = (row + 2) % 3;
            back[row][column] = rows[r1][c1] * rows[r2][c2] - rows[r1][c2] * rows[r2][c1];
        }
    for (int column = 0; column < 3; column++) determinant += rows[0][column] * back[column][0];
    if (!(std::fabs(determinant) > 1e-9)) return false;
    auto &values = water.values;
    double eye[3];
    for (int row = 0; row < 3; row++) {
        eye[row] = 0;
        for (int column = 0; column < 4; column++) values.screen[row][column] = (float)rows[row][column];
        for (int column = 0; column < 3; column++) {
            back[row][column] /= determinant;
            values.world[row][column] = (float)back[row][column];
            eye[row] -= back[row][column] * rows[column][3];
        }
        values.world[row][3] = 0;
    }
    /* Distance from the depth stored: as for ambient occlusion. */
    const double forward = rows[2][0] * rows[2][0] + rows[2][1] * rows[2][1] + rows[2][2] * rows[2][2];
    const double along = (c[98][0] * rows[2][0] + c[98][1] * rows[2][1] + c[98][2] * rows[2][2]) / forward;
    const double most = depth.format == 1 ? 65535.0 : 16777215.0;
    const double base = (along * c[58][2] + c[59][2]) / most, span = (c[98][3] - along * rows[2][3]) * c[58][2] / most;
    if (!(forward > 1e-9) || !nv_cpu_finite((float)base) || !(std::fabs(span) > 1e-12)) return false;
    const float left = (float)((c[59][0] - std::fabs(c[58][0])) * across), right = (float)((c[59][0] + std::fabs(c[58][0])) * across);
    const float top = (float)((c[59][1] - std::fabs(c[58][1])) * down), bottom = (float)((c[59][1] + std::fabs(c[58][1])) * down);
    const uint32_t width = surface.texture_width, height = surface.texture_height;
    const gfx::Rect part = {std::clamp((int)std::lround(left), 0, (int)width), std::clamp((int)std::lround(top), 0, (int)height),
                            std::clamp((int)std::lround(right), 0, (int)width), std::clamp((int)std::lround(bottom), 0, (int)height)};
    if (part.right - part.left < 16 || part.bottom - part.top < 16) return false;
    if (!water_pipeline()) return false;
    water_clock(state.textures[1].source);
    static const float rough = [] {
        const char *value = std::getenv("RECOMP_WATER_WAVES");
        return value && *value ? std::clamp((float)std::atof(value), 0.0f, 4.0f) : 0.5f;
    }();
    for (int row = 0; row < 3; row++) values.eye[row] = (float)eye[row];
    values.eye[3] = (float)water.clock;
    values.part[0] = (float)part.left; values.part[1] = (float)part.top;
    values.part[2] = (float)part.right - 1; values.part[3] = (float)part.bottom - 1;
    values.more[0] = taa_active() ? (float)(surface_frame_serial % 64) : -1.0f;
    values.more[1] = rough; values.more[2] = (float)height; values.more[3] = 0;
    const float view[4] = {c[59][0], c[59][1], c[58][0], c[58][1]};
    if (water.frame == surface_frame_serial && water.color == surface.memory && !std::memcmp(view, water.view, sizeof view))
        return true;

    resolve_color(surface);
    resolve_depth(depth);
    if (!water_targets(*surface.texture)) return false;
    gctx->set_targets(nullptr, nullptr);
    taa_unbind_textures(12);
    gctx->copy(water.scene.get(), surface.texture.get());
    const float nothing[4] = {60000, 0, 0, 0};
    gctx->clear_color(water.nearest.get(), nothing);
    const auto pass = [&](gfx::Shader *shader, gfx::Texture *target, gfx::Rect scissor, const void *constants_of,
                          gfx::Texture *t0, gfx::Texture *t1, bool blended) {
        gfx::Upload memory = gctx->upload(gfx::UploadKind::Constants, sizeof values, 256);
        if (!memory) return;
        std::memcpy(memory.cpu, constants_of, sizeof values);
        taa_pass_state(target, shader, target->desc().width, target->desc().height);
        gctx->set_scissor(scissor);
        gfx::RasterDesc raster;
        raster.depth_clip = false;
        raster.scissor = true;
        gctx->set_raster(raster);
        gfx::Texture *sources[2] = {t0, t1}, *none[2] = {};
        gctx->set_textures(0, 2, sources);
        gctx->set_constants(gfx::PixelStage, 1, memory);
        if (blended) {
            gfx::BlendDesc over;
            over.enable = true;
            over.source = gfx::Blend::SrcAlpha;
            over.destination = over.destination_alpha = gfx::Blend::InvSrcAlpha;
            over.source_alpha = gfx::Blend::One;
            gctx->set_blend(over);
        }
        gctx->draw(3, 0);
        gctx->set_textures(0, 2, none);
    };
    auto other = values;
    other.screen[0][3] = (float)span; other.more[3] = (float)base;
    pass(water.linear.get(), water.distance.get(), part, &other, nullptr, depth.texture.get(), false);
    /* Another place, or a long time since: what was seen is not the sky here. */
    static float seen_from[3];
    static uint64_t seen_frame;
    const float moved = std::hypot(values.eye[0] - seen_from[0], values.eye[1] - seen_from[1], values.eye[2] - seen_from[2]);
    if (!seen_frame || moved > 40 || surface_frame_serial - seen_frame > 1200) {
        const float none[4] = {0, 0, 0, 0};
        gctx->clear_color(water.sky.get(), none);
    }
    std::memcpy(seen_from, values.eye, sizeof seen_from);
    seen_frame = surface_frame_serial;
    other = values;
    const uint32_t side = water.sky->desc().width;
    other.more[2] = 1.0f / side;
    pass(water.sky_pass.get(), water.sky.get(), {0, 0, (int)side, (int)side}, &other, water.scene.get(), water.distance.get(), true);
    gctx->set_targets(nullptr, nullptr);
    water.frame = surface_frame_serial;
    water.color = surface.memory;
    std::memcpy(water.view, view, sizeof view);
    if (!water.told) {
        water.told = true;
        std::fprintf(stderr, "[GPU] water: style %d, first drawn; view %d,%d to %d,%d of %ux%u, seen from %.1f %.1f %.1f, nearest %.3f\n",
                     water_style(), part.left, part.top, part.right, part.bottom, width, height, eye[0], eye[1], eye[2],
                     span / (0.0 - base));
    }
    return true;
}

extern "C" int nv2a_gpu_draw(const Nv2aGpuDraw *state, Nv2aGpuVertex *vertices, uint32_t count)
{
    /* The hint is for this draw alone, whatever path it takes. */
    const uint64_t geometry_key = geometry_hint_key;
    const int geometry_mode = state && state->vertex_program ? geometry_hint_mode : 0;
    geometry_hint_mode = 0;
    CachedGeometry *cached_geometry = nullptr;
    if (geometry_mode == 1) {
        auto found = geometry_cache.find(geometry_key);
        if (found == geometry_cache.end() || found->second.count != count) return 0;
        cached_geometry = &found->second;
    }
    GpuTimer draw_timer(gpu_timing.draw);
    GpuTimer phase_timer(gpu_timing.draw_setup);
    auto reject = [](const char *reason) {
        std::fprintf(stderr, "[GPU] rejected: %s\n", reason);
        return 0;
    };
    /* No colour pointer on a 16-bit target: a depth-only pass (see
     * gpu_raster_batch), drawn with no render target bound. */
    bool depth_only = state && !state->color && state->bytes_per_pixel == 2;
    if (!state || !vertices || !count || count > NV2A_GPU_MAX_VERTICES || (!state->color && !depth_only) ||
        !state->width || !state->height || state->width > 4096 || state->height > 4096 ||
        (!depth_only && (state->pitch < state->width * state->bytes_per_pixel ||
                         (state->bytes_per_pixel != 4 && state->bytes_per_pixel != 2))) ||
        (state->combiners.control & 255u) > 8 || !initialize_pipeline()) return 0;
    if (!depth_only && screen_shaped(state->width, state->height) && !screen_draws++) {
        const int projection = projection_register(*state);
        const float *w_row = projection >= 0 && projection + 3 < 192 ? state->vertex_constants[projection + 3] : nullptr;
        wide_at_frame_start(w_row && std::fabs(w_row[0]) + std::fabs(w_row[1]) + std::fabs(w_row[2]) >= 1e-6f);
    }
    occlusion_layered(*state);
    uint32_t haze_stages = heat_haze_stages(*state);
    gfx::Texture *shadow_stage_limit = nullptr;   /* shadow_limit_map, for the stage in shadow_limited */
    uint32_t shadow_limited = 0;
    gfx::Ref<gfx::Texture> soft_map;           /* the shadow map, for soft_shadow */
    uint64_t soft_drawn = 0;
    static const bool heat_trace = std::getenv("RECOMP_HEAT_TRACE") != nullptr;
    if (heat_trace && haze_stages) {
        static unsigned shown;
        if (shown++ < 16) {
            std::fprintf(stderr, "[HEAT] stages %X mode %d source %ux%u target %ux%u\n", haze_stages, heat_haze_mode(),
                         state->textures[2].width, state->textures[2].height, state->width, state->height);
            for (uint32_t stage = 1; stage < 4; stage++)
                if (haze_stages & (1u << stage))
                    std::fprintf(stderr, "[HEAT]   stage %u bump matrix 00 %g 01 %g 10 %g 11 %g, copy %ux%u linear %u\n", stage,
                                 state->textures[stage].bump_matrix[0], state->textures[stage].bump_matrix[1],
                                 state->textures[stage].bump_matrix[2], state->textures[stage].bump_matrix[3],
                                 state->textures[stage].width, state->textures[stage].height,
                                 (unsigned)state->textures[stage].linear);
        }

    }
    if (haze_stages && heat_haze_mode() == 3) return 1;  /* handled: suppress refraction, not fire/smoke */
    if (dark_matter_overlay(*state)) return 1;

    if (depth_only && !state->depth_enable && !state->stencil_enable && !zpass_enabled) return 1;   /* nothing it can change */
    if (state->topology > NV2A_GPU_TOPOLOGY_POINTS) return reject("primitive topology");
    uint32_t primitive_width = state->topology == NV2A_GPU_TOPOLOGY_TRIANGLES ? 3u :
                               state->topology == NV2A_GPU_TOPOLOGY_LINES ? 2u : 1u;
    uint32_t element_count = state->indices ? state->index_count : count;
    if (element_count < primitive_width || element_count % primitive_width ||
        (state->indices && element_count > NV2A_GPU_MAX_INDICES)) return reject("primitive element count");
    if (state->topology == NV2A_GPU_TOPOLOGY_POINTS && state->point_size && state->point_size != 8)
        return reject("non-unit point size");
    if (state->indices && !cached_geometry) {   /* a cached copy was checked when kept */
        for (uint32_t index = 0; index < state->index_count; index++)
            if (state->indices[index] >= count) return reject("vertex index extent");
    }
    if (state->window_clip_valid && state->window_clip_type > 1) return reject("window-clip type");
    if (state->clip_width > UINT32_MAX - state->clip_x || state->clip_height > UINT32_MAX - state->clip_y)
        return reject("surface scissor extent");
    if (state->fixed_transform) {
        if (state->vertex_program) return reject("conflicting vertex pipelines");
        if (state->skin_mode > 6) {
            static int skin_shown;
            if (skin_shown++ < 8)
                std::fprintf(stderr, "[GPU] skin_mode=%u (0x%08X)\n",
                             state->skin_mode, state->skin_mode);
            return reject("fixed-function skin mode");
        }
        if (state->texgen_view_model > 1) return reject("texgen view model");
        for (uint32_t stage = 0; stage < 4; stage++) {
            for (uint32_t component = 0; component < 4; component++) {
                uint32_t mode = state->texgen[stage][component];
                if (mode == 0 || mode == 0x2400 || mode == 0x2401) continue;
                if ((mode == 0x2402 || mode == 0x8512) && state->texgen_view_model != 0)
                    return reject("infinite-viewer reflection texgen");
                if (mode == 0x2402 && component < 2) continue;
                if ((mode == 0x8511 || mode == 0x8512) && component < 3) continue;
                return reject("texgen mode or component");
            }
        }
        if (state->lighting_enable) {
            for (uint32_t source = 0; source < 4; source++)
                if (((state->color_material >> (source * 2)) & 3u) == 3u)
                    return reject("reserved color-material source");
            if (state->specular_enable && (!nv_cpu_finite(state->specular_power) || state->specular_power < 0))
                return reject("nonfinite or negative specular exponent");
        }
    }
    if (state->fog_enable) {
        if (state->fog_mode != 0x2601 && (state->fog_mode < 0x800 || state->fog_mode > 0x804)) return reject("fog mode");
        if (!state->vertex_program && state->fog_gen_mode > 3 && state->fog_gen_mode != 6) return reject("fog coordinate generation");
        if (!state->vertex_program && state->fog_gen_mode >= 1 && state->fog_gen_mode <= 3 && !state->fixed_transform)
            return reject("eye-space fog requires fixed transform");
    }
    if (state->depth_enable && ((state->control0 & 0x1000u) || state->depth_function < 0x200 || state->depth_function > 0x207)) return 0;
    uint32_t depth_clamp = (state->zmin_max_control >> 4) & 15u;
    float depth_clip_min = state->depth_range_valid & 1u ? state->depth_clip_min : 0.0f;
    float depth_clip_max = state->depth_range_valid & 2u ? state->depth_clip_max : state->depth_format == 1 ? 65535.0f : 16777215.0f;
    if (depth_clamp > 1 || !nv_cpu_finite(depth_clip_min) || !nv_cpu_finite(depth_clip_max) ||
        (depth_clamp && depth_clip_min > depth_clip_max)) return reject("depth clip range or clamp mode");
    auto offset_enabled = [&](uint32_t mode) {
        if (!mode) mode = 0x1B02;
        return mode >= 0x1B00 && mode <= 0x1B02 && ((state->polygon_offset_enable >> (mode - 0x1B00)) & 1u) != 0;
    };
    bool front_offset = state->topology == NV2A_GPU_TOPOLOGY_TRIANGLES &&
                        offset_enabled(state->polygon_front) && (!state->cull_enable || state->cull_face == 0x405);
    bool back_offset = state->topology == NV2A_GPU_TOPOLOGY_TRIANGLES &&
                       offset_enabled(state->polygon_back) && (!state->cull_enable || state->cull_face == 0x404);
    if (front_offset || back_offset) {
        if (!nv_cpu_finite(state->polygon_offset_scale) || !nv_cpu_finite(state->polygon_offset_bias))
            return reject("nonfinite polygon offset");
    }
    if (state->stencil_enable && (state->depth_format != 2 || state->stencil_function < 0x200 || state->stencil_function > 0x207 ||
        !stencil_operation(state->stencil_fail) || !stencil_operation(state->stencil_depth_fail) || !stencil_operation(state->stencil_pass)))
        return reject("stencil format, comparison or operation");
    for (uint32_t stage = 0; stage < (state->combiners.control & 255u); stage++) {
        const uint32_t outputs[2] = {state->combiners.rgb_output[stage], state->combiners.alpha_output[stage]};
        for (uint32_t path = 0; path < 2; path++) {
            uint32_t mapping = (outputs[path] >> 15) & 7;
            if (mapping == 5 || mapping == 7) return reject("combiner output mapping");
            for (uint32_t product = 0; product < 3; product++) {
                uint32_t destination = (outputs[path] >> (product * 4)) & 15;
                if (destination && destination != 4 && destination != 5 && (destination < 8 || destination > 13)) return reject("combiner destination register");
            }
        }
    }
    gfx::BlendDesc blending;
    if (!make_blend(*state, blending)) return reject("blend state");
    gfx::RasterDesc raster_state;
    if (!make_rasterizer(*state, raster_state)) return reject("culling, front face or polygon fill");
    for (uint32_t vertex = 0; !state->vertex_program && !state->fixed_transform && vertex < count; vertex++)
        if (!nv_cpu_finite(vertices[vertex].position[0]) || !nv_cpu_finite(vertices[vertex].position[1]) ||
            !nv_cpu_finite(vertices[vertex].position[2]) || !nv_cpu_finite(vertices[vertex].position[3])) return 0;
    /* Kept at every scale, so a change of scale knows which to leave alone. */
    if (state->depth && (state->depth_enable || state->stencil_enable)) {
        /* A colour-masked visibility test reads the scene's own depth: it is
         * no new shadow map. Taking that depth to the title's size made a
         * second, conflicting copy and read the frame back twice. */
        if (depth_only) {
            bool scene_owned = std::any_of(depth_surfaces.begin(), depth_surfaces.end(),
                [&](const DepthSurface &owner) {
                    return owner.scene_owned && owner.memory == state->depth &&
                           owner.width == state->width && owner.height == state->height &&
                           owner.pitch == state->depth_pitch && owner.format == state->depth_format;
                });
            if (scene_owned) depth_only_targets.erase(state->depth);
            else if (!zpass_enabled) depth_only_targets.insert(state->depth);
        }
        else depth_only_targets.erase(state->depth);
    }
    TargetExtent extent = reusable_target_extent(*state);
    prepare_target_cache(*state, extent);
    static const Surface no_color_target = {};
    Surface *surface = depth_only ? nullptr : get_surface(*state, true, extent);
    if (!surface && !depth_only) return 0;
    DepthSurface *depth = state->depth_enable || state->stencil_enable ? get_depth(*state, true, extent) : nullptr;
    if ((state->depth_enable || state->stencil_enable) && !depth) return reject("depth/stencil surface");
    if (surface && depth && (surface->texture_width != depth->texture_width || surface->texture_height != depth->texture_height))
        return reject("colour and depth targets at different render scales");
    /* Title pixels to target pixels (RECOMP_RENDER_SCALE). */
    uint32_t guest_width = surface ? surface->width : depth ? depth->width : state->width;
    uint32_t guest_height = surface ? surface->height : depth ? depth->height : state->height;
    uint32_t target_width = surface ? surface->texture_width : depth ? depth->texture_width : state->width;
    uint32_t target_height = surface ? surface->texture_height : depth ? depth->texture_height : state->height;
    gfx::DepthDesc depth_state;
    depth_state.depth_enable = state->depth_enable != 0;
    depth_state.depth_write = state->depth_mask != 0;
    /* NEVER..ALWAYS, 0x200..0x207, in the order of gfx::Compare */
    depth_state.depth_compare = state->depth_enable ? (gfx::Compare)(state->depth_function - 0x200) : gfx::Compare::Always;
    depth_state.stencil_enable = state->stencil_enable != 0;
    depth_state.stencil_read_mask = (uint8_t)state->stencil_read_mask;
    depth_state.stencil_write_mask = (uint8_t)state->stencil_write_mask;
    if (state->stencil_enable) {
        depth_state.front.compare = (gfx::Compare)(state->stencil_function - 0x200);
        stencil_operation(state->stencil_fail, &depth_state.front.fail);
        stencil_operation(state->stencil_depth_fail, &depth_state.front.depth_fail);
        stencil_operation(state->stencil_pass, &depth_state.front.pass);
    }
    depth_state.back = depth_state.front;
    /* Held for the draw: a later stage's texture may evict an earlier one's. */
    std::array<gfx::Ref<gfx::Texture>,4> views;
    std::array<gfx::Ref<gfx::Sampler>,4> samplers;
    uint32_t signed_texture_stages = 0, packed_texture_stages = 0;
    Constants constants = {};
    gfx::Rect clip = {(LONG)std::min(state->clip_x, state->width), (LONG)std::min(state->clip_y, state->height),
                      (LONG)std::min(state->clip_x + state->clip_width, state->width),
                      (LONG)std::min(state->clip_y + state->clip_height, state->height)};
    if (state->topology == NV2A_GPU_TOPOLOGY_TRIANGLES && state->cull_enable && state->cull_face == 0x408) { clip.right = clip.left; clip.bottom = clip.top; }
    configure_window_clip(*state, constants, clip);
    const gfx::Rect guest_clip = clip;   /* what the draw may write, in title pixels */
    if (target_width != guest_width || target_height != guest_height) {
        clip.left = scale_edge(clip.left, guest_width, target_width);
        clip.right = scale_edge(clip.right, guest_width, target_width);
        clip.top = scale_edge(clip.top, guest_height, target_height);
        clip.bottom = scale_edge(clip.bottom, guest_height, target_height);
        for (uint32_t rectangle = 0; rectangle < constants.window_clip_control[1] && rectangle < 8; rectangle++) {
            auto &bounds = constants.window_clip_rects[rectangle];
            bounds[0] = (uint32_t)scale_edge((LONG)bounds[0], guest_width, target_width);
            bounds[1] = (uint32_t)scale_edge((LONG)bounds[1], guest_height, target_height);
            bounds[2] = (uint32_t)scale_edge((LONG)bounds[2], guest_width, target_width);
            bounds[3] = (uint32_t)scale_edge((LONG)bounds[3], guest_height, target_height);
        }
    }
    constants.control[0] = state->combiners.control & 255u; constants.control[1] = state->stage_program;
    constants.control[2] = state->alpha_enable; constants.misc[0] = state->alpha_reference;
    constants.control[3] = state->alpha_function |
        /* and its target's sample count from bit 17, for Vulkan's shaders (SPIR-V has no
         * GetRenderTargetSampleCount; Direct3D's mask the bits off) */
        (state->alpha_enable && msaa_samples > 1 && alpha_coverage_on.load(std::memory_order_relaxed)
             ? 0x10000u | (std::min(msaa_samples, 31u) << 17) : 0u);
    constants.misc[1] = state->control0;
    constants.misc[2] = state->fixed_transform; constants.misc[3] = state->flat_shading;
    constants.final_input[0] = state->combiners.final_input[0]; constants.final_input[1] = state->combiners.final_input[1];
    constants.final_input[2] = state->combiners.control;
    constants.final_input[3] = state->shader_clip_mode;
    constants.texture_control[0] = state->shader_other_stage_input;
    constants.texture_control[1] = state->shader_dot_mapping;
    std::memcpy(constants.shader_eye_vector, state->shader_eye_vector, sizeof state->shader_eye_vector);
    constants.texture_control[2] = state->fog_enable;
    constants.texture_control[3] = state->fog_mode;
    std::memcpy(constants.fog_parameters, state->fog_parameters, sizeof state->fog_parameters);
    constants.fog_control[0] = state->fog_gen_mode;
    std::memcpy(constants.fog_plane, state->fog_plane, sizeof state->fog_plane);
    std::memcpy(constants.factors, state->combiners.factors, sizeof constants.factors);
    std::memcpy(constants.fog, state->combiners.fog_color, sizeof constants.fog);
    if (state->vertex_constants) std::memcpy(constants.vertex_constants, state->vertex_constants, sizeof constants.vertex_constants);
    if (state->fixed_transform) {
        constants.light_state[0] = state->lighting_enable; constants.light_state[1] = state->specular_enable;
        constants.light_state[2] = state->light_enable_mask; constants.light_state[3] = state->color_material;
        constants.light_control[0] = state->light_control;
        constants.light_control[1] = state->normalization_enable;
        constants.light_control[2] = state->skin_mode;
        constants.light_control[3] = state->texgen_view_model;
        std::memcpy(constants.texgen, state->texgen, sizeof constants.texgen);
        std::memcpy(constants.texture_matrix_enable, state->texture_matrix_enable, sizeof constants.texture_matrix_enable);
        std::memcpy(constants.material, state->material_emission, sizeof constants.material);
        constants.material[3] = state->material_alpha;
        std::memcpy(constants.scene_ambient, state->scene_ambient, sizeof constants.scene_ambient);
        constants.specular_power[0] = state->specular_power;
        std::memcpy(constants.light_ambient, state->light_ambient, sizeof constants.light_ambient);
        std::memcpy(constants.light_diffuse, state->light_diffuse, sizeof constants.light_diffuse);
        std::memcpy(constants.light_specular, state->light_specular, sizeof constants.light_specular);
        std::memcpy(constants.light_local_position, state->light_local_position, sizeof constants.light_local_position);
        std::memcpy(constants.light_local_attenuation, state->light_local_attenuation, sizeof constants.light_local_attenuation);
        std::memcpy(constants.light_infinite_direction, state->light_infinite_direction, sizeof constants.light_infinite_direction);
        std::memcpy(constants.light_infinite_half_vector, state->light_infinite_half_vector, sizeof constants.light_infinite_half_vector);
        std::memcpy(constants.light_spot_direction, state->light_spot_direction, sizeof constants.light_spot_direction);
    }
    if (state->fixed_transform && state->vertex_constants &&
            ((state->stage_program & 31u) == 1u)) {
        static int shadow_diag = -1;
        if (shadow_diag < 0) shadow_diag = getenv("RECOMP_SHADOW_DIAG") != NULL;
        if (shadow_diag) {
            static std::set<uint64_t> seen;
            uint64_t key = ((uint64_t)state->stage_program << 24)
                         | ((uint64_t)(state->textures[0].format & 0xFFu) << 16)
                         | ((uint64_t)(state->texgen[0][0] & 0xFFFFu) << 0);
            if (seen.size() < 32 && seen.insert(key).second) {
                const float (*vc)[4] = state->vertex_constants;
                fprintf(stderr, "[SHADOW] stages=%X ctl0=%X blend=%u/%X/%X depth=%u/%X tm0=%u tgen=%X,%X,%X,%X "
                        "tex0=%X addr=%X/%X/%X filt=%X ctl=%X/%u %ux%u w=%u h=%u "
                        "pl64=%.4f,%.4f,%.4f,%.4f pl68=%.4f,%.4f,%.4f,%.4f\n",
                        state->stage_program, state->control0, state->blend_enable,
                        state->blend_source, state->blend_destination, state->depth_enable,
                        state->depth_function, state->texture_matrix_enable[0],
                        state->texgen[0][0], state->texgen[0][1], state->texgen[0][2], state->texgen[0][3],
                        state->textures[0].format, state->textures[0].address_u,
                        state->textures[0].address_v, state->textures[0].address_w,
                        state->textures[0].filter, state->textures[0].control0,
                        state->textures[0].control0_valid, state->textures[0].width, state->textures[0].height,
                        state->width, state->height,
                        vc[64][0], vc[64][1], vc[64][2], vc[64][3],
                        vc[68][0], vc[68][1], vc[68][2], vc[68][3]);
            }
        }
    }
    /* Logical size: vertex positions are in the title's logical pixels, and
     * an anti-aliased surface is larger by the AA factor (see Nv2aGpuDraw). */
    constants.viewport[0] = (float)state->width / (float)(state->aa_scale_x ? state->aa_scale_x : 1u);
    constants.viewport[1] = (float)state->height / (float)(state->aa_scale_y ? state->aa_scale_y : 1u);
    constants.viewport[2] = state->depth_format == 1 ? 65535.0f : 16777215.0f;
    /* Widescreen (see wide_factor): a 3D draw widens its view, a 2D one is
     * squeezed back (viewport.w, in gs_main). */
    int projection = projection_register(*state);
    /* A title that widens its own view (wide_title_fov) may still draw its 2D
     * -- Serious Sam's HUD, text and loading screens -- through the transform,
     * with an orthographic projection. That has no depth in its w row
     * (c[projection + 3] is 0, 0, 0, 1), where any perspective view has; such
     * a draw is 2D here. */
    const bool title_fov = wide_title_fov.load(std::memory_order_relaxed);
    bool ortho_from_view = false;
    if (title_fov && projection >= 0 && projection + 3 < 192) {
        const float *w_row = constants.vertex_constants[projection + 3];
        if (std::fabs(w_row[0]) + std::fabs(w_row[1]) + std::fabs(w_row[2]) < 1e-6f) {
            projection = -1;
            /* Lens flares (additive: Serious Engine's RenderLensFlares blends
             * ONE, ONE) are 2D sprites placed where the widened view projected
             * a light: their place is already right on the wide target, only
             * their shape needs squeezing. The HUD (ordinary alpha) is laid
             * out for 4:3 and moves to the middle as a whole. */
            ortho_from_view = (state->blend_enable && state->blend_destination == 1) ||
                              !(state->color_mask & 0x10101u);
        }
    }
    /* The occlusion test at each light (a small triangle drawn while ZPASS
     * counts) must sample exactly where the game put it: moved, it tests
     * the wrong depth and flares shine through walls. */
    const bool visibility_test = projection < 0 && zpass_enabled && title_fov;
    if (projection >= 0 && surface && screen_shaped(surface->width, surface->height)) screen_3d_draws++;
    float widened = ((float)target_width / (float)guest_width) / ((float)target_height / (float)guest_height);
    /* Screen-width 3D draws a double-width target at half density across
     * (double_width_density): that is not a wider view, so it is taken out
     * here, or the 3D view lost its widescreen and stretched to the screen. */
    if (double_width_density != 1.0f && surface && screen_shaped(surface->width, surface->height) &&
            is_scaled(*surface)) {
        uint32_t screen_width = 640, screen_height = 480;
        xbox_FramebufferSize(&screen_width, &screen_height);
        if (surface->width == 2 * screen_width) widened /= double_width_density;
    }
    bool squeeze_2d = false;
    if (widened > 1.001f) {
        if (title_fov && projection >= 0) {   /* the title's own view is as wide */
            /* In the menus' layout a view the title did not widen (a model
             * beside the text) moves to the middle with the rest. */
            if (wide_layout && !visibility_test && view_not_widened(*state, constants.vertex_constants, projection, widened)) {
                constants.viewport[3] = 1.0f + 1.0f / widened;
                squeeze_2d = true;
            }
        }
        else if (state->fixed_transform && !title_fov)
            scale_fixed_projection(constants.vertex_constants, 0, 1.0f / widened, constants.viewport);
        else if (projection >= 0)
            for (int component = 0; component < 4; component++) constants.vertex_constants[projection][component] /= widened;
        else if (!visibility_test && !nv2a_pb_exec_batch_spans(constants.viewport[0])) {
            /* Positive squeezes about the screen's centre, negative about each
             * primitive's own (gs_main); under -1, about the centre with the
             * small ones at the edges too (Serious Sam's menus over a level). */
            constants.viewport[3] = wide_layout && title_fov ? 1.0f + 1.0f / widened :
                                    ortho_from_view ? -1.0f / widened :
                                    title_fov ? -1.0f - 1.0f / widened : 1.0f / widened;
            squeeze_2d = true;
        }
        if (constants.viewport[3] > 1.0f && clip.left < clip.right) {
            layout_box(clip.left, clip.right, target_width, widened);
            for (uint32_t rectangle = 0; rectangle < constants.window_clip_control[1] && rectangle < 8; rectangle++) {
                auto &bounds = constants.window_clip_rects[rectangle];
                int32_t left = (int32_t)bounds[0], right = (int32_t)bounds[2];
                layout_box(left, right, target_width, widened);
                bounds[0] = (uint32_t)left; bounds[2] = (uint32_t)right;
            }
        }
    }
    if (surface && depth && nv2a_gpu_ambient_occlusion())
        occlusion_view(*state, *surface, *depth, constants.vertex_constants, projection, constants.viewport,
                       (float)scale_edge((LONG)state->width, guest_width, target_width),
                       (float)scale_edge((LONG)state->height, guest_height, target_height));
    /* Better water (water_scene). Not in the title's second pass over its
     * see-through world, which leaves the water out. */
    uint32_t better_water = 0;
    if (!water_style()) { if (water.scene) water_release(); }
    else if (surface && depth && see_through.only != 2 && water_draw(*state, projection) &&
             water_scene(*state, *surface, *depth, constants.vertex_constants, constants.viewport,
                         (float)scale_edge((LONG)state->width, guest_width, target_width),
                         (float)scale_edge((LONG)state->height, guest_height, target_height)))
        better_water = (uint32_t)water_style();
    /* Temporal AA (see taa_scene_draw, taa_resolve): a 3D draw into the scene
     * is jittered and finds its previous constants; the first 2D draw into it
     * resolves it first. Not a depth-tested one in a title drawn in layers
     * (nv2a_gpu_set_occlusion_layer): Serious Sam's sun glare, which comes
     * before the weapon; nothing of its HUD is tested. */
    bool taa_draw = false, taa_writes_motion = false;
    const float (*taa_before)[4] = nullptr;
    if (taa_frame.pending) {   /* the scene sampled as a texture: resolved first */
        for (uint32_t stage = 0; stage < 4; stage++)
            if (state->textures[stage].source == taa_frame.scene && nv2a_gpu_texture_mode_samples((state->stage_program >> (stage * 5)) & 31u)) {
                Surface *scene = surface_for_memory(taa_frame.scene);
                if (scene) taa_resolve(*scene, TAA_AT_SAMPLE);
                break;
            }
    }
    if (surface && (taa_frame.pending || taa_active() || smaa_active()) && taa_scene_surface(*surface)) {
        if (projection < 0) {
            if (taa_frame.pending && taa_frame.scene == surface->memory &&
                    !(occlusion_layer_high.load() > 0 && state->depth_enable))
                taa_resolve(*surface, TAA_AT_2D);
        } else if (taa_active()) {
            float viewport_width = (float)scale_edge((LONG)state->width, guest_width, target_width);
            float viewport_height = (float)scale_edge((LONG)state->height, guest_height, target_height);
            taa_draw = taa_scene_draw(*surface, *state, vertices, count, geometry_mode, geometry_key, projection,
                                      constants, viewport_width, viewport_height, taa_before);
            if (taa_draw && depth) taa_frame.scene_depth = depth->memory;
            taa_writes_motion = taa_draw && taa_frame.motion_ready && !state->blend_enable &&
                                (state->color_mask & 0x10100u) == 0x10100u;
        } else if (smaa_active() && !taa_frame.scene) {   /* nothing for the draw: only where the scene ends */
            taa_frame.scene = surface->memory;
            taa_frame.pending = taa_frame.smaa = true;
        }
    }
    constants.depth_range[0] = depth_clip_min; constants.depth_range[1] = depth_clip_max;
    constants.depth_range[2] = (float)depth_clamp;
    {   /* How many times its own offset a decal pulled forward takes (the
         * shader's finish_pixel): RECOMP_DECAL_OFFSET_SCALE, default 16. */
        static float scale = -1.0f;
        if (scale < 0) {
            const char *text = std::getenv("RECOMP_DECAL_OFFSET_SCALE");
            scale = text && *text ? (float)std::atof(text) : 16.0f;
            if (!(scale >= 1)) scale = 1.0f;
        }
        constants.depth_range[3] = scale;
    }
    bool exact_depth = depth && depth->exact;   /* an exact shadow map: unrounded, no offset */
    if ((front_offset || back_offset) && !exact_depth) {
        constants.depth_offset[0] = state->polygon_offset_scale; constants.depth_offset[1] = state->polygon_offset_bias;
        constants.depth_offset[2] = front_offset ? 1.0f : 0.0f; constants.depth_offset[3] = back_offset ? 1.0f : 0.0f;
    }
    constants.fog_control[3] = exact_depth ? 1u : 0u;
    for (uint32_t stage = 0; stage < 8; stage++) {
        constants.stages[stage][0] = state->combiners.rgb_input[stage]; constants.stages[stage][1] = state->combiners.alpha_input[stage];
        constants.stages[stage][2] = state->combiners.rgb_output[stage]; constants.stages[stage][3] = state->combiners.alpha_output[stage];
    }
    phase_timer.next_phase(gpu_timing.draw_textures);
    for (uint32_t stage = 0; stage < 4; stage++) {
        uint32_t mode = (state->stage_program >> (stage * 5)) & 31;
        bool dependent = mode == 15 || mode == 16;
        bool bump = mode == 6 || mode == 7;
        bool diffuse_reflection = mode == 11;
        bool reflection = diffuse_reflection || mode == 12 || mode == 14 || mode == 18;
        bool dot_stage = mode == 9 || mode == 17 || reflection;
        if (mode != 0 && mode != 1 && mode != 2 && mode != 3 && mode != 4 && mode != 5 && !dependent && !bump && !dot_stage) return reject("texture shader mode");
        if (dot_stage) {
            if ((mode == 17 && stage != 1 && stage != 2) || (mode == 9 && stage < 2)) return reject("dot texture stage");
            if (diffuse_reflection) {
                if (stage != 2 || ((state->stage_program >> 5) & 31u) != 17) return reject("diffuse reflection dot predecessor");
                uint32_t next_mode = (state->stage_program >> 15) & 31u;
                if (next_mode != 12 && next_mode != 18) return reject("diffuse reflection following specular stage");
                if (((state->shader_other_stage_input >> 20) & 15u) >= 2) return reject("diffuse reflection look-ahead input");
                if (((state->shader_dot_mapping >> 8) & 15u) > 4) return reject("diffuse reflection look-ahead mapping");
                for (uint32_t vertex = 0; !state->vertex_program && vertex < count; vertex++)
                    for (uint32_t component = 0; component < 3; component++)
                        if (!nv_cpu_finite(vertices[vertex].texture[3][component])) return reject("nonfinite diffuse reflection coordinate");
            } else if (reflection && (stage != 3 || ((state->stage_program >> 5) & 31u) != 17 ||
                (((state->stage_program >> 10) & 31u) != 17 && (mode == 14 || ((state->stage_program >> 10) & 31u) != 11))))
                return reject("reflection dot predecessors");
            if (mode == 18) {
                if (state->shader_eye_vector_valid != 7u) return reject("unprogrammed constant eye vector");
                for (float component : state->shader_eye_vector)
                    if (!nv_cpu_finite(component)) return reject("nonfinite constant eye vector");
            }
            if (((state->shader_dot_mapping >> ((stage - 1) * 4)) & 15u) > 4) return reject("dot texture mapping");
            if (mode == 9) {
                uint32_t previous_mode = (state->stage_program >> ((stage - 1) * 5)) & 31u;
                if (previous_mode != 9 && previous_mode != 17) return reject("dot texture predecessor");
            }
        }
        if (dependent || bump || dot_stage) {
            uint32_t source_stage = stage == 1 ? 0 : (state->shader_other_stage_input >> (stage * 4 + 8)) & 15u;
            if (!stage || source_stage >= stage) return reject("dependent texture input stage");
            if (dot_stage) {
                uint32_t source_mode = (state->stage_program >> (source_stage * 5)) & 31u;
                if (source_mode == 0 || source_mode == 5 || source_mode == 17) return reject("dot texture input has no color result");
                uint32_t mapping = (state->shader_dot_mapping >> ((stage - 1) * 4)) & 15u;
                uint32_t sign_mask = source_mode == 4 ? 0 :
                    (state->textures[source_stage].filter >> 28) & (mapping == 4 ? 15u : 14u);
                if (mapping != 0 && sign_mask) return reject("signed texture input with encoded dot mapping");
                if (diffuse_reflection && source_mode != 4 && ((state->shader_dot_mapping >> 8) & 15u) != 0 &&
                    ((state->textures[0].filter >> 28) & 15u))
                    return reject("signed reflection look-ahead with encoded dot mapping");
                if ((mapping == 4 || (diffuse_reflection && ((state->shader_dot_mapping >> 8) & 15u) == 4)) &&
                    (source_mode == 4 || source_mode == 7)) return reject("HILO requires normalized sampled color input");
                if (reflection && !diffuse_reflection && source_stage != 0) return reject("reflection normal input stage");
                if (diffuse_reflection && ((state->shader_other_stage_input >> 20) & 15u) != 0)
                    return reject("diffuse reflection look-ahead has no color result");
            }
        }
        if (!nv2a_gpu_texture_mode_samples(mode)) {
            views[stage] = nullptr;
            samplers[stage] = nullptr;
            continue;
        }
        const auto &binding = state->textures[stage];
        if (binding.disabled || !nv2a_gpu_texture_enabled(&binding)) {
            /* See gpu_raster_batch: a disabled texture sampled by the shader
             * collapses to a default texel. Bind 1x1 white (identity for the
             * combiner) instead of rejecting, which would delete geometry. */
            gfx::Texture *white = default_white_view();
            if (!white) return reject("default white texture");
            views[stage] = white;
            samplers[stage] = nullptr;
            constants.texture_info[stage][0] = 1.0f;
            constants.texture_info[stage][1] = 1.0f;
            constants.texture_info[stage][2] = 0.0f;
            constants.texture_info[stage][3] = 0.0f;
            continue;
        }
        if (!binding.shadow &&
                ((mode == 2) != (binding.depth != 0) || (binding.depth && (binding.cube || binding.linear))))
            return reject("projective volume texture dimensionality");
        uint32_t sign_mask = binding.filter >> 28;
        uint32_t key_mode = binding.control0_valid ? binding.control0 & 3u : 0;
        if (sign_mask && key_mode) return reject("signed-channel texture color-key ordering");
        if (reflection && binding.linear) return reject("reflection texture dimensionality");
        if (bump) {
            if (binding.cube) return reject("bump texture dimensionality");
            for (float component : binding.bump_matrix)
                if (!nv_cpu_finite(component)) return reject("nonfinite bump matrix");
            if (mode == 7 && (!nv_cpu_finite(binding.bump_scale) || !nv_cpu_finite(binding.bump_offset)))
                return reject("nonfinite bump luminance");
            std::memcpy(constants.bump_matrix[stage], binding.bump_matrix, sizeof binding.bump_matrix);
            constants.bump_luminance[stage][0] = binding.bump_scale;
            constants.bump_luminance[stage][1] = binding.bump_offset;
        }
        if (dependent && (binding.cube || binding.linear)) return reject("dependent texture dimensionality");
        if (mode == 9 && (binding.cube || binding.linear)) return reject("dot texture dimensionality");
        for (uint32_t vertex = 0; !dependent && !state->vertex_program && vertex < count; vertex++) {
            for (uint32_t component = 0; component < 4; component++)
                if (state->texgen[stage][component] == 0 &&
                    !nv_cpu_finite(vertices[vertex].texture[stage][component])) {
                    static uint32_t shown;
                    if (shown++ < 16)
                        std::fprintf(stderr, "[TEXCOORD] sanitize stage %u vertex %u comp %u tex=(%.3f %.3f %.3f %.3f) texgen=(%u %u %u %u) matrix_en %u mode %u fmt %08X\n",
                            stage, vertex, component,
                            vertices[vertex].texture[stage][0], vertices[vertex].texture[stage][1],
                            vertices[vertex].texture[stage][2], vertices[vertex].texture[stage][3],
                            state->texgen[stage][0], state->texgen[stage][1], state->texgen[stage][2], state->texgen[stage][3],
                            state->texture_matrix_enable[stage], mode, binding.format);
                    /* Hardware does not reject a NaN/inf texcoord: it samples
                     * texel 0. Dropping the whole batch deletes geometry, so
                     * fold the bad component to 0 and keep drawing. */
                    vertices[vertex].texture[stage][component] = 0.0f;
                }
            if ((mode == 1 || mode == 2) && vertices[vertex].texture[stage][3] == 0) return reject("zero projective texture coordinate");
        }
        if (!binding.source_bytes) return reject("missing texture data");
        bool sharp_haze = (haze_stages & (1u << stage)) && heat_haze_sharp() && surface;
        auto heat_copy = heat_copies.find(binding.source);
        bool mapped_haze = sharp_haze && heat_copy != heat_copies.end() &&
            heat_copy->second.scene == surface->memory && heat_copy->second.frame == surface_frame_serial;
        views[stage] = sharp_haze ? get_heat_scene(*surface) : get_texture(binding, surface ? *surface : no_color_target);
        float finer = sharp_haze ? 0 : bound_lod;
        if (sharp_haze) {
            /* Pixel centres sample the current full-resolution scene exactly
             * when displacement reaches zero, instead of pasting the title's
             * low-resolution, slightly shifted screen copy over each quad. */
            constants.bump_luminance[stage][2] = 1.0f / surface->texture_width;
            constants.bump_luminance[stage][3] = 1.0f / surface->texture_height;
            if (mapped_haze) std::memcpy(constants.heat_transform[stage], heat_copy->second.transform, sizeof heat_copy->second.transform);

        }
        uint32_t shadow_func = binding.shadow_func;
        static const bool shadow_diag = std::getenv("RECOMP_SHADOW_DIAG") != nullptr;
        if (binding.shadow && shadow_diag) {
            /* A shadow-compare stage's sampling state, once per kind. */
            static std::set<uint64_t> seen;
            uint64_t key = ((uint64_t)binding.address_u << 60) | ((uint64_t)binding.address_v << 56) |
                           ((uint64_t)binding.address_w << 52) | ((uint64_t)(binding.format & 0xFFu) << 44) |
                           ((uint64_t)(binding.shadow_func & 7u) << 40) | ((uint64_t)binding.border_color << 8) |
                           ((binding.filter >> 24) & 0xFFu);
            if (seen.size() < 16 && seen.insert(key).second)
                std::fprintf(stderr, "[SHADOW] compare stage %u: format %02X %ux%u linear %u address %u/%u/%u border %08X "
                             "filter %08X func %u%s\n", stage, binding.format, binding.width, binding.height,
                             (unsigned)binding.linear, binding.address_u, binding.address_v, binding.address_w,
                             binding.border_color, binding.filter, binding.shadow_func, views[stage] ? "" : " (no map yet)");
        }
        if (!views[stage] && binding.shadow) {
            views[stage] = default_white_view();   /* nothing drawn there yet: lit */
            shadow_func = 7;                       /* ALWAYS */
        }
        else if (binding.shadow && !shadow_stage_limit && shadow_view_exact && binding.format == 0x30) {
            /* The level's draws (stage 3) have the light for the world and
             * make the map; a placed thing's have it for their own place, and
             * look at the same map with it. */
            shadow_stage_limit = stage == 3 && state->vertex_program && state->vertex_constants
                ? shadow_limit_map(views[stage].get(), shadow_view_drawn, state->vertex_constants + 144,
                                   (float)binding.width, (float)binding.height)
                : shadow_limit_wanted() && shadow_limit.valid && shadow_limit.drawn == shadow_view_drawn ? shadow_limit.texture.get()
                                                                                                         : nullptr;
            if (shadow_stage_limit) shadow_limited = 1u << stage;
            static const char *const level_setting = std::getenv("RECOMP_SHADOW_LEVEL");
            if (shadow_stage_limit && fine_shadows() && (shadow_func == 4 || shadow_func == 6) &&
                    views[stage]->desc().width >= 4 * kShadowLimitSize && !(level_setting && !std::strcmp(level_setting, "show"))) {
                soft_map = views[stage];
                soft_drawn = shadow_view_drawn;
            }
            if (shadow_stage_limit && stage == 3 && !std::memcmp(shadow_limit.rows, state->vertex_constants + 144, sizeof shadow_limit.rows)) {
                level_receiver.map = views[stage];
                std::memcpy(level_receiver.rows, shadow_limit.rows, sizeof level_receiver.rows);
                level_receiver.size[0] = (float)binding.width; level_receiver.size[1] = (float)binding.height;
                level_receiver.drawn = shadow_view_drawn;
                level_receiver.frame = surface_frame_serial;
            }
        }
        if (!views[stage]) return reject("texture upload or resource alias");
        if (binding.shadow && shadow_view_exact) {
            /* A placed thing's rows are for its own place; the light is the same. */
            float light[2];
            if (stage == 3 && state->vertex_program && state->vertex_constants && shadow_light_of(state->vertex_constants + 144, light)) {
                shadow_light[0] = light[0]; shadow_light[1] = light[1];
                shadow_light_spread(state->vertex_constants + 144, (float)binding.width, (float)binding.height, shadow_light + 2);
            }
            std::memcpy(constants.shadow_light, shadow_light, sizeof shadow_light);
        }
        Nv2aGpuTexture smoothed;
        if (bump_source_smoothing(state, stage, binding, smoothed) ? !make_sampler(smoothed, samplers[stage], finer)
                                                                    : !make_sampler(binding, samplers[stage], finer)) {
            static unsigned shown;   /* which state was refused, not just that one was */
            if (shown++ < 8)
                std::fprintf(stderr, "[GPU] sampler: stage %u filter %08X address %u/%u/%u control0 %08X valid %u\n",
                             stage, binding.filter, binding.address_u, binding.address_v, binding.address_w,
                             binding.control0, binding.control0_valid);
            return reject("texture filter, addressing or LOD state");
        }
        constants.texture_info[stage][0] = (float)binding.width; constants.texture_info[stage][1] = (float)binding.height; constants.texture_info[stage][2] = (float)binding.linear;
        constants.texture_key[stage][0] = binding.color_key;
        constants.texture_key[stage][1] = binding.format == 0x03 || binding.format == 0x07 ||
            binding.format == 0x1C || binding.format == 0x1E ? 0x00FFFFFFu : UINT32_MAX;
        constants.texture_key[stage][2] = binding.control0_valid ? binding.control0 & 3u : 0;
        constants.texture_key[stage][3] = sign_mask;
        constants.texture_info[stage][3] = (float)((binding.format == 0x1E ? 1u : 0u) | (binding.cube ? 2u : 0u) |
            (binding.address_u == 5 ? 4u : 0u) | (binding.address_v == 5 ? 8u : 0u) |
            (binding.control0_valid && (binding.control0 & 4u) ? 16u : 0u) |
            (binding.address_w == 5 ? 32u : 0u) |
            /* shadow compare: 64, 128 for a 24-bit depth, function in 8..10,
             * 2048 for a linear magnification filter (four-tap PCF), 4096
             * for an exact (float) map */
            (binding.shadow ? 64u | ((shadow_func & 7u) << 8) | (shadow_view_exact ? 4096u : 0u) |
                (binding.format == 0x2A || binding.format == 0x2B || binding.format == 0x2E ||
                 binding.format == 0x2F ? 128u : 0u) |
                 (((binding.filter >> 24) & 15u) == 2u ? 2048u : 0u) : 0u) |
            (mapped_haze ? 8192u : 0u) |
            (sharp_haze && heat_haze_mode() == 4 ? 65536u : 0u) |
            (binding.shadow && shadow_far_lit() ? 16384u : 0u) |
            (shadow_limited & (1u << stage) ? 131072u | (soft_map ? 524288u : 0u) :
             binding.shadow && balcony_shadow_fade(shadow_view_exact, stage, binding.format) ? 32768u : 0u));
        if (sign_mask) signed_texture_stages++;
        switch (binding.format) {
        case 0x01: case 0x16: case 0x17: case 0x1A: case 0x1B: case 0x20: case 0x28: case 0x29:
        case 0x3A: case 0x3B: case 0x3C: packed_texture_stages++; break;
        default: break;
        }
    }
    if (shadow_limited & 12u) {
        const int stage = shadow_limited & 8u ? 3 : 2;
        if (level_shadow_placed(*state, constants, views[stage].get(), stage == 2, constants.level_shadow)) {
            constants.texture_info[stage][3] += 262144.0f;
            if (stage == 3) near_shadow_place(constants.level_shadow, shadow_light);
        }
    }
    gfx::Ref<gfx::Texture> level_shadow_map;
    if (level_shadow_rows(*state, constants, constants.level_shadow)) {
        level_shadow_map = level_receiver.map;
        shadow_stage_limit = shadow_limit.texture.get();
        std::memcpy(constants.shadow_light, shadow_light, sizeof shadow_light);
        soft_map = level_shadow_map;
        soft_drawn = level_receiver.drawn;
        if (fine_shadows() && soft_map->desc().width >= 4 * kShadowLimitSize) constants.shadow_near[3] = 1;
    }
    const bool near_read = soft_map && near_shadow.valid && near_shadow.of == soft_map && near_shadow.drawn == soft_drawn;
    if (near_read) std::memcpy(constants.shadow_near, near_shadow.part, 3 * sizeof(float));
    /* A caster: into the near map too, if that has all this map had so far. */
    const bool near_drawn = depth_only && depth && near_shadow.valid && near_shadow.of == depth->texture &&
                            near_shadow.drawn == depth->drawn_before && !depth->ms_texture && !state->stencil_enable &&
                            !constants.window_clip_control[0];
    phase_timer.next_phase(gpu_timing.draw_streams);
    /* A vertex program reads only the sixteen attributes, so only that block
     * of each vertex is uploaded (256 of its ~400 bytes); the fixed-function
     * path reads only the named fields before it. */
    uint32_t packed_attributes[16], packed_count = 0;
    if (state->vertex_program)
        for (uint32_t attribute = 0; attribute < 16; attribute++)
            if (state->attribute_mask & (1u << attribute)) packed_attributes[packed_count++] = attribute;
    UINT vertex_stride = state->vertex_program ? packed_count * 16u : sizeof(Nv2aGpuVertex) - sizeof(vertices[0].attributes);
    UINT vertex_bytes = count * vertex_stride;
    UINT index_bytes = state->indices ? state->index_count * sizeof(uint32_t) : 0;
    UINT index_offset = 0;
    gfx::Buffer *geometry_buffer = nullptr;   /* a kept copy: vertices, then indices */
    gfx::Upload geometry_upload;
    /* Room for all of this draw's uploads at once, so none of them waits
     * (and, on Direct3D 12 and Vulkan, starts another command list) between
     * the others. */
    gctx->reserve((cached_geometry ? 0u : vertex_bytes + index_bytes) + kConstantSlot + (near_drawn ? kConstantSlot : 0u) +
                  (taa_draw && taa_before ? 3072u : 0u));
    if (cached_geometry) {
        if (cached_geometry->stride != vertex_stride ||
            cached_geometry->index_count != (state->indices ? state->index_count : 0u))
            return reject("cached geometry layout");
        geometry_buffer = cached_geometry->buffer.get();
        index_offset = cached_geometry->index_offset;
        gpu_timing.geometry_cache_hits++;
    } else {
        /* A copy to keep is packed in system memory first: upload memory is
         * write-combined, and reading it back would crawl. */
        static std::vector<uint8_t> keep;
        const bool keeping = geometry_mode == 2 && vertex_bytes + index_bytes <= (64u << 20);
        /* Vertex and index data share one upload. */
        geometry_upload = gctx->upload(gfx::UploadKind::Vertices, vertex_bytes + index_bytes, 16);
        if (!geometry_upload) return target_operation_succeeded("geometry", "upload", false) ? 0 : 0;
        uint8_t *stream_destination = (uint8_t *)geometry_upload.cpu;
        gpu_timing.stream_appends++;
        if (keeping) keep.resize(vertex_bytes + index_bytes);
        uint8_t *vertex_destination = keeping ? keep.data() : stream_destination;
        if (state->vertex_program) for (uint32_t vertex = 0; vertex < count; vertex++) {
            uint8_t *packed = vertex_destination + vertex * vertex_stride;
            for (uint32_t a = 0; a < packed_count; a++)
                std::memcpy(packed + a * 16u, vertices[vertex].attributes[packed_attributes[a]], 16);
        }
        else for (uint32_t vertex = 0; vertex < count; vertex++)
            std::memcpy(vertex_destination + vertex * vertex_stride, &vertices[vertex], offsetof(Nv2aGpuVertex, attributes));
        if (state->indices) std::memcpy(vertex_destination + vertex_bytes, state->indices, index_bytes);
        if (keeping) std::memcpy(stream_destination, keep.data(), vertex_bytes + index_bytes);
        if (state->indices) index_offset = vertex_bytes;
        if (keeping) {
            gfx::BufferDesc description;
            description.bytes = vertex_bytes + index_bytes;
            description.usage = gfx::VertexBuffer | gfx::IndexBuffer;
            CachedGeometry entry;
            if ((entry.buffer = gpu->create_buffer(description, keep.data()))) {
                if (geometry_cache.size() >= kGeometryCacheEntries ||
                    geometry_cache_bytes + description.bytes > kGeometryCacheBytes)
                    geometry_cache_trim();
                entry.stride = vertex_stride; entry.count = count;
                entry.index_count = state->indices ? state->index_count : 0u;
                entry.index_offset = vertex_bytes; entry.bytes = description.bytes;
                entry.last_use = geometry_clock;
                auto previous = geometry_cache.find(geometry_key);
                if (previous != geometry_cache.end()) geometry_cache_bytes -= previous->second.bytes;
                geometry_cache_bytes += entry.bytes;
                geometry_cache[geometry_key] = std::move(entry);
                gpu_timing.geometry_cache_stores++;
            }
        }
    }
    /* A temporal-AA draw's constants of the frame before (cbuffer b2), bound
     * at once: an upload is bound before the next of its kind is taken. */
    if (taa_draw && taa_before) {
        gfx::Upload previous = gctx->upload(gfx::UploadKind::Constants, 3072, 256);
        if (previous) {
            std::memcpy(previous.cpu, taa_before, 3072);
            gctx->set_constants(gfx::VertexStage, 2, previous);
        } else constants.taa[2] = 0.0f;
    }
    {
        GpuTimer constants_timer(gpu_timing.constants);
        /* The same constants as the last upload, still where they were put:
         * bound there again. */
        if (uploaded_constants_valid && uploaded_memory.serial == gctx->serial(gfx::UploadKind::Constants) &&
                !std::memcmp(&uploaded_constants, &constants, sizeof constants)) {
            gpu_timing.constant_reuses++;
        } else {
            uploaded_memory = gctx->upload(gfx::UploadKind::Constants, sizeof constants, 256);
            if (!uploaded_memory) {
                uploaded_constants_valid = false;
                target_operation_succeeded("constants", "upload", false);
                return 0;
            }
            std::memcpy(uploaded_memory.cpu, &constants, sizeof constants);
            uploaded_constants = constants;
            uploaded_constants_valid = true;
            gpu_timing.constant_uploads++;
        }
    }
    phase_timer.next_phase(gpu_timing.draw_shaders);
    bool uncombined = !(state->combiners.control & 255u) && !state->combiners.final_input[0] && !state->combiners.final_input[1];
    for (uint32_t stage = 0; stage < 4; stage++)
        if (((state->stage_program >> (stage * 5)) & 31u) == 5u ||
            ((uint32_t)constants.texture_info[stage][3] & 16u) ||
            constants.texture_key[stage][2] == 3u) uncombined = false;
    /* Early depth: every guest pixel shader writes its depth (the NV2A's
     * rounding, polygon offset and depth range), which as SV_DEPTH keeps the
     * GPU from rejecting a hidden pixel before shading it -- with Turok's
     * layered foliage most of a frame's pixels. Declared SV_DepthGreaterEqual
     * it may, provided the written depth is never below the rasterised one:
     * the geometry shader puts that below the true depth by the
     * triangle's change across a few pixels (gs_main), which covers the
     * rounding down and the multisample positions, so it is for triangles
     * drawn through it; what remains is a polygon offset (a decal pulled
     * forward), a range clamp below the buffer's maximum, and depth off
     * (written as 0). Those draws keep SV_DEPTH. A w-buffer's draws
     * already declare it (their rasterised depth is 0).
     * RECOMP_EARLY_DEPTH=0: SV_DEPTH for all. */
    static const bool early_depth = []() {
        const char *value = std::getenv("RECOMP_EARLY_DEPTH");
        return !(value && *value == '0');
    }();
    draw_log(*state, count);
    bool conservative_depth = early_depth && depth && state->depth_enable && !(state->control0 & 0x10000u) &&
                              state->topology == NV2A_GPU_TOPOLOGY_TRIANGLES &&
                              (state->vertex_program || state->fixed_transform || state->flat_shading || squeeze_2d) &&
                              !front_offset && !back_offset &&
                              (!depth_clamp || depth_clip_max >= (state->depth_format == 1 ? 65535.0f : 16777215.0f));
    /* Per-pixel lighting (pixel_lighting): triangles through the combiners,
     * and not flat shaded (the geometry shader takes a vertex's colours).
     * Until the program's lit vertex half exists (it compiles on the
     * workers), lit per vertex. */
    uint32_t light_slot = !uncombined && !state->flat_shading && lit_geometry_shader &&
                          state->topology == NV2A_GPU_TOPOLOGY_TRIANGLES ? lighting_slot(*state) : 0;
    if (light_slot) {
        bool lit_pending = false;
        if (!get_vertex_shader(*state, &lit_pending, true) || lit_pending) light_slot = 0;
    }
    if (light_slot) {
        static std::vector<bool> drawn;
        if (drawn.size() < light_slot) drawn.resize(light_slot);
        if (!drawn[light_slot - 1]) {
            drawn[light_slot - 1] = true;
            std::fprintf(stderr, "[GPU] per-pixel lighting: first draw of a %s program of %zu instructions\n",
                         lighting_programs[light_slot - 1].skinned ? "skinning" : "unskinned",
                         lighting_programs[light_slot - 1].words.size() / 4);
        }
    }
    gfx::Shader *program = uncombined ? uncombined_shader.get()
                                      : get_pixel_shader(*state, constants.window_clip_control[0] |
                                                                     (level_shadow_map ? kLevelShadowKey : 0u), conservative_depth,
                                                               light_slot);
    /* The title draws its see-through world twice, for its water (rippled by a
     * bump map, stage modes 6 and 7) to come before the falls and mist over it. */
    if (see_through.only) {
        bool water = false;
        for (uint32_t stage = 1; stage < 4; stage++) {
            uint32_t mode = (state->stage_program >> (stage * 5)) & 31u;
            water = water || mode == 6u || mode == 7u;
        }
        if (water != (see_through.only == 1)) return 1;
    }
    if (!program) return 0;
    if (better_water) {
        gfx::Shader *better = uncombined ? nullptr : get_pixel_shader(*state, constants.window_clip_control[0] |
                                                                      better_water * kWaterKey, conservative_depth, light_slot);
        if (better && better != generic_pixel_shader.get()) program = better;
        else better_water = 0;   /* its shader is not made yet: the title's own until then */
    }
    /* See-through fade (see_through): a blended draw, depth tested and not
     * written, by source alpha or one (the rest of its blend is the title's). */
    uint32_t see_record = 0, see_fade = 0;
    bool see_opaque = see_through.window && !state->blend_enable && !blending.alpha_to_coverage;
    if (see_through.window && surface && depth && state->depth_enable &&
            (state->color_mask & 0x01010101u) && state->topology == NV2A_GPU_TOPOLOGY_TRIANGLES &&
            (see_opaque || (state->blend_enable && !state->depth_mask &&
                            (state->blend_source == 0x302u || state->blend_source == 1u)))) {
        bool by_alpha = state->blend_source == 0x302u;
        /* In the see-through world itself, the mist and falls (fogged by a
         * volume in stage 3) are dimmed where the water, drawn before them,
         * is in front; the rest there goes as it is, solid things aside. */
        bool volume_fog = ((state->stage_program >> 15) & 31u) == 2u;
        if (see_through.window == 1 && !see_opaque) see_record = (by_alpha ? 1 : 2) + (volume_fog ? 0 : 5);
        if (see_through.written && (volume_fog || see_opaque || see_through.window == 2) && !state->textures[3].cube && !state->textures[2].cube &&
                see_through.target && see_through.width == target_width && see_through.height == target_height) {
            /* An opaque draw among the particles (a gib, a shard): blended by
             * the fade alone, so in front of the water it is as it was. */
            uint32_t mode = see_opaque ? 5 : (by_alpha ? 3 : 4) + (see_through.window == 1 ? 8 : 0);
            if (mode == 3 || mode == 4) mode += state->blend_destination == 1u ? 5 : 0;   /* it only adds light */
            gfx::Shader *faded = uncombined ? see_through_uncombined(mode)
                                            : get_pixel_shader(*state, constants.window_clip_control[0] | mode << 8,
                                                               conservative_depth, light_slot);
            if (faded && faded != generic_pixel_shader.get()) {
                program = faded;
                see_fade = mode;
                static bool fogged_shown;
                if (volume_fog && !fogged_shown) {
                    fogged_shown = true;
                    std::fprintf(stderr, "[GPU] see-through fade: first fogged particle drawn with it\n");
                }
                if (see_opaque) {
                    blending.enable = true;
                    blending.source = gfx::Blend::SrcAlpha;
                    blending.destination = gfx::Blend::InvSrcAlpha;
                    blending.operation = gfx::BlendOp::Add;
                    blending.source_alpha = gfx::Blend::One;
                    blending.destination_alpha = gfx::Blend::Zero;
                    blending.operation_alpha = gfx::BlendOp::Add;
                }
            }
        }
    }
    bool vertex_pending = false;
    VertexVariant *guest_vertex = state->vertex_program ? get_vertex_shader(*state, &vertex_pending, light_slot != 0) : nullptr;
    if (vertex_pending) {   /* its shader is compiling: drawn once it exists */
        zpass_skip_draw(projection >= 0);
        track_late_draw(*state, true);
        return 1;
    }
    if (state->vertex_program && !guest_vertex) return reject("unsupported vertex program");
    if (guest_vertex && (guest_vertex->input_mask & ~kLitVertexMask) != state->attribute_mask) {
        static unsigned shown;
        if (shown++ < 8)
            std::fprintf(stderr, "[GPU] vertex layout mask %04X != draw's %04X; draw skipped\n",
                         guest_vertex->input_mask, state->attribute_mask);
        return 1;
    }
    phase_timer.next_phase(gpu_timing.draw_submit);
    gfx::Texture *target = nullptr, *depth_target = nullptr;
    bind_draw_targets(surface, depth, target, depth_target);
    if (depth && surface) depth->scene_owned = true;
    gfx::Texture *resources[12] = {}; gfx::Sampler *sampler_states[4];
    for (uint32_t stage = 0; stage < 4; stage++) {
        resources[state->textures[stage].depth ? stage + 8 : state->textures[stage].cube ? stage + 4 : stage] = views[stage].get();
        sampler_states[stage] = samplers[stage].get();
    }
    if (see_fade) {
        resources[7] = see_through.target.get();
        resources[6] = see_through.tint.get();
        if (!see_through.faded++)
            std::fprintf(stderr, "[GPU] see-through fade: first particle drawn faded behind water or mist\n");
    }
    if (better_water) {
        resources[7] = water.scene.get();
        resources[10] = water.sky.get();
        resources[11] = water.distance.get();
        sampler_states[3] = water.smooth.get();
    }
    float blend_color[4]; nv_cpu_unpack_argb(state->blend_constant, blend_color);
    if (taa_writes_motion && target && (target == surface->ms_texture.get()) == (taa.motion_samples > 1)) {
        gfx::Texture *both[2] = {target, taa.motion.get()};
        gctx->set_targets(both, 2, depth_target);
        taa_frame.motion_draws++;
    } else gctx->set_targets(target, depth_target);
    gctx->set_depth(depth_state, state->stencil_reference & 255u);
    gctx->set_blend(blending, blend_color);
    gctx->set_input(guest_vertex ? guest_vertex->input.get() : fixed_vertex.get());
    if (geometry_upload) gctx->set_geometry(geometry_upload, vertex_stride, state->indices ? vertex_bytes : UINT32_MAX);
    else {
        gctx->set_vertices(geometry_buffer, vertex_stride, 0);
        gctx->set_indices(state->indices ? geometry_buffer : nullptr, index_offset);
    }
    gctx->set_topology(state->topology == NV2A_GPU_TOPOLOGY_LINES ? gfx::Topology::Lines :
                       state->topology == NV2A_GPU_TOPOLOGY_POINTS ? gfx::Topology::Points : gfx::Topology::Triangles);
    gfx::Shader *geometry = state->topology == NV2A_GPU_TOPOLOGY_LINES ? line_geometry_shader.get() :
        state->topology == NV2A_GPU_TOPOLOGY_POINTS ? point_geometry_shader.get() :
        light_slot ? lit_geometry_shader.get() :
        guest_vertex || state->fixed_transform || state->flat_shading || squeeze_2d ? geometry_shader.get() : nullptr;
    gctx->set_shader(gfx::Stage::Geometry, geometry);
    gctx->set_shader(gfx::Stage::Pixel, program);
    gctx->set_constants(gfx::VertexStage | gfx::PixelStage | gfx::GeometryStage, 0, uploaded_memory);
    gctx->set_textures(0, 12, resources);
    if (shadow_stage_limit) gctx->set_textures(12, 1, &shadow_stage_limit);
    if (soft_map) {
        gfx::Texture *maps[3] = {soft_map.get(), near_read ? near_shadow.texture.get() : nullptr, shadow_limit.casters.get()};
        gctx->set_textures(13, 3, maps);
    }
    gctx->set_samplers(0, 4, sampler_states);
    gfx::Viewport viewport = {0, 0, (float)scale_edge((LONG)state->width, guest_width, target_width),
                              (float)scale_edge((LONG)state->height, guest_height, target_height), 0, 1};
    gfx::Box region = {};
    region.left = guest_clip.left > 0 ? (UINT)guest_clip.left : 0;
    region.top = guest_clip.top > 0 ? (UINT)guest_clip.top : 0;
    region.right = guest_clip.right > 0 ? (UINT)guest_clip.right : 0;
    region.bottom = guest_clip.bottom > 0 ? (UINT)guest_clip.bottom : 0;
    if (region.right > state->width || constants.viewport[3] > 1.0f) region.right = state->width;
    if (constants.viewport[3] > 1.0f) region.left = 0;   /* moved to the middle: anywhere across */
    if (region.bottom > state->height) region.bottom = state->height;
    region.back = 1;
    bool writes = region.left < region.right && region.top < region.bottom;
    gctx->set_raster(raster_state);
    gctx->set_viewport(viewport);
    gctx->set_scissor({(int32_t)clip.left, (int32_t)clip.top, (int32_t)clip.right, (int32_t)clip.bottom});
    GpuDrawSample *sample = begin_gpu_sample(*state);
    ProfileSample *profile = begin_profile_sample(*state, count);
    /* On Direct3D 12 and Vulkan a game draw's new pipeline state is made in
     * the background, the draw skipped until then (as for its shaders above). */
    gpu->background_pipelines(true);
    if (better_water) {
        /* First how near it is, the nearest of its sheets kept. */
        gfx::Texture *none = nullptr, *more[2] = {water.waves.get(), water.nearest.get()};
        gfx::Upload memory = gctx->upload(gfx::UploadKind::Constants, sizeof water.values, 256);
        if (memory) {
            std::memcpy(memory.cpu, &water.values, sizeof water.values);
            gctx->set_constants(gfx::PixelStage, 1, memory);
        }
        gctx->set_textures(13, 1, &none);
        gfx::BlendDesc nearest;
        nearest.enable = true;
        nearest.source = nearest.destination = nearest.source_alpha = nearest.destination_alpha = gfx::Blend::One;
        nearest.operation = nearest.operation_alpha = gfx::BlendOp::Min;
        gctx->set_stand_in(nullptr);
        gctx->set_targets(water.nearest.get(), nullptr);
        gctx->set_depth(gfx::DepthDesc{}, 0);
        gctx->set_blend(nearest);
        gctx->set_shader(gfx::Stage::Pixel, water.nearest_pass.get());
        if (state->indices) gctx->draw_indexed(state->index_count, 0, 0);
        else gctx->draw(count, 0);
        gctx->set_targets(target, depth_target);
        gctx->set_depth(depth_state, state->stencil_reference & 255u);
        gctx->set_blend(blending, blend_color);
        gctx->set_shader(gfx::Stage::Pixel, program);
        gctx->set_viewport(viewport);
        gctx->set_scissor({(int32_t)clip.left, (int32_t)clip.top, (int32_t)clip.right, (int32_t)clip.bottom});
        gctx->set_textures(12, 2, more);
    }
    gctx->set_stand_in(uncombined || see_fade ? nullptr : generic_pixel_shader.get());
    const gfx::Texture *sampled = target ? target : depth_target;
    auto visible = zpass_begin_draw(((double)guest_width * guest_height) /
                                    ((double)target_width * target_height * (sampled ? sampled->desc().samples : 1)),
                                    projection >= 0);
    if (state->indices) gctx->draw_indexed(state->index_count, 0, 0);
    else gctx->draw(count, 0);
    zpass_end_draw(std::move(visible));
    track_late_draw(*state, gctx->left_out());
    if (near_drawn) {
        gfx::Upload memory = gctx->upload(gfx::UploadKind::Constants, sizeof constants, 256);
        if (memory) {
            const float *part = near_shadow.part;
            Constants nearer = constants;
            nearer.taa[0] = part[2] * (1 - 2 * part[0]);
            nearer.taa[1] = part[2] * (2 * part[1] - 1);
            nearer.taa[3] = part[2];
            std::memcpy(memory.cpu, &nearer, sizeof nearer);
            auto edge = [](LONG value, uint32_t size, float middle, float finer) {
                float at = (((float)value / (float)size - middle) * finer + 0.5f) * kNearShadowSize;
                return (int32_t)std::lround(std::clamp(at, 0.0f, (float)kNearShadowSize));
            };
            gctx->set_targets(nullptr, near_shadow.texture.get());
            gctx->set_constants(gfx::VertexStage | gfx::PixelStage | gfx::GeometryStage, 0, memory);
            gctx->set_viewport({0, 0, (float)kNearShadowSize, (float)kNearShadowSize, 0, 1});
            gctx->set_scissor({edge(clip.left, target_width, part[0], part[2]), edge(clip.top, target_height, part[1], part[2]),
                               edge(clip.right, target_width, part[0], part[2]), edge(clip.bottom, target_height, part[1], part[2])});
            if (state->indices) gctx->draw_indexed(state->index_count, 0, 0);
            else gctx->draw(count, 0);
            near_shadow.drawn = depth->drawn;
        }
    }
    if (see_record) {
        /* The same draw again, its pixels' distance into the see-through
         * target, the nearest kept. */
        gfx::Shader *recorder = uncombined ? see_through_uncombined(see_record)
                                           : get_pixel_shader(*state, constants.window_clip_control[0] | see_record << 8,
                                                              conservative_depth, light_slot);
        if (recorder && recorder != generic_pixel_shader.get() && see_through_target(target_width, target_height)) {
            /* What solid ground hides is not recorded (but for a multisampled
             * depth buffer, which this target cannot be drawn with). */
            bool tested = depth_target && depth_target == depth->texture.get();
            gfx::DepthDesc hidden;
            if (tested) {
                hidden = depth_state;
                hidden.depth_write = hidden.stencil_enable = false;
            }
            gctx->set_stand_in(nullptr);
            gctx->set_viewport(viewport);
            gctx->set_scissor({(int32_t)clip.left, (int32_t)clip.top, (int32_t)clip.right, (int32_t)clip.bottom});
            if (see_record <= 2) {
                /* Mist and falls: first their colour as they put it over the
                 * picture, over nothing, with what they let through in alpha. */
                if (see_fade) {   /* the water it is dimmed by is still read */
                    resources[6] = nullptr;
                    gctx->set_textures(0, 12, resources);
                }
                gfx::BlendDesc over = blending;
                over.source_alpha = gfx::Blend::Zero;
                over.destination_alpha = blending.destination == gfx::Blend::InvSrcAlpha ? gfx::Blend::InvSrcAlpha
                                                                                          : gfx::Blend::One;
                over.operation_alpha = gfx::BlendOp::Add;
                over.write_mask = 15;
                gctx->set_targets(see_through.tint.get(), tested ? depth_target : nullptr);
                gctx->set_depth(hidden, 0);
                gctx->set_blend(over, blend_color);
                if (state->indices) gctx->draw_indexed(state->index_count, 0, 0);
                else gctx->draw(count, 0);
            }
            if (see_fade) {   /* the target it was dimmed by is now drawn to */
                resources[7] = resources[6] = nullptr;
                gctx->set_textures(0, 12, resources);
            }
            gctx->set_targets(see_through.target.get(), tested ? depth_target : nullptr);
            gctx->set_depth(hidden, 0);
            gfx::BlendDesc nearest;
            nearest.enable = true;
            nearest.source = nearest.destination = nearest.source_alpha = gfx::Blend::One;
            nearest.destination_alpha = gfx::Blend::InvSrcAlpha;
            nearest.operation = gfx::BlendOp::Min;
            nearest.operation_alpha = gfx::BlendOp::Add;
            nearest.write_mask = 15;
            gctx->set_blend(nearest);
            gctx->set_shader(gfx::Stage::Pixel, recorder);
            if (state->indices) gctx->draw_indexed(state->index_count, 0, 0);
            else gctx->draw(count, 0);
            if (!see_through.recorded++)
                std::fprintf(stderr, "[GPU] see-through fade: first see-through surface recorded\n");
        }
    }
    gpu->background_pipelines(false);
    end_profile_sample(profile);
    end_gpu_sample(sample);
    phase_timer.next_phase(gpu_timing.draw_bookkeeping);
    if (state->topology == NV2A_GPU_TOPOLOGY_LINES) gpu_timing.line_primitives += element_count / 2;
    if (state->topology == NV2A_GPU_TOPOLOGY_POINTS) gpu_timing.point_primitives += element_count;
    gpu_timing.signed_texture_stages += signed_texture_stages;
    gpu_timing.packed_texture_stages += packed_texture_stages;
    if (state->window_clip_valid) {
        gpu_timing.window_clip_draws++;
        if (constants.window_clip_control[0]) gpu_timing.window_shader_draws++;
        else gpu_timing.window_scissor_draws++;
        if (state->window_clip_type) gpu_timing.window_exclusive_draws++;
    }
    if (state->fixed_transform) {
        gpu_timing.fixed_draws++;
        if (state->lighting_enable) gpu_timing.lit_draws++;
        if (state->skin_mode) gpu_timing.skinned_draws++;
        bool texgen_used = false, texture_matrix_used = false;
        for (uint32_t stage = 0; stage < 4; stage++) {
            texture_matrix_used |= state->texture_matrix_enable[stage] != 0;
            for (uint32_t component = 0; component < 4; component++)
                texgen_used |= state->texgen[stage][component] != 0;
        }
        if (texgen_used) gpu_timing.texgen_draws++;
        if (texture_matrix_used) gpu_timing.texture_matrix_draws++;
    }
    pending_draws = true;
    if (surface && (state->color_mask & 0x01010101u)) { if (writes) mark_written_region(*surface, region); }
    else gpu_timing.color_masked_draws++;
    if (surface && haze_stages && heat_haze_sharp() && heat_scene.destination == surface->texture)
        heat_scene.serial = surface->content_serial;  /* these writes are the haze itself */
    bool stencil_writes = state->stencil_enable && (state->stencil_write_mask & 255u) &&
        (state->stencil_fail != 0x1E00 || state->stencil_depth_fail != 0x1E00 || state->stencil_pass != 0x1E00);
    if (depth && ((state->depth_enable && state->depth_mask) || stencil_writes) && writes) mark_written_region(*depth, region);
    /* Direct3D 11 would unbind these itself when one became a target, with a
     * warning; unbinding after every draw avoids that. The layers unbind and
     * refuse alike without a word (Context::ForgetShaderResource), and leaving
     * the views bound lets the next draw's same views cost nothing there. */
    if (gpu->api() == gfx::Api::D3D11) {
        gfx::Texture *empty[gfx::kTextureSlots] = {};
        gctx->set_textures(0, gfx::kTextureSlots, empty);
    }
    return 1;
}

extern "C" int nv2a_gpu_compile(void)
{
    if (fixed_vertex && uncombined_shader && geometry_shader && line_geometry_shader && point_geometry_shader) return 1;
    if (!nv2a_gpu_available()) return 0;
    /* All of them at once, each on its own thread: at a first start they are
     * compiled, and one after another that held the picture for a second. */
    static const D3D_SHADER_MACRO lit[] = {{"NV_PIXEL_LIGHTING", "1"}, {nullptr, nullptr}};
    struct Base {
        const char *entry, *profile;
        const D3D_SHADER_MACRO *defines;
        ComPtr<ID3DBlob> code, errors;
        HRESULT result = E_FAIL;
    } base[] = {{"vs_main", "vs_5_0", nullptr}, {"ps_uncombined", "ps_5_0", nullptr}, {"gs_main", "gs_5_0", lit},
                {"gs_main", "gs_5_0", nullptr}, {"gs_lines_main", "gs_5_0", nullptr}, {"gs_points_main", "gs_5_0", nullptr}};
    {
        std::vector<std::thread> threads;
        for (Base &shader : base)
            threads.emplace_back([&shader] {
                shader.result = compile_shader_cached(nv2a_gpu_shader_source, sizeof nv2a_gpu_shader_source - 1,
                    shader.defines ? "NV2A-lit" : "NV2A", shader.defines, shader.entry, shader.profile,
                    (shader.profile[0] == 'v' ? D3DCOMPILE_OPTIMIZATION_LEVEL3 : 0) | D3DCOMPILE_IEEE_STRICTNESS,
                    shader.code, shader.errors);
            });
        for (std::thread &thread : threads) thread.join();
    }
    ComPtr<ID3DBlob> pixel_code, errors = base[0].errors;
    HRESULT result = base[0].result;
    vertex_code = base[0].code;
    if (FAILED(result)) {
        std::fprintf(stderr, "[GPU] shader compile: %s\n", errors ? (const char *)errors->GetBufferPointer() : "failed");
        return 0;
    }
    /* The fixed-function vertex: every field before the program attributes. */
    gfx::VertexAttribute elements[] = {
        {"POSITION", 0, 0}, {"COLOR", 0, 16}, {"COLOR", 1, 32},
        {"TEXCOORD", 0, 48}, {"TEXCOORD", 1, 64}, {"TEXCOORD", 2, 80}, {"TEXCOORD", 3, 96},
        {"FOG", 0, (uint32_t)offsetof(Nv2aGpuVertex, fog_coordinate), 1},
        {"NORMAL", 0, (uint32_t)offsetof(Nv2aGpuVertex, normal)},
        {"BLENDWEIGHT", 0, (uint32_t)offsetof(Nv2aGpuVertex, weights)},
    };
    fixed_vertex = gpu->create_input(vertex_code->GetBufferPointer(), vertex_code->GetBufferSize(), elements,
                                     (uint32_t)(sizeof elements / sizeof elements[0]),
                                     (uint32_t)offsetof(Nv2aGpuVertex, attributes));
    if (!fixed_vertex) {
        std::fprintf(stderr, "[GPU] base vertex shader creation failed%s\n", gpu->lost() ? "; device removed" : "");
        return 0;
    }
    pixel_code = base[1].code;
    if (FAILED(base[1].result)) return 0;
    uncombined_shader = gpu->create_shader(gfx::Stage::Pixel, pixel_code->GetBufferPointer(), pixel_code->GetBufferSize());
    if (!uncombined_shader) return 0;
    const struct { const char *entry; gfx::Ref<gfx::Shader> *shader; } geometries[] = {
        {"gs_main", std::addressof(geometry_shader)}, {"gs_lines_main", std::addressof(line_geometry_shader)}, {"gs_points_main", std::addressof(point_geometry_shader)}
    };
    {
        pixel_code = base[2].code; errors = base[2].errors;
        if (SUCCEEDED(base[2].result))
            lit_geometry_shader = gpu->create_shader(gfx::Stage::Geometry, pixel_code->GetBufferPointer(),
                                                     pixel_code->GetBufferSize());
        else lit_geometry_shader.reset();
        if (!lit_geometry_shader)
            std::fprintf(stderr, "[GPU] per-pixel lighting unavailable: %s\n",
                         errors ? (const char *)errors->GetBufferPointer() : "geometry shader creation failed");
    }
    for (const auto &geometry : geometries) {
        const Base &made = base[3 + (&geometry - geometries)];
        pixel_code = made.code; errors = made.errors; result = made.result;
        if (SUCCEEDED(result))
            *geometry.shader = gpu->create_shader(gfx::Stage::Geometry, pixel_code->GetBufferPointer(), pixel_code->GetBufferSize());
        if (FAILED(result) || !*geometry.shader) {
            std::fprintf(stderr, "[GPU] geometry %s failed (0x%08lX): %s\n", geometry.entry,
                         (unsigned long)result, errors ? (const char *)errors->GetBufferPointer() : "shader creation failed");
            return 0;
        }
    }
    return 1;
}

/* Laptops with two GPUs list the integrated one first, and that is the one a
 * device made with no adapter gets. NVIDIA's and AMD's switchable-graphics
 * drivers read these exports from the executable (a static library's
 * dllexport still reaches the program's export table) and start it on the
 * discrete GPU; DXGI is asked for the high-performance adapter as well. */
extern "C" {
#ifdef _WIN32
__declspec(dllexport) unsigned long NvOptimusEnablement = 1;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
#endif
}

#ifdef _WIN32
static ComPtr<IDXGIAdapter1> high_performance_adapter()
{
    ComPtr<IDXGIFactory1> factory;
    ComPtr<IDXGIFactory6> factory6;
    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 description = {};
    /* RECOMP_GPU_ADAPTER=<part of its name>: that adapter (case ignored;
     * "AMD", "Intel", "RTX"...), for a PC with several and to compare
     * vendors. The log's "adapter:" line shows which was taken. */
    const char *wanted = std::getenv("RECOMP_GPU_ADAPTER");
    if (wanted && *wanted && SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        for (UINT index = 0; factory->EnumAdapters1(index, &adapter) != DXGI_ERROR_NOT_FOUND; index++) {
            char name[128] = "";
            if (SUCCEEDED(adapter->GetDesc1(&description)))
                WideCharToMultiByte(CP_UTF8, 0, description.Description, -1, name, sizeof name - 1, nullptr, nullptr);
            for (const char *at = name; *at; at++)
                if (!_strnicmp(at, wanted, std::strlen(wanted))) return adapter;
            adapter.Reset();
        }
        std::fprintf(stderr, "[GPU] RECOMP_GPU_ADAPTER=%s: no adapter with that in its name\n", wanted);
        factory.Reset();
    }
    /* IDXGIFactory6 needs Windows 10 1803; before it, the default adapter. */
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory.As(&factory6)) ||
            FAILED(factory6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                        IID_PPV_ARGS(&adapter))) ||
            FAILED(adapter->GetDesc1(&description)) || (description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
        return nullptr;
    return adapter;
}
#endif

extern "C" int nv2a_gpu_available(void)
{
    static bool attempted;
    if (!attempted) {
        attempted = true;
#ifndef _WIN32
        /* Linux draws on the renderer's own Vulkan backend alone, whatever
         * RECOMP_RENDERER says. Nothing else can draw, so without it stop
         * and say why (the launcher shows it) instead of a black window. */
        const char *renderer = std::getenv("RECOMP_RENDERER");
        if (renderer && *renderer && _stricmp(renderer, "vulkan"))
            std::fprintf(stderr, "[GPU] RECOMP_RENDERER=%s: only Vulkan here\n", renderer);
        gpu = gfx::create_vulkan(nullptr);
        if (!gpu) {
            std::fprintf(stderr, "[GPU] Vulkan could not start: %s\n", nv2a_vulkan_compiler_present()
                ? "no working graphics driver with Vulkan 1.3. Install or update your GPU's Vulkan driver "
                  "(mesa-vulkan-drivers for AMD and Intel on Ubuntu or Debian)."
                : "libdxcompiler.so, its shader compiler, could not be loaded. It belongs in lib/ beside the "
                  "program: extract the whole release again.");
            std::fflush(stderr);
            _exit(1);
        }
        own_fences = true;
        vulkan_shaders = true;
        gctx = &gpu->context();
        const gfx::Capabilities &can = gpu->capabilities();
        std::fprintf(stderr, "[GPU] Vulkan: in use (native)\n");
        std::fprintf(stderr, "[GPU] adapter: %s, %u MB video memory, vendor %04X device %04X\n", can.name,
                     (unsigned)(can.video_memory >> 20), can.vendor, can.device);
        g_xbox_path_hook = nv2a_cloak_path_hook;
#else
        D3D_FEATURE_LEVEL level = {};
        HRESULT result = E_FAIL;
        const char *renderer = std::getenv("RECOMP_RENDERER");
        ComPtr<IDXGIAdapter1> adapter;
        adapter = high_performance_adapter();
        /* RECOMP_RENDERER=d3d12 or vulkan: the renderer's own backend on
         * that (nv2a_gfx_d3d12.cpp; nv2a_gfx_vulkan.cpp, its shaders SPIR-V
         * from DXC), no Direct3D 11 device at all. Direct3D 11 if it fails. */
        bool d3d12 = renderer && !_stricmp(renderer, "d3d12"), vulkan = renderer && !_stricmp(renderer, "vulkan");
        if (d3d12 || vulkan) {
            const char *name = d3d12 ? "Direct3D 12" : "Vulkan";
            gpu = d3d12 ? gfx::create_d3d12(adapter.Get()) : gfx::create_vulkan(adapter.Get());
            if (gpu) {
                own_fences = true;
                vulkan_shaders = vulkan;
                gctx = &gpu->context();
                const gfx::Capabilities &can = gpu->capabilities();
                std::fprintf(stderr, "[GPU] %s: in use (native)\n", name);
                std::fprintf(stderr, "[GPU] adapter: %s, %u MB video memory, vendor %04X device %04X\n", can.name,
                             (unsigned)(can.video_memory >> 20), can.vendor, can.device);
                std::fprintf(stderr, "[GPU] constant buffer offsetting: supported\n");
                g_xbox_path_hook = nv2a_cloak_path_hook;
                return 1;
            }
            std::fprintf(stderr, "[GPU] %s: unavailable, Direct3D 11\n", name);
            if (!adapter) adapter = high_performance_adapter();
        }
        if (FAILED(result) && adapter)
            result = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
                                       D3D11_SDK_VERSION, &device, &level, &context);
        if (FAILED(result))
            result = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                       D3D11_SDK_VERSION, &device, &level, &context);
        if (FAILED(result)) {
            std::fprintf(stderr, "[GPU] device unavailable: 0x%08X\n", (unsigned)result);
            return 0;
        }
        std::fprintf(stderr, "[GPU] device ready: feature level 0x%X, hardware\n", (unsigned)level);
        {
            ComPtr<IDXGIDevice> dxgi_device;
            ComPtr<IDXGIAdapter> used;
            DXGI_ADAPTER_DESC description = {};
            if (SUCCEEDED(device.As(&dxgi_device)) && SUCCEEDED(dxgi_device->GetAdapter(&used)) &&
                    SUCCEEDED(used->GetDesc(&description)))
            {
                /* The driver version too: rendering faults are often one
                 * vendor's or one driver branch's. */
                LARGE_INTEGER driver = {};
                bool versioned = SUCCEEDED(used->CheckInterfaceSupport(__uuidof(IDXGIDevice), &driver));
                std::fprintf(stderr, "[GPU] adapter: %ls, %u MB video memory, vendor %04X device %04X",
                             description.Description, (unsigned)(description.DedicatedVideoMemory >> 20),
                             (unsigned)description.VendorId, (unsigned)description.DeviceId);
                if (versioned)
                    std::fprintf(stderr, ", driver %u.%u.%u.%u", (unsigned)HIWORD(driver.HighPart),
                                 (unsigned)LOWORD(driver.HighPart), (unsigned)HIWORD(driver.LowPart),
                                 (unsigned)LOWORD(driver.LowPart));
                std::fprintf(stderr, "\n");
            }
        }
        gpu = gfx::d3d11::wrap(device.Get(), context.Get());
        gctx = &gpu->context();
        std::fprintf(stderr, "[GPU] constant buffer offsetting: %s\n",
                     gpu->capabilities().constant_offsets ? "supported" : "unavailable, one constant upload at a time");
        g_xbox_path_hook = nv2a_cloak_path_hook;
#endif
    }
    return gpu != nullptr;
}

#ifdef NV2A_GPU_TEST
/* For the renderer test: a pass that needs no vertex or index buffer as the
 * first draw after a flush, then a draw with the buffers of the last one
 * before it. Returns the middle pixel (the draw's is 0xFF00FF00). */
extern "C" uint32_t nv2a_gpu_test_rebind(void)
{
    static const char source[] =
        "float4 vs(float4 p:POSITION):SV_Position{return p;}"
        "float4 all_vs(uint id:SV_VertexID):SV_Position{float2 t=float2((id<<1)&2,id&2);return float4(t*float2(2,-2)+float2(-1,1),0,1);}"
        "float4 green():SV_Target{return float4(0,1,0,1);}"
        "float4 blue():SV_Target{return float4(0,0,1,1);}";
    static const gfx::VertexAttribute attribute = {"POSITION", 0, 0, 4};
    static const float corners[12] = {-1, 1, 0, 1, 3, 1, 0, 1, -1, -3, 0, 1};
    static const uint32_t order[3] = {0, 1, 2};
    auto input = make_vertex_input(source, sizeof source - 1, "test", "vs", D3DCOMPILE_OPTIMIZATION_LEVEL3, &attribute, 1, 16);
    auto whole = make_vertex_input(source, sizeof source - 1, "test", "all_vs");
    auto green = make_shader(gfx::Stage::Pixel, source, sizeof source - 1, "test", "green");
    auto blue = make_shader(gfx::Stage::Pixel, source, sizeof source - 1, "test", "blue");
    gfx::BufferDesc bytes;
    bytes.bytes = sizeof corners; bytes.usage = gfx::VertexBuffer;
    auto vertices = gpu->create_buffer(bytes, corners);
    bytes.bytes = sizeof order; bytes.usage = gfx::IndexBuffer;
    auto indices = gpu->create_buffer(bytes, order);
    gfx::TextureDesc description;
    description.width = description.height = 8;
    description.format = gfx::Format::RGBA8;
    description.usage = gfx::RenderTarget | gfx::Sampled;
    auto target = gpu->create_texture(description);
    description.usage = gfx::Staging;
    auto staging = gpu->create_texture(description);
    if (!input || !whole || !green || !blue || !vertices || !indices || !target || !staging) return 0;
    const float black[4] = {0, 0, 0, 1};
    auto pass = [&](bool buffers) {
        gctx->set_input(buffers ? input.get() : whole.get());
        gctx->set_shader(gfx::Stage::Pixel, buffers ? green.get() : blue.get());
        gctx->set_vertices(buffers ? vertices.get() : nullptr, buffers ? 16 : 0, 0);
        gctx->set_indices(buffers ? indices.get() : nullptr, 0);
        if (buffers) gctx->draw_indexed(3, 0, 0);
        else gctx->draw(3, 0);
    };
    gctx->flush();
    gctx->set_targets(target.get(), nullptr);
    gctx->set_viewport({0, 0, 8, 8, 0, 1});
    gctx->set_shader(gfx::Stage::Geometry, nullptr);
    gctx->set_topology(gfx::Topology::Triangles);
    gctx->set_blend(gfx::BlendDesc());
    gctx->set_raster(gfx::RasterDesc());
    gctx->set_depth(gfx::DepthDesc(), 0);
    gctx->set_stand_in(nullptr);
    pass(true);
    gctx->flush();
    gctx->clear_color(target.get(), black);
    pass(false);
    pass(true);
    gctx->set_targets(nullptr, nullptr);
    gctx->copy(staging.get(), target.get());
    gfx::Mapped mapped;
    if (!gctx->map(staging.get(), gfx::MapMode::Read, mapped)) return 0;
    uint32_t color;
    std::memcpy(&color, (const uint8_t *)mapped.data + 4 * mapped.row_pitch + 16, sizeof color);
    gctx->unmap(staging.get());
    return color;
}
#endif
