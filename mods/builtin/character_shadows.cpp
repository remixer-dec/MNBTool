#include "character_shadows.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <string>

#include <android/log.h>

#include "modframework/policy.h"
#include "modframework/runtime.h"
#include "modframework/text_template.h"
#include "modframework/thread_state.h"

// Character shadows are not part of the shadow map. Every character draws its
// silhouette from the sun into its own 256x256 target
// (rglStrategic_entity::build_shadow_texture) and render_simple_shadow
// (0x20489c) lays it on the ground faces near it (get_shadow_quads), mapped
// by u, v = 0.5 + the sun frame's x, y / (2 x size). The Linux GL build has
// the same code and constants.
//
// 1. Bug: shadows stretch away from the sun. The ground faces reach past the
//    256x256 target, and fs_character_shadow clamps every tap into it
//    (blurred_read_alpha's saturate), with GL_CLAMP_TO_EDGE on top (the
//    engine maps D3DTADDRESS_BORDER to it, table 0x3a7e70). A silhouette that
//    reaches the edge of its target (a raised spear) is smeared from that edge
//    across the rest of the faces; the far edge points away from the sun. Only
//    the FFP path leaves the target a 1-texel empty border
//    (build_shadow_texture 0x1d8068).
//    Fix: no shadow outside the target (u or v outside 0..1).
// 2. Bug: a doubled shadow at the feet. blurred_read_alpha adds four taps up
//    to 3 x 6/256 of the target to one side (+v), spread by (1 - v)²: written
//    for D3D, where v = 0 is the silhouette's top. In GL v = 0 is the feet,
//    where the taps draw shifted copies of the legs.
//    Fix: a centre-plus-four kernel, at most 2/256 from the centre and
//    growing with v² toward the far end, so the edge softens without copies
//    or a shift.
// 3. Bug: shadows stutter. A silhouette is redrawn every 1/(25 q) s plus up to
//    10 ms (entity+0x170 keeps the next time on clock +0x168), where q
//    (entity+0x140, Mission::update_shadow_quality) is (width+height)/2300 x
//    character_shadow_detail x a crowd factor x min(1, 12.25/d²) for camera
//    distance d: 10-16 Hz for the player, 6 Hz at 7 m.
//    Fix: fully shown silhouettes (entity+0x144, the silhouette's weight
//    against the round blob, is 1 above q 0.25) of the mission's scene are
//    redrawn once a quarter of the engine's interval has passed, at most
//    kExtraRedraws a frame: every redraw is one of the at most 63 render
//    contexts rglRenderer::render_all draws a frame (0x1ec778), the rest are
//    dropped. A redraw rebuilds the ground faces too when the character has
//    moved (the engine waits for 0.2 x its size), so both come from the same
//    frame; that query (get_body_parts_near_box) is skipped for one standing
//    still.
// 4. Bug: shadows stop close by, pop at their distance and blink in crowds.
//    The distance (scene+0x8c, squared) is a per-render feedback loop at the
//    start of rglScene::render (0x201e3c): a budget of 24/48/64 shadows by
//    character_shadow_detail, the distance x1.05 while last render's count
//    (scene+0x88) is under half of it, x0.95 at it and x0.5 at 1.5 times it,
//    within 8..200 m; rglStrategic_entity::render (0x203db8) then cuts every
//    shadow beyond it outright.
//    Fix: a preset (setting `distance`; medium keeps the stock budget and
//    limits) scales the budget and bounds the distance, which now changes
//    smoothly with time towards the budget: up to 35% a second out while
//    under half of it, in up to half a second's halving when far over it.
//    Only renders whose pass draws these shadows (context+0x1f4 bit 0; the
//    shadow map build's does not) are counted; the stock law is held by
//    handing it half its budget as the count. Shadows fade out over the
//    outer fifth of the distance: build_shadow_mesh (0x20539c), run on every
//    render_simple_shadow, bakes entity+0x29c into the vertex alpha, so the
//    fade scales it for that call only.
namespace builtin::character_shadows {
namespace {

constexpr char kId[] = "builtin.character-shadows";
constexpr char kVersion[] = "1.1.0";

// ---- Shadow shader -------------------------------------------------------------

constexpr std::uintptr_t kLoadGlslOffset = 0x001E3014;  // rglOpenGL_effect::load_glsl_from_file
constexpr char kShadowShader[] = "fs_character_shadow.glsl";

constexpr mf_text_edit_v1 kShaderEdits[] = {
    {MF_EDIT_REPLACE, "(1.0 - Tex0.y)", "Tex0.y"},
    {MF_EDIT_REPLACE, "0.0234375", "0.0078125"},
    {MF_EDIT_REPLACE, "vec2(-1.0, 1.0)", "vec2(-1.0, 0.0)"},
    {MF_EDIT_REPLACE, "vec2(sampleDist_3)", "vec2(sampleDist_3, 0.0)"},
    {MF_EDIT_REPLACE, "vec2(0.0, 2.0)", "vec2(0.0, 1.0)"},
    {MF_EDIT_REPLACE, "vec2(0.0, 3.0)", "vec2(0.0, -1.0)"},
    {MF_EDIT_REPLACE, "tmpvar_1.w = (tmpvar_5 * Color.w);",
     "tmpvar_1.w = (tmpvar_5 * Color.w) * float(all(equal(clamp (Tex0, 0.0, 1.0), Tex0)));"},
};

using LoadGlsl = char* (*)(void* self, const char* path);
void* g_original_load_glsl = nullptr;

char* replacement_load_glsl(void* self, const char* path) {
    char* const source = reinterpret_cast<LoadGlsl>(g_original_load_glsl)(self, path);
    if (source == nullptr || path == nullptr) return source;
    const char* const slash = std::strrchr(path, '/');
    if (std::strcmp(slash != nullptr ? slash + 1 : path, kShadowShader) != 0) return source;
    std::string text;
    std::string error;
    const modframework::EditResult result = modframework::edit_text(
        source, kShaderEdits, sizeof(kShaderEdits) / sizeof(kShaderEdits[0]), {}, &text, &error);
    if (result != modframework::EditResult::kEdited) {
        modframework::log_built_in(kId, ANDROID_LOG_WARN, "%s is not the stock shader: left as it is",
                                   kShadowShader);
        return source;
    }
    // The effect only hands the buffer to glShaderSource (Flaw Audit Fixes frees
    // it there), so the edit replaces it outright.
    char* const edited = new char[text.size() + 1];
    std::memcpy(edited, text.c_str(), text.size() + 1);
    delete[] source;
    return edited;
}

// ---- Redraw rate ---------------------------------------------------------------

constexpr std::uintptr_t kRenderSimpleShadowOffset = 0x0020489C;  // rglStrategic_entity::render_simple_shadow
constexpr std::uintptr_t kClocksOffset = 0x007B18B0;              // rgl_cur_msec: int64[5], 100000 a second
constexpr std::uintptr_t kCurMissionOffset = 0x007B9440;          // Mission* slot
constexpr std::int32_t kClockCount = 5;
constexpr std::size_t kMissionScene = 0x00;   // Mission: rglScene*
constexpr std::size_t kEntityScene = 0x04;    // rglScene*
constexpr std::size_t kPosition = 0x88;       // float x, y, z
constexpr std::size_t kShadowFlags = 0x128;   // byte: bit 1 draws the silhouette
constexpr std::uint8_t kSilhouette = 0x02;
constexpr std::size_t kQuality = 0x140;       // float q
constexpr std::size_t kSilhouetteWeight = 0x144;  // float, 1 when fully shown
constexpr std::size_t kRedrawClock = 0x168;   // int: rgl_cur_msec index
constexpr std::size_t kNextRedraw = 0x170;    // int64 clock
constexpr std::size_t kQuadPosition = 0x280;  // float x, y, z: where the ground faces were found
constexpr std::int64_t kDueSlack = 10;        // the engine redraws from 10 ticks before the time
constexpr float kTicksPerInterval = 4000.0f;  // 100000 / 25: the interval is this / q
constexpr std::int64_t kRateFactor = 4;
constexpr int kExtraRedraws = 4;              // a frame
constexpr float kStill = 0.01f;               // metres
constexpr float kFarAway = 1.0e6f;            // any stored position this far rebuilds the faces

using RenderSimpleShadow = void (*)(void* entity, void* context, bool silhouette, bool blob);
void* g_original_render = nullptr;
const std::uint8_t* g_clocks = nullptr;
const std::uint8_t* g_cur_mission = nullptr;  // the 4-byte slot
std::int64_t g_frame_clock = -1;
int g_extra_left = 0;

template <typename T>
T& field(const void* base, std::size_t offset) {
    return *reinterpret_cast<T*>(static_cast<std::uint8_t*>(const_cast<void*>(base)) + offset);
}

// A game pointer slot (4 bytes, also on the translated ARM64 build).
std::uint32_t game_pointer(const void* base, std::size_t offset) {
    return field<std::uint32_t>(base, offset);
}

std::int64_t read_int64(const void* base, std::size_t offset) {
    std::int64_t value = 0;
    std::memcpy(&value, static_cast<const std::uint8_t*>(base) + offset, sizeof(value));
    return value;
}

void write_int64(void* base, std::size_t offset, std::int64_t value) {
    std::memcpy(static_cast<std::uint8_t*>(base) + offset, &value, sizeof(value));
}

bool in_mission(const void* entity) {
    const std::uint32_t mission = game_pointer(g_cur_mission, 0);
    if (mission == 0) return false;
    const std::uint32_t scene = game_pointer(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(mission)),
                                             kMissionScene);
    return scene != 0 && scene == game_pointer(entity, kEntityScene);
}

bool moved(const void* entity) {
    float distance = 0.0f;
    for (std::size_t axis = 0; axis < 3; ++axis) {
        const float delta = field<float>(entity, kPosition + 4 * axis) - field<float>(entity, kQuadPosition + 4 * axis);
        distance += delta * delta;
    }
    return distance > kStill * kStill;
}

// ---- Shadow distance -------------------------------------------------------------

constexpr std::uintptr_t kSceneRenderOffset = 0x00201E3C;  // rglScene::render(rglRender_context*, bool)
constexpr std::uintptr_t kConfigOffset = 0x00451104;       // rgl_config
constexpr std::size_t kShadowDetail = 0x90;  // rgl_config: character_shadow_detail, float
constexpr std::size_t kShadowCount = 0x88;   // rglScene: int, shadows the last render drew
constexpr std::size_t kShadowReach = 0x8C;   // rglScene: float, the squared distance
constexpr std::size_t kPassMask = 0x1F4;     // rglRender_context: bit 0, the pass shadows draw in
constexpr std::size_t kCamera = 0x170;       // rglRender_context: float x, y, z
constexpr std::size_t kShadowAlpha = 0x29C;  // entity: float, build_shadow_mesh's alpha factor
constexpr char kDistanceSetting[] = "distance";

struct Preset {
    const char* name;
    float budget;    // times the stock one
    float nearest;   // metres; the stock law clamps to 8..200
    float farthest;
};
constexpr Preset kPresets[] = {
    {"low", 0.5f, 8.0f, 40.0f},
    {"medium", 1.0f, 8.0f, 200.0f},
    {"high", 1.5f, 15.0f, 200.0f},
    {"ultra", 2.5f, 25.0f, 200.0f},
};
constexpr float kGrowRate = 0.3f;     // ln of the distance, a second, at most
constexpr float kShrinkRate = 0.7f;
constexpr float kFadeShare = 0.2f;    // of the distance, where shadows fade out
constexpr std::int64_t kMaxStep = 100;  // ms of change at most per render
constexpr int kTrackedScenes = 4;

using SceneRender = int (*)(void* scene, void* context, bool add_context);
void* g_original_scene_render = nullptr;
const std::uint8_t* g_config = nullptr;
std::uintptr_t g_memory_base = 0;
Preset g_preset = kPresets[2];

struct SceneTrack {
    const void* scene = nullptr;
    std::int64_t last = 0;
    bool shadow_pass = false;
};
// The scenes a thread renders (the frame thread's, a tableau's on the GL thread).
struct ThreadState {
    SceneTrack scenes[kTrackedScenes];
    unsigned next = 0;
};

std::int64_t now_ms() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<std::int64_t>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}

int stock_budget() {
    const float detail = field<float>(g_config, kShadowDetail);
    return detail > 0.75f ? 64 : detail > 0.5f ? 48 : 24;
}

void steer_distance(void* scene, const void* context) {
    auto& state = modframework::thread_state<ThreadState>();
    SceneTrack* track = nullptr;
    for (SceneTrack& entry : state.scenes) {
        if (entry.scene == scene) track = &entry;
    }
    const std::int64_t now = now_ms();
    const int budget = stock_budget();
    float reach = std::sqrt(std::max(field<float>(scene, kShadowReach), 1.0f));
    if (track == nullptr) {
        track = &state.scenes[state.next++ % kTrackedScenes];
        track->scene = scene;
    } else if (track->shadow_pass) {
        // The count is what the previous render drew; a render of another pass drew none.
        const float seconds = static_cast<float>(std::clamp<std::int64_t>(now - track->last, 0, kMaxStep)) / 1000.0f;
        const float target = g_preset.budget * static_cast<float>(budget);
        const float count = static_cast<float>(field<std::int32_t>(scene, kShadowCount));
        float rate = 0.0f;
        if (count > target) {
            rate = -kShrinkRate * std::min(1.0f, (count - target) / (0.5f * target));
        } else if (count < 0.5f * target) {
            rate = kGrowRate * (1.0f - count / (0.5f * target));
        }
        reach *= std::exp(rate * seconds);
    }
    track->last = now;
    track->shadow_pass = (field<std::uint32_t>(context, kPassMask) & 1u) != 0;
    reach = std::clamp(reach, g_preset.nearest, g_preset.farthest);
    field<float>(scene, kShadowReach) = reach * reach;
    // Half its budget: the stock law keeps the distance, then resets the count.
    field<std::int32_t>(scene, kShadowCount) = budget / 2;
}

int replacement_scene_render(void* scene, void* context, bool add_context) {
    if (scene != nullptr && context != nullptr) steer_distance(scene, context);
    return reinterpret_cast<SceneRender>(g_original_scene_render)(scene, context, add_context);
}

// 1 within the inner part of the distance, smoothly 0 at its end.
float edge_fade(const void* entity, const void* context) {
    const std::uint32_t scene = game_pointer(entity, kEntityScene);
    if (scene == 0 || context == nullptr) return 1.0f;
    const float reach2 = field<float>(reinterpret_cast<const void*>(g_memory_base + scene), kShadowReach);
    float distance2 = 0.0f;
    for (std::size_t axis = 0; axis < 3; ++axis) {
        const float delta = field<float>(context, kCamera + 4 * axis) - field<float>(entity, kPosition + 4 * axis);
        distance2 += delta * delta;
    }
    if (!(reach2 > 0.0f)) return 1.0f;
    const float share = (1.0f - std::sqrt(distance2 / reach2)) / kFadeShare;
    if (share >= 1.0f) return 1.0f;
    if (share <= 0.0f) return 0.0f;
    return share * share * (3.0f - 2.0f * share);
}

void render_shadow(void* entity, void* context, bool silhouette, bool blob) {
    const auto original = reinterpret_cast<RenderSimpleShadow>(g_original_render);
    const std::int32_t clock = entity != nullptr ? field<std::int32_t>(entity, kRedrawClock) : -1;
    if (!silhouette || clock < 0 || clock >= kClockCount ||
        (field<std::uint8_t>(entity, kShadowFlags) & kSilhouette) == 0) {
        original(entity, context, silhouette, blob);
        return;
    }
    const std::int64_t now = read_int64(g_clocks, static_cast<std::size_t>(clock) * sizeof(std::int64_t));
    if (now != g_frame_clock) {
        g_frame_clock = now;
        g_extra_left = kExtraRedraws;
    }
    const std::int64_t next = read_int64(entity, kNextRedraw);
    bool redraw = now - next >= -kDueSlack;
    const float quality = field<float>(entity, kQuality);
    if (!redraw && g_extra_left > 0 && quality > 0.0f && field<float>(entity, kSilhouetteWeight) >= 1.0f &&
        in_mission(entity)) {
        const auto interval = static_cast<std::int64_t>(kTicksPerInterval / quality);
        if (now >= next - interval + interval / kRateFactor) {
            write_int64(entity, kNextRedraw, now);  // the engine redraws and sets its next time
            --g_extra_left;
            redraw = true;
        }
    }
    // The faces are found before the silhouette is drawn, in the same call.
    if (redraw && moved(entity)) field<float>(entity, kQuadPosition) = kFarAway;
    original(entity, context, silhouette, blob);
}

void replacement_render(void* entity, void* context, bool silhouette, bool blob) {
    const float fade = entity != nullptr && g_original_scene_render != nullptr ? edge_fade(entity, context) : 1.0f;
    if (fade >= 1.0f) {
        render_shadow(entity, context, silhouette, blob);
        return;
    }
    const float alpha = field<float>(entity, kShadowAlpha);
    field<float>(entity, kShadowAlpha) = alpha * fade;
    render_shadow(entity, context, silhouette, blob);
    field<float>(entity, kShadowAlpha) = alpha;
}

// ---- Lifecycle -----------------------------------------------------------------

bool prepare() {
    return true;
}

bool activate() {
    modframework::Runtime& runtime = modframework::Runtime::instance();
    if (!runtime.hook_built_in_function(kId, modframework::kGameLibrary, kLoadGlslOffset,
                                        reinterpret_cast<void*>(&replacement_load_glsl), &g_original_load_glsl)) {
        modframework::log_built_in(kId, ANDROID_LOG_WARN, "shader hook unavailable: shadow shader left as it is");
    }
    g_clocks = static_cast<const std::uint8_t*>(runtime.resolve_built_in_game_data(
        kId, modframework::kGameLibrary, kClocksOffset, kClockCount * sizeof(std::int64_t), false));
    g_cur_mission = static_cast<const std::uint8_t*>(runtime.resolve_built_in_game_data(
        kId, modframework::kGameLibrary, kCurMissionOffset, sizeof(std::uint32_t), false));
    if (g_clocks == nullptr || g_cur_mission == nullptr ||
        !runtime.hook_built_in_function(kId, modframework::kGameLibrary, kRenderSimpleShadowOffset,
                                        reinterpret_cast<void*>(&replacement_render), &g_original_render)) {
        modframework::log_built_in(kId, ANDROID_LOG_WARN, "shadow hook unavailable: redraw rate left as it is");
        return g_original_load_glsl != nullptr;
    }
    const char* const preset = runtime.built_in_setting_string(kId, kDistanceSetting, nullptr);
    for (const Preset& candidate : kPresets) {
        if (preset != nullptr && std::strcmp(preset, candidate.name) == 0) g_preset = candidate;
    }
    g_memory_base = runtime.game_memory_base();
    g_config = static_cast<const std::uint8_t*>(runtime.resolve_built_in_game_data(
        kId, modframework::kGameLibrary, kConfigOffset, kShadowDetail + sizeof(float), false));
    if (g_config == nullptr ||
        !runtime.hook_built_in_function(kId, modframework::kGameLibrary, kSceneRenderOffset,
                                        reinterpret_cast<void*>(&replacement_scene_render), &g_original_scene_render)) {
        g_original_scene_render = nullptr;
        modframework::log_built_in(kId, ANDROID_LOG_WARN, "scene hook unavailable: stock shadow distance");
    }
    modframework::log_built_in(kId, ANDROID_LOG_INFO, "active");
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

}  // namespace builtin::character_shadows
