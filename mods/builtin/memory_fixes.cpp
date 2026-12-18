#include "memory_fixes.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_set>
#include <utility>
#include <vector>

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <android/log.h>
#include <bytehook.h>
#include <shadowhook.h>

#include "modding/hooks.h"
#include "modframework/policy.h"
#include "modframework/runtime.h"
#include "modframework/thread_state.h"

// Memory Fixes: targeted fixes for memory problems found with the Memory
// Diagnostics mod.
//
// Mesh buffers deleted without a GL context. A mesh's vertex and index
// buffers (mesh+0x214, mesh+0x238) are created by rglRenderer::fill_buffers
// on the render thread, where the context is current, but rglMesh::~rglMesh
// (glDeleteBuffers at 0x1ddc20/0x1ddc44) mostly runs on the game thread, which
// has none. GL ignores those deletes, so every destroyed mesh left its buffers
// and their driver mappings behind: measured tens of thousands of leaked
// mappings, filling the 32-bit address space until the game crashed.
// Such deletes are now queued and carried out on the render thread after two
// more frames have been rendered: frames already built may still draw the
// destroyed mesh's buffers (deleting them mid-frame made per-frame meshes
// such as name labels flicker and crashed the driver in glDrawElements).
// Only steps that draw a frame count: directx_thread_step_inner also runs to
// drain queued work alone (texture loads, syncs, often during scene changes),
// and counting those deleted buffers a frame still to be drawn uses.
// rgl_renderer+0x28 counts drawn frames.
// Only names created in the render context and not deleted yet are queued: a
// name from an older context (or deleted twice) could belong to a live
// buffer, so it is left alone like before.
//
// Character silhouettes held out of view (ARMv7). build_shadow_texture
// (0x1d7d80) gives an entity its own 256x256 render-target material
// (entity+0x290) from the resource manager's pool the first time its
// silhouette is drawn, and only the entity's destructor (0x206184) returns it
// (return_render_target_material 0x1f6d60). Riders, horses and corpses kept
// theirs for the whole battle in view or not: two textures and a depth buffer
// each, growing with every agent a long battle had shown until the address
// space ran out. An entity that has missed its own silhouette redraw
// (entity+0x170 on clock entity+0x168) by kSilhouetteIdle is no longer
// shadowed: its material goes back to the pool as the destructor does, and its
// redraw time is cleared, so its next shadow takes a pooled target and draws it
// at once. The render context (entity+0x294) stays: build_shadow_texture
// reuses it.
//
// Multiplayer server window reading a freed widget. create_window keeps the
// popup's type-8 widget in window+0x1f8. On Back or a timeout, check()
// (0x27a344, from 0x27a560) destroys the popup's widgets and rebuilds them
// with Presentation_container::init (0x27a668) but never looks the widget up
// again, so the next check() reads the freed one at 0x27a444 (caught by
// Memory Diagnostics' poisoned quarantine as a SIGBUS). When init rebuilds
// that window's widgets during its check(), the widget is looked up again
// from the fresh list, as create_window does.
// A host panel without a scroll area (PW's) leaves window+0x1f8 null, and
// check() still reads +0x73c through it (0x27a438), so creating a game crashed.
// While check() runs, a null widget is a zero-filled stand-in: the stock code
// then finds nothing to scroll and goes on (0x27a4bc), as for an idle list.
//
// Notes window reading freed widgets. Notes_window::check (0x280cc4) rebuilds
// the screen with create_window (0x2816d0) on every tab or page change.
// create_window frees the old widgets (rglWindow_manager::clear_all) and adds
// the new ones to the window's gamepad controller (window+0x140), but only
// deactivate() clears that controller, so its map keeps the freed widgets and
// create_window's last loop reads each one's flags (+0x1bc): a crash in the
// device's reports (SIGSEGV at create_window+0x7ae4) once such memory is
// unmapped. The controller is cleared before each rebuild, as deactivate()
// does, so the rebuild starts like the screen's first one.
namespace builtin::memory_fixes {
namespace {

constexpr char kId[] = "builtin.memory-fixes";
constexpr char kVersion[] = "1.1.1";
constexpr char kLogTag[] = "MemoryFixes";
constexpr unsigned kLogEvery = 20000;

std::mutex g_mutex;
EGLContext g_context = EGL_NO_CONTEXT;  // the render context the names below belong to
std::unordered_set<GLuint> g_live;      // buffers created in it and not deleted yet
std::vector<GLuint> g_pending;          // deleted without a context since the last frame
std::vector<GLuint> g_ready;            // ... before that: deleted after the next frame
std::atomic<unsigned> g_deferred{0};

constexpr std::uintptr_t kRenderStepOffset = 0x0025AA94;
constexpr std::uintptr_t kRendererOffset = 0x003DA000;
constexpr std::size_t kRendererFrames = 0x28;
constexpr std::uintptr_t kServerWindowCheckOffset = 0x0027A344;
constexpr std::uintptr_t kPresentationInitOffset = 0x00275D6C;
constexpr std::uintptr_t kNotesCreateWindowOffset = 0x002816D0;
constexpr std::uintptr_t kGamepadControllerClearOffset = 0x00129CE4;
constexpr std::size_t kWindowGamepadController = 0x140;
constexpr std::uintptr_t kRender3DEnvironmentOffset = 0x000CBB80;
constexpr std::uintptr_t kCurMissionOffset = 0x007B9440;
constexpr std::size_t kWindowPresentation = 0x1C0;  // Presentation_container: its widget vector first
constexpr std::size_t kWindowScrollWidget = 0x1F8;  // a game address
constexpr std::size_t kBlankScrollWidgetSize = 0x748;  // check() reads it up to +0x744
constexpr std::size_t kWidgetTypeSlot = 0xEC / sizeof(std::uint32_t);
constexpr int kScrollWidgetType = 8;

using RenderStep = int (*)(void* argument);
using ServerWindowCheck = int (*)(void* window, float seconds);
void* g_original_render_step = nullptr;
const volatile std::uint32_t* g_rendered_frames = nullptr;
std::uint32_t g_last_rendered_frame = 0;  // render thread only
using PresentationInit = int (*)(void* container, void* popup, int value, void* containers);
void* g_original_server_check = nullptr;
void* g_original_presentation_init = nullptr;
struct ThreadState { std::uint8_t* checking_window = nullptr; };
std::uint32_t g_blank_scroll_widget = 0;  // game address of the zero-filled stand-in
using NotesCreateWindow = int (*)(void* window, int tab, int page);
using GamepadControllerClear = void (*)(void* controller);
void* g_original_notes_create_window = nullptr;
GamepadControllerClear g_gamepad_controller_clear = nullptr;
using Render3DEnvironment = int (*)(void* application);
void* g_original_render_3d_environment = nullptr;
const volatile std::uint32_t* g_cur_mission = nullptr;

#if defined(__arm__) && !defined(MF_TRANSLATED_ARM64)
constexpr std::uintptr_t kBuildShadowTextureOffset = 0x001D7D80;  // rglStrategic_entity::build_shadow_texture
constexpr std::uintptr_t kEntityDestructorOffset = 0x00206184;    // rglStrategic_entity::~rglStrategic_entity
constexpr std::uintptr_t kReturnRenderTargetOffset = 0x001F6D60;  // rglResource_manager::return_render_target_material
constexpr std::uintptr_t kResourceManagerOffset = 0x003E5AF0;
constexpr std::uintptr_t kClocksOffset = 0x007B18B0;  // rgl_cur_msec: int64[5], 100000 a second
constexpr std::int32_t kClockCount = 5;
constexpr std::size_t kShadowMaterial = 0x290;  // rglMaterial*
constexpr std::size_t kRedrawClock = 0x168;     // int: rgl_cur_msec index
constexpr std::size_t kNextRedraw = 0x170;      // int64 clock
constexpr std::int64_t kSilhouetteIdle = 200000;  // 2 s past the redraw it missed
constexpr std::int64_t kSweepEvery = 50000;       // 0.5 s

using EntityFunction = void* (*)(void* entity);
using ReturnRenderTarget = void (*)(void* manager, void* material);
void* g_original_build_shadow = nullptr;
void* g_original_entity_destructor = nullptr;
ReturnRenderTarget g_return_render_target = nullptr;
void* g_resource_manager = nullptr;
const volatile std::int64_t* g_clocks = nullptr;
std::mutex g_silhouette_mutex;
std::unordered_set<std::uint8_t*> g_silhouettes;  // entities holding a material
std::int64_t g_last_sweep = 0;
#endif

// A new render context: names of the old one are gone with it.
void adopt_context_locked(EGLContext context) {
    if (context == g_context) return;
    g_context = context;
    g_live.clear();
    g_pending.clear();
    g_ready.clear();
}

// Names the context's state still points at. Deleting one resets those
// bindings to 0, so a vertex attribute the engine set up for an earlier mesh
// (the loading screen's) and leaves enabled would read client memory instead:
// some drivers then drop every draw (black main menu on the emulator).
void keep_referenced(std::vector<GLuint>& names, std::vector<GLuint>& kept) {
    std::vector<GLuint> referenced;
    GLint value = 0;
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &value);
    referenced.push_back(static_cast<GLuint>(value));
    glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &value);
    referenced.push_back(static_cast<GLuint>(value));
    GLint attributes = 0;
    glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &attributes);
    for (GLint index = 0; index < attributes; ++index) {
        glGetVertexAttribiv(static_cast<GLuint>(index), GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &value);
        referenced.push_back(static_cast<GLuint>(value));
    }
    const auto end = std::partition(names.begin(), names.end(), [&](GLuint name) {
        return std::find(referenced.begin(), referenced.end(), name) == referenced.end();
    });
    kept.assign(end, names.end());
    names.erase(end, names.end());
}

// At the end of a frame on the render thread: deletes the names queued two
// frames ago and moves the last frame's queue up. Names still referenced wait
// in the queue until the engine binds something else.
void end_frame(EGLContext context) {
    std::vector<GLuint> names;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (context != g_context) return;
        names.swap(g_ready);
        g_ready.swap(g_pending);
    }
    if (names.empty()) return;
    std::vector<GLuint> kept;
    keep_referenced(names, kept);
    if (!kept.empty()) {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (context == g_context) g_pending.insert(g_pending.end(), kept.begin(), kept.end());
    }
    if (names.empty()) return;
    glDeleteBuffers(static_cast<GLsizei>(names.size()), names.data());
    const unsigned before = g_deferred.fetch_add(static_cast<unsigned>(names.size()));
    if ((before + names.size()) / kLogEvery != before / kLogEvery) {
        __android_log_print(ANDROID_LOG_INFO, kLogTag, "buffers deleted on the render thread: %u",
                            before + static_cast<unsigned>(names.size()));
    }
}

void gl_gen_buffers(GLsizei count, GLuint* names);
void gl_delete_buffers(GLsizei count, const GLuint* names);
EGLBoolean egl_destroy_context(EGLDisplay display, EGLContext context);
using GenBuffersHook = modding::Hook<&gl_gen_buffers>;
using DeleteBuffersHook = modding::Hook<&gl_delete_buffers>;
using DestroyContextHook = modding::Hook<&egl_destroy_context>;

void gl_gen_buffers(GLsizei count, GLuint* names) {
    GenBuffersHook::previous(count, names);
    const EGLContext context = eglGetCurrentContext();
    if (context == EGL_NO_CONTEXT || count <= 0 || names == nullptr) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    adopt_context_locked(context);
    for (GLsizei index = 0; index < count; ++index) {
        if (names[index] != 0) g_live.insert(names[index]);
    }
}

void gl_delete_buffers(GLsizei count, const GLuint* names) {
    if (count > 0 && names != nullptr) {
        const EGLContext context = eglGetCurrentContext();
        std::lock_guard<std::mutex> lock(g_mutex);
        if (context == EGL_NO_CONTEXT) {
            // GL ignores this delete; do it later where the names are valid.
            for (GLsizei index = 0; index < count; ++index) {
                if (g_live.erase(names[index]) != 0) g_pending.push_back(names[index]);
            }
        } else if (context == g_context) {
            for (GLsizei index = 0; index < count; ++index) g_live.erase(names[index]);
        }
    }
    DeleteBuffersHook::previous(count, names);
}

// One render-thread frame (directx_thread_step_inner): a function hook, since
// an import such as eglSwapBuffers can carry only one hook (ByteHook manual
// mode) and other mods use it.
// TEMPORARY diagnostic (black screen before scenes): a long wait between two
// rendered frames, or one long render step. Render thread.
std::int64_t diagnostic_ms() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<std::int64_t>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}
std::int64_t g_last_frame_ms = 0;
unsigned g_gap_lines = 0;

int replacement_render_step(void* argument) {
    const std::int64_t step_start = diagnostic_ms();
    const int result = reinterpret_cast<RenderStep>(g_original_render_step)(argument);
    const std::uint32_t frame = *g_rendered_frames;
    const std::int64_t step_end = diagnostic_ms();
    if (step_end - step_start >= 100 && g_gap_lines < 60) {
        ++g_gap_lines;
        __android_log_print(ANDROID_LOG_INFO, "ModFramework", "[builtin.memory-fixes] render step %lld ms (frame %u)",
                            static_cast<long long>(step_end - step_start), frame);
    }
    if (frame == g_last_rendered_frame) return result;
    if (g_last_frame_ms != 0 && step_end - g_last_frame_ms >= 150 && g_gap_lines < 60) {
        ++g_gap_lines;
        __android_log_print(ANDROID_LOG_INFO, "ModFramework", "[builtin.memory-fixes] %lld ms between frames %u and %u",
                            static_cast<long long>(step_end - g_last_frame_ms), g_last_rendered_frame, frame);
    }
    g_last_frame_ms = step_end;
    const EGLContext context = eglGetCurrentContext();
    if (context == EGL_NO_CONTEXT) return result;
    g_last_rendered_frame = frame;
    end_frame(context);
    return result;
}

EGLBoolean egl_destroy_context(EGLDisplay display, EGLContext context) {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (context == g_context) adopt_context_locked(EGL_NO_CONTEXT);
    }
    return DestroyContextHook::previous(display, context);
}

// The last widget of the scroll type in the window's fresh widget list, as
// Multiplayer_server_window::create_window picks it.
void refresh_scroll_widget(std::uint8_t* window) {
    auto* const* begin = *reinterpret_cast<void** const*>(window + kWindowPresentation);
    auto* const* end = *reinterpret_cast<void** const*>(window + kWindowPresentation + sizeof(void*));
    void* found = nullptr;
    for (auto* const* entry = begin; entry != end; ++entry) {
        void* widget = *entry;
        if (widget == nullptr) continue;
        using Type = int (*)(void*);
        const auto type = reinterpret_cast<Type>((*reinterpret_cast<void***>(widget))[kWidgetTypeSlot]);
        if (type(widget) == kScrollWidgetType) found = widget;
    }
    *reinterpret_cast<void**>(window + kWindowScrollWidget) = found;
}

int replacement_presentation_init(void* container, void* popup, int value, void* containers) {
    auto& state = modframework::thread_state<ThreadState>();
    const int result = reinterpret_cast<PresentationInit>(g_original_presentation_init)(
        container, popup, value, containers);
    std::uint8_t* const window = state.checking_window;
    if (window != nullptr && container == window + kWindowPresentation) refresh_scroll_widget(window);
    return result;
}

std::uint32_t scroll_widget(const std::uint8_t* window) {
    std::uint32_t address;
    std::memcpy(&address, window + kWindowScrollWidget, sizeof(address));
    return address;
}

void set_scroll_widget(std::uint8_t* window, std::uint32_t address) {
    std::memcpy(window + kWindowScrollWidget, &address, sizeof(address));
}

int replacement_server_check(void* window, float seconds) {
    auto& state = modframework::thread_state<ThreadState>();
    std::uint8_t* const outer = state.checking_window;
    auto* const self = static_cast<std::uint8_t*>(window);
    state.checking_window = self;
    const bool blank = g_blank_scroll_widget != 0 && scroll_widget(self) == 0;
    if (blank) set_scroll_widget(self, g_blank_scroll_widget);
    const int result = reinterpret_cast<ServerWindowCheck>(g_original_server_check)(window, seconds);
    if (blank && scroll_widget(self) == g_blank_scroll_widget) set_scroll_widget(self, 0);
    state.checking_window = outer;
    return result;
}

int replacement_notes_create_window(void* window, int tab, int page) {
    g_gamepad_controller_clear(static_cast<std::uint8_t*>(window) + kWindowGamepadController);
    return reinterpret_cast<NotesCreateWindow>(g_original_notes_create_window)(window, tab, page);
}

// APP_CMD_DESTROY runs FinalCleanup on the event thread, which frees the
// mission (cur_mission = null), yet Run still wakes the game thread for one
// more frame and FrameMove dereferences it. A null mission only happens after
// cleanup (RestartCleanup rebuilds it inside the same frame), so skip the frame.
int replacement_render_3d_environment(void* application) {
    if (*g_cur_mission == 0) return 0;
    return reinterpret_cast<Render3DEnvironment>(g_original_render_3d_environment)(application);
}

#if defined(__arm__) && !defined(MF_TRANSLATED_ARM64)
template<class T> T entity_field(const std::uint8_t* entity, std::size_t offset) {
    T value;
    std::memcpy(&value, entity + offset, sizeof value);
    return value;
}

// The entity's silhouette clock, or false for an index out of range.
bool silhouette_clock(const std::uint8_t* entity, std::int64_t* now) {
    const std::int32_t clock = entity_field<std::int32_t>(entity, kRedrawClock);
    if (clock < 0 || clock >= kClockCount) return false;
    *now = g_clocks[clock];
    return true;
}

// Returns the materials of entities that missed their redraw by kSilhouetteIdle.
void sweep_silhouettes_locked() {
    for (auto it = g_silhouettes.begin(); it != g_silhouettes.end();) {
        std::uint8_t* const entity = *it;
        void* const material = entity_field<void*>(entity, kShadowMaterial);
        std::int64_t now = 0;
        if (material == nullptr) {
            it = g_silhouettes.erase(it);
        } else if (silhouette_clock(entity, &now) && now - entity_field<std::int64_t>(entity, kNextRedraw) > kSilhouetteIdle) {
            g_return_render_target(g_resource_manager, material);
            const void* const none = nullptr;
            const std::int64_t due = 0;
            std::memcpy(entity + kShadowMaterial, &none, sizeof none);
            std::memcpy(entity + kNextRedraw, &due, sizeof due);
            it = g_silhouettes.erase(it);
        } else {
            ++it;
        }
    }
}

void* replacement_build_shadow(void* entity) {
    void* const result = reinterpret_cast<EntityFunction>(g_original_build_shadow)(entity);
    auto* const e = static_cast<std::uint8_t*>(entity);
    std::int64_t now = 0;
    if (!silhouette_clock(e, &now)) return result;
    std::lock_guard<std::mutex> lock(g_silhouette_mutex);
    if (entity_field<void*>(e, kShadowMaterial) != nullptr) g_silhouettes.insert(e);
    if (now - g_last_sweep >= kSweepEvery || now < g_last_sweep) {
        g_last_sweep = now;
        sweep_silhouettes_locked();
    }
    return result;
}

void* replacement_entity_destructor(void* entity) {
    {
        std::lock_guard<std::mutex> lock(g_silhouette_mutex);
        g_silhouettes.erase(static_cast<std::uint8_t*>(entity));
    }
    return reinterpret_cast<EntityFunction>(g_original_entity_destructor)(entity);
}

bool install_silhouettes(modframework::Runtime& runtime) {
    const char* game = modframework::kGameLibrary;
    g_return_render_target = reinterpret_cast<ReturnRenderTarget>(
        runtime.resolve_built_in_game_function(kId, game, kReturnRenderTargetOffset));
    g_resource_manager = runtime.resolve_built_in_game_data(kId, game, kResourceManagerOffset, sizeof(std::uint32_t));
    g_clocks = static_cast<const volatile std::int64_t*>(
        runtime.resolve_built_in_game_data(kId, game, kClocksOffset, kClockCount * sizeof(std::int64_t)));
    return g_return_render_target != nullptr && g_resource_manager != nullptr && g_clocks != nullptr &&
           runtime.hook_built_in_function(kId, game, kEntityDestructorOffset,
                                          reinterpret_cast<void*>(&replacement_entity_destructor),
                                          &g_original_entity_destructor) &&
           runtime.hook_built_in_function(kId, game, kBuildShadowTextureOffset,
                                          reinterpret_cast<void*>(&replacement_build_shadow), &g_original_build_shadow);
}
#else
bool install_silhouettes(modframework::Runtime&) { return false; }
#endif

// Import hooks are registered before the game library loads.
bool prepare() {
    const char* game = modframework::kGameLibrary;
    return bytehook_get_mode() == BYTEHOOK_MODE_MANUAL &&
           modframework::import_target_allowed(game, "libGLESv2.so") &&
           modframework::import_target_allowed(game, "libEGL.so") &&
           GenBuffersHook::install(game, "glGenBuffers", "libGLESv2.so") &&
           DeleteBuffersHook::install(game, "glDeleteBuffers", "libGLESv2.so") &&
           DestroyContextHook::install(game, "eglDestroyContext", "libEGL.so");
}

bool activate() {
    modframework::Runtime& runtime = modframework::Runtime::instance();
    g_rendered_frames = static_cast<const volatile std::uint32_t*>(runtime.resolve_built_in_game_data(
        kId, modframework::kGameLibrary, kRendererOffset + kRendererFrames, sizeof(std::uint32_t)));
    const bool buffers = g_rendered_frames != nullptr && GenBuffersHook::active() && DeleteBuffersHook::active() &&
                         DestroyContextHook::active() &&
                         runtime.hook_built_in_function(kId, modframework::kGameLibrary, kRenderStepOffset,
                                                        reinterpret_cast<void*>(&replacement_render_step),
                                                        &g_original_render_step);
    if (void* const blank = runtime.allocate_built_in_game_memory(kBlankScrollWidgetSize)) {
        std::memset(blank, 0, kBlankScrollWidgetSize);
        g_blank_scroll_widget =
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(blank) - runtime.game_memory_base());
    }
    const bool server_window =
        g_blank_scroll_widget != 0 &&
        runtime.hook_built_in_function(kId, modframework::kGameLibrary, kServerWindowCheckOffset,
                                       reinterpret_cast<void*>(&replacement_server_check),
                                       &g_original_server_check) &&
        runtime.hook_built_in_function(kId, modframework::kGameLibrary, kPresentationInitOffset,
                                       reinterpret_cast<void*>(&replacement_presentation_init),
                                       &g_original_presentation_init);
    g_gamepad_controller_clear = reinterpret_cast<GamepadControllerClear>(runtime.resolve_built_in_game_function(
        kId, modframework::kGameLibrary, kGamepadControllerClearOffset));
    const bool notes_window =
        g_gamepad_controller_clear != nullptr &&
        runtime.hook_built_in_function(kId, modframework::kGameLibrary, kNotesCreateWindowOffset,
                                       reinterpret_cast<void*>(&replacement_notes_create_window),
                                       &g_original_notes_create_window);
    g_cur_mission = static_cast<const volatile std::uint32_t*>(runtime.resolve_built_in_game_data(
        kId, modframework::kGameLibrary, kCurMissionOffset, sizeof(std::uint32_t)));
    const bool close_frame =
        g_cur_mission != nullptr &&
        runtime.hook_built_in_function(kId, modframework::kGameLibrary, kRender3DEnvironmentOffset,
                                       reinterpret_cast<void*>(&replacement_render_3d_environment),
                                       &g_original_render_3d_environment);
    // ARMv7 only (game function calls with native pointers): elsewhere silhouettes stay stock.
    const bool silhouettes = install_silhouettes(runtime);
    const bool active = buffers && server_window && notes_window && close_frame;
    __android_log_print(active ? ANDROID_LOG_INFO : ANDROID_LOG_ERROR, kLogTag,
                        "deferred buffer deletes %s, server window widget fix %s, notes window fix %s, "
                        "close frame fix %s, idle silhouettes released %s",
                        buffers ? "active" : "unavailable", server_window ? "active" : "unavailable",
                        notes_window ? "active" : "unavailable", close_frame ? "active" : "unavailable",
                        silhouettes ? "active" : "unavailable");
    return active;
}

#if defined(__arm__) && !defined(MF_TRANSLATED_ARM64)
// Address space the 32-bit game process never uses. Every app process is
// forked from the zygote with two large reservations: ART's region space,
// twice dalvik.vm.heapsize (1 GB with a 512 MB heap, while this process keeps
// about 10 MB of Java objects), and the WebView loader's reservation (the game
// process never creates a WebView). Battles end when the 4 GB address space
// runs out, so both are returned before the game library loads.
//
// ART: on phones that set dalvik.vm.heapgrowthlimit, the framework already
// clamps the region space to twice that limit for apps without largeHeap
// (VMRuntime.clampGrowthLimit); with no limit set, the clamp keeps it all.
// The same ART call, art::gc::Heap::ClampGrowthLimit, runs here after the
// heap's growth limit is lowered to kJavaHeapLimit. The heap is found by its
// fields rather than by per-version offsets: capacity_ and growth_limit_ are
// adjacent words equal to half the region space, and its first member,
// continuous_spaces_ (a std::vector), lists the space whose begin and limit
// bound that mapping. Pointers into the middle of the heap or of the runtime
// next to it fail that test. Anything unexpected leaves ART alone.
//
// WebView: one created in this process later would load its library into the
// released range with MAP_FIXED, over whatever lives there by then.
constexpr std::uint32_t kJavaHeapLimit = 128u << 20;
constexpr char kRegionSpace[] = "[anon:dalvik-main space (region space)]";
constexpr char kWebViewReservation[] = "[anon:libwebview reservation]";
constexpr std::size_t kRuntimeWords = 0x400;
constexpr std::size_t kHeapWords = 0x200;
constexpr std::size_t kSpaceWords = 0x40;
constexpr std::size_t kMaxSpaces = 0x40;

struct Mapping {
    std::uintptr_t start = 0;
    std::uintptr_t end = 0;
    char perms[5] = {};
    std::string name;
};

std::vector<Mapping> read_maps() {
    std::vector<Mapping> maps;
    FILE* file = std::fopen("/proc/self/maps", "re");
    if (file == nullptr) return maps;
    char line[512];
    while (std::fgets(line, sizeof line, file) != nullptr) {
        Mapping mapping;
        int name_at = 0;
        if (std::sscanf(line, "%x-%x %4s %*s %*s %*s %n", &mapping.start, &mapping.end, mapping.perms, &name_at) < 3) {
            continue;
        }
        mapping.name = line + name_at;
        while (!mapping.name.empty() && (mapping.name.back() == '\n' || mapping.name.back() == ' ')) {
            mapping.name.pop_back();
        }
        maps.push_back(std::move(mapping));
    }
    std::fclose(file);
    return maps;
}

const Mapping* find_mapping(const std::vector<Mapping>& maps, const char* name) {
    for (const auto& mapping : maps) {
        if (mapping.name == name) return &mapping;
    }
    return nullptr;
}

// How many of the words at address (up to max_words) can be read: objects are
// read only up to the end of their mapping (ART's Runtime sits near the end of
// a 4 KB malloc page on some phones).
std::size_t readable_words(const std::vector<Mapping>& maps, std::uintptr_t address, std::size_t max_words) {
    if (address == 0 || (address & 3) != 0) return 0;
    for (const auto& mapping : maps) {
        if (address >= mapping.start && address < mapping.end) {
            if (mapping.perms[0] != 'r') return 0;
            return std::min<std::size_t>(max_words, (mapping.end - address) / sizeof(std::uint32_t));
        }
    }
    return 0;
}

// A readable mapping can still SIGBUS on access, for example past a mapped
// file's current end. Let the kernel reject inaccessible candidate addresses.
std::size_t read_words(int fd, const std::vector<Mapping>& maps, std::uintptr_t address,
                       std::uint32_t* out, std::size_t max_words) {
    const std::size_t words = readable_words(maps, address, max_words);
    const auto bytes = static_cast<ssize_t>(words * sizeof(*out));
    return words && pread64(fd, out, bytes, static_cast<off64_t>(address)) == bytes ? words : 0;
}

std::uint32_t megabytes(std::uintptr_t bytes) { return static_cast<std::uint32_t>(bytes >> 20); }

std::string release_webview_reservation(const std::vector<Mapping>& maps) {
    const Mapping* reservation = find_mapping(maps, kWebViewReservation);
    if (reservation == nullptr || std::strncmp(reservation->perms, "---", 3) != 0) return {};
    const std::uintptr_t size = reservation->end - reservation->start;
    char text[96];
    if (munmap(reinterpret_cast<void*>(reservation->start), size) != 0) {
        std::snprintf(text, sizeof text, "WebView reservation kept (%u MB): munmap failed", megabytes(size));
    } else {
        std::snprintf(text, sizeof text, "WebView reservation released (%u MB)", megabytes(size));
    }
    return text;
}

// The heap's adjacent capacity_/growth_limit_ pair, or kHeapWords when there is
// no single one.
std::size_t limit_pair(const std::uint32_t* heap, std::size_t words, std::uint32_t capacity) {
    std::size_t found = kHeapWords;
    for (std::size_t index = 0; index + 1 < words; ++index) {
        if (heap[index] != capacity || heap[index + 1] != capacity) continue;
        if (found != kHeapWords) return kHeapWords;
        found = index;
    }
    return found;
}

bool lists_region_space(int fd, const std::vector<Mapping>& maps, const std::uint32_t* heap, std::size_t words,
                        const Mapping& region) {
    if (words < 2 || heap[1] <= heap[0]) return false;
    const std::size_t count = (heap[1] - heap[0]) / sizeof(std::uint32_t);
    std::uint32_t spaces[kMaxSpaces];
    if (count > kMaxSpaces || read_words(fd, maps, heap[0], spaces, count) != count) return false;
    for (std::size_t index = 0; index < count; ++index) {
        std::uint32_t space[kSpaceWords];
        const std::size_t space_words = read_words(fd, maps, spaces[index], space, kSpaceWords);
        bool begin = false;
        bool limit = false;
        for (std::size_t word = 0; word < space_words; ++word) {
            begin = begin || space[word] == region.start;
            limit = limit || space[word] == region.end;
        }
        if (begin && limit) return true;
    }
    return false;
}

std::string clamp_java_heap(const std::vector<Mapping>& maps) {
    const Mapping* region = find_mapping(maps, kRegionSpace);
    if (region == nullptr) return {};
    const std::uintptr_t size = region->end - region->start;
    const auto capacity = static_cast<std::uint32_t>(size / 2);
    if (capacity <= kJavaHeapLimit) return {};
    char text[128];
    void* art = shadowhook_dlopen("libart.so");
    if (art == nullptr) return "Java heap reservation kept: libart.so not found";
    const auto* instance = static_cast<const std::uintptr_t*>(shadowhook_dlsym(art, "_ZN3art7Runtime9instance_E"));
    const auto clamp = reinterpret_cast<void (*)(void*)>(shadowhook_dlsym(art, "_ZN3art2gc4Heap16ClampGrowthLimitEv"));
    shadowhook_dlclose(art);
    if (instance == nullptr || clamp == nullptr) return "Java heap reservation kept: ART symbols not found";
    const std::unique_ptr<FILE, decltype(&std::fclose)> memory(std::fopen("/proc/self/mem", "re"), std::fclose);
    if (!memory) return "Java heap reservation kept: process memory unreadable";
    const int fd = fileno(memory.get());
    std::uint32_t runtime[kRuntimeWords];
    const std::size_t runtime_words = read_words(fd, maps, *instance, runtime, kRuntimeWords);
    if (runtime_words == 0) return "Java heap reservation kept: ART runtime not readable";
    std::uint32_t* heap = nullptr;
    std::size_t pair = kHeapWords;
    for (std::size_t index = 0; index < runtime_words; ++index) {
        std::uint32_t candidate_words[kHeapWords];
        const std::size_t words = read_words(fd, maps, runtime[index], candidate_words, kHeapWords);
        const std::size_t found = limit_pair(candidate_words, words, capacity);
        if (found == kHeapWords || !lists_region_space(fd, maps, candidate_words, words, *region)) continue;
        auto* candidate = reinterpret_cast<std::uint32_t*>(runtime[index]);
        if (heap != nullptr && heap != candidate) return "Java heap reservation kept: heap not unique";
        heap = candidate;
        pair = found;
    }
    if (heap == nullptr) return "Java heap reservation kept: heap layout not recognised";
    heap[pair] = kJavaHeapLimit;
    heap[pair + 1] = kJavaHeapLimit;
    clamp(heap);
    const auto after = read_maps();
    const Mapping* clamped = find_mapping(after, kRegionSpace);
    std::snprintf(text, sizeof text, "Java heap reservation %u MB -> %u MB", megabytes(size),
                  clamped == nullptr ? 0u : megabytes(clamped->end - clamped->start));
    return text;
}
#endif

}  // namespace

std::string reclaim_address_space() {
#if defined(__arm__) && !defined(MF_TRANSLATED_ARM64)
    static bool done = false;
    if (done) return {};
    done = true;
    const auto maps = read_maps();
    std::string summary = release_webview_reservation(maps);
    const std::string java = clamp_java_heap(read_maps());
    if (!java.empty()) summary += (summary.empty() ? "" : "; ") + java;
    return summary;
#else
    return {};
#endif
}

bool register_with_framework() {
    return modframework::Runtime::instance().register_built_in({
        kId,
        kVersion,
        prepare,
        activate,
    });
}

}  // namespace builtin::memory_fixes
