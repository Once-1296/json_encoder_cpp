#include "json_encoder_cpp/encoder.hpp"

#include "json_encoder_cpp/chunk.hpp"
#include "json_encoder_cpp/segment.hpp"
#include "json_encoder_cpp/util.hpp"
#include "tables.hpp"

#include <simdjson.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <deque>
#include <format>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_set>

namespace fs = std::filesystem;

namespace json_encoder_cpp {

// ==== Deduper ======================================================================

struct Deduper::Impl
{
    std::unordered_set<std::uint64_t> set;
    std::vector<std::uint64_t> ring;
    std::size_t next = 0;
};

Deduper::Deduper(std::size_t capacity) : impl_(new Impl)
{
    impl_->ring.reserve(capacity);
    impl_->set.reserve(capacity);
}

Deduper::~Deduper()
{
    delete impl_;
}

bool Deduper::seen(std::uint64_t h)
{
    Impl& d = *impl_;
    if (d.set.contains(h)) {
        return true;
    }
    if (d.ring.size() < d.ring.capacity()) {
        d.ring.push_back(h);
    } else { // full: forget the oldest
        d.set.erase(d.ring[d.next]);
        d.ring[d.next] = h;
        d.next = (d.next + 1) % d.ring.size();
    }
    d.set.insert(h);
    return false;
}

// ==== encode_chunk =================================================================

namespace {

constexpr std::size_t kGenericBatch = 50'000;
constexpr std::size_t kGhBatch = 250'000;
// STR offsets are u32: flush well before the payload blob could overflow them.
constexpr std::size_t kMaxBlobBytes = std::size_t{2} << 30;

bool first_line(const ChunkBuffer& buf, std::string_view& out)
{
    bool found = false;
    for_each_line(buf, [&](std::string_view line) {
        if (!found) {
            out = line;
            found = true;
        }
    });
    return found;
}

// Identity for dedupe: the raw payload bytes. Reconnect replays are
// byte-identical re-deliveries. Natural keys are NOT unique: one Jetstream
// commit emits several records with the same (did, time_us), and Wikimedia
// SSE ids are millisecond timestamps shared by concurrent events.
std::uint64_t payload_hash(std::string_view line, simdjson::dom::element payload)
{
    // Go writes `{"src":..,"key":..,"fetched_at_ns":..,"payload":<raw>}`. A bare
    // `"payload":` can't occur inside the earlier JSON strings (their quotes are escaped).
    constexpr std::string_view tag = "\"payload\":";
    const auto pos = line.find(tag);
    if (pos != std::string_view::npos && line.size() >= pos + tag.size() + 1 && line.back() == '}') {
        return fnv1a64(line.substr(pos + tag.size(), line.size() - pos - tag.size() - 1));
    }
    return fnv1a64(simdjson::minify(payload)); // hand-written envelope: canonicalize instead
}

bool is_live(const fs::path& chunk)
{
    const std::string name = chunk.filename().string();
    return name.find("-live.jsonl") != std::string::npos;
}

} // namespace

ChunkResult encode_chunk(const fs::path& chunk, const fs::path& segments_root, std::uint64_t seq,
                         const Options& opts, Deduper* dedupe)
{
    ChunkResult res;
    const ChunkBuffer buf = load_chunk(chunk);
    res.disk_bytes = buf.disk_bytes;
    res.raw_bytes = buf.size;
    const std::string source = chunk.parent_path().filename().string();
    const bool live = is_live(chunk);

    simdjson::dom::parser dom;
    bool gh = false;
    if (std::string_view line; opts.profile == Profile::Auto && first_line(buf, line)) {
        simdjson::dom::element env;
        if (!dom.parse(line.data(), line.size(), false).get(env)) {
            simdjson::dom::element payload;
            gh = !env["payload"].get(payload) && GhArchiveTable::looks_like_event(payload);
        }
    }
    res.profile = gh ? "gharchive" : "generic";

    std::size_t part = 0;
    auto write = [&](std::vector<Column> cols, std::size_t rows, TsRange ts) {
        if (rows == 0) {
            return;
        }
        const fs::path out =
            segments_root / source / std::format("seg-{:019d}-{:06d}-{:03d}.bin", ts.lo(), seq, part++);
        res.out_bytes += write_segment(out, cols, rows, ts.lo(), ts.hi());
        res.segments.push_back(out);
    };

    if (gh) {
        GhArchiveTable t(opts.zstd_level);
        const std::size_t batch = opts.batch_rows ? opts.batch_rows : kGhBatch;
        auto flush = [&] {
            const TsRange ts = t.ts();
            const std::size_t rows = t.rows();
            write(t.finish(), rows, ts);
        };
        for_each_line(buf, [&](std::string_view line) {
            if (!t.add_line(line, buf.capacity_from(line.data()))) {
                ++res.bad_lines;
                return;
            }
            ++res.rows;
            if (t.rows() >= batch || t.payload_bytes() >= kMaxBlobBytes) {
                flush();
            }
        });
        flush();
        return res;
    }

    GenericTable t(opts.zstd_level);
    const std::size_t batch = opts.batch_rows ? opts.batch_rows : kGenericBatch;
    auto flush = [&] {
        const TsRange ts = t.ts();
        const std::size_t rows = t.rows();
        write(t.finish(), rows, ts);
    };
    for_each_line(buf, [&](std::string_view line) {
        simdjson::dom::element env, payload;
        std::string_view src, key;
        std::int64_t fetched = 0;
        if (dom.parse(line.data(), line.size(), false).get(env) || env["src"].get_string().get(src) ||
            env["key"].get_string().get(key) || env["fetched_at_ns"].get_int64().get(fetched) ||
            env["payload"].get(payload)) {
            ++res.bad_lines;
            return;
        }
        if (live && dedupe != nullptr && dedupe->seen(payload_hash(line, payload))) {
            ++res.dup_rows;
            return;
        }
        const std::size_t before = t.rows();
        t.add_envelope(src, key, fetched, payload);
        res.rows += t.rows() - before;
        if (t.rows() >= batch) {
            flush();
        }
    });
    flush();
    return res;
}

// ==== retention / discovery ==========================================================

std::uint64_t enforce_retention(const fs::path& segments_root, const std::string& source,
                                std::uint64_t budget_bytes)
{
    const fs::path dir = segments_root / source;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
        return 0;
    }
    std::vector<std::pair<fs::path, std::uint64_t>> segs;
    std::uint64_t used = 0;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        const std::string name = e.path().filename().string();
        if (e.is_regular_file(ec) && name.starts_with("seg-") && name.ends_with(".bin")) {
            const std::uint64_t sz = e.file_size(ec);
            segs.emplace_back(e.path(), sz);
            used += sz;
        }
    }
    std::ranges::sort(segs); // names sort by first timestamp
    std::uint64_t freed = 0;
    for (const auto& [p, sz] : segs) {
        if (used - freed <= budget_bytes) {
            break;
        }
        if (fs::remove(p, ec)) {
            freed += sz;
        }
    }
    return freed;
}

std::vector<fs::path> pending_chunks(const fs::path& staging)
{
    std::vector<fs::path> out;
    std::error_code ec;
    for (const auto& d : fs::directory_iterator(staging, ec)) {
        if (!d.is_directory(ec) || d.path().filename().string().starts_with(".")) {
            continue; // dot-entries belong to Go
        }
        for (const auto& f : fs::directory_iterator(d.path(), ec)) {
            const std::string name = f.path().filename().string();
            if (f.is_regular_file(ec) && (name.ends_with(".jsonl") || name.ends_with(".jsonl.gz"))) {
                out.push_back(f.path());
            }
        }
    }
    std::ranges::sort(out);
    return out;
}

// ==== run ==========================================================================

namespace {

std::string now_iso()
{
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

class Logger
{
public:
    // fields: pre-rendered `,"k":v` pairs
    void line(std::string_view level, std::string_view msg, const std::string& fields)
    {
        std::string s = "{\"time\":\"" + now_iso() + "\",\"level\":\"" + std::string(level) + "\",\"msg\":";
        append_json_string(s, msg);
        s += fields;
        s += "}\n";
        std::lock_guard lk(mu_);
        std::fwrite(s.data(), 1, s.size(), stderr);
        std::fflush(stderr);
    }

private:
    std::mutex mu_;
};

struct Field
{
    std::string& s;
    Field& str(std::string_view k, std::string_view v)
    {
        s += ",\"";
        s += k;
        s += "\":";
        append_json_string(s, v);
        return *this;
    }
    template <class N> Field& num(std::string_view k, N v)
    {
        s += std::format(",\"{}\":{}", k, v);
        return *this;
    }
};

struct Task
{
    fs::path chunk;
    std::uint64_t seq;
    Deduper* dedupe;
    bool live;
    std::string source;
};

struct Totals
{
    std::atomic<std::uint64_t> chunks{0}, rows{0}, disk{0}, raw{0}, out{0}, bad{0}, dups{0}, failed{0};
};

void quarantine(const fs::path& chunk)
{
    std::error_code ec;
    fs::rename(chunk, chunk.string() + ".bad", ec);
}

} // namespace

int run(const Options& opts, const std::atomic<bool>& stop)
{
    fs::create_directories(opts.segments);
    Logger log;
    Totals tot;
    std::mutex retention_mu;

    std::mutex mu;
    std::condition_variable work_cv, done_cv;
    std::deque<Task> queue;
    std::set<fs::path> inflight, processed;
    std::set<std::string> busy_live; // at most one live chunk per source in flight (keeps dedupe ordered)
    std::map<std::string, std::unique_ptr<Deduper>> dedupers;
    bool shutting_down = false;
    std::uint64_t seq = 0;

    auto process = [&](const Task& t) {
        const auto t0 = std::chrono::steady_clock::now();
        std::string f;
        Field fld{f};
        fld.str("chunk", t.chunk.filename().string());
        try {
            const ChunkResult r = encode_chunk(t.chunk, opts.segments, t.seq, opts, t.dedupe);
            if (r.rows == 0 && r.bad_lines > 0) {
                quarantine(t.chunk);
                tot.failed++;
                log.line("ERROR", "bad chunk quarantined", f + std::format(",\"bad_lines\":{}", r.bad_lines));
                return;
            }
            fs::remove(t.chunk); // consumed: its segments are fsynced and renamed into place
            std::uint64_t freed = 0;
            const auto it = opts.retention.find(t.source);
            const std::optional<double> gb =
                it != opts.retention.end() ? std::optional(it->second) : opts.retention_gb;
            if (gb) {
                std::lock_guard lk(retention_mu);
                freed = enforce_retention(opts.segments, t.source,
                                          static_cast<std::uint64_t>(*gb * (1ull << 30)));
            }
            const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            tot.chunks++;
            tot.rows += r.rows;
            tot.disk += r.disk_bytes;
            tot.raw += r.raw_bytes;
            tot.out += r.out_bytes;
            tot.bad += r.bad_lines;
            tot.dups += r.dup_rows;
            fld.str("profile", r.profile)
                .num("segments", r.segments.size())
                .num("rows", r.rows)
                .num("in_bytes", r.disk_bytes)
                .num("raw_bytes", r.raw_bytes)
                .num("out_bytes", r.out_bytes)
                .num("ms", std::format("{:.2f}", secs * 1e3))
                .num("mb_per_s",
                     std::format("{:.2f}", secs > 0 ? static_cast<double>(r.raw_bytes) / secs / 1e6 : 0.0))
                .num("rows_per_s",
                     secs > 0 ? static_cast<std::uint64_t>(static_cast<double>(r.rows) / secs) : 0)
                .num("bad_lines", r.bad_lines)
                .num("dup_rows", r.dup_rows)
                .num("retention_freed", freed);
            log.line("INFO", "encoded", f);
        } catch (const std::exception& e) {
            quarantine(t.chunk);
            tot.failed++;
            fld.str("err", e.what());
            log.line("ERROR", "chunk failed, quarantined", f);
        }
    };

    std::vector<std::jthread> workers;
    const unsigned n_threads = std::max(1u, opts.threads);
    for (unsigned i = 0; i < n_threads; ++i) {
        workers.emplace_back([&] {
            for (;;) {
                Task t;
                {
                    std::unique_lock lk(mu);
                    work_cv.wait(lk, [&] { return !queue.empty() || shutting_down; });
                    if (queue.empty()) {
                        return;
                    }
                    t = std::move(queue.front());
                    queue.pop_front();
                }
                process(t);
                {
                    std::lock_guard lk(mu);
                    inflight.erase(t.chunk);
                    if (t.live) {
                        busy_live.erase(t.source);
                    }
                }
                done_cv.notify_all();
            }
        });
    }

    const auto t0 = std::chrono::steady_clock::now();
    std::string f;
    Field{f}
        .str("staging", opts.staging.string())
        .str("segments", opts.segments.string())
        .num("threads", n_threads)
        .num("watch", opts.watch ? "true" : "false");
    log.line("INFO", "encoder started", f);

    for (;;) {
        const bool stopping = stop.load();
        std::vector<fs::path> pending = stopping ? std::vector<fs::path>{} : pending_chunks(opts.staging);
        std::unique_lock lk(mu);
        std::set<fs::path> present(pending.begin(), pending.end());
        std::erase_if(processed, [&](const fs::path& p) { return !present.contains(p); });
        bool waiting = false; // eligible work exists but is held back by the live-source rule
        std::size_t enqueued = 0;
        for (const fs::path& p : pending) {
            if (processed.contains(p) || inflight.contains(p)) {
                continue;
            }
            Task t{p, 0, nullptr, is_live(p), p.parent_path().filename().string()};
            if (t.live) {
                if (busy_live.contains(t.source)) {
                    waiting = true;
                    continue;
                }
                busy_live.insert(t.source);
                auto& d = dedupers[t.source];
                if (!d) {
                    d = std::make_unique<Deduper>();
                }
                t.dedupe = d.get();
            }
            t.seq = seq++;
            inflight.insert(p);
            processed.insert(p);
            queue.push_back(std::move(t));
            ++enqueued;
            work_cv.notify_one();
        }
        if (stopping) {
            // Drop work that hasn't started. Those chunks stay in staging for the next run.
            for (const Task& t : queue) {
                inflight.erase(t.chunk);
                busy_live.erase(t.source);
            }
            queue.clear();
            if (inflight.empty()) {
                break;
            }
        } else if (!opts.watch && inflight.empty() && !waiting && enqueued == 0) {
            break; // batch mode: everything published has been consumed
        }
        done_cv.wait_for(lk, std::chrono::milliseconds(opts.watch ? 500 : 100));
    }
    {
        std::lock_guard lk(mu);
        shutting_down = true;
    }
    work_cv.notify_all();
    workers.clear(); // joins

    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    f.clear();
    Field{f}
        .num("metrics", "true")
        .num("chunks", tot.chunks.load())
        .num("rows", tot.rows.load())
        .num("in_bytes", tot.disk.load())
        .num("raw_bytes", tot.raw.load())
        .num("out_bytes", tot.out.load())
        .num("bad_lines", tot.bad.load())
        .num("dup_rows", tot.dups.load())
        .num("failed", tot.failed.load())
        .num("elapsed_s", std::format("{:.3f}", secs))
        .num("mb_per_s",
             std::format("{:.2f}", secs > 0 ? static_cast<double>(tot.raw.load()) / secs / 1e6 : 0.0));
    log.line("INFO", "encoder stopped", f);
    return tot.failed.load() > 0 && !opts.watch ? 2 : 0;
}

} // namespace json_encoder_cpp
