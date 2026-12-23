#include "nv2a_gpu_native.h"
#include "nv2a_shader_specialize.h"
#include <vkd3d_shader.h>
#include <new>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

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

bool nv2a_native_conservative_depth()
{
    static const bool supported = [] {
        // Stock vkd3d 1.19 cannot emit oDepthGE. Test the loaded compiler,
        // since a patched or newer library can supply it under the same ABI.
        static constexpr char source[] = "float main() : SV_DepthGreaterEqual { return 0.5; }";
        vkd3d_shader_hlsl_source_info hlsl = {};
        hlsl.type = VKD3D_SHADER_STRUCTURE_TYPE_HLSL_SOURCE_INFO;
        hlsl.entry_point = "main";
        hlsl.profile = "ps_5_0";
        vkd3d_shader_compile_info info = {};
        info.type = VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO;
        info.next = &hlsl;
        info.source = {source, sizeof source - 1};
        info.source_type = VKD3D_SHADER_SOURCE_HLSL;
        info.target_type = VKD3D_SHADER_TARGET_DXBC_TPF;
        info.log_level = VKD3D_SHADER_LOG_NONE;
        vkd3d_shader_code code = {};
        bool ok = vkd3d_shader_compile(&info, &code, nullptr) >= 0;
        vkd3d_shader_free_shader_code(&code);
        std::fprintf(stderr, "[GPU-D3D11] native compiler conservative depth: %s\n", ok ? "available" : "unavailable");
        return ok;
    }();
    return supported;
}

HRESULT nv2a_native_compile(const void *source, size_t size, const char *name,
    const D3D_SHADER_MACRO *defines, ID3DInclude *include, const char *entry,
    const char *profile, UINT flags1, UINT flags2, ID3DBlob **code, ID3DBlob **errors)
{
    if (code) *code = nullptr;
    if (errors) *errors = nullptr;
    if (!code || !source || !profile || include) return E_INVALIDARG;
    (void)flags1; (void)flags2;
    /* vkd3d 1.19 does not implement these SM4 intrinsics. Bit tests retain
     * NaN/Inf behavior even when the compiler folds floating comparisons. */
    std::string prefixed;
    for (int n = 1; n <= 4; n++) {
        std::string suffix = n == 1 ? "" : std::to_string(n);
        prefixed += "bool" + suffix + " nv_isnan(float" + suffix + " v){return (asuint(v)&0x7fffffffu)>0x7f800000u;}\n";
        prefixed += "bool" + suffix + " nv_isinf(float" + suffix + " v){return (asuint(v)&0x7fffffffu)==0x7f800000u;}\n";
        prefixed += "bool" + suffix + " nv_isfinite(float" + suffix + " v){return (asuint(v)&0x7f800000u)!=0x7f800000u;}\n";
    }
    // Pixel-only helpers share the renderer's source with VS/GS entry points.
    // Their sample-count expression is unreachable in those other stages.
    std::string body(static_cast<const char *>(source), size);
    for (const char *function : {"isnan(", "isinf(", "isfinite("}) {
        for (size_t at = 0; (at = body.find(function, at)) != std::string::npos; at += std::strlen(function) + 3)
            body.insert(at, "nv_");
    }
    // FXC can unroll these nested combiner/texture loops cheaply; vkd3d's
    // simplifier expands them for minutes. SM5 loop control has the same
    // results and keeps native shader compilation bounded.
    bool specialized = false;
    for (const D3D_SHADER_MACRO *macro = defines; macro && macro->Name; macro++)
        specialized |= !std::strcmp(macro->Name, "NV_COMPILED");
    if (specialized && profile[0] == 'p' && entry && !std::strcmp(entry, "ps_main"))
        nv2a_specialize::combiners(body, defines);
    if (profile[0] == 'p') {
        for (const char *index : {"stage", "product", "rectangle", "index"}) {
            if (specialized && (!std::strcmp(index, "stage") || !std::strcmp(index, "product"))) continue;
            const std::string loop = std::string("[unroll]for(uint ") + index;
            for (size_t at = 0; (at = body.find(loop, at)) != std::string::npos; at += 6)
                body.replace(at, 8, "[loop]");
        }
    }
    if (profile[0] != 'p') {
        const std::string expression = "GetRenderTargetSampleCount()";
        for (size_t at = 0; (at = body.find(expression, at)) != std::string::npos; at++)
            body.replace(at, expression.size(), "1");
    }
    prefixed += body;
    /* RECOMP_NATIVE_HLSL_DUMP=<file>: append each pixel shader's final source
     * (diagnostic, for reviewing the specialized combiners). */
    if (profile[0] == 'p') {
        if (const char *dump = std::getenv("RECOMP_NATIVE_HLSL_DUMP"); dump && *dump) {
            if (FILE *f = std::fopen(dump, "ab")) {
                std::fprintf(f, "// ---- %s %s%s\n", name ? name : "?", entry ? entry : "?", specialized ? " (specialized)" : "");
                std::fwrite(prefixed.data(), 1, prefixed.size(), f);
                std::fclose(f);
            }
        }
    }
    std::vector<vkd3d_shader_macro> macros;
    for (; defines && defines->Name; defines++) {
        const char *value = defines->Definition;
        // Ordinary depth writes preserve the result on stock vkd3d.
        if (!std::strcmp(defines->Name, "NV_DEPTH_SEMANTIC") && value &&
            (!std::strcmp(value, "SV_DepthGreaterEqual") || !std::strcmp(value, "SV_DepthLessEqual")) &&
            !nv2a_native_conservative_depth())
            value = "SV_DEPTH";
        macros.push_back({defines->Name, value});
    }
    vkd3d_shader_preprocess_info preprocess = {};
    preprocess.type = VKD3D_SHADER_STRUCTURE_TYPE_PREPROCESS_INFO;
    preprocess.macros = macros.data(); preprocess.macro_count = macros.size();
    vkd3d_shader_hlsl_source_info hlsl = {};
    hlsl.type = VKD3D_SHADER_STRUCTURE_TYPE_HLSL_SOURCE_INFO;
    hlsl.next = &preprocess; hlsl.entry_point = entry; hlsl.profile = profile;
    vkd3d_shader_compile_info info = {};
    info.type = VKD3D_SHADER_STRUCTURE_TYPE_COMPILE_INFO;
    info.next = &hlsl; info.source = {prefixed.data(), prefixed.size()};
    info.source_type = VKD3D_SHADER_SOURCE_HLSL;
    info.target_type = VKD3D_SHADER_TARGET_DXBC_TPF;
    info.log_level = VKD3D_SHADER_LOG_WARNING; info.source_name = name;
    const vkd3d_shader_compile_option options[] = {
        {VKD3D_SHADER_COMPILE_OPTION_API_VERSION, VKD3D_SHADER_API_VERSION_1_19},
    };
    info.options = options; info.option_count = sizeof options / sizeof options[0];
    vkd3d_shader_code result = {};
    char *messages = nullptr;
    int status = vkd3d_shader_compile(&info, &result, &messages);
    if (messages && errors && SUCCEEDED(nv2a_native_blob(std::strlen(messages) + 1, errors)))
        std::memcpy((*errors)->GetBufferPointer(), messages, std::strlen(messages) + 1);
    vkd3d_shader_free_messages(messages);
    HRESULT hr = status < 0 ? E_FAIL : nv2a_native_blob(result.size, code);
    if (SUCCEEDED(hr)) std::memcpy((*code)->GetBufferPointer(), result.code, result.size);
    vkd3d_shader_free_shader_code(&result);
    return hr;
}
