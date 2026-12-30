#include <echo/distribution/server_map_writer.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <set>
#include <unordered_map>
#include <unordered_set>

#define NOMINMAX
#include <Windows.h>
#include <bcrypt.h>
#include <zstd.h>

namespace echo::dist::server_map {
namespace {

constexpr std::size_t kMaxObjects = 2048, kMaxHandles = 4096, kMaxVars = 1024, kMaxZones = 1024, kMaxGoals = 64, kMaxBreakables = 1024,
                      kMaxTrack = 1024, kMaxStations = 512, kMaxReflexes = 1024, kMaxLoose = 256, kMaxHull = 64, kMaxPrograms = 512, kMaxRuns = 1024, kMaxAnswers = 1024, kMaxOnDisc = 1024, kMaxScorers = 128, kMaxLocks = 129;
constexpr std::size_t kMaxBodies = 256, kMaxObjectBodies = 64, kMaxObjectTriangles = 4096, kMaxAllObjectTriangles = 65'536, kMaxTriangles = 600'000,
                      kMaxBlob = 8u << 20, kMaxCellEntries = 1'500'000, kMaxInCell = 8192, kMaxBodyVertices = 65'535;
constexpr std::size_t kMaxProgram = 1u << 20, kMaxFile = 16u << 20, kMaxDiscLooks = 50'000;
constexpr std::size_t kMaxTargets = 1024, kMaxShapes = 16, kMaxPartsOfOne = 256, kMaxMissing = 512, kMaxListValues = 1024, kMaxAllListValues = 4096, kMaxAllPrograms = 8u << 20;
constexpr std::size_t kMaxLevels = 16;
constexpr u32 kMaxTeam = 16, kLastEntry = 127;   // a moving object's message has seven bits for its entry
constexpr f32 kReach = 327.67f, kNear = 250.f, kFar = 10'000.f;
constexpr int kCell = 200;   // centimetres
constexpr u16 kFirstHandle = 0x1B;   // 0000 to 001a are the players' level
constexpr u16 kEverybody = 0x0FFF;
// The Quest game's players' level lacks the PC's two pools of weapons. Its two objects and the numbers a server gives them on PC.
constexpr std::string_view kPlayersLevel = "r14_glb_global_mp", kQuestSuffix = "_lowspec";
constexpr std::pair<u64, u16> kQuestPlayers[] = {{0x4A137984AF8EA0D1ull, u16{0x0000}}, {0x13983255EE1DBCBEull, u16{0x001A}}};
constexpr u16 slot_of(u16 handle) { return handle & 0x0FFF; }   // the game finds the object by it, whatever the upper bits are
constexpr std::size_t kMaxStreams = 8;

std::vector<Diagnostic> refused(std::string message) {
    return {Diagnostic{Severity::Blocking, "SERVER_MAP.REFUSED", std::move(message), {}, {}}};
}

std::string hex(u64 v, int digits = 16) {
    std::string out(static_cast<std::size_t>(digits), '0');
    for (int i = digits; i-- > 0; v >>= 4) out[static_cast<std::size_t>(i)] = "0123456789abcdef"[v & 15];
    return out;
}

u64 hash_of(std::string_view name) { return static_cast<u64>(rad_hash(name)); }

std::string sha256_hex(std::string_view bytes) {
    std::array<u8, 32> sum{};
    BCRYPT_ALG_HANDLE  alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return {};
    const bool ok = BCryptHash(alg, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char*>(bytes.data())), static_cast<ULONG>(bytes.size()),
                               sum.data(), static_cast<ULONG>(sum.size())) == 0;
    BCryptCloseAlgorithmProvider(alg, 0);
    if (!ok) return {};
    std::string out;
    for (const u8 b : sum) out += hex(b, 2);
    return out;
}

std::string base64(std::span<const char> bytes) {
    static constexpr char kDigits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        const auto at = [&](std::size_t k) { return i + k < bytes.size() ? static_cast<u32>(static_cast<u8>(bytes[i + k])) : 0u; };
        const u32  v = at(0) << 16 | at(1) << 8 | at(2);
        out += kDigits[v >> 18];
        out += kDigits[v >> 12 & 63];
        out += i + 1 < bytes.size() ? kDigits[v >> 6 & 63] : '=';
        out += i + 2 < bytes.size() ? kDigits[v & 63] : '=';
    }
    return out;
}

// Level 12 packs a big map's walls in a tenth of the time of 19, for a few percent more bytes.
std::optional<std::string> packed(std::string_view bytes) {
    std::vector<char> out(ZSTD_compressBound(bytes.size()));
    const std::size_t n = ZSTD_compress(out.data(), out.size(), bytes.data(), bytes.size(), 12);
    if (ZSTD_isError(n)) return std::nullopt;
    return base64(std::span(out).first(n));
}

std::string json_text(std::string_view text) {
    std::string out = "\"";
    for (const char c : text) {
        if (c == '"' || c == '\\') (out += '\\') += c;
        else if (static_cast<u8>(c) < 0x20) out += "\\u" + hex(static_cast<u8>(c), 4);
        else out += c;
    }
    return out += '"';
}

std::string for_people(std::string_view text) {
    std::size_t n = std::min<std::size_t>(text.size(), 1000);
    while (n < text.size() && n > 0 && (static_cast<u8>(text[n]) & 0xC0) == 0x80) --n;   // not inside a character
    return json_text(text.substr(0, n));
}

std::string number(double v) {
    char buffer[32];
    const auto end = std::to_chars(buffer, buffer + sizeof buffer, v == 0 ? 0.0 : v).ptr;
    return {buffer, end};
}

std::string numbers(std::initializer_list<f32> values) {
    std::string out = "[";
    for (const f32 v : values) (out += out.size() > 1 ? "," : "") += number(v);
    return out += "]";
}
std::string vec(const Vec3& v) { return numbers({v.x, v.y, v.z}); }
std::string quat(const Quat& q) { return numbers({q.x, q.y, q.z, q.w}); }
// A reader refuses a file with a number beyond this, so such a place is left out.
bool in_reach(const Place& p) {
    const auto within = [](const Vec3& v) { return std::fabs(v.x) <= 10000 && std::fabs(v.y) <= 10000 && std::fabs(v.z) <= 10000; };
    const Quat& q = p.rotation;
    const f32   length = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    return within(p.position) && within(p.scale) && length > 0.99f && length < 1.01f;
}

// {"a":1,"b":"x"}: members in the order they are added.
class Members {
public:
    Members& raw(std::string_view key, std::string_view json) {
        text_ += text_.empty() ? "" : ",";
        text_ += json_text(key) + ":";
        text_ += json;
        return *this;
    }
    Members& text(std::string_view key, std::string_view v) { return raw(key, json_text(v)); }
    Members& hash(std::string_view key, u64 v) { return raw(key, "\"" + hex(v) + "\""); }
    Members& num(std::string_view key, double v) { return raw(key, number(v)); }
    Members& flag(std::string_view key, bool v) { return raw(key, v ? "true" : "false"); }
    std::string object() const { return "{" + text_ + "}"; }
    bool empty() const { return text_.empty(); }

private:
    std::string text_;
};

template <class Range, class Each> std::string list(const Range& range, Each each, std::string_view between = ",\n  ") {
    std::string out = "[";
    bool        first = true;
    for (const auto& v : range) {
        if (!first) out += between;
        first = false;
        out += each(v);
    }
    return out += "]";
}
std::string words(std::span<const std::string> v) { return list(v, [](const std::string& s) { return json_text(s); }, ","); }

std::string box_json(const Box& b) { return Members{}.raw("centre", vec(b.centre)).raw("rotation", quat(b.rotation)).raw("half", vec(b.half)).object(); }
std::string shape_json(const Shape& s) {
    if (!s.sphere) return Members{}.raw("box", box_json(s.box)).object();
    return Members{}.raw("sphere", Members{}.raw("centre", vec(s.box.centre)).num("radius", s.radius).object()).object();
}

std::string_view type_word(VarType t) {
    static constexpr std::string_view kWords[] = {"int", "real", "bool", "hash", "raw"};
    return kWords[static_cast<std::size_t>(t)];
}

std::string ref_text(const EntryRef& r) { return r.level + "/" + std::to_string(r.entry) + (r.instance ? "#" + std::to_string(*r.instance) : ""); }

int cell_of(int cm) { return cm >= 0 ? cm / kCell : -((-cm + kCell - 1) / kCell); }

using Point = std::array<int, 3>;
struct PointHash {
    std::size_t operator()(const Point& p) const {
        return static_cast<std::size_t>((static_cast<u64>(static_cast<u16>(p[0])) << 32 | static_cast<u64>(static_cast<u16>(p[1])) << 16 | static_cast<u16>(p[2])) *
                                        0x9E3779B97F4A7C15ull >> 16);
    }
};

std::size_t cells_of(const Point& a, const Point& b, const Point& c) {
    std::size_t n = 1;
    for (std::size_t i = 0; i < 3; ++i) n *= static_cast<std::size_t>(cell_of(std::max({a[i], b[i], c[i]})) - cell_of(std::min({a[i], b[i], c[i]})) + 1);
    return n;
}

int      cm(f32 metres) { return static_cast<int>(std::lround(metres * 100.f)); }
Point    point_of(const Vec3& v) { return {cm(v.x), cm(v.y), cm(v.z)}; }
Vec3     metres_of(const Point& p) { return {static_cast<f32>(p[0]) / 100.f, static_cast<f32>(p[1]) / 100.f, static_cast<f32>(p[2]) / 100.f}; }
bool     within(const Vec3& v, f32 reach) { return std::fabs(v.x) <= reach && std::fabs(v.y) <= reach && std::fabs(v.z) <= reach; }

// One output body under construction; starts another when it is full.
class BodyBuilder {
public:
    BodyBuilder(std::vector<Body>& out, const Body& like) : out_(out), like_(like) { open(); }

    void add(const Point& a, const Point& b, const Point& c) {
        if (body_.vertices.size() + 3 > kMaxBodyVertices) {
            close();
            open();
        }
        for (const Point& p : {a, b, c}) {
            const auto [it, fresh] = index_.try_emplace(p, static_cast<u32>(body_.vertices.size()));
            if (fresh) body_.vertices.push_back(metres_of(p));
            body_.triangles.push_back(it->second);
        }
    }
    void close() {
        if (!body_.triangles.empty()) out_.push_back(std::move(body_));
    }

private:
    void open() {
        body_ = {};
        body_.objects_pass = like_.objects_pass;
        body_.target = like_.target;
        body_.on = like_.on;
        body_.object = like_.object;
        index_.clear();
    }
    std::vector<Body>&                        out_;
    const Body&                               like_;
    Body                                      body_;
    std::unordered_map<Point, u32, PointHash> index_;
};

void add_split(BodyBuilder& to, const Point& a, const Point& b, const Point& c, std::size_t cells) {
    if (cells_of(a, b, c) <= cells) return to.add(a, b, c);
    const auto  square = [](const Point& p, const Point& q) {
        double sum = 0;
        for (std::size_t i = 0; i < 3; ++i) sum += static_cast<double>(p[i] - q[i]) * (p[i] - q[i]);
        return sum;
    };
    const auto middle = [](const Point& p, const Point& q) { return Point{(p[0] + q[0]) / 2, (p[1] + q[1]) / 2, (p[2] + q[2]) / 2}; };
    const double   ab = square(a, b), bc = square(b, c), ca = square(c, a);
    if (ab >= bc && ab >= ca) {
        const Point m = middle(a, b);
        add_split(to, a, m, c, cells);
        add_split(to, m, b, c, cells);
    } else if (bc >= ca) {
        const Point m = middle(b, c);
        add_split(to, a, b, m, cells);
        add_split(to, a, m, c, cells);
    } else {
        const Point m = middle(c, a);
        add_split(to, a, b, m, cells);
        add_split(to, m, b, c, cells);
    }
}

template <class T> void put(std::string& out, T v) { out.append(reinterpret_cast<const char*>(&v), sizeof v); }

bool in_reach_of_centre(const Body& b) {
    return std::ranges::all_of(b.vertices, [](const Vec3& v) { return within(v, kReach); });
}

// What the walls in the file take of a server's limits so far.
class WallRoom {
public:
    // Why these can't go in as well; empty: they are counted now.
    std::string add(std::span<const Body> bodies) {
        std::size_t triangles = triangles_, bytes = bytes_, entries = entries_;
        for (const Body& b : bodies) {
            triangles += b.triangles.size() / 3;
            bytes += 8 + 6 * b.vertices.size() + 2 * b.triangles.size();
        }
        if (triangles > kMaxTriangles) return "the walls have " + std::to_string(triangles) + " triangles, a server takes " + std::to_string(kMaxTriangles);
        if (bodies_ + bodies.size() > kMaxBodies) return "the walls are in " + std::to_string(bodies_ + bodies.size()) + " parts, a server takes 256";
        if (bytes > kMaxBlob) return "the walls need more than 8 MB";
        Cells cells;
        for (const Body& b : bodies)
            for (std::size_t t = 0; t < b.triangles.size(); t += 3) {
                const Point p[3] = {point_of(b.vertices[b.triangles[t]]), point_of(b.vertices[b.triangles[t + 1]]), point_of(b.vertices[b.triangles[t + 2]])};
                entries += cells_of(p[0], p[1], p[2]);
                if (entries > kMaxCellEntries) return "the walls are too large and too fine at once for a server's search grid";
                Point lo, hi;
                for (std::size_t i = 0; i < 3; ++i) {
                    lo[i] = cell_of(std::min({p[0][i], p[1][i], p[2][i]}));
                    hi[i] = cell_of(std::max({p[0][i], p[1][i], p[2][i]}));
                }
                for (int x = lo[0]; x <= hi[0]; ++x)
                    for (int y = lo[1]; y <= hi[1]; ++y)
                        for (int z = lo[2]; z <= hi[2]; ++z) ++cells[{x, y, z}];
            }
        for (const auto& [cell, n] : cells) {
            const auto before = cells_.find(cell);
            if (n + (before != cells_.end() ? before->second : 0) > kMaxInCell)
                return "more than " + std::to_string(kMaxInCell) + " triangles stand within 2 metres of each other";
        }
        if (cells_.empty()) cells_ = std::move(cells);
        else for (const auto& [cell, n] : cells) cells_[cell] += n;
        triangles_ = triangles, bytes_ = bytes, entries_ = entries, bodies_ += bodies.size();
        return {};
    }
    std::size_t triangles() const { return triangles_; }

private:
    using Cells = std::unordered_map<Point, u32, PointHash>;
    std::size_t triangles_{}, bytes_{4}, entries_{}, bodies_{};
    Cells       cells_;
};

struct Resolved {
    u64 level{};
    u16 handle{};
};

class FileWriter {
public:
    explicit FileWriter(const ServerMap& map) : map_(map) { out_.notes = map.notes; }

    Result<Written> run() {
        for (const auto step : {&FileWriter::ids, &FileWriter::vars, &FileWriter::events, &FileWriter::places, &FileWriter::walls, &FileWriter::objects,
                                &FileWriter::motions, &FileWriter::scripts, &FileWriter::modes})
            if (std::string problem = (this->*step)(); !problem.empty()) return refused(std::move(problem));
        std::string file = "{\n \"format\": \"echo-server-map\",\n \"version\": 1";
        const auto  add = [&file](std::string_view key, const std::string& json) {
            if (!json.empty()) file += ",\n " + json_text(key) + ": " + json;
        };
        std::vector<std::string> requires_{"ids/1", "vars/1"}, uses;
        (scripts_needed_ || map_.required.contains("scripts/1") ? requires_ : uses).push_back("scripts/1");
        for (const auto& [json, name] : {std::pair{&events_, "events/1"}, {&balance_, "balance/1"}, {&places_, "places/1"}, {&collision_, "collision/1"}, {&loose_, "objects/1"}, {&motions_, "motions/1"}, {&match_, "match/1"}})
            if (!json->empty()) (map_.required.contains(name) ? requires_ : uses).push_back(name);
        if (scripts_.empty()) std::erase(uses, "scripts/1");
        add("requires", words(requires_));
        if (!uses.empty()) add("uses", words(uses));
        if (!map_.note.empty()) add("note", for_people(map_.note));
        add("map", identity());
        add("ids", ids_);
        add("vars", vars_);
        add("events", events_);
        add("balance", balance_);
        add("places", places_);
        add("collision", collision_);
        add("objects", loose_);
        add("motions", motions_);
        add("scripts", scripts_);
        add("modes", modes_);
        add("match", match_);
        if (!map_.refused.empty())
            add("not_for", list(map_.refused, [](const Refused& r) { return Members{}.raw("gametypes", words(r.gametypes)).raw("text", for_people(r.text)).object(); }));
        file += "\n}\n";
        if (file.size() > kMaxFile) return refused("The server file would be " + std::to_string(file.size() >> 20) + " MB; a server reads at most 16.");
        out_.json = std::move(file);
        return std::move(out_);
    }

private:
    void note(std::string text, u64 object = 0, u64 script = 0) { out_.notes.push_back({std::move(text), object, script}); }

    const Level* level(std::string_view id) const {
        const auto it = std::ranges::find(map_.levels, id, &Level::id);
        return it != map_.levels.end() ? &*it : nullptr;
    }

    // A target that names one object.
    std::optional<Resolved> single(const std::string& target) const {
        const auto it = map_.targets.find(target);
        if (it == map_.targets.end() || it->second.size() != 1) return std::nullopt;
        const EntryRef& r = it->second.front();
        const Level*    l = level(r.level);
        if (l == nullptr || r.entry >= l->objects.size()) return std::nullopt;
        const std::vector<u16>& handles = l->objects[r.entry].handles;
        if (handles.empty() || r.instance.value_or(0) >= handles.size() || (!r.instance && handles.size() > 1)) return std::nullopt;
        return Resolved{hash_of(l->name), handles[r.instance.value_or(0)]};
    }
    bool names_object(const std::string& target) const { return target.starts_with("actor/") || single(target).has_value(); }

    static std::string entries_json(const std::vector<Object>& objects) {
        return list(objects, [](const Object& o) {
            return Members{}.hash("name", o.name).raw("handles", list(o.handles, [](u16 h) { return "\"" + hex(h, 4) + "\""; }, ",")).object();
        });
    }

    std::string ids() {
        if (map_.levels.empty() || map_.levels.front().name != map_.name) return "The first list of network ids isn't the map's own.";
        std::set<u16> used;
        for (const Level& l : map_.levels) {
            for (const Object& o : l.objects) {
                for (const u16 h : o.handles)
                    if (slot_of(h) > slot_of(last_handle_)) last_handle_ = h;
                if (o.handles.size() != o.count || o.count == 0) return "A networked object has no number yet.";
                for (const u16 h : o.handles)
                    if (slot_of(h) == kEverybody || !used.insert(slot_of(h)).second) return "The number " + hex(h, 4) + " of a networked object is already taken.";
            }
            if (l.use.empty()) continue;
            for (u16 slot = 0; slot < kFirstHandle; ++slot)
                if (!used.insert(slot).second) return "A networked object has the number " + hex(slot, 4) + ", which belongs to the players' level.";
        }
        const std::span<const Other> others = std::span(map_.others).first(std::min(map_.others.size(), kMaxObjects));
        std::unordered_set<u64>      known;
        for (const Level& l : map_.levels)
            for (const Object& o : l.objects) known.insert(o.name);
        for (const Other& o : others) known.insert(o.name);
        const auto place = [&](Members& m, const Place& p) {
            if (in_reach(p)) {
                m.raw("position", vec(p.position));
                if (const Quat& q = p.rotation; q.x != 0 || q.y != 0 || q.z != 0) m.raw("rotation", quat(q));
                if (const Vec3& s = p.scale; s.x != 1 || s.y != 1 || s.z != 1) m.raw("scale", vec(s));
            }
            if (p.parent != 0 && known.contains(p.parent)) m.hash("parent", p.parent);
        };
        const auto one_level = [&](const Level& l) {
            Members m;
            m.text("id", l.id).text("name", l.name).hash("level", hash_of(l.name));
            if (!l.use.empty()) return m.text("use", l.use).object();
            return m.raw("entries", list(l.objects, [&](const Object& o) {
                        Members entry;
                        entry.hash("name", o.name).raw("handles", list(o.handles, [](u16 h) { return "\"" + hex(h, 4) + "\""; }, ","));
                        if (o.place) place(entry, *o.place);
                        return entry.object();
                    })).object();
        };
        Members m;
        m.raw("levels", list(map_.levels, one_level));
        if (!map_.targets.empty()) {
            Members t;
            for (const auto& [name, refs] : map_.targets) {
                const auto text = [](const EntryRef& r) { return json_text(ref_text(r)); };
                t.raw(name, refs.size() == 1 ? text(refs.front()) : list(refs, text, ","));
            }
            m.raw("targets", t.object());
        }
        if (map_.disc) {
            Members disc;
            disc.text("level", map_.disc->level).num("entry", map_.disc->entry);
            if (map_.disc_touch_entry) disc.num("touch_entry", *map_.disc_touch_entry);
            if (map_.disc_name != 0) disc.hash("name", map_.disc_name);
            m.raw("disc", disc.object());
        }
        if (others.size() < map_.others.size())
            note("The map's scripts use " + std::to_string(map_.others.size()) + " objects. A server knows where the first " + std::to_string(kMaxObjects) + " stand.");
        if (!others.empty())
            m.raw("others", list(others, [&](const Other& o) {
                Members other;
                other.hash("name", o.name).text("level", o.level);
                place(other, o.place);
                return other.object();
            }));
        ids_ = m.object();
        return {};
    }

    std::string vars() {
        std::set<u64> keys;
        std::string   streams = "[";
        for (std::size_t s = 0; s < map_.streams.size(); ++s) {
            if (map_.streams[s].size() > kMaxVars)
                return "The map shares " + std::to_string(map_.streams[s].size()) + " variables with all players; a server takes at most " + std::to_string(kMaxVars) + ".";
            std::string rows;
            for (const Var& v : map_.streams[s]) {
                u64     key = v.key;
                Members m;
                if (!v.target.empty()) {
                    const auto at = single(v.target);
                    if (!at) return "A shared variable belongs to '" + v.target + "', which isn't one networked object.";
                    key = instanced_key(at->level, at->handle, v.var, v.component);
                }
                if (!keys.insert(key).second) return "The shared variable " + (v.label.empty() ? hex(key) : v.label) + " is there twice.";
                static constexpr std::string_view kWriters[] = {"none", "core", "mode"};
                m.hash("key", key).text("type", type_word(v.type)).text("writer", kWriters[static_cast<std::size_t>(v.writer)]);
                if (!v.part.empty()) m.text("part", v.part);
                m.hash("raw", v.raw);
                if (v.versioned) m.flag("versioned", true);
                if (!v.target.empty()) {
                    Members of;
                    of.text("target", v.target).hash("var", v.var);
                    if (v.component != kScriptComponent) of.hash("component", v.component);
                    m.raw("of", of.object());
                }
                if (!v.label.empty()) m.text("label", v.label);
                (rows += rows.empty() ? "" : ",\n   ") += m.object();
                fingerprint_ += "var " + std::to_string(s) + " " + hex(key) + " " + std::string(type_word(v.type)) + "\n";
            }
            (streams += s == 0 ? "[" : ",\n  [") += rows + "]";
        }
        keys_ = std::move(keys);
        vars_ = Members{}.text("level", "main").raw("streams", streams + "]").object();
        return {};
    }

    std::string events() {
        if (!map_.balance.empty())
            balance_ = Members{}.raw("docs", list(map_.balance, [](const BalanceDoc& d) { return Members{}.text("name", d.name).raw("json", d.json).object(); })).object();
        if (map_.reflexes.empty()) return {};
        if (map_.reflexes.size() > kMaxReflexes) return "The map has more than " + std::to_string(kMaxReflexes) + " events that set a shared variable.";
        for (const Reflex& r : map_.reflexes)
            if (!keys_.contains(r.key)) return "An event sets a shared variable that isn't listed, " + hex(r.key) + ".";
        events_ = Members{}.raw("reflexes", list(map_.reflexes, [](const Reflex& r) {
                      Members on;
                      if (r.track_point) on.num("track_point", *r.track_point);
                      else {
                          on.hash("symbol", r.symbol).hash("module", r.module);
                          if (!r.target.empty()) on.text("target", r.target);
                      }
                      return Members{}.raw("on", on.object()).hash("key", r.key).hash("raw", r.raw).object();
                  })).object();
        return {};
    }

    std::string places() {
        Members m;
        if (map_.zones.size() > kMaxZones)
            return "The map has " + std::to_string(map_.zones.size()) + " trigger zones a server watches; a server takes at most " + std::to_string(kMaxZones) + ".";
        if (!map_.goals.empty()) {
            for (const Goal& g : map_.goals)
                if (!g.target.empty() && !names_object(g.target)) return "The goal " + g.id + " belongs to no object.";
            if (std::ranges::any_of(map_.goals, [](const Goal& g) { return g.scored_by.size() > kMaxScorers; }))
                note("More than " + std::to_string(kMaxScorers) + " discs can score in a goal. A server counts goals of the first " + std::to_string(kMaxScorers) + " only.");
            m.raw("goals", list(map_.goals, [](const Goal& g) {
                Members one;
                one.text("id", g.id).text("defended_by", g.defended_by);
                if (!g.target.empty()) one.text("target", g.target);
                if (g.any_disc) one.text("scored_by", "any");
                else if (!g.scored_by.empty()) one.raw("scored_by", list(std::span(g.scored_by).first(std::min(g.scored_by.size(), kMaxScorers)), json_text, ","));
                one.raw("box", box_json(g.box)).raw("zone_centre", vec(g.zone_centre));
                one.raw("zones_from_m", list(g.zones_from_m, [](f32 v) { return number(v); }, ","));   // without it a server takes its own distances
                if (!g.zones.empty())
                    one.raw("zones", list(g.zones, [](const GoalZone& z) { return Members{}.num("n", z.n).raw("centre", vec(z.centre)).num("radius_m", z.radius).object(); }, ","));
                return one.object();
            }));
        }
        std::vector<DiscSpawn> spawns = map_.disc_spawns;
        std::erase_if(spawns, [&](const DiscSpawn& s) {
            if (within(s.at, kNear)) return false;
            note("A place where the disc appears is more than 250 metres from the map's centre. The game can't send that far, so a server leaves it out.");
            return true;
        });
        if (!spawns.empty()) m.raw("disc_spawns", list(spawns, [](const DiscSpawn& s) { return Members{}.num("value", s.value).raw("at", vec(s.at)).object(); }));
        if (!map_.zones.empty()) {
            for (const Zone& z : map_.zones)
                if (!names_object(z.target)) return "The trigger zone " + z.id + " belongs to no object.";
            m.raw("zones", list(map_.zones, [](const Zone& z) {
                Members one, says;
                one.text("id", z.id);
                if (!z.on) one.flag("on", false);
                one.raw("positions", "[" + shape_json(z.at) + "]").text("target", z.target);
                if (z.enter != ~0ull) says.hash("enter", z.enter);
                if (z.leave != ~0ull) says.hash("leave", z.leave);
                if (!says.empty()) one.raw("says", says.object());
                if (z.component != 0) one.hash("component", z.component);
                if (z.discs) one.raw("notices", z.players ? R"(["players","discs"])" : R"(["discs"])");
                else if (!z.players) one.raw("notices", "[]");
                return one.object();
            }));
        }
        if (!map_.capture.empty()) m.raw("capture", Members{}.raw("shapes", list(map_.capture, shape_json)).object());
        if (map_.track) m.raw("track", track_json(*map_.track));
        if (!map_.breakables.empty()) {
            std::string rows;
            for (const Breakable& b : map_.breakables) {
                if (!single(b.target)) return "The breakable object " + b.id + " isn't one networked object.";
                Members one;
                one.text("id", b.id).num("slot", b.slot).text("target", b.target);
                if (b.level != "main") one.text("level", b.level);
                one.num("health", b.health);
                if (b.back_after_ms != 30000) one.num("back_after_ms", b.back_after_ms);
                one.raw("box", box_json(b.box));
                if (b.offset_z != 0) one.num("offset_z", b.offset_z);
                if (b.key != 0) one.hash("key", b.key);
                (rows += rows.empty() ? "[" : ",\n  ") += one.object();
            }
            m.raw("breakables", rows + "]");
        }
        if (!map_.stations.empty())
            m.raw("stations", list(map_.stations, [](const Station& s) {
                return Members{}.text("target", s.target).text("kind", s.kind).raw("keys", list(s.keys, [](u64 k) { return "\"" + hex(k) + "\""; }, ",")).object();
            }));
        if (!m.empty()) places_ = m.object();
        return {};
    }

    static std::string track_json(const Track& t) {
        Members m;
        m.raw("points", list(t.points, [](const TrackPoint& p) {
            Members one;
            one.num("n", p.n).num("m", p.m).raw("at", vec(p.at));
            if (!p.kind.empty()) one.text("kind", p.kind);
            if (p.says != 0 && p.says != ~0ull) one.hash("says", p.says);
            return one.object();
        }));
        for (const auto& [name, v] : {std::pair{"speed_mps", t.speed_mps}, {"accel_mps2", t.accel_mps2}, {"back_factor", t.back_factor}, {"back_per_defender", t.back_per_defender}, {"auto_mps", t.auto_mps}})
            if (v) m.num(name, *v);
        if (t.back_after_s) m.num("back_after_ms", std::round(*t.back_after_s * 1000));
        if (!t.attacker_factor.empty()) m.raw("attacker_factor", list(t.attacker_factor, [](f32 v) { return number(v); }, ","));
        return m.object();
    }

    // The walls of objects, as many as a server takes beside those that stand. The maker hears of each other one.
    void add_moving_walls(std::span<const Body* const> walls, WallRoom& room, std::vector<Body>& fitted) {
        std::size_t added = 0, triangles = 0;
        for (const Body* wall : walls) {
            const bool              fits = in_reach_of_centre(*wall);
            const std::vector<Body> one = fits ? fit_collision(std::span(wall, 1)) : std::vector{*wall};
            if (one.empty()) continue;
            const std::size_t n = one.front().triangles.size() / 3;
            std::string       why;
            if (!fits) why = "it reaches more than 327 metres from the map's centre";
            else if (n > kMaxObjectTriangles || one.size() > 1) why = "it has " + std::to_string(wall->triangles.size() / 3) + " triangles, a server takes 4096 for one object";
            else if (added == kMaxObjectBodies) why = "the map has more than 64 objects with a wall that moves";
            else if (triangles + n > kMaxAllObjectTriangles) why = "the moving walls of the map have more than 65536 triangles together";
            else why = room.add(one);
            if (!why.empty()) {
                note("The wall of this moving object isn't in the server file, so shots go through it on a server: " + why + ".", wall->object);
                continue;
            }
            ++added, triangles += n;
            fitted.push_back(one.front());
        }
    }

    std::string walls() {
        std::vector<Body>        standing;
        std::vector<const Body*> moving_walls;
        std::size_t              outside = 0;
        for (const Body& b : map_.collision) {
            if (!b.target.empty()) moving_walls.push_back(&b);
            else if (in_reach_of_centre(b)) standing.push_back(b);
            else ++outside;
        }
        if (outside != 0) note(std::to_string(outside) + " walls reach more than 327 metres from the map's centre. A server can't hold them, so shots go through them there.");
        if (standing.empty() && moving_walls.empty()) {
            note("The server file has no walls, so shots go through everything on a server.");
            return {};
        }
        WallRoom          room;
        std::vector<Body> fitted = fit_collision(standing);
        std::string       problem = room.add(fitted);
        if (!problem.empty()) {   // smaller pieces fill fewer cells of the grid they don't touch
            fitted = fit_collision(standing, 64);
            problem = room.add(fitted);
        }
        if (!problem.empty()) {
            note("The map's walls aren't in the server file, so shots go through walls on a server: " + problem + ".");
            return {};
        }
        add_moving_walls(moving_walls, room, fitted);
        if (fitted.empty()) return {};
        std::string blob;
        put(blob, static_cast<u32>(fitted.size()));
        for (const Body& b : fitted) {
            put(blob, static_cast<u32>(b.vertices.size()));
            put(blob, static_cast<u32>(b.triangles.size() / 3));
            for (const Vec3& v : b.vertices)
                for (const int c : point_of(v)) put(blob, static_cast<i16>(c));
            for (const u32 i : b.triangles) put(blob, static_cast<u16>(i));
        }
        const std::optional<std::string> data = packed(blob);
        if (!data) return "The walls couldn't be packed.";
        Members m;
        m.text("layout", "tri-cm16/1").text("packing", "zstd+base64").num("bodies", static_cast<double>(fitted.size())).num("triangles", static_cast<double>(room.triangles()));
        m.num("size", static_cast<double>(blob.size())).text("sha256", sha256_hex(blob));
        std::string pass, moving;
        for (std::size_t i = 0; i < fitted.size(); ++i) {
            if (fitted[i].objects_pass) (pass += pass.empty() ? "" : ",") += std::to_string(i);
            if (fitted[i].target.empty()) continue;
            if (!names_object(fitted[i].target)) return "A moving wall belongs to no object.";
            Members one;
            one.num("body", static_cast<double>(i)).text("target", fitted[i].target);
            if (!fitted[i].on) one.flag("on", false);
            (moving += moving.empty() ? "" : ",\n  ") += one.object();
        }
        if (!pass.empty()) m.raw("objects_pass", "[" + pass + "]");
        if (!moving.empty()) m.raw("objects", "[" + moving + "]");
        collision_ = m.text("data", *data).object();
        return {};
    }

    std::string objects() {
        std::vector<const Loose*> kept;
        for (const Loose& l : map_.loose) {
            if (map_.disc && map_.disc->level == l.level && map_.disc->entry == l.entry) continue;
            if (!within(l.at, kNear)) {
                note("A loose object lies more than 250 metres from the map's centre; a server can't run it.");
                continue;
            }
            if (l.entry > kLastEntry) {
                note("A level has more than 128 discs and other loose objects. The game can't tell other players about more, so a server leaves out the rest. Another level of the map can hold 128 of its own.");
                continue;
            }
            if (kept.size() == kMaxLoose) {
                note("The map has more loose objects than a server can run (" + std::to_string(kMaxLoose) + ").");
                break;
            }
            kept.push_back(&l);
            loose_ids_.insert(l.id);
        }
        if (kept.empty()) return {};
        const std::size_t seen = (map_.disc ? 1 : 0) + static_cast<std::size_t>(std::ranges::count_if(kept, [](const Loose* l) { return l->disc || l->seen_by_zones; }));
        const std::size_t looking = static_cast<std::size_t>(std::ranges::count_if(map_.zones, &Zone::discs));
        if (seen * looking > kMaxDiscLooks)
            return std::to_string(looking) + " trigger zones notice discs, and the map has " + std::to_string(seen) + " discs. That is more than a server can check in every frame: the two numbers multiplied may be " +
                   std::to_string(kMaxDiscLooks) + " at most. Let some of the zones notice players only.";
        loose_ = Members{}.raw("loose", list(kept, [](const Loose* l) {
                     Members one;
                     one.text("id", l->id).text("level", l->level).num("entry", l->entry);
                     if (l->touch_entry) one.num("touch_entry", *l->touch_entry);
                     if (l->disc) one.raw("disc", "true");
                     else if (l->seen_by_zones) one.flag("seen_by_zones", true);
                     if (!l->target.empty()) one.text("target", l->target);
                     one.raw("places", "[" + Members{}.raw("at", vec(l->at)).raw("rotation", quat(l->rotation)).object() + "]");
                     if (l->hull.size() >= 4 && l->hull.size() <= kMaxHull) one.raw("hull", list(l->hull, vec, ","));
                     if (l->home_after_ms) one.num("home_after_ms", *l->home_after_ms);
                     if (l->server_after_ms != 0) one.num("server_after_ms", l->server_after_ms);
                     return one.object();
                 })).object();
        return {};
    }

    std::string motions() {
        if (map_.motions.empty()) return {};
        for (const Motion& m : map_.motions)
            if (!names_object(m.target)) return "A moving object isn't one object of the map.";
        motions_ = list(map_.motions, [](const Motion& m) {
            Members one;
            one.text("target", m.target).hash("part", m.part).raw("from", vec(m.from)).raw("to", vec(m.to)).num("speed_mps", m.speed);
            if (m.repeat != "once") one.text("repeat", m.repeat);
            if (m.wait > 0) one.num("wait_ms", std::round(m.wait * 1000.0));
            if (m.spin.x != 0 || m.spin.y != 0 || m.spin.z != 0) one.raw("spin", vec(m.spin));
            if (m.on) one.flag("on", true);
            if (m.says != ~0ull) one.hash("says", m.says);
            if (m.with_parent) one.flag("with_parent", true);
            if (m.turns_only) one.flag("turns_only", true);
            if (m.stays_on) one.flag("stays_on", true);
            if (m.begins_at > 0) one.num("begins_at", m.begins_at);
            return one.object();
        });
        return {};
    }

    std::string scripts() {
        for (const Mode& m : map_.modes) scripts_needed_ |= m.instead.empty() && (m.flow == "scripts" || !m.takes.empty());
        if (map_.run.empty() && map_.missing.empty()) return scripts_needed_ ? "A kind of match runs on the map's scripts, but the map has none a server can run." : "";
        if (map_.programs.size() > kMaxPrograms || map_.run.size() > kMaxRuns)
            return "The map has " + std::to_string(map_.programs.size()) + " scripts on " + std::to_string(map_.run.size()) + " objects; a server takes 512 on 1024.";
        std::string programs;
        std::size_t bytes = 0;
        for (const Program& p : map_.programs) {
            if (p.json.size() > kMaxProgram) return "The script " + p.id + " is larger than a server takes (1 MB).";
            if ((bytes += p.json.size()) > kMaxAllPrograms) return "The map's scripts together are larger than a server takes (8 MB).";
            const std::optional<std::string> data = packed(p.json);
            if (!data) return "The script " + p.id + " couldn't be packed.";
            Members one;
            one.text("id", p.id);
            if (p.from) one.raw("from", Members{}.hash("script", *p.from).flag("changed", p.changed).object());
            one.text("packing", "zstd+base64").num("size", static_cast<double>(p.json.size())).text("sha256", sha256_hex(p.json)).text("data", *data);
            (programs += programs.empty() ? "[" : ",\n  ") += one.object();
        }
        Members m;
        if (!programs.empty()) m.raw("programs", programs + "]");
        for (const Run& r : map_.run)
            if (!names_object(r.target)) return "A script runs on '" + r.target + "', which isn't one object of the map.";
        m.raw("run", list(map_.run, [](const Run& r) {
            Members one;
            one.text("program", r.program).hash("module", r.module).text("target", r.target);
            if (r.component != kScriptComponent) one.hash("component", r.component);
            if (r.optional) one.flag("optional", true);
            if (!r.gametypes.empty()) one.raw("gametypes", words(r.gametypes));
            Members set;
            for (const auto& [name, value] : r.set) set.raw(name, value);
            if (!set.empty()) one.raw("set", set.object());
            return one.object();
        }));
        if (!map_.missing.empty())
            m.raw("missing", list(map_.missing, [](const Missing& s) {
                Members one;
                one.hash("script", s.script).raw("targets", words(s.targets)).text("why", s.no_graph ? "no_graph" : "unread_step");
                if (!s.steps.empty()) one.raw("steps", words(s.steps));
                return one.raw("text", for_people(s.text)).object();
            }));
        const auto up_to = [&](auto rows, const char* what) {
            if (rows.size() > kMaxAnswers) {
                note("The map's scripts ask for " + std::string(what) + " of " + std::to_string(rows.size()) + " objects. A server learns the first " + std::to_string(kMaxAnswers) + ".");
                rows.resize(kMaxAnswers);
            }
            return rows;
        };
        if (!map_.parts.empty())
            m.raw("parts", list(up_to(map_.parts, "the parts"), [](const Parts& p) {
                const std::string has = list(p.has, [](const Component& c) { return Members{}.hash("type", c.type).hash("name", c.name).object(); }, ",");
                return Members{}.hash("object", p.object).raw("has", has).object();
            }));
        if (!map_.locals.empty())
            m.raw("locals", list(up_to(map_.locals, "the settings"), [](const Local& l) {
                return Members{}.hash("object", l.object).hash("name", l.name).raw("start", l.start).object();
            }));
        if (!map_.lists.empty())
            m.raw("lists", list(up_to(map_.lists, "the lists"), [](const ObjectList& l) {
                const std::string start = list(l.start, [](const std::string& value) { return value; }, ",");
                return Members{}.hash("object", l.object).hash("component", l.component).hash("type", l.type).raw("most", std::to_string(l.most)).raw("start", start).object();
            }));
        if (!map_.bits.empty())
            m.raw("bits", list(up_to(map_.bits, "the bit fields"), [](const BitField& b) {
                const std::string names = list(b.names, [](u64 name) { return "\"" + hex(name) + "\""; }, ",");
                return Members{}.hash("object", b.object).hash("component", b.component).raw("names", names).object();
            }));
        if (!map_.values.empty())
            m.raw("values", list(map_.values, [](const ComponentFields& c) {
                Members fields;
                for (const auto& [name, value] : c.fields) fields.raw(name, value);
                return Members{}.hash("object", c.object).hash("type", c.type).hash("name", c.name).raw("fields", fields.object()).object();
            }));
        if (!map_.blackboards.empty())
            m.raw("blackboards", list(up_to(map_.blackboards, "the blackboards"), [](const Blackboard& b) {
                const std::string values = list(b.values, [](const BoardValue& v) {
                    Members one;
                    one.hash("name", v.name).hash("type", v.type).raw("start", v.start);
                    if (v.fixed) one.flag("fixed", true);
                    return one.object();
                }, ",");
                return Members{}.hash("object", b.object).hash("component", b.component).raw("values", values).object();
            }));
        scripts_ = m.object();
        return {};
    }

    std::string match(const Match& m) const {
        const auto when = [](const MatchWhen& tests) { return list(tests, [](const MatchTest& t) { return Members{}.hash("key", t.key).raw(t.how, t.value).object(); }); };
        const auto teams = [](const Teams& t) { return Members{}.hash("blue", t.blue).hash("orange", t.orange).object(); };
        // A server refuses a file that names a variable it doesn't list. Without one of its tests a condition would mean something else.
        const auto listed = [&](const MatchWhen& tests) {
            return std::ranges::all_of(tests, [&](const MatchTest& t) {
                return keys_.contains(t.key) && (t.how != "unlike" || keys_.contains(std::strtoull(t.value.c_str() + 1, nullptr, 16)));   // "0123456789abcdef"
            });
        };
        Members    one, events;
        one.raw("gametypes", words(m.gametypes));
        for (const auto& [name, tests] : {std::pair{"waits", &m.waits}, {"plays", &m.plays}, {"over", &m.over}, {"own_goals", &m.own_goals}, {"rules_screen", &m.rules_screen}})
            if (!tests->empty() && listed(*tests)) one.raw(name, when(*tests));
        for (const auto& [name, key] : {std::pair{"state", m.state}, {"clock", m.clock}, {"rounds_played", m.rounds_played}})
            if (keys_.contains(key)) one.hash(name, key);
        for (const auto& [name, keys] : {std::pair{"score", m.score}, {"rounds", m.rounds}})
            if (keys_.contains(keys.blue) && keys_.contains(keys.orange)) one.raw(name, teams(keys));
        for (const auto& [name, keys] : {std::pair{"goal_for", m.goal_for}, {"won_by", m.won_by}})
            if (keys.blue != 0) events.raw(name, teams(keys));
        for (const auto& [name, key] : {std::pair{"over", m.over_event}, {"restart", m.restart_event}})
            if (key != 0) events.hash(name, key);
        if (m.goal_for.blue != 0 || m.won_by.blue != 0 || m.over_event != 0 || m.restart_event != 0) one.raw("events", events.object());
        std::vector<MatchLock> locks = m.locks;
        std::erase_if(locks, [&](const MatchLock& l) { return (l.object == "disc" ? !map_.disc : !loose_ids_.contains(l.object)) || !listed(l.when) || !listed(l.loose_after); });
        if (locks.size() > kMaxLocks) locks.resize(kMaxLocks);
        if (!locks.empty())
            one.raw("locks", list(locks, [&](const MatchLock& l) {
                Members lock;
                lock.text("object", l.object).raw("when", when(l.when));
                if (!l.loose_after.empty()) lock.raw("loose_after", when(l.loose_after));
                return lock.object();
            }));
        return one.object();
    }

    std::string modes() {
        if (map_.modes.empty()) return "The map says no kind of match it can be played as.";
        std::set<std::string> seen;
        for (const Mode& m : map_.modes) {
            for (const std::string& g : m.gametypes)
                if (!seen.insert(g).second) return "The kind of match " + g + " is listed twice.";
            for (const auto& [key, raw] : m.start)
                if (!keys_.contains(key)) return "A kind of match begins with a shared variable that isn't listed, " + hex(key) + ".";
            if (m.flow == "arena" && !map_.disc) return "The server's arena rules need a disc that is among the first 128 networked objects of its level.";
            if (m.flow == "combat_capture" && map_.capture.empty()) return "The capture point has no area a server can use.";
            if (m.flow == "combat_payload" && (!map_.track || map_.track->points.size() < 2 || map_.track->points.back().m <= 0)) return "The payload's track needs at least two points at different places.";
        }
        const auto there = [&](const std::string& part) {
            return (part != "disc" || map_.disc) && (part != "goals" || !map_.goals.empty()) && (part != "breakables" || !map_.breakables.empty()) && (part != "loose_objects" || !loose_.empty());
        };
        modes_ = list(map_.modes, [&](const Mode& m) {
            Members                  one;
            std::vector<std::string> parts;
            std::ranges::copy_if(m.parts, std::back_inserter(parts), there);
            one.raw("gametypes", words(m.gametypes)).text("flow", m.flow);
            if (!m.instead.empty()) one.text("instead", m.instead);
            if (!parts.empty()) one.raw("parts", words(parts));
            if (!m.takes.empty()) one.raw("takes", words(m.takes));
            if (m.team_size != 0) one.num("team_size", m.team_size);
            if (!m.start.empty())
                one.raw("start", list(m.start, [](const auto& s) { return Members{}.hash("key", s.first).hash("raw", s.second).object(); }, ",\n    "));
            return one.object();
        });
        if (!map_.matches.empty()) match_ = list(map_.matches, [&](const Match& m) { return match(m); });
        return {};
    }

    // Adds the row of the Quest players and what it changes of the fingerprint. Not empty: why there can't be one.
    std::string quest_row(std::string& clients, std::string& net) {
        Members     names, lists;
        std::string net_ids;
        std::size_t handles = 0, only_quest = 0;
        for (const Level& pc : map_.levels) {
            const auto it = std::ranges::find(map_.quest, pc.id, &Level::id);
            const bool players = pc.use == kPlayersLevel;
            Level      list = players ? Level{pc.id, pc.use + std::string(kQuestSuffix), {}, {}} : it != map_.quest.end() ? *it : Level{};
            if (list.name.empty()) continue;   // Quest players never load this one
            if (pc.id != "main" && pc.name != list.name) names.hash(pc.id, hash_of(list.name));
            bool same = !players;
            if (players)
                for (const auto& [name, handle] : kQuestPlayers) list.objects.push_back({name, 1, {handle}});
            else {
                const std::vector<std::optional<std::size_t>> pairs = pair_ids(pc, list);
                for (std::size_t i = 0; i < pairs.size(); ++i) {
                    Object&       o = list.objects[i];
                    const Object* twin = pairs[i] ? &pc.objects[*pairs[i]] : nullptr;
                    same &= twin != nullptr && twin->name == o.name && twin->count == o.count;
                    if (twin == nullptr) ++only_quest;
                    else o.handles.assign(twin->handles.begin(), twin->handles.begin() + static_cast<std::ptrdiff_t>(std::min<std::size_t>(o.count, twin->handles.size())));
                    while (o.handles.size() < o.count) {
                        if (slot_of(++last_handle_) == kEverybody) return "The Quest map has more networked objects than the game can number.";
                        o.handles.push_back(last_handle_);
                    }
                }
            }
            if (same) continue;
            net_ids += "level " + hex(hash_of(list.name)) + "\n";
            for (const Object& o : list.objects) {
                handles += o.handles.size();
                for (const u16 h : o.handles) net_ids += "id " + hex(o.name) + " " + hex(h, 4) + "\n";
            }
            lists.raw(pc.id, entries_json(list.objects));
        }
        if (map_.quest.front().objects.size() > kMaxObjects || handles > kMaxHandles) return "The Quest map has more networked objects than a server takes.";
        if (only_quest != 0) note(std::to_string(only_quest) + " networked objects are only in the Quest map. PC players don't see them, and a server doesn't know what they do.");
        Members row;
        row.text("platform", "quest").hash("level", hash_of(map_.name + std::string(kQuestSuffix)));
        if (!names.empty()) row.raw("sublevels", names.object());
        if (!lists.empty()) {
            row.raw("entries", lists.object());
            net += "client quest\n" + net_ids;
        }
        clients += "," + row.object();
        return {};
    }

    std::string identity() {
        std::string net = "echo-net 1\n";
        for (const Level& l : map_.levels) {
            net += "level " + hex(hash_of(l.name)) + "\n";
            if (!l.use.empty()) net += "use " + l.use + "\n";
            for (const Object& o : l.objects)
                for (const u16 h : o.handles) net += "id " + hex(o.name) + " " + hex(h, 4) + "\n";
        }
        net += fingerprint_;
        const u64   own = hash_of(map_.name);
        std::string clients = "[" + Members{}.text("platform", "pc").hash("level", own).object();
        std::string why = !map_.quest.empty() ? quest_row(clients, net) : map_.no_quest.empty() ? "It has no Quest map to go with it." : map_.no_quest;
        if (!why.empty()) out_.pc_only = "Quest players can't join on a game server yet. " + std::move(why);
        Members m;
        m.text("name", map_.name);
        if (!map_.title.empty()) m.raw("title", for_people(map_.title));
        if (!map_.author.empty()) m.raw("author", for_people(map_.author));
        m.text("version", map_.version).hash("level", own);
        if (!map_.made_with.empty()) m.raw("made_with", for_people(map_.made_with));
        return m.text("net_fingerprint", sha256_hex(net)).raw("clients", clients + "]").object();
    }

    const ServerMap& map_;
    Written          out_;
    std::set<u64>    keys_;
    u16              last_handle_{kFirstHandle - 1};   // the highest number in use, by its slot
    std::string      fingerprint_;
    bool             scripts_needed_{};
    std::string      ids_, vars_, events_, balance_, places_, collision_, loose_, motions_, scripts_, modes_, match_;
    std::set<std::string> loose_ids_;   // those in the file
};

}  // namespace

Status number_handles(std::vector<Level>& levels, std::span<const Level> stock) {
    std::map<std::pair<std::string_view, u64>, std::vector<std::vector<u16>>> known;   // several objects may share a name
    u16 highest = kFirstHandle - 1;   // new objects count on from the highest slot, never into a gap
    for (const Level& l : stock)
        for (const Object& o : l.objects) {
            known[{l.id, o.name}].push_back(o.handles);
            for (const u16 h : o.handles)
                if (slot_of(h) > slot_of(highest)) highest = h;   // a new object gets its upper bits too
        }
    for (Level& l : levels) {
        std::map<u64, std::size_t> met;
        for (Object& o : l.objects) {
            o.handles.clear();
            auto it = known.find({l.id, o.name});
            if (it == known.end()) it = known.find({l.id, o.own_name});
            if (it == known.end()) continue;
            const std::size_t n = met[it->first.second]++;
            if (n < it->second.size()) o.handles = it->second[n];
            if (o.handles.size() > o.count) o.handles.resize(o.count);
        }
    }
    for (Level& l : levels)
        for (Object& o : l.objects)
            while (o.handles.size() < o.count) {
                if (slot_of(++highest) == kEverybody) return Status(refused("The map has more networked objects than the game can number."));
                o.handles.push_back(highest);
            }
    return {};
}

u64 instanced_key(u64 level, u16 handle, u64 variable, u64 component) {
    return hash_of(hex(level) + "|" + hex(handle) + "|" + hex(component) + "|" + hex(variable));
}

std::vector<std::optional<std::size_t>> pair_ids(const Level& pc, const Level& quest) {
    constexpr f32                           kSamePlace = 0.1f;   // the game's PC and Quest lobbies differ by up to a centimetre
    std::vector<std::optional<std::size_t>> out(quest.objects.size());
    std::vector<char>                       taken(pc.objects.size());
    const auto                              pair = [&](std::size_t q, std::size_t p) {
        out[q] = p;
        taken[p] = 1;
    };
    std::map<u64, std::vector<std::size_t>> pc_named, quest_named;
    for (std::size_t i = 0; i < pc.objects.size(); ++i) pc_named[pc.objects[i].name].push_back(i);
    for (std::size_t i = 0; i < quest.objects.size(); ++i) quest_named[quest.objects[i].name].push_back(i);
    for (const auto& [name, qs] : quest_named)
        if (const auto ps = pc_named.find(name); ps != pc_named.end() && ps->second.size() == qs.size())
            for (std::size_t i = 0; i < qs.size(); ++i) pair(qs[i], ps->second[i]);

    for (u64 Object::*what : {&Object::kind, &Object::parts}) {
        struct Close { f32 metres; std::size_t q, p; };
        std::vector<Close> close;
        for (std::size_t q = 0; q < quest.objects.size(); ++q)
            for (std::size_t p = 0; p < pc.objects.size() && !out[q]; ++p) {
                const Object &a = quest.objects[q], &b = pc.objects[p];
                if (!a.place || !b.place) continue;
                const Vec3 &at = a.place->position, &to = b.place->position;
                const f32   metres = std::hypot(at.x - to.x, at.y - to.y, at.z - to.z);
                if (!taken[p] && a.*what != 0 && a.*what == b.*what && a.count == b.count && metres <= kSamePlace) close.push_back({metres, q, p});
            }
        std::ranges::stable_sort(close, {}, &Close::metres);
        for (const Close& n : close)
            if (!out[n.q] && !taken[n.p]) pair(n.q, n.p);
    }
    return out;
}

std::vector<Body> fit_collision(std::span<const Body> bodies, std::size_t cells) {
    std::vector<Body> out;
    const auto        fill = [&](BodyBuilder& to, const Body& b) {
        for (std::size_t t = 0; t + 2 < b.triangles.size(); t += 3) {
            const Point p[3] = {point_of(b.vertices[b.triangles[t]]), point_of(b.vertices[b.triangles[t + 1]]), point_of(b.vertices[b.triangles[t + 2]])};
            add_split(to, p[0], p[1], p[2], cells);
        }
    };
    for (const bool pass : {false, true}) {   // the walls that stay go together, or 256 bodies wouldn't do
        Body like;
        like.objects_pass = pass;
        BodyBuilder walls(out, like);
        for (const Body& b : bodies)
            if (b.target.empty() && b.objects_pass == pass) fill(walls, b);
        walls.close();
    }
    for (const Body& b : bodies) {
        if (b.target.empty()) continue;
        BodyBuilder one(out, b);
        fill(one, b);
        one.close();
    }
    return out;
}

Status check_counts(const ServerMap& map) {
    std::size_t handles = 0;
    for (const Level& l : map.levels) {
        if (l.objects.size() > kMaxObjects)
            return Status(refused("The level " + l.name + " has " + std::to_string(l.objects.size()) + " networked objects; a server takes at most " + std::to_string(kMaxObjects) + "."));
        for (const Object& o : l.objects) handles += o.count;
    }
    for (const auto& [n, most, what] : {std::tuple{handles, kMaxHandles, "networked objects with all copies"}, {map.levels.size(), kMaxLevels, "levels"}, {map.streams.size(), kMaxStreams, "objects with a variable table"},
                                        {map.goals.size(), kMaxGoals, "goals"}, {map.breakables.size(), kMaxBreakables, "breakable objects"},
                                        {map.stations.size(), kMaxStations, "gear stations"}, {map.track ? map.track->points.size() : 0, kMaxTrack, "track points"}})
        if (n > most) return Status(refused("The map has " + std::to_string(n) + " " + what + "; a server takes at most " + std::to_string(most) + "."));
    return {};
}

static bool usable(const Quat& q) {
    const f32 length = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    return length >= 0.26f && std::fabs(q.x) <= 1.001f && std::fabs(q.y) <= 1.001f && std::fabs(q.z) <= 1.001f && std::fabs(q.w) <= 1.001f;
}
static bool usable(const Box& b) {
    const auto size = [](f32 v) { return v > 0 && v <= kFar; };
    return within(b.centre, kFar) && usable(b.rotation) && size(b.half.x) && size(b.half.y) && size(b.half.z);
}
static bool usable(const Shape& s) { return s.sphere ? within(s.box.centre, kFar) && s.radius > 0 && s.radius <= 1000 : usable(s.box); }

// A server refuses the whole file for one number out of its range or one row too many. Those go, and the maker hears of it.
static void keep_what_a_server_takes(ServerMap& map) {
    const auto left_out = [&](std::size_t n, const char* what, const char* means) {
        if (n != 0) map.notes.push_back({std::to_string(n) + " of the map's " + what + " have a size, a place or a value a server can't use. " + means});
    };
    left_out(std::erase_if(map.goals, [](const Goal& g) { return !usable(g.box) || !within(g.zone_centre, kFar); }), "goals", "Nobody can score there on a server.");
    left_out(std::erase_if(map.zones, [](const Zone& z) { return !usable(z.at); }), "trigger zones", "On a server they notice nobody.");
    left_out(std::erase_if(map.capture, [](const Shape& s) { return !usable(s); }), "capture point shapes", "On a server nobody captures there.");
    left_out(std::erase_if(map.breakables, [](const Breakable& b) { return !usable(b.box) || !(b.health > 0) || b.slot > 255; }), "breakable objects", "On a server they don't break.");
    left_out(std::erase_if(map.loose, [](const Loose& l) { return !usable(l.rotation); }), "loose objects", "On a server they stay where they are.");
    for (Breakable& b : map.breakables) b.health = std::min(b.health, 100'000.f);
    for (Loose& l : map.loose)
        if (!std::ranges::all_of(l.hull, [](const Vec3& v) { return within(v, kNear); })) l.hull.clear();
    if (map.capture.size() > kMaxShapes) {
        map.notes.push_back({"The capture point has more than " + std::to_string(kMaxShapes) + " shapes. A server uses the first " + std::to_string(kMaxShapes) + "."});
        map.capture.resize(kMaxShapes);
    }
    if (map.track) {
        for (std::optional<f32>* v : {&map.track->speed_mps, &map.track->accel_mps2, &map.track->back_factor, &map.track->back_per_defender, &map.track->auto_mps, &map.track->back_after_s})
            if (*v) *v = std::isfinite(**v) ? std::clamp(**v, 0.f, 1000.f) : 0.f;
    }
    if (map.disc && map.disc->entry > kLastEntry) {
        map.notes.push_back({"The disc comes after more than 128 other networked objects of its level. The game can't tell other players about it then, so on a server this map has no disc and no goals."});
        map.disc.reset(), map.disc_name = 0, map.disc_spawns.clear(), map.goals.clear();
    }
    for (Mode& m : map.modes) {
        if (m.team_size <= kMaxTeam) continue;
        map.notes.push_back({"A server takes at most " + std::to_string(kMaxTeam) + " players in a team, not " + std::to_string(m.team_size) + "."});
        m.team_size = kMaxTeam;
    }
    for (Parts& p : map.parts)
        if (p.has.size() > kMaxPartsOfOne) p.has.resize(kMaxPartsOfOne);
    if (map.missing.size() > kMaxMissing) map.missing.resize(kMaxMissing);
    std::size_t values = 0;
    const std::size_t lists = std::erase_if(map.lists, [&](const ObjectList& l) {
        if (l.start.size() > kMaxListValues || values + l.start.size() > kMaxAllListValues) return true;
        values += l.start.size();
        return false;
    });
    if (lists != 0) map.notes.push_back({"The lists of the map's scripts begin with more values than a server takes (" + std::to_string(kMaxListValues) + " in one list, " + std::to_string(kMaxAllListValues) +
                                         " in all). On a server " + std::to_string(lists) + " of them aren't there."});
}

// The names of networked objects that nothing else in the file uses go when there are too many: a server takes the objects without them.
static Status fit_names(ServerMap& map) {
    if (map.targets.size() <= kMaxTargets) return {};
    std::unordered_set<std::string> used;
    for (const std::vector<Var>& stream : map.streams)
        for (const Var& v : stream) used.insert(v.target);
    for (const Goal& g : map.goals) used.insert(g.target), used.insert(g.scored_by.begin(), g.scored_by.end());
    for (const Reflex& r : map.reflexes) used.insert(r.target);
    for (const Zone& z : map.zones) used.insert(z.target);
    for (const Breakable& b : map.breakables) used.insert(b.target);
    for (const Station& s : map.stations) used.insert(s.target);
    for (const Body& b : map.collision) used.insert(b.target);
    for (const Loose& l : map.loose) used.insert(l.target);
    for (const Motion& m : map.motions) used.insert(m.target);
    for (const Run& r : map.run) used.insert(r.target);
    for (const Missing& m : map.missing) used.insert(m.targets.begin(), m.targets.end());
    std::erase_if(map.targets, [&](const auto& t) { return t.first.starts_with("object_") && !used.contains(t.first); });
    if (map.targets.size() <= kMaxTargets) return {};
    return Status(refused("The map's scripts, zones and other parts use " + std::to_string(map.targets.size()) + " networked objects; a server takes at most " + std::to_string(kMaxTargets) + "."));
}

// How many objects hang on the disc, directly or through others.
static std::size_t hanging_on_disc(const ServerMap& map) {
    if (map.disc_name == 0) return 0;
    std::unordered_multimap<u64, u64> children;   // by the parent's name
    for (const Level& l : map.levels)
        for (const Object& o : l.objects)
            if (o.place && o.place->parent != 0) children.emplace(o.place->parent, o.name);
    for (const Other& o : map.others)
        if (o.place.parent != 0) children.emplace(o.place.parent, o.name);
    std::size_t      count = 0;
    std::vector<u64> open{map.disc_name};
    while (!open.empty()) {
        const auto [first, last] = children.equal_range(open.back());
        open.pop_back();
        for (auto it = first; it != last; ++it, ++count) open.push_back(it->second);
        children.erase(first, last);
    }
    return count;
}

Result<Written> write(const ServerMap& given) {
    ServerMap map = given;
    keep_what_a_server_takes(map);
    for (const Status& s : {check_counts(map), fit_names(map)})
        if (!s.ok()) return std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end());
    if (const std::size_t n = hanging_on_disc(map); n > kMaxOnDisc)
        return refused(std::to_string(n) + " objects hang on the disc; a server takes at most " + std::to_string(kMaxOnDisc) + ", because they follow it all the time.");
    return FileWriter(map).run();
}

}  // namespace echo::dist::server_map
