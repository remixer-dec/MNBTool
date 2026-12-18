#pragma once

#include <cstddef>
#include <cstring>

namespace builtin::third_party_module_support::detail {

// Inputs must not alias destination. The game supplies separate buffers.
inline bool build_resource_path(char* destination, std::size_t capacity,
                                const char* root, const char* path) {
    if (destination == nullptr || capacity == 0) return false;
    // Clear the whole buffer on failure: the bundled game's legacy fopen retry
    // reads path+17, so leaving a truncated suffix would allow an unrelated open.
    std::memset(destination, 0, capacity);
    if (path == nullptr || path[0] == '\0') return false;
    const std::size_t path_length = strnlen(path, capacity);
    if (path_length == capacity) return false;

    std::size_t root_length = 0;
    if (path[0] != '/') {
        if (root == nullptr) return false;
        root_length = strnlen(root, capacity);
        if (root_length == capacity || path_length >= capacity - root_length) return false;
    }
    if (root_length != 0) std::memcpy(destination, root, root_length);
    std::memcpy(destination + root_length, path, path_length + 1);
    return true;
}

}  // namespace builtin::third_party_module_support::detail
