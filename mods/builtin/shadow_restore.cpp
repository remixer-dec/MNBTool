#include "shadow_restore.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <android/log.h>
#include <bytehook.h>
#include <pthread.h>
#include <unistd.h>

#include "modding/hooks.h"
#include "modframework/policy.h"
#include "modframework/runtime.h"

// Shadow Restore: keeps environment shadows (and the sunlight they gate) from
// going missing, independent of how shadows are drawn (stock, Shadow Fixes or
// Depth Texture Shadows). Each section describes one way the map is lost.
//
// ---- Random video memory refresh ------------------------------------------------
//
// Tactical_window::activate (every return to the battle view: after a dialog, a
// menu, the inventory) rolls vc_rand() and with a 5% chance calls
// refresh_video_memory (0x2c04e0-0x2c0528; the PC build does the same, where it
// is D3D9's InvalidateDeviceObjects + RestoreDeviceObjects). On Android,
// refresh_video_memory_Imp (0x252690) deletes and re-creates every render
// target and resets the renderer's GL state caches. Device logs showed shadows
// breaking right after it every time: the map's texture was deleted and
// re-created under the same GL name, Mission::tick rebuilt the map (it compares
// renderer+0xaf58, bumped by the refresh, with the map texture's +0xe8), the
// rebuild reported success, and the scene's shadows stayed wrong until the
// next scene. The refresh does nothing useful under a GL driver, so the call is
// skipped (NOP at 0x2c0528). Restores after an app switch are a separate path.
//
// ---- Stock shadow render target --------------------------------------------------
//
// d3dx_create_texture (0x212aec) makes R32F, R16F and A8 render targets
// GL_ALPHA, which OpenGL ES 2 cannot draw into: every shadow pass fails with
// GL_INVALID_FRAMEBUFFER_OPERATION and the map is never drawn (shadows broken
// from the first scene). Shadow Fixes patches those words to GL_RGBA; Depth
// Texture Shadows turns the targets into depth textures in an ES 3 context.
// With neither, an empty GL_ALPHA texture (only d3dx_create_texture makes
// those; the game never calls glTexSubImage2D) becomes RGBA8 in an ES 2
// context. ES 3 contexts are left to Depth Texture Shadows, the only mod that
// asks for one.
//
// ---- Character silhouettes drawn as boxes ---------------------------------------
//
// A character's shadow quad samples the alpha of its own 256x256 silhouette
// target (rglStrategic_entity::build_shadow_texture 0x1d7d80), which
// rglTexture::restore creates through d3dx_create_texture with no pixels. The
// silhouette is drawn later by its own render context, and that draw can be
// skipped: rglRenderer::render_all draws at most 63 contexts a frame
// (0x1ec778) and drops the rest, and characters away from the camera redraw
// only every second or so. Until then the target holds whatever its memory
// held. Adreno hands out zeroed memory, so such a character just has no
// silhouette; Mali reuses freed GPU memory (often opaque texels), and the quad
// turns into a dark box over the ground faces around the character. Empty
// targets up to 256x256 are therefore created transparent.
//
// ---- Give-up after failed render targets (leakman, MBWAndroid PR 20) ----------
//
// When rglShadowmap::build_shadows_HLSL cannot restore the shadow map's render
// targets it lowers rgl_config's current quality (+0x10c) and retries. Below
// quality 0 it gives up: clears rgl_config.enable_environment_shadows (the
// store at 0x25B208), returns the targets and zeroes the map's material and
// depth surface. Nothing sets the flag again, so every later scene has no
// environment shadows until a restart.
//
// The flag is set again right after the next rglShadowmap::init (scene setup),
// which also resets the current quality to the configured one (0xE5FF0), so
// that scene's build tries the full size again. Unlike PR 20:
// - the flag comes back only when the builder cleared it, so a player's own
//   choice in the options stays;
// - the failed scene keeps it off: with the flag on and no map, render_rc_hlsl
//   still draws receivers with shadows (0x1EE6F0) but binds no shadow texture.
//
// ---- Passes skipped after a long scene load -----------------------------------
//
// rglShadowmap::build_shadows_static (0xe6014, game thread) queues the build for
// the render thread (build_shadows_static_Imp 0x25a7b0), which draws the map in
// four rglRenderer::render_all passes. Each pass needs the render lock
// (directx_buffer_cs) and gives up after about 2 s of 1 ms trylocks
// (0x1ec6c0-0x1ec704), silently: it still returns 1 and the pass is not drawn.
// The game thread holds that lock for its whole frame and hands it over only
// inside wait_directx_operations (0xcaf90) while it waits for the build, and
// that wait gives up too: after 5.1 s it returns once only its end marker is
// queued (the build has been picked up and may still be running), after 10 s in
// any case. A scene load that queues more than about 5 s of render work before
// the build (texture loads and transcodes) therefore takes the lock back
// mid-build; the remaining passes time out and the scene keeps a map that was
// never drawn. build_shadows_HLSL also raises the scene's LOD distance scale
// (scene+0x348, rglEntity::calculate_current_lod_quality) to 1e6 for the build
// and restores it only when the passes ran; its exits after failed target
// restores (0x25b2dc, 0x25b2ec) leave the scale there.
//
// The render thread takes the render lock for the whole build, waiting for the
// game thread's frame to end when needed, so the passes' own trylocks succeed
// at once. Only the mutex is taken, not the engine's lock count, which
// wait_directx_operations reads to decide whether the game thread holds a level
// it can hand over. The render thread already holds directx_cs here, so the
// engine's lock order (directx_cs, then directx_buffer_cs) is kept. After
// kBuildLockWait the build runs as before. The LOD scale read before the build
// is put back after it.
//
// ---- Map left undrawn ------------------------------------------------------------
//
// Every build starts with rglRender_context::reset_rc on the map's own context
// (0x25b01c), which clears the map's render target pointer (shadowmap+0x30) and
// depth surface (+0x38); only a build that reaches its draw passes sets them
// again (0x25b2f0). A build that stops before that leaves the pointer NULL
// while environment shadows stay on: no render target from the pool
// (setup_material 0x25b768, get_free_render_target_material returns NULL, e.g.
// under GPU memory pressure) or targets that fail to restore (0x25b2dc,
// 0x25b2ec). render_rc_hlsl then still draws receivers with shadows (0x1ee6f0)
// but skips binding the map (0x1ef208), so they sample whatever texture that
// unit last held: random darkness (no sunlight) or no shadows.
//
// Such a build is retried once. If the map is still not drawn, environment
// shadows go off until the next scene (receivers draw lit, without shadows),
// as after the give-up above. On exit, Application::FinalCleanup (0x259078)
// saves rgl_config.txt; the player's setting is put back first, so neither
// temporary off is saved. Only builds that went wrong or had to wait are logged.
namespace builtin::shadow_restore {
namespace {

constexpr char kId[] = "builtin.shadow-restore";
constexpr char kVersion[] = "1.0.2";
constexpr char kLogTag[] = "ShadowRestore";

constexpr std::uintptr_t kBuildShadowsOffset = 0x0025B004;    // rglShadowmap::build_shadows_HLSL
constexpr std::uintptr_t kShadowmapInitOffset = 0x000E5EE4;   // rglShadowmap::init
constexpr std::uintptr_t kBuildStaticImpOffset = 0x0025A7B0;  // rglShadowmap::build_shadows_static_Imp
constexpr std::uintptr_t kFinalCleanupOffset = 0x00259078;    // Application::FinalCleanup
constexpr std::uintptr_t kEnvironmentShadowsOffset = 0x00451104 + 0x2C;  // rgl_config
constexpr std::uintptr_t kRenderLockOffset = 0x027859CC + 4;  // directx_buffer_cs: {int count; mutex}
constexpr std::uintptr_t kRandomRefreshOffset = 0x002C0528;   // Tactical_window::activate: blmi refresh
constexpr std::uint8_t kRandomRefreshCall[] = {0xFE, 0x47, 0xFE, 0x4B};  // blmi 0x252528
constexpr std::uint8_t kNop[] = {0x00, 0xF0, 0x20, 0xE3};
constexpr std::size_t kShadowmapScene = 0x2B8;
constexpr std::size_t kShadowmapTexture = 0x30;  // set by a build that drew
constexpr std::size_t kSceneLodScale = 0x348;
constexpr std::size_t kTextureRestored = 0xA0;   // u8
constexpr auto kBuildLockWait = std::chrono::seconds(20);
constexpr auto kPassGiveUp = std::chrono::seconds(2);  // render_all's own trylock budget
constexpr unsigned kLoggedProblems = 16;

using BuildShadows = int (*)(void* shadowmap);
using ShadowmapInit = void (*)(void* shadowmap, void* scene);
using BuildStatic = void (*)(void* shadowmap);
using FinalCleanup = int (*)(void* application);

void* g_original_build_shadows = nullptr;
void* g_original_init = nullptr;
void* g_original_build_static = nullptr;
void* g_original_final_cleanup = nullptr;
volatile std::int32_t* g_environment_shadows = nullptr;
void* g_render_lock = nullptr;  // the game's four-byte pthread_mutex_t
#if defined(MF_TRANSLATED_ARM64)
// The translated game's mutexes are guest objects that host pthread calls never
// take: go through its own imports (source PLT entries), as Flaw Audit does.
using GameMutexOperation = int (*)(void*);
GameMutexOperation g_trylock_mutex = nullptr;
GameMutexOperation g_unlock_mutex = nullptr;
constexpr std::uintptr_t kMutexTrylockImport = 0x000516A0;
constexpr std::uintptr_t kMutexUnlockImport = 0x000512F8;
bool try_render_lock() { return g_trylock_mutex(g_render_lock) == 0; }
void render_unlock() { g_unlock_mutex(g_render_lock); }
#else
bool try_render_lock() { return pthread_mutex_trylock(static_cast<pthread_mutex_t*>(g_render_lock)) == 0; }
void render_unlock() { pthread_mutex_unlock(static_cast<pthread_mutex_t*>(g_render_lock)); }
#endif
std::atomic<bool> g_disabled_by_builder{false};
std::atomic<bool> g_logged_rgba{false};
// Transparent pixels for one empty render target. Module memory (.bss), so
// the game can read it on ARM64 too.
constexpr GLsizei kTransparentTargetSize = 256;
std::uint8_t g_transparent[kTransparentTargetSize * kTransparentTargetSize * 4]{};
unsigned g_problems = 0;  // render thread
int g_build_result = -1;  // build_shadows_HLSL's return in the current build

template <typename T>
T field(const void* base, std::size_t offset) {
    T value{};
    std::memcpy(&value, static_cast<const std::uint8_t*>(base) + offset, sizeof(value));
    return value;
}

std::uint8_t* shadowmap_scene(void* shadowmap) {
    return field<std::uint8_t*>(shadowmap, kShadowmapScene);
}

// The map has a render target that a build drew into.
bool map_drawn(void* shadowmap) {
    const auto* const texture = field<const std::uint8_t*>(shadowmap, kShadowmapTexture);
    return field<void*>(shadowmap, 0) != nullptr && texture != nullptr &&
           field<std::uint8_t>(texture, kTextureRestored) != 0;
}

// ---- Stock shadow render target -------------------------------------------------

bool es2_context() {
    EGLint version = 0;
    const EGLContext context = eglGetCurrentContext();
    return context != EGL_NO_CONTEXT &&
           eglQueryContext(eglGetCurrentDisplay(), context, EGL_CONTEXT_CLIENT_VERSION, &version) == EGL_TRUE &&
           version < 3;
}

void gl_tex_image_2d(GLenum target, GLint level, GLint internal_format, GLsizei width, GLsizei height,
                     GLint border, GLenum format, GLenum type, const void* pixels);
using TexImage2DHook = modding::Hook<&gl_tex_image_2d>;

void gl_tex_image_2d(GLenum target, GLint level, GLint internal_format, GLsizei width, GLsizei height,
                     GLint border, GLenum format, GLenum type, const void* pixels) {
    if (internal_format == GL_ALPHA && format == GL_ALPHA && pixels == nullptr && es2_context()) {
        internal_format = GL_RGBA;
        format = GL_RGBA;
        if (!g_logged_rgba.exchange(true)) {
            __android_log_print(ANDROID_LOG_INFO, kLogTag, "GL_ALPHA render targets made RGBA8 (%dx%d first)",
                                width, height);
        }
    }
    // An alpha target left here is Depth Texture Shadows' to convert, which it
    // does only while it has no pixels; it fills them in itself.
    if (pixels == nullptr && format == GL_RGBA) pixels = empty_target_pixels(width, height, format, type);
    TexImage2DHook::previous(target, level, internal_format, width, height, border, format, type, pixels);
}

// ---- Builds ---------------------------------------------------------------------

// Render thread, holding directx_cs (directx_thread).
void replacement_build_static(void* shadowmap) {
    using std::chrono::duration_cast;
    using std::chrono::milliseconds;
    using std::chrono::steady_clock;
    const auto start = steady_clock::now();
    bool locked = try_render_lock();
    while (!locked && steady_clock::now() - start < kBuildLockWait) {
        usleep(1000);
        locked = try_render_lock();
    }
    const auto waited = duration_cast<milliseconds>(steady_clock::now() - start);
    std::uint8_t* const scene = shadowmap_scene(shadowmap);
    float lod_scale = 0.0F;
    if (scene != nullptr) std::memcpy(&lod_scale, scene + kSceneLodScale, sizeof(lod_scale));
    const auto build = reinterpret_cast<BuildStatic>(g_original_build_static);
    g_build_result = -1;
    build(shadowmap);
    bool retried = false;
    bool disabled = false;
    if (*g_environment_shadows != 0 && !map_drawn(shadowmap)) {
        retried = true;
        build(shadowmap);
        if (*g_environment_shadows != 0 && !map_drawn(shadowmap)) {
            *g_environment_shadows = 0;
            g_disabled_by_builder = true;
            disabled = true;
        }
    }
    if (scene != nullptr && shadowmap_scene(shadowmap) == scene) {
        std::memcpy(scene + kSceneLodScale, &lod_scale, sizeof(lod_scale));
    }
    if (locked) render_unlock();
    if ((!locked || waited >= kPassGiveUp || retried) && ++g_problems <= kLoggedProblems) {
        __android_log_print(ANDROID_LOG_WARN, kLogTag,
                            "shadow map build: lock %s after %lld ms, result %d%s%s", locked ? "taken" : "busy",
                            static_cast<long long>(waited.count()), g_build_result,
                            retried ? ", not drawn, retried" : "",
                            disabled ? ", still not drawn: environment shadows off until the next scene" : "");
    }
}

int replacement_build_shadows(void* shadowmap) {
    if (g_original_build_shadows == nullptr) return 0;
    const bool enabled_before = *g_environment_shadows != 0;
    const int built = reinterpret_cast<BuildShadows>(g_original_build_shadows)(shadowmap);
    g_build_result = built;
    if (enabled_before && *g_environment_shadows == 0) {
        g_disabled_by_builder = true;
        __android_log_print(ANDROID_LOG_WARN, kLogTag,
                            "shadow map resources failed at every size; environment shadows "
                            "return with the next scene");
    }
    return built;
}

void replacement_init(void* shadowmap, void* scene) {
    if (g_original_init == nullptr) return;
    reinterpret_cast<ShadowmapInit>(g_original_init)(shadowmap, scene);
    if (g_disabled_by_builder.exchange(false)) {
        *g_environment_shadows = 1;
        __android_log_print(ANDROID_LOG_INFO, kLogTag, "environment shadows re-enabled");
    }
}

int replacement_final_cleanup(void* application) {
    if (g_disabled_by_builder.exchange(false)) *g_environment_shadows = 1;  // the player's setting is saved
    return reinterpret_cast<FinalCleanup>(g_original_final_cleanup)(application);
}

// ---- Lifecycle ------------------------------------------------------------------

// Import hooks are registered before the game library loads.
bool prepare() {
    const char* game = modframework::kGameLibrary;
    const bool hooked = bytehook_get_mode() == BYTEHOOK_MODE_MANUAL &&
                        modframework::import_target_allowed(game, "libGLESv2.so") &&
                        TexImage2DHook::install(game, "glTexImage2D", "libGLESv2.so");
    if (!hooked) __android_log_print(ANDROID_LOG_WARN, kLogTag, "stock render target fix unavailable");
    return true;
}

bool hook(std::uintptr_t offset, void* replacement, void** original) {
    return modframework::Runtime::instance().hook_built_in_function(kId, modframework::kGameLibrary, offset,
                                                                     replacement, original);
}

bool activate() {
    modframework::Runtime& runtime = modframework::Runtime::instance();
    g_environment_shadows = static_cast<volatile std::int32_t*>(runtime.resolve_built_in_game_data(
        kId, modframework::kGameLibrary, kEnvironmentShadowsOffset, sizeof(std::int32_t)));
    if (g_environment_shadows == nullptr ||
        !hook(kBuildShadowsOffset, reinterpret_cast<void*>(&replacement_build_shadows), &g_original_build_shadows) ||
        !hook(kShadowmapInitOffset, reinterpret_cast<void*>(&replacement_init), &g_original_init)) {
        return false;
    }
    g_render_lock = runtime.resolve_built_in_game_data(
        kId, modframework::kGameLibrary, kRenderLockOffset, sizeof(std::uint32_t));
#if defined(MF_TRANSLATED_ARM64)
    g_trylock_mutex = reinterpret_cast<GameMutexOperation>(
        runtime.resolve_built_in_game_function(kId, modframework::kGameLibrary, kMutexTrylockImport));
    g_unlock_mutex = reinterpret_cast<GameMutexOperation>(
        runtime.resolve_built_in_game_function(kId, modframework::kGameLibrary, kMutexUnlockImport));
    const bool game_mutex = g_trylock_mutex != nullptr && g_unlock_mutex != nullptr;
#else
    const bool game_mutex = true;
#endif
    const bool build_lock =
        g_render_lock != nullptr && game_mutex &&
        hook(kBuildStaticImpOffset, reinterpret_cast<void*>(&replacement_build_static), &g_original_build_static);
    const bool saved_setting =
        hook(kFinalCleanupOffset, reinterpret_cast<void*>(&replacement_final_cleanup), &g_original_final_cleanup);
    bool refresh_skipped = false;
    if (!runtime.patch_built_in_bytes(kId, modframework::kGameLibrary, kRandomRefreshOffset, kRandomRefreshCall, kNop,
                                      sizeof(kNop), &refresh_skipped)) {
        refresh_skipped = false;
    }
    __android_log_print(ANDROID_LOG_INFO, kLogTag,
                        "active: random video memory refresh %s, build lock and retry %s, saved setting %s, "
                        "stock render targets %s",
                        refresh_skipped ? "skipped" : "unchanged", build_lock ? "on" : "unavailable",
                        saved_setting ? "kept" : "unavailable", TexImage2DHook::active() ? "fixed" : "unchanged");
    return true;
}

}  // namespace

const void* empty_target_pixels(GLsizei width, GLsizei height, GLenum format, GLenum type) {
    const bool small = width > 0 && height > 0 && width <= kTransparentTargetSize && height <= kTransparentTargetSize;
    return small && type == GL_UNSIGNED_BYTE && (format == GL_RGBA || format == GL_ALPHA) ? g_transparent : nullptr;
}

bool register_with_framework() {
    return modframework::Runtime::instance().register_built_in({
        kId,
        kVersion,
        prepare,
        activate,
    });
}

}  // namespace builtin::shadow_restore
