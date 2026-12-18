#include "crouching.h"

#include <cstdint>
#include <cstring>

#include <android/log.h>

#include "modframework/policy.h"
#include "modframework/runtime.h"
#include "mods/builtin/module_resources.h"

// Crouching: lets the player crouch in every module. The crouch control
// (game_keys record 49) works only while module_ini_options+0x164 is set;
// the player's input (Tactical_window::handle_user_input), walking and
// movement animations and AI movement all read it. Each module load
// (process_ini_file) first resets the options (Module_ini_options::reset_to_default,
// which zeroes it and lists 28 controls, basic_game+0x7b1c), then module.ini's
// can_crouch may set it (process_ini_file_step, 0x247840: atoi of the value, and
// 29 controls, the last being Crouch). Native ships the animations but no
// can_crouch, so after the load crouching is allowed with 29 controls.
//
// Multiplayer keeps module.ini's values: the replication stream splits its indexes
// by the control count, so both ends must agree (MP_CROSSPLAY_AUDIT.md section 6).
// The multiplayer windows (profile 25, browser 26, host 27) put them back, the main
// menu (4, the way to single player) allows crouching again.
//
// The crouch actions (actions.txt) play skeleton animations of CommonRes
// ani_crouch_down (crouch_down: down over frames 0-50, up over 56-91) and
// ani_low_walk, which a module may not load: before the actions are read
// (restore_animation_data, after module.ini and the textures) each missing one
// is loaded as a load_resource line would load it (module_resources::load_common). The crouched stances
// and attacks (crouch_stand_man, crouch_*_cstance, crouch_fire_pistol...) ship
// in no mobile resource at all. An animation name that is not registered
// resolves to the first one (get_skeleton_anim warns and returns it), a
// T-pose, so while an action's segment is read (operator>> Anim_rec: the
// animation at +0x1c, frames +0x20/+0x24, then Anim_rec::set_key_positions) a
// missing crouch_* one plays crouch_down's crouched frames instead.
namespace builtin::crouching {
namespace {

constexpr char kId[] = "builtin.crouching";
constexpr char kVersion[] = "1.0.3";
constexpr char kLogTag[] = "Crouching";

constexpr std::uintptr_t kProcessIniOffset = 0x002486B8;  // process_ini_file(int const&, int)
constexpr std::uintptr_t kSetWindowOffset = 0x0012E458;   // Game_screen::set_active_window(int)
constexpr int kMainMenuWindow = 4;
constexpr int kProfileWindow = 25;
constexpr int kHostWindow = 27;
constexpr std::uintptr_t kCanCrouchOffset = 0x004513C8;     // module_ini_options (0x451264) + 0x164: int
constexpr std::uintptr_t kControlCountOffset = 0x007B9424;  // basic_game (0x7b1908) + 0x7b1c: int
constexpr std::int32_t kControlsWithCrouch = 29;
constexpr std::uintptr_t kRestoreAnimationsOffset = 0x00248B30;  // restore_animation_data()
constexpr std::uintptr_t kGetSkeletonAnimOffset = 0x001F87D8;  // rglResource_manager::get_skeleton_anim(name)
constexpr std::uintptr_t kReadSegmentOffset = 0x0026A390;      // operator>>(rglIO_Stream&, Anim_rec&)
constexpr std::uintptr_t kSetKeyPositionsOffset = 0x0026A590;  // Anim_rec::set_key_positions()
constexpr std::size_t kSegmentFrom = 0x20;  // int frames
constexpr std::size_t kSegmentTo = 0x24;
constexpr char kCrouchPrefix[] = "crouch_";
constexpr char kCrouchedAnimation[] = "crouch_down";
constexpr int kCrouchedFrom = 50;  // between stand_to_crouch's end and crouch_to_stand's start
constexpr int kCrouchedTo = 56;

struct Animations {
    const char* animation;  // one the file registers
    const char* resource;   // CommonRes/<resource>.brf
};
constexpr Animations kCrouchAnimations[] = {{"crouch_down", "ani_crouch_down"}, {"low_walk", "ani_low_walk"}};

using module_resources::Kind;
using ProcessIni = int (*)(const int* step, int flags);
using WindowSwitch = int (*)(void* screen, int window);
using RestoreAnimations = void (*)();
using GetSkeletonAnim = void* (*)(void* manager, const void* name);
using ReadSegment = void* (*)(void* stream, void* segment);
using SetKeyPositions = void (*)(void* segment);

void* g_original_process_ini = nullptr;
void* g_original_set_window = nullptr;
void* g_original_restore_animations = nullptr;
std::int32_t* g_can_crouch = nullptr;
std::int32_t* g_control_count = nullptr;
SetKeyPositions g_set_key_positions = nullptr;
void* g_original_get_skeleton_anim = nullptr;
void* g_original_read_segment = nullptr;
// Game thread, while actions load.
bool g_reading_segment = false;
bool g_multiplayer = false;
std::int32_t g_module_can_crouch = 0;
std::int32_t g_module_control_count = 0;
bool g_module_values_known = false;
bool g_segment_crouched = false;
unsigned g_crouched_segments = 0;

void* registered_animation(const char* name) {
    for (std::size_t index = 0, total = module_resources::count(Kind::Animation); index < total; ++index) {
        void* const animation = module_resources::entry(Kind::Animation, index);
        const char* const text = module_resources::name(animation);
        if (text != nullptr && std::strcmp(text, name) == 0) return animation;
    }
    return nullptr;
}

void load_crouch_animations() {
    for (const Animations& animations : kCrouchAnimations) {
        if (registered_animation(animations.animation) != nullptr) continue;
        if (!module_resources::load_common(animations.resource)) {
            __android_log_print(ANDROID_LOG_WARN, kLogTag, "%s.brf is not in CommonRes: crouching shows no animation",
                                animations.resource);
            continue;
        }
        __android_log_print(ANDROID_LOG_INFO, kLogTag, "loaded %s", animations.resource);
    }
}

void replacement_restore_animations() {
    load_crouch_animations();
    g_crouched_segments = 0;
    reinterpret_cast<RestoreAnimations>(g_original_restore_animations)();
    if (g_crouched_segments != 0) {
        __android_log_print(ANDROID_LOG_INFO, kLogTag, "%u crouch segments without an animation hold crouch_down",
                            g_crouched_segments);
    }
}

// A missing animation comes back as the first one (see the top).
void* replacement_get_skeleton_anim(void* manager, const void* name) {
    void* const found = reinterpret_cast<GetSkeletonAnim>(g_original_get_skeleton_anim)(manager, name);
    if (!g_reading_segment || found == nullptr) return found;
    const char* const wanted = module_resources::string_text(name);
    const char* const got = module_resources::name(found);
    if (wanted == nullptr || got == nullptr || std::strcmp(wanted, got) == 0 ||
        std::strncmp(wanted, kCrouchPrefix, sizeof(kCrouchPrefix) - 1) != 0) {
        return found;
    }
    void* const crouched = registered_animation(kCrouchedAnimation);
    if (crouched == nullptr) return found;
    g_segment_crouched = true;
    return crouched;
}

void* replacement_read_segment(void* stream, void* segment) {
    g_reading_segment = true;
    g_segment_crouched = false;
    void* const result = reinterpret_cast<ReadSegment>(g_original_read_segment)(stream, segment);
    g_reading_segment = false;
    if (g_segment_crouched) {
        auto* const bytes = static_cast<std::uint8_t*>(segment);
        *reinterpret_cast<std::int32_t*>(bytes + kSegmentFrom) = kCrouchedFrom;
        *reinterpret_cast<std::int32_t*>(bytes + kSegmentTo) = kCrouchedTo;
        g_set_key_positions(segment);
        ++g_crouched_segments;
    }
    return result;
}

void apply_crouching() {
    if (g_multiplayer) {
        *g_can_crouch = g_module_can_crouch;
        *g_control_count = g_module_control_count;
    } else {
        *g_can_crouch = 1;
        *g_control_count = kControlsWithCrouch;
    }
}

int replacement_process_ini(const int* step, int flags) {
    // Starting_window calls process_ini_file once per entry (flags = entry index).
    // Put back the last module values before reading the next entry, otherwise an
    // unrelated line captures our single-player override as the module's own 29.
    if (g_module_values_known) {
        *g_can_crouch = g_module_can_crouch;
        *g_control_count = g_module_control_count;
    }
    const int result = reinterpret_cast<ProcessIni>(g_original_process_ini)(step, flags);
    g_module_can_crouch = *g_can_crouch;
    g_module_control_count = *g_control_count;
    g_module_values_known = true;
    apply_crouching();
    return result;
}

int replacement_set_window(void* screen, int window) {
    if (window == kMainMenuWindow || (window >= kProfileWindow && window <= kHostWindow)) {
        const bool was_multiplayer = g_multiplayer;
        g_multiplayer = window != kMainMenuWindow;
        apply_crouching();
        if (g_multiplayer && !was_multiplayer) {
            __android_log_print(ANDROID_LOG_INFO, kLogTag, "multiplayer controls: %d (can_crouch=%d)",
                                *g_control_count, *g_can_crouch);
        }
    }
    return reinterpret_cast<WindowSwitch>(g_original_set_window)(screen, window);
}

bool prepare() {
    return true;
}

bool activate() {
    modframework::Runtime& runtime = modframework::Runtime::instance();
    g_can_crouch = static_cast<std::int32_t*>(
        runtime.resolve_built_in_game_data(kId, modframework::kGameLibrary, kCanCrouchOffset, sizeof(std::int32_t)));
    g_control_count = static_cast<std::int32_t*>(
        runtime.resolve_built_in_game_data(kId, modframework::kGameLibrary, kControlCountOffset, sizeof(std::int32_t)));
    g_set_key_positions = reinterpret_cast<SetKeyPositions>(
        runtime.resolve_built_in_game_function(kId, modframework::kGameLibrary, kSetKeyPositionsOffset));
    if (g_can_crouch == nullptr || g_control_count == nullptr || !module_resources::resolve(kId) ||
        g_set_key_positions == nullptr ||
        !runtime.hook_built_in_function(kId, modframework::kGameLibrary, kGetSkeletonAnimOffset,
                                        reinterpret_cast<void*>(&replacement_get_skeleton_anim),
                                        &g_original_get_skeleton_anim) ||
        !runtime.hook_built_in_function(kId, modframework::kGameLibrary, kReadSegmentOffset,
                                        reinterpret_cast<void*>(&replacement_read_segment), &g_original_read_segment) ||
        !runtime.hook_built_in_function(kId, modframework::kGameLibrary, kProcessIniOffset,
                                        reinterpret_cast<void*>(&replacement_process_ini), &g_original_process_ini) ||
        !runtime.hook_built_in_function(kId, modframework::kGameLibrary, kSetWindowOffset,
                                        reinterpret_cast<void*>(&replacement_set_window), &g_original_set_window) ||
        !runtime.hook_built_in_function(kId, modframework::kGameLibrary, kRestoreAnimationsOffset,
                                        reinterpret_cast<void*>(&replacement_restore_animations),
                                        &g_original_restore_animations)) {
        __android_log_print(ANDROID_LOG_WARN, kLogTag, "could not allow crouching");
        return false;
    }
    __android_log_print(ANDROID_LOG_INFO, kLogTag, "crouching allowed in every module");
    return true;
}

}  // namespace

bool register_with_framework() {
    return modframework::Runtime::instance().register_built_in({kId, kVersion, prepare, activate});
}

}  // namespace builtin::crouching
