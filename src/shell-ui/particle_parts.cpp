#include <ui/app_jobs.hpp>
#include <ui/particle_parts.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/document-model/particle_params.hpp>
#include <algorithm>
#include <mutex>
#include <thread>
#include <variant>

namespace echo::ui {
namespace {

struct CatalogJob {
    std::mutex                                      mutex;
    std::filesystem::path                           wanted;
    std::shared_ptr<const importers::EffectCatalog> catalog;
    std::string                                     unavailable = "The game's effect list has not been read yet.";
};

std::shared_ptr<CatalogJob> catalog_job() {
    static const std::shared_ptr<CatalogJob> job = std::make_shared<CatalogJob>();
    return job;
}

std::string reason_of(const importers::EffectCatalog& catalog) {
    if (!catalog.stats().unavailable.empty()) return catalog.stats().unavailable;
    return catalog.all().empty() ? "The game's files hold no particle effects." : std::string();
}

std::optional<u64> asset_of(const model::ComponentInstance& c) {
    const std::optional<FieldId> id = codecs::record_field_id(c.system, "assetname");
    if (!id) return std::nullopt;
    for (const auto& [fid, value] : c.fields) {
        if (fid != *id) continue;
        if (const Symbol64* s = std::get_if<Symbol64>(&value.v)) return static_cast<u64>(*s);
        if (const u64* w = std::get_if<u64>(&value.v)) return *w;
    }
    return std::nullopt;
}

}  // namespace

std::shared_ptr<const importers::EffectCatalog> effect_catalog() {
    const std::shared_ptr<CatalogJob> job = catalog_job();
    const std::lock_guard lock(job->mutex);
    return job->catalog;
}

std::string effect_catalog_unavailable() {
    const std::shared_ptr<CatalogJob> job = catalog_job();
    const std::lock_guard lock(job->mutex);
    return job->unavailable;
}

void install_effect_catalog(std::shared_ptr<const importers::EffectCatalog> catalog) {
    const std::shared_ptr<CatalogJob> job = catalog_job();
    std::string reason = catalog ? reason_of(*catalog) : "The game's effect list could not be read.";
    const std::lock_guard lock(job->mutex);
    job->catalog = std::move(catalog);
    job->unavailable = std::move(reason);
}

void request_effect_catalog(const std::filesystem::path& corpus) {
    const std::shared_ptr<CatalogJob> job = catalog_job();
    {
        const std::lock_guard lock(job->mutex);
        if (job->wanted == corpus) return;
        job->wanted = corpus;
        job->unavailable = "The game's effect list is being read.";
    }
    ui::app_detach([job, corpus] {
        Result<std::shared_ptr<const importers::EffectCatalog>> read = importers::EffectCatalog::shared(corpus);
        const std::lock_guard lock(job->mutex);
        if (job->wanted != corpus) return;   // a newer request owns the result
        if (read.has_value()) {
            job->catalog = read.value();
            job->unavailable = reason_of(*job->catalog);
        } else {
            job->catalog = nullptr;
            job->unavailable = "The game's effect list could not be read"
                               + (read.diagnostics().empty() ? std::string(".") : ": " + read.diagnostics().front().message);
        }
    });
}

bool no_particle_preview(u64, std::string& reason) {
    reason = "the game's particle pipeline is not in the editor yet";
    return true;
}

void particle_glyphs(const model::Document& doc, const importers::EffectCatalog* catalog,
                     const ParticlePreviewRefusal& refused, std::vector<ParticleGlyph>& out) {
    out.clear();
    std::string reason;
    for (const model::Actor& actor : doc.actors) {
        for (u32 i = 0; i < actor.components.size(); ++i) {
            const model::ComponentInstance& c = actor.components[i];
            if (!model::particle::is_particle(c)) continue;
            reason.clear();
            if (!refused(particle_key(actor.id, i), reason) && !g_mutant_glyph_ignores_preview) continue;
            const Result<model::particle::EmitterPose> pose = model::particle::emitter_world_pose(doc, actor.id, i);
            if (!pose.has_value()) continue;
            const Vec3& s = pose.value().world.scale;
            ParticleGlyph glyph{.actor = actor.id, .component = i, .centre = pose.value().world.pos,
                                .size_m = std::clamp(std::max({s.x, s.y, s.z}), 0.25f, 4.f), .reason = reason};
            if (catalog != nullptr) {
                const std::optional<u64> asset = asset_of(c);
                const importers::StockEffect* effect = asset ? catalog->find(*asset) : nullptr;
                const Result<std::vector<model::particle::EffectParam>> params = model::particle::read_params(c);
                if (effect != nullptr) {
                    glyph.colour = importers::effective_colour(
                        effect, params.has_value() ? std::span<const model::particle::EffectParam>(params.value())
                                                   : std::span<const model::particle::EffectParam>());
                }
            }
            out.push_back(std::move(glyph));
        }
    }
}

std::string particle_glyph_label(const ParticleGlyph& glyph) {
    return "Game particle preview unavailable: " + glyph.reason;
}

}  // namespace echo::ui
