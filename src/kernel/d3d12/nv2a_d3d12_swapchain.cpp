/* The Direct3D 12 layer's swap chain: a flip-model DXGI swap chain on the
 * engine's queue, behind the IDXGISwapChain1 calls the presenter makes
 * (GetBuffer, Present, ResizeBuffers). Its back buffer, as the renderer sees
 * it, is one texture that is always the buffer to draw next. */
#include "nv2a_d3d12_context.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dxgi1_4.h>
#include <psapi.h>

namespace d12 {

SwapChain::SwapChain(Device *owner, ComPtr<IDXGISwapChain3> created, const DXGI_SWAP_CHAIN_DESC1 &desc)
    : device(owner), chain(std::move(created)), desc_(desc)
{
    static_cast<ID3D11Device *>(device)->AddRef();
    D3D11_TEXTURE2D_DESC t = {};
    t.Width = desc.Width; t.Height = desc.Height; t.MipLevels = 1; t.ArraySize = 1; t.Format = desc.Format;
    t.SampleDesc.Count = 1; t.Usage = D3D11_USAGE_DEFAULT; t.BindFlags = D3D11_BIND_RENDER_TARGET;
    back = new Texture2D(device, t);
    back->data.chain = this;
}

SwapChain::~SwapChain()
{
    device->engine.WaitIdle();
    back->data.chain = nullptr;
    back->data.resource = nullptr;
    back->Release();
    static_cast<ID3D11Device *>(device)->Release();
}

/* The chain's buffers, in the state Present leaves them. */
bool SwapChain::Buffers()
{
    DXGI_SWAP_CHAIN_DESC1 d = {};
    chain->GetDesc1(&d);
    desc_.Width = d.Width; desc_.Height = d.Height; desc_.BufferCount = d.BufferCount;
    back->desc_.Width = d.Width; back->desc_.Height = d.Height;
    buffers.assign(d.BufferCount, nullptr);
    states.assign(d.BufferCount, D3D12_RESOURCE_STATE_PRESENT);
    for (UINT i = 0; i < d.BufferCount; i++)
        if (FAILED(chain->GetBuffer(i, IID_PPV_ARGS(&buffers[i])))) return false;
    back->data.desc = buffers[0]->GetDesc();
    DataOf(back);   /* the current one */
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

HRESULT SwapChain::GetBuffer(UINT index, REFIID iid, void **out)
{
    if (index != 0) return E_INVALIDARG;
    return back->QueryInterface(iid, out);
}

/* RECOMP_D3D12_STATS=<seconds>: every so often, what the process and the
 * layer hold -- a soak's way to see a leak: memory (the process's own and
 * the adapter's), objects the renderer holds, pipeline states, sampler
 * tables, resources waiting on the GPU to be let go. */
static void report_stats(Device *device)
{
    static const ULONGLONG period = [] {
        const char *text = std::getenv("RECOMP_D3D12_STATS");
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
    DXGI_QUERY_VIDEO_MEMORY_INFO local = {}, shared = {};
    ComPtr<IDXGIAdapter3> adapter;
    if (device->adapter && SUCCEEDED(device->adapter.As(&adapter))) {
        adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local);
        adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared);
    }
    const double mb = 1024.0 * 1024.0;
    std::fprintf(stderr,
                 "[D3D12] stats: process %.0f MB, video %.0f of %.0f MB (+%.0f MB shared), %lld objects, "
                 "%zu pipeline states, %zu sampler tables, %zu resources to let go, %zu buffer pages\n",
                 memory.PrivateUsage / mb, local.CurrentUsage / mb, local.Budget / mb, shared.CurrentUsage / mb,
                 (long long)g_live_children.load(), device->context->pipeline_count(),
                 device->context->sampler_table_count(), device->engine.retired_count(), device->engine.pool_pages());
    char kinds[512] = "";
    size_t used = 0;
    for (LiveKind *kind = KindList(); kind && used < sizeof kinds - 64; kind = kind->next) {
        long long count = (long long)kind->count.load();
        if (count < 50) continue;
        const char *name = std::strstr(kind->name, "StubID3D11");
        name = name ? name + 10 : kind->name;
        used += std::snprintf(kinds + used, sizeof kinds - used, "%s%s %lld", used ? ", " : "", name, count);
    }
    if (used) std::fprintf(stderr, "[D3D12]   objects by kind: %s\n", kinds);
    static Context::Counts before = {};
    const Context::Counts &counts = device->context->counts;
    std::fprintf(stderr, "[D3D12]   per period: %llu draws, %llu pipeline lookups, %llu view tables, %llu sampler tables, "
                 "%llu barriers, %llu direct copies; %llu pipeline states made in %.0f ms (longest %.0f ms), %llu draws waited for one\n",
                 (unsigned long long)(counts.draws - before.draws),
                 (unsigned long long)(counts.pipeline_lookups - before.pipeline_lookups),
                 (unsigned long long)(counts.view_tables - before.view_tables),
                 (unsigned long long)(counts.sampler_tables - before.sampler_tables),
                 (unsigned long long)(counts.barriers - before.barriers),
                 (unsigned long long)(counts.direct_copies - before.direct_copies),
                 (unsigned long long)(counts.pipelines_made - before.pipelines_made),
                 (counts.pipeline_seconds - before.pipeline_seconds) * 1e3, counts.pipeline_longest * 1e3,
                 (unsigned long long)(counts.draws_waited - before.draws_waited));
    device->context->counts.pipeline_longest = 0;
    before = counts;
    std::fflush(stderr);
}

HRESULT SwapChain::Present(UINT interval, UINT flags)
{
    report_stats(device);
    Context *context = device->context;
    context->Transition(DataOf(back), D3D12_RESOURCE_STATE_PRESENT);
    context->FlushBarriers();
    device->engine.Submit();
    ULONGLONG started = GetTickCount64();
    HRESULT result = chain->Present(interval, flags);
    ULONGLONG took = GetTickCount64() - started;
    if (took >= 100) {
        static unsigned reported;
        if (reported++ < 32)
            std::fprintf(stderr, "[D3D12] the swap chain's Present took %llu ms (0x%08X)\n",
                         (unsigned long long)took, (unsigned)result);
    }
    /* No more frames ahead of the GPU than the renderer asked for. */
    present_fences[presents % 8] = device->engine.submitted();
    presents++;
    UINT latency = device->max_latency < 8 ? device->max_latency : 7;
    if (presents > latency) device->engine.Wait(present_fences[(presents - 1 - latency) % 8]);
    DataOf(back);
    return result;
}

HRESULT SwapChain::ResizeBuffers(UINT count, UINT width, UINT height, DXGI_FORMAT format, UINT flags)
{
    device->engine.WaitIdle();
    buffers.clear();
    back->data.resource = nullptr;
    HRESULT result = chain->ResizeBuffers(count, width, height, format, flags);
    if (FAILED(result)) return result;
    return Buffers() ? S_OK : E_FAIL;
}

}  // namespace d12

HRESULT nv2a_d3d12_create_swap_chain(ID3D11Device *device, IDXGIFactory2 *factory, HWND window,
                                     const DXGI_SWAP_CHAIN_DESC1 *description, IDXGISwapChain1 **out)
{
    d12::Device *ours = nv2a_d3d12_device(device);
    if (!ours) return E_INVALIDARG;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> chain1;
    Microsoft::WRL::ComPtr<IDXGISwapChain3> chain3;
    HRESULT result = factory->CreateSwapChainForHwnd(ours->engine.queue(), window, description, nullptr, nullptr, &chain1);
    if (FAILED(result)) return result;
    if (FAILED(result = chain1.As(&chain3))) return result;
    d12::SwapChain *wrapped = new d12::SwapChain(ours, chain3, *description);
    if (!wrapped->Buffers()) { wrapped->Release(); return E_FAIL; }
    *out = wrapped;
    return S_OK;
}
