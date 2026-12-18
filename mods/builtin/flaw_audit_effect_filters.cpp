#include "modframework/direct_hook.h"
#include "flaw_audit_effect_filters.h"

namespace builtin::flaw_audit_fixes::effect_filters {
namespace {
modframework::GameMemory memory;
MF_DIRECT_INLINE bool has_technique(std::uint32_t effect) {
    return effect != 0 && memory.read<std::uint32_t>(effect + 0x48u) != 0 &&
        memory.read<std::int32_t>(effect + 0x4cu) >= 0;
}
}
void* original_attrib = nullptr;
void* original_commit = nullptr;
void bind(std::uintptr_t window) { memory.bind(window); }

MF_DIRECT_HOOK std::uint32_t attrib(std::uint32_t r0, std::uint32_t r1,
                                    std::uint32_t r2, std::uint32_t r3) {
    if (!has_technique(r0)) return UINT32_MAX;
    [[clang::musttail]] return reinterpret_cast<modframework::DirectOriginal>(original_attrib)(r0,r1,r2,r3);
}
MF_DIRECT_HOOK std::uint32_t commit(std::uint32_t r0, std::uint32_t r1,
                                    std::uint32_t r2, std::uint32_t r3) {
    if (!has_technique(r0)) return 0;
    [[clang::musttail]] return reinterpret_cast<modframework::DirectOriginal>(original_commit)(r0,r1,r2,r3);
}
}
