#pragma once
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

/* Specialized pixel shaders (NV_COMPILED): the register combiners as
 * straight-line HLSL.
 *
 * The renderer's ps_main runs the combiners on `float4 registers[16]`,
 * passing the whole array by value into mapped()/products() for every
 * operand. FXC folds that away. vkd3d copies the array at every call: with
 * the stage loops unrolled it takes minutes per shader, and with them as
 * [loop] the result keeps indexed temporaries that RADV places in scratch
 * memory (~4k instructions, ~85 Mpix/s on a Vega 6).
 *
 * In a specialized shader every combiner word is a compile-time constant
 * (NV_STAGE_WORDS, NV_FINAL0/1, NV_COMBINER_CONTROL), so the combiners are
 * decoded here and emitted on sixteen named registers r0-r15, mirroring
 * mapped(), output_map(), products() and store() in nv2a_gpu_shader.h,
 * including their order (both products of a stage before either store).
 * The texture stages are left as they are. Any marker not found leaves the
 * source untouched.
 *
 * DXC (the Vulkan renderer's compiler) does neither: it keeps the loops, so
 * every specialized shader came out as the whole generic one, some 4000
 * instructions with its register file in memory. It gets the combiners this
 * way and the texture stages' loop written out as well (texture_stages). */
namespace nv2a_specialize {
/* The brace that closes the first one at or after `from`. */
inline size_t closing_brace(const std::string &body, size_t from)
{
    size_t at = body.find('{', from);
    if (at == std::string::npos) return at;
    for (int depth = 0; at < body.size(); at++) {
        if (body[at] == '{') depth++;
        else if (body[at] == '}' && --depth == 0) return at;
    }
    return std::string::npos;
}

template<class Macro> bool macro_value(const Macro *defines, const char *name, uint32_t &out)
{
    for (const Macro *m = defines; m && m->Name; m++)
        if (!std::strcmp(m->Name, name) && m->Definition) {
            out = (uint32_t)std::strtoul(m->Definition, nullptr, 0);
            return true;
        }
    return false;
}

/* Whether DXC is given a specialized shader's combiners and texture stages
 * written out. RECOMP_VULKAN_SPECIALIZE=0 leaves them, for comparing. */
template<class Macro> bool wanted(const Macro *defines)
{
    static const bool on = [] {
        const char *setting = std::getenv("RECOMP_VULKAN_SPECIALIZE");
        return !setting || *setting != '0';
    }();
    uint32_t compiled = 0;
    return on && macro_value(defines, "NV_COMPILED", compiled) && compiled;
}

template<class Macro> bool stage_words(const Macro *defines, uint32_t words[32])
{
    const char *text = nullptr;
    for (const Macro *m = defines; m && m->Name; m++)
        if (!std::strcmp(m->Name, "NV_STAGE_WORDS")) text = m->Definition;
    if (!text) return false;
    for (int stage = 0; stage < 8; stage++) {
        text = std::strstr(text, "uint4(");
        if (!text) return false;
        text += 6;
        for (int component = 0; component < 4; component++) {
            char *end = nullptr;
            words[stage * 4 + component] = (uint32_t)std::strtoul(text, &end, 0);
            if (end == text) return false;
            text = end;
            while (*text == 'u' || *text == 'U' || *text == ' ') text++;
            if (component < 3) {
                if (*text != ',') return false;
                text++;
            }
        }
    }
    return true;
}

inline std::string reg(uint32_t index) { return "r" + std::to_string(index & 15); }

/* mapped(): an input mapping of one register, as a float4 expression. */
inline std::string mapped(uint32_t encoded, bool alpha)
{
    encoded &= 255;
    std::string v = reg(encoded);
    if (encoded & 16) v += ".aaaa";
    else if (alpha) v += ".bbbb";
    switch ((encoded >> 5) & 7) {
    case 0: return "max(" + v + ",0)";
    case 1: return "(1-saturate(" + v + "))";
    case 2: return "(2*max(" + v + ",0)-1)";
    case 3: return "(1-2*max(" + v + ",0))";
    case 4: return "(max(" + v + ",0)-0.5)";
    case 5: return "(0.5-max(" + v + ",0))";
    case 6: return v;
    default: return "(-" + v + ")";
    }
}

/* output_map(): the stage's output scale/bias, then the clamp. */
inline std::string output_map(const std::string &v, uint32_t output)
{
    std::string scaled;
    switch ((output >> 15) & 7) {
    case 1: scaled = "(" + v + "-0.5)"; break;
    case 2: scaled = "(" + v + "*2)"; break;
    case 3: scaled = "((" + v + "-0.5)*2)"; break;
    case 4: scaled = "(" + v + "*4)"; break;
    case 6: scaled = "(" + v + "*0.5)"; break;
    default: scaled = v; break;
    }
    return "clamp(" + scaled + ",-1,1)";
}

/* products(): three temporaries <p>ab, <p>cd, <p>sum. */
inline void products(std::string &out, const std::string &p, uint32_t input, uint32_t output,
              bool alpha, const std::string &select)
{
    out += " float4 " + p + "ab=" + mapped(input >> 24, alpha) + "*" + mapped(input >> 16, alpha) + ";\n";
    out += " float4 " + p + "cd=" + mapped(input >> 8, alpha) + "*" + mapped(input, alpha) + ";\n";
    if (!alpha && (output & 0x2000)) out += " " + p + "ab=dot(" + p + "ab.rgb,float3(1,1,1)).xxxx;\n";
    if (!alpha && (output & 0x1000)) out += " " + p + "cd=dot(" + p + "cd.rgb,float3(1,1,1)).xxxx;\n";
    if (output & 0x4000) out += " float4 " + p + "sum=" + select + "?" + p + "cd:" + p + "ab;\n";
    else out += " float4 " + p + "sum=" + p + "ab+" + p + "cd;\n";
    for (const char *part : {"ab", "cd", "sum"})
        out += " " + p + part + "=" + output_map(p + part, output) + ";\n";
}

/* store(): destinations in product order, so a later product wins. */
inline void store(std::string &out, const std::string &p, uint32_t output, bool alpha)
{
    const uint32_t destinations[3] = {(output >> 4) & 15, output & 15, (output >> 8) & 15};
    const char *parts[3] = {"ab", "cd", "sum"};
    for (int product = 0; product < 3; product++) {
        uint32_t d = destinations[product];
        if (!d) continue;
        if (alpha) out += " " + reg(d) + ".a=" + p + parts[product] + ".x;\n";
        else {
            out += " " + reg(d) + ".rgb=" + p + parts[product] + ".rgb;\n";
            if (product < 2 && (output & (product == 0 ? 0x80000u : 0x40000u)))
                out += " " + reg(d) + ".a=" + p + parts[product] + ".b;\n";
        }
    }
}

template<class Macro> void combiners(std::string &body, const Macro *defines)
{
    static const char zero_loop[] =
        " float4 registers[16]; [unroll]for(uint index=0;index<16;index++)registers[index]=0;";
    static const char combiner_start[] = " registers[12].a=registers[8].a;";
    uint32_t count, control, final0, final1, words[32];
    if (!macro_value(defines, "NV_STAGE_COUNT", count) || !macro_value(defines, "NV_COMBINER_CONTROL", control) ||
        !macro_value(defines, "NV_FINAL0", final0) || !macro_value(defines, "NV_FINAL1", final1) ||
        !stage_words(defines, words))
        return;
    const size_t main_at = body.find("PixelOutput ps_main(");
    if (main_at == std::string::npos) return;
    /* ps_main's closing brace (other functions, e.g. pixel_lighting, may
     * follow it in the source). */
    const size_t end = closing_brace(body, main_at);
    if (end == std::string::npos) return;
    const size_t zero_at = body.find(zero_loop, main_at);
    const size_t start = body.find(combiner_start, main_at);
    if (zero_at == std::string::npos || start == std::string::npos || zero_at > end || start > end || zero_at > start)
        return;
    if (count > 8) count = 8;

    std::string code = " float4 r0=registers[0],r1=registers[1],r2=registers[2],r3=registers[3],"
                       "r4=registers[4],r5=registers[5],r6=registers[6],r7=registers[7],"
                       "r8=registers[8],r9=registers[9],r10=registers[10],r11=registers[11],"
                       "r12=registers[12],r13=registers[13],r14=registers[14],r15=registers[15];\n";
    code += " r12.a=r8.a;\n";
    for (uint32_t stage = 0; stage < count; stage++) {
        const uint32_t *w = words + stage * 4;
        const std::string s = std::to_string(stage);
        code += " r1=factors[" + std::to_string(((control & 0x1000) ? stage : 0) * 2) + "];\n";
        code += " r2=factors[" + std::to_string(((control & 0x10000) ? stage : 0) * 2 + 1) + "];\n";
        const std::string select = "select" + s;
        if (control & 0x100) code += " bool " + select + "=r12.a>=0.5;\n";
        else code += " bool " + select + "=(((uint)(saturate(r12.a)*255))&1)!=0;\n";
        products(code, "c" + s, w[0], w[2], false, select);
        products(code, "a" + s, w[1], w[3], true, select);
        store(code, "c" + s, w[2], false);
        store(code, "a" + s, w[3], true);
    }
    uint32_t option;
    if (macro_value(defines, "NV_LEVEL_SHADOW", option)) code += " r12.rgb*=0.5+0.5*level_shadow(input);\n";
    code += " r1=factors[16];r2=factors[17];\n";
    code += " float4 specular=r5,temporary=r12;\n";
    if (final1 & 0x40) code += " specular=1-specular;\n";
    if (final1 & 0x20) code += " temporary=1-temporary;\n";
    code += " r14=specular+temporary;\n";
    if (final1 & 0x80) code += " r14=saturate(r14);\n";
    code += " r15=" + mapped(final1 >> 24, false) + "*" + mapped(final1 >> 16, false) + ";\n";
    code += " r14.a=0;r15.a=0;\n";
    if (final0 == 0 && final1 == 0) {
        code += std::string(" float4 result=") + (count ? "r12" : "r4") + ";result.a*=hazeCoverage;\n";
    } else {
        code += " float4 aa=" + mapped(final0 >> 24, false) + ";\n";
        code += " float4 result=aa*" + mapped(final0 >> 16, false) + "+(1-aa)*" + mapped(final0 >> 8, false) +
                "+" + mapped(final0, false) + ";\n";
        code += " result.a=" + mapped(final1 >> 8, true) + ".x; result=saturate(result);\n";
        code += " result.a*=hazeCoverage;\n";
    }
    if (macro_value(defines, "NV_WATER", option)) code += " result=water_surface(result,r3,input);\n";
    code += " return finish_pixel(result,input,frontFacing);\n";

    std::string zeros = " float4 registers[16];";
    for (int index = 0; index < 16; index++) zeros += " registers[" + std::to_string(index) + "]=0;";
    body.replace(start, end - start, code);
    body.replace(zero_at, std::strlen(zero_loop), zeros);
}

/* ps_main's loop over the four texture stages as four blocks, `stage` a
 * number in each, so what a stage's program does not use is dropped. */
inline void texture_stages(std::string &body)
{
    static const char loop[] = " [unroll]for(uint stage=0;stage<4;stage++) {";
    const size_t main_at = body.find("PixelOutput ps_main(");
    if (main_at == std::string::npos) return;
    const size_t start = body.find(loop, main_at), end = closing_brace(body, main_at);
    if (start == std::string::npos || end == std::string::npos || start > end) return;
    const size_t open = start + sizeof loop - 2, close = closing_brace(body, open);
    if (close == std::string::npos || close > end) return;
    const std::string block = body.substr(open, close + 1 - open);
    auto word = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; };
    std::string out;
    for (int stage = 0; stage < 4; stage++) {
        out += " ";
        for (size_t at = 0; at < block.size();) {
            const bool match = !block.compare(at, 5, "stage") && (!at || !word(block[at - 1])) &&
                               (at + 5 >= block.size() || !word(block[at + 5]));
            if (match) { out += std::to_string(stage) + "u"; at += 5; }
            else out += block[at++];
        }
        out += "\n";
    }
    body.replace(start, close + 1 - start, out);
}
}  // namespace nv2a_specialize
