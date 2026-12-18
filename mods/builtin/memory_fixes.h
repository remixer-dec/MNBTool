#pragma once

#include <string>

namespace builtin::memory_fixes {

bool register_with_framework();

// Returns address space this 32-bit process never uses (see memory_fixes.cpp).
// Called once from Java in the game process, before the game library loads.
// A summary for the log, or empty where there is nothing to do.
std::string reclaim_address_space();

}  // namespace builtin::memory_fixes
