#pragma once
#include <cstdint>

namespace builtin::flaw_audit_fixes::effect_filters {
void bind(std::uintptr_t window);
extern void* original_attrib;
extern void* original_commit;
std::uint32_t attrib(std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t);
std::uint32_t commit(std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t);
}
