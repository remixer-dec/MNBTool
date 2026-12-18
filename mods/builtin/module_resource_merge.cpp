#include "module_resource_merge.h"
#include "touch_common.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <strings.h>
#include <unordered_map>

#include <android/log.h>

#include "modframework/policy.h"
#include "modframework/runtime.h"
#include "mods/builtin/module_resources.h"

// What a module loads, merged the way PC's engine would see it:
//  - Missing files. process_stream (0x1f42e4) exits the game ("Unable to open
//    file", rgl_error 0x1f4860) when a load_resource / load_mod_resource BRF is
//    absent. Such a load is skipped with a red line naming the file instead.
//  - PC base records. After the engine reads CommonRes/<x>.brf, the PC base
//    pack's CommonRes/pc_delta/<x>.brf (served by Resource Overrides) is read:
//    the records of <x> that Android's trimmed copy lacks, at the position PC
//    registers them. A module that never loads <x> gets none, as on PC.
//  - Modules win. register_resource (0x1f57ec) appends every record and the
//    lookups take the first of a name; meshes are then binary-searched in a
//    copy sorted with an unstable sort (update_meshes_ordered 0x1fe61c), so of
//    two same-named meshes either may be found. A module's record (from
//    load_mod_resource, resource+0x9c != 0) beats any base or pack record:
//      materials: copied into the registered one in place, the fields the
//        engine's own update path copies (0x1f9ae4), so meshes already bound
//        to it draw the module's;
//      textures: the registered one takes the module record's flags (+0xac;
//        the file comes from the module's Textures/ either way) while neither
//        is loaded yet (+0xa8): a loaded texture's frames follow its flags;
//      meshes, bodies, skeletons, animations, shaders: the base record is
//        renamed out of the way ("@base:<name>"), and materials bound to a
//        renamed shader take the module's.
//    A base record registered after a module's of the same name is renamed
//    likewise. Module-to-module duplicates keep the engine's order.
//  - Android's gamepad resources (process_ini_file's last step,
//    remove_gamma_from_mesh_vertex_colors 0x1fd5c0, before the meshes are
//    sorted): gamepad_buttons, gamepad_layout and warband_gamepad_cursors are
//    loaded when the module's resources lack what the mobile code asks for.
namespace builtin::module_resource_merge {
namespace {

using module_resources::Kind;

constexpr char kLogTag[] = "ThirdPartyModules";
constexpr std::uintptr_t kProcessStreamOffset = 0x001F42E4;
constexpr std::uintptr_t kRemoveGammaOffset = 0x001FD5C0;      // rglResource_manager::remove_gamma_from_mesh_vertex_colors()
constexpr std::uintptr_t kWorkingShaderOffset = 0x001FCB40;    // get_working_shader(rglString const&)
constexpr std::uintptr_t kPostWarningOffset = 0x002134A4;      // rgl_post_warning_line(fmt, ...)
constexpr char kDeltaDirectory[] = "pc_delta/";
constexpr char kRenamePrefix[] = "@base:";
// A Warband module's own copy of a base BRF (load_mod_resource = wb_<name>) that is
// missing loads the base game's CommonRes/<name>.brf instead: skipping it left skins
// without faces, which ends the game ("Unable to find face mesh").
constexpr char kWarbandPrefix[] = "wb_";
struct BaseNames {
    const char* resource;
    const char* bases[2];
};
constexpr BaseNames kWarbandBases[] = {{"wb_beards_hair", {"beards", "hair"}}};

// rglMaterial (0x170 bytes, rglMaterial::read 0x200334).
constexpr std::size_t kMaterialFlags = 0xA4;
constexpr std::size_t kMaterialShaderName = 0xA8;  // rglString
constexpr std::size_t kMaterialColour = 0x138;     // 16 bytes through +0x147
constexpr std::size_t kMaterialSpecular = 0x148;
constexpr std::size_t kMaterialShader = 0x14C;     // rglShader*, resolved from the name
constexpr std::size_t kMaterialTextures = 0x150;   // 5 x rglTexture*
constexpr std::size_t kTextureFlags = 0xAC;        // rglTexture (0xec bytes)
constexpr std::size_t kTextureLoaded = 0xA8;       // set once loaded (init_image_textures 0x1fc628 skips those)

struct GamepadResource {
    const char* file;
    Kind kind;
    const char* name;  // what the mobile code asks for
};
constexpr GamepadResource kGamepadResources[] = {
    {"gamepad_buttons", Kind::Mesh, "g_buttons_lb"},
    {"gamepad_layout", Kind::Material, "gamepad_layout"},
    {"warband_gamepad_cursors", Kind::Mesh, "warband_cursor_gamepad"},
};

using ProcessStream = module_resources::ProcessStream;
using RemoveGamma = void (*)(void* manager);
using WorkingShader = void* (*)(void* manager, const void* name);
// Variadic in the game; called with one "%s" argument (the same AAPCS call),
// so translated builds need no variadic call contract.
using PostWarning = void (*)(const char* format, const char* text);

void* g_original_process_stream = nullptr;
void* g_original_remove_gamma = nullptr;
WorkingShader g_working_shader = nullptr;
PostWarning g_post_warning = nullptr;

// Lowercase name -> the entry lookups find, per registry. Game thread only
// (module loading); rebuilt when a registry shrinks (rglResource_manager::reset).
struct Owner {
    std::size_t index;
    bool module;
};
struct Registry {
    std::size_t indexed = 0;
    std::unordered_map<std::string, Owner> names;
};
Registry g_registries[sizeof(module_resources::kKinds) / sizeof(module_resources::kKinds[0])];

std::string lowercase(const char* text) {
    std::string result(text != nullptr ? text : "");
    for (char& character : result) {
        if (character >= 'A' && character <= 'Z') character = static_cast<char>(character - 'A' + 'a');
    }
    return result;
}

bool from_module(const void* resource) {
    return *reinterpret_cast<const std::int32_t*>(static_cast<const std::uint8_t*>(resource) +
                                                  module_resources::kResourceFromModule) != 0;
}

template <typename T>
T& field(void* object, std::size_t offset) {
    return *reinterpret_cast<T*>(static_cast<std::uint8_t*>(object) + offset);
}

void rename_out_of_the_way(void* resource) {
    const std::string renamed = std::string(kRenamePrefix) + module_resources::name(resource);
    module_resources::assign_string(static_cast<std::uint8_t*>(resource) + module_resources::kResourceName,
                                    renamed.c_str());
}

// The module's material into the registered one, as the engine's update path does.
void copy_material(void* target, void* source) {
    field<std::uint32_t>(target, kMaterialFlags) = field<std::uint32_t>(source, kMaterialFlags);
    module_resources::copy_string(static_cast<std::uint8_t*>(target) + kMaterialShaderName,
                                  static_cast<std::uint8_t*>(source) + kMaterialShaderName);
    std::memcpy(static_cast<std::uint8_t*>(target) + kMaterialColour,
                static_cast<std::uint8_t*>(source) + kMaterialColour, 16);
    field<std::uint32_t>(target, kMaterialSpecular) = field<std::uint32_t>(source, kMaterialSpecular);
    for (std::size_t slot = 0; slot < 5; ++slot) {
        field<std::uint32_t>(target, kMaterialTextures + slot * sizeof(std::uint32_t)) =
            field<std::uint32_t>(source, kMaterialTextures + slot * sizeof(std::uint32_t));
    }
    // Resolved already (an earlier load): bind the module's shader now.
    if (field<std::uint32_t>(target, kMaterialShader) != 0) {
        void* const shader =
            g_working_shader(module_resources::manager(), static_cast<std::uint8_t*>(target) + kMaterialShaderName);
        if (shader != nullptr) touch_common::set_game_pointer(target, kMaterialShader, shader);
    }
}

void rebind_shader(void* from, void* to) {
    for (std::size_t index = 0, total = module_resources::count(Kind::Material); index < total; ++index) {
        void* const material = module_resources::entry(Kind::Material, index);
        if (touch_common::game_pointer(material, kMaterialShader) == from) {
            touch_common::set_game_pointer(material, kMaterialShader, to);
        }
    }
}

// `module` beats `base`, the entry lookups found so far.
void promote(Kind kind, void* base, void* module) {
    switch (kind) {
        case Kind::Material:
            copy_material(base, module);
            break;
        case Kind::Texture:
            if (field<std::uint32_t>(base, kTextureLoaded) == 0 && field<std::uint32_t>(module, kTextureLoaded) == 0) {
                field<std::uint32_t>(base, kTextureFlags) = field<std::uint32_t>(module, kTextureFlags);
            }
            break;
        case Kind::Shader:
            rename_out_of_the_way(base);
            rebind_shader(base, module);
            break;
        default:
            rename_out_of_the_way(base);
            break;
    }
}

bool copies_in_place(Kind kind) { return kind == Kind::Material || kind == Kind::Texture; }

// Records entries registered since the last look; `settle` applies the module rule.
void index(Kind kind, bool settle) {
    Registry& registry = g_registries[static_cast<int>(kind)];
    const std::size_t total = module_resources::count(kind);
    if (total < registry.indexed) {
        registry.indexed = 0;
        registry.names.clear();
    }
    for (std::size_t at = registry.indexed; at < total; ++at) {
        void* const entry = module_resources::entry(kind, at);
        const bool module = from_module(entry);
        const std::string key = lowercase(module_resources::name(entry));
        const auto found = registry.names.find(key);
        if (found == registry.names.end() || found->second.index >= total ||
            lowercase(module_resources::name(module_resources::entry(kind, found->second.index))) != key) {
            registry.names[key] = {at, module};
            continue;
        }
        if (!settle || module == found->second.module) continue;
        if (module) {
            promote(kind, module_resources::entry(kind, found->second.index), entry);
            found->second = copies_in_place(kind) ? Owner{found->second.index, true} : Owner{at, true};
        } else if (!copies_in_place(kind)) {
            rename_out_of_the_way(entry);
        }
    }
    registry.indexed = total;
}

void index_all(bool settle) {
    for (Kind kind : module_resources::kKinds) index(kind, settle);
}

void load_delta(const char* resource) {
    const std::string delta = kDeltaDirectory + lowercase(resource);
    if (!module_resources::file_exists(module_resources::brf_path(delta.c_str(), 0))) return;
    alignas(8) std::uint8_t name[module_resources::kStringSize];
    module_resources::make_string(name, delta.c_str());
    reinterpret_cast<ProcessStream>(g_original_process_stream)(module_resources::manager(), name, 0, false);
    module_resources::destroy_string(name);
}

void replacement_process_stream(void* manager, const void* name, int module, bool text_only);

// The CommonRes BRFs a missing wb_<name> module resource stands for; false when none exists.
bool load_base_copy(void* manager, const char* resource) {
    if (std::strncmp(resource, kWarbandPrefix, sizeof(kWarbandPrefix) - 1) != 0) return false;
    const char* bases[2] = {resource + sizeof(kWarbandPrefix) - 1, nullptr};
    for (const BaseNames& names : kWarbandBases) {
        if (strcasecmp(names.resource, resource) == 0) std::memcpy(bases, names.bases, sizeof(bases));
    }
    bool loaded = false;
    for (const char* base : bases) {
        if (base == nullptr || !module_resources::file_exists(module_resources::brf_path(base, 0))) continue;
        __android_log_print(ANDROID_LOG_WARN, kLogTag, "Resource/%s.brf is missing: loading CommonRes/%s.brf",
                            resource, base);
        alignas(8) std::uint8_t name[module_resources::kStringSize];
        module_resources::make_string(name, base);
        replacement_process_stream(manager, name, 0, false);
        module_resources::destroy_string(name);
        loaded = true;
    }
    return loaded;
}

void replacement_process_stream(void* manager, const void* name, int module, bool text_only) {
    const auto original = reinterpret_cast<ProcessStream>(g_original_process_stream);
    const char* const resource = name != nullptr ? module_resources::string_text(name) : nullptr;
    if (resource == nullptr || text_only) {
        original(manager, name, module, text_only);
        return;
    }
    if (!module_resources::file_exists(module_resources::brf_path(resource, module))) {
        if (module != 0 && load_base_copy(manager, resource)) return;
        const char* const folder = module != 0 ? "Resource" : "CommonRes";
        __android_log_print(ANDROID_LOG_WARN, kLogTag, "%s/%s.brf is missing: not loaded", folder, resource);
        const std::string warning = std::string("Missing resource file skipped: ") + folder + "/" + resource + ".brf";
        g_post_warning("%s", warning.c_str());
        return;
    }
    index_all(false);
    original(manager, name, module, text_only);
    if (module == 0 && std::strncmp(resource, kDeltaDirectory, sizeof(kDeltaDirectory) - 1) != 0) {
        load_delta(resource);
    }
    index_all(true);
}

void replacement_remove_gamma(void* manager) {
    for (const GamepadResource& resource : kGamepadResources) {
        if (!module_resources::registered(resource.kind, resource.name)) {
            module_resources::load_common(resource.file);
        }
    }
    reinterpret_cast<RemoveGamma>(g_original_remove_gamma)(manager);
}

}  // namespace

bool install(const char* owner_id) {
    modframework::Runtime& runtime = modframework::Runtime::instance();
    g_working_shader = reinterpret_cast<WorkingShader>(
        runtime.resolve_built_in_game_function(owner_id, modframework::kGameLibrary, kWorkingShaderOffset));
    g_post_warning = reinterpret_cast<PostWarning>(
        runtime.resolve_built_in_game_function(owner_id, modframework::kGameLibrary, kPostWarningOffset));
    return module_resources::resolve(owner_id) && g_working_shader != nullptr && g_post_warning != nullptr &&
           runtime.hook_built_in_function(owner_id, modframework::kGameLibrary, kProcessStreamOffset,
                                          reinterpret_cast<void*>(&replacement_process_stream),
                                          &g_original_process_stream) &&
           runtime.hook_built_in_function(owner_id, modframework::kGameLibrary, kRemoveGammaOffset,
                                          reinterpret_cast<void*>(&replacement_remove_gamma),
                                          &g_original_remove_gamma);
}

}  // namespace builtin::module_resource_merge
