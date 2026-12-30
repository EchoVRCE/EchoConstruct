// Lower_scene_lights, import_scene_sources, emit_scene (FS_SEAMS1.md §5).
#include <echo/codecs/backdrop_materials.hpp>
#include <echo/codecs/scene_emit.hpp>
#include <echo/codecs/game_level_shapes.hpp>
#include <echo/codecs/scene_graph.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <string_view>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/irradiance_volumes.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/document-model/minted_name.hpp>
#include <echo/document-model/scene_lights.hpp>
#include <echo/foundation/id_name.hpp>

#include "scene_emit_detail.hpp"

namespace echo::codecs {
namespace detail {
bool g_mask_range_refuses = false;   // bake6_tests' mask-range mutant
bool g_sun_count_refuses = false;    // bake6_tests' sun-count mutant
}  // namespace detail
namespace {

// ScenePropRow::table of a node-graph name entry (SNodeGraph, CGSceneData+2008): the 16-byte
// (nodeid, node slot) row of slot_by_name. Every actor-keyed row of a stock scene is one of these:
// the actor-keyed count equals the +816 row count on dyson (1,948) and arena_a (719).
constexpr u32 kNodeNameTable = 2008;
constexpr u32 kSunFlag = 0x100000;
constexpr u32 kDirectionalKind = 2;
constexpr u32 kLiveShadowFlag = 0x4;

static_assert(sizeof(SceneLight) == scene_detail::kSceneLightRowBytes);
static_assert(sizeof(SceneKeyValue) == 16);

bool signed_less(u64 a, u64 b) { return static_cast<i64>(a) < static_cast<i64>(b); }

std::string actor_name(u64 nodeid) { return foundation::id_name(nodeid, foundation::IdKind::Actor); }

Diagnostic issue(Severity severity, std::string code, std::string message, std::string subject = {}) {
    return Diagnostic{severity, std::move(code), std::move(message), std::move(subject), {}};
}

// A per-actor import Warning: migrate_scene_nodes keeps or drops it by subject_id, so building one takes the actor.
Diagnostic actor_warning(std::string code, std::string message, u64 actor) {
    Diagnostic d = issue(Severity::Warning, std::move(code), std::move(message), actor_name(actor));
    d.subject_id   = actor;
    d.subject_kind = foundation::IdKind::Actor;
    return d;
}

const std::string& scene_type_name() {
    static const std::string name(scene_emitter().type_name);
    return name;
}

const model::OpaqueBody* stored_scene(const model::Document& doc) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(scene_type_name())));
    for (const model::Resource& res : doc.resources) {
        if (res.kind == model::ResourceKind::Opaque && res.name == name) return std::get_if<model::OpaqueBody>(&res.body);
    }
    return nullptr;
}

std::unordered_map<u64, const model::Actor*> live_actors(const model::Document& doc) {
    std::unordered_map<u64, const model::Actor*> out;
    out.reserve(doc.actors.size());
    for (const model::Actor& a : doc.actors) out.emplace(static_cast<u64>(a.nodeid), &a);
    return out;
}

bool same_pose(const Trs& a, const Trs& b) { return std::memcmp(&a, &b, sizeof(Trs)) == 0; }

Vec3 rotate(const Quat& q, const Vec3& v) {
    const Vec3 t{2 * (q.y * v.z - q.z * v.y), 2 * (q.z * v.x - q.x * v.z), 2 * (q.x * v.y - q.y * v.x)};
    return {v.x + q.w * t.x + (q.y * t.z - q.z * t.y), v.y + q.w * t.y + (q.z * t.x - q.x * t.z),
            v.z + q.w * t.z + (q.x * t.y - q.y * t.x)};
}

// A stock row's own world pose: what an unattached imported light holds, and what D10 makes local to an owner.
Trs stock_world_pose(const SceneLight& row) {
    Trs pose;
    pose.rot = Quat{row.orientation.x, row.orientation.y, row.orientation.z, row.orientation.w};
    pose.pos = row.position;
    return pose;
}

SceneLight as_row(const std::array<u8, scene_detail::kSceneLightRowBytes>& bytes) {
    SceneLight row;
    std::memcpy(&row, bytes.data(), sizeof row);
    return row;
}

std::string light_word(const SceneLight& row) {
    if (row.kind == kDirectionalKind) return (row.flags & kSunFlag) != 0 ? "Sun" : "Directional";
    return row.kind == 1 ? "Spot" : "Point";
}

// The stored scene body with its stock light rows as the game ships them: the importer zeroes an owned
// light's position (its owner carries it), so it is put back from the owner's import pose. Every owner of a
// light stood at exactly that position at import (the pairing is by bitwise position).
struct StoredScene {
    ScenePlacementModel          model;
    SceneResource                scene;
    std::vector<SceneLight>      stock_lights;
    std::unordered_map<u64, Trs> import_poses;
};

Result<StoredScene> decode_stored_scene(const model::OpaqueBody& body) {
    Result<ScenePlacementModel> model = scene_model_from_body(body);
    if (!model.has_value()) return Result<StoredScene>(std::vector<Diagnostic>(model.diagnostics().begin(), model.diagnostics().end()));
    Result<SceneResource> scene = decode_scene_resource(model.value().remainder);
    if (!scene.has_value()) return Result<StoredScene>(std::vector<Diagnostic>(scene.diagnostics().begin(), scene.diagnostics().end()));
    if (scene.value().transforms_816.size() != model.value().prop_owners.size()
        || scene.value().lights.size() != model.value().light_owners.size()) {
        return Result<StoredScene>(std::vector<Diagnostic>{issue(Severity::Blocking, "PLC.SCENE.OWNERS",
            "the scene model's pairing does not have one entry per row; re-import the level", scene_type_name())});
    }
    StoredScene out{std::move(model.value()), std::move(scene.value()), {}, {}};
    for (const auto& [nodeid, pose] : out.model.import_poses) out.import_poses.emplace(nodeid, pose);
    out.stock_lights = out.scene.lights;
    for (std::size_t i = 0; i < out.stock_lights.size(); ++i) {
        const std::vector<u64>& owners = out.model.light_owners[i];
        if (owners.empty()) continue;
        const auto pose = out.import_poses.find(owners.front());
        if (pose == out.import_poses.end()) {
            return Result<StoredScene>(std::vector<Diagnostic>{issue(Severity::Blocking, "PLC.SCENE.NO_IMPORT_POSE",
                "the scene model pairs light row " + std::to_string(i) + " with actor " + actor_name(owners.front())
                    + " but holds no import pose for it; re-import the level",
                scene_type_name())});
        }
        out.stock_lights[i].position = pose->second.pos;
    }
    Result<StoredScene> result(std::move(out));
    for (const Diagnostic& d : model.diagnostics()) result.add(d);
    for (const Diagnostic& d : scene.diagnostics()) result.add(d);
    return result;
}

Result<StoredScene> stored_scene_of(const model::Document& doc) {
    const model::OpaqueBody* body = stored_scene(doc);
    if (body == nullptr) {
        return Result<StoredScene>(std::vector<Diagnostic>{issue(Severity::Blocking, "SCN.EMIT.NO_SCENE",
            "the level holds no " + scene_type_name() + " to emit; re-import the level", scene_type_name())});
    }
    return decode_stored_scene(*body);
}

// Â§4.4: the fields a light's PVS bits depend on.
bool visibility_equal(const std::array<u8, scene_detail::kSceneLightRowBytes>& row, const SceneLight& stored) {
    const SceneLight a = as_row(row);
    const auto same = [](const auto& x, const auto& y) { return std::memcmp(&x, &y, sizeof x) == 0; };
    return same(a.kind, stored.kind) && same(a.position, stored.position) && same(a.range, stored.range)
           && same(a.fade_range, stored.fade_range) && same(a.orientation, stored.orientation) && same(a.cone, stored.cone)
           && same(a.direction, stored.direction) && same(a.cone_cos_inner, stored.cone_cos_inner)
           && same(a.cone_cos_outer, stored.cone_cos_outer) && same(a.light_mask, stored.light_mask)
           && (a.usage & 1u) == (stored.usage & 1u) && (a.flags & kLiveShadowFlag) == (stored.flags & kLiveShadowFlag);
}

std::optional<u32> table_slot(const std::array<u8, 7 * 12>& table, std::size_t entries, const Vec3& direction) {
    for (std::size_t i = 0; i < entries; ++i) {
        if (std::memcmp(table.data() + 12 * i, &direction, sizeof(Vec3)) == 0) return static_cast<u32>(i);
    }
    return std::nullopt;
}

// lower_scene_lights plus what emit_scene also needs to write the stored body back.
struct Lowered {
    SceneLightTable                 table;
    std::size_t                     table_168_entries{};   // table_168 rows the scene carries
    std::vector<std::optional<u32>> old_to_new;            // per stored row, for the volume +56 remap
};

// The stored stock row a Document light emits verbatim (F13), if any: one with its engine id, whose pose is
// the one import_scene_lights derives (unattached: the row's own; attached: D10's local pose under an owner
// that stands at its import pose). `used` keeps two lights from emitting one stored row.
std::optional<u32> verbatim_row(const model::SceneLight& light, const StoredScene& stored,
                                const std::unordered_map<u64, std::vector<u32>>& stock_by_id,
                                const std::unordered_map<u32, const model::Actor*>& actors, const std::vector<bool>& used) {
    const auto candidates = stock_by_id.find(model::light_engine_id(light));
    if (candidates == stock_by_id.end()) return std::nullopt;
    const model::Actor* owner = nullptr;
    const Trs* owner_import = nullptr;
    if (light.attached_to) {
        const auto it = actors.find(static_cast<u32>(*light.attached_to));
        if (it == actors.end()) return std::nullopt;
        owner = it->second;
        const auto pose = stored.import_poses.find(static_cast<u64>(owner->nodeid));
        if (pose == stored.import_poses.end() || !same_pose(pose->second, owner->transform)) return std::nullopt;
        owner_import = &pose->second;
    }
    for (u32 s : candidates->second) {
        if (used[s]) continue;
        const Trs world = stock_world_pose(stored.stock_lights[s]);
        if (owner_import == nullptr) {
            if (same_pose(light.pose, world)) return s;
            continue;
        }
        Result<Trs> local = model::light_local_pose(*owner_import, world);
        if (local.has_value() && same_pose(light.pose, local.value())) return s;
    }
    return std::nullopt;
}

struct LoweringOptions {
    bool verbatim_rule{true};
};

Result<Lowered> lower_lights(const model::Document& doc, const StoredScene* stored, const LoweringOptions& options) {
    std::vector<Diagnostic> diags;
    std::vector<Diagnostic> healed;   // the poses' Warnings (LIGHT.OWNER_GONE); kept apart so they never fail the lowering
    std::unordered_map<u32, const model::Actor*> actors;
    actors.reserve(doc.actors.size());
    for (const model::Actor& a : doc.actors) actors.emplace(static_cast<u32>(a.id), &a);
    std::unordered_map<u64, std::vector<u32>> stock_by_id;
    const std::size_t stored_rows = stored ? stored->stock_lights.size() : 0;
    for (u32 s = 0; s < stored_rows; ++s) stock_by_id[stored->stock_lights[s].id].push_back(s);

    Lowered out;
    SceneLightTable& table = out.table;
    table.lights.resize(doc.lights.size());
    std::vector<bool> used(stored_rows, false);
    std::vector<std::array<u8, scene_detail::kSceneLightRowBytes>> rows(doc.lights.size());
    for (std::size_t i = 0; i < doc.lights.size(); ++i) {
        const model::SceneLight& light = doc.lights[i];
        LoweredLight& lowered = table.lights[i];
        lowered.doc_index = static_cast<u32>(i);
        SceneLight row = as_row(light.row);
        const std::optional<u32> verbatim =
            stored && options.verbatim_rule ? verbatim_row(light, *stored, stock_by_id, actors, used) : std::nullopt;
        if (verbatim) {
            used[*verbatim] = true;
            const SceneLight& stock = stored->stock_lights[*verbatim];
            row.position = stock.position;
            row.orientation = stock.orientation;
            row.direction = stock.direction;
        } else {
            Result<Trs> world = model::light_world_pose(doc, light);
            if (!world.has_value()) {
                diags.insert(diags.end(), world.diagnostics().begin(), world.diagnostics().end());
                continue;
            }
            healed.insert(healed.end(), world.diagnostics().begin(), world.diagnostics().end());
            const Trs& w = world.value();
            const Vec4 orientation{w.rot.x, w.rot.y, w.rot.z, w.rot.w};
            row.position = w.pos;
            // The row already holds the direction of an unchanged orientation; recomputing it could move its last bit.
            if (std::memcmp(&orientation, &row.orientation, sizeof orientation) != 0) {
                row.orientation = orientation;
                row.direction = rotate(w.rot, Vec3{0.f, 0.f, 1.f});
            }
        }
        std::memcpy(rows[i].data(), &row, sizeof row);
    }
    if (std::any_of(diags.begin(), diags.end(), [](const Diagnostic& d) { return d.severity == Severity::Blocking; })) {
        return Result<Lowered>(std::move(diags));
    }

    const std::span<const SceneLight> stock = stored ? std::span<const SceneLight>(stored->stock_lights) : std::span<const SceneLight>{};
    Result<LightSources> sources = light_sources(rows, stock);
    if (!sources.has_value()) return Result<Lowered>(std::vector<Diagnostic>(sources.diagnostics().begin(), sources.diagnostics().end()));
    table.light_source = std::move(sources.value().inherit);
    table.light_identity = std::move(sources.value().identity);
    out.old_to_new.assign(stored_rows, std::nullopt);

    u32 suns = 0;
    std::vector<u32> others;
    std::string demoted;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        LoweredLight& lowered = table.lights[i];
        lowered.stock_row = table.light_source[i];
        lowered.stock_identity = table.light_identity[i];
        if (lowered.stock_identity) out.old_to_new[*lowered.stock_identity] = static_cast<u32>(i);
        SceneLight row = as_row(rows[i]);
        // A light the PVS never saw has no shadow string of its own; the engine takes its non-PVS path (E13).
        if (!lowered.stock_row) row.shadow_vis_index = -1;
        std::memcpy(lowered.row.data(), &row, sizeof row);
        if (row.kind != kDirectionalKind) continue;
        // The engine takes one sun: the first in row order keeps the role and the rest lower as plain directionals.
        if ((row.flags & kSunFlag) != 0 && suns != 0 && !detail::g_sun_count_refuses) {
            row.flags &= ~kSunFlag;
            std::memcpy(lowered.row.data(), &row, sizeof row);
            const model::SceneLight& light = doc.lights[i];
            demoted += (demoted.empty() ? "" : ", ")
                       + (light.name.empty() ? "light " + std::to_string(static_cast<u32>(light.id)) : light.name);
        }
        if ((row.flags & kSunFlag) != 0) {
            ++suns;
            table.directional_rows.push_back(static_cast<u32>(i));
        } else {
            others.push_back(static_cast<u32>(i));
        }
    }
    table.directional_rows.insert(table.directional_rows.end(), others.begin(), others.end());
    if (!demoted.empty()) {
        healed.push_back(issue(Severity::Warning, "LIGHT.SUN_COUNT",
            "the level has more than one sun; the engine takes one, so " + demoted + " export as plain directional lights. "
            "Turn their sun off to match", scene_type_name()));
    }
    if (suns > 1) {
        diags.push_back(issue(Severity::Blocking, "LIGHT.SUN_COUNT",
            "the level has " + std::to_string(suns) + " suns; the engine takes one primary directional light, so turn "
            "the sun off on all but one", scene_type_name()));
    }
    if (table.directional_rows.size() > scene_detail::kDirectionalSlots) {
        diags.push_back(issue(Severity::Blocking, "LIGHT.DIR_SLOTS",
            "the level has " + std::to_string(table.directional_rows.size()) + " directional lights; the scene's direction "
            "table holds " + std::to_string(scene_detail::kDirectionalSlots) + ", so delete one", scene_type_name()));
    }
    if (!diags.empty()) return Result<Lowered>(std::move(diags));

    // table_168: a directional light's slot is the entry whose direction equals its own (E12). A stock
    // directional keeps its slot, rewritten only when its direction changed; a new one takes the lowest slot no
    // surviving directional holds.
    if (stored) {
        out.table_168_entries = std::min<std::size_t>(stored->scene.table_168.size(), scene_detail::kDirectionalSlots);
        if (out.table_168_entries != 0) std::memcpy(table.table_168.data(), stored->scene.table_168.data(), out.table_168_entries * 12);
    }
    std::array<bool, scene_detail::kDirectionalSlots> taken{};
    std::vector<u32> unslotted;
    for (u32 r : table.directional_rows) {
        const std::optional<u32> s = table.light_identity[r];
        const std::optional<u32> slot = s && stored->stock_lights[*s].kind == kDirectionalKind
            ? table_slot(table.table_168, out.table_168_entries, stored->stock_lights[*s].direction)
            : std::nullopt;
        if (!slot) {
            if (!s) unslotted.push_back(r);
            continue;
        }
        taken[*slot] = true;
        const SceneLight row = as_row(table.lights[r].row);
        std::memcpy(table.table_168.data() + 12 * *slot, &row.direction, sizeof(Vec3));
    }
    for (u32 r : unslotted) {
        const auto free = std::find(taken.begin(), taken.end(), false);
        const auto slot = static_cast<std::size_t>(free - taken.begin());
        taken[slot] = true;
        const SceneLight row = as_row(table.lights[r].row);
        std::memcpy(table.table_168.data() + 12 * slot, &row.direction, sizeof(Vec3));
        out.table_168_entries = std::max(out.table_168_entries, slot + 1);
    }
    if (suns == 1) {
        const u32 r = table.directional_rows.front();
        const SceneLight row = as_row(table.lights[r].row);
        table.sun_slot = table_slot(table.table_168, out.table_168_entries, row.direction);
        const std::optional<u32> s = table.light_identity[r];
        const SceneLight* shipped = s ? &stored->stock_lights[*s] : nullptr;
        table.sun_edited = shipped == nullptr || shipped->flags != row.flags || shipped->usage != row.usage
                        || shipped->light_mask != row.light_mask;
    }

    Result<Lowered> result(std::move(out));
    for (Diagnostic& d : diags) result.add(std::move(d));
    for (Diagnostic& d : healed) result.add(std::move(d));
    return result;
}

// Fills an empty Document::lights through the editor, so the import goes through the facade like every other
// field of the level.
class LightFill final : public model::BulkTransaction {
public:
    explicit LightFill(std::vector<model::SceneLight> lights) : lights_(std::move(lights)) {}
    bool step(model::DocumentEditor& editor, std::chrono::milliseconds) override {
        for (const model::SceneLight& light : lights_) {
            const LightId id = editor.create_light(editor.light_count());
            editor.set_light_name(id, light.name);
            editor.set_light_attachment(id, light.attached_to);
            editor.set_light_pose(id, light.pose);
            editor.set_light_baked(id, light.baked);
            editor.set_light_row(id, light.row);
        }
        return false;
    }
    void abort(model::DocumentEditor&) override {}

private:
    std::vector<model::SceneLight> lights_;
};

// G9 guard first, then G1-G4: the logical graph rebuilt canonically and +816 row i written from actor-table
// row i. Returns false with the reasons appended to `diags`.
bool rebuild_graph_and_rows(const model::Document& doc, SceneResource& scene, std::vector<Diagnostic>& diags) {
    const auto failed = [&](const auto& result) {
        diags.insert(diags.end(), result.diagnostics().begin(), result.diagnostics().end());
        return false;
    };
    const Status sources = check_scene_sources(doc);
    if (!sources.ok()) return failed(sources);
    Result<LogicalGraph> logical = logical_scene_graph(doc);
    if (!logical.has_value()) return failed(logical);
    Result<SceneNodeGraph> graph = rebuild_scene_graph(logical.value());
    if (!graph.has_value()) return failed(graph);
    Result<std::vector<ActorId>> order = scene_block_order(doc);
    if (!order.has_value()) return failed(order);
    Result<Word48Plan> plan = plan_word48(doc, order.value(), stock_category4_count(doc));
    if (!plan.has_value()) return failed(plan);
    Result<std::vector<SceneTransform>> rows = scene_transforms(doc, order.value(), plan.value());
    if (!rows.has_value()) return failed(rows);
    scene.node_graph = std::move(graph.value());
    scene.transforms_816 = std::move(rows.value());
    return true;
}

// G5: once an actor owns shapes or an object has moved, SShapeLists and +872 are written from the shape set (GLR
// writes the game level from the same set). Until then the stored bytes are what both writers give.
bool write_shape_stores(const model::Document& doc, SceneResource& scene, std::vector<Diagnostic>& diags) {
    const bool owned = std::any_of(doc.actors.begin(), doc.actors.end(),
                                   [](const model::Actor& a) { return a.scene_node && !a.scene_node->shapes.empty(); });
    if (!owned && !stored_shapes_may_move(doc)) return true;
    const auto failed = [&](const auto& result) {
        diags.insert(diags.end(), result.diagnostics().begin(), result.diagnostics().end());
        return false;
    };
    Result<ShapeSet> set = compose_shape_set(doc);
    if (!set.has_value()) return failed(set);
    Result<std::vector<u8>> lists = encode_scene_shape_lists(set.value());
    if (!lists.has_value()) return failed(lists);
    Result<std::vector<u8>> list872 = emit_shape_list(doc, set.value());
    if (!list872.has_value()) {
        const bool named = std::any_of(list872.diagnostics().begin(), list872.diagnostics().end(),
                                       [](const Diagnostic& d) { return d.code == "SCN.SHAPES.NO_ENCODER"; });
        if (!named) {
            diags.push_back(issue(Severity::Blocking, "SCN.SHAPES.NO_ENCODER",
                "the scene's +872 shape list cannot be written for this level's shapes", scene_type_name()));
        }
        return failed(list872);
    }
    scene.shape_lists = std::move(lists.value());
    scene.block_872 = std::move(list872.value());
    return true;
}

struct Composed {
    ScenePlacementModel model;
    SceneResource       scene;
};

// Steps (1)-(4) of the order: the stored body decoded, the node graph and +816 rows rebuilt, the light table
// lowered from Document::lights (rows, table_168 and the volumes' +56 light references). Backdrop entries stay
// as stored. A backdrop material swap adds its rows (BACKDROP2).
Result<Composed> compose(const model::Document& doc) {
    Result<StoredScene> stored = stored_scene_of(doc);
    if (!stored.has_value()) return Result<Composed>(std::vector<Diagnostic>(stored.diagnostics().begin(), stored.diagnostics().end()));
    std::vector<Diagnostic> diags(stored.diagnostics().begin(), stored.diagnostics().end());
    SceneResource& scene = stored.value().scene;
    // The node graph and the +816 rows are always rebuilt from the Document (FROMSCRATCH_PLAN 4.2a, G9):
    // every import fills each scene-block actor's scene_node, so +2008 scene_rows and pose pairing feed nothing.
    if (!rebuild_graph_and_rows(doc, scene, diags)) return Result<Composed>(std::move(diags));
    if (!write_shape_stores(doc, scene, diags)) return Result<Composed>(std::move(diags));
    add_backdrop_source_rows(scene, doc.backdrop_source);
    add_backdrop_material_rows(scene, doc.backdrop_materials);

    Result<Lowered> lowered = lower_lights(doc, &stored.value(), {});
    diags.insert(diags.end(), lowered.diagnostics().begin(), lowered.diagnostics().end());
    if (!lowered.has_value()) return Result<Composed>(std::move(diags));
    const Lowered& lights = lowered.value();
    scene.lights.resize(lights.table.lights.size());
    for (std::size_t i = 0; i < scene.lights.size(); ++i) scene.lights[i] = as_row(lights.table.lights[i].row);
    scene.table_168.resize(std::max(scene.table_168.size(), lights.table_168_entries));
    for (std::size_t i = 0; i < lights.table_168_entries; ++i) std::memcpy(scene.table_168[i].data(), lights.table.table_168.data() + 12 * i, 12);

    bool identity = lights.old_to_new.size() == scene.lights.size();
    for (std::size_t i = 0; i < lights.old_to_new.size() && identity; ++i) identity = lights.old_to_new[i] == static_cast<u32>(i);
    if (!identity && !scene.irradiance_volumes.empty()) {
        Result<IrradianceVolumesData> volumes = decode_irradiance_volumes(scene.irradiance_volumes);
        diags.insert(diags.end(), volumes.diagnostics().begin(), volumes.diagnostics().end());
        if (!volumes.has_value()) return Result<Composed>(std::move(diags));
        std::vector<std::array<u8, scene_detail::kSceneLightRowBytes>> rows;
        rows.reserve(lights.table.lights.size());
        for (const LoweredLight& l : lights.table.lights) rows.push_back(l.row);
        const std::vector<Diagnostic> notes =
            scene_detail::remap_volume_light_refs(volumes.value().volumes, lights.old_to_new, scene_detail::sun_row(rows));
        diags.insert(diags.end(), notes.begin(), notes.end());
        Result<std::vector<u8>> encoded = encode_irradiance_volumes(volumes.value());
        diags.insert(diags.end(), encoded.diagnostics().begin(), encoded.diagnostics().end());
        if (!encoded.has_value()) return Result<Composed>(std::move(diags));
        scene.irradiance_volumes = std::move(encoded.value());
    }

    Result<Composed> out(Composed{std::move(stored.value().model), std::move(scene)});
    for (Diagnostic& d : diags) out.add(std::move(d));
    return out;
}

template <class T, class U>
Result<T> carry_failure(const Result<U>& from) {
    return Result<T>(std::vector<Diagnostic>(from.diagnostics().begin(), from.diagnostics().end()));
}

Result<SceneLightTable> lower_with(const model::Document& doc, const LoweringOptions& options) {
    const model::OpaqueBody* body = stored_scene(doc);
    std::optional<Result<StoredScene>> stored;
    if (body != nullptr) {
        stored.emplace(decode_stored_scene(*body));
        if (!stored->has_value()) return carry_failure<SceneLightTable>(*stored);
    }
    Result<Lowered> lowered = lower_lights(doc, stored ? &stored->value() : nullptr, options);
    if (!lowered.has_value()) return carry_failure<SceneLightTable>(lowered);
    Result<SceneLightTable> out(std::move(lowered.value().table));
    for (const Diagnostic& d : lowered.diagnostics()) out.add(d);
    return out;
}

}  // namespace

Result<SceneLightTable> lower_scene_lights(const model::Document& doc) { return lower_with(doc, {}); }

Result<std::vector<model::SceneLight>> import_scene_lights(const model::Document& doc) {
    const model::OpaqueBody* body = stored_scene(doc);
    if (body == nullptr) return Result<std::vector<model::SceneLight>>(std::vector<model::SceneLight>{});
    Result<StoredScene> stored = decode_stored_scene(*body);
    if (!stored.has_value()) return carry_failure<std::vector<model::SceneLight>>(stored);
    const StoredScene& s = stored.value();
    const auto live = live_actors(doc);

    std::vector<Diagnostic> diags(stored.diagnostics().begin(), stored.diagnostics().end());
    std::vector<model::SceneLight> lights(s.stock_lights.size());
    for (std::size_t i = 0; i < lights.size(); ++i) {
        const SceneLight& stock = s.stock_lights[i];
        model::SceneLight& light = lights[i];
        light.id = LightId{static_cast<u32>(i + 1)};
        light.name = light_word(stock) + " " + std::to_string(i);
        std::memcpy(light.row.data(), &stock, sizeof stock);
        light.pose = stock_world_pose(stock);
        // Attached when every owner agrees on where the light stands (a deleted owner at its import pose, as
        // the pre-3.4 emitter placed it) and one is still in the level; else it stays where the stock row puts it.
        const std::vector<u64>& owners = s.model.light_owners[i];
        const model::Actor* first_live = nullptr;
        bool agree = true;
        for (u64 nodeid : owners) {
            const auto import_pose = s.import_poses.find(nodeid);
            if (import_pose == s.import_poses.end()) {
                return Result<std::vector<model::SceneLight>>(std::vector<Diagnostic>{issue(Severity::Blocking,
                    "PLC.SCENE.NO_IMPORT_POSE", "the scene model pairs light row " + std::to_string(i) + " with actor "
                        + actor_name(nodeid) + " but holds no import pose for it; re-import the level", scene_type_name())});
            }
            const auto actor = live.find(nodeid);
            const Vec3& at = actor != live.end() ? actor->second->transform.pos : import_pose->second.pos;
            agree = agree && std::memcmp(&at, &stock.position, sizeof(Vec3)) == 0;
            if (actor != live.end() && first_live == nullptr) first_live = actor->second;
        }
        if (owners.empty()) continue;
        if (first_live == nullptr || !agree) {
            if (!agree) {
                diags.push_back(issue(Severity::Warning, "LIGHT.IMPORT_UNATTACHED",
                    "light " + light.name + " belonged to actors that no longer stand together; it stays at its stock "
                    "pose, unattached", light.name));
            }
            continue;
        }
        const Trs& owner_import = s.import_poses.at(static_cast<u64>(first_live->nodeid));
        Result<Trs> local = model::light_local_pose(owner_import, light.pose);
        if (!local.has_value()) {
            diags.push_back(issue(Severity::Warning, "LIGHT.IMPORT_UNATTACHED",
                "light " + light.name + " cannot attach to actor " + persistence::shown_actor_name(first_live->name) + " (zero scale); it stays at its stock pose",
                light.name));
            continue;
        }
        light.attached_to = first_live->id;
        light.pose = local.value();
    }
    Result<std::vector<model::SceneLight>> out(std::move(lights));
    for (Diagnostic& d : diags) out.add(std::move(d));
    return out;
}

Result<std::size_t> fill_scene_lights(model::Document& doc, model::CommandStack& stack) {
    if (!stack.edits(doc)) {
        return Result<std::size_t>(std::vector<Diagnostic>{issue(Severity::Blocking, "LIGHT.FILL_STACK",
            "the light fill's command stack edits a different document than the one it fills", scene_type_name())});
    }
    if (!doc.lights.empty()) return Result<std::size_t>(std::size_t{0});
    Result<std::vector<model::SceneLight>> imported = import_scene_lights(doc);
    if (!imported.has_value()) return carry_failure<std::size_t>(imported);
    const std::size_t count = imported.value().size();
    LightFill fill(std::move(imported.value()));
    stack.run_bulk(fill, std::chrono::milliseconds(8));
    if (doc.lights.size() != count) {
        std::vector<Diagnostic> diags(imported.diagnostics().begin(), imported.diagnostics().end());
        diags.push_back(issue(Severity::Blocking, "LIGHT.FILL_REFUSED",
            "the level's " + std::to_string(count) + " stock lights did not all reach the document ("
                + std::to_string(doc.lights.size()) + " did)", scene_type_name()));
        return Result<std::size_t>(std::move(diags));
    }
    Result<std::size_t> out(count);
    for (const Diagnostic& d : imported.diagnostics()) out.add(d);
    return out;
}

Result<LightSources> light_sources(std::span<const std::array<u8, 360>> lowered_rows, std::span<const SceneLight> stored_rows) {
    std::unordered_map<u64, std::vector<u32>> by_id;
    by_id.reserve(stored_rows.size());
    for (u32 s = 0; s < stored_rows.size(); ++s) by_id[stored_rows[s].id].push_back(s);
    std::vector<bool> claimed(stored_rows.size(), false);
    LightSources out;
    out.inherit.resize(lowered_rows.size());
    out.identity.resize(lowered_rows.size());
    for (std::size_t r = 0; r < lowered_rows.size(); ++r) {
        u64 id = 0;
        std::memcpy(&id, lowered_rows[r].data() + offsetof(SceneLight, id), sizeof id);
        const auto candidates = by_id.find(id);
        if (candidates == by_id.end()) continue;
        // Ids are unique on 36 of the 37 stock files with lights; one model scene repeats one id on three rows.
        // Those pair in order, an unclaimed row whose visibility fields match first.
        std::optional<u32> pick;
        for (u32 s : candidates->second) {
            if (claimed[s]) continue;
            if (!pick) pick = s;
            if (visibility_equal(lowered_rows[r], stored_rows[s])) {
                pick = s;
                break;
            }
        }
        if (!pick) continue;
        claimed[*pick] = true;
        out.identity[r] = *pick;
        if (visibility_equal(lowered_rows[r], stored_rows[*pick])) out.inherit[r] = *pick;
    }
    return Result<LightSources>(std::move(out));
}

Result<SceneSourceImport> import_scene_sources(const model::Document& doc, const std::unordered_map<u64, u32>* import_slots) {
    const model::OpaqueBody* body = stored_scene(doc);
    if (body == nullptr) return Result<SceneSourceImport>(SceneSourceImport{});
    Result<ScenePlacementModel> model = scene_model_from_body(*body);
    if (!model.has_value()) return carry_failure<SceneSourceImport>(model);
    Result<SceneResource> scene = decode_scene_resource(model.value().remainder);
    if (!scene.has_value()) return carry_failure<SceneSourceImport>(scene);

    const auto live = live_actors(doc);
    std::map<u64, std::vector<model::ScenePropRow>, bool (*)(u64, u64)> by_owner(signed_less);
    for (SceneKeyValue row : scene.value().node_graph.slot_by_name.rows) {
        if (!live.contains(row.key)) continue;
        const u64 owner = row.key;
        row.key = 0;
        model::ScenePropRow prop{kNodeNameTable, std::vector<u8>(sizeof row), 0, std::nullopt};
        std::memcpy(prop.bytes.data(), &row, sizeof row);
        by_owner[owner].push_back(std::move(prop));
    }
    SceneSourceImport out;
    std::vector<Diagnostic> out_diagnostics;
    out.prop_rows.reserve(by_owner.size());
    for (auto& [owner, rows] : by_owner) out.prop_rows.emplace_back(owner, std::move(rows));

    // +816 row r is actor-table row r at import (census E), and the stored body names each row's owners by
    // import pose, so a row is found by nodeid however edits have renumbered the slots since. Actors that
    // share one pose share its rows; stock gives those in slot order, and edits keep that order among them.
    const SceneNodeGraph& g = scene.value().node_graph;
    const std::vector<SceneTransform>& rows = scene.value().transforms_816;
    const RowOwners& owners = model.value().prop_owners;
    if (owners.size() != rows.size()) {
        return Result<SceneSourceImport>(std::vector<Diagnostic>{issue(Severity::Blocking, "PLC.SCENE.OWNERS",
            "the scene model's pairing does not have one entry per row; re-import the level", scene_type_name())});
    }
    std::unordered_map<u64, std::size_t> block_node;
    for (std::size_t node = 0; node < g.slot_by_name.rows.size() && node < g.table_u32_b.size(); ++node) {
        if (g.table_u32_b[node] == 0 && node < g.names.size()) block_node.emplace(g.slot_by_name.rows[node].key, node);
    }
    std::map<std::vector<u64>, std::vector<std::size_t>> rows_by_owners;
    for (std::size_t r = 0; r < rows.size(); ++r) {
        std::vector<u64> block_owners;
        for (u64 key : owners[r]) if (block_node.contains(key)) block_owners.push_back(key);
        if (!block_owners.empty()) rows_by_owners[std::move(block_owners)].push_back(r);
    }
    const auto same_words = [&](std::size_t a, std::size_t b) {
        return rows[a].word0 == rows[b].word0 && rows[a].word8 == rows[b].word8 && rows[a].word52 == rows[b].word52
               && rows[a].word48 == rows[b].word48;
    };
    std::unordered_map<u64, Trs> import_pose;
    for (const auto& [nodeid, pose] : model.value().import_poses) import_pose.emplace(nodeid, pose);
    const auto take = [&](u64 key, const model::Actor& actor, std::size_t r) {
        const SceneTransform& row = rows[r];
        model::SceneNode sn;
        sn.names = g.names[block_node.at(key)];
        sn.w0 = row.word0;
        sn.w8 = row.word8;
        sn.w52 = row.word52;
        sn.has_w48 = row.word48 != kNoWord48;
        if (sn.has_w48) sn.w48_stock = row.word48;
        const auto pose = import_pose.find(key);
        sn.ref_pose = pose != import_pose.end() ? pose->second : actor.transform;
        out.scene_nodes.emplace_back(key, std::move(sn));
    };
    // A shared pose that lost a member to a delete leaves more rows than members. With every member's slot at
    // import (deleted ones included) the rows go to the members in that order, exactly. Without it, edits keep
    // the slot order, so each member lies between the rows of the nearest exactly placed actors before and
    // after it; the lowest and highest order-keeping assignments bracket every possible one, and a member is
    // placed only when every row in its bracket carries the same words. A member whose row stays ambiguous
    // gets a fresh node (G7, no stock word48) whose words are only those every candidate row shares, since
    // only those are certainly its own; the rest take the values of a row with no baked link (-1, -1, 0).
    struct Unresolved {
        std::vector<std::size_t>                       rows;
        std::vector<std::pair<u32, const model::Actor*>> members;   // by slot
        std::size_t                                    stored{};
    };
    const auto take_fresh = [&](const model::Actor& actor, std::span<const std::size_t> candidates, std::size_t stored,
                                std::size_t live_members) {
        const u64 key = static_cast<u64>(actor.nodeid);
        const auto shared = [&](auto word, auto none) {
            const auto first = word(rows[candidates.front()]);
            const bool same = std::all_of(candidates.begin(), candidates.end(), [&](std::size_t r) { return word(rows[r]) == first; });
            return same ? first : none;
        };
        model::SceneNode sn;
        sn.names = g.names[block_node.at(key)];
        sn.w0 = shared([](const SceneTransform& t) { return t.word0; }, ~u64{0});
        sn.w8 = shared([](const SceneTransform& t) { return t.word8; }, ~u64{0});
        sn.w52 = shared([](const SceneTransform& t) { return t.word52; }, u32{0});
        sn.has_w48 = shared([](const SceneTransform& t) { return t.word48 != kNoWord48; }, true);
        const auto pose = import_pose.find(key);
        sn.ref_pose = pose != import_pose.end() ? pose->second : actor.transform;
        out.scene_nodes.emplace_back(key, std::move(sn));
        out_diagnostics.push_back(actor_warning("SCN.IMPORT.FRESH_NODE",
            "actor " + actor_name(key) + " was saved stacked on the same spot as " + std::to_string(stored - 1) + " other actor(s), "
                + std::to_string(stored - live_members) + " of them since deleted, their saved scene rows differ, and the "
                + "project's history no longer records the delete, so its own row cannot be told apart; it gets a new scene "
                + "row built from its own data and is visible from everywhere. Check it in game", key));
    };
    const auto import_order = [&](const std::vector<u64>& group) -> std::optional<std::vector<u64>> {
        if (import_slots == nullptr) return std::nullopt;
        std::vector<std::pair<u32, u64>> slotted;
        for (u64 key : group) {
            const auto slot = import_slots->find(key);
            if (slot == import_slots->end()) return std::nullopt;
            slotted.emplace_back(slot->second, key);
        }
        std::sort(slotted.begin(), slotted.end());
        std::vector<u64> order;
        for (std::size_t i = 0; i < slotted.size(); ++i) {
            if (i != 0 && slotted[i].first == slotted[i - 1].first) return std::nullopt;
            order.push_back(slotted[i].second);
        }
        return order;
    };
    std::unordered_set<u64> placed;
    std::vector<std::pair<u32, std::size_t>> anchors;
    std::vector<Unresolved> unresolved;
    for (const auto& [group, group_rows] : rows_by_owners) {
        std::vector<std::pair<std::optional<u32>, const model::Actor*>> members;
        for (u64 key : group) {
            placed.insert(key);
            if (const auto actor = live.find(key); actor != live.end()) members.emplace_back(declared_actor_slot(*actor->second), actor->second);
        }
        if (members.empty()) continue;
        std::stable_sort(members.begin(), members.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
        const bool rows_alike = std::all_of(group_rows.begin(), group_rows.end(), [&](std::size_t r) { return same_words(r, group_rows[0]); });
        const bool slots_known = members.size() == 1 || std::all_of(members.begin(), members.end(), [](const auto& m) { return m.first.has_value(); });
        if (group.size() == group_rows.size() && members.size() == group.size() && slots_known) {
            for (std::size_t i = 0; i < members.size(); ++i) {
                take(static_cast<u64>(members[i].second->nodeid), *members[i].second, group_rows[i]);
                if (members[i].first) anchors.emplace_back(*members[i].first, group_rows[i]);
            }
        } else if (const auto order = group.size() == group_rows.size() ? import_order(group) : std::nullopt) {
            for (std::size_t i = 0; i < order->size(); ++i) {
                const auto actor = live.find((*order)[i]);
                if (actor == live.end()) continue;
                take((*order)[i], *actor->second, group_rows[i]);
                if (const auto slot = declared_actor_slot(*actor->second)) anchors.emplace_back(*slot, group_rows[i]);
            }
        } else if (rows_alike && members.size() <= group_rows.size()) {
            for (std::size_t i = 0; i < members.size(); ++i) take(static_cast<u64>(members[i].second->nodeid), *members[i].second, group_rows[i]);
        } else if (slots_known && group.size() == group_rows.size()) {
            Unresolved u{group_rows, {}, group.size()};
            for (const auto& [slot, actor] : members) u.members.emplace_back(*slot, actor);
            unresolved.push_back(std::move(u));
        } else {
            for (const auto& member : members) take_fresh(*member.second, group_rows, group.size(), members.size());
        }
    }
    std::sort(anchors.begin(), anchors.end());
    const std::ptrdiff_t row_end = static_cast<std::ptrdiff_t>(rows.size());
    for (const Unresolved& u : unresolved) {
        const std::size_t m = u.members.size();
        std::vector<std::pair<std::ptrdiff_t, std::ptrdiff_t>> open(m);   // rows strictly between the neighbouring anchors
        for (std::size_t i = 0; i < m; ++i) {
            const auto next = std::lower_bound(anchors.begin(), anchors.end(), std::pair<u32, std::size_t>{u.members[i].first, 0});
            open[i] = {next == anchors.begin() ? -1 : static_cast<std::ptrdiff_t>(std::prev(next)->second),
                       next == anchors.end() ? row_end : static_cast<std::ptrdiff_t>(next->second)};
        }
        std::vector<std::ptrdiff_t> lowest(m), highest(m);
        bool feasible = true;
        std::ptrdiff_t bound = -1;
        for (std::size_t i = 0; i < m && feasible; ++i) {
            const std::ptrdiff_t after = std::max(bound, open[i].first);
            const auto r = after < 0 ? u.rows.begin() : std::upper_bound(u.rows.begin(), u.rows.end(), static_cast<std::size_t>(after));
            feasible = r != u.rows.end() && static_cast<std::ptrdiff_t>(*r) < open[i].second;
            if (feasible) bound = lowest[i] = static_cast<std::ptrdiff_t>(*r);
        }
        bound = row_end;
        for (std::size_t i = m; i-- > 0 && feasible;) {
            const auto r = std::lower_bound(u.rows.begin(), u.rows.end(), static_cast<std::size_t>(std::min(bound, open[i].second)));
            feasible = r != u.rows.begin() && static_cast<std::ptrdiff_t>(*std::prev(r)) > open[i].first;
            if (feasible) bound = highest[i] = static_cast<std::ptrdiff_t>(*std::prev(r));
        }
        for (std::size_t i = 0; i < m; ++i) {
            if (!feasible) {
                take_fresh(*u.members[i].second, u.rows, u.stored, m);
                continue;
            }
            const auto first = std::lower_bound(u.rows.begin(), u.rows.end(), static_cast<std::size_t>(lowest[i]));
            const auto last = std::upper_bound(u.rows.begin(), u.rows.end(), static_cast<std::size_t>(highest[i]));
            if (std::all_of(first, last, [&](std::size_t r) { return same_words(r, *first); })) {
                take(static_cast<u64>(u.members[i].second->nodeid), *u.members[i].second, *first);
            } else {
                take_fresh(*u.members[i].second, std::span<const std::size_t>(&*first, static_cast<std::size_t>(last - first)), u.stored, m);
            }
        }
    }
    for (const auto& [key, node] : block_node) {
        if (placed.contains(key) || !live.contains(key)) continue;
        out_diagnostics.push_back(actor_warning("SCN.IMPORT.ROW_816",
            "actor " + actor_name(key) + " has a stored scene node but no +816 row stands at its import pose; it keeps no scene node until the level is re-imported", key));
    }
    std::sort(out.scene_nodes.begin(), out.scene_nodes.end(),
              [](const auto& a, const auto& b) { return signed_less(a.first, b.first); });
    std::stable_sort(out_diagnostics.begin(), out_diagnostics.end(), [](const Diagnostic& a, const Diagnostic& b) { return a.subject_id < b.subject_id; });
    Result<SceneSourceImport> result(std::move(out));
    for (const Diagnostic& d : out_diagnostics) result.add(d);
    return result;
}

Result<std::unordered_map<u64, model::SceneNode>> free_stored_scene_nodes(const model::Document& doc) {
    using Free = std::unordered_map<u64, model::SceneNode>;
    const model::OpaqueBody* body = stored_scene(doc);
    if (body == nullptr) return Result<Free>(Free{});
    Result<ScenePlacementModel> model = scene_model_from_body(*body);
    if (!model.has_value()) return carry_failure<Free>(model);
    Result<SceneResource> scene = decode_scene_resource(model.value().remainder);
    if (!scene.has_value()) return carry_failure<Free>(scene);

    const auto live = live_actors(doc);
    const SceneNodeGraph& g = scene.value().node_graph;
    std::unordered_map<u64, std::size_t> free_node;
    for (std::size_t node = 0; node < g.slot_by_name.rows.size() && node < g.table_u32_b.size() && node < g.names.size(); ++node) {
        const u64 key = g.slot_by_name.rows[node].key;
        if (g.table_u32_b[node] == 0 && !live.contains(key)) free_node.emplace(key, node);
    }
    Free out;
    if (free_node.empty()) return Result<Free>(std::move(out));
    std::unordered_map<u64, Trs> import_pose;
    for (const auto& [nodeid, pose] : model.value().import_poses) import_pose.emplace(nodeid, pose);
    const std::vector<SceneTransform>& rows = scene.value().transforms_816;
    const RowOwners& owners = model.value().prop_owners;
    for (std::size_t r = 0; r < rows.size() && r < owners.size(); ++r) {
        for (u64 key : owners[r]) {
            const auto node = free_node.find(key);
            if (node == free_node.end() || out.contains(key)) continue;
            model::SceneNode sn;
            sn.names = g.names[node->second];
            sn.w0 = rows[r].word0;
            sn.w8 = rows[r].word8;
            sn.w52 = rows[r].word52;
            sn.has_w48 = rows[r].word48 != kNoWord48;
            if (const auto pose = import_pose.find(key); pose != import_pose.end()) sn.ref_pose = pose->second;
            out.emplace(key, std::move(sn));
        }
    }
    return Result<Free>(std::move(out));
}

Result<std::unordered_map<u64, SceneTransform>> stock_rows_by_nodeid(const model::Document& doc) {
    using Rows = std::unordered_map<u64, SceneTransform>;
    const std::unordered_map<u64, u32> slots = import_actor_slots(doc);
    const model::OpaqueBody* body = slots.empty() ? nullptr : stored_scene(doc);
    if (body == nullptr) return Result<Rows>(Rows{});
    Result<ScenePlacementModel> model = scene_model_from_body(*body);
    if (!model.has_value()) return carry_failure<Rows>(model);
    Result<SceneResource> scene = decode_scene_resource(model.value().remainder);
    if (!scene.has_value()) return carry_failure<Rows>(scene);
    const std::vector<SceneTransform>& rows = scene.value().transforms_816;
    Rows out;
    for (const auto& [nodeid, slot] : slots) {
        if (slot < rows.size()) out.emplace(nodeid, rows[slot]);
    }
    return Result<Rows>(std::move(out));
}

Result<SceneResource> stored_scene_resource(const model::Document& doc) {
    const model::OpaqueBody* body = stored_scene(doc);
    if (body == nullptr) return Result<SceneResource>(std::vector<Diagnostic>{issue(Severity::Blocking, "SCN.EMIT.NO_SCENE",
        "the level holds no CGSceneResourceWin10; re-import the level", scene_type_name())});
    Result<ScenePlacementModel> model = scene_model_from_body(*body);
    if (!model.has_value()) return carry_failure<SceneResource>(model);
    return decode_scene_resource(model.value().remainder);
}

Result<std::vector<u8>> emit_scene(const model::Document& doc) {
    Result<Composed> composed = compose(doc);
    if (!composed.has_value()) return carry_failure<std::vector<u8>>(composed);
    Result<std::vector<u8>> bytes = encode_scene_resource(composed.value().scene);
    if (!bytes.has_value()) return bytes;
    for (const Diagnostic& d : composed.diagnostics()) bytes.add(d);
    return bytes;
}

namespace scene_detail {

Result<SceneLightTable> lower_scene_lights_without_verbatim(const model::Document& doc) { return lower_with(doc, {false}); }

std::optional<u32> sun_row(std::span<const std::array<u8, kSceneLightRowBytes>> rows) {
    for (std::size_t i = 0; i < rows.size(); ++i) {
        SceneLight light;
        std::memcpy(&light, rows[i].data(), sizeof light);
        if (light.kind == kDirectionalKind && (light.flags & kSunFlag) != 0) return static_cast<u32>(i);
    }
    return std::nullopt;
}

std::vector<Diagnostic> remap_volume_light_refs(std::vector<IrradianceVolume>& volumes,
                                                std::span<const std::optional<u32>> old_to_new,
                                                std::optional<u32> sun) {
    std::vector<Diagnostic> notes;
    bool identity = true;
    for (std::size_t i = 0; i < old_to_new.size() && identity; ++i) identity = old_to_new[i] == static_cast<u32>(i);
    if (identity) return notes;
    for (std::size_t v = 0; v < volumes.size(); ++v) {
        IrradianceVolume& volume = volumes[v];
        const std::string which = "irradiance volume " + std::to_string(v);
        if (volume.primarylighttype == 2) {
            const u32 old = volume.dirlightidx;
            const std::optional<u32> now = old < old_to_new.size() ? old_to_new[old] : std::nullopt;
            if (now) {
                volume.dirlightidx = *now;
            } else if (sun) {
                volume.dirlightidx = *sun;
                notes.push_back(issue(Severity::Info, "LIGHT.VOLUME_TO_SUN",
                    which + " followed light row " + std::to_string(old) + ", which was deleted; it now follows the sun (row "
                        + std::to_string(*sun) + ")", which));
            } else {
                volume.primarylighttype = 1;
                volume.dirlightidx = 0;
                notes.push_back(issue(Severity::Info, "LIGHT.VOLUME_NO_DIRECTIONAL",
                    which + " followed light row " + std::to_string(old)
                        + ", which was deleted, and the level has no sun; it now has no directional light", which));
            }
            continue;
        }
        if (volume.primarylighttype != 1) continue;
        u32 mask = 0;
        for (u32 bit = 0; bit < kMaskBits; ++bit) {
            if ((volume.dirlightidx & (1u << bit)) == 0 || bit >= old_to_new.size() || !old_to_new[bit]) continue;
            if (*old_to_new[bit] < kMaskBits) mask |= 1u << *old_to_new[bit];
        }
        volume.dirlightidx = mask;
    }
    return notes;
}

Result<DirectionalInsert> directional_insert(std::span<const std::array<u8, kSceneLightRowBytes>> rows, u32 stock_rows,
                                             std::span<const IrradianceVolume> volumes) {
    u32 directional = 0;
    u32 row = static_cast<u32>(std::min<std::size_t>(rows.size(), kMaskBits - 1));
    for (std::size_t i = 0; i < rows.size(); ++i) {
        SceneLight light;
        std::memcpy(&light, rows[i].data(), sizeof light);
        if (light.kind == kDirectionalKind) {
            ++directional;
        } else if (i >= stock_rows && i < row) {
            row = static_cast<u32>(i);
        }
    }
    if (directional >= kDirectionalSlots) {
        return Result<DirectionalInsert>(std::vector<Diagnostic>{issue(Severity::Blocking, "LIGHT.DIR_SLOTS",
            "the level already has " + std::to_string(directional) + " directional lights, all the slots the scene's "
            "direction table holds; delete one before adding another")});
    }
    // Inserting at `row` shifts rows row..31 up by one, so a light a type-1 mask names at index 31 would
    // move to 32, where no mask bit can name it. Then the light goes last instead: no row moves, so every mask
    // still names its own lights, and only the new light is past the masks' reach.
    bool append = false;
    if (rows.size() >= kMaskBits) {
        for (const IrradianceVolume& volume : volumes) {
            if (volume.primarylighttype == 1 && (volume.dirlightidx & (1u << (kMaskBits - 1))) != 0) append = true;
        }
    }
    if (append && detail::g_mask_range_refuses) {
        return Result<DirectionalInsert>(std::vector<Diagnostic>{issue(Severity::Blocking, "LIGHT.MASK_RANGE",
            "a new directional light must sit below light index 32 for the irradiance volumes to name it, and "
            "every such index would push light 31, which a volume names, out of range; delete a light below "
            "index 32 first")});
    }
    if (append) row = static_cast<u32>(rows.size());
    DirectionalInsert out;
    out.row = row;
    out.old_to_new.resize(rows.size());
    for (std::size_t i = 0; i < rows.size(); ++i) out.old_to_new[i] = static_cast<u32>(i < row ? i : i + 1);
    Result<DirectionalInsert> inserted(std::move(out));
    if (append) {
        inserted.add(issue(Severity::Warning, "LIGHT.MASK_RANGE",
            "The new directional light was put after light " + std::to_string(rows.size() - 1) + ": below index 32 it "
            "would have pushed light 31, which an irradiance volume names, out of the volumes' reach. The volumes keep "
            "their lights, and no volume takes its light from the new one."));
    }
    return inserted;
}

}  // namespace scene_detail

}  // namespace echo::codecs
