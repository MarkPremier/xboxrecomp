// The renderer's depth refresh/resolve pattern through the D3D12 layer:
// a READ|WRITE staging R24G8 texture written by the CPU, copied into a
// default depth texture, copied back into a READ staging texture, compared.
// Also copies staging -> staging and READ staging -> default (both legal in
// D3D11). Run with RECOMP_D3D12_DEBUG=1 for the debug layer.
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>
#include "nv2a_d3d12.h"
using Microsoft::WRL::ComPtr;

static int failures;
static void check(bool ok, const char *what) { std::printf("%s: %s\n", ok ? "ok  " : "FAIL", what); if (!ok) failures++; }

int main()
{
    ComPtr<IDXGIFactory1> factory;
    CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    ComPtr<IDXGIAdapter1> adapter;
    factory->EnumAdapters1(0, &adapter);
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(nv2a_d3d12_create_device(adapter.Get(), &device, &context))) { std::printf("no device\n"); return 2; }

    const UINT W = 640, H = 480;
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = W; d.Height = H; d.MipLevels = d.ArraySize = 1; d.SampleDesc.Count = 1;
    d.Format = DXGI_FORMAT_R24G8_TYPELESS;
    d.Usage = D3D11_USAGE_STAGING; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
    ComPtr<ID3D11Texture2D> rw, readback, depth, copy2;
    check(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &rw)), "create READ|WRITE staging");
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    check(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &readback)), "create READ staging");
    d.Usage = D3D11_USAGE_DEFAULT; d.CPUAccessFlags = 0; d.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
    check(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &depth)), "create depth");
    check(SUCCEEDED(device->CreateTexture2D(&d, nullptr, &copy2)), "create second depth");

    for (int round = 0; round < 3; round++) {
        D3D11_MAPPED_SUBRESOURCE m = {};
        check(SUCCEEDED(context->Map(rw.Get(), 0, D3D11_MAP_WRITE, 0, &m)), "map staging for write");
        for (UINT y = 0; y < H; y++)
            for (UINT x = 0; x < W; x++)
                ((uint32_t *)((uint8_t *)m.pData + y * m.RowPitch))[x] = (y * W + x) * 2654435761u + round;
        context->Unmap(rw.Get(), 0);
        context->CopyResource(depth.Get(), rw.Get());          // staging -> default (the crash)
        context->CopyResource(rw.Get(), depth.Get());          // default -> same staging, same list
        context->CopyResource(readback.Get(), rw.Get());       // staging -> staging, same list
        context->CopyResource(copy2.Get(), readback.Get());    // READ staging -> default
        context->CopyResource(readback.Get(), copy2.Get());    // default -> READ staging
        check(SUCCEEDED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &m)), "map read-back");
        unsigned depth_bad = 0, stencil_bad = 0;
        uint32_t first_got = 0, first_want = 0;
        for (UINT y = 0; y < H; y++)
            for (UINT x = 0; x < W; x++) {
                uint32_t got = ((uint32_t *)((uint8_t *)m.pData + y * m.RowPitch))[x], want = (y * W + x) * 2654435761u + round;
                if ((got ^ want) & 0xFFFFFF) { if (!depth_bad++) { first_got = got; first_want = want; } }
                if ((got ^ want) >> 24) stencil_bad++;
            }
        context->Unmap(readback.Get(), 0);
        std::printf("      depth bits wrong %u, stencil bits wrong %u (first %08X want %08X)\n", depth_bad, stencil_bad, first_got, first_want);
        check(!depth_bad && !stencil_bad, "round trip keeps every bit");
    }
    {   /* a depth texture made with initial data, then a boxed copy of part of it */
        std::vector<uint32_t> init(W * H);
        for (UINT i = 0; i < W * H; i++) init[i] = i * 40503u ^ 0xA5000000u;
        D3D11_SUBRESOURCE_DATA sd = {init.data(), W * 4, 0};
        ComPtr<ID3D11Texture2D> made;
        check(SUCCEEDED(device->CreateTexture2D(&d, &sd, &made)), "create depth with initial data");
        context->CopyResource(readback.Get(), made.Get());
        D3D11_BOX box = {10, 20, 0, 110, 70, 1};
        context->CopySubresourceRegion(copy2.Get(), 0, 300, 400, 0, made.Get(), 0, &box);
        D3D11_MAPPED_SUBRESOURCE m = {};
        context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &m);
        unsigned bad = 0;
        for (UINT y = 0; y < H; y++)
            for (UINT x = 0; x < W; x++)
                if (((uint32_t *)((uint8_t *)m.pData + y * m.RowPitch))[x] != init[y * W + x]) bad++;
        context->Unmap(readback.Get(), 0);
        check(!bad, "initial data keeps every bit");
        context->CopyResource(readback.Get(), copy2.Get());
        context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &m);
        bad = 0;
        for (UINT y = 0; y < 50; y++)
            for (UINT x = 0; x < 100; x++)
                if (((uint32_t *)((uint8_t *)m.pData + (400 + y) * m.RowPitch))[300 + x] != init[(20 + y) * W + 10 + x]) bad++;
        context->Unmap(readback.Get(), 0);
        check(!bad, "boxed copy keeps every bit");
    }
    context->Flush();
    std::printf("%s (%d failures)\n", failures ? "FAILED" : "PASSED", failures);
    return failures ? 1 : 0;
}
