#include <catch2/catch_test_macros.hpp>

#include "json_encoder_cpp/json_encoder_cpp.hpp"

#include <libdeflate.h>

#include <cstring>
#include <format>
#include <fstream>
#include <string>

namespace fs = std::filesystem;
using namespace json_encoder_cpp;

namespace {

struct TempDir
{
    fs::path path;
    TempDir()
    {
        path = fs::temp_directory_path() / ("jec-test-" + std::to_string(std::rand()) + "-" +
                                            std::to_string(reinterpret_cast<std::uintptr_t>(this)));
        fs::create_directories(path);
    }
    ~TempDir()
    {
        fs::remove_all(path);
    }
};

void write_file(const fs::path& p, const std::string& s)
{
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << s;
}

std::string gzip(const std::string& s)
{
    libdeflate_compressor* c = libdeflate_alloc_compressor(1);
    std::string out(libdeflate_gzip_compress_bound(c, s.size()), '\0');
    out.resize(libdeflate_gzip_compress(c, s.data(), s.size(), out.data(), out.size()));
    libdeflate_free_compressor(c);
    return out;
}

std::string read_file(const fs::path& p)
{
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

template <class T> T at(const std::string& s, std::size_t off)
{
    T v;
    std::memcpy(&v, s.data() + off, sizeof v);
    return v;
}

// Minimal header + directory reader for assertions (the real reader is Python's binfile.py).
struct SegInfo
{
    std::uint64_t rows;
    std::int64_t min_ts, max_ts;
    std::vector<std::pair<std::string, int>> cols; // name, dtype
};

SegInfo inspect(const fs::path& p)
{
    const std::string b = read_file(p);
    REQUIRE(b.substr(0, 8) == std::string("PGSEG\0\0\1", 8));
    SegInfo si{at<std::uint64_t>(b, 16), at<std::int64_t>(b, 24), at<std::int64_t>(b, 32), {}};
    const auto n = at<std::uint32_t>(b, 12);
    for (std::uint32_t i = 0; i < n; ++i) {
        const std::size_t d = 64 + 96 * i;
        std::string name(b.data() + d, 40);
        name.resize(std::strlen(name.c_str()));
        si.cols.emplace_back(name, static_cast<unsigned char>(b[d + 40]));
        for (std::size_t s = 0; s < 3; ++s) { // every section 8-byte aligned and in bounds
            const auto off = at<std::uint64_t>(b, d + 48 + 16 * s);
            const auto len = at<std::uint64_t>(b, d + 56 + 16 * s);
            CHECK((len == 0 || off % 8 == 0));
            CHECK(off + len <= b.size());
        }
    }
    return si;
}

int dtype_of(const SegInfo& si, const std::string& name)
{
    for (const auto& [n, t] : si.cols) {
        if (n == name) {
            return t;
        }
    }
    return -1;
}

const std::string kGhEvent =
    R"({"src":"gharchive","key":"2025-06-04-0","fetched_at_ns":1700000000000000000,"payload":)"
    R"({"id":"49000000001","type":"PushEvent","actor":{"id":7,"login":"octo","display_login":"octo"},)"
    R"("repo":{"id":99,"name":"octo/repo","url":"u"},"payload":{"repository_id":99,"push_id":1,"size":3,)"
    R"("ref":"refs/heads/main","commits":[{"sha":"a","message":"x"}]},"public":true,)"
    R"("created_at":"2025-06-04T00:00:01Z","org":{"id":5,"login":"acme"}}})";

} // namespace

TEST_CASE("column_name keeps short paths and hashes long ones")
{
    CHECK(column_name("actor.login") == "actor.login");
    const std::string long_path = "payload.pull_request.head.repo.owner.login.extra";
    const std::string c = column_name(long_path);
    CHECK(c.size() == 40);
    CHECK(c.substr(31, 1) == "~");
    CHECK(c != column_name(long_path + "x"));
    // Never splits a UTF-8 sequence: "é" is 2 bytes and straddles the 31-byte cut here.
    const std::string utf = std::string(30, 'a') + "\xc3\xa9" + std::string(20, 'b');
    CHECK(column_name(utf).substr(0, 31) == std::string(30, 'a') + "~");
    CHECK(fnv1a32("") == 2166136261u);
}

TEST_CASE("parse_rfc3339")
{
    std::int64_t ns = 0;
    REQUIRE(parse_rfc3339("1970-01-01T00:00:00Z", ns));
    CHECK(ns == 0);
    REQUIRE(parse_rfc3339("2025-06-04T00:00:01Z", ns));
    CHECK(ns == 1748995201LL * 1'000'000'000);
    REQUIRE(parse_rfc3339("2025-06-04T02:00:01.5+02:00", ns));
    CHECK(ns == 1748995201LL * 1'000'000'000 + 500'000'000);
    CHECK_FALSE(parse_rfc3339("2025-06-04 junk", ns));
    CHECK_FALSE(parse_rfc3339("2025-13-04T00:00:00Z", ns));
}

TEST_CASE("validity packs LSB-first and is empty without nulls")
{
    Validity v;
    v.push(true);
    v.push(false);
    v.push(true);
    CHECK(v.pack() == std::string(1, '\x05'));
    Validity all;
    all.push(true);
    CHECK(all.pack().empty());
}

TEST_CASE("load_chunk reads plain, gzip and multi-member gzip")
{
    TempDir t;
    const std::string body = "{\"a\":1}\n{\"a\":2}\r\n\n";
    write_file(t.path / "x.jsonl", body);
    write_file(t.path / "x.jsonl.gz", gzip(body));
    write_file(t.path / "m.jsonl.gz", gzip("{\"a\":1}\n") + gzip("{\"a\":2}\n"));
    for (const char* f : {"x.jsonl", "x.jsonl.gz", "m.jsonl.gz"}) {
        const ChunkBuffer c = load_chunk(t.path / f);
        int lines = 0;
        for_each_line(c, [&](std::string_view l) {
            ++lines;
            CHECK(l.back() == '}');
        });
        CHECK(lines == 2);
        CHECK(c.capacity >= c.size + 64);
    }
    write_file(t.path / "bad.jsonl.gz", "\x1f\x8bnot really gzip at all......");
    CHECK_THROWS(load_chunk(t.path / "bad.jsonl.gz"));
}

TEST_CASE("GH Archive chunks use the hybrid layout")
{
    TempDir t;
    const fs::path chunk = t.path / "staging" / "gharchive" / "0001-2025-06-04-0.jsonl.gz";
    write_file(chunk, gzip(kGhEvent + "\nnot json\n" + kGhEvent + "\n"));
    Options o;
    const ChunkResult r = encode_chunk(chunk, t.path / "seg", 0, o, nullptr);
    CHECK(r.profile == "gharchive");
    CHECK(r.rows == 2);
    CHECK(r.bad_lines == 1);
    REQUIRE(r.segments.size() == 1);
    const SegInfo si = inspect(r.segments[0]);
    CHECK(si.rows == 2);
    CHECK(si.min_ts == 1700000000000000000);
    CHECK(si.cols.size() == 20);
    CHECK(dtype_of(si, "id") == static_cast<int>(DType::I64));
    CHECK(dtype_of(si, "type") == static_cast<int>(DType::DICT));
    CHECK(dtype_of(si, "created_at") == static_cast<int>(DType::TS_NS));
    CHECK(dtype_of(si, "payload.size") == static_cast<int>(DType::I64));
    CHECK(dtype_of(si, "payload") == static_cast<int>(DType::STR));
}

TEST_CASE("generic profile flattens like pyencoder")
{
    TempDir t;
    const fs::path chunk = t.path / "staging" / "usgs" / "0001-1.jsonl";
    write_file(
        chunk,
        R"({"src":"usgs","key":"1","fetched_at_ns":5,"payload":{"type":"FeatureCollection","features":[)"
        R"({"id":"a","properties":{"mag":1,"place":"X","alert":null},"geometry":{"coordinates":[-120.5,35.0,5.0]}},)"
        R"({"id":"b","properties":{"mag":2.5,"place":"X","alert":null},"geometry":{"coordinates":[1.0,2.0,3.0]}}]}})"
        "\n");
    const ChunkResult r = encode_chunk(chunk, t.path / "seg", 0, Options{}, nullptr);
    CHECK(r.profile == "generic");
    CHECK(r.rows == 2);
    const SegInfo si = inspect(r.segments.at(0));
    CHECK(si.cols.at(0).first == "_src");
    CHECK(si.cols.at(1).first == "_key");
    CHECK(si.cols.at(2).first == "_fetched_at");
    CHECK(dtype_of(si, "properties.mag") == static_cast<int>(DType::F64));
    CHECK(dtype_of(si, "properties.place") == static_cast<int>(DType::DICT));
    CHECK(dtype_of(si, "properties.alert") == -1); // all-null: spilled, and nothing to spill
    CHECK(dtype_of(si, "_extra") == -1);
    CHECK(dtype_of(si, "geometry.coordinates.1") == static_cast<int>(DType::F64));
    CHECK(dtype_of(si, "id") == static_cast<int>(DType::STR)); // 2 distinct of 2: not ≤ 50%
}

TEST_CASE("generic profile spills columns in < 5% of rows into _extra")
{
    TempDir t;
    const fs::path chunk = t.path / "staging" / "js" / "0001-live.jsonl";
    std::string lines;
    for (int i = 0; i < 40; ++i) { // "reply" appears in 1 of 40 rows (2.5%), "kind" in all
        lines += std::format(
            R"({{"src":"js","key":"{}","fetched_at_ns":{},"payload":{{"kind":"commit","n":{}{}}}}})", i,
            i + 1, i, i == 7 ? R"(,"reply":{"uri":"at://x","depth":2})" : "");
        lines += '\n';
    }
    write_file(chunk, lines);
    const ChunkResult r = encode_chunk(chunk, t.path / "seg", 0, Options{}, nullptr);
    REQUIRE(r.rows == 40);
    const SegInfo si = inspect(r.segments.at(0));
    CHECK(dtype_of(si, "kind") == static_cast<int>(DType::DICT));
    CHECK(dtype_of(si, "n") == static_cast<int>(DType::I64));
    CHECK(dtype_of(si, "reply.uri") == -1);
    CHECK(dtype_of(si, "reply.depth") == -1);
    CHECK(dtype_of(si, "_extra") == static_cast<int>(DType::STR));
    CHECK(si.cols.back().first == "_extra");
    // The row-level JSON is checked byte for byte against pyencoder in test_cpp_compat.py.
}

TEST_CASE("generic STR columns with >= 4 KB of text are zstd, smaller ones raw")
{
    TempDir t;
    const fs::path chunk = t.path / "staging" / "wm" / "0001-live.jsonl";
    std::string lines;
    for (int i = 0; i < 40;
         ++i) { // "comment": 40 distinct ~150-byte strings (STR, 6 KB); "tag": short (STR, < 4 KB)
        lines += std::format(
            R"({{"src":"wm","key":"{}","fetched_at_ns":{},"payload":{{"comment":"{} {}","tag":"t{}"}}}})", i,
            i + 1, i, std::string(150, 'x'), i);
        lines += '\n';
    }
    write_file(chunk, lines);
    const ChunkResult r = encode_chunk(chunk, t.path / "seg", 0, Options{}, nullptr);
    const std::string b = read_file(r.segments.at(0));
    auto encoding_of = [&](const std::string& name) {
        for (std::uint32_t i = 0; i < at<std::uint32_t>(b, 12); ++i) {
            const std::size_t d = 64 + 96 * i;
            if (std::string(b.data() + d) == name) {
                return static_cast<int>(static_cast<unsigned char>(b[d + 41]));
            }
        }
        return -1;
    };
    CHECK(dtype_of(inspect(r.segments.at(0)), "comment") == static_cast<int>(DType::STR));
    CHECK(encoding_of("comment") == 1); // zstd
    CHECK(encoding_of("tag") == 0);     // raw: too little text to be worth a frame
}

TEST_CASE("live chunks drop byte-identical replays, never distinct events")
{
    TempDir t;
    // One Jetstream commit -> several records sharing (did, time_us): all distinct events.
    const std::string post =
        R"({"src":"js","key":"100","fetched_at_ns":1,"payload":{"did":"d1","time_us":100,"commit":{"collection":"app.bsky.feed.post","rkey":"k"}}})";
    const std::string gate =
        R"({"src":"js","key":"100","fetched_at_ns":1,"payload":{"did":"d1","time_us":100,"commit":{"collection":"app.bsky.feed.threadgate","rkey":"k"}}})";
    // The same post re-delivered after a reconnect: different fetched_at_ns, same payload bytes.
    const std::string replay =
        R"({"src":"js","key":"100","fetched_at_ns":9,"payload":{"did":"d1","time_us":100,"commit":{"collection":"app.bsky.feed.post","rkey":"k"}}})";
    write_file(t.path / "staging" / "js" / "0001-live.jsonl", post + "\n" + gate + "\n");
    write_file(t.path / "staging" / "js" / "0002-live.jsonl", replay + "\n");
    Deduper d;
    Options o;
    const auto r1 = encode_chunk(t.path / "staging" / "js" / "0001-live.jsonl", t.path / "seg", 0, o, &d);
    const auto r2 = encode_chunk(t.path / "staging" / "js" / "0002-live.jsonl", t.path / "seg", 1, o, &d);
    CHECK(r1.rows == 2);
    CHECK(r1.dup_rows == 0);
    CHECK(r2.rows == 0);
    CHECK(r2.dup_rows == 1);
}

TEST_CASE("retention deletes oldest segments first")
{
    TempDir t;
    for (int i = 0; i < 3; ++i) {
        write_file(t.path / "src" / ("seg-000" + std::to_string(i) + ".bin"), std::string(100, 'x'));
    }
    CHECK(enforce_retention(t.path, "src", 150) == 200);
    CHECK_FALSE(fs::exists(t.path / "src" / "seg-0000.bin"));
    CHECK(fs::exists(t.path / "src" / "seg-0002.bin"));
}

TEST_CASE("run() in batch mode consumes, quarantines, and exits")
{
    TempDir t;
    write_file(t.path / "staging" / "gharchive" / "0001-h.jsonl.gz", gzip(kGhEvent + "\n"));
    write_file(t.path / "staging" / "gharchive" / "0002-h.jsonl", "garbage\n");
    write_file(t.path / "staging" / "gharchive" / "0003-h.jsonl.tmp", "unpublished\n");
    write_file(t.path / "staging" / ".hidden" / "0004-h.jsonl", kGhEvent + "\n");
    Options o;
    o.staging = t.path / "staging";
    o.segments = t.path / "seg";
    o.threads = 2;
    std::atomic<bool> stop{false};
    CHECK(run(o, stop) == 2); // one chunk failed
    CHECK_FALSE(fs::exists(t.path / "staging" / "gharchive" / "0001-h.jsonl.gz"));
    CHECK(fs::exists(t.path / "staging" / "gharchive" / "0002-h.jsonl.bad"));
    CHECK(fs::exists(t.path / "staging" / "gharchive" / "0003-h.jsonl.tmp"));
    CHECK(fs::exists(t.path / "staging" / ".hidden" / "0004-h.jsonl"));
    CHECK(pending_chunks(o.staging).empty());
}
