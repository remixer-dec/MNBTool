#pragma once

namespace builtin::module_resource_merge {

// Hooks process_stream and the end of a module's resource loads; see the .cpp.
bool install(const char* owner_id);

}  // namespace builtin::module_resource_merge
