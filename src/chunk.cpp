#include "json_encoder_cpp/chunk.hpp"

#include <libdeflate.h>
#include <simdjson.h>

#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace json_encoder_cpp {

namespace {

std::vector<char> read_file(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw std::runtime_error("cannot open " + path.string());
    }
    in.seekg(0, std::ios::end);
    const auto n = static_cast<std::size_t>(in.tellg());
    in.seekg(0);
    std::vector<char> v(n);
    if (n > 0 && !in.read(v.data(), static_cast<std::streamsize>(n))) {
        throw std::runtime_error("cannot read " + path.string());
    }
    return v;
}

ChunkBuffer alloc(std::size_t size)
{
    ChunkBuffer c;
    c.capacity = size + simdjson::SIMDJSON_PADDING;
    c.buf = std::make_unique<char[]>(c.capacity); // value-initialised: padding is zeroed
    c.size = size;
    return c;
}

struct Decompressor
{
    libdeflate_decompressor* d = libdeflate_alloc_decompressor();
    ~Decompressor()
    {
        libdeflate_free_decompressor(d);
    }
    Decompressor() = default;
    Decompressor(const Decompressor&) = delete;
    Decompressor& operator=(const Decompressor&) = delete;
};

} // namespace

ChunkBuffer load_chunk(const std::filesystem::path& path)
{
    std::vector<char> raw = read_file(path);
    const bool gz = path.extension() == ".gz";
    if (!gz) {
        ChunkBuffer c = alloc(raw.size());
        std::memcpy(c.buf.get(), raw.data(), raw.size());
        c.disk_bytes = raw.size();
        return c;
    }
    if (raw.size() < 18) {
        throw std::runtime_error("gzip too short: " + path.string());
    }
    // ISIZE (last 4 bytes) is the last member's size mod 2^32. That's a good
    // first guess for the single-member chunks Go writes. Grow if it's wrong.
    std::uint32_t isize;
    std::memcpy(&isize, raw.data() + raw.size() - 4, 4);
    std::size_t cap = std::max<std::size_t>(isize, raw.size() * 4);

    Decompressor dec;
    if (!dec.d) {
        throw std::bad_alloc();
    }
    for (;;) {
        ChunkBuffer c = alloc(cap);
        std::size_t in_pos = 0, out_pos = 0;
        libdeflate_result r = LIBDEFLATE_SUCCESS;
        while (in_pos < raw.size()) {
            std::size_t in_used = 0, out_used = 0;
            r = libdeflate_gzip_decompress_ex(dec.d, raw.data() + in_pos, raw.size() - in_pos,
                                              c.buf.get() + out_pos, cap - out_pos, &in_used, &out_used);
            if (r != LIBDEFLATE_SUCCESS) {
                break;
            }
            in_pos += in_used;
            out_pos += out_used;
        }
        if (r == LIBDEFLATE_INSUFFICIENT_SPACE) {
            cap *= 2;
            continue;
        }
        if (r != LIBDEFLATE_SUCCESS) {
            throw std::runtime_error("corrupt gzip: " + path.string());
        }
        // The allocation extends >= SIMDJSON_PADDING past out_pos, which is all simdjson needs (readable
        // bytes).
        c.size = out_pos;
        c.disk_bytes = raw.size();
        return c;
    }
}

} // namespace json_encoder_cpp
