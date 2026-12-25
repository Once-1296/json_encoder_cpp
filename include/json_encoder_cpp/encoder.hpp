#pragma once
// The encoder: staging chunks in, segments out (contracts/FORMAT.md).
// Its CLI matches orchestrator_py/polyglot/pyencoder.py flag for flag.

#include "json_encoder_cpp/export.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace json_encoder_cpp {

enum class Profile {
    Auto,    // GH Archive events -> hybrid layout; everything else -> generic
    Generic, // always full flatten (same work as pyencoder; for apples-to-apples benchmarks)
};

struct Options
{
    std::filesystem::path staging;
    std::filesystem::path segments;
    bool watch = false;
    std::optional<double> retention_gb;      // default per-source segment budget
    std::map<std::string, double> retention; // per-source overrides
    unsigned threads = 4;
    std::size_t batch_rows = 0; // 0 = per profile: 50k generic, 250k GH
    int zstd_level = 3;
    Profile profile = Profile::Auto;
};

/// Remembers recent payload hashes so at-least-once stream replays are dropped.
/// Fixed capacity; the oldest hash is forgotten first.
class JSON_ENCODER_CPP_EXPORT Deduper
{
public:
    // Replays span ~5 s (Jetstream rewind) or one rotation; 131k hashes ≈ 4 min of Jetstream.
    explicit Deduper(std::size_t capacity = 1 << 17);
    ~Deduper();
    Deduper(const Deduper&) = delete;
    Deduper& operator=(const Deduper&) = delete;
    /// True if `h` was already seen; otherwise records it.
    bool seen(std::uint64_t h);

private:
    struct Impl;
    Impl* impl_;
};

struct ChunkResult
{
    std::vector<std::filesystem::path> segments;
    std::string profile;
    std::uint64_t rows = 0;
    std::uint64_t bad_lines = 0;
    std::uint64_t dup_rows = 0;
    std::uint64_t disk_bytes = 0; // chunk size on disk (gzip'd or not)
    std::uint64_t raw_bytes = 0;  // decoded JSON-lines bytes
    std::uint64_t out_bytes = 0;  // segment bytes written
};

/// Encodes one chunk into segments under <segments_root>/<source>/. `dedupe`
/// may be null; it's applied only to stream chunks ("*-live.jsonl").
JSON_ENCODER_CPP_EXPORT ChunkResult encode_chunk(const std::filesystem::path& chunk,
                                                 const std::filesystem::path& segments_root,
                                                 std::uint64_t seq, const Options& opts, Deduper* dedupe);

/// Deletes a source's oldest segments until it fits `budget_bytes`. Returns bytes freed.
JSON_ENCODER_CPP_EXPORT std::uint64_t enforce_retention(const std::filesystem::path& segments_root,
                                                        const std::string& source,
                                                        std::uint64_t budget_bytes);

/// Published chunks waiting in staging, in processing (lexical) order.
JSON_ENCODER_CPP_EXPORT std::vector<std::filesystem::path>
pending_chunks(const std::filesystem::path& staging);

/// Runs the encoder until done (batch) or `stop` is set (watch). Returns an exit code.
JSON_ENCODER_CPP_EXPORT int run(const Options& opts, const std::atomic<bool>& stop);

} // namespace json_encoder_cpp
