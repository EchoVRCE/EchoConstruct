#include <echo/quest/apply_overrides.hpp>

#include <algorithm>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/level_table_patches.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/codecs/tables.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/work_counters.hpp>

#include "steps_common.hpp"

namespace echo::quest {
namespace {

using Kind = model::QuestActorOverride::Kind;

constexpr std::string_view kLevelSubject = "this level";

ConversionEntry override_entry(std::string_view code, std::string subject, u64 name, std::string original, std::string replacement,
                               std::string reason) {
    ConversionEntry e;
    const RuleCode* rule = find_rule_code(code);
    e.step = rule != nullptr ? rule->step : Step::Override;
    e.severity = rule != nullptr ? rule->severity : Severity::Blocking;
    e.rule = std::string(code);
    e.subject = std::move(subject);
    e.name = name;
    e.actor = name;   // the report's Remove this override finds the object by it; 0 for a level-wide one
    e.original = std::move(original);
    e.replacement = std::move(replacement);
    e.reason = std::move(reason);
    return e;
}

std::string texture_replacement(const model::QuestTextureSetting& t) {
    std::string out = t.footprint.empty() ? "" : t.footprint == "raw" ? "kept raw" : "ASTC " + t.footprint;
    if (t.max_size != 0) out += (out.empty() ? "" : ", ") + std::string("at most ") + std::to_string(t.max_size) + " px";
    return out;
}

// The actors under `roots` (roots included), by ActorId.
std::unordered_set<u64> subtree_ids(const model::Document& doc, std::span<const ActorId> roots) {
    std::unordered_map<u64, std::vector<u64>> children;
    for (const model::Actor& a : doc.actors)
        if (a.parent) children[static_cast<u64>(*a.parent)].push_back(static_cast<u64>(a.id));
    std::unordered_set<u64> out;
    std::vector<u64>        open;
    for (const ActorId r : roots) open.push_back(static_cast<u64>(r));
    while (!open.empty()) {
        const u64 id = open.back();
        open.pop_back();
        if (!out.insert(id).second) continue;
        if (const auto it = children.find(id); it != children.end()) open.insert(open.end(), it->second.begin(), it->second.end());
    }
    return out;
}

}  // namespace

namespace {

std::unordered_set<u64> names_in_fields(const model::Actor& actor) {
    std::unordered_set<u64> named;
    for (const model::ComponentInstance& c : actor.components)
        for (const auto& [field, value] : c.fields)
            if (const Symbol64* name = std::get_if<Symbol64>(&value.v)) named.insert(static_cast<u64>(*name));
    return named;
}

// A deleted stock prop's model keeps its row in the static-instance table, but the Quest map doesn't ship a model nothing names.
void drop_model_rows(model::Document& doc, const std::unordered_set<u64>& models) {
    const model::Resource* state = codecs::table_state(doc, codecs::static_instance_emitter().type_name);
    const auto*            body = state != nullptr ? std::get_if<model::OpaqueBody>(&state->body) : nullptr;
    if (body == nullptr) return;
    const Result<std::vector<u8>> bytes = codecs::static_instance_model_from_body(*body);
    if (!bytes.has_value()) return;   // the assembler refuses the table and says why
    Result<codecs::StaticInstanceResource> decoded = codecs::decode_static_instance_resource(bytes.value());
    if (!decoded.has_value()) return;
    codecs::StaticInstanceResource& table = decoded.value();

    std::vector<codecs::StaticInstanceAsset> kept;
    std::vector<codecs::StaticInstanceAsset> dropped;
    for (const codecs::StaticInstanceAsset& a : table.assets) {
        const bool in_range = u64{a.first_shaderset} + a.shaderset_row_count <= table.shadersets.size();
        (models.contains(a.model) && in_range ? dropped : kept).push_back(a);
    }
    if (dropped.empty()) return;
    // The last run first, so the earlier runs' positions stay valid.
    std::ranges::sort(dropped, std::ranges::greater{}, &codecs::StaticInstanceAsset::first_shaderset);
    for (std::size_t i = 0; i < dropped.size(); ++i) {
        const codecs::StaticInstanceAsset& gone = dropped[i];
        const auto overlaps = [&](const codecs::StaticInstanceAsset& a) {
            return a.first_shaderset < gone.first_shaderset + gone.shaderset_row_count && gone.first_shaderset < a.first_shaderset + a.shaderset_row_count;
        };
        if (std::ranges::any_of(kept, overlaps) || std::any_of(dropped.begin() + i + 1, dropped.end(), overlaps)) continue;
        const auto first = table.shadersets.begin() + gone.first_shaderset;
        table.shadersets.erase(first, first + gone.shaderset_row_count);
        for (codecs::StaticInstanceAsset& a : kept)
            if (a.first_shaderset > gone.first_shaderset) a.first_shaderset -= gone.shaderset_row_count;
    }
    table.assets = std::move(kept);
    std::erase_if(table.resource_map, [&](const codecs::KeyValue64& entry) { return models.contains(entry.key); });
    Result<std::vector<u8>> encoded = codecs::encode_static_instance_resource(table);
    if (!encoded.has_value()) return;
    const auto at = std::ranges::find_if(doc.resources, [&](const model::Resource& r) { return &r == state; });
    at->body = codecs::static_instance_model_to_body(std::move(encoded.value()));
}

// Some component tables list the models their rows draw. The assembler ships that list as stored while every row's index
// into it is right, so a removed object's model would stay in it.
void drop_unused_pool_entries(model::Document& doc) {
    for (const codecs::CrEmitter& emitter : codecs::cr_emitters()) {
        if (codecs::pooled_indices(emitter).empty()) continue;
        const model::Resource* state = codecs::table_state(doc, emitter.type_name);
        const auto*            body = state != nullptr ? std::get_if<model::OpaqueBody>(&state->body) : nullptr;
        if (body == nullptr) continue;
        std::vector<codecs::RowFields*> rows;
        for (model::Actor& a : doc.actors)
            for (model::ComponentInstance& c : a.components)
                if (c.system == emitter.system) rows.push_back(&c.fields);
        Result<model::OpaqueBody> repooled = codecs::repool(emitter, *body, rows);
        if (!repooled.has_value()) continue;
        const auto at = std::ranges::find_if(doc.resources, [&](const model::Resource& r) { return &r == state; });
        at->body = std::move(repooled.value());
    }
}

}  // namespace

void remove_actors(model::Document& doc, std::span<const ActorId> roots) {
    if (roots.empty()) return;
    const std::unordered_set<u64> gone = subtree_ids(doc, roots);
    std::unordered_set<u64>       gone_nodeids, unnamed;
    for (const model::Actor& a : doc.actors)
        if (gone.contains(static_cast<u64>(a.id))) {
            gone_nodeids.insert(static_cast<u64>(a.nodeid));
            unnamed.merge(names_in_fields(a));
        }
    std::erase_if(doc.actors, [&](const model::Actor& a) { return gone.contains(static_cast<u64>(a.id)); });
    for (const model::Actor& a : doc.actors)
        for (const u64 name : names_in_fields(a)) unnamed.erase(name);
    drop_model_rows(doc, unnamed);
    drop_unused_pool_entries(doc);
    std::erase_if(doc.lights, [&](const model::SceneLight& l) { return l.attached_to && gone.contains(static_cast<u64>(*l.attached_to)); });
    std::erase_if(doc.kept_bakes, [&](ActorNameHash n) { return gone_nodeids.contains(static_cast<u64>(n)); });
    std::erase_if(doc.vis_rules, [&](const model::VisObjectRule& r) { return gone_nodeids.contains(static_cast<u64>(r.actor)); });
    close_row_slots(doc);
}

void close_row_slots(model::Document& doc) {
    std::unordered_map<u64, std::vector<u32*>> tables;   // by component system
    for (model::Actor& a : doc.actors)
        for (model::ComponentInstance& c : a.components) {
            if (c.system == codecs::actor_extras_system()) continue;   // the actor list may have gaps
            for (auto& [field, value] : c.fields)
                if (u32* slot = field == codecs::slot_field() ? std::get_if<u32>(&value.v) : nullptr) tables[static_cast<u64>(c.system)].push_back(slot);
        }
    for (auto& [system, slots] : tables) {
        std::ranges::stable_sort(slots, {}, [](const u32* slot) { return *slot; });
        for (std::size_t i = 0; i < slots.size(); ++i) *slots[i] = static_cast<u32>(i);
    }
}

Result<QuestExportPlan> plan_platform_export(const model::Document& user, platform::Platform target, ConversionReport& report) {
    QuestExportPlan plan{user};
    if (target != platform::Platform::Android) return plan;
    std::vector<Diagnostic> refusals;
    const auto add = [&](ConversionEntry e) {
        const Status added = report.add(std::move(e));
        refusals.insert(refusals.end(), added.diagnostics().begin(), added.diagnostics().end());
    };
    const model::QuestOverrides& layer = user.quest_overrides;
    plan.doc.quest_overrides = {};

    std::unordered_map<u64, const model::Actor*> by_nodeid;
    by_nodeid.reserve(user.actors.size());
    for (const model::Actor& a : user.actors) by_nodeid.emplace(static_cast<u64>(a.nodeid), &a);
    std::unordered_map<u64, std::size_t> child_count;
    for (const model::Actor& a : user.actors)
        if (a.parent) ++child_count[static_cast<u64>(*a.parent)];

    std::vector<ActorId> hidden;
    for (const model::QuestActorOverride& o : layer.actors) {
        const u64  nodeid = static_cast<u64>(o.actor);
        const auto found = by_nodeid.find(nodeid);
        if (found == by_nodeid.end()) {
            add(override_entry("QS.OVERRIDE.MISSING_ACTOR", id_name(nodeid, IdKind::Actor), nodeid, {}, {}, {}));
            continue;
        }
        const model::Actor& actor = *found->second;
        switch (o.kind) {
            case Kind::Hide: {
                hidden.push_back(actor.id);
                const auto children = child_count.find(static_cast<u64>(actor.id));
                const std::string reason = children == child_count.end()
                                               ? std::string{}
                                               : "with its " + std::to_string(children->second) + " child object(s)";
                add(override_entry("QS.OVERRIDE.HIDE", actor.name, nodeid, {}, {}, reason));
                break;
            }
            case Kind::ReplaceAsset:
                plan.replaced_assets[nodeid] = o.asset;
                add(override_entry("QS.OVERRIDE.REPLACE_ASSET", actor.name, nodeid, "its model", id_name(o.asset, IdKind::Model), {}));
                break;
            case Kind::LodBias:
                plan.lod_bias[nodeid] = o.lod_bias;
                add(override_entry("QS.OVERRIDE.LOD_BIAS", actor.name, nodeid, {}, std::to_string(o.lod_bias), {}));
                break;
            case Kind::KeepSeparate:
                plan.keep_separate.push_back(nodeid);
                add(override_entry("QS.OVERRIDE.KEEP_SEPARATE", actor.name, nodeid, {}, {}, {}));
                break;
        }
    }
    std::ranges::sort(plan.keep_separate);
    remove_actors(plan.doc, hidden);

    if (layer.texture_max_dim) {
        plan.budget.texture_max_dim = layer.texture_max_dim;
        add(override_entry("QS.OVERRIDE.TEXTURE_CAP", std::string(kLevelSubject), 0, {},
                                  std::to_string(*layer.texture_max_dim) + " px", {}));
    }
    plan.budget.mode = layer.keep_full_size ? BudgetMode::Report : BudgetMode::Fit;
    if (layer.keep_full_size) add(override_entry("QS.OVERRIDE.KEEP_FULL_SIZE", std::string(kLevelSubject), 0, {}, {}, {}));
    for (const model::QuestTextureSetting& t : layer.textures) {
        QuestTextureOverride row;
        if (!t.footprint.empty()) row.footprint = parse_footprint(t.footprint);
        row.max_size = t.max_size;
        plan.textures[t.texture] = row;
        ConversionEntry entry = override_entry("QS.OVERRIDE.TEXTURE", t.texture, 0, {}, texture_replacement(t), {});
        if (const std::optional<u64> id = foundation::parse_hex(t.texture, foundation::k0xHex16)) entry.subject_id = *id, entry.subject_kind = IdKind::Texture;
        add(std::move(entry));   // the report shows a name; Remove this override needs the id
    }
    if (layer.keep_all_lights && !perf::mutant("quest-lights-ignore-keep-all")) {
        plan.keep_all_lights = true;
        add(override_entry("QS.OVERRIDE.KEEP_ALL_LIGHTS", std::string(kLevelSubject), 0, {}, "runtime lights",
                           "Quest's own levels keep far fewer; test it on a headset"));
    }
    plan.world = layer.world;
    if (layer.world == model::QuestWorld::Lowspec)
        add(override_entry("QS.OVERRIDE.LOWSPEC_WORLD", std::string(kLevelSubject), 0, {}, "twin", {}));
    if (!refusals.empty()) return Result<QuestExportPlan>(std::move(refusals));
    return plan;
}

void apply_lod_bias(std::span<BudgetMesh> meshes, const QuestExportPlan& plan, std::span<const ActorModel> actor_models) {
    if (plan.lod_bias.empty()) return;
    std::unordered_map<AssetKey, std::int8_t, AssetKeyHash> strongest;
    for (const ActorModel& am : actor_models) {
        const auto bias = plan.lod_bias.find(static_cast<u64>(am.actor));
        if (bias == plan.lod_bias.end()) continue;
        const auto [at, inserted] = strongest.emplace(am.model, bias->second);
        if (!inserted) at->second = std::min(at->second, bias->second);
    }
    for (BudgetMesh& mesh : meshes)
        if (const auto it = strongest.find(mesh.key); it != strongest.end()) mesh.lod_bias = it->second;
}

model::QuestOverrides with_budget_suggestion(model::QuestOverrides layer, const BudgetPlan& plan, std::span<const ActorModel> actor_models) {
    if (plan.suggested_texture_bytes < plan.texture_bytes) layer.keep_full_size = false;
    std::unordered_map<AssetKey, std::int8_t, AssetKeyHash> mesh_bias;
    for (const MeshStep& step : plan.suggested_meshes) {
        const std::int8_t bias = step.ratio <= kMeshLodRatios[1] ? std::int8_t{-2} : std::int8_t{-1};
        const auto [at, inserted] = mesh_bias.emplace(step.key, bias);
        if (!inserted) at->second = std::min(at->second, bias);
    }
    std::unordered_set<u64> hidden;
    for (const model::QuestActorOverride& o : layer.actors)
        if (o.kind == Kind::Hide) hidden.insert(static_cast<u64>(o.actor));
    std::unordered_map<u64, std::int8_t> actor_bias;
    for (const ActorModel& am : actor_models) {
        const auto bias = mesh_bias.find(am.model);
        if (bias == mesh_bias.end() || hidden.contains(static_cast<u64>(am.actor))) continue;
        const auto [at, inserted] = actor_bias.emplace(static_cast<u64>(am.actor), bias->second);
        if (!inserted) at->second = std::min(at->second, bias->second);
    }
    std::erase_if(layer.actors, [&](const model::QuestActorOverride& o) {
        return o.kind == Kind::LodBias && actor_bias.contains(static_cast<u64>(o.actor));
    });
    for (const auto& [actor, bias] : actor_bias) layer.actors.push_back({ActorNameHash{actor}, Kind::LodBias, 0, bias});
    std::ranges::sort(layer.actors, [](const model::QuestActorOverride& a, const model::QuestActorOverride& b) {
        return a.actor != b.actor ? a.actor < b.actor : a.kind < b.kind;
    });
    return layer;
}

}  // namespace echo::quest
