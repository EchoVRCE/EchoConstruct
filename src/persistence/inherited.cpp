#include <algorithm>
#include <cmath>
#include <echo/persistence/inherited.hpp>
#include <echo/persistence/stock_scripts.hpp>

#include <echo/codecs/cr_ownership.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/level_table_patches.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/nested_access.hpp>
#include <echo/document-model/validate.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/persistence/minted_name.hpp>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <unordered_map>
#include <unordered_set>

#include "edit_journal.hpp"
#include "journal_entry.hpp"
#include "parked_rows.hpp"

namespace echo::persist {
namespace {

using model::ComponentInstance;
using model::Document;

Result<AuthoredCommand> refuse(const char* code, std::string message) {
    return Result<AuthoredCommand>(std::vector<Diagnostic>{{Severity::Blocking, code, std::move(message), {}, {}}});
}

// The shape a hull's planes enclose is what the zone means; planes that are not unit length and a box that is not
// the corners' bounds are bookkeeping, so they are redone instead of refused. False: the planes enclose nothing
// (or a normal is zero), which only the author can fix. Uses sound_hull_law's corner rule and tolerance.
bool tidy_sound_hull(codecs::SoundVolumeHull& hull) {
    using Point = std::array<double, 3>;
    for (codecs::SoundPlane& plane : hull.planes) {
        const double length = std::sqrt(double(plane[0]) * plane[0] + double(plane[1]) * plane[1] + double(plane[2]) * plane[2]);
        if (length < 1e-9) return false;
        for (f32& v : plane) v = static_cast<f32>(v / length);
    }
    const auto cross = [](const codecs::SoundPlane& a, const codecs::SoundPlane& b) {
        return Point{double(a[1]) * b[2] - double(a[2]) * b[1], double(a[2]) * b[0] - double(a[0]) * b[2],
                     double(a[0]) * b[1] - double(a[1]) * b[0]};
    };
    constexpr double kTol = 2e-2;
    Point lo{1e30, 1e30, 1e30}, hi{-1e30, -1e30, -1e30};
    std::size_t corners = 0;
    const std::size_t n = hull.planes.size();
    for (std::size_t a = 0; a < n; ++a) {
        for (std::size_t b = a + 1; b < n; ++b) {
            for (std::size_t c = b + 1; c < n; ++c) {
                const codecs::SoundPlane& A = hull.planes[a];
                const codecs::SoundPlane& B = hull.planes[b];
                const codecs::SoundPlane& C = hull.planes[c];
                const Point bc = cross(B, C), ca = cross(C, A), ab = cross(A, B);
                const double det = A[0] * bc[0] + A[1] * bc[1] + A[2] * bc[2];
                if (std::fabs(det) < 1e-9) continue;
                Point p;
                for (int k = 0; k < 3; ++k) p[k] = (A[3] * bc[k] + B[3] * ca[k] + C[3] * ab[k]) / det;
                const bool inside = std::all_of(hull.planes.begin(), hull.planes.end(), [&](const codecs::SoundPlane& pl) {
                    return pl[0] * p[0] + pl[1] * p[1] + pl[2] * p[2] - pl[3] <= kTol;
                });
                if (!inside) continue;
                ++corners;
                for (int k = 0; k < 3; ++k) {
                    lo[k] = std::min(lo[k], p[k]);
                    hi[k] = std::max(hi[k], p[k]);
                }
            }
        }
    }
    if (corners < 4) return false;
    hull.bounds.min = {static_cast<f32>(lo[0]), static_cast<f32>(lo[1]), static_cast<f32>(lo[2])};
    hull.bounds.max = {static_cast<f32>(hi[0]), static_cast<f32>(hi[1]), static_cast<f32>(hi[2])};
    return true;
}

const codecs::CrEmitter* emitter_of(InheritedSound which) {
    const std::string_view table = inherited_sound_table(which);
    for (const codecs::CrEmitter& e : codecs::cr_emitters()) {
        if (e.type_name == table) return &e;
    }
    return nullptr;
}

// The nodeids the level's CScriptCR rows name in their actordata: a script plays sounds on these actors too
// (a spawn point's script on its locator's ncaSound).
std::unordered_set<u64> script_named_actors(const Document& doc) {
    std::unordered_set<u64> named;
    const codecs::CrEmitter* script = nullptr;
    for (const codecs::CrEmitter& e : codecs::cr_emitters()) {
        if (e.type_name == "CScriptCRWin10") script = &e;
    }
    if (script == nullptr) return named;
    const Result<model::NestedFieldRef> column = model::NestedAccess::resolve(script->system, "actordata", "actor_name");
    if (!column.has_value()) return named;
    for (const model::Actor& a : doc.actors) {
        for (const ComponentInstance& c : a.components) {
            if (c.system != script->system) continue;
            for (const model::FieldValue* v : model::NestedAccess::read(c, column.value())) {
                if (const u64* name = std::get_if<u64>(&v->v)) named.insert(*name);
            }
        }
    }
    return named;
}

const u32* slot_of(const ComponentInstance& c) {
    for (const auto& [id, value] : c.fields) {
        if (id == codecs::slot_field()) return std::get_if<u32>(&value.v);
    }
    return nullptr;
}

model::FieldValue u32_field(u32 v) {
    model::FieldValue f;
    f.kind = registry::ValueKind::U32;
    f.v = v;
    return f;
}

constexpr std::string_view kRemoveKind = "sound.inherited.remove";

class RemoveSoundRowsCommand final : public model::Command {
public:
    struct Removed    { ActorId actor; u64 nodeid; ComponentInstance row; };
    struct SlotChange { ActorId actor; u64 nodeid; Symbol64 instance; u32 before, after; };

    CsNameHash              system{};
    std::vector<Removed>    removed;
    std::vector<SlotChange> slots;
    std::string             text;

    void apply(model::DocumentEditor& ed) override {
        for (const Removed& r : removed) ed.remove_component(r.actor, system, r.row.instance_name);
        shift(ed, true);
    }

    void revert(model::DocumentEditor& ed) override {
        shift(ed, false);
        for (const Removed& r : removed) {
            ed.create_component(r.actor, system, r.row.instance_name);
            for (const auto& [id, value] : r.row.fields) ed.set_field(r.actor, system, r.row.instance_name, id, value);
        }
    }

    std::string label() const override { return text; }
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override {
        std::size_t bytes = sizeof(*this) + slots.size() * sizeof(SlotChange);
        for (const Removed& r : removed) bytes += sizeof(r) + r.row.fields.size() * sizeof(r.row.fields[0]);
        return bytes;
    }

private:
    void shift(model::DocumentEditor& ed, bool forward) {
        for (const SlotChange& s : slots) {
            ed.set_field(s.actor, system, s.instance, codecs::slot_field(), u32_field(forward ? s.after : s.before));
        }
    }
};

// Payload: label, system, then per actor its removed rows (the parked-rows codec, slots included),
// then the slot changes. Actors are named by nodeid so a reopened project re-hosts the entry.
std::vector<u8> encode_remove(const RemoveSoundRowsCommand& cmd) {
    ByteWriter w;
    w.str(cmd.text);
    w.u64v(static_cast<u64>(cmd.system));
    std::vector<ParkedRows> owners;
    for (const RemoveSoundRowsCommand::Removed& r : cmd.removed) {
        if (owners.empty() || static_cast<u64>(owners.back().owner) != r.nodeid) {
            owners.push_back({static_cast<ActorNameHash>(r.nodeid), {}, {}});
        }
        owners.back().rows.push_back(r.row);
    }
    w.u32v(static_cast<u32>(owners.size()));
    for (const ParkedRows& o : owners) w.blob(*encode_parked_rows(o));   // no tables, so it always encodes
    w.u32v(static_cast<u32>(cmd.slots.size()));
    for (const RemoveSoundRowsCommand::SlotChange& c : cmd.slots) {
        w.u64v(c.nodeid);
        w.u64v(static_cast<u64>(c.instance));
        w.u32v(c.before);
        w.u32v(c.after);
    }
    return w.take();
}

AuthoredCommand author_pair(std::unique_ptr<RemoveSoundRowsCommand> cmd) {
    AuthoredCommand out;
    out.entry.kind = std::string(kRemoveKind);
    out.entry.payload = encode_remove(*cmd);
    out.command = std::move(cmd);
    return out;
}

AuthoredCommand read_remove(ByteReader& r, const Document* doc, bool* unresolved) {
    std::unordered_map<u64, ActorId> ids;
    if (doc != nullptr) {
        for (const model::Actor& a : doc->actors) ids.emplace(static_cast<u64>(a.nodeid), a.id);
    }
    const auto id_of = [&](u64 nodeid) {
        if (doc == nullptr) return ActorId{0};
        const auto it = ids.find(nodeid);
        if (it != ids.end()) return it->second;
        if (unresolved != nullptr) *unresolved = true;
        return ActorId{0};
    };
    auto cmd = std::make_unique<RemoveSoundRowsCommand>();
    cmd->text = r.str();
    cmd->system = static_cast<CsNameHash>(r.u64v());
    const u32 owners = r.u32v();
    if (!r.plausible(owners, 8)) return {};
    for (u32 i = 0; i < owners; ++i) {
        const std::vector<u8> bytes = r.blob();
        std::optional<ParkedRows> parked = decode_parked_rows(bytes);
        if (!r.ok() || !parked || parked->rows.empty()) return {};
        const u64     nodeid = static_cast<u64>(parked->owner);
        const ActorId actor = id_of(nodeid);
        for (ComponentInstance& row : parked->rows) {
            if (row.system != cmd->system) return {};
            cmd->removed.push_back({actor, nodeid, std::move(row)});
        }
    }
    const u32 slots = r.u32v();
    if (!r.plausible(slots, 24)) return {};
    for (u32 i = 0; i < slots; ++i) {
        RemoveSoundRowsCommand::SlotChange c{};
        c.nodeid = r.u64v();
        c.instance = static_cast<Symbol64>(r.u64v());
        c.before = r.u32v();
        c.after = r.u32v();
        c.actor = id_of(c.nodeid);
        cmd->slots.push_back(c);
    }
    if (!r.ok()) return {};
    return author_pair(std::move(cmd));
}

AuthoredCommand sample_remove() {
    auto cmd = std::make_unique<RemoveSoundRowsCommand>();
    cmd->system = static_cast<CsNameHash>(0x1C2D3E4F50617283ull);
    cmd->text = "Remove inherited sound emitters";
    for (u64 owner : {0x11ull, 0x22ull}) {
        ComponentInstance row;
        row.system = cmd->system;
        row.instance_name = static_cast<Symbol64>(owner * 3);
        row.fields.push_back({codecs::slot_field(), u32_field(static_cast<u32>(owner))});
        cmd->removed.push_back({ActorId{0}, owner, std::move(row)});
    }
    cmd->slots.push_back({ActorId{0}, 0x33ull, static_cast<Symbol64>(0x99), 5, 2});
    return author_pair(std::move(cmd));
}

const model::Resource* stored_scene(const Document& doc) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(std::string(codecs::scene_emitter().type_name))));
    for (const model::Resource& res : doc.resources) {
        if (res.kind == model::ResourceKind::Opaque && res.name == name && std::holds_alternative<model::OpaqueBody>(res.body)) {
            return &res;
        }
    }
    return nullptr;
}

struct DecodedScene {
    const model::Resource*      resource{};
    codecs::ScenePlacementModel model;
    codecs::SceneResource       scene;
};

std::optional<DecodedScene> decode_stored_scene(const Document& doc) {
    DecodedScene out;
    out.resource = stored_scene(doc);
    if (out.resource == nullptr) return std::nullopt;
    Result<codecs::ScenePlacementModel> model = codecs::scene_model_from_body(std::get<model::OpaqueBody>(out.resource->body));
    if (!model.has_value()) return std::nullopt;
    Result<codecs::SceneResource> scene = codecs::decode_scene_resource(model.value().remainder);
    if (!scene.has_value()) return std::nullopt;
    out.model = std::move(model.value());
    out.scene = std::move(scene.value());
    return out;
}

u32 volume_count(const codecs::SceneResource& scene) {
    u32 count = 0;
    if (scene.sound_volumes.size() >= sizeof count) std::memcpy(&count, scene.sound_volumes.data(), sizeof count);
    return count;
}

}  // namespace

namespace journal {
std::span<const Entry> inherited_journal_entries() noexcept {
    static const Entry kEntries[] = {{kRemoveKind, &read_remove, &sample_remove}};
    return kEntries;
}
}  // namespace journal

namespace {

constexpr f32 kMaxZoneHalf = 100000.f;

// The edited scene re-encoded into its stored body as ONE command; undo restores the stored bytes.
Result<AuthoredCommand> author_stored_scene(const Document&, DecodedScene& decoded, std::string label) {
    Result<std::vector<u8>> encoded = codecs::encode_scene_resource(decoded.scene);
    if (!encoded.has_value()) {
        return Result<AuthoredCommand>(std::vector<Diagnostic>(encoded.diagnostics().begin(), encoded.diagnostics().end()));
    }
    decoded.model.remainder = std::move(encoded.value());

    model::BodyPatch patch;
    patch.kind = model::ResourceKind::Opaque;
    patch.name = decoded.resource->name;
    patch.before = std::get<model::OpaqueBody>(decoded.resource->body);
    patch.after = codecs::scene_model_to_body(decoded.model);
    const model::SlotKeys keys{codecs::actor_extras_system(), codecs::actor_extras_instance_name(), codecs::slot_field()};
    std::vector<model::BodyPatch> bodies;
    bodies.push_back(std::move(patch));
    return Result<AuthoredCommand>(make_actor_set(model::ActorSetCommand::Direction::Insert, {}, keys, {}, std::move(bodies),
                                                  std::move(label)));
}

bool finite(const Vec3& v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

void move_hull(codecs::SoundVolumeHull& hull, const Vec3& by) {
    const auto shift = [&](Vec3& p) { p = Vec3{p.x + by.x, p.y + by.y, p.z + by.z}; };
    for (codecs::SoundPlane& plane : hull.planes) plane[3] += plane[0] * by.x + plane[1] * by.y + plane[2] * by.z;
    shift(hull.bounds.max);
    shift(hull.bounds.min);
    for (Vec3& point : hull.points) shift(point);
}

u64 zone_hash(std::string_view text) {
    u64 h = 14695981039346656037ull;
    for (const char c : text) h = (h ^ static_cast<u8>(c)) * 1099511628211ull;
    return h;
}

}  // namespace

std::optional<codecs::SoundVolumesData> sound_zones(const Document& doc) {
    const std::optional<DecodedScene> decoded = decode_stored_scene(doc);
    if (!decoded) return std::nullopt;
    Result<codecs::SoundVolumesData> zones = codecs::decode_sound_volumes(decoded->scene.sound_volumes);
    if (!zones.has_value()) return std::nullopt;
    return std::move(zones.value());
}

std::optional<SoundZoneBox> sound_zone_bounds(const codecs::SoundVolume& zone) {
    if (zone.hulls.empty()) return std::nullopt;
    Vec3 lo = zone.hulls.front().bounds.min, hi = zone.hulls.front().bounds.max;
    for (const codecs::SoundVolumeHull& hull : zone.hulls) {
        lo = Vec3{std::min(lo.x, hull.bounds.min.x), std::min(lo.y, hull.bounds.min.y), std::min(lo.z, hull.bounds.min.z)};
        hi = Vec3{std::max(hi.x, hull.bounds.max.x), std::max(hi.y, hull.bounds.max.y), std::max(hi.z, hull.bounds.max.z)};
    }
    return SoundZoneBox{Vec3{(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f},
                        Vec3{(hi.x - lo.x) * 0.5f, (hi.y - lo.y) * 0.5f, (hi.z - lo.z) * 0.5f}};
}

bool sound_zone_is_box(const codecs::SoundVolume& zone) {
    if (zone.hulls.size() != 1 || zone.hulls.front().planes.size() != 6) return false;
    return std::ranges::all_of(zone.hulls.front().planes, [](const codecs::SoundPlane& p) {
        return std::max({std::abs(p[0]), std::abs(p[1]), std::abs(p[2])}) > 0.99999f;
    });
}

codecs::SoundVolume new_sound_zone(const codecs::SoundVolumesData& existing, const SoundZoneBox& box, u32 bus, f32 level) {
    std::unordered_set<u64> taken;
    for (const codecs::SoundVolume& v : existing.volumes) {
        taken.insert(v.name);
        taken.insert(v.id);
        for (const codecs::SoundVolumeLink& link : v.links) taken.insert(link.key);
    }
    codecs::SoundVolume zone;
    for (std::size_t n = existing.volumes.size();; ++n) {
        const std::string stem = "echoconstruct/sound_zone/" + std::to_string(n);
        zone.name = zone_hash(stem);
        zone.id = zone_hash(stem + "/id");
        if (zone.name != zone.id && !taken.contains(zone.name) && !taken.contains(zone.id)) break;
    }
    zone.aux_sends = {{bus, level}};
    zone.hulls = {codecs::box_hull(box.center, box.half)};
    return zone;
}

std::string apply_sound_zone_edit(codecs::SoundVolumesData& zones, u32 index, const SoundZoneEdit& edit) {
    if (index >= zones.volumes.size()) return "This level has no sound zone " + std::to_string(index + 1) + ".";
    codecs::SoundVolume& zone = zones.volumes[index];
    if (edit.level && !(std::isfinite(*edit.level) && *edit.level >= 0.f && *edit.level <= 1.f)) return "A reverb send level is from 0 to 1.";
    if (edit.bus && *edit.bus == 0) return "Pick a reverb from the game's sound banks.";
    if (edit.level && !edit.bus && zone.aux_sends.empty()) return "Pick this zone's reverb before its send level.";
    if (edit.center && !finite(*edit.center)) return "A zone's centre is a finite position.";
    if ((edit.center || edit.half_extents) && zone.hulls.empty()) return "This zone has no shape to move.";
    if (edit.half_extents) {
        const Vec3& h = *edit.half_extents;
        if (!finite(h) || h.x <= 0.f || h.y <= 0.f || h.z <= 0.f || h.x > kMaxZoneHalf || h.y > kMaxZoneHalf || h.z > kMaxZoneHalf) {
            return "Each side of a zone is above 0 m and at most 200 km.";
        }
        if (!sound_zone_is_box(zone)) return "This zone keeps its stock shape (turned or several boxes): it can be moved, not resized.";
    }

    if (edit.bus || edit.level) {
        if (zone.aux_sends.empty()) zone.aux_sends.push_back({*edit.bus, 1.f});
        if (edit.bus) zone.aux_sends.front().bus = *edit.bus;
        if (edit.level) zone.aux_sends.front().level = *edit.level;
    }
    const Vec3 now = sound_zone_bounds(zone).value_or(SoundZoneBox{}).center;
    const Vec3 centre = edit.center.value_or(now);
    if (edit.half_extents) {
        zone.hulls = {codecs::box_hull(centre, *edit.half_extents)};
    } else if (edit.center) {
        const Vec3 by{centre.x - now.x, centre.y - now.y, centre.z - now.z};
        for (codecs::SoundVolumeHull& hull : zone.hulls) move_hull(hull, by);
    }
    return {};
}

Result<AuthoredCommand> author_sound_zones(const Document& doc, const codecs::SoundVolumesData& zones, std::string label) {
    std::optional<DecodedScene> decoded = decode_stored_scene(doc);
    if (!decoded) {
        return refuse("IH.NO_SCENE", "This level's scene file could not be read, so its sound zones cannot be edited. Re-import the level.");
    }
    // Only a hull that breaks a law is touched: re-fitting a lawful one would round its floats and make a no-op an edit.
    codecs::SoundVolumesData lawful = zones;
    std::string tidied;
    for (std::size_t i = 0; i < lawful.volumes.size(); ++i) {
        bool zone_tidied = false;
        for (codecs::SoundVolumeHull& hull : lawful.volumes[i].hulls) {
            if (codecs::sound_hull_law(hull).empty()) continue;
            if (!perf::mutant("import6_zone_refuse")) zone_tidied |= tidy_sound_hull(hull);
            if (const std::string law = codecs::sound_hull_law(hull); !law.empty()) {
                return refuse("IH.ZONE_SHAPE", "Sound zone " + std::to_string(i + 1) + " is not a closed shape: " + law
                                                   + ". Give it at least four sides that face outward and meet.");
            }
        }
        if (zone_tidied) tidied += (tidied.empty() ? "" : ", ") + std::to_string(i + 1);
    }
    Result<std::vector<u8>> bytes = codecs::encode_sound_volumes(lawful);
    if (!bytes.has_value()) return Result<AuthoredCommand>(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
    if (bytes.value() == decoded->scene.sound_volumes) return refuse("IH.UNCHANGED", "The sound zones already are like this.");
    decoded->scene.sound_volumes = std::move(bytes.value());
    Result<AuthoredCommand> out = author_stored_scene(doc, *decoded, std::move(label));
    if (out.has_value() && !tidied.empty()) {
        out.add({Severity::Info, "IH.ZONE_TIDIED",
                 "Sound zone " + tidied + " was tidied: its sides were evened out and its box fitted to the shape. "
                 "The shape itself is unchanged.",
                 {}, {}});
    }
    return out;
}

std::optional<u32> sound_volume_count(const Document& doc) {
    const std::optional<DecodedScene> decoded = decode_stored_scene(doc);
    if (!decoded) return std::nullopt;
    return volume_count(decoded->scene);
}

Result<AuthoredCommand> author_remove_sound_volumes(const Document& doc) {
    std::optional<DecodedScene> decoded = decode_stored_scene(doc);
    if (!decoded) {
        return refuse("IH.NO_SCENE", "This level's scene file could not be read, so its sound volumes cannot be removed. "
                                     "Re-import the level.");
    }
    if (volume_count(decoded->scene) == 0) return refuse("IH.NONE", "This level has no inherited sound volumes to remove.");

    decoded->scene.sound_volumes.assign(sizeof(u32), 0);   // an empty CTableXT is its zero count
    return author_stored_scene(doc, *decoded, "Remove inherited sound volumes");
}

std::string_view inherited_sound_table(InheritedSound which) noexcept {
    return which == InheritedSound::Emitters ? "CSoundCRWin10" : "CAmbientSoundCRWin10";
}

std::string_view inherited_sound_words(InheritedSound which) noexcept {
    return which == InheritedSound::Emitters ? "sound emitters" : "ambient sounds";
}

// Whether `name` holds "/kit/<key>/", the mark of a copy that kit instance minted.
bool minted_by(std::string_view name, std::string_view key) {
    constexpr std::string_view kMark = "/kit/";
    for (std::size_t at = name.find(kMark); at != std::string_view::npos; at = name.find(kMark, at + 1)) {
        const std::string_view rest = name.substr(at + kMark.size());
        if (rest.size() > key.size() && rest.starts_with(key) && rest[key.size()] == '/') return true;
    }
    return false;
}

KitMembership kit_membership(const Document& doc, std::span<const kits::Kit> kits) {
    KitMembership out;
    std::vector<std::string_view> mint_keys;
    for (const model::KitInstance& instance : doc.level.kits) {
        mint_keys.push_back(instance.key);
        const auto kit = std::find_if(kits.begin(), kits.end(), [&](const kits::Kit& k) { return k.key == instance.key; });
        if (kit == kits.end()) {
            if (std::find(out.unresolved.begin(), out.unresolved.end(), instance.key) == out.unresolved.end()) {
                out.unresolved.push_back(instance.key);
            }
            continue;
        }
        for (const kits::Member& m : kit->members) {
            if (m.naming == kits::Naming::Keep) out.nodeids.insert(m.nodeid);
        }
    }
    if (mint_keys.empty()) return out;
    for (const model::Actor& a : doc.actors) {
        for (const std::string_view key : mint_keys) {
            if (minted_by(a.name, key)) {
                out.nodeids.insert(static_cast<u64>(a.nodeid));
                break;
            }
        }
    }
    return out;
}

std::optional<std::vector<u64>> sound_owners(const model::CarriedSet& carried, const std::filesystem::path& corpus) {
    std::vector<u64> owners;
    for (const model::CarriedFile& file : carried.files) {
        if (file.type_name != "CR15NetCustomizationCRWin10" && file.type_name != "CDialogue2CRWin10") continue;
        std::ifstream in(corpus / file.locator, std::ios::binary);
        const std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const std::optional<std::vector<u64>> rows = codecs::carried_cr_owners(file.type_name, bytes);
        if (!rows) return std::nullopt;
        owners.insert(owners.end(), rows->begin(), rows->end());
    }
    std::sort(owners.begin(), owners.end());
    owners.erase(std::unique(owners.begin(), owners.end()), owners.end());
    return owners;
}

SoundRows sound_rows(const Document& doc, const KitMembership& kits, InheritedSound which, std::span<const u64> sound_owners,
                     bool keep_script_host_sounds) {
    SoundRows out;
    const codecs::CrEmitter* emitter = emitter_of(which);
    if (emitter == nullptr) return out;
    std::unordered_set<u32> script_hosts;
    std::unordered_set<u64> script_targets;
    if (keep_script_host_sounds) {
        for (const ScriptRow& row : script_rows(doc)) {
            if (row.on) script_hosts.insert(static_cast<u32>(row.actor));
        }
        script_targets = script_named_actors(doc);
    }
    for (const model::Actor* a : model::actors_in_canonical_order(doc)) {
        const bool kit_member = kits.nodeids.contains(static_cast<u64>(a->nodeid));
        for (const ComponentInstance* c : model::components_in_canonical_order(*a)) {
            if (c->system != emitter->system) continue;
            if (kit_member) {
                ++out.from_kits;
            } else if (model::game_needs(*a, *c, sound_owners)) {
                ++out.needed_by_game;
            } else if (script_hosts.contains(static_cast<u32>(a->id)) || script_targets.contains(static_cast<u64>(a->nodeid))) {
                ++out.needed_by_scripts;
            } else {
                out.inherited.push_back({a->id, c->instance_name});
            }
        }
    }
    return out;
}

Result<AuthoredCommand> author_remove_inherited_sound(const Document& doc, std::span<const kits::Kit> kits, InheritedSound which,
                                                      std::span<const u64> sound_owners, bool keep_script_host_sounds) {
    const std::string words(inherited_sound_words(which));
    const codecs::CrEmitter* emitter = emitter_of(which);
    if (emitter == nullptr) {
        return refuse("IH.NO_TABLE", "This version of the editor cannot remove " + words + ". Nothing was removed. "
                      "Use a newer version of the editor to remove them.");
    }
    const KitMembership members = kit_membership(doc, kits);
    if (!members.unresolved.empty()) {
        const std::string& key = members.unresolved.front();
        const std::string kit_name = persistence::kit_shown_name(
            persistence::parse_kit_key(key).value_or(persistence::KitKey{persistence::KitKey::Stock::None, 0, key}));
        return refuse("IH.KIT_UNKNOWN", "The kit '" + kit_name + "' on this level could not be read, so its "
                      + words + " cannot be told apart from the inherited ones. Nothing was removed. "
                      "Put the kit file back in the kits folder, reopen the level and try again.");
    }
    const SoundRows rows = sound_rows(doc, members, which, sound_owners, keep_script_host_sounds);
    if (rows.inherited.empty()) return refuse("IH.NONE", "This level has no inherited " + words + " to remove.");

    auto cmd = std::make_unique<RemoveSoundRowsCommand>();
    cmd->system = emitter->system;
    cmd->text = "Remove inherited " + words;
    std::vector<const ComponentInstance*> leaving_rows;
    for (const SoundRow& r : rows.inherited) {
        const model::Actor*      actor = model::find_actor(doc, r.actor);
        const ComponentInstance* row = model::find_component(*actor, emitter->system, r.instance);
        cmd->removed.push_back({r.actor, static_cast<u64>(actor->nodeid), *row});
        leaving_rows.push_back(row);
    }
    std::sort(leaving_rows.begin(), leaving_rows.end());

    // The kit rows that stay close the slots the removed rows leave, in the table's own order.
    std::vector<const model::Actor*>      staying_actor;
    std::vector<const ComponentInstance*> staying_row;
    std::vector<codecs::TableRow>         table;
    for (const model::Actor* a : model::actors_in_canonical_order(doc)) {
        for (const ComponentInstance* c : model::components_in_canonical_order(*a)) {
            if (c->system != emitter->system || std::binary_search(leaving_rows.begin(), leaving_rows.end(), c)) continue;
            const u32* slot = slot_of(*c);
            if (slot == nullptr) continue;
            staying_actor.push_back(a);
            staying_row.push_back(c);
            table.push_back({a->id, *slot});
        }
    }
    const std::vector<u32> closed = codecs::grouped_slots(table, {});
    for (std::size_t i = 0; i < table.size(); ++i) {
        if (closed[i] != table[i].slot) {
            cmd->slots.push_back({staying_actor[i]->id, static_cast<u64>(staying_actor[i]->nodeid), staying_row[i]->instance_name,
                                  table[i].slot, closed[i]});
        }
    }
    return Result<AuthoredCommand>(author_pair(std::move(cmd)));
}

}  // namespace echo::persist
