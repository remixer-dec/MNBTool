#include "flaw_audit_scene_validation.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "modframework/policy.h"
#include "modframework/runtime.h"
#include "mods/builtin/module_resources.h"

// Operation::run's 791 and 793 handlers validate the position register, then
// dereference cur_mission->scene without checking either pointer. 791's bounds
// check only hides the bug for some coordinates. A character preview scene is
// independent of the mission scene and cannot satisfy this precondition.
//
// The register validator's 155 callers all belong to Operation::run. Rejecting
// here uses the engine's existing validation exit: no position/result write,
// normal neg/this_or_next handling, and run_op's statement-block error context.
// Other opcodes, invalid register IDs and valid scene queries keep their native
// validation. In particular 792 has its own absent-scene result and is untouched.
namespace builtin::flaw_audit_fixes {
namespace {

constexpr std::uintptr_t kValidateRegisterOffset = 0x00196718;
constexpr std::uintptr_t kCurrentOpcodeOffset = 0x003D9E28;
constexpr std::uintptr_t kScriptErrorOffset = 0x003D9E3A;
constexpr std::uintptr_t kScriptLineOffset = 0x003D9E44;
constexpr std::uintptr_t kCurMissionOffset = 0x007B9440;
constexpr std::uintptr_t kPostMessageOffset = 0x0024F4D4;
constexpr std::uint32_t kOpcodeMask = 0x0FFFFFFF;
constexpr std::uint32_t kRegisterCount = 128;
constexpr std::int32_t kErrorColor = static_cast<std::int32_t>(0xFFFF5555);

using ValidateRegister = int (*)(int index);
using PostMessage = void (*)(const void* text, const std::int32_t* color);

void* original_validator = nullptr;
const std::uint32_t* current_opcode = nullptr;
std::uint8_t* script_error = nullptr;
const std::int32_t* script_line = nullptr;
const std::uint32_t* current_mission = nullptr;
PostMessage post_message = nullptr;

int validate_register(int index) {
    const auto original = reinterpret_cast<ValidateRegister>(original_validator);
    const std::uint32_t code = *current_opcode & kOpcodeMask;
    if (static_cast<std::uint32_t>(index) >= kRegisterCount || (code != 791 && code != 793)) {
        return original(index);
    }
    const std::uint32_t mission = *current_mission;
    std::uint32_t scene = 0;
    if (mission != 0) {
        // Read the four-byte game slot through a game view, on both ABIs.
        const void* const view = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(mission));
        std::memcpy(&scene, view, sizeof(scene));
    }
    if (scene != 0) return original(index);

    *script_error = 1;
    char text[256];
    std::snprintf(text, sizeof(text),
                  "SCRIPT ERROR ON OPCODE %u: terrain query requires an active mission scene; LINE NO: %d:",
                  *current_opcode, *script_line);
    alignas(8) std::uint8_t message[module_resources::kStringSize];
    module_resources::make_string(message, text);
    post_message(message, &kErrorColor);
    module_resources::destroy_string(message);
    return 0;
}

}  // namespace

bool activate_scene_validation(const char* owner_id) {
    auto& runtime = modframework::Runtime::instance();
    const auto data = [&](std::uintptr_t offset, std::size_t size, bool write = false) {
        return runtime.resolve_built_in_game_data(owner_id, modframework::kGameLibrary, offset, size, write);
    };
    current_opcode = static_cast<const std::uint32_t*>(data(kCurrentOpcodeOffset, sizeof(std::uint32_t)));
    script_error = static_cast<std::uint8_t*>(data(kScriptErrorOffset, sizeof(std::uint8_t), true));
    script_line = static_cast<const std::int32_t*>(data(kScriptLineOffset, sizeof(std::int32_t)));
    current_mission = static_cast<const std::uint32_t*>(data(kCurMissionOffset, sizeof(std::uint32_t)));
    post_message = reinterpret_cast<PostMessage>(runtime.resolve_built_in_game_function(
        owner_id, modframework::kGameLibrary, kPostMessageOffset));
    return current_opcode != nullptr && script_error != nullptr && script_line != nullptr &&
           current_mission != nullptr && post_message != nullptr && module_resources::resolve(owner_id) &&
           runtime.hook_built_in_function(owner_id, modframework::kGameLibrary, kValidateRegisterOffset,
                                          reinterpret_cast<void*>(&validate_register), &original_validator) &&
           original_validator != nullptr;
}

}  // namespace builtin::flaw_audit_fixes
