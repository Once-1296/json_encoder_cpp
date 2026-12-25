#pragma once
// Row accumulators: each turns envelopes into one segment's worth of Columns.
//
//  * GenericTable    : full flatten + per-segment type inference, sparse columns
//                      spilled to `_extra`. Mirrors orchestrator_py/polyglot/pyencoder.py
//                      rule for rule.
//  * GhArchiveTable  : the hybrid GH Archive layout (contracts/FORMAT.md):
//                      typed common columns, hot per-type fields, zstd payload.

#include "json_encoder_cpp/segment.hpp"

#include <simdjson.h>

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace json_encoder_cpp {

struct TsRange
{
    std::int64_t min = std::numeric_limits<std::int64_t>::max();
    std::int64_t max = std::numeric_limits<std::int64_t>::min();
    void add(std::int64_t t)
    {
        min = t < min ? t : min;
        max = t > max ? t : max;
    }
    [[nodiscard]] std::int64_t lo() const
    {
        return min == std::numeric_limits<std::int64_t>::max() ? 0 : min;
    }
    [[nodiscard]] std::int64_t hi() const
    {
        return max == std::numeric_limits<std::int64_t>::min() ? 0 : max;
    }
};

class GenericTable
{
public:
    /// zstd level for the `_extra` blob (0 = raw).
    explicit GenericTable(int zstd_level = 0) : zstd_level_(zstd_level) {}

    /// Adds the row(s) for one envelope: one per GeoJSON feature, otherwise one.
    void add_envelope(std::string_view src, std::string_view key, std::int64_t fetched_ns,
                      simdjson::dom::element payload);
    [[nodiscard]] std::size_t rows() const
    {
        return rows_;
    }
    [[nodiscard]] const TsRange& ts() const
    {
        return ts_;
    }
    /// Infers each column's dtype, emits Columns, and resets for the next segment.
    /// Columns present in < 1/kSpillRatio of rows are folded into one `_extra` column.
    std::vector<Column> finish();

    static constexpr std::size_t kSpillRatio = 20;
    /// STR columns with at least this much text are zstd-compressed (smaller ones stay raw:
    /// the frame overhead outweighs the gain, and raw keeps them zero-copy).
    static constexpr std::size_t kZstdMinBytes = 4096;

private:
    enum Kind : std::uint8_t { Null = 0, Bool = 1, Int = 2, Double = 4, Str = 8, Json = 16 };
    struct Cell
    {
        std::uint8_t kind = Null;
        std::uint32_t len = 0;
        std::uint64_t v = 0; // int64 bits, double bits, bool, or arena offset
    };
    struct Col
    {
        std::string name;
        std::vector<Cell> cells;
        std::string arena;
    };
    struct Hash
    {
        using is_transparent = void;
        std::size_t operator()(std::string_view s) const noexcept
        {
            return std::hash<std::string_view>{}(s);
        }
    };

    Cell& slot(std::string_view name);
    void put_str(std::string_view name, std::string_view s, Kind kind = Str);
    void flatten(simdjson::dom::element v, std::string& path);
    void add_row(std::string_view src, std::string_view key, std::int64_t fetched_ns,
                 simdjson::dom::element item);
    /// Appends one cell as JSON text, spelled like Python's json.dumps.
    static void append_json(std::string& out, const Col& c, const Cell& cell);

    std::vector<Col> cols_;
    std::unordered_map<std::string, std::size_t, Hash, std::equal_to<>> index_;
    std::size_t rows_ = 0;
    TsRange ts_;
    std::string scratch_;
    int zstd_level_ = 0;
};

class GhArchiveTable
{
public:
    explicit GhArchiveTable(int zstd_level) : payload_(zstd_level) {}

    /// Parses one envelope line holding a GH event. Returns false (and adds
    /// nothing) if the line is malformed. `capacity` is the readable bytes from
    /// line.data(), which must be >= line.size() + SIMDJSON_PADDING.
    bool add_line(std::string_view line, std::size_t capacity);

    [[nodiscard]] std::size_t rows() const
    {
        return id_.size();
    }
    [[nodiscard]] std::size_t payload_bytes() const
    {
        return payload_.bytes();
    }
    [[nodiscard]] const TsRange& ts() const
    {
        return ts_;
    }
    std::vector<Column> finish();

    /// True if `payload` (an envelope's payload) looks like a GH Archive event.
    static bool looks_like_event(simdjson::dom::element payload);

private:
    struct Row
    {
        std::string src, key, type, actor_login, repo_name, org_login, action, ref, ref_type;
        std::int64_t fetched = 0;
        std::optional<std::int64_t> id, created, actor_id, repo_id, org_id, size, number;
        std::optional<bool> is_public, merged;
        bool has_org_login = false, has_action = false, has_ref = false, has_ref_type = false;
        std::string_view payload;
        bool has_payload = false;
        void reset();
    };
    bool parse(std::string_view line, std::size_t capacity, Row& r);
    bool parse_event(simdjson::ondemand::object ev, Row& r);
    bool parse_hot(std::string_view payload, std::size_t capacity, Row& r);

    simdjson::ondemand::parser outer_, inner_;
    const char* line_base_ = nullptr;
    std::size_t line_cap_ = 0;
    Row row_;
    TsRange ts_;

    DictBuilder src_, key_;
    TsBuilder fetched_;
    I64Builder id_;
    DictBuilder type_;
    TsBuilder created_;
    BoolBuilder public_;
    I64Builder actor_id_;
    DictBuilder actor_login_;
    I64Builder repo_id_;
    DictBuilder repo_name_;
    I64Builder org_id_;
    DictBuilder org_login_;
    DictBuilder action_, ref_, ref_type_;
    I64Builder size_, number_;
    BoolBuilder merged_;
    StrBuilder payload_;
};

} // namespace json_encoder_cpp
