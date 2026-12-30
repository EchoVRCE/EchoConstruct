#include "visibility_stage.hpp"

#include <echo/assembler/stages.hpp>
#include <echo/assembler/vis_gather.hpp>
#include <echo/assembler/visibility_faults.hpp>
#include <echo/codecs/tables.hpp>
#include <echo/codecs/visibility_resource.hpp>
#include <echo/document-model/document.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <optional>
#include <string>
#include <unordered_set>

namespace echo {
namespace {

VisibilityFaults g_faults;

const model::OpaqueBody* body_named(const model::Document& doc, std::string_view type_name) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(type_name)));
    for (const model::Resource& res : doc.resources) {
        if (res.kind == model::ResourceKind::Opaque && res.name == name) {
            return std::get_if<model::OpaqueBody>(&res.body);
        }
    }
    return nullptr;
}

template <class T>
bool relay(AssembleCtx& ctx, const Result<T>& r) {
    for (const Diagnostic& d : r.diagnostics()) ctx.report(d);
    return r.has_value();
}

void add_visibility(AssembleCtx& ctx, std::span<const u8> bytes) {
    const codecs::ResourceEmitter& emitter = codecs::visibility_emitter();
    ctx.pkg().add(emitter.type, kSelfNamed, emitter.layout, bytes);
    ctx.pkg().write_identity(emitter.type, kSelfNamed, kIdentityNameSlot, ctx.doc().identity.self);
}

std::vector<VisEditFact> checked_edits(const model::Document& doc, const StockFileFetch* files = nullptr) {
    std::vector<VisEditFact> facts = visibility_edits(doc, files);
    std::erase_if(facts, [](const VisEditFact& f) { return std::ranges::find(g_faults.unchecked_inputs, f.input) != g_faults.unchecked_inputs.end(); });
    return facts;
}

std::string joined_messages(std::span<const Diagnostic> diagnostics) {
    std::string out;
    for (const Diagnostic& d : diagnostics) {
        if (d.severity != Severity::Blocking && d.code != "VIS.ALL_VISIBLE") continue;
        out += (out.empty() ? "" : "; ") + d.message;
    }
    return out.empty() ? "the visibility build refused without a reason" : out;
}

void keep_notes(VisShipReport& out, std::span<const Diagnostic> diagnostics) {
    for (const Diagnostic& d : diagnostics) {
        if (d.severity != Severity::Blocking) out.findings.push_back({d.severity, d.code, d.message, {}, {}});
    }
}

// VIS.VACATED (5.12): the carried cells the edits opened, and why.
std::optional<VisShipFinding> vacated_finding(std::span<const VisEditFact> facts, const visbuild::VisPlan& plan, u64 stock_cells) {
    if (plan.vacated_cells.empty()) return std::nullopt;
    VisShipFinding f{Severity::Info, "VIS.VACATED", {}, {}, {}};
    std::string reasons;
    std::unordered_set<u64> named;
    for (const VisEditFact& fact : facts) {
        reasons += (reasons.empty() ? "" : "; ") + std::string(visibility_input_name(fact.input)) + ": " + fact.why;
        if (fact.added) continue;
        for (ActorNameHash a : fact.actors) {
            if (named.insert(static_cast<u64>(a)).second) f.actors.push_back(a);
        }
    }
    // The stock zones holding opened cells: the "Switch zone to Rules" fix names them.
    std::vector<u64> opened = plan.vacated_cells;
    std::sort(opened.begin(), opened.end());
    for (const visbuild::PlanZone& z : plan.zones) {
        if (z.kind != visbuild::ZoneKind::Stock) continue;
        const u64 end = z.stock_first_cell + u64{z.dims.x} * z.dims.y * z.dims.z;
        const auto at = std::lower_bound(opened.begin(), opened.end(), z.stock_first_cell);
        if (at != opened.end() && *at < end) f.zones.push_back(z.id);
    }
    f.text = std::to_string(plan.vacated_cells.size()) + " of " + std::to_string(stock_cells)
             + " stock cells draw every object, because the edits there change what the stock culling was baked for ("
             + reasons + ")";
    return f;
}

// `stock` == nullptr is a level that never had a PVS (VZ9): its zones and rules build one, or with no zone it ships
// all_visible_safe. Either way the level gets a PVS with the catch-all region.
VisShipReport ship_pvs(const model::Document& doc, const codecs::VisibilityResource* stock, const StockFileFetch* files,
                       const ScriptReach* scripts) {
    VisShipReport out;
    const std::vector<VisEditFact> facts = stock != nullptr ? checked_edits(doc, files) : std::vector<VisEditFact>{};
    if (stock != nullptr && facts.empty() && !vis_zones_edited(doc.vis_zones) && doc.vis_rules.empty()) {
        out.kind = VisShipKind::Stock;
        out.pvs = *stock;
        for (u32 v = 0; v < stock->volumes.size(); ++v) out.volumes.push_back({model::kVisStockZoneBit | v, "Stock zone " + std::to_string(v)});
        return out;
    }
    if (stock != nullptr && g_faults.remap_edited_levels) {
        out.kind = VisShipKind::Built;
        out.pvs = codecs::remap_visibility(*stock, visbuild::identity_remap(*stock));
        return out;
    }
    Result<codecs::ExportedCounts> counts = vis_exported_counts(doc);
    if (!counts.has_value() && stock == nullptr) {
        out.findings.push_back({Severity::Info, "VIS.NO_PVS",
                                "the level ships without a visibility file, which the game draws as all-visible, because "
                                    + joined_messages(counts.diagnostics()),
                                {}, {}});
        return out;
    }
    if (!counts.has_value()) {
        out.errors.assign(counts.diagnostics().begin(), counts.diagnostics().end());
        return out;
    }
    const auto fall_back = [&](std::string why) {
        out.kind = VisShipKind::AllVisible;
        out.why = std::move(why);
        out.pvs = g_faults.drop_catch_all ? codecs::all_visible(stock != nullptr ? *stock : codecs::VisibilityResource{}, counts.value())
                                          : codecs::all_visible_safe(stock, counts.value());
        out.findings.insert(out.findings.begin(),
                            {vis_hides_drawn_zone(doc.vis_zones) ? Severity::Warning : Severity::Info, "VIS.ALL_VISIBLE",
                             "the level ships without precomputed culling, so every object is drawn from everywhere (correct, "
                             "but slower to draw) because " + out.why,
                             {}, {}});
        return std::move(out);
    };
    const bool automatic = doc.vis_zones.automatic.value_or(false);
    const VisScenery scenery = automatic || vis_hides_drawn_zone(doc.vis_zones)
                                   ? vis_scenery(doc, files, scripts, automatic ? VisWallSource::UsersObjects : VisWallSource::None)
                                   : VisScenery{};
    if (stock == nullptr && doc.vis_zones.user.empty() && scenery.walls.empty()) return fall_back("the level has no visibility zones of its own");
    const ActorBounds drawn = vis_actor_bounds(doc, files);
    const ActorBounds counted = [&](const model::Actor& actor) {
        std::optional<Obb> bounds = drawn(actor);
        ++(bounds ? out.objects_bounded : out.objects_everywhere);
        return bounds;
    };
    Result<visbuild::BuildInputs> in = gather_build_inputs(doc, stock, counts.value(), facts, counted, &scenery);
    if (!in.has_value()) return fall_back(joined_messages(in.diagnostics()));
    keep_notes(out, in.diagnostics());
    const visbuild::BuildOptions options = g_faults.options.value_or(visbuild::BuildOptions{});
    Result<visbuild::VisPlan> plan = visbuild::plan_visibility(in.value(), options);
    if (!plan.has_value()) return fall_back(joined_messages(plan.diagnostics()));
    keep_notes(out, plan.diagnostics());
    Result<codecs::VisibilityResource> built = visbuild::encode_plan(plan.value(), options);
    if (!built.has_value()) return fall_back(joined_messages(built.diagnostics()));
    keep_notes(out, built.diagnostics());

    out.kind = VisShipKind::Built;
    out.pvs = std::move(built.value());
    for (const visbuild::PlanZone& z : plan.value().zones) {
        const bool zone = z.kind == visbuild::ZoneKind::Stock || z.kind == visbuild::ZoneKind::User;
        for (const visbuild::PlanPiece& piece : z.pieces) {
            VisShipVolume& volume = out.volumes.emplace_back(zone ? z.id : model::VisZoneId{});
            for (u32 around : piece.held_by)
                if (const visbuild::PlanZone& room = plan.value().zones[around]; room.kind == visbuild::ZoneKind::User)
                    volume.name += (volume.name.empty() ? "" : ", ") + room.name;
            if (volume.name.empty()) volume.name = z.name;
            for (u32 around : piece.meets)
                if (plan.value().zones[around].kind == visbuild::ZoneKind::User) volume.in.push_back(plan.value().zones[around].id);
        }
    }
    for (const visbuild::Finding& f : plan.value().findings) {
        VisShipFinding row{f.severity, f.code, f.text, f.actors, {}};
        for (model::VisZoneId z : f.zones) row.zones.push_back(z);
        out.findings.push_back(std::move(row));
    }
    if (stock == nullptr) return out;
    if (std::optional<VisShipFinding> vacated = vacated_finding(facts, plan.value(), stock->cell_count())) out.findings.push_back(std::move(*vacated));
    return out;
}

void emit_pvs(AssembleCtx& ctx, const model::OpaqueBody* body) {
    std::vector<u8> bytes;
    std::optional<codecs::VisibilityResource> carried;
    if (body != nullptr) {
        Result<std::vector<u8>> stored = codecs::visibility_model_from_body(*body);
        if (!relay(ctx, stored)) return;
        Result<codecs::VisibilityResource> decoded = codecs::decode_visibility_resource(stored.value());
        if (!relay(ctx, decoded)) return;
        bytes = std::move(stored.value());
        carried = std::move(decoded.value());
    }
    const VisShipReport shipped = ship_pvs(ctx.doc(), carried ? &*carried : nullptr, stock_files(ctx), script_reach_of(ctx));
    for (const Diagnostic& d : shipped.errors) ctx.report(d);
    for (const VisShipFinding& f : shipped.findings)
        ctx.report({f.severity, f.code, f.text, std::string(codecs::visibility_emitter().type_name), {}});
    if (shipped.kind == VisShipKind::Stock) add_visibility(ctx, bytes);
    else if (shipped.pvs) add_visibility(ctx, codecs::encode_visibility_resource(*shipped.pvs));
}

}  // namespace

std::vector<VisShipRow> vis_shipped_rows(const model::Document& doc) {
    std::vector<VisShipRow> rows;
    Result<GatheredInputs> gathered = gather_build_inputs(doc);
    if (!gathered.has_value()) return rows;
    rows.reserve(gathered.value().inputs.objects.size());
    for (const visbuild::BuildObject& o : gathered.value().inputs.objects) rows.push_back({o.category, o.index, o.actor});
    return rows;
}

std::string_view visibility_input_name(VisibilityInput input) noexcept {
    switch (input) {
        case VisibilityInput::CarriedPvs: return "carried PVS";
        case VisibilityInput::Placements: return "placements";
        case VisibilityInput::StaticInstances: return "static instances";
        case VisibilityInput::Geometry: return "geometry";
        case VisibilityInput::Models: return "models";
        case VisibilityInput::Lights: return "lights";
        case VisibilityInput::Volumes: return "volumetric lights";
        case VisibilityInput::Backdrop: return "backdrop";
        case VisibilityInput::Collision: return "collision";
        case VisibilityInput::ActorState: return "object state";
        case VisibilityInput::Count: break;
    }
    return "?";
}

std::optional<VisibilityEdit> visibility_edit(const model::Document& doc) {
    std::vector<VisEditFact> facts = checked_edits(doc);
    if (facts.empty()) return std::nullopt;
    return VisibilityEdit{facts.front().input, std::move(facts.front().why)};
}

bool vis_ships_new_pvs(const model::Document& doc) {
    return body_named(doc, codecs::visibility_emitter().type_name) == nullptr && vis_exported_counts(doc).has_value();
}

VisShipReport plan_shipped_pvs(const model::Document& doc, const StockFileFetch* files, const ScriptReach* scripts) {
    VisShipReport out;
    const model::OpaqueBody* body = body_named(doc, codecs::visibility_emitter().type_name);
    if (body == nullptr) return ship_pvs(doc, nullptr, files, scripts);
    Result<std::vector<u8>> bytes = codecs::visibility_model_from_body(*body);
    if (!bytes.has_value()) {
        out.errors.assign(bytes.diagnostics().begin(), bytes.diagnostics().end());
        return out;
    }
    Result<codecs::VisibilityResource> decoded = codecs::decode_visibility_resource(bytes.value());
    if (!decoded.has_value()) {
        out.errors.assign(decoded.diagnostics().begin(), decoded.diagnostics().end());
        return out;
    }
    return ship_pvs(doc, &decoded.value(), files, scripts);
}

namespace {

void emit_occluders(AssembleCtx& ctx, const model::OpaqueBody& body) {
    Result<codecs::OccluderMeshModel> exported = codecs::exported_occluders(ctx.doc(), body);
    if (!relay(ctx, exported)) return;
    const codecs::OccluderMeshModel& model = exported.value();

    const codecs::ResourceEmitter& emitter = codecs::occluder_mesh_cr_emitter();
    std::vector<u8> bytes = codecs::encode_occluder_mesh_cr(model.table);
    ctx.pkg().add(emitter.type, kSelfNamed, emitter.layout, bytes);
    for (u32 row : model.identity_rows) {
        const u32 offset = codecs::kOccluderHeaderBytes + row * static_cast<u32>(sizeof(codecs::OccluderMeshRow))
                           + codecs::kOccluderResourceField;
        ctx.pkg().write_identity(emitter.type, kSelfNamed, offset, ctx.doc().identity.self);
    }
    ctx.pkg().write_identity(emitter.type, kSelfNamed, kIdentityNameSlot, ctx.doc().identity.self);
}

class EmitVisibility final : public AssemblerStage {
public:
    EmitVisibility() : emits_{codecs::visibility_emitter().type, codecs::occluder_mesh_cr_emitter().type} {}
    std::string_view name() const override { return "EmitVisibility"; }
    std::span<const ResourceTypeHash> emits() const override { return emits_; }
    bool writes_identity() const override { return true; }
    void emit(AssembleCtx& ctx) const override { emit_visibility(ctx); }

private:
    ResourceTypeHash emits_[2];
};

}  // namespace

void set_visibility_faults(const VisibilityFaults& faults) {
    g_faults = faults;
    visbuild::set_build_faults(faults.build);
    visbuild::set_coverage_faults(faults.coverage);
}

void emit_visibility(AssembleCtx& ctx) {
    const model::OpaqueBody* pvs = body_named(ctx.doc(), codecs::visibility_emitter().type_name);
    const model::OpaqueBody* occluders = body_named(ctx.doc(), codecs::occluder_mesh_cr_emitter().type_name);
    emit_pvs(ctx, pvs);
    if (occluders != nullptr) emit_occluders(ctx, *occluders);
}

std::unique_ptr<AssemblerStage> make_visibility_stage() { return std::make_unique<EmitVisibility>(); }

}  // namespace echo
