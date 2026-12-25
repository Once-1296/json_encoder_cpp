#pragma once
// Segment files (contracts/FORMAT.md §2) and the column builders that feed them.
//
// A builder accumulates one column for one segment. finish() produces a
// Column whose sections are already laid out as bytes; write_segment() places
// them 8-byte aligned behind the header and the column directory.

#include "json_encoder_cpp/export.hpp"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace json_encoder_cpp {

enum class DType : std::uint8_t {
    I64 = 1,
    F64 = 2,
    I32 = 3,
    F32 = 4,
    BOOL = 5,
    TS_NS = 6,
    STR = 7,
    DICT = 8
};
enum class Encoding : std::uint8_t { Raw = 0, Zstd = 1, Lz4 = 2 };

/// A finished column: name, type and the raw bytes of each section.
struct Column
{
    std::string name;
    DType dtype{};
    Encoding encoding = Encoding::Raw;
    std::string data;  // numeric values / STR offsets / DICT codes
    std::string aux;   // STR bytes (possibly zstd) / DICT pool
    std::string valid; // packed validity bitmap, empty = no nulls
};

/// Writes `<path>.tmp`, fsyncs, renames to `path`. Returns bytes written. Throws on I/O error.
JSON_ENCODER_CPP_EXPORT std::uint64_t write_segment(const std::filesystem::path& path,
                                                    const std::vector<Column>& columns,
                                                    std::uint64_t row_count, std::int64_t min_ts_ns,
                                                    std::int64_t max_ts_ns);

/// One zstd frame of `src` at `level`. Throws on failure.
JSON_ENCODER_CPP_EXPORT std::string zstd_compress(std::string_view src, int level);

/// Incremental zstd frame: compresses as data arrives, so the uncompressed
/// blob never exists in memory. Writes are batched into 1 MiB blocks.
class JSON_ENCODER_CPP_EXPORT ZstdStream
{
public:
    explicit ZstdStream(int level);
    ~ZstdStream();
    ZstdStream(const ZstdStream&) = delete;
    ZstdStream& operator=(const ZstdStream&) = delete;
    void write(std::string_view s);
    /// Ends the frame and returns it; the stream is then ready for a new frame.
    std::string finish();

private:
    void feed(int directive);
    void* cctx_;
    int level_;
    std::string pending_;
    std::string out_;
};

// ---- builders ------------------------------------------------------------------

template <class T> void append_pod(std::string& out, const T& v)
{
    out.append(reinterpret_cast<const char*>(&v), sizeof v);
}

/// LSB-first validity bits; pack() returns "" when every row is present.
class Validity
{
public:
    void push(bool present)
    {
        bits_.push_back(present ? 1 : 0);
        nulls_ += present ? 0 : 1;
    }
    [[nodiscard]] std::size_t size() const
    {
        return bits_.size();
    }
    [[nodiscard]] std::size_t nulls() const
    {
        return nulls_;
    }
    [[nodiscard]] std::string pack() const
    {
        if (nulls_ == 0) {
            return {};
        }
        std::string out((bits_.size() + 7) / 8, '\0');
        for (std::size_t i = 0; i < bits_.size(); ++i) {
            if (bits_[i]) {
                out[i >> 3] = static_cast<char>(static_cast<unsigned char>(out[i >> 3]) | (1u << (i & 7)));
            }
        }
        return out;
    }
    void clear()
    {
        bits_.clear();
        nulls_ = 0;
    }

private:
    std::vector<std::uint8_t> bits_;
    std::size_t nulls_ = 0;
};

/// Fixed-width numeric column (I64, F64, BOOL as u8, TS_NS).
template <class T, DType D> class NumBuilder
{
public:
    void push(T v)
    {
        vals_.push_back(v);
        valid_.push(true);
    }
    void push_null()
    {
        vals_.push_back(T{});
        valid_.push(false);
    }
    template <class Opt> void push_opt(const Opt& o)
    {
        o ? push(static_cast<T>(*o)) : push_null();
    }
    [[nodiscard]] std::size_t size() const
    {
        return vals_.size();
    }
    Column finish(std::string name)
    {
        Column c;
        c.name = std::move(name);
        c.dtype = D;
        c.data.assign(reinterpret_cast<const char*>(vals_.data()), vals_.size() * sizeof(T));
        c.valid = valid_.pack();
        vals_.clear();
        valid_.clear();
        return c;
    }

private:
    std::vector<T> vals_;
    Validity valid_;
};

using I64Builder = NumBuilder<std::int64_t, DType::I64>;
using F64Builder = NumBuilder<double, DType::F64>;
using TsBuilder = NumBuilder<std::int64_t, DType::TS_NS>;
using BoolBuilder = NumBuilder<std::uint8_t, DType::BOOL>;

/// Variable-length strings: u32 offsets[n+1] + byte blob. With zstd_level > 0
/// the blob is compressed incrementally (see ZstdStream) and written as encoding Zstd.
class StrBuilder
{
public:
    explicit StrBuilder(int zstd_level = 0)
    {
        offsets_.push_back(0);
        if (zstd_level > 0) {
            z_ = std::make_unique<ZstdStream>(zstd_level);
        }
    }
    void push(std::string_view s)
    {
        if (z_) {
            z_->write(s);
        } else {
            bytes_.append(s);
        }
        len_ += s.size();
        offsets_.push_back(static_cast<std::uint32_t>(len_));
        valid_.push(true);
    }
    void push_null()
    {
        offsets_.push_back(static_cast<std::uint32_t>(len_));
        valid_.push(false);
    }
    [[nodiscard]] std::size_t size() const
    {
        return offsets_.size() - 1;
    }
    /// Uncompressed bytes so far (offsets are u32 into this).
    [[nodiscard]] std::size_t bytes() const
    {
        return len_;
    }
    Column finish(std::string name)
    {
        Column c;
        c.name = std::move(name);
        c.dtype = DType::STR;
        c.data.assign(reinterpret_cast<const char*>(offsets_.data()),
                      offsets_.size() * sizeof(std::uint32_t));
        if (z_) {
            c.encoding = Encoding::Zstd;
            c.aux = z_->finish();
        } else {
            c.aux = std::move(bytes_);
        }
        c.valid = valid_.pack();
        bytes_.clear();
        len_ = 0;
        offsets_.assign(1, 0);
        valid_.clear();
        return c;
    }

private:
    std::vector<std::uint32_t> offsets_;
    std::string bytes_;
    std::size_t len_ = 0;
    std::unique_ptr<ZstdStream> z_;
    Validity valid_;
};

/// Dictionary-encoded strings: u32 codes + pooled unique values (string pooling).
class DictBuilder
{
public:
    void push(std::string_view s)
    {
        auto it = index_.find(s);
        std::uint32_t code;
        if (it == index_.end()) {
            code = static_cast<std::uint32_t>(pool_.size());
            pool_.emplace_back(s);
            index_.emplace(pool_.back(), code);
        } else {
            code = it->second;
        }
        codes_.push_back(code);
        valid_.push(true);
    }
    void push_null()
    {
        codes_.push_back(0);
        valid_.push(false);
    }
    template <class Opt> void push_opt(const Opt& o)
    {
        o ? push(*o) : push_null();
    }
    [[nodiscard]] std::size_t size() const
    {
        return codes_.size();
    }
    Column finish(std::string name)
    {
        Column c;
        c.name = std::move(name);
        c.dtype = DType::DICT;
        c.data.assign(reinterpret_cast<const char*>(codes_.data()), codes_.size() * sizeof(std::uint32_t));
        append_pod(c.aux, static_cast<std::uint32_t>(pool_.size()));
        std::uint32_t off = 0;
        append_pod(c.aux, off);
        for (const auto& s : pool_) {
            off += static_cast<std::uint32_t>(s.size());
            append_pod(c.aux, off);
        }
        for (const auto& s : pool_) {
            c.aux += s;
        }
        c.valid = valid_.pack();
        index_.clear();
        pool_.clear();
        codes_.clear();
        valid_.clear();
        return c;
    }

private:
    struct Hash
    {
        using is_transparent = void;
        std::size_t operator()(std::string_view s) const noexcept
        {
            return std::hash<std::string_view>{}(s);
        }
    };
    // The map owns its key copies (heterogeneous lookup: no allocation on a
    // hit). pool_ keeps first-seen order, which is the output order.
    std::unordered_map<std::string, std::uint32_t, Hash, std::equal_to<>> index_;
    std::vector<std::string> pool_;
    std::vector<std::uint32_t> codes_;
    Validity valid_;
};

} // namespace json_encoder_cpp
