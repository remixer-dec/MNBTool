#include "saves_internal.h"

#include <android/log.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>

#include "save_checksum.h"
#include "save_writer.h"
#include "modframework/policy.h"
#include "modframework/runtime.h"

#if defined(__aarch64__)
#include "sr_mod_handle.hpp"
#endif

// Saves (builtin.saves), the save body's block writer and verifier (moved from
// Optimized Engine Remake): the stock serializer's writes reach the staged file in
// 64 KiB blocks, and the reopened stage is checked in blocks with the stock
// checksum and its final-byte quirk. Both apply only to the save this mod's
// transaction runs, and only where no other mod hooks the save path.

namespace builtin::saves {
namespace {

// The block helpers live with Optimized Engine Remake's host-tested code (mods/engine_recompile).
using engine_recompile::read_save_checksum;
using engine_recompile::SaveBlockWriter;
using engine_recompile::SaveChecksum;
using engine_recompile::SaveChecksumStatus;

constexpr std::uintptr_t kSaveGame = 0x260014;
constexpr std::uintptr_t kChecksumStart = 0x260638;
constexpr std::uintptr_t kInputTryOpen = 0x261684;
constexpr std::uintptr_t kInputClose = 0x2614e0;
constexpr std::uintptr_t kInputVtable = 0x3d42f8;
constexpr std::uintptr_t kSaveState = 0x260a80;
constexpr std::uintptr_t kOutputVtable = 0x3d4408;
constexpr std::uintptr_t kStringText = 0x20dff4;
constexpr std::uintptr_t kStringIndex = 0x20e07c;
constexpr std::uintptr_t kOutputWriters[] = {
    0x2632ac, 0x263384, 0x263448, 0x26348c, 0x263520, 0x2635b4, 0x2636a4, 0x263794, 0x2637d8,
};
constexpr std::size_t kTryOpenSlot = 120;
constexpr std::size_t kCloseSlot = 132;
constexpr std::size_t kInputFile = 308;
constexpr std::size_t kInputClosed = 312;
constexpr std::size_t kWriterSumFromInput = 0x280;
constexpr std::size_t kOutputOpen = 313;
constexpr std::size_t kOutputSum = 320;
constexpr int kVerifiedClose = 2;

constexpr std::uint32_t kStockVerifier[] = {
    0xe5990268, 0xe3a06000, 0xe3500000, 0x0a000052,
    0xe28dec01, 0xe3a07000, 0xe28e405f,
};

// Match the reopened stream to the checksum in the same save frame. Keep the
// expected checksum in callee-saved registers so the verified path can run the
// stock comparison and load the log callback before the first status message.
// Translated patches support LDM without writeback for this pair of words.
constexpr std::uint32_t kBlockVerifier[] = {
    0xe28d0e16,  // add r0, sp, #0x160
    0xe59d1024,  // ldr r1, [sp, #0x24]
    0xe89100c0,  // ldmia r1, {r6, r7}
    0xeb0003a5,  // bl 0x2614e0
    0xe3500002,  // cmp r0, #2
    0x1a000015,  // bne 0x2606a8
    0xea000056,  // b 0x2607b0
};
static_assert(sizeof(kStockVerifier) == sizeof(kBlockVerifier));

// Only the checked save patch passes the address of the matching checksum.
// Ordinary callers and the stock close use only the stream argument.
using InputClose = int (*)(void*);
void* g_original_close = nullptr;
const char* g_owner = nullptr;
std::uintptr_t g_game_base = 0;
std::uint32_t g_input_vtable = 0;
bool g_verifier_linked = false;
std::uint32_t g_output_vtable = 0;
void* g_original_save_state = nullptr;
void* g_original_string = nullptr;
void* g_original_c_string = nullptr;
void* g_original_char = nullptr;
void* g_original_int = nullptr;
void* g_original_uint = nullptr;
void* g_original_long = nullptr;
void* g_original_ulong = nullptr;
void* g_original_bool = nullptr;
void* g_original_float = nullptr;
using SaveState = int (*)(void*, void*);
using WriteValue = void* (*)(void*, const void*);

// The transaction serializes saves. Only that serializer owns the stack-local
// stream identified here. Other streams, even on another thread, stay live.
std::atomic<void*> g_active_output{nullptr};
SaveBlockWriter g_writer;

template <typename T>
T field(const void* object, std::size_t offset) {
    T value;
    std::memcpy(&value, static_cast<const std::uint8_t*>(object) + offset, sizeof(value));
    return value;
}

std::FILE* stream_file(const void* stream) {
    const std::uint32_t slot = field<std::uint32_t>(stream, kInputFile);
#if defined(__aarch64__)
    return sr_mod::GuestHandle<std::FILE*, SR_HANDLE_FILE>{slot}.get();
#else
    std::FILE* file = nullptr;
    static_assert(sizeof(file) == sizeof(slot));
    std::memcpy(&file, &slot, sizeof(file));
    return file;
#endif
}

int close_save_input(void* stream, std::uint32_t expected_address) {
    if (!g_verifier_linked || stream == nullptr || !save_in_progress() ||
        g_game_base + expected_address != reinterpret_cast<std::uintptr_t>(stream) + kWriterSumFromInput ||
        field<std::uint32_t>(stream, 0) != g_input_vtable) {
        return reinterpret_cast<InputClose>(g_original_close)(stream);
    }

    const auto started = std::chrono::steady_clock::now();
    auto* file = stream_file(stream);
    const bool write_failed = current_save_failed();
    const SaveChecksum checksum = write_failed ? SaveChecksum{} : read_save_checksum(file);
    const bool closed = file != nullptr && std::fclose(file) == 0;
    static_cast<std::uint8_t*>(stream)[kInputClosed] = 1;
    const bool verified = closed && checksum.status == SaveChecksumStatus::kOk &&
                          checksum.sum == field<std::uint64_t>(stream, kWriterSumFromInput);
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - started).count();
    modframework::log_built_in(g_owner, verified ? ANDROID_LOG_INFO : ANDROID_LOG_WARN,
                               "save verify: %s bytes=%llu time_us=%lld read_status=%d close_ok=%d",
                               verified ? "passed" : "failed", static_cast<unsigned long long>(checksum.bytes),
                               static_cast<long long>(elapsed), static_cast<int>(checksum.status), int(closed));
    return verified ? kVerifiedClose : 1;
}

int save_state(void* game, void* stream) {
    if (stream == nullptr || !save_in_progress() ||
        g_active_output.load(std::memory_order_relaxed) != nullptr ||
        field<std::uint32_t>(stream, 0) != g_output_vtable || !field<std::uint8_t>(stream, kOutputOpen)) {
        return reinterpret_cast<SaveState>(g_original_save_state)(game, stream);
    }

    auto* file = stream_file(stream);
    if (file == nullptr) return reinterpret_cast<SaveState>(g_original_save_state)(game, stream);
    const auto started = std::chrono::steady_clock::now();
    g_writer.start(file);
    g_active_output.store(stream, std::memory_order_relaxed);
    const int result = reinterpret_cast<SaveState>(g_original_save_state)(game, stream);
    g_active_output.store(nullptr, std::memory_order_relaxed);
    g_writer.finish();
    if (g_writer.failed()) fail_current_save();
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - started).count();
    modframework::log_built_in(g_owner, g_writer.failed() ? ANDROID_LOG_WARN : ANDROID_LOG_INFO,
                               "save body write: %s bytes=%llu blocks=%u time_us=%lld",
                               g_writer.failed() ? "failed" : "passed",
                               static_cast<unsigned long long>(g_writer.bytes()), g_writer.blocks(),
                               static_cast<long long>(elapsed));
    return result;
}

void add_output_sum(void* stream, std::uint64_t bytes_sum) {
    const auto sum = field<std::uint64_t>(stream, kOutputSum) + bytes_sum;
    std::memcpy(static_cast<std::uint8_t*>(stream) + kOutputSum, &sum, sizeof(sum));
}

template <std::size_t Size>
bool write_scalar(void* stream, const void* value) {
    if (stream == nullptr || g_active_output.load(std::memory_order_relaxed) != stream) return false;
    if (field<std::uint8_t>(stream, kOutputOpen)) {
        add_output_sum(stream, g_writer.scalar<Size>(value));
    }
    return true;
}

void write_text(void* stream, const void* data, std::uint32_t size) {
    add_output_sum(stream, g_writer.text(data, size));
}

void* write_game_string(void* stream, const void* string) {
    if (stream == nullptr || g_active_output.load(std::memory_order_relaxed) != stream)
        return reinterpret_cast<WriteValue>(g_original_string)(stream, string);
    if (!field<std::uint8_t>(stream, kOutputOpen)) return stream;
    const auto size = field<std::int32_t>(string, 12);
    const auto address = field<std::uint32_t>(string, 4);
    if (size < 0 || (size != 0 && address == 0)) {
        g_writer.fail();
    } else {
        // Stock uses the same backing bytes for const operator[] and char_p.
        const void* data = reinterpret_cast<const void*>(g_game_base + address);
        write_text(stream, data, static_cast<std::uint32_t>(size));
    }
    return stream;
}

void* write_c_string(void* stream, const void* value) {
    if (stream == nullptr || g_active_output.load(std::memory_order_relaxed) != stream)
        return reinterpret_cast<WriteValue>(g_original_c_string)(stream, value);
    if (!field<std::uint8_t>(stream, kOutputOpen)) return stream;
    if (value == nullptr) {
        g_writer.fail();
        return stream;
    }
    const auto size = std::strlen(static_cast<const char*>(value));
    if (size > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) g_writer.fail();
    else write_text(stream, value, static_cast<std::uint32_t>(size));
    return stream;
}

void* write_char(void* stream, const void* value) {
    if (write_scalar<1>(stream, value)) return stream;
    return reinterpret_cast<WriteValue>(g_original_char)(stream, value);
}
void* write_int(void* stream, const void* value) {
    if (write_scalar<4>(stream, value)) return stream;
    return reinterpret_cast<WriteValue>(g_original_int)(stream, value);
}
void* write_uint(void* stream, const void* value) {
    if (write_scalar<4>(stream, value)) return stream;
    return reinterpret_cast<WriteValue>(g_original_uint)(stream, value);
}
void* write_long(void* stream, const void* value) {
    if (write_scalar<8>(stream, value)) return stream;
    return reinterpret_cast<WriteValue>(g_original_long)(stream, value);
}
void* write_ulong(void* stream, const void* value) {
    if (write_scalar<8>(stream, value)) return stream;
    return reinterpret_cast<WriteValue>(g_original_ulong)(stream, value);
}
void* write_bool(void* stream, const void* value) {
    if (write_scalar<1>(stream, value)) return stream;
    return reinterpret_cast<WriteValue>(g_original_bool)(stream, value);
}
void* write_float(void* stream, const void* value) {
    if (write_scalar<4>(stream, value)) return stream;
    return reinterpret_cast<WriteValue>(g_original_float)(stream, value);
}

bool link_save_writer(const char* owner) {
    auto& runtime = modframework::Runtime::instance();
    const char* const game = modframework::kGameLibrary;
    if (runtime.built_in_function_claimed(owner, game, kSaveState) ||
        runtime.built_in_function_claimed(owner, game, kStringText) ||
        runtime.built_in_function_claimed(owner, game, kStringIndex)) return false;
    const void* const vtable = runtime.resolve_built_in_game_data(owner, game, kOutputVtable, 48, false);
    if (vtable == nullptr) return false;
    g_output_vtable = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(vtable) - g_game_base);
    const std::uint32_t image_base = g_output_vtable - kOutputVtable;
    for (std::size_t i = 0; i < sizeof(kOutputWriters) / sizeof(kOutputWriters[0]); ++i) {
        const auto offset = kOutputWriters[i];
        if (field<std::uint32_t>(vtable, (3 + i) * sizeof(std::uint32_t)) != image_base + offset ||
            runtime.built_in_function_claimed(owner, game, offset) ||
            !runtime.built_in_function_hook_enabled(owner, game, offset)) return false;
    }
    // Install the scope last. A partial set of links delegates every writer
    // call through its stock trampoline because the buffer is never active.
    return runtime.hook_built_in_function(owner, game, 0x2632ac, reinterpret_cast<void*>(&write_game_string), &g_original_string) &&
           runtime.hook_built_in_function(owner, game, 0x263384, reinterpret_cast<void*>(&write_c_string), &g_original_c_string) &&
           runtime.hook_built_in_function(owner, game, 0x263448, reinterpret_cast<void*>(&write_char), &g_original_char) &&
           runtime.hook_built_in_function(owner, game, 0x26348c, reinterpret_cast<void*>(&write_int), &g_original_int) &&
           runtime.hook_built_in_function(owner, game, 0x263520, reinterpret_cast<void*>(&write_uint), &g_original_uint) &&
           runtime.hook_built_in_function(owner, game, 0x2635b4, reinterpret_cast<void*>(&write_long), &g_original_long) &&
           runtime.hook_built_in_function(owner, game, 0x2636a4, reinterpret_cast<void*>(&write_ulong), &g_original_ulong) &&
           runtime.hook_built_in_function(owner, game, 0x263794, reinterpret_cast<void*>(&write_bool), &g_original_bool) &&
           runtime.hook_built_in_function(owner, game, 0x2637d8, reinterpret_cast<void*>(&write_float), &g_original_float) &&
           runtime.hook_built_in_function(owner, game, kSaveState, reinterpret_cast<void*>(&save_state), &g_original_save_state);
}

}  // namespace

void link_writer(const char* owner) {
    auto& runtime = modframework::Runtime::instance();
    const char* const game = modframework::kGameLibrary;
    if (!save_transaction_ready() ||
        runtime.built_in_function_claimed(owner, game, kSaveGame) ||
        runtime.built_in_function_claimed(owner, game, kInputTryOpen) ||
        runtime.built_in_function_claimed(owner, game, kInputClose)) return;

    const void* const vtable = runtime.resolve_built_in_game_data(
        owner, game, kInputVtable, kCloseSlot + sizeof(std::uint32_t), false);
    if (vtable == nullptr) return;
    g_game_base = runtime.game_memory_base();
    g_input_vtable = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(vtable) - g_game_base);
    const std::uint32_t image_base = g_input_vtable - kInputVtable;
    if (field<std::uint32_t>(vtable, kTryOpenSlot) != image_base + kInputTryOpen ||
        field<std::uint32_t>(vtable, kCloseSlot) != image_base + kInputClose ||
        !runtime.hook_built_in_function(owner, game, kInputClose,
            reinterpret_cast<void*>(&close_save_input), &g_original_close) || g_original_close == nullptr) return;

    g_owner = owner;
    bool applied = false;
    g_verifier_linked = runtime.patch_built_in_bytes(owner, game, kChecksumStart, kStockVerifier, kBlockVerifier,
                                                    sizeof(kStockVerifier), &applied) && applied;
    modframework::log_built_in(owner, g_verifier_linked ? ANDROID_LOG_INFO : ANDROID_LOG_WARN,
                               "save verify: %s", g_verifier_linked ? "block reads active" : "stock loop active");
    const bool writer_linked = g_verifier_linked && link_save_writer(owner);
    modframework::log_built_in(owner, ANDROID_LOG_INFO, "save writer: %s",
                              writer_linked ? "block writes active" : "stock writer active");
}

}  // namespace builtin::saves
