// The mesh stage: every `ResourceKind::Mesh` in the Document becomes the pair of artifacts the
// engine loads. Without it an authored mesh reaches the Document and stops there, which is the one
// thing standing between a Blender-designed level and a package.
//
// ★★ IT BRANCHES ON CONTENT AND ON NOTHING ELSE. The stage reads `Document::resources`, emits one
//    pair per mesh, and has no idea whether the Document was imported from a stock archive, built
//    from primitives or read out of a .glb. There is no origin to branch on because the Document
//    carries none.
//
// ★ THE ARTIFACT IS NAMED AFTER ITSELF, NOT AFTER THE LEVEL, so `writes_identity()` is false and
//   this stage never touches a LevelToken. A mesh resource's name is its own authored
//   ResourceNameHash; the level-keyed naming problem (D-16) does not arise here.
//
// ★ THE ROSTER ROW EXISTS. `SR-FMT-CGINSTANCEDMODELRESOURCEWIN10` is in
//   src/spec-registry/layouts.cpp and resolves Locked, so the artifacts carry a real SpecId. The
//   `ASM.MESH.NO_SPEC` refusal below is kept because a build whose roster loses the row must fail
//   loudly rather than borrow another type's SpecId -- which would attribute mesh bytes to
//   whatever sits at that index. It is a reachable-but-not-reached path, and the oracle says so.

#include <echo/assembler/mesh_stage.hpp>

#include <echo/assembler/package.hpp>
#include <echo/bakes/bake_inputs.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/document-model/minted_name.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/codecs/material_author.hpp>
#include <echo/codecs/material_family.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/movable_rows.hpp>
#include <echo/codecs/mesh_surgery.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/texture_streaming.hpp>
#include <echo/codecs/vertex_colour_use.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <cmath>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

namespace echo {
namespace {

constexpr std::string_view kMeshType = "CGInstancedModelResourceWin10";
// ★ THE GPU SIDECAR'S BUCKET, AND IT IS DERIVED RATHER THAN WRITTEN DOWN. `mesh_resource.hpp`
//   records the bucket as the literal 0xE7A8AB5CEAEF49CB and states it is rad_hash(name + "gpu").
//   Deriving it here and letting the oracle assert the two agree turns a copied constant into a
//   checked one -- a wrong literal would put the vertex data in a bucket nothing reads.
constexpr std::string_view kMeshGpuType = "CGInstancedModelResourceWin10gpu";
// CGInstancedModel::Load loads this type under the model's own name, unconditionally; a model
// without one fails its per-asset init (step 6).
constexpr std::string_view kTextureStreamingType = "CGTextureStreamingResourceWin10";

struct MeshStreaming {
    codecs::TextureStreamingResource resource;
    bool no_uv_area = false;   // a textured submesh whose UVs cover no area took no_uv_area_scale
};

// The textures the mesh's materials bind, in first-bind order, each with the densest
// world/uv0 area ratio among the submeshes that sample it (max_world_per_uv_area).
MeshStreaming texture_streaming_for(const model::Document& doc, const model::MeshBody& body) {
    std::vector<float> xyz;
    xyz.reserve(body.positions.size() * 3);
    for (const Vec3& p : body.positions) xyz.insert(xyz.end(), {p.x, p.y, p.z});
    std::vector<float> uv;
    uv.reserve(body.uv0.size() * 2);
    for (const Vec2& t : body.uv0) uv.insert(uv.end(), {t.x, t.y});

    std::vector<u64> textures;
    std::vector<float> scales;
    bool no_uv_area = false;
    const std::span<const u32> indices(body.indices);
    for (const model::MeshSubmesh& sm : body.submeshes) {
        const model::Resource* material = model::find_resource(doc, sm.material);
        const auto* mat = material != nullptr ? std::get_if<model::MaterialBody>(&material->body) : nullptr;
        if (mat == nullptr || mat->bindings.empty() || std::size_t{sm.first_index} + sm.index_count > indices.size()) continue;
        const std::span<const u32> draw = indices.subspan(sm.first_index, sm.index_count);
        float scale = codecs::max_world_per_uv_area(xyz, uv, draw);
        const bool fallback = !codecs::is_streamable_scale(scale);
        if (fallback) scale = codecs::no_uv_area_scale(xyz, draw);
        for (const model::TextureBinding& binding : mat->bindings) {
            const model::Resource* texture = model::find_resource(doc, binding.texture);
            // The material stage refuses a binding to anything but a Document texture.
            if (texture == nullptr || texture->kind != model::ResourceKind::Texture) continue;
            no_uv_area = no_uv_area || fallback;
            const auto name = static_cast<u64>(texture->name);
            const auto at = std::find(textures.begin(), textures.end(), name);
            if (at == textures.end()) {
                textures.push_back(name);
                scales.push_back(scale);
            } else {
                float& kept = scales[static_cast<std::size_t>(at - textures.begin())];
                kept = std::max(kept, scale);
            }
        }
    }
    return {codecs::model_texture_streaming(textures, scales), no_uv_area};
}

// The models static props draw.
std::unordered_set<u64> placed_models(const model::Document& doc) {
    std::unordered_set<u64> placed;
    const std::optional<FieldId> asset = codecs::record_field_id(codecs::static_instance_system(), "asset");
    if (!asset.has_value()) return placed;
    for (const model::Actor& actor : doc.actors) {
        for (const model::ComponentInstance& comp : actor.components) {
            if (comp.system != codecs::static_instance_system()) continue;
            for (const auto& [field, value] : comp.fields) {
                const Symbol64* named = field == *asset ? std::get_if<Symbol64>(&value.v) : nullptr;
                if (named != nullptr) placed.insert(static_cast<u64>(*named));
            }
        }
    }
    return placed;
}

// Every name a component field holds: a mesh one of them names (a swapper's detail set, say) is in use
// even when no prop places it.
std::unordered_set<u64> field_named(const model::Document& doc) {
    std::unordered_set<u64> named;
    for (const model::Actor& actor : doc.actors)
        for (const model::ComponentInstance& comp : actor.components)
            for (const auto& [field, value] : comp.fields)
                if (const auto* sym = std::get_if<Symbol64>(&value.v)) named.insert(static_cast<u64>(*sym));
    return named;
}

// The object the author placed this mesh as, by the name the hierarchy shows; the mesh's hash
// when nothing places it.
std::string placed_as(const model::Document& doc, ResourceNameHash mesh) {
    for (const CsNameHash system : {codecs::static_instance_system(), codecs::system_of_type("CInstanceModelCRWin10")}) {
        const std::optional<FieldId> asset = codecs::record_field_id(system, "asset");
        if (!asset.has_value()) continue;
        for (const model::Actor& actor : doc.actors) {
            for (const model::ComponentInstance& comp : actor.components) {
                if (comp.system != system) continue;
                for (const auto& [field, value] : comp.fields) {
                    const Symbol64* named = field == *asset ? std::get_if<Symbol64>(&value.v) : nullptr;
                    if (named == nullptr || static_cast<u64>(*named) != static_cast<u64>(mesh)) continue;
                    return actor.name.empty() ? std::string("An object without a name") : "'" + persistence::shown_actor_name(actor.name) + "'";
                }
            }
        }
    }
    return "mesh " + std::to_string(static_cast<u64>(mesh));
}

bool has_tangents(const model::MeshBody& body, const model::MeshSubmesh& sm) {
    const std::size_t end = std::size_t{sm.first_index} + sm.index_count;
    if (end > body.indices.size()) return true;   // the encoder's range refusal names this one
    for (std::size_t i = sm.first_index; i < end; ++i) {
        const u32 v = body.indices[i];
        if (v >= body.tangents.size()) return false;
        const Vec4& t = body.tangents[v];
        if (t.x * t.x + t.y * t.y + t.z * t.z < 1e-6f) return false;
    }
    return true;
}

Diagnostic diagnostic(Severity severity, std::string code, std::string message, std::string subject) {
    Diagnostic d;
    d.severity = severity;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = std::move(subject);
    return d;
}

Diagnostic blocking(std::string code, std::string message, std::string subject) {
    return diagnostic(Severity::Blocking, std::move(code), std::move(message), std::move(subject));
}

}  // namespace

std::unordered_set<u64> dynamic_models(const model::Document& doc) { return codecs::movable_models(doc); }

namespace {

bool g_any_movable_row = false;

std::optional<codecs::ModelLoadFacts> stock_dynamic_facts(const StockFileFetch& stock, u64 model, std::vector<u8>& bytes) {
    if (!stock(static_cast<u64>(rad_hash("CGInstancedModelResourceWin10")), model, bytes)) return std::nullopt;
    Result<codecs::ModelLoadFacts> facts = codecs::model_load_facts(bytes);
    if (!facts.has_value() || !facts.value().dynamic_instanced) return std::nullopt;
    return std::move(facts.value());
}

// Cheapest test first: most rows fail on the lightmap or the material before the shaderset file is read.
bool lit_movable_row(const StockFileFetch& stock, const codecs::ModelLoadFacts& f, std::size_t i, std::vector<u8>& bytes) {
    if (i >= f.shaderset_rows.size() || i >= f.shaderset_materials.size() || f.shaderset_materials[i] >= f.materials.size()) return false;
    if (g_any_movable_row) return true;
    if (f.lightmap != codecs::kModelNoLightMap) return false;
    if (!stock(static_cast<u64>(rad_hash("CGMaterialResourceWin10")), f.materials[f.shaderset_materials[i]], bytes)) return false;
    codecs::MaterialReader reader;
    std::string error;
    if (!reader.decode(bytes, error)) return false;
    const codecs::MaterialResource& m = reader.resource();
    const codecs::MatPropHandle* shading = m.find_property(static_cast<u64>(rad_hash("layer0.enableshadingresponse")));
    constexpr u16 kBlendOpaque = 0;
    if (m.material_type != codecs::kMaterialTypeOpaque || m.blend_mode != kBlendOpaque || shading == nullptr
        || shading->offset / 4 >= m.properties.size() || m.properties[shading->offset / 4] != 1)
        return false;
    const auto [shaderset, element] = f.shaderset_rows[i];
    if (!stock(static_cast<u64>(rad_hash("CGShaderSetResourceWin10")), shaderset, bytes)) return false;
    if (codecs::row_colour_use(bytes, element) != codecs::ColourUse::None) return false;
    const Result<std::vector<codecs::VertexInputElement>> inputs = codecs::vs_input_signature(bytes, element);
    return inputs.has_value() && std::none_of(inputs.value().begin(), inputs.value().end(), [](const codecs::VertexInputElement& e) {
               return e.usage == codecs::MeshUsage::TexCoord && e.usage_index == 1;
           });
}

}  // namespace

void set_any_movable_row_fault(bool any_row) { g_any_movable_row = any_row; }

std::optional<LitMovableSource> lit_movable_source(const StockFileFetch& stock, const std::unordered_set<u64>& drawn,
                                                   const std::unordered_set<u64>& document_meshes) {
    std::vector<u64> models(drawn.begin(), drawn.end());
    std::sort(models.begin(), models.end());   // the same source model on every export
    struct Uses {
        std::size_t count{};
        u64         first_model{};
    };
    std::map<std::pair<u64, u32>, Uses> uses;
    std::vector<u8> header;
    std::vector<u8> scratch;
    for (const u64 model : models) {
        if (document_meshes.contains(model)) continue;
        const std::optional<codecs::ModelLoadFacts> facts = stock_dynamic_facts(stock, model, header);
        if (!facts) continue;
        for (std::size_t i = 0; i < facts->shaderset_rows.size(); ++i) {
            if (!lit_movable_row(stock, *facts, i, scratch)) continue;
            Uses& u = uses[facts->shaderset_rows[i]];
            if (u.count++ == 0) u.first_model = model;
        }
    }
    std::optional<LitMovableSource> best;
    std::size_t best_count = 0;
    for (const auto& [row, u] : uses) {
        if (u.count <= best_count) continue;
        best = LitMovableSource{{row.first, row.second}, u.first_model};
        best_count = u.count;
    }
    if (best) return best;
    if (const std::optional<codecs::ModelLoadFacts> facts = stock_dynamic_facts(stock, kFallbackLitMovableModel, header)) {
        for (std::size_t i = 0; i < facts->shaderset_rows.size(); ++i) {
            if (lit_movable_row(stock, *facts, i, scratch))
                return LitMovableSource{{facts->shaderset_rows[i].first, facts->shaderset_rows[i].second}, kFallbackLitMovableModel};
        }
    }
    return std::nullopt;
}

namespace {

// Between them these stock movables draw every look that both movables and fixed scenery have (12 looks, 3,399 of the
// 4,902 draws of stock's static models).
constexpr u64 kLookModels[] = {
    0x01DC529485437D61ull, 0x0B712815DBE2235Full, 0x0D53A0ADE3BEDC89ull, 0x21BA2E055DD02851ull, 0x4DE32632C4484367ull,
    0x6F4830EB28E9CEEBull, 0x6F60D1737BA9616Dull, 0x9B2B4C7434C32575ull, 0xADDB85401CC90C6Bull,
};

bool same_handle(const codecs::MatPropHandle& a, const codecs::MatPropHandle& b) {
    return a.offset == b.offset && a.size == b.size && a.colorspace == b.colorspace;
}

bool same_look(const codecs::MaterialResource& a, const codecs::MaterialResource& b) {
    constexpr u32 kFreeBits = codecs::kRowFreeFlagBits | codecs::kMaterialOverridesTextures;
    return a.material_type == b.material_type && a.blend_mode == b.blend_mode && (a.flags & ~kFreeBits) == (b.flags & ~kFreeBits)
           && a.properties.size() == b.properties.size()
           && std::ranges::equal(a.prop_handles, b.prop_handles,
                                 [](const auto& x, const auto& y) { return x.first == y.first && same_handle(x.second, y.second); })
           && std::ranges::all_of(b.texture_bindings, [&](const auto& input) { return a.find_texture(input.first) != nullptr; });
}

bool reads_second_uv(std::span<const u8> shaderset, u32 element) {
    const Result<std::vector<codecs::VertexInputElement>> inputs = codecs::vs_input_signature(shaderset, element);
    return !inputs.has_value() || std::ranges::any_of(inputs.value(), [](const codecs::VertexInputElement& e) {
        return e.usage == codecs::MeshUsage::TexCoord && e.usage_index == 1;
    });
}

}  // namespace

std::optional<codecs::DynamicInstancing> movable_row_like(const StockFileFetch& stock, const std::vector<u8>& material) {
    codecs::MaterialReader wanted;
    std::string error;
    if (!wanted.decode(material, error) || codecs::has_own_shader(wanted.resource())) return std::nullopt;
    std::vector<u8> header;
    std::vector<u8> bytes;
    for (const u64 model : kLookModels) {
        const std::optional<codecs::ModelLoadFacts> f = stock_dynamic_facts(stock, model, header);
        if (!f || f->lightmap != codecs::kModelNoLightMap) continue;
        for (std::size_t i = 0; i < f->shaderset_rows.size(); ++i) {
            codecs::MaterialReader drawn;
            if (!stock(static_cast<u64>(rad_hash("CGMaterialResourceWin10")), f->materials[f->shaderset_materials[i]], bytes)
                || !drawn.decode(bytes, error) || !same_look(wanted.resource(), drawn.resource()))
                continue;
            const auto [shaderset, element] = f->shaderset_rows[i];
            if (!stock(static_cast<u64>(rad_hash("CGShaderSetResourceWin10")), shaderset, bytes) || reads_second_uv(bytes, element)) continue;
            return codecs::DynamicInstancing{shaderset, element};
        }
    }
    return std::nullopt;
}

namespace {

bool body_glows(const model::MaterialBody& body) {
    const auto lights = [](u64 name, std::initializer_list<std::string_view> names) {
        return std::ranges::any_of(names, [&](std::string_view n) { return name == static_cast<u64>(rad_hash(n)); });
    };
    return std::ranges::any_of(body.scalar_params, [&](const auto& s) {
               return s.second > 0.f && lights(static_cast<u64>(s.first), {"emissive.r", "emissive.g", "emissive.b"});
           })
           || std::ranges::any_of(body.params, [&](const model::MaterialParam& p) {
                  return p.value[0] > 0.f && lights(static_cast<u64>(p.name), {"emissive.intensity", "layer0.emissive.intensity", "layer0_emissive_intensity", "emissivescale"});
              });
}

ResourceNameHash twin_name(ResourceNameHash material) {
    return static_cast<ResourceNameHash>(rad_hash("movable twin of " + std::to_string(static_cast<u64>(material))));
}

}  // namespace

MovableWear movable_wear(const model::Document& doc, const StockFileFetch* stock, const model::Resource& material) {
    MovableWear out;
    out.material = material.name;
    if (perf::mutant("movable-edit-default-row")) return out;
    if (const auto* body = std::get_if<model::MaterialBody>(&material.body)) {
        const codecs::MovableHost host = codecs::movable_host(body->mattype, body->blendmode, body_glows(*body));
        const bool plain = host.row.shaderset == codecs::movable_host(codecs::kMaterialTypeOpaque, 0, false).row.shaderset;
        if (!plain) {
            out.host = host;
            out.row = host.row;
        }
        // Fixed scenery reads the same settings from other places, so each gets its own file.
        if (body->converted_from || !codecs::document_material_rows(doc, material.id).empty()) out.material = twin_name(material.name);
        return out;
    }
    const auto* edit = std::get_if<model::MaterialEditBody>(&material.body);
    std::vector<u8> base;
    if (edit == nullptr || stock == nullptr || !(*stock)(static_cast<u64>(rad_hash("CGMaterialResourceWin10")), static_cast<u64>(edit->base), base)) return out;
    const Result<std::vector<u8>> lowered = bakes::lower_document_material_edit(doc, *edit, base);
    if (!lowered.has_value()) return out;   // the material stage reports it
    if (const std::optional<codecs::DynamicInstancing> row = movable_row_like(*stock, lowered.value())) {
        out.row = *row;
        return out;
    }
    codecs::MaterialReader reader;
    std::string error;
    if (!reader.decode(lowered.value(), error)) return out;
    const std::optional<codecs::MovableLook> look = codecs::movable_look(static_cast<u64>(edit->base), reader.resource());
    if (!look) return out;
    out.row = look->host.row;
    out.material = twin_name(material.name);
    out.twin = codecs::encode_material_resource(look->material);
    out.nearest = look->nearest;
    return out;
}

namespace {

class EmitMeshResources final : public AssemblerStage {
public:
    std::string_view name() const override { return "EmitMeshResources"; }
    std::span<const ResourceTypeHash> emits() const override { return emits_; }
    bool writes_identity() const override { return false; }

    void emit(AssembleCtx& ctx) const override {
        const model::Document& doc = ctx.doc();
        const std::optional<SpecId> spec = codecs::spec_id_of_name("SR-FMT-CGINSTANCEDMODELRESOURCEWIN10");
        const std::optional<SpecId> streaming_spec = codecs::spec_id_of_name("SR-FMT-CGTEXTURESTREAMINGRESOURCEWIN10");
        bool spec_reported = false;
        const std::unordered_set<u64> drawn_dynamic = dynamic_models(doc);
        const std::unordered_set<u64> drawn_static = placed_models(doc);
        const std::unordered_set<u64> in_use = field_named(doc);
        std::unordered_set<u64> document_meshes;
        for (const model::Resource& r : doc.resources) {
            if (r.kind == model::ResourceKind::Mesh) document_meshes.insert(static_cast<u64>(r.name));
        }
        const StockFileFetch* stock = stock_files(ctx);
        const bool any_movable_import = std::ranges::any_of(document_meshes, [&](u64 m) { return drawn_dynamic.contains(m); });
        const std::optional<LitMovableSource> movable_source =
            stock != nullptr && any_movable_import ? lit_movable_source(*stock, drawn_dynamic, document_meshes) : std::nullopt;
        const std::optional<codecs::DynamicInstancing> dynamic_row =
            movable_source ? std::optional<codecs::DynamicInstancing>(movable_source->row) : std::nullopt;

        std::unordered_map<u64, MovableWear> worn;

        // A level of detail is drawn through the mesh whose lod_tiers name it, never on its own.
        std::unordered_set<u64> lod_band_meshes;
        for (const model::Resource& r : doc.resources) {
            if (const auto* lod0 = std::get_if<model::MeshBody>(&r.body)) {
                for (const model::MeshLodBand& band : lod0->lod_tiers) lod_band_meshes.insert(static_cast<u64>(band.mesh));
            }
        }
        for (const model::Resource* res : model::resources_in_canonical_order(doc)) {
            if (res->kind != model::ResourceKind::Mesh) continue;
            if (lod_band_meshes.contains(static_cast<u64>(res->id))) continue;
            const auto* body = std::get_if<model::MeshBody>(&res->body);
            if (body == nullptr) {
                ctx.report(blocking("ASM.MESH.BODY",
                                    "a resource declared as a mesh does not hold a MeshBody",
                                    std::to_string(static_cast<u64>(res->name))));
                continue;
            }
            // Nothing would load a model no object draws, and check_exported_models refuses one
            // (EXPORT.MODEL.NOT_PLACED); leaving it out is what the map would have done with it.
            if (const u64 mesh = static_cast<u64>(res->name);
                !drawn_dynamic.contains(mesh) && !in_use.contains(mesh) && !perf::mutant("ship-unplaced")) {
                ctx.report(diagnostic(Severity::Info, "ASM.MESH.UNPLACED",
                                      "The imported model (" + placed_as(doc, res->name) + ") is not placed anywhere in the level, "
                                      "so the export left it out. It stays in the project; place it to ship it.",
                                      std::to_string(mesh)));
                continue;
            }

            // The material table this mesh's draws address, built from the materials its submeshes
            // actually name. Deduplicated in first-use order, which is the order the draws index.
            std::vector<u64> material_names;
            std::vector<u32> submesh_material;
            bool every_submesh_has_material = true;
            bool tangentless = false;
            for (const model::MeshSubmesh& sm : body->submeshes) {
                const model::Resource* mat = model::find_resource(doc, sm.material);
                if (mat == nullptr || (mat->kind != model::ResourceKind::Material && mat->kind != model::ResourceKind::MaterialEdit)) {
                    // Load binds each draw from materials[row], unchecked, and every stock model
                    // has a material for every draw (1,892/1,892). Import gives material-less
                    // submeshes a default material, so this is a Document that skipped import.
                    every_submesh_has_material = false;
                    break;
                }
                const auto hash = static_cast<u64>(mat->name);
                u32 row = 0;
                bool found = false;
                for (std::size_t i = 0; i < material_names.size(); ++i) {
                    if (material_names[i] == hash) {
                        row = static_cast<u32>(i);
                        found = true;
                    }
                }
                if (!found) {
                    row = static_cast<u32>(material_names.size());
                    material_names.push_back(hash);
                }
                submesh_material.push_back(row);
                // A bound normal map switches the material's normalmap.enabled on (material_author),
                // and the shader's tangent frame of a zero tangent is NaN: black.
                // A slot wearing a game material (a MaterialEdit copy) draws the game's own shader, which samples its
                // normal map whatever the copy changes.
                const auto* material_body = std::get_if<model::MaterialBody>(&mat->body);
                const bool normal_map = mat->kind == model::ResourceKind::MaterialEdit
                                        || material_body != nullptr
                                        && (std::any_of(material_body->bindings.begin(), material_body->bindings.end(),
                                                        [](const model::TextureBinding& b) { return codecs::is_normal_map_input(static_cast<u64>(b.input_name)); })
                                            || std::any_of(material_body->stock_textures.begin(), material_body->stock_textures.end(),
                                                           [](const auto& b) { return codecs::is_normal_map_input(static_cast<u64>(b.first)); }));
                if (normal_map && !has_tangents(*body, sm)) tangentless = true;
            }

            std::optional<model::MeshBody> healed;
            if (every_submesh_has_material && tangentless) {
                Result<model::MeshBody> generated =
                    with_generated_tangents(*body, placed_as(doc, res->name), std::to_string(static_cast<u64>(res->name)));
                for (const Diagnostic& d : generated.diagnostics()) ctx.report(d);
                if (!generated.has_value()) continue;
                healed = std::move(generated.value());
                body = &*healed;
            }
            if (!every_submesh_has_material) {
                ctx.report(blocking("ASM.MESH.NO_MATERIAL",
                                    "a submesh of this mesh names no material; the engine reads its draw's material "
                                    "without a bounds check, so the model would fail to load",
                                    std::to_string(static_cast<u64>(res->name))));
                continue;
            }
            const bool dynamic = drawn_dynamic.contains(static_cast<u64>(res->name));
            if (dynamic && drawn_static.contains(static_cast<u64>(res->name))) {
                ctx.report(blocking("ASM.MESH.MOVABLE.BOTH",
                                    "the imported model is placed both as a movable and as a static object. The game draws the two "
                                    "from differently built models, so one model cannot be both; import it again for the other use",
                                    std::to_string(static_cast<u64>(res->name))));
                continue;
            }
            if (dynamic && !dynamic_row) {
                ctx.report(blocking("ASM.MESH.MOVABLE.NO_ROW",
                                    "the movable model needs the shaders the game draws movable models with, and this level has no "
                                    "movable game model to take them from (or the export was given no game files)",
                                    std::to_string(static_cast<u64>(res->name))));
                continue;
            }
            std::vector<model::MeshBody> band_bodies;
            std::vector<std::vector<u32>> band_materials;
            bool bands_found = true;
            for (const model::MeshLodBand& band : body->lod_tiers) {
                const model::Resource* band_res = model::find_resource(doc, band.mesh);
                const auto* band_body = band_res != nullptr ? std::get_if<model::MeshBody>(&band_res->body) : nullptr;
                std::vector<u32>& rows = band_materials.emplace_back();
                for (std::size_t i = 0; band_body != nullptr && i < band_body->submeshes.size(); ++i) {
                    const model::Resource* mat = model::find_resource(doc, band_body->submeshes[i].material);
                    if (mat == nullptr) break;
                    const auto at = std::ranges::find(material_names, static_cast<u64>(mat->name));
                    rows.push_back(static_cast<u32>(at - material_names.begin()));
                    if (at == material_names.end()) material_names.push_back(static_cast<u64>(mat->name));
                }
                if (band_body == nullptr || rows.size() != band_body->submeshes.size()) {
                    ctx.report(blocking("ASM.MESH.LOD_BAND",
                                        "a level of detail of this model (" + placed_as(doc, res->name)
                                            + ") is missing or names no material; import the model again",
                                        std::to_string(static_cast<u64>(res->name))));
                    bands_found = false;
                    break;
                }
                band_bodies.push_back(*band_body);
                const bool band_tangentless = std::ranges::any_of(
                    band_body->submeshes, [&](const model::MeshSubmesh& sm) { return !has_tangents(*band_body, sm); });
                // The bands take the tangents the near mesh was given, so a normal map lights every band alike.
                if (healed && band_tangentless) {
                    Result<model::MeshBody> generated = with_generated_tangents(
                        band_bodies.back(), placed_as(doc, band_res->name), std::to_string(static_cast<u64>(band_res->name)));
                    for (const Diagnostic& d : generated.diagnostics()) ctx.report(d);
                    if (!generated.has_value()) {
                        bands_found = false;
                        break;
                    }
                    band_bodies.back() = std::move(generated.value());
                }
            }
            if (!bands_found) continue;
            std::vector<codecs::LodBandBody> bands;
            for (std::size_t i = 0; i < band_bodies.size(); ++i) bands.push_back({&band_bodies[i], band_materials[i]});
            std::vector<codecs::DynamicInstancing> material_rows;
            if (dynamic) {
                for (u64& material : material_names) {
                    const auto [known, fresh] = worn.try_emplace(material);
                    if (fresh) known->second = wear_of(ctx, material, placed_as(doc, res->name));
                    material_rows.push_back(known->second.row);
                    material = static_cast<u64>(known->second.material);
                }
            }
            Result<codecs::MeshImage> image = codecs::mesh_image_from_body(*body, material_names, submesh_material,
                                                                           dynamic ? &*dynamic_row : nullptr, bands, material_rows);
            for (Diagnostic d : image.diagnostics()) {
                d.message = placed_as(doc, res->name) + ": " + d.message;   // the encoder knows the mesh, not its object
                ctx.report(d);
            }
            if (!image.has_value()) continue;

            Result<codecs::MeshBlobPair> blobs = codecs::author_mesh_resource(image.value());
            for (const Diagnostic& d : blobs.diagnostics()) ctx.report(d);
            if (!blobs.has_value()) continue;

            if (!spec.has_value() && !spec_reported) {
                spec_reported = true;
                ctx.report(blocking(
                    "ASM.MESH.NO_SPEC",
                    "the spec registry has no row named SR-FMT-CGINSTANCEDMODELRESOURCEWIN10, so "
                    "mesh artifacts are emitted with no traceable layout. The package SEALS and the "
                    "mesh reads back out of it, but write_package refuses a file for an artifact "
                    "whose spec has no name. Adding the row is an APPEND-ONLY change to "
                    "src/spec-registry/layouts.cpp.",
                    std::string(kMeshType)));
            }
            const SpecId layout = spec.value_or(codecs::kNoSpec);
            ctx.pkg().add(emits_[0], res->name, layout, blobs.value().header);
            ctx.pkg().add(emits_[1], res->name, layout, blobs.value().gpu);
            const MeshStreaming streaming = texture_streaming_for(doc, *body);
            if (streaming.no_uv_area) {
                ctx.report(diagnostic(Severity::Warning, "ASM.MESH.NO_UV_AREA",
                                        "The imported model " + placed_as(doc, res->name) +
                                            " is textured, but its texture coordinates cover no area (they meet at points, "
                                            "or the model has none). The game is told the texture spans the surface once; "
                                            "if it looks blurred or its colours averaged in game, give the model real UVs.",
                                        std::to_string(static_cast<u64>(res->name))));
            }
            const std::vector<u8> streaming_bytes = codecs::encode_texture_streaming(streaming.resource);
            ctx.pkg().add(emits_[2], res->name, streaming_spec.value_or(codecs::kNoSpec), streaming_bytes);
        }
        emit_model_edits(ctx, spec.value_or(codecs::kNoSpec), streaming_spec.value_or(codecs::kNoSpec));
    }

private:
    static MovableWear wear_of(AssembleCtx& ctx, u64 material, const std::string& object) {
        const std::vector<model::Resource>& resources = ctx.doc().resources;
        const auto found = std::ranges::find_if(resources, [&](const model::Resource& r) {
            return (r.kind == model::ResourceKind::MaterialEdit || r.kind == model::ResourceKind::Material) && static_cast<u64>(r.name) == material;
        });
        if (found == resources.end()) return {.material = static_cast<ResourceNameHash>(material)};
        MovableWear wear = movable_wear(ctx.doc(), stock_files(ctx), *found);
        if (wear.nearest) {
            ctx.report(diagnostic(Severity::Warning, "ASM.MESH.MOVABLE.LOOK",
                                  object + " can move and wears a material that the game draws on fixed scenery only. In the game it "
                                           "wears the closest look for moving objects: the same colour, maps and glow, without extra "
                                           "layers and effects. For the exact look, let it stand still.",
                                  std::to_string(material)));
        }
        return wear;
    }

    // A ModelEdit ships the model derive_model makes from its root, the same bytes the preview draws, and the
    // root's texture-streaming list under its own key. One no prop places is left out: nothing would load it.
    void emit_model_edits(AssembleCtx& ctx, SpecId layout, SpecId streaming_layout) const {
        const model::Document& doc = ctx.doc();
        std::unordered_set<u64> placed = placed_models(doc);
        placed.merge(dynamic_models(doc));   // a movable drawing the copy rule's model copy
        for (const model::Resource* res : model::resources_in_canonical_order(doc)) {
            if (res->kind != model::ResourceKind::ModelEdit || !placed.contains(static_cast<u64>(res->name))) continue;
            const std::string subject = std::to_string(static_cast<u64>(res->name));
            const auto* edit = std::get_if<model::ModelEditBody>(&res->body);
            if (edit == nullptr) {
                ctx.report(blocking("ASM.MESH.BODY", "a resource declared as a model edit does not hold a ModelEditBody", subject));
                continue;
            }
            const StockFileFetch* stock = stock_files(ctx);
            if (stock == nullptr) {
                ctx.report(blocking("MODEL.NO_GAME_FILES",
                                    placed_as(doc, res->name) + " draws its own copy of a game model, and this export was given "
                                        "no game files to copy it from",
                                    subject));
                continue;
            }
            const u64 root = static_cast<u64>(edit->base);
            std::vector<u8> header;
            std::vector<u8> gpu;
            std::vector<u8> streaming;
            if (!(*stock)(static_cast<u64>(emits_[0]), root, header) || !(*stock)(static_cast<u64>(emits_[1]), root, gpu)
                || !(*stock)(static_cast<u64>(emits_[2]), root, streaming)) {
                ctx.report(blocking("MODEL.ROOT.MISSING",
                                    placed_as(doc, res->name) + " draws a copy of the game model " + std::to_string(root)
                                        + ", which the game files do not hold",
                                    subject));
                continue;
            }
            // ModelEditBody::base_sha follows the tinted texture's law: sha256(header || gpu).
            if (bakes::texture_base_sha(header, gpu) != edit->base_sha) {
                ctx.report(blocking("MODEL.STALE_BASE",
                                    placed_as(doc, res->name) + " draws a copy of a game model that has changed since the copy "
                                        "was made; make the prop unique again against the current game files",
                                    subject));
                continue;
            }
            Result<codecs::DerivedModel> derived = codecs::derive_model(*edit, header, gpu, static_cast<u64>(res->name));
            for (const Diagnostic& d : derived.diagnostics()) ctx.report(d);
            if (!derived.has_value()) continue;
            Result<std::vector<u8>> streaming_list = codecs::author_model_texture_streaming(streaming);
            for (const Diagnostic& d : streaming_list.diagnostics()) ctx.report(d);
            if (!streaming_list.has_value()) continue;
            ctx.pkg().add(emits_[0], res->name, layout, derived.value().bytes.header);
            ctx.pkg().add(emits_[1], res->name, layout, derived.value().bytes.gpu);
            ctx.pkg().add(emits_[2], res->name, streaming_layout, streaming_list.value());
        }
    }

    ResourceTypeHash emits_[3] = {
        static_cast<ResourceTypeHash>(static_cast<u64>(rad_hash(kMeshType))),
        static_cast<ResourceTypeHash>(static_cast<u64>(rad_hash(kMeshGpuType))),
        static_cast<ResourceTypeHash>(static_cast<u64>(rad_hash(kTextureStreamingType))),
    };
};

}  // namespace

Result<model::MeshBody> with_generated_tangents(const model::MeshBody& body, const std::string& model_name,
                                                const std::string& subject) {
    if (perf::mutant("tangents-refuse")) {
        return std::vector{blocking("ASM.MESH.TANGENTS",
                                    model_name + " samples a normal map on vertices without a tangent; the shader's tangent "
                                                 "frame would be NaN and draw them black",
                                    subject)};
    }
    const auto add = [](Vec3 a, Vec3 b) { return Vec3{a.x + b.x, a.y + b.y, a.z + b.z}; };
    const auto sub = [](Vec3 a, Vec3 b) { return Vec3{a.x - b.x, a.y - b.y, a.z - b.z}; };
    const auto mul = [](Vec3 a, f32 s) { return Vec3{a.x * s, a.y * s, a.z * s}; };
    const auto dot = [](Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; };
    const auto cross = [](Vec3 a, Vec3 b) { return Vec3{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; };

    model::MeshBody out = body;
    const std::size_t n = out.positions.size();
    // model_import.cpp's compute_tangents, on engine-space data (an import with a unit basis, handedness +1).
    std::vector<Vec3> tangent(n, Vec3{}), bitangent(n, Vec3{});
    const bool uvs = out.uv0.size() == n;
    for (std::size_t i = 0; uvs && i + 2 < out.indices.size(); i += 3) {
        const u32 a = out.indices[i], b = out.indices[i + 1], c = out.indices[i + 2];
        if (a >= n || b >= n || c >= n) continue;
        const Vec3 e1 = sub(out.positions[b], out.positions[a]), e2 = sub(out.positions[c], out.positions[a]);
        const f32  du1 = out.uv0[b].x - out.uv0[a].x, dv1 = out.uv0[b].y - out.uv0[a].y;
        const f32  du2 = out.uv0[c].x - out.uv0[a].x, dv2 = out.uv0[c].y - out.uv0[a].y;
        const f32  det = du1 * dv2 - du2 * dv1;
        if (std::fabs(det) < 1e-12f) continue;
        const f32  sign = det < 0.f ? -1.f : 1.f;   // |det| weighting: each triangle counts by its UV area
        const Vec3 t = mul(sub(mul(e1, dv2), mul(e2, dv1)), sign);
        const Vec3 bt = mul(sub(mul(e2, du1), mul(e1, du2)), sign);
        for (u32 v : {a, b, c}) {
            tangent[v] = add(tangent[v], t);
            bitangent[v] = add(bitangent[v], bt);
        }
    }
    out.tangents.resize(n, Vec4{});
    std::size_t generated = 0;
    for (std::size_t v = 0; v < n; ++v) {
        const Vec4& kept = out.tangents[v];
        if (kept.x * kept.x + kept.y * kept.y + kept.z * kept.z >= 1e-6f) continue;
        const Vec3 normal = v < out.normals.size() ? out.normals[v] : Vec3{0.f, 0.f, 1.f};
        Vec3 t = sub(tangent[v], mul(normal, dot(normal, tangent[v])));
        if (dot(t, t) < 1e-20f) {
            const Vec3 axis = std::fabs(normal.x) < 0.9f ? Vec3{1.f, 0.f, 0.f} : Vec3{0.f, 1.f, 0.f};
            t = sub(axis, mul(normal, dot(normal, axis)));
        }
        t = mul(t, 1.f / std::sqrt(dot(t, t)));
        const f32 w = dot(cross(normal, t), bitangent[v]) < 0.f ? -1.f : 1.f;
        out.tangents[v] = Vec4{t.x, t.y, t.z, w};
        ++generated;
    }
    Result<model::MeshBody> result(std::move(out));
    result.add(diagnostic(Severity::Warning, "ASM.MESH.TANGENTS",
                          model_name + " uses a normal map, and " + std::to_string(generated)
                              + " of its vertices had no tangent, so the export made them from the UVs (without one they "
                                "would draw black). Export the model from your 3D tool with tangents to keep your own.",
                          subject));
    return result;
}

std::unique_ptr<AssemblerStage> make_mesh_stage() {
    return std::make_unique<EmitMeshResources>();
}

}  // namespace echo
