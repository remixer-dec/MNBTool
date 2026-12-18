#pragma once

#include <cstdint>
#include <cstdio>
#include <sys/stat.h>

namespace builtin::engine_recompile {

enum class SaveChecksumStatus { kOk, kInvalidFile, kShortRead, kReadError, kSizeChanged };

struct SaveChecksum {
    SaveChecksumStatus status = SaveChecksumStatus::kInvalidFile;
    std::uint64_t bytes = 0;
    std::uint64_t sum = 0;
};

// The verifier receives a newly reopened stream at offset zero. When the
// descriptor supplies a size, use it to detect premature EOF. A document
// provider can also supply a stream without a file size.
inline SaveChecksum read_save_checksum(std::FILE* file) {
    if (file == nullptr) return {};
    struct stat info {};
    const int fd = ::fileno(file);
    const bool sized = fd >= 0 && ::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size >= 0;
    const auto expected = sized ? static_cast<std::uint64_t>(info.st_size) : 0;

    SaveChecksum result;
    std::uint8_t block[64 * 1024];
    std::uint8_t last_byte = 0;
    for (;;) {
        const auto count = std::fread(block, 1, sizeof(block), file);
        result.bytes += count;
        if (sized && result.bytes > expected) {
            result.status = SaveChecksumStatus::kSizeChanged;
            return result;
        }
        std::uint32_t block_sum = 0;
        for (std::size_t i = 0; i < count; ++i) block_sum += block[i];
        result.sum += block_sum;
        if (count != 0) last_byte = block[count - 1];
        if (count < sizeof(block)) break;
    }

    if (std::ferror(file) || !std::feof(file)) {
        result.status = SaveChecksumStatus::kReadError;
    } else if (sized && result.bytes < expected) {
        result.status = SaveChecksumStatus::kShortRead;
    } else if (result.bytes != 0) {
        // Stock adds the last byte once more after its EOF read.
        result.sum += last_byte;
        result.status = SaveChecksumStatus::kOk;
    }
    // An empty stream has no save header and stock has no defined last byte.
    return result;
}

}  // namespace builtin::engine_recompile
