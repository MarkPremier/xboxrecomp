/* HLSL to SPIR-V for the Vulkan backend (see the header), with Microsoft's
 * DXC: dxcompiler.dll beside the program (the Windows SDK's build of it has
 * no SPIR-V back end; the release on GitHub does). On Linux it is
 * libdxcompiler.so, called in nv2a_vulkan_dxc_linux.cpp. */
#include "nv2a_vulkan_shader.h"
#include "../nv2a_shader_specialize.h"
#ifdef _WIN32
#include <d3d11shader.h>
#endif
#ifdef _WIN32
#include <wrl/client.h>
#else
#include "../nv2a_gpu_native.h"
#endif
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#include "dxcapi.h"
#else
#include "nv2a_vulkan_dxc_linux.h"
#endif

using Microsoft::WRL::ComPtr;

/* ── SPIR-V ─────────────────────────────────────────────────────────── */

namespace {

enum : uint32_t {
    kMagic = 0x07230203,
    OpName = 5, OpExtension = 10, OpEntryPoint = 15, OpVariable = 59, OpDecorate = 71, OpDecorateId = 332,
    OpDecorateString = 5632, OpMemberDecorateString = 5633,
    DecorationBuiltIn = 11, DecorationLocation = 30, DecorationBinding = 33, DecorationDescriptorSet = 34,
    DecorationUserSemantic = 5635,
    StorageInput = 1, StorageOutput = 3,
    ModelVertex = 0, ModelGeometry = 3, ModelFragment = 4, ModelCompute = 5,
};

std::string literal_string(const uint32_t *words, size_t count)
{
    std::string text;
    for (size_t i = 0; i < count; i++)
        for (int b = 0; b < 4; b++) {
            char c = (char)((words[i] >> (8 * b)) & 0xFF);
            if (!c) return text;
            text += c;
        }
    return text;
}

/* What a module says about itself, by id. */
struct Module {
    uint32_t model = ~0u;
    std::string entry;
    std::unordered_map<uint32_t, std::string> names, semantics;
    std::unordered_map<uint32_t, uint32_t> storage, binding;
    std::unordered_map<uint32_t, size_t> location_word;   /* where a variable's Location operand is */
};

bool parse(const uint32_t *words, size_t count, Module &m)
{
    if (count < 5 || words[0] != kMagic) return false;
    for (size_t at = 5; at < count;) {
        uint32_t length = words[at] >> 16, op = words[at] & 0xFFFF;
        if (!length || at + length > count) return false;
        const uint32_t *w = words + at;
        switch (op) {
        case OpName:
            if (length > 2) m.names[w[1]] = literal_string(w + 2, length - 2);
            break;
        case OpEntryPoint:
            if (length > 3 && m.model == ~0u) { m.model = w[1]; m.entry = literal_string(w + 3, length - 3); }
            break;
        case OpVariable:
            if (length > 3) m.storage[w[2]] = w[3];
            break;
        case OpDecorate:
            if (length > 3 && w[2] == DecorationLocation) m.location_word[w[1]] = at + 3;
            if (length > 3 && w[2] == DecorationBinding) m.binding[w[1]] = w[3];
            break;
        case OpDecorateString:
            if (length > 3 && w[2] == DecorationUserSemantic) m.semantics[w[1]] = literal_string(w + 3, length - 3);
            break;
        }
        at += length;
    }
    return true;
}

/* A stage input or output's location, the same in every shader: by its
 * semantic, as Direct3D matches a vertex shader's outputs to a pixel
 * shader's inputs (DXC numbers them in the order each shader declares them). */
int canonical_location(const std::string &semantic)
{
    std::string name;
    for (char c : semantic) name += (char)toupper((unsigned char)c);
    size_t digits = name.size();
    while (digits && isdigit((unsigned char)name[digits - 1])) digits--;
    int index = digits < name.size() ? std::atoi(name.c_str() + digits) : 0;
    name.resize(digits);
    if (name == "POSITION" && index < 2) return index ? 26 : 0;
    if (name == "NORMAL" && index < 2) return index ? 27 : 1;
    if (name == "COLOR" && index < 2) return 2 + index;
    if (name == "TEXCOORD" && index < 16) return 4 + index;
    if (name == "FOG" && !index) return 20;
    if (name == "BLENDWEIGHT" && !index) return 21;
    if (name == "BLENDINDICES" && !index) return 22;
    if (name == "PSIZE" && !index) return 23;
    if (name == "TANGENT" && !index) return 24;
    if (name == "BINORMAL" && !index) return 25;
    return -1;
}

/* The module's stage inputs and outputs at their semantics' locations, and
 * the decorations of DXC's -fspv-reflect (which a device would have to
 * declare an extension for) taken out. False when a semantic has no place. */
bool finish_module(std::vector<uint32_t> &words, std::string &problem)
{
    Module m;
    if (!parse(words.data(), words.size(), m)) { problem = "not SPIR-V"; return false; }
    bool remap_in = m.model == ModelVertex || m.model == ModelGeometry || m.model == ModelFragment;
    bool remap_out = m.model == ModelVertex || m.model == ModelGeometry;
    for (auto &[id, word] : m.location_word) {
        auto storage = m.storage.find(id);
        if (storage == m.storage.end()) continue;
        bool in = storage->second == StorageInput, out = storage->second == StorageOutput;
        if (!((in && remap_in) || (out && remap_out))) continue;
        auto semantic = m.semantics.find(id);
        if (semantic == m.semantics.end()) { problem = "a stage variable without a semantic"; return false; }
        int location = canonical_location(semantic->second);
        if (location < 0) { problem = "semantic " + semantic->second + " has no location"; return false; }
        words[word] = (uint32_t)location;
    }
    /* Strip what -fspv-reflect added. */
    std::vector<uint32_t> out(words.begin(), words.begin() + 5);
    for (size_t at = 5; at < words.size();) {
        uint32_t length = words[at] >> 16, op = words[at] & 0xFFFF;
        bool drop = op == OpDecorateString || op == OpMemberDecorateString || op == OpDecorateId;
        if (op == OpExtension) {
            std::string name = literal_string(&words[at + 1], length - 1);
            drop = name == "SPV_GOOGLE_hlsl_functionality1" || name == "SPV_GOOGLE_user_type";
        }
        if (!drop) out.insert(out.end(), words.begin() + at, words.begin() + at + length);
        at += length;
    }
    words.swap(out);
    return true;
}

/* ── DXC ────────────────────────────────────────────────────────────── */

#ifdef _WIN32
DxcCreateInstanceProc dxc_create()
{
    static DxcCreateInstanceProc create;
    static std::once_flag once;
    std::call_once(once, [] {
        wchar_t path[MAX_PATH];
        DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
        wchar_t *slash = length && length < MAX_PATH ? wcsrchr(path, L'\\') : nullptr;
        HMODULE module = nullptr;
        if (slash && (size_t)(slash - path) + 20 < MAX_PATH) {
            wcscpy(slash + 1, L"dxcompiler.dll");
            module = LoadLibraryW(path);
        }
        if (!module) module = LoadLibraryW(L"dxcompiler.dll");
        if (module) create = (DxcCreateInstanceProc)GetProcAddress(module, "DxcCreateInstance");
        std::fprintf(stderr, "[VULKAN] shader compiler: %s\n",
                     create ? "dxcompiler.dll" : "dxcompiler.dll not found beside the program");
    });
    return create;
}
#endif

std::wstring wide(const char *text)
{
    std::wstring out;
    if (!text) return out;
    int length = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
    if (length > 1) {
        out.resize(length - 1);
        MultiByteToWideChar(CP_UTF8, 0, text, -1, &out[0], length);
    }
    return out;
}

/* Register shifts by stage, as the header lists them. */
struct Shifts { int b, t, s, u; };
bool stage_shifts(const char *profile, Shifts &shifts, std::wstring &target)
{
    if (!profile || std::strlen(profile) < 2) return false;
    std::string stage(profile, 2);
    if (stage == "vs") shifts = {0, 7, 19, 23};
    else if (stage == "ps") shifts = {3, 7, 19, 23};
    else if (stage == "gs") shifts = {6, 7, 19, 23};
    else if (stage == "cs") shifts = {0, 3, 4, 2};
    else return false;
    target = wide(stage.c_str()) + L"_6_0";
    return true;
}

void set_errors(ID3DBlob **errors, const std::string &text)
{
    if (!errors) return;
    *errors = nullptr;
    if (SUCCEEDED(D3DCreateBlob(text.size() + 1, errors))) std::memcpy((*errors)->GetBufferPointer(), text.c_str(), text.size() + 1);
}

HRESULT compile_words(const void *source, size_t size, const char *name, const D3D_SHADER_MACRO *defines,
                      const char *entry, const char *profile, unsigned flags, std::vector<uint32_t> &words,
                      std::string &errors)
{
#ifdef _WIN32
    DxcCreateInstanceProc create = dxc_create();
    if (!create) { errors = "dxcompiler.dll not found"; return E_FAIL; }
    /* An instance per thread: the renderer compiles on several. */
    thread_local ComPtr<IDxcCompiler3> compiler;
    if (!compiler && FAILED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler)))) {
        errors = "no DXC compiler";
        return E_FAIL;
    }
#endif
    Shifts shifts;
    std::wstring target;
    if (!stage_shifts(profile, shifts, target)) { errors = std::string("profile ") + (profile ? profile : "?"); return E_INVALIDARG; }
    std::vector<std::wstring> args = {L"-spirv", L"-fspv-target-env=vulkan1.1", L"-fvk-use-dx-layout",
                                      L"-fvk-use-dx-position-w", L"-fspv-reflect", L"-HV", L"2018",
                                      L"-fvk-auto-shift-bindings", L"-E", wide(entry), L"-T", target};
    const wchar_t *kinds[] = {L"-fvk-b-shift", L"-fvk-t-shift", L"-fvk-s-shift", L"-fvk-u-shift"};
    const int values[] = {shifts.b, shifts.t, shifts.s, shifts.u};
    for (int i = 0; i < 4; i++) {
        args.push_back(kinds[i]);
        args.push_back(std::to_wstring(values[i]));
        args.push_back(L"0");
    }
    if (flags & D3DCOMPILE_SKIP_OPTIMIZATION) args.push_back(L"-Od");
    else args.push_back(L"-O3");
    if (flags & D3DCOMPILE_PACK_MATRIX_ROW_MAJOR) args.push_back(L"-Zpr");
    if (flags & D3DCOMPILE_IEEE_STRICTNESS) args.push_back(L"-Gis");
    for (const D3D_SHADER_MACRO *macro = defines; macro && macro->Name; macro++) {
        args.push_back(L"-D");
        args.push_back(wide(macro->Name) + L"=" + wide(macro->Definition ? macro->Definition : "1"));
    }
    std::vector<const wchar_t *> pointers;
    for (auto &a : args) pointers.push_back(a.c_str());
    /* SPIR-V has no GetRenderTargetSampleCount: the alpha-to-coverage test
     * (alpha_coverage in nv2a_gpu_shader.h) gets the count from bit 17 of its
     * function word, where the renderer puts it. Done to the text here so
     * Direct3D's source, and the shaders cached from it, stay as they are. */
    std::string edited;
    static const char kSampleCount[] = "GetRenderTargetSampleCount()";
    if (std::search((const char *)source, (const char *)source + size, kSampleCount, kSampleCount + sizeof kSampleCount - 1) !=
            (const char *)source + size) {
        edited.assign((const char *)source, size);
        for (size_t at; (at = edited.find(kSampleCount)) != std::string::npos;)
            edited.replace(at, sizeof kSampleCount - 1, "((function>>17)&31u)");
        source = edited.data();
        size = edited.size();
    }
    if (entry && !std::strcmp(entry, "ps_main") && nv2a_specialize::wanted(defines)) {
        if (edited.empty()) edited.assign((const char *)source, size);
        nv2a_specialize::combiners(edited, defines);
        nv2a_specialize::texture_stages(edited);
        source = edited.data();
        size = edited.size();
    }
#ifdef _WIN32
    DxcBuffer buffer = {source, size, DXC_CP_UTF8};
    ComPtr<IDxcResult> result;
    if (FAILED(compiler->Compile(&buffer, pointers.data(), (UINT32)pointers.size(), nullptr, IID_PPV_ARGS(&result))) ||
            !result) {
        errors = "DXC failed";
        return E_FAIL;
    }
    ComPtr<IDxcBlobUtf8> messages;
    result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&messages), nullptr);
    if (messages && messages->GetStringLength()) errors.assign(messages->GetStringPointer(), messages->GetStringLength());
    HRESULT status = E_FAIL;
    result->GetStatus(&status);
    if (FAILED(status)) return status;
    ComPtr<IDxcBlob> object;
    result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&object), nullptr);
    if (!object || object->GetBufferSize() % 4) { errors += "no SPIR-V out"; return E_FAIL; }
    words.assign((const uint32_t *)object->GetBufferPointer(),
                 (const uint32_t *)object->GetBufferPointer() + object->GetBufferSize() / 4);
#else
    if (!nv2a_dxc_compile(source, size, pointers.data(), (unsigned)pointers.size(), words, errors)) return E_FAIL;
#endif
    std::string problem;
    if (!finish_module(words, problem)) {
        errors += problem;
        static std::atomic<int> reported{0};
        if (reported++ < 20) std::fprintf(stderr, "[VULKAN] shader %s %s: %s\n", name ? name : "?", entry, problem.c_str());
        return E_FAIL;
    }
    return S_OK;
}

}  // namespace

#ifdef _WIN32
bool nv2a_vulkan_compiler_present() { return dxc_create() != nullptr; }
#else
bool nv2a_vulkan_compiler_present() { return nv2a_dxc_present(); }
#endif

HRESULT nv2a_vulkan_compile(const void *source, size_t size, const char *name, const D3D_SHADER_MACRO *defines,
                            const char *entry, const char *profile, unsigned flags, ID3DBlob **code, ID3DBlob **errors)
{
    std::vector<uint32_t> words;
    std::string messages;
    if (code) *code = nullptr;
    HRESULT result = compile_words(source, size, name, defines, entry, profile, flags, words, messages);
    set_errors(errors, messages);
    if (FAILED(result)) return result;
    if (!code) return S_OK;
    if (FAILED(D3DCreateBlob(words.size() * 4, code))) return E_OUTOFMEMORY;
    std::memcpy((*code)->GetBufferPointer(), words.data(), words.size() * 4);
    return S_OK;
}

/* An input layout element's location: its semantic and index as a shader's are. */
int nv2a_spirv_location(const char *semantic, UINT index)
{
    return canonical_location(std::string(semantic ? semantic : "") + std::to_string(index));
}

bool nv2a_vulkan_is_spirv(const void *code, size_t size)
{
    return code && size >= 20 && size % 4 == 0 && *(const uint32_t *)code == kMagic;
}

std::string nv2a_spirv_entry_name(const void *code, size_t size)
{
    Module m;
    if (!nv2a_vulkan_is_spirv(code, size) || !parse((const uint32_t *)code, size / 4, m)) return "main";
    return m.entry.empty() ? "main" : m.entry;
}

/* ── RECOMP_SPIRV_CHECK ─────────────────────────────────────────────── */

#ifdef _WIN32
bool nv2a_vulkan_check_enabled()
{
    static const bool on = [] {
        const char *text = std::getenv("RECOMP_SPIRV_CHECK");
        return text && *text == '1';
    }();
    return on;
}

static const GUID kReflection = {0x8d536ca1, 0x0cca, 0x4956, {0xa8, 0x37, 0x78, 0x69, 0x63, 0x75, 0x55, 0x84}};

void nv2a_vulkan_check(const void *source, size_t size, const char *name, const D3D_SHADER_MACRO *defines,
                       const char *entry, const char *profile, unsigned flags, ID3DBlob *dxbc)
{
    static std::atomic<int> checked{0}, failed{0}, mismatched{0};
    std::vector<uint32_t> words;
    std::string errors;
    HRESULT result = compile_words(source, size, name, defines, entry, profile, flags, words, errors);
    int number = ++checked;
    auto summary = [&] {
        if (number % 25 == 0)
            std::fprintf(stderr, "[SPIRV-CHECK] %d shaders checked: %d failed to compile, %d with bindings unlike Direct3D's\n",
                         number, failed.load(), mismatched.load());
    };
    if (FAILED(result)) {
        if (failed++ < 40) {
            if (errors.size() > 1500) errors.resize(1500);
            std::fprintf(stderr, "[SPIRV-CHECK] %s %s (%s) failed:\n%s\n", name ? name : "?", entry, profile, errors.c_str());
        }
        summary();
        return;
    }
    Module m;
    parse(words.data(), words.size(), m);
    std::unordered_map<std::string, uint32_t> bindings;
    for (auto &[id, b] : m.binding) {
        auto n = m.names.find(id);
        if (n != m.names.end()) bindings[n->second] = b;
    }
    ComPtr<ID3D11ShaderReflection> reflection;
    if (!dxbc || FAILED(D3DReflect(dxbc->GetBufferPointer(), dxbc->GetBufferSize(), kReflection, (void **)reflection.GetAddressOf()))) {
        summary();
        return;
    }
    Shifts shifts;
    std::wstring target;
    stage_shifts(profile, shifts, target);
    D3D11_SHADER_DESC desc = {};
    reflection->GetDesc(&desc);
    std::string differences;
    for (UINT i = 0; i < desc.BoundResources; i++) {
        D3D11_SHADER_INPUT_BIND_DESC bind = {};
        if (FAILED(reflection->GetResourceBindingDesc(i, &bind))) continue;
        int shift = bind.Type == D3D_SIT_CBUFFER ? shifts.b : bind.Type == D3D_SIT_SAMPLER ? shifts.s
                  : (bind.Type == D3D_SIT_TEXTURE || bind.Type == D3D_SIT_STRUCTURED || bind.Type == D3D_SIT_BYTEADDRESS) ? shifts.t
                  : shifts.u;
        uint32_t expected = (uint32_t)(shift + (int)bind.BindPoint);
        auto found = bindings.find(bind.Name);
        char line[256];
        if (found == bindings.end())
            std::snprintf(line, sizeof line, " %s (register %u) absent;", bind.Name, bind.BindPoint);
        else if (found->second != expected)
            std::snprintf(line, sizeof line, " %s register %u -> binding %u, wanted %u;", bind.Name, bind.BindPoint,
                          found->second, expected);
        else continue;
        differences += line;
    }
    if (!differences.empty() && mismatched++ < 40)
        std::fprintf(stderr, "[SPIRV-CHECK] %s %s (%s):%s\n", name ? name : "?", entry, profile, differences.c_str());
    summary();
}
#else   /* it compares with Direct3D's own compiler: Windows only */
bool nv2a_vulkan_check_enabled() { return false; }
void nv2a_vulkan_check(const void *, size_t, const char *, const D3D_SHADER_MACRO *, const char *, const char *,
                       unsigned, ID3DBlob *) {}
#endif
