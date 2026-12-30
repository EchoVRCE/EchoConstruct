#include <echo/assembler/particle_edit_stage.hpp>

#include <echo/assembler/package.hpp>
#include <echo/bakes/bake_inputs.hpp>
#include <echo/codecs/particle_effect_edit.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/document-model/particle_params.hpp>

#include <string>
#include <unordered_set>
#include <vector>

namespace echo {
namespace {

Diagnostic blocking(std::string code, std::string message, std::string subject) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = std::move(subject);
    return d;
}

// PARTICLES §3.7: each effect fork a placed emitter plays ships as a new effect under its own key, the same bytes
// lower_particle_effect_edit makes for the preview. A fork no emitter plays is left out: nothing would load it.
class EmitParticleEffectEdits final : public AssemblerStage {
public:
    std::string_view name() const override { return "EmitParticleEffectEdits"; }
    std::span<const ResourceTypeHash> emits() const override { return emits_; }
    bool writes_identity() const override { return false; }

    void emit(AssembleCtx& ctx) const override {
        const model::Document& doc = ctx.doc();
        std::unordered_set<u64> played;
        bool any = false;
        for (const model::Resource& r : doc.resources) any = any || r.kind == model::ResourceKind::ParticleEffectEdit;
        if (!any) return;
        for (const model::Actor& a : doc.actors) {
            for (const model::ComponentInstance& comp : a.components) {
                if (!model::particle::is_particle(comp)) continue;
                for (const auto& [id, v] : comp.fields) {
                    if (const Symbol64* s = std::get_if<Symbol64>(&v.v)) played.insert(static_cast<u64>(*s));
                    else if (const u64* w = std::get_if<u64>(&v.v)) played.insert(*w);
                }
            }
        }
        const StockFileFetch* stock = stock_files(ctx);
        const u64 effect_type = static_cast<u64>(emits_[0]);
        const u64 graph_type = static_cast<u64>(rad_hash(codecs::kEffectGraphType));
        const codecs::EffectGraphFetch graphs = [&](u64 key, std::vector<u8>& out) { return stock != nullptr && (*stock)(graph_type, key, out); };
        const SpecId cpu_layout = codecs::spec_id_of_name("SR-FMT-CGPARTICLEEFFECTRESOURCEWIN10").value_or(codecs::kNoSpec);
        const SpecId gpu_layout = codecs::spec_id_of_name("SR-FMT-CGPARTICLEEFFECTRESOURCEWIN10GPU").value_or(codecs::kNoSpec);
        for (const model::Resource* res : model::resources_in_canonical_order(doc)) {
            if (res->kind != model::ResourceKind::ParticleEffectEdit || !played.contains(static_cast<u64>(res->name))) continue;
            const std::string subject = std::to_string(static_cast<u64>(res->name));
            const auto* edit = std::get_if<model::ParticleEffectEditBody>(&res->body);
            if (edit == nullptr) {
                ctx.report(blocking("ASM.PARTICLE.BODY", "a resource declared as a particle effect edit does not hold a ParticleEffectEditBody", subject));
                continue;
            }
            std::vector<u8> cpu, gpu;
            if (stock == nullptr) {
                ctx.report(blocking("PARTICLE.NO_GAME_FILES", "an emitter plays an edited copy of a game particle effect, and this export was given no game "
                                                              "files to copy it from", subject));
                continue;
            }
            if (!(*stock)(effect_type, static_cast<u64>(edit->base), cpu) || !(*stock)(codecs::kEffectGpuType, static_cast<u64>(edit->base), gpu)) {
                ctx.report(blocking("PARTICLE.EDIT.BASE_MISSING", "an edited particle effect copies the game effect " + std::to_string(static_cast<u64>(edit->base))
                                                                       + ", which the game files do not hold", subject));
                continue;
            }
            Result<std::pair<std::vector<u8>, std::vector<u8>>> lowered =
                codecs::lower_particle_effect_edit(*edit, cpu, gpu, bakes::texture_base_sha(cpu, gpu), graphs);
            for (const Diagnostic& d : lowered.diagnostics()) ctx.report(d);
            if (!lowered.has_value()) continue;
            ctx.pkg().add(emits_[0], res->name, cpu_layout, lowered.value().first);
            ctx.pkg().add(emits_[1], res->name, gpu_layout, lowered.value().second);
        }
    }

private:
    ResourceTypeHash emits_[2] = {
        static_cast<ResourceTypeHash>(static_cast<u64>(rad_hash(codecs::kEffectType))),
        static_cast<ResourceTypeHash>(codecs::kEffectGpuType),
    };
};

}  // namespace

std::unique_ptr<AssemblerStage> make_particle_edit_stage() { return std::make_unique<EmitParticleEffectEdits>(); }

}  // namespace echo
