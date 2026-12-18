#pragma once

namespace builtin::bone_limit {

// Lets meshes use up to 32 bones, as PC does; see the .cpp.
bool install(const char* owner_id);

}  // namespace builtin::bone_limit
