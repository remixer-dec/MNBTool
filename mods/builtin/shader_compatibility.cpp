#include "shader_compatibility.h"

#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <regex>
#include <string>

#include <GLES2/gl2.h>
#include <android/log.h>
#include <bytehook.h>

#include "modding/hooks.h"
#include "modframework/policy.h"
#include "modframework/runtime.h"
#include "shader_alpha_test.h"

// Game shaders that misbehave on GPUs other than Adreno (SHADER_COMPAT_RESEARCH.md).
// Every game shader is rewritten as the effect hands it to glShaderSource,
// after all load_glsl_from_file rewrites, so their anchors see the stock text,
// and the rules hold for any shader set (custom modules' included):
//
// 1. Light loops. 166 vertex shaders loop over point lights with
//    `for (int j; j < iLightPointCount; j++)`. The counter is never
//    initialised, which is undefined behaviour: a counter that starts negative
//    loops for long and reads outside the four-entry light arrays (low FPS and
//    broken lighting on PowerVR GE8320). The loop starts at 0, runs to the
//    arrays' size and leaves at the count, which also suits GLSL ES 1.00's loop
//    rules (constant bound).
// 2. Vertex precision. Every vertex shader declares `precision mediump float`.
//    Where the driver runs vertex mediump below highp (PowerVR: FP16), vertex
//    positions, skinning and depth lose precision: geometry shakes and
//    vanishes, and surfaces drawn again by another program (ground layers
//    over the terrain, near/far bark copies) z-fight. There, attributes,
//    matrix uniforms and the shader's own maths become highp. Other uniforms
//    and varyings keep their precision: a uniform the fragment shader also
//    declares must have the same one. Matrix uniforms a fragment shader
//    declares (none in the stock set) become highp too, where fragment highp
//    exists. Drivers that already run vertex mediump at highp precision
//    (Adreno) are left as they are.
// 3. Sampler precision. Every shader declares `precision lowp sampler2D;` and
//    `precision lowp samplerCube;`. Drivers that honour lowp return texels at
//    about 8 bits (PowerVR, Mali), which bands HDR/cube lookups and the shadow
//    maps' packed depth. A regex rewrites both to highp as each shader is
//    compiled, in fragment shaders only where fragment highp exists (else they
//    would not compile).
// 4. Texture coordinates. Every vec2 varying (the texture coordinates) is
//    mediump: FP16 in fragment shaders on every mobile GPU, so from 1.0 to
//    2.0 it steps by 1/1024, half a texel of a 512 texture. Atlases mapped
//    there (building_details_* dirt strips at v 1.24..1.55) snap between
//    half-texel rows into stair-stepped blocks. They become highp in vertex
//    shaders, and in fragment shaders where fragment highp exists (varying
//    precisions need not match between the stages).
// 5. Point-light colours. process_render_record_main ranks each draw's
//    lights and uploads the order as iLightIndices; vertex shaders take the
//    positions in that order (vLightPosDir[iLightIndices[k]]), but 97
//    fragment shaders take the colours by slot (vLightDiffuse[k]) and never
//    declare iLightIndices, so a draw whose strongest light is not light 0 is
//    lit with another light's colour (interiors: fire next to candles). The
//    PC set reads vLightDiffuse[iLightIndices[k]]; here a helper selects the
//    slot with constant indices, which GLSL ES 1.00 fragment shaders
//    guarantee. iLightIndices takes the int precision both stock stages set
//    (mediump), so the pair still links.
// 6. Specular power 0. Specular terms are pow(saturate(dot(..)), fMaterialPower).
//    Stock materials store power 1 when they have no specular; older modules'
//    (TLD: half its materials) store 0. pow(0, 0) is undefined: PC drivers
//    return 1, mobile ones NaN, so wherever the bumped normal faces away from
//    the half vector the pixel turns black (speckled, changing with the view).
//    The exponent is kept at 0.001 or more (mediump-safe), which gives PC's
//    result for power 0 and leaves real powers alone.
// 7. Alpha test variants the set lacks (shader_alpha_test.cpp).
//
// The link runs after Flaw Audit Fixes' (registered later): that link frees
// the game's buffer once glShaderSource returns, and this one passes on its
// own copy.
namespace builtin::shader_compatibility {
namespace {

constexpr char kId[] = "builtin.shader-compatibility";
constexpr char kVersion[] = "1.0.1";

// ---- Light loops ---------------------------------------------------------------

constexpr char kLoopStart[] = "for (int ";
constexpr char kLightCount[] = "iLightPointCount";
constexpr const char* kLightArrays[] = {"vLightPosDir[", "vLightDiffuse[", "iLightIndices["};

bool identifier(const std::string& text) {
    if (text.empty()) return false;
    for (const char c : text) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) return false;
    }
    return true;
}

// The smallest size the shader declares for the light arrays, 0 if none.
int light_array_size(const std::string& text) {
    int size = 0;
    for (const char* array : kLightArrays) {
        for (std::size_t at = text.find(array); at != std::string::npos; at = text.find(array, at + 1)) {
            const char* const digits = text.c_str() + at + std::strlen(array);
            char* end = nullptr;
            const long declared = std::strtol(digits, &end, 10);
            if (end == digits || *end != ']' || declared <= 0) continue;
            if (size == 0 || declared < size) size = static_cast<int>(declared);
            break;
        }
    }
    return size;
}

// Returns whether a loop changed.
bool fix_light_loops(std::string* text) {
    const int size = light_array_size(*text);
    bool changed = false;
    for (std::size_t at = text->find(kLoopStart); at != std::string::npos; at = text->find(kLoopStart, at + 1)) {
        const std::size_t name = at + std::strlen(kLoopStart);
        const std::size_t semicolon = text->find(';', name);
        if (semicolon == std::string::npos) break;
        const std::string index = text->substr(name, semicolon - name);
        if (!identifier(index)) continue;  // initialised
        const std::string header = index + "; " + index + " < " + kLightCount + "; " + index + "++) {";
        if (size > 0 && text->compare(name, header.size(), header) == 0) {
            text->replace(name, header.size(),
                          index + " = 0; " + index + " < " + std::to_string(size) + "; " + index + "++) {\n    if (" +
                              index + " >= " + kLightCount + ") break;");
        } else {
            text->insert(semicolon, " = 0");
        }
        changed = true;
    }
    return changed;
}

// ---- Vertex precision ----------------------------------------------------------

// Queried once, on the render thread, which builds the shaders.
bool vertex_mediump_reduced() {
    static const bool reduced = [] {
        GLint range[2] = {};
        GLint medium = 0;
        GLint high = 0;
        glGetShaderPrecisionFormat(GL_VERTEX_SHADER, GL_MEDIUM_FLOAT, range, &medium);
        glGetShaderPrecisionFormat(GL_VERTEX_SHADER, GL_HIGH_FLOAT, range, &high);
        modframework::log_built_in(kId, ANDROID_LOG_INFO, "vertex mediump %d of %d bits: vertex maths %s", medium,
                                   high, medium < high ? "raised to highp" : "left as they are");
        return medium < high;
    }();
    return reduced;
}

bool fragment_highp() {
    static const bool supported = [] {
        GLint range[2] = {};
        GLint precision = 0;
        glGetShaderPrecisionFormat(GL_FRAGMENT_SHADER, GL_HIGH_FLOAT, range, &precision);
        return precision != 0;
    }();
    return supported;
}

bool starts_with(const std::string& text, std::size_t at, const char* prefix) {
    return text.compare(at, std::strlen(prefix), prefix) == 0;
}

bool qualified(const std::string& text, std::size_t at) {
    return starts_with(text, at, "lowp ") || starts_with(text, at, "mediump ") || starts_with(text, at, "highp ");
}

// Start of the first function definition (a line with a parameter list and
// no `;`), or npos.
std::size_t first_function(const std::string& text) {
    for (std::size_t line = 0; line < text.size();) {
        std::size_t end = text.find('\n', line);
        if (end == std::string::npos) end = text.size();
        const std::string row = text.substr(line, end - line);
        if (!row.empty() && row[0] != ' ' && row[0] != '\t' && row[0] != '#' &&
            row.find('(') != std::string::npos && row.find(';') == std::string::npos &&
            row.find('=') == std::string::npos) {
            return line;
        }
        line = end + 1;
    }
    return std::string::npos;
}

// Whether the float default in force at `end` is below highp.
bool reduced_default(const std::string& text, std::size_t end) {
    bool reduced = false;
    for (std::size_t at = text.find("precision "); at < end; at = text.find("precision ", at + 1)) {
        const std::size_t semicolon = text.find(';', at);
        if (semicolon == std::string::npos || text.compare(semicolon - 6, 6, " float") != 0) continue;
        reduced = !starts_with(text, at + std::strlen("precision "), "highp ");
    }
    return reduced;
}

// Qualifies the declarations before the first function: matrix uniforms and,
// in a vertex shader, attributes. Returns where that function now starts.
std::size_t raise_declarations(std::string* text, std::size_t function, bool vertex, bool* changed) {
    for (std::size_t line = 0; line < function;) {
        std::size_t qualifier = std::string::npos;
        if (vertex && starts_with(*text, line, "attribute ")) {
            qualifier = line + std::strlen("attribute ");
        } else if (starts_with(*text, line, "uniform mat")) {
            qualifier = line + std::strlen("uniform ");
        }
        if (qualifier != std::string::npos && !qualified(*text, qualifier)) {
            text->insert(qualifier, "highp ");
            function += std::strlen("highp ");
            *changed = true;
        }
        const std::size_t end = text->find('\n', line);
        if (end == std::string::npos) break;
        line = end + 1;
    }
    return function;
}

// Returns whether the shader changed.
bool raise_vertex_precision(std::string* text) {
    const std::size_t function = first_function(*text);
    if (function == std::string::npos || !reduced_default(*text, function)) return false;
    bool declarations = false;
    text->insert(raise_declarations(text, function, true, &declarations), "precision highp float;\n");
    return true;
}

// ---- Sampler precision ---------------------------------------------------------

// Only the shader's header (before its first function) is searched: the
// precision statements are there, so the regex reads a few hundred bytes per
// shader. Returns whether the shader changed.
bool raise_sampler_precision(std::string* text) {
    static const std::regex kSamplerDefault(R"(precision\s+(?:lowp|mediump)\s+(sampler2D|samplerCube)\s*;)");
    const std::size_t function = first_function(*text);
    const std::size_t header_end = function == std::string::npos ? text->size() : function;
    const std::string header = text->substr(0, header_end);
    const std::string raised = std::regex_replace(header, kSamplerDefault, "precision highp $1;");
    if (raised == header) return false;
    text->replace(0, header_end, raised);
    return true;
}

// Returns whether the shader changed.
bool raise_fragment_matrices(std::string* text) {
    const std::size_t function = first_function(*text);
    bool changed = false;
    if (function != std::string::npos && reduced_default(*text, function)) {
        raise_declarations(text, function, false, &changed);
    }
    return changed;
}

// ---- Texture coordinates and light colours -------------------------------------

// Applies `pattern` to each line that contains `needle` (the shader's other
// lines are not searched). Returns whether a line changed.
bool rewrite_lines(std::string* text, const char* needle, const std::regex& pattern, const char* replacement) {
    bool changed = false;
    for (std::size_t at = text->find(needle); at != std::string::npos;) {
        const std::size_t newline = text->rfind('\n', at);
        const std::size_t start = newline == std::string::npos ? 0 : newline + 1;
        std::size_t end = text->find('\n', at);
        if (end == std::string::npos) end = text->size();
        const std::string line = text->substr(start, end - start);
        const std::string rewritten = std::regex_replace(line, pattern, replacement);
        if (rewritten != line) {
            text->replace(start, line.size(), rewritten);
            end = start + rewritten.size();
            changed = true;
        }
        at = text->find(needle, end);
    }
    return changed;
}

// Returns whether the shader changed.
bool raise_texture_coordinates(std::string* text) {
    static const std::regex kVarying(R"(^(\s*varying\s+)(?:lowp\s+|mediump\s+)?(vec2\s))");
    return rewrite_lines(text, "varying ", kVarying, "$1highp $2");
}

// Returns whether the shader changed.
bool guard_specular_power(std::string* text) {
    static const std::regex kExponent(R"(,\s*fMaterialPower\s*\))");
    return rewrite_lines(text, "fMaterialPower", kExponent, ", max(fMaterialPower, 0.001))");
}

constexpr char kLightColours[] = R"glsl(uniform int iLightIndices[4];
vec4 mbLightDiffuse(int i)
{
  if (i == 1) return vLightDiffuse[1];
  if (i == 2) return vLightDiffuse[2];
  if (i == 3) return vLightDiffuse[3];
  return vLightDiffuse[0];
}
)glsl";

// Fragment shaders only; runs last, since the helper is a function placed
// among the declarations. Returns whether the shader changed.
bool index_light_colours(std::string* text) {
    static const std::regex kSlot(R"(vLightDiffuse\s*\[\s*([0-3])\s*\])");
    static const std::regex kDeclaration(R"(^\s*uniform\s+(?:mediump\s+)?vec4\s+vLightDiffuse\s*\[\s*4\s*\]\s*;)");
    if (text->find("iLightIndices") != std::string::npos ||
        text->find("precision mediump int;") == std::string::npos) {
        return false;
    }
    // The declaration line, before any edit.
    std::size_t declaration = std::string::npos;
    for (std::size_t at = text->find("vLightDiffuse"); at != std::string::npos && declaration == std::string::npos;
         at = text->find("vLightDiffuse", at + 1)) {
        const std::size_t newline = text->rfind('\n', at);
        const std::size_t start = newline == std::string::npos ? 0 : newline + 1;
        const std::size_t end = text->find('\n', at);
        if (end == std::string::npos) break;
        if (std::regex_search(text->substr(start, end - start), kDeclaration)) declaration = end + 1;
    }
    if (declaration == std::string::npos) return false;
    const std::string head = text->substr(0, declaration);
    std::string body = text->substr(declaration);
    if (!rewrite_lines(&body, "vLightDiffuse", kSlot, "mbLightDiffuse(iLightIndices[$1])")) return false;
    *text = head + kLightColours + body;
    return true;
}

// ---- Hook ----------------------------------------------------------------------

void gl_shader_source(GLuint shader, GLsizei count, const GLchar* const* strings, const GLint* lengths);
using ShaderSourceHook = modding::Hook<&gl_shader_source>;

void gl_shader_source(GLuint shader, GLsizei count, const GLchar* const* strings, const GLint* lengths) {
    // The effect passes one terminated string.
    if (count != 1 || strings == nullptr || strings[0] == nullptr || (lengths != nullptr && lengths[0] >= 0)) {
        ShaderSourceHook::previous(shader, count, strings, lengths);
        return;
    }
    std::string text(strings[0]);
    GLint type = 0;
    glGetShaderiv(shader, GL_SHADER_TYPE, &type);
    bool changed = fix_light_loops(&text);
    changed = guard_specular_power(&text) || changed;
    if (type == GL_VERTEX_SHADER || (type == GL_FRAGMENT_SHADER && fragment_highp())) {
        changed = raise_sampler_precision(&text) || changed;
        changed = raise_texture_coordinates(&text) || changed;
    }
    if (type == GL_VERTEX_SHADER && vertex_mediump_reduced()) {
        changed = raise_vertex_precision(&text) || changed;
    } else if (type == GL_FRAGMENT_SHADER && vertex_mediump_reduced() && fragment_highp()) {
        changed = raise_fragment_matrices(&text) || changed;
    }
    if (type == GL_FRAGMENT_SHADER) changed = index_light_colours(&text) || changed;
    if (!changed) {
        ShaderSourceHook::previous(shader, count, strings, lengths);
        return;
    }
    const GLchar* const rewritten = text.c_str();
    ShaderSourceHook::previous(shader, 1, &rewritten, nullptr);
}

// ---- Lifecycle -----------------------------------------------------------------

// Import hooks are registered before the game library loads.
bool prepare() {
    const char* game = modframework::kGameLibrary;
    if (bytehook_get_mode() != BYTEHOOK_MODE_MANUAL || !modframework::import_target_allowed(game, "libGLESv2.so") ||
        !ShaderSourceHook::install(game, "glShaderSource", "libGLESv2.so")) {
        modframework::log_built_in(kId, ANDROID_LOG_WARN, "shader import hook unavailable");
    }
    if (!alpha_test::prepare()) modframework::log_built_in(kId, ANDROID_LOG_WARN, "fopen import hook unavailable");
    return true;
}

bool activate() {
    alpha_test::activate(kId);
    if (!ShaderSourceHook::active()) {
        modframework::log_built_in(kId, ANDROID_LOG_WARN, "shader import hook inactive: shaders left as they are");
        return false;
    }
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

}  // namespace builtin::shader_compatibility
