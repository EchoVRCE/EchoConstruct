#pragma once

#include <echo/bakes/bake_types.hpp>
#include <echo/document-model/document.hpp>

#include <optional>
#include <string>
#include <span>
#include <string_view>
#include <vector>

namespace echo::ui {

inline constexpr std::string_view kUnbakedImportNote =
    "Not baked yet: lit by probes and sun here; Play bakes lighting first";

// Imported models no lighting covers: static actors drawing an imported mesh (a Document mesh that is not a split
// of a stock prop) whose instance fingerprint neither `bake_from` nor `stock` holds, so one added or moved since
// the bake and not shipped lit with the opened level (a template's own import is). Every import the opened level
// lacks is unbaked when no bake is bound. Ascending ActorId.
std::vector<ActorId> unbaked_import_actors(const model::Document&,
                                           const std::optional<bakes::LightingFingerprints>& bake_from,
                                           const std::optional<bakes::LightingFingerprints>& stock = std::nullopt);
// The same, with the document's fingerprints already taken (`now` == bakes::fingerprints_of(doc)).
std::vector<ActorId> unbaked_import_actors(const model::Document&, const bakes::LightingFingerprints& now,
                                           const std::optional<bakes::LightingFingerprints>& bake_from,
                                           const std::optional<bakes::LightingFingerprints>& stock = std::nullopt);

// Until a bake covers it, an import ships as a movable visual (probes and sun light it) and keeps its collision
// as a static, never-drawn soup: the movable's model component carries the static one's collision fields, which
// the collision stage reads only there. Statics left on a converted mesh keep it; the movables then draw a
// renamed copy, since one mesh cannot ship both movable and static. Returns the number converted.
// Refused with kNoStaticLeft when no static would remain: both instance-model systems' Render job reads the cull
// systems their init stores only when the level has rows of that kind, so the game crashes on a map whose
// CStaticInstanceModelCR is empty (MOVABLE). Every stock level has static rows.
inline constexpr std::string_view kNoStaticLeft = "UI.UNBAKED.NO_STATIC";
Result<u32> ship_unbaked_imports_as_movables(model::Document&, std::span<const ActorId> unbaked,
                                             std::string_view map_name);
// Whether the object is one of those.
bool ships_unlit(const model::Actor&);

// The game lights a movable from the map's irradiance volumes (CGIrradianceVolumes, read by the render scheduler's
// "Update Irradiance" pass). A map that keeps its level's world ships that level's own volumes. A blank map has
// real ones only from our Final bake (`bound_bake` with an irradiance block); until then it ships flat-sky
// stand-ins, under which a movable draws black in game (MOVABLE4, MOVABLE5).
bool movables_have_volume_light(const model::Document&, const bakes::LightingArtifacts* bound_bake);
// Test hook: movables_have_volume_light answers true whatever the map ships.
void set_ignore_movable_light_fault(bool ignore);
// The map's own moving objects that draw black in the game although the lighting was finished: a blank map whose
// finished lighting (`bound_bake`) holds no volumes. Empty while no lighting was finished: the lighting line says that.
std::vector<ActorId> unlit_movers(const model::Document&, const bakes::LightingArtifacts* bound_bake);
// Check map's sentence, which names them; `movers` is not empty.
std::string unlit_movers_text(const model::Document&, std::span<const ActorId> movers);

// "won't show baked lighting in game because ..." for the static `nodeid`, from the lighting's bake report
// (bakes::unbaked_in_game_warnings); nullopt when the bake lights it in game or there is no bake.
std::optional<std::string> unbaked_in_game_note(const bakes::LightingArtifacts* lighting, u64 nodeid);

}  // namespace echo::ui
