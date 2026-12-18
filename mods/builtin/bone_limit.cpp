#include "bone_limit.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <regex>
#include <string>
#include <unordered_map>

#include <GLES2/gl2.h>
#include <android/log.h>

#include "modframework/policy.h"
#include "modframework/runtime.h"

// PC allows 32 bones per mesh; the port cut that to 28 (its skinning shaders
// declare matWorldArray[28]) and rglMesh::read exits the game on more
// ("Too many bones in mesh %s", cmp 0x1d at 0x1dd938). Modules ship horses
// and reins with 29. Every place the count is used, raised to 32:
//  - rglMesh::read's guard: 33 and up still exit, as on PC;
//  - rglSkeleton::deform_mesh_Imp allocates the mesh palette as 0x700 bytes
//    (28 matrices, 0x20a4c8) and fills mesh+0x2d4 of them: 0x800;
//  - rglRender_rec_copy_data::prepare_from_mesh copies count * 64 bytes into
//    the render record's inline palette (rec+0x118, 28 matrices; the record's
//    fields from +0x820 follow) and points rec+0x114 at it; the uniform upload
//    (process_render_record_main 0x1f0528) reads rec+0x114/+0x110. Past 28 the
//    copy goes to a palette kept per record instead (records are pooled and
//    reused, so their palettes are too; past kMaximumPalettes such a mesh
//    draws with its first 28 bones);
//  - vertex shaders' matWorldArray[28] becomes [32] where the vertex uniform
//    budget surely has room (GL_MAX_VERTEX_UNIFORM_VECTORS >= 256, every ES 3
//    device; the skinning shaders then need about 170); elsewhere the bones
//    past 28 of such a mesh draw wrong, where the game used to exit.
//
// The same load_glsl_from_file link (Third-party Module Support's one shader
// text link) also fogs the sky. Native's skyboxes all use skybox_shader_new;
// modules (AWOIAF's clear, sunset and night skies) still use skybox_shader,
// whose fs_skybox lost PC's fixed-function fog in the port: vs_skybox computes
// Fog, nothing reads it. With a module's dense fog the terrain fades into the
// fog colour against an unfogged sky, a hard wall at the horizon. fs_skybox
// mixes the fog in as fs_skybox_new does (decode, mix, square root: the form
// Gamma Restore's pc-fog rewrite reads); Native never draws it.
//
// It also covers a shader file techniques.xml names but the patch folder
// lacks: load_glsl_from_file returns null and the effect constructor
// (0x1e2e2c, 0x1e2e6c) hands it to glShaderSource unchecked, a driver crash on
// ARMv7 and a fatal SR_WINDOW_RANGE trap on ARM64. An empty source fails to
// compile instead, so only that technique stays undrawn; the file is logged.
namespace builtin::bone_limit {
namespace {

constexpr char kLogTag[] = "ThirdPartyModules";
constexpr std::uintptr_t kMeshGuardOffset = 0x001DD938;
constexpr std::uint32_t kMeshGuard[] = {0xE351001D};       // cmp r1, #0x1d
constexpr std::uint32_t kMeshGuard32[] = {0xE3510021};     // cmp r1, #0x21
constexpr std::uintptr_t kDeformPaletteOffset = 0x0020A4C8;
constexpr std::uint32_t kDeformPalette[] = {0xE3A00C07};   // mov r0, #0x700
constexpr std::uint32_t kDeformPalette32[] = {0xE3A00B02}; // mov r0, #0x800
constexpr std::uintptr_t kRecordPaletteOffset = 0x001F1B84;
constexpr std::uint32_t kRecordPalette[] = {
    0xE2846F46,  // add r6, r4, #0x118
    0xE1A02300,  // lsl r2, r0, #6
    0xE1A00006,  // mov r0, r6
    0xEBF97FEB,  // bl memcpy
    0xE5846114,  // str r6, [r4, #0x114]
};
constexpr std::uintptr_t kLoadGlslOffset = 0x001E3014;  // rglOpenGL_effect::load_glsl_from_file

constexpr std::size_t kMeshPalette = 0x2D0;      // float[4][4]*
constexpr std::size_t kMeshBones = 0x2D4;
constexpr std::size_t kRecordBones = 0x110;
constexpr std::size_t kRecordPalettePointer = 0x114;
constexpr std::size_t kRecordInlinePalette = 0x118;
constexpr std::int32_t kInlineBones = 28;
constexpr std::int32_t kMaximumBones = 32;
constexpr std::size_t kMatrixBytes = 64;
// 2 KiB each; pooled records repeat their addresses, so this is never reached in practice.
constexpr std::size_t kMaximumPalettes = 4096;
constexpr GLint kUniformVectorsFor32 = 256;
constexpr char kStockArray[] = "matWorldArray[28]";
constexpr char kWideArray[] = "matWorldArray[32]";
constexpr char kSkyboxFragment[] = "fs_skybox.glsl";
constexpr char kSkyFogDeclarations[] = "uniform vec4 vFogColor;\nvarying float Fog;\n";
constexpr char kSkyFog[] =
    "lowp vec4 mb_sky = $1;\n"
    "  mb_sky.xyz = (mb_sky.xyz * mb_sky.xyz);\n"
    "  mb_sky.xyz = mix (vFogColor.xyz, mb_sky.xyz, Fog);\n"
    "  mb_sky.xyz = sqrt(mb_sky.xyz);\n"
    "  gl_FragColor = mb_sky;";

using LoadGlsl = char* (*)(void* effect, const char* path);

struct Palette {
    std::uint8_t matrices[kMaximumBones * kMatrixBytes];
};

const char* g_owner = nullptr;
void* g_original_load_glsl = nullptr;
std::mutex g_palettes_mutex;
std::unordered_map<const void*, std::unique_ptr<Palette>> g_palettes;  // by render record
GLint g_uniform_vectors = -1;

// Called from prepare_from_mesh in place of its palette copy (r0 = record, r1 = mesh).
void copy_bone_palette(std::uint8_t* record, const std::uint8_t* mesh) {
    const std::int32_t bones = *reinterpret_cast<const std::int32_t*>(mesh + kMeshBones);
    const void* const source = *reinterpret_cast<void* const*>(mesh + kMeshPalette);
    std::uint8_t* destination = record + kRecordInlinePalette;
    std::int32_t copied = bones < kMaximumBones ? bones : kMaximumBones;
    if (bones > kInlineBones) {
        std::lock_guard<std::mutex> lock(g_palettes_mutex);
        const auto found = g_palettes.find(record);
        if (found != g_palettes.end()) {
            destination = found->second->matrices;
        } else if (g_palettes.size() < kMaximumPalettes) {
            destination = g_palettes.emplace(record, std::unique_ptr<Palette>(new Palette)).first->second->matrices;
        } else {
            copied = kInlineBones;  // the uniform upload count (rec+0x110) follows
            *reinterpret_cast<std::int32_t*>(record + kRecordBones) = kInlineBones;
        }
    }
    if (copied > 0) std::memcpy(destination, source, static_cast<std::size_t>(copied) * kMatrixBytes);
    *reinterpret_cast<std::uint8_t**>(record + kRecordPalettePointer) = destination;
}

// fs_skybox with the fog mixed in, or "" when it already reads Fog or has no
// single colour write.
std::string fog_sky(const char* text) {
    static const std::regex kWrite(R"(gl_FragColor\s*=\s*([^;]+);)");
    const std::string source = text;
    const std::size_t main = source.find("void main");
    if (source.find("Fog") != std::string::npos || main == std::string::npos) return {};
    std::smatch write;
    if (!std::regex_search(source, write, kWrite) || std::regex_search(write.suffix().first, source.cend(), kWrite)) {
        return {};
    }
    return source.substr(0, main) + kSkyFogDeclarations +
           std::regex_replace(source.substr(main), kWrite, kSkyFog);
}

char* replacement_load_glsl(void* effect, const char* path) {
    char* const text = reinterpret_cast<LoadGlsl>(g_original_load_glsl)(effect, path);
    if (text == nullptr) {
        modframework::log_built_in(g_owner, ANDROID_LOG_ERROR, "shader file missing, its technique will not draw: %s",
                                   path != nullptr ? path : "(null)");
        // The game frees the text with delete[], whose operator new[] is malloc.
        return static_cast<char*>(std::calloc(1, 1));
    }
    const char* const slash = path != nullptr ? std::strrchr(path, '/') : nullptr;
    if (path != nullptr && std::strcmp(slash != nullptr ? slash + 1 : path, kSkyboxFragment) == 0) {
        const std::string fogged = fog_sky(text);
        if (fogged.empty()) return text;
        char* const result = static_cast<char*>(std::malloc(fogged.size() + 1));
        if (result == nullptr) return text;
        std::memcpy(result, fogged.c_str(), fogged.size() + 1);
        // The game frees the text with delete[], whose operator new[] is malloc.
        std::free(text);
        return result;
    }
    char* const array = std::strstr(text, kStockArray);
    if (array == nullptr) return text;
    if (g_uniform_vectors < 0) {
        GLint vectors = 0;
        glGetIntegerv(GL_MAX_VERTEX_UNIFORM_VECTORS, &vectors);
        if (vectors <= 0) return text;  // no answer (no context): asked again for the next shader
        g_uniform_vectors = vectors;
        if (vectors < kUniformVectorsFor32) {
            __android_log_print(ANDROID_LOG_WARN, kLogTag,
                                "%d vertex uniform vectors: skinning stays at 28 bones", vectors);
        }
    }
    // Same length: the 28 becomes 32 in place.
    if (g_uniform_vectors >= kUniformVectorsFor32) std::memcpy(array, kWideArray, sizeof(kWideArray) - 1);
    return text;
}

}  // namespace

bool install(const char* owner_id) {
    static_assert(sizeof(void*) == 4, "call-site patch requires ARMv7");
    g_owner = owner_id;
    modframework::Runtime& runtime = modframework::Runtime::instance();
    // ARM -> C call in place of the copy: LR skips the embedded address and
    // resumes at 0x1f1b98 (b 0x1f1ba4), as the original sequence did.
    const std::uint32_t record_palette[] = {
        0xE1A00004,  // mov r0, r4 (record)
        0xE1A01005,  // mov r1, r5 (mesh)
        0xE28FE004,  // add lr, pc, #4
        0xE51FF004,  // ldr pc, [pc, #-4]
        static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&copy_bone_palette)),
    };
    static_assert(sizeof(record_palette) == sizeof(kRecordPalette), "patch must end where the copy ended");
    bool applied = false;
    return runtime.patch_built_in_bytes(owner_id, modframework::kGameLibrary, kRecordPaletteOffset, kRecordPalette,
                                        record_palette, sizeof(record_palette), &applied) &&
           runtime.patch_built_in_bytes(owner_id, modframework::kGameLibrary, kDeformPaletteOffset, kDeformPalette,
                                        kDeformPalette32, sizeof(kDeformPalette32), &applied) &&
           runtime.hook_built_in_function(owner_id, modframework::kGameLibrary, kLoadGlslOffset,
                                          reinterpret_cast<void*>(&replacement_load_glsl), &g_original_load_glsl) &&
           // The guard last: without the rest, more bones must still stop at load.
           runtime.patch_built_in_bytes(owner_id, modframework::kGameLibrary, kMeshGuardOffset, kMeshGuard,
                                        kMeshGuard32, sizeof(kMeshGuard32), &applied);
}

}  // namespace builtin::bone_limit
