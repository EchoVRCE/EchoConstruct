#include "placement_stage.hpp"
#include <echo/bakes/chart_plan.hpp>

#include <echo/assembler/bake_stage.hpp>
#include <echo/assembler/package.hpp>
#include <echo/assembler/stages.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/lightmap_resource.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/probe_choice.hpp>
#include <echo/codecs/scene_emit.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/codecs/zone_frames.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/minted_name.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace echo {
namespace {

// ── Pose arithmetic. Quaternions are unit, as every stored rotation is. ─────────────────────────

Vec3 scaled(Vec3 v, f32 s) { return {v.x * s, v.y * s, v.z * s}; }

using codecs::carry_point;
using codecs::largest_scale_ratio;

Quat conjugate(Quat q) { return {-q.x, -q.y, -q.z, q.w}; }

Quat multiply(Quat a, Quat b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

bool same_pose(const Trs& a, const Trs& b) { return std::memcmp(&a, &b, sizeof(Trs)) == 0; }
// An imported actor's transform can differ from its scene pose by float noise; that is no move.
bool near_pose(const Trs& a, const Trs& b) {
    const auto near = [](f32 x, f32 y, f32 eps) { return std::fabs(x - y) <= eps; };
    return near(a.pos.x, b.pos.x, 1e-4f) && near(a.pos.y, b.pos.y, 1e-4f) && near(a.pos.z, b.pos.z, 1e-4f)
           && near(a.rot.x, b.rot.x, 1e-6f) && near(a.rot.y, b.rot.y, 1e-6f) && near(a.rot.z, b.rot.z, 1e-6f)
           && near(a.rot.w, b.rot.w, 1e-6f) && near(a.scale.x, b.scale.x, 1e-6f) && near(a.scale.y, b.scale.y, 1e-6f)
           && near(a.scale.z, b.scale.z, 1e-6f);
}


// ── Reading the Document ────────────────────────────────────────────────────────────────────────

const model::Resource* resource_named(const model::Document& doc, std::string_view type_name) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(type_name)));
    for (const model::Resource& res : doc.resources) {
        if (res.kind == model::ResourceKind::Opaque && res.name == name) return &res;
    }
    return nullptr;
}

template <class T>
const T* value_of(const std::vector<std::pair<FieldId, model::FieldValue>>& fields, FieldId id) {
    for (const auto& [field, value] : fields) {
        if (field == id) return std::get_if<T>(&value.v);
    }
    return nullptr;
}

template <class T>
void set_value(std::vector<std::pair<FieldId, model::FieldValue>>& fields, FieldId id, T value) {
    for (auto& [field, stored] : fields) {
        if (field == id) {
            if (std::holds_alternative<T>(stored.v)) stored.v = value;
            return;
        }
    }
}

CsNameHash system_of(std::string_view type_name) {
    for (const codecs::CrEmitter& e : codecs::cr_emitters()) {
        if (e.type_name == type_name) return e.system;
    }
    return CsNameHash{};
}

std::string prop_name(const model::Actor& actor) {
    if (actor.name.empty()) return foundation::id_name(static_cast<u64>(actor.nodeid), foundation::IdKind::Actor);
    return persistence::shown_actor_name(actor.name);
}

Diagnostic issue(Severity severity, std::string code, std::string message, std::string_view subject) {
    return {severity, std::move(code), std::move(message), std::string(subject), {}};
}

}  // namespace

// ── The component tables ────────────────────────────────────────────────────────────────────────

PlacementPoses::PlacementPoses(const model::Document& doc) {
    fields_.transform = system_of("CTransformCRWin10");
    fields_.aabb = system_of("CLevelAABBCRWin10");
    fields_.sphere = system_of("CBoundingSphereCRWin10");
    const auto id = [](CsNameHash system, std::string_view name, bool& ok) {
        const std::optional<FieldId> f = codecs::record_field_id(system, name);
        ok = ok && f.has_value();
        return f.value_or(FieldId{});
    };
    bool ok = true;
    fields_.init_rotation = id(fields_.transform, "init_rotation", ok);
    fields_.init_position = id(fields_.transform, "init_position", ok);
    fields_.init_scale = id(fields_.transform, "init_scale", ok);
    fields_.box_lo = id(fields_.aabb, "box.b", ok);
    fields_.box_hi = id(fields_.aabb, "box.t", ok);
    fields_.centre_x = id(fields_.sphere, "centerx", ok);
    fields_.centre_y = id(fields_.sphere, "centery", ok);
    fields_.centre_z = id(fields_.sphere, "centerz", ok);
    fields_.radius = id(fields_.sphere, "radius", ok);
    fields_.resolved = ok;

    fields_.flag_base = system_of("CR15FlagBaseCRWin10");
    bool goal_ok = true;
    const auto goal_field = [&](const std::string& name) { return id(fields_.flag_base, name, goal_ok); };
    int b = 0;
    for (const std::string box : {"respawnbox", "goalbox"}) {
        goal_.boxes[b++] = {goal_field(box + ".pos"), goal_field(box + ".rot"), goal_field(box + ".half")};
    }
    int k = 0;
    for (const std::string sphere :
         {"respawnsphere", "goalsphere", "shotongoalsphere", "scorezone0", "scorezone1", "scorezone2"}) {
        goal_.spheres[k++] = {goal_field(sphere + ".centre"), goal_field(sphere + ".radius")};
    }
    goal_.resolved = goal_ok;

    if (const model::Resource* scene = resource_named(doc, codecs::scene_emitter().type_name)) {
        if (const auto* body = std::get_if<model::OpaqueBody>(&scene->body)) {
            Result<codecs::ImportPoses> poses = codecs::scene_import_poses_from_body(*body);
            if (poses.has_value()) {
                import_poses_.reserve(poses.value().size());
                for (const auto& [nodeid, pose] : poses.value()) import_poses_.emplace(nodeid, pose);
            }
        }
    }
}

Trs PlacementPoses::reference_pose(const model::Actor& actor) const {
    return codecs::bounds_reference_pose(import_poses_, actor);
}

void PlacementPoses::derive_record(CsNameHash system, const model::Actor& actor,
                                   std::vector<std::pair<FieldId, model::FieldValue>>& fields) const {
    if (codecs::is_zone_system(system)) {
        const model::ComponentInstance zone{system, {}, fields};
        codecs::drop_zone_reference(fields);
        if (codecs::zone_hangs_on_object(zone)) return;
        const auto imported = import_poses_.find(static_cast<u64>(actor.nodeid));
        const Trs* import_pose = imported != import_poses_.end() ? &imported->second : nullptr;
        codecs::carry_zone_shapes(system, codecs::zone_reference(import_pose, actor, zone), actor.transform, fields);
        return;
    }
    if (!fields_.resolved) return;
    const Trs& now = actor.transform;
    if (system == fields_.transform) {
        set_value(fields, fields_.init_rotation, now.rot);
        set_value(fields, fields_.init_position, now.pos);
        set_value(fields, fields_.init_scale, now.scale);
        return;
    }
    if (system != fields_.aabb && system != fields_.sphere && system != fields_.flag_base) return;
    const Trs ref = reference_pose(actor);
    if (same_pose(ref, now)) return;

    if (system == fields_.flag_base) {
        if (goal_.resolved && !near_pose(ref, now)) derive_goal_volumes(ref, now, fields);
        return;
    }

    if (system == fields_.aabb) {
        const Vec3* lo = value_of<Vec3>(fields, fields_.box_lo);
        const Vec3* hi = value_of<Vec3>(fields, fields_.box_hi);
        if (lo == nullptr || hi == nullptr) return;
        Vec3 out_lo{INFINITY, INFINITY, INFINITY};
        Vec3 out_hi{-INFINITY, -INFINITY, -INFINITY};
        for (int corner = 0; corner < 8; ++corner) {
            const Vec3 p{(corner & 1) ? hi->x : lo->x, (corner & 2) ? hi->y : lo->y, (corner & 4) ? hi->z : lo->z};
            const Vec3 q = carry_point(ref, now, p);
            out_lo = {std::min(out_lo.x, q.x), std::min(out_lo.y, q.y), std::min(out_lo.z, q.z)};
            out_hi = {std::max(out_hi.x, q.x), std::max(out_hi.y, q.y), std::max(out_hi.z, q.z)};
        }
        set_value(fields, fields_.box_lo, out_lo);
        set_value(fields, fields_.box_hi, out_hi);
        return;
    }
    const f32* x = value_of<f32>(fields, fields_.centre_x);
    const f32* y = value_of<f32>(fields, fields_.centre_y);
    const f32* z = value_of<f32>(fields, fields_.centre_z);
    const f32* r = value_of<f32>(fields, fields_.radius);
    if (x == nullptr || y == nullptr || z == nullptr || r == nullptr) return;
    const Vec3 centre = carry_point(ref, now, {*x, *y, *z});
    const f32 radius = *r * largest_scale_ratio(ref, now);
    set_value(fields, fields_.centre_x, centre.x);
    set_value(fields, fields_.centre_y, centre.y);
    set_value(fields, fields_.centre_z, centre.z);
    set_value(fields, fields_.radius, radius);
}

// A goal whose actor is moved, rotated or copied must score where it now stands, so every volume is
// carried from the pose it was baked at. A box turns with the actor; its half-extents, like a
// sphere's radius, grow by the largest scale ratio, which is exact for uniform scale. A zero-size
// shape is one the goal does not use (arena_a's respawn box and sphere): it stays as stored.
void PlacementPoses::derive_goal_volumes(const Trs& ref, const Trs& now,
                                         std::vector<std::pair<FieldId, model::FieldValue>>& fields) const {
    const Quat turn = multiply(now.rot, conjugate(ref.rot));
    const f32  grow = largest_scale_ratio(ref, now);
    for (const GoalBox& box : goal_.boxes) {
        const Vec3* size = value_of<Vec3>(fields, box.half);
        if (size == nullptr || (size->x == 0.f && size->y == 0.f && size->z == 0.f)) continue;
        if (const Vec3* pos = value_of<Vec3>(fields, box.pos)) set_value(fields, box.pos, carry_point(ref, now, *pos));
        if (const Quat* rot = value_of<Quat>(fields, box.rot)) set_value(fields, box.rot, multiply(turn, *rot));
        if (const Vec3* half = value_of<Vec3>(fields, box.half)) set_value(fields, box.half, scaled(*half, grow));
    }
    for (const GoalSphere& sphere : goal_.spheres) {
        const f32* size = value_of<f32>(fields, sphere.radius);
        if (size == nullptr || *size == 0.f) continue;
        if (const Vec3* c = value_of<Vec3>(fields, sphere.centre)) set_value(fields, sphere.centre, carry_point(ref, now, *c));
        if (const f32* r = value_of<f32>(fields, sphere.radius)) set_value(fields, sphere.radius, *r * grow);
    }
}

// ── The scene file ──────────────────────────────────────────────────────────────────────────────
namespace {

// The scene is composed by codecs::emit_scene, the one writer of the file (FROMSCRATCH SE).
void emit_scene(AssembleCtx& ctx) {
    const codecs::ResourceEmitter& emitter = codecs::scene_emitter();
    Result<std::vector<u8>> bytes = codecs::emit_scene(ctx.doc());
    for (const Diagnostic& d : bytes.diagnostics()) ctx.report(d);
    if (!bytes.has_value()) return;
    // The irradiance volumes the lighting bake wrote replace the scene's own (seam IrradianceVolumes); a blank
    // map without them takes its sky-only volumes.
    const BakeStageInput* bake = bake_input(ctx);
    const bakes::LightingArtifacts* volumes = nullptr;
    if (bake != nullptr && bake->bake.lighting && !bake->bake.lighting->irradiance_block.empty()) volumes = bake->bake.lighting.get();
    else if (bake != nullptr && bake->sky_volumes) volumes = bake->sky_volumes.get();
    if (volumes != nullptr) {
        bytes = codecs::splice_irradiance_volumes(bytes.value(), volumes->irradiance_block);
        for (const Diagnostic& d : bytes.diagnostics()) ctx.report(d);
        if (!bytes.has_value()) return;
    }
    ctx.pkg().add(emitter.type, kSelfNamed, emitter.layout, bytes.value());
    ctx.pkg().write_identity(emitter.type, kSelfNamed, kIdentityNameSlot, ctx.doc().identity.self);
}

// ── The static-instance file ────────────────────────────────────────────────────────────────────

bool signed_less(u64 a, u64 b) { return static_cast<i64>(a) < static_cast<i64>(b); }

// Drops the UVs no row addresses any more (a deleted prop's), so deleting what an edit added gives
// back the stock pool. Stock spans tile the pool exactly, so on an unedited level this is the identity.
void compact_lightmap_uvs(std::vector<codecs::StaticInstanceMesh>& meshes, std::vector<u32>& pool) {
    struct Range {
        u64 first, end, moved_to;
    };
    std::vector<std::pair<u64, u64>> spans;
    spans.reserve(meshes.size());
    for (const codecs::StaticInstanceMesh& m : meshes) {
        spans.emplace_back(m.first_lightmap_vertex, u64{m.first_lightmap_vertex} + m.lightmap_vertex_count);
    }
    std::sort(spans.begin(), spans.end());
    std::vector<Range> kept;
    for (const auto& [first, end] : spans) {
        if (!kept.empty() && first <= kept.back().end) {
            kept.back().end = std::max(kept.back().end, end);
        } else {
            kept.push_back({first, end, 0});
        }
    }
    std::vector<u32> compacted;
    compacted.reserve(pool.size());
    for (Range& r : kept) {
        r.moved_to = compacted.size();
        compacted.insert(compacted.end(), pool.begin() + static_cast<std::ptrdiff_t>(r.first),
                         pool.begin() + static_cast<std::ptrdiff_t>(r.end));
    }
    if (compacted.size() == pool.size()) return;
    for (codecs::StaticInstanceMesh& m : meshes) {
        const auto r = std::prev(std::upper_bound(kept.begin(), kept.end(), u64{m.first_lightmap_vertex},
                                                  [](u64 first, const Range& range) { return first < range.first; }));
        m.first_lightmap_vertex = static_cast<u32>(r->moved_to + (m.first_lightmap_vertex - r->first));
    }
    pool = std::move(compacted);
}

constexpr u32 kUnlitWord8 = 0xFFFFFFFFu;

// The flag word (its low byte the light index placement_lpidx reads) the level's rows share most; a row with
// no stock source takes it.
u16 most_common_flag(const std::vector<codecs::StaticInstance>& rows) {
    std::map<u16, std::size_t> count;
    for (const codecs::StaticInstance& row : rows) ++count[row.flag];
    u16 best = 0;
    std::size_t best_count = 0;
    for (const auto& [flag, n] : count) {
        if (n > best_count) {
            best = flag;
            best_count = n;
        }
    }
    return best;
}

// The lightmap set of each chart row of `plan`, by mesh key; nullopt when the plan is damaged.
std::optional<std::unordered_map<u64, i16>> chart_sets(const bakes::ChartPlan& plan) {
    std::unordered_map<u64, i16> set_of_row;
    set_of_row.reserve(plan.meshes_rows.size());
    for (const bakes::InstanceChart& chart : plan.instances) {
        if (u64{chart.first_span} + chart.span_count > plan.spans.size()) return std::nullopt;
        for (u32 i = 0; i < chart.span_count; ++i) set_of_row[plan.spans[chart.first_span + i].bake_id] = chart.set;
    }
    return set_of_row;
}

// The rows a placed prop claims: its mesh keys 0, 1, ... while the plan holds them.
struct RowClaim {
    u32 meshes{};
    std::optional<i16> set;
    bool two_sets{};
};
RowClaim claim_rows(const std::unordered_map<u64, i16>& set_of_row, u64 nodeid) {
    RowClaim claim;
    for (;; ++claim.meshes) {
        const auto found = set_of_row.find(codecs::lightmap_mesh_key(nodeid, claim.meshes));
        if (found == set_of_row.end()) return claim;
        if (claim.set && *claim.set != found->second) {
            claim.two_sets = true;
            return claim;
        }
        claim.set = found->second;
    }
}

// The plan's backdrop spans are not `meshes` rows (they ship with the scene's mesh list), so only rows count.
bool every_row_claimed(const bakes::ChartPlan& plan, const std::unordered_map<u64, i16>& set_of_row, std::size_t claimed) {
    return claimed == plan.meshes_rows.size()
        && std::ranges::all_of(plan.meshes_rows, [&](const bakes::MeshSpan& row) { return set_of_row.contains(row.bake_id); });
}

// Binds the baked lighting's charts: each placed prop takes the plan's rows under its own mesh keys
// and the set its chart was packed into. A prop without rows keeps its stock word8 when it is the
// stock prop itself and is unlit otherwise. The plan was keyed to this layout, so a row no placed
// prop claims means the bake is for another layout (chart_plan_places makes the same decision): that
// refuses the export, but the claimed rows still bind. False when the plan cannot be bound at all.
bool bind_chart_plan(const bakes::ChartPlan& plan, std::vector<codecs::StaticInstance>& rows,
                     const std::unordered_map<u64, u64>& sources, std::vector<codecs::StaticInstanceMesh>& meshes,
                     std::vector<Diagnostic>& issues) {
    const codecs::ResourceEmitter& emitter = codecs::static_instance_emitter();
    const std::optional<std::unordered_map<u64, i16>> set_of_row = chart_sets(plan);
    if (!set_of_row) {
        issues.push_back(issue(Severity::Blocking, "PLC.SI.CHART_PLAN", "the baked lighting's chart plan is damaged; bake again",
                               emitter.type_name));
        return false;
    }
    const std::vector<bakes::SetPage> page_of_set = bakes::set_pages(plan);
    std::size_t claimed = 0;
    for (codecs::StaticInstance& row : rows) {
        const RowClaim claim = claim_rows(*set_of_row, row.actor);
        if (claim.two_sets) {
            issues.push_back(issue(Severity::Blocking, "PLC.SI.CHART_PLAN",
                                   "static prop " + foundation::id_name(row.actor, foundation::IdKind::Actor) + " has charts in two lightmap sets; bake again",
                                   emitter.type_name));
            return false;
        }
        claimed += claim.meshes;
        if (claim.set) {
            row.word8 = bakes::page_word8(page_of_set, *claim.set);
        } else if (sources.at(row.actor) != row.actor) {
            row.word8 = kUnlitWord8;
        }
    }
    if (!every_row_claimed(plan, *set_of_row, claimed)) {
        issues.push_back(issue(Severity::Blocking, "PLC.SI.CHART_ROWS",
                               "the baked lighting has " + std::to_string(plan.meshes_rows.size())
                                   + " chart rows but the props placed now claim " + std::to_string(claimed)
                                   + "; the bake is for another layout, bake again",
                               emitter.type_name));
    }
    meshes.clear();
    meshes.reserve(plan.meshes_rows.size());
    for (const bakes::MeshSpan& span : plan.meshes_rows) meshes.push_back({span.bake_id, span.first, span.count});
    return true;
}

// A bake made before a cut charted each cut instance's owner as root geometry: the instance's rows are carried
// from the owner's baked rows, under the owner's set, until the level is baked again (MATERIALS_SPLITTER §6.7).
// A bake made after the cut charted the derived model and is kept as it is.
void carry_onto_bake(const model::Document& doc, const bakes::ChartPlan& plan, std::vector<codecs::StaticInstance>& rows,
                     std::vector<codecs::StaticInstanceMesh>& meshes, std::vector<u32>& pool, std::vector<Diagnostic>& issues) {
    const model::Resource* pool_resource = resource_named(doc, codecs::lightmap_uv_emitter().type_name);
    const auto* pool_body = pool_resource ? std::get_if<model::OpaqueBody>(&pool_resource->body) : nullptr;
    if (pool_body == nullptr) return;
    Result<codecs::CarryRecipes> recipes = codecs::recorded_carry_recipes(*pool_body);
    for (const Diagnostic& d : recipes.diagnostics()) issues.push_back(d);
    if (!recipes.has_value() || recipes.value().empty()) return;
    const std::optional<std::unordered_map<u64, i16>> set_of_row = chart_sets(plan);
    if (!set_of_row) return;   // bind_chart_plan has refused already
    codecs::RowUvs baked;
    baked.reserve(plan.meshes_rows.size());
    for (const bakes::MeshSpan& span : plan.meshes_rows) {
        if (u64{span.first} + span.count <= plan.pool.size())
            baked.emplace(span.bake_id, std::span<const u32>(plan.pool.data() + span.first, span.count));
    }
    const std::vector<bakes::SetPage> page_of_set = bakes::set_pages(plan);
    std::unordered_set<u64> replaced;
    std::vector<codecs::StaticInstanceMesh> carried;
    std::size_t unlit = 0;
    for (codecs::StaticInstance& row : rows) {
        const auto recipe = recipes.value().find(row.actor);
        if (recipe == recipes.value().end()) continue;
        const codecs::PoolCarry carry = codecs::carry_over_pool(baked, row.actor, recipe->second);
        if (carry.fit == codecs::PoolCarryFit::Charted) continue;
        for (u32 m = 0; baked.contains(codecs::lightmap_mesh_key(row.actor, m)); ++m) replaced.insert(codecs::lightmap_mesh_key(row.actor, m));
        const auto owner_set = set_of_row->find(codecs::lightmap_mesh_key(carry.owner, 0));
        if (carry.fit == codecs::PoolCarryFit::NoRoot || owner_set == set_of_row->end()) {
            row.word8 = kUnlitWord8;
            ++unlit;
            continue;
        }
        row.word8 = bakes::page_word8(page_of_set, owner_set->second);
        for (u32 m = 0; m < carry.rows.size(); ++m) {
            carried.push_back({codecs::lightmap_mesh_key(row.actor, m), static_cast<u32>(pool.size()), static_cast<u32>(carry.rows[m].size())});
            pool.insert(pool.end(), carry.rows[m].begin(), carry.rows[m].end());
        }
    }
    std::erase_if(meshes, [&](const codecs::StaticInstanceMesh& m) { return replaced.contains(m.bake_id); });
    meshes.insert(meshes.end(), carried.begin(), carried.end());
    std::sort(meshes.begin(), meshes.end(), [](const auto& a, const auto& b) { return signed_less(a.bake_id, b.bake_id); });
    if (unlit != 0) {
        issues.push_back(issue(Severity::Warning, "PLC.SI.CARRY_UNLIT",
                               std::to_string(unlit) + " split props ship unlit: the baked lighting holds neither their own "
                                   "charts nor the charts of the prop they were cut from; bake again",
                               codecs::static_instance_emitter().type_name));
    }
}

// An imported model's detail levels draw with the near level's texels. A bake charts the near mesh alone, and the game
// draws a level with no span of its own black, so each level whose vertices all come from the near mesh (the levels the
// editor makes) gets a span with those vertices' UVs. True when it added any.
bool light_import_levels(const model::Document& doc, const std::unordered_map<u64, u64>& model_of_actor,
                         std::vector<codecs::StaticInstanceMesh>& meshes, std::vector<u32>& pool, std::vector<Diagnostic>& issues) {
    using VertexKey = std::array<f32, 7>;
    const auto key_of = [](const model::MeshBody& body, std::size_t v) {
        const Vec3 p = body.positions[v];
        const Vec2 light = body.uv1_lightmap[v], uv = body.uv0.size() == body.positions.size() ? body.uv0[v] : Vec2{};
        return VertexKey{p.x, p.y, p.z, light.x, light.y, uv.x, uv.y};
    };
    std::unordered_map<u64, std::vector<std::vector<u32>>> levels_of;   // model -> per level, the near vertex behind each vertex
    std::unordered_set<u64>                                unlit;       // models whose levels can take no light
    for (const model::Resource& r : doc.resources) {
        const auto* near = std::get_if<model::MeshBody>(&r.body);
        if (near == nullptr || near->lod_tiers.empty()) continue;
        const bool in_parts = near->lod_tiers.front().from_m == 0.0f;   // over 65,535 points
        if (in_parts || near->uv1_lightmap.size() != near->positions.size()) {
            unlit.insert(static_cast<u64>(r.name));
            continue;
        }
        if (near->lod_tiers.front().near_hash != codecs::lod_near_hash(*near)) continue;
        std::map<VertexKey, u32> near_vertex;
        for (u32 v = 0; v < near->positions.size(); ++v) near_vertex.emplace(key_of(*near, v), v);
        std::vector<std::vector<u32>> levels;
        for (const model::MeshLodBand& band : near->lod_tiers) {
            const model::Resource* resource = model::find_resource(doc, band.mesh);
            const auto* body = resource != nullptr ? std::get_if<model::MeshBody>(&resource->body) : nullptr;
            if (body == nullptr || body->uv1_lightmap.size() != body->positions.size()) break;
            std::vector<u32> picks;
            for (std::size_t v = 0; v < body->positions.size(); ++v) {
                const auto found = near_vertex.find(key_of(*body, v));
                if (found == near_vertex.end()) break;
                picks.push_back(found->second);
            }
            if (picks.size() != body->positions.size()) break;
            levels.push_back(std::move(picks));
        }
        if (levels.size() == near->lod_tiers.size()) levels_of.emplace(static_cast<u64>(r.name), std::move(levels));
    }
    for (const model::Actor& a : doc.actors) {
        const auto asset = model_of_actor.find(static_cast<u64>(a.nodeid));
        if (asset == model_of_actor.end() || !unlit.erase(asset->second)) continue;   // one note per model
        issues.push_back(issue(Severity::Warning, "PLC.SI.LEVELS_UNLIT",
                               prop_name(a) + " may turn black further away: its detail levels can't use the baked light, because the "
                                   "model has more than 65,535 points or no lightmap UVs. Import it in smaller pieces with lightmap "
                                   "UVs, or remove its lower levels.",
                               a.name));
    }
    if (levels_of.empty()) return false;

    std::unordered_map<u64, codecs::StaticInstanceMesh> span_of;
    for (const codecs::StaticInstanceMesh& m : meshes) span_of.emplace(m.bake_id, m);
    std::vector<codecs::StaticInstanceMesh> added;
    for (const auto& [actor, asset] : model_of_actor) {
        const auto levels = levels_of.find(asset);
        const auto near = span_of.find(codecs::lightmap_mesh_key(actor, 0));
        if (levels == levels_of.end() || near == span_of.end() || span_of.contains(codecs::lightmap_mesh_key(actor, 1))) continue;
        if (u64{near->second.first_lightmap_vertex} + near->second.lightmap_vertex_count > pool.size()) continue;
        const u32 near_vertices = near->second.lightmap_vertex_count;
        if (std::ranges::any_of(levels->second, [&](const std::vector<u32>& picks) { return std::ranges::any_of(picks, [&](u32 v) { return v >= near_vertices; }); })) continue;
        added.push_back({actor, near->second.first_lightmap_vertex, 0});
    }
    std::ranges::sort(added, {}, &codecs::StaticInstanceMesh::bake_id);   // the pool's bytes do not depend on the map's order
    for (const codecs::StaticInstanceMesh& near : added) {
        const std::vector<std::vector<u32>>& levels = levels_of.at(model_of_actor.at(near.bake_id));
        for (u32 k = 0; k < levels.size(); ++k) {
            meshes.push_back({codecs::lightmap_mesh_key(near.bake_id, k + 1), static_cast<u32>(pool.size()), static_cast<u32>(levels[k].size())});
            for (const u32 v : levels[k]) {
                const u32 uv = pool[near.first_lightmap_vertex + v];
                pool.push_back(uv);
            }
        }
    }
    std::sort(meshes.begin(), meshes.end(), [](const auto& a, const auto& b) { return signed_less(a.bake_id, b.bake_id); });
    return !added.empty();
}

// An imported model reads its page from its SI asset. Before a bake it borrows a stock instance's page and
// texel; once its own charts are baked it reads the page the bake wrote (the level's lit page). A model
// whose shaders read the other GI k is charted into that k's page, which encode_lighting writes after the
// level's pages, and reads it whether it is imported or a stock model from another level.
void point_baked_imports_at_their_page(const model::Document& doc, const bakes::LightingArtifacts& lighting,
                                       const std::unordered_map<u64, u64>& model_of_actor, codecs::StaticInstanceResource& file) {
    const auto map_file = std::find_if(lighting.files.begin(), lighting.files.end(), [](const bakes::ArtifactFile& f) {
        return f.role == bakes::ArtifactRole::LightMapResource;
    });
    if (map_file == lighting.files.end()) return;
    Result<codecs::LightMapResource> map = codecs::read_light_map_resource(map_file->bytes);
    if (!map.has_value()) return;
    std::vector<u64> lit_pages;
    for (u64 page = 0; page < map.value().pages.size(); ++page) {
        if (map.value().pages[page][0] != codecs::kLightMapNoTexture) lit_pages.push_back(page);
    }
    if (lit_pages.empty()) return;
    const u64 lit_page = lit_pages.front();
    const std::vector<bakes::SetPage> page_of_set = bakes::set_pages(lighting.charts);
    const std::optional<std::unordered_map<u64, i16>> set_of_row = chart_sets(lighting.charts);
    std::unordered_map<u64, bool> on_other_page;
    for (const codecs::StaticInstance& row : file.instances) {
        const std::optional<i16> set = set_of_row ? claim_rows(*set_of_row, row.actor).set : std::nullopt;
        if (!set || *set < 0 || static_cast<u32>(*set) >= page_of_set.size() || page_of_set[static_cast<u32>(*set)].level_page) continue;
        const auto model = model_of_actor.find(row.actor);
        if (model != model_of_actor.end()) on_other_page[model->second] = true;
    }
    std::unordered_map<u64, bool> baked_models;
    for (const codecs::StaticInstance& row : file.instances) {
        const auto model = model_of_actor.find(row.actor);
        if (row.word8 != kUnlitWord8 && model != model_of_actor.end()) baked_models[model->second] = true;
    }
    std::unordered_map<u64, bool> mesh_body_models;
    for (const model::Resource& r : doc.resources) {
        if (std::holds_alternative<model::MeshBody>(r.body)) mesh_body_models[static_cast<u64>(r.name)] = true;
    }
    for (codecs::StaticInstanceAsset& asset : file.assets) {
        if (on_other_page.count(asset.model) != 0 && lit_pages.size() > 1) {
            asset.lightmap_page = lit_pages[1];
        } else if (baked_models.count(asset.model) != 0
                   && (mesh_body_models.count(asset.model) != 0
                       || std::find(lit_pages.begin(), lit_pages.end(), asset.lightmap_page) == lit_pages.end())) {
            asset.lightmap_page = lit_page;
        }
    }
}

void emit_static_instances(AssembleCtx& ctx, const model::OpaqueBody& body) {
    const codecs::ResourceEmitter& emitter = codecs::static_instance_emitter();
    Result<std::vector<u8>> stock = codecs::static_instance_model_from_body(body);
    for (const Diagnostic& d : stock.diagnostics()) ctx.report(d);
    if (!stock.has_value()) return;
    Result<codecs::StaticInstanceResource> decoded = codecs::decode_static_instance_resource(stock.value());
    for (const Diagnostic& d : decoded.diagnostics()) ctx.report(d);
    if (!decoded.has_value()) return;

    const BakeStageInput* bake = bake_input(ctx);
    const std::optional<ExportProbes>& probes = export_probes(ctx);
    std::vector<Diagnostic> issues;
    const std::optional<StaticInstanceTables> tables =
        plan_static_instance_tables(ctx.doc(), std::move(decoded.value()), bake != nullptr ? bake->bake.lighting.get() : nullptr,
                                    probes ? &*probes : nullptr, issues);
    bool refused = false;
    for (const Diagnostic& d : issues) {
        refused |= d.severity == Severity::Blocking;
        ctx.report(d);
    }
    if (!tables || refused) return;

    Result<std::vector<u8>> bytes = codecs::encode_static_instance_resource(tables->file);
    for (const Diagnostic& d : bytes.diagnostics()) ctx.report(d);
    if (!bytes.has_value()) return;
    ctx.pkg().add(emitter.type, kSelfNamed, emitter.layout, bytes.value());
    ctx.pkg().write_identity(emitter.type, kSelfNamed, kIdentityNameSlot, ctx.doc().identity.self);
    if (tables->pool) {
        const codecs::ResourceEmitter& uvs = codecs::lightmap_uv_emitter();
        std::vector<u8> pool_bytes = codecs::encode_lightmap_uv_pool(*tables->pool);
        ctx.pkg().add(uvs.type, kSelfNamed, uvs.layout, pool_bytes);
        ctx.pkg().write_identity(uvs.type, kSelfNamed, kIdentityNameSlot, ctx.doc().identity.self);
    }
}

class EmitPlacement final : public AssemblerStage {
public:
    EmitPlacement()
        : emits_{codecs::scene_emitter().type, codecs::static_instance_emitter().type,
                 codecs::lightmap_uv_emitter().type} {}
    std::string_view name() const override { return "EmitPlacement"; }
    std::span<const ResourceTypeHash> emits() const override { return emits_; }
    bool writes_identity() const override { return true; }
    void emit(AssembleCtx& ctx) const override { emit_placement(ctx); }

private:
    ResourceTypeHash emits_[3];
};

}  // namespace

void emit_placement(AssembleCtx& ctx) {
    const model::Document& doc = ctx.doc();
    if (const model::Resource* scene = resource_named(doc, codecs::scene_emitter().type_name)) {
        if (std::holds_alternative<model::OpaqueBody>(scene->body)) emit_scene(ctx);
    }
    if (const model::Resource* si = resource_named(doc, codecs::static_instance_emitter().type_name)) {
        if (const auto* body = std::get_if<model::OpaqueBody>(&si->body)) emit_static_instances(ctx, *body);
    }
}

std::unique_ptr<AssemblerStage> make_placement_stage() { return std::make_unique<EmitPlacement>(); }

namespace {
std::optional<StaticInstanceTables> plan_tables(const model::Document& doc, codecs::StaticInstanceResource file,
                                                const bakes::LightingArtifacts* lighting, const ExportProbes* probes,
                                                std::vector<Diagnostic>& issues, std::vector<std::string>* unfit_statics);
}  // namespace

std::optional<StaticInstanceTables> plan_static_instance_tables(const model::Document& doc, codecs::StaticInstanceResource file,
                                                                const bakes::LightingArtifacts* lighting, const ExportProbes* probes,
                                                                std::vector<Diagnostic>& issues) {
    return plan_tables(doc, std::move(file), lighting, probes, issues, nullptr);
}

// The static props whose stock lightmap rows address UVs past the level's pool (PLC.SI.LIGHTUV_SPAN): stock
// lighting cannot ship them, so Export re-bakes (bake_for_ship). Empty when the stock rows fit or the level has
// no table or pool.
std::vector<std::string> statics_needing_lightmap_rebake(const model::Document& doc) {
    std::vector<std::string> unfit;
    const model::Resource* table = resource_named(doc, codecs::static_instance_emitter().type_name);
    const auto* body = table ? std::get_if<model::OpaqueBody>(&table->body) : nullptr;
    if (body == nullptr) return unfit;
    Result<std::vector<u8>> stock = codecs::static_instance_model_from_body(*body);
    if (!stock.has_value()) return unfit;
    Result<codecs::StaticInstanceResource> decoded = codecs::decode_static_instance_resource(stock.value());
    if (!decoded.has_value()) return unfit;
    std::vector<Diagnostic> issues;
    (void)plan_tables(doc, std::move(decoded.value()), nullptr, nullptr, issues, &unfit);
    return unfit;
}

namespace {
std::optional<StaticInstanceTables> plan_tables(const model::Document& doc, codecs::StaticInstanceResource file,
                                                const bakes::LightingArtifacts* lighting, const ExportProbes* probes,
                                                std::vector<Diagnostic>& issues, std::vector<std::string>* unfit_statics) {
    const codecs::ResourceEmitter& emitter = codecs::static_instance_emitter();
    const CsNameHash sim = system_of("CStaticInstanceModelCRWin10");
    const std::optional<FieldId> asset_field = codecs::record_field_id(sim, "asset");
    if (!asset_field.has_value()) {
        issues.push_back(issue(Severity::Blocking, "PLC.SI.LAYOUT", "CStaticInstanceModelCR has no 'asset' field",
                               emitter.type_name));
        return std::nullopt;
    }

    std::unordered_map<u64, codecs::StaticInstance> stock_rows;
    for (const codecs::StaticInstance& row : file.instances) stock_rows.emplace(row.actor, row);
    std::unordered_map<u64, bool> in_actor_set;
    for (u64 nodeid : file.actor_set) in_actor_set.emplace(nodeid, true);
    std::unordered_set<u64> remapped_models;
    for (const codecs::KeyValue64& entry : file.resource_map) remapped_models.insert(entry.key);

    struct Placed {
        const model::Actor*              actor;
        const model::ComponentInstance*  sim;
    };
    std::vector<Placed> placed;
    std::unordered_map<u64, const std::string*> mesh_owner;   // stock lighting: a lightmap row's static, by bake id
    std::unordered_map<u64, u64> model_of_actor;
    for (const model::Actor* actor : model::actors_in_canonical_order(doc)) {
        for (const model::ComponentInstance& comp : actor->components) {
            if (comp.system != sim) continue;
            placed.push_back({actor, &comp});
            if (const Symbol64* model = value_of<Symbol64>(comp.fields, *asset_field))
                model_of_actor[static_cast<u64>(actor->nodeid)] = static_cast<u64>(*model);
        }
    }
    std::unordered_map<u64, u64> sources = codecs::lightmap_row_sources(doc, file);
    const std::unordered_map<u64, codecs::StockProbeWord> stock_words = codecs::stock_probe_words(doc, file);
    std::size_t unknown_probe = 0;
    std::size_t no_probe = 0;
    const u16 fresh_flag = most_common_flag(file.instances);
    // The sun lights a static row only through the row's dl bit for the sun's slot (open_sun_gate). Stock rows
    // keep their authored bits while the sun is as shipped; an added or edited sun, and every row with no stock
    // source, open the gate. A lowering failure leaves the rows alone: emit_scene refuses the export with it.
    std::optional<u32> sun_slot;
    bool sun_edited = false;
    if (Result<codecs::SceneLightTable> lights = codecs::lower_scene_lights(doc); lights.has_value()) {
        sun_slot = lights.value().sun_slot;
        sun_edited = lights.value().sun_edited;
    }

    std::vector<codecs::StaticInstance> rows;
    std::vector<u64> actor_set;
    std::vector<codecs::StaticInstanceMesh> meshes;   // rebuilt from the placed actors: a deleted one's rows go
    rows.reserve(placed.size());
    bool refused = false;
    for (const Placed& p : placed) {
        const u64 nodeid = static_cast<u64>(p.actor->nodeid);
        const u32* slot = value_of<u32>(p.sim->fields, codecs::slot_field());
        const auto source_of = sources.find(nodeid);
        // No placed prop of this model keeps a row (every stock instance of it was deleted). Its stock
        // instance data went with them, but a bake charts the prop on its own, so it gets a row of its own.
        const bool fresh = source_of == sources.end();
        if (fresh && lighting == nullptr) {
            refused = true;
            issues.push_back(issue(Severity::Blocking, "PLC.SI.NEW_MODEL",
                             "static prop " + prop_name(*p.actor)
                                 + " draws a model no other placed prop in this level uses, so the level's stock "
                                   "lighting holds nothing for it; bake the level's lighting to light it",
                                   p.actor->name));
            continue;
        }
        if (slot == nullptr) {
            refused = true;
            issues.push_back(issue(Severity::Blocking, "PLC.SI.NO_SLOT",
                             "static prop " + prop_name(*p.actor) + " has no CStaticInstanceModelCR slot",
                                   p.actor->name));
            continue;
        }
        const u64 source = fresh ? nodeid : source_of->second;
        codecs::StaticInstance row;
        if (fresh) {
            // bind_chart_plan gives it its chart's set; a prop the bake left uncharted stays unlit.
            row = {nodeid, kUnlitWord8, codecs::kNoProbeWord, fresh_flag, 0, 0};
            sources.emplace(nodeid, nodeid);
        } else {
            row = stock_rows.at(source);
        }
        row.actor = nodeid;
        row.model_slot = *slot;
        if (sun_slot && (fresh || sun_edited)) row.flag = codecs::open_sun_gate(row.flag, *sun_slot);
        const auto stock_word = stock_words.find(nodeid);
        const codecs::StockProbeWord* own = stock_word != stock_words.end() ? &stock_word->second : nullptr;
        if (probes) {
            const bool own_ships = own != nullptr && own->word < probes->own.size() && probes->own[own->word];
            row.asset_word = codecs::static_probe_word(own, p.actor->transform.pos, probes->points, own_ships);
            const bool in_range = probes->count == 0 ? row.asset_word == codecs::kNoProbeWord : row.asset_word < probes->count;
            if (!in_range) {
                refused = true;
                issues.push_back(issue(Severity::Blocking, "PLC.SI.PROBE_RANGE",
                                 "static prop " + prop_name(*p.actor) + " would sample reflection probe "
                                     + std::to_string(row.asset_word) + " but the level ships "
                                     + std::to_string(probes->count),
                                       p.actor->name));
                continue;
            }
        } else if (fresh) {
            ++no_probe;
        } else if (!codecs::keeps_stock_probe_word(own, p.actor->transform.pos, true)) {
            ++unknown_probe;   // keeps its source's word
        }
        rows.push_back(row);
        if (fresh) continue;
        // A copy keeps its source's word8 and aliases its source's UV spans under its own keys: the
        // engine checks only the key and the vertex count, never who owns a span.
        const std::vector<codecs::StaticInstanceMesh> spans = codecs::lightmap_meshes_of(file, source);
        for (u32 m = 0; m < spans.size(); ++m) {
            meshes.push_back({codecs::lightmap_mesh_key(nodeid, m), spans[m].first_lightmap_vertex,
                              spans[m].lightmap_vertex_count});
            if (lighting == nullptr) mesh_owner.emplace(meshes.back().bake_id, &p.actor->name);
        }
        // The game draws an actor_set member through resource_map[model] and crashes loading the level when its
        // model has no entry (CBaseInstanceModelCS::LoadAssets), so a prop whose model was swapped or edited
        // leaves the set and draws its own model.
        const auto model = model_of_actor.find(nodeid);
        if (in_actor_set.count(source) != 0 && model != model_of_actor.end() && remapped_models.contains(model->second)) {
            actor_set.push_back(nodeid);
        }
    }
    if (refused) return std::nullopt;
    if (unknown_probe != 0) {
        issues.push_back(issue(Severity::Warning, "PLC.SI.PROBE_UNKNOWN",
                         std::to_string(unknown_probe) + " moved or added static props keep their source's reflection "
                             "probe: the export does not carry the level's probe file",
                         emitter.type_name));
    }
    if (no_probe != 0) {
        issues.push_back(issue(Severity::Warning, "PLC.SI.PROBE_NONE",
                         std::to_string(no_probe) + " static props whose model has no stock instance left take no "
                             "reflection probe: bake the level's probes to give them one",
                         emitter.type_name));
    }

    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return signed_less(a.actor, b.actor); });
    std::sort(actor_set.begin(), actor_set.end(), signed_less);
    std::sort(meshes.begin(), meshes.end(), [](const auto& a, const auto& b) { return signed_less(a.bake_id, b.bake_id); });
    file.instances = std::move(rows);
    file.actor_set = std::move(actor_set);
    file.meshes = std::move(meshes);

    std::optional<std::vector<u32>> pool;
    if (lighting != nullptr) {
        if (!bind_chart_plan(lighting->charts, file.instances, sources, file.meshes, issues)) return std::nullopt;
        std::unordered_map<std::string, const model::Actor*> placed_by_subject;
        for (const Diagnostic& d : lighting->report.warnings) {
            if (d.code != bakes::kUnbakedInGameCode) continue;
            if (placed_by_subject.empty()) {
                for (const Placed& p : placed) {
                    char subject[24];
                    std::snprintf(subject, sizeof subject, "0x%016llX", static_cast<unsigned long long>(p.actor->nodeid));
                    placed_by_subject.emplace(subject, p.actor);
                }
            }
            if (const auto actor = placed_by_subject.find(d.subject); actor != placed_by_subject.end())
                issues.push_back(issue(Severity::Warning, bakes::kUnbakedInGameCode,
                                       "static prop " + actor->second->name + " won't show baked lighting in game because " + d.message,
                                       actor->second->name));
        }
        point_baked_imports_at_their_page(doc, *lighting, model_of_actor, file);
        pool = lighting->charts.pool;
        carry_onto_bake(doc, lighting->charts, file.instances, file.meshes, *pool, issues);
        light_import_levels(doc, model_of_actor, file.meshes, *pool, issues);
        file.lightmap_uv_bytes = pool->size() * codecs::kLightmapUvBytes;
    } else {
        const model::Resource* pool_resource = resource_named(doc, codecs::lightmap_uv_emitter().type_name);
        const auto* pool_body = pool_resource ? std::get_if<model::OpaqueBody>(&pool_resource->body) : nullptr;
        if (pool_body != nullptr) {
            Result<std::vector<u32>> uvs = codecs::lightmap_uvs_from_body(*pool_body);
            for (const Diagnostic& d : uvs.diagnostics()) issues.push_back(d);
            if (!uvs.has_value()) return std::nullopt;
            pool = std::move(uvs.value());
            // The pool is what ships, so the table takes its size; rows past its end are LIGHTUV_SPAN's.
            if (pool->size() * codecs::kLightmapUvBytes != file.lightmap_uv_bytes) {
                issues.push_back(issue(Severity::Info, "PLC.SI.LIGHTUV_SIZE",
                                 "the static-instance table sized the lightmap UV pool at "
                                     + std::to_string(file.lightmap_uv_bytes) + " bytes but it holds "
                                     + std::to_string(pool->size() * codecs::kLightmapUvBytes)
                                     + "; the export sizes it from the pool",
                                 emitter.type_name));
                file.lightmap_uv_bytes = pool->size() * codecs::kLightmapUvBytes;
            }
            if (light_import_levels(doc, model_of_actor, file.meshes, *pool, issues)) file.lightmap_uv_bytes = pool->size() * codecs::kLightmapUvBytes;
        }
    }
    const u64 pool_vertices = file.lightmap_uv_bytes / codecs::kLightmapUvBytes;
    std::vector<std::string> past_pool;
    std::unordered_set<const std::string*> named;
    std::optional<u64> first_past;
    for (const codecs::StaticInstanceMesh& m : file.meshes) {
        if (u64{m.first_lightmap_vertex} + m.lightmap_vertex_count <= pool_vertices) continue;
        if (!first_past) first_past = m.bake_id;
        const auto owner = mesh_owner.find(m.bake_id);
        if (owner != mesh_owner.end() && named.insert(owner->second).second) past_pool.push_back(*owner->second);
    }
    if (first_past) {
        std::string who;
        for (std::size_t i = 0; i < past_pool.size() && i < 8; ++i) who += (i == 0 ? "" : ", ") + past_pool[i];
        if (past_pool.size() > 8) who += " and " + std::to_string(past_pool.size() - 8) + " more";
        issues.push_back(issue(Severity::Blocking, "PLC.SI.LIGHTUV_SPAN",
                         (who.empty() ? "a lightmap row " + foundation::id_name(*first_past, foundation::IdKind::Mesh) : "the lightmap rows of " + who)
                             + " address UVs past the end of the level's pool; Export re-bakes their lighting, or "
                               "Bake Lighting (Ctrl+Shift+B) does it now",
                         emitter.type_name));
        if (unfit_statics != nullptr) *unfit_statics = std::move(past_pool);
        return std::nullopt;
    }
    // Stock lighting: the Document's pool, less the UVs no row addresses any more.
    if (pool && lighting == nullptr) {
        compact_lightmap_uvs(file.meshes, *pool);
        file.lightmap_uv_bytes = pool->size() * codecs::kLightmapUvBytes;
    }

    return StaticInstanceTables{std::move(file), std::move(pool)};
}
}  // namespace

bool chart_plan_places(const model::Document& doc, const bakes::ChartPlan& plan) {
    const std::optional<std::unordered_map<u64, i16>> set_of_row = chart_sets(plan);
    if (!set_of_row) return false;
    const CsNameHash sim = system_of("CStaticInstanceModelCRWin10");
    std::size_t claimed = 0;
    for (const model::Actor* actor : model::actors_in_canonical_order(doc)) {
        for (const model::ComponentInstance& comp : actor->components) {
            if (comp.system != sim) continue;
            const RowClaim claim = claim_rows(*set_of_row, static_cast<u64>(actor->nodeid));
            if (claim.two_sets) return false;
            claimed += claim.meshes;
        }
    }
    return every_row_claimed(plan, *set_of_row, claimed);
}

bakes::ChartPlan chart_plan_without(bakes::ChartPlan plan, std::span<const u64> gone) {
    const std::optional<std::unordered_map<u64, i16>> set_of_row = chart_sets(plan);
    if (!set_of_row) return plan;   // bind_chart_plan refuses it
    std::unordered_set<u64> rows;
    for (const u64 nodeid : gone)
        for (u32 mesh = 0; set_of_row->contains(codecs::lightmap_mesh_key(nodeid, mesh)); ++mesh) rows.insert(codecs::lightmap_mesh_key(nodeid, mesh));
    std::erase_if(plan.meshes_rows, [&](const bakes::MeshSpan& row) { return rows.contains(row.bake_id); });
    return plan;
}

}  // namespace echo
