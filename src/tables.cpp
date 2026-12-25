#include "tables.hpp"

#include "json_encoder_cpp/util.hpp"

#include <bit>
#include <charconv>
#include <cmath>
#include <unordered_set>
#include <utility>

namespace json_encoder_cpp {

using simdjson::dom::element;
using simdjson::dom::element_type;

// ==== GenericTable =================================================================

GenericTable::Cell& GenericTable::slot(std::string_view name)
{
    auto it = index_.find(name);
    if (it == index_.end()) {
        it = index_.emplace(std::string(name), cols_.size()).first;
        cols_.push_back(Col{std::string(name), {}, {}});
    }
    Col& c = cols_[it->second];
    const std::size_t r = rows_ - 1;
    if (c.cells.size() < r) {
        c.cells.resize(r); // rows before this column first appeared are null
    }
    if (c.cells.size() == r) {
        c.cells.emplace_back();
    }
    return c.cells[r]; // a repeated path in one row overwrites, like a Python dict
}

void GenericTable::put_str(std::string_view name, std::string_view s, Kind kind)
{
    Cell& cell = slot(name);
    Col& c = cols_[index_.find(name)->second];
    cell.kind = kind;
    cell.v = c.arena.size();
    cell.len = static_cast<std::uint32_t>(s.size());
    c.arena.append(s);
}

namespace {

bool is_number(element_type t)
{
    return t == element_type::INT64 || t == element_type::UINT64 || t == element_type::DOUBLE;
}

constexpr std::size_t kSmallTuple = 4;

} // namespace

void GenericTable::flatten(element v, std::string& path)
{
    switch (v.type()) {
    case element_type::OBJECT: {
        const std::size_t base = path.size();
        const simdjson::dom::object obj =
            v.get_object().value_unsafe(); // copy the handle: no dangling temporary
        for (auto [k, child] : obj) {
            if (base != 0) {
                path += '.';
            }
            path += k;
            flatten(child, path);
            path.resize(base);
        }
        return;
    }
    case element_type::ARRAY: {
        auto arr = v.get_array().value_unsafe();
        const std::size_t n = arr.size();
        bool numeric = n > 0 && n <= kSmallTuple;
        if (numeric) {
            for (element e : arr) {
                numeric = numeric && is_number(e.type());
            }
        }
        if (numeric) { // [lon, lat, depth] -> coordinates.0/.1/.2
            const std::size_t base = path.size();
            std::size_t i = 0;
            for (element e : arr) {
                path += '.';
                path += std::to_string(i++);
                flatten(e, path);
                path.resize(base);
            }
        } else {
            put_str(column_name(path), simdjson::minify(v)); // Python: json.dumps(list), a str
        }
        return;
    }
    case element_type::STRING:
        put_str(column_name(path), v.get_string().value_unsafe());
        return;
    case element_type::INT64: {
        Cell& c = slot(column_name(path));
        c.kind = Int;
        c.v = static_cast<std::uint64_t>(v.get_int64().value_unsafe());
        return;
    }
    case element_type::UINT64: { // > INT64_MAX: Python keeps it as int, then falls back to STR
        put_str(column_name(path), std::to_string(v.get_uint64().value_unsafe()), Json);
        return;
    }
    case element_type::DOUBLE: {
        Cell& c = slot(column_name(path));
        c.kind = Double;
        c.v = std::bit_cast<std::uint64_t>(v.get_double().value_unsafe());
        return;
    }
    case element_type::BOOL: {
        Cell& c = slot(column_name(path));
        c.kind = Bool;
        c.v = v.get_bool().value_unsafe() ? 1 : 0;
        return;
    }
    case element_type::NULL_VALUE:
        slot(column_name(path)).kind = Null; // explicit null still creates the column
        return;
    case element_type::BIGINT:
        put_str(column_name(path), simdjson::minify(v), Json);
        return;
    }
}

void GenericTable::add_row(std::string_view src, std::string_view key, std::int64_t fetched_ns, element item)
{
    ++rows_;
    put_str("_src", src);
    put_str("_key", key);
    Cell& t = slot("_fetched_at");
    t.kind = Int;
    t.v = static_cast<std::uint64_t>(fetched_ns);
    ts_.add(fetched_ns);
    scratch_.clear();
    flatten(item, scratch_);
}

void GenericTable::add_envelope(std::string_view src, std::string_view key, std::int64_t fetched_ns,
                                element payload)
{
    if (payload.type() == element_type::OBJECT) {
        auto obj = payload.get_object().value_unsafe();
        std::string_view type;
        if (!obj["type"].get_string().get(type) && type == "FeatureCollection") {
            simdjson::dom::array feats;
            if (!obj["features"].get_array().get(feats)) {
                for (element f : feats) {
                    add_row(src, key, fetched_ns, f);
                }
            }
            return;
        }
    }
    add_row(src, key, fetched_ns, payload);
}

namespace {

// Python's repr(float): shortest round-trip, fixed notation in [1e-4, 1e16), always with a '.'.
void append_py_float(std::string& out, double d)
{
    if (std::isnan(d) || std::isinf(d)) {
        out += std::isnan(d) ? "NaN" : (d > 0 ? "Infinity" : "-Infinity"); // json.dumps spelling
        return;
    }
    char buf[64];
    const double a = std::fabs(d);
    const bool fixed = a == 0 || (a >= 1e-4 && a < 1e16);
    auto r = std::to_chars(buf, buf + sizeof buf, d,
                           fixed ? std::chars_format::fixed : std::chars_format::scientific);
    std::string_view s(buf, static_cast<std::size_t>(r.ptr - buf));
    out += s;
    if (fixed && s.find('.') == std::string_view::npos) {
        out += ".0";
    }
}

bool is_standard(std::string_view name)
{
    return name == "_src" || name == "_key" || name == "_fetched_at";
}

} // namespace

void GenericTable::append_json(std::string& out, const Col& c, const Cell& cell)
{
    switch (cell.kind) {
    case Str:
        append_json_string(out, std::string_view(c.arena).substr(cell.v, cell.len));
        break; // lists too
    case Json:
        out += std::string_view(c.arena).substr(cell.v, cell.len);
        break; // integers beyond i64
    case Bool:
        out += cell.v ? "true" : "false";
        break;
    case Int:
        out += std::to_string(static_cast<std::int64_t>(cell.v));
        break;
    case Double:
        append_py_float(out, std::bit_cast<double>(cell.v));
        break;
    default:
        out += "null";
    }
}

std::vector<Column> GenericTable::finish()
{
    std::vector<Column> out;
    out.reserve(cols_.size());
    const std::size_t n = rows_;
    std::vector<const Col*> spill;
    const bool can_spill = !index_.contains("_extra"); // a payload's own `_extra` field wins
    for (Col& c : cols_) {
        c.cells.resize(n);
        unsigned mask = 0;
        std::size_t present = 0;
        for (const Cell& cell : c.cells) {
            mask |= cell.kind;
            present += cell.kind != Null;
        }
        if (can_spill && present * kSpillRatio < n && !is_standard(c.name)) {
            spill.push_back(&c); // sparse: stored at full width it would be mostly null slots
            continue;
        }
        auto str_of = [&c](const Cell& cell) { return std::string_view(c.arena).substr(cell.v, cell.len); };
        // The arena holds every string/JSON cell's bytes, so its size is the column's text volume.
        const int str_level = c.arena.size() >= kZstdMinBytes ? zstd_level_ : 0;

        if (c.name == "_fetched_at") {
            TsBuilder b;
            for (const Cell& cell : c.cells) {
                cell.kind == Null ? b.push_null() : b.push(static_cast<std::int64_t>(cell.v));
            }
            out.push_back(b.finish(c.name));
        } else if (mask == Bool) {
            BoolBuilder b;
            for (const Cell& cell : c.cells) {
                cell.kind == Null ? b.push_null() : b.push(static_cast<std::uint8_t>(cell.v));
            }
            out.push_back(b.finish(c.name));
        } else if (mask == Int) {
            I64Builder b;
            for (const Cell& cell : c.cells) {
                cell.kind == Null ? b.push_null() : b.push(static_cast<std::int64_t>(cell.v));
            }
            out.push_back(b.finish(c.name));
        } else if (mask != 0 && (mask & ~static_cast<unsigned>(Int | Double)) == 0) {
            F64Builder b;
            for (const Cell& cell : c.cells) {
                if (cell.kind == Null) {
                    b.push_null();
                } else if (cell.kind == Int) {
                    b.push(static_cast<double>(static_cast<std::int64_t>(cell.v)));
                } else {
                    b.push(std::bit_cast<double>(cell.v));
                }
            }
            out.push_back(b.finish(c.name));
        } else if (mask == Str) {
            std::unordered_set<std::string_view> distinct;
            for (const Cell& cell : c.cells) {
                if (cell.kind == Str) {
                    distinct.insert(str_of(cell));
                }
            }
            if (distinct.size() <= std::max<std::size_t>(1, present / 2)) {
                DictBuilder b;
                for (const Cell& cell : c.cells) {
                    cell.kind == Null ? b.push_null() : b.push(str_of(cell));
                }
                out.push_back(b.finish(c.name));
            } else {
                StrBuilder b(str_level);
                for (const Cell& cell : c.cells) {
                    cell.kind == Null ? b.push_null() : b.push(str_of(cell));
                }
                out.push_back(b.finish(c.name));
            }
        } else { // all-null or mixed: STR, with non-strings as JSON text
            StrBuilder b(str_level);
            std::string tmp;
            for (const Cell& cell : c.cells) {
                switch (cell.kind) {
                case Null:
                    b.push_null();
                    break;
                case Str:
                case Json:
                    b.push(str_of(cell));
                    break;
                case Bool:
                    b.push(cell.v ? "true" : "false");
                    break;
                case Int:
                    b.push(std::to_string(static_cast<std::int64_t>(cell.v)));
                    break;
                case Double:
                    tmp.clear();
                    append_py_float(tmp, std::bit_cast<double>(cell.v));
                    b.push(tmp);
                    break;
                default:
                    b.push_null();
                }
            }
            out.push_back(b.finish(c.name));
        }
    }
    if (!spill.empty()) {
        // `_extra`: per row, a JSON object of its non-null sparse fields in column order.
        StrBuilder b(zstd_level_);
        std::string obj;
        bool any = false;
        for (std::size_t r = 0; r < n; ++r) {
            obj.clear();
            for (const Col* c : spill) {
                const Cell& cell = c->cells[r];
                if (cell.kind == Null) {
                    continue;
                }
                obj += obj.empty() ? '{' : ',';
                append_json_string(obj, c->name);
                obj += ':';
                append_json(obj, *c, cell);
            }
            if (obj.empty()) {
                b.push_null();
            } else {
                obj += '}';
                b.push(obj);
                any = true;
            }
        }
        if (any) { // spilled columns that were all-null just vanish
            out.push_back(b.finish("_extra"));
        }
    }
    cols_.clear();
    index_.clear();
    rows_ = 0;
    ts_ = {};
    return out;
}

// ==== GhArchiveTable ===============================================================

void GhArchiveTable::Row::reset()
{
    fetched = 0;
    id = created = actor_id = repo_id = org_id = size = number = std::nullopt;
    is_public = merged = std::nullopt;
    has_org_login = has_action = has_ref = has_ref_type = has_payload = false;
    payload = {};
    type.clear();
    actor_login.clear();
    repo_name.clear();
}

bool GhArchiveTable::looks_like_event(element payload)
{
    simdjson::dom::object o;
    if (payload.get_object().get(o)) {
        return false;
    }
    return !o["type"].error() && !o["actor"].error() && !o["repo"].error() && !o["created_at"].error();
}

namespace {

using simdjson::ondemand::json_type;
using simdjson::ondemand::object;
using simdjson::ondemand::value;

bool get_opt_i64(value v, std::optional<std::int64_t>& out)
{
    json_type t;
    if (v.type().get(t)) {
        return false;
    }
    if (t == json_type::null) {
        return true;
    }
    std::int64_t i;
    if (v.get_int64().get(i)) {
        return false;
    }
    out = i;
    return true;
}

// For optional string fields: null or absent leaves has=false.
bool get_opt_str(value v, std::string& out, bool& has)
{
    json_type t;
    if (v.type().get(t)) {
        return false;
    }
    if (t == json_type::null) {
        return true;
    }
    std::string_view s;
    if (v.get_string().get(s)) {
        return false;
    }
    out.assign(s);
    has = true;
    return true;
}

} // namespace

bool GhArchiveTable::parse_hot(std::string_view payload, std::size_t capacity, Row& r)
{
    simdjson::ondemand::document doc;
    object obj;
    if (inner_.iterate(payload.data(), payload.size(), capacity).get(doc) || doc.get_object().get(obj)) {
        return false;
    }
    for (auto fr : obj) {
        simdjson::ondemand::field f;
        std::string_view k;
        if (std::move(fr).get(f) || f.unescaped_key().get(k)) {
            return false;
        }
        value v = f.value();
        bool ok = true;
        if (k == "action") {
            ok = get_opt_str(v, r.action, r.has_action);
        } else if (k == "ref") {
            ok = get_opt_str(v, r.ref, r.has_ref);
        } else if (k == "ref_type") {
            ok = get_opt_str(v, r.ref_type, r.has_ref_type);
        } else if (k == "size") {
            ok = get_opt_i64(v, r.size);
        } else if (k == "number") {
            ok = get_opt_i64(v, r.number);
        } else if (k == "issue" || k == "pull_request") {
            object sub;
            if (v.get_object().get(sub)) {
                continue; // null or unexpected shape: leave the hot fields empty
            }
            for (auto sr : sub) {
                simdjson::ondemand::field sf;
                std::string_view sk;
                if (std::move(sr).get(sf) || sf.unescaped_key().get(sk)) {
                    return false;
                }
                if (sk == "number" && !r.number) {
                    get_opt_i64(sf.value(), r.number);
                } else if (sk == "merged" && k == "pull_request") {
                    bool b;
                    if (!sf.value().get_bool().get(b)) {
                        r.merged = b;
                    }
                }
            }
        }
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool GhArchiveTable::parse_event(object ev, Row& r)
{
    for (auto fr : ev) {
        simdjson::ondemand::field f;
        std::string_view k;
        if (std::move(fr).get(f) || f.unescaped_key().get(k)) {
            return false;
        }
        value v = f.value();
        if (k == "id") {
            json_type t;
            if (v.type().get(t)) {
                return false;
            }
            if (t == json_type::string) { // GH ids are numeric strings
                std::string_view s;
                std::int64_t i = 0;
                if (v.get_string().get(s) ||
                    std::from_chars(s.data(), s.data() + s.size(), i).ec != std::errc{}) {
                    return false;
                }
                r.id = i;
            } else if (!get_opt_i64(v, r.id)) {
                return false;
            }
        } else if (k == "type") {
            std::string_view s;
            if (v.get_string().get(s)) {
                return false;
            }
            r.type.assign(s);
        } else if (k == "actor" || k == "repo" || k == "org") {
            object o;
            if (v.get_object().get(o)) {
                continue; // org may be null
            }
            auto& id = k == "actor" ? r.actor_id : (k == "repo" ? r.repo_id : r.org_id);
            for (auto sr : o) {
                simdjson::ondemand::field sf;
                std::string_view sk;
                if (std::move(sr).get(sf) || sf.unescaped_key().get(sk)) {
                    return false;
                }
                if (sk == "id") {
                    if (!get_opt_i64(sf.value(), id)) {
                        return false;
                    }
                } else if ((sk == "login" && k != "repo") || (sk == "name" && k == "repo")) {
                    std::string_view s;
                    if (sf.value().get_string().get(s)) {
                        return false;
                    }
                    if (k == "actor") {
                        r.actor_login.assign(s);
                    } else if (k == "repo") {
                        r.repo_name.assign(s);
                    } else {
                        r.org_login.assign(s);
                        r.has_org_login = true;
                    }
                }
            }
        } else if (k == "payload") {
            std::string_view raw;
            if (v.raw_json().get(raw)) {
                return false;
            }
            // raw_json of an object may carry trailing whitespace; trim it.
            while (!raw.empty() &&
                   (raw.back() == ' ' || raw.back() == '\n' || raw.back() == '\r' || raw.back() == '\t')) {
                raw.remove_suffix(1);
            }
            r.payload = raw;
            r.has_payload = true;
            const std::size_t cap = line_cap_ - static_cast<std::size_t>(raw.data() - line_base_);
            parse_hot(raw, cap, r); // best effort: hot fields stay null on a surprise shape
        } else if (k == "public") {
            bool b;
            if (!v.get_bool().get(b)) {
                r.is_public = b;
            }
        } else if (k == "created_at") {
            std::string_view s;
            std::int64_t ns;
            if (!v.get_string().get(s) && parse_rfc3339(s, ns)) {
                r.created = ns;
            }
        }
    }
    return true;
}

bool GhArchiveTable::parse(std::string_view line, std::size_t capacity, Row& r)
{
    line_base_ = line.data();
    line_cap_ = capacity;
    simdjson::ondemand::document doc;
    object env;
    if (outer_.iterate(line.data(), line.size(), capacity).get(doc) || doc.get_object().get(env)) {
        return false;
    }
    bool have_payload = false;
    for (auto fr : env) {
        simdjson::ondemand::field f;
        std::string_view k;
        if (std::move(fr).get(f) || f.unescaped_key().get(k)) {
            return false;
        }
        value v = f.value();
        if (k == "src" || k == "key") {
            std::string_view s;
            if (v.get_string().get(s)) {
                return false;
            }
            (k == "src" ? r.src : r.key).assign(s);
        } else if (k == "fetched_at_ns") {
            if (v.get_int64().get(r.fetched)) {
                return false;
            }
        } else if (k == "payload") {
            object ev;
            if (v.get_object().get(ev) || !parse_event(ev, r)) {
                return false;
            }
            have_payload = true;
        }
    }
    return have_payload && r.id.has_value();
}

bool GhArchiveTable::add_line(std::string_view line, std::size_t capacity)
{
    row_.reset();
    if (!parse(line, capacity, row_)) {
        return false;
    }
    Row& r = row_;
    src_.push(r.src);
    key_.push(r.key);
    fetched_.push(r.fetched);
    ts_.add(r.fetched);
    id_.push_opt(r.id);
    type_.push(r.type);
    created_.push_opt(r.created);
    public_.push_opt(r.is_public);
    actor_id_.push_opt(r.actor_id);
    actor_login_.push(r.actor_login);
    repo_id_.push_opt(r.repo_id);
    repo_name_.push(r.repo_name);
    org_id_.push_opt(r.org_id);
    r.has_org_login ? org_login_.push(r.org_login) : org_login_.push_null();
    r.has_action ? action_.push(r.action) : action_.push_null();
    r.has_ref ? ref_.push(r.ref) : ref_.push_null();
    r.has_ref_type ? ref_type_.push(r.ref_type) : ref_type_.push_null();
    size_.push_opt(r.size);
    number_.push_opt(r.number);
    merged_.push_opt(r.merged);
    r.has_payload ? payload_.push(r.payload) : payload_.push_null();
    return true;
}

std::vector<Column> GhArchiveTable::finish()
{
    std::vector<Column> out;
    out.reserve(20);
    out.push_back(src_.finish("_src"));
    out.push_back(key_.finish("_key"));
    out.push_back(fetched_.finish("_fetched_at"));
    out.push_back(id_.finish("id"));
    out.push_back(type_.finish("type"));
    out.push_back(created_.finish("created_at"));
    out.push_back(public_.finish("public"));
    out.push_back(actor_id_.finish("actor.id"));
    out.push_back(actor_login_.finish("actor.login"));
    out.push_back(repo_id_.finish("repo.id"));
    out.push_back(repo_name_.finish("repo.name"));
    out.push_back(org_id_.finish("org.id"));
    out.push_back(org_login_.finish("org.login"));
    out.push_back(action_.finish("payload.action"));
    out.push_back(ref_.finish("payload.ref"));
    out.push_back(ref_type_.finish("payload.ref_type"));
    out.push_back(size_.finish("payload.size"));
    out.push_back(number_.finish("payload.number"));
    out.push_back(merged_.finish("payload.pull_request.merged"));
    out.push_back(payload_.finish("payload"));
    ts_ = {};
    return out;
}

} // namespace json_encoder_cpp
