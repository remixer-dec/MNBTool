#include "flaw_audit_body_merge.h"
#include "flaw_audit_fixes.h"
#include "../engine_recompile/body_union.h"
#include "../engine_recompile/engine_recompile.h"

#include <atomic>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <utility>

#include <android/log.h>

#include "modframework/policy.h"
#include "modframework/runtime.h"
#include "modframework/thread_state.h"

// The node vectors grow without a limit (add_body_part, 0x106d3c), but
// merge_body_parts_with_exclusion accumulates their sorted union in 8192
// stack slots. Its five stock callers have the SAME fixed limit. Valid dense
// queries overwrite the helper's saved LR before it can return to the caller.
//
// Replace both allocations: each query owns a growable, four-byte-slot list.
// The helper returns its current allocation; checked caller edits retain that
// pointer for subsequent merges AND consumption. No bodies are dropped. The
// existing queries still choose hits, run virtual methods and update state.
// Move each loop's non-flag-setting grid-pointer decrement into the vacated
// argument move, then receive the new list pointer after BL. update_camera
// also reconstructs its list base: transfer it before repurposing fp.
//
// These are source-game patches, not translator rules. Every source word is
// checked, all five callers are migrated together, and nested/threaded queries
// keep independent storage until their original consumer has returned.
namespace builtin::flaw_audit_fixes {
namespace {
constexpr std::uintptr_t kMerge = 0xAE7F8;
constexpr std::uintptr_t kVisibility = 0x5ADAC;
constexpr std::uintptr_t kRaycast = 0x74C4C;
constexpr std::uintptr_t kCamera = 0x2D69A0;
constexpr std::uintptr_t kFocus = 0x2DD700;
constexpr std::uintptr_t kMapMouse = 0x325D90;

struct Patch { std::uintptr_t offset; std::uint32_t stock, replacement; };
constexpr Patch kListPatches[] = {
    {0x5AFE4, 0xE1A02005, 0xE24AA008}, // mov r2,r5 -> sub sl,sl,#8
    {0x5AFF4, 0xE24AA008, 0xE1A05000}, // sub sl,sl,#8 -> mov r5,r0
    {0x74E38, 0xE1A02007, 0xE24AA008},
    {0x74E4C, 0xE24AA008, 0xE1A07000},
    {0x2D9CEC, 0xE1A0200B, 0xE2455008},
    {0x2D9CFC, 0xE2455008, 0xE1A0B000},
    {0x2D9D2C, 0xE28EB098, 0xE1A0800B}, // retain list in r8 before fp becomes capsule
    {0x2D9D38, 0xE28D8098, 0xE28EB098}, // capsule base, from the same lr value
    {0x2DDBBC, 0xE1A0B002, 0xE2455008},
    {0x2DDBD4, 0xE2455008, 0xE1A0B000},
    {0x3268FC, 0xE1A0200A, 0xE2466008},
    {0x32690C, 0xE2466008, 0xE1A0A000},
};

// The checked callers add a raw ARM32 result word to the void source ABI.
// Keep the original-chain adapter scalar too: the source leaves a count (or
// an unspecified word) in r0, never a pointer that an adapter should decode.
using Merge = std::uint32_t (*)(void*, int, void*, int*);
using Visibility = bool (*)(void*, const void*, const void*, float, void*);
using Raycast = float (*)(const void*, const void*, void*, void*);
using Update = void (*)(void*, float);
using Focus = void (*)(void*);
void* original_merge;
void* original_visibility;
void* original_raycast;
void* original_camera;
void* original_focus;
void* original_map_mouse;
std::uintptr_t source_base;
const char* owner = nullptr;
bool ready;

struct Query;
struct ThreadState { Query* current_query = nullptr; };
struct Query {
    ThreadState& state;
    Query* parent;
    std::uintptr_t call_return;
    std::uint32_t* values = nullptr;
    std::uint32_t* scratch = nullptr;
    std::size_t capacity = 0, scratch_capacity = 0;
    int size = 0;
    int* count_slot = nullptr;
    explicit Query(std::uintptr_t call) : state(modframework::thread_state<ThreadState>()),
        parent(state.current_query), call_return(call) { state.current_query = this; }
    Query(const Query&) = delete;
    Query& operator=(const Query&) = delete;
    ~Query() {
        state.current_query = parent;
        std::free(values);
        std::free(scratch);
    }
};

template<class T> T field(const void* base, std::size_t offset) {
    T value;
    std::memcpy(&value, static_cast<const std::uint8_t*>(base) + offset, sizeof(value));
    return value;
}
const std::uint8_t* game_address(std::uint32_t address) {
    return reinterpret_cast<const std::uint8_t*>(modframework::Runtime::instance().game_memory_base() + address);
}

// Patched callers pass no destination, so a broken contract cannot go back
// to the stock merge: it is repaired instead, once logged. The caller's count
// is authoritative, as for the stock helper (dest[0..*count)): a loop that
// starts again from 0 keeps that prefix of the list. A node or growth that
// cannot be merged is skipped, and so is a null body part. A node holding
// parts at game address 0 is not a list (device, ARM64: its first read
// aborted the game; on ARMv7 it would fault).
void contract_failure(const char* what) {
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true))
        modframework::log_built_in(owner, ANDROID_LOG_WARN, "collision body list: %s; node skipped or count clamped", what);
}

std::uint32_t* merge_values(Query* query, void* node, int exclusion, int* count) {
    query->count_slot = count;
    if (*count < 0 || *count > query->size) {
        contract_failure("count out of step");
        *count = *count < 0 ? 0 : query->size;
    }
    query->size = *count;
    const std::uint32_t begin = field<std::uint32_t>(node, 0);
    const std::uint32_t end = field<std::uint32_t>(node, 4);
    if (end < begin || ((end - begin) & 3) || (begin == 0 && end != 0)) {
        contract_failure("malformed node");
        return query->values;
    }
    const std::size_t incoming = (end - begin) / 4;
    const std::size_t max_capacity = SIZE_MAX / sizeof(std::uint32_t) < static_cast<std::size_t>(INT_MAX) ?
        SIZE_MAX / sizeof(std::uint32_t) : static_cast<std::size_t>(INT_MAX);
    if (incoming > max_capacity - static_cast<std::size_t>(query->size)) {
        contract_failure("list too long");
        return query->values;
    }
    const std::size_t required = incoming + static_cast<std::size_t>(query->size);
    if (required > query->scratch_capacity) {
        const std::size_t grown = query->scratch_capacity <= max_capacity / 2 ?
            query->scratch_capacity * 2 : max_capacity;
        const std::size_t capacity = required > grown ? required : grown;
        void* const allocation = std::realloc(query->scratch, capacity * sizeof(std::uint32_t));
        if (allocation == nullptr) {
            contract_failure("out of memory");
            return query->values;
        }
        query->scratch = static_cast<std::uint32_t*>(allocation);
        query->scratch_capacity = capacity;
    }
    std::size_t written = 0;
    engine_recompile::merge_body_union(query->size, incoming,
        [&](std::size_t index) { return query->values[index]; },
        [&](std::size_t index) { return field<std::uint32_t>(game_address(begin), index * 4); },
        [&](std::uint32_t part) {
            return part != 0 &&
                (field<std::uint32_t>(game_address(part), 8) & static_cast<std::uint32_t>(exclusion)) == 0;
        },
        [&](std::uint32_t part) { query->scratch[written++] = part; });
    std::swap(query->values, query->scratch);
    std::swap(query->capacity, query->scratch_capacity);
    query->size = static_cast<int>(written);
    *count = query->size;
    return query->values;
}

std::uint32_t merge_body_parts(void* node, int exclusion, void* destination, int* count) {
    const auto caller = reinterpret_cast<std::uintptr_t>(__builtin_return_address(0));
    auto& state = modframework::thread_state<ThreadState>();
    Query* const query = state.current_query;
    if (!ready || query == nullptr || caller - source_base != query->call_return) {
        reinterpret_cast<Merge>(original_merge)(node, exclusion, destination, count);
        return 0; // Unmodified callers have a void return contract.
    }
    const auto* result = merge_values(query, node, exclusion, count);
    if (result == nullptr) return 0;
    const auto address = reinterpret_cast<std::uintptr_t>(result);
    const auto base = modframework::Runtime::instance().game_memory_base();
    if (address <= base || address - base > UINT32_MAX) std::abort();
    return static_cast<std::uint32_t>(address - base);
}

bool visibility(void* scene, const void* from, const void* to, float radius, void* hit) {
    bool result;
    if (engine_recompile::scene_visibility_if_enabled(scene, from, to, radius, hit, result)) return result;
    Query query(0x5AFF4);
    return reinterpret_cast<Visibility>(original_visibility)(scene, from, to, radius, hit);
}
float raycast(const void* from, const void* to, void* body, void* entity) {
    Query query(0x74E4C);
    return reinterpret_cast<Raycast>(original_raycast)(from, to, body, entity);
}
void camera(void* window, float dt) {
    Query query(0x2D9CFC);
    reinterpret_cast<Update>(original_camera)(window, dt);
}
void focus(void* window) {
    Query query(0x2DDBD4);
    reinterpret_cast<Focus>(original_focus)(window);
}
void map_mouse(void* window, float dt) {
    Query query(0x32690C);
    reinterpret_cast<Update>(original_map_mouse)(window, dt);
}
} // namespace

bool scene_visibility_hooked() { return ready; }
bool activate_body_merge(const char* owner_id) {
    auto& runtime = modframework::Runtime::instance();
    owner = owner_id;
    source_base = reinterpret_cast<std::uintptr_t>(runtime.resolve_built_in_game_function(
        owner_id, modframework::kGameLibrary, kMerge)) - kMerge;
    // Fail before installing a coupled patch if any original word differs.
    for (const auto& patch : kListPatches) {
        const void* const source = runtime.resolve_built_in_game_data(owner_id, modframework::kGameLibrary,
                                                                     patch.offset, sizeof(patch.stock), false);
        if (source == nullptr || field<std::uint32_t>(source, 0) != patch.stock) return false;
    }
    if (!runtime.hook_built_in_function(owner_id, modframework::kGameLibrary, kMerge,
                                        reinterpret_cast<void*>(&merge_body_parts), &original_merge) || !original_merge ||
        !runtime.hook_built_in_function(owner_id, modframework::kGameLibrary, kVisibility,
                                        reinterpret_cast<void*>(&visibility), &original_visibility) || !original_visibility ||
        !runtime.hook_built_in_function(owner_id, modframework::kGameLibrary, kRaycast,
                                        reinterpret_cast<void*>(&raycast), &original_raycast) || !original_raycast ||
        !runtime.hook_built_in_function(owner_id, modframework::kGameLibrary, kCamera,
                                        reinterpret_cast<void*>(&camera), &original_camera) || !original_camera ||
        !runtime.hook_built_in_function(owner_id, modframework::kGameLibrary, kFocus,
                                        reinterpret_cast<void*>(&focus), &original_focus) || !original_focus ||
        !runtime.hook_built_in_function(owner_id, modframework::kGameLibrary, kMapMouse,
                                        reinterpret_cast<void*>(&map_mouse), &original_map_mouse) || !original_map_mouse)
        return false;
    std::size_t completed = 0;
    for (const auto& patch : kListPatches) {
        bool applied = false;
        if (!runtime.patch_built_in_bytes(owner_id, modframework::kGameLibrary, patch.offset,
                                          &patch.stock, &patch.replacement, sizeof(patch.stock), &applied) || !applied) {
            while (completed != 0) {
                const auto& prior = kListPatches[--completed];
                bool restored = false;
                if (!runtime.patch_built_in_bytes(owner_id, modframework::kGameLibrary, prior.offset,
                    &prior.replacement, &prior.stock, sizeof(prior.stock), &restored) || !restored) std::abort();
            }
            return false;
        }
        ++completed;
    }
    ready = true;
    return true;
}
} // namespace builtin::flaw_audit_fixes
