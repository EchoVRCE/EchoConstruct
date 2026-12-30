// F5 geometry for the Quest emitter (QUEST_EXPORT_DESIGN §4 C1 step 5): which model each actor draws, ReplaceAsset,
// the AS_DYNAMIC CModelCR records and the budget's mesh measure.
#include "emit_detail.hpp"

#include <algorithm>
#include <map>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/mesh_resource.hpp>
#include <echo/codecs/meshlist_resource.hpp>
#include <echo/codecs/placement_model.hpp>

#include "steps_common.hpp"

namespace echo::quest::emit {

namespace {

using detail::blocking;
using detail::IdSubject;

struct ModelTable {
    std::string_view type, asset_field;
    u64              asset_type_of_record;   // what the record's asset names
};

const ModelTable* model_table_of(u64 win10) {
    static const ModelTable tables[] = {
        {"CStaticInstanceModelCR", "asset", win10_type("CGInstancedModelResource")},
        {"CInstanceModelCR", "asset", win10_type("CGInstancedModelResource")},
        {"CModelCR", "init.modelasset", win10_type("CGMeshListResource")},
    };
    for (const ModelTable& t : tables)
        if (win10_type(t.type) == win10) return &t;
    return nullptr;
}

std::optional<u64> symbol_value(const model::FieldValue& v) {
    if (const auto* s = std::get_if<Symbol64>(&v.v)) return static_cast<u64>(*s);
    if (const auto* u = std::get_if<u64>(&v.v)) return *u;
    return std::nullopt;
}

model::FieldValue* field(codecs::ComponentRecord& r, FieldId id) {
    for (auto& [f, v] : r.fields)
        if (f == id) return &v;
    return nullptr;
}

const model::FieldValue* field(const codecs::ComponentRecord& r, FieldId id) {
    for (const auto& [f, v] : r.fields)
        if (f == id) return &v;
    return nullptr;
}

struct DecodedTable {
    const codecs::CrEmitter* emitter{};
    FieldId                  asset{};
    codecs::CrTable          table;
};

std::optional<DecodedTable> decode_model_table(const EmitRow& row) {
    const ModelTable* kind = model_table_of(row.type);
    if (kind == nullptr) return std::nullopt;
    const codecs::CrEmitter* emitter = codecs::cr_emitter_for_type(static_cast<ResourceTypeHash>(row.type));
    if (emitter == nullptr) return std::nullopt;
    const std::optional<FieldId> asset = codecs::record_field_id(emitter->system, kind->asset_field);
    if (!asset) return std::nullopt;
    Result<codecs::CrTable> table = codecs::decode_cr_table(*emitter, row.bytes);
    if (!table.ok()) return std::nullopt;
    return DecodedTable{emitter, *asset, std::move(table.value())};
}

}  // namespace

std::unordered_map<u64, std::unordered_map<u32, StaticModel>> static_models(std::span<const Unit> units) {
    std::unordered_map<u64, std::unordered_map<u32, StaticModel>> out;
    const u64 type = win10_type("CStaticInstanceModelCR");
    for (const Unit& u : units)
        for (const EmitRow& row : u.rows) {
            if (row.type != type) continue;
            const std::optional<DecodedTable> t = decode_model_table(row);
            if (!t) continue;
            for (const codecs::ComponentRecord& r : t->table.records)
                if (const model::FieldValue* v = field(r, t->asset))
                    if (const std::optional<u64> model = symbol_value(*v))
                        out[static_cast<u64>(r.owner)][r.slot] = StaticModel{*model, r.instance_name};
        }
    return out;
}

std::vector<ActorModel> actor_models(std::span<const Unit> units) {
    std::vector<ActorModel> out;
    for (const Unit& u : units)
        for (const EmitRow& row : u.rows) {
            const ModelTable* kind = model_table_of(row.type);
            if (kind == nullptr) continue;
            const std::optional<DecodedTable> t = decode_model_table(row);
            if (!t) continue;
            for (const codecs::ComponentRecord& r : t->table.records)
                if (const model::FieldValue* v = field(r, t->asset))
                    if (const std::optional<u64> model = symbol_value(*v)) out.push_back(ActorModel{r.owner, {kind->asset_type_of_record, *model}});
        }
    return out;
}

std::vector<AssetKey> replacement_keys(std::span<const Unit> units, const QuestExportPlan& plan) {
    std::vector<AssetKey> out;
    if (plan.replaced_assets.empty()) return out;
    for (const ActorModel& am : actor_models(units))
        if (const auto it = plan.replaced_assets.find(static_cast<u64>(am.actor)); it != plan.replaced_assets.end())
            out.emplace_back(am.model.first, it->second);
    std::ranges::sort(out);
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

Status apply_model_rows(std::vector<Unit>& units, std::span<const DynamicPlacement> placements, const QuestExportPlan& plan,
                        ConversionReport&) {
    const u64 static_cr = win10_type("CStaticInstanceModelCR");
    const u64 model_cr = win10_type("CModelCR");

    if (!plan.replaced_assets.empty()) {
        for (Unit& u : units)
            for (EmitRow& row : u.rows) {
                if (model_table_of(row.type) == nullptr) continue;
                std::optional<DecodedTable> t = decode_model_table(row);
                if (!t) return blocking("QUEST.EMIT.REPORT.DEFECT", "a model component table does not decode, so a ReplaceAsset override cannot be applied",
                                        detail::family_type_name(row.type) + " " + id_name(row.name, IdKind::Asset));
                bool edited = false;
                for (codecs::ComponentRecord& r : t->table.records) {
                    const auto it = plan.replaced_assets.find(static_cast<u64>(r.owner));
                    if (it == plan.replaced_assets.end()) continue;
                    if (row.type == static_cr)
                        return blocking("QUEST.EMIT.REPLACE_STATIC",
                                        "An ordinary prop is set to use another model on Quest, which only works for objects that aren't part of the level itself. "
                                        "Select it, click Use its own model in Details > Detail and Quest, and export again.",
                                        id_name(static_cast<u64>(r.owner), IdKind::Actor));
                    model::FieldValue* v = field(r, t->asset);
                    if (v == nullptr) continue;
                    v->v = static_cast<Symbol64>(it->second);
                    edited = true;
                }
                if (!edited) continue;
                Result<std::vector<u8>> bytes = codecs::author_cr_table(*t->emitter, t->table);
                if (!bytes.ok()) return Status(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
                row.bytes = std::move(bytes.value());
                u.changed = LedgerOutcome::Override;
                u.changed_rule = "QS.OVERRIDE.REPLACE_ASSET";
            }
    }

    if (placements.empty()) return Status{};
    const codecs::CrEmitter* emitter = codecs::cr_emitter_for_type(static_cast<ResourceTypeHash>(model_cr));
    if (emitter == nullptr) return blocking("QUEST.EMIT.REPORT.DEFECT", "CModelCR has no table codec, so a static prop cannot become dynamic", "CModelCR");
    const std::optional<FieldId> asset = codecs::record_field_id(emitter->system, "init.modelasset");
    const std::optional<FieldId> owner_field = codecs::record_field_id(emitter->system, "actornodeid");
    const std::optional<FieldId> name_field = codecs::record_field_id(emitter->system, "name");
    if (!asset) return blocking("QUEST.EMIT.REPORT.DEFECT", "CModelCR has no init.modelasset field", "CModelCR");

    // The table's name is the level's, as every component table's is; the static table it replaces names it.
    u64 table_name = 0;
    for (const Unit& u : units)
        for (const EmitRow& r : u.rows)
            if (r.type == static_cr || r.type == model_cr) table_name = r.name;
    for (const Unit& u : units)
        for (const AssetKey& k : u.inputs)
            if (k.first == static_cr && table_name == 0) table_name = k.second;

    Unit* target = nullptr;
    EmitRow* row = nullptr;
    for (Unit& u : units)
        for (EmitRow& r : u.rows)
            if (r.type == model_cr && r.name == table_name) target = &u, row = &r;
    codecs::CrTable table;
    if (row != nullptr) {
        Result<codecs::CrTable> decoded = codecs::decode_cr_table(*emitter, row->bytes);
        if (!decoded.ok()) return blocking("QUEST.EMIT.REPORT.DEFECT", "the level's CModelCR table does not decode, so static props cannot become dynamic", detail::IdSubject{table_name, IdKind::Asset});
        table = std::move(decoded.value());
    } else {
        Result<codecs::CrTable> empty = codecs::empty_cr_table(*emitter);
        if (!empty.ok()) return Status(std::vector<Diagnostic>(empty.diagnostics().begin(), empty.diagnostics().end()));
        table = std::move(empty.value());
    }

    const auto statics = static_models(units);
    for (const DynamicPlacement& p : placements) {
        codecs::ComponentRecord r;
        r.owner = static_cast<ActorNameHash>(p.actor);
        // One symbol names an actor's model, transform and culling components (SR-G2-UNIQUENAME2).
        Symbol64 instance = static_cast<Symbol64>(p.actor);
        if (const auto a = statics.find(p.actor); a != statics.end() && !a->second.empty()) instance = a->second.begin()->second.instance;
        r.instance_name = instance;
        r.slot = static_cast<u32>(table.records.size());
        r.fields = codecs::default_record_fields(*emitter);
        if (model::FieldValue* v = field(r, *asset)) v->v = static_cast<Symbol64>(p.model);
        if (owner_field)
            if (model::FieldValue* v = field(r, *owner_field)) v->v = static_cast<Symbol64>(p.actor);
        if (name_field)
            if (model::FieldValue* v = field(r, *name_field)) v->v = instance;
        table.records.push_back(std::move(r));
    }
    Result<std::vector<u8>> bytes = codecs::author_cr_table(*emitter, table);
    if (!bytes.ok()) return Status(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
    if (row != nullptr) {
        row->bytes = std::move(bytes.value());
        target->changed = LedgerOutcome::Converted;
        target->changed_rule = "QS.STATIC.AS_DYNAMIC";
    } else {
        Unit u;
        u.family = quest_family_of(model_cr).value_or(Family::F1);
        u.rows.push_back(EmitRow{model_cr, table_name, std::move(bytes.value())});
        u.cause = "AS_DYNAMIC";
        units.push_back(std::move(u));
    }
    return Status{};
}

std::vector<BudgetMesh> budget_meshes(std::span<const Unit> units) {
    std::vector<BudgetMesh> out;
    const u64 model_type = win10_type("CGInstancedModelResource");
    const u64 list_type = win10_type("CGMeshListResource");
    const u64 list_gpu = detail::family_type_hash("CGMeshListResource", true);
    for (const Unit& u : units)
        for (const EmitRow& row : u.rows) {
            u64 triangles = 0;
            std::string error;
            if (row.type == model_type) {
                codecs::MeshResourceReader reader;
                if (!reader.decode_header(row.bytes, error)) continue;
                const codecs::MeshResource& res = reader.resource();
                for (const std::uint32_t r : res.rows_for_distance(0.0f)) {
                    const codecs::MeshRow& m = res.meshes[r];
                    for (u32 d = m.draw_first; d < m.draw_first + m.draw_count && d < res.draws.size(); ++d) triangles += res.draws[d].index_count / 3;
                }
            } else if (row.type == list_type) {
                const auto gpu = std::ranges::find_if(u.rows, [&](const EmitRow& r) { return r.type == list_gpu; });
                if (gpu == u.rows.end()) continue;
                codecs::MeshListReader reader;
                if (!reader.decode(row.bytes, gpu->bytes, error)) continue;
                for (const codecs::MeshListDraw& d : reader.resource().draws) triangles += d.index_count / 3;
            } else {
                continue;
            }
            out.push_back(BudgetMesh{{row.type, row.name}, id_name(row.name, IdKind::Mesh), triangles, std::nullopt});
        }
    return out;
}

}  // namespace echo::quest::emit
