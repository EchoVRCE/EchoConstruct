#include <echo/persistence/map_changes.hpp>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/game_level_shapes.hpp>
#include <echo/document-model/commands.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/minted_name.hpp>
#include <echo/document-model/nested_access.hpp>

#include <algorithm>
#include <bit>
#include <cstring>
#include <deque>
#include <map>
#include <numeric>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include "map_rows.hpp"
#include "scene_node_codec.hpp"
#include "snapshot.hpp"

namespace echo::persist {
namespace {

using model::Actor;
using model::ByteDelta;
using model::ComponentInstance;
using model::Document;
using model::FieldValue;
using Bytes = std::vector<u8>;
using ByteView = std::span<const u8>;

constexpr u32 kNew = ~u32{0};

Diagnostic refusal(const char* code, std::string message) { return {Severity::Blocking, code, std::move(message), {}, {}}; }

template <class T>
Result<T> refuse(const char* code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{refusal(code, std::move(message))});
}

u64 id_of(const Actor& a) noexcept { return static_cast<u64>(a.nodeid); }
u64 id_of(const ComponentInstance& c) noexcept { return static_cast<u64>(c.instance_name); }
u64 system_of(const ComponentInstance& c) noexcept { return static_cast<u64>(c.system); }

// ── Deltas ──────────────────────────────────────────────────────────────────────────────────────────

void push_op(ByteDelta& delta, u64 from, u64 length) {
    if (length == 0) return;
    if (!delta.ops.empty()) {
        model::DeltaOp& last = delta.ops.back();
        const bool literal = from == model::kDeltaLiteral;
        if (literal ? last.from == model::kDeltaLiteral : last.from != model::kDeltaLiteral && last.from + last.length == from) {
            last.length += length;
            return;
        }
    }
    delta.ops.push_back({from, length});
}

// byte_delta writes a run out when a shorter common run lies in it. A list may not repeat the base's bytes, so where a
// literal stands exactly in the gap it replaces, the bytes it shares with that gap become copies.
ByteDelta delta_between(ByteView from, ByteView to) {
    constexpr std::size_t kShort = 16;
    constexpr std::size_t kMinRun = 4;
    ByteDelta             out;
    if (from.empty() || to.size() <= kShort) {
        push_op(out, model::kDeltaLiteral, to.size());
        out.literals.assign(to.begin(), to.end());
        return out;
    }
    const ByteDelta coarse = model::byte_delta(from, to);
    const u8*       literal = coarse.literals.data();
    u64             gap = 0;
    for (std::size_t i = 0; i < coarse.ops.size(); ++i) {
        const model::DeltaOp op = coarse.ops[i];
        if (op.from != model::kDeltaLiteral) {
            push_op(out, op.from, op.length);
            gap = op.from + op.length;
            continue;
        }
        const u64  gap_end = i + 1 < coarse.ops.size() ? coarse.ops[i + 1].from : from.size();
        const bool fills_gap = gap_end >= gap && gap_end - gap == op.length;
        std::size_t written = 0;
        for (std::size_t at = 0; fills_gap && at < op.length;) {
            std::size_t end = at;
            while (end < op.length && literal[end] == from[gap + end]) ++end;
            if (end - at >= kMinRun) {
                push_op(out, model::kDeltaLiteral, at - written);
                out.literals.insert(out.literals.end(), literal + written, literal + at);
                push_op(out, gap + at, end - at);
                written = end;
            }
            at = std::max(end, at + 1);
        }
        push_op(out, model::kDeltaLiteral, op.length - written);
        out.literals.insert(out.literals.end(), literal + written, literal + op.length);
        literal += op.length;
    }
    return out;
}

std::optional<Bytes> rebuild(ByteView from, const ByteDelta& delta) {
    Bytes       out;
    std::size_t literal = 0;
    for (const model::DeltaOp& op : delta.ops) {
        const bool        copied = op.from != model::kDeltaLiteral;
        const ByteView    source = copied ? from : ByteView(delta.literals);
        const std::size_t at = copied ? op.from : literal;
        if (at > source.size() || op.length > source.size() - at) return std::nullopt;
        out.insert(out.end(), source.begin() + at, source.begin() + at + op.length);
        if (!copied) literal += op.length;
    }
    if (literal != delta.literals.size()) return std::nullopt;
    return out;
}

// ── Values as bytes ─────────────────────────────────────────────────────────────────────────────────

Bytes field_bytes(const FieldValue& value) {
    ByteWriter w;
    write_snapshot_value(w, value);
    return w.take();
}

bool same_value(const FieldValue& a, const FieldValue& b) {
    if (a.kind != b.kind || a.v.index() != b.v.index()) return false;
    return std::visit(
        [&](const auto& x) {
            using T = std::decay_t<decltype(x)>;
            const T& y = std::get<T>(b.v);
            if constexpr (std::is_same_v<T, Bytes>) return x == y;
            else return std::memcmp(&x, &y, sizeof x) == 0;
        },
        a.v);
}

constexpr ObjectPart kObjectParts[] = {ObjectPart::Name, ObjectPart::Parent, ObjectPart::Pose, ObjectPart::Visible, ObjectPart::SceneRows, ObjectPart::SceneNode};

Bytes object_part(const Actor& a, ObjectPart part, const std::unordered_map<u32, u64>& nodeid_of) {
    ByteWriter w;
    switch (part) {
        case ObjectPart::Name: return Bytes(a.name.begin(), a.name.end());
        case ObjectPart::Parent:
            if (a.parent) w.u64v(nodeid_of.at(static_cast<u32>(*a.parent)));
            break;
        case ObjectPart::Pose: {
            const u8* pose = reinterpret_cast<const u8*>(&a.transform);
            return Bytes(pose, pose + sizeof a.transform);
        }
        case ObjectPart::Visible: w.boolv(a.visible); break;
        case ObjectPart::SceneRows:
            if (!a.scene_rows.empty()) write_scene_rows(w, a.scene_rows);
            break;
        case ObjectPart::SceneNode:
            if (!a.scene_node) break;
            write_scene_node(w, a.scene_node);
            write_shape_order(w, a.scene_node);
            write_shape_claim(w, a.scene_node);
            break;
    }
    return w.take();
}

// The parent is a nodeid the working document may not hold yet, so the caller links it.
bool set_object_part(Actor& a, ObjectPart part, const Bytes& bytes) {
    ByteReader r(bytes);
    switch (part) {
        case ObjectPart::Name: a.name.assign(bytes.begin(), bytes.end()); return true;
        case ObjectPart::Parent: return false;
        case ObjectPart::Pose:
            if (bytes.size() != sizeof a.transform) return false;
            std::memcpy(&a.transform, bytes.data(), bytes.size());
            return true;
        case ObjectPart::Visible: a.visible = r.boolv(); break;
        case ObjectPart::SceneRows:
            a.scene_rows.clear();
            if (!bytes.empty() && !read_scene_rows(r, a.scene_rows)) return false;
            break;
        case ObjectPart::SceneNode:
            a.scene_node.reset();
            if (!bytes.empty() && !(read_scene_node(r, a.scene_node) && read_shape_order(r, a.scene_node) && read_shape_claim(r, a.scene_node))) return false;
            break;
    }
    return r.ok() && r.exhausted();
}

// What a person adds or copies is named "<map>/..."; a kit's objects keep their game name or a minted one.
bool is_game_level_name(std::string_view added) { return persistence::is_minted_name(added) || added.find('/') == std::string_view::npos; }

// ── Orders ──────────────────────────────────────────────────────────────────────────────────────────

// Which of `was` (each row's place in the base, or kNew) form a longest rising run: the rows that kept their order.
std::vector<bool> kept_order(std::span<const u32> was) {
    std::vector<u32>  tails;   // index of the row that ends the best run of each length
    std::vector<u32>  before(was.size(), kNew);
    std::vector<bool> kept(was.size());
    for (u32 i = 0; i < was.size(); ++i) {
        if (was[i] == kNew) continue;
        const auto at = std::lower_bound(tails.begin(), tails.end(), was[i], [&](u32 tail, u32 value) { return was[tail] < value; });
        if (at != tails.begin()) before[i] = *(at - 1);
        if (at == tails.end()) tails.push_back(i);
        else *at = i;
    }
    for (u32 i = tails.empty() ? kNew : tails.back(); i != kNew; i = before[i]) kept[i] = true;
    return kept;
}

// `placed` at their positions, `rest` in order in the gaps; nullopt when two share a position or one lies outside.
template <class T>
std::optional<std::vector<T>> in_order(std::vector<T> rest, std::vector<std::pair<u32, T>> placed) {
    const std::size_t count = rest.size() + placed.size();
    std::sort(placed.begin(), placed.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<T> out;
    out.reserve(count);
    auto next = placed.begin();
    auto keep = rest.begin();
    for (std::size_t i = 0; i < count; ++i) {
        if (next != placed.end() && next->first == i) out.push_back(std::move((next++)->second));
        else if (keep != rest.end()) out.push_back(std::move(*keep++));
        else return std::nullopt;
    }
    return out;
}

// ── One side of a comparison ────────────────────────────────────────────────────────────────────────

struct SlotRow {
    u32 slot{};
    u64 object{};
    u64 item{};
    bool same_row(const SlotRow& o) const noexcept { return object == o.object && item == o.item; }
};
struct RowKeyHash {
    std::size_t operator()(const std::pair<u64, u64>& k) const noexcept { return static_cast<std::size_t>(k.first * 0x9E3779B97F4A7C15ull ^ k.second); }
};

const u32* slot_in(const ComponentInstance& comp, FieldId slot_field) noexcept {
    for (const auto& [id, value] : comp.fields)
        if (id == slot_field) return std::get_if<u32>(&value.v);
    return nullptr;
}

struct Side {
    const Document*                        doc{};
    std::unordered_map<u64, const Actor*>  actors;      // by nodeid
    std::unordered_map<u32, u64>           nodeid_of;
    std::unordered_map<u32, u64>           resource_name;
    std::map<u64, std::vector<SlotRow>>    slots;       // by component system, in slot order
    std::vector<u64>                       loose;       // systems whose slots are not 0..n-1

    explicit Side(const Document& d) : doc(&d) {
        const FieldId slot_field = codecs::slot_field();
        actors.reserve(d.actors.size());
        nodeid_of.reserve(d.actors.size());
        std::unordered_map<u64, std::vector<SlotRow>> rows;
        for (const Actor& a : d.actors) {
            actors.emplace(id_of(a), &a);
            nodeid_of.emplace(static_cast<u32>(a.id), id_of(a));
            for (const ComponentInstance& c : a.components)
                if (const u32* slot = slot_in(c, slot_field)) rows[system_of(c)].push_back({*slot, id_of(a), id_of(c)});
        }
        for (auto& [system, list] : rows) {
            std::sort(list.begin(), list.end(), [](const SlotRow& a, const SlotRow& b) { return a.slot < b.slot; });
            for (std::size_t i = 0; i < list.size(); ++i) {
                if (list[i].slot == i) continue;
                loose.push_back(system);
                break;
            }
            slots.emplace(system, std::move(list));
        }
        for (const model::Resource& r : d.resources) resource_name.emplace(static_cast<u32>(r.id), static_cast<u64>(r.name));
    }

    const Actor* actor(u64 nodeid) const {
        const auto found = actors.find(nodeid);
        return found == actors.end() ? nullptr : found->second;
    }
    // The only object of that name.
    const Actor* named(const std::string& name) const {
        const auto same = [&](const Actor& a) { return a.name == name; };
        const auto found = std::ranges::find_if(doc->actors, same);
        return found == doc->actors.end() || std::find_if(found + 1, doc->actors.end(), same) != doc->actors.end() ? nullptr : &*found;
    }
    std::vector<u64> nodeids() const {
        std::vector<u64> out;
        out.reserve(actors.size());
        for (const auto& [nodeid, actor] : actors) out.push_back(nodeid);
        std::sort(out.begin(), out.end());
        return out;
    }
};

const ComponentInstance* find_component(const Actor& a, u64 system, u64 item) {
    for (const ComponentInstance& c : a.components)
        if (system_of(c) == system && id_of(c) == item) return &c;
    return nullptr;
}

const FieldValue* find_field(const ComponentInstance& c, FieldId field) {
    for (const auto& [id, value] : c.fields)
        if (id == field) return &value;
    return nullptr;
}

std::size_t shared_fields(const ComponentInstance& a, const ComponentInstance& b) {
    return static_cast<std::size_t>(std::count_if(a.fields.begin(), a.fields.end(), [&](const auto& f) {
        const FieldValue* other = find_field(b, f.first);
        return other != nullptr && same_value(f.second, *other);
    }));
}

// A kit's object holds its collision shapes itself; in its own level they are in the level's scene (kit_member_scene_node).
class KitShapes {
public:
    // `a` is still as it is in `level`. Answers with the bytes it got.
    u64 bring(Actor& a, const Document& level) {
        if (!a.scene_node) return 0;
        const auto [read, fresh] = levels_.try_emplace(&level);
        if (fresh) read->second = codecs::lift_all_actor_shapes(level);
        codecs::LiftedShapes lifted;
        if (read->second.has_value()) {
            const auto own = read->second.value().find(id_of(a));
            if (own != read->second.value().end()) lifted = own->second;
            else lifted.ref_pose = a.transform;
        } else {
            // One object's shapes can be fine in a level where another's are not.
            Result<codecs::LiftedShapes> alone = codecs::lift_actor_shapes(level, id_of(a));
            if (!alone.has_value()) return 0;
            lifted = std::move(alone.value());
        }
        u64 bytes = 0;
        for (const model::SceneShape& s : lifted.shapes) bytes += sizeof s + s.geometry.size() + s.shape_list_entry.size();
        a.scene_node->w48_stock.reset();
        a.scene_node->ref_pose = lifted.ref_pose;
        a.scene_node->owned_shapes = static_cast<u32>(lifted.shapes.size());
        a.scene_node->shapes = std::move(lifted.shapes);
        return bytes;
    }

private:
    std::unordered_map<const Document*, Result<std::unordered_map<u64, codecs::LiftedShapes>>> levels_;   // each one's scene is read once
};

// Finds what an added object or component was copied from: the one in the base that shares most of its values. Values
// many hold say nothing, so each value votes for the first few that hold it.
class CopySource {
public:
    explicit CopySource(const Side& base) : base_(base) {}

    const Actor* object_like(const Actor& added) {
        std::unordered_map<u32, std::size_t> votes;
        std::size_t                          fields = 0;
        for (const ComponentInstance& c : added.components) {
            fields += c.fields.size();
            count_votes(c, [&](Holder h) { ++votes[h.actor]; });
        }
        const std::optional<u32> best = winner(votes);
        return best && votes[*best] * 2 >= fields ? &base_.doc->actors[*best] : nullptr;
    }

    std::pair<const Actor*, const ComponentInstance*> component_like(const ComponentInstance& added) {
        std::unordered_map<u64, std::size_t> votes;
        count_votes(added, [&](Holder h) { ++votes[u64{h.actor} << 32 | h.component]; });
        const std::optional<u64> best = winner(votes);
        if (!best) return {};
        const Actor& actor = base_.doc->actors[*best >> 32];
        return {&actor, &actor.components[static_cast<u32>(*best)]};
    }

private:
    struct Holder { u32 actor{}, component{}; };
    static constexpr std::size_t kHoldersPerValue = 8;

    static u64 value_key(FieldId field, const FieldValue& value) {
        return std::visit(
            [&](const auto& x) {
                using T = std::decay_t<decltype(x)>;
                const u64 seed = static_cast<u64>(field) * 0x9E3779B97F4A7C15ull;
                if constexpr (std::is_same_v<T, Bytes>) return seed ^ model::field_hash(x);
                else return seed ^ model::field_hash(ByteView(reinterpret_cast<const u8*>(&x), sizeof x));
            },
            value.v);
    }

    using Holders = std::unordered_map<u64, std::vector<Holder>>;
    const Holders& holders_of(u64 system) {
        const auto [found, fresh] = by_system_.try_emplace(system);
        if (!fresh) return found->second;
        const std::vector<Actor>& actors = base_.doc->actors;
        for (u32 a = 0; a < actors.size(); ++a) {
            for (u32 c = 0; c < actors[a].components.size(); ++c) {
                const ComponentInstance& comp = actors[a].components[c];
                if (system_of(comp) != system) continue;
                for (const auto& [field, value] : comp.fields) {
                    std::vector<Holder>& holders = found->second[value_key(field, value)];
                    if (holders.size() < kHoldersPerValue) holders.push_back({a, c});
                }
            }
        }
        return found->second;
    }

    template <class Vote>
    void count_votes(const ComponentInstance& c, const Vote& vote) {
        const Holders& holders = holders_of(system_of(c));
        for (const auto& [field, value] : c.fields) {
            const auto found = holders.find(value_key(field, value));
            if (found == holders.end()) continue;
            for (Holder h : found->second) vote(h);
        }
    }

    template <class Key>
    static std::optional<Key> winner(const std::unordered_map<Key, std::size_t>& votes) {
        std::optional<Key> best;
        std::size_t        most = 0;
        for (const auto& [key, count] : votes) {
            if (count < most || (count == most && best && key > *best)) continue;
            best = key;
            most = count;
        }
        return best;
    }

    const Side&                      base_;
    std::unordered_map<u64, Holders> by_system_;
};

// ── Copies of game assets ───────────────────────────────────────────────────────────────────────────

// Whether the copy holds only the game asset's name and what the user changed, or, for a picture, nothing at all.
bool holds_no_game_content(const model::Resource& copy, const model::DerivedMark& mark) {
    if (const auto* material = std::get_if<model::MaterialEditBody>(&copy.body)) return static_cast<u64>(material->base) == mark.stock_name;
    if (const auto* model = std::get_if<model::ModelEditBody>(&copy.body)) return static_cast<u64>(model->base) == mark.stock_name;
    if (const auto* picture = std::get_if<model::TextureBody>(&copy.body)) return picture->mips.empty();
    return false;
}

// Refuses a map that holds the content of a game asset, or that lost a note of its base about one.
Status check_game_copies(const Document& base, const Document& doc) {
    if (doc.derived_marks == base.derived_marks) return {};
    const auto refused = [](std::string message) { return Status({refusal("CHANGES.GAME_ASSET", std::move(message))}); };
    for (const model::DerivedMark& mark : doc.derived_marks) {
        if (std::ranges::find(base.derived_marks, mark) != base.derived_marks.end()) continue;
        const auto copy = std::ranges::find_if(doc.resources, [&](const model::Resource& r) { return r.kind == mark.kind && r.name == mark.name; });
        // The copy may still be there under another name.
        if (copy == doc.resources.end())
            return refused("This map has a note about a changed copy from the game that is no longer where the note says, so it can't be sent as a small file. "
                           "Undo that change, or go back to an earlier version of the map.");
        if (holds_no_game_content(*copy, mark)) continue;
        if (mark.kind == model::ResourceKind::Texture)
            return refused("This map holds a changed copy of a picture from the game, and sending it would send the game's own picture. "
                           "Put the game's picture back, or use a picture of your own there.");
        if (mark.kind == model::ResourceKind::Material || mark.kind == model::ResourceKind::MaterialEdit)
            return refused("This map holds a material from the game that was made into one of your own, and sending it would send the game's own material. "
                           "Put the game's material back and change its colour or pictures instead, or use a new material there.");
        if (mark.kind == model::ResourceKind::Mesh || mark.kind == model::ResourceKind::ModelEdit)
            return refused("This map holds its own copy of a model from the game, and sending it would send the game's own model. "
                           "Put the game's model back, or use a model of your own.");
        return refused("This map holds a changed copy of something from the game, and that can't be sent as a small file. Undo that change, or go back to an earlier version of the map.");
    }
    if (std::ranges::all_of(base.derived_marks, [&](const model::DerivedMark& mark) { return std::ranges::find(doc.derived_marks, mark) != doc.derived_marks.end(); })) return {};
    return refused("This map lost a note about something it holds from the game, so it can't be sent as a small file. Go back to an earlier version of the map.");
}

// Refuses a map with parts that a list of changes doesn't cover.
Status check_covered(const MapContent& base, const MapContent& map) {
    Status          status = check_game_copies(base.doc, map.doc);
    const Document& doc = map.doc;
    if (!doc.damaged_feature_origins.empty())
        status.add(refusal("CHANGES.DAMAGED", "This map's notes on its objects are damaged, so what changed can't be listed. Repair them first with Settings > Advanced > Repair the notes on objects."));
    if (!doc.backdrop_source.level.empty() && doc.backdrop_source != base.doc.backdrop_source)
        status.add(refusal("CHANGES.BACKDROP", "This map draws another game level's surroundings, and those can't be listed as a change yet."));
    const auto holds_ids = [](const model::GamemodeConfig& g) { return !g.scripted_rules.empty() || (g.ai && g.ai->nav_intent); };
    if (holds_ids(doc.gamemode) || holds_ids(base.doc.gamemode))
        status.add(refusal("CHANGES.MODE", "This map's game mode names its own rule files, and those can't be listed as changes yet."));

    std::unordered_map<std::string, const model::CarriedFile*> base_files;
    for (const model::CarriedFile& f : base.carried.files)
        if (f.name == 0) base_files.emplace(f.type_name, &f);
    for (const model::CarriedFile& f : map.carried.files) {
        if (f.name != 0) continue;   // the map's own file
        const auto found = base_files.find(f.type_name);
        if (found != base_files.end() && found->second->sha256 == f.sha256) continue;
        status.add(refusal("CHANGES.LEVEL_FILES", "This map holds level files that are not in the game level it starts from, such as those of a Quest level, and those can't be listed as changes."));
        break;
    }
    return status;
}

// ── Compare ─────────────────────────────────────────────────────────────────────────────────────────

class Comparison {
public:
    Comparison(const MapContent& base, const MapContent& map, std::span<const OtherLevel> others)
        : base_map_(base), map_(map), base_(base.doc), now_(map.doc), sources_(base_) {
        for (const OtherLevel& level : others) others_.emplace_back(level);
        std::set_union(base_.loose.begin(), base_.loose.end(), now_.loose.begin(), now_.loose.end(), std::back_inserter(list_.loose_systems));
        loose_.insert(list_.loose_systems.begin(), list_.loose_systems.end());
    }

    Result<ChangeList> run() {
        status_ = check_covered(base_map_, map_);
        if (!status_.ok()) return failed();
        resources();
        objects();
        slots();
        rows();
        if (!status_.ok()) return failed();
        const Result<u64> before = content_hash(base_map_);
        const Result<u64> after = content_hash(map_);
        for (const Result<u64>* hash : {&before, &after})
            for (const Diagnostic& d : hash->diagnostics()) status_.add(d);
        if (!status_.ok()) return failed();
        list_.base_hash = before.value();
        list_.result_hash = after.value();
        return Result<ChangeList>(std::move(list_));
    }

private:
    struct Other {
        explicit Other(const OtherLevel& from) : level(from), side(from.content.doc), sources(side) {}
        const OtherLevel& level;
        Side              side;
        CopySource        sources;
    };

    Result<ChangeList> failed() const {
        return Result<ChangeList>(std::vector<Diagnostic>(status_.diagnostics().begin(), status_.diagnostics().end()));
    }

    MapChange& add(ChangeArea area, ChangeOp op, u64 object = 0, u64 part = 0, u64 item = 0) {
        MapChange& c = list_.changes.emplace_back();
        c.area = area;
        c.op = op;
        c.object = object;
        c.part = part;
        c.item = item;
        c.from_game = in_game_object_;
        return c;
    }

    // ── Resources ──
    Bytes body_bytes(const model::Resource& r, const Side& side) {
        ByteWriter   w;
        const Status written = write_resource_body(w, r, side.resource_name);
        for (const Diagnostic& d : written.diagnostics()) status_.add(d);
        return w.take();
    }

    static bool same_shape(const model::OpaqueBody& a, const model::OpaqueBody& b) {
        return a.layout == b.layout && a.fields.size() == b.fields.size()
               && std::equal(a.fields.begin(), a.fields.end(), b.fields.begin(), [](const auto& x, const auto& y) { return x.id == y.id && x.kind == y.kind; });
    }

    void resources() {
        std::map<std::pair<u64, u64>, const model::Resource*> before;
        for (const model::Resource& r : base_map_.doc.resources) before.emplace(std::pair(static_cast<u64>(r.kind), static_cast<u64>(r.name)), &r);
        for (const model::Resource* r : model::resources_in_canonical_order(map_.doc)) {
            const u64  kind = static_cast<u64>(r->kind);
            const u64  name = static_cast<u64>(r->name);
            const auto was = before.find({kind, name});
            if (was == before.end()) {
                MapChange& c = add(ChangeArea::Resource, ChangeOp::Add, name, kind);
                Bytes      from;
                for (const Other& other : others_) {
                    const auto& held = other.level.content.doc.resources;
                    const auto  same = std::find_if(held.begin(), held.end(), [&](const model::Resource& x) { return x.kind == r->kind && x.name == r->name; });
                    if (same == held.end()) continue;
                    c.copies = true;
                    c.from_level = other.level.name;
                    from = body_bytes(*same, other.side);
                    break;
                }
                c.value = delta_between(from, body_bytes(*r, now_));
                continue;
            }
            const auto* a = std::get_if<model::OpaqueBody>(&was->second->body);
            const auto* b = std::get_if<model::OpaqueBody>(&r->body);
            if (a != nullptr && b != nullptr && same_shape(*a, *b)) {
                for (std::size_t i = 0; i < a->fields.size(); ++i) {
                    if (a->fields[i].bytes == b->fields[i].bytes) continue;
                    MapChange& c = add(ChangeArea::Table, ChangeOp::Change, name, kind, i);
                    c.field = static_cast<u32>(b->fields[i].id);
                    c.value = delta_between(a->fields[i].bytes, b->fields[i].bytes);
                }
            } else {
                const Bytes from = body_bytes(*was->second, base_);
                const Bytes to = body_bytes(*r, now_);
                if (from != to) add(ChangeArea::Resource, ChangeOp::Change, name, kind).value = delta_between(from, to);
            }
            before.erase(was);
        }
        for (const auto& [key, gone] : before) add(ChangeArea::Resource, ChangeOp::Remove, key.second, key.first);
    }

    // ── Objects ──
    void objects() {
        for (u64 nodeid : base_.nodeids())
            if (now_.actor(nodeid) == nullptr) add(ChangeArea::Object, ChangeOp::Remove, nodeid);
        const Actor nothing;
        for (u64 nodeid : now_.nodeids()) {
            const Actor& target = *now_.actor(nodeid);
            const Actor* start = base_.actor(nodeid);
            Other*       other = nullptr;
            in_game_object_ = false;
            if (start == nullptr) {
                const bool of_a_game_level = is_game_level_name(target.name);
                for (std::size_t i = 0; of_a_game_level && start == nullptr && i < others_.size(); ++i) {
                    other = &others_[i];
                    start = other->side.actor(nodeid);   // a kit's objects keep their identity where the map has none of it
                    if (start == nullptr || start->name != target.name) start = other->side.named(target.name);
                    if (start == nullptr) start = other->sources.object_like(target);
                }
                if (start == nullptr) other = nullptr;
                in_game_object_ = of_a_game_level && other == nullptr;
                if (start == nullptr) start = sources_.object_like(target);
                MapChange& c = add(ChangeArea::Object, ChangeOp::Add, nodeid);
                c.copies = start != nullptr;
                if (other != nullptr) c.from_level = other->level.name;
                if (start != nullptr) c.from_object = id_of(*start);
                else start = &nothing;
            }
            Actor in_kit;
            if (other != nullptr) {
                in_kit = *start;
                (void)kit_shapes_.bring(in_kit, other->level.content.doc);
                start = &in_kit;
            }
            object(*start, target, nodeid, other);
        }
        in_game_object_ = false;
    }

    // `other`: the level `start` is from; null for the base.
    void object(const Actor& start, const Actor& target, u64 nodeid, Other* other) {
        const Side& from_side = other != nullptr ? other->side : base_;
        for (ObjectPart part : kObjectParts) {
            if (part == ObjectPart::SceneRows && start.scene_rows.empty() && target.scene_rows.empty()) continue;
            const Bytes from = object_part(start, part, from_side.nodeid_of);
            const Bytes to = object_part(target, part, now_.nodeid_of);
            if (from == to) continue;
            MapChange& c = add(ChangeArea::ObjectPart, ChangeOp::Change, nodeid);
            c.field = static_cast<u32>(part);
            c.value = delta_between(from, to);
        }
        const bool same_components = start.components.size() == target.components.size()
                                     && std::equal(start.components.begin(), start.components.end(), target.components.begin(),
                                                   [](const auto& a, const auto& b) { return a.system == b.system && a.instance_name == b.instance_name; });
        if (same_components) {
            for (std::size_t i = 0; i < start.components.size(); ++i) component(start.components[i], target.components[i], nodeid);
            return;
        }
        for (const ComponentInstance* c : model::components_in_canonical_order(start))
            if (find_component(target, system_of(*c), id_of(*c)) == nullptr) add(ChangeArea::Component, ChangeOp::Remove, nodeid, system_of(*c), id_of(*c));
        const ComponentInstance nothing;
        for (const ComponentInstance* c : model::components_in_canonical_order(target)) {
            const ComponentInstance* from = find_component(start, system_of(*c), id_of(*c));
            if (from == nullptr) {
                const Actor* owner = &start;
                std::size_t  most = 0;
                for (const ComponentInstance& own : start.components) {
                    if (own.system != c->system) continue;
                    if (const std::size_t shared = shared_fields(own, *c) + 1; shared > most) {
                        most = shared;
                        from = &own;
                    }
                }
                Other* level = other;
                if (from == nullptr) std::tie(owner, from) = (other != nullptr ? other->sources : sources_).component_like(*c);
                for (std::size_t i = 0; other == nullptr && i < others_.size(); ++i) {
                    const auto [other_owner, like] = others_[i].sources.component_like(*c);
                    if (like == nullptr || (from != nullptr && shared_fields(*like, *c) <= shared_fields(*from, *c))) continue;
                    owner = other_owner;
                    from = like;
                    level = &others_[i];
                }
                MapChange& added = add(ChangeArea::Component, ChangeOp::Add, nodeid, system_of(*c), id_of(*c));
                added.copies = from != nullptr;
                if (from != nullptr && level != nullptr) added.from_level = level->level.name;
                if (from != nullptr) {
                    added.from_object = id_of(*owner);
                    added.from_item = id_of(*from);
                } else {
                    from = &nothing;
                }
            }
            component(*from, *c, nodeid);
        }
    }

    void component(const ComponentInstance& start, const ComponentInstance& target, u64 nodeid) {
        const bool ordered = !loose_.contains(system_of(target));
        const auto field = [&](FieldId id, const FieldValue* from, const FieldValue* to) {
            if (from != nullptr && to != nullptr && (same_value(*from, *to) || (ordered && id == slot_field_))) return;
            if ((to != nullptr ? to : from)->kind == registry::ValueKind::Ref)
                status_.add(refusal("CHANGES.REFERENCE", "An object of this map names one of its files in a way that can't be listed as a change yet."));
            MapChange& c = add(ChangeArea::Field, from == nullptr ? ChangeOp::Add : to == nullptr ? ChangeOp::Remove : ChangeOp::Change, nodeid, system_of(target), id_of(target));
            c.field = static_cast<u32>(id);
            if (to != nullptr) c.value = delta_between(from != nullptr ? field_bytes(*from) : Bytes{}, field_bytes(*to));
        };
        const bool same_fields = start.fields.size() == target.fields.size()
                                 && std::equal(start.fields.begin(), start.fields.end(), target.fields.begin(), [](const auto& a, const auto& b) { return a.first == b.first; });
        if (same_fields) {
            for (std::size_t i = 0; i < start.fields.size(); ++i) field(start.fields[i].first, &start.fields[i].second, &target.fields[i].second);
            return;
        }
        for (const auto& [id, value] : start.fields)
            if (find_field(target, id) == nullptr) field(id, &value, nullptr);
        for (const auto& [id, value] : model::fields_in_canonical_order(target)) field(id, find_field(start, id), value);
    }

    // ── Orders ──
    void slots() {
        for (const auto& [system, rows] : now_.slots) {
            if (loose_.contains(system)) continue;
            static const std::vector<SlotRow> none;
            const auto                        found = base_.slots.find(system);
            const std::vector<SlotRow>&       before = found == base_.slots.end() ? none : found->second;
            if (before.size() == rows.size() && std::equal(rows.begin(), rows.end(), before.begin(), [](const SlotRow& a, const SlotRow& b) { return a.same_row(b); })) continue;
            std::unordered_map<std::pair<u64, u64>, u32, RowKeyHash> slot_before;
            slot_before.reserve(before.size());
            for (const SlotRow& row : before) slot_before.emplace(std::pair(row.object, row.item), row.slot);
            std::vector<u32> was;
            was.reserve(rows.size());
            for (const SlotRow& row : rows) {
                const auto at = slot_before.find({row.object, row.item});
                was.push_back(at == slot_before.end() ? kNew : at->second);
            }
            const std::vector<bool> kept = kept_order(was);
            for (u32 i = 0; i < rows.size(); ++i)
                if (!kept[i]) add(ChangeArea::Component, ChangeOp::Place, rows[i].object, system, rows[i].item).at = i;
        }
    }

    void rows() {
        const Result<std::vector<RowTable>> before = rows_of(base_map_);
        const Result<std::vector<RowTable>> after = rows_of(map_);
        for (const auto* side : {&before, &after})
            for (const Diagnostic& d : side->diagnostics()) status_.add(d);
        if (!status_.ok()) return;
        for (std::size_t i = 0; i < after.value().size(); ++i) row_table(before.value()[i], after.value()[i]);
    }

    void row_table(const RowTable& before, const RowTable& after) {
        const auto row_change = [&](ChangeOp op, const std::string& key) -> MapChange& {
            MapChange& c = add(after.area, op);
            c.key = key;
            return c;
        };
        std::unordered_map<std::string_view, u32> place_before;
        for (u32 i = 0; i < before.rows.size(); ++i) place_before.emplace(before.rows[i].key, i);
        std::vector<u32>  was;
        std::vector<bool> still(before.rows.size());
        for (const Row& row : after.rows) {
            const auto found = place_before.find(row.key);
            was.push_back(found == place_before.end() ? kNew : found->second);
            if (found != place_before.end()) still[found->second] = true;
        }
        for (std::size_t i = 0; i < before.rows.size(); ++i)
            if (!still[i]) row_change(ChangeOp::Remove, before.rows[i].key);
        const std::vector<bool> kept = kept_order(was);
        for (u32 i = 0; i < after.rows.size(); ++i) {
            const Row& row = after.rows[i];
            if (was[i] != kNew) {
                const Row& from = before.rows[was[i]];
                if (from.bytes != row.bytes) row_change(ChangeOp::Change, row.key).value = delta_between(from.bytes, row.bytes);
                if (!kept[i]) row_change(ChangeOp::Place, row.key).at = i;
                continue;
            }
            const Row* from = after.area == ChangeArea::Light ? likest(before, row) : nullptr;
            MapChange& c = row_change(ChangeOp::Add, row.key);
            c.at = i;
            c.copies = from != nullptr;
            if (from != nullptr) c.from_key = from->key;
            c.value = delta_between(from != nullptr ? ByteView(from->bytes) : ByteView{}, row.bytes);
        }
    }

    // The base's row that ends in the same bytes most often: a light's engine values are the end of its row.
    static const Row* likest(const RowTable& table, const Row& row) {
        const Row*  best = nullptr;
        std::size_t most = row.bytes.size() / 2;
        for (const Row& other : table.rows) {
            const std::size_t length = std::min(other.bytes.size(), row.bytes.size());
            const std::size_t same = static_cast<std::size_t>(std::inner_product(row.bytes.end() - static_cast<std::ptrdiff_t>(length), row.bytes.end(),
                other.bytes.end() - static_cast<std::ptrdiff_t>(length), std::size_t{0}, std::plus<>{}, [](u8 a, u8 b) { return std::size_t{a == b}; }));
            if (same <= most) continue;
            most = same;
            best = &other;
        }
        return best;
    }

    const MapContent&       base_map_;
    const MapContent&       map_;
    Side                    base_;
    Side                    now_;
    CopySource              sources_;
    std::deque<Other>       others_;
    KitShapes               kit_shapes_;
    const FieldId           slot_field_ = codecs::slot_field();
    std::unordered_set<u64> loose_;
    bool                    in_game_object_ = false;
    ChangeList              list_;
    Status                  status_;
};

// ── Apply ───────────────────────────────────────────────────────────────────────────────────────────

// Far above what a map holds: more is damage, or meant to hang the editor.
constexpr std::size_t kMaxNameBytes = 1024;
constexpr std::size_t kMaxAdded = 100'000;    // objects, and resources
constexpr std::size_t kMaxInOne = 4096;       // components of an object, and fields of a component

u64 size_of(const ComponentInstance& c) {
    u64 size = sizeof c;
    for (const auto& field : c.fields) {
        size += sizeof field;
        if (const auto* bytes = std::get_if<Bytes>(&field.second.v)) size += bytes->size();
    }
    return size;
}
u64 size_of(const Actor& a) {
    u64 size = sizeof a + a.name.size();
    for (const ComponentInstance& c : a.components) size += size_of(c);
    return size;
}

class Application {
public:
    Application(const MapContent& base, const ChangeList& list, std::span<const OtherLevel> others) : base_(base.doc), others_(others), list_(list), out_(base) {
        for (std::size_t i = 0; i < out_.doc.actors.size(); ++i) {
            actor_at_.emplace(id_of(out_.doc.actors[i]), i);
            next_actor_ = std::max(next_actor_, static_cast<u32>(out_.doc.actors[i].id) + 1);
        }
        std::unordered_map<u32, u64> names;
        for (const model::Resource& r : out_.doc.resources) {
            names.emplace(static_cast<u32>(r.id), static_cast<u64>(r.name));
            next_resource_ = std::max(next_resource_, static_cast<u32>(r.id) + 1);
        }
        for (const model::Resource& r : out_.doc.resources) {
            std::vector<u64> refs;
            for (ResourceId id : body_refs(r.body)) {
                const auto found = names.find(static_cast<u32>(id));
                refs.push_back(found == names.end() ? 0 : found->second);
            }
            const auto key = resource_key(static_cast<u64>(r.kind), static_cast<u64>(r.name));
            resources_.emplace(key, Held{&r - out_.doc.resources.data(), std::move(refs)});
        }
    }

    Result<MapContent> run() {
        for (const MapChange& c : list_.changes) {
            if (apply(c)) continue;
            if (too_big_) return refuse<MapContent>("CHANGES.TOO_BIG", "The list of changes makes more than a map can hold, so it was not applied.");
            if (repeats_) return refuse<MapContent>("CHANGES.GAME_DATA", "The list of changes holds the game's own data as if it were a change, so it was not applied.");
            return refuse<MapContent>("CHANGES.DAMAGED", "The list of changes doesn't fit the game level it names, so it was not applied.");
        }
        if (!link_parents() || !renumber() || !rows()) return refuse<MapContent>("CHANGES.DAMAGED", "The list of changes is damaged, so it was not applied.");
        drop_removed();
        link_resources();
        if (Status set = set_rows(out_, tables_); !set.ok()) return Result<MapContent>(std::vector<Diagnostic>(set.diagnostics().begin(), set.diagnostics().end()));
        return Result<MapContent>(std::move(out_));
    }

    bool take_rows(const MapContent& base) {
        Result<std::vector<RowTable>> read = rows_of(base);
        if (!read.has_value()) return false;
        tables_ = std::move(read.value());
        base_tables_ = tables_;
        placed_rows_.resize(tables_.size());
        for (const RowTable& table : tables_) {
            auto& index = row_at_.emplace_back();
            for (std::size_t i = 0; i < table.rows.size(); ++i) index.emplace(table.rows[i].key, i);
        }
        base_row_at_ = row_at_;
        return true;
    }

private:
    struct Held {
        std::ptrdiff_t   at{};
        std::vector<u64> refs;   // the names of the resources its body points at
    };
    static std::pair<u64, u64> resource_key(u64 kind, u64 name) { return {kind, name}; }

    Actor* actor(u64 nodeid) {
        const auto found = actor_at_.find(nodeid);
        return found == actor_at_.end() ? nullptr : &out_.doc.actors[found->second];
    }
    const Document* source_level(const std::string& name) const {
        if (name.empty()) return &base_;
        const auto found = std::find_if(others_.begin(), others_.end(), [&](const OtherLevel& o) { return o.name == name; });
        return found == others_.end() ? nullptr : &found->content.doc;
    }
    const Actor* source_actor(const MapChange& c) {
        const Document* doc = source_level(c.from_level);
        if (doc == nullptr) return nullptr;
        auto& at = source_at_[c.from_level];
        if (at.empty())
            for (std::size_t i = 0; i < doc->actors.size(); ++i) at.emplace(id_of(doc->actors[i]), i);
        const auto found = at.find(c.from_object);
        return found == at.end() ? nullptr : &doc->actors[found->second];
    }

    // Counts what the list makes this build or copy.
    bool spend(u64 bytes) {
        if (bytes > kMaxBuiltBytes - built_) too_big_ = true;
        else built_ += bytes;
        return !too_big_;
    }
    bool within(std::size_t count, std::size_t most) {
        if (count > most) too_big_ = true;
        return !too_big_;
    }

    // The entry's new value. An entry that gives back the value it starts from is no change: it could only bring the
    // game's own data along.
    std::optional<Bytes> value_of(ByteView from, const MapChange& c) {
        for (const model::DeltaOp& op : c.value.ops)
            if (!spend(op.length)) return std::nullopt;
        std::optional<Bytes> to = rebuild(from, c.value);
        repeats_ = to && c.op == ChangeOp::Change && std::equal(to->begin(), to->end(), from.begin(), from.end());
        return repeats_ ? std::nullopt : std::move(to);
    }

    bool apply(const MapChange& c) {
        switch (c.area) {
            case ChangeArea::Object: return object(c);
            case ChangeArea::ObjectPart: return part(c);
            case ChangeArea::Component: return component(c);
            case ChangeArea::Field: return field(c);
            case ChangeArea::Resource: return resource(c);
            case ChangeArea::Table: return table(c);
            default: return row(c);
        }
    }

    bool object(const MapChange& c) {
        if (c.op == ChangeOp::Remove) {
            const auto found = actor_at_.find(c.object);
            if (found == actor_at_.end()) return false;
            removed_actors_.insert(found->second);
            actor_at_.erase(found);
            return true;
        }
        if (c.op != ChangeOp::Add || actor_at_.contains(c.object)) return false;
        const Actor* from = c.copies ? source_actor(c) : nullptr;
        if (c.copies && from == nullptr) return false;
        if (!within(++added_objects_, kMaxAdded) || (from != nullptr && !spend(size_of(*from)))) return false;
        Actor added = from != nullptr ? *from : Actor{};
        if (!c.from_level.empty() && added.parent) {
            // The parent's id means nothing here; its nodeid does.
            const Document* level = source_level(c.from_level);
            const auto      owner = std::find_if(level->actors.begin(), level->actors.end(), [&](const Actor& x) { return x.id == *added.parent; });
            if (owner == level->actors.end()) return false;
            parents_[c.object] = id_of(*owner);
            added.parent.reset();
        }
        if (!c.from_level.empty() && !spend(kit_shapes_.bring(added, *source_level(c.from_level)))) return false;
        added.id = static_cast<ActorId>(next_actor_++);
        added.nodeid = static_cast<ActorNameHash>(c.object);
        actor_at_.emplace(c.object, out_.doc.actors.size());
        out_.doc.actors.push_back(std::move(added));
        return true;
    }

    bool part(const MapChange& c) {
        Actor* a = actor(c.object);
        if (a == nullptr || c.op != ChangeOp::Change || c.field > static_cast<u32>(ObjectPart::SceneNode)) return false;
        const auto                 what = static_cast<ObjectPart>(c.field);
        Bytes                      from = object_part(*a, what, base_nodeids());
        if (const auto held = parents_.find(c.object); what == ObjectPart::Parent && held != parents_.end()) {
            ByteWriter w;
            if (held->second) w.u64v(*held->second);
            from = w.take();
        }
        const std::optional<Bytes> bytes = value_of(from, c);
        if (!bytes || (what == ObjectPart::Name && !within(bytes->size(), kMaxNameBytes))) return false;
        if (what != ObjectPart::Parent) return set_object_part(*a, what, *bytes);
        ByteReader r(*bytes);
        parents_[c.object] = bytes->empty() ? std::nullopt : std::optional(r.u64v());
        return r.ok() && r.exhausted();
    }

    const std::unordered_map<u32, u64>& base_nodeids() {
        if (base_nodeids_.empty())
            for (const Actor& a : base_.actors) base_nodeids_.emplace(static_cast<u32>(a.id), id_of(a));
        return base_nodeids_;
    }

    bool component(const MapChange& c) {
        Actor* a = actor(c.object);
        if (a == nullptr) return false;
        const auto found = std::find_if(a->components.begin(), a->components.end(), [&](const ComponentInstance& x) { return system_of(x) == c.part && id_of(x) == c.item; });
        if (c.op == ChangeOp::Place) return found != a->components.end() && placed_slots_[c.part].emplace(std::pair(c.object, c.item), c.at).second;
        if (c.op == ChangeOp::Remove) {
            if (found == a->components.end()) return false;
            a->components.erase(found);
            return true;
        }
        if (c.op != ChangeOp::Add || found != a->components.end() || !within(a->components.size() + 1, kMaxInOne)) return false;
        ComponentInstance added;
        if (c.copies) {
            const Actor*             owner = source_actor(c);
            const ComponentInstance* from = owner != nullptr ? find_component(*owner, c.part, c.from_item) : nullptr;
            if (from == nullptr || !spend(size_of(*from))) return false;
            added = *from;
        }
        added.system = static_cast<CsNameHash>(c.part);
        added.instance_name = static_cast<Symbol64>(c.item);
        a->components.push_back(std::move(added));
        return true;
    }

    bool field(const MapChange& c) {
        Actor* a = actor(c.object);
        if (a == nullptr) return false;
        const auto comp = std::find_if(a->components.begin(), a->components.end(), [&](const ComponentInstance& x) { return system_of(x) == c.part && id_of(x) == c.item; });
        if (comp == a->components.end()) return false;
        const auto id = static_cast<FieldId>(c.field);
        const auto held = std::find_if(comp->fields.begin(), comp->fields.end(), [&](const auto& f) { return f.first == id; });
        if ((held == comp->fields.end()) != (c.op == ChangeOp::Add)) return false;
        if (c.op == ChangeOp::Remove) {
            comp->fields.erase(held);
            return true;
        }
        const std::optional<Bytes> bytes = value_of(c.op == ChangeOp::Add ? Bytes{} : field_bytes(held->second), c);
        if (!bytes) return false;
        ByteReader r(*bytes);
        FieldValue value;
        if (!read_snapshot_value(r, value) || !r.exhausted()) return false;
        const bool                               same_kind = held != comp->fields.end() && value.kind == held->second.kind;
        const std::optional<registry::ValueKind> listed = model::field_kind(comp->system, id);
        if (!same_kind && (listed ? value.kind != *listed : c.op == ChangeOp::Change)) return false;
        if (!within(comp->fields.size(), kMaxInOne)) return false;
        if (c.op == ChangeOp::Add) comp->fields.emplace_back(id, std::move(value));
        else held->second = std::move(value);
        return true;
    }

    bool resource(const MapChange& c) {
        const auto key = resource_key(c.part, c.object);
        const auto found = resources_.find(key);
        if ((found == resources_.end()) != (c.op == ChangeOp::Add) || c.part > static_cast<u64>(model::ResourceKind::ParticleEffectEdit)) return false;
        if (c.op == ChangeOp::Remove) {
            removed_resources_.insert(found->second.at);
            resources_.erase(found);
            return true;
        }
        Bytes from;
        if (c.op == ChangeOp::Change) {
            if (resource_names_.empty())
                for (const model::Resource& r : base_.resources) resource_names_.emplace(static_cast<u32>(r.id), static_cast<u64>(r.name));
            ByteWriter w;
            if (!write_resource_body(w, out_.doc.resources[found->second.at], resource_names_).ok()) return false;
            from = w.take();
        } else {
            if (!within(++added_resources_, kMaxAdded)) return false;
            if (c.copies) {
                const Document* level = source_level(c.from_level);
                if (level == nullptr) return false;
                const auto same = std::find_if(level->resources.begin(), level->resources.end(),
                                               [&](const model::Resource& r) { return static_cast<u64>(r.kind) == c.part && static_cast<u64>(r.name) == c.object; });
                if (same == level->resources.end()) return false;
                std::unordered_map<u32, u64>& names = names_in_[c.from_level];
                if (names.empty())
                    for (const model::Resource& r : level->resources) names.emplace(static_cast<u32>(r.id), static_cast<u64>(r.name));
                ByteWriter w;
                if (!write_resource_body(w, *same, names).ok()) return false;
                from = w.take();
            }
            model::Resource& added = out_.doc.resources.emplace_back();
            added.id = static_cast<ResourceId>(next_resource_++);
            added.kind = static_cast<model::ResourceKind>(c.part);
            added.name = static_cast<ResourceNameHash>(c.object);
        }
        Held& held = c.op == ChangeOp::Change ? found->second : resources_.emplace(key, Held{static_cast<std::ptrdiff_t>(out_.doc.resources.size()) - 1, {}}).first->second;
        const std::optional<Bytes> bytes = spend(from.size()) ? value_of(from, c) : std::nullopt;
        if (!bytes) return false;
        ByteReader           r(*bytes);
        model::ModelFragment body;
        held.refs.clear();
        if (!read_resource_body(r, static_cast<model::ResourceKind>(c.part), body, held.refs) || !r.exhausted()) return false;
        out_.doc.resources[held.at].body = std::move(body);
        return true;
    }

    bool table(const MapChange& c) {
        const auto found = resources_.find(resource_key(c.part, c.object));
        if (found == resources_.end() || c.op != ChangeOp::Change) return false;
        auto* body = std::get_if<model::OpaqueBody>(&out_.doc.resources[found->second.at].body);
        if (body == nullptr || c.item >= body->fields.size() || static_cast<u32>(body->fields[c.item].id) != c.field) return false;
        std::optional<Bytes> bytes = value_of(body->fields[c.item].bytes, c);
        if (!bytes) return false;
        body->fields[c.item].bytes = std::move(*bytes);
        return true;
    }

    // Rows added or moved are put in place once all are known; until then `tables_` holds the base's order.
    bool row(const MapChange& c) {
        const std::size_t t = static_cast<std::size_t>(c.area) - static_cast<std::size_t>(ChangeArea::Light);
        if (t >= tables_.size()) return false;
        auto&      rows = tables_[t].rows;
        const auto found = row_at_[t].find(c.key);
        if (c.op == ChangeOp::Add) {
            if (found != row_at_[t].end()) return false;
            ByteView from;
            if (c.copies) {
                const auto at = base_row_at_[t].find(c.from_key);
                if (at == base_row_at_[t].end()) return false;
                from = base_tables_[t].rows[at->second].bytes;
            }
            std::optional<Bytes> bytes = value_of(from, c);
            if (!bytes) return false;
            row_at_[t].emplace(c.key, rows.size());
            placed_rows_[t].emplace(rows.size(), c.at);
            rows.push_back({c.key, std::move(*bytes)});
            return true;
        }
        if (found == row_at_[t].end()) return false;
        if (c.op == ChangeOp::Place) return placed_rows_[t].emplace(found->second, c.at).second;
        if (c.op == ChangeOp::Remove) {
            placed_rows_[t].insert_or_assign(found->second, kNew);
            row_at_[t].erase(found);
            return true;
        }
        std::optional<Bytes> bytes = value_of(rows[found->second].bytes, c);
        if (bytes) rows[found->second].bytes = std::move(*bytes);
        return bytes.has_value();
    }

    bool link_parents() {
        for (const auto& [nodeid, parent] : parents_) {
            Actor* a = actor(nodeid);
            if (a == nullptr) return false;
            a->parent.reset();
            if (!parent) continue;
            const Actor* owner = actor(*parent);
            if (owner == nullptr) return false;
            a->parent = owner->id;
        }
        return true;
    }

    // Each ordered system's rows, those not placed in the order their slots still say, become 0..n-1 again.
    bool renumber() {
        const FieldId                                             slot_field = codecs::slot_field();
        const std::unordered_set<u64>                             loose(list_.loose_systems.begin(), list_.loose_systems.end());
        std::unordered_map<u64, std::vector<u32*>>                rest;
        std::unordered_map<u64, std::vector<std::pair<u32, u32*>>> placed;
        for (const auto& [nodeid, at] : actor_at_) {
            for (ComponentInstance& c : out_.doc.actors[at].components) {
                if (loose.contains(system_of(c))) continue;
                const auto slot = std::find_if(c.fields.begin(), c.fields.end(), [&](const auto& f) { return f.first == slot_field; });
                u32*       value = slot == c.fields.end() ? nullptr : std::get_if<u32>(&slot->second.v);
                if (value == nullptr) continue;
                const auto system = placed_slots_.find(system_of(c));
                if (system != placed_slots_.end()) {
                    if (const auto found = system->second.find({nodeid, id_of(c)}); found != system->second.end()) {
                        placed[system_of(c)].emplace_back(found->second, value);
                        continue;
                    }
                }
                rest[system_of(c)].push_back(value);
            }
        }
        for (const auto& [system, rows] : placed) rest.try_emplace(system);
        for (auto& [system, rows] : rest) {
            std::sort(rows.begin(), rows.end(), [](const u32* a, const u32* b) { return *a < *b; });
            const auto order = in_order(std::move(rows), std::move(placed[system]));
            if (!order) return false;
            for (std::size_t i = 0; i < order->size(); ++i) *(*order)[i] = static_cast<u32>(i);
        }
        return true;
    }

    bool rows() {
        for (std::size_t t = 0; t < tables_.size(); ++t) {
            std::vector<Row>                 rest;
            std::vector<std::pair<u32, Row>> placed;
            for (std::size_t i = 0; i < tables_[t].rows.size(); ++i) {
                Row&       row = tables_[t].rows[i];
                const auto at = placed_rows_[t].find(i);
                if (at == placed_rows_[t].end()) rest.push_back(std::move(row));
                else if (at->second != kNew) placed.emplace_back(at->second, std::move(row));
            }
            auto order = in_order(std::move(rest), std::move(placed));
            if (!order) return false;
            tables_[t].rows = std::move(*order);
        }
        return true;
    }

    void drop_removed() {
        std::size_t at = 0;
        std::erase_if(out_.doc.actors, [&](const Actor&) { return removed_actors_.contains(at++); });
    }

    void link_resources() {
        std::unordered_map<u64, ResourceId> id_of_name;
        for (const auto& [key, held] : resources_) id_of_name.emplace(key.second, out_.doc.resources[held.at].id);
        for (const auto& [key, held] : resources_) {
            if (held.refs.empty()) continue;
            std::vector<ResourceId> ids;
            for (u64 name : held.refs) {
                const auto found = id_of_name.find(name);
                ids.push_back(name == 0 || found == id_of_name.end() ? ResourceId{0} : found->second);
            }
            set_body_refs(out_.doc.resources[held.at].body, ids);
        }
        std::ptrdiff_t at = 0;
        std::erase_if(out_.doc.resources, [&](const model::Resource&) { return removed_resources_.contains(at++); });
        model::adopt_orphaned_copies(out_.doc.resources);
    }

    const Document&                                  base_;
    std::span<const OtherLevel>                      others_;
    KitShapes                                        kit_shapes_;
    const ChangeList&                                list_;
    MapContent                                       out_;
    std::unordered_map<u64, std::size_t>             actor_at_;   // live actors, by nodeid
    std::map<std::string, std::unordered_map<u64, std::size_t>> source_at_;   // by level: its objects, by nodeid
    std::map<std::string, std::unordered_map<u32, u64>> names_in_;   // by level: its resources' names, by id
    u64                                              built_ = 0;
    bool                                             too_big_ = false;
    std::size_t                                      added_objects_ = 0, added_resources_ = 0;
    bool                                             repeats_ = false;
    std::unordered_map<u32, u64>                     base_nodeids_;
    std::unordered_set<std::size_t>                  removed_actors_;
    std::unordered_map<u64, std::optional<u64>>      parents_;
    std::map<std::pair<u64, u64>, Held>              resources_;   // live ones, by kind and name
    std::unordered_set<std::ptrdiff_t>               removed_resources_;
    std::unordered_map<u32, u64>                     resource_names_;
    u32                                              next_actor_ = 1;
    u32                                              next_resource_ = 1;
    std::unordered_map<u64, std::unordered_map<std::pair<u64, u64>, u32, RowKeyHash>> placed_slots_;   // by system
    std::vector<RowTable>                            tables_, base_tables_;
    std::vector<std::unordered_map<std::string, std::size_t>> row_at_, base_row_at_;
    std::vector<std::unordered_map<std::size_t, u32>> placed_rows_;   // kNew: removed
};

}  // namespace

ChangeSource change_source(const MapChange& c) noexcept {
    if (c.op == ChangeOp::Place) return ChangeSource::Order;
    if (c.value.literals.empty()) return ChangeSource::Base;
    if (c.from_game) return ChangeSource::Game;
    const bool table = c.area == ChangeArea::Table || (c.area == ChangeArea::Resource && c.part == static_cast<u64>(model::ResourceKind::Opaque));
    return table ? ChangeSource::Table : ChangeSource::User;
}

Result<u64> content_hash(const MapContent& map) {
    const Result<Bytes>                 snapshot = write_snapshot(map.doc, map.settings);
    const Result<std::vector<RowTable>> tables = rows_of(map);
    if (!snapshot.has_value() || !tables.has_value()) {
        Result<u64> failed(std::vector<Diagnostic>(snapshot.diagnostics().begin(), snapshot.diagnostics().end()));
        for (const Diagnostic& d : tables.diagnostics()) failed.add(d);
        return failed;
    }
    ByteWriter w;
    w.u64v(model::field_hash(snapshot.value()));
    w.u64v(map.level_script_host.value_or(0));
    for (const RowTable& table : tables.value()) {
        if (table.area < ChangeArea::Script) continue;   // in the snapshot
        w.u64v(table.rows.size());
        for (const Row& row : table.rows) {
            w.str(row.key);
            w.u64v(model::field_hash(row.bytes));
        }
    }
    return Result<u64>(model::field_hash(w.bytes()));
}

Result<ChangeList> compare_maps(const MapContent& base, const MapContent& map, std::span<const OtherLevel> others) { return Comparison(base, map, others).run(); }

Result<MapContent> apply_changes(const MapContent& base, const ChangeList& list, std::span<const OtherLevel> others) {
    const Result<u64> held = content_hash(base);
    if (!held.has_value()) return Result<MapContent>(std::vector<Diagnostic>(held.diagnostics().begin(), held.diagnostics().end()));
    if (held.value() != list.base_hash)
        return refuse<MapContent>("CHANGES.OTHER_BASE", "These changes were made on another version of the game level, so they can't be applied to this one.");
    Application application(base, list, others);
    if (!application.take_rows(base)) return refuse<MapContent>("CHANGES.DAMAGED", "The game level these changes start from can't be read.");
    Result<MapContent> made = application.run();
    if (!made.has_value()) return made;

    // Through the reader every project file takes, so a list can't make a document the model's own laws refuse.
    MapContent&         out = made.value();
    const Result<Bytes> written = write_snapshot(out.doc, out.settings);
    if (!written.has_value()) return Result<MapContent>(std::vector<Diagnostic>(written.diagnostics().begin(), written.diagnostics().end()));
    Result<Snapshot> read = read_snapshot(written.value());
    if (!read.has_value() || !read.ok()) return Result<MapContent>(std::vector<Diagnostic>(read.diagnostics().begin(), read.diagnostics().end()));
    out.doc = std::move(read.value().doc);
    out.doc.identity.self = IdentityFactory::mint(out.settings.level_name);
    out.doc.identity.parent = out.settings.parent_level_name ? IdentityFactory::mint(*out.settings.parent_level_name) : IdentityFactory::null_token();
    const Result<u64> result = content_hash(out);
    if (!result.has_value() || result.value() != list.result_hash)
        return refuse<MapContent>("CHANGES.RESULT", "The list of changes doesn't give the map it was made from, so nothing was applied.");
    if (const Status covered = check_covered(base, out); !covered.ok())
        return Result<MapContent>(std::vector<Diagnostic>(covered.diagnostics().begin(), covered.diagnostics().end()));
    return made;
}

std::vector<u64> repeated_base_bytes(const MapContent& base, const ChangeList& list, std::span<const OtherLevel> others, std::span<const model::MeshBody> own_shapes) {
    constexpr std::size_t kWindow = 32;
    // Filler, such as zeros or one repeated number, belongs to nobody.
    const auto            plain = [](ByteView w) { return std::equal(w.begin() + 8, w.end(), w.begin()); };
    const auto            hash = [](ByteView w) {
        u64 words[kWindow / 8];
        std::memcpy(words, w.data(), kWindow);
        u64 h = 0;
        for (const u64 word : words) h = (std::rotl(h, 23) ^ word) * 0x9E3779B97F4A7C15ull;
        return (h ^ (h >> 32)) | 1;   // 0 marks a free place
    };
    // A level holds millions of windows, and a set of nodes takes over a second to fill.
    std::vector<u64> known(1 << 20);
    std::size_t      held = 0;
    const auto       place_of = [&](u64 h) {
        std::size_t at = (h >> 1) & (known.size() - 1);
        while (known[at] != 0 && known[at] != h) at = (at + 1) & (known.size() - 1);
        return at;
    };
    const auto learn = [&](ByteView bytes) {
        for (std::size_t at = 0; at + kWindow <= bytes.size(); at += kWindow) {
            const ByteView w = bytes.subspan(at, kWindow);
            if (plain(w)) continue;
            const u64 h = hash(w);
            if (u64& place = known[place_of(h)]; place == 0) {
                place = h;
                ++held;
            }
            if (held * 2 < known.size()) continue;
            std::vector<u64> small(known.size() * 2);
            known.swap(small);
            for (const u64 old : small)
                if (old != 0) known[place_of(old)] = old;
        }
    };
    const auto learn_level = [&](const Document& doc) {
        for (const model::Resource& r : doc.resources)
            if (const auto* body = std::get_if<model::OpaqueBody>(&r.body))
                for (const model::OpaqueRawField& f : body->fields) learn(f.bytes);
        for (const Actor& a : doc.actors)
            for (const ComponentInstance& c : a.components)
                for (const auto& [id, value] : c.fields)
                    if (const auto* bytes = std::get_if<Bytes>(&value.v)) learn(*bytes);
        for (const model::SceneLight& light : doc.lights) learn(light.row);
    };
    learn_level(base.doc);
    for (const OtherLevel& other : others) learn_level(other.content.doc);

    // At every offset: where the scan below meets one depends on what stands before it.
    std::unordered_set<u64> own;   // only those the game holds too: the rest never counts, and all of them take 700 MB
    const auto              learn_own = [&](const auto& values) {
        const std::span<const std::byte> raw = std::as_bytes(std::span(values));
        const ByteView                   bytes(reinterpret_cast<const u8*>(raw.data()), raw.size());
        for (std::size_t at = 0; at + kWindow <= bytes.size(); ++at) {
            const u64 h = hash(bytes.subspan(at, kWindow));
            if (known[place_of(h)] != 0) own.insert(h);
        }
    };
    for (const model::MeshBody& shape : own_shapes) {
        learn_own(shape.positions);
        learn_own(shape.normals);
        learn_own(shape.tangents);
        learn_own(shape.uv0);
        learn_own(shape.uv1_lightmap);
        learn_own(shape.indices);
    }

    std::vector<u64> repeated;
    repeated.reserve(list.changes.size());
    for (const MapChange& c : list.changes) {
        u64         found = 0;
        std::size_t start = 0;
        const bool  own_model = !own.empty() && c.area == ChangeArea::Resource && c.part == static_cast<u64>(model::ResourceKind::Mesh);
        for (const model::DeltaOp& op : c.value.ops) {
            if (op.from != model::kDeltaLiteral) continue;
            const ByteView run = ByteView(c.value.literals).subspan(start, op.length);
            for (std::size_t at = 0; at + kWindow <= run.size();) {
                const ByteView w = run.subspan(at, kWindow);
                const u64      h = hash(w);
                const bool     hit = !plain(w) && known[place_of(h)] != 0 && !(own_model && own.contains(h));
                if (hit) found += kWindow;
                at += hit ? kWindow : 1;
            }
            start += op.length;
        }
        repeated.push_back(found);
    }
    return repeated;
}

Status check_origin(const MapContent& base, const ChangeList& list, std::span<const OtherLevel> others, std::span<const model::MeshBody> own_shapes) {
    // Default values and counting numbers of an edited table repeat in short stretches; a game table doesn't stay below this.
    constexpr u64 kMostRepeated = 1024;
    const auto    refused = [](std::string what) {
        return Status({refusal("CHANGES.GAME_DATA", "This map can't be shared as changes: " + std::move(what) + " would bring the game's own data along.")});
    };
    std::unordered_map<u64, std::string> added;   // the name each added object starts with, then the one it has
    std::unordered_map<u64, const std::string*> base_names;
    for (const Actor& a : base.doc.actors) base_names.emplace(id_of(a), &a.name);
    for (const MapChange& c : list.changes) {
        if (c.area == ChangeArea::Object && c.op == ChangeOp::Add && c.from_level.empty()) {
            const auto from = c.copies ? base_names.find(c.from_object) : base_names.end();
            added.emplace(c.object, from == base_names.end() ? std::string() : *from->second);
        }
        if (c.area != ChangeArea::ObjectPart || c.field != static_cast<u32>(ObjectPart::Name)) continue;
        const auto object = added.find(c.object);
        if (object == added.end()) continue;
        const std::string& from = object->second;
        u64                length = 0;
        for (const model::DeltaOp& op : c.value.ops) {
            if (op.length > kMaxNameBytes - length) return Status({refusal("CHANGES.TOO_BIG", "The name of an object in this map is longer than " + std::to_string(kMaxNameBytes) + " letters, which is more than a name can have.")});
            length += op.length;
        }
        const std::optional<Bytes> name = rebuild(ByteView(reinterpret_cast<const u8*>(from.data()), from.size()), c.value);
        if (!name) return refused("a damaged entry");
        object->second.assign(name->begin(), name->end());
    }
    for (const auto& [nodeid, name] : added)
        if (is_game_level_name(name)) return refused("the object \"" + persistence::shown_actor_name(name) + "\", which is from another level of the game,");

    const std::vector<u64> repeated = repeated_base_bytes(base, list, others, own_shapes);
    for (std::size_t i = 0; i < repeated.size(); ++i) {
        if (repeated[i] < kMostRepeated) continue;
        const MapChange& c = list.changes[i];
        if (c.area == ChangeArea::Resource && c.part == static_cast<u64>(model::ResourceKind::Mesh))
            return Status({refusal("CHANGES.GAME_DATA", "This map can't be shared as a small file: a model in it holds the same numbers as a table of the game level (" + std::to_string(repeated[i]) +
                                                            " bytes). Build it from block-out shapes instead.")});
        return Status({refusal("CHANGES.GAME_DATA", "This map can't be shared as a small file: it would hold a copy of a table of the game level (" + std::to_string(repeated[i]) +
                                                        " bytes). Cutting a model from the game does this: put the game's model back first.")});
    }
    return {};
}

}  // namespace echo::persist
