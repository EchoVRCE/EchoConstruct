#include <echo/assembler/bake_stage.hpp>

#include <echo/assembler/package.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/irradiance_volumes.hpp>
#include <echo/codecs/scene_emit.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/lightmap_resource.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/probe_resource.hpp>
#include <echo/codecs/texture_author.hpp>
#include <echo/codecs/texture_resource.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <cstdio>
#include <span>
#include <string>
#include <vector>

namespace echo {
namespace {

using bakes::ArtifactFile;
using bakes::ArtifactRole;

ResourceTypeHash type_named(std::string_view name) {
    return static_cast<ResourceTypeHash>(static_cast<u64>(rad_hash(name)));
}

const ResourceTypeHash kLightMapType = type_named("CGLightMapResourceWin10");
const ResourceTypeHash kTextureType = type_named("cgtextureresourceWin10");
const ResourceTypeHash kTextureGpuType = type_named("cgtextureresourceWin10gpu");
constexpr ResourceTypeHash kProbeSidecarType{0x5004F0B9F6645271ull};
const ResourceTypeHash kProbeResourceType = type_named("CGReflectionProbeResourceWin10");

bool is_texture(ArtifactRole role) {
    return role != ArtifactRole::LightMapResource && role != ArtifactRole::ProbeSidecar && role != ArtifactRole::ProbeResource;
}

ResourceTypeHash expected_type(const ArtifactFile& f) {
    switch (f.role) {
    case ArtifactRole::LightMapResource: return kLightMapType;
    case ArtifactRole::ProbeSidecar: return kProbeSidecarType;
    case ArtifactRole::ProbeResource: return kProbeResourceType;
    default: return f.type == kTextureGpuType ? kTextureGpuType : kTextureType;
    }
}

std::string file_label(const ArtifactFile& f) {
    char text[64];
    std::snprintf(text, sizeof text, "%s 0x%016llX", f.type_name.c_str(), static_cast<unsigned long long>(f.name));
    return text;
}

Diagnostic refusal(std::string_view part, const ArtifactFile& f, std::string why) {
    return {Severity::Blocking, "BAKE.ARTIFACT",
            "The baked " + std::string(part) + " file " + file_label(f) + " cannot be written: " + why
                + ". Bake Lighting again.",
            std::string(part), {}};
}

class FileWriter {
public:
    FileWriter(AssembleCtx& ctx, std::string_view part) : ctx_(ctx), part_(part) {}

    // Every file is decoded and written again through its codec, so what reaches the package is
    // authored here, and a damaged cache entry is refused rather than shipped.
    void write(std::span<const ArtifactFile> files) {
        for (const ArtifactFile& f : files) {
            if (f.type != expected_type(f)) {
                ctx_.report(refusal(part_, f, "its type does not match its role"));
                continue;
            }
            if (f.role == ArtifactRole::LightMapResource) {
                write_light_map(f);
            } else if (f.role == ArtifactRole::ProbeSidecar) {
                write_sidecar(f);
            } else if (f.role == ArtifactRole::ProbeResource) {
                write_probe_tables(f);
            } else if (f.type == kTextureType) {
                const auto gpu = std::find_if(files.begin(), files.end(), [&](const ArtifactFile& g) {
                    return g.type == kTextureGpuType && g.name == f.name && is_texture(g.role);
                });
                if (gpu == files.end()) {
                    ctx_.report(refusal(part_, f, "its pixel file is missing"));
                    continue;
                }
                write_texture(f, *gpu);
            } else if (std::none_of(files.begin(), files.end(), [&](const ArtifactFile& r) {
                           return r.type == kTextureType && r.name == f.name && is_texture(r.role);
                       })) {
                ctx_.report(refusal(part_, f, "it has pixels but no texture header"));
            }
        }
    }

private:
    ResourceNameHash add_named(const ArtifactFile& f) const { return ResourceNameHash{static_cast<u64>(f.name)}; }

    void name_slot(const ArtifactFile& f) {
        if (add_named(f) == kSelfNamed) ctx_.pkg().write_identity(f.type, kSelfNamed, kIdentityNameSlot, ctx_.doc().identity.self);
    }

    void write_light_map(const ArtifactFile& f) {
        Result<codecs::LightMapResource> read = codecs::read_light_map_resource(f.bytes);
        if (!read.has_value()) {
            ctx_.report(refusal(part_, f, "it does not decode as a light map"));
            return;
        }
        std::vector<u8> bytes = codecs::encode_light_map_resource(read.value());
        ctx_.pkg().add(f.type, add_named(f), codecs::kNoSpec, bytes);
        name_slot(f);
    }

    void write_sidecar(const ArtifactFile& f) {
        Result<std::vector<codecs::ProbeCubeBlocks>> cubes = codecs::decode_probe_sidecar(f.bytes);
        if (!cubes.has_value()) {
            ctx_.report(refusal(part_, f, "it is not a whole set of reflection cubes"));
            return;
        }
        Result<std::vector<u8>> bytes = codecs::encode_probe_sidecar(cubes.value());
        for (const Diagnostic& d : bytes.diagnostics()) ctx_.report(d);
        if (!bytes.has_value()) return;
        ctx_.pkg().add(f.type, add_named(f), codecs::kNoSpec, bytes.value());
        name_slot(f);
    }

    void write_probe_tables(const ArtifactFile& f) {
        Result<codecs::ReflectionProbeResource> tables = codecs::decode_probe_resource(f.bytes);
        if (!tables.ok()) {
            ctx_.report(refusal(part_, f, "it does not decode as reflection-probe tables"));
            return;
        }
        Result<std::vector<u8>> bytes = codecs::encode_probe_resource(tables.value());
        for (const Diagnostic& d : bytes.diagnostics()) ctx_.report(d);
        if (!bytes.ok()) return;
        ctx_.pkg().add(f.type, add_named(f), codecs::kNoSpec, bytes.value());
        name_slot(f);
    }

    void write_texture(const ArtifactFile& resource, const ArtifactFile& gpu) {
        codecs::TextureReader reader;
        std::string error;
        if (!reader.decode(resource.bytes, gpu.bytes, error)) {
            ctx_.report(refusal(part_, resource, "it does not decode as a texture (" + error + ")"));
            return;
        }
        const codecs::TextureResource& d = reader.resource();
        if (d.payload.size() < codecs::TextureDdsHeader::kBytes || (!d.is_array && !d.is_volume)) {
            ctx_.report(refusal(part_, resource, "a lightmap texture must be a texture array or a volume"));
            return;
        }
        const std::span<const u8> surfaces = std::span<const u8>(d.payload).subspan(codecs::TextureDdsHeader::kBytes);
        Result<codecs::TextureResource> built =
            d.is_volume ? codecs::texture_volume_resource(d.dxgi_format, d.full_width, d.full_height, d.dds.depth, surfaces)
                        : codecs::texture_array_resource(d.dxgi_format, d.full_width, d.full_height, d.array_size,
                                                         d.total_mips, surfaces);
        for (const Diagnostic& diag : built.diagnostics()) ctx_.report(diag);
        if (!built.has_value()) return;
        std::vector<u8> resource_bytes;
        std::vector<u8> gpu_bytes;
        if (!codecs::author_texture(built.value(), resource_bytes, gpu_bytes, error)) {
            ctx_.report(refusal(part_, resource, "the texture writer refused it (" + error + ")"));
            return;
        }
        const SpecId layout = codecs::spec_id_of_name("SR-FMT-CGTEXTURERESOURCEWIN10").value_or(codecs::kNoSpec);
        ctx_.pkg().add(kTextureType, add_named(resource), layout, resource_bytes);
        ctx_.pkg().add(kTextureGpuType, add_named(resource), layout, gpu_bytes);
    }

    AssembleCtx& ctx_;
    std::string_view part_;
};

class EmitBake final : public AssemblerStage {
public:
    explicit EmitBake(BakeStageInput in) : in_(std::move(in)) {}
    std::string_view name() const override { return "EmitBake"; }
    std::span<const ResourceTypeHash> emits() const override { return emits_; }
    bool writes_identity() const override { return true; }

    void emit(AssembleCtx& ctx) const override {
        const Status policy = bake_stage_policy(in_);
        for (const Diagnostic& d : policy.diagnostics()) ctx.report(d);
        if (!policy.ok()) return;
        if (in_.bake.lighting) FileWriter(ctx, "lighting").write(in_.bake.lighting->files);
        if (in_.bake.probes) FileWriter(ctx, "reflections").write(in_.bake.probes->files);
        if (in_.sky_volumes) FileWriter(ctx, "lighting").write(in_.sky_volumes->files);
    }

private:
    BakeStageInput in_;
    ResourceTypeHash emits_[5] = {kLightMapType, kTextureType, kTextureGpuType, kProbeSidecarType, kProbeResourceType};
};

}  // namespace

Status bake_stage_policy(const BakeStageInput& in) {
    Status status;
    if (in.require_fresh_lighting && !in.stock.lightmap_is_stock
        && (!in.bake.lighting || in.bake.lighting->key != in.keys.lighting)) {
        status.add({Severity::Blocking, "BAKE.STALE",
                    "The level's lighting was not baked for this layout. Bake Lighting, then export again.",
                    "lighting", {}});
    }
    const bool lighting_fresh_or_stock = in.require_fresh_lighting || in.stock.lightmap_is_stock;
    if (in.require_fresh_probes && lighting_fresh_or_stock && !in.stock.probes_are_stock
        && (!in.bake.probes || in.bake.probes->key != in.keys.probes)) {
        status.add({Severity::Blocking, "BAKE.STALE",
                    "The level's reflections were not baked for this layout and look. Bake Lighting, then export "
                    "again.",
                    "reflections", {}});
    }
    return status;
}

std::unique_ptr<AssemblerStage> make_bake_stage(BakeStageInput in) { return std::make_unique<EmitBake>(std::move(in)); }

std::vector<ResourceTypeHash> bake_replaced_level_files(const BakeStageInput& in) {
    std::vector<ResourceTypeHash> types;
    const auto self_named = [&](std::span<const ArtifactFile> files) {
        for (const ArtifactFile& f : files) {
            if (static_cast<u64>(f.name) == static_cast<u64>(kSelfNamed)) types.push_back(f.type);
        }
    };
    if (in.bake.lighting) {
        self_named(in.bake.lighting->files);
        types.push_back(codecs::lightmap_uv_emitter().type);   // placement writes the ChartPlan's pool
    }
    if (in.bake.probes) self_named(in.bake.probes->files);
    std::sort(types.begin(), types.end());
    types.erase(std::unique(types.begin(), types.end()), types.end());
    return types;
}

Result<std::vector<std::pair<u64, u64>>> stale_baked_files(const model::Document& doc, std::span<const model::CarriedBlob> carried,
                                                           const BakeStageInput& in) {
    using Keys = std::vector<std::pair<u64, u64>>;
    const auto texture = [](const model::CarriedFile& f) { return f.type == kTextureType || f.type == kTextureGpuType; };
    if (std::none_of(carried.begin(), carried.end(), [&](const model::CarriedBlob& b) { return b.file->name != 0 && texture(*b.file); })) {
        return Keys{};
    }
    const auto unreadable = [](const std::string& what) {
        return Result<Keys>(std::vector{Diagnostic{Severity::Blocking, "BAKE.STALE.UNREAD",
                                                   "the map's " + what
                                                       + " does not decode, so the editor cannot tell which of its earlier baked "
                                                         "textures this bake replaces",
                                                   what, {}}});
    };

    // The texture names the map's own volumes and lightmap held before this bake replaced them.
    std::vector<u64> superseded;
    if ((in.bake.lighting && !in.bake.lighting->irradiance_block.empty()) || in.sky_volumes) {
        const Result<std::vector<u8>> scene_bytes = codecs::emit_scene(doc);
        if (!scene_bytes.has_value()) return unreadable("scene");
        const Result<codecs::SceneResource> scene = codecs::decode_scene_resource(scene_bytes.value());
        if (!scene.has_value()) return unreadable("scene");
        if (!scene.value().irradiance_volumes.empty()) {
            const Result<codecs::IrradianceVolumesData> v = codecs::decode_irradiance_volumes(scene.value().irradiance_volumes);
            if (!v.has_value()) return unreadable("irradiance volumes");
            for (const std::vector<u64>* table : {&v.value().texturenames, &v.value().diffusetexturenames,
                                                  &v.value().dirshadowvolumenames, &v.value().lightshadowvolumenames}) {
                superseded.insert(superseded.end(), table->begin(), table->end());
            }
        }
    }
    const std::vector<ResourceTypeHash> replaced = bake_replaced_level_files(in);
    if (std::binary_search(replaced.begin(), replaced.end(), kLightMapType)) {
        for (const model::CarriedBlob& blob : carried) {
            if (blob.file->name != 0 || blob.file->type != kLightMapType) continue;
            const Result<codecs::LightMapResource> map = codecs::read_light_map_resource(blob.bytes);
            if (!map.has_value()) return unreadable(blob.file->type_name);
            for (const auto& page : map.value().pages) {
                for (u64 name : page) {
                    if (name != codecs::kLightMapNoTexture) superseded.push_back(name);
                }
            }
        }
    }
    std::sort(superseded.begin(), superseded.end());

    Keys written;
    for (const bakes::LightingArtifacts* part : {in.bake.lighting.get(), in.sky_volumes.get()}) {
        if (part == nullptr) continue;
        for (const ArtifactFile& f : part->files) written.emplace_back(static_cast<u64>(f.type), static_cast<u64>(f.name));
    }
    std::sort(written.begin(), written.end());

    Keys stale;
    for (const model::CarriedBlob& blob : carried) {
        const model::CarriedFile& file = *blob.file;
        if (file.name == 0 || !texture(file) || !std::binary_search(superseded.begin(), superseded.end(), file.name)) continue;
        const std::pair<u64, u64> key{static_cast<u64>(file.type), file.name};
        if (!std::binary_search(written.begin(), written.end(), key)) stale.push_back(key);
    }
    std::sort(stale.begin(), stale.end());
    return stale;
}

BakeLoadListRows bake_load_list_rows(const BakeStageInput& in) {
    BakeLoadListRows rows;
    for (const bakes::LightingArtifacts* part : {in.bake.lighting.get(), in.sky_volumes.get()}) {
        if (part == nullptr) continue;
        for (const bakes::ResourceRef& r : part->load_list_add) rows.add.emplace_back(static_cast<u64>(r.type), static_cast<u64>(r.name));
        for (const bakes::ResourceRef& r : part->load_list_drop) rows.drop.emplace_back(static_cast<u64>(r.type), static_cast<u64>(r.name));
    }
    return rows;
}

}  // namespace echo
