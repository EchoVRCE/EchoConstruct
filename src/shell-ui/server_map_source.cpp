#include <ui/server_map_source.hpp>

#include <algorithm>
#include <format>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include <echo/assembler/collision_stage.hpp>
#include <echo/codecs/component_space_keys.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/game_level_shapes.hpp>
#include <echo/codecs/physics_resource.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/distribution/server_map_stock.hpp>
#include <echo/document-model/nested_edit.hpp>
#include <echo/mcp/json.hpp>
#include <echo/document-model/physics.hpp>
#include <ui/fixed_walls.hpp>
#include <ui/script_instances.hpp>

namespace echo::ui {
namespace {

namespace sm = dist::server_map;
using codecs::ComponentRecord;

constexpr u64 kNone = ~0ull;
constexpr u64 kDiscInGoal = 0xD4D4A8FA041685E5ull;   // the event a goal sends
constexpr u64 kPlayerEntered = 0x462CD241DE7B9A90ull, kPlayerLeft = 0xD2DFD650B59917E4ull;        // the events of a zone made for players
constexpr u64 kBarrierActive = 0x165931392DC32F8Bull;                                             // variables of one object
constexpr u64 kGunTaken = 0xF8D7FF1051C07296ull, kNextGun = 0x66612940C338C5D2ull;
constexpr u32 kTemplateSlots = 15;   // a pattern for copies takes this many numbers in a message: one per player

std::vector<Diagnostic> refused(std::string message) { return {Diagnostic{Severity::Blocking, "SERVER_MAP.SOURCE", std::move(message), {}, {}}}; }

u64         hash_of(std::string_view name) { return static_cast<u64>(rad_hash(name)); }
std::string handle_name(u16 handle) {
    char text[16];
    std::snprintf(text, sizeof text, "object_%04x", handle);
    return text;
}

template <class T> T field(CsNameHash system, const ComponentRecord& record, std::string_view name, T missing = {}) {
    const std::optional<FieldId> id = codecs::record_field_id(system, name);
    if (!id) return missing;
    const auto it = std::ranges::find(record.fields, *id, [](const auto& f) { return f.first; });
    const T*   v = it != record.fields.end() ? std::get_if<T>(&it->second.v) : nullptr;
    return v != nullptr ? *v : missing;
}

struct Table {
    CsNameHash                   system{};
    std::vector<ComponentRecord> records;
};

struct Built {
    const SourceLevel*                          level{};
    codecs::ActorTable                          actors;
    std::unordered_map<u64, const codecs::ActorRow*> row;
    const LevelFile*                            file{};

    std::vector<u8> bytes(std::string_view type) const { return (*file)(hash_of(type), hash_of(level->name)); }

    // An empty table when the level has no such component.
    Result<Table> table(std::string_view type) const {
        Table out{codecs::system_of_type(type), {}};
        const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(out.system);
        const std::vector<u8>    data = bytes(type);
        if (data.empty()) return out;
        if (emitter == nullptr) return refused("The editor can't read one of the files of the level " + level->name + ".");
        Result<codecs::CrTable> read = codecs::decode_cr_table(*emitter, data);
        if (!read.has_value()) return refused("One of the files of the level " + level->name + " is damaged.");
        out.records = std::move(read.value().records);
        return out;
    }
    const codecs::ActorRow* actor(Symbol64 id) const {
        const auto it = row.find(static_cast<u64>(id));
        return it != row.end() ? it->second : nullptr;
    }
};

Result<Built> open_level(const SourceLevel& level, const LevelFile& file) {
    Built out;
    out.level = &level;
    out.file = &file;
    const std::vector<u8> data = out.bytes("CActorDataResourceWin10");
    if (data.empty()) return refused("The export has no list of objects for " + level.name + ".");
    Result<codecs::ActorTable> actors = codecs::decode_actor_table(data);
    if (!actors.has_value()) return refused("The list of objects of " + level.name + " is damaged.");
    out.actors = std::move(actors.value());
    for (const codecs::ActorRow& r : out.actors.rows) out.row.try_emplace(static_cast<u64>(r.nodeid), &r);
    return out;
}

// A pattern the game makes its copies from; it isn't in the level itself.
bool is_pooled(const codecs::ActorRow& row) { return row.numpooled != 0xFFFF && row.numpooled > 1; }

// Network ids as a player's game asks for them: the id table's order, the name after renaming, one id per instance.
Result<sm::Level> id_list(const Built& built, std::vector<u64>* nodes = nullptr) {
    Result<Table> table = built.table("CR15NetIdCRWin10");
    if (!table.has_value()) return std::vector<Diagnostic>(table.diagnostics().begin(), table.diagnostics().end());
    sm::Level out{built.level->id, built.level->name, {}, {}};
    for (const ComponentRecord& r : table.value().records) {
        const codecs::ActorRow* row = built.actor(static_cast<Symbol64>(static_cast<u64>(r.owner)));
        if (row == nullptr) return refused("A networked object of " + built.level->name + " isn't in its list of objects.");
        const u64 name = static_cast<u64>(row->name);
        out.objects.push_back({name != kNone ? name : static_cast<u64>(row->nodeid), is_pooled(*row) ? row->numpooled : 1u, {}, static_cast<u64>(row->nodeid)});
        if (nodes != nullptr) nodes->push_back(static_cast<u64>(row->nodeid));
    }
    return out;
}

u64 mixed(u64 a, u64 b) { return (a ^ b) * 0x9E3779B97F4A7C15ull ^ (a >> 29); }

// For sm::pair_ids: the components of each networked object, and the scripts on it.
Status say_what_they_are(const Built& built, sm::Level& level) {
    std::unordered_map<u64, std::vector<u64>> parts, scripts;
    for (const char* type : {"CR15NetVarCRWin10", "CR15FrisbeeCRWin10", "CR15NetPhysicsCRWin10", "CPhysicsCRWin10", "CR15FlagBaseCRWin10", "CEventCRWin10",
                             "CR15NetDamageableCRWin10", "CR15NetCaptureVolumeCRWin10", "CR15TrackPointCRWin10", "CR15NetPayloadCRWin10", "CScriptCRWin10"}) {
        Result<Table> table = built.table(type);
        if (!table.has_value()) return Status(std::vector<Diagnostic>(table.diagnostics().begin(), table.diagnostics().end()));
        for (const ComponentRecord& r : table.value().records) {
            parts[static_cast<u64>(r.owner)].push_back(static_cast<u64>(table.value().system));
            if (std::string_view(type) != "CScriptCRWin10") continue;
            model::ComponentInstance c;
            c.system = table.value().system;
            c.fields = r.fields;
            scripts[static_cast<u64>(r.owner)].push_back(script::script_asset_of(c));
        }
    }
    for (sm::Object& o : level.objects) {
        o.parts = 1;
        for (const u64 part : parts[o.own_name]) o.parts = mixed(o.parts, part);
        std::vector<u64>& on = scripts[o.own_name];
        std::ranges::sort(on);
        o.kind = o.parts;
        for (const u64 script : on) o.kind = mixed(o.kind, script);
    }
    return {};
}

Vec3 rotated(const Quat& q, const Vec3& v) {
    const Vec3 c{q.y * v.z - q.z * v.y, q.z * v.x - q.x * v.z, q.x * v.y - q.y * v.x};
    return {v.x + 2 * (q.w * c.x + q.y * c.z - q.z * c.y), v.y + 2 * (q.w * c.y + q.z * c.x - q.x * c.z), v.z + 2 * (q.w * c.z + q.x * c.y - q.y * c.x)};
}
f32 distance(const Vec3& a, const Vec3& b) { return std::hypot(a.x - b.x, a.y - b.y, a.z - b.z); }

template <class T> T at(std::span<const u8> bytes, std::size_t offset) {
    T out{};
    std::memcpy(&out, bytes.data() + offset, sizeof out);
    return out;
}

const codecs::PhysicsArray* array_at(const codecs::PhysicsBody& body, u32 offset) {
    const auto it = std::ranges::find(body.arrays, offset, &codecs::PhysicsArray::desc_offset);
    return it != body.arrays.end() ? &*it : nullptr;
}

constexpr u32 kSolid = codecs::kChannelBitSolverActive | codecs::kChannelBitEffectBodyCollides | codecs::kChannelBitQueryVisible;
constexpr u32 kStartsDisabled = 1;   // component_flags
// A trigger zone's component_flags. Which bodies kNoticesOther stands for isn't known: no stock body has their group.
constexpr u32 kNoticesPlayers = 0x10, kNoticesOther = 0x20, kNoticesAll = 0x40;
bool is_level_wall(u32 channel) { return (channel & kSolid) == kSolid; }
// One that players pass still stops shots. A body the game's physics moves isn't a wall.
bool is_object_wall(u32 channel) {
    constexpr u32 kStops = codecs::kChannelBitSolverActive | codecs::kChannelBitQueryVisible, kStands = codecs::kChannelBitStatic | codecs::kChannelBitEffectBody;
    return (channel & kStops) == kStops && (channel & kStands) != 0;
}
bool is_any_body(u32) { return true; }

// A movable object made in the editor carries the flags of the game's sliding doors, not those of a wall. It counts as one
// here, unless the solver moves it.
bool is_movable_wall(u32 channel) {
    constexpr u32 kStops = codecs::kChannelBitSolverActive | codecs::kChannelBitQueryVisible, kSolverMovesIt = 0x800;
    return (channel & kStops) == kStops && (channel & kSolverMovesIt) == 0;
}
bool built_by_the_export(std::span<const u8> file, u64 name) {
    if (file.size() < 44) return false;
    const Result<codecs::PhysicsResource> read = codecs::decode_physics_resource(file);
    if (!read.has_value() || read.value().bodies.empty()) return false;
    const std::vector<u8>& tail = read.value().bodies.front().tail;
    return tail.size() >= 8 && at<u64>(tail, 0) == built_body_symbol(name, 0);
}

// Whether a trigger zone that notices everything notices an object with this physics file: one of its bodies is marked for
// zones and doesn't shut out what has no group, as zones have none.
bool seen_by_zones(std::span<const u8> data) {
    constexpr u32 kMarked = 0x200000, kOnlyListedGroups = 0x80000000;
    if (data.size() < 44) return false;
    const Result<codecs::PhysicsResource> read = codecs::decode_physics_resource(data);
    return read.has_value() && std::ranges::any_of(read.value().bodies, [](const codecs::PhysicsBody& b) {
        return b.tail.size() >= 0x2C && (at<u32>(b.tail, 0x14) & kMarked) != 0 && (at<u32>(b.tail, 0x28) & kOnlyListedGroups) == 0;
    });
}

// Shots meet a fixed body in the level's raycast tree, a movable one by its filter.
bool shots_pass(const codecs::BodyFilter& f) {
    if ((f.flags & codecs::kChannelBitStatic) != 0) return !codecs::custom_collision_spec(f).raycast;
    const bool only_listed = (f.exclusion & codecs::kExclusionWhitelist) != 0;
    return (f.flags & codecs::kChannelBitQueryVisible) == 0 || only_listed != ((f.exclusion & codecs::kTypeBullet) != 0);
}

// The corners of a body at its place in its file.
std::vector<Vec3> points_of(const codecs::PhysicsBody& b) {
    std::vector<Vec3>           out;
    const codecs::PhysicsArray* points = array_at(b, 0);
    if (points == nullptr || b.tail.size() < 840) return out;
    const Quat turn = at<Quat>(b.tail, 800);
    const Vec3 move = at<Vec3>(b.tail, 816);
    Vec3       scale = at<Vec3>(b.tail, 828);
    const auto usable = [](f32 s) { return std::isfinite(s) && s != 0; };
    if (!usable(scale.x) || !usable(scale.y) || !usable(scale.z)) scale = {1, 1, 1};
    for (u64 i = 0; i < points->count; ++i) {
        const Vec3 v = at<Vec3>(points->bytes, i * 12);
        const Vec3 r = rotated(turn, {v.x * scale.x, v.y * scale.y, v.z * scale.z});
        out.push_back({move.x + r.x, move.y + r.y, move.z + r.z});
    }
    return out;
}

// The solid bodies of a physics file, each at its place in it; nullopt when it's damaged. The level's own file is in the
// level's space, an object's in the space of the object.
// A body the map maker placed is judged by its whole filter: it is in as soon as it stops the disc, though a server then stops
// shots there too (`shots_stop_here` says so). The game's own bodies go by their flags alone, as in the server's own arena.
enum class MadeBy { Level, Export, Game };
std::optional<std::vector<sm::Body>> solid_bodies(std::span<const u8> data, bool (*is_wall)(u32 channel), MadeBy made_by = MadeBy::Game, bool* shots_stop_here = nullptr) {
    std::vector<sm::Body> out;
    if (data.size() < 44) return out;
    Result<codecs::PhysicsResource> read = codecs::decode_physics_resource(data);
    if (!read.has_value()) return std::nullopt;
    for (const codecs::PhysicsBody& b : read.value().bodies) {
        const codecs::PhysicsArray* faces = array_at(b, 16);
        if (array_at(b, 0) == nullptr || faces == nullptr || faces->count == 0 || b.tail.size() < 840) continue;
        sm::Body body;
        if (made_by == MadeBy::Export || (made_by == MadeBy::Level && generated_level_body(read.value(), b))) {
            const bool stops_disc = codecs::collision_matrix(codecs::custom_collision_spec(b.filter())).disc;
            if (!stops_disc && !is_wall(b.channel())) continue;
            body.objects_pass = !stops_disc;
            if (stops_disc && shots_stop_here != nullptr && shots_pass(b.filter())) *shots_stop_here = true;
        } else if (!is_wall(b.channel())) {
            continue;
        }
        body.vertices = points_of(b);
        for (u64 i = 0; i < faces->count; ++i)
            for (std::size_t k = 0; k < 3; ++k) {
                const u32 index = at<u32>(faces->bytes, i * 52 + 4 * k);
                if (index >= body.vertices.size()) return std::nullopt;
                body.triangles.push_back(index);
            }
        out.push_back(std::move(body));
    }
    return out;
}

// At most 64 points with the same convex shape, or nearly: each next one is the point that stands out furthest from those
// before it. A server turns the object around its origin and needs that inside.
std::vector<Vec3> hull_of(std::vector<Vec3> points) {
    constexpr std::size_t kMost = 64, kDirections = 4096;
    constexpr f32         kClose = 0.0005f;
    if (points.empty()) return {};
    struct Side { Vec3 out; std::size_t furthest; f32 reach, reached; };
    const auto along = [](const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; };
    const auto look_around = [&] {
        std::vector<Side> sides;
        const auto look = [&](const Vec3& out) {
            const auto far = std::ranges::max_element(points, {}, [&](const Vec3& p) { return along(p, out); });
            sides.push_back({out, static_cast<std::size_t>(far - points.begin()), along(*far, out), -1e6f});
        };
        for (const f32 s : {1.f, -1.f}) look({s, 0, 0}), look({0, s, 0}), look({0, 0, s});
        for (std::size_t i = 0; i < kDirections; ++i) {   // spread evenly over a ball
            const f32 y = 1 - (2 * static_cast<f32>(i) + 1) / kDirections, r = std::sqrt(1 - y * y), turn = 2.3999632f * static_cast<f32>(i);
            look({r * std::cos(turn), y, r * std::sin(turn)});
        }
        return sides;
    };
    std::vector<Side> sides = look_around();
    if (std::ranges::any_of(sides, [](const Side& s) { return s.reach < 0; })) {
        points.push_back({0, 0, 0});
        sides = look_around();
    }
    std::vector<Vec3> hull;
    while (hull.size() < kMost) {
        const Side next = *std::ranges::max_element(sides, {}, [](const Side& s) { return s.reach - s.reached; });
        if (next.reach - next.reached < kClose) break;
        hull.push_back(points[next.furthest]);
        for (Side& s : sides) s.reached = std::max(s.reached, along(hull.back(), s.out));
    }
    return hull;
}

class Reader {
public:
    Reader(const ServerMapRequest& request, ServerMapSource& out) : in_(request), out_(out), map_(out.map) {}

    Status run() {
        std::vector<std::vector<u64>> nodes;
        std::vector<SourceLevel> wanted = in_.levels;
        for (const std::string& name : in_.loads)
            if (name != "r14_glb_global_mp" && std::ranges::find(wanted, name, &SourceLevel::name) == wanted.end())
                wanted.push_back({"level_" + std::to_string(wanted.size()), name});
        levels_wanted_ = std::move(wanted);
        for (const SourceLevel& l : levels_wanted_) {
            Result<Built> built = open_level(l, in_.file);
            if (!built.has_value()) return failed(built);
            levels_.push_back(std::make_unique<Built>(std::move(built.value())));
            Result<sm::Level> ids = id_list(*levels_.back(), &nodes.emplace_back());
            if (!ids.has_value()) return failed(ids);
            map_.levels.push_back(std::move(ids.value()));
        }
        for (const SourceLevel& l : in_.quest_levels) {
            Result<Built> built = open_level(l, in_.quest_file);
            if (!built.has_value()) return failed(built);
            Result<sm::Level> ids = id_list(built.value());
            if (!ids.has_value()) return failed(ids);
            if (Status s = say_what_they_are(built.value(), ids.value()); !s.ok()) return s;
            map_.quest.push_back(std::move(ids.value()));
            const auto pc = std::ranges::find(map_.levels, l.id, &sm::Level::id);
            if (pc == map_.levels.end()) return Status(refused("The Quest map has the level " + l.name + ", which the PC map lacks."));
            if (Status s = say_what_they_are(*levels_[static_cast<std::size_t>(pc - map_.levels.begin())], *pc); !s.ok()) return s;
        }
        std::vector<sm::Level> stock;
        for (const sm::stock::IdRow& r : sm::stock::ids()) {
            if (r.map != in_.stock) continue;
            if (stock.empty() || stock.back().id != r.id) stock.push_back({std::string(r.id), std::string(r.level), {}, {}});
            std::vector<sm::Object>& objects = stock.back().objects;
            if (!objects.empty() && objects.back().name == r.name) {
                ++objects.back().count;
                objects.back().handles.push_back(r.handle);
            } else objects.push_back({r.name, 1, {r.handle}});
        }
        if (Status s = sm::number_handles(map_.levels, stock); !s.ok()) return s;
        name_objects(nodes);
        map_.levels.push_back({"players", "r14_glb_global_mp", "r14_glb_global_mp", {}});
        for (const auto step : {&Reader::variable_tables, &Reader::stock_rows, &Reader::discs_and_loose, &Reader::goals, &Reader::zones, &Reader::player_zones, &Reader::damageables, &Reader::objective, &Reader::bot_paths, &Reader::walls})
            if (Status s = (this->*step)(); !s.ok()) return s;
        return {};
    }

private:
    template <class T> static Status failed(const Result<T>& r) { return Status(std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end())); }

    void name_objects(const std::vector<std::vector<u64>>& nodes) {
        for (std::size_t l = 0; l < nodes.size(); ++l)
            for (std::size_t i = 0; i < nodes[l].size(); ++i) {
                const sm::Object& o = map_.levels[l].objects[i];
                for (u32 k = 0; k < o.count; ++k) {
                    sm::EntryRef ref{map_.levels[l].id, static_cast<u32>(i), {}};
                    if (o.count > 1) ref.instance = k;
                    const std::string name = handle_name(o.handles[k]);
                    map_.targets[name] = {ref};
                    if (k == 0) out_.target.try_emplace(nodes[l][i], name);
                }
                out_.objects.networked.insert(nodes[l][i]);
            }
        for (const auto& level : levels_)
            for (const codecs::ActorRow& r : level->actors.rows) {
                const u64 name = static_cast<u64>(r.name) != kNone ? static_cast<u64>(r.name) : static_cast<u64>(r.nodeid);
                char text[24];
                std::snprintf(text, sizeof text, "actor/%016llx", static_cast<unsigned long long>(name));
                const u64 parent = r.parent < level->actors.rows.size() ? static_cast<u64>(level->actors.rows[r.parent].nodeid) : 0;
                out_.placed.try_emplace(static_cast<u64>(r.nodeid), sm::Other{name, level->level->id, {r.pos, r.rot, r.scale, parent}});
                out_.target.try_emplace(static_cast<u64>(r.nodeid), level->level->id == "main" ? std::string(text) : text + ("/" + level->level->id));
            }
    }

    // A player's game waits for one list of shared variables per variable table of the level, an empty one too, and reads past
    // the end of its own when the server sends more.
    Status variable_tables() {
        for (const auto& level : levels_) {
            Result<Table> table = level->table("CR15NetVarCRWin10");
            if (!table.has_value()) return failed(table);
            const std::size_t n = table.value().records.size();
            if (level->level->id == "main") map_.streams.assign(n, {});
            else if (n != 0) map_.notes.push_back({"The level " + level->level->name + " has a variable table of its own. A server fills only those of the map itself, so players may wait for ever when it loads."});
        }
        return {};
    }

    Status stock_rows() {
        std::size_t gone = 0, homeless = 0;
        for (const sm::stock::VarRow& r : sm::stock::vars()) {
            if (r.map != in_.stock) continue;
            if (map_.streams.size() <= r.stream) {   // the maker took the variable table out
                ++homeless;
                continue;
            }
            sm::Var v;
            v.writer = r.core ? sm::Writer::Core : sm::Writer::None;
            v.raw = r.raw;
            v.label = r.label;
            if (r.handle == 0) v.key = r.name;
            else {
                v.target = handle_name(r.handle);
                v.var = r.name;
                if (!map_.targets.contains(v.target)) {   // the maker took the object out
                    ++gone;
                    continue;
                }
                if (r.name == kNextGun) {
                    const sm::EntryRef& ref = map_.targets[v.target].front();
                    map_.stations.push_back({v.target, "gear", {key_of(ref, r.handle, kGunTaken), key_of(ref, r.handle, kNextGun)}});
                }
            }
            row_[v.target.empty() ? v.key : key_of(map_.targets[v.target].front(), r.handle, r.name)] = {r.stream, map_.streams[r.stream].size()};
            map_.streams[r.stream].push_back(std::move(v));
        }
        for (const sm::stock::ReflexRow& r : sm::stock::reflexes()) {
            if (r.map != in_.stock) continue;
            sm::Reflex x;
            x.symbol = r.symbol;
            x.module = r.module;
            if (r.symbol == 0 && r.module == 0) x.track_point = r.at;
            else x.target = r.at == 0x0FFF ? "global" : handle_name(r.at);
            const std::string owner = handle_name(r.handle);
            if ((!x.track_point && x.target != "global" && !map_.targets.contains(x.target)) || (r.handle != 0 && !map_.targets.contains(owner))) continue;
            x.key = r.handle == 0 ? r.name : key_of(map_.targets[owner].front(), r.handle, r.name);
            x.raw = r.raw;
            if (written_by_map(x.key)) map_.reflexes.push_back(std::move(x));
        }
        if (gone != 0) map_.notes.push_back({std::to_string(gone) + " shared variables belong to objects this map no longer has; they are left out."});
        if (homeless != 0) map_.notes.push_back({std::to_string(homeless) + " shared variables of the game's map are left out, because this map lacks the object with their variable table. The game's own rules need them."});
        return {};
    }

    // An event or a breakable of the map writes this variable. False when it isn't shared.
    bool written_by_map(u64 key) {
        const auto it = row_.find(key);
        if (it == row_.end()) return false;
        map_.streams[it->second.first][it->second.second].writer = sm::Writer::Mode;
        return true;
    }

    u64 key_of(const sm::EntryRef& ref, u16 handle, u64 variable) const {
        const auto level = std::ranges::find(map_.levels, ref.level, &sm::Level::id);
        return sm::instanced_key(hash_of(level->name), handle, variable);
    }

    // The discs of a level. Grenades fly like one; only a disc scores as well. A combat map has only their pattern, which is pooled.
    static Status discs_in(const Built& level, std::unordered_set<u64>& discs) {
        Result<Table> flying = level.table("CR15FrisbeeCRWin10"), flags = level.table("CR15FlagCRWin10");
        if (!flying.has_value()) return failed(flying);
        if (!flags.has_value()) return failed(flags);
        std::unordered_set<u64> scoring;
        for (const ComponentRecord& r : flying.value().records) discs.insert(static_cast<u64>(r.owner));
        for (const ComponentRecord& r : flags.value().records)
            if (discs.contains(static_cast<u64>(r.owner))) scoring.insert(static_cast<u64>(r.owner));
        if (!scoring.empty()) discs = std::move(scoring);
        return {};
    }

    static std::optional<u32> home_after(CsNameHash s, const ComponentRecord& hold) {
        constexpr f32 kUsual = 300, kDay = 86'400;
        if ((field<u32>(s, hold, "component_flags", model::physics::kResetOnIdle) & model::physics::kResetOnIdle) == 0) return 0;
        const f32 seconds = field<f32>(s, hold, "resetonidletime", kUsual);
        if (seconds == kUsual || !std::isfinite(seconds)) return std::nullopt;
        return std::max(1u, static_cast<u32>(std::lround(std::clamp(seconds, 0.f, kDay) * 1000)));   // 0 would mean never
    }

    Status discs_and_loose() {
        // The match's disc lies in the room with the goals: the lobby has another one lying about.
        const Built* with_goals = nullptr;
        for (const auto& level : levels_) {
            Result<Table> goals = level->table("CR15FlagBaseCRWin10");
            if (!goals.has_value()) return failed(goals);
            std::unordered_set<u64> discs;
            if (Status s = discs_in(*level, discs); !s.ok()) return s;
            const auto lies_there = [&](u64 id) {
                const codecs::ActorRow* row = level->actor(static_cast<Symbol64>(id));
                return row != nullptr && !is_pooled(*row);
            };
            if (with_goals == nullptr && !goals.value().records.empty() && std::ranges::any_of(discs, lies_there)) with_goals = &*level;
        }
        std::unordered_set<std::string> named;
        for (const auto& level : levels_) {
            std::unordered_set<u64> discs;
            if (Status s = discs_in(*level, discs); !s.ok()) return s;
            Result<Table> moving = level->table("CR15NetPhysicsCRWin10"), held = level->table("CR15NetTouchInteractCRWin10");
            if (!moving.has_value()) return failed(moving);
            if (!held.has_value()) return failed(held);
            std::unordered_map<u64, const ComponentRecord*> hold;
            // Touch messages count the touchable objects the same way, so one object can have two numbers.
            std::unordered_map<u64, u32> touch;
            u32 next_touch = 0;
            for (const ComponentRecord& r : held.value().records) {
                const u64 id = static_cast<u64>(r.owner);
                hold.emplace(id, &r);
                touch.emplace(id, next_touch);
                const codecs::ActorRow* row = level->actor(static_cast<Symbol64>(id));
                next_touch += row != nullptr && is_pooled(*row) ? kTemplateSlots : 1;
            }
            const auto other_number = [&](u64 id, u32 entry) -> std::optional<u32> {
                const auto t = touch.find(id);
                return t != touch.end() && t->second != entry ? std::optional(t->second) : std::nullopt;
            };
            const bool   has_the_disc = with_goals == nullptr || with_goals == &*level;
            Result<Table> solid = level->table("CPhysicsCRWin10");
            if (!solid.has_value()) return failed(solid);
            for (const ComponentRecord& r : solid.value().records) out_.objects.solid.insert(static_cast<u64>(r.owner));
            for (const ComponentRecord& r : moving.value().records)
                if (const codecs::ActorRow* row = level->actor(static_cast<Symbol64>(static_cast<u64>(r.owner))); row != nullptr && !is_pooled(*row)) handled_.insert(static_cast<u64>(r.owner));
            // The object message counts a level's moving objects in this table's order (the recorded lobby: 18 and 9 objects).
            u32 next = 0;
            for (const ComponentRecord& r : moving.value().records) {
                const u64               id = static_cast<u64>(r.owner);
                const codecs::ActorRow* row = level->actor(static_cast<Symbol64>(id));
                const u32               n = next;
                const bool              pooled = row != nullptr && is_pooled(*row);
                next += pooled ? kTemplateSlots : 1;
                if (row == nullptr || pooled) continue;
                if (has_the_disc && discs.contains(id) && !map_.disc) {
                    out_.disc_at = row->pos;
                    out_.disc_target = out_.target.at(id);
                    named.insert(out_.disc_target);
                    map_.disc = sm::EntryRef{level->level->id, n, {}};
                    map_.disc_touch_entry = other_number(id, n);
                    map_.disc_name = static_cast<u64>(row->name) != kNone ? static_cast<u64>(row->name) : id;
                    if (const auto t = out_.target.find(id); t != out_.target.end()) alias("disc_fx", t->second);
                    continue;
                }
                std::string name = out_.target.at(id);
                if (!named.insert(name).second) name.clear();   // a server refuses a name that two objects have
                map_.loose.push_back({"loose_" + std::to_string(map_.loose.size()), level->level->id, n, row->pos, row->rot, {}, id, std::move(name), discs.contains(id)});
                map_.loose.back().touch_entry = other_number(id, n);
                if (const auto h = hold.find(id); h != hold.end()) map_.loose.back().home_after_ms = home_after(held.value().system, *h->second);
            }
        }
        for (const sm::stock::ReturnRow& r : sm::stock::returns()) {
            if (r.map != in_.stock) continue;
            for (sm::Loose& l : map_.loose)
                if (l.level == r.id && l.target == handle_name(r.handle)) l.server_after_ms = r.after_ms;
        }
        return {};
    }

    // The zones each at its own place and with its own number, unless one centre and a list of distances say the same. A server
    // counts everything beyond a list as the next zone; the game gives a throw from outside every zone the first zone's points.
    static void add_zones(CsNameHash s, const ComponentRecord& r, sm::Goal& g) {
        constexpr f32 kWholeArena = 250;
        std::vector<sm::GoalZone> zones;
        for (u32 n = 0; n < 3; ++n) {
            const std::string zone = "scorezone" + std::to_string(n);
            if (const f32 m = field<f32>(s, r, zone + ".radius"); std::isfinite(m) && m > 0) zones.push_back({n, field<Vec3>(s, r, zone + ".centre"), m});
        }
        if (zones.empty()) return;
        bool plain = zones.back().radius >= kWholeArena;
        for (std::size_t i = 0; i < zones.size() && plain; ++i) {
            const bool rises = i == 0 || zones[i].radius > zones[i - 1].radius;
            plain = zones[i].n == i && rises && (zones[i].radius >= kWholeArena || distance(zones[i].centre, g.zone_centre) < 0.001f);
        }
        if (plain) return;
        g.zone_centre = zones.front().centre;
        g.zones = std::move(zones);
    }

    Status goals() {
        for (const auto& level : levels_) {
            Result<Table> table = level->table("CR15FlagBaseCRWin10");
            if (!table.has_value()) return failed(table);
            const CsNameHash s = table.value().system;
            for (const ComponentRecord& r : table.value().records) {
                sm::Goal g;
                g.box = {field<Vec3>(s, r, "goalbox.pos"), field<Quat>(s, r, "goalbox.rot", {0, 0, 0, 1}), field<Vec3>(s, r, "goalbox.half")};
                const u32 team = field<u32>(s, r, "teamid", 2);
                g.defended_by = team == 0 ? "blue" : team == 1 ? "orange" : "none";
                g.id = "goal_" + std::to_string(map_.goals.size());
                if (const auto it = out_.target.find(static_cast<u64>(r.owner)); it != out_.target.end()) g.target = it->second;
                if (g.box.half.x <= 0 || g.box.half.y <= 0 || g.box.half.z <= 0) {
                    map_.notes.push_back({"A goal has no box, so a server can't see a disc in it.", static_cast<u64>(r.owner)});
                    continue;
                }
                g.zone_centre = field<Vec3>(s, r, "scorezone0.centre", g.box.centre);
                for (const char* radius : {"scorezone0.radius", "scorezone1.radius"})
                    if (const f32 m = field<f32>(s, r, radius); m > 0 && m < 250 && (g.zones_from_m.empty() || m > g.zones_from_m.back())) g.zones_from_m.push_back(m);
                add_zones(s, r, g);
                map_.goals.push_back(std::move(g));
            }
        }
        return {};
    }

    static constexpr std::string_view kKillZone = "CR15KillVolCRWin10";

    Status zones() {
        // Checkpoints and kill zones send what an ordinary zone sends.
        for (const auto& level : levels_)
            for (const std::string_view type : {std::string_view("CEventCRWin10"), std::string_view("CCheckpointCRWin10"), kKillZone})
                if (Status s = zones_of(*level, type); !s.ok()) return s;
        return {};
    }

    Status zones_of(const Built& level, std::string_view type) {
        Result<Table> table = level.table(type);
        if (!table.has_value()) return failed(table);
        const CsNameHash s = table.value().system;
        for (const ComponentRecord& r : table.value().records) {
            const u64 owner = static_cast<u64>(r.owner);
            const u64 enter = static_cast<u64>(field<Symbol64>(s, r, "enterevent", Symbol64{kNone}));
            const u64 leave = static_cast<u64>(field<Symbol64>(s, r, "exitevent", Symbol64{kNone}));
            model::ComponentInstance c;
            c.system = s;
            c.fields = r.fields;
            const u32   flags = field<u32>(s, r, "component_flags");
            const bool  discs = (flags & kNoticesAll) != 0, players = discs || (flags & (kNoticesPlayers | kNoticesOther)) != 0;
            std::size_t shapes = 0;
            for (const char* kind : {"boxes", "spheres"}) {
                Result<model::NestedTable> rows = model::read_nested(c, kind);
                if (!rows.has_value()) continue;
                for (const model::NestedRow& row : rows.value().rows) {
                    sm::Zone z;
                    z.at.sphere = kind[0] == 's';
                    for (const auto& [name, v] : row.leaves) {
                        if (const Vec3* p = std::get_if<Vec3>(&v.v)) (name == "HalfSize" ? z.at.box.half : z.at.box.centre) = *p;
                        else if (const Quat* q = std::get_if<Quat>(&v.v)) z.at.box.rotation = *q;
                        else if (const f32* f = std::get_if<f32>(&v.v); f != nullptr && z.at.sphere) z.at.radius = *f;
                    }
                    if (z.at.sphere ? z.at.radius <= 0 : z.at.box.half.x <= 0 || z.at.box.half.y <= 0 || z.at.box.half.z <= 0) continue;
                    z.id = "zone_" + std::to_string(map_.zones.size());
                    z.target = out_.target[owner];
                    z.enter = enter;
                    z.leave = leave;
                    z.component = static_cast<u64>(r.instance_name);
                    z.on = (flags & kStartsDisabled) == 0;
                    z.players = players;
                    z.discs = discs;
                    map_.zones.push_back(std::move(z));
                    ++shapes;
                }
            }
            if (enter == kNone && leave == kNone && shapes == 0) continue;
            if (shapes == 0) map_.notes.push_back({"A trigger zone has a shape a server can't use; it won't notice players there.", owner});
            else if (!players) map_.notes.push_back({"A trigger zone's component flags name nobody it notices, so it sends no event, in the game or on a server.", owner});
            out_.objects.zones.insert(owner);
            if (type == kKillZone) map_.notes.push_back({"This kill zone knocks out nobody in an online match: the game does that only offline. A script on a server can: let it wait for the zone's enter event and set the player's health to 0.", owner});
        }
        return {};
    }

    // Zones that say which player came, like the lobby's brawler room. The editor has no layout for their table.
    Status player_zones() {
        constexpr std::size_t kHeader = 56, kRow = 88;
        for (const auto& level : levels_) {
            const std::vector<u8> rows = level->bytes("CR15NetRemoteVolumeQueryCRWin10");
            for (std::size_t row = kHeader; row + kRow <= rows.size(); row += kRow) {
                const u64  owner = at<u64>(rows, row + 8);
                const auto keep = [&](bool sphere, const Vec3& centre) {
                    sm::Zone z;
                    z.at.sphere = sphere;
                    z.at.box = {centre, at<Quat>(rows, row + 60), at<Vec3>(rows, row + 76)};
                    z.at.radius = at<f32>(rows, row + 44);
                    z.id = "zone_" + std::to_string(map_.zones.size());
                    z.target = out_.target[owner];
                    z.enter = kPlayerEntered;
                    z.leave = kPlayerLeft;
                    z.component = at<u64>(rows, row);
                    map_.zones.push_back(std::move(z));
                    out_.objects.zones.insert(owner);
                };
                const Vec3 half = at<Vec3>(rows, row + 76);
                if (at<f32>(rows, row + 44) > 0) keep(true, at<Vec3>(rows, row + 32));
                if (half.x > 0 && half.y > 0 && half.z > 0) keep(false, at<Vec3>(rows, row + 48));
            }
        }
        return {};
    }

    Status damageables() {
        for (const auto& level : levels_) {
            Result<Table> table = level->table("CR15NetDamageableCRWin10");
            if (!table.has_value()) return failed(table);
            const CsNameHash s = table.value().system;
            u32 slot = 0;
            for (const ComponentRecord& r : table.value().records) {
                const u64               id = static_cast<u64>(r.owner);
                const codecs::ActorRow* row = level->actor(static_cast<Symbol64>(id));
                const u32               mine = slot;
                if (row != nullptr && !is_pooled(*row)) handled_.insert(id);
                const bool              pooled = row != nullptr && is_pooled(*row);
                slot += pooled ? kTemplateSlots : 1;
                const auto target = out_.target.find(id);
                if (row == nullptr || pooled || !out_.objects.networked.contains(id) || target == out_.target.end()) continue;
                sm::Breakable b;
                b.id = "breakable_" + std::to_string(map_.breakables.size());
                b.slot = mine;
                b.target = target->second;
                b.level = level->level->id;
                b.object = id;
                b.health = field<f32>(s, r, "maxhealth");
                if (field<f32>(s, r, "fullregenduration") == 0) b.back_after_ms = 0;
                b.box = {row->pos, row->rot, {}};   // its size comes with object_walls
                const u16 handle = static_cast<u16>(std::strtoul(b.target.c_str() + 7, nullptr, 16));
                b.key = key_of(map_.targets[b.target].front(), handle, kBarrierActive);
                if (!written_by_map(b.key)) {
                    const bool stock = std::ranges::any_of(sm::stock::ids(), [&](const sm::stock::IdRow& i) { return i.map == in_.stock && i.handle == handle; });
                    if (stock) b.key = 0;   // the game's own map shares no such variable for it
                    else if (map_.streams.empty()) {
                        b.key = 0;
                        map_.notes.push_back({"Players won't see this object break or come back: the map has no object with a variable table.", id});
                    } else map_.streams.front().push_back({0, sm::VarType::Bool, sm::Writer::Mode, {}, 1, false, b.target, kBarrierActive, "barrier_active"});
                }
                map_.breakables.push_back(std::move(b));
            }
        }
        return {};
    }

    // The capture point's shapes and the payload's track.
    Status objective() {
        const Built&  level = *levels_.front();
        Result<Table> capture = level.table("CR15NetCaptureVolumeCRWin10"), points = level.table("CR15TrackPointCRWin10");
        if (!capture.has_value()) return failed(capture);
        if (!points.has_value()) return failed(points);
        for (const ComponentRecord& r : capture.value().records) {
            const std::vector<u8>             data = level.bytes("CGameLevelResourceWin10");
            Result<codecs::GameLevelResource> shapes = codecs::decode_game_level_resource(data);
            model::ComponentInstance          c;
            c.system = capture.value().system;
            c.fields = r.fields;
            Result<model::NestedTable> refs = model::read_nested(c, "shapes");
            if (!shapes.has_value() || !refs.has_value()) return Status(refused("The capture point's area can't be read."));
            for (const model::NestedRow& row : refs.value().rows) {
                for (const auto& [name, v] : row.leaves) {
                    const Symbol64* key = std::get_if<Symbol64>(&v.v);
                    if (key == nullptr) continue;
                    for (const std::size_t kind : {std::size_t{2}, std::size_t{3}}) {
                        const codecs::GameLevelShapeArray& all = shapes.value().shape_arrays[kind];
                        const auto hit = std::ranges::find(all.map0, static_cast<u64>(*key), &codecs::GameLevelShapeRow::key);
                        if (hit == all.map0.end()) continue;
                        sm::Shape s;
                        s.sphere = kind == 2;
                        const std::size_t offset = hit->index * (s.sphere ? 16 : 40);
                        if (offset + (s.sphere ? 16 : 40) > all.fixed_rows.size()) continue;
                        s.box.centre = at<Vec3>(all.fixed_rows, offset);
                        if (s.sphere) s.radius = at<f32>(all.fixed_rows, offset + 12);
                        else {
                            s.box.rotation = at<Quat>(all.fixed_rows, offset + 12);
                            s.box.half = at<Vec3>(all.fixed_rows, offset + 28);
                        }
                        map_.capture.push_back(s);
                    }
                }
            }
            if (const auto t = out_.target.find(static_cast<u64>(r.owner)); t != out_.target.end()) alias("capture", t->second);
        }
        Result<Table> payload = level.table("CR15NetPayloadCRWin10");
        if (!payload.has_value()) return failed(payload);
        if (payload.value().records.empty() || points.value().records.size() < 2) return {};
        const CsNameHash s = points.value().system;
        std::unordered_map<u64, const ComponentRecord*> by_owner;
        std::unordered_set<u64>                         linked;
        for (const ComponentRecord& r : points.value().records) {
            by_owner[static_cast<u64>(r.owner)] = &r;
            linked.insert(static_cast<u64>(field<Symbol64>(s, r, "nexttrack.nodeid", Symbol64{kNone})));
        }
        const auto first = std::ranges::find_if(points.value().records, [&](const ComponentRecord& r) { return !linked.contains(static_cast<u64>(r.owner)); });
        if (first == points.value().records.end()) return Status(refused("The payload's track runs in a circle."));
        sm::Track track;
        f32       metres = 0;
        for (const ComponentRecord* r = &*first; r != nullptr && track.points.size() < by_owner.size();) {
            const u64               id = static_cast<u64>(r->owner);
            const codecs::ActorRow* row = level.actor(static_cast<Symbol64>(id));
            const auto              name = out_.target.find(id);
            if (row == nullptr || name == out_.target.end() || !name->second.starts_with("object_")) return Status(refused("A point of the payload's track isn't a networked object."));
            if (!track.points.empty()) metres += distance(track.points.back().at, row->pos);
            const u32 flags = field<u32>(s, *r, "component_flags");
            track.points.push_back({static_cast<u32>(std::strtoul(name->second.c_str() + 7, nullptr, 16)), metres, row->pos,
                                    flags & 0x10 ? "end" : (flags & 0x60) == 0x60 ? "checkpoint" : flags & 0x20 ? "stop" : "",
                                    static_cast<u64>(field<Symbol64>(s, *r, "completionevent", Symbol64{kNone}))});
            const auto next = by_owner.find(static_cast<u64>(field<Symbol64>(s, *r, "nexttrack.nodeid", Symbol64{kNone})));
            r = next != by_owner.end() ? next->second : nullptr;
        }
        track.points.back().kind = "end";
        map_.track = std::move(track);
        for (const ComponentRecord& r : payload.value().records)
            if (const auto t = out_.target.find(static_cast<u64>(r.owner)); t != out_.target.end()) {
                alias("payload", t->second);
                pace(payload.value().system, r);
            }
        return {};
    }

    // What the cart's own row says, where it differs from the game's carts. Its speeds stay out: the game takes them from the match rules.
    void pace(CsNameHash s, const ComponentRecord& cart) {
        constexpr u32 kNeverBack = 0x10, kSlowBack = 0x20;
        const u32     flags = field<u32>(s, cart, "component_flags", kSlowBack);
        const f32     back = field<f32>(s, cart, "revmult", 1.f), per_defender = field<f32>(s, cart, "revmultperdef", 0.1f);
        const f32     slow = flags & kSlowBack ? field<f32>(s, cart, "slowrevscale", 0.2f) : 1.f;
        const auto    own = [](f32 value, f32 usual) { return value != usual ? std::optional(value) : std::nullopt; };
        sm::Track&    track = *map_.track;
        track.accel_mps2 = own(field<f32>(s, cart, "accmpss", 1.f), 1.f);
        track.back_after_s = own(field<f32>(s, cart, "revdelays", 6.f), 6.f);
        track.back_factor = own(flags & kNeverBack ? 0.f : back * slow, 0.2f);
        track.back_per_defender = own(back > 0 ? per_defender / back : 0.f, 0.1f);
    }

    void alias(const std::string& name, const std::string& target) {
        if (const auto it = map_.targets.find(target); it != map_.targets.end()) map_.targets[name] = it->second;
    }

    Status bot_paths() {
        for (const auto& level : levels_) {
            Result<Table> table = level->table("CR15NetAIWaypointCRWin10");
            if (!table.has_value()) return failed(table);
            out_.bot_paths |= !table.value().records.empty();
        }
        return {};
    }

    Status walls() {
        for (const auto& level : levels_) {
            std::optional<std::vector<sm::Body>> bodies = solid_bodies(level->bytes("CPhysicsResourceWin10"), is_level_wall, MadeBy::Level, &out_.shots_stop_at_barriers);
            if (!bodies) return Status(refused("The walls of " + level->level->name + " can't be read."));
            for (sm::Body& b : *bodies) map_.collision.push_back(std::move(b));
            if (Status s = object_walls(*level); !s.ok()) return s;
            if (Status s = motions(*level); !s.ok()) return s;
        }
        return {};
    }

    // How a moving-platform part goes, read the same way from both kinds of it.
    struct PlatformKind {
        std::string_view type, speed;
        bool             with_parent;   // its way goes along with what the object hangs on; the other kind's stays in the level
    };
    static constexpr PlatformKind kPlatformKinds[] = {{"CPlatformCRWin10", "init.speed", true}, {"CR15PlatformCRWin10", "update.speed", false}};

    // Only what a server can follow: straight ways, and turning on the spot.
    static std::optional<sm::Motion> motion_of(const PlatformKind& kind, CsNameHash system, const ComponentRecord& r, const Vec3& stands_at) {
        constexpr f32 kShortestWay = 0.001f, kBarelyMoves = 1e-6f;
        const auto    number = [&](std::string_view name) { return field<f32>(system, r, name, NAN); };
        const auto    whole = [&](std::string_view name) { return field<u32>(system, r, name, ~0u); };
        // One kind of part writes these as a number, the other as a name.
        const auto choice = [&](std::string_view name, std::initializer_list<std::string_view> names) {
            if (kind.with_parent) return static_cast<std::size_t>(whole(name));
            const u64 chosen = static_cast<u64>(field<Symbol64>(system, r, name, Symbol64{kNone}));
            return static_cast<std::size_t>(std::ranges::find(names, chosen, [](std::string_view n) { return hash_of(n); }) - names.begin());
        };
        const auto small = [](const Vec3& v, f32 most) { return std::abs(v.x) <= most && std::abs(v.y) <= most && std::abs(v.z) <= most; };

        static constexpr const char* kRepeats[] = {"back_and_forth", "again", "once"};
        const std::size_t            cycle = choice("update.cyclemode", {"Bounce", "loop", "One Way"});
        const bool                   straight = choice("update.pathtype", {"point"}) == 0;
        const bool                   backwards = choice("init.initialdirection", {"Forwards"}) != 0;
        const Vec3                   begin = field<Vec3>(system, r, "update.beginpoint", {NAN, NAN, NAN});
        const Vec3                   end = field<Vec3>(system, r, "update.endpoint", {NAN, NAN, NAN});
        const f32                    begins_at = number("init.initialpercent");
        if (cycle > 2 || !straight || whole("update.useoutput") != 0 || !small(begin, 10'000) || !small(end, 10'000) || !(begins_at >= 0 && begins_at <= 1)) return {};

        sm::Motion m;
        m.part = static_cast<u64>(r.instance_name);
        m.speed = number(kind.speed);
        m.repeat = kRepeats[cycle];
        m.wait = number("update.delaystart");
        m.spin = {number("update.rotationx"), number("update.rotationy"), number("update.rotationz")};
        m.on = (whole("component_flags") & kStartsDisabled) == 0;
        m.with_parent = kind.with_parent;
        if (!(m.wait >= 0 && m.wait <= 86'400) || !small(m.spin, 36'000)) return {};

        if (distance(begin, end) == 0) {
            const bool there_at_once = m.repeat == "once" && begins_at == (backwards ? 0.f : 1.f);
            if (there_at_once || (m.spin.x == 0 && m.spin.y == 0 && m.spin.z == 0)) return {};
            // A server that doesn't know `turns_only` goes this way, too slowly for anyone to see, and turns the object too.
            m.turns_only = true;
            m.repeat = "once";
            m.wait = 0;
            m.speed = kBarelyMoves;
            m.from = stands_at;
            m.to = {stands_at.x, stands_at.y + 1, stands_at.z};
            return m;
        }

        const Vec3 first{begin.x + (end.x - begin.x) * begins_at, begin.y + (end.y - begin.y) * begins_at, begin.z + (end.z - begin.z) * begins_at};
        if (m.repeat == "once") {   // begins again where it began, so that point is as good as the start of the way
            m.from = first;
            m.to = backwards ? begin : end;
            m.stays_on = whole("update.disableonend") == 0;
            if (const u64 says = static_cast<u64>(field<Symbol64>(system, r, "update.onendevent", Symbol64{kNone})); says != 0) m.says = says;
        } else {
            if (backwards) return {};
            m.from = begin;
            m.to = end;
            m.begins_at = begins_at;
        }
        if (!(m.speed > 0 && m.speed <= 10'000) || distance(m.from, m.to) < kShortestWay) return {};
        return m;
    }

    Status motions(const Built& level) {
        for (const PlatformKind& kind : kPlatformKinds) {
            Result<Table> rows = level.table(kind.type);
            if (!rows.has_value()) return failed(rows);
            for (const ComponentRecord& r : rows.value().records) {
                const codecs::ActorRow* row = level.actor(static_cast<Symbol64>(static_cast<u64>(r.owner)));
                if (row == nullptr) continue;
                std::optional<sm::Motion> m = motion_of(kind, rows.value().system, r, row->pos);
                ObjectMotions&            of = out_.motions[static_cast<u64>(r.owner)];
                if (!m || of.rows.size() == 64 || std::ranges::find(of.rows, m->part, &sm::Motion::part) != of.rows.end()) {
                    of.left_out = true;
                    of.on |= (field<u32>(rows.value().system, r, "component_flags") & kStartsDisabled) == 0;
                    continue;
                }
                of.on |= m->on;
                of.rows.push_back(std::move(*m));
            }
        }
        return {};
    }

    // The box around its collision, turned with the object.
    void size_breakable(sm::Breakable& b, const Built& level, const std::vector<u64>& files) {
        constexpr f32 kThinnest = 0.005f;
        const Vec3    scale = level.actor(static_cast<Symbol64>(b.object))->scale;
        Vec3          low{INFINITY, INFINITY, INFINITY}, high{-INFINITY, -INFINITY, -INFINITY};
        for (const u64 name : files)
            for (const sm::Body& body : solid_bodies((*level.file)(hash_of("CPhysicsResourceWin10"), name), is_any_body).value_or(std::vector<sm::Body>{}))
                for (const Vec3& v : body.vertices) {
                    const Vec3 p{v.x * scale.x, v.y * scale.y, v.z * scale.z};
                    low = {std::min(low.x, p.x), std::min(low.y, p.y), std::min(low.z, p.z)};
                    high = {std::max(high.x, p.x), std::max(high.y, p.y), std::max(high.z, p.z)};
                }
        if (!(low.x <= high.x)) {
            const auto size = [](f32 usual, f32 by) { return std::max(usual * std::abs(by), kThinnest); };
            b.box.half = {size(1.5f, scale.x), size(1.f, scale.y), size(0.15f, scale.z)};   // a barrier of the game
            map_.notes.push_back({"The editor can't tell the shape of this breakable object. A server takes it for a wall 3 metres wide and 2 metres high, times its scale, so shots may miss it there or hit beside it.", b.object});
            return;
        }
        const Vec3 middle = rotated(b.box.rotation, {(low.x + high.x) / 2, (low.y + high.y) / 2, (low.z + high.z) / 2});
        b.box.centre = {b.box.centre.x + middle.x, b.box.centre.y + middle.y, b.box.centre.z + middle.z};
        b.box.half = {std::max((high.x - low.x) / 2, kThinnest), std::max((high.y - low.y) / 2, kThinnest), std::max((high.z - low.z) / 2, kThinnest)};
    }

    Status object_walls(const Built& level) {
        Result<Table> solid = level.table("CPhysicsCRWin10"), models = level.table("CInstanceModelCRWin10");
        if (!solid.has_value()) return failed(solid);
        if (!models.has_value()) return failed(models);
        std::unordered_multimap<u64, u64> model;   // object -> what it draws
        for (const ComponentRecord& r : models.value().records)
            model.emplace(static_cast<u64>(r.owner), static_cast<u64>(field<Symbol64>(models.value().system, r, "asset", Symbol64{kNone})));
        std::unordered_map<u64, ObjectWalls> handled;
        std::unordered_set<u64>              own_shape;   // it has the collision of the model it shows
        for (const ComponentRecord& r : solid.value().records) {
            const u64    owner = static_cast<u64>(r.owner);
            const u32    flags = field<u32>(solid.value().system, r, "component_flags");
            const u64    asset = static_cast<u64>(field<Symbol64>(solid.value().system, r, "assetname", Symbol64{kNone}));
            ObjectWalls& walls = handled_.contains(owner) ? handled[owner] : out_.walls[owner];
            if ((flags & model::physics::kUseInstanceModel) == 0) {
                if (asset != kNone && asset != 0) walls.files.push_back(asset);
                else own_shape.insert(owner);
            } else {
                const auto [from, to] = model.equal_range(owner);
                for (auto it = from; it != to; ++it) walls.files.push_back(instance_body_name(it->second));
            }
            walls.on = walls.on && (flags & kStartsDisabled) == 0;
            out_.bodies[owner] = walls.files;
        }
        for (sm::Loose& l : map_.loose) {
            if (l.level != level.level->id) continue;
            const Vec3        scale = level.actor(static_cast<Symbol64>(l.object))->scale;
            std::vector<Vec3> points;
            for (const u64 name : handled[l.object].files) {
                const std::vector<u8> file = (*level.file)(hash_of("CPhysicsResourceWin10"), name);
                l.seen_by_zones = l.seen_by_zones || seen_by_zones(file);
                for (const sm::Body& b : solid_bodies(file, is_any_body).value_or(std::vector<sm::Body>{}))
                    for (const Vec3& v : b.vertices) points.push_back({v.x * scale.x, v.y * scale.y, v.z * scale.z});
            }
            l.hull = hull_of(std::move(points));
            if (l.hull.empty() && !l.disc) map_.notes.push_back({"The editor can't tell the shape of this loose object. On a server it stays where a player lets go of it.", l.object});
        }
        const bool    breaks = std::ranges::find(map_.breakables, level.level->id, &sm::Breakable::level) != map_.breakables.end();
        Result<Table> shown = level.table("CModelCRWin10");   // its collision has the model's name
        if (breaks && !shown.has_value()) return failed(shown);
        if (shown.has_value())
            for (const ComponentRecord& r : shown.value().records) {
                const u64 owner = static_cast<u64>(r.owner);
                if (own_shape.contains(owner)) out_.bodies[owner].push_back(static_cast<u64>(field<Symbol64>(shown.value().system, r, "init.modelasset", Symbol64{kNone})));
            }
        if (breaks) {
            for (const u64 owner : own_shape) handled[owner].files = out_.bodies[owner];
            for (sm::Breakable& b : map_.breakables)
                if (b.level == level.level->id) size_breakable(b, level, handled[b.object].files);
        }
        Result<Table> fixed = level.table("CStaticInstanceModelCRWin10");
        if (!fixed.has_value()) return failed(fixed);
        for (const ComponentRecord& r : fixed.value().records) out_.fixed.insert(static_cast<u64>(r.owner));
        for (const codecs::ActorRow& row : level.actors.rows)
            if (is_pooled(row)) out_.patterns.insert(static_cast<u64>(row.nodeid));
        return {};
    }

    const ServerMapRequest&             in_;
    ServerMapSource&                    out_;
    sm::ServerMap&                      map_;
    std::vector<SourceLevel>            levels_wanted_;
    std::vector<std::unique_ptr<Built>> levels_;
    std::unordered_set<u64>             handled_;   // carried, thrown or broken: a server knows these in its own way
    std::unordered_map<u64, std::pair<std::size_t, std::size_t>> row_;   // key -> stream, place in it
};

}  // namespace

Result<ServerMapSource> server_map_source(const ServerMapRequest& request) {
    ServerMapSource out;
    out.map.name = request.name;
    out.map.title = request.title;
    out.map.author = request.author;
    out.map.version = request.version;
    out.map.made_with = request.made_with;
    if (Status s = Reader(request, out).run(); !s.ok()) return std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end());
    return out;
}

void add_gun_stations(ServerMapSource& source, std::span<const ScriptedObject> scripted) {
    constexpr u64  kGunStation = 0x31791321CEB2B274ull;
    constexpr u64  kHolstered = 0x3F800000;   // 1.0: the gun is there, as on the game's own maps
    sm::ServerMap& map = source.map;
    if (map.streams.empty()) return;
    std::set<std::string> known;
    for (const sm::Station& s : map.stations) known.insert(s.target);
    for (const ScriptedObject& s : scripted) {
        const auto name = source.target.find(s.object);
        if (s.script != kGunStation || name == source.target.end()) continue;
        const auto networked = map.targets.find(name->second);
        if (networked == map.targets.end() || !known.insert(name->second).second) continue;
        const sm::EntryRef& ref = networked->second.front();
        const auto          level = std::ranges::find(map.levels, ref.level, &sm::Level::id);
        const u16           handle = level->objects[ref.entry].handles[ref.instance.value_or(0)];
        sm::Station         station{name->second, "gear", {}};
        for (const auto& [variable, label] : {std::pair(kGunTaken, "retracted_target"), std::pair(kNextGun, "holstered_next_target")}) {
            station.keys.push_back(sm::instanced_key(hash_of(level->name), handle, variable));
            sm::Var v;
            v.raw = kHolstered;
            v.target = name->second;
            v.var = variable;
            v.label = label;
            map.streams.front().push_back(std::move(v));
        }
        map.stations.push_back(std::move(station));
    }
}

std::vector<std::string_view> name_for_rules(ServerMapSource& source, std::string_view flow, std::span<const ScriptedObject> scripted) {
    constexpr u64 kPrivateRules = 0xFC4CBAAE440E658Cull, kMatchState = 0xD15781BBAA4A767Full;
    // Without a script: known by its component, so server_map_source has named it.
    struct Row { std::string_view flow, name; u64 script; };
    static constexpr Row kRows[] = {
        {"arena", "match", kArenaRules},           {"arena", "rules_panel", kPrivateRules},       {"arena", "disc_fx", 0},
        {"combat_capture", "match", kCombatRules}, {"combat_capture", "game_state", kMatchState}, {"combat_capture", "gear", kCombatSpawnerScript}, {"combat_capture", "capture", 0},
        {"combat_payload", "match", kCombatRules}, {"combat_payload", "game_state", kMatchState}, {"combat_payload", "gear", kCombatSpawnerScript}, {"combat_payload", "payload", 0}};
    auto&                         targets = source.map.targets;
    std::vector<std::string_view> lacks;
    for (const Row& r : kRows) {
        if (r.flow != flow) continue;
        std::vector<sm::EntryRef> refs;
        std::set<std::string>     seen;
        for (const ScriptedObject& s : scripted) {
            if (r.script == 0 || s.script != r.script) continue;
            const auto object = source.target.find(s.object);
            if (object == source.target.end() || !seen.insert(object->second).second) continue;
            if (const auto networked = targets.find(object->second); networked != targets.end()) refs.push_back(networked->second.front());
        }
        std::ranges::sort(refs, {}, [](const sm::EntryRef& e) { return std::tuple(e.level != "main", e.level, e.entry); });
        if (r.name != "gear" && refs.size() > 1) refs.resize(1);
        if (!refs.empty()) targets[std::string(r.name)] = std::move(refs);
        const bool optional = r.name == "gear" || r.name == "game_state";
        // A server refuses its own rules without a table for the clock and the score, an area to capture or a way for the payload.
        const bool usable = r.name == "match"     ? !source.map.streams.empty()
                            : r.name == "capture" ? !source.map.capture.empty()
                            : r.name == "payload" ? source.map.track && source.map.track->points.back().m > 0
                                                  : true;
        if (!optional && !(usable && targets.contains(std::string(r.name)))) lacks.push_back(r.name);
    }
    if (flow == "arena" && lacks.empty()) {   // the server's arena rules write all of these, and refuse a file without one
        std::unordered_set<u64> shared;
        for (const std::vector<sm::Var>& stream : source.map.streams)
            for (const sm::Var& v : stream) shared.insert(v.key);
        if (std::ranges::any_of(sm::stock::vars(), [&](const sm::stock::VarRow& v) { return v.map == "mpl_arena_a" && !shared.contains(v.name); })) lacks.push_back("arena_values");
    }
    return lacks;
}

namespace {
// The names, symbols and objects in a program's JSON: every hash that follows `before`.
std::vector<u64> hashes_in(std::string_view json, std::string_view before = "\"") {
    std::vector<u64> out;
    for (std::size_t i = 0; (i = json.find(before, i)) != std::string_view::npos;) {
        i += before.size();
        const char* const from = json.data() + i;
        const char* const to = from + std::min<std::size_t>(16, json.size() - i);
        u64 hash{};
        if (const auto [end, error] = std::from_chars(from, to, hash, 16); error == std::errc{} && end == from + 16) out.push_back(hash);
    }
    return out;
}

void sort_others(sm::ServerMap& map) {
    std::ranges::sort(map.others, {}, [](const sm::Other& o) { return std::pair(o.level != "main", o.name); });
}

// Gives the networked objects their places, and lists what else the scripts can ask about: the objects they stand on and
// name, and all that these hang on.
void add_places(ServerMapSource& source, std::span<const ServerScriptOnObject> scripts) {
    std::vector<u64>        open;
    std::unordered_set<u64> networked, listed, names;
    const auto              want = [&](u64 node) {
        const auto it = source.placed.find(node);
        if (it == source.placed.end()) return u64{0};
        if (!networked.contains(node) && listed.insert(node).second) open.push_back(node);
        return it->second.name;
    };
    for (const sm::Level& l : source.map.levels)
        for (const sm::Object& o : l.objects) networked.insert(o.own_name), names.insert(o.name);
    for (sm::Level& l : source.map.levels)
        for (sm::Object& o : l.objects)
            if (const auto it = source.placed.find(o.own_name); it != source.placed.end()) {
                o.place = it->second.place;
                o.place->parent = want(o.place->parent);
            }
    if (source.map.disc_name != 0)
        for (const auto& [node, object] : source.placed)
            if (object.name == source.map.disc_name) want(node);
    std::unordered_set<const script::ServerProgram*> read;
    for (const ServerScriptOnObject& s : scripts) {
        want(s.object);
        for (const auto& [name, value] : s.set)
            for (const u64 hash : hashes_in(value)) want(hash);
        if (s.half == nullptr || !read.insert(s.half).second) continue;
        for (const u64 hash : hashes_in(s.half->json)) want(hash);
    }
    while (!open.empty()) {
        sm::Other other = source.placed.at(open.back());
        open.pop_back();
        other.place.parent = want(other.place.parent);
        if (names.insert(other.name).second) source.map.others.push_back(std::move(other));   // two objects may share a name
    }
    sort_others(source.map);
}
}  // namespace

namespace {
// A zone stays when a script waits for its events, or names its object: "how many players are in it" needs no event.
void keep_wanted_zones(ServerMapSource& source, std::span<const ServerScriptOnObject> scripts, const script::ServerContext& heard) {
    std::set<std::string>                            named;
    std::unordered_set<const script::ServerProgram*> read;
    const auto                                       name = [&](u64 node) {
        if (const auto it = source.target.find(node); it != source.target.end()) named.insert(it->second);
    };
    for (const ServerScriptOnObject& s : scripts) {
        if (heard.watched_own.contains(s.script)) name(s.object);
        for (const auto& [variable, value] : s.set) std::ranges::for_each(hashes_in(value), name);
        if (s.half != nullptr && read.insert(s.half).second) std::ranges::for_each(hashes_in(s.half->json), name);
    }
    std::set<std::string> unheard;
    std::erase_if(source.map.zones, [&](const sm::Zone& z) {
        const bool wanted = heard.events.contains(z.enter) || heard.events.contains(z.leave) || named.contains(z.target);
        if (!wanted) unheard.insert(z.target);
        return !wanted;
    });
    for (const u64 node : source.objects.zones) {
        const auto it = source.target.find(node);
        if (it != source.target.end() && unheard.contains(it->second)) source.map.notes.push_back({std::string(kUnheardZone), node});
    }
}

// The game finds an object by its node id and by the second name some have, like the arena's disc. The file only has the name.
void name_objects_as_the_file(std::string& json, const ServerMapSource& source) {
    for (const std::string_view before : {"{\"a\":\"", "{\"s\":\""})
        for (std::size_t i = 0; (i = json.find(before, i)) != std::string::npos;) {
            i += before.size();
            const std::vector<u64> node = hashes_in(std::string_view(json).substr(i - 1, 17));
            const auto             object = node.empty() ? source.placed.end() : source.placed.find(node.front());
            if (object != source.placed.end() && object->second.name != object->first) json.replace(i, 16, std::format("{:016x}", object->second.name));
        }
}
}  // namespace

void add_scripts(ServerMapSource& source, std::span<const ServerScriptOnObject> scripts, const script::ServerContext& heard) {
    sm::ServerMap& map = source.map;
    add_places(source, scripts);
    const auto     target_of = [&](u64 node) {
        const auto it = source.target.find(node);
        return it != source.target.end() ? it->second : std::string{};
    };
    keep_wanted_zones(source, scripts, heard);

    std::map<std::pair<std::string, u64>, sm::Var*> rows;   // owner ("" for none), variable
    const auto index = [&] {
        rows.clear();
        for (std::vector<sm::Var>& stream : map.streams)
            for (sm::Var& v : stream) rows[{v.target, v.target.empty() ? v.key : v.var}] = &v;
    };
    index();
    for (const ServerScriptOnObject& s : scripts) {
        const std::string own = target_of(s.object);
        if (own.empty() || s.half == nullptr) continue;
        map.run.push_back({s.program, s.script, own, {}, s.set});
        map.run.back().component = s.component;
        for (const script::SharedVar& v : s.half->shared) {
            std::string owner;
            if (v.instanced) {
                if (v.component != 0 && v.component != sm::kScriptComponent) {
                    map.notes.push_back({"A script shares a variable of another part of an object. A server can't name it yet, so players don't get it.", s.object, s.script});
                    continue;
                }
                if (!v.object) {
                    map.notes.push_back({"A script picks the object whose shared variable it uses while it runs. A server sends such a variable only if another script names it.", s.object, s.script});
                    continue;
                }
                owner = *v.object == 0 ? own : target_of(*v.object);
                if (!owner.starts_with("object_")) {
                    map.notes.push_back({"A script shares a variable of an object without a network id. Other players won't see it change.", *v.object == 0 ? s.object : *v.object, s.script});
                    continue;
                }
            }
            const sm::VarType type = v.kind == script::VarKind::Int    ? sm::VarType::Int
                                     : v.kind == script::VarKind::Real ? sm::VarType::Real
                                     : v.kind == script::VarKind::Bool || v.kind == script::VarKind::Flag ? sm::VarType::Bool
                                                                       : sm::VarType::Hash;
            if (const auto it = rows.find({owner, v.name}); it != rows.end()) {
                it->second->type = type;
                if (v.written && it->second->writer == sm::Writer::None) it->second->writer = sm::Writer::Mode;
                continue;
            }
            if (map.streams.empty()) {
                map.notes.push_back({"A script shares a variable with all players, but the map has no object with a variable table, so they won't get it.", s.object, s.script});
                continue;
            }
            sm::Var fresh;
            fresh.type = type;
            fresh.writer = v.written ? sm::Writer::Mode : sm::Writer::None;
            fresh.target = owner;
            if (v.component == 0 && v.object == 0) fresh.component = s.component;
            (owner.empty() ? fresh.key : fresh.var) = v.name;
            map.streams.front().push_back(std::move(fresh));
            index();
        }
    }
    for (sm::Program& p : map.programs) name_objects_as_the_file(p.json, source);
    for (sm::Run& r : map.run)
        for (auto& [variable, value] : r.set) name_objects_as_the_file(value, source);
}

namespace {
// One component table of a level of the map.
Result<Table> table_of(const sm::Level& level, const LevelFile& file, std::string_view type) {
    const SourceLevel at{level.id, level.name};
    Built             built;
    built.level = &at;
    built.file = &file;
    return built.table(type);
}

// Calls `each` with every row of this type that belongs to an object standing in the map, not to a pattern for copies.
void each_standing(const ServerMapSource& source, const LevelFile& file, std::string_view type, const std::function<void(CsNameHash system, const ComponentRecord&)>& each) {
    for (const sm::Level& level : source.map.levels) {
        const Result<Table> table = table_of(level, file, type);
        if (!table.has_value()) continue;
        for (const ComponentRecord& r : table.value().records)
            if (const u64 node = static_cast<u64>(r.owner); source.placed.contains(node) && !source.patterns.contains(node)) each(table.value().system, r);
    }
}

// The node id of an object a script asks about, 0 when it can't be told or isn't in the levels.
u64 object_meant(const ServerMapSource& source, const ServerScriptOnObject& s, const script::AskedObject& asked) {
    u64 object = asked.object;
    for (const auto& [name, value] : s.set)
        if (const std::vector<u64> given = hashes_in(value); name == asked.variable && !given.empty()) object = given.front();
    if ((object == 0 && asked.variable.empty()) || object == hash_of("Self")) object = s.object;
    if (source.placed.contains(object)) return object;
    const auto named = std::ranges::find(source.placed, object, [](const auto& p) { return p.second.name; });
    return named != source.placed.end() ? named->first : 0;
}

// A step that changes what passes through an object.
bool changes_bodies(const script::AskedValue& asked) {
    return asked.value->step == "R15NetChangePhysBodyTypeNode" || asked.value->step == "R15PhysicsEnableExclusionMaskNode";
}

// Lists where `node` and all it hangs on stand. False when an object listed already has the same name.
bool list_place(ServerMapSource& source, u64 node) {
    sm::ServerMap& map = source.map;
    for (auto it = source.placed.find(node); it != source.placed.end(); it = source.placed.find(it->second.place.parent)) {
        const bool networked = std::ranges::any_of(map.levels, [&](const sm::Level& l) { return std::ranges::find(l.objects, it->first, &sm::Object::own_name) != l.objects.end(); });
        if (networked) return true;   // add_places has listed it and all it hangs on
        sm::Other  other = it->second;
        const auto parent = source.placed.find(other.place.parent);
        other.place.parent = parent != source.placed.end() ? parent->second.name : 0;
        const auto known = std::ranges::find(map.others, other.name, &sm::Other::name);
        if (known == map.others.end()) map.others.push_back(std::move(other));
        else if (known->level != other.level || distance(known->place.position, other.place.position) > 0.001f) return false;
    }
    return true;
}
}  // namespace

void add_object_walls(ServerMapSource& source, std::span<const ServerScriptOnObject> scripts, const std::map<u64, u32>& by_maker, const LevelFile& file) {
    sm::ServerMap&                                   map = source.map;
    std::map<u64, u32>                               uses;
    std::set<u64>                                    touched, copied, may_stay_shut;
    std::unordered_set<const script::ServerProgram*> told;
    for (const ServerScriptOnObject& s : scripts) {
        if (s.half == nullptr) continue;
        const auto    run = std::ranges::find(map.run, s.program, &sm::Run::program);
        std::set<u64> here = s.half->switched;
        if (s.half->switches_own) here.insert(s.object);
        for (const auto& [object, use] : s.half->walls) {
            uses[object != 0 ? object : s.object] |= use;
            here.insert(object != 0 ? object : s.object);
        }
        for (const auto& [asked, use] : s.half->held)
            if (const u64 object = object_meant(source, s, asked); object != 0) uses[object] |= use, here.insert(object);
        for (const script::AskedValue& asked : s.half->asked_values) {
            const u64 object = asked.of && changes_bodies(asked) ? object_meant(source, s, *asked.of) : 0;
            if (object != 0) uses[object] |= script::kSwitchesWalls, here.insert(object);
        }
        if (std::ranges::any_of(s.half->needs, [](const std::string& step) { return step.starts_with("R15NetPooledActorCreateNode"); })) {
            std::vector<u64> named = hashes_in(s.half->json);
            for (const auto& [name, value] : s.set) std::ranges::copy(hashes_in(value), std::back_inserter(named));
            for (const u64 hash : named)
                if (source.patterns.contains(hash)) copied.insert(hash), here.insert(hash);
        }
        if (run != map.run.end() && run->optional) may_stay_shut.insert(here.begin(), here.end());
        touched.merge(here);
        if (s.half->switches_any && told.insert(s.half).second)
            map.notes.push_back({"A script picks the object it opens or moves while it runs. If that object is solid and no other script names it, shots go through it on a server.", 0, s.script});
    }

    // A turret doesn't see through walls, but through its own.
    if (!scripts.empty())
        each_standing(source, file, "CR15NetAutoTargetCRWin10", [&](CsNameHash, const ComponentRecord& r) {
            uses[static_cast<u64>(r.owner)] |= script::kSwitchesWalls;
            touched.insert(static_cast<u64>(r.owner));
        });

    // A server moves an object along these ways when a script switches them on.
    bool too_many = false;
    for (const auto& [object, motions] : source.motions) {
        const auto placed = source.placed.find(object);
        if ((!touched.contains(object) && !motions.on) || source.patterns.contains(object) || placed == source.placed.end()) continue;
        if (motions.left_out)
            map.notes.push_back({"This object moves along a curve or in another way a server can't follow. On a server it doesn't go that way, and neither does its wall.", object});
        if (motions.rows.empty()) continue;
        uses[object] |= script::kMovesWalls;
        if (map.motions.size() + motions.rows.size() > 1024) {
            too_many = true;
            continue;
        }
        if (!list_place(source, object)) continue;
        for (const sm::Motion& m : motions.rows) {
            sm::Motion& written = map.motions.emplace_back(m);
            written.target = source.target.at(object);
            written.with_parent = m.with_parent && placed->second.place.parent != 0;
        }
    }
    if (too_many) map.notes.push_back({"The map has more than 1024 ways along which objects move. On a server some of them stay where they stand at the start."});

    // What hangs on an object moves with it.
    const auto makers_use = [&](u64 node) {
        const auto of = [&](u64 object) { const auto it = by_maker.find(object); return it == by_maker.end() ? 0u : it->second; };
        u32 use = of(node);
        int depth = 0;
        for (auto at = source.placed.find(node); at != source.placed.end() && depth < 64; at = source.placed.find(at->second.place.parent), ++depth)
            use |= of(at->second.place.parent) & (script::kMovesWalls | script::kAnimatesObject);
        return use;
    };
    for (const u64 node : source.fixed)
        if (makers_use(node) != 0)
            map.notes.push_back({std::string(kFixedWallOnServer), node});

    bool listed = !map.motions.empty();
    for (const auto& [node, walls] : source.walls) {
        const auto placed = source.placed.find(node);
        if (placed == source.placed.end()) continue;
        u32  use = 0;
        u64  pattern = 0;
        bool is_touched = false, shut = false;
        int  depth = 0;
        for (auto up = placed; up != source.placed.end() && depth < 64; up = source.placed.find(up->second.place.parent), ++depth) {
            const bool own = up == placed;
            const auto it = uses.find(up->first);
            const u32  its = it == uses.end() ? 0 : own ? it->second : it->second & script::kMovesWalls;
            use |= its;
            if (copied.contains(up->first)) pattern = up->first;
            if (its == 0 && !(own && touched.contains(node)) && pattern != up->first) continue;
            is_touched = true;
            shut |= may_stay_shut.contains(up->first);
        }
        const u32  makers = makers_use(node);
        const bool only_animated = (makers & script::kAnimatesObject) != 0 && (use & script::kSwitchesWalls) == 0;
        const bool not_on_server = !is_touched && (makers & ~script::kAnimatesObject) != 0;
        if (!is_touched && !only_animated && !not_on_server) continue;
        const bool in_a_pattern = pattern == 0 && source.patterns.contains(node);
        if (in_a_pattern) continue;
        if (walls.files.empty()) {
            map.notes.push_back({"A script creates, opens or moves this object, and the shape of its collision isn't in the map. If it's solid in the game, shots go through it on a server.", node});
            continue;
        }

        sm::Body wall;
        wall.object = node;
        const sm::Place& at = placed->second.place;
        for (const u64 name : walls.files) {
            const std::vector<u8> shape = file(hash_of("CPhysicsResourceWin10"), name);
            const bool built = built_by_the_export(shape, name);
            const std::optional<std::vector<sm::Body>> bodies = solid_bodies(shape, built ? is_movable_wall : is_object_wall, built ? MadeBy::Export : MadeBy::Game, &source.shots_stop_at_barriers);
            if (!bodies) {
                map.notes.push_back({"The collision of this object can't be read. Shots go through it on a server.", node});
                continue;
            }
            for (const sm::Body& b : *bodies) {
                const u32 first = static_cast<u32>(wall.vertices.size());
                wall.objects_pass = b.objects_pass && (first == 0 || wall.objects_pass);
                for (const Vec3& v : b.vertices) {
                    const Vec3 r = rotated(at.rotation, {v.x * at.scale.x, v.y * at.scale.y, v.z * at.scale.z});
                    wall.vertices.push_back({at.position.x + r.x, at.position.y + r.y, at.position.z + r.z});
                }
                for (const u32 i : b.triangles) wall.triangles.push_back(first + i);
            }
        }
        if (wall.triangles.empty()) continue;   // nothing that stops a shot in the players' games either
        const bool moves = pattern != 0 || (use & (script::kSwitchesWalls | script::kMovesWalls)) != 0;
        const u64  owner = pattern != 0 ? pattern : node;
        if (only_animated) {
            map.notes.push_back({"An animation moves this solid object. A server can't follow that, so its wall isn't in the server file: shots go through it there.", node});
            continue;
        }
        if (not_on_server || shut || (moves && !list_place(source, owner))) {
            map.notes.push_back({"This solid object, which scripts open or move, isn't in the server file. Shots go through it on a server.", node});
            continue;
        }
        if (moves) {
            wall.target = source.target.at(owner);
            wall.on = walls.on && pattern == 0;   // a pattern itself doesn't stand in the level
            listed = true;
        } else {
            if (!walls.on) continue;
            map.notes.push_back({"A script changes this solid object without switching or moving its collision. On a server its wall stays where it stands at the start.", node});
        }
        map.collision.push_back(std::move(wall));
    }
    if (listed) sort_others(map);
}

namespace {
using NamedComponents = std::vector<std::pair<u64, u64>>;   // a component's name, its object

// The rows of any component table, also of the types no codec reads: each begins with these two numbers. How long the header
// before them is depends on the type, so they are where every row names an object of the map. nullopt: not found.
std::optional<NamedComponents> named_components(std::span<const u8> file, const std::map<u64, sm::Other>& objects) {
    constexpr std::size_t kHeader = 56;
    if (file.empty()) return NamedComponents{};
    if (file.size() < kHeader) return std::nullopt;
    const u64 size = at<u64>(file, 8), room = at<u64>(file, 40), count = at<u64>(file, 48);
    if (count == 0) return NamedComponents{};
    if (count > room || size > file.size() || size % room != 0 || size / room < 16) return std::nullopt;
    for (std::size_t first = kHeader; first + size <= file.size(); first += 8) {
        NamedComponents out;
        for (std::size_t row = first; out.size() < count && objects.contains(at<u64>(file, row + 8)); row += size / room) out.emplace_back(at<u64>(file, row), at<u64>(file, row + 8));
        if (out.size() == count) return out;
    }
    return std::nullopt;
}

// The settings page a networked object begins with (CR15NetUISettingsCR); empty: none.
std::string settings_page_of(const Built& level, u64 object) {
    const Result<Table> pages = level.table("CR15NetUISettingsCRWin10");
    if (!pages.has_value()) return {};
    const auto page = std::ranges::find(pages.value().records, object, [](const ComponentRecord& r) { return static_cast<u64>(r.owner); });
    if (page == pages.value().records.end()) return {};
    model::ComponentInstance c;
    c.system = pages.value().system;
    c.fields = page->fields;
    const Result<model::NestedTable> letters = model::read_nested(c, "filename");
    std::string                      name;
    if (letters.has_value())
        for (const model::NestedRow& row : letters.value().rows)
            if (const u32* letter = row.leaves.empty() ? nullptr : std::get_if<u32>(&row.leaves.front().second.v); letter != nullptr && *letter != 0) name += static_cast<char>(*letter);
    return name;
}

// What a variable of this kind begins with, from its row on a settings page; empty: the page doesn't say.
std::string start_on_page(const mcp::Json& page, u64 variable, script::VarKind kind) {
    for (const mcp::Json& group : page["pages"].items())
        for (const mcp::Json& row : group["rows"].items()) {
            if (hash_of(row["path"].as_string()) != variable) continue;
            const mcp::Json& value = row[row["value"].is_null() ? "idx" : "value"];   // of a choice the game keeps the place in its list
            if (kind == script::VarKind::Flag) return value.is_bool() ? "{\"b\":" + value.dump() + "}" : "";
            if (kind != script::VarKind::Int && kind != script::VarKind::Real) return {};
            const std::optional<mcp::Json> number = value.is_string() ? mcp::Json::parse(value.as_string()) : value;   // the game writes some as "0"
            if (!number || !number->is_number() || (kind == script::VarKind::Int && number->as_number() != std::trunc(number->as_number()))) return {};
            return (kind == script::VarKind::Int ? "{\"i\":" : "{\"r\":") + number->dump() + "}";
        }
    return {};
}

// A list's first values as the format writes them; nothing when the type isn't one of the game's.
std::optional<std::vector<std::string>> list_start(const model::ComponentInstance& list, u64 type, const ServerMapSource& source) {
    static constexpr std::pair<const char*, const char*> kTables[] = {{"FLAG", "flags"}, {"INT", "ints"}, {"REAL", "reals"}, {"SYMBOL", "symbols"},
                                                                      {"ACTOR", "actorlist"}, {"REAL2", "real2s"}, {"REAL3", "real3s"}};
    const auto table = std::ranges::find(kTables, type, [](const auto& t) { return hash_of(t.first); });
    if (table == std::end(kTables)) return std::nullopt;
    const std::string_view           kind = table->first;
    const Result<model::NestedTable> values = model::read_nested(list, table->second);
    if (!values.has_value()) return std::nullopt;
    const auto real = [](f32 v) { return mcp::Json(static_cast<double>(v)).dump(); };
    std::vector<std::string> out;
    for (const model::NestedRow& row : values.value().rows) {
        std::string numbers;
        for (const auto& [name, v] : row.leaves) {
            if (const u64* whole = std::get_if<u64>(&v.v)) {
                if (kind == "INT") out.push_back("{\"i\":" + std::to_string(static_cast<i32>(*whole)) + "}");
            } else if (const u32* flag = std::get_if<u32>(&v.v)) {
                if (kind == "FLAG") out.push_back(*flag != 0 ? "{\"b\":true}" : "{\"b\":false}");
            } else if (const Symbol64* s = std::get_if<Symbol64>(&v.v)) {
                const auto object = source.placed.find(static_cast<u64>(*s));
                const u64  actor = object != source.placed.end() ? object->second.name : static_cast<u64>(*s);
                out.push_back(kind == "ACTOR" ? std::format("{{\"a\":\"{:016x}\"}}", actor) : std::format("{{\"s\":\"{:016x}\"}}", static_cast<u64>(*s)));
            } else if (const f32* f = std::get_if<f32>(&v.v)) {
                if (kind == "REAL") out.push_back("{\"r\":" + real(*f) + "}");
                else numbers += (numbers.empty() ? "" : ",") + real(*f);
            } else if (const Vec3* p = std::get_if<Vec3>(&v.v)) {
                numbers = real(p->x) + "," + real(p->y) + "," + real(p->z);
            }
        }
        if (!numbers.empty()) out.push_back("{\"v\":[" + numbers + "]}");
    }
    return out;
}

// A row's bytes as the file has them: no such row has a gap between its fields.
std::vector<u8> bytes_of(const model::NestedRow& row) {
    std::vector<u8> out;
    for (const auto& [name, value] : row.leaves)
        std::visit([&](const auto& v) {
            if constexpr (std::is_trivially_copyable_v<std::decay_t<decltype(v)>> && sizeof v >= 4) {
                const auto* first = reinterpret_cast<const u8*>(&v);
                out.insert(out.end(), first, first + sizeof v);
            }
        }, value.v);
    return out;
}

// What a level writes on a blackboard. A row: its name, the value, and whether steps can change it.
sm::Blackboard blackboard_of(const model::ComponentInstance& c, u64 object, u64 component, const ServerMapSource& source) {
    struct Kind { const char *type, *table; std::size_t editable, numbers; };
    static constexpr Kind kKinds[] = {{"INT", "ints", 16, 0},     {"SYMBOL", "symbols", 16, 0}, {"FLAG", "flags", 12, 0},   {"REAL", "reals", 12, 0},        {"REAL2", "real2s", 16, 2},
                                      {"REAL3", "real3s", 20, 3}, {"REAL4", "real4s", 24, 4},   {"STRING", "strings", 72, 0}, {"ROTATION", "rotations", 24, 4}, {"ACTOR", "actors", 24, 0}};
    constexpr std::size_t kValue = 8, kLongestText = 63;
    const auto            real = [](f32 v) { return mcp::Json(static_cast<double>(v)).dump(); };
    sm::Blackboard        out{object, component, {}};
    for (const Kind& kind : kKinds) {
        const Result<model::NestedTable> table = model::read_nested(c, kind.table);
        if (!table.has_value()) continue;
        const std::string_view type = kind.type;
        for (const model::NestedRow& row : table.value().rows) {
            const std::vector<u8> bytes = bytes_of(row);
            if (bytes.size() < kind.editable + 4) continue;
            std::string start;
            if (type == "INT") start = std::format("{{\"i\":{}}}", static_cast<i32>(at<i64>(bytes, kValue)));
            else if (type == "SYMBOL") start = std::format("{{\"s\":\"{:016x}\"}}", at<u64>(bytes, kValue));
            else if (type == "FLAG") start = at<u32>(bytes, kValue) != 0 ? "{\"b\":true}" : "{\"b\":false}";
            else if (type == "REAL") start = std::isfinite(at<f32>(bytes, kValue)) ? "{\"r\":" + real(at<f32>(bytes, kValue)) + "}" : "";
            else if (type == "STRING") {
                const char* text = reinterpret_cast<const char*>(bytes.data()) + kValue;
                start = "{\"t\":" + mcp::Json(std::string(text, strnlen(text, kLongestText))).dump() + "}";
            } else if (type == "ACTOR") {
                const u64 node = at<u64>(bytes, kValue);
                const auto known = source.placed.find(node);
                start = std::format("{{\"a\":\"{:016x}\"}}", known != source.placed.end() ? known->second.name : node);
            } else {
                bool finite = true;
                for (std::size_t i = 0; i < kind.numbers; ++i) {
                    const f32 lane = at<f32>(bytes, kValue + 4 * i);
                    finite = finite && std::isfinite(lane);
                    start += (start.empty() ? "{\"v\":[" : ",") + real(lane);
                }
                start = finite ? start + "]}" : "";
            }
            if (!start.empty()) out.values.push_back({at<u64>(bytes, 0), hash_of(kind.type), std::move(start), at<u32>(bytes, kind.editable) == 0});
        }
    }
    return out;
}

// What a level puts into the lists and bit fields of its objects, if a script uses any. Every one of them: a script can pick the
// object while it runs.
void add_lists_and_bits(ServerMapSource& source, const ServerMapRequest& request, std::span<const ServerScriptOnObject> scripts) {
    const auto uses = [&](std::string_view step) {
        return std::ranges::any_of(scripts, [&](const ServerScriptOnObject& s) { return s.half != nullptr && s.half->json.find(step) != std::string::npos; });
    };
    const bool lists = uses("ListNode\"") || uses("\"List"), bits = uses("BitFieldSetBitNode\""), boards = uses("Blackboard");
    if (!lists && !bits && !boards) return;
    for (const sm::Level& level : source.map.levels) {
        const SourceLevel at{level.id, level.name};
        Built             built;
        built.level = &at;
        built.file = &request.file;
        const auto each = [&](const char* type, const auto& add) {
            const Result<Table> table = built.table(type);
            if (!table.has_value()) {
                source.map.notes.push_back({"The editor can't read what the scripts' lists, bit fields or blackboards of the level " + level.name + " begin with. A server doesn't know it either."});
                return;
            }
            for (const ComponentRecord& r : table.value().records) {
                const auto object = source.placed.find(static_cast<u64>(r.owner));
                if (object == source.placed.end()) continue;
                model::ComponentInstance c;
                c.system = table.value().system;
                c.fields = r.fields;
                add(object->second.name, static_cast<u64>(r.instance_name), r, c);
            }
        };
        if (lists)
            each("CListCRWin10", [&](u64 object, u64 name, const ComponentRecord& r, const model::ComponentInstance& c) {
                const u64 type = static_cast<u64>(field<Symbol64>(c.system, r, "listtype"));
                const u64 most = std::min<u64>(field<u64>(c.system, r, "maxsize"), 65535);
                if (std::optional<std::vector<std::string>> start = list_start(c, type, source)) source.map.lists.push_back({object, name, type, most, std::move(*start)});
                else source.map.notes.push_back({"The editor can't read a list of an object. A server doesn't know what it begins with.", object});
            });
        if (bits)
            each("CR15NetBitFieldCRWin10", [&](u64 object, u64 name, const ComponentRecord&, const model::ComponentInstance& c) {
                sm::BitField                     field{object, name, {}};
                const Result<model::NestedTable> names = model::read_nested(c, "names");
                if (names.has_value())
                    for (const model::NestedRow& row : names.value().rows)
                        if (const Symbol64* bit = row.leaves.empty() ? nullptr : std::get_if<Symbol64>(&row.leaves.front().second.v); bit != nullptr && field.names.size() < 32)
                            field.names.push_back(static_cast<u64>(*bit));
                source.map.bits.push_back(std::move(field));
            });
        if (boards)
            each("CBlackboardCRWin10", [&](u64 object, u64 name, const ComponentRecord&, const model::ComponentInstance& c) {
                if (sm::Blackboard board = blackboard_of(c, object, name, source); !board.values.empty()) source.map.blackboards.push_back(std::move(board));
            });
    }
}

// A field in the form of the server file, empty when the editor can't read it as `kind`.
std::string value_json(const model::ComponentInstance& c, const ComponentRecord& r, const script::ComponentValue& wanted) {
    constexpr std::size_t kLongest = 32;
    const auto number = [](f32 v) { return mcp::Json(static_cast<double>(v)).dump(); };
    if (wanted.kind == "s[]") {
        const Result<model::NestedTable> rows = model::read_nested(c, wanted.field);
        if (!rows.has_value() || rows.value().rows.size() > kLongest) return {};
        std::string out;
        for (const model::NestedRow& row : rows.value().rows) {
            const Symbol64* s = row.leaves.empty() ? nullptr : std::get_if<Symbol64>(&row.leaves.front().second.v);
            if (s == nullptr) return {};
            out += std::format("{}{{\"s\":\"{:016x}\"}}", out.empty() ? "" : ",", static_cast<u64>(*s));
        }
        return "[" + out + "]";
    }
    const std::optional<FieldId> id = codecs::record_field_id(c.system, wanted.field);
    const auto                   it = id ? std::ranges::find(r.fields, *id, [](const auto& f) { return f.first; }) : r.fields.end();
    if (it == r.fields.end()) return {};
    const auto& v = it->second.v;
    if (const u32* whole = std::get_if<u32>(&v); whole != nullptr && wanted.kind == "i") return std::format("{{\"i\":{}}}", static_cast<i32>(*whole));
    if (const f32* real = std::get_if<f32>(&v); real != nullptr && wanted.kind == "r" && std::isfinite(*real)) return "{\"r\":" + number(*real) + "}";
    if (const Symbol64* s = std::get_if<Symbol64>(&v); s != nullptr && wanted.kind == "s") return std::format("{{\"s\":\"{:016x}\"}}", static_cast<u64>(*s));
    if (const Vec3* p = std::get_if<Vec3>(&v); p != nullptr && wanted.kind == "v" && std::isfinite(p->x + p->y + p->z)) return "{\"v\":[" + number(p->x) + "," + number(p->y) + "," + number(p->z) + "]}";
    return {};
}

// ---- fields that aren't in a component's own record, or of a type no codec reads

constexpr std::string_view kBodyFields[] = {"bodyflags", "bodytype", "exclusionflags", "centerofmass", "boxlow", "boxhigh"};
bool is_body_field(std::string_view field) { return std::ranges::find(kBodyFields, field) != std::end(kBodyFields); }

// The size of a row in the PC levels' files. 0: a codec reads this type.
std::size_t plain_row_size(std::string_view type) {
    return type == "CR15PositionConstraintCR" ? 40 : type == "CR15LinearPositionConstraintCR" ? 136 : (type == "CR15SpawnPointCR" || type == "CActorAliasCR") ? 48 : 0;
}

std::optional<std::vector<std::span<const u8>>> plain_rows(std::span<const u8> file, std::size_t row) {
    constexpr std::size_t             kHeader = 56;
    std::vector<std::span<const u8>> out;
    if (file.empty()) return out;
    if (file.size() < kHeader) return std::nullopt;
    const u64 size = at<u64>(file, 8), room = at<u64>(file, 40), count = at<u64>(file, 48);
    if (count > room || room > file.size() / row || size != room * row || kHeader + size > file.size()) return std::nullopt;
    for (u64 i = 0; i < count; ++i) out.push_back(file.subspan(kHeader + i * row, row));
    return out;
}

std::string vector_json(const Vec3& v) {
    if (!std::isfinite(v.x + v.y + v.z)) return {};
    const auto number = [](f32 x) { return mcp::Json(static_cast<double>(x)).dump(); };
    return "{\"v\":[" + number(v.x) + "," + number(v.y) + "," + number(v.z) + "]}";
}
std::string whole_json(u32 v) { return std::format("{{\"i\":{}}}", static_cast<i32>(v)); }

constexpr int kDeepestChain = 64;
Vec3 out_of(const ServerMapSource& source, u64 space, Vec3 p) {
    int depth = 0;
    for (auto it = source.placed.find(space); it != source.placed.end() && depth < kDeepestChain; it = source.placed.find(it->second.place.parent), ++depth) {
        const sm::Place& at = it->second.place;
        const Vec3       r = rotated(at.rotation, {p.x * at.scale.x, p.y * at.scale.y, p.z * at.scale.z});
        p = {at.position.x + r.x, at.position.y + r.y, at.position.z + r.z};
    }
    return p;
}
Vec3 into(const ServerMapSource& source, u64 space, const Vec3& in_level, int depth = 0) {
    const auto it = source.placed.find(space);
    if (it == source.placed.end() || depth == kDeepestChain) return in_level;
    const sm::Place& at = it->second.place;
    const Vec3       p = into(source, at.parent, in_level, depth + 1);
    const Quat       back{-at.rotation.x, -at.rotation.y, -at.rotation.z, at.rotation.w};
    const Vec3       r = rotated(back, {p.x - at.position.x, p.y - at.position.y, p.z - at.position.z});
    return {r.x / at.scale.x, r.y / at.scale.y, r.z / at.scale.z};
}

// Empty: this component has none. nullopt: the editor can't tell.
using FieldText = std::optional<std::string>;

FieldText plain_field(const ServerMapSource& source, std::string_view type, u64 object, std::span<const u8> row, std::string_view field) {
    const bool flags = field == "component_flags";
    if (type == "CR15SpawnPointCR") {
        const u16 id = at<u16>(row, 40);
        return id == 0xFFFF ? std::string() : whole_json(flags ? at<u32>(row, 24) : id);
    }
    if (flags) return whole_json(at<u32>(row, 24));
    if (type == "CR15PositionConstraintCR") return std::string();   // its offset isn't in the level: game and server take the object's place

    enum Kind : u64 { Points, Transforms, WhileRunning };
    const u64 kind = at<u64>(row, 32);
    if (kind == WhileRunning) return std::string();
    if (kind > WhileRunning) return std::nullopt;
    if (field == "startprogress") {
        const f32 along = at<f32>(row, 112);
        return std::isfinite(along) ? FieldText("{\"r\":" + mcp::Json(static_cast<double>(along)).dump() + "}") : std::nullopt;
    }
    const bool start = field == "startposition";
    Vec3       point;
    if (kind == Points) {
        point = at<Vec3>(row, start ? 40 : 52);
    } else {
        const std::size_t transform = start ? 64 : 88;   // an object, a component of it
        const u64         part = at<u64>(row, transform + 16);
        const auto        there = source.placed.find(at<u64>(row, transform));
        if (there == source.placed.end() || (part != kNone && part != hash_of("ncaTransform"))) return std::nullopt;
        point = into(source, source.placed.at(object).place.parent, out_of(source, there->second.place.parent, there->second.place.position));
    }
    std::string json = vector_json(point);
    return json.empty() ? std::nullopt : FieldText(std::move(json));
}

// Of the first body of the object's collision, as the game asks for it. The middle and the box are in the object's own space, before its scale.
FieldText body_field(const std::optional<codecs::PhysicsBody>& body, std::string_view field, bool wall_in_file) {
    if (!body) return std::nullopt;
    if (field == "bodyflags") return whole_json(body->channel());
    if (field == "bodytype") return whole_json(body->body_type());
    if (field == "exclusionflags") return whole_json(body->exclusion());
    if (field != "centerofmass" && wall_in_file) return std::string();   // the server measures the wall
    const std::vector<Vec3> points = points_of(*body);
    if (points.empty()) return std::string();
    Vec3   low = points.front(), high = low;
    double x = 0, y = 0, z = 0;
    for (const Vec3& p : points) {
        low = {std::min(low.x, p.x), std::min(low.y, p.y), std::min(low.z, p.z)};
        high = {std::max(high.x, p.x), std::max(high.y, p.y), std::max(high.z, p.z)};
        x += p.x, y += p.y, z += p.z;
    }
    const auto n = static_cast<double>(points.size());
    const Vec3 middle{static_cast<f32>(x / n), static_cast<f32>(y / n), static_cast<f32>(z / n)};
    std::string json = vector_json(field == "boxlow" ? low : field == "boxhigh" ? high : middle);
    return json.empty() ? std::nullopt : FieldText(std::move(json));
}

// The mass the level gives a body. Empty: it has none, because nothing can push it.
FieldText own_mass(const codecs::PhysicsBody& body) {
    constexpr std::size_t kMass = 0x38;
    const f32             mass = body.tail.size() >= kMass + 4 ? at<f32>(body.tail, kMass) : 0;
    return std::isfinite(mass) && mass > 0 ? "{\"r\":" + mcp::Json(static_cast<double>(mass)).dump() + "}" : std::string();
}

// The first body of the first of these files that has one.
std::optional<codecs::PhysicsBody> first_body(const LevelFile& file, std::span<const u64> names) {
    for (const u64 name : names) {
        const std::vector<u8> data = file(hash_of("CPhysicsResourceWin10"), name);
        if (data.size() < 44) continue;
        Result<codecs::PhysicsResource> read = codecs::decode_physics_resource(data);
        if (read.has_value() && !read.value().bodies.empty()) return std::move(read.value().bodies.front());
    }
    return std::nullopt;
}

// Which fields of one type of component the scripts ask for, and a script that does.
struct WantedFields {
    using Fields = std::map<const script::ComponentValue*, u64>;
    std::map<u64, Fields> of;    // by the object's node id
    Fields                any;   // of an object picked while a script runs: every one can be it
};

// The disc and all other objects that fly about.
std::vector<u64> loose_bodies(const ServerMapSource& source) {
    std::vector<u64> out;
    for (const sm::Loose& l : source.map.loose) out.push_back(l.object);
    if (source.map.disc_name != 0)
        for (const auto& [node, object] : source.placed)
            if (object.name == source.map.disc_name) out.push_back(node);
    return out;
}

constexpr std::size_t kMostRows = 4096, kMostValues = 16384;   // of `scripts.values`, that a server takes

void add_values(ServerMapSource& source, const ServerMapRequest& request, const std::map<std::string_view, WantedFields>& wanted) {
    std::vector<sm::ComponentFields>&    out = source.map.values;
    std::size_t                          values = 0;
    for (const sm::ComponentFields& c : out) values += c.fields.size();
    std::set<std::tuple<u64, u64, u64>>  known;
    std::set<u64>                        walls, in_file;   // objects with a wall in the file, and those with any body there
    std::set<std::string_view>           solid;
    for (const sm::Body& b : source.map.collision) solid.insert(b.target);
    for (const auto& [node, target] : source.target)
        if (solid.contains(target)) walls.insert(node);
    in_file = walls;
    for (const u64 node : loose_bodies(source)) in_file.insert(node);
    for (const auto& [type, ask] : wanted) {
        const std::string                file = std::string(type) + "Win10";
        const auto                       keys = codecs::component_space_keys();
        const auto                       key = std::ranges::find(keys, file, &codecs::ComponentSpaceKey::type_name);
        const std::size_t                before = out.size(), values_before = values;
        std::map<std::string_view, std::pair<std::vector<u64>, u64>> unread;   // field -> its objects, a script
        const std::size_t                plain = plain_row_size(type);
        // `read` gives a field of the component that `node` has under `name`.
        const auto add_row = [&](u64 node, u64 name, const auto& read) {
            const auto object = source.placed.find(node);
            if (object == source.placed.end()) return;
            WantedFields::Fields fields = ask.any;
            // Picked while the script runs: only a body the server has can be meant.
            if (!in_file.contains(node)) std::erase_if(fields, [](const auto& f) { return is_body_field(f.first->field); });
            if (const auto own = ask.of.find(node); own != ask.of.end()) fields.insert(own->second.begin(), own->second.end());
            sm::ComponentFields                     row{object->second.name, key->key, name, {}};
            std::map<std::string_view, std::string> found;   // several steps ask for the same field
            for (const auto& [value, script] : fields) {
                if (found.contains(value->field)) continue;
                const FieldText json = read(*value);
                if (json) found[value->field] = *json;
                else unread[value->field].first.push_back(node), unread[value->field].second = script;
            }
            for (const auto& [field, json] : found)
                if (!json.empty()) row.fields.emplace_back(field, json);
            if (row.fields.empty()) return;
            if (plain != 0 && !list_place(source, node)) {
                source.map.notes.push_back({"A script uses a constraint or a spawn point of this object, and another object has the same name. A server can't tell where this one stands, so it leaves it out.", node});
                return;
            }
            if (!known.insert({row.object, row.type, row.name}).second) return;
            for (const auto& [field, json] : row.fields) values += 1 + static_cast<std::size_t>(std::ranges::count(json, ','));
            out.push_back(std::move(row));
        };
        const auto add_level = [&](const sm::Level& level) {
            const SourceLevel here{level.id, level.name};
            Built             built;
            built.level = &here;
            built.file = &request.file;
            if (plain != 0) {
                const std::vector<u8> bytes = built.bytes(file);
                const auto            rows = plain_rows(bytes, plain);
                if (!rows) return false;
                for (const std::span<const u8> r : *rows) {
                    const u64 node = at<u64>(r, 8);
                    add_row(node, at<u64>(r, 0), [&](const script::ComponentValue& value) { return plain_field(source, type, node, r, value.field); });
                }
                return true;
            }
            const Result<Table> table = built.table(file);
            if (!table.has_value()) return false;
            for (const ComponentRecord& r : table.value().records) {
                const u64                                          node = static_cast<u64>(r.owner);
                const model::ComponentInstance                     c{.system = table.value().system, .fields = r.fields};
                std::optional<std::optional<codecs::PhysicsBody>> body;   // read when the first field of it is asked for
                add_row(node, static_cast<u64>(r.instance_name), [&](const script::ComponentValue& value) -> FieldText {
                    const bool mass = value.field == "initmass";
                    if (!body && (mass || is_body_field(value.field))) body = first_body(request.file, source.bodies[node]);
                    if (is_body_field(value.field)) return body_field(*body, value.field, walls.contains(node));
                    const bool counts = value.flag == 0 || (field<u32>(c.system, r, "component_flags") & value.flag) != 0;
                    const bool stands = mass && *body && ((*body)->channel() & codecs::kChannelBitStatic) != 0;   // the game then ignores the component's
                    if (counts && !stands) {
                        std::string json = value_json(c, r, value);
                        return json.empty() ? std::nullopt : FieldText(std::move(json));
                    }
                    if (!mass || !*body || !(in_file.contains(node) || ask.of.contains(node))) return std::string();
                    return own_mass(**body);
                });
            }
            return true;
        };
        const u64  asks = !ask.any.empty() ? ask.any.begin()->second : ask.of.begin()->second.begin()->second;
        const bool read = key != keys.end() && std::ranges::all_of(source.map.levels, add_level);
        if (!read || out.size() > kMostRows || values > kMostValues) {
            out.resize(before);
            values = values_before;
            source.map.notes.push_back({read ? "A script asks for values of more objects than a server takes, so it doesn't learn them. Let the script name the object instead of picking it while it runs."
                                             : "A script asks for values of a kind of component the editor can't read. A server doesn't know them either.", 0, asks});
            continue;
        }
        for (const auto& [name, of] : unread)
            for (const u64 node : of.first) source.map.notes.push_back({"A script asks for the value '" + std::string(name) + "' of this object, and the editor can't read it. A server doesn't know it either.", node, of.second});
    }
}

u64 key_of_type(std::string_view file) {
    const auto keys = codecs::component_space_keys();
    return std::ranges::find(keys, file, &codecs::ComponentSpaceKey::type_name)->key;
}
std::string symbol_json(u64 s) { return std::format("{{\"s\":\"{:016x}\"}}", s); }
std::string real_json(f32 v) { return "{\"r\":" + mcp::Json(static_cast<double>(v)).dump() + "}"; }

// How the file names an object that a component refers to.
u64 name_in_file(const ServerMapSource& source, u64 node) {
    const auto it = source.placed.find(node);
    return it != source.placed.end() ? it->second.name : node;
}

// Turrets shoot without a script asking for anything.
void add_turrets(ServerMapSource& source, const LevelFile& file) {
    constexpr std::size_t kMostTurrets = 64;   // that a server runs
    std::set<u64>         bullets;
    std::size_t           turrets = 0;
    each_standing(source, file, "CR15NetAutoTargetCRWin10", [&](CsNameHash s, const ComponentRecord& r) {
        const u64  node = static_cast<u64>(r.owner), bullet = static_cast<u64>(field<Symbol64>(s, r, "bulletinstance_nodeid", Symbol64{kNone}));
        const auto number = [&](std::string_view name) { return field<f32>(s, r, name, NAN); };
        const f32  range = number("maxtargetdistance"), every = number("firerate"), damage = number("damage");
        if (++turrets > kMostTurrets) {
            if (turrets == kMostTurrets + 1) source.map.notes.push_back({"The map has more than 64 turrets. The shots of the others do no damage on a server.", node});
            return;
        }
        if (!std::isfinite(range + every + damage) || !list_place(source, node)) {
            source.map.notes.push_back({"The editor can't tell a server where this turret stands or how it shoots, so its shots do no damage there.", node});
            return;
        }
        sm::ComponentFields row{source.placed.at(node).name, key_of_type("CR15NetAutoTargetCRWin10"), static_cast<u64>(r.instance_name), {}};
        if (bullet != kNone && bullet != 0) {
            row.fields.emplace_back("bulletinstance", symbol_json(name_in_file(source, bullet)));
            bullets.insert(bullet);
        }
        row.fields.insert(row.fields.end(), {{"damage", real_json(damage)}, {"firerate", real_json(every)}, {"maxtargetdistance", real_json(range)}});
        source.map.values.push_back(std::move(row));
    });
    if (bullets.empty()) return;
    std::set<std::pair<u64, u64>> known;
    for (const sm::Level& level : source.map.levels) {   // a bullet is a pattern for copies
        const Result<Table> table = table_of(level, file, "CR15NetBulletCRWin10");
        if (!table.has_value()) continue;
        for (const ComponentRecord& r : table.value().records) {
            const u64 object = name_in_file(source, static_cast<u64>(r.owner)), name = static_cast<u64>(r.instance_name);
            if (!bullets.contains(static_cast<u64>(r.owner)) && !bullets.contains(object)) continue;
            const f32 far = field<f32>(table.value().system, r, "distance", NAN), lasts = field<f32>(table.value().system, r, "lifetime", NAN);
            if (std::isfinite(far + lasts) && known.insert({object, name}).second)
                source.map.values.push_back({object, key_of_type("CR15NetBulletCRWin10"), name, {{"distance", real_json(far)}, {"lifetime", real_json(lasts)}}});
        }
    }
}

// Which player's slot each gun with a script belongs to, what kind it is and what it shoots: its script hears of its player and its shots.
void add_guns(ServerMapSource& source, const LevelFile& file, std::span<const ServerScriptOnObject> scripts) {
    std::vector<sm::ComponentFields>& rows = source.map.values;
    std::set<u64>                     scripted;
    std::set<std::pair<u64, u64>>     known;
    for (const ServerScriptOnObject& s : scripts) scripted.insert(s.object);
    std::size_t values = 0;
    for (const sm::ComponentFields& c : rows) values += c.fields.size();
    const u64 type = key_of_type("CR15NetGunCRWin10");
    for (const sm::Level& level : source.map.levels) {   // a gun may be a pattern for copies
        const Result<Table> table = table_of(level, file, "CR15NetGunCRWin10");
        if (!table.has_value()) continue;
        for (const ComponentRecord& r : table.value().records) {
            const u64 node = static_cast<u64>(r.owner), object = name_in_file(source, node), name = static_cast<u64>(r.instance_name);
            if (!scripted.contains(node) || !source.placed.contains(node) || !known.insert({object, name}).second) continue;
            const auto symbol = [&](std::string_view of) { return static_cast<u64>(field<Symbol64>(table.value().system, r, of, Symbol64{kNone})); };
            const u64  bullet = symbol("bulletinstance_nodeid"), kind = symbol("type");
            auto       row = std::ranges::find_if(rows, [&](const sm::ComponentFields& c) { return c.object == object && c.type == type && c.name == name; });
            if (values += 4; rows.size() == kMostRows || values > kMostValues) {
                source.map.notes.push_back({"The map has more objects with settings than a server takes. The scripts of some guns don't hear of their player and their shots there.", node});
                return;
            }
            if (row == rows.end()) row = rows.insert(rows.end(), {object, type, name, {}});
            if (std::ranges::find(row->fields, "type", [](const auto& f) { return f.first; }) == row->fields.end()) row->fields.emplace_back("type", symbol_json(kind));
            row->fields.emplace_back("ownerslot", whole_json(static_cast<u32>(field<u64>(table.value().system, r, "ownerslot", kNone))));
            row->fields.emplace_back("attachgunonplayerjoin", whole_json(field<u32>(table.value().system, r, "attachgunonplayerjoin")));
            if (bullet != kNone && bullet != 0) row->fields.emplace_back("bulletinstance", symbol_json(name_in_file(source, bullet)));
        }
    }
}

// The way of each object that runs on a track and isn't the payload, whose track is in `places`.
void add_track_movers(ServerMapSource& source, const LevelFile& file) {
    struct Point { u64 name{}, next{kNone}; u32 flags{}; };
    std::map<u64, Point> points;
    std::set<u64>        payloads, listed;
    each_standing(source, file, "CR15NetPayloadCRWin10", [&](CsNameHash, const ComponentRecord& r) { payloads.insert(static_cast<u64>(r.owner)); });
    each_standing(source, file, "CR15TrackPointCRWin10", [&](CsNameHash s, const ComponentRecord& r) {
        points[static_cast<u64>(r.owner)] = {static_cast<u64>(r.instance_name), static_cast<u64>(field<Symbol64>(s, r, "nexttrack.nodeid", Symbol64{kNone})), field<u32>(s, r, "component_flags")};
    });
    each_standing(source, file, "CR15NetTrackMoverCRWin10", [&](CsNameHash s, const ComponentRecord& r) {
        const u64 node = static_cast<u64>(r.owner), first = static_cast<u64>(field<Symbol64>(s, r, "starttrackpoint.nodeid", Symbol64{kNone}));
        if (payloads.contains(node)) return;
        const auto cant = [&](std::string why) { source.map.notes.push_back({std::move(why), node}); };
        if (!points.contains(first)) return cant("This object runs on a track, and the track has no first point. On a server it stays where it stands.");
        if (std::ranges::find(source.map.loose, node, &sm::Loose::object) == source.map.loose.end())
            return cant("This object runs on a track, but it has no networked physics, so a server can't show players where it is. On a server it stays where it stands.");
        std::vector<sm::ComponentFields> rows;
        const auto                       row = [&](const char* type, u64 object, u64 name) -> auto& { return rows.emplace_back(sm::ComponentFields{source.placed.at(object).name, key_of_type(type), name, {}}).fields; };
        row("CR15NetTrackMoverCRWin10", node, static_cast<u64>(r.instance_name)).emplace_back("starttrackpoint", symbol_json(name_in_file(source, first)));
        bool placed = list_place(source, node);
        for (auto it = points.find(first); it != points.end() && listed.insert(it->first).second; it = points.find(it->second.next)) {
            const Point& p = it->second;
            auto&        fields = row("CR15TrackPointCRWin10", it->first, p.name);
            fields.emplace_back("flags", whole_json(p.flags));
            fields.emplace_back("nexttrack", symbol_json(points.contains(p.next) ? name_in_file(source, p.next) : kNone));
            placed = list_place(source, it->first) && placed;
        }
        if (!placed) return cant("Two objects of this track have the same name, so a server can't tell where they stand. On a server this object stays where it stands.");
        std::ranges::move(rows, std::back_inserter(source.map.values));
    });
}

// Objects that stand for another one, until a script says for which other.
void add_stand_ins(ServerMapSource& source, const LevelFile& file) {
    constexpr const char* kType = "CActorAliasCRWin10";
    for (const sm::Level& level : source.map.levels) {
        const SourceLevel here{level.id, level.name};
        Built             built;
        built.level = &here;
        built.file = &file;
        const std::vector<u8> bytes = built.bytes(kType);
        const auto            rows = plain_rows(bytes, plain_row_size("CActorAliasCR"));
        if (!rows) {
            source.map.notes.push_back({"The objects of " + level.name + " that stand for another one can't be read. On a server, scripts that use them do nothing."});
            continue;
        }
        for (const std::span<const u8> r : *rows)
            if (const auto object = source.placed.find(at<u64>(r, 8)); object != source.placed.end())
                source.map.values.push_back({object->second.name, key_of_type(kType), at<u64>(r, 0), {{"aliasedactor", symbol_json(name_in_file(source, at<u64>(r, 32)))}}});
    }
}

// Objects that come loose when what they hang on is switched off. Without a row an object doesn't.
void add_loosening(ServerMapSource& source, const LevelFile& file) {
    constexpr u32         kComesLoose = 0x10;   // of component_flags; 0x20 beside it: IgnorePhysicsOnDetach
    constexpr std::size_t kMost = 1024;
    std::size_t           found = 0;
    each_standing(source, file, "CTransformCRWin10", [&](CsNameHash s, const ComponentRecord& r) {
        const u64   node = static_cast<u64>(r.owner);
        const u32   flags = field<u32>(s, r, "component_flags");
        const auto& object = source.placed.at(node);
        if ((flags & kComesLoose) == 0 || object.place.parent == 0 || ++found > kMost) return;
        if (list_place(source, node)) source.map.values.push_back({object.name, key_of_type("CTransformCRWin10"), static_cast<u64>(r.instance_name), {{"component_flags", whole_json(flags)}}});
    });
    if (found > kMost) source.map.notes.push_back({"More than 1024 objects come loose when what they hang on is switched off. On a server some of them don't."});
}
}  // namespace

void add_answers(ServerMapSource& source, const ServerMapRequest& request, std::span<const ServerScriptOnObject> scripts) {
    const auto        object_of = [&](const ServerScriptOnObject& s, const script::AskedObject& asked) { return object_meant(source, s, asked); };
    const std::size_t listed = source.map.others.size();
    struct Read { script::VarKind kind{}; u64 script{}; };
    std::map<u64, u64>                  parts;    // object -> a script that asks
    std::map<std::pair<u64, u64>, Read> locals;   // object, variable
    std::map<std::string_view, WantedFields> values;   // by type of component
    for (const ServerScriptOnObject& s : scripts) {
        if (s.half == nullptr) continue;
        for (const script::AskedObject& asked : s.half->asked_parts)
            if (const u64 object = object_of(s, asked)) parts.try_emplace(object, s.script);
        for (const script::AskedValue& asked : s.half->asked_values) {
            if (changes_bodies(asked))
                for (const u64 node : loose_bodies(source)) values[asked.value->type].of[node].try_emplace(asked.value, s.script);
            if (!asked.of) values[asked.value->type].any.try_emplace(asked.value, s.script);
            else if (const u64 object = object_of(s, *asked.of)) values[asked.value->type].of[object].try_emplace(asked.value, s.script);
        }
        for (const script::LocalVar& v : s.half->locals) {
            if (const u64 object = object_of(s, v.of)) locals.try_emplace({object, v.name}, Read{v.kind, s.script});
            else source.map.notes.push_back({"A script reads a setting of an object the map doesn't have. A server knows no value for it.", s.object, s.script});
        }
    }
    const auto level_of = [&](u64 object) {
        const auto it = std::ranges::find(source.map.levels, source.placed.at(object).level, &sm::Level::id);
        return SourceLevel{it->id, it->name};
    };

    std::map<std::string, std::vector<u64>> by_level;
    for (const auto& [object, script] : parts) by_level[source.placed.at(object).level].push_back(object);
    for (const auto& [id, objects] : by_level) {
        const SourceLevel level = level_of(objects.front());
        Built             built;
        built.level = &level;
        built.file = &request.file;
        std::map<u64, std::vector<sm::Component>> has;
        for (const u64 object : objects) has[object];
        const bool whole = std::ranges::all_of(codecs::component_space_keys(), [&](const codecs::ComponentSpaceKey& type) {
            const auto rows = named_components(built.bytes(type.type_name), source.placed);
            for (const auto& [name, object] : rows.value_or(NamedComponents{}))
                if (const auto it = has.find(object); it != has.end()) it->second.push_back({type.key, name});
            return rows.has_value();
        });
        if (!whole) {
            for (const u64 object : objects)
                source.map.notes.push_back({"A script asks which parts an object has, and the editor can't read them all. A server answers that it has none.", object, parts.at(object)});
            continue;
        }
        for (auto& [object, components] : has) source.map.parts.push_back({source.placed.at(object).name, std::move(components)});
    }

    std::map<u64, mcp::Json> page_of;
    for (const auto& [key, read] : locals) {
        const auto& [object, variable] = key;
        const auto [page, fresh] = page_of.try_emplace(object);
        if (fresh && request.settings) {
            const SourceLevel level = level_of(object);
            Built             built;
            built.level = &level;
            built.file = &request.file;
            if (const std::string name = settings_page_of(built, object); !name.empty()) page->second = mcp::Json::parse(request.settings(name)).value_or(mcp::Json());
        }
        if (std::string start = start_on_page(page->second, variable, read.kind); !start.empty()) source.map.locals.push_back({source.placed.at(object).name, variable, std::move(start)});
        else source.map.notes.push_back({"A script reads a setting of an object, and the editor can't tell what it begins with. A server doesn't know it either.", object, read.script});
    }
    add_lists_and_bits(source, request, scripts);
    if (!scripts.empty()) {
        add_turrets(source, request.file);
        add_loosening(source, request.file);
        add_stand_ins(source, request.file);
        if (std::ranges::any_of(scripts, [](const ServerScriptOnObject& s) { return s.half != nullptr && s.half->json.find("\"R15NetTrackMoverSetSpeedNode\"") != std::string::npos; }))
            add_track_movers(source, request.file);
    }
    add_values(source, request, values);
    add_guns(source, request.file, scripts);
    if (source.map.others.size() != listed) sort_others(source.map);
}

void require_for_own_scripts(ServerMapSource& source, std::span<const ServerScriptOnObject> scripts, std::string_view flow) {
    sm::ServerMap&        map = source.map;
    std::set<std::string> in_places, walls, loose;   // the objects of each section, as targets
    std::set<u64>         place_events;
    for (const sm::Zone& z : map.zones) in_places.insert(z.target), place_events.insert({z.enter, z.leave});
    place_events.erase(kNone);
    for (const sm::Goal& g : map.goals) in_places.insert(g.target), place_events.insert(kDiscInGoal);
    for (const sm::Breakable& b : map.breakables) in_places.insert(b.target);
    for (const sm::Station& s : map.stations) in_places.insert(s.target);
    for (const sm::Body& b : map.collision)
        if (!b.target.empty()) walls.insert(b.target);
    for (const sm::Loose& l : map.loose)
        if (const auto it = source.target.find(l.object); it != source.target.end()) loose.insert(it->second);
    const auto key_of = [&](const std::string& owner, u64 variable) {
        const auto it = map.targets.find(owner);
        if (it == map.targets.end()) return u64{0};
        const sm::EntryRef& ref = it->second.front();
        const sm::Level&    level = *std::ranges::find(map.levels, ref.level, &sm::Level::id);
        return sm::instanced_key(hash_of(level.name), level.objects[ref.entry].handles[ref.instance.value_or(0)], variable);
    };
    const auto shares = [&](const ServerScriptOnObject& s, u64 key, bool written) {
        return std::ranges::any_of(s.half->shared, [&](const script::SharedVar& v) {
            if (written && !v.written) return false;
            if (!v.instanced) return v.name == key;
            const u64 owner = v.object.value_or(0) == 0 ? s.object : *v.object;
            return v.object && source.target.contains(owner) && key_of(source.target.at(owner), v.name) == key;
        });
    };

    std::set<u64> told;
    for (const ServerScriptOnObject& s : scripts) {
        const auto program = std::ranges::find(map.programs, s.program, &sm::Program::id);
        const auto stands_on = source.target.find(s.object);
        if (s.half == nullptr || program == map.programs.end() || (program->from && !program->changed) || stands_on == source.target.end()) continue;
        map.required.insert("scripts/1");

        std::vector<u64> named = hashes_in(s.half->json);
        for (const auto& [name, value] : s.set) std::ranges::copy(hashes_in(value), std::back_inserter(named));
        std::set<std::string> objects;
        for (const u64 hash : named)
            if (const auto it = source.target.find(hash); it != source.target.end()) objects.insert(it->second);
        if (s.half->switches_own) objects.insert(stands_on->second);
        // An object picked while the script runs can be any that a server switches.
        const auto touches = [&](const std::set<std::string>& section, bool any = false) {
            return (any && !section.empty()) || std::ranges::any_of(objects, [&](const std::string& o) { return section.contains(o); });
        };
        const auto has_step = [&](std::initializer_list<std::string_view> parts) {
            return std::ranges::any_of(s.half->needs, [&](const std::string& step) {
                return std::ranges::any_of(parts, [&](std::string_view part) { return step.find(part) != std::string::npos; });
            });
        };

        if (touches(in_places, s.half->switches_any) || std::ranges::any_of(named, [&](u64 hash) { return place_events.contains(hash); }) ||
            has_step({"InVolume", "CaptureVolume", "NetPayload", "TrackPoint"}))
            map.required.insert("places/1");
        if (touches(walls, s.half->switches_any)) map.required.insert("collision/1");
        if (touches(loose)) {
            if (flow == "scripts") map.required.insert("objects/1");
            else map.notes.push_back({"This script uses a loose object. A server that plays by its own match rules leaves loose objects alone, so the script can't move or follow it there. "
                                      "For that, let the map's scripts run the match: Map settings > Game mode > Advanced, Match rules on a server.", s.object, s.script});
        }
        if (has_step({"BalanceQuery"})) map.required.insert("balance/1");

        // No server takes "events/1" as required. By its own combat rules it sets these values when a player's game reports the
        // event; when the scripts run the match, only a script can set them.
        const std::vector<u64> sent = hashes_in(s.half->json, "{\"s\":\"");
        for (const sm::Reflex& x : map.reflexes) {
            const bool sends = !x.track_point && std::ranges::find(sent, x.symbol) != sent.end();
            const bool reads = shares(s, x.key, false);
            if (reads && x.track_point) map.required.insert("places/1");
            const bool set_by_script = std::ranges::any_of(scripts, [&](const ServerScriptOnObject& other) { return other.half != nullptr && shares(other, x.key, true); });
            const bool set_by_server = flow != "scripts" && !sends;
            if ((sends || reads) && !set_by_script && !set_by_server && told.insert(s.script).second)
                map.notes.push_back({"This script counts on a shared value that the game sets when an event comes or the payload reaches a point. A server doesn't set it for the script, so there it stays as it was. "
                                     "Set the value in the script itself, with a step that changes a shared value.", s.object, s.script});
        }
    }
}

std::string_view kind_by_scripts(const ServerMapSource& source, std::string_view flow, std::span<const std::string_view> kinds, const std::unordered_set<u64>& of_the_game) {
    const bool further = !source.map.goals.empty() && std::ranges::any_of(source.map.loose, [&](const sm::Loose& l) { return l.disc && !of_the_game.contains(l.object); });
    for (const std::string_view kind : kinds)
        if (kind == flow || (kind == "several_discs" && further)) return kind;
    return {};
}

void let_discs_score(ServerMapSource& source, const std::unordered_set<u64>& of_the_game) {
    sm::ServerMap&           map = source.map;
    std::vector<std::string> added;
    std::size_t              further = 0;
    for (const sm::Loose& l : map.loose) {
        if (!l.disc) continue;
        ++further;
        if (!of_the_game.contains(l.object)) added.push_back(l.target);
    }
    if (!map.disc || added.empty()) return;
    const bool any = added.size() == further;
    std::erase(added, "");
    added.insert(added.begin(), source.disc_target);
    for (sm::Goal& g : map.goals) {
        g.any_disc = any;
        if (!any) g.scored_by = added;
    }
}

// The functions and variables of other scripts that a script calls, reads or writes.
std::unordered_set<u64> reaches(std::string_view json) {
    std::unordered_set<u64> out;
    for (const std::string_view step : {"\"CallExternalFunction\"", "ExternalScript"}) {
        for (std::size_t i = 0; (i = json.find(step, i)) != std::string_view::npos; i += step.size()) {
            const std::size_t from = json.find('{', i);
            if (from == std::string_view::npos) break;
            std::size_t to = from;
            bool        text = false;
            for (int depth = 0; to < json.size(); ++to) {
                const char c = json[to];
                if (text && c == '\\') ++to;
                else if (c == '"') text = !text;
                else if (!text && c == '{') ++depth;
                else if (!text && c == '}' && --depth == 0) break;
            }
            for (const std::string_view input : {"\"function\":{\"s\":\"", "\"name\":{\"s\":\"", "\"variablename\":{\"s\":\""})
                for (const u64 hash : hashes_in(json.substr(from, to - from), input)) out.insert(hash);
        }
    }
    out.erase(0), out.erase(kNone);
    return out;
}

void mark_optional(sm::ServerMap& map, std::span<const u64> rules) {
    std::unordered_set<u64>         used;
    std::vector<const sm::Program*> others;
    for (const sm::Program& p : map.programs) {
        if (p.from && !p.changed && std::ranges::find(rules, *p.from) == rules.end()) others.push_back(&p);
        else used.merge(reaches(p.json));
    }
    const auto variables_and_functions = [](const sm::Program& p) {
        std::vector<u64> out = hashes_in(p.json, "\"hash\":\"");
        std::ranges::copy(hashes_in(p.json, "\"alias\":\""), std::back_inserter(out));
        return out;
    };
    std::unordered_set<std::string_view> optional;
    for (const sm::Program* p : others)
        if (std::ranges::none_of(variables_and_functions(*p), [&](u64 hash) { return used.contains(hash); })) optional.insert(p->id);
    for (sm::Run& r : map.run) r.optional = optional.contains(r.program);
}

void fill_modes(ServerMapSource& source, const ServerMapModes& ask) {
    // The game's kinds of match that reach a server, by what they have in common. Names compare without case.
    enum Kind { Public, Private, Bots, PrivateBots, Offline };
    struct Row { std::string_view family, gametype; Kind kind; };
    static constexpr Row kKinds[] = {
        {"echo_arena", "echo_arena", Public},           {"echo_arena", "echo_arena_tournament", Public},     {"echo_arena", "echo_arena_private", Private},
        {"echo_arena", "echo_arena_public_ai", Bots},   {"echo_arena", "echo_arena_practice_ai", Bots},      {"echo_arena", "echo_arena_private_ai", PrivateBots},
        {"echo_arena", "echo_arena_first_match", Offline}, {"echo_arena", "echo_arena_npe", Offline},
        {"echo_combat", "echo_combat", Public},         {"echo_combat", "echo_combat_tournament", Public},   {"echo_combat", "echo_combat_private", Private},
        {"echo_combat", "echo_combat_public_ai", Bots}, {"echo_combat", "echo_combat_practice_ai", Bots},    {"echo_combat", "echo_combat_first_match", Offline},
        {"social_2.0", "social_2.0", Public},           {"social_2.0", "social_2.0_npe", Public},            {"social_2.0", "social_2.0_private", Private}};

    sm::ServerMap& map = source.map;
    const u64      made_for = hash_of(ask.gametype);
    const Row*     own = std::ranges::find(kKinds, made_for, [](const Row& r) { return hash_of(r.gametype); });
    const bool     known = own != std::end(kKinds), combat = known && own->family == "echo_combat";

    if (combat && source.shots_stop_at_barriers) map.notes.push_back({"Some walls of this map stop the disc but let shots through. On a server shots stop there too."});

    // A server refuses goals without a disc to watch.
    if (!map.disc && !map.goals.empty()) {
        map.goals.clear();
        map.notes.push_back({"The map has goals but no disc, so nobody can score on a server."});
    }
    // Without rules and scripts a server passes messages on and refuses these parts.
    if (ask.flow == "relay" && (!map.capture.empty() || map.track || !map.breakables.empty() || !map.stations.empty())) {
        map.capture.clear(), map.track.reset(), map.breakables.clear(), map.stations.clear(), map.reflexes.clear();
        map.notes.push_back({"This map has neither match rules nor scripts. So on a server its capture points, payloads, breakable objects and gun stations don't work."});
    }
    // Built-in arena rules know the stock arena's three places: one for each team and the middle, which is value 2. A row of ours
    // stands for all three, so only a map laid out otherwise gets it.
    const auto near = [](const Vec3& a, const Vec3& b) { return distance(a, b) < 0.5f; };
    const bool as_in_stock = source.disc_at && near(*source.disc_at, {}) && std::ranges::all_of(map.goals, [&](const sm::Goal& g) {
        return near(g.box.centre, {0, 0, g.defended_by == "blue" ? -36.05f : 36.05f});
    });
    if (source.disc_at && ask.flow != "social" && !(ask.flow == "arena" && as_in_stock)) map.disc_spawns = {{2, *source.disc_at}};
    if (ask.flow == "scripts" && !map.goals.empty()) map.required.insert("places/1");

    sm::Mode open, closed;
    open.flow = ask.flow;
    open.team_size = ask.team_size;
    if (ask.flow == "scripts" || ask.flow == "relay") {
        if (map.disc) open.parts.emplace_back("disc");
        if (!map.goals.empty()) open.parts.emplace_back("goals");
        if (combat || !map.stations.empty()) open.parts.emplace_back("gear");
        if (!map.breakables.empty()) open.parts.emplace_back("breakables");
        if (!map.loose.empty()) open.parts.emplace_back("loose_objects");
    }
    closed = open;
    if (ask.flow == "arena") closed.flow = "arena_private";
    if (known && own->family == "echo_arena") {
        std::set<u64> keys;
        for (const std::vector<sm::Var>& stream : map.streams)
            for (const sm::Var& v : stream)
                if (v.target.empty()) keys.insert(v.key);
        for (const sm::stock::StartRow& r : sm::stock::private_arena())
            if (keys.contains(r.key)) closed.start.emplace_back(r.key, r.raw);
    }
    if (!known) {
        open.gametypes = {ask.gametype};
        map.modes = {std::move(open)};
        return;
    }
    // Only the arena's computer players find their way by waypoints of the map; the game's combat maps have none.
    const bool  bots = source.bot_paths || own->family != "echo_arena";
    sm::Refused no_paths{{}, "This map has no paths for computer players."};
    sm::Refused offline{{}, "A player's own game runs this kind of match, without a server."};
    for (const Row& r : kKinds) {
        if (r.family != own->family) continue;
        const std::string name = &r == own ? ask.gametype : std::string(r.gametype);
        if (r.kind == Offline) offline.gametypes.push_back(name);
        else if ((r.kind == Bots || r.kind == PrivateBots) && !bots) no_paths.gametypes.push_back(name);
        else (r.kind == Private || r.kind == PrivateBots ? closed : open).gametypes.push_back(name);
    }
    map.modes = {std::move(open), std::move(closed)};
    for (sm::Refused* r : {&no_paths, &offline})
        if (!r->gametypes.empty()) map.refused.push_back(std::move(*r));
}

}  // namespace echo::ui
