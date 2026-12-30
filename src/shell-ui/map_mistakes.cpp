#include <ui/map_mistakes.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <string_view>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/zone_frames.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/document-model/nested_edit.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/vis_zones.hpp>
#include <echo/scripting/graph.hpp>
#include <ui/handle_math.hpp>
#include <ui/object_links.hpp>
#include <ui/volume_shapes.hpp>

namespace echo::ui {
namespace {

Vec3 sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
f32  dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
f32  length(Vec3 a) { return std::sqrt(dot(a, a)); }

// nullopt: a link the level works without. A detail zone only lists what it may swap for a simpler model.
std::optional<LinkUse> use_of(CsNameHash system) {
    static const std::unordered_map<u64, std::optional<LinkUse>> uses = [] {
        constexpr std::pair<std::string_view, std::optional<LinkUse>> kRows[] = {
            {"CScriptCRWin10", LinkUse::Script},         {"CListCRWin10", LinkUse::List},
            {"CR15ButtonInteractCRWin10", LinkUse::Button}, {"CR15UIPageCRWin10", LinkUse::Screen},
            {"CSharedCanvasUICRWin10", LinkUse::Screen}, {"CTransformCRWin10", LinkUse::MovesWith},
            {"CLODRegionCRWin10", std::nullopt},
        };
        std::unordered_map<u64, std::optional<LinkUse>> out;
        out.emplace(static_cast<u64>(rad_hash("CActorDataResourceWin10")), std::nullopt);   // a part's owner: they are deleted together
        for (const auto& [type, use] : kRows) out.emplace(static_cast<u64>(codecs::system_of_type(type)), use);
        return out;
    }();
    const auto at = uses.find(static_cast<u64>(system));
    return at == uses.end() ? LinkUse::Other : at->second;
}

// The object a field names. A copy also notes which object it was made from, for its lighting; it works without that one.
u64 linked_id(FieldId field, const model::FieldValue& value) {
    if (field == codecs::copied_from_field()) return 0;
    if (const auto* symbol = std::get_if<Symbol64>(&value.v)) return static_cast<u64>(*symbol);
    if (const auto* raw = std::get_if<u64>(&value.v)) return *raw;
    return 0;
}

bool in_box(const Obb& box, Vec3 p) {
    const Vec3 at = inspect::rotate({-box.rot.x, -box.rot.y, -box.rot.z, box.rot.w}, sub(p, box.pos));
    return std::fabs(at.x) <= box.half.x && std::fabs(at.y) <= box.half.y && std::fabs(at.z) <= box.half.z;
}

struct KillZone {
    const model::Actor*     actor{};
    std::vector<Obb>        boxes;
    std::vector<ZoneSphere> spheres;
};

std::vector<KillZone> kill_zones(const model::Document& doc) {
    static const CsNameHash kKill = codecs::system_of_type("CR15KillVolCRWin10");
    std::vector<KillZone>   out;
    std::vector<OwnedShape> owned;
    std::optional<std::unordered_map<u64, Trs>> import_poses;   // read for the first kill zone
    for (const model::Actor& actor : doc.actors) {
        const auto kills = std::ranges::find(actor.components, kKill, &model::ComponentInstance::system);
        if (kills == actor.components.end()) continue;
        KillZone& zone = out.emplace_back();
        zone.actor = &actor;
        if (!import_poses) import_poses = codecs::import_pose_map(doc).value_or(std::unordered_map<u64, Trs>{});
        const auto imported = import_poses->find(static_cast<u64>(actor.nodeid));
        const Trs  reference = codecs::zone_view_reference(imported != import_poses->end() ? &imported->second : nullptr, actor, *kills);
        if (const Result<model::NestedTable> table = model::read_nested(*kills, "boxes"); table.has_value()) {
            for (const model::NestedRow& row : table.value().rows) {
                inspect::BoxValue box{{}, {0.f, 0.f, 0.f, 1.f}, {}};
                for (const auto& [name, value] : row.leaves) {
                    if (const auto* v = std::get_if<Vec3>(&value.v)) (name == "HalfSize" ? box.half : box.centre) = *v;
                    else if (const auto* q = std::get_if<Quat>(&value.v)) box.rot = *q;
                }
                zone.boxes.push_back(codecs::zone_box_world(reference, actor.transform, {box.centre, box.rot, box.half}));
            }
        }
        owned_volume_shapes(actor, owned);
        for (const OwnedShape& shape : owned) {
            if (shape.array == kZoneBoxArray) zone.boxes.push_back(shape.box);
            else zone.spheres.push_back(shape.sphere);
        }
    }
    return out;
}

bool kills_at(const KillZone& zone, Vec3 p) {
    return std::ranges::any_of(zone.boxes, [&](const Obb& box) { return in_box(box, p); })
        || std::ranges::any_of(zone.spheres, [&](const ZoneSphere& s) { return length(sub(p, s.centre)) <= s.radius; });
}

void each_user_once(std::vector<LostLink>& links) {
    const auto by_link = [](const LostLink& l) { return std::pair{l.gone, l.user}; };
    std::ranges::stable_sort(links, {}, by_link);
    const auto repeats = std::ranges::unique(links, {}, by_link);
    links.erase(repeats.begin(), repeats.end());
}

constexpr f32 kSamePlace = 0.25f;   // two players that start closer than this are inside each other
constexpr u32 kNoSpawnId = 0xFFFF;  // the arena's one spawn point nobody starts at

}  // namespace

bool inside_solid(Vec3 p, std::span<const codecs::Triangle> walls) {
    constexpr Vec3 kLooks[] = {{1.f, 0.f, 0.f}, {-1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}, {0.f, -1.f, 0.f}, {0.f, 0.f, 1.f}, {0.f, 0.f, -1.f}};
    int backs = 0;
    for (const Vec3 look : kLooks) {
        f32  nearest = std::numeric_limits<f32>::infinity();
        bool back = false;
        for (const codecs::Triangle& wall : walls) {   // Moller-Trumbore
            const Vec3 ab = sub(wall[1], wall[0]), ac = sub(wall[2], wall[0]);
            const Vec3 h = cross(look, ac);
            const f32  facing = dot(ab, h);
            if (std::fabs(facing) < 1e-9f) continue;
            const Vec3 from = sub(p, wall[0]), q = cross(from, ab);
            const f32  u = dot(from, h) / facing, v = dot(look, q) / facing, t = dot(ac, q) / facing;
            if (u < 0.f || v < 0.f || u + v > 1.f || t <= 0.f || t >= nearest) continue;
            nearest = t;
            back = facing < 0.f;
        }
        if (std::isfinite(nearest) && !back) return false;
        backs += back;
    }
    return backs >= 4;   // a gap in the mesh may let a look or two out
}

std::vector<LostLink> links_to(const model::Document& doc, const std::unordered_set<u64>& objects, std::span<const GraphOnObject> graphs) {
    std::vector<LostLink>   out;
    std::unordered_set<u32> among;
    if (objects.empty()) return out;
    for (const model::Actor& actor : doc.actors) {
        if (objects.contains(static_cast<u64>(actor.nodeid))) {
            among.insert(static_cast<u32>(actor.id));
            continue;
        }
        for (const model::ComponentInstance& component : actor.components) {
            const std::optional<LinkUse> use = use_of(component.system);
            if (!use) continue;
            for (const auto& [field, value] : component.fields) {
                if (const u64 id = linked_id(field, value); id != 0 && objects.contains(id)) out.push_back({id, actor.id, *use});
            }
        }
    }
    for (const auto& [host, graph] : graphs) {
        // Deleted with them; a script that only moves things loses its steps for them.
        if (among.contains(static_cast<u32>(host)) || is_mover_script(*graph)) continue;
        visit_object_links(*graph, [&](u64 id) {
            if (objects.contains(id)) out.push_back({id, host, LinkUse::Script});
        });
    }
    each_user_once(out);
    return out;
}

std::vector<LostLink> lost_links(const model::Document& doc, const model::Document* stock, std::span<const GraphOnObject> graphs, std::span<const u64> deleted) {
    std::unordered_map<u64, const model::Actor*> held;
    held.reserve(doc.actors.size());
    for (const model::Actor& actor : doc.actors) held.emplace(static_cast<u64>(actor.nodeid), &actor);
    std::vector<LostLink> out;
    for (const auto& [host, graph] : graphs) {
        visit_object_links(*graph, [&](u64 id) {
            if (!held.contains(id) && !held.contains(persist::actor_of_alias(doc, id).value_or(id))) out.push_back({id, host, LinkUse::Script});
        });
    }
    if (stock != nullptr) {
        std::unordered_set<u64> gone;
        for (const model::Actor& actor : stock->actors) {
            const u64 id = static_cast<u64>(actor.nodeid);
            if (!held.contains(id) && (deleted.empty() || std::ranges::binary_search(deleted, id))) gone.insert(id);
        }
        // Still lost: the field names the deleted object or, emptied by the delete, nothing. One linked anew is fine.
        const auto still_lost = [&](const model::Actor& now, const model::ComponentInstance& was, FieldId field) {
            const auto component = std::ranges::find_if(now.components, [&](const model::ComponentInstance& c) {
                return c.system == was.system && c.instance_name == was.instance_name;
            });
            if (component == now.components.end()) return false;
            const auto value = std::ranges::find(component->fields, field, [](const auto& f) { return f.first; });
            return value != component->fields.end() && !held.contains(linked_id(field, value->second));
        };
        for (const model::Actor& was : stock->actors) {
            if (gone.empty()) break;
            const auto now = held.find(static_cast<u64>(was.nodeid));
            if (now == held.end()) continue;
            for (const model::ComponentInstance& component : was.components) {
                const std::optional<LinkUse> use = use_of(component.system);
                if (!use) continue;
                for (const auto& [field, value] : component.fields) {
                    const u64 id = linked_id(field, value);
                    if (id != 0 && gone.contains(id) && still_lost(*now->second, component, field)) out.push_back({id, now->second->id, *use});
                }
            }
        }
    }
    each_user_once(out);
    return out;
}

std::vector<Misplaced> misplaced(const model::Document& doc, const PlaceFacts& facts) {
    std::vector<Misplaced> out;
    if (facts.stock == nullptr) return out;
    // Moved by hand, or not one of the game's own.
    const auto changed = [&](const model::Actor& actor) {
        const auto at = facts.stock->find(static_cast<u64>(actor.nodeid));
        if (at == facts.stock->end()) return true;
        const Quat a = at->second.rot, b = actor.transform.rot;
        return length(sub(at->second.pos, actor.transform.pos)) > 0.01f || std::fabs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w) < 0.9999f;
    };
    struct Placed {
        Piece               piece;
        const model::Actor* actor;
        bool                changed;
    };
    const model::gameplay::Gameplay game = model::gameplay::read_gameplay(doc);
    std::vector<Placed>             spawns, pieces;
    const auto placed = [&](Piece piece, ActorId id) {
        const model::Actor* actor = model::find_actor(doc, id);
        return Placed{piece, actor, actor != nullptr && changed(*actor)};
    };
    for (const auto& spawn : game.spawns) {
        if (spawn.id != kNoSpawnId) spawns.push_back(placed(Piece::Spawn, spawn.actor));
    }
    std::erase_if(spawns, [](const Placed& p) { return p.actor == nullptr; });
    pieces = spawns;
    for (const auto& goal : game.goals) pieces.push_back(placed(Piece::Goal, goal.actor));
    for (const auto& disc : game.discs) pieces.push_back(placed(Piece::Disc, disc.actor));
    std::erase_if(pieces, [](const Placed& p) { return p.actor == nullptr; });

    std::unordered_set<u32> said;   // one mistake per object, the worst first
    const auto say = [&](PlaceMistake mistake, const Placed& p, ActorId other = {}) {
        if (said.insert(static_cast<u32>(p.actor->id)).second) out.push_back({mistake, p.piece, p.actor->id, other});
    };

    if (!facts.blank) {
        if (const std::optional<std::vector<Obb>> rooms = persist::vis_carried_volumes(doc); rooms && !rooms->empty()) {
            const auto inside = [&](Vec3 p) { return std::ranges::any_of(*rooms, [&](const Obb& room) { return in_box(room, p); }); };
            for (const Placed& p : pieces) {
                if (p.changed && !inside(p.actor->transform.pos)) say(PlaceMistake::OutsideLevel, p);
            }
        }
    }
    for (const KillZone& zone : kill_zones(doc)) {
        const bool zone_changed = changed(*zone.actor);
        for (const Placed& p : spawns) {
            if ((zone_changed || p.changed) && kills_at(zone, p.actor->transform.pos)) say(PlaceMistake::KillZone, p, zone.actor->id);
        }
    }
    for (std::size_t i = 0; i < spawns.size(); ++i) {
        for (std::size_t j = 0; j < i; ++j) {
            if (!spawns[i].changed && !spawns[j].changed) continue;
            if (length(sub(spawns[i].actor->transform.pos, spawns[j].actor->transform.pos)) < kSamePlace)
                say(PlaceMistake::SamePlace, spawns[i], spawns[j].actor->id);
        }
    }
    if (game.goals.size() == 2 && game.goals[0].team != game.goals[1].team) {
        const Placed goals[2] = {placed(Piece::Goal, game.goals[0].actor), placed(Piece::Goal, game.goals[1].actor)};
        for (int i = 0; i < 2; ++i) {
            const Placed &goal = goals[i], &other = goals[1 - i];
            if (goal.actor == nullptr || other.actor == nullptr || !goal.changed) continue;
            const Vec3 to_other = sub(other.actor->transform.pos, goal.actor->transform.pos);
            const Vec3 front = inspect::rotate(goal.actor->transform.rot, {0.f, 0.f, 1.f});
            if (dot(front, to_other) < -0.5f * length(to_other)) say(PlaceMistake::FacesAway, goal);
        }
    }
    std::vector<Placed> to_probe;
    for (const Placed& p : spawns) {
        if (p.changed && !said.contains(static_cast<u32>(p.actor->id))) to_probe.push_back(p);
    }
    if (!to_probe.empty() && facts.walls) {
        const std::vector<codecs::Triangle> walls = facts.walls();
        for (const Placed& p : to_probe) {
            Vec3 feet = p.actor->transform.pos;
            feet.y += 0.02f;   // a spawn point on a floor can lie a rounding error below its surface
            if (inside_solid(feet, walls)) say(PlaceMistake::InWall, p);
        }
    }
    return out;
}

}  // namespace echo::ui
