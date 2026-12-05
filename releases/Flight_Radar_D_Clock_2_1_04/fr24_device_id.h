#pragma once

#include <cstddef>
#include <cstdint>

namespace fr24 {

// Generates the v0.4.2 web device ID into caller-owned storage.
// `written` excludes the trailing NUL. Exactly 21 random bytes are required.
bool make_device_id(std::uint64_t now_ms,
                    const std::uint8_t* random_bytes,
                    std::size_t random_size,
                    char* output,
                    std::size_t capacity,
                    std::size_t& written,
                    const char** error);

}  // namespace fr24
