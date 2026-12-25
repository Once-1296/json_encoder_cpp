#pragma once
// Staging chunks (contracts/FORMAT.md §1): whole-file load into one padded
// buffer, so simdjson can parse each line in place with no copies.

#include "json_encoder_cpp/export.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string_view>

namespace json_encoder_cpp {

struct ChunkBuffer
{
    std::unique_ptr<char[]> buf;
    std::size_t size = 0;     // decoded JSON-lines bytes
    std::size_t capacity = 0; // size + SIMDJSON_PADDING (zero-filled)
    std::uint64_t disk_bytes = 0;

    [[nodiscard]] const char* data() const
    {
        return buf.get();
    }
    /// Bytes readable from p to the end of the padded buffer (simdjson's `capacity`).
    [[nodiscard]] std::size_t capacity_from(const char* p) const
    {
        return capacity - static_cast<std::size_t>(p - buf.get());
    }
};

/// Loads a .jsonl or .jsonl.gz chunk (gzip may be multi-member). Throws std::runtime_error.
JSON_ENCODER_CPP_EXPORT ChunkBuffer load_chunk(const std::filesystem::path& path);

/// Calls fn(line) for each non-empty line (trailing '\r' trimmed). Lines are views into `chunk`.
template <class Fn> void for_each_line(const ChunkBuffer& chunk, Fn&& fn)
{
    const char* p = chunk.data();
    const char* end = p + chunk.size;
    while (p < end) {
        const void* nl = std::memchr(p, '\n', static_cast<std::size_t>(end - p));
        const char* e = nl ? static_cast<const char*>(nl) : end;
        std::size_t n = static_cast<std::size_t>(e - p);
        if (n > 0 && p[n - 1] == '\r') {
            --n;
        }
        if (n > 0) {
            fn(std::string_view(p, n));
        }
        p = e + 1;
    }
}

} // namespace json_encoder_cpp
