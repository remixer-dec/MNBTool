#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace modframework {
class Runtime;
}

// The engine's resource registries (rglResource_manager, 0x3e5af0) and its
// load_resource path, shared by Third-party Module Support and Crouching.
// Every registry is a vector of rglResource* whose name (rglString) is at +4;
// lookups take the first entry of a name (meshes binary-search a sorted copy).
namespace builtin::module_resources {

enum class Kind { Mesh, Texture, Shader, Material, Body, Skeleton, Animation };
constexpr Kind kKinds[] = {Kind::Mesh,     Kind::Texture,  Kind::Shader,   Kind::Material,
                           Kind::Body,     Kind::Skeleton, Kind::Animation};

constexpr std::size_t kStringSize = 0x90;
constexpr std::size_t kResourceName = 0x4;         // rglString
constexpr std::size_t kResourceFromModule = 0x9C;  // int: the load_mod_resource stream registered it

// Resolves the engine functions and data once; false when any is missing.
bool resolve(const char* owner_id);

std::uint8_t* manager();
const char* main_folder();
// The selected module's folder (rglResource_manager+0x504), '/'-ended.
const char* module_folder();

// The registry's entries by index (below count). No raw vector pointers: the
// game's pointer slots are not native pointers on every target.
std::size_t count(Kind kind);
void* entry(Kind kind, std::size_t index);
const char* name(const void* resource);
bool registered(Kind kind, const char* name);

// rglString helpers on caller-provided 0x90-byte storage.
void make_string(void* string, const char* text);
void destroy_string(void* string);
const char* string_text(const void* string);
void assign_string(void* string, const char* text);
void copy_string(void* string, const void* source);

// The BRF a load_resource (from_module 0) or load_mod_resource line names.
std::string brf_path(const char* name, int from_module);
// The game would find it: on disk or in a Resource Overrides layer.
bool file_exists(const std::string& path);

using ProcessStream = void (*)(void* manager, const void* name, int from_module, bool text_only);
// Loads `name` as a load_resource line does, through `process_stream` (the
// engine's own when null). False, loading nothing, when the file is absent.
bool load_common(const char* name, ProcessStream process_stream = nullptr);

}  // namespace builtin::module_resources
