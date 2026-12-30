#pragma once
// BK13a: the viewport draws the lighting a bound bake state ships (SHIP3 D4). One provider serves the
// viewport and the probe capture, so what the viewport shows and what probes see are the same bytes.

#include <filesystem>
#include <memory>
#include <string>

#include <echo/bakes/bake_types.hpp>
#include <echo/renderer/lightmap_scene.hpp>
#include <echo/renderer/mesh_scene.hpp>
#include <echo/renderer/scene.hpp>

namespace echo::ui {

class EditorSession;

// The bound state's files first (LightMapResource, page textures, +280 volume block when present, probe
// resource + sidecar when present); the level's stock files for the rest. Shares ownership of the artifacts.
std::shared_ptr<render::LightmapProvider> state_lightmap_provider(
    std::shared_ptr<const bakes::LightingArtifacts>, std::shared_ptr<const bakes::ProbeArtifacts>,
    std::filesystem::path corpus, std::string level, bool stock_lighting_fallback = true);

// The ONE function every viewport build site calls. Empty `bound` -> today's build_level_lightmaps result, except
// on a blank map (codecs::stock_world_removed): the level's stock lightmap and irradiance volumes lit the world it
// removed, so until a bake supplies its own the preview draws none (the unbaked look) rather than the donor's.
render::LightmapScene build_bound_lightmaps(const EditorSession&, const bakes::BakeState& bound,
                                           const render::SceneData&, const render::MeshScene&);
// The same over a level's corpus, name and Document; any thread.
render::LightmapScene build_bound_lightmaps(const std::filesystem::path& corpus, const std::string& level,
                                           const model::Document&, const bakes::BakeState& bound,
                                           const render::SceneData&, const render::MeshScene&);

// Test hook (the must-fail): a blank map falls back to its level's stock lighting again.
void set_blank_borrows_stock_lighting(bool borrow);
// Test hook (the must-fail): a bound probe bake draws through the level's stock probe tables again.
void set_stock_probe_table_mutant(bool on);

}  // namespace echo::ui
