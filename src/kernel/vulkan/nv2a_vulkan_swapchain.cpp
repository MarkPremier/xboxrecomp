/* The Vulkan layer's swap chain: a VkSwapchainKHR on the window, behind the
 * IDXGISwapChain1 calls the presenter makes (GetBuffer, Present,
 * ResizeBuffers). As on Direct3D 12 its back buffer, as the renderer sees it,
 * is one texture that is always the image to draw next: one is acquired as
 * soon as the last is presented, and the submission that draws it waits for
 * it. */
#include "nv2a_vulkan_context.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dxgi1_4.h>
#include <psapi.h>

namespace vkl {

SwapChain::SwapChain(Device *owner, HWND target, const DXGI_SWAP_CHAIN_DESC1 &desc)
    : device(owner), window(target), desc_(desc)
{
    static_cast<ID3D11Device *>(device)->AddRef();
    D3D11_TEXTURE2D_DESC t = {};
    t.Width = desc.Width; t.Height = desc.Height; t.MipLevels = 1; t.ArraySize = 1; t.Format = desc.Format;
    t.SampleDesc.Count = 1; t.Usage = D3D11_USAGE_DEFAULT; t.BindFlags = D3D11_BIND_RENDER_TARGET;
    back = new Texture2D(device, t);
    back->data.chain = this;
    back->data.is_image = true;
    back->data.format = Format(desc.Format);
    back->data.dxgi = desc.Format;
    back->data.width = desc.Width;
    back->data.height = desc.Height;
}

SwapChain::~SwapChain()
{
    Engine &engine = device->engine;
    engine.WaitIdle();
    vkDeviceWaitIdle(engine.device);
    if (chain) vkDestroySwapchainKHR(engine.device, chain, nullptr);
    for (VkSemaphore s : acquired) vkDestroySemaphore(engine.device, s, nullptr);
    for (VkSemaphore s : rendered) vkDestroySemaphore(engine.device, s, nullptr);
    if (surface) vkDestroySurfaceKHR(engine.instance, surface, nullptr);
    back->data.chain = nullptr;
    back->data.image = VK_NULL_HANDLE;
    back->Release();
    static_cast<ID3D11Device *>(device)->Release();
}

static VkPresentModeKHR pick_mode(Engine &engine, VkSurfaceKHR surface, UINT interval)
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

bool SwapChain::Create(UINT width, UINT height, VkPresentModeKHR wanted)
{
    Engine &engine = device->engine;
    ULONGLONG started = GetTickCount64();
    if (!surface) {
        VkWin32SurfaceCreateInfoKHR info = {VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
        info.hinstance = GetModuleHandleW(nullptr);
        info.hwnd = window;
        VkResult result = vkCreateWin32SurfaceKHR(engine.instance, &info, nullptr, &surface);
        if (result != VK_SUCCESS) {
            std::fprintf(stderr, "[VULKAN] no surface for the window: %s\n", ResultName(result));
            return false;
        }
        VkBool32 supported = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(engine.physical, engine.family, surface, &supported);
        if (!supported) {
            std::fprintf(stderr, "[VULKAN] the graphics queue cannot present to the window\n");
            return false;
        }
        uint32_t count = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(engine.physical, surface, &count, nullptr);
        std::vector<VkSurfaceFormatKHR> formats(count);
        vkGetPhysicalDeviceSurfaceFormatsKHR(engine.physical, surface, &count, formats.data());
        VkFormat want = Format(desc_.Format).format;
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
        format = want;
        color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    }
    VkSurfaceCapabilitiesKHR caps = {};
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(engine.physical, surface, &caps);
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == 0xFFFFFFFF) extent = {width, height};
    if (!extent.width || !extent.height) return false;   /* minimised */
    uint32_t count = std::max(desc_.BufferCount, 2u) + 1;
    count = std::max(count, caps.minImageCount);
    if (caps.maxImageCount) count = std::min(count, caps.maxImageCount);
    VkSwapchainKHR old = chain;
    VkSwapchainCreateInfoKHR info = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    info.surface = surface;
    info.minImageCount = count;
    info.imageFormat = format;
    info.imageColorSpace = color_space;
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
    VkResult result = vkCreateSwapchainKHR(engine.device, &info, nullptr, &chain);
    PresentationReady();
    if (old) vkDestroySwapchainKHR(engine.device, old, nullptr);
    if (result != VK_SUCCESS) {
        chain = VK_NULL_HANDLE;
        std::fprintf(stderr, "[VULKAN] swap chain %ux%u: %s\n", extent.width, extent.height, ResultName(result));
        return false;
    }
    mode = wanted;
    vkGetSwapchainImagesKHR(engine.device, chain, &count, nullptr);
    images.resize(count);
    vkGetSwapchainImagesKHR(engine.device, chain, &count, images.data());
    for (VkSemaphore s : acquired) vkDestroySemaphore(engine.device, s, nullptr);
    for (VkSemaphore s : rendered) vkDestroySemaphore(engine.device, s, nullptr);
    acquired.assign(count + 1, VK_NULL_HANDLE);
    rendered.assign(count, VK_NULL_HANDLE);
    VkSemaphoreCreateInfo semaphore = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (auto &s : acquired) vkCreateSemaphore(engine.device, &semaphore, nullptr, &s);
    for (auto &s : rendered) vkCreateSemaphore(engine.device, &semaphore, nullptr, &s);
    acquire_next = 0;
    have_image = false;
    desc_.Width = extent.width;
    desc_.Height = extent.height;
    back->desc_.Width = extent.width;
    back->desc_.Height = extent.height;
    back->data.width = extent.width;
    back->data.height = extent.height;
    back->data.use = kNone;
    for (RenderTargetView *view : views) view->Rebuild();
    std::fprintf(stderr, "[VULKAN] swap chain %ux%u, %u images, %s, %llu ms\n", extent.width, extent.height, count,
                 wanted == VK_PRESENT_MODE_FIFO_KHR ? "vsync" : wanted == VK_PRESENT_MODE_IMMEDIATE_KHR ? "immediate"
                                                                                                         : "mailbox",
                 (unsigned long long)(GetTickCount64() - started));
    return Acquire();
}

bool SwapChain::Acquire()
{
    Engine &engine = device->engine;
    if (!chain) return false;
    VkSemaphore semaphore = acquired[acquire_next];
    VkResult result = vkAcquireNextImageKHR(engine.device, chain, UINT64_MAX, semaphore, VK_NULL_HANDLE, &index);
    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        engine.WaitIdle();
        return Create(desc_.Width, desc_.Height, mode);
    }
    if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) {
        std::fprintf(stderr, "[VULKAN] acquire: %s\n", ResultName(result));
        return false;
    }
    acquire_next = (acquire_next + 1) % (unsigned)acquired.size();
    have_image = true;
    back->data.image = images[index];
    back->data.use = kNone;   /* made GENERAL afresh by the submission's first command buffer */
    engine.WaitFor(semaphore, images[index]);
    return true;
}

HRESULT SwapChain::QueryInterface(REFIID iid, void **out)
{
    if (!out) return E_POINTER;
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IDXGIObject) || iid == __uuidof(IDXGIDeviceSubObject) ||
            iid == __uuidof(IDXGISwapChain) || iid == __uuidof(IDXGISwapChain1)) {
        *out = static_cast<IDXGISwapChain1 *>(this);
        AddRef();
        return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
}

ULONG SwapChain::Release()
{
    ULONG left = --refs_;
    if (!left) delete this;
    return left;
}

HRESULT SwapChain::GetBuffer(UINT which, REFIID iid, void **out)
{
    if (which != 0) return E_INVALIDARG;
    return back->QueryInterface(iid, out);
}

/* RECOMP_VULKAN_STATS=<seconds>: as RECOMP_D3D12_STATS. */
static void report_stats(Device *device)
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
    PROCESS_MEMORY_COUNTERS_EX memory = {};
    memory.cb = sizeof memory;
    GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&memory, sizeof memory);
    const double mb = 1024.0 * 1024.0;
    Engine &engine = device->engine;
    std::fprintf(stderr,
                 "[VULKAN] stats: process %.0f MB, device memory %.0f MB in %zu blocks, %lld objects, "
                 "%zu pipelines, %zu to let go, %zu buffer pages\n",
                 memory.PrivateUsage / mb, engine.memory.bytes() / mb, engine.memory.blocks(),
                 (long long)g_live_children.load(), device->context->pipeline_count(), engine.retired_count(),
                 engine.pool_pages());
    char kinds[512] = "";
    size_t used = 0;
    for (LiveKind *kind = KindList(); kind && used < sizeof kinds - 64; kind = kind->next) {
        long long count = (long long)kind->count.load();
        if (count < 50) continue;
        const char *name = std::strstr(kind->name, "StubID3D11");
        name = name ? name + 10 : kind->name;
        used += std::snprintf(kinds + used, sizeof kinds - used, "%s%s %lld", used ? ", " : "", name, count);
    }
    if (used) std::fprintf(stderr, "[VULKAN]   objects by kind: %s\n", kinds);
    Context *c = device->context;
    std::fprintf(stderr, "[VULKAN]   draws %llu, skipped %llu (state) %llu (pipeline)\n", (unsigned long long)c->draws,
                 (unsigned long long)c->skipped_state, (unsigned long long)c->skipped_pipeline);
    std::fflush(stderr);
}

HRESULT SwapChain::Present(UINT interval, UINT flags)
{
    report_stats(device);
    Engine &engine = device->engine;
    if (engine.lost) return DXGI_ERROR_DEVICE_REMOVED;
    engine.SavePipelineCache(device->context->pipeline_count(), false);
    VkPresentModeKHR wanted = pick_mode(engine, surface, interval);
    if (!have_image) {   /* minimised, or the chain could not be made */
        engine.Submit();
        if (wanted != mode || !chain) Create(desc_.Width, desc_.Height, wanted);
        else Acquire();
        Sleep(interval ? 16 : 1);
        return S_OK;
    }
    Context *context = device->context;
    context->EndRendering();
    context->FlushBarriers();
    VkImageMemoryBarrier2 barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    barrier.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_NONE;
    barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = images[index];
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo dependency = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.imageMemoryBarrierCount = 1;
    dependency.pImageMemoryBarriers = &barrier;
    vkCmdPipelineBarrier2(engine.cmd(), &dependency);
    VkSemaphore done = rendered[index];
    engine.Submit(done);
    have_image = false;
    VkPresentInfoKHR info = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    info.waitSemaphoreCount = 1;
    info.pWaitSemaphores = &done;
    info.swapchainCount = 1;
    info.pSwapchains = &chain;
    info.pImageIndices = &index;
    ULONGLONG started = GetTickCount64();
    VkResult result = vkQueuePresentKHR(engine.queue, &info);
    ULONGLONG took = GetTickCount64() - started;
    if (took >= 100) {
        static unsigned reported;
        if (reported++ < 32)
            std::fprintf(stderr, "[VULKAN] present took %llu ms (%s)\n", (unsigned long long)took, ResultName(result));
    }
    /* No more frames ahead of the GPU than the renderer asked for. */
    present_values[presents % 8] = engine.submitted();
    presents++;
    UINT latency = device->max_latency < 8 ? device->max_latency : 7;
    if (presents > latency) engine.Wait(present_values[(presents - 1 - latency) % 8]);
    if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_SUBOPTIMAL_KHR || wanted != mode) {
        engine.WaitIdle();
        Create(desc_.Width, desc_.Height, wanted);
    } else if (result == VK_ERROR_DEVICE_LOST) {
        engine.lost = true;
        return DXGI_ERROR_DEVICE_REMOVED;
    } else {
        Acquire();
    }
    (void)flags;
    return S_OK;
}

HRESULT SwapChain::ResizeBuffers(UINT count, UINT width, UINT height, DXGI_FORMAT, UINT)
{
    Engine &engine = device->engine;
    engine.WaitIdle();
    vkDeviceWaitIdle(engine.device);
    if (count) desc_.BufferCount = count;
    if (!width || !height) {
        RECT client = {};
        GetClientRect(window, &client);
        width = (UINT)(client.right - client.left);
        height = (UINT)(client.bottom - client.top);
    }
    /* The image acquired is given up with the chain it came from: a new chain,
     * from scratch. */
    if (chain) {
        vkDestroySwapchainKHR(engine.device, chain, nullptr);
        chain = VK_NULL_HANDLE;
    }
    have_image = false;
    Create(width, height, mode);
    return S_OK;
}

}  // namespace vkl

HRESULT nv2a_vulkan_create_swap_chain(ID3D11Device *device, HWND window, const DXGI_SWAP_CHAIN_DESC1 *description,
                                      IDXGISwapChain1 **out)
{
    vkl::Device *ours = nv2a_vulkan_device(device);
    if (!ours || !description || !out) return E_INVALIDARG;
    vkl::SwapChain *chain = new vkl::SwapChain(ours, window, *description);
    UINT width = description->Width, height = description->Height;
    if (!width || !height) {
        RECT client = {};
        GetClientRect(window, &client);
        width = (UINT)(client.right - client.left);
        height = (UINT)(client.bottom - client.top);
    }
    if (!chain->Create(width, height, VK_PRESENT_MODE_FIFO_KHR) && !chain->surface) {
        chain->Release();
        return E_FAIL;
    }
    *out = chain;
    return S_OK;
}
