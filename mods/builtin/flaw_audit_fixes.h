#pragma once

namespace builtin::flaw_audit_fixes {

bool register_with_framework();
// Logs, under `tag`, every event wait in progress and each blocked thread's
// game call sites (known handover sites named). False without the hang watch.
bool log_thread_states(const char* tag);
// fill_buffers' refill branches patched to reuse the mesh's buffer: bit 0 the
// index path (0x1ed690), bit 1 the vertex path (0x1ed860).
unsigned buffer_refill_patches();
// Whether the scene visibility query (0x5adac) runs through this mod's hook,
// whose body union Engine Recompile's native query implements.
bool scene_visibility_hooked();

}  // namespace builtin::flaw_audit_fixes
