#include "json_encoder_cpp/segment.hpp"

#include <zstd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <stdexcept>
#include <system_error>
#include <unistd.h>

namespace json_encoder_cpp {

namespace {

constexpr std::array<char, 8> kMagic{'P', 'G', 'S', 'E', 'G', '\0', '\0', '\1'};
constexpr std::uint16_t kVersion = 1;
constexpr std::size_t kHeaderSize = 64;
constexpr std::size_t kDescSize = 96;
constexpr std::size_t kAlign = 8;

#pragma pack(push, 1)
struct FileHeader
{
    char magic[8];
    std::uint16_t version;
    std::uint16_t flags;
    std::uint32_t col_count;
    std::uint64_t row_count;
    std::int64_t min_ts_ns;
    std::int64_t max_ts_ns;
    std::int64_t created_ns;
    std::uint8_t reserved[16];
};

struct ColumnDesc
{
    char name[40];
    std::uint8_t dtype;
    std::uint8_t encoding;
    std::uint16_t r0;
    std::uint32_t r1;
    std::uint64_t data_off, data_len;
    std::uint64_t aux_off, aux_len;
    std::uint64_t valid_off, valid_len;
};
#pragma pack(pop)
static_assert(sizeof(FileHeader) == kHeaderSize);
static_assert(sizeof(ColumnDesc) == kDescSize);

[[noreturn]] void throw_errno(const std::string& what)
{
    throw std::system_error(errno, std::generic_category(), what);
}

void write_all(int fd, const char* p, std::size_t n, const std::string& path)
{
    while (n > 0) {
        ssize_t w = ::write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw_errno("write " + path);
        }
        p += w;
        n -= static_cast<std::size_t>(w);
    }
}

} // namespace

std::uint64_t write_segment(const std::filesystem::path& path, const std::vector<Column>& columns,
                            std::uint64_t row_count, std::int64_t min_ts_ns, std::int64_t max_ts_ns)
{
    // Lay out sections after the directory; each 8-byte aligned.
    std::vector<ColumnDesc> descs(columns.size());
    std::uint64_t cursor = kHeaderSize + kDescSize * columns.size();
    auto place = [&cursor](const std::string& blob, std::uint64_t& off, std::uint64_t& len) {
        if (blob.empty()) {
            off = len = 0;
            return;
        }
        cursor += (kAlign - cursor % kAlign) % kAlign;
        off = cursor;
        len = blob.size();
        cursor += blob.size();
    };
    for (std::size_t i = 0; i < columns.size(); ++i) {
        const Column& c = columns[i];
        if (c.name.size() > sizeof(ColumnDesc::name)) {
            throw std::invalid_argument("column name longer than 40 bytes: " + c.name);
        }
        ColumnDesc& d = descs[i];
        std::memset(&d, 0, sizeof d);
        std::memcpy(d.name, c.name.data(), c.name.size());
        d.dtype = static_cast<std::uint8_t>(c.dtype);
        d.encoding = static_cast<std::uint8_t>(c.encoding);
        place(c.data, d.data_off, d.data_len);
        place(c.aux, d.aux_off, d.aux_len);
        place(c.valid, d.valid_off, d.valid_len);
    }

    FileHeader h{};
    std::memcpy(h.magic, kMagic.data(), kMagic.size());
    h.version = kVersion;
    h.col_count = static_cast<std::uint32_t>(columns.size());
    h.row_count = row_count;
    h.min_ts_ns = min_ts_ns;
    h.max_ts_ns = max_ts_ns;
    h.created_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                       .count();

    std::filesystem::create_directories(path.parent_path());
    const std::string tmp = path.string() + ".tmp";
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        throw_errno("open " + tmp);
    }
    try {
        write_all(fd, reinterpret_cast<const char*>(&h), sizeof h, tmp);
        write_all(fd, reinterpret_cast<const char*>(descs.data()), descs.size() * sizeof(ColumnDesc), tmp);
        std::uint64_t pos = kHeaderSize + kDescSize * columns.size();
        static constexpr char zeros[kAlign] = {};
        auto emit = [&](const std::string& blob, std::uint64_t off) {
            if (blob.empty()) {
                return;
            }
            write_all(fd, zeros, off - pos, tmp);
            write_all(fd, blob.data(), blob.size(), tmp);
            pos = off + blob.size();
        };
        for (std::size_t i = 0; i < columns.size(); ++i) {
            emit(columns[i].data, descs[i].data_off);
            emit(columns[i].aux, descs[i].aux_off);
            emit(columns[i].valid, descs[i].valid_off);
        }
        if (::fsync(fd) != 0) {
            throw_errno("fsync " + tmp);
        }
    } catch (...) {
        ::close(fd);
        ::unlink(tmp.c_str());
        throw;
    }
    if (::close(fd) != 0) {
        ::unlink(tmp.c_str());
        throw_errno("close " + tmp);
    }
    std::filesystem::rename(tmp, path);
    return cursor;
}

ZstdStream::ZstdStream(int level) : cctx_(ZSTD_createCCtx()), level_(level)
{
    if (!cctx_) {
        throw std::bad_alloc();
    }
    ZSTD_CCtx_setParameter(static_cast<ZSTD_CCtx*>(cctx_), ZSTD_c_compressionLevel, level_);
    pending_.reserve(1 << 20);
}

ZstdStream::~ZstdStream()
{
    ZSTD_freeCCtx(static_cast<ZSTD_CCtx*>(cctx_));
}

void ZstdStream::write(std::string_view s)
{
    pending_.append(s);
    if (pending_.size() >= (1u << 20)) {
        feed(ZSTD_e_continue);
    }
}

void ZstdStream::feed(int directive)
{
    auto* cctx = static_cast<ZSTD_CCtx*>(cctx_);
    ZSTD_inBuffer in{pending_.data(), pending_.size(), 0};
    for (;;) {
        const std::size_t old = out_.size();
        out_.resize(old + ZSTD_CStreamOutSize());
        ZSTD_outBuffer out{out_.data() + old, out_.size() - old, 0};
        const std::size_t left =
            ZSTD_compressStream2(cctx, &out, &in, static_cast<ZSTD_EndDirective>(directive));
        if (ZSTD_isError(left)) {
            throw std::runtime_error(std::string("zstd: ") + ZSTD_getErrorName(left));
        }
        out_.resize(old + out.pos);
        const bool consumed = in.pos == in.size;
        if (directive == ZSTD_e_end ? left == 0 : consumed) {
            break;
        }
    }
    pending_.clear();
}

std::string ZstdStream::finish()
{
    feed(ZSTD_e_end);
    std::string r = std::move(out_);
    r.shrink_to_fit();
    out_.clear();
    return r;
}

std::string zstd_compress(std::string_view src, int level)
{
    std::string out(ZSTD_compressBound(src.size()), '\0');
    const std::size_t n = ZSTD_compress(out.data(), out.size(), src.data(), src.size(), level);
    if (ZSTD_isError(n)) {
        throw std::runtime_error(std::string("zstd: ") + ZSTD_getErrorName(n));
    }
    out.resize(n);
    out.shrink_to_fit(); // compressBound over-allocates by roughly the input size
    return out;
}

} // namespace json_encoder_cpp
