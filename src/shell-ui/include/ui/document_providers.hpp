#pragma once

// The Document's own bytes ahead of the corpus: imported meshes, authored and edited materials, authored and
// tinted textures. The bytes for a key are the same pure functions the bake gather and the export call.

#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <echo/codecs/material_author.hpp>
#include <echo/document-model/document.hpp>
#include <echo/importers/texture_tint.hpp>
#include <echo/renderer/material_scene.hpp>
#include <echo/renderer/mesh_scene.hpp>

namespace echo::ui {

// The Document's own Mesh resources (imported models), encoded on demand, ahead of `fallback`.
// The renderer asks only for an asset it lacks, so each import is encoded once per load.
class DocumentMeshProvider final : public render::MeshProvider {
public:
    DocumentMeshProvider(const model::Document* document, render::MeshProvider* fallback)
        : document_(document), fallback_(fallback) {}
    bool fetch(Symbol64 asset, render::MeshBlobs& out) override;

private:
    const model::Document* document_;
    render::MeshProvider*  fallback_;
};

// A Document ModelEdit: derive_model over the root's bytes `fallback` serves, under the ModelEdit's own key, so
// only the placements that name that key draw it. A root that is missing or no longer matches base_sha, or a
// recipe derive_model refuses, serves nothing (the placement keeps its marker) and is kept in refusals().
class DocumentModelProvider final : public render::MeshProvider {
public:
    DocumentModelProvider(const model::Document* document, render::MeshProvider* fallback);
    bool             fetch(Symbol64 asset, render::MeshBlobs& out) override;
    std::vector<u64> changed_assets(std::span<const ResourceId> resources, bool all) override;

    // Serves `model` with its detail level `level` (0 is the near one) alone, for a look at it up close; nullopt ends
    // that. One model at a time. The next changed_assets names the models this changed; false when it changed none.
    bool preview_level(u64 model, std::optional<u32> level);

    const std::vector<Diagnostic>& refusals() const& noexcept { return refusals_; }
    std::vector<Diagnostic>        refusals() const&& { return refusals_; }

private:
    bool fetch_whole(Symbol64 asset, render::MeshBlobs& out);
    void remember(ResourceId id, std::vector<u64>& models);

    const model::Document*       document_;
    render::MeshProvider*        fallback_;
    // The key each ModelEdit or Mesh served when last seen, so an edit that removes or renames one still names it.
    std::unordered_map<u32, u64> served_;
    std::optional<std::pair<u64, u32>> previewed_;
    std::vector<u64>             preview_changed_;
    std::vector<Diagnostic>      refusals_;
};

// Must-fail lever for model_provider_tests (I): changed_assets names ModelEdits only, so an import cut in place
// keeps drawing its old geometry.
void set_model_provider_ignores_meshes(bool) noexcept;

// A Document texture, written by the same codec the texture stage exports with. Nothing streams.
// A transient body (a tint previewed while it is dragged) is served ahead of the Document's own.
class DocumentTextureProvider final : public render::TextureProvider {
public:
    DocumentTextureProvider(const model::Document* document, render::TextureProvider* fallback)
        : document_(document), fallback_(fallback) {}
    bool fetch(Symbol64 asset, render::TextureBlobs& out) override;
    bool fetch_packfile(Symbol64 asset, std::vector<u8>& out) override;
    std::unique_ptr<render::TextureProvider> packfile_reader() const override;

    void set_transient(Symbol64 asset, model::TextureBody body);
    void clear_transient(Symbol64 asset);
    // The keys whose transient body was set or cleared since the last call.
    std::vector<u64> take_transient_changes();

private:
    const model::Document*                       document_;
    render::TextureProvider*                     fallback_;
    std::unordered_map<u64, model::TextureBody>  transient_;
    std::vector<u64>                             transient_changed_;
};

// A Document material: a MaterialBody written by the material stage's codec, or a MaterialEdit lowered over
// the stock bytes `fallback` serves for its base. A refused lowering serves nothing, so the batch draws the
// missing flag, and is kept in refusals().
class DocumentMaterialProvider final : public render::MaterialProvider {
public:
    // `stock` reads the game's model files, so a converted material authors with the row its stock models draw.
    DocumentMaterialProvider(const model::Document* document, render::MaterialProvider* fallback,
                             DocumentTextureProvider* textures = nullptr, codecs::StockFileRead stock = {});
    bool fetch(Symbol64 asset, std::vector<u8>& out) override;
    render::ChangedAssets changed_assets(std::span<const ResourceId> resources, bool all) override;

    const std::vector<Diagnostic>& refusals() const& noexcept { return refusals_; }
    std::vector<Diagnostic>        refusals() const&& { return refusals_; }

private:
    struct Served {
        model::ResourceKind kind{};
        u64                 name{};
    };
    void remember(ResourceId id, std::vector<u64>& materials, std::vector<u64>& textures);

    const model::Document*                document_;
    render::MaterialProvider*             fallback_;
    DocumentTextureProvider*              textures_;
    codecs::StockFileRead                 stock_;
    // What each Document resource served when last seen, so an edit that removes or renames one still
    // names the key it used to serve.
    std::unordered_map<u32, Served>       served_;
    std::vector<Diagnostic>               refusals_;
};

// A stock texture decoded whole for tinting, its streamed levels read through `textures`' packfiles.
Result<importers::DecodedChain> decode_stock_texture(render::TextureProvider& textures, Symbol64 asset);

// The cheap stand-in shown while a tint is dragged: BGRA8 (sRGB when the base is), every mip, no block
// encode. The committed tint is the base format's encode (tint_texture), stored as a TextureBody.
Result<model::TextureBody> transient_tint(const importers::DecodedChain& base, Rgb tint_linear, model::TintMode mode,
                                          const model::HueShift& hue = {});

}  // namespace echo::ui
