#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace builtin::engine_recompile {

// The game still owns the FILE and closes it. A short write is sticky because
// the serializer has already advanced and cannot be replayed safely.
class SaveBlockWriter {
public:
    static constexpr std::size_t kBlockBytes = 64 * 1024;

    void start(std::FILE* file) {
        file_ = file;
        used_ = 0;
        bytes_ = 0;
        blocks_ = 0;
        failed_ = std::ferror(file) != 0;
    }

    void append(const void* data, std::size_t size) {
        if (failed_ || size == 0) return;
        if (size <= kBlockBytes - used_) {
            std::memcpy(block_ + used_, data, size);
            used_ += size;
            return;
        }
        auto* next = static_cast<const std::uint8_t*>(data);
        while (size != 0 && !failed_) {
            const auto part = std::min(size, kBlockBytes - used_);
            std::memcpy(block_ + used_, next, part);
            used_ += part;
            next += part;
            size -= part;
            if (used_ == kBlockBytes) drain();
        }
    }

    void finish() {
        if (failed_) return;
        if (used_ != 0) drain();
        if (!failed_ && std::fflush(file_) != 0) failed_ = true;
    }

    void fail() { failed_ = true; }
    bool failed() const { return failed_; }
    std::uint64_t bytes() const { return bytes_; }
    std::uint32_t blocks() const { return blocks_; }

    template <std::size_t Size>
    std::uint32_t scalar(const void* data) {
        const auto* bytes = static_cast<const std::uint8_t*>(data);
        std::uint32_t sum = 0;
        for (std::size_t i = 0; i < Size; ++i) sum += bytes[i];
        append(bytes, Size);
        return sum;
    }

    std::uint64_t text(const void* data, std::uint32_t size) {
        std::uint64_t sum = scalar<sizeof(size)>(&size);
        auto* next = static_cast<const std::uint8_t*>(data);
        while (size != 0) {
            const auto part = std::min<std::size_t>(size, kBlockBytes);
            std::uint32_t partial = 0;
            for (std::size_t i = 0; i < part; ++i) partial += next[i];
            sum += partial;
            append(next, part);
            next += part;
            size -= static_cast<std::uint32_t>(part);
        }
        return sum;
    }

private:
    void drain() {
        ++blocks_;
        const auto count = std::fwrite(block_, 1, used_, file_);
        bytes_ += count;
        failed_ = count != used_ || std::ferror(file_) != 0;
        used_ = 0;
    }

    std::FILE* file_ = nullptr;
    std::size_t used_ = 0;
    std::uint64_t bytes_ = 0;
    std::uint32_t blocks_ = 0;
    bool failed_ = false;
    std::uint8_t block_[kBlockBytes];
};

}  // namespace builtin::engine_recompile
