#pragma once

// Where the preview's mesh bytes come from. The renderer declares `render::MeshProvider` and never
// names a path; this is the shell's implementation of it against a stock extract.
//
// ★ WHY THIS IS THE SHELL'S JOB. A mesh resource is two files keyed by the same asset hash, and the
//   renderer has no corpus path, no filesystem business, and no way to know whether a level was
//   imported or authored. Keeping the lookup here is what lets the same renderer be fed by the
//   assembler's baked units later without touching a line of it.

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <echo/document-model/document.hpp>
#include <echo/renderer/lightmap_scene.hpp>
#include <echo/renderer/material_scene.hpp>
#include <echo/renderer/mesh_scene.hpp>
#include <echo/renderer/preview.hpp>
#include <echo/renderer/shaderset_link.hpp>
#include <ui/document_providers.hpp>

namespace echo::ui {

struct LevelLayer;

class EditorSession;

// ★ WHICH RESOURCE, NAMED AT EVERY CALL SITE. The static world and the per-actor meshes are two
//   containers in two bucket pairs, keyed by hashes drawn from the same 64-bit space. Fetching an
//   asset from the wrong bucket does not fail loudly -- it either misses, which reads as "the level
//   does not use this asset", or hits, which draws the wrong mesh in the right place. So the
//   provider cannot be constructed without saying which one it serves.
enum class MeshBucket : u8 {
    Instanced,   // CGInstancedModelResourceWin10 + 0xE7A8AB5CEAEF49CB
    MeshList,    // CGMeshListResourceWin10       + 0xE642BFB1ABCF76DF
};

// ★ THE BUCKET IS INDEXED, NOT FORMATTED. Most files are named `0x<hash>.bin`, but 19 of the 626
//   CGMeshListResource files and their 19 sidecars are stored under their PLAIN names --
//   `mpl_arena_a.bin`, `hra_body.bin`, `prim_sphere.bin`. A provider that only formats the hash
//   into a filename reports those 19 as "the corpus does not have this asset", which is
//   indistinguishable from a level that genuinely does not use them. So the directory is walked
//   once and each entry is keyed by its parsed hash, or by `rad_hash` of its stem.
class CorpusMeshProvider final : public render::MeshProvider {
public:
    CorpusMeshProvider(std::filesystem::path corpus_root, MeshBucket bucket);

    bool fetch(Symbol64 asset, render::MeshBlobs& out) override;
    // The header without its far larger GPU half, which must exist all the same.
    bool fetch_header(Symbol64 asset, std::vector<u8>& out);

    std::size_t requested() const noexcept { return requested_; }
    std::size_t found() const noexcept { return found_; }
    // Files in this bucket reached through rad_hash of a plain name rather than a `0x` filename.
    std::size_t named_files() const noexcept { return named_files_; }

private:
    using Index = std::unordered_map<u64, std::filesystem::path>;

    const Index& headers();
    const Index& gpus();
    void         build_index();

    std::filesystem::path corpus_;
    MeshBucket            bucket_{MeshBucket::Instanced};
    Index                 headers_;
    Index                 gpus_;
    Index                 scenes_;
    bool                  indexed_{};
    std::size_t           requested_{};
    std::size_t           found_{};
    std::size_t           named_files_{};
};

bool read_game_file(const std::filesystem::path& path, std::vector<u8>& out);

// CGMaterialResourceWin10. ONE file per asset -- CGMaterialResource::Attach performs a single
// Attach(.., 424) and then the EOF assert, so unlike the mesh and texture types there is no GPU
// sidecar to pair with and a lone file is the whole resource.
class CorpusMaterialProvider final : public render::MaterialProvider {
public:
    explicit CorpusMaterialProvider(std::filesystem::path corpus_root);

    bool fetch(Symbol64 asset, std::vector<u8>& out) override;
    std::optional<std::filesystem::path> file_of(Symbol64 asset);   // for a worker: read_game_file reads it on any thread

    std::size_t requested() const noexcept { return requested_; }
    std::size_t found() const noexcept { return found_; }
    std::size_t files() const noexcept { return files_; }

private:
    std::filesystem::path                          corpus_;
    std::unordered_map<u64, std::filesystem::path> index_;
    bool                                           indexed_{};
    std::size_t                                    requested_{};
    std::size_t                                    found_{};
    std::size_t                                    files_{};
};

// cgtextureresourceWin10 + its GPU sidecar, and RawTexturePackfileWin10 for the streamed levels.
//
// ★ THREE BUCKETS, NOT TWO, AND THE THIRD IS NOT OPTIONAL FOR FIDELITY. `res_mips < total_mips` on
//   8,416 of the 12,275 shipped textures: the resource's own payload carries the SMALLEST few mips
//   and every larger level is a separate RawTexturePackfile asset holding that level's raw texel
//   bytes and nothing else. A viewport that reads only the resource shows a 128x128 base colour
//   where the artist authored 2048x2048.
class CorpusTextureProvider final : public render::TextureProvider {
public:
    explicit CorpusTextureProvider(std::filesystem::path corpus_root);

    bool fetch(Symbol64 asset, render::TextureBlobs& out) override;
    bool fetch_packfile(Symbol64 asset, std::vector<u8>& out) override;
    std::unique_ptr<render::TextureProvider> packfile_reader() const override;

    std::size_t requested() const noexcept { return requested_; }
    std::size_t found() const noexcept { return found_; }
    std::size_t packfiles_requested() const noexcept { return packfiles_requested_; }
    std::size_t packfiles_found() const noexcept { return packfiles_found_; }
    std::size_t bytes_read() const noexcept { return bytes_read_; }
    std::size_t files() const noexcept { return files_; }
    std::size_t packfile_files() const noexcept { return packfile_files_; }

private:
    using Index = std::unordered_map<u64, std::filesystem::path>;

    const Index& headers();
    const Index& sidecars();
    const Index& packfiles();

    std::filesystem::path corpus_;
    Index                 headers_;
    Index                 sidecars_;
    Index                 packfiles_;
    bool                  indexed_{};
    bool                  packfiles_indexed_{};
    std::size_t           requested_{};
    std::size_t           found_{};
    std::size_t           packfiles_requested_{};
    std::size_t           packfiles_found_{};
    std::size_t           bytes_read_{};
    std::size_t           files_{};
    std::size_t           packfile_files_{};
};

// CGStaticInstanceResourceWin10 (the LEVEL's own table) and CGShaderSetResourceWin10.
//
// ★★ THE FIRST OF THESE IS KEYED BY THE LEVEL, NOT BY AN ASSET, and that is why the level
//    name is a constructor argument here and appears nowhere in the renderer. Fourteen of the 32
//    stock files carry the level's plain name and the other 18 carry a hash, so the bucket is
//    indexed the same way every other one is -- by parsed hash OR by rad_hash of the stem -- and
//    the level is looked up by rad_hash of its name.
//
// ★ THE SHADERSET'S GPU SIDECAR IS NOT FETCHED. `0x43DDBD692282A6A7\<asset>.bin` is 16 zero
//   bytes per present shader stage -- serialised runtime handle slots, generated rather than
//   authored (our notes 6.2) -- so there is nothing in it to read.
class CorpusShaderSetProvider final : public render::ShaderSetProvider {
public:
    // `level_table`, when set, supplies the level's table from the open Document instead of the
    // extract: an edit that places another level's model adds its rows there (U4).
    using LevelTable = std::function<bool(std::vector<u8>&)>;
    CorpusShaderSetProvider(std::filesystem::path corpus_root, std::string level_name, LevelTable level_table = {});

    bool fetch_level_static_instances(std::vector<u8>& out) override;
    bool fetch_shaderset(Symbol64 asset, std::vector<u8>& out) override;
    std::optional<std::filesystem::path> file_of(Symbol64 shaderset);

    std::size_t requested() const noexcept { return requested_; }
    std::size_t found() const noexcept { return found_; }
    std::size_t files() const noexcept { return files_; }
    std::size_t level_files() const noexcept { return level_files_; }
    bool        level_present() const noexcept { return level_present_; }

private:
    void build_index();

    std::filesystem::path                          corpus_;
    std::string                                    level_;
    LevelTable                                     level_table_;
    std::unordered_map<u64, std::filesystem::path> shadersets_;
    std::filesystem::path                          level_path_;
    bool                                           indexed_{};
    bool                                           level_present_{};
    std::size_t                                    requested_{};
    std::size_t                                    found_{};
    std::size_t                                    files_{};
    std::size_t                                    level_files_{};
};

// The level's baked-lighting files. The static-instance table and LIGHTUV pool are read from the
// Document first (build_lightmap_scene); these files stand in for a Document that does not model them.
// The level's scene resource and level-named mesh list: its backdrop (BACKDROP2). With a Document, its backdrop material swaps are
// applied to both, as the export applies them.
class CorpusEnvironmentProvider final : public render::EnvironmentProvider {
public:
    CorpusEnvironmentProvider(std::filesystem::path corpus_root, std::string level_name, const model::Document* document = nullptr);
    bool fetch_scene(std::vector<u8>& out) override;
    bool fetch_scene_meshes(render::MeshBlobs& out) override;
    bool fetch_probe_resource(std::vector<u8>& out) override;

private:
    bool fetch_level_file(const char* bucket, std::vector<u8>& out) const { return fetch_named_file(bucket, level_, out); }
    bool fetch_named_file(const char* bucket, const std::string& name, std::vector<u8>& out) const;
    std::filesystem::path  corpus_;
    std::string            level_;
    const model::Document* document_{};
};

class CorpusLightmapProvider final : public render::LightmapProvider {
public:
    CorpusLightmapProvider(std::filesystem::path corpus_root, std::string level_name);
    bool fetch_static_instances(std::vector<u8>& out) override;
    bool fetch_light_uv_pool(std::vector<u8>& out) override;
    bool fetch_light_maps(std::vector<u8>& out) override;
    bool fetch_scene(std::vector<u8>& out) override;
    void fetch_companion_scenes(std::vector<std::vector<u8>>& out) override;
    bool fetch_probe_resource(std::vector<u8>& out) override;
    bool fetch_probe_sidecar(std::vector<u8>& out) override;
    bool fetch_decals(std::vector<u8>& out) override;
    bool fetch_texture(Symbol64 asset, render::TextureBlobs& out) override { return textures_.fetch(asset, out); }

private:
    bool fetch_level_file(const char* bucket, std::vector<u8>& out) const;
    std::filesystem::path                  corpus_;
    std::string                            level_;
    CorpusTextureProvider                  textures_;
};

// Resolves the level's baked GI against the mesh scene just built. Every shell loads it this way,
// so the capture, the legacy shell and the app bind the same rows.
render::LightmapScene build_level_lightmaps(const std::filesystem::path& corpus_root, const std::string& level_name,
                                            const model::Document& doc, const render::SceneData& scene,
                                            const render::MeshScene& mesh);
// The same from any provider (a bound bake's, state_lighting.hpp), with the Document's lights.
render::LightmapScene build_level_lightmaps(render::LightmapProvider&, const model::Document& doc,
                                            const render::SceneData& scene, const render::MeshScene& mesh);

// Whether the game draws a level with its own post-effects under `gametype`. Stock levels never set the
// load-time flag (CGameLevelResource +40 bit 0, clear on 32/32), so the level scripts' apply node decides,
// and the social gametype switches it off: the lobby draws with render::engine_default_look(). The tutorial
// levels' own script switches it back on.
enum class PostEffects { Level, EngineDefault };
PostEffects game_post_effects(std::string_view gametype);
// The level script applies the look when it swaps the player's body: the arena launch tubes' launchers (their
// launcher scripts) and the combat chassis zones (CEvent triggers sending a land event) do it. LEVELFIX32 in-game
// frames: blank_arena drew its own look, true_blank_arena (no tubes) the engine default. Those actors, in canonical order.
std::vector<ActorId> body_swap_actors(const model::Document&);
// The same for the gametype the level exports with (default_gametype), and engine default with no body-swap actor.
PostEffects game_post_effects(const model::Document& doc, std::string_view level, std::string_view parent);
PostEffects game_post_effects(const EditorSession& session);

// The chosen look (the Document's, or render::engine_default_look()) handed to the renderer when
// `look_applies_by_default(baked_gi_live)`, and cleared otherwise; the fog follows the same choice
// either way. A level look that fails to decode clears it and says why.
Status apply_default_look(const model::Document& doc, PostEffects source, bool baked_gi_live, render::PreviewRenderer& renderer);
// The level's own look, as the game draws a level that applies it.
Status apply_default_look(const model::Document& doc, bool baked_gi_live, render::PreviewRenderer& renderer);
// The look the game draws this session's level with.
Status apply_game_look(const EditorSession& session, bool baked_gi_live, render::PreviewRenderer& renderer);

// Every source a level's viewport decodes from, owned together so they outlive the load: the
// renderer keeps them (PreviewRenderer::set_asset_sources) to decode an asset an edit places that
// the level did not. Not movable: the catalogue and the link point at their providers.
class ViewportAssets {
public:
    ViewportAssets(const std::filesystem::path& corpus_root, std::string level_name,
                   CorpusShaderSetProvider::LevelTable level_table = {},
                   const model::Document* document = nullptr);
    ViewportAssets(const ViewportAssets&) = delete;
    ViewportAssets& operator=(const ViewportAssets&) = delete;

    render::MeshSources     mesh_sources() noexcept { return {&document_models_, &dynamics_, &catalogue_, false}; }
    // The level load's sources: mesh_sources() plus the level's backdrop. Thumbnails keep mesh_sources().
    render::MeshSources     level_mesh_sources() noexcept { return {&document_models_, &dynamics_, &catalogue_, false, &environment_}; }
    render::MaterialSources material_sources() noexcept { return {&catalogue_, &document_textures_, &link_, false, true}; }
    render::TextureProvider& textures() noexcept { return document_textures_; }
    // The edit-side handles: transient tints (P3a's drag) and the lowering refusals.
    DocumentTextureProvider&  document_textures() noexcept { return document_textures_; }
    DocumentMaterialProvider& document_materials() noexcept { return document_materials_; }
    DocumentModelProvider&    document_models() noexcept { return document_models_; }

private:
    CorpusMeshProvider        statics_;
    DocumentMeshProvider      documents_;
    DocumentModelProvider     document_models_;
    CorpusMeshProvider        dynamics_;
    CorpusMaterialProvider    material_files_;
    CorpusTextureProvider     textures_;
    DocumentTextureProvider   document_textures_;
    DocumentMaterialProvider  document_materials_;
    render::MaterialCatalogue catalogue_;
    CorpusEnvironmentProvider environment_;   // before shadersets_, which takes the level name by move
    CorpusShaderSetProvider   shadersets_;
    render::ShaderSetLink     link_;
};

// A family layer as the viewport draws it (PreviewRenderer::set_layers): its scene, and its own level's shaderset
// table read from `doc`, which the layer keeps alive. Without that table its classes would bind through the
// open level's, which does not list the layer's models, and draw flat.
render::LiveScene::LayerScene viewport_layer(const std::filesystem::path& corpus_root, const std::string& level_name,
                                             std::shared_ptr<const model::Document> doc, u32 index);
// Every layer of `layers` as viewport_layer builds it, index = its position, each read on its own thread.
std::vector<render::LiveScene::LayerScene> viewport_layers(const std::filesystem::path& corpus_root,
                                                           const std::vector<LevelLayer>& layers);

}  // namespace echo::ui
