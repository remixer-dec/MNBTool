#include "shadow_fixes.h"

#include "shadow_window.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

#include <GLES2/gl2.h>
#include <android/log.h>

#include "modframework/policy.h"
#include "modframework/runtime.h"

// Environment shadows on non-Tegra GPUs, ported from MBWAndroid's shadow fix
// (docs/shadows-investigation.md, PR 15).
// Shadows lost after a failed build are Shadow Restore's (shadow_restore.cpp).
// Two parts:
//
// 1. Shadow maps are colour render targets that rglTexture::restore_Imp
//    allocates through d3dx_create_texture as GL_ALPHA for D3D formats 114,
//    111 and 28. ES2 does not require GL_ALPHA to be colour-renderable; on
//    Adreno/Mali the depth never lands, every pixel reads as shadowed and the
//    scene turns dark. The two `movw r2, #GL_ALPHA` words become GL_RGBA.
//    d3dx_create_texture only serves render targets, never file textures.
// 2. The shadow shaders are rewritten as the engine reads them (the files are
//    untouched), when the GPU has highp fragments. The files PR 15 edited
//    (`*SHDW*` receivers, `renderdepth*` writers, `*shadowmap*`) get highp
//    precision: mediump shadow coordinates cannot tell 2048² texels apart and
//    the 2x2 PCF breaks into square blocks. The depth they exchange is packed
//    into the map's RGB channels (see pack_shadow_depth), and receivers blend
//    their depth tests with a smooth filter (see kSunAmount).
// The map stays the engine's single build of the whole scene; trees are written
// without their clip-z bias and a little lower (shadow_window.cpp).
namespace builtin::shadow_fixes {
namespace {

constexpr char kId[] = "builtin.shadow-fixes";
constexpr char kVersion[] = "1.0.0";
constexpr char kLogTag[] = "ShadowFixes";

// rglGraphics_context::d3dx_create_texture, GL_ALPHA branch: pixel format
// (stored as a stack argument) and internal format (r2).
constexpr std::uintptr_t kPixelFormatWordOffset = 0x00212B40;
constexpr std::uintptr_t kInternalFormatWordOffset = 0x00212B4C;
constexpr std::uint32_t kMovwR2Alpha = 0xE3012906;  // movw r2, #0x1906
constexpr std::uint32_t kMovwR2Rgba = 0xE3012908;   // movw r2, #0x1908

constexpr std::uintptr_t kLoadGlslOffset = 0x001E3014;  // rglOpenGL_effect::load_glsl_from_file

// A member function that ignores `self`: the effect calls it with whatever r0 holds.
using LoadGlsl = char* (*)(void* self, const char* path);

void* g_original_load_glsl = nullptr;

// ---- Shader precision ------------------------------------------------------

bool shadow_shader(const char* path) {
    const char* name = std::strrchr(path, '/');
    name = name != nullptr ? name + 1 : path;
    return std::strstr(name, "SHDW") != nullptr || std::strstr(name, "renderdepth") != nullptr ||
           std::strstr(name, "shadowmap") != nullptr;
}

// Queried on the render thread, where the effect compiles its shaders.
bool fragment_highp_supported() {
    static const bool supported = [] {
        GLint range[2] = {};
        GLint precision = 0;
        glGetShaderPrecisionFormat(GL_FRAGMENT_SHADER, GL_HIGH_FLOAT, range, &precision);
        if (precision == 0) {
            __android_log_print(ANDROID_LOG_INFO, kLogTag,
                                "no highp in fragment shaders: shadow shaders keep their precision");
        }
        return precision != 0;
    }();
    return supported;
}

void replace_all(std::string* text, const std::string& from, const std::string& to) {
    for (std::size_t at = text->find(from); at != std::string::npos; at = text->find(from, at + to.size())) {
        text->replace(at, from.size(), to);
    }
}

void raise_precision(std::string* text) {
    for (const char* type : {"float;", "sampler2D;", "samplerCube;"}) {
        for (const char* qualifier : {"precision lowp ", "precision mediump "}) {
            replace_all(text, std::string(qualifier) + type, std::string("precision highp ") + type);
        }
    }
}

// ---- Packed shadow depth -----------------------------------------------------
//
// The shaders come from the PC build, written for an R32F shadow map with a
// 0.00002 depth bias; here the depth lands in 8 bits, steps of 1/255, so half
// of every lit surface tests as behind itself (acne on every texture). Writers
// spread the depth over the RGB channels (24 bits) and readers decode it, which
// the NEAREST filtering d3dx_create_texture sets keeps exact.
//
// Alpha is always 1. Bark materials (bark, bark_b, bark_c, bark_palm: flag
// 0x100) are alpha-blended, and process_render_record_main sets a record's
// blend mode in shadow passes too. The stock writers output vec4(depth), so a
// trunk's depth was blended with the cleared map by its own value and read as
// lit: trunks cast no shadow, in the PC game as well. Fading trees' leaves
// (flags 0x700 with mesh alpha below 255) blended the same way. At alpha 1 a
// blended write is the plain one.

constexpr char kPackDepth[] =
    "highp vec4 mbPackDepth(highp float depth) {\n"
    "  highp vec3 bytes = fract(vec3(1.0, 255.0, 65025.0) * clamp(depth, 0.0, 0.99999));\n"
    "  return vec4(bytes - bytes.yzz * vec3(1.0 / 255.0, 1.0 / 255.0, 0.0), 1.0);\n"
    "}\n";
constexpr char kShadowTexel[] =
    "highp vec4 mbShadowTexel(sampler2D map, highp vec2 uv) {\n"
    "  return vec4(dot(texture2D(map, uv).xyz, vec3(1.0, 1.0 / 255.0, 1.0 / 65025.0)));\n"
    "}\n";

// Receivers blend a 2x2 block of depth tests by the position inside a texel.
// update_shadow_map fits the environment map once to every caster in the
// scene, so its texels span decimetres and that blend draws fences and
// foliage as squares. Character shadows are a blurred colour mask instead
// (blurred_read_alpha), hence smooth. This replaces the blend with a 3x3
// quadratic B-spline over the texel centres around the lookup: continuous
// across texel borders, edges soft over about 1.5 texels. The shaders' own taps
// are left unused and compile away. Outside the map's cover (mbShadowCover,
// shadow_window.cpp) it is lit without a lookup. Every covered pixel takes all
// nine: a 5-tap probe that answered alone when its taps agreed missed corner
// taps and cut the spline off in visible steps.
constexpr char kSunAmount[] =
    "highp vec3 mbSplineWeights(highp float t) {\n"
    "  return vec3(0.5 * (0.5 - t) * (0.5 - t), 0.75 - t * t, 0.5 * (0.5 + t) * (0.5 + t));\n"
    "}\n"
    "highp float mbShadowRow(sampler2D map, highp vec2 uv, highp float next, highp vec3 w, highp float depth) {\n"
    "  return w.x * step(depth, mbShadowTexel(map, uv - vec2(next, 0.0)).w) +\n"
    "         w.y * step(depth, mbShadowTexel(map, uv).w) +\n"
    "         w.z * step(depth, mbShadowTexel(map, uv + vec2(next, 0.0)).w);\n"
    "}\n"
    "highp float mbSunAmount(sampler2D map, highp vec4 coord, highp float size) {\n"
    "  highp float cover = mbShadowCover(coord.xy);\n"
    "  if (cover <= 0.0) return 1.0;\n"
    "  highp vec2 texel = coord.xy * size - 0.5;\n"
    "  highp vec2 center = floor(texel + 0.5);\n"
    "  highp vec3 wx = mbSplineWeights(texel.x - center.x);\n"
    "  highp vec3 wy = mbSplineWeights(texel.y - center.y);\n"
    "  highp vec2 uv = (center + 0.5) / size;\n"
    "  highp float next = 1.0 / size;\n"
    "  highp float lit = wy.x * mbShadowRow(map, uv - vec2(0.0, next), next, wx, coord.z) +\n"
    "                    wy.y * mbShadowRow(map, uv, next, wx, coord.z) +\n"
    "                    wy.z * mbShadowRow(map, uv + vec2(0.0, next), next, wx, coord.z);\n"
    "  return mix(1.0, lit, cover);\n"
    "}\n";

// After the leading precision statements, where the helpers see highp defaults.
void insert_helpers(std::string* text, const std::string& helpers) {
    std::size_t at = 0;
    for (std::size_t found = text->find("precision "); found != std::string::npos;
         found = text->find("precision ", at)) {
        const std::size_t end = text->find('\n', found);
        if (end == std::string::npos) return;
        at = end + 1;
    }
    text->insert(at, helpers);
}

// `<name> = <call>` keeps the decoded depth: its `lowp vec4 <name>;` becomes highp.
void raise_assigned_variables(std::string* text, const std::string& call) {
    for (std::size_t at = text->find(call); at != std::string::npos; at = text->find(call, at + call.size())) {
        const std::size_t line = text->rfind('\n', at);
        const std::string before = text->substr(line == std::string::npos ? 0 : line + 1,
                                                at - (line == std::string::npos ? 0 : line + 1));
        const std::size_t assign = before.find(" = ");
        if (assign == std::string::npos) continue;
        const std::size_t first = before.find_first_not_of(' ');
        const std::string name = before.substr(first, assign - first);
        replace_all(text, "lowp vec4 " + name + ";", "highp vec4 " + name + ";");
    }
}

// `sun_amount = clamp ((0.15 + mix (<2x2 blend>)), 0.0, 1.0)`: the blend
// becomes an mbSunAmount call. Returns whether it was found.
bool smooth_sun_amount(std::string* text) {
    if (text->find("uniform float fShadowMapSize;") == std::string::npos) return false;
    const std::size_t at = text->find("0.15 + mix (");
    if (at == std::string::npos) return false;
    const std::size_t begin = at + std::strlen("0.15 + ");
    int depth = 0;
    for (std::size_t end = text->find('(', begin); end < text->size(); ++end) {
        if ((*text)[end] == '(') {
            ++depth;
        } else if ((*text)[end] == ')' && --depth == 0) {
            text->replace(begin, end + 1 - begin,
                          "mbSunAmount (shadowmap_texture, ShadowTexCoord, fShadowMapSize)");
            return true;
        }
    }
    return false;
}

// Returns whether anything changed. Writers, readers and the updater that
// merges two maps change together, or the maps would be read wrongly.
bool pack_shadow_depth(std::string* text, const char* path) {
    std::string helpers;
    if (std::strstr(path, "shadowmap_updater") != nullptr &&
        text->find("vec4(min (texture2D (postFX_sampler") != std::string::npos) {
        replace_all(text, "texture2D (postFX_sampler", "mbShadowTexel (postFX_sampler");
        replace_all(text, "vec4(min (", "mbPackDepth(min (");
        raise_assigned_variables(text, "mbPackDepth(");
        helpers = std::string(kPackDepth) + kShadowTexel;
    } else if (text->find("vec4(outDepth)") != std::string::npos) {
        replace_all(text, "vec4(outDepth)", "mbPackDepth(outDepth)");
        raise_assigned_variables(text, "mbPackDepth(");
        helpers = kPackDepth;
    } else if (text->find("texture2D (shadowmap_texture,") != std::string::npos) {
        replace_all(text, "texture2D (shadowmap_texture,", "mbShadowTexel (shadowmap_texture,");
        raise_assigned_variables(text, "mbShadowTexel (");
        helpers = kShadowTexel;
        // The cheaper tiers (quick plant shadows, shadow map 1 or 2) keep the engine's 2x2 blend.
        if (!builtin::shadow_window::plain_receivers() && smooth_sun_amount(text)) {
            helpers += builtin::shadow_window::kCoverGlsl;
            helpers += kSunAmount;
        }
    }
    if (helpers.empty()) return false;
    insert_helpers(text, helpers);
    return true;
}

char* replacement_load_glsl(void* self, const char* path) {
    if (g_original_load_glsl == nullptr) return nullptr;
    char* const source = reinterpret_cast<LoadGlsl>(g_original_load_glsl)(self, path);
    if (source == nullptr || path == nullptr || !shadow_shader(path) || !fragment_highp_supported()) {
        return source;
    }
    std::string text(source);
    raise_precision(&text);
    pack_shadow_depth(&text, path);
    if (std::strstr(path, "vs_renderdepth_biased") != nullptr) builtin::shadow_window::rewrite_tree_writer(&text);
    // The effect only hands the buffer to glShaderSource (Flaw Audit Fixes frees
    // it there), so the rewrite replaces it outright.
    char* const rewritten = new char[text.size() + 1];
    std::memcpy(rewritten, text.c_str(), text.size() + 1);
    delete[] source;
    return rewritten;
}

// ---- Lifecycle ---------------------------------------------------------------

bool prepare() {
    return true;
}

bool activate() {
    modframework::Runtime& runtime = modframework::Runtime::instance();
    builtin::shadow_window::track_config(kId);
    int rgba_words = 0;
    for (const std::uintptr_t offset : {kPixelFormatWordOffset, kInternalFormatWordOffset}) {
        bool applied = false;
        if (!runtime.patch_built_in_bytes(kId, modframework::kGameLibrary, offset, &kMovwR2Alpha,
                                          &kMovwR2Rgba, sizeof(kMovwR2Rgba), &applied)) {
            return false;
        }
        if (applied) ++rgba_words;
    }

    if (!runtime.hook_built_in_function(kId, modframework::kGameLibrary, kLoadGlslOffset,
                                        reinterpret_cast<void*>(&replacement_load_glsl),
                                        &g_original_load_glsl)) {
        return false;
    }

    __android_log_print(ANDROID_LOG_INFO, kLogTag, "rgba-shadow-map=%d highp-shaders=%d",
                        rgba_words == 2 ? 1 : 0, g_original_load_glsl != nullptr ? 1 : 0);
    return true;
}

}  // namespace

bool register_with_framework() {
    return modframework::Runtime::instance().register_built_in({
        kId,
        kVersion,
        prepare,
        activate,
    });
}

}  // namespace builtin::shadow_fixes
