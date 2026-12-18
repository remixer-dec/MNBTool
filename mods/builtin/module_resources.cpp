#include "module_resources.h"
#include "touch_common.h"

#include <cstring>

#include <strings.h>
#include <unistd.h>

#include "modframework/policy.h"
#include "modframework/runtime.h"
#include "mods/builtin/resource_overrides.h"

namespace builtin::module_resources {
namespace {

constexpr std::uintptr_t kResourceManagerOffset = 0x003E5AF0;  // rglResource_manager rgl_rm
constexpr std::size_t kModuleFolder = 0x504;                   // rglString
constexpr std::size_t kResourceManagerSize = kModuleFolder + kStringSize;
constexpr std::uintptr_t kMainFolderOffset = 0x0044F2DB;  // char[512], '/'-ended
constexpr std::size_t kMainFolderSize = 512;
constexpr std::uintptr_t kProcessStreamOffset = 0x001F42E4;  // process_stream(name, from_module, text_only)
constexpr std::uintptr_t kStringOffset = 0x0020DDF0;         // rglString(const char*)
constexpr std::uintptr_t kStringDestroyOffset = 0x0020DF1C;  // ~rglString()
constexpr std::uintptr_t kStringTextOffset = 0x0020DFF4;     // char_p() const
constexpr std::uintptr_t kStringAssignOffset = 0x0020E1A0;   // operator=(const char*)
constexpr std::uintptr_t kStringCopyOffset = 0x0020E0D8;     // operator=(rglString const&)

// Vectors (begin, end) per Kind, from register_resource 0x1f57ec and the
// lookups (search_mesh 0x1f7350, get_texture 0x1f4d50, get_working_shader
// 0x1fcb40, get_material 0x1f6840, get_body 0x1f8764, get_skeleton_model
// 0x1f884c, get_skeleton_anim 0x1f87d8).
constexpr std::size_t kVectors[] = {0x24, 0x440, 0x458, 0x470, 0x47C, 0x488, 0x494};

using MakeString = void* (*)(void* string, const char* text);
using DestroyString = void* (*)(void* string);
using StringText = const char* (*)(const void* string);
using AssignString = void* (*)(void* string, const char* text);
using CopyString = void* (*)(void* string, const void* source);

bool g_resolved = false;
std::uint8_t* g_manager = nullptr;
const char* g_main_folder = nullptr;
ProcessStream g_process_stream = nullptr;
MakeString g_make_string = nullptr;
DestroyString g_destroy_string = nullptr;
StringText g_string_text = nullptr;
AssignString g_assign_string = nullptr;
CopyString g_copy_string = nullptr;

touch_common::GameVector registry(Kind kind) {
    return touch_common::game_vector(g_manager, kVectors[static_cast<int>(kind)]);
}

std::string bounded(const char* text, std::size_t limit) {
    return text != nullptr ? std::string(text, strnlen(text, limit)) : std::string();
}

}  // namespace

bool resolve(const char* owner_id) {
    if (g_resolved) return true;
    modframework::Runtime& runtime = modframework::Runtime::instance();
    const auto function = [&](std::uintptr_t offset) {
        return runtime.resolve_built_in_game_function(owner_id, modframework::kGameLibrary, offset);
    };
    g_manager = static_cast<std::uint8_t*>(runtime.resolve_built_in_game_data(
        owner_id, modframework::kGameLibrary, kResourceManagerOffset, kResourceManagerSize));
    g_main_folder = static_cast<const char*>(runtime.resolve_built_in_game_data(
        owner_id, modframework::kGameLibrary, kMainFolderOffset, kMainFolderSize));
    g_process_stream = reinterpret_cast<ProcessStream>(function(kProcessStreamOffset));
    g_make_string = reinterpret_cast<MakeString>(function(kStringOffset));
    g_destroy_string = reinterpret_cast<DestroyString>(function(kStringDestroyOffset));
    g_string_text = reinterpret_cast<StringText>(function(kStringTextOffset));
    g_assign_string = reinterpret_cast<AssignString>(function(kStringAssignOffset));
    g_copy_string = reinterpret_cast<CopyString>(function(kStringCopyOffset));
    g_resolved = g_manager != nullptr && g_main_folder != nullptr && g_process_stream != nullptr &&
                 g_make_string != nullptr && g_destroy_string != nullptr && g_string_text != nullptr &&
                 g_assign_string != nullptr && g_copy_string != nullptr;
    return g_resolved;
}

std::uint8_t* manager() { return g_manager; }
const char* main_folder() { return g_main_folder; }
const char* module_folder() { return g_string_text(g_manager + kModuleFolder); }

std::size_t count(Kind kind) { return registry(kind).count; }
void* entry(Kind kind, std::size_t index) { return registry(kind).pointer(index); }

const char* name(const void* resource) {
    return g_string_text(static_cast<const std::uint8_t*>(resource) + kResourceName);
}

bool registered(Kind kind, const char* wanted) {
    for (std::size_t index = 0, total = count(kind); index < total; ++index) {
        const char* const text = name(entry(kind, index));
        if (text != nullptr && strcasecmp(text, wanted) == 0) return true;
    }
    return false;
}

void make_string(void* string, const char* text) { g_make_string(string, text); }
void destroy_string(void* string) { g_destroy_string(string); }
const char* string_text(const void* string) { return g_string_text(string); }
void assign_string(void* string, const char* text) { g_assign_string(string, text); }
void copy_string(void* string, const void* source) { g_copy_string(string, source); }

std::string brf_path(const char* resource, int from_module) {
    const std::string root = from_module != 0 ? bounded(module_folder(), 4096) + "Resource/"
                                              : bounded(g_main_folder, kMainFolderSize) + "CommonRes/";
    return root + resource + ".brf";
}

bool file_exists(const std::string& path) {
    return access(path.c_str(), F_OK) == 0 || !resource_overrides::redirect(path.c_str()).empty();
}

bool load_common(const char* resource, ProcessStream process_stream) {
    if (!file_exists(brf_path(resource, 0))) return false;
    alignas(8) std::uint8_t string[kStringSize];
    g_make_string(string, resource);
    (process_stream != nullptr ? process_stream : g_process_stream)(g_manager, string, 0, false);
    g_destroy_string(string);
    return true;
}

}  // namespace builtin::module_resources
