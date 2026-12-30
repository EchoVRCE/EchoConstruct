#pragma once
// The game's particle effects in the editor: the effect catalog the Effect card and the viewport read, and the
// temporary glyph (PARTICLES P7) that marks every emitter the game particle preview does not draw.
#include <echo/document-model/document.hpp>
#include <echo/importers/effect_catalog.hpp>
#include <array>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace echo::ui {

// Null until request_effect_catalog's background read ends; a later read installs a new catalog, so callers
// holding the old one keep it alive.
std::shared_ptr<const importers::EffectCatalog> effect_catalog();
// Why effect_catalog() is null or lists nothing ("being read", the catalog's own reason); empty once it is ready.
std::string effect_catalog_unavailable();
// Starts reading the catalog for `corpus` in the background unless it is already read for it. Returns at once.
void request_effect_catalog(const std::filesystem::path& corpus);
// Installs `catalog` as the editor's (the background read; tests).
void install_effect_catalog(std::shared_ptr<const importers::EffectCatalog> catalog);

// The preview's key for an emitter: actor << 32 | component index.
inline u64 particle_key(ActorId actor, u32 component) { return u64{static_cast<u32>(actor)} << 32 | component; }

// TEMPORARY (P7): a camera-facing marker at the emitter's world pose for each emitter the preview refuses.
struct ParticleGlyph {
    ActorId                           actor{};
    u32                               component{};
    Vec3                              centre{};
    f32                               size_m{};   // max(world scale), clamped to [0.25, 4]
    std::optional<std::array<f32, 3>> colour;     // linear begin hue; nullopt draws a dashed grey marker
    std::string                       reason;     // why the preview does not draw it
};
// True when the preview does not draw emitter `key`, with why. R2's runtime answers per emitter.
using ParticlePreviewRefusal = std::function<bool(u64 key, std::string& reason)>;
// The game particle preview is not in the editor yet, so it draws no emitter.
bool no_particle_preview(u64 key, std::string& reason);
// One glyph per refused emitter of `doc`. `catalog` may be null (no colour then). `out` is cleared and refilled.
void particle_glyphs(const model::Document& doc, const importers::EffectCatalog* catalog,
                     const ParticlePreviewRefusal& refused, std::vector<ParticleGlyph>& out);
// The viewport's line for a glyph's emitter.
std::string particle_glyph_label(const ParticleGlyph&);

// Must-fail lever for particle_card_tests: glyphs for every emitter, whatever the preview says.
inline bool g_mutant_glyph_ignores_preview = false;

}  // namespace echo::ui
