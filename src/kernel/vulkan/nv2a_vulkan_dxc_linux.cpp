/* DXC on Linux: see the header. libdxcompiler.so is looked for beside the
 * libraries the program was linked to run with (lib/ in a release). */
#include "nv2a_vulkan_dxc_linux.h"
#include <cstdio>
#include <dlfcn.h>
#include <mutex>
#include <dxc/dxcapi.h>

static DxcCreateInstanceProc dxc_create()
{
    static DxcCreateInstanceProc create;
    static std::once_flag once;
    std::call_once(once, [] {
        void *module = dlopen("libdxcompiler.so", RTLD_NOW | RTLD_LOCAL);
        if (module) create = reinterpret_cast<DxcCreateInstanceProc>(dlsym(module, "DxcCreateInstance"));
        const char *why = module ? nullptr : dlerror();
        std::fprintf(stderr, "[VULKAN] shader compiler: %s\n", create ? "libdxcompiler.so" : why ? why : "none");
    });
    return create;
}

bool nv2a_dxc_present() { return dxc_create() != nullptr; }

bool nv2a_dxc_compile(const void *source, size_t size, const wchar_t **args, unsigned count,
                      std::vector<uint32_t> &words, std::string &errors)
{
    DxcCreateInstanceProc create = dxc_create();
    if (!create) { errors = "libdxcompiler.so not found"; return false; }
    /* An instance per thread: the renderer compiles on several. */
    thread_local CComPtr<IDxcCompiler3> compiler;
    if (!compiler && FAILED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler)))) {
        errors = "no DXC compiler";
        return false;
    }
    DxcBuffer buffer = {source, size, DXC_CP_UTF8};
    CComPtr<IDxcResult> result;
    if (FAILED(compiler->Compile(&buffer, args, count, nullptr, IID_PPV_ARGS(&result))) || !result) {
        errors = "DXC failed";
        return false;
    }
    CComPtr<IDxcBlobUtf8> messages;
    result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&messages), nullptr);
    if (messages && messages->GetStringLength()) errors.assign(messages->GetStringPointer(), messages->GetStringLength());
    HRESULT status = E_FAIL;
    result->GetStatus(&status);
    if (FAILED(status)) return false;
    CComPtr<IDxcBlob> object;
    result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&object), nullptr);
    if (!object || object->GetBufferSize() % 4) { errors += "no SPIR-V out"; return false; }
    const uint32_t *made = static_cast<const uint32_t *>(object->GetBufferPointer());
    words.assign(made, made + object->GetBufferSize() / 4);
    return true;
}
