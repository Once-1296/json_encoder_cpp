#pragma once

#include "json_encoder_cpp/export.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace json_encoder_cpp {

/// FNV-1a, 32-bit. Used for long column names; Python's pyencoder uses the same hash.
constexpr std::uint32_t fnv1a32(std::string_view s) noexcept
{
    std::uint32_t h = 2166136261u;
    for (char c : s) {
        h ^= static_cast<unsigned char>(c);
        h *= 16777619u;
    }
    return h;
}

constexpr std::uint64_t fnv1a64(std::string_view s, std::uint64_t h = 14695981039346656037ull) noexcept
{
    for (char c : s) {
        h ^= static_cast<unsigned char>(c);
        h *= 1099511628211ull;
    }
    return h;
}

/// Column names are at most 40 bytes (contracts/FORMAT.md). Longer flattened
/// paths are cut to <=31 bytes on a UTF-8 boundary + "~" + 8 hex of fnv1a32(path).
inline constexpr std::size_t kMaxColumnName = 40;
JSON_ENCODER_CPP_EXPORT std::string column_name(std::string_view path);

/// Parses RFC 3339 UTC timestamps like "2025-06-04T00:00:00Z" or with a
/// fractional part / numeric offset. Returns false on malformed input.
JSON_ENCODER_CPP_EXPORT bool parse_rfc3339(std::string_view s, std::int64_t& out_ns) noexcept;

/// Appends `s` to `out` as a JSON string literal, escaped exactly like Python's
/// json.dumps(ensure_ascii=False): segment `_extra` text must match pyencoder byte for byte.
JSON_ENCODER_CPP_EXPORT void append_json_string(std::string& out, std::string_view s);

} // namespace json_encoder_cpp
