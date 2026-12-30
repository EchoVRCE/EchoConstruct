#include <ui/state_lighting.hpp>

#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <echo/assembler/bake_stage.hpp>
#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <ui/mesh_source.hpp>
#include <ui/session.hpp>

namespace echo::ui {
namespace {

bool g_blank_borrows_stock_lighting = false;
bool g_stock_probe_table_mutant = false;

const bakes::ArtifactFile* file_of(const std::vector<bakes::ArtifactFile>& files, bakes::ArtifactRole role) {
    for (const bakes::ArtifactFile& f : files) {
        if (f.role == role) return &f;
    }
    return nullptr;
}

// The tables the export ships for `doc` with this bake, from the export's own planner. Without the export's
// probe set the rows keep the Document's probe words, which is what the viewport's probes read. A Blocking
// issue is the export's to raise: a stale bake still shows the rows that bind.
bool plan_tables(const model::Document& doc, const bakes::LightingArtifacts& lighting, const std::vector<u8>& doc_table,
                 std::vector<u8>& table, std::vector<u8>& pool, std::string& refusal) {
    const auto refuse_with = [&](std::span<const Diagnostic> issues, const char* fallback) {
        refusal.clear();
        for (const Diagnostic& d : issues) {
            if (d.severity != Severity::Blocking) continue;
            if (!refusal.empty()) refusal += "; ";
            refusal += d.message;
        }
        if (refusal.empty()) refusal = fallback;
        return false;
    };
    Result<codecs::StaticInstanceResource> decoded = codecs::decode_static_instance_resource(doc_table);
    if (!decoded.ok()) return refuse_with(decoded.diagnostics(), "the Document's static-instance table did not decode");
    std::vector<Diagnostic> issues;
    const std::optional<StaticInstanceTables> planned =
        plan_static_instance_tables(doc, std::move(decoded.value()), &lighting, nullptr, issues);
    if (!planned || !planned->pool) return refuse_with(issues, "the export could not plan the static-instance table");
    Result<std::vector<u8>> encoded = codecs::encode_static_instance_resource(planned->file);
    if (!encoded.has_value()) return refuse_with(encoded.diagnostics(), "the planned static-instance table did not encode");
    table = std::move(encoded.value());
    pool.resize(planned->pool->size() * codecs::kLightmapUvBytes);
    if (!pool.empty()) std::memcpy(pool.data(), planned->pool->data(), pool.size());
    return true;
}

class StateLightmapProvider final : public render::LightmapProvider {
public:
    StateLightmapProvider(std::shared_ptr<const bakes::LightingArtifacts> lighting,
                          std::shared_ptr<const bakes::ProbeArtifacts> probes, std::filesystem::path corpus, std::string level,
                          bool stock_lighting_fallback)
        : lighting_(std::move(lighting)), probes_(std::move(probes)), stock_(std::move(corpus), std::move(level)),
          stock_lighting_fallback_(stock_lighting_fallback) {}

    bool fetch_static_instances(std::vector<u8>& out) override { return stock_.fetch_static_instances(out); }
    bool fetch_light_uv_pool(std::vector<u8>& out) override { return stock_.fetch_light_uv_pool(out); }
    // The baked tables ship with the baked cubes: a fitted set (other probes, other count) drawn through the
    // stock tables would refuse the sidecar's size, and the preview would lose every reflection.
    bool fetch_probe_resource(std::vector<u8>& out) override {
        const bakes::ArtifactFile* baked = probes_ && !g_stock_probe_table_mutant
                                               ? file_of(probes_->files, bakes::ArtifactRole::ProbeResource)
                                               : nullptr;
        if (baked == nullptr) return stock_.fetch_probe_resource(out);
        out = baked->bytes;
        return true;
    }
    bool fetch_decals(std::vector<u8>& out) override { return stock_.fetch_decals(out); }

    bool fetch_light_maps(std::vector<u8>& out) override {
        const bakes::ArtifactFile* baked = lighting_ ? file_of(lighting_->files, bakes::ArtifactRole::LightMapResource) : nullptr;
        if (baked == nullptr) return stock_lighting_fallback_ && stock_.fetch_light_maps(out);
        out = baked->bytes;
        return true;
    }

    bool fetch_texture(Symbol64 asset, render::TextureBlobs& out) override {
        if (lighting_) {
            const bakes::ArtifactFile* resource = nullptr;
            const bakes::ArtifactFile* gpu = nullptr;
            for (const bakes::ArtifactFile& f : lighting_->files) {
                if (f.name != asset) continue;
                if (f.type_name == "cgtextureresourceWin10") resource = &f;
                if (f.type_name == "cgtextureresourceWin10gpu") gpu = &f;
            }
            if (resource != nullptr && gpu != nullptr) {
                out.resource = resource->bytes;
                out.sidecar = gpu->bytes;
                return true;
            }
        }
        return stock_.fetch_texture(asset, out);
    }

    // The irradiance volumes the bake wrote replace the scene's own, as placement_stage splices them.
    bool fetch_scene(std::vector<u8>& out) override {
        if (!stock_.fetch_scene(out)) return false;
        if (!lighting_ || lighting_->irradiance_block.empty()) return stock_lighting_fallback_;
        Result<std::vector<u8>> spliced = codecs::splice_irradiance_volumes(out, lighting_->irradiance_block);
        if (!spliced.has_value()) return false;
        out = std::move(spliced.value());
        return true;
    }
    // A bake writes this level's volumes only: what the sub-levels light, they still light.
    void fetch_companion_scenes(std::vector<std::vector<u8>>& out) override { stock_.fetch_companion_scenes(out); }

    // With a bake bound this never answers "not bound": tables that cannot be made come back empty, so
    // the viewport refuses them instead of drawing the baked pages through the stock rows.
    bool fetch_bound_tables(const model::Document& doc, std::vector<u8>& table, std::vector<u8>& pool) override {
        if (!lighting_) return false;
        std::vector<u8> doc_table;
        std::vector<u8> doc_pool;
        const bool have = render::document_lightmap_tables(doc, doc_table, doc_pool) || stock_.fetch_static_instances(doc_table);
        refusal_.clear();
        if (!have) refusal_ = "the level has no static-instance table";
        if (!have || !plan_tables(doc, *lighting_, doc_table, table, pool, refusal_)) {
            table.clear();
            pool.clear();
        }
        return true;
    }
    std::string bound_tables_refusal() const override { return refusal_; }

    bool fetch_probe_sidecar(std::vector<u8>& out) override {
        const bakes::ArtifactFile* baked = probes_ ? file_of(probes_->files, bakes::ArtifactRole::ProbeSidecar) : nullptr;
        if (baked == nullptr) return stock_.fetch_probe_sidecar(out);
        out = baked->bytes;
        return true;
    }

private:
    std::shared_ptr<const bakes::LightingArtifacts> lighting_;
    std::shared_ptr<const bakes::ProbeArtifacts>    probes_;
    CorpusLightmapProvider                          stock_;
    std::string                                     refusal_;
    bool                                            stock_lighting_fallback_;
};

}  // namespace

std::shared_ptr<render::LightmapProvider> state_lightmap_provider(
    std::shared_ptr<const bakes::LightingArtifacts> lighting, std::shared_ptr<const bakes::ProbeArtifacts> probes,
    std::filesystem::path corpus, std::string level, bool stock_lighting_fallback) {
    return std::make_shared<StateLightmapProvider>(std::move(lighting), std::move(probes), std::move(corpus), std::move(level),
                                                   stock_lighting_fallback);
}

void set_blank_borrows_stock_lighting(bool borrow) { g_blank_borrows_stock_lighting = borrow; }
void set_stock_probe_table_mutant(bool on) { g_stock_probe_table_mutant = on; }

render::LightmapScene build_bound_lightmaps(const EditorSession& session, const bakes::BakeState& bound,
                                           const render::SceneData& scene, const render::MeshScene& mesh) {
    return build_bound_lightmaps(session.corpus(), session.settings().level_name, session.document(), bound, scene, mesh);
}

render::LightmapScene build_bound_lightmaps(const std::filesystem::path& corpus, const std::string& level,
                                           const model::Document& doc, const bakes::BakeState& bound,
                                           const render::SceneData& scene, const render::MeshScene& mesh) {
    const bool stock_lighting_fallback = g_blank_borrows_stock_lighting || !codecs::stock_world_removed(doc);
    if (!bound.lighting && !bound.probes && stock_lighting_fallback) return build_level_lightmaps(corpus, level, doc, scene, mesh);
    std::shared_ptr<render::LightmapProvider> provider =
        state_lightmap_provider(bound.lighting, bound.probes, corpus, level, stock_lighting_fallback);
    render::LightmapScene lightmaps = build_level_lightmaps(*provider, doc, scene, mesh);
    if (bound.lighting) lightmaps.baked_tables = std::move(provider);
    return lightmaps;
}

}  // namespace echo::ui
