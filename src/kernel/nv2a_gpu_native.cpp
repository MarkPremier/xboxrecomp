#include "nv2a_gpu_native.h"
#include <new>

class NativeShaderBlob final : public ID3DBlob {
    std::atomic<ULONG> references{1};
    std::vector<unsigned char> bytes;
public:
    explicit NativeShaderBlob(size_t size) : bytes(size) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != __uuidof(IUnknown) && iid != __uuidof(ID3DBlob)) return E_NOINTERFACE;
        *out = static_cast<ID3DBlob *>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG n = --references; if (!n) delete this; return n; }
    void *STDMETHODCALLTYPE GetBufferPointer() override { return bytes.data(); }
    SIZE_T STDMETHODCALLTYPE GetBufferSize() override { return bytes.size(); }
};

HRESULT nv2a_native_blob(size_t size, ID3DBlob **blob)
{
    if (!blob) return E_POINTER;
    *blob = nullptr;
    try { *blob = new NativeShaderBlob(size); return S_OK; }
    catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
}
