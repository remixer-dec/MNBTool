#include "gpu_resource_leak_fixes.h"

#include <cstddef>
#include <cstdint>

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <android/log.h>

#include "modframework/policy.h"
#include "modframework/runtime.h"

// Based on leakman's VBO/RBO fixes. The original mod patched ARM entry points
// directly; this port uses the launcher's ShadowHook UNIQUE path and delegates
// the unchanged work to the game's original functions through trampolines.
namespace builtin::gpu_resource_leak_fixes {
namespace {

constexpr char kId[] = "builtin.gpu-resource-leak-fixes";
constexpr char kVersion[] = "1.0.1";

constexpr std::uintptr_t kFontRestoreOffset = 0x000CC77C;
constexpr std::uintptr_t kTextureDeleteOffset = 0x00212CB4;

constexpr std::size_t kFontVboOffset = 4;
constexpr std::size_t kTextureRestoredOffset = 160;
constexpr std::size_t kTextureTypeOffset = 168;
constexpr std::size_t kTargetDepthRboOffset = 224;
constexpr std::uint32_t kRenderTargetTextureType = 1;

static_assert(sizeof(void*) == sizeof(std::uint32_t),
              "the GPU resource fixes support the ARM32 game ABI only");

using FontRestore = int (*)(void* font);
using TextureDelete = int (*)(void* texture);

struct FontState {
    void* font = nullptr;
    EGLContext context = EGL_NO_CONTEXT;
    GLuint vbo = 0;
};

// The game has one global font object. A few fixed slots preserve safe behavior
// if another object reaches the same routine without allocating in the hook.
FontState g_font_states[4];
void* g_original_font_restore = nullptr;
void* g_original_texture_delete = nullptr;

FontState* state_for_font(void* font) {
    FontState* empty = nullptr;
    for (FontState& state : g_font_states) {
        if (state.font == font) return &state;
        if (state.font == nullptr && empty == nullptr) empty = &state;
    }
    return empty;
}

int replacement_font_restore(void* font) {
    if (font == nullptr || g_original_font_restore == nullptr) return 0;

    auto* vbo = reinterpret_cast<GLuint*>(
        static_cast<std::uint8_t*>(font) + kFontVboOffset);
    const EGLContext context = eglGetCurrentContext();
    FontState* const state = state_for_font(font);

    // A GLuint can be reused by a new EGL context. Delete only the exact name
    // recorded for this object while its original context is still current.
    if (state != nullptr && context != EGL_NO_CONTEXT && state->context == context &&
        state->vbo != 0 && *vbo == state->vbo) {
        glDeleteBuffers(1, &state->vbo);
        *vbo = 0;
    }

    const int result = reinterpret_cast<FontRestore>(g_original_font_restore)(font);
    if (state != nullptr) {
        state->font = font;
        state->context = context;
        state->vbo = *vbo;
    }
    return result;
}

int replacement_texture_delete(void* texture) {
    if (texture == nullptr || g_original_texture_delete == nullptr) return 0;

    auto* bytes = static_cast<std::uint8_t*>(texture);
    const bool restored = bytes[kTextureRestoredOffset] != 0;
    const std::uint32_t type =
        *reinterpret_cast<const std::uint32_t*>(bytes + kTextureTypeOffset);
    if (restored && type == kRenderTargetTextureType) {
        auto* rbo = reinterpret_cast<GLuint*>(bytes + kTargetDepthRboOffset);
        if (*rbo != 0) {
            glDeleteRenderbuffers(1, rbo);
            *rbo = 0;
        }
    }

    return reinterpret_cast<TextureDelete>(g_original_texture_delete)(texture);
}

bool prepare() {
    return true;
}

bool activate() {
    modframework::Runtime& runtime = modframework::Runtime::instance();
    if (!runtime.hook_built_in_function(
            kId, modframework::kGameLibrary, kFontRestoreOffset,
            reinterpret_cast<void*>(&replacement_font_restore),
            &g_original_font_restore)) {
        return false;
    }
    if (!runtime.hook_built_in_function(
            kId, modframework::kGameLibrary, kTextureDeleteOffset,
            reinterpret_cast<void*>(&replacement_texture_delete),
            &g_original_texture_delete)) {
        return false;
    }
    const int active_hook_count =
        (g_original_font_restore != nullptr ? 1 : 0) +
        (g_original_texture_delete != nullptr ? 1 : 0);
    __android_log_print(ANDROID_LOG_INFO, "GpuResourceFixes",
                        "activated %d of 2 resource fixes", active_hook_count);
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

}  // namespace builtin::gpu_resource_leak_fixes
