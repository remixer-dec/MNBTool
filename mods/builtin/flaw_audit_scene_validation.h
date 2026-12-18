#pragma once

namespace builtin::flaw_audit_fixes {

// Add the missing scene precondition to the engine's script register validator.
bool activate_scene_validation(const char* owner_id);

}  // namespace builtin::flaw_audit_fixes
