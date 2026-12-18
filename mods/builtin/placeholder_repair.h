#pragma once

#include <cstddef>
#include <string>

// Part of Language Support Fixes: text variables a translator typed in another script.
namespace builtin::language_support_fixes {

// Rewrites, in place, each {…} variable the engine would not recognize (Basic_game::process_token
// prints "UNRECOGNIZED TOKEN") into the one it reads as: s<N>, reg<N> or playername. Returns the
// number rewritten. See placeholder_repair.cpp for what counts as a typo.
std::size_t repair_placeholders(std::string* text);

}  // namespace builtin::language_support_fixes
