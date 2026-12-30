#include <ui/particle_place.hpp>
#include <ui/finding_text.hpp>

#include <echo/codecs/emitters.hpp>
#include <echo/document-model/particle_params.hpp>
#include <echo/spec-registry/registry.hpp>

#include <algorithm>
#include <array>
#include <cstdio>
#include <string>

namespace echo::ui {
namespace {

// Placement does not set these, so a fresh row takes them from a stock row of the same effect.
constexpr std::array<std::string_view, 7> kDonorFields{
    "numpooled", "lookup_flags", "component_flags", "props_pad28", "attachtype", "ignoreattachrot", "updateondisable"};

Diagnostic refusal(std::string code, std::string message) {
    return Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}};
}

u32 load_le(std::span<const u8> bytes, u32 offset, u32 size) {
    u32 v = 0;
    for (u32 i = 0; i < size; ++i) v |= u32{bytes[offset + i]} << (8 * i);
    return v;
}

}  // namespace

Result<model::ComponentInstance> particle_effect_component(const importers::EffectCatalog& catalog, u64 effect, Vec3 offset) {
    const importers::StockEffect* stock = catalog.find(effect);
    if (stock == nullptr) {
        return std::vector<Diagnostic>{refusal("PARTICLE.UNKNOWN_EFFECT", "Effect " + shown_symbol(effect) + " is not one of the game's effects. Pick one from the Effects list.")};
    }
    const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(codecs::system_of_type("CParticleEffectCRWin10"));
    const registry::CrLayout* layout = emitter ? registry::cr_layout_for_type(emitter->type) : nullptr;
    if (layout == nullptr || layout->record == nullptr) {
        return std::vector<Diagnostic>{refusal("PARTICLE.NO_LAYOUT", "This editor build cannot write particle effect rows.")};
    }
    const importers::DonorRow& donor = stock->donor ? *stock->donor : catalog.fallback_donor(stock->draw);
    if (donor.props.size() < layout->record->size) {
        return std::vector<Diagnostic>{refusal("PARTICLE.NO_DONOR", "No stock level places an effect to copy " + stock->label
                                                                        + "'s pooling and flags from, so it was not added.")};
    }

    model::ComponentInstance row;
    row.system = emitter->system;
    row.fields = codecs::default_record_fields(*emitter);
    for (auto& [id, value] : row.fields) {
        const registry::FieldSpec* spec = nullptr;
        for (const registry::FieldSpec& f : layout->record->fields) {
            if (f.id == id) spec = &f;
        }
        if (spec == nullptr) continue;
        if (spec->name == "assetname") {
            value.v = static_cast<Symbol64>(g_mutant_place_assetname_zero ? u64{0} : effect);
        } else if (spec->name == "scale") {
            value.v = Vec3{1.f, 1.f, 1.f};
        } else if (spec->name == "offset") {
            value.v = offset;
        } else if (std::ranges::find(kDonorFields, spec->name) != kDonorFields.end() && spec->byte_size <= 4) {
            value.v = load_le(donor.props, spec->byte_offset, spec->byte_size);
            if (spec->name == "numpooled" && g_mutant_place_numpooled_zero) value.v = u32{0};
        }
    }
    return row;
}

}  // namespace echo::ui
