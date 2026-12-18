#include "flaw_audit_fixes.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <GLES2/gl2.h>
#include <android/input.h>
#include <android/log.h>
#include <android/looper.h>
#include <bytehook.h>
#include <dirent.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#include "modding/hooks.h"
#include "modding/game_threads.h"
#include "modframework/game_folder.h"
#include "modframework/policy.h"
#include "modframework/runtime.h"
#include "modframework/thread_state.h"
#include "mods/builtin/flaw_audit_scene_validation.h"
#include "mods/builtin/flaw_audit_body_merge.h"
#include "mods/builtin/flaw_audit_effect_filters.h"
#include "mods/builtin/module_resources.h"
#include "../engine_recompile/engine_recompile.h"

// Flaw Audit Fixes: defects in the game's own code, found by a static audit of
// libMBExpMobile.so and each re-checked in the disassembly before fixing. Each
// section below describes the bug, when it happens, and how it is fixed:
//   - settings file emptied by an interrupted save;
//   - endless recursion (stack overflow crash) on any missing texture;
//   - bone index -1 writing into heap bookkeeping when weapons are holstered;
//   - GLSL text and shader objects leaked on every shader build;
//   - popping an empty window stack;
//   - the new-game wizard opening on a loaded game's character screen;
//   - script terrain queries dereferencing a missing mission scene;
//   - dense collision queries overflowing fixed-size body lists;
//   - resource reset on a multiplayer join freeing garbage and leaking meshes;
//   - input and frame threads changing the same event queues at once;
//   - read-only module HUDs and polls switching gameplay input to menu mode;
//   - a material naming a missing shader ending the game (PC 1.168's
//     def_shader fallback);
//   - agent sounds played for items flagged to have none (PC 1.168);
//   - clicking an inventory item whose mesh is missing, and resizing an overlay
//     whose mesh is missing;
//   - hair and beard materials Native's skins name but no resource has, drawn
//     with the default material;
//   - a party field left uninitialised by Party::start_up (PC 1.168);
//   - every DDS texture decoded with one mip level too many, read past the file;
//   - game threads started with a 1 MiB stack whatever size they ask for (the
//     character Stats page overflows it);
//   - mesh buffers deleted and re-created on each refill;
//   - point lights in scenes without a sun never uploaded, their positions read
//     from uninitialised stack (the Notes location picture unlit, vanishing on
//     ARM64);
//   - the world map compass's needle drawn under its dial (the port's
//     converted mesh, not its code);
//   - one-frame skeleton animations interpolated against memory past their
//     single key (riders using them vanish);
//   - Android's activity calls waiting on the game thread, and touches left
//     unanswered while it waits for the render thread.
// It also watches the game threads' handovers, so a hang's report says where
// they wait.
namespace builtin::flaw_audit_fixes {
namespace {

constexpr char kId[] = "builtin.flaw-audit-fixes";
constexpr char kVersion[] = "1.0.18";
constexpr char kLogTag[] = "FlawAuditFixes";
constexpr unsigned kLoggedRejects = 8;

constexpr std::uintptr_t kOpenPersonalFileOffset = 0x000B32FC;
constexpr std::uintptr_t kConfigWriteOffset = 0x002430E4;
constexpr std::uintptr_t kOptionsDeactivateOffset = 0x002A99E4;  // Options_window::deactivate
constexpr std::uintptr_t kBasicGameOffset = 0x007B1908;          // the game object FinalCleanup saves with
constexpr std::uintptr_t kRglConfigOffset = 0x00451104;
constexpr std::size_t kRglConfigSize = 0x154;
constexpr std::uintptr_t kGetTextureOffset = 0x001F4D50;
constexpr std::uintptr_t kRelocMetaMeshOffset = 0x00072A6C;
constexpr std::uintptr_t kAddMetaMeshOffset = 0x000E9EB8;
constexpr std::uintptr_t kEffectConstructorOffset = 0x001E2A24;
constexpr std::uintptr_t kEffectAttribOffset = 0x001E4DDC;
constexpr std::uintptr_t kEffectCommitOffset = 0x001E35A8;
constexpr std::uintptr_t kDeleteArrayOffset = 0x00352DEC;  // the game's operator delete[]
constexpr std::uintptr_t kPopActiveWindowOffset = 0x0026BC44;
constexpr std::uintptr_t kCharacterActivateOffset = 0x002B54AC;  // Character_window::activate
constexpr std::uintptr_t kGameScreenOffset = 0x007BAAD8;
constexpr std::uintptr_t kResourceResetOffset = 0x001F3FE0;
constexpr std::uintptr_t kProcessInputOffset = 0x0033974C;  // native app glue's input poll source
constexpr std::uintptr_t kFrameMoveOffset = 0x0025861C;     // CMyD3DApplication::FrameMove
constexpr std::size_t kSkeletonBones = 0x4;  // new[] block: bone count just before the first bone
constexpr std::size_t kStackStartCur = 0x8C;
constexpr std::size_t kStackFinishCur = 0x9C;
constexpr std::size_t kGameScreenSize = 0xAC;
constexpr std::size_t kLoadingWindowSlot = 0x10;  // Game_screen: Loading_window (id 3), a 4-byte game pointer
constexpr std::size_t kLoadingMode = 0x4;         // int, the last load's kind
constexpr std::int32_t kLoadSavedGame = 1;
constexpr std::size_t kCharacterFirstShow = 0x8;  // int, 0 arms the wizard
constexpr std::size_t kCharacterWizardStage = 0x468;
constexpr std::int32_t kWizardOff = -1;
constexpr std::size_t kResourceBlocks = 0x4AC;  // list of {next, previous, elements}
constexpr std::size_t kNodeElements = 0x8;
constexpr std::size_t kArrayCookie = 0x8;  // {element size, count} before new[] elements

// Resource classes whose destructors free heap of their own: vtable address
// (as stored in objects) and element size in the loader's blocks.
struct OwnedResource {
    std::uintptr_t vtable_offset;
    std::uint32_t size;
};
constexpr OwnedResource kOwnedResources[] = {
    {0x003D32A8, 0x310},  // rglMesh
    {0x003D1D58, 0x0A4},  // rglBody
    {0x003D33C8, 0x0C0},  // rglSkeleton_model
    {0x003D33A8, 0x0BC},  // rglSkeleton_anim
};
constexpr std::size_t kOwnedResourceCount = sizeof(kOwnedResources) / sizeof(kOwnedResources[0]);

constexpr char kConfigName[] = "rgl_config.txt";
constexpr char kConfigTemporary[] = "rgl_config.txt.tmp";
constexpr char kTemporarySuffix[] = ".tmp";
constexpr char kWriteMode[] = "w";

using OpenPersonalFile = FILE* (*)(void* game, char* name, char* mode);
using ConfigWrite = void (*)(void* config, FILE* file);
using OptionsDeactivate = void (*)(void* window);
using GetTexture = void* (*)(void* manager, const void* name, int fallback);
using RelocMetaMesh = void (*)(void* skeleton, const int* bone, void* meta_mesh, const void* frame);
using AddMetaMesh = void (*)(void* skeleton, const int* bone, void* meta_mesh);
using EffectConstructor = void* (*)(void* effect, int type);
using DeleteArray = void (*)(void* block);
using PopActiveWindow = void (*)(void* screen);
using CharacterActivate = void (*)(void* window);
using ResourceReset = void (*)(void* manager);
using Destructor = void* (*)(void* object);
using ProcessInput = void (*)(void* app, void* source);
using FrameMove = int (*)(void* application);

void* g_original_open_personal_file = nullptr;
void* g_original_config_write = nullptr;
void* g_original_options_deactivate = nullptr;
void* g_basic_game = nullptr;
void* g_rgl_config = nullptr;
void* g_original_get_texture = nullptr;
void* g_original_reloc_meta_mesh = nullptr;
void* g_original_add_meta_mesh = nullptr;
void* g_original_effect_constructor = nullptr;
void* g_original_effect_attrib = nullptr;
void* g_original_effect_commit = nullptr;
void* g_original_pop_active_window = nullptr;
void* g_original_character_activate = nullptr;
void* g_original_resource_reset = nullptr;
void* g_original_process_input = nullptr;
void* g_original_frame_move = nullptr;
void* g_original_mesh_read = nullptr;
DeleteArray g_delete_array = nullptr;
const std::uint8_t* g_game_screen = nullptr;
const void* g_owned_vtables[kOwnedResourceCount] = {};

std::mutex g_saves_mutex;
std::vector<FILE*> g_saves;  // temporary config files opened for a save, not written yet
struct ThreadState {
    int texture_lookups = 0;
    bool building_effect = false;
    std::unordered_map<GLuint, std::vector<GLuint>> program_shaders;
    bool directx_wait = false;
    unsigned dropped_input = 0;
};
std::atomic<unsigned> g_rejected_bones{0};
std::atomic<bool> g_logged_texture{false};
std::atomic<bool> g_logged_pop{false};
std::atomic<bool> g_logged_input_wait{false};

// The reported startup PC/return address resolve to get_attrib_location+0x58
// and set_vertex_declaration+0x60. With no selected technique, the former
// reads nullptr+0xc0. The uniform cache uses the same technique slot.
template <typename T>
const T& field(const void* base, std::size_t offset) {
    return *reinterpret_cast<const T*>(static_cast<const std::uint8_t*>(base) + offset);
}

bool has_effect_technique(const void* effect) {
    if (effect != nullptr && field<std::uint32_t>(effect, 0x48) != 0 &&
        field<std::int32_t>(effect, 0x4c) >= 0) return true;
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) {
        __android_log_print(ANDROID_LOG_WARN, kLogTag,
                            "shader technique missing; skipping attribute/uniform lookup, check patch/GLShaders/techniques.xml");
    }
    return false;
}

int replacement_effect_attrib(void* effect, int attribute) {
    if (!has_effect_technique(effect)) return -1;
    return reinterpret_cast<int (*)(void*, int)>(g_original_effect_attrib)(effect, attribute);
}

int replacement_effect_commit(void* effect) {
    if (!has_effect_technique(effect)) return 0;
    return reinterpret_cast<int (*)(void*)>(g_original_effect_commit)(effect);
}

// ---- Settings file ------------------------------------------------------------
//
// Bug: every save of rgl_config.txt (graphics options, the shadow quality
// fallback on the render thread, the exit cleanup) opens it with "w" through
// Basic_game::open_personal_common_file (0xb32fc). That truncates the file at
// once, while the 80 lines rglConfig::write (0x2430e4) prints stay in the stdio
// buffer until fclose. If the process dies in between (the render thread is
// never stopped and keeps saving while the app is torn down), the file is left
// at 0 bytes. read_config_file (0x242d30) accepts an empty file as valid and
// writes the defaults only when the file is missing, so every setting stays
// lost from then on.
//
// Fix: a save of rgl_config.txt opens rgl_config.txt.tmp instead. Once
// rglConfig::write has filled it, it is flushed, synced and renamed over the
// real file, so the real file is always either the old or the new complete
// config. An empty rgl_config.txt opened for reading is reported as missing,
// so the game rewrites its defaults.

FILE* replacement_open_personal_file(void* game, char* name, char* mode) {
    const auto original = reinterpret_cast<OpenPersonalFile>(g_original_open_personal_file);
    if (name == nullptr || mode == nullptr || std::strcmp(name, kConfigName) != 0) {
        return original(game, name, mode);
    }
    if (mode[0] == 'w') {
        FILE* const file = original(game, const_cast<char*>(kConfigTemporary), mode);
        if (file != nullptr) {
            std::lock_guard<std::mutex> lock(g_saves_mutex);
            g_saves.push_back(file);
        }
        return file;
    }
    FILE* const file = original(game, name, mode);
    struct stat info {};
    if (file != nullptr && mode[0] == 'r' && fstat(fileno(file), &info) == 0 && info.st_size == 0) {
        std::fclose(file);
        __android_log_print(ANDROID_LOG_WARN, kLogTag, "empty %s ignored; defaults are written",
                            kConfigName);
        return nullptr;
    }
    return file;
}

// Puts a filled temporary config in place of the real one.
void commit_config(FILE* file) {
    char link[32];
    std::snprintf(link, sizeof(link), "/proc/self/fd/%d", fileno(file));
    char temporary[512];
    const ssize_t length = readlink(link, temporary, sizeof(temporary) - 1);
    const std::size_t suffix = sizeof(kTemporarySuffix) - 1;
    if (length <= static_cast<ssize_t>(suffix)) {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag, "config save lost: temporary file path unknown");
        return;
    }
    temporary[length] = '\0';
    const std::string target(temporary, static_cast<std::size_t>(length) - suffix);
    if (std::fflush(file) != 0 || fsync(fileno(file)) != 0) {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag, "config not saved, previous kept: %s",
                            std::strerror(errno));
        unlink(temporary);
        return;
    }
    if (std::rename(temporary, target.c_str()) != 0) {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag, "config not replaced: %s", std::strerror(errno));
    }
}

void replacement_config_write(void* config, FILE* file) {
    reinterpret_cast<ConfigWrite>(g_original_config_write)(config, file);
    {
        std::lock_guard<std::mutex> lock(g_saves_mutex);
        auto found = std::find(g_saves.begin(), g_saves.end(), file);
        if (file == nullptr || found == g_saves.end()) return;
        g_saves.erase(found);
    }
    // The caller's fclose then has nothing left to write.
    commit_config(file);
}

// Bug: the game Options window (volumes, difficulty, battle size, controls)
// changes rgl_config in memory only. Of the four savers, just the exit cleanup
// (Application::FinalCleanup 0x259078, on APP_CMD_DESTROY) writes those
// fields, and it never runs when Android or the launcher ends the process, so
// they are lost on the next start.
//
// Fix: closing the Options window saves the config the way FinalCleanup does
// (0x2590fc-0x259118), through the atomic save above.
void replacement_options_deactivate(void* window) {
    reinterpret_cast<OptionsDeactivate>(g_original_options_deactivate)(window);
    FILE* const file = replacement_open_personal_file(g_basic_game, const_cast<char*>(kConfigName),
                                                      const_cast<char*>(kWriteMode));
    if (file == nullptr) {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag, "options not saved: %s", std::strerror(errno));
        return;
    }
    replacement_config_write(g_rgl_config, file);
    std::fclose(file);
}

// ---- Textures -----------------------------------------------------------------
//
// Bug: when rglResource_manager::get_texture (0x1f4d50) does not find a texture,
// it falls back to the texture named "cursor" by calling itself with the
// fallback still enabled, and it caches that result only after the call
// returns. No texture has that name (the asset is "ui_cursor"; the literal is
// its tail), so the fallback's own lookup misses and falls back again, forever:
// any material naming a texture the module lacks overflows the stack (about
// 1 KB per level) and kills the game without a message.
//
// Fix: a lookup made from inside get_texture (only the fallback's) runs with
// the fallback off, so a missing texture comes back NULL. Materials already
// hold NULL for texture slots named "none".

void* replacement_get_texture(void* manager, const void* name, int fallback) {
    auto& state = modframework::thread_state<ThreadState>();
    // Only the fallback's own lookup runs nested; it must not fall back again.
    const bool nested = state.texture_lookups > 0;
    if (nested) fallback = 0;
    ++state.texture_lookups;
    void* const texture = reinterpret_cast<GetTexture>(g_original_get_texture)(manager, name, fallback);
    --state.texture_lookups;
    if (nested && texture == nullptr && !g_logged_texture.exchange(true)) {
        __android_log_print(ANDROID_LOG_WARN, kLogTag, "fallback texture missing; missing textures stay empty");
    }
    return texture;
}

// ---- Missing shaders ----------------------------------------------------------------
//
// Bug: rglResource_manager::get_shader (0x1f6988, when asked to report) and
// get_working_shader (0x1fcb40) call rgl_error("get_shader failed for: %s") when
// a material names a shader the module lacks, and rgl_error ends the game
// (exit(-1)).
//
// Fix, as PC 1.168's get_shader: rgl_warning("Shader could not be found: %s"),
// then the same lookup for "def_shader". get_working_shader first checks the name
// with a silent get_shader and is asked for def_shader instead.
//
// Bug: a material naming a fixed-function shader (flags without bit 29: PC's
// *_ffp and *_ps fallbacks, e.g. tex_mul_color_ffp) gets it from
// get_working_shader, but techniques (+0x348) are made only for bit-29 shaders
// (init_resources 0x1fc2c4, create_hlsl_techniques 0x1fc5c4), and
// process_render_record_main reads the technique unchecked (0x1f0074): drawing
// the material crashes (Suvarnabhumi, inventory).
//
// Fix: such a shader is answered with its HLSL counterpart (the name without
// _ffp/_ps), or def_shader.

constexpr std::uintptr_t kGetShaderOffset = 0x001F6988;      // get_shader(rglString const&, bool report)
constexpr std::uintptr_t kWorkingShaderOffset = 0x001FCB40;  // get_working_shader(rglString const&)
constexpr std::uintptr_t kRglWarningOffset = 0x002133AC;     // rgl_warning(char const*, ...)
constexpr char kDefaultShader[] = "def_shader";
constexpr std::size_t kShaderFlags = 0xA0;
constexpr std::uint32_t kShaderTechniqueFlag = 0x20000000;  // the shader gets a technique

using GetShader = void* (*)(void* manager, const void* name, bool report);
using WorkingShader = void* (*)(void* manager, const void* name);
using RglWarning = void (*)(const char* format, const char* text);  // called with "%s" only

void* g_original_get_shader = nullptr;
void* g_original_working_shader = nullptr;
RglWarning g_rgl_warning = nullptr;

void warn_missing_shader(const void* name) {
    char text[256];
    std::snprintf(text, sizeof(text), "Shader could not be found: %s", module_resources::string_text(name));
    g_rgl_warning("%s", text);
}

template <typename Lookup>
void* with_default_shader(Lookup lookup) {
    alignas(8) std::uint8_t name[module_resources::kStringSize];
    module_resources::make_string(name, kDefaultShader);
    void* const shader = lookup(name);
    module_resources::destroy_string(name);
    return shader;
}

void* replacement_get_shader(void* manager, const void* name, bool report) {
    const auto original = reinterpret_cast<GetShader>(g_original_get_shader);
    void* const shader = original(manager, name, false);
    if (shader != nullptr || !report) return shader;
    warn_missing_shader(name);
    return with_default_shader([&](const void* fallback) { return original(manager, fallback, true); });
}

bool has_technique(const void* shader) {
    return (field<std::uint32_t>(shader, kShaderFlags) & kShaderTechniqueFlag) != 0;
}

// The HLSL shader to draw a fixed-function one's materials with.
void* technique_shader(void* manager, const void* name) {
    const auto original = reinterpret_cast<WorkingShader>(g_original_working_shader);
    const auto get_shader = reinterpret_cast<GetShader>(g_original_get_shader);
    const char* const raw = module_resources::string_text(name);
    const std::string_view text = raw != nullptr ? raw : "";
    std::string base(text);
    for (const std::string_view suffix : {std::string_view("_ffp"), std::string_view("_ps")}) {
        if (text.size() > suffix.size() && text.substr(text.size() - suffix.size()) == suffix) {
            base = std::string(text.substr(0, text.size() - suffix.size()));
        }
    }
    alignas(8) std::uint8_t counterpart[module_resources::kStringSize];
    module_resources::make_string(counterpart, base.c_str());
    void* shader = get_shader(manager, counterpart, false);
    if (shader != nullptr && has_technique(shader)) shader = original(manager, counterpart);
    else shader = nullptr;
    module_resources::destroy_string(counterpart);
    if (shader == nullptr) {
        base = kDefaultShader;
        shader = with_default_shader([&](const void* fallback) { return original(manager, fallback); });
    }
    __android_log_print(ANDROID_LOG_WARN, kLogTag, "shader %.*s is fixed-function; drawn with %s",
                        static_cast<int>(text.size()), text.data(), base.c_str());
    return shader;
}

void* replacement_working_shader(void* manager, const void* name) {
    const auto original = reinterpret_cast<WorkingShader>(g_original_working_shader);
    if (reinterpret_cast<GetShader>(g_original_get_shader)(manager, name, false) != nullptr) {
        void* const shader = original(manager, name);
        return shader == nullptr || has_technique(shader) ? shader : technique_shader(manager, name);
    }
    warn_missing_shader(name);
    return with_default_shader([&](const void* fallback) { return original(manager, fallback); });
}

// ---- Agent sounds -------------------------------------------------------------------
//
// Bug: Agent::setup_sound_sample (0x6d310) picks and plays an agent sound (a
// horse's neigh or gallop) whatever the agent's item says. PC 1.168 returns
// before playing when the agent's item (a horse agent's horse) has item flag
// 0x0040000000000000 (byte +0xbce, 0x40); 1.158 and Android lack the check, so
// items made silent by a module still sound.
//
// Fix: the same check before the game's function.

constexpr std::uintptr_t kSetupSoundOffset = 0x0006D310;  // Agent::setup_sound_sample(int const&, bool const&)
constexpr std::uintptr_t kItemKindsOffset = 0x0177B938;   // Item_kind* item_kinds (game pointer), int count
constexpr std::size_t kAgentItem = 0x28C;                 // int: the agent's item kind (PC +0x270)
constexpr std::size_t kItemKindSize = 0xC30;
constexpr std::size_t kItemSilentByte = 0xBCE;            // properties byte 6
constexpr std::uint8_t kItemSilentFlag = 0x40;

using SetupSound = void (*)(void* agent, const int* kind, const bool* flag);

void* g_original_setup_sound = nullptr;
const std::uint8_t* g_item_kinds = nullptr;  // the {pointer, count} pair

template <typename T>
T read_game(const void* base, std::size_t offset) {
    T value;
    std::memcpy(&value, static_cast<const std::uint8_t*>(base) + offset, sizeof(value));
    return value;
}

void replacement_setup_sound(void* agent, const int* kind, const bool* flag) {
    const std::int32_t item = read_game<std::int32_t>(agent, kAgentItem);
    if (item >= 0 && item < read_game<std::int32_t>(g_item_kinds, sizeof(std::uint32_t))) {
        const auto* const kinds = reinterpret_cast<const std::uint8_t*>(read_game<std::uint32_t>(g_item_kinds, 0));
        if ((kinds[static_cast<std::size_t>(item) * kItemKindSize + kItemSilentByte] & kItemSilentFlag) != 0) return;
    }
    reinterpret_cast<SetupSound>(g_original_setup_sound)(agent, kind, flag);
}

// ---- Missing item meshes ------------------------------------------------------------
//
// Bug: Inventory_window::create_itm_meta_mesh (0x303cc8) picks the item kind's inventory
// variant (a mesh entry whose flags' top nibble is 1: the one matching the item's modifier
// bit, else the first) and copies its cached meta mesh, creating and caching it first
// (rglResource_manager::create_meta_mesh_copy 0x1f75d4). Without a variant, or when that
// creation fails, it copies Item_kind::get_meta_mesh_for_modifier (0xcd948, the same pick
// among plain entries, top nibble 0) with rglMeta_mesh::create_copy unchecked. That is null
// when the kind has no plain entry or its mesh is missing from the loaded resources (module
// data copied incompletely); the engine says nothing about it. Clicking such an item read
// address 0xc8: SIGSEGV on ARMv7, a guest fault on ARM64 (2026-10-31 report, pc
// 0x1020e0e4). A kind id past the list is read unchecked too. Both callers (refresh_slot,
// check_slot) take a null result as "no mesh".
//
// Fix: the game's own steps run first (create and cache the variant, the cached plain
// lookup); when both come up empty the item gets no mesh (null) and the game's warning
// line "Unable to find mesh <name>" is posted once per item kind.

constexpr std::uintptr_t kItemMetaMeshOffset = 0x00303CC8;    // Inventory_window::create_itm_meta_mesh(Item const&, float const&, int)
constexpr std::uintptr_t kKindMetaMeshOffset = 0x000CD948;    // Item_kind::get_meta_mesh_for_modifier(int)
constexpr std::uintptr_t kMetaMeshCopyOffset = 0x001F75D4;    // rglResource_manager::create_meta_mesh_copy(rglString const&, bool)
constexpr std::uintptr_t kResourceManagerOffset = 0x003E5AF0; // the rglResource_manager
constexpr std::uintptr_t kPostWarningOffset = 0x002134A4;     // rgl_post_warning_line(char const*, ...)
constexpr std::size_t kItemKindId = 0x0;                      // Item: int
constexpr std::size_t kItemModifier = 0x7;                    // Item: byte
constexpr std::size_t kKindMeshCount = 0x204;                 // int
constexpr std::size_t kKindMetaMeshes = 0x208;                // rglMeta_mesh* per entry (game pointers)
constexpr std::size_t kKindMeshNames = 0x248;                 // rglString per entry
constexpr std::size_t kKindMeshes = 0x2D8;                    // uint64 flags per entry
constexpr std::size_t kKindMeshSize = 0x98;
constexpr std::size_t kStringText = 0x4;                      // rglString: chars (game pointer), 0 for ""
constexpr std::uint64_t kPlainMesh = 0;                       // flags >> 60
constexpr std::uint64_t kInventoryVariant = 1;

using ItemMetaMesh = void* (*)(void* window, const void* item, const float* scale, int flags);
using KindMetaMesh = void* (*)(void* kind, int modifier);
using MetaMeshCopy = void* (*)(void* manager, const void* name, bool shared);
using PostWarning = void (*)(const char* format, const char* text);  // called with "%s" only

void* g_original_item_meta_mesh = nullptr;
KindMetaMesh g_kind_meta_mesh = nullptr;
MetaMeshCopy g_meta_mesh_copy = nullptr;
PostWarning g_post_warning = nullptr;
void* g_resource_manager = nullptr;
std::unordered_set<std::int32_t> g_warned_kinds;  // game thread

// The engine's pick among a kind's entries of one type: the entry matching the modifier
// bit, else the first; -1 for none.
int pick_mesh(const std::uint8_t* kind, unsigned modifier, std::uint64_t type) {
    const std::uint64_t bit = modifier < 64 ? std::uint64_t{1} << modifier : 0;
    const std::int32_t meshes = read_game<std::int32_t>(kind, kKindMeshCount);
    int chosen = -1;
    for (std::int32_t i = 0; i < meshes; ++i) {
        const std::uint64_t flags = read_game<std::uint64_t>(kind, kKindMeshes + static_cast<std::size_t>(i) * kKindMeshSize);
        if (flags >> 60 == type && (chosen < 0 || (flags & bit) != 0)) chosen = i;
    }
    return chosen;
}

// The variant's meta mesh, created and cached as create_itm_meta_mesh would (0x303dcc).
bool variant_meta_mesh(std::uint8_t* kind, int index) {
    std::uint8_t* const cache = kind + kKindMetaMeshes + static_cast<std::size_t>(index) * 4;
    if (read_game<std::uint32_t>(cache, 0) != 0) return true;
    void* const created = g_meta_mesh_copy(g_resource_manager, kind + kKindMeshNames + static_cast<std::size_t>(index) * kKindMeshSize, true);
    if (created == nullptr) return false;
    const std::uintptr_t base = modframework::Runtime::instance().game_memory_base();
    const auto address = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(created) - base);
    std::memcpy(cache, &address, sizeof(address));
    return true;
}

void warn_missing_mesh(const std::uint8_t* kind, std::int32_t id, unsigned modifier) {
    if (!g_warned_kinds.insert(id).second) return;
    int entry = pick_mesh(kind, modifier, kPlainMesh);
    if (entry < 0) entry = pick_mesh(kind, modifier, kInventoryVariant);
    const char* const name = entry < 0 ? nullptr : reinterpret_cast<const char*>(read_game<std::uint32_t>(
        kind + kKindMeshNames + static_cast<std::size_t>(entry) * kKindMeshSize, kStringText));
    const std::string text = name != nullptr ? std::string("Unable to find mesh ") + name
                                             : "Unable to find a mesh for item kind " + std::to_string(id);
    g_post_warning("%s", text.c_str());
    __android_log_print(ANDROID_LOG_WARN, kLogTag, "%s", text.c_str());
}

void* replacement_item_meta_mesh(void* window, const void* item, const float* scale, int flags) {
    const std::int32_t id = item != nullptr ? read_game<std::int32_t>(item, kItemKindId) : -1;
    if (id >= 0) {
        if (id >= read_game<std::int32_t>(g_item_kinds, sizeof(std::uint32_t))) return nullptr;
        auto* const kinds = reinterpret_cast<std::uint8_t*>(read_game<std::uint32_t>(g_item_kinds, 0));
        std::uint8_t* const kind = kinds + static_cast<std::size_t>(id) * kItemKindSize;
        const std::uint8_t modifier = read_game<std::uint8_t>(item, kItemModifier);
        const int variant = pick_mesh(kind, modifier, kInventoryVariant);
        if ((variant < 0 || !variant_meta_mesh(kind, variant)) && g_kind_meta_mesh(kind, modifier) == nullptr) {
            warn_missing_mesh(kind, id, modifier);
            return nullptr;
        }
    }
    return reinterpret_cast<ItemMetaMesh>(g_original_item_meta_mesh)(window, item, scale, flags);
}

// Bug: the battle's callers (Mission::equip_agent_entity, equip_agent_entity_weapons,
// add_mob_entity_to_scene, Presentation_container::add_mesh_object_with_item_id) copy
// get_meta_mesh_for_modifier's result with rglMeta_mesh::create_copy (0xacf50) unchecked too.
// A multiplayer server's item whose mesh this game lacks crashed at 0xc8 in battle
// (2026-11-04, PC 1.174 server), and a kind past the list (an item id out of range, the
// item kind address computed unchecked) was read as garbage: SIGSEGV at
// get_meta_mesh_for_modifier+0x40 in battle and siege.
//
// Fix: a kind outside the list has no mesh (null, which several callers already test), and a
// copy of no meta mesh is a copy of an empty one (created once), so such an item is not drawn.
// equip_agent_entity still reads the first mesh of some kinds' copies (flags +0x90 & 7,
// 0xe76f8): a module whose item BRFs are missing crashed at 0 (2026-11-04), so a kind's
// meta mesh without meshes is answered with Native's placeholder, invalid_item.
constexpr std::uintptr_t kMetaMeshCreateCopyOffset = 0x000ACF50;  // rglMeta_mesh::create_copy(bool) const
constexpr char kNoMeshName[] = "flaw_audit_no_mesh";
constexpr char kPlaceholderMeshName[] = "invalid_item";  // barrier_primitives.brf
constexpr std::size_t kMetaMeshMeshes = 0x34;            // begin, end: game pointers
constexpr std::size_t kRglStringSize = 0x90;
constexpr std::uintptr_t kRglStringCtorOffset = 0x0020DDF0;  // rglString(char const*)

using MetaMeshCreateCopy = void* (*)(const void* meta_mesh, bool shared);
using RglStringCtor = void (*)(void* string, const char* text);

void* g_original_kind_meta_mesh = nullptr;
void* g_original_create_copy = nullptr;
RglStringCtor g_rgl_string_ctor = nullptr;
std::mutex g_empty_meta_mesh_mutex;
void* g_empty_meta_mesh = nullptr;
void* g_placeholder_meta_mesh = nullptr;
// Face_instance::build_meta_mesh copies a skin's hair (0x103698) and beard (0x1030a0) and
// skips a null copy, but sets the material of an empty one's first mesh (crash at 0 when
// a module's hair BRF is missing, 2026-11-04): such a copy is null, no hair or beard. The
// hair is deformed before that test (apply_deform_vmap_to_meta_mesh_new 0x104e4c reads
// +0x70), so the deform skips a null meta mesh.
constexpr std::uintptr_t kFaceHairCopyReturns[] = {0x0010369C, 0x001030A4};
constexpr std::uintptr_t kDeformMetaMeshOffset = 0x00104E4C;
using DeformMetaMesh = void (*)(void* face, void* meta_mesh, const void* group, float* keys);
std::uintptr_t g_face_hair_returns[2] = {};
void* g_original_deform_meta_mesh = nullptr;

void replacement_deform_meta_mesh(void* face, void* meta_mesh, const void* group, float* keys) {
    if (meta_mesh != nullptr) reinterpret_cast<DeformMetaMesh>(g_original_deform_meta_mesh)(face, meta_mesh, group, keys);
}

void* named_meta_mesh(const char* name, std::size_t size, void*& cache);
bool has_meshes(const void* meta_mesh);

void* replacement_kind_meta_mesh(void* kind, int modifier) {
    const std::uintptr_t base = modframework::Runtime::instance().game_memory_base();
    const std::uintptr_t first = base + read_game<std::uint32_t>(g_item_kinds, 0);
    const std::int32_t count = read_game<std::int32_t>(g_item_kinds, sizeof(std::uint32_t));
    const std::uintptr_t at = reinterpret_cast<std::uintptr_t>(kind);
    if (count <= 0 || at < first || (at - first) % kItemKindSize != 0 ||
        (at - first) / kItemKindSize >= static_cast<std::uintptr_t>(count)) {
        return nullptr;
    }
    void* const meta_mesh = reinterpret_cast<KindMetaMesh>(g_original_kind_meta_mesh)(kind, modifier);
    if (meta_mesh == nullptr || has_meshes(meta_mesh)) return meta_mesh;
    void* const placeholder = named_meta_mesh(kPlaceholderMeshName, sizeof(kPlaceholderMeshName), g_placeholder_meta_mesh);
    return placeholder != nullptr && has_meshes(placeholder) ? placeholder : meta_mesh;
}

// create_meta_mesh_copy of `name`, created once into `cache`.
void* named_meta_mesh(const char* name, std::size_t size, void*& cache) {
    std::lock_guard<std::mutex> lock(g_empty_meta_mesh_mutex);
    if (cache != nullptr) return cache;
    modframework::Runtime& runtime = modframework::Runtime::instance();
    auto* const memory = static_cast<char*>(runtime.allocate_built_in_game_memory(kRglStringSize + size));
    if (memory == nullptr) return nullptr;
    char* const text = memory + kRglStringSize;
    std::memcpy(text, name, size);
    g_rgl_string_ctor(memory, text);  // kept: the game keeps it as process-lifetime memory
    cache = g_meta_mesh_copy(g_resource_manager, memory, true);
    return cache;
}

// An empty meta mesh: a name no resource has (one warning line).
void* empty_meta_mesh() { return named_meta_mesh(kNoMeshName, sizeof(kNoMeshName), g_empty_meta_mesh); }

bool has_meshes(const void* meta_mesh) {
    return read_game<std::uint32_t>(meta_mesh, kMetaMeshMeshes) != read_game<std::uint32_t>(meta_mesh, kMetaMeshMeshes + 4);
}

void* replacement_create_copy(const void* meta_mesh, bool shared) {
    const auto site = reinterpret_cast<std::uintptr_t>(__builtin_return_address(0));
    const auto original = reinterpret_cast<MetaMeshCreateCopy>(g_original_create_copy);
    if (meta_mesh != nullptr) {
        if ((site == g_face_hair_returns[0] || site == g_face_hair_returns[1]) && !has_meshes(meta_mesh)) return nullptr;
        return original(meta_mesh, shared);
    }
    void* const empty = empty_meta_mesh();
    return empty != nullptr ? original(empty, shared) : nullptr;
}

// Mission::equip_agent_entity (0xe6180, static) adds the item's meta mesh to its entity argument
// unchecked (rglEntity::add_meta_mesh at 0xe62dc): a null entity crashed at 0xf8 a few seconds
// after joining a PC 1.174 server (2026-11-04). The weapon helper dereferences the
// same null entity at 0xeab24 (deathmatch crash at 07:54). Both require a live
// entity. Keep the mesh slots opaque: they contain four-byte game addresses.
constexpr std::uintptr_t kEquipAgentEntityOffset = 0x000E6180;
constexpr std::uintptr_t kEquipAgentWeaponsOffset = 0x000EA630;
using EquipAgentEntity = int (*)(void* entity, const int*, const int*, const int*, const void*, void*, int*,
                                 const void*, const int*, const int*);
using EquipAgentWeapons = int (*)(void* entity, int, int, void*, unsigned*, const void*, int);
void* g_original_equip_agent_entity = nullptr;
void* g_original_equip_agent_weapons = nullptr;
std::atomic<bool> g_warned_null_equip{false};

bool equip_entity_available(const void* entity) {
    if (entity != nullptr) return true;
    if (!g_warned_null_equip.exchange(true)) {
        __android_log_print(ANDROID_LOG_WARN, kLogTag, "item equip skipped: agent entity is missing");
    }
    return false;
}

int replacement_equip_agent_entity(void* entity, const int* a, const int* b, const int* c, const void* item,
                                   void* meshes, int* count, const void* items, const int* d, const int* e) {
    if (!equip_entity_available(entity)) return 0;
    return reinterpret_cast<EquipAgentEntity>(g_original_equip_agent_entity)(entity, a, b, c, item, meshes, count,
                                                                             items, d, e);
}

int replacement_equip_agent_weapons(void* entity, int a, int b, void* meshes, unsigned* count,
                                    const void* items, int c) {
    if (!equip_entity_available(entity)) return 0;
    return reinterpret_cast<EquipAgentWeapons>(g_original_equip_agent_weapons)(entity, a, b, meshes, count, items, c);
}

// Presentation_container::set_object_size (0x19a28c, overlay_set_size) and the widgets' ticks
// scale their mesh slots with rglMesh::scale_vertices unchecked. An overlay without its mesh
// crashed at 0x191 (Legend Heroes, 2026-11-04): Presentation_container::add_mesh_object_with_item_id
// (0x1cfc24) posts "Unable to find mesh %s" for an item without its mesh and leaves the image
// widget's mesh slot empty. Drawing already skips a null slot, so scaling none does nothing.
constexpr std::uintptr_t kScaleVerticesOffset = 0x0011E954;  // rglMesh::scale_vertices(rglVec3 const&, bool, float)
using ScaleVertices = void (*)(void* mesh, const void* scale, bool flag, float factor);
void* g_original_scale_vertices = nullptr;
std::atomic<bool> g_warned_null_scale{false};
std::uint8_t* g_overlay_stand_in = nullptr;  // see the item overlay colours below

void replacement_scale_vertices(void* mesh, const void* scale, bool flag, float factor) {
    if (mesh != nullptr) {
        if (mesh != g_overlay_stand_in) reinterpret_cast<ScaleVertices>(g_original_scale_vertices)(mesh, scale, flag, factor);
        return;
    }
    if (!g_warned_null_scale.exchange(true)) {
        __android_log_print(ANDROID_LOG_WARN, kLogTag,
                            "overlay resize skipped: its mesh is missing (the game's 'Unable to find mesh' line names it)");
    }
}

// Presentation_container::add_mesh_object_with_item_id (0x1cfc24, create_mesh_overlay_with_item_id)
// puts the item's meshes in its image widget's slots 1..3 (set_raw_mesh(i + 1) at 0x1d0a3c), never
// in slot 0. set_object_color (0x199b50, overlay_set_color), set_object_alpha (0x199d1c,
// overlay_set_alpha) and rglImage_widget::tick's colour and alpha animations (0x1b7bfc..0x1b7d14)
// write an image widget's colour into slot 0's mesh unchecked: Perisno's armour crafting hides a
// placeholder item overlay with alpha 0 and crashed at 0x147 (2026-12-06).
//
// Fix: during those calls an item overlay's slot 0 holds a stand-in with only the mesh colour word,
// and the colour the call leaves there goes to every item mesh, as PC colours the whole item.
// Widgets are drawn by the game thread that runs these calls, never during one; scaling skips the
// stand-in, so item overlays keep their size as before.
constexpr std::uintptr_t kSetObjectColorOffset = 0x00199A24;     // Presentation_container::set_object_color(int, unsigned long)
constexpr std::uintptr_t kSetObjectAlphaOffset = 0x00199C68;     // Presentation_container::set_object_alpha(int, unsigned long)
constexpr std::uintptr_t kImageWidgetTickOffset = 0x001B78E0;    // rglImage_widget::tick(float)
constexpr std::uintptr_t kImageWidgetVtableOffset = 0x003D2A08;  // rglImage_widget's vtable, past offset and type
constexpr std::size_t kWidgetMeshes = 0x1C0;                     // ten mesh slots: game pointers
constexpr std::size_t kWidgetMeshCount = 10;
constexpr std::size_t kMeshColor = 0x144;
using SetObjectColor = void (*)(void* container, int object, std::uint32_t color);
using ImageWidgetTick = void (*)(void* widget, float seconds);
void* g_original_set_object_color = nullptr;
void* g_original_set_object_alpha = nullptr;
void* g_original_image_widget_tick = nullptr;
std::uint32_t g_image_widget_vtable = 0;
std::uint32_t g_overlay_stand_in_address = 0;  // its game address

template <typename T>
void write_game(void* base, std::size_t offset, T value) {
    std::memcpy(static_cast<std::uint8_t*>(base) + offset, &value, sizeof(value));
}

// Puts the stand-in in an item overlay's empty slot 0 with its first mesh's colour (`color`).
bool lend_stand_in(std::uint8_t* widget, std::uint32_t& color) {
    if (read_game<std::uint32_t>(widget, kWidgetMeshes) != 0) return false;
    for (std::size_t slot = 1; slot < kWidgetMeshCount; ++slot) {
        const std::uint32_t mesh = read_game<std::uint32_t>(widget, kWidgetMeshes + slot * sizeof(std::uint32_t));
        if (mesh == 0) continue;
        const auto* const first = reinterpret_cast<const std::uint8_t*>(mesh);
        color = read_game<std::uint32_t>(first, kMeshColor);
        write_game(g_overlay_stand_in, kMeshColor, color);
        write_game(widget, kWidgetMeshes, g_overlay_stand_in_address);
        return true;
    }
    return false;
}

void return_stand_in(std::uint8_t* widget, std::uint32_t lent_color) {
    write_game<std::uint32_t>(widget, kWidgetMeshes, 0);
    const auto color = read_game<std::uint32_t>(g_overlay_stand_in, kMeshColor);
    if (color == lent_color) return;
    for (std::size_t slot = 1; slot < kWidgetMeshCount; ++slot) {
        const std::uint32_t mesh = read_game<std::uint32_t>(widget, kWidgetMeshes + slot * sizeof(std::uint32_t));
        if (mesh == 0) continue;
        auto* const item_mesh = reinterpret_cast<std::uint8_t*>(mesh);
        write_game(item_mesh, kMeshColor, color);
    }
}

// The image widget behind a presentation's overlay `object`, or null for any other widget.
std::uint8_t* image_overlay(const void* container, int object) {
    const auto* const objects = reinterpret_cast<const std::uint8_t*>(read_game<std::uint32_t>(container, 0));
    auto* const widget = reinterpret_cast<std::uint8_t*>(
        read_game<std::uint32_t>(objects, static_cast<std::size_t>(object) * sizeof(std::uint32_t)));
    return read_game<std::uint32_t>(widget, 0) == g_image_widget_vtable ? widget : nullptr;
}

// The originals are called by name: ARM64's object build adapts each original slot's calls.
void replacement_set_object_color(void* container, int object, std::uint32_t color) {
    std::uint8_t* const widget = image_overlay(container, object);
    std::uint32_t lent_color = 0;
    const bool item = widget != nullptr && lend_stand_in(widget, lent_color);
    reinterpret_cast<SetObjectColor>(g_original_set_object_color)(container, object, color);
    if (item) return_stand_in(widget, lent_color);
}

void replacement_set_object_alpha(void* container, int object, std::uint32_t alpha) {
    std::uint8_t* const widget = image_overlay(container, object);
    std::uint32_t lent_color = 0;
    const bool item = widget != nullptr && lend_stand_in(widget, lent_color);
    reinterpret_cast<SetObjectColor>(g_original_set_object_alpha)(container, object, alpha);
    if (item) return_stand_in(widget, lent_color);
}

void replacement_image_widget_tick(void* widget, float seconds) {
    auto* const bytes = static_cast<std::uint8_t*>(widget);
    std::uint32_t lent_color = 0;
    const bool item = lend_stand_in(bytes, lent_color);
    reinterpret_cast<ImageWidgetTick>(g_original_image_widget_tick)(widget, seconds);
    if (item) return_stand_in(bytes, lent_color);
}

// rglWidget_base::calculate_size_from_meshes (0x1337e4, vtable slot 9) sizes a widget, and so its
// touch area, from mesh slots 0, 3, 4 and 5; PC measures slots 0..5. An item overlay's meshes sit
// in slots 1..3, so most items had no size and could not be tapped (Perisno's armour crafting
// picks a prototype by tapping the item). Fix: during the call, slot 1 and 2 meshes move into empty
// measured slots. The colour stand-in is no mesh (image widget tick measures during size
// animations), so it is left out.
constexpr std::uintptr_t kSizeFromMeshesOffset = 0x001337E4;  // rglWidget_base::calculate_size_from_meshes()
using SizeFromMeshes = void (*)(void* widget);
void* g_original_size_from_meshes = nullptr;

void replacement_size_from_meshes(void* widget) {
    auto* const bytes = static_cast<std::uint8_t*>(widget);
    const auto slot_offset = [](std::size_t slot) { return kWidgetMeshes + slot * sizeof(std::uint32_t); };
    const bool stand_in = g_overlay_stand_in_address != 0 &&
                          read_game<std::uint32_t>(bytes, kWidgetMeshes) == g_overlay_stand_in_address;
    if (stand_in) write_game<std::uint32_t>(bytes, kWidgetMeshes, 0);
    constexpr std::size_t kMeasured[] = {0, 3, 4, 5};
    std::size_t lent[2] = {};  // measured slots now holding slot 1 and 2's meshes
    std::size_t lent_count = 0, next = 0;
    for (std::size_t slot = 1; slot <= 2; ++slot) {
        const std::uint32_t mesh = read_game<std::uint32_t>(bytes, slot_offset(slot));
        if (mesh == 0) continue;
        while (next < 4 && read_game<std::uint32_t>(bytes, slot_offset(kMeasured[next])) != 0) ++next;
        if (next == 4) break;
        lent[lent_count++] = kMeasured[next];
        write_game(bytes, slot_offset(kMeasured[next++]), mesh);
    }
    reinterpret_cast<SizeFromMeshes>(g_original_size_from_meshes)(widget);
    for (std::size_t i = 0; i < lent_count; ++i) write_game<std::uint32_t>(bytes, slot_offset(lent[i]), 0);
    if (stand_in) write_game(bytes, kWidgetMeshes, g_overlay_stand_in_address);
}

// Face_instance::build_meta_mesh (0x102f90) gets the skin's hair and beard materials by
// name (skins.txt). Native's list names hair_red, hair_brunette, beard_red... that no
// resource has, PC or Android; rglResource_manager::get_material (0x1f6840) answers a miss
// with "default", drawn as an empty texture. A missing hair_/beard_ material is answered
// with hair_blonde/beard_blonde (the hair colour is a tint on top), logged once per name.
// Terrain_generator::setup_grass_entities (0x114440) asks for grass_no_shadow;
// 1257AD Enhanced Edition's env_materials.brf registers g_grass_no_shadow.
// Accept either spelling on a miss so a replacement BRF can supply either name.
constexpr std::uintptr_t kGetMaterialOffset = 0x001F6840;  // rglResource_manager::get_material(rglString const&)
using GetMaterial = void* (*)(void* manager, const void* name);
void* g_original_get_material = nullptr;
std::mutex g_material_warning_mutex;
std::unordered_set<std::string> g_warned_materials;

bool anno_module_loaded() {
    const char* const folder = module_resources::module_folder();
    if (folder == nullptr) return false;
    std::string_view module(folder);
    if (!module.empty() && module.back() == '/') module.remove_suffix(1);
    const auto slash = module.rfind('/');
    if (slash != std::string_view::npos) module.remove_prefix(slash + 1);
    return module == "1257ADEE" || module == "1257AD - Enhanced Edition" ||
           module == "1257AD Enhanced Edition";
}

bool material_registered(const char* name) {
    using module_resources::Kind;
    for (std::size_t index = 0, total = module_resources::count(Kind::Material); index < total; ++index) {
        const char* const text = module_resources::name(module_resources::entry(Kind::Material, index));
        if (text != nullptr && std::strcmp(text, name) == 0) return true;
    }
    return false;
}

void* replacement_get_material(void* manager, const void* name) {
    const auto original = reinterpret_cast<GetMaterial>(g_original_get_material);
    const char* const text = module_resources::string_text(name);
    if (text == nullptr) return original(manager, name);

    const char* fallback = nullptr;
    if (std::strncmp(text, "hair_", 5) == 0) {
        fallback = "hair_blonde";
    } else if (std::strncmp(text, "beard_", 6) == 0) {
        fallback = "beard_blonde";
    } else if (std::strcmp(text, "grass_no_shadow") == 0 && anno_module_loaded()) {
        fallback = "g_grass_no_shadow";
    } else if (std::strcmp(text, "g_grass_no_shadow") == 0 && anno_module_loaded()) {
        fallback = "grass_no_shadow";
    }
    if (fallback == nullptr || std::strcmp(text, fallback) == 0 || material_registered(text) ||
        !material_registered(fallback)) {
        return original(manager, name);
    }
    {
        std::lock_guard<std::mutex> lock(g_material_warning_mutex);
        if (g_warned_materials.insert(text).second) {
            __android_log_print(ANDROID_LOG_WARN, kLogTag, "material %s is missing: using %s", text, fallback);
        }
    }
    alignas(8) std::uint8_t spelled[module_resources::kStringSize];
    module_resources::make_string(spelled, fallback);
    void* const result = original(manager, spelled);
    module_resources::destroy_string(spelled);
    return result;
}

// ---- Uncaught exceptions ----------------------------------------------------------
//
// An exception nothing catches ends in __gnu_cxx::__verbose_terminate_handler (0x352c34),
// which names the type on stderr only, so a crash report shows a bare SIGABRT (joining a
// server, 2026-11-04). The type's (mangled) name is logged first, then the handler goes on.
constexpr std::uintptr_t kTerminateHandlerOffset = 0x00352C34;  // __gnu_cxx::__verbose_terminate_handler()
constexpr std::uintptr_t kCurrentExceptionTypeOffset = 0x003915AC;  // __cxa_current_exception_type()
constexpr std::size_t kTypeInfoName = 0x4;  // std::type_info: vtable, then the name (game pointer)

using TerminateHandler = void (*)();
using CurrentExceptionType = const void* (*)();
void* g_original_terminate_handler = nullptr;
CurrentExceptionType g_current_exception_type = nullptr;

void replacement_terminate_handler() {
    const void* const type = g_current_exception_type();
    const std::uint32_t name = type != nullptr ? read_game<std::uint32_t>(type, kTypeInfoName) : 0;
    __android_log_print(ANDROID_LOG_ERROR, kLogTag, "uncaught exception: %s",
                        name != 0 ? reinterpret_cast<const char*>(modframework::Runtime::instance().game_memory_base() + name)
                                  : "(none)");
    reinterpret_cast<TerminateHandler>(g_original_terminate_handler)();
}

// ---- Party start-up -----------------------------------------------------------------
//
// Bug: Party::start_up (0x1c0bcc) sets the fields around +0x532c (the
// territory word +0x5324, 5.0 at +0x5328, -1 at +0x5330) but leaves +0x532c as
// it was. PC 1.168 clears it there (1.168 +0x5314, 1.158 +0x5310; Android's
// party is 0x1c bytes further on in that block).
//
// Fix: the field is cleared after the game's start-up.

constexpr std::uintptr_t kPartyStartUpOffset = 0x001C0BCC;  // Party::start_up()
constexpr std::size_t kPartyUnsetField = 0x532C;

using PartyStartUp = void (*)(void* party);

void* g_original_party_start_up = nullptr;

void replacement_party_start_up(void* party) {
    reinterpret_cast<PartyStartUp>(g_original_party_start_up)(party);
    const std::int32_t zero = 0;
    std::memcpy(static_cast<std::uint8_t*>(party) + kPartyUnsetField, &zero, sizeof(zero));
}

// ---- Bones --------------------------------------------------------------------
//
// Bug: rglSkeleton::reloc_meta_mesh_to_bone (0x72a6c) and add_meta_mesh_to_bone
// (0xe9eb8) use their bone index as an offset into the skeleton's bone array
// (0x214 bytes per bone) with no range check. Item_kind::get_holster_frame
// answers "no holster frame" with bone -1, and Agent::update_weapon_meshes and
// the lancer weapon offset code pass that on. Bone -1 lies just before the
// array, over the allocator's bookkeeping: the bone's mesh vector is read from
// there, written, and on growth an arbitrary word is freed. The attach
// function's callers also pass fixed bone numbers (up to 19) whatever the
// skeleton, which a module's smaller skeleton cannot hold.
//
// Fix: the bone count is read from the array cookie just before the first
// bone; an index outside it is logged and ignored, leaving the mesh where it
// was (the caller still owns and later frees it).

bool valid_bone(void* skeleton, const int* bone) {
    if (skeleton == nullptr || bone == nullptr) return false;
    const auto* bones =
        *reinterpret_cast<const std::uint8_t* const*>(static_cast<std::uint8_t*>(skeleton) + kSkeletonBones);
    if (bones == nullptr) return false;
    std::uint32_t count = 0;
    std::memcpy(&count, bones - sizeof(count), sizeof(count));
    if (*bone >= 0 && static_cast<std::uint32_t>(*bone) < count) return true;
    if (g_rejected_bones.fetch_add(1) < kLoggedRejects) {
        __android_log_print(ANDROID_LOG_WARN, kLogTag, "mesh for bone %d ignored (skeleton has %u)", *bone,
                            count);
    }
    return false;
}

void replacement_reloc_meta_mesh(void* skeleton, const int* bone, void* meta_mesh, const void* frame) {
    if (!valid_bone(skeleton, bone)) return;
    reinterpret_cast<RelocMetaMesh>(g_original_reloc_meta_mesh)(skeleton, bone, meta_mesh, frame);
}

void replacement_add_meta_mesh(void* skeleton, const int* bone, void* meta_mesh) {
    if (!valid_bone(skeleton, bone)) return;
    reinterpret_cast<AddMetaMesh>(g_original_add_meta_mesh)(skeleton, bone, meta_mesh);
}

// ---- Shaders ------------------------------------------------------------------
//
// Bug: rglOpenGL_effect's constructor (0x1e2a24) builds every shader program,
// at start and again on each GL context restore (after the app is resumed).
// For each program it reads the vertex and fragment GLSL files into new[]
// buffers (load_glsl_from_file), hands them to glShaderSource and drops them,
// so the full shader text leaks on every build. It also never deletes the two
// shader objects, so they survive their program in the driver.
//
// Fix: while the constructor runs, the text passed to glShaderSource is freed
// once GL has copied it. Keep attached shaders until their program has linked
// or is deleted, then flag them for deletion with their program. Compilation
// may be deferred by another mod: the Android emulator reports compile/link
// failure when an attached shader is flagged before it has been compiled.
// Track ownership at attachment, so cleanup also works when a deferred link
// completes after this constructor's hook has returned.

void release_program_shaders(ThreadState& state, GLuint program) {
    const auto found = state.program_shaders.find(program);
    if (found == state.program_shaders.end()) return;
    const std::vector<GLuint> shaders = std::move(found->second);
    state.program_shaders.erase(found);
    for (const GLuint shader : shaders) glDeleteShader(shader);
}

void* replacement_effect_constructor(void* effect, int type) {
    auto& state = modframework::thread_state<ThreadState>();
    const bool was_building = state.building_effect;
    state.building_effect = true;
    void* const result = reinterpret_cast<EffectConstructor>(g_original_effect_constructor)(effect, type);
    state.building_effect = was_building;
    return result;
}

void gl_shader_source(GLuint shader, GLsizei count, const GLchar* const* strings, const GLint* lengths);
void gl_attach_shader(GLuint program, GLuint shader);
void gl_get_program_iv(GLuint program, GLenum name, GLint* value);
void gl_delete_program(GLuint program);
using ShaderSourceHook = modding::Hook<&gl_shader_source>;
using AttachShaderHook = modding::Hook<&gl_attach_shader>;
using GetProgramIvHook = modding::Hook<&gl_get_program_iv>;
using DeleteProgramHook = modding::Hook<&gl_delete_program>;

void gl_shader_source(GLuint shader, GLsizei count, const GLchar* const* strings, const GLint* lengths) {
    auto& state = modframework::thread_state<ThreadState>();
    ShaderSourceHook::previous(shader, count, strings, lengths);
    // GL has copied the text; the effect only drops its load_glsl_from_file buffer.
    if (state.building_effect && g_delete_array != nullptr && count == 1 && strings != nullptr &&
        strings[0] != nullptr) {
        g_delete_array(const_cast<GLchar*>(strings[0]));
    }
}

void gl_attach_shader(GLuint program, GLuint shader) {
    auto& state = modframework::thread_state<ThreadState>();
    AttachShaderHook::previous(program, shader);
    if (state.building_effect) state.program_shaders[program].push_back(shader);
}

void gl_get_program_iv(GLuint program, GLenum name, GLint* value) {
    GetProgramIvHook::previous(program, name, value);
    if (name == GL_LINK_STATUS && value != nullptr && *value == GL_TRUE) {
        auto& state = modframework::thread_state<ThreadState>();
        release_program_shaders(state, program);
    }
}

void gl_delete_program(GLuint program) {
    auto& state = modframework::thread_state<ThreadState>();
    release_program_shaders(state, program);
    DeleteProgramHook::previous(program);
}

// ---- Window stack -------------------------------------------------------------
//
// Bug: Game_screen::pop_active_window (0x26bc44) deactivates the window on top
// of its window stack (a deque) and removes it, without checking that the
// stack holds one. Group_window::check can call it twice in one pass. On an
// empty stack it reads a window index from outside the deque and calls through
// whatever pointer that selects.
//
// Fix: a pop on an empty stack does nothing.

void replacement_pop_active_window(void* screen) {
    const auto* bytes = static_cast<const std::uint8_t*>(screen);
    if (*reinterpret_cast<void* const*>(bytes + kStackStartCur) ==
        *reinterpret_cast<void* const*>(bytes + kStackFinishCur)) {
        if (!g_logged_pop.exchange(true)) {
            __android_log_print(ANDROID_LOG_WARN, kLogTag, "pop of an empty window stack skipped");
        }
        return;
    }
    reinterpret_cast<PopActiveWindow>(g_original_pop_active_window)(screen);
}

// ---- New-game wizard ----------------------------------------------------------
//
// Bug: Character_window::activate (0x2b54ac) starts the new-game wizard (the
// saving-policy question, a yes/no dialog, Face_gen, then the start menu) when
// the window's first-show flag (+0x8) is 0: it sets the wizard stage (+0x468)
// to 0 and the flag to 1. Game::start_new (0x30c74c) clears that flag on all
// windows, and Loading_window::do_load runs it for every load except a saved
// game's (mode 1): a new game, a quick or custom battle, multiplayer. A new
// game reaches the character screen only after its start menus. So a saved
// game loaded after one of those loads that never reached that screen (a new
// game left at its Welcome menu, a quick battle), or after a wizard left
// half done, still has the wizard armed. Its first character screen then asks
// for the saving policy, opens Face_gen and ends on a Welcome menu without options.
//
// Fix: while the last load was a saved game, the character screen opens with
// the wizard off. Loading_window keeps the last load's mode until the next load.

void replacement_character_activate(void* window) {
    const auto* loading = reinterpret_cast<const std::uint8_t*>(
        static_cast<std::uintptr_t>(field<std::uint32_t>(g_game_screen, kLoadingWindowSlot)));
    if (loading != nullptr && field<std::int32_t>(loading, kLoadingMode) == kLoadSavedGame) {
        auto* bytes = static_cast<std::uint8_t*>(window);
        *reinterpret_cast<std::int32_t*>(bytes + kCharacterFirstShow) = 1;
        *reinterpret_cast<std::int32_t*>(bytes + kCharacterWizardStage) = kWizardOff;
    }
    reinterpret_cast<CharacterActivate>(g_original_character_activate)(window);
}

// ---- Resource reset -----------------------------------------------------------
//
// Bug: rglResource_manager::reset (0x1f3fe0), which RestartCleanup runs on every
// multiplayer join to reload the module, destroys each block of loaded
// resources (list at manager+0x4ac) as an array of the base class: it steps a
// fixed 0xa0 bytes and runs only the base destructor, which frees the name
// string. GCC's delete[] follows the pointer's static type; the PC build's
// MSVC one dispatches to the real class. So on Android:
//   - meshes, bodies and skeletons never free their own heap (every vertex,
//     face and animation array of the module is lost on each join);
//   - past the first element, the string destructor runs at offsets that are
//     not strings and frees whatever word it finds there: a heap corruption or
//     an allocator abort, depending on the data.
//
// Fix: before reset runs, every block is taken out of its list node, so reset
// skips it. Afterwards, meshes, bodies, skeleton models and skeleton animations
// get their own destructors: the class is found from the vtable and the stride
// from the array cookie, and both must match the loader's. Then every block is
// freed. Blocks stay allocated until all destructors have run, because meshes
// still release their materials. Materials, shaders and textures are not
// destroyed: they own only their names, and their destructors juggle the
// render locks, expecting a caller that holds them.

// Runs the real destructors of a block's elements when their class owns heap;
// returns how many ran.
unsigned destroy_owned_elements(std::uint8_t* elements) {
    std::uint32_t size = 0;
    std::uint32_t count = 0;
    std::memcpy(&size, elements - kArrayCookie, sizeof(size));
    std::memcpy(&count, elements - kArrayCookie + sizeof(size), sizeof(count));
    if (count == 0) return 0;
    // The object's first word: a pointer slot read as one (4 bytes in the game).
    const auto vtable_of = [](const std::uint8_t* object) { return *reinterpret_cast<const void* const*>(object); };
    const void* vtable = vtable_of(elements);
    std::size_t kind = 0;
    while (kind < kOwnedResourceCount &&
           (g_owned_vtables[kind] != vtable || kOwnedResources[kind].size != size)) {
        ++kind;
    }
    if (kind == kOwnedResourceCount) return 0;
    unsigned destroyed = 0;
    for (std::uint32_t index = count; index-- > 0;) {  // reverse order, as delete[] does
        std::uint8_t* const element = elements + static_cast<std::size_t>(index) * size;
        if (vtable_of(element) != g_owned_vtables[kind]) continue;
        reinterpret_cast<Destructor>((*reinterpret_cast<void***>(element))[0])(element);
        ++destroyed;
    }
    return destroyed;
}

void replacement_resource_reset(void* manager) {
    engine_recompile::clear_animation_timelines();
    auto* const head = static_cast<std::uint8_t*>(manager) + kResourceBlocks;
    std::vector<std::uint8_t*> blocks;
    for (auto* node = *reinterpret_cast<std::uint8_t**>(head); node != head;
         node = *reinterpret_cast<std::uint8_t**>(node)) {
        auto*& elements = *reinterpret_cast<std::uint8_t**>(node + kNodeElements);
        if (elements == nullptr) continue;
        blocks.push_back(elements);
        elements = nullptr;  // reset skips an empty node's block
    }
    // Meta meshes and registries go first, as before; every block stays
    // allocated until all destructors ran (meshes still release materials).
    reinterpret_cast<ResourceReset>(g_original_resource_reset)(manager);
    unsigned destroyed = 0;
    for (std::uint8_t* elements : blocks) destroyed += destroy_owned_elements(elements);
    for (std::uint8_t* elements : blocks) g_delete_array(elements - kArrayCookie);
    if (!blocks.empty()) {
        __android_log_print(ANDROID_LOG_INFO, kLogTag, "resource reset: %zu blocks freed, %u resources destroyed",
                            blocks.size(), destroyed);
    }
}

// ---- Input and frame threads --------------------------------------------------
//
// Bug: Android input is handled on the app's main thread (android_main's looper
// runs the glue's input source 0x33974c, which calls android_handle_input
// 0x2549d0), while the game frame runs on a thread of its own
// (Render3DEnvironment_thread, CMyD3DApplication::FrameMove 0x25861c). Both use
// rgl_keys with no lock. The input side appends to its event vectors (the key
// queue at +0xc08, each finger's events at +0xc28) and writes touch positions
// and flags; the frame reads the same vectors and then empties them by setting
// end = begin. An append that grows a vector frees the old buffer and stores a
// new begin; when the frame's end = begin falls in between, end points into
// the freed buffer, the next append copies a garbage length and the frame walks
// past the buffer. Smaller overlaps drop or repeat events; a lost key release
// leaves the key held.
//
// Fix: one lock around each batch of input events and around each frame update,
// so rgl_keys only changes between frames. Neither side waits long: after
// kInputWait (a scene load inside one frame) events are handled as before, so
// the main thread keeps answering Android.

constexpr auto kInputWait = std::chrono::milliseconds(250);
std::timed_mutex g_input_mutex;

void note_input_wait() {
    if (!g_logged_input_wait.exchange(true)) {
        __android_log_print(ANDROID_LOG_INFO, kLogTag, "long frame: input handled without waiting for it");
    }
}

void replacement_process_input(void* app, void* source) {
    std::unique_lock<std::timed_mutex> lock(g_input_mutex, kInputWait);
    if (!lock.owns_lock()) note_input_wait();
    reinterpret_cast<ProcessInput>(g_original_process_input)(app, source);
}

int replacement_frame_move(void* application) {
    std::unique_lock<std::timed_mutex> lock(g_input_mutex, kInputWait);
    return reinterpret_cast<FrameMove>(g_original_frame_move)(application);
}

// ---- Thread stacks --------------------------------------------------------------
//
// Bug: rgl_begin_thread (0x1ceb04) takes a stack size, as Windows'
// _beginthreadex does, but the Android port drops it and calls pthread_create
// with no attributes, so every game thread gets bionic's 1 MiB default. Run asks
// 8 MiB for the frame thread (0xcb6dc), and Stats_window::check (0x28e84c)
// alone reserves 1.13 MiB of locals there. Opening the character's Stats page
// moves the stack pointer past the stack, and its next call faults on its first
// push (SIGSEGV, "stack pointer is in a non-existent map"). That call is
// rglWidget_gamepad_controller::update, or the touch mods' hook of it, so the
// crash is reported in whichever library's code ran first.
//
// Fix: start the thread with the size asked, never below the default (the
// network threads ask 256 KiB and have always had 1 MiB).

#if !defined(MF_TRANSLATED_ARM64)
// The translated runtime owns guest thread creation and stack allocation.
constexpr std::uintptr_t kBeginThreadOffset = 0x001CEB04;  // pthread_t rgl_begin_thread(main, stack size, argument)

using ThreadMain = void* (*)(void*);
using BeginThread = pthread_t (*)(ThreadMain main, unsigned stack_size, void* argument);
void* g_original_begin_thread = nullptr;

pthread_t replacement_begin_thread(ThreadMain main, unsigned stack_size, void* argument) {
    pthread_attr_t attributes;
    if (pthread_attr_init(&attributes) != 0) {
        return reinterpret_cast<BeginThread>(g_original_begin_thread)(main, stack_size, argument);
    }
    std::size_t default_size = 0;
    pthread_t thread = 0;
    const bool created = pthread_attr_getstacksize(&attributes, &default_size) == 0 &&
                         pthread_attr_setstacksize(&attributes, std::max<std::size_t>(stack_size, default_size)) == 0 &&
                         pthread_create(&thread, &attributes, main, argument) == 0;
    pthread_attr_destroy(&attributes);
    return created ? thread : reinterpret_cast<BeginThread>(g_original_begin_thread)(main, stack_size, argument);
}

#else
constexpr std::uintptr_t kBeginThreadOffset = 0x001CEB04;
void* g_original_begin_thread = nullptr;
std::uint32_t replacement_begin_thread(std::uint32_t entry, unsigned stack_size, std::uint32_t argument) {
    return modding::create_game_thread(entry, stack_size, argument);
}
#endif  // !MF_TRANSLATED_ARM64

// ---- Code patches ---------------------------------------------------------------

struct Patch {
    std::uintptr_t offset;
    std::uint8_t expected[48];
    std::uint8_t replacement[48];
    std::size_t size;
};

// Tactical_window::check selects controller state 1 for every running presentation
// except Native's hardcoded ids 11/12. PW's persistent HUDs, and other Native
// versions' polls, have different ids: movement/attack/look require state 3 and
// stop even though mouse_visible correctly ignores these read-only overlays.
// Inspect flag bit 0 instead, as mouse_visible does. After skipping read-only
// flags, the old comparison with id 11 always differs (remaining flags are even),
// so its existing path marks every interactive presentation as blocking.
// Keep the stock menu, game-mode and final chat-presentation decisions intact.
constexpr Patch kPresentationInputPatches[] = {
    {0x002C8BB8, {0x0C, 0x60, 0x96, 0xE5}, {0x10, 0x60, 0xD6, 0xE5}, 4},  // ldr id -> ldrb flags
    {0x002C8BBC, {0x0C, 0x00, 0x56, 0xE3}, {0x01, 0x00, 0x16, 0xE3}, 4},  // cmp id,12 -> tst flags,1
    {0x002C8BC0, {0x03, 0x00, 0x00, 0x0A}, {0x03, 0x00, 0x00, 0x1A}, 4},  // skip every read-only overlay
};

// Statement_block::read (0xca808) reads each operation's operand count from the module
// file, then that many operands into its 16 slots (+0x10, 8 bytes each), unchecked. A
// damaged scripts.txt (2026-12-13: an operation with more than 16) wrote past the block's
// operation array, and the loader crashed in rglIO_text_stream::operator>> naming no file.
// The operand loop now counts the file's operands down: all are still read, so the stream
// stays in step, but only the last 16 are stored. The count stays as read, for Script
// Operations' load check, which names the file.
constexpr Patch kOperandBoundPatch[] = {
    {0x000CA8D8,
     {0x08, 0x00, 0x96, 0xE5, 0x01, 0x00, 0x50, 0xE3, 0x0B, 0x00, 0x00, 0xBA, 0x10, 0x60, 0x86, 0xE2,
      0x00, 0x50, 0xA0, 0xE3, 0x00, 0x00, 0x94, 0xE5, 0x06, 0x10, 0xA0, 0xE1, 0x44, 0x20, 0x90, 0xE5,
      0x04, 0x00, 0xA0, 0xE1, 0x32, 0xFF, 0x2F, 0xE1, 0x08, 0x60, 0x86, 0xE2, 0x01, 0x50, 0x85, 0xE2},
     // ldr r5,[r7]; add r6,#16; loop: subs r5,#1; blt done; (stream >> long long) into r6;
     // cmp r5,#16; addlt r6,#8; b loop
     {0x00, 0x50, 0x97, 0xE5, 0x10, 0x60, 0x86, 0xE2, 0x01, 0x50, 0x55, 0xE2, 0x0A, 0x00, 0x00, 0xBA,
      0x00, 0x00, 0x94, 0xE5, 0x06, 0x10, 0xA0, 0xE1, 0x44, 0x20, 0x90, 0xE5, 0x04, 0x00, 0xA0, 0xE1,
      0x32, 0xFF, 0x2F, 0xE1, 0x10, 0x00, 0x55, 0xE3, 0x08, 0x60, 0x86, 0xB2, 0xF5, 0xFF, 0xFF, 0xEA},
     48},
};

// Applies patches in order and stops at the first that is refused.
template <std::size_t Count>
bool apply(const Patch (&patches)[Count]) {
    for (const Patch& patch : patches) {
        bool applied = false;
        if (!modframework::Runtime::instance().patch_built_in_bytes(
                kId, modframework::kGameLibrary, patch.offset, patch.expected, patch.replacement, patch.size,
                &applied) ||
            !applied) {
            return false;
        }
    }
    return true;
}

// Applies patches that are only correct together: when one is refused, the
// ones already applied are put back, so the code is never half changed.
template <std::size_t Count>
bool apply_all(const Patch (&patches)[Count]) {
    auto& runtime = modframework::Runtime::instance();
    for (std::size_t i = 0; i < Count; ++i) {
        bool applied = false;
        if (runtime.patch_built_in_bytes(kId, modframework::kGameLibrary, patches[i].offset, patches[i].expected,
                                         patches[i].replacement, patches[i].size, &applied) &&
            applied) {
            continue;
        }
        while (i-- > 0) {
            bool restored = false;
            runtime.patch_built_in_bytes(kId, modframework::kGameLibrary, patches[i].offset, patches[i].replacement,
                                         patches[i].expected, patches[i].size, &restored);
        }
        return false;
    }
    return true;
}

// ---- DDS mip levels -------------------------------------------------------------
//
// Bug: the stock DDS reader (rglDDS_loader::load_from_file_in_memory 0x1d7370)
// takes the header's mip count as the last level index rather than the number
// of levels, so it decodes one level more than the file holds, reading it past
// the end of the file buffer (1 spare byte) with no length check. Every stock
// texture has a full chain whose header counts its levels, so the extra level
// is 1x1 and 4 to 16 bytes are read past the buffer on each load: garbage
// normally, a crash when the buffer ends at a guard page. A count of 16 or more
// would also write a 17th level past the 16-entry level arrays. The uploader
// (d3dx_create_texture_from_file 0x1dc0fc) repeats the off-by-one and stops
// only at a 0x0 level, so a partial chain would upload that garbage level too.
//
// Fix: the loop tests compare the next level with the count (uploaders 0x1dc2e4
// and 0x1dc49c, decoder 0x1d7a20) and the decoder stops before level 16
// (0x1d7a2c); a count of 0 still means one level. The uploaders are patched
// first, so a partial patch never uploads a level that was not decoded.

constexpr Patch kMipLevelPatches[] = {
    {0x001DC2E4, {0x02, 0x00, 0x54, 0xE1}, {0x02, 0x00, 0x50, 0xE1}, 4},  // cmp r4, r2 -> cmp r0, r2
    {0x001DC49C, {0x01, 0x00, 0x58, 0xE1}, {0x01, 0x00, 0x50, 0xE1}, 4},  // cmp r8, r1 -> cmp r0, r1
    {0x001D7A20, {0x01, 0x00, 0x50, 0xE1}, {0x01, 0x00, 0x55, 0xE1}, 4},  // cmp r0, r1 -> cmp r5, r1
    {0x001D7A2C, {0xF0, 0xFE, 0xFF, 0xDA}, {0xF0, 0xFE, 0xFF, 0xBA}, 4},  // ble -> blt (next < 16)
};

// ---- Mesh buffers ---------------------------------------------------------------
//
// Bug: rglRenderer::fill_buffers (0x1ed53c) refills a mesh's vertex or index
// buffer by deleting it and generating a new one whenever the mesh grew or its
// last upload was static (index path 0x1ed690, vertex path 0x1ed860), then fills
// the new name with glBufferData. glBufferData alone replaces the store of the
// existing buffer, so every such refill spends a buffer delete and create for
// nothing and churns buffer names for meshes that are rebuilt often.
//
// Fix: both branches jump to the code that records the new size and uploads
// into the mesh's existing buffer. A mesh without a buffer still gets one.

unsigned g_buffer_refill_patches = 0;
constexpr Patch kBufferPatches[] = {
    {0x001ED690, {0x02, 0x00, 0x00, 0x8A}, {0x0C, 0x00, 0x00, 0xEA}, 4},  // bhi delete -> b 0x1ed6c8
    {0x001ED860, {0x02, 0x00, 0x00, 0x8A}, {0x0C, 0x00, 0x00, 0xEA}, 4},  // bhi delete -> b 0x1ed898
};

// ---- Point lights ---------------------------------------------------------------
//
// Bug: rglRenderer::render_rc_hlsl (0x1edfec) uploads point lights from its
// light loop, which starts at the render context's light 1 (light 0 is taken to
// be the sun) and runs only for two lights or more. process_render_record_main
// (0x1efd50) picks point lights from light 0. In a scene without a sun (the
// Notes location picture, tab_center_note_mesh: one point light) the light is
// therefore picked but never uploaded: its colour stays (0,0,0,1), so the
// buildings are never lit, and its position (vLightPosDir, a stack array at
// sp+0x1a8 that nothing initialises) is leftover stack bytes. On ARMv7 they
// happen to be harmless; NaN leftovers (the translated ARM64 build) turn colour
// and alpha to NaN and the picture vanishes.
//
// Fix, positions: the prologue's 16 stores that zero vLightDiffuse
// (0x1ee008..0x1ee044) become block stores that write the same (0,0,0,1)
// entries and put every unwritten light position 2^23 m away, so a light that
// is picked but not uploaded adds next to nothing. r5-r8 and ip are not live
// there (callee-saved, saved by the prologue).
// Fix, sunless scenes: the loop starts at light 0 when light 0 is not a sun
// (type 2), so the uploaded slots match the picked ones and the light shines.
// The loop index r5 counts half steps (index * 2 = type & 2 at the start), which
// turns the type straight into the start index; r6 (bit 0: a sky light was seen)
// takes the type byte, whose bit 0 is clear for both types. The setup only runs
// the loop when the list holds more lights than the start index.

constexpr Patch kPointLightPatches[] = {
    {0x001EE008, {0x68, 0x01, 0x8D, 0xE5}, {0x00, 0x50, 0xA0, 0xE3}, 4},  // mov r5, #0
    {0x001EE00C, {0x6C, 0x01, 0x8D, 0xE5}, {0x00, 0x60, 0xA0, 0xE3}, 4},  // mov r6, #0
    {0x001EE010, {0x70, 0x01, 0x8D, 0xE5}, {0x00, 0x70, 0xA0, 0xE3}, 4},  // mov r7, #0
    {0x001EE014, {0x74, 0x11, 0x8D, 0xE5}, {0xFE, 0x85, 0xA0, 0xE3}, 4},  // mov r8, #1.0f
    {0x001EE018, {0x78, 0x01, 0x8D, 0xE5}, {0x5A, 0xCF, 0x8D, 0xE2}, 4},  // add ip, sp, #0x168
    {0x001EE01C, {0x7C, 0x01, 0x8D, 0xE5}, {0xE0, 0x01, 0xAC, 0xE8}, 4},  // stmia ip!, {r5-r8}: diffuse 0
    {0x001EE020, {0x80, 0x01, 0x8D, 0xE5}, {0xE0, 0x01, 0xAC, 0xE8}, 4},  // diffuse 1
    {0x001EE024, {0x84, 0x11, 0x8D, 0xE5}, {0xE0, 0x01, 0xAC, 0xE8}, 4},  // diffuse 2
    {0x001EE028, {0x88, 0x01, 0x8D, 0xE5}, {0xE0, 0x01, 0xAC, 0xE8}, 4},  // diffuse 3
    {0x001EE02C, {0x8C, 0x01, 0x8D, 0xE5}, {0x4B, 0x54, 0xA0, 0xE3}, 4},  // mov r5, #8388608.0f
    {0x001EE030, {0x90, 0x01, 0x8D, 0xE5}, {0x4B, 0x64, 0xA0, 0xE3}, 4},  // mov r6, #8388608.0f
    {0x001EE034, {0x94, 0x11, 0x8D, 0xE5}, {0x4B, 0x74, 0xA0, 0xE3}, 4},  // mov r7, #8388608.0f
    {0x001EE038, {0x98, 0x01, 0x8D, 0xE5}, {0xE0, 0x01, 0xAC, 0xE8}, 4},  // position 0 (sp+0x1a8)
    {0x001EE03C, {0x9C, 0x01, 0x8D, 0xE5}, {0xE0, 0x01, 0xAC, 0xE8}, 4},  // position 1
    {0x001EE040, {0xA0, 0x01, 0x8D, 0xE5}, {0xE0, 0x01, 0xAC, 0xE8}, 4},  // position 2
    {0x001EE044, {0xA4, 0x11, 0x8D, 0xE5}, {0xE0, 0x01, 0xAC, 0xE8}, 4},  // position 3
};

constexpr Patch kSunlessLightPatches[] = {
    // One checked span: the SUBS/CMP flags must reach every new conditional
    // consumer through the unchanged VFP moves. Exact gap bytes are included
    // so admission and rollback validate the complete dependency together.
    {0x001EE8AC, {0x00, 0x20, 0x41, 0xE0, 0x42, 0x21, 0xA0, 0xE1, 0x02, 0x00, 0x52, 0xE3, 0xB7, 0x00, 0x00, 0x3A, 0x88, 0x8A, 0x9F, 0xED, 0x0E, 0xBA, 0xF2, 0xEE, 0xB3, 0xFA, 0x9F, 0xED, 0x00, 0xAA, 0xF7, 0xEE, 0x48, 0xBA, 0xB0, 0xEE, 0x01, 0x50, 0xA0, 0xE3, 0x4F, 0x9A, 0xF0, 0xEE, 0x00, 0x70, 0xA0, 0xE3},
                 {0x00, 0x20, 0x51, 0xE0, 0x00, 0x50, 0x90, 0x15, 0x00, 0x60, 0xD5, 0x15, 0x02, 0x50, 0x06, 0x12, 0x88, 0x8A, 0x9F, 0xED, 0x0E, 0xBA, 0xF2, 0xEE, 0xB3, 0xFA, 0x9F, 0xED, 0x00, 0xAA, 0xF7, 0xEE, 0x48, 0xBA, 0xB0, 0xEE, 0x85, 0x00, 0x52, 0xE1, 0x4F, 0x9A, 0xF0, 0xEE, 0xAF, 0x00, 0x00, 0x9A}, 48},
    {0x001EE8E8, {0x00, 0x60, 0xA0, 0xE3}, {0x00, 0x70, 0xA0, 0xE3}, 4},  // mov r6 -> mov r7, #0
    {0x001EE8F4, {0x05, 0x81, 0x90, 0xE7}, {0x85, 0x80, 0x90, 0xE7}, 4},  // ldr r8, [r0, r5, lsl #1]
    {0x001EEA54, {0x05, 0x11, 0x90, 0xE7}, {0x85, 0x10, 0x90, 0xE7}, 4},  // ldr r1, [r0, r5, lsl #1]
    {0x001EEA98, {0x01, 0x50, 0x85, 0xE2}, {0x02, 0x50, 0x85, 0xE2}, 4},  // add r5, r5, #2
    {0x001EEAA0, {0x42, 0x01, 0x55, 0xE1}, {0xC2, 0x00, 0x55, 0xE1}, 4},  // cmp r5, r2, asr #1
};

// ---- Map compass ----------------------------------------------------------------
//
// Bug: the world map's compass (mesh "compass", entity made by Game::launch
// 0x30e114) shows its dial but no needle. Its material ("compass", flags
// 0x07000011) draws without a depth test, so its triangles paint over each
// other in list order. PC's user_interface_b.brf lists them frame, dial,
// needle; Android's converted copy has the same triangles listed top first, so
// the dial covers the needle.
//
// Fix: when rglMesh::read (0x1dd1c8) has read a mesh named "compass", its
// triangles are stably sorted by their highest corner, lowest first, which
// draws exactly what PC's order draws. Copies share or copy these faces, and
// buffers are filled only when a mesh is first drawn (fill_buffers).

constexpr std::uintptr_t kMeshReadOffset = 0x001DD1C8;  // rglMesh::read(rglIO_Stream&, int)
constexpr char kCompassMesh[] = "compass";
// rglMesh: name (rglString: characters at +4, length at +0xc), corners
// (72 bytes, position index u16 at +0x38), positions (24 bytes, x y z first)
// and faces (three u16 corner indices); vectors are {begin, end, capacity}.
constexpr std::size_t kMeshNameChars = 0x08;
constexpr std::size_t kMeshNameLength = 0x10;
constexpr std::size_t kMeshCorners = 0x154;
constexpr std::size_t kCornerSize = 0x48;
constexpr std::size_t kCornerPosition = 0x38;
constexpr std::size_t kMeshPositions = 0x16C;
constexpr std::size_t kPositionSize = 0x18;
constexpr std::size_t kPositionZ = 0x8;
constexpr std::size_t kMeshFaces = 0x184;

using MeshRead = int (*)(void* mesh, void* stream, int version);

struct MeshFace {
    std::uint16_t corners[3];
};

template <typename T>
T* vector_begin(void* object, std::size_t offset) {
    return *reinterpret_cast<T**>(static_cast<std::uint8_t*>(object) + offset);
}

std::size_t vector_bytes(void* object, std::size_t offset) {
    const auto* const fields = reinterpret_cast<std::uint8_t* const*>(static_cast<std::uint8_t*>(object) + offset);
    return static_cast<std::size_t>(fields[1] - fields[0]);
}

bool is_compass(void* mesh) {
    const auto* const base = static_cast<std::uint8_t*>(mesh);
    const char* const chars = *reinterpret_cast<const char* const*>(base + kMeshNameChars);
    const std::int32_t length = *reinterpret_cast<const std::int32_t*>(base + kMeshNameLength);
    return chars != nullptr && length == static_cast<std::int32_t>(sizeof(kCompassMesh) - 1) &&
           std::memcmp(chars, kCompassMesh, sizeof(kCompassMesh) - 1) == 0;
}

void paint_bottom_up(void* mesh) {
    const std::uint8_t* const corners = vector_begin<std::uint8_t>(mesh, kMeshCorners);
    const std::uint8_t* const positions = vector_begin<std::uint8_t>(mesh, kMeshPositions);
    MeshFace* const faces = vector_begin<MeshFace>(mesh, kMeshFaces);
    const std::size_t corner_count = vector_bytes(mesh, kMeshCorners) / kCornerSize;
    const std::size_t position_count = vector_bytes(mesh, kMeshPositions) / kPositionSize;
    const std::size_t face_count = vector_bytes(mesh, kMeshFaces) / sizeof(MeshFace);
    const auto top = [&](const MeshFace& face) {
        float highest = -1e30f;
        for (const std::uint16_t corner : face.corners) {
            if (corner >= corner_count) return highest;
            const std::uint16_t position =
                *reinterpret_cast<const std::uint16_t*>(corners + corner * kCornerSize + kCornerPosition);
            if (position >= position_count) return highest;
            highest = std::max(highest,
                               *reinterpret_cast<const float*>(positions + position * kPositionSize + kPositionZ));
        }
        return highest;
    };
    std::stable_sort(faces, faces + face_count,
                     [&](const MeshFace& a, const MeshFace& b) { return top(a) < top(b); });
}

int replacement_mesh_read(void* mesh, void* stream, int version) {
    const int result = reinterpret_cast<MeshRead>(g_original_mesh_read)(mesh, stream, version);
    if (is_compass(mesh)) paint_bottom_up(mesh);
    return result;
}

// ---- One-frame animations ---------------------------------------------------------
//
// Bug: a skeleton animation's rotation and position tracks (rglIpo, read by
// operator>> 0x1ff7a8 / 0x1ff6b0 into new[] arrays of exactly count keys and
// values) always interpolate between a key and the next one:
// rglIpo::get_interval_key (0x20aad0, 0x20afc8) clamps to the last key, picks
// interval 0 and divides by keys[1] - keys[0], and the evaluators blend
// values[0] with values[1]. A BRF animation with one frame has one key, so
// both reads land past the arrays in whatever the heap holds there; a zero
// there makes 0/0, and the NaN pose makes the agent (a rider in a one-frame
// riding animation) disappear. PC plays the same files.
//
// Fix: when rglSkeleton_anim::read (0x1fada0) has read an animation, each
// one-key track becomes two keys a frame apart holding the same value, in
// arrays from the game's new[] (the track's owner frees them with delete[]).
// Every reader then finds a real interval and the pose stays that one frame.

constexpr std::uintptr_t kSkeletonAnimReadOffset = 0x001FADA0;  // rglSkeleton_anim::read(rglIO_Stream&)
constexpr std::uintptr_t kNewArrayOffset = 0x00352714;          // the game's operator new[]
constexpr std::size_t kAnimBones = 0xA0;  // vector<rglBone_anim> {begin, end}: game addresses
constexpr std::size_t kAnimRoot = 0xB0;   // rglIpo<rglVec3>: the root's positions
constexpr std::size_t kBoneAnimSize = 28;
constexpr std::size_t kBoneAnimTracks[] = {0, 12};  // rglIpo<rglQuaternion>, rglIpo<rglVec3>
// rglIpo<T>: values (16 bytes each) at +0, int frame keys at +4, count at +8.
constexpr std::size_t kIpoValues = 0x0;
constexpr std::size_t kIpoKeys = 0x4;
constexpr std::size_t kIpoCount = 0x8;
constexpr std::size_t kIpoValueSize = 16;

using SkeletonAnimRead = void (*)(void* anim, void* stream);
using NewArray = std::uint32_t (*)(unsigned size);  // a game address

void* g_original_skeleton_anim_read = nullptr;
NewArray g_new_array = nullptr;

void pad_single_key(std::uint8_t* ipo, std::uintptr_t base) {
    if (read_game<std::int32_t>(ipo, kIpoCount) != 1) return;
    const std::uint32_t old_keys = read_game<std::uint32_t>(ipo, kIpoKeys);
    const std::uint32_t old_values = read_game<std::uint32_t>(ipo, kIpoValues);
    if (old_keys == 0 || old_values == 0) return;
    const std::uint32_t keys = g_new_array(2 * sizeof(std::int32_t));
    const std::uint32_t values = g_new_array(2 * kIpoValueSize);
    if (keys == 0 || values == 0) return;
    const auto* const key_bytes = reinterpret_cast<const std::uint8_t*>(base + old_keys);
    const auto* const value_bytes = reinterpret_cast<const std::uint8_t*>(base + old_values);
    const std::int32_t key[2] = {read_game<std::int32_t>(key_bytes, 0), read_game<std::int32_t>(key_bytes, 0) + 1};
    std::memcpy(reinterpret_cast<void*>(base + keys), key, sizeof(key));
    for (std::size_t i = 0; i < 2; ++i) {
        std::memcpy(reinterpret_cast<void*>(base + values + i * kIpoValueSize), value_bytes, kIpoValueSize);
    }
    g_delete_array(const_cast<std::uint8_t*>(key_bytes));
    g_delete_array(const_cast<std::uint8_t*>(value_bytes));
    const std::int32_t count = 2;
    std::memcpy(ipo + kIpoValues, &values, sizeof(values));
    std::memcpy(ipo + kIpoKeys, &keys, sizeof(keys));
    std::memcpy(ipo + kIpoCount, &count, sizeof(count));
}

void replacement_skeleton_anim_read(void* anim, void* stream) {
    engine_recompile::forget_animation_timeline(anim);
    reinterpret_cast<SkeletonAnimRead>(g_original_skeleton_anim_read)(anim, stream);
    const std::uintptr_t base = modframework::Runtime::instance().game_memory_base();
    auto* const bytes = static_cast<std::uint8_t*>(anim);
    const std::uint32_t begin = read_game<std::uint32_t>(bytes, kAnimBones);
    const std::uint32_t end = read_game<std::uint32_t>(bytes, kAnimBones + sizeof(std::uint32_t));
    for (std::uint32_t bone = begin; begin != 0 && bone + kBoneAnimSize <= end; bone += kBoneAnimSize) {
        for (const std::size_t track : kBoneAnimTracks) {
            pad_single_key(reinterpret_cast<std::uint8_t*>(base + bone + track), base);
        }
    }
    pad_single_key(bytes + kAnimRoot, base);
    if (g_original_resource_reset) engine_recompile::remember_animation_timeline(anim);
}

// ---- Activity handovers ---------------------------------------------------------
//
// Bug: the native app glue's callbacks write their command to the game thread
// and then block Android's main thread until the game thread has taken it
// (onStart, onResume, onPause, onStop: android_app_set_activity_state, inlined
// at 0x338a8c, 0x338b64, 0x338d44, 0x338e1c; onSaveInstanceState 0x338c44;
// onInputQueueCreated 0x3392cc; onNativeWindowCreated, android_app_set_window
// 0x3398cc). The game thread (android_main, CD3DApplication::Run 0xcb688) takes
// commands only between its own steps: not while it waits for a frame to end
// (a stuck frame left Android's main thread in onSaveInstanceState for good
// when the player left the game), and at boot initialize_stuff ends in
// Initialize3DEnvironment,
// which queues the device setup (InitDeviceObjects: every startup resource,
// textures included) to the render thread and waits for it in
// wait_directx_operations (0xcaf90): up to 100 polls of 100 ms. Android's main
// thread then waits too, stops taking touches, and Android reports the game as
// not responding.
//
// Fix: those calls only write their command; the game thread takes the
// commands in order as soon as it polls. The game's APP_CMD_SAVE_STATE case
// (onAppCmd 0x2574e4) only logs and the game keeps no saved state, so Android
// gets none. The queue and window stay valid until their destroy callbacks,
// which still wait for the game to let go of them, as does the destroy handover.

constexpr Patch kActivityStatePatches[] = {
    {0x00338A8C, {0x06, 0x00, 0x00, 0x0A}, {0x06, 0x00, 0x00, 0xEA}, 4},  // onStart: beq unlock -> b
    {0x00338B64, {0x06, 0x00, 0x00, 0x0A}, {0x06, 0x00, 0x00, 0xEA}, 4},  // onResume
    {0x00338C44, {0x06, 0x00, 0x00, 0x1A}, {0x06, 0x00, 0x00, 0xEA}, 4},  // onSaveInstanceState: bne -> b
    {0x00338D44, {0x06, 0x00, 0x00, 0x0A}, {0x06, 0x00, 0x00, 0xEA}, 4},  // onPause
    {0x00338E1C, {0x06, 0x00, 0x00, 0x0A}, {0x06, 0x00, 0x00, 0xEA}, 4},  // onStop
    {0x003392CC, {0x07, 0x00, 0x00, 0x0A}, {0x07, 0x00, 0x00, 0xEA}, 4},  // onInputQueueCreated
    {0x003398CC, {0x07, 0x00, 0x00, 0x0A}, {0x07, 0x00, 0x00, 0xEA}, 4},  // onNativeWindowCreated
};

// ---- Touches during render-thread waits ------------------------------------------
//
// Bug: Android waits for the game to finish each touch it hands over, and
// reports it as not responding after 5 s. The game finishes touches only in
// Run's poll, so a touch during the boot's device setup wait (above, up to
// 10 s) or during the window setup's waits for the render thread (onAppCmd,
// rglGraphics_context) goes unanswered.
//
// Fix: while the game thread sleeps inside wait_directx_operations (its usleep,
// an import), it sleeps in 10 ms slices and finishes the touches and keys
// queued meanwhile, unhandled, from the input queue it has taken or the one
// Android handed it (under the glue's mutex, which the queue's destroy
// callback takes). The game is loading then and has nothing to act on; its
// own polls take input again once the wait ends.

// Run's wait for each frame outside the engine's heavy steps is left as it
// is. Raising g_use_mt_message_handling (0x027859fc, read only by
// CD3DApplication::Run) for good made Run poll input during every frame, so a
// frame that never ended still answered touches: a hang showed a black screen
// and never reached Android's not-responding report with the threads' stacks.

// Game fields retain their ARM32 layout on both architectures. Platform
// handles use typed field access; guest mutexes use the game import bridge.
constexpr std::uintptr_t kWaitDirectxOperationsOffset = 0x000CAF90;
constexpr std::uintptr_t kAndroidApplicationOffset = 0x0044F2D4;  // android_app* of the glue
constexpr std::size_t kAppLooper = 0x1C;              // ALooper*, the game thread's
constexpr std::size_t kAppInputQueue = 0x20;          // AInputQueue*, attached
constexpr std::size_t kAppMutex = 0x44;               // pthread_mutex_t
constexpr std::size_t kAppPendingInputQueue = 0x84;   // AInputQueue*, handed over
constexpr useconds_t kInputSlice = 10000;

using WaitDirectxOperations = int (*)();
void* g_original_wait_directx_operations = nullptr;
const std::uint8_t* g_android_application = nullptr;
#if defined(MF_TRANSLATED_ARM64)
using GameMutexOperation = int (*)(void*);
GameMutexOperation g_lock_app_mutex = nullptr;
GameMutexOperation g_unlock_app_mutex = nullptr;
// Source PLT entries: typed calls go through the existing HLE pthread ABI.
constexpr std::uintptr_t kMutexLockImport = 0x00050E24;
constexpr std::uintptr_t kMutexUnlockImport = 0x000512F8;
#endif
int sleep_in_directx_wait(useconds_t micros);
using UsleepHook = modding::Hook<&sleep_in_directx_wait>;

std::int64_t monotonic_ms() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<std::int64_t>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}

// When the game thread last took Android's input (Run's ALooper_pollAll or the
// drain below), for the hang watch; 0 before the first time.
std::atomic<std::int64_t> g_input_taken_ms{0};

// The glue's app when called on the game thread (the one its looper belongs to).
std::uint8_t* game_thread_app() {
    std::uint8_t* const app = g_android_application != nullptr ? field<std::uint8_t*>(g_android_application, 0) : nullptr;
    if (app == nullptr || ALooper_forThread() != field<ALooper*>(app, kAppLooper)) return nullptr;
    return app;
}

void finish_queued_input(ThreadState& state, std::uint8_t* app) {
    void* const mutex = app + kAppMutex;
#if defined(MF_TRANSLATED_ARM64)
    if (g_lock_app_mutex(mutex) != 0) return;
#else
    if (pthread_mutex_lock(static_cast<pthread_mutex_t*>(mutex)) != 0) return;
#endif
    AInputQueue* queue = field<AInputQueue*>(app, kAppInputQueue);
    if (queue == nullptr) queue = field<AInputQueue*>(app, kAppPendingInputQueue);
    AInputEvent* event = nullptr;
    while (queue != nullptr && AInputQueue_hasEvents(queue) > 0 && AInputQueue_getEvent(queue, &event) >= 0) {
        if (AInputQueue_preDispatchEvent(queue, event) != 0) continue;  // the IME has it first
        AInputQueue_finishEvent(queue, event, 0);
        ++state.dropped_input;
    }
#if defined(MF_TRANSLATED_ARM64)
    g_unlock_app_mutex(mutex);
#else
    pthread_mutex_unlock(static_cast<pthread_mutex_t*>(mutex));
#endif
    g_input_taken_ms.store(monotonic_ms(), std::memory_order_relaxed);
}

int sleep_in_directx_wait(useconds_t micros) {
    auto& state = modframework::thread_state<ThreadState>();
    std::uint8_t* const app = state.directx_wait && micros > kInputSlice ? game_thread_app() : nullptr;
    if (app == nullptr) return UsleepHook::previous(micros);
    for (useconds_t left = micros; left > 0;) {
        finish_queued_input(state, app);
        const useconds_t slice = std::min(left, kInputSlice);
        UsleepHook::previous(slice);
        left -= slice;
    }
    return 0;
}

int replacement_wait_directx_operations() {
    auto& state = modframework::thread_state<ThreadState>();
    const bool previous = state.directx_wait;
    state.directx_wait = true;
    const int result = reinterpret_cast<WaitDirectxOperations>(g_original_wait_directx_operations)();
    state.directx_wait = previous;
    if (state.dropped_input != 0) {
        __android_log_print(ANDROID_LOG_INFO, kLogTag, "finished %u input events while waiting for the render thread",
                            state.dropped_input);
        state.dropped_input = 0;
    }
    return result;
}

// ---- Game start race --------------------------------------------------------------
//
// Bug: ANativeActivity_onCreate (0x338470) starts the game thread, waits until it
// reports running (app+0x74) and only then sets activityState bit 0 (app+0x58).
// The game thread meanwhile goes through android_main into CD3DApplication::Run,
// which reads that bit once before its loop (0xcb708) and returns when it is still
// unset: android_main ends, nothing draws or reads Android's input, and the black
// screen ends in Android's not-responding report (2026-10-27, onCreate took 1.1 s).
//
// Fix: Run waits for the bit, in 1 ms steps for at most 5 s, before it starts.

constexpr std::uintptr_t kRunOffset = 0x000CB688;
constexpr std::size_t kAppActivityState = 0x58;
constexpr int kStartWaitMs = 5000;

using Run = int (*)(void*, void*);
void* g_original_run = nullptr;

int replacement_run(void* application, void* app) {
    if (app != nullptr) {
        const auto* const state = reinterpret_cast<const std::uint32_t*>(static_cast<std::uint8_t*>(app) + kAppActivityState);
        for (int waited = 0; (__atomic_load_n(state, __ATOMIC_ACQUIRE) & 1u) == 0 && waited < kStartWaitMs; ++waited) {
            usleep(1000);
        }
    }
    return reinterpret_cast<Run>(g_original_run)(application, app);
}

// ---- Fatal errors ----------------------------------------------------------------
//
// Bug: rgl_error 0x2132cc and rgl_sv_error 0x213390, the only callers of exit,
// end the process with exit(-1) while the render thread still presents frames.
// exit runs static destructors under it: on a Xiaomi phone eglSwapBuffers'
// vendor frame hook (libboost xgfNotifyQueue) then locked a destroyed mutex,
// and a save that did not fit the module ("Load error: Number of triggers in
// file") was reported as a native crash.
//
// Fix: the game's exit import flushes stdio, as exit would, and ends the
// process with _exit: no destructors, no thread outlives them.

void game_exit(int status);
using ExitHook = modding::Hook<&game_exit>;

void game_exit(int status) {
    std::fflush(nullptr);
    _exit(status);
}

// ---- Warning lines ----------------------------------------------------------------
//
// rgl_post_warning_line (0x2134a4) shows a line on screen, from the game thread only, and
// never logs it: a mesh missing while loading ("get_object failed for mesh: %s") left no
// trace. Each distinct line is logged once, as the game's own errors are (the crash
// report lists that tag), then shown as before.

#if !defined(MF_TRANSLATED_ARM64)
using PostWarningLine = void (*)(const char* format, ...);  // called with "%s" only
constexpr std::size_t kMaxWarningLines = 512;
void* g_original_post_warning = nullptr;
std::mutex g_warning_lines_mutex;
std::unordered_set<std::string> g_warning_lines;

void replacement_post_warning(const char* format, ...) {
    char line[1024];
    va_list arguments;
    va_start(arguments, format);
    std::vsnprintf(line, sizeof(line), format != nullptr ? format : "", arguments);
    va_end(arguments);
    {
        std::lock_guard<std::mutex> lock(g_warning_lines_mutex);
        if (g_warning_lines.size() < kMaxWarningLines && g_warning_lines.insert(line).second) {
            __android_log_print(ANDROID_LOG_ERROR, "nv_native_app_glue", "Warning: %s", line);
        }
    }
    reinterpret_cast<PostWarningLine>(g_original_post_warning)("%s", line);
}
#endif

// ---- Hang watch (diagnostic) ----------------------------------------------------
//
// Android's report of a hang shows the game's threads stopped in
// neosmart::UnlockedWaitForEvent and no further: it cannot unwind the game
// library (it runs from inside the APK), so it cannot tell which handover is
// stuck. Every neosmart::WaitForEvent (0x1cee6c) records where it was called
// from and since when. The game hangs when its game thread (android_main, the
// only one that takes Android's input and commands) waits kLongWait: for one
// event, or for a frame (Run 0xcb688 waits for the frame thread in 10 ms
// slices, 0xcbaa4, or 50 ms ones while loading, 0xcbadc, and polls nothing
// until the frame ends). Waiting for "two long waits with a window" missed
// both hangs reported: Run's slices never last long, and the window is gone at
// boot and after the player leaves. Then the watcher logs (tag HangWatch, which
// the tool's crash report shows) every wait in progress and, for every thread
// stopped in a system call, the game return addresses found on its stack
// (innermost first), and again every kHangRepeat while the hang lasts.
// Two boot hangs (2026-10-01) logged nothing: both waiting threads were idle
// and the game thread was stuck elsewhere. So the watcher also fires when the
// game thread (the one calling ALooper_pollAll) has not taken input for
// kLongWait outside a poll, whatever it waits on; its own state (running, or
// the system call and kernel wait) is logged then too.

constexpr std::uintptr_t kWaitForEventOffset = 0x001CEE6C;     // int neosmart::WaitForEvent(event, uint64 ms)
using WaitForEvent = int (*)(void* event, std::uint64_t milliseconds);
void* g_original_wait_for_event = nullptr;
std::uintptr_t g_game_base = 0;
constexpr int kWaitTimedOut = 110;
#if !defined(MF_TRANSLATED_ARM64)
// Native stack words cannot describe translated game frames. The functional
// wakeup repair below instead uses the compiler-adapted guest return address.
constexpr std::uintptr_t kFrameWaitReturns[] = {0x000CBAA8, 0x000CBAE0};  // just past Run's waits for a frame
constexpr std::uintptr_t kGameCodeSize = 0x003C9F7C;           // the game library's executable segment
constexpr char kHangTag[] = "HangWatch";
constexpr std::size_t kWaitSlots = 16;
// Under the 5 s after which Android reports a touch unanswered: the player may
// close that report at once, and the process with it.
constexpr std::int64_t kLongWait = 4000;      // ms
// Run polls input between its 50 ms waits while loading: no report there, and
// one loading frame may take seconds.
constexpr std::int64_t kLongLoadingWait = 10000;  // ms
constexpr std::int64_t kFrameWaitGap = 1000;  // ms: Run's waits closer than this wait for the same frame
constexpr std::int64_t kHangRepeat = 30000;
constexpr unsigned kWatchPeriod = 1;          // s
constexpr std::uintptr_t kStackScanBytes = 16384;
constexpr std::size_t kStackCalls = 16;

struct EventWait {
    std::atomic<pid_t> thread{0};
    std::atomic<std::uintptr_t> site{0};  // the call's return address
    std::atomic<const void*> event{nullptr};
    std::atomic<bool> game_thread{false};
    std::atomic<std::int64_t> since{0};   // ms, 0 while being filled in
};

EventWait g_waits[kWaitSlots];
std::atomic<std::int64_t> g_frame_wait_since{0};  // ms: Run has waited for a frame since then; 0 once one ended
std::atomic<std::int64_t> g_frame_wait_end{0};    // ms: the end of Run's latest wait for a frame
std::atomic<bool> g_frame_wait_polls{false};      // Run's latest wait for a frame is a loading one (input polled)

#endif  // native stack diagnostics

// ---- Lost render-thread wakeups ---------------------------------------------------
//
// Bug: directx_thread 0x242b58 (the GL thread, which also presents) waits for
// its work event without a timeout (0x242be0), then resets that event before
// stepping the call queue (std::vector<directx_thread_call> at 0x27859f0). A
// call queued, and the event set, between its wake and that reset is lost: the
// GL thread sleeps with work queued, and wait_directx_operations 0xcaf90 on the
// frame thread polls 100 x 100 ms before giving up. That is the 10 s freeze
// after a scene loads (stall samples: GL thread idle at 0x242be4, game thread
// waiting for its frame, frame thread in no event wait).
//
// Fix: waits on that work event (identified by the event, not the call site:
// Frame Clear Fix's fade hooks the same wait and replaces it with short timed
// waits from native code) run in kDirectxWorkSlice slices, and a wait that
// times out returns as signalled while the queue holds calls, so they run at
// most a slice late whichever hook runs first.

constexpr std::uintptr_t kDirectxWorkEventOffset = 0x027859E4;  // neosmart event pointer
constexpr std::uintptr_t kDirectxCallsOffset = 0x027859F0;  // vector: begin, end (four-byte slots)
constexpr std::uint64_t kInfiniteWait = 0xFFFFFFFFull;      // the game's "no timeout"
constexpr std::uint64_t kDirectxWorkSlice = 20;             // ms
void* const* g_directx_work_event = nullptr;
const std::uint32_t* g_directx_calls = nullptr;

int wait_for_directx_work(void* event, std::uint64_t milliseconds) {
    const auto wait = reinterpret_cast<WaitForEvent>(g_original_wait_for_event);
    const bool infinite = milliseconds == kInfiniteWait;
    for (;;) {
        const int result = wait(event, infinite ? kDirectxWorkSlice : milliseconds);
        if (result != kWaitTimedOut) return result;
        if (__atomic_load_n(&g_directx_calls[1], __ATOMIC_ACQUIRE) !=
            __atomic_load_n(&g_directx_calls[0], __ATOMIC_ACQUIRE)) return 0;
        if (!infinite) return result;
    }
}

// ---- Touches during slow game-folder reads ----------------------------------------
//
// Bug: a game folder picked with the folder picker reads every file through its
// document provider (game_folder.cpp), and on some phones one call takes
// seconds (reports 2026-12-11, 2026-12-13). The GL thread stops in it, the
// frame thread in wait_directx_operations' 100 ms polls, and the game thread in
// Run's waits for the frame, which take no input: Android reports the game not
// responding after 5 s.
//
// Fix: while document calls have kept the provider busy for kSlowDocumentMs,
// the game thread's event waits go in kStallSlice slices and finish the touches
// and keys queued meanwhile, unhandled, as in the render-thread waits above.
// Hangs elsewhere still reach Android's report.

constexpr std::int64_t kSlowDocumentMs = 1000;
constexpr std::uint64_t kStallSlice = 10;  // ms
bool g_finish_stalled_input = false;  // the glue's app and mutex calls resolved

int wait_answering_stalled_input(void* event, std::uint64_t milliseconds) {
    const auto wait = reinterpret_cast<WaitForEvent>(g_original_wait_for_event);
    std::uint8_t* const app = g_finish_stalled_input && game_folder::document_call_ms() > 0 ? game_thread_app() : nullptr;
    if (app == nullptr) return wait(event, milliseconds);
    auto& state = modframework::thread_state<ThreadState>();
    const bool infinite = milliseconds == kInfiniteWait;
    int result = kWaitTimedOut;
    for (std::uint64_t left = milliseconds;;) {
        if (game_folder::document_call_ms() >= kSlowDocumentMs) finish_queued_input(state, app);
        const std::uint64_t slice = infinite ? kStallSlice : std::min(left, kStallSlice);
        result = wait(event, slice);
        if (result != kWaitTimedOut || (!infinite && (left -= slice) == 0)) break;
    }
    if (state.dropped_input != 0 && !state.directx_wait) {
        __android_log_print(ANDROID_LOG_INFO, kLogTag, "finished %u input events while a game folder file was slow to open",
                            state.dropped_input);
        state.dropped_input = 0;
    }
    return result;
}

int replacement_wait_for_event(void* event, std::uint64_t milliseconds) {
#if !defined(MF_TRANSLATED_ARM64)
    const auto site = reinterpret_cast<std::uintptr_t>(__builtin_return_address(0));
    const bool frame_wait = site - g_game_base == kFrameWaitReturns[0] || site - g_game_base == kFrameWaitReturns[1];
    const std::int64_t start = monotonic_ms();
    if (frame_wait && (g_frame_wait_since.load(std::memory_order_relaxed) == 0 ||
                       start - g_frame_wait_end.load(std::memory_order_relaxed) > kFrameWaitGap)) {
        g_frame_wait_since.store(start, std::memory_order_relaxed);
    }
    if (frame_wait) g_frame_wait_polls.store(site - g_game_base == kFrameWaitReturns[1], std::memory_order_relaxed);
    const pid_t self = gettid();
    EventWait* slot = nullptr;
    for (EventWait& wait : g_waits) {
        pid_t free = 0;
        if (wait.thread.compare_exchange_strong(free, self, std::memory_order_acquire)) {
            slot = &wait;
            break;
        }
    }
    if (slot != nullptr) {
        slot->site.store(site, std::memory_order_relaxed);
        slot->event.store(event, std::memory_order_relaxed);
        slot->game_thread.store(game_thread_app() != nullptr, std::memory_order_relaxed);
        slot->since.store(start, std::memory_order_release);
    }
#endif
    const int result = g_directx_calls != nullptr && milliseconds != 0 && event == *g_directx_work_event
                           ? wait_for_directx_work(event, milliseconds)
                           : wait_answering_stalled_input(event, milliseconds);
#if !defined(MF_TRANSLATED_ARM64)
    if (slot != nullptr) {
        slot->since.store(0, std::memory_order_relaxed);
        slot->thread.store(0, std::memory_order_release);
    }
    if (frame_wait) {
        g_frame_wait_end.store(monotonic_ms(), std::memory_order_relaxed);
        if (result != kWaitTimedOut) g_frame_wait_since.store(0, std::memory_order_relaxed);
    }
#endif
    return result;
}

#if !defined(MF_TRANSLATED_ARM64)
// The game thread polls Android's events (input among them) here; a poll may
// block for long (no window: until an event comes), which is not a hang.
int poll_all(int timeout_ms, int* fd, int* events, void** data);
using PollAllHook = modding::Hook<&poll_all>;
std::atomic<pid_t> g_game_tid{0};
std::atomic<bool> g_in_poll{false};

int poll_all(int timeout_ms, int* fd, int* events, void** data) {
    g_game_tid.store(gettid(), std::memory_order_relaxed);
    g_in_poll.store(true, std::memory_order_relaxed);
    const int result = PollAllHook::previous(timeout_ms, fd, events, data);
    g_input_taken_ms.store(monotonic_ms(), std::memory_order_relaxed);
    g_in_poll.store(false, std::memory_order_relaxed);
    return result;
}

void thread_name(pid_t thread, char* name, std::size_t size) {
    std::snprintf(name, size, "?");
    char path[48];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", static_cast<int>(thread));
    if (FILE* comm = std::fopen(path, "r")) {
        if (std::fgets(name, static_cast<int>(size), comm) != nullptr) name[std::strcspn(name, "\n")] = '\0';
        std::fclose(comm);
    }
}

// Call sites the frame handover passes through (return addresses), named in
// the logs. Render3DEnvironment (the frame thread) waits 5 s for Run's frame,
// then wait_directx_operations, then 5 s more, and renders anyway: a missed
// handover is a 10 s freeze. Then it retries the frame mutex 10 x 100 ms.
struct SiteName {
    std::uintptr_t offset;
    const char* name;
};
constexpr SiteName kSiteNames[] = {
    {0x000CBAA8, "run-waits-frame"},       {0x000CBAE0, "run-waits-loading-frame"},
    {0x000CBBE0, "frame-waits-handover"},  {0x000CBBFC, "frame-waits-directx-ops"},
    {0x000CBC0C, "frame-waits-handover-2"}, {0x000CBC58, "frame-mutex-busy"},
};

// " 0x<offset>" or " 0x<offset>(name)", appended at `length`.
void append_site(char* text, std::size_t size, std::size_t* length, std::uintptr_t offset) {
    if (*length >= size) return;
    const char* name = nullptr;
    for (const SiteName& site : kSiteNames) {
        if (site.offset == offset) name = site.name;
    }
    const int written = name != nullptr
        ? std::snprintf(text + *length, size - *length, " 0x%zx(%s)", static_cast<std::size_t>(offset), name)
        : std::snprintf(text + *length, size - *length, " 0x%zx", static_cast<std::size_t>(offset));
    if (written > 0) *length = std::min(size - 1, *length + static_cast<std::size_t>(written));
}

void log_waits(const char* tag, std::int64_t now) {
    for (EventWait& wait : g_waits) {
        const pid_t thread = wait.thread.load(std::memory_order_acquire);
        const std::int64_t since = wait.since.load(std::memory_order_acquire);
        if (thread == 0 || since == 0) continue;
        char name[32];
        thread_name(thread, name, sizeof(name));
        char site[48] = "";
        std::size_t length = 0;
        append_site(site, sizeof(site), &length, wait.site.load(std::memory_order_relaxed) - g_game_base);
        __android_log_print(ANDROID_LOG_WARN, tag, "thread %d (%s%s) waits %lld ms at%s for event %p",
                            static_cast<int>(thread), name,
                            wait.game_thread.load(std::memory_order_relaxed) ? ", game thread" : "",
                            static_cast<long long>(now - since), site,
                            wait.event.load(std::memory_order_relaxed));
    }
}

// Just past an ARM call (bl, blx) in the game's code: a return address.
bool game_return(std::uint32_t value) {
    if (value % 4 != 0 || value < g_game_base + 4 || value >= g_game_base + kGameCodeSize) return false;
    std::uint32_t call;
    std::memcpy(&call, reinterpret_cast<const void*>(value - 4), sizeof(call));
    return (call & 0x0F000000u) == 0x0B000000u || (call & 0xFE000000u) == 0xFA000000u ||
           (call & 0x0FFFFFF0u) == 0x012FFF30u;
}

// The end of the mapping holding `address` (a thread's stack), 0 if none does.
std::uintptr_t mapping_end(std::uintptr_t address) {
    std::uintptr_t end = 0;
    FILE* maps = std::fopen("/proc/self/maps", "r");
    if (maps == nullptr) return 0;
    char line[512];
    bool line_start = true;
    while (end == 0 && std::fgets(line, sizeof(line), maps) != nullptr) {
        unsigned long low = 0;
        unsigned long high = 0;
        if (line_start && std::sscanf(line, "%lx-%lx", &low, &high) == 2 && address >= low && address < high) end = high;
        line_start = std::strchr(line, '\n') != nullptr;
    }
    std::fclose(maps);
    return end;
}

// For each thread stopped in a system call (/proc/.../syscall: number, six
// arguments, stack pointer, pc; 240 is futex), the game return addresses between
// its stack pointer and the end of its stack. A stack keeps stale words too,
// so an address is a lead, not proof.
void log_stacks(const char* tag) {
    DIR* tasks = opendir("/proc/self/task");
    if (tasks == nullptr) return;
    const pid_t self = gettid();
    while (const dirent* entry = readdir(tasks)) {
        const int thread = std::atoi(entry->d_name);
        if (thread <= 0 || thread == self) continue;
        char path[48];
        std::snprintf(path, sizeof(path), "/proc/self/task/%d/syscall", thread);
        char line[256] = "";
        if (FILE* file = std::fopen(path, "r")) {
            if (std::fgets(line, sizeof(line), file) == nullptr) line[0] = '\0';
            std::fclose(file);
        }
        long number = 0;
        unsigned long stack = 0;
        const bool game = thread == g_game_tid.load(std::memory_order_relaxed);
        if (std::sscanf(line, "%ld %*s %*s %*s %*s %*s %*s %lx", &number, &stack) != 2) {
            if (game) {
                line[std::strcspn(line, "\n")] = '\0';
                __android_log_print(ANDROID_LOG_WARN, tag, "game thread %d: %s", thread, line);
            }
            continue;
        }
        const std::uintptr_t low = stack & ~static_cast<std::uintptr_t>(3);
        const std::uintptr_t end = std::min(mapping_end(low), low + kStackScanBytes);
        char calls[kStackCalls * 36 + 1] = "";
        std::size_t length = 0;
        std::size_t found = 0;
        for (std::uintptr_t at = low; at + 4 <= end && found < kStackCalls; at += 4) {
            std::uint32_t value;
            std::memcpy(&value, reinterpret_cast<const void*>(at), sizeof(value));
            if (!game_return(value)) continue;
            append_site(calls, sizeof(calls), &length, value - g_game_base);
            ++found;
        }
        if (found == 0 && !game) continue;
        char name[32];
        thread_name(thread, name, sizeof(name));
        // The kernel function a blocked thread sleeps in (futex, binder, pipe...).
        char wchan[64] = "";
        std::snprintf(path, sizeof(path), "/proc/self/task/%d/wchan", thread);
        if (FILE* file = std::fopen(path, "r")) {
            if (std::fgets(wchan, sizeof(wchan), file) == nullptr) wchan[0] = '\0';
            std::fclose(file);
        }
        __android_log_print(ANDROID_LOG_WARN, tag, "thread %d (%s%s) in system call %ld (%s), game calls:%s",
                            thread, name, game ? ", game thread" : "", number, wchan, calls);
    }
    closedir(tasks);
}

void* watch_waits(void*) {
    std::int64_t logged = 0;
    for (;;) {
        sleep(kWatchPeriod);
        const std::int64_t now = monotonic_ms();
        const std::int64_t frame_since = g_frame_wait_since.load(std::memory_order_relaxed);
        const std::int64_t frame_limit = g_frame_wait_polls.load(std::memory_order_relaxed) ? kLongLoadingWait : kLongWait;
        const bool frame_hang = frame_since != 0 && now - frame_since >= frame_limit &&
                                now - g_frame_wait_end.load(std::memory_order_relaxed) <= kFrameWaitGap;
        bool wait_hang = false;
        for (const EventWait& wait : g_waits) {
            const std::int64_t since = wait.since.load(std::memory_order_acquire);
            wait_hang = wait_hang || (wait.thread.load(std::memory_order_relaxed) != 0 && since != 0 &&
                                      now - since >= kLongWait && wait.game_thread.load(std::memory_order_relaxed));
        }
        const std::int64_t input_taken = g_input_taken_ms.load(std::memory_order_relaxed);
        const bool input_hang = input_taken != 0 && !g_in_poll.load(std::memory_order_relaxed) &&
                                now - input_taken >= kLongWait;
        if (!frame_hang && !wait_hang && !input_hang) {
            logged = 0;
            continue;
        }
        if (logged != 0 && now - logged < kHangRepeat) continue;
        logged = now;
        if (input_hang) {
            __android_log_print(ANDROID_LOG_WARN, kHangTag, "the game thread has not taken input for %lld s",
                                static_cast<long long>((now - input_taken) / 1000));
        }
        if (frame_hang) {
            __android_log_print(ANDROID_LOG_WARN, kHangTag, "the game thread has waited %lld s for a frame",
                                static_cast<long long>((now - frame_since) / 1000));
        }
        log_waits(kHangTag, now);
        log_stacks(kHangTag);
    }
}

#endif  // !MF_TRANSLATED_ARM64

// ---- Lifecycle ----------------------------------------------------------------

// Import hooks are registered before the game library loads.
bool prepare() {
    const char* game = modframework::kGameLibrary;
    const bool shaders = bytehook_get_mode() == BYTEHOOK_MODE_MANUAL &&
                         modframework::import_target_allowed(game, "libGLESv2.so") &&
                         ShaderSourceHook::install(game, "glShaderSource", "libGLESv2.so") &&
                         AttachShaderHook::install(game, "glAttachShader", "libGLESv2.so") &&
                         GetProgramIvHook::install(game, "glGetProgramiv", "libGLESv2.so") &&
                         DeleteProgramHook::install(game, "glDeleteProgram", "libGLESv2.so");
    if (!shaders) __android_log_print(ANDROID_LOG_WARN, kLogTag, "shader import hooks unavailable");
    const bool sleep = bytehook_get_mode() == BYTEHOOK_MODE_MANUAL &&
                       modframework::import_target_allowed(game, "libc.so") &&
                       UsleepHook::install(game, "usleep", "libc.so");
    if (!sleep) __android_log_print(ANDROID_LOG_WARN, kLogTag, "sleep import hook unavailable");
    const bool exits = bytehook_get_mode() == BYTEHOOK_MODE_MANUAL &&
                       modframework::import_target_allowed(game, "libc.so") &&
                       ExitHook::install(game, "exit", "libc.so");
    if (!exits) __android_log_print(ANDROID_LOG_WARN, kLogTag, "exit import hook unavailable");
#if !defined(MF_TRANSLATED_ARM64)
    const bool poll = bytehook_get_mode() == BYTEHOOK_MODE_MANUAL &&
                      modframework::import_target_allowed(game, "libandroid.so") &&
                      PollAllHook::install(game, "ALooper_pollAll", "libandroid.so");
    if (!poll) __android_log_print(ANDROID_LOG_WARN, kLogTag, "input poll hook unavailable");
#endif
    return true;
}

bool hook(std::uintptr_t offset, void* replacement, void** original) {
    return modframework::Runtime::instance().hook_built_in_function(kId, modframework::kGameLibrary, offset,
                                                                     replacement, original);
}

bool activate() {
    const bool config =
        hook(kOpenPersonalFileOffset, reinterpret_cast<void*>(&replacement_open_personal_file),
             &g_original_open_personal_file) &&
        hook(kConfigWriteOffset, reinterpret_cast<void*>(&replacement_config_write), &g_original_config_write);
    g_basic_game = modframework::Runtime::instance().resolve_built_in_game_data(
        kId, modframework::kGameLibrary, kBasicGameOffset, sizeof(std::uint32_t), false);
    g_rgl_config = modframework::Runtime::instance().resolve_built_in_game_data(
        kId, modframework::kGameLibrary, kRglConfigOffset, kRglConfigSize, false);
    const bool options_save = config && g_basic_game != nullptr && g_rgl_config != nullptr &&
                              hook(kOptionsDeactivateOffset, reinterpret_cast<void*>(&replacement_options_deactivate),
                                   &g_original_options_deactivate);
    const bool texture =
        hook(kGetTextureOffset, reinterpret_cast<void*>(&replacement_get_texture), &g_original_get_texture);
    g_rgl_warning = reinterpret_cast<RglWarning>(modframework::Runtime::instance().resolve_built_in_game_function(
        kId, modframework::kGameLibrary, kRglWarningOffset));
    const bool missing_shaders =
        g_rgl_warning != nullptr && module_resources::resolve(kId) &&
        hook(kGetShaderOffset, reinterpret_cast<void*>(&replacement_get_shader), &g_original_get_shader) &&
        g_original_get_shader != nullptr &&
        hook(kWorkingShaderOffset, reinterpret_cast<void*>(&replacement_working_shader), &g_original_working_shader);
    g_item_kinds = static_cast<const std::uint8_t*>(modframework::Runtime::instance().resolve_built_in_game_data(
        kId, modframework::kGameLibrary, kItemKindsOffset, 2 * sizeof(std::uint32_t), false));
    const bool silent_items = g_item_kinds != nullptr &&
                              hook(kSetupSoundOffset, reinterpret_cast<void*>(&replacement_setup_sound),
                                   &g_original_setup_sound);
    modframework::Runtime& resolver = modframework::Runtime::instance();
    g_kind_meta_mesh = reinterpret_cast<KindMetaMesh>(
        resolver.resolve_built_in_game_function(kId, modframework::kGameLibrary, kKindMetaMeshOffset));
    g_meta_mesh_copy = reinterpret_cast<MetaMeshCopy>(
        resolver.resolve_built_in_game_function(kId, modframework::kGameLibrary, kMetaMeshCopyOffset));
    g_post_warning = reinterpret_cast<PostWarning>(
        resolver.resolve_built_in_game_function(kId, modframework::kGameLibrary, kPostWarningOffset));
    g_resource_manager = resolver.resolve_built_in_game_data(kId, modframework::kGameLibrary, kResourceManagerOffset,
                                                             sizeof(std::uint32_t), false);
    const bool item_meshes = g_item_kinds != nullptr && g_kind_meta_mesh != nullptr && g_meta_mesh_copy != nullptr &&
                             g_post_warning != nullptr && g_resource_manager != nullptr &&
                             hook(kItemMetaMeshOffset, reinterpret_cast<void*>(&replacement_item_meta_mesh),
                                  &g_original_item_meta_mesh);
    // Null hair copies only once the deform skips them.
    if (hook(kDeformMetaMeshOffset, reinterpret_cast<void*>(&replacement_deform_meta_mesh),
             &g_original_deform_meta_mesh)) {
        for (int i = 0; i < 2; ++i) {
            g_face_hair_returns[i] = reinterpret_cast<std::uintptr_t>(
                resolver.resolve_built_in_game_function(kId, modframework::kGameLibrary, kFaceHairCopyReturns[i]));
        }
    }
    g_rgl_string_ctor = reinterpret_cast<RglStringCtor>(
        resolver.resolve_built_in_game_function(kId, modframework::kGameLibrary, kRglStringCtorOffset));
    const bool battle_item_meshes =
        item_meshes && g_rgl_string_ctor != nullptr &&
        hook(kKindMetaMeshOffset, reinterpret_cast<void*>(&replacement_kind_meta_mesh), &g_original_kind_meta_mesh) &&
        hook(kMetaMeshCreateCopyOffset, reinterpret_cast<void*>(&replacement_create_copy), &g_original_create_copy) &&
        hook(kEquipAgentEntityOffset, reinterpret_cast<void*>(&replacement_equip_agent_entity),
             &g_original_equip_agent_entity) &&
        hook(kEquipAgentWeaponsOffset, reinterpret_cast<void*>(&replacement_equip_agent_weapons),
             &g_original_equip_agent_weapons);
#if !defined(MF_TRANSLATED_ARM64)
    if (!hook(kPostWarningOffset, reinterpret_cast<void*>(&replacement_post_warning), &g_original_post_warning)) {
        __android_log_print(ANDROID_LOG_WARN, kLogTag, "warning line hook unavailable");
    }
#endif
    const bool overlay_meshes = hook(kScaleVerticesOffset, reinterpret_cast<void*>(&replacement_scale_vertices),
                                     &g_original_scale_vertices);
    modframework::Runtime& overlay_runtime = modframework::Runtime::instance();
    g_overlay_stand_in = static_cast<std::uint8_t*>(overlay_runtime.allocate_built_in_game_memory(kMeshColor + sizeof(std::uint32_t)));
    const void* const image_vtable = overlay_runtime.resolve_built_in_game_data(
        kId, modframework::kGameLibrary, kImageWidgetVtableOffset, sizeof(std::uint32_t), false);
    if (g_overlay_stand_in != nullptr && image_vtable != nullptr) {
        g_overlay_stand_in_address = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(g_overlay_stand_in) -
                                                                overlay_runtime.game_memory_base());
        g_image_widget_vtable = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(image_vtable) -
                                                           overlay_runtime.game_memory_base());
    }
    const bool overlay_colors =
        overlay_meshes && g_image_widget_vtable != 0 &&
        hook(kSetObjectColorOffset, reinterpret_cast<void*>(&replacement_set_object_color), &g_original_set_object_color) &&
        hook(kSetObjectAlphaOffset, reinterpret_cast<void*>(&replacement_set_object_alpha), &g_original_set_object_alpha) &&
        hook(kImageWidgetTickOffset, reinterpret_cast<void*>(&replacement_image_widget_tick),
             &g_original_image_widget_tick);
    const bool overlay_touch = hook(kSizeFromMeshesOffset, reinterpret_cast<void*>(&replacement_size_from_meshes),
                                    &g_original_size_from_meshes);
    const bool hair_materials = hook(kGetMaterialOffset, reinterpret_cast<void*>(&replacement_get_material),
                                     &g_original_get_material);
    g_current_exception_type = reinterpret_cast<CurrentExceptionType>(
        resolver.resolve_built_in_game_function(kId, modframework::kGameLibrary, kCurrentExceptionTypeOffset));
    const bool exceptions = g_current_exception_type != nullptr &&
                            hook(kTerminateHandlerOffset, reinterpret_cast<void*>(&replacement_terminate_handler),
                                 &g_original_terminate_handler);
    const bool party_start = hook(kPartyStartUpOffset, reinterpret_cast<void*>(&replacement_party_start_up),
                                  &g_original_party_start_up);
    const bool bones =
        hook(kRelocMetaMeshOffset, reinterpret_cast<void*>(&replacement_reloc_meta_mesh),
             &g_original_reloc_meta_mesh) &&
        hook(kAddMetaMeshOffset, reinterpret_cast<void*>(&replacement_add_meta_mesh), &g_original_add_meta_mesh);
    g_delete_array = reinterpret_cast<DeleteArray>(modframework::Runtime::instance().resolve_built_in_game_function(
        kId, modframework::kGameLibrary, kDeleteArrayOffset));
    const bool shaders = g_delete_array != nullptr && ShaderSourceHook::active() && AttachShaderHook::active() &&
                         GetProgramIvHook::active() && DeleteProgramHook::active() &&
                         hook(kEffectConstructorOffset, reinterpret_cast<void*>(&replacement_effect_constructor),
                              &g_original_effect_constructor);
    auto& filter_runtime = modframework::Runtime::instance();
    effect_filters::bind(filter_runtime.game_memory_base());
    const bool shader_lookups = filter_runtime.hook_built_in_filter(
        kId, modframework::kGameLibrary, kEffectAttribOffset,
        reinterpret_cast<void*>(&effect_filters::attrib), &effect_filters::original_attrib,
        reinterpret_cast<void*>(&replacement_effect_attrib), &g_original_effect_attrib) &&
        filter_runtime.hook_built_in_filter(
        kId, modframework::kGameLibrary, kEffectCommitOffset,
        reinterpret_cast<void*>(&effect_filters::commit), &effect_filters::original_commit,
        reinterpret_cast<void*>(&replacement_effect_commit), &g_original_effect_commit);
    const bool windows = hook(kPopActiveWindowOffset, reinterpret_cast<void*>(&replacement_pop_active_window),
                              &g_original_pop_active_window);
    g_game_screen = static_cast<const std::uint8_t*>(modframework::Runtime::instance().resolve_built_in_game_data(
        kId, modframework::kGameLibrary, kGameScreenOffset, kGameScreenSize));
    const bool wizard = g_game_screen != nullptr &&
                        hook(kCharacterActivateOffset, reinterpret_cast<void*>(&replacement_character_activate),
                             &g_original_character_activate);
    bool vtables = true;
    for (std::size_t kind = 0; kind < kOwnedResourceCount; ++kind) {
        g_owned_vtables[kind] = modframework::Runtime::instance().resolve_built_in_game_data(
            kId, modframework::kGameLibrary, kOwnedResources[kind].vtable_offset, sizeof(void*));
        vtables = vtables && g_owned_vtables[kind] != nullptr;
    }
    const bool resources = g_delete_array != nullptr && vtables &&
                           hook(kResourceResetOffset, reinterpret_cast<void*>(&replacement_resource_reset),
                                &g_original_resource_reset);
    const bool input =
        hook(kProcessInputOffset, reinterpret_cast<void*>(&replacement_process_input), &g_original_process_input) &&
        hook(kFrameMoveOffset, reinterpret_cast<void*>(&replacement_frame_move), &g_original_frame_move);
    const bool presentation_input = apply_all(kPresentationInputPatches);
    const bool stacks =
        hook(kBeginThreadOffset, reinterpret_cast<void*>(&replacement_begin_thread), &g_original_begin_thread);
    const bool mip_levels = apply(kMipLevelPatches);
    for (std::size_t i = 0; i < 2; ++i) {
        const Patch patch[] = {kBufferPatches[i]};
        if (apply(patch)) g_buffer_refill_patches |= 1u << i;
    }
    const bool buffers = g_buffer_refill_patches == 3;
    const bool point_lights = apply(kPointLightPatches) && apply_all(kSunlessLightPatches);
    const bool compass = hook(kMeshReadOffset, reinterpret_cast<void*>(&replacement_mesh_read), &g_original_mesh_read);
    g_new_array = reinterpret_cast<NewArray>(modframework::Runtime::instance().resolve_built_in_game_function(
        kId, modframework::kGameLibrary, kNewArrayOffset));
    const bool animation_keys = g_new_array != nullptr && g_delete_array != nullptr &&
                                hook(kSkeletonAnimReadOffset, reinterpret_cast<void*>(&replacement_skeleton_anim_read),
                                     &g_original_skeleton_anim_read);
    const bool scene_validation = activate_scene_validation(kId);
    const bool body_merge = activate_body_merge(kId);
    const bool activity_state = apply(kActivityStatePatches);
    const bool operand_bound = apply(kOperandBoundPatch);
    g_android_application = static_cast<const std::uint8_t*>(modframework::Runtime::instance().resolve_built_in_game_data(
        kId, modframework::kGameLibrary, kAndroidApplicationOffset, sizeof(std::uint32_t)));
#if defined(MF_TRANSLATED_ARM64)
    g_lock_app_mutex = reinterpret_cast<GameMutexOperation>(modframework::Runtime::instance().resolve_built_in_game_function(
        kId, modframework::kGameLibrary, kMutexLockImport));
    g_unlock_app_mutex = reinterpret_cast<GameMutexOperation>(modframework::Runtime::instance().resolve_built_in_game_function(
        kId, modframework::kGameLibrary, kMutexUnlockImport));
    const bool app_mutex = g_lock_app_mutex != nullptr && g_unlock_app_mutex != nullptr;
#else
    const bool app_mutex = true;
#endif
    const bool waiting_input = app_mutex && g_android_application != nullptr && UsleepHook::active() &&
                               hook(kWaitDirectxOperationsOffset, reinterpret_cast<void*>(&replacement_wait_directx_operations),
                                    &g_original_wait_directx_operations);
    void* const wait_for_event = modframework::Runtime::instance().resolve_built_in_game_function(
        kId, modframework::kGameLibrary, kWaitForEventOffset);
#if defined(MF_TRANSLATED_ARM64)
    const std::uint32_t wait_address = modframework::Runtime::instance().resolve_built_in_guest_call_target(
        kId, modframework::kGameLibrary, kWaitForEventOffset);
    g_game_base = wait_address ? wait_address - kWaitForEventOffset : 0;
#else
    g_game_base = reinterpret_cast<std::uintptr_t>(wait_for_event) - kWaitForEventOffset;
#endif
    g_directx_calls = static_cast<const std::uint32_t*>(modframework::Runtime::instance().resolve_built_in_game_data(
        kId, modframework::kGameLibrary, kDirectxCallsOffset, 2 * sizeof(std::uint32_t)));
    g_directx_work_event = static_cast<void* const*>(modframework::Runtime::instance().resolve_built_in_game_data(
        kId, modframework::kGameLibrary, kDirectxWorkEventOffset, sizeof(std::uint32_t)));
    g_finish_stalled_input = app_mutex && g_android_application != nullptr;
    const bool start_race = hook(kRunOffset, reinterpret_cast<void*>(&replacement_run), &g_original_run);
    const bool render_wakeups = wait_for_event != nullptr && g_game_base != 0 && g_directx_calls != nullptr && g_directx_work_event != nullptr &&
                               hook(kWaitForEventOffset, reinterpret_cast<void*>(&replacement_wait_for_event),
                                    &g_original_wait_for_event);
#if !defined(MF_TRANSLATED_ARM64)
    const bool hang_watch = render_wakeups && g_android_application != nullptr;
    // pthread, not std::thread: a failed start must skip the watch, and this
    // library has no exceptions to report it with.
    pthread_t watcher;
    if (hang_watch && pthread_create(&watcher, nullptr, &watch_waits, nullptr) == 0) pthread_detach(watcher);
#else
    const bool hang_watch = false;
#endif
    const bool active = config && options_save && texture && missing_shaders && silent_items && battle_item_meshes && overlay_meshes && overlay_colors && overlay_touch && hair_materials && exceptions && party_start && bones && shaders && shader_lookups && windows && wizard && resources && input && presentation_input && stacks &&
                        mip_levels && buffers && point_lights && compass && animation_keys && scene_validation && body_merge && activity_state
                        && waiting_input && start_race && render_wakeups && operand_bound
                        ;
    const auto state = [](bool fixed) { return fixed ? "fixed" : "unavailable"; };
    __android_log_print(active ? ANDROID_LOG_INFO : ANDROID_LOG_ERROR, kLogTag,
                        "config save %s, options save %s, texture fallback %s, missing shaders %s, silent items %s, missing item meshes %s, overlay meshes %s, item overlay colours %s, overlay touch areas %s, hair materials %s, uncaught exception names %s, party start-up %s, bone index %s, shader leaks %s, shader lookups %s, window stack %s, "
                        "new-game wizard %s, resource reset %s, input race %s, read-only presentation input %s, thread stacks %s, dds mip levels %s, mesh buffers %s, point lights %s, "
                        "compass needle %s, one-frame animations %s, script terrain validation %s, collision body lists %s, activity handovers %s, game start %s, input while waiting %s, "
                        "render thread wakeups %s, input during slow folder reads %s, operand counts %s, hang watch %s",
                        state(config), state(options_save), state(texture), state(missing_shaders), state(silent_items), state(battle_item_meshes), state(overlay_meshes), state(overlay_colors), state(overlay_touch), state(hair_materials), state(exceptions), state(party_start), state(bones), state(shaders), state(shader_lookups), state(windows), state(wizard), state(resources),
                        state(input), state(presentation_input), state(stacks), state(mip_levels), state(buffers), state(point_lights), state(compass), state(animation_keys), state(scene_validation), state(body_merge),
                        state(activity_state), state(start_race), state(waiting_input), state(render_wakeups),
                        state(render_wakeups && g_finish_stalled_input), state(operand_bound), hang_watch ? "on" : "unavailable");
    return active;
}

}  // namespace

unsigned buffer_refill_patches() { return g_buffer_refill_patches; }

bool log_thread_states(const char* tag) {
#if defined(MF_TRANSLATED_ARM64)
    (void)tag;
    return false;
#else
    if (g_original_wait_for_event == nullptr) return false;
    log_waits(tag, monotonic_ms());
    log_stacks(tag);
    return true;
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

}  // namespace builtin::flaw_audit_fixes
