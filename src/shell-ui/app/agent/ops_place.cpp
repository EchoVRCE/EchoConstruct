// MCP_DESIGN 7.1 placement ops: place, pose, mirror, array, scatter, and key.bind. Poses come from placement.cpp's
// solvers on the batch-local snapshot, so each op sees the ones before it; every write is a controller call (I1),
// so a batch of them stays one History step.

#include <algorithm>
#include <cctype>
#include <cmath>
#include <map>
#include <random>
#include <unordered_map>
#include <unordered_set>

#include <echo/document-model/gameplay.hpp>
#include <ui/inspect.hpp>
#include <ui/inspect_setup.hpp>

#include "agent/copies.hpp"
#include "agent/drawn_geometry.hpp"
#include "agent/json_util.hpp"
#include "agent/placement.hpp"
#include "agent/spatial_math.hpp"
#include "agent/symmetry_measure.hpp"
#include "editors/team_items.hpp"
#include "op_registry.hpp"

namespace echo::agent {
namespace {

constexpr u32 kMaxCopies = 1000;

template <class T>
Result<T> refuse(std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{agent_error(std::move(code), std::move(message))});
}

template <class T, class U>
Result<T> forward(const Result<U>& r) {
    return Result<T>(std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end()));
}

Quat unit(Quat q) {
    const f32 n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return n > 0.f ? Quat{q.x / n, q.y / n, q.z / n, q.w / n} : Quat{0.f, 0.f, 0.f, 1.f};
}

Quat conj(Quat q) { return {-q.x, -q.y, -q.z, q.w}; }

f32 wrap_degrees(f32 d) {
    d = std::fmod(d, 360.f);
    if (d > 180.f) d -= 360.f;
    if (d <= -180.f) d += 360.f;
    return d;
}

Json exact(Vec3 v) {
    Json a = Json::array();
    a.push(static_cast<double>(v.x));
    a.push(static_cast<double>(v.y));
    a.push(static_cast<double>(v.z));
    return a;
}

// The actor and everything parented under it, root first.
std::vector<ActorId> subtree_of(const model::Document& doc, ActorId root) {
    std::unordered_map<u32, std::vector<ActorId>> children;
    for (const model::Actor& a : doc.actors)
        if (a.parent) children[static_cast<u32>(*a.parent)].push_back(a.id);
    std::vector<ActorId> out{root};
    for (std::size_t i = 0; i < out.size(); ++i) {
        const auto it = children.find(static_cast<u32>(out[i]));
        if (it != children.end()) out.insert(out.end(), it->second.begin(), it->second.end());
    }
    return out;
}

std::vector<u32> rows_of(const SceneSnapshot& snap, const model::Document& doc, std::span<const ActorId> ids) {
    std::vector<u32> rows;
    for (ActorId id : ids) {
        if (const model::Actor* a = model::find_actor(doc, id))
            if (std::optional<u32> r = snap.find_handle(handle_of(*a))) rows.push_back(*r);
    }
    return rows;
}

// Placement's narrow phase: the viewport's triangles, when the batch runs beside the viewport.
std::optional<DrawnGeometry> drawn_for(const OpContext& ctx, const SceneSnapshot& snap) {
    if (!ctx.live) return std::nullopt;
    return DrawnGeometry(*ctx.live, snap);
}

// The row's box as a footprint: half extents before yaw, and the pivot's local offset from the bottom-centre. A
// turned object's world box is wider than the object; the turn is undone where the 2x2 system is well conditioned.
Footprint footprint_of(const ActorRow& row, const Trs& t) {
    const Vec3 world = half_of(row.bounds);
    const f32  c = std::fabs(std::cos(row.yaw * kDegToRad)), s = std::fabs(std::sin(row.yaw * kDegToRad));
    Footprint  fp;
    fp.half         = {std::max(world.x, 0.01f), std::max(world.y, 0.01f), std::max(world.z, 0.01f)};
    const f32 det   = c * c - s * s;
    if (std::fabs(det) > 0.2f) {
        fp.half.x = std::max((c * world.x - s * world.z) / det, 0.01f);
        fp.half.z = std::max((c * world.z - s * world.x) / det, 0.01f);
    }
    fp.pivot = quat_rotate(quat_from_yaw_deg(-row.yaw), t.pos - bottom_centre(row.bounds));
    return fp;
}

// Moves a subtree rigidly so its root lands on `to`: the parts keep their offsets and turn with the root.
Status move_subtree(ui::EditorController& c, std::span<const ActorId> ids, const Trs& to) {
    const Trs        from = model::find_actor(c.document(), ids[0])->transform;
    const Quat       turn = unit(quat_mul(to.rot, conj(from.rot)));
    std::vector<Trs> poses;
    poses.reserve(ids.size());
    for (ActorId id : ids) {
        Trs t = model::find_actor(c.document(), id)->transform;
        t.pos = to.pos + quat_rotate(turn, t.pos - from.pos);
        t.rot = unit(quat_mul(turn, t.rot));
        poses.push_back(t);
    }
    poses[0].pos = to.pos;
    poses[0].rot = unit(to.rot);
    return c.move_actors(ids, poses);
}

Result<std::string> single_target(const OpContext& ctx, const Json& target, const char* what) {
    Result<std::vector<std::string>> r = resolve_targets(ctx, target, 1);
    if (!r.ok()) return forward<std::string>(r);
    if (r.value().size() != 1) {
        return refuse<std::string>("E_SELECTOR_NOT_SINGLE", std::string(what) + " names " + std::to_string(r.value().size()) + " objects; it takes one");
    }
    return r.value().front();
}

struct Target {
    ActorId              id;
    std::string          handle;
    Trs                  transform;
    std::vector<ActorId> tree;
};

Result<std::vector<Target>> targets(const OpContext& ctx, const Json& ids, u32 max = 500) {
    Result<std::vector<std::string>> handles = resolve_targets(ctx, ids, max);
    if (!handles.ok()) return forward<std::vector<Target>>(handles);
    const Result<std::vector<ActorId>> live = live_actors(ctx, handles.value());
    if (!live.ok()) return forward<std::vector<Target>>(live);
    // Each target carries its whole subtree, so a target that is the descendant of another (a `$x.added` list holds a
    // copy's children too) or a repeat would be moved or copied twice.
    const model::Document&  doc = ctx.shell.document();
    std::unordered_set<u32> chosen;
    for (ActorId id : live.value()) chosen.insert(static_cast<u32>(id));
    auto under_another = [&](const model::Actor& a) {
        for (std::optional<ActorId> p = a.parent; p;) {
            if (chosen.contains(static_cast<u32>(*p))) return true;
            const model::Actor* up = model::find_actor(doc, *p);
            p = up ? up->parent : std::nullopt;
        }
        return false;
    };
    std::vector<Target>     out;
    std::unordered_set<u32> taken;
    for (std::size_t i = 0; i < live.value().size(); ++i) {
        const ActorId       id    = live.value()[i];
        const model::Actor* actor = model::find_actor(doc, id);
        if (!g_mutant_targets_keep_descendants && (!taken.insert(static_cast<u32>(id)).second || under_another(*actor))) continue;
        out.push_back({id, handles.value()[i], actor->transform, subtree_of(doc, id)});
    }
    return out;
}

std::vector<ActorId> ids_of(const std::vector<Target>& targets) {
    std::vector<ActorId> ids;
    for (const Target& t : targets) ids.push_back(t.id);
    return ids;
}

// The relation with every target named by $ref or key: replaced by its handle, the form parse_relation reads.
Result<Json> relation_with_handles(const OpContext& ctx, Json rel) {
    const auto named = [](const Json& v) { return v.is_string() && (v.as_string().starts_with("$") || v.as_string().starts_with("key:")); };
    for (const char* k : {"on", "against", "near", "facing"}) {
        if (!named(rel[k])) continue;
        Result<std::string> h = single_target(ctx, rel[k], k);
        if (!h.ok()) return forward<Json>(h);
        rel.set(k, h.value());
    }
    if (rel["between"].is_array()) {
        Json between = Json::array();
        for (const Json& v : rel["between"].items()) {
            if (!named(v)) {
                between.push(v);
                continue;
            }
            Result<std::string> h = single_target(ctx, v, "between");
            if (!h.ok()) return forward<Json>(h);
            between.push(h.value());
        }
        rel.set("between", std::move(between));
    }
    return rel;
}

std::string unmet_text(const PlacementResidual& r) {
    std::string out;
    for (const std::string& u : r.unmet) out += (out.empty() ? "" : "; ") + u;
    return out.empty() ? std::string("no pose satisfies the constraints") : out;
}

// place {ids, line_up:axis, to?} lines the objects' bounds up on their lowest side, centre or highest side;
// place {ids, spread:axis} spaces their centres evenly between the two outermost. Each keeps its turn and parts.
Result<OpResult> run_line_up(OpContext& ctx, const std::vector<Target>& tg, const Json& args) {
    const bool         spread    = args.find("spread") != nullptr;
    const Json&        axis_arg  = spread ? args["spread"] : args["line_up"];
    const std::string  axis_name = axis_arg.is_string() ? axis_arg.as_string() : std::string();
    const int          axis      = axis_name == "x" ? 0 : axis_name == "y" ? 1 : axis_name == "z" ? 2 : -1;
    const std::string  to        = args["to"].is_string() ? args["to"].as_string() : std::string("center");
    if (axis < 0) return failed("E_ARGS", "place: line_up and spread take an axis, \"x\", \"y\" or \"z\"");
    if (to != "min" && to != "center" && to != "max") return failed("E_ARGS", "place: line_up's `to` is min, center or max");
    if (tg.size() < 2) return failed("E_ARGS", "place: line_up and spread need two or more objects");
    const SceneSnapshot& snap = ctx.current();
    std::vector<u32>     rows;
    for (const Target& t : tg) {
        const std::optional<u32> row = snap.find_handle(t.handle);
        if (!row) return failed("E_TARGET_GONE", "place: " + t.handle + " is not in the scene index");
        rows.push_back(*row);
    }
    const std::vector<PlacedPose> poses =
        spread ? distribute_rows(snap, rows, axis) : align_rows(snap, rows, axis, to == "min" ? -1 : to == "max" ? 1 : 0);
    // Shifts first: moving an object republishes the batch snapshot `snap` refers to.
    std::vector<Vec3> shifts(tg.size());
    for (const PlacedPose& p : poses) {
        const auto at = std::ranges::find(rows, *p.source_row);
        shifts[static_cast<std::size_t>(at - rows.begin())] = p.pos - bottom_centre(snap.row(*p.source_row).bounds);
    }
    OpResult result;
    f32      worst = 0.f;
    for (std::size_t i = 0; i < tg.size(); ++i) {
        const f32 moved_m = length(shifts[i]);
        if (moved_m < 1e-6f) continue;
        Trs to_pose = tg[i].transform;
        to_pose.pos = to_pose.pos + shifts[i];
        const Status moved = move_subtree(ctx.shell, tg[i].tree, to_pose);
        if (!moved.ok()) return settle(moved, {});
        for (const Diagnostic& d : moved.diagnostics()) result.warnings.push_back(d.code + ": " + d.message);
        result.changed.push_back(tg[i].handle);
        worst = std::max(worst, moved_m);
    }
    result.resolved   = static_cast<u32>(tg.size());
    result.residual_m = worst;
    return result;
}

Result<OpResult> run_place(OpContext& ctx, const Json& args) {
    Result<std::vector<Target>> tg = targets(ctx, targets_of(args));
    if (!tg.ok()) return failed_from(tg);
    if (args.find("line_up") || args.find("spread")) return run_line_up(ctx, tg.value(), args);
    Json relation = Json::object();
    if (args["place"].is_object()) {
        relation = args["place"];
    } else {
        for (std::size_t i = 0; i < args.size(); ++i) {
            const std::string& k = args.keys()[i];
            if (k != "op" && k != "id" && k != "ids" && k != "as") relation.set(k, args.items()[i]);
        }
    }
    Result<Json> named = relation_with_handles(ctx, relation);
    if (!named.ok()) return failed_from(named);
    const Json& rel_json = named.value();
    const bool  anchored = rel_json.find("at") || rel_json.find("near") || rel_json.find("between") ||
                          (rel_json["on"].is_string() && rel_json["on"].as_string() != "floor") || rel_json["on"].is_object();

    OpResult result;
    Json     poses = Json::array();
    f32      worst = 0.f;
    for (const Target& t : tg.value()) {
        const SceneSnapshot&     snap = ctx.current();
        const std::optional<u32> row  = snap.find_handle(t.handle);
        if (!row) return failed("E_TARGET_GONE", "place: " + t.handle + " is not in the scene index");
        const ActorRow& r = snap.row(*row);
        Json one = rel_json;
        // No anchor: the object is placed from where it stands (place {id, snap:"surface"} drops it onto the floor).
        if (!anchored) one.set("at", exact(bottom_centre(r.bounds)));
        Result<Relation> parsed = parse_relation(snap, one);
        if (!parsed.ok()) return failed_from(parsed);
        Relation rel = parsed.value();
        const std::vector<u32> own = rows_of(snap, ctx.shell.document(), t.tree);
        if (rel.on == Relation::On::Row) rel.on_tree = rows_of(snap, ctx.shell.document(), subtree_of(ctx.shell.document(), snap.row(*rel.on_row).id));
        rel.exclude.insert(rel.exclude.end(), own.begin(), own.end());
        const bool keeps_turn = !rel.yaw && !rel.facing && rel.keep_upright;
        if (!rel.yaw && !rel.facing) rel.yaw = r.yaw;
        if (g_mutant_place_no_snap) {
            rel.snap_surface = false;
            if (rel.on == Relation::On::Floor) rel.on = Relation::On::None;
        }
        if (g_mutant_place_ignores_overlap) rel.avoid_overlap = false;
        const std::optional<DrawnGeometry> drawn = drawn_for(ctx, snap);
        const SpatialQueries     sq(snap, drawn ? &*drawn : nullptr);
        const Result<PlacedPose> pose = solve_placement(snap, sq, rel, footprint_of(r, t.transform));
        if (!pose.ok()) return failed_from(pose);
        const PlacedPose& p = pose.value();
        if (!p.residual.satisfied) {
            return failed("E_PLACEMENT_UNSATISFIED", "place " + t.handle + ": " + unmet_text(p.residual) + "; best pose " + vec_json(p.pos).dump() +
                                                         "; nothing was moved. Loosen a constraint (avoid_overlap, region, clearance) or move the anchor");
        }
        Trs to = t.transform;
        to.pos = p.pos;
        if (!keeps_turn) to.rot = p.rot;
        const Status moved = move_subtree(ctx.shell, t.tree, to);
        if (!moved.ok()) return settle(moved, {});
        for (const Diagnostic& d : moved.diagnostics()) result.warnings.push_back(d.code + ": " + d.message);
        result.changed.push_back(t.handle);
        worst = std::max(worst, p.residual.moved_m);
        Json j = Json::object();
        j.set("id", t.handle);
        j.set("pos", vec_json(p.pos, 3));
        j.set("yaw", num(wrap_degrees(yaw_deg_of(to.rot)), 1));
        j.set("moved_m", num(p.residual.moved_m, 3));
        poses.push(std::move(j));
    }
    result.resolved   = static_cast<u32>(tg.value().size());
    result.residual_m = worst;
    result.value_json = poses.dump();
    return result;
}

// Absolute pivot position and yaw for whole objects: the parts move and turn with the root.
Result<OpResult> run_pose(OpContext& ctx, const Json& args) {
    Result<std::vector<Target>> tg = targets(ctx, targets_of(args));
    if (!tg.ok()) return failed_from(tg);
    Vec3       pos;
    const bool has_pos = read_vec3(args["pos"], pos);
    if (has_pos && tg.value().size() > 1) return failed("E_ARGS", "pose: `pos` sets one object; use place or transform.move for several");
    if (!has_pos && !args["yaw"].is_number()) return failed("E_ARGS", "pose: give pos [x,y,z] (the pivot) and/or yaw (degrees about +Y)");
    OpResult result;
    for (const Target& t : tg.value()) {
        Trs to = t.transform;
        if (has_pos) to.pos = pos;
        if (args["yaw"].is_number()) {
            const f32 turn = static_cast<f32>(args["yaw"].as_number()) - yaw_deg_of(t.transform.rot);
            to.rot         = unit(quat_mul(quat_from_yaw_deg(turn), t.transform.rot));
        }
        const Status moved = move_subtree(ctx.shell, t.tree, to);
        if (!moved.ok()) return settle(moved, {});
        result.changed.push_back(t.handle);
    }
    result.resolved = static_cast<u32>(tg.value().size());
    return result;
}

template <class Component>
auto* field_in(Component& comp, FieldId id) {
    const auto at = std::lower_bound(comp.fields.begin(), comp.fields.end(), id, [](const auto& f, FieldId want) { return f.first < want; });
    return at != comp.fields.end() && at->first == id ? &at->second : nullptr;
}

struct TeamSwap {
    std::vector<ui::FieldWrite> writes;
    bool                        team_owned = false;
};

// The writes that put `copy` on the other team from `source`, read from the game's own team data: the copy of a Blue
// or Orange team spawn takes the other team's lowest free spawn id (the spawn-id law), and every card field listing
// the team items (goal and flag teamid) takes the other team index. Nothing is written where the copy is already on
// the other team, so a layout re-applied onto its own copies writes nothing.
Result<TeamSwap> other_team_writes(const model::Document& doc, const model::gameplay::Spawn* source_spawn, const model::Actor& source,
                                   const model::Actor& copy) {
    namespace gp      = model::gameplay;
    namespace inspect = ui::inspect;
    TeamSwap swap;
    std::vector<model::ComponentInstance> swapped = copy.components;
    if (source_spawn && (source_spawn->team == gp::Team::Blue || source_spawn->team == gp::Team::Orange)) {
        swap.team_owned          = true;
        const gp::Team     other = source_spawn->team == gp::Team::Blue ? gp::Team::Orange : gp::Team::Blue;
        const gp::Gameplay now   = gp::read_gameplay(doc);
        const auto copy_spawn    = std::find_if(now.spawns.begin(), now.spawns.end(), [&](const gp::Spawn& s) { return s.actor == copy.id; });
        if (copy_spawn == now.spawns.end() || copy_spawn->kind != gp::SpawnKind::Team || copy_spawn->team != other) {
            const std::optional<u32> slot = gp::next_free_slot(now, other);
            if (!slot) {
                return Result<TeamSwap>(std::vector<Diagnostic>{agent_error(
                    "E_TEAM_FULL", "mirror: every " + std::string(gp::team_name(other)) + " spawn slot is taken, so the copy of a " +
                                       std::string(gp::team_name(source_spawn->team)) + " spawn cannot join that team")});
            }
            const Status stamped = gp::stamp_spawn(swapped, gp::spawn_id(other, *slot));
            if (!stamped.ok()) return Result<TeamSwap>(std::vector<Diagnostic>(stamped.diagnostics().begin(), stamped.diagnostics().end()));
        }
    }
    for (std::size_t i = 0; i < swapped.size(); ++i) {
        model::ComponentInstance& comp = swapped[i];
        const inspect::ComponentEditor* editor = inspect::editor_for(comp.system);
        const auto mate = std::find_if(source.components.begin(), source.components.end(), [&](const model::ComponentInstance& c) { return c.system == comp.system; });
        if (editor && mate != source.components.end()) {
            for (const inspect::FieldSpec& spec : editor->fields) {
                if (spec.items.data() != std::data(inspect::kTeamItems)) continue;
                const std::optional<FieldId> id = inspect::field_id(comp.system, spec.field);
                const model::FieldValue* theirs = id ? field_in(*mate, *id) : nullptr;
                model::FieldValue*       mine   = id ? field_in(comp, *id) : nullptr;
                const u32* their_team = theirs ? std::get_if<u32>(&theirs->v) : nullptr;
                u32*       my_team    = mine ? std::get_if<u32>(&mine->v) : nullptr;
                if (!their_team || !my_team || (*their_team != 0 && *their_team != 1)) continue;   // 0 blue, 1 orange; "no team" stays
                swap.team_owned = true;
                *my_team        = 1 - *their_team;
            }
        }
        const model::ComponentInstance& before = copy.components[i];
        for (const auto& [id, value] : comp.fields) {
            const u32*               now = std::get_if<u32>(&value.v);
            const model::FieldValue* was = field_in(before, id);
            const u32*               old = was ? std::get_if<u32>(&was->v) : nullptr;
            if (now && (!old || *old != *now)) swap.writes.push_back({copy.id, static_cast<int>(i), id, value});
        }
    }
    return swap;
}

// mirror mode "rotate": N-way symmetry. Copy k of each source turns k * deg about +Y through `center`, so a set of
// objects keeps its layout; nothing about teams changes.
Result<OpResult> rotated_copies(OpContext& ctx, const std::vector<Target>& sources, Vec3 center, const Json& args) {
    if (!args["deg"].is_number()) return failed("E_ARGS", "mirror: mode rotate needs deg, the turn about +Y through center");
    if (args.find("onto") || args["key"].is_string()) return failed("E_ARGS", "mirror: mode rotate makes new copies; onto and key are for rotate_180 and mirror");
    const double count = args["count"].is_number() ? args["count"].as_number() : 1.0;
    if (count < 1 || count > 35 || count != std::floor(count)) return failed("E_ARGS", "mirror: count is how many turned copies of each source, 1..35");
    std::vector<std::vector<Trs>> rounds;
    for (int k = 1; k <= static_cast<int>(count); ++k) {
        const Quat        q = quat_from_yaw_deg(static_cast<f32>(args["deg"].as_number() * k));
        std::vector<Trs>& places = rounds.emplace_back();
        for (const Target& s : sources) {
            Trs to = s.transform;
            to.pos = center + quat_rotate(q, s.transform.pos - center);
            to.rot = unit(quat_mul(q, s.transform.rot));
            places.push_back(to);
        }
    }
    Result<CopiesMade> made = make_copies(ctx, ids_of(sources), rounds);
    if (!made.ok()) return failed_from(made);
    Json pairs = Json::array();
    for (std::size_t i = 0; i < sources.size(); ++i) {
        for (std::size_t k = 0; k < rounds.size(); ++k) {
            Json pair = Json::object();
            pair.set("source", sources[i].handle);
            pair.set("copy", made.value().roots[k][i]);
            pair.set("pos", vec_json(rounds[k][i].pos, 3));
            pair.set("yaw", num(wrap_degrees(yaw_deg_of(rounds[k][i].rot)), 1));
            pairs.push(std::move(pair));
        }
    }
    made.value().result.value_json = pairs.dump();
    return std::move(made.value().result);
}

Result<OpResult> run_mirror(OpContext& ctx, const Json& args) {
    Result<std::vector<Target>> tg = targets(ctx, targets_of(args));
    if (!tg.ok()) return failed_from(tg);
    const std::vector<Target>& sources = tg.value();
    std::vector<Target>        onto;
    if (args.find("onto")) {
        Result<std::vector<Target>> o = targets(ctx, args["onto"]);
        if (!o.ok()) return failed_from(o);
        onto = std::move(o.value());
        if (onto.size() != sources.size()) {
            return failed("E_ARGS", "mirror: onto names " + std::to_string(onto.size()) + " objects for " + std::to_string(sources.size()) + " sources");
        }
    }
    if (args["key"].is_string() && sources.size() != 1) return failed("E_ARGS", "mirror: key names the copy of a single source");

    const SceneSnapshot& snap = ctx.current();
    TeamAxis             axis{};
    Vec3                 point, normal, center;
    const bool           has_center = read_vec3(args["center"], center);
    if (args["plane"].is_object()) {
        if (!read_vec3(args["plane"]["normal"], normal) || length(normal) < 1e-6f) {
            return failed("E_ARGS", "mirror: plane is {point?:[x,y,z], normal:[x,y,z]} or \"team_axis\"");
        }
        // No point: the plane passes through center, else the level's centre (the team axis's).
        if (!read_vec3(args["plane"]["point"], point)) {
            if (has_center) point = center;
            else if (snap.regions().team_axis) point = snap.regions().team_axis->center;
            else return failed("E_NO_TEAM_AXIS", "mirror: the plane has no point and the level has no team axis (" + snap.regions().why + "); pass plane.point or center");
        }
        axis = {point, normalized(normal), 0.f};
    } else if (snap.regions().team_axis) {
        axis = *snap.regions().team_axis;
    } else if (has_center) {
        axis = {center, {0.f, 0.f, 1.f}, 0.f};
    } else {
        return failed("E_NO_TEAM_AXIS", "mirror: the level has no team axis (" + snap.regions().why + "); pass center:[x,y,z] or plane");
    }
    if (has_center) axis.center = center;
    const std::string mode_name = args["mode"].is_string() ? args["mode"].as_string() : std::string("rotate_180");
    if (mode_name == "rotate") return rotated_copies(ctx, sources, axis.center, args);
    if (mode_name != "rotate_180" && mode_name != "mirror") return failed("E_ARGS", "mirror: mode is rotate_180, mirror or rotate");
    const SymmetryMode mode      = mode_name == "mirror" ? SymmetryMode::Mirror : SymmetryMode::Rotate180;
    const bool         swap_team = args["swap_team"].as_bool(true) && !g_mutant_mirror_no_team_swap;
    std::vector<model::gameplay::Spawn> source_spawns;
    if (swap_team) {
        for (const model::gameplay::Spawn& sp : model::gameplay::read_gameplay(ctx.shell.document()).spawns) {
            if (sp.kind == model::gameplay::SpawnKind::Team) source_spawns.push_back(sp);
        }
    }
    std::size_t teamless = 0;

    OpResult result;
    Json     pairs = Json::array();
    std::map<std::string, SymmetryRecord, std::less<>> measured;
    const SymmetryLookup symmetry = ctx.live ? measuring_lookup(*ctx.live, snap, measured) : SymmetryLookup{};
    std::vector<SymmetricPose> poses;
    std::vector<Trs>           places;
    std::vector<ActorId>       copied_ids;   // the sources copied as one set, so links between them follow
    std::vector<Trs>           copied_places;
    for (std::size_t i = 0; i < sources.size(); ++i) {
        const Target&            s   = sources[i];
        const std::optional<u32> row = snap.find_handle(s.handle);
        if (!row) return failed("E_TARGET_GONE", "mirror: " + s.handle + " is not in the scene index");
        PlacedPose p;
        p.pos        = s.transform.pos;
        p.rot        = s.transform.rot;
        p.yaw        = snap.row(*row).yaw;
        p.source_row = *row;
        if (snap.row(*row).tags & kTagHasMesh) p.model = drawn_model_key(s.handle);
        Result<std::vector<SymmetricPose>> sym = symmetric_poses(snap, std::span<const PlacedPose>(&p, 1), axis, mode, symmetry, args["strict"].as_bool(false));
        if (!sym.ok()) return failed_from(sym);
        SymmetricPose& m = sym.value().front();
        if (g_mutant_mirror_reflects_pos && mode == SymmetryMode::Rotate180) m.pose.pos = symmetric_point(axis, SymmetryMode::Mirror, p.pos);
        if (m.warning) result.warnings.push_back(*m.warning);

        Trs to = s.transform;
        to.pos = m.pose.pos;
        to.rot = m.pose.rot;
        if (!m.twin_model && onto.empty()) {
            copied_ids.push_back(s.id);
            copied_places.push_back(to);
        }
        places.push_back(to);
        poses.push_back(std::move(m));
    }
    std::vector<std::string> copies;
    std::vector<ActorId>     copies_ids;   // beside `copies`
    if (!copied_ids.empty()) {
        Result<CopiesMade> made = make_copies(ctx, copied_ids, {copied_places});
        if (!made.ok()) return failed_from(made);
        copies     = std::move(made.value().roots.front());
        copies_ids = actors_of(ctx.shell, copies);
        if (copies_ids.size() != copies.size()) return failed("E_NOTHING_CREATED", "mirror: a copy is not in the document");
        result.added = std::move(made.value().result.added);
        result.warnings.insert(result.warnings.end(), made.value().result.warnings.begin(), made.value().result.warnings.end());
    }
    std::size_t                 next_copy = 0;
    std::vector<ui::FieldWrite> swaps;   // one edit for all: each edit reads the whole map again
    for (std::size_t i = 0; i < sources.size(); ++i) {
        const Target&        s  = sources[i];
        const SymmetricPose& m  = poses[i];
        const Trs&           to = places[i];
        std::string          copy;
        std::optional<ActorId> copy_id;
        if (m.twin_model) {
            const OpDef* create = find_op("create");
            Json         op     = Json::object();
            Json         from   = Json::object();
            from.set("model", *m.twin_model);
            op.set("from", std::move(from));
            op.set("at", exact(to.pos));
            op.set("yaw", static_cast<double>(m.pose.yaw));
            Result<OpResult> made = create->run(ctx, op);
            if (!made.ok() || made.value().added.empty()) return made.ok() ? failed("E_NOTHING_CREATED", "mirror: the twin model made nothing") : made;
            std::optional<std::string> twin = object_handle(made.value().added.front());
            if (!twin) return failed("E_NOTHING_CREATED", "mirror: the twin model made no object");
            copy = std::move(*twin);
            result.added.insert(result.added.end(), made.value().added.begin(), made.value().added.end());
        } else if (!onto.empty()) {
            const Status moved = move_subtree(ctx.shell, onto[i].tree, to);
            if (!moved.ok()) return settle(moved, {});
            copy = onto[i].handle;
            result.changed.push_back(copy);
        } else {
            copy    = copies[next_copy];
            copy_id = copies_ids[next_copy++];
        }

        if (swap_team) {
            if (!copy_id) copy_id = actor_of_handle(ctx.shell.document(), copy);
            const model::Actor* source_actor = model::find_actor(ctx.shell.document(), s.id);
            const model::Actor* copy_actor   = copy_id ? model::find_actor(ctx.shell.document(), *copy_id) : nullptr;
            if (!source_actor || !copy_actor) return failed("E_TARGET_GONE", "mirror: the copy of " + s.handle + " is not in the document");
            const auto spawn = std::find_if(source_spawns.begin(), source_spawns.end(), [&](const model::gameplay::Spawn& sp) { return sp.actor == s.id; });
            Result<TeamSwap> swap = other_team_writes(ctx.shell.document(), spawn == source_spawns.end() ? nullptr : &*spawn, *source_actor, *copy_actor);
            if (!swap.ok()) return failed_from(swap);
            if (!swap.value().team_owned) ++teamless;
            if (spawn == source_spawns.end()) {
                swaps.insert(swaps.end(), std::make_move_iterator(swap.value().writes.begin()), std::make_move_iterator(swap.value().writes.end()));
            } else if (!swap.value().writes.empty()) {   // the next spawn's free slot depends on this one's
                const Status swapped = ctx.shell.commit_component_fields(swap.value().writes, "Swap team");
                if (!swapped.ok()) return settle(swapped, {});
            }
        }
        if (args["key"].is_string()) bind_key(ctx, args["key"].as_string(), copy);
        Json pair = Json::object();
        pair.set("source", s.handle);
        pair.set("copy", copy);
        pair.set("pos", vec_json(to.pos, 3));
        pair.set("yaw", num(wrap_degrees(yaw_deg_of(to.rot)), 1));
        if (m.warning) pair.set("warning", *m.warning);
        pairs.push(std::move(pair));
    }
    if (!swaps.empty()) {
        const Status swapped = ctx.shell.commit_component_fields(swaps, "Swap team");
        if (!swapped.ok()) return settle(swapped, {});
    }
    if (teamless > 0) {
        result.warnings.push_back("W_NO_TEAM " + std::to_string(teamless) + " of " + std::to_string(sources.size()) +
                                  " mirrored objects belong to no team (no team spawn, goal or flag); their copies are placed without a team swap");
    }
    result.resolved   = static_cast<u32>(sources.size());
    result.value_json = pairs.dump();
    return result;
}

// The point `distance` metres along the polyline, or nullopt past its end.
std::optional<Vec3> point_along(std::span<const Vec3> points, f32 distance) {
    for (std::size_t i = 1; i < points.size(); ++i) {
        const f32 leg = length(points[i] - points[i - 1]);
        if (distance <= leg + 1e-5f) return points[i - 1] + (points[i] - points[i - 1]) * (leg > 0.f ? std::min(distance / leg, 1.f) : 0.f);
        distance -= leg;
    }
    return std::nullopt;
}

Result<OpResult> run_array(OpContext& ctx, const Json& args) {
    Result<std::vector<Target>> tg = targets(ctx, targets_of(args));
    if (!tg.ok()) return failed_from(tg);
    const std::vector<Target>& sources = tg.value();
    if (sources.empty()) return failed("E_TARGET_UNKNOWN", "array names no object in the open level");
    const double  n   = args["n"].as_number(0);
    if (n < 2 || n > kMaxCopies || n != std::floor(n)) return failed("E_ARGS", "array: n (the count, the original included) is a whole number from 2 to 1000");
    const u32 count = static_cast<u32>(n);
    if ((count - 1) * sources.size() > kMaxCopies) return failed("E_ARGS", "array: at most 1000 copies in one row; lower n or copy fewer objects");
    Vec3      step;
    const bool has_step = read_vec3(args["step"], step);
    std::vector<Vec3> path;
    f32               spacing = 0.f;
    if (args["along"].is_object()) {
        for (const Json& pj : args["along"]["points"].items()) {
            Vec3 v;
            if (!read_vec3(pj, v)) return failed("E_ARGS", "array: along.points is a list of [x,y,z]");
            path.push_back(v);
        }
        if (path.size() < 2) return failed("E_ARGS", "array: along.points needs 2 or more points");
        f32 total = 0.f;
        for (std::size_t i = 1; i < path.size(); ++i) total += length(path[i] - path[i - 1]);
        spacing = args["along"]["spacing"].is_number() ? static_cast<f32>(args["along"]["spacing"].as_number()) : total / static_cast<f32>(count - 1);
        if (spacing <= 0.f) return failed("E_ARGS", "array: along.spacing is positive");
    }
    if (has_step == !path.empty()) return failed("E_ARGS", "array: give step:[x,y,z] or along:{points, spacing?}, not both");
    const f32  turn = static_cast<f32>(args["turn"].as_number(0));
    const bool snap = args["snap"].is_string() && args["snap"].as_string() == "surface";

    const SceneSnapshot&     scene = ctx.current();
    std::size_t              lowest = 0;   // it finds the floor; the others keep their places beside it
    std::vector<u32>         own;
    std::vector<ActorRow>    rows;
    for (std::size_t i = 0; snap && i < sources.size(); ++i) {
        const std::optional<u32> row = scene.find_handle(sources[i].handle);
        if (!row) return failed("E_TARGET_GONE", "array: " + sources[i].handle + " is not in the scene index");
        rows.push_back(scene.row(*row));
        if (rows[i].bounds.lo.y < rows[lowest].bounds.lo.y) lowest = i;
        const std::vector<u32> tree = rows_of(scene, ctx.shell.document(), sources[i].tree);
        own.insert(own.end(), tree.begin(), tree.end());
    }
    const std::optional<DrawnGeometry> drawn = snap ? drawn_for(ctx, scene) : std::nullopt;
    std::vector<std::vector<Trs>>      rounds;
    Json                               poses = Json::array();
    f32                                worst = 0.f;
    for (u32 i = 1; i < count; ++i) {
        const f32 k = static_cast<f32>(g_mutant_array_off_by_one ? i + 1 : i);
        Vec3      move = step * k;
        if (!has_step) {
            const std::optional<Vec3> at = point_along(path, spacing * k);
            if (!at) return failed("E_ARGS", "array: the path is shorter than " + std::to_string(count - 1) + " x " + num(spacing).dump() + " m");
            move = *at - sources.front().transform.pos;
        }
        if (snap) {
            const Vec3      from = sources[lowest].transform.pos + move;
            const Footprint fp   = footprint_of(rows[lowest], sources[lowest].transform);
            const f32       yaw  = rows[lowest].yaw + turn * k;
            Relation        rel;
            rel.at           = from - quat_rotate(quat_from_yaw_deg(yaw), fp.pivot);
            rel.yaw          = yaw;
            rel.snap_surface = true;
            rel.exclude      = own;
            const Result<PlacedPose> pose = solve_placement(scene, SpatialQueries(scene, drawn ? &*drawn : nullptr), rel, fp);
            if (!pose.ok()) return failed_from(pose);
            if (!pose.value().residual.satisfied) return failed("E_PLACEMENT_UNSATISFIED", "array copy " + std::to_string(i) + ": " + unmet_text(pose.value().residual));
            move  = move + (pose.value().pos - from);
            worst = std::max(worst, pose.value().residual.moved_m);
        }
        std::vector<Trs>& places = rounds.emplace_back();
        for (const Target& s : sources) {
            Trs to = s.transform;
            to.pos = s.transform.pos + move;
            to.rot = unit(quat_mul(quat_from_yaw_deg(turn * k), s.transform.rot));
            places.push_back(to);
            poses.push(vec_json(to.pos, 3));
        }
    }
    Result<CopiesMade> made = make_copies(ctx, ids_of(sources), rounds);
    if (!made.ok()) return failed_from(made);
    if (snap) made.value().result.residual_m = worst;
    made.value().result.value_json = poses.dump();
    return std::move(made.value().result);
}

Result<OpResult> run_scatter(OpContext& ctx, const Json& args) {
    const Json& from = args["from"];
    if (!from.is_object() || from.size() != 1) return failed("E_ARGS", "scatter: `from` is a create source, e.g. {\"copy_of\":\"<handle>\"}");
    const double n = args["n"].as_number(0);
    if (n < 1 || n > kMaxCopies || n != std::floor(n)) return failed("E_ARGS", "scatter: n is a whole number from 1 to 1000");
    const u32            count = static_cast<u32>(n);
    const SceneSnapshot& snap  = ctx.current();
    Region               region;
    if (args["region"].is_string()) {
        const std::optional<u16> r = snap.regions().find(args["region"].as_string());
        if (!r) {
            std::string known;
            for (const Region& g : snap.regions().list) known += (known.empty() ? "" : ", ") + g.name;
            return failed("E_ARGS", "scatter: no region \"" + args["region"].as_string() + "\"; the regions are " + known);
        }
        region = snap.regions().list[*r];
    } else if (Vec3 c, h; args["box"].is_object() && read_vec3(args["box"]["center"], c) && read_vec3(args["box"]["half"], h)) {
        region.name = "box";
        region.box  = box_around(c, h);
    } else {
        return failed("E_ARGS", "scatter: give region:\"<name>\" or box:{center:[x,y,z], half:[x,y,z]}");
    }

    const Json& seed_arg = args["seed"];
    if (!seed_arg.is_null() && (!seed_arg.is_number() || std::floor(seed_arg.as_number()) != seed_arg.as_number() || seed_arg.as_number() < 0 ||
                                seed_arg.as_number() > 4294967295.0)) {
        return failed("E_ARGS", "scatter: seed is a whole number from 0 to 4294967295");
    }
    Footprint fp;
    fp.pivot = {};
    if (Vec3 size; read_vec3(args["footprint"], size)) {
        fp.half = {std::max(size.x, 0.02f) * 0.5f, std::max(size.y, 0.02f) * 0.5f, std::max(size.z, 0.02f) * 0.5f};
    } else if (from.find("copy_of")) {
        Result<std::vector<Target>> tg = targets(ctx, from["copy_of"], 1);
        if (!tg.ok()) return failed_from(tg);
        const std::optional<u32> row = snap.find_handle(tg.value().front().handle);
        if (row) fp = footprint_of(snap.row(*row), tg.value().front().transform);
    } else {
        return failed("E_ARGS", "scatter: give footprint:[x,y,z] (metres) for a source other than copy_of, so picks keep the object clear of walls");
    }
    // Spacing at least the footprint's diagonal, so two picks never overlap whatever their yaw.
    const f32 spacing = std::max(static_cast<f32>(args["min_spacing"].as_number(2)), 2.f * std::sqrt(fp.half.x * fp.half.x + fp.half.z * fp.half.z));
    const u32 seed    = g_mutant_scatter_unseeded ? std::random_device{}() : static_cast<u32>(args["seed"].as_number(1));
    const std::optional<DrawnGeometry> drawn = drawn_for(ctx, snap);
    const std::vector<Vec3> picks = free_space(SpatialQueries(snap, drawn ? &*drawn : nullptr), region, fp, count, spacing, seed);
    if (picks.size() < count && !args["allow_fewer"].as_bool(false)) {
        return failed("E_PLACEMENT_UNSATISFIED", "scatter: " + region.name + " fits " + std::to_string(picks.size()) + " of " + std::to_string(count) +
                                                     " at " + num(spacing).dump() + " m spacing; nothing was created. Lower n or min_spacing, or pass allow_fewer:true");
    }
    f32 scale_lo = 1.f, scale_hi = 1.f;
    if (const Json& range = args["random_scale"]; !range.is_null()) {
        const bool numbers = range.is_array() && range.size() == 2 && range.items()[0].is_number() && range.items()[1].is_number();
        if (numbers) scale_lo = static_cast<f32>(range.items()[0].as_number()), scale_hi = static_cast<f32>(range.items()[1].as_number());
        if (!numbers || !(scale_lo >= 0.05f && scale_lo <= scale_hi && scale_hi <= 20.f)) {
            return failed("E_ARGS", "scatter: random_scale is [smallest, largest], a size multiplier from 0.05 to 20");
        }
    }
    std::mt19937 yaw_rng(seed ^ 0x5bd1e995u);
    std::mt19937 scale_rng(seed ^ 0x27d4eb2fu);
    const OpDef* create    = find_op("create");
    const OpDef* transform = find_op("transform");
    OpResult     result;
    Json         poses = Json::array();
    const Json&  copied = from["copy_of"];
    const bool   copies_object = from.find("copy_of") != nullptr && !(copied.is_string() && handle_kind(copied.as_string()) == HandleKind::Light);
    if (copies_object) {
        Result<std::vector<Target>> tg = targets(ctx, copied, 1);
        if (!tg.ok()) return failed_from(tg);
        std::vector<std::vector<Trs>> rounds;
        for (const Vec3& p : picks) {
            Trs to = tg.value().front().transform;
            to.pos = p;
            const double yaw = args["random_yaw"].as_bool(false) ? static_cast<double>(yaw_rng() % 360u) : args["yaw"].as_number(0);
            to.rot = unit(quat_mul(quat_from_yaw_deg(static_cast<f32>(yaw)), to.rot));
            if (scale_hi != 1.f || scale_lo != 1.f) to.scale = to.scale * std::uniform_real_distribution<f32>(scale_lo, scale_hi)(scale_rng);
            rounds.push_back({to});
            poses.push(vec_json(p, 3));
        }
        if (!rounds.empty()) {
            Result<CopiesMade> made = make_copies(ctx, ids_of(tg.value()), rounds);
            if (!made.ok()) return failed_from(made);
            result = std::move(made.value().result);
        }
    }
    for (const Vec3& p : copies_object ? std::vector<Vec3>() : picks) {
        Json op = Json::object();
        op.set("from", from);
        op.set("at", exact(p));
        if (args["random_yaw"].as_bool(false)) op.set("yaw", static_cast<double>(yaw_rng() % 360u));
        else if (args["yaw"].is_number()) op.set("yaw", args["yaw"]);
        Result<OpResult> made = create->run(ctx, op);
        if (!made.ok()) return made;
        if (scale_hi != 1.f || scale_lo != 1.f) {
            if (made.value().added.empty() || transform == nullptr) return failed("E_NOTHING_CREATED", "scatter: a copy made nothing to scale");
            const f32 size = std::uniform_real_distribution<f32>(scale_lo, scale_hi)(scale_rng);
            Json      grow = Json::object();
            grow.set("id", id_json(made.value().added.front()));   // the copy's root: its parts scale with it
            grow.set("scale_by", static_cast<double>(size));
            Result<OpResult> scaled = transform->run(ctx, grow);
            if (!scaled.ok()) return scaled;
        }
        result.added.insert(result.added.end(), made.value().added.begin(), made.value().added.end());
        result.warnings.insert(result.warnings.end(), made.value().warnings.begin(), made.value().warnings.end());
        poses.push(vec_json(p, 3));
    }
    if (picks.size() < count) result.warnings.push_back("scatter: placed " + std::to_string(picks.size()) + " of " + std::to_string(count));
    result.value_json = poses.dump();
    return result;
}

Result<OpResult> run_key_bind(OpContext& ctx, const Json& args) {
    if (!args["key"].is_string() || args["key"].as_string().empty()) return failed("E_ARGS", "key.bind: key is a non-empty string");
    const std::string spec   = args["spec"].is_string() ? args["spec"].as_string() : std::string();
    const std::string object = args["object"].is_null() ? std::string() : args["object"].dump();
    if (args["drop"].as_bool(false)) {
        if (const KeyEntry* e = find_key(ctx, args["key"].as_string()); e && e->spec != spec && !g_mutant_keys_by_nodeid && handle_of_key(ctx, args["key"].as_string())) {
            return failed("E_KEY_EXISTS", "key.bind: key " + args["key"].as_string() + " belongs to " + (e->spec.empty() ? std::string("a create") : "spec " + e->spec) +
                                              "; only its owner can drop it");
        }
        bind_key(ctx, args["key"].as_string(), {}, spec, {});
        return OpResult{};
    }
    Result<std::string> h = single_target(ctx, targets_of(args), "key.bind");
    if (!h.ok()) return failed_from(h);
    if (const KeyEntry* e = find_key(ctx, args["key"].as_string()); e && e->spec != spec && !g_mutant_keys_by_nodeid) {
        if (const std::optional<std::string> held = handle_of_key(ctx, args["key"].as_string()); held && *held != h.value()) {
            return failed("E_KEY_EXISTS", "key.bind: key " + args["key"].as_string() + " already names " + *held +
                                              (e->spec.empty() ? std::string() : " for spec " + e->spec) + "; only its own spec can rebind it");
        }
    }
    bind_key(ctx, args["key"].as_string(), h.value(), spec, object);
    return OpResult{};
}

const bool registered = [] {
    OpDef place;
    place.name      = "place";
    place.signature = "place {id|ids, at?|near?|between?|on?, dist?, facing?, yaw?, snap?:\"surface\", avoid_overlap?, clearance?, region?, grid_snap?, offset?, drop_max?} | {ids, line_up:\"x\"|\"y\"|\"z\", to?:\"min\"|\"center\"|\"max\"} | {ids, spread:axis}";
    place.summary   = "Moves objects (with their parts) to a solved pose: on surfaces, near or between objects, clear of overlaps; reports residual_m. "
                      "line_up aligns their bounds on one axis; spread spaces them evenly.";
    place.examples  = {R"({"op":"place","id":"$c1","on":"floor","near":"key:c0","dist":3,"avoid_overlap":true})"};
    place.cost_ms   = 1.0;
    place.run       = run_place;
    register_op(std::move(place));

    OpDef pose;
    pose.name      = "pose";
    pose.signature = "pose {id|ids, pos?:[x,y,z], yaw?}";
    pose.summary   = "Sets an object's pivot position and absolute yaw; its parts move and turn with it.";
    pose.examples  = {R"({"op":"pose","id":"key:c1","pos":[4,0,-12],"yaw":90})"};
    pose.run       = run_pose;
    register_op(std::move(pose));

    OpDef mirror;
    mirror.name      = "mirror";
    mirror.signature = "mirror {ids, mode?:\"rotate_180\"|\"mirror\"|\"rotate\", center?, plane?:{point?,normal}, deg?, count?, strict?, swap_team?:true, onto?, key?}";
    mirror.summary   = "Copies objects to the other team's side: rotate_180 (a half-turn about the arena centre, exact for any mesh), a mirror reflection "
                       "in any plane, or rotate: count copies each turned a further deg about +Y through center (N-way symmetry; teams untouched).";
    mirror.examples  = {R"({"op":"mirror","ids":["$c1","$row.added"],"mode":"rotate_180","swap_team":true})",
                        R"({"op":"mirror","ids":["<handle>","<handle 2>"],"mode":"rotate","deg":120,"count":2,"center":[0,0,0]})"};
    mirror.cost_ms   = 0.6;
    mirror.run       = run_mirror;
    register_op(std::move(mirror));

    OpDef array;
    array.name      = "array";
    array.signature = "array {id|ids, n, step:[x,y,z] | along:{points:[[x,y,z],...], spacing?}, turn?, snap?:\"surface\"}";
    array.summary   = "Makes n-1 copies of one object, or of several as a set whose links follow the copies, step apart (or along a path), each turned `turn` degrees more than the last.";
    array.examples  = {R"({"op":"array","id":"$c1","n":4,"step":[2.5,0,0],"as":"$row"})"};
    array.cost_ms   = 1.0;
    array.run       = run_array;
    register_op(std::move(array));

    OpDef scatter;
    scatter.name      = "scatter";
    scatter.signature = "scatter {from, region|box:{center,half}, n, min_spacing?:2, seed?:1, footprint?:[x,y,z], yaw?|random_yaw?, random_scale?:[lo,hi], allow_fewer?}";
    scatter.summary   = "Creates n objects on free floor in a region, spaced and clear of overlaps; the same seed gives the same result.";
    scatter.examples  = {R"({"op":"scatter","from":{"copy_of":"<handle>"},"box":{"center":[0,0,0],"half":[10,0,10]},"n":6,"min_spacing":3,"seed":7})"};
    scatter.cost_ms   = 5.0;
    scatter.run       = run_scatter;
    register_op(std::move(scatter));

    OpDef key_bind;
    key_bind.name      = "key.bind";
    key_bind.signature = "key.bind {id, key, spec?, object?} | {key, drop:true}";
    key_bind.summary   = "Names an object with an agent key (later targets say key:<k>), or drops the key.";
    key_bind.examples  = {R"({"op":"key.bind","id":"$c1","key":"crate_1"})"};
    key_bind.cost_ms   = 0.05;
    key_bind.run       = run_key_bind;
    register_op(std::move(key_bind));
    return true;
}();

}  // namespace
}  // namespace echo::agent
