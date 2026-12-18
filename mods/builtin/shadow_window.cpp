#include "shadow_window.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include <GLES2/gl2.h>

#include "modding/hooks.h"
#include "modframework/policy.h"
#include "modframework/runtime.h"

// setup_battle_scene (and update_shadow_map) fit the environment map to the
// light-space bounds of the whole ground mesh and draw it once, before the
// scene's first frame. The map stays that single build: nothing redraws it
// while playing. A camera window redrawn around the player was tried; each
// redraw cost a ~100 ms frame and its shadows appeared while moving.
// Receivers take the whole map and are lit outside it.
//
// Trees (shader flag 0x8000) are written by vs_renderdepth_biased, which adds
// 0.0025 to clip z: a share of the map's depth range, which for a whole scene
// is 300-1500 m, so in the map's own depth test a tree lost to the ground
// behind it for a metre or more (a depth map also stores that z). The bias is
// dropped. The tree is also drawn into the map kTreeDrop lower (model z, up for
// planted trees), as tree shadows still started away from the trees: the crown's
// shadow moves kTreeDrop / tan(sun elevation) towards the trunk. A trunk's own
// surface barely moves (it only gets thinner where it tapers), so it does not
// shadow itself. (Trunks missing from colour maps were blending, see
// shadow_fixes.cpp.)
//
// mbShadowMetres is the metres of light depth per unit of the depth receivers
// compare: the box's depth plus the 20 m build_shadows_static_Imp adds, times
// the units' span. The game thread works it out from the map's box at each
// Mission::tick; a program gets a changed value at its next glUseProgram.
namespace builtin::shadow_window {

const char kCoverGlsl[] =
    "uniform highp float mbShadowMetres;\n"
    "highp float mbShadowCover(highp vec2 uv) {\n"
    "  highp vec2 edge = min(uv, 1.0 - uv);\n"
    "  return step(0.0, min(edge.x, edge.y));\n"
    "}\n";

namespace {

constexpr std::uintptr_t kMissionTickOffset = 0x000E4D28;  // Mission::tick
constexpr std::uintptr_t kShadowmapOffset = 0x007B15F0;    // rgl_shadow_map
constexpr std::size_t kShadowmapSize = 0x2BC;
constexpr std::size_t kShadowmapScene = 0x2B8;
// rglScene's light-space box: min and max (vectors take 16 bytes).
constexpr std::size_t kBoxMin = 0x234;
constexpr std::size_t kBoxMax = 0x244;
// build_shadows_static_Imp's camera spans the box's depth plus this.
constexpr float kCameraDepthMargin = 20.0f;
constexpr char kTreeDrop[] = "0.45";  // metres
constexpr char kMetresUniform[] = "mbShadowMetres";
constexpr GLuint kMaxProgramName = 65535;
constexpr std::uintptr_t kRglConfigOffset = 0x00451104;
constexpr std::size_t kRglConfigSize = 0x154;
constexpr std::size_t kPlantShadows = 0x84;       // realistic_shadows_on_plants: 0 none, 1 quick, 2 full
constexpr std::size_t kShadowmapQuality = 0x10C;  // shadowmap_quality: 0..3

// Results, if any, are passed through.
using MissionTick = int (*)(void* mission, float dt, bool paused);

float g_depth_unit_ranges = 1.0f;
void* g_original_tick = nullptr;
void* g_shadowmap = nullptr;
const std::int32_t* g_config = nullptr;  // rgl_config, for plain_receivers
// 0 until a fitted map was seen; programs start with 0 as well.
std::atomic<float> g_metres{0.0f};

// Render thread: per program, the uniform's location and the value it holds.
struct ProgramState {
    GLint location = -2;  // -2: not looked up yet
    float value = 0.0f;
};
std::vector<ProgramState> g_programs;

void gl_use_program(GLuint program);
void gl_link_program(GLuint program);
using UseProgramHook = modding::Hook<&gl_use_program>;
using LinkProgramHook = modding::Hook<&gl_link_program>;

void gl_use_program(GLuint program) {
    UseProgramHook::previous(program);
    if (program == 0 || program > kMaxProgramName) return;
    if (g_programs.size() <= program) g_programs.resize(program + 1);
    ProgramState& state = g_programs[program];
    if (state.location == -2) state.location = glGetUniformLocation(program, kMetresUniform);
    if (state.location < 0) return;
    const float metres = g_metres.load(std::memory_order_relaxed);
    if (metres == state.value) return;
    state.value = metres;
    glUniform1f(state.location, metres);
}

// Linking resets a program's uniforms and may move them; a new context links
// all its programs again.
void gl_link_program(GLuint program) {
    LinkProgramHook::previous(program);
    if (program < g_programs.size()) g_programs[program] = ProgramState();
}

const float* scene_vector(const void* scene, std::size_t offset) {
    return reinterpret_cast<const float*>(static_cast<const char*>(scene) + offset);
}

// The map keeps its scene until the next rglShadowmap::init, also after that
// scene was freed: setup_battle_scene ticks the new mission twice before it
// inits the map with the mission's scene (Mission+0). Only a map that belongs
// to the ticking mission is read.
void measure_map(void* mission) {
    const void* const scene = *reinterpret_cast<void* const*>(static_cast<char*>(g_shadowmap) + kShadowmapScene);
    if (scene == nullptr || scene != *static_cast<void* const*>(mission)) return;
    const float* const min = scene_vector(scene, kBoxMin);
    const float* const max = scene_vector(scene, kBoxMax);
    // rglShadowmap::init leaves min above max until the box is fitted.
    if (min[0] >= max[0] || min[1] >= max[1]) return;
    g_metres.store(g_depth_unit_ranges * (max[2] - min[2] + kCameraDepthMargin), std::memory_order_relaxed);
}

int replacement_tick(void* mission, float dt, bool paused) {
    if (g_original_tick == nullptr) return 0;
    const int result = reinterpret_cast<MissionTick>(g_original_tick)(mission, dt, paused);
    if (mission != nullptr) measure_map(mission);
    return result;
}

}  // namespace

void* use_program_next(void* entry) {
    return entry==UseProgramHook::entry() ? UseProgramHook::next():nullptr;
}

bool rewrite_tree_writer(std::string* text) {
    bool changed = false;
    const std::string bias = " + 0.0025);";
    const std::size_t at = text->find(bias);
    if (at != std::string::npos && text->rfind("gl_Position.z = (", at) != std::string::npos) {
        text->replace(at, bias.size(), ");");
        changed = true;
    }
    const std::string position = ".xyz = inPosition;";
    const std::size_t place = text->find(position);
    if (place != std::string::npos) {
        text->replace(place, position.size(),
                      std::string(".xyz = inPosition - vec3(0.0, 0.0, ") + kTreeDrop + ");");
        changed = true;
    }
    return changed;
}

bool prepare() {
    const char* game = modframework::kGameLibrary;
    return modframework::import_target_allowed(game, "libGLESv2.so") &&
           UseProgramHook::install(game, "glUseProgram", "libGLESv2.so") &&
           LinkProgramHook::install(game, "glLinkProgram", "libGLESv2.so");
}

bool track_config(const char* owner_id) {
    g_config = static_cast<const std::int32_t*>(modframework::Runtime::instance().resolve_built_in_game_data(
        owner_id, modframework::kGameLibrary, kRglConfigOffset, kRglConfigSize));
    return g_config != nullptr;
}

bool plain_receivers() {
    if (g_config == nullptr) return false;
    const std::int32_t quality = g_config[kShadowmapQuality / sizeof(std::int32_t)];
    return g_config[kPlantShadows / sizeof(std::int32_t)] == 1 && (quality == 1 || quality == 2);
}

bool activate(const char* owner_id, float depth_unit_ranges) {
    modframework::Runtime& runtime = modframework::Runtime::instance();
    g_depth_unit_ranges = depth_unit_ranges;
    track_config(owner_id);
    g_shadowmap = runtime.resolve_built_in_game_data(owner_id, modframework::kGameLibrary, kShadowmapOffset,
                                                     kShadowmapSize);
    return UseProgramHook::active() && LinkProgramHook::active() && g_shadowmap != nullptr &&
           runtime.hook_built_in_function(owner_id, modframework::kGameLibrary, kMissionTickOffset,
                                          reinterpret_cast<void*>(&replacement_tick), &g_original_tick);
}

}  // namespace builtin::shadow_window
