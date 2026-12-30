// FW-MATERIALS (FW 3.7, ER-15): a project saved before an edit made the map's own copy can still hold a converted
// material under the game's key, which publishes over the game's material everywhere. MAT.CONVERTED.STOCK_KEY finds
// each one, and OwnCopyConvertedMaterial makes the copy the first edit now makes.
#include <ui/duplicate_asset.hpp>
#include <ui/finding_producers.hpp>
#include <ui/material_api.hpp>
#include <ui/fix_registry.hpp>
#include <ui/preflight.hpp>

#include <echo/codecs/resource_refs.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/document-model/document.hpp>

#include <filesystem>
#include <optional>
#include <variant>

namespace echo::ui {
namespace {

constexpr std::string_view kStockKeyCode = "MAT.CONVERTED.STOCK_KEY";

Status own_copy_fix(EditorController& c, const PreflightFinding& f) {
    if (f.material == 0) {
        return Status({Diagnostic{Severity::Blocking, "MAT.CONVERTED.COPY", "This problem names no material, so there is nothing to copy.", {}, {}}});
    }
    const model::Resource* converted = nullptr;
    for (const model::Resource& r : c.document().resources)
        if (r.kind == model::ResourceKind::Material && static_cast<u64>(r.name) == f.material) converted = &r;
    if (converted == nullptr) {
        return Status({Diagnostic{Severity::Blocking, "MAT.CONVERTED.COPY", "That material is no longer in this project, so there is nothing to copy.", {}, {}}});
    }
    // FWR-168: the one copy-rule path, as an edit's first write takes it: the copy, the game's props re-pointed to it
    // (or the physics/scripted refusal, with nothing changed), in one undo step.
    const std::string label = "Make the map's own copy";
    MaterialAction step(c, label);
    const Result<ResourceId> copy = make_own_copy(c, converted->id, label);
    if (!copy.has_value()) return Status(std::vector<Diagnostic>(copy.diagnostics().begin(), copy.diagnostics().end()));
    step.commit();
    return {};
}

void converted_under_stock_key(const ProducerInput& in, std::vector<PreflightFinding>& add) {
    if (in.context.corpus.empty()) return;
    const std::optional<u64> type = codecs::record_type_of(model::ResourceKind::Material);
    if (!type) return;
    const dist::StockIndex* index = nullptr;
    for (const model::Resource& r : in.doc.resources) {
        if (r.kind != model::ResourceKind::Material || !std::holds_alternative<model::MaterialBody>(r.body)) continue;
        if (index == nullptr) {
            // Duplicate asset's index: loaded once per corpus, and only for a map that holds a converted material.
            if (in.pieces != nullptr && !stock_index_ready(in.context.corpus)) {
                in.pieces->more = true;
                return;
            }
            const Result<const dist::StockIndex*> loaded = stock_index_for(in.context.corpus);
            if (!loaded.has_value()) return;
            index = loaded.value();
        }
        if (!index->contains(*type, static_cast<u64>(r.name))) continue;
        PreflightFinding& f = add.emplace_back();
        f.severity = Severity::Warning;
        f.code = std::string(kStockKeyCode);
        const std::optional<std::string>& label = std::get<model::MaterialBody>(r.body).label;
        f.message = (label && !label->empty() ? "'" + *label + "'" : std::string("A converted material")) +
                    " still uses the game's own name for it, so publishing changes the game's material everywhere.";
        f.hint = "Make the map's own copy: the props keep drawing it, and the game's material stays as it ships.";
        f.fix = PreflightFix::OwnCopyConvertedMaterial;
        f.material = static_cast<u64>(r.name);
    }
}

// Copies and re-points the props; the user's edits stay on the copy, so nothing they made is lost.
const FixHandlerRegistration       kOwnCopyHandler{PreflightFix::OwnCopyConvertedMaterial, own_copy_fix, FixSafety::Safe};
const KnownFixRegistration         kOwnCopyKnown{kStockKeyCode, PreflightFix::OwnCopyConvertedMaterial, "Make the map's own copy"};
const FindingProducerRegistration  kOwnCopyProducer{"fw_materials.converted_stock_key", converted_under_stock_key};

}  // namespace
}  // namespace echo::ui
