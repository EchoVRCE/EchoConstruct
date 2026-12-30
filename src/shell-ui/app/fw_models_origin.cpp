// FW-MODELS origin records (FWR-30, FWR-36 O1, FWR-45). Keep levels of detail (`models.lods`) stores each imported
// level past the near one as its own Mesh resource, named keys::map_scoped(map, "fw_models/<n>"), and the near mesh's
// MeshBody::lod_tiers names it. The record's subject is that resource.
// Compiled into the editor and, through tests/fw_origin_main.cpp, into fw_origin_tests, so it includes module headers only.
#include <algorithm>
#include <optional>
#include <variant>
#include <vector>

#include <echo/persistence/feature_origins.hpp>
#include <echo/persistence/project.hpp>
#include <ui/feature_keys.hpp>
#include <ui/origin_rebuild.hpp>

namespace echo::ui::origin_models {

bool g_mutant_remover_keeps_reference = false;   // fw_models_mut_remover_keeps_reference: the near mesh keeps its bands
bool g_mutant_recogniser_drops_band = false;     // fw_models_mut_recogniser_drops_band: one band is not recognised

namespace {

// Every mesh some lod_tiers names, including the bands of a near mesh edited since (the export leaves those out), so
// it may over-match and never under-matches (FWR-45). An edit copies a body's lod_tiers with it, so a copy or a cut
// piece names the same bands; each is recognised once per naming body.
std::vector<model::FeatureOrigin> recognise_lod_meshes(const OriginRecognizeContext& ctx) {
    std::vector<model::FeatureOrigin> rows;
    bool dropped = false;
    for (const model::Resource& r : ctx.doc.resources) {
        const auto* body = std::get_if<model::MeshBody>(&r.body);
        if (body == nullptr) continue;
        for (const model::MeshLodBand& band : body->lod_tiers) {
            const model::Resource* mesh = model::find_resource(ctx.doc, band.mesh);
            if (mesh == nullptr) continue;
            if (g_mutant_recogniser_drops_band && !dropped) {
                dropped = true;
                continue;
            }
            model::FeatureOrigin row;
            row.subject = model::FeatureOrigin::Subject::Resource;
            row.key = static_cast<u64>(mesh->name);
            row.gate = std::string(feature_keys::kModelsLods);
            rows.push_back(std::move(row));
        }
    }
    return rows;
}

// The remover is a re-import without levels of detail: every band of the model the key belongs to is removed and its
// near mesh keeps only its own geometry, as one step.
Result<persist::AuthoredCommand> remove_lod_mesh(const model::Document& doc, u64 resource_key) {
    std::vector<persist::ResourceChange> changes;
    for (const model::Resource& r : doc.resources) {
        const auto* body = std::get_if<model::MeshBody>(&r.body);
        if (body == nullptr) continue;
        const bool names_key = std::ranges::any_of(body->lod_tiers, [&](const model::MeshLodBand& band) {
            const model::Resource* mesh = model::find_resource(doc, band.mesh);
            return mesh != nullptr && static_cast<u64>(mesh->name) == resource_key;
        });
        if (!names_key) continue;
        for (const model::MeshLodBand& band : body->lod_tiers) {
            if (model::find_resource(doc, band.mesh) != nullptr) changes.push_back({band.mesh, std::nullopt});
        }
        model::MeshBody near_only = *body;
        if (!g_mutant_remover_keeps_reference) near_only.lod_tiers.clear();
        changes.push_back({r.id, model::ModelFragment(std::move(near_only))});
    }
    if (changes.empty()) {
        const auto lone = std::ranges::find_if(doc.resources, [&](const model::Resource& r) { return static_cast<u64>(r.name) == resource_key; });
        if (lone == doc.resources.end()) {
            return Result<persist::AuthoredCommand>(std::vector<Diagnostic>{
                {Severity::Blocking, "MODELS.LODS.NO_MESH", "That level of detail is no longer in the map.", {}, {}}});
        }
        changes.push_back({lone->id, std::nullopt});
    }
    return persist::author_resource_set(doc, changes, "Re-import without levels of detail");
}

const OriginRecognizerRegistration kLodMeshes{feature_keys::kModelsLods, &recognise_lod_meshes};
const persist::ResourceRemoverRegistration kLodMeshRemover{feature_keys::kModelsLods, &remove_lod_mesh};

}  // namespace
}  // namespace echo::ui::origin_models
