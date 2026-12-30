#include <ui/document_providers.hpp>
#include <echo/foundation/id_name.hpp>

#include <algorithm>
#include <cstdio>
#include <string>
#include <utility>
#include <variant>

#include <echo/bakes/bake_inputs.hpp>
#include <echo/codecs/material_author.hpp>
#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/mesh_surgery.hpp>
#include <echo/codecs/texture_author.hpp>
#include <echo/codecs/texture_resource.hpp>
#include <echo/persistence/blob_ref.hpp>

namespace echo::ui {

namespace {

const model::Resource* document_resource(const model::Document* document, Symbol64 asset, model::ResourceKind kind) {
    if (document == nullptr) return nullptr;
    for (const model::Resource& resource : document->resources) {
        if (resource.kind == kind && static_cast<u64>(resource.name) == static_cast<u64>(asset)) return &resource;
    }
    return nullptr;
}

bool serves_material(model::ResourceKind kind) {
    return kind == model::ResourceKind::Material || kind == model::ResourceKind::MaterialEdit;
}

bool binds_texture(const model::Resource& material, ResourceId texture) {
    const auto bound = [texture](const model::TextureBinding& b) { return b.texture == texture; };
    if (const auto* body = std::get_if<model::MaterialBody>(&material.body)) return std::ranges::any_of(body->bindings, bound);
    if (const auto* edit = std::get_if<model::MaterialEditBody>(&material.body)) return std::ranges::any_of(edit->textures, bound);
    return false;
}

bool g_ignore_meshes = false;

// A ModelEdit, or a Mesh (an import, or an import's copy), which a Delete faces may change in place under its key.
bool serves_model(model::ResourceKind kind) {
    return kind == model::ResourceKind::ModelEdit || (kind == model::ResourceKind::Mesh && !g_ignore_meshes);
}

void sort_unique(std::vector<u64>& keys) {
    std::ranges::sort(keys);
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
}

}  // namespace

bool DocumentMeshProvider::fetch(Symbol64 asset, render::MeshBlobs& out) {
    if (document_ != nullptr) {
        for (const model::Resource& resource : document_->resources) {
            if (static_cast<u64>(resource.name) != static_cast<u64>(asset)) continue;
            const auto* body = std::get_if<model::MeshBody>(&resource.body);
            if (body == nullptr) break;
            // The material table as the mesh stage writes it: each named material once, in first-use order.
            std::vector<u64> material_names;
            const auto row_of = [&](ResourceId id) -> u32 {
                const model::Resource* material = model::find_resource(*document_, id);
                if (material == nullptr) return 0;
                const auto name = static_cast<u64>(material->name);
                const auto row = std::find(material_names.begin(), material_names.end(), name);
                const auto at = static_cast<u32>(row - material_names.begin());
                if (row == material_names.end()) material_names.push_back(name);
                return at;
            };
            std::vector<u32> submesh_material;
            for (const model::MeshSubmesh& sm : body->submeshes) submesh_material.push_back(row_of(sm.material));
            std::vector<std::vector<u32>>    level_materials;
            std::vector<codecs::LodBandBody> levels;
            level_materials.reserve(body->lod_tiers.size());
            for (const model::MeshLodBand& band : body->lod_tiers) {
                const model::Resource* held = model::find_resource(*document_, band.mesh);
                const auto*            level = held != nullptr ? std::get_if<model::MeshBody>(&held->body) : nullptr;
                if (level == nullptr) return false;
                std::vector<u32>& rows = level_materials.emplace_back();
                for (std::size_t s = 0; s < level->submeshes.size(); ++s) {
                    const u32 follows = s < band.near_submesh.size() ? band.near_submesh[s] : model::kBandOwnMaterial;
                    rows.push_back(follows < submesh_material.size() ? submesh_material[follows] : row_of(level->submeshes[s].material));
                }
                levels.push_back({level, rows});
            }
            Result<codecs::MeshImage> image = codecs::mesh_image_from_body(*body, material_names, submesh_material, nullptr, levels);
            if (!image.has_value()) return false;
            Result<codecs::MeshBlobPair> blobs = codecs::author_mesh_resource(image.value());
            if (!blobs.has_value()) return false;
            out.header = std::move(blobs.value().header);
            out.gpu = std::move(blobs.value().gpu);
            return true;
        }
    }
    return fallback_ != nullptr && fallback_->fetch(asset, out);
}

DocumentModelProvider::DocumentModelProvider(const model::Document* document, render::MeshProvider* fallback)
    : document_(document), fallback_(fallback) {
    if (document_ == nullptr) return;
    for (const model::Resource& resource : document_->resources) {
        if (serves_model(resource.kind)) served_[static_cast<u32>(resource.id)] = static_cast<u64>(resource.name);
    }
}

bool DocumentModelProvider::fetch(Symbol64 asset, render::MeshBlobs& out) {
    if (!fetch_whole(asset, out)) return false;
    if (previewed_ && previewed_->first == static_cast<u64>(asset)) codecs::show_one_level(out.header, previewed_->second);
    return true;
}

bool DocumentModelProvider::preview_level(u64 model, std::optional<u32> level) {
    const std::optional<std::pair<u64, u32>> next = level ? std::optional(std::pair{model, *level}) : std::nullopt;
    if (next == previewed_) return false;
    if (previewed_) preview_changed_.push_back(previewed_->first);
    if (next) preview_changed_.push_back(next->first);
    previewed_ = next;
    return true;
}

bool DocumentModelProvider::fetch_whole(Symbol64 asset, render::MeshBlobs& out) {
    const model::Resource* resource = document_resource(document_, asset, model::ResourceKind::ModelEdit);
    const auto* edit = resource != nullptr ? std::get_if<model::ModelEditBody>(&resource->body) : nullptr;
    if (edit == nullptr) return fallback_ != nullptr && fallback_->fetch(asset, out);
    const std::string where = foundation::id_name(static_cast<u64>(asset), foundation::IdKind::Model);
    render::MeshBlobs root;
    if (fallback_ == nullptr || !fallback_->fetch(edit->base, root)) {
        refusals_.push_back({Severity::Blocking, "MODEL.ROOT.MISSING",
                             "Model '" + where + "': the model it was derived from is not in the level or its parent.", where, {}, static_cast<u64>(asset), foundation::IdKind::Model});
        return false;
    }
    std::vector<u8> root_bytes = root.header;
    root_bytes.insert(root_bytes.end(), root.gpu.begin(), root.gpu.end());
    const Result<model::Sha256> sha = persist::sha256(root_bytes);
    if (!sha.has_value() || sha.value() != edit->base_sha) {
        refusals_.push_back({Severity::Blocking, "MODEL.STALE_BASE",
                             "Model '" + where + "': the model it was derived from has changed since the edit was made.", where, {}, static_cast<u64>(asset), foundation::IdKind::Model});
        return false;
    }
    Result<codecs::DerivedModel> derived = codecs::derive_model(*edit, root.header, root.gpu, static_cast<u64>(asset));
    if (!derived.has_value()) {
        for (const Diagnostic& d : derived.diagnostics()) refusals_.push_back(d);
        return false;
    }
    out.header = std::move(derived.value().bytes.header);
    out.gpu = std::move(derived.value().bytes.gpu);
    out.scene.clear();
    out.root_model = static_cast<u64>(edit->base);
    return true;
}

void DocumentModelProvider::remember(ResourceId id, std::vector<u64>& models) {
    const u32 key = static_cast<u32>(id);
    if (const auto was = served_.find(key); was != served_.end()) {
        models.push_back(was->second);
        served_.erase(was);
    }
    const model::Resource* now = model::find_resource(*document_, id);
    if (now == nullptr || !serves_model(now->kind)) return;
    served_[key] = static_cast<u64>(now->name);
    models.push_back(static_cast<u64>(now->name));
}

std::vector<u64> DocumentModelProvider::changed_assets(std::span<const ResourceId> resources, bool all) {
    std::vector<u64> changed = std::exchange(preview_changed_, {});
    if (document_ == nullptr) return changed;
    if (all) {
        std::vector<ResourceId> every;
        for (const auto& [id, name] : served_) every.push_back(static_cast<ResourceId>(id));
        for (const model::Resource& resource : document_->resources) every.push_back(resource.id);
        for (const ResourceId id : every) remember(id, changed);
    } else {
        for (const ResourceId id : resources) remember(id, changed);
    }
    sort_unique(changed);
    return changed;
}

void set_model_provider_ignores_meshes(bool on) noexcept { g_ignore_meshes = on; }

bool DocumentTextureProvider::fetch(Symbol64 asset, render::TextureBlobs& out) {
    const model::TextureBody* body = nullptr;
    if (const auto transient = transient_.find(static_cast<u64>(asset)); transient != transient_.end()) {
        body = &transient->second;
    } else if (const model::Resource* resource = document_resource(document_, asset, model::ResourceKind::Texture)) {
        body = std::get_if<model::TextureBody>(&resource->body);
    }
    if (body == nullptr) return fallback_ != nullptr && fallback_->fetch(asset, out);
    Result<codecs::TextureResource> image = codecs::texture_resource_from_body(*body);
    std::string error;
    return image.has_value() && codecs::author_texture(image.value(), out.resource, out.sidecar, error);
}

bool DocumentTextureProvider::fetch_packfile(Symbol64 asset, std::vector<u8>& out) {
    return fallback_ != nullptr && fallback_->fetch_packfile(asset, out);
}

std::unique_ptr<render::TextureProvider> DocumentTextureProvider::packfile_reader() const {
    return fallback_ != nullptr ? fallback_->packfile_reader() : nullptr;
}

void DocumentTextureProvider::set_transient(Symbol64 asset, model::TextureBody body) {
    transient_[static_cast<u64>(asset)] = std::move(body);
    transient_changed_.push_back(static_cast<u64>(asset));
}

void DocumentTextureProvider::clear_transient(Symbol64 asset) {
    if (transient_.erase(static_cast<u64>(asset)) != 0) transient_changed_.push_back(static_cast<u64>(asset));
}

std::vector<u64> DocumentTextureProvider::take_transient_changes() {
    std::vector<u64> changed;
    changed.swap(transient_changed_);
    return changed;
}

DocumentMaterialProvider::DocumentMaterialProvider(const model::Document* document, render::MaterialProvider* fallback,
                                                   DocumentTextureProvider* textures, codecs::StockFileRead stock)
    : document_(document), fallback_(fallback), textures_(textures), stock_(std::move(stock)) {
    if (document_ == nullptr) return;
    for (const model::Resource& resource : document_->resources) {
        served_[static_cast<u32>(resource.id)] = {resource.kind, static_cast<u64>(resource.name)};
    }
}

bool DocumentMaterialProvider::fetch(Symbol64 asset, std::vector<u8>& out) {
    if (const model::Resource* resource = document_resource(document_, asset, model::ResourceKind::Material)) {
        const auto* body = std::get_if<model::MaterialBody>(&resource->body);
        if (body == nullptr) return false;
        std::vector<std::pair<u64, u64>> bindings;
        for (const model::TextureBinding& b : body->bindings) {
            const model::Resource* texture = model::find_resource(*document_, b.texture);
            if (texture != nullptr) bindings.emplace_back(static_cast<u64>(b.input_name), static_cast<u64>(texture->name));
        }
        for (const auto& [input, texture] : body->stock_textures) bindings.emplace_back(static_cast<u64>(input), static_cast<u64>(texture));
        out = codecs::author_material(*body, bindings, codecs::document_material_family(*document_, resource->id, stock_ ? &stock_ : nullptr));
        return true;
    }
    const model::Resource* resource = document_resource(document_, asset, model::ResourceKind::MaterialEdit);
    const auto* edit = resource != nullptr ? std::get_if<model::MaterialEditBody>(&resource->body) : nullptr;
    if (edit == nullptr) return fallback_ != nullptr && fallback_->fetch(asset, out);
    std::vector<u8> stock;
    if (fallback_ == nullptr || !fallback_->fetch(edit->base, stock)) return false;
    Result<std::vector<u8>> lowered = bakes::lower_document_material_edit(*document_, *edit, stock);
    if (!lowered.has_value()) {
        for (const Diagnostic& d : lowered.diagnostics()) refusals_.push_back(d);
        return false;
    }
    out = std::move(lowered.value());
    return true;
}

void DocumentMaterialProvider::remember(ResourceId id, std::vector<u64>& materials, std::vector<u64>& textures) {
    const auto note = [&](const Served& s) {
        if (serves_material(s.kind)) materials.push_back(s.name);
        if (s.kind == model::ResourceKind::Texture) textures.push_back(s.name);
    };
    const u32 key = static_cast<u32>(id);
    if (const auto was = served_.find(key); was != served_.end()) {
        note(was->second);
        served_.erase(was);
    }
    const model::Resource* now = model::find_resource(*document_, id);
    if (now == nullptr) return;
    served_[key] = {now->kind, static_cast<u64>(now->name)};
    note(served_[key]);
    // A material lowers its textures by name, so its bytes follow a bound texture's renaming.
    if (now->kind != model::ResourceKind::Texture) return;
    for (const model::Resource& material : document_->resources) {
        if (serves_material(material.kind) && binds_texture(material, id)) materials.push_back(static_cast<u64>(material.name));
    }
}

render::ChangedAssets DocumentMaterialProvider::changed_assets(std::span<const ResourceId> resources, bool all) {
    render::ChangedAssets changed;
    if (document_ != nullptr) {
        if (all) {
            std::vector<ResourceId> every;
            for (const auto& [id, served] : served_) every.push_back(static_cast<ResourceId>(id));
            for (const model::Resource& resource : document_->resources) every.push_back(resource.id);
            for (const ResourceId id : every) remember(id, changed.materials, changed.textures);
        } else {
            for (const ResourceId id : resources) remember(id, changed.materials, changed.textures);
        }
    }
    if (textures_ != nullptr) {
        for (const u64 texture : textures_->take_transient_changes()) changed.textures.push_back(texture);
    }
    sort_unique(changed.materials);
    sort_unique(changed.textures);
    return changed;
}

Result<importers::DecodedChain> decode_stock_texture(render::TextureProvider& textures, Symbol64 asset) {
    render::TextureBlobs blobs;
    if (!textures.fetch(asset, blobs)) {
        return Result<importers::DecodedChain>(std::vector<Diagnostic>{
            {Severity::Blocking, "TEX.DECODE.MISSING", "The texture is not in the project, the level or its parent.",
             "decode_stock_texture", {}}});
    }
    const importers::PackfileFetch fetch = [&textures](u64 packfile, u32, std::vector<u8>& out) {
        return textures.fetch_packfile(Symbol64{packfile}, out);
    };
    return importers::decode_texture(blobs.resource, blobs.sidecar, fetch);
}

Result<model::TextureBody> transient_tint(const importers::DecodedChain& base, Rgb tint_linear, model::TintMode mode,
                                          const model::HueShift& hue) {
    constexpr u32 kBgra8 = 87, kBgra8Srgb = 91;
    const u32 format = codecs::dxgi_format_is_srgb(base.dxgi_format) ? kBgra8Srgb : kBgra8;
    return importers::tint_texture(base, format, tint_linear, mode, hue);
}

}  // namespace echo::ui
