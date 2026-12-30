// gather_bake_inputs and probe_look_terms (BAKE design 4.6 C1, packet BK9a).
#include <echo/bakes/bake_inputs.hpp>
#include <echo/document-model/minted_name.hpp>
#include <echo/foundation/id_name.hpp>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>

#include <echo/bakes/chart_plan.hpp>
#include <echo/bakes/probe_set.hpp>
#include <echo/bakes/volume_emitters.hpp>
#include <echo/codecs/material_convert_rows.hpp>
#include <echo/codecs/bc_decode.hpp>
#include <echo/codecs/block_compress.hpp>
#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/model_rest.hpp>
#include <echo/codecs/irradiance_volumes.hpp>
#include <echo/codecs/visibility_resource.hpp>
#include <echo/codecs/lightmap_resource.hpp>
#include <echo/codecs/material_author.hpp>
#include <echo/codecs/material_params.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/codecs/mesh_resource.hpp>
#include <echo/codecs/mesh_surgery.hpp>
#include <echo/codecs/meshlist_resource.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/probe_resource.hpp>
#include <echo/codecs/scene_emit.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/shader_input_vocabulary.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/codecs/texture_resource.hpp>
#include <echo/bakes/lightmap_merge.hpp>
#include <unordered_set>
#include <echo/codecs/visibility_resource.hpp>
#include <echo/bakes/rest_colour.hpp>
#include <echo/document-model/document.hpp>
#include <echo/foundation/primitives.hpp>

#include <echo/bakes/bc7_decode.hpp>
#include "sha256.hpp"

namespace echo::bakes {

namespace detail {
bool g_gather_texture_refuses = false;     // bake6_tests --bake6-mutant gather-texture
bool g_gather_shaderset_refuses = false;   // bake6_tests --bake6-mutant gather-shaderset
bool g_gather_prop_refuses = false;        // bake6_tests --bake6-mutant gather-prop
bool g_probe_too_many_refuses = false;     // bake6_tests --bake6-mutant probe-too-many
}  // namespace detail

namespace {

// composite_bake_page_check plants ECHO_LAYER_MUTANT=page-check-off: props on another lightmap page pass.
// bake_bind_blankfuzz_no_projection plants ECHO_BAKE_MUTANT=no-projection: rowless props stay uncharted.
bool projection_mutant() {
    static const bool planted = [] {
        char*       value = nullptr;
        std::size_t length = 0;
        if (_dupenv_s(&value, &length, "ECHO_BAKE_MUTANT") != 0 || !value) return false;
        const bool on = std::string_view(value) == "no-projection";
        std::free(value);
        return on;
    }();
    return planted;
}

bool page_check_mutant() {
    static const bool planted = [] {
        char*       value = nullptr;
        std::size_t length = 0;
        if (_dupenv_s(&value, &length, "ECHO_LAYER_MUTANT") != 0 || !value) return false;
        const bool on = std::string_view(value) == "page-check-off";
        std::free(value);
        return on;
    }();
    return planted;
}


u64 type_hash(std::string_view type_name) noexcept { return rad_hash_seeded(~0ull, type_name); }

// ECHO_BAKE_MUTANT=<name> brings back one refusal this file now heals: bake_heal3_tests' must-fails.
bool bake_mutant(std::string_view name) {
    static const std::string armed = [] {
        char* value = nullptr;
        std::size_t length = 0;
        if (_dupenv_s(&value, &length, "ECHO_BAKE_MUTANT") != 0 || value == nullptr) return std::string();
        std::string text(value);
        std::free(value);
        return text;
    }();
    return armed == name;
}

Diagnostic refusal(std::string code, std::string message, std::string subject = {}) {
    return {Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}

std::string hex(u64 v) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "0x%016llX", static_cast<unsigned long long>(v));
    return buf;
}

const model::Resource* opaque_named(const model::Document& doc, std::string_view type_name) {
    const auto name = static_cast<ResourceNameHash>(type_hash(type_name));
    for (const model::Resource& r : doc.resources) {
        if (r.kind == model::ResourceKind::Opaque && r.name == name) return &r;
    }
    return nullptr;
}

// The renderer's affine_from_trs, which the preview and the stock chart census both place with.
Affine3x4 affine_from_trs(const Trs& t) noexcept {
    const Quat& q = t.rot;
    const f32 r[3][3] = {
        {1.f - 2.f * (q.y * q.y + q.z * q.z), 2.f * (q.x * q.y - q.w * q.z), 2.f * (q.x * q.z + q.w * q.y)},
        {2.f * (q.x * q.y + q.w * q.z), 1.f - 2.f * (q.x * q.x + q.z * q.z), 2.f * (q.y * q.z - q.w * q.x)},
        {2.f * (q.x * q.z - q.w * q.y), 2.f * (q.y * q.z + q.w * q.x), 1.f - 2.f * (q.x * q.x + q.y * q.y)}};
    const f32 scale[3] = {t.scale.x, t.scale.y, t.scale.z};
    const f32 pos[3] = {t.pos.x, t.pos.y, t.pos.z};
    Affine3x4 out;
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) out.m[row][col] = r[row][col] * scale[col];
        out.m[row][3] = pos[row];
    }
    return out;
}

Vec3 column_scale(const Affine3x4& w) noexcept {
    const auto column = [&w](int c) {
        return std::sqrt(w.m[0][c] * w.m[0][c] + w.m[1][c] * w.m[1][c] + w.m[2][c] * w.m[2][c]);
    };
    return {column(0), column(1), column(2)};
}

// 8-bit storage: HDR texels above 1 clamp.
u8 linear_to_srgb8(f32 c) {
    c = std::clamp(c, 0.f, 1.f);
    const f32 encoded = c <= 0.0031308f ? 12.92f * c : 1.055f * std::pow(c, 1.f / 2.4f) - 0.055f;
    return static_cast<u8>(std::lround(encoded * 255.f));
}

// Fills t.rgba8 (t.width x t.height) from one image's texels, or says why the bake cannot read them.
// A texture with no mip chain (a UI or menu texture) has only a large level: the bake reads it box-halved until it fits.
// Halving averages the stored values, sRGB or not; at bake resolution the difference is below what the bake resolves.
void halve_to_bake_size(BakeTexture& t) {
    while (std::max(t.width, t.height) > kMaxBakeTextureSize) {
        const u32 w = std::max(1u, t.width / 2), h = std::max(1u, t.height / 2);
        const u32 sx = t.width > 1 ? 2 : 1, sy = t.height > 1 ? 2 : 1;
        std::vector<u8> half(std::size_t{w} * h * 4);
        for (u32 y = 0; y < h; ++y)
            for (u32 x = 0; x < w; ++x)
                for (u32 c = 0; c < 4; ++c) {
                    u32 sum = 0;
                    for (u32 dy = 0; dy < sy; ++dy)
                        for (u32 dx = 0; dx < sx; ++dx) sum += t.rgba8[((std::size_t{y} * sy + dy) * t.width + x * sx + dx) * 4 + c];
                    half[(std::size_t{y} * w + x) * 4 + c] = static_cast<u8>((sum + sx * sy / 2) / (sx * sy));
                }
        t.rgba8 = std::move(half);
        t.width = w;
        t.height = h;
    }
}

std::optional<Diagnostic> decode_texels(u32 format, std::span<const u8> texels, BakeTexture& t) {
    const std::string name = hex(t.key);
    t.rgba8.assign(std::size_t{t.width} * t.height * 4, 0);
    const u32 blocks_x = (t.width + 3) / 4, blocks_y = (t.height + 3) / 4;
    const auto put_block = [&](u32 bx, u32 by, const u8 (&rgba)[64]) {
        for (u32 y = 0; y < 4 && by * 4 + y < t.height; ++y) {
            for (u32 x = 0; x < 4 && bx * 4 + x < t.width; ++x) {
                std::memcpy(&t.rgba8[(std::size_t{by * 4 + y} * t.width + bx * 4 + x) * 4], &rgba[(y * 4 + x) * 4], 4);
            }
        }
    };
    switch (format) {
        case 71: case 72:    // BC1
        case 77: case 78:    // BC3: BC4-style alpha, then a BC1 colour block
        case 80:             // BC4
        case 83:             // BC5
        case 95:             // BC6H_UF16
        case 98: case 99: {  // BC7
            const u32 block_bytes = (format == 71 || format == 72 || format == 80) ? 8u : 16u;
            if (texels.size() < std::size_t{blocks_x} * blocks_y * block_bytes) {
                return refusal("BAKE.GATHER.TEXTURE", "Texture " + name + "'s image is shorter than its blocks.", name);
            }
            for (u32 by = 0; by < blocks_y; ++by) {
                for (u32 bx = 0; bx < blocks_x; ++bx) {
                    const u8* block = texels.data() + (std::size_t{by} * blocks_x + bx) * block_bytes;
                    u8 rgba[64];
                    u8 a[16], b[16];
                    if (format == 98 || format == 99) {
                        decode_bc7_block(block, rgba);
                    } else if (format == 95) {
                        u16 rgb[16][3];
                        codecs::decode_bc6h_uf16_block(block, rgb);
                        for (u32 i = 0; i < 16; ++i) {
                            for (u32 c = 0; c < 3; ++c) rgba[i * 4 + c] = linear_to_srgb8(codecs::half_to_float(rgb[i][c]));
                            rgba[i * 4 + 3] = 255;
                        }
                    } else if (format == 71 || format == 72) {
                        codecs::decode_bc1_block(block, rgba);
                    } else if (format == 77 || format == 78) {
                        codecs::decode_bc1_block(block + 8, rgba);
                        codecs::decode_bc4_block(block, a);
                        for (u32 i = 0; i < 16; ++i) rgba[i * 4 + 3] = a[i];
                    } else {
                        codecs::decode_bc4_block(block, a);
                        if (format == 83) codecs::decode_bc4_block(block + 8, b);
                        for (u32 i = 0; i < 16; ++i) {
                            rgba[i * 4] = a[i];
                            rgba[i * 4 + 1] = format == 83 ? b[i] : a[i];
                            rgba[i * 4 + 2] = format == 83 ? 0 : a[i];
                            rgba[i * 4 + 3] = 255;
                        }
                    }
                    put_block(bx, by, rgba);
                }
            }
            // HDR texels stored sRGB-encoded: 8 linear bits would flatten dark albedo.
            if (format == 95) t.srgb = true;
            return std::nullopt;
        }
        case 28: case 29: case 87: case 91: {   // RGBA8, BGRA8
            if (texels.size() < t.rgba8.size()) {
                return refusal("BAKE.GATHER.TEXTURE", "Texture " + name + "'s image is shorter than its texels.", name);
            }
            std::memcpy(t.rgba8.data(), texels.data(), t.rgba8.size());
            if (format == 87 || format == 91) {
                for (std::size_t i = 0; i < t.rgba8.size(); i += 4) std::swap(t.rgba8[i], t.rgba8[i + 2]);
            }
            return std::nullopt;
        }
        default:
            return refusal("BAKE.GATHER.TEXTURE_FORMAT",
                           "Texture " + name + " is DXGI format " + std::to_string(format) + ", which the bake cannot decode yet.", name);
    }
}

struct Placement {
    const model::Actor* actor{};
    u64 asset{};
};

// The actor's first static-instance component that names a model.
std::optional<Placement> placement_of(const model::Actor& actor, CsNameHash sim, FieldId asset_field) {
    for (const model::ComponentInstance& c : actor.components) {
        if (c.system != sim) continue;
        for (const auto& [id, value] : c.fields) {
            if (id != asset_field) continue;
            if (const auto* asset = std::get_if<Symbol64>(&value.v)) return Placement{&actor, static_cast<u64>(*asset)};
        }
    }
    return std::nullopt;
}

// A placement row's r, g, b, a: its instance colour, white where the registry or the row lacks one.
std::array<f32, 4> row_colour(const model::ComponentInstance& row) {
    std::array<f32, 4> colour{1, 1, 1, 1};
    static constexpr std::string_view kChannel[4] = {"r", "g", "b", "a"};
    for (int k = 0; k < 4; ++k) {
        Result<model::FieldRef> ref = model::FieldAccess::resolve(row.system, kChannel[k]);
        const model::FieldValue* value = ref.ok() ? model::FieldAccess::read(row, ref.value()) : nullptr;
        if (const f32* channel = value != nullptr ? std::get_if<f32>(&value->v) : nullptr) colour[k] = *channel;
    }
    return colour;
}

// A placement row's LightMaskBitFlags (the high half of its LPIDX); every bit where the registry or the row lacks it.
u16 row_light_mask(const model::ComponentInstance& row) {
    Result<model::FieldRef> ref = model::FieldAccess::resolve(row.system, "LightMaskBitFlags");
    const model::FieldValue* value = ref.ok() ? model::FieldAccess::read(row, ref.value()) : nullptr;
    const u32* mask = value != nullptr ? std::get_if<u32>(&value->v) : nullptr;
    return mask != nullptr ? static_cast<u16>(*mask) : u16{0xFFFF};
}

// A dynamic CModel's reflectioncb is the constant its constructor writes: light mask 1.
constexpr u16 kDynamicModelLightMask = 1;

u64 mix64(u64 z) noexcept {
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

u64 content_hash(std::span<const u8> bytes) noexcept {
    const model::Sha256 digest = sha256_of(bytes);
    u64 v = 0;
    std::memcpy(&v, digest.data(), sizeof v);
    return v;
}

u16 read_u16(std::span<const u8> b, std::size_t at) noexcept {
    u16 v = 0;
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}

u64 read_u64(std::span<const u8> b, std::size_t at) noexcept {
    u64 v = 0;
    std::memcpy(&v, b.data() + at, 8);
    return v;
}

// The lowered table_168 as the slots directional_slot searches.
std::array<std::array<u8, 12>, 7> directional_slots(const codecs::SceneLightTable& table) {
    std::array<std::array<u8, 12>, 7> slots{};
    static_assert(sizeof(slots) == sizeof(table.table_168));
    std::memcpy(slots.data(), table.table_168.data(), sizeof slots);
    return slots;
}

struct RoutedLights {
    codecs::SceneLightTable                table;
    std::vector<std::pair<u32, LightRule>> overrides;   // keyed by output row
    std::vector<BakeLight>                 lights;      // one per row
};

template <class T, class U>
Result<T> carry_failure(const Result<U>& from) {
    return Result<T>(std::vector<Diagnostic>(from.diagnostics().begin(), from.diagnostics().end()));
}

// BAKE_LIGHTS_AUTHORING §6.3 and R2-8: every light comes from lower_scene_lights, which poses it; no owner is read
// here. The lowering's own warnings belong to export, which reports them; only the override notes ride.
Result<RoutedLights> route_document_lights(const model::Document& doc, const LightAssignment& assignment) {
    Result<codecs::SceneLightTable> table = codecs::lower_scene_lights(doc);
    if (!table.ok()) return carry_failure<RoutedLights>(table);
    Result<std::vector<std::pair<u32, LightRule>>> overrides = remap_overrides(assignment, table.value().light_identity);
    if (!overrides.ok()) return carry_failure<RoutedLights>(overrides);
    LightAssignment routed = assignment;
    routed.overrides = overrides.value();
    Result<std::vector<BakeLight>> lights = lowered_bake_lights(table.value(), doc.lights, routed);
    if (!lights.ok()) return carry_failure<RoutedLights>(lights);
    Result<RoutedLights> out(RoutedLights{std::move(table.value()), std::move(routed.overrides), std::move(lights.value())});
    for (const Diagnostic& d : overrides.diagnostics()) out.add(d);
    return out;
}

class Gatherer {
public:
    Gatherer(const model::Document& doc, LevelSources& sources, MaterialLawFn law) : doc_(doc), sources_(sources), law_(law) {}

    Result<BakeInputs> run(const BakeSettings& settings, const LightAssignment& assignment);

private:
    struct DecodedMesh {
        std::vector<u8> header, gpu;
        codecs::MeshResourceReader reader;
    };
    struct DecodedMeshList {
        std::vector<u8> header, gpu;
        codecs::MeshListReader reader;
        codecs::SceneResource scene;   // the model's own: its table binds each draw's material
    };
    static constexpr u32 kNoMesh = kNoIndex - 1;   // a mesh-list row with no material-bound draw

    bool fail(Diagnostic d) {
        diags_.push_back(std::move(d));
        return false;
    }
    void warn_once(u64 key, Diagnostic d) {
        if (!warned_.insert(key).second) return;
        d.severity = Severity::Warning;
        notes_.push_back(std::move(d));
    }
    u32 untextured(Diagnostic d);
    const ElementTextures* shaderset_gap(Diagnostic d);
    bool leave_out(const model::Actor& actor, u64 asset, std::size_t mark, bool keeps_lit_row);
    bool read_tables();
    bool read_lit_page();
    bool read_stock_page();
    bool read_scene();
    void index_project_resources();
    bool read_instances();
    bool read_rest_models();
    bool read_backdrop();
    const DecodedMeshList* mesh_list_resource(u64 asset);
    u32 mesh_list_index(u64 asset, u32 row);
    const DecodedMesh* mesh_resource(u64 asset);
    const model::ModelEditBody* project_model_edit(u64 asset) const;
    const DecodedMesh* derived_mesh_resource(u64 asset, const model::ModelEditBody& edit, std::optional<DecodedMesh>& slot);
    bool moved_since_carried(u64 nodeid, const model::Actor& actor) const;
    u32 mesh_index(u64 asset, u32 row);
    bool read_corpus_mesh(u64 asset, u32 row, BakeMesh& mesh);
    bool read_project_mesh(u64 asset, const model::MeshBody& body, BakeMesh& mesh);
    bool author_project_material(u64 name, const model::MaterialBody& body, std::vector<u8>& bytes);
    bool lower_project_edit(u64 name, const model::MaterialEditBody& edit, std::vector<u8>& bytes);
    u32 project_texture_index(u64 name, const model::TextureBody& body);
    u32 add_texture(u64 name, BakeTexture t);
    bool binding_of(u64 model, u32 shaderset_index, std::optional<ShadersetBinding>& out);
    const ElementTextures* element_textures(const ShadersetBinding&);
    u32 material_index(u64 name, const std::optional<ShadersetBinding>& binding);
    u32 plain_material(std::size_t mark, u64 name, const std::optional<ShadersetBinding>& binding);
    u32 texture_index(u64 name);
    void fold_emissive_layers(const codecs::MaterialLaw&, f32 emissive_scale, BakeMaterial&);
    bool texture_is_srgb(u64 name);
    bool read_lights();
    bool read_volumes();
    bool read_probes();
    void read_playable();
    void finish_order();
    bool assign_gi_encoding();

    const model::Document& doc_;
    LevelSources& sources_;
    MaterialLawFn law_;
    std::vector<Diagnostic> diags_;
    std::vector<Diagnostic> notes_;   // Info that rides a gather that succeeds
    std::unordered_set<u64> warned_;
    std::unordered_map<u64, std::string> left_out_why_;   // by model: a cached failure adds no diagnostic again
    BakeInputs in_;

    codecs::StaticInstanceResource si_;
    std::array<u64, codecs::kLightMapPageSlots> lit_page_textures_{};
    bool any_kept_stock_{};
    std::optional<codecs::ChartDensity> recorded_density_;
    codecs::DonorCharts donor_charts_;
    codecs::CarryRecipes carry_recipes_;
    codecs::ScenePlacementModel scene_model_;
    codecs::SceneResource scene_;
    std::unordered_map<u64, Trs> import_pose_;
    std::unordered_map<u64, const model::Actor*> actor_of_nodeid_;
    std::unordered_map<u64, std::optional<DecodedMesh>> mesh_resources_;
    std::unordered_map<u64, std::optional<DecodedMeshList>> mesh_lists_;
    std::map<std::pair<u64, u32>, u32> mesh_of_list_row_;
    std::map<std::pair<u64, u32>, u32> mesh_of_row_;
    std::unordered_map<u64, u32> mesh_of_key_;
    std::unordered_map<u64, const codecs::StaticInstanceAsset*> si_asset_of_model_;
    std::unordered_map<u64, std::optional<std::vector<ElementTextures>>> shadersets_;
    std::map<std::tuple<u64, u64, u32>, u32> material_of_binding_;
    std::unordered_map<u64, u32> texture_of_name_;
    bool geometry_only_{};
    bool occluders_only_{};
    bool read_stock_page_{};
    std::unordered_map<u64, bool> srgb_of_name_;
    std::unordered_map<u64, Vec3> chart_scale_of_nodeid_;
    // Imported models live only in the project: their bodies are read here, never from the corpus.
    std::unordered_map<u64, const model::MeshBody*> project_meshes_;
    std::unordered_map<u64, const model::MaterialBody*> project_materials_;
    std::unordered_map<u64, const model::MaterialEditBody*> project_material_edits_;
    std::unordered_map<u64, const model::TextureBody*> project_textures_;
};

void Gatherer::index_project_resources() {
    for (const model::Resource& r : doc_.resources) {
        const u64 name = static_cast<u64>(r.name);
        if (const auto* mesh = std::get_if<model::MeshBody>(&r.body)) project_meshes_.emplace(name, mesh);
        else if (const auto* material = std::get_if<model::MaterialBody>(&r.body)) project_materials_.emplace(name, material);
        else if (const auto* edit = std::get_if<model::MaterialEditBody>(&r.body)) project_material_edits_.emplace(name, edit);
        else if (const auto* texture = std::get_if<model::TextureBody>(&r.body)) project_textures_.emplace(name, texture);
    }
}

bool Gatherer::read_tables() {
    const model::Resource* si = opaque_named(doc_, codecs::static_instance_emitter().type_name);
    const model::Resource* uv = opaque_named(doc_, codecs::lightmap_uv_emitter().type_name);
    const auto* si_body = si ? std::get_if<model::OpaqueBody>(&si->body) : nullptr;
    const auto* uv_body = uv ? std::get_if<model::OpaqueBody>(&uv->body) : nullptr;
    if (si_body == nullptr || uv_body == nullptr) {
        return fail(refusal("BAKE.GATHER.NO_STATIC_TABLE", "The level has no static-instance table or lightmap UV pool, so "
                                                            "nothing says which props the lightmap holds. Open the project again; if it still has none, "
                                                            "start the map from a game level, which carries both.",
                            std::string(codecs::static_instance_emitter().type_name)));
    }
    Result<std::vector<u8>> table = codecs::static_instance_model_from_body(*si_body);
    Result<std::vector<u8>> pool = codecs::lightmap_uv_model_from_body(*uv_body);
    if (!table.ok() || !pool.ok()) {
        for (const Diagnostic& d : table.diagnostics()) diags_.push_back(d);
        for (const Diagnostic& d : pool.diagnostics()) diags_.push_back(d);
        return fail(refusal("BAKE.GATHER.STATIC_TABLE", "The static-instance table or its UV pool does not read back. Open the project again; if it still fails, the level's files are damaged: restore them from a backup."));
    }
    Result<codecs::StaticInstanceResource> decoded = codecs::decode_static_instance_resource(table.value());
    if (!decoded.ok() || pool.value().size() % 4 != 0) {
        return fail(refusal("BAKE.GATHER.STATIC_TABLE", "The static-instance table does not decode. Open the project again; if it still fails, the level's files are damaged: restore them from a backup."));
    }
    Result<std::optional<codecs::ChartDensity>> recorded = codecs::recorded_chart_density(*uv_body);
    if (!recorded.ok()) {
        for (const Diagnostic& d : recorded.diagnostics()) diags_.push_back(d);
        return false;
    }
    recorded_density_ = recorded.value();
    Result<codecs::DonorCharts> donors = codecs::recorded_donor_charts(*uv_body);
    if (!donors.ok()) {
        for (const Diagnostic& d : donors.diagnostics()) diags_.push_back(d);
        return false;
    }
    donor_charts_ = std::move(donors.value());
    Result<codecs::CarryRecipes> recipes = codecs::recorded_carry_recipes(*uv_body);
    if (!recipes.ok()) {
        for (const Diagnostic& d : recipes.diagnostics()) diags_.push_back(d);
        return false;
    }
    carry_recipes_ = std::move(recipes.value());
    si_ = std::move(decoded.value());
    in_.stock.pool.resize(pool.value().size() / 4);
    std::memcpy(in_.stock.pool.data(), pool.value().data(), pool.value().size());
    for (const codecs::StaticInstanceMesh& row : si_.meshes) {
        in_.stock.meshes.push_back({row.bake_id, row.first_lightmap_vertex, row.lightmap_vertex_count});
    }
    for (const codecs::StaticInstance& row : si_.instances) {
        if (row.word8 != codecs::kNoLightmap) in_.stock.set_count = std::max(in_.stock.set_count, row.word8 + 1);
    }
    return occluders_only_ || read_lit_page();
}

// The page a level's baked statics read differs per level (1-13 on stock). Stock lights exactly one page:
// the one CGLightMap page with textures, which every lit SI asset names.
bool Gatherer::read_lit_page() {
    constexpr std::string_view kLightMapType = "CGLightMapResourceWin10";
    std::vector<u8> bytes;
    if (!sources_.fetch(static_cast<ResourceTypeHash>(type_hash(kLightMapType)), kLevelOwnName, bytes)) {
        return fail(refusal("BAKE.GATHER.LIGHT_MAP", "The level's light map is not in the project, the level or its parent. Open the project again so the "
                                                    "editor finds the level's files.",
                            std::string(kLightMapType)));
    }
    Result<codecs::LightMapResource> map = codecs::read_light_map_resource(bytes);
    if (!map.ok()) {
        for (const Diagnostic& d : map.diagnostics()) diags_.push_back(d);
        return fail(refusal("BAKE.GATHER.LIGHT_MAP", "The level's light map does not decode. Open the project again; if it still fails, the level's files are damaged: restore them from a backup.", std::string(kLightMapType)));
    }
    std::optional<u64> textured;
    bool one_textured = true;
    const auto& pages = map.value().pages;
    for (u64 page = 0; page < pages.size(); ++page) {
        if (pages[page][0] == codecs::kLightMapNoTexture) continue;
        one_textured = one_textured && !textured;
        textured = page;
    }
    if (!one_textured) {
        return fail(refusal("BAKE.GATHER.LIGHT_PAGE", "The level's light map has baked textures on more than one page, so the "
                                                      "bake cannot tell which page to write. Keep the level's shipped lighting; it "
                                                      "cannot be baked again in the editor.", std::string(kLightMapType)));
    }
    std::map<u64, std::vector<u64>> models_on_page;
    for (const codecs::StaticInstanceAsset& a : si_.assets) {
        if (a.lightmap_page != codecs::kNoLightmapPage) models_on_page[a.lightmap_page].push_back(a.model);
    }
    // The props must all read the textured page, or one page when the light map has none.
    const std::optional<u64> named = models_on_page.empty() ? std::nullopt : std::optional<u64>(models_on_page.begin()->first);
    const std::optional<u64> want = textured ? textured : named;
    std::vector<u64> strays;
    std::string stray_pages;
    for (const auto& [page, models] : models_on_page) {
        if (page == *want) continue;
        strays.insert(strays.end(), models.begin(), models.end());
        stray_pages += (stray_pages.empty() ? "" : ", ") + std::to_string(page);
    }
    if (!strays.empty() && !page_check_mutant()) {
        std::string listed;
        for (std::size_t i = 0; i < strays.size() && i < 5; ++i) listed += (i == 0 ? "" : ", ") + hex(strays[i]);
        if (strays.size() > 5) listed += " and " + std::to_string(strays.size() - 5) + " more";
        return fail(refusal("BAKE.GATHER.LIGHT_PAGE",
                            std::to_string(strays.size()) + " prop model(s) read lightmap page " + stray_pages + ", but the level's "
                                "props are lit from page " + std::to_string(*want) + ", so the bake cannot tell which page to write: "
                                + listed + ". Re-place these props, or open the project again to re-point imported models.",
                            hex(strays.front())));
    }
    // A level that was never baked (no textured page, no prop naming one) gets its first empty page, or a new one.
    u64 lit = textured ? *textured : named ? *named : pages.size();
    if (!textured && !named) {
        for (u64 page = 0; page < pages.size(); ++page) {
            if (pages[page][0] == codecs::kLightMapNoTexture) {
                lit = page;
                break;
            }
        }
    }
    if (lit >= codecs::kNoLightmapPage) {
        return fail(refusal("BAKE.GATHER.LIGHT_PAGE", "The level's props name lightmap page " + std::to_string(lit)
                                                          + ", past the last page a light map can hold. Re-place the props, or open the "
                                                          "project again to re-point imported models.", std::string(kLightMapType)));
    }
    lit_page_textures_.fill(codecs::kLightMapNoTexture);
    if (lit < pages.size()) lit_page_textures_ = pages[lit];
    in_.stock.lit_page = static_cast<u32>(lit);
    in_.stock.page_count = std::max(static_cast<u32>(pages.size()), in_.stock.lit_page + 1);
    return true;
}

// A static set to keep its original bake takes the stock lit page's texels, so the page's blocks ride the inputs.
// A page the bake cannot read leaves those statics to be rebaked, named in a warning, rather than refusing the bake.
bool Gatherer::read_stock_page() {
    StockLayout::Page& page = in_.stock.page;
    u32 slices[codecs::kLightMapPageSlots]{};
    std::string why;
    for (u32 slot = 0; slot < codecs::kLightMapPageSlots && why.empty(); ++slot) {
        const u64 name = lit_page_textures_[slot];
        const std::string texture = "The original lightmap texture " + hex(name);
        std::vector<u8> resource, gpu;
        const Symbol64 symbol{name};
        if (name == codecs::kLightMapNoTexture || !sources_.fetch(static_cast<ResourceTypeHash>(type_hash(kTextureType)), symbol, resource)
            || !sources_.fetch_payload(kTexturePayloadBucket, symbol, gpu)) {
            why = texture + " is not in the level";
            continue;
        }
        codecs::TextureReader reader;
        std::string error;
        if (!reader.decode(resource, gpu, error)) {
            why = texture + " does not decode (" + error + ")";
            continue;
        }
        const codecs::TextureResource& res = reader.resource();
        const std::string unread = take_stock_page_slot(slot, res.dds.dxgi_format, res.images, res.payload, page, slices[slot]);
        if (!unread.empty()) why = texture + " " + unread;
    }
    const u32 sets = slices[1];
    if (why.empty() && (sets == 0 || slices[2] != sets || slices[3] != sets || slices[4] != sets || slices[0] % sets != 0
                        || (slices[0] / sets != 4 && slices[0] / sets != 5)))
        why = "The original lightmap page's textures disagree on its set count";
    if (why.empty()) {
        page.sets = sets;
        page.gi_slices = slices[0] / sets;
        return true;
    }
    page = {};
    std::vector<u64> kept;
    for (const BakeInstance& inst : in_.instances)
        if ((inst.flags & kKeepStock) != 0) kept.push_back(static_cast<u64>(inst.nodeid));
    std::string text = why + ", so the bake cannot keep the game's original bake: ";
    if (kept.empty()) {
        text += "it lights every static instead.";
    } else {
        std::string listed;
        for (std::size_t i = 0; i < kept.size() && i < 5; ++i) listed += (i == 0 ? "" : ", ") + hex(kept[i]);
        if (kept.size() > 5) listed += " and " + std::to_string(kept.size() - 5) + " more";
        text += "the " + std::to_string(kept.size()) + " static(s) set to keep it are rebaked: " + listed + ".";
    }
    notes_.push_back({Severity::Warning, "BAKE.PIN.STOCK_PAGE", text, {}, {}});
    return true;
}

bool Gatherer::read_scene() {
    const model::Resource* scene = opaque_named(doc_, codecs::scene_emitter().type_name);
    const auto* body = scene ? std::get_if<model::OpaqueBody>(&scene->body) : nullptr;
    if (body == nullptr) {
        return fail(refusal("BAKE.GATHER.NO_SCENE", "The level has no scene resource, so its lights and irradiance "
                                                    "volumes are unknown. Open the project again; if it still has none, start the "
                                                    "map from a game level, which carries one.", std::string(codecs::scene_emitter().type_name)));
    }
    Result<codecs::ScenePlacementModel> model = codecs::scene_model_from_body(*body);
    if (!model.ok()) return fail(refusal("BAKE.GATHER.SCENE", "The scene placement model does not read back. Open the project again; if it still fails, the level's files are damaged: restore them from a backup."));
    scene_model_ = std::move(model.value());
    Result<codecs::SceneResource> decoded = codecs::decode_scene_resource(scene_model_.remainder);
    if (!decoded.ok()) return fail(refusal("BAKE.GATHER.SCENE", "The scene resource does not decode. Open the project again; if it still fails, the level's files are damaged: restore them from a backup."));
    scene_ = std::move(decoded.value());
    import_pose_.reserve(scene_model_.import_poses.size());
    for (const auto& [nodeid, pose] : scene_model_.import_poses) import_pose_.emplace(nodeid, pose);
    return true;
}

const Gatherer::DecodedMesh* Gatherer::mesh_resource(u64 asset) {
    auto [it, fresh] = mesh_resources_.try_emplace(asset);
    if (!fresh) return it->second ? &*it->second : nullptr;
    if (const model::ModelEditBody* edit = project_model_edit(asset)) return derived_mesh_resource(asset, *edit, it->second);
    DecodedMesh m;
    std::string error;
    const Symbol64 name{asset};
    if (!sources_.fetch(static_cast<ResourceTypeHash>(type_hash(kMeshType)), name, m.header)
        || !sources_.fetch_payload(kMeshPayloadBucket, name, m.gpu)) {
        fail(refusal("BAKE.GATHER.MESH", "Model " + hex(asset) + " is in no game level and not in this project, so the bake cannot light it. Delete the props that draw "
                                          "it, or import the model again.", hex(asset)));
        return nullptr;
    }
    it->second.emplace(std::move(m));
    if (!it->second->reader.decode(it->second->header, it->second->gpu, error)) {
        fail(refusal("BAKE.GATHER.MESH", "Model " + hex(asset) + " does not decode: " + error, hex(asset)));
        it->second.reset();
        return nullptr;
    }
    return &*it->second;
}

const model::ModelEditBody* Gatherer::project_model_edit(u64 asset) const {
    for (const model::Resource& r : doc_.resources) {
        if (r.kind == model::ResourceKind::ModelEdit && static_cast<u64>(r.name) == asset) return std::get_if<model::ModelEditBody>(&r.body);
    }
    return nullptr;
}

// A ModelEdit draws what derive_model makes from its root: the bytes the preview draws and the export ships.
const Gatherer::DecodedMesh* Gatherer::derived_mesh_resource(u64 asset, const model::ModelEditBody& edit, std::optional<DecodedMesh>& slot) {
    const Symbol64 root = edit.base;
    std::vector<u8> header, gpu;
    if (!sources_.fetch(static_cast<ResourceTypeHash>(type_hash(kMeshType)), root, header) || !sources_.fetch_payload(kMeshPayloadBucket, root, gpu)) {
        fail(refusal("BAKE.GATHER.MESH", "Model " + hex(asset) + " is a copy of " + hex(static_cast<u64>(root)) + ", which the level does not hold.",
                     hex(asset)));
        return nullptr;
    }
    if (texture_base_sha(header, gpu) != edit.base_sha) {
        fail(refusal("BAKE.GATHER.MODEL_STALE",
                     "Model " + hex(asset) + " is a copy of a game model that has changed since; make the prop unique again.", hex(asset)));
        return nullptr;
    }
    Result<codecs::DerivedModel> derived = codecs::derive_model(edit, header, gpu, asset);
    if (!derived.has_value()) {
        for (const Diagnostic& d : derived.diagnostics()) diags_.push_back(d);
        fail(refusal("BAKE.GATHER.MESH", "Model " + hex(asset) + " cannot be derived from its root.", hex(asset)));
        return nullptr;
    }
    slot.emplace();
    slot->header = std::move(derived.value().bytes.header);
    slot->gpu = std::move(derived.value().bytes.gpu);
    std::string error;
    if (!slot->reader.decode(slot->header, slot->gpu, error)) {
        fail(refusal("BAKE.GATHER.MESH", "Derived model " + hex(asset) + " does not decode: " + error, hex(asset)));
        slot.reset();
        return nullptr;
    }
    return &*slot;
}

// A cut instance shares its atlas texels with the parts it was cut from while it stands where it was cut, so
// it bakes seamlessly into them; once moved those texels describe the old place, and it is charted afresh.
bool Gatherer::moved_since_carried(u64 nodeid, const model::Actor& actor) const {
    const auto recipe = carry_recipes_.find(nodeid);
    return recipe != carry_recipes_.end() && std::memcmp(&recipe->second.pose, &actor.transform, sizeof(Trs)) != 0;
}

u32 Gatherer::texture_index(u64 name) {
    if (name == 0 || geometry_only_) return kNoIndex;
    if (const auto it = texture_of_name_.find(name); it != texture_of_name_.end()) return it->second;
    texture_of_name_.emplace(name, kNoIndex);
    if (const auto project = project_textures_.find(name); project != project_textures_.end()) {
        return project_texture_index(name, *project->second);
    }
    std::vector<u8> resource, gpu;
    const Symbol64 symbol{name};
    if (!sources_.fetch(static_cast<ResourceTypeHash>(type_hash(kTextureType)), symbol, resource)
        || !sources_.fetch_payload(kTexturePayloadBucket, symbol, gpu)) {
        return untextured(refusal("BAKE.GATHER.TEXTURE", "Texture " + hex(name) + " is in no game level and not in this project. Give the "
                                                           "material another texture, or import the texture again.", hex(name)));
    }
    codecs::TextureReader reader;
    std::string error;
    if (!reader.decode(resource, gpu, error)) {
        return untextured(refusal("BAKE.GATHER.TEXTURE", "Texture " + hex(name) + " does not decode: " + error, hex(name)));
    }
    const codecs::TextureResource& res = reader.resource();
    // Images run largest resident level first; the bake reads the first that fits, else the smallest it has.
    const codecs::TextureImage* image = nullptr;
    for (std::size_t i = 0; i < res.images.size(); ++i) {
        const codecs::TextureImage& candidate = res.images[i];
        if (candidate.slice != 0 || candidate.depth != 1) continue;
        image = &candidate;
        if (std::max(candidate.width, candidate.height) <= kMaxBakeTextureSize) break;
    }
    if (image == nullptr) {
        return untextured(refusal("BAKE.GATHER.TEXTURE", "Texture " + hex(name) + " has no resident 2-D level.", hex(name)));
    }
    BakeTexture t;
    t.key = name;
    t.width = image->width;
    t.height = image->height;
    t.srgb = res.srgb();
    if (std::optional<Diagnostic> refused = decode_texels(res.dds.dxgi_format, {res.payload.data() + image->offset, image->bytes}, t)) {
        return untextured(std::move(*refused));
    }
    halve_to_bake_size(t);
    return add_texture(name, std::move(t));
}

u32 Gatherer::project_texture_index(u64 name, const model::TextureBody& body) {
    // Mips are stored smallest first; the bake reads the largest that fits.
    const auto fits = std::find_if(body.mips.rbegin(), body.mips.rend(), [](const model::TextureMip& mip) {
        return std::max(mip.width, mip.height) <= kMaxBakeTextureSize;
    });
    if (fits == body.mips.rend()) {
        return untextured(refusal("BAKE.GATHER.TEXTURE", "Texture " + hex(name) + " has no level of 256 texels or less; import it again.",
                                  hex(name)));
    }
    BakeTexture t;
    t.key = name;
    t.width = fits->width;
    t.height = fits->height;
    t.srgb = codecs::dxgi_format_is_srgb(body.dxgi_format);
    if (std::optional<Diagnostic> refused = decode_texels(body.dxgi_format, fits->blocks, t)) {
        return untextured(std::move(*refused));
    }
    // A project texture is edited in place under one name, so its key also names its content.
    t.key = mix64(name ^ content_hash(fits->blocks) ^ body.dxgi_format);
    return add_texture(name, std::move(t));
}

// ER-18: a texture the bake cannot read leaves its slot empty, so the surfaces that use it take their material's
// colour alone. texture_index caches the miss, so each texture warns once.
u32 Gatherer::untextured(Diagnostic d) {
    if (detail::g_gather_texture_refuses) {
        fail(std::move(d));
        return kNoIndex;
    }
    d.severity = Severity::Warning;
    d.message += " Surfaces that use it take their material's colour alone in this bake.";
    notes_.push_back(std::move(d));
    return kNoIndex;
}

u32 Gatherer::add_texture(u64 name, BakeTexture t) {
    const u32 index = static_cast<u32>(in_.textures.size());
    in_.textures.push_back(std::move(t));
    texture_of_name_[name] = index;
    return index;
}

// The renderer's fallback test for an input with no recovered name: is its texture a colour map?
// A texture that is absent or does not decode is not one, as in the renderer.
bool Gatherer::texture_is_srgb(u64 name) {
    if (const auto it = srgb_of_name_.find(name); it != srgb_of_name_.end()) return it->second;
    bool srgb = false;
    if (const auto project = project_textures_.find(name); project != project_textures_.end()) {
        srgb = codecs::dxgi_format_is_srgb(project->second->dxgi_format);
    } else {
        std::vector<u8> resource, gpu;
        codecs::TextureReader reader;
        std::string error;
        const Symbol64 symbol{name};
        srgb = sources_.fetch(static_cast<ResourceTypeHash>(type_hash(kTextureType)), symbol, resource)
               && sources_.fetch_payload(kTexturePayloadBucket, symbol, gpu) && reader.decode(resource, gpu, error)
               && codecs::dxgi_format_is_srgb(reader.resource().dds.dxgi_format);
    }
    srgb_of_name_.emplace(name, srgb);
    return srgb;
}

bool Gatherer::binding_of(u64 model, u32 shaderset_index, std::optional<ShadersetBinding>& out) {
    out.reset();
    const auto asset = si_asset_of_model_.find(model);
    // 0xFFFFFFFF is CGRenderParams' "no shaderset"; the unsigned test catches it. A draw with no row
    // draws what its material binds, as the renderer does.
    if (asset == si_asset_of_model_.end() || shaderset_index >= asset->second->shaderset_row_count) return true;
    const std::size_t at = std::size_t{asset->second->first_shaderset} + shaderset_index;
    if (at >= si_.shadersets.size()) {
        Diagnostic past = refusal("BAKE.GATHER.SHADERSET",
                                  "Model " + hex(model) + " claims shaderset rows past the end of the level's static-instance table.", hex(model));
        if (detail::g_gather_shaderset_refuses) return fail(std::move(past));
        past.message += " Its draws take their materials' own textures in this bake.";
        warn_once(model, std::move(past));
    }
    out = ShadersetBinding{si_.shadersets[at].key, static_cast<u32>(si_.shadersets[at].value & 0xFFFFFFFFu)};
    return true;
}

const ElementTextures* Gatherer::element_textures(const ShadersetBinding& binding) {
    auto [it, fresh] = shadersets_.try_emplace(binding.shaderset);
    if (fresh) {
        std::vector<u8> bytes;
        if (!sources_.fetch(static_cast<ResourceTypeHash>(type_hash(kShaderSetType)), Symbol64{binding.shaderset}, bytes)) {
            return shaderset_gap(refusal("BAKE.GATHER.SHADERSET", "Shaderset " + hex(binding.shaderset)
                                                                      + " is not in the project, the level or its parent.",
                                         hex(binding.shaderset)));
        }
        Result<std::vector<ElementTextures>> decoded = shaderset_texture_defaults(bytes);
        if (!decoded.ok()) {
            return shaderset_gap(refusal("BAKE.GATHER.SHADERSET", "Shaderset " + hex(binding.shaderset) + " does not decode: "
                                                                      + (decoded.diagnostics().empty() ? std::string("no reason given")
                                                                                                       : decoded.diagnostics().front().message),
                                         hex(binding.shaderset)));
        }
        it->second = std::move(decoded.value());
    }
    if (!it->second) return nullptr;
    if (binding.element >= it->second->size()) {
        return shaderset_gap(refusal("BAKE.GATHER.SHADERSET", "Shaderset " + hex(binding.shaderset) + " has no element "
                                                                  + std::to_string(binding.element) + ".",
                                     hex(binding.shaderset)));
    }
    return &(*it->second)[binding.element];
}

// ER-18: a shaderset the bake cannot read gives no element defaults: its materials keep the textures they bind
// themselves. A failed fetch or decode is cached, so each shaderset warns once.
const ElementTextures* Gatherer::shaderset_gap(Diagnostic d) {
    if (detail::g_gather_shaderset_refuses) {
        fail(std::move(d));
        return nullptr;
    }
    d.message += " Materials it draws take only the textures they bind themselves in this bake.";
    warn_once(rad_hash_seeded(~0ull, d.message), std::move(d));
    return nullptr;
}

u32 Gatherer::material_index(u64 name, const std::optional<ShadersetBinding>& binding) {
    const auto cache_key = binding ? std::make_tuple(name, binding->shaderset, binding->element) : std::make_tuple(name, u64{0}, ~u32{0});
    if (const auto it = material_of_binding_.find(cache_key); it != material_of_binding_.end()) return it->second;
    material_of_binding_.emplace(cache_key, kNoIndex);
    const std::size_t mark = diags_.size();
    const auto plain = [&] { return material_of_binding_[cache_key] = plain_material(mark, name, binding); };
    std::vector<u8> bytes;
    u64 authored = 0;
    // §6.13: the material whose fitted emissive scale this one takes. A stock-keyed edit keeps its stock key
    // unmixed, so the scale still matches and its content reaches the bake through the bytes. A copy or a
    // conversion keeps a key of its own but inherits its base's scale.
    std::optional<u64> scale_base;
    std::optional<f32> light_output;
    if (const auto project = project_materials_.find(name); project != project_materials_.end()) {
        if (!author_project_material(name, *project->second, bytes)) return plain();
        authored = content_hash(bytes);
        if (project->second->converted_from) scale_base = static_cast<u64>(*project->second->converted_from);
    } else if (const auto edit = project_material_edits_.find(name); edit != project_material_edits_.end()) {
        if (!lower_project_edit(name, *edit->second, bytes)) return plain();
        scale_base = static_cast<u64>(edit->second->base);
        light_output = edit->second->bake_light_output;
        if (*scale_base != name) authored = content_hash(bytes);
    } else if (!sources_.fetch(static_cast<ResourceTypeHash>(type_hash(kMaterialType)), Symbol64{name}, bytes)) {
        fail(refusal("BAKE.GATHER.MATERIAL", "Material " + hex(name) + " is in no game level and not in this project. Give the prop another "
                                                       "look in Details > Look.", hex(name)));
        return plain();
    }
    Result<codecs::MaterialLaw> law = law_(bytes);
    if (!law.ok()) {
        for (const Diagnostic& d : law.diagnostics()) diags_.push_back(d);
        fail(refusal("BAKE.GATHER.MATERIAL", "Material " + hex(name) + " has no material law.", hex(name)));
        return plain();
    }
    const codecs::MaterialLaw& l = law.value();
    if (!alpha_class(l.blend_mode, l.material_type)) {
        fail(refusal("BAKE.GATHER.MATERIAL",
                     "Material " + hex(name) + " has blend mode " + std::to_string(l.blend_mode) + " (material type "
                         + std::to_string(l.material_type) + "), which the bake has no class for.",
                     hex(name)));
        return kNoIndex;
    }
    const f32 emissive_scale = in_.assignment.emissive_scale * (l.look_scales_emissive ? in_.probe_look.emissive_look_scale : 1.f);
    u64 albedo_tex = l.albedo_tex, emissive_tex = l.emissive_tex;
    if (binding) {
        const ElementTextures* defaults = element_textures(*binding);
        if (defaults == nullptr && detail::g_gather_shaderset_refuses) return kNoIndex;
        // The element binds every texture the material does not override.
        if (defaults != nullptr) {
            if (albedo_tex == 0) albedo_tex = defaults->base_colour;
            for (std::size_t i = 0; albedo_tex == 0 && i < defaults->unrecovered.size(); ++i) {
                if (texture_is_srgb(defaults->unrecovered[i])) albedo_tex = defaults->unrecovered[i];
            }
            if (emissive_tex == 0) emissive_tex = defaults->emissive;
        }
    }
    BakeMaterial m;
    m.key = bake_material_key(name, binding);
    // A project material is edited in place under one name, so its key also names its content.
    if (authored != 0) m.key = mix64(m.key ^ authored);
    m.albedo_factor = {l.albedo_factor.x, l.albedo_factor.y, l.albedo_factor.z};
    m.emissive_factor = {l.emissive_factor.x * emissive_scale, l.emissive_factor.y * emissive_scale,
                         l.emissive_factor.z * emissive_scale};
    m.blend_mode = l.blend_mode;
    m.material_type = l.material_type;
    m.alpha_cutoff = l.alpha_cutoff;
    m.two_sided = l.two_sided;
    m.casts_shadow = l.casts_shadow;
    m.emissive_vertex_colour = l.emissive_vertex_colour;
    m.gi_slices = binding ? shader_gi_slices(binding->shaderset, binding->element) : 0;
    m.shader_known = binding.has_value();
    m.shader_glows = binding && codecs::row_glows(binding->shaderset, binding->element);
    m.resource = name;
    codecs::MaterialReader reader;
    std::string decode_error;
    if (!reader.decode(bytes, decode_error)) {
        fail(refusal("BAKE.GATHER.MATERIAL", "Material " + hex(name) + " does not decode: " + decode_error, hex(name)));
        return plain();
    }
    const BakeUv uv = bake_material_uv(reader.resource(), binding ? shader_uv_scale(binding->shaderset, binding->element) : Vec2{1, 1});
    m.uv_scale = uv.scale;
    m.uv_offset = uv.offset;
    m.albedo_texture = texture_index(albedo_tex);
    m.emissive_texture = texture_index(emissive_tex);
    fold_emissive_layers(l, emissive_scale, m);
    const std::vector<std::pair<u64, Rgb>>& scales = in_.assignment.emissive_scales;
    const u64 scale_key = scale_base ? bake_material_key(*scale_base, binding) : m.key;
    const auto scale = std::lower_bound(scales.begin(), scales.end(), scale_key,
                                        [](const std::pair<u64, Rgb>& e, u64 key) { return e.first < key; });
    const bool solved = scale != scales.end() && scale->first == scale_key;
    m.own_emission = m.emissive_factor;
    m.emissive_factor = bake_emission(m.emissive_factor, solved ? &scale->second : nullptr, light_output);
    m.alpha_texture = texture_index(l.alpha_tex);
    m.game_owned = !project_materials_.contains(name) && !project_material_edits_.contains(name);
    m.light_sheet = passes_light(m) && m.game_owned;
    if (solved && dark_sheet(m)) light_dark_sheet(m, scale->second);
    set_reflectance(m, in_.textures, law_reflectance(in_.assignment));
    const u32 index = static_cast<u32>(in_.materials.size());
    in_.materials.push_back(std::move(m));
    material_of_binding_[cache_key] = index;
    return index;
}

// ER-18: a material the bake cannot read lights its surfaces plain grey instead of refusing the level's bake. What was
// refused since `mark` rides the bake as Warnings, so the stand-in is never silent. An unknown blend mode still refuses:
// that is an engine value the bake has no class for, not a missing material.
u32 Gatherer::plain_material(std::size_t mark, u64 name, const std::optional<ShadersetBinding>& binding) {
    if (diags_.size() <= mark || bake_mutant("material-refuse")) return kNoIndex;
    for (std::size_t i = mark; i < diags_.size(); ++i) {
        Diagnostic d = std::move(diags_[i]);
        d.severity = Severity::Warning;
        if (i + 1 == diags_.size()) d.message += " Its surfaces are lit plain grey in this bake.";
        notes_.push_back(std::move(d));
    }
    diags_.erase(diags_.begin() + static_cast<std::ptrdiff_t>(mark), diags_.end());
    BakeMaterial m;
    m.key = mix64(bake_material_key(name, binding) ^ 0x9E3779B97F4A7C15ULL);   // never the key of the material it stands in for
    m.albedo_factor = {0.5f, 0.5f, 0.5f};
    m.gi_slices = binding ? shader_gi_slices(binding->shaderset, binding->element) : 0;
    m.shader_known = binding.has_value();
    m.resource = name;
    const u32 index = static_cast<u32>(in_.materials.size());
    in_.materials.push_back(std::move(m));
    return index;
}

// Each layer of a layered element samples its own map, but a bake material carries one: it keeps the
// map of the layer that emits most and a factor that gives the sum of every layer's mean emission.
void Gatherer::fold_emissive_layers(const codecs::MaterialLaw& l, f32 emissive_scale, BakeMaterial& m) {
    const auto map_mean = [&](u32 t) { return t == kNoIndex ? 1.f : mean_texture_luminance(in_.textures[t]); };
    Rgb total{};
    u32 dominant = m.emissive_texture;
    f32 dominant_power = -1.f;
    bool layered = false;
    for (const codecs::MaterialLaw::EmissiveLayer& layer : l.emissive_layers) {
        if (layer.emission.x <= 0.f && layer.emission.y <= 0.f && layer.emission.z <= 0.f) continue;
        layered = true;
        const u32 t = layer.tex != 0 ? texture_index(layer.tex) : m.emissive_texture;
        const f32 mean = map_mean(t);
        total = {total.r + layer.emission.x * mean, total.g + layer.emission.y * mean, total.b + layer.emission.z * mean};
        const f32 power = (0.2126f * layer.emission.x + 0.7152f * layer.emission.y + 0.0722f * layer.emission.z) * mean;
        if (power > dominant_power) {
            dominant_power = power;
            dominant = t;
        }
    }
    const f32 dominant_mean = map_mean(dominant);
    if (!layered || dominant_mean <= 0.f) return;
    const f32 k = emissive_scale / dominant_mean;
    m.emissive_texture = dominant;
    m.emissive_factor = {total.r * k, total.g * k, total.b * k};
}

bool Gatherer::author_project_material(u64 name, const model::MaterialBody& body, std::vector<u8>& bytes) {
    std::vector<std::pair<u64, u64>> bindings;
    for (const model::TextureBinding& b : body.bindings) {
        const model::Resource* texture = model::find_resource(doc_, b.texture);
        if (texture == nullptr || texture->kind != model::ResourceKind::Texture) {
            return fail(refusal("BAKE.GATHER.MATERIAL", "Material " + hex(name) + " binds a texture the project does not hold.", hex(name)));
        }
        bindings.emplace_back(static_cast<u64>(b.input_name), static_cast<u64>(texture->name));
    }
    for (const auto& [input, texture] : body.stock_textures) bindings.emplace_back(static_cast<u64>(input), static_cast<u64>(texture));
    const codecs::StockFileRead stock = [this](u64 type, u64 key, std::vector<u8>& out) {
        return sources_.fetch(static_cast<ResourceTypeHash>(type), Symbol64{key}, out);
    };
    const codecs::MaterialFamily* family = nullptr;
    for (const model::Resource& r : doc_.resources) {
        if (r.kind == model::ResourceKind::Material && static_cast<u64>(r.name) == name) family = codecs::document_material_family(doc_, r.id, &stock);
    }
    bytes = codecs::author_material(body, bindings, family);
    return true;
}

bool Gatherer::lower_project_edit(u64 name, const model::MaterialEditBody& edit, std::vector<u8>& bytes) {
    std::vector<u8> stock;
    if (!sources_.fetch(static_cast<ResourceTypeHash>(type_hash(kMaterialType)), edit.base, stock)) {
        return fail(refusal("BAKE.GATHER.MATERIAL", "Material " + hex(name) + " edits " + hex(static_cast<u64>(edit.base))
                                                        + ", which is not in the level or its parent.", hex(name)));
    }
    Result<std::vector<u8>> lowered = lower_document_material_edit(doc_, edit, stock);
    if (!lowered.has_value()) {
        for (const Diagnostic& d : lowered.diagnostics()) diags_.push_back(d);
        return fail(refusal("BAKE.GATHER.MATERIAL", "Material " + hex(name) + "'s edit does not apply to its base.", hex(name)));
    }
    bytes = std::move(lowered.value());
    return true;
}

u32 Gatherer::mesh_index(u64 asset, u32 row) {
    const auto key = std::make_pair(asset, row);
    if (const auto it = mesh_of_row_.find(key); it != mesh_of_row_.end()) return it->second;
    mesh_of_row_.emplace(key, kNoIndex);
    BakeMesh mesh;
    const auto project = project_meshes_.find(asset);
    const bool read = project != project_meshes_.end() ? read_project_mesh(asset, *project->second, mesh)
                                                       : read_corpus_mesh(asset, row, mesh);
    if (!read) return kNoIndex;
    mesh.reads_lightmap = true;
    mesh.key = mesh_content_key(mesh, in_.materials);
    // Identical geometry is one mesh (and one BLAS): the key names the content, not the model row.
    const auto [existing, fresh] = mesh_of_key_.emplace(mesh.key, static_cast<u32>(in_.meshes.size()));
    if (fresh) in_.meshes.push_back(std::move(mesh));
    mesh_of_row_[key] = existing->second;
    return existing->second;
}

// An imported model is one project mesh: its submeshes are its draws, and submesh i takes the
// model's shaderset row i, as document_mesh_closure writes them.
bool Gatherer::read_project_mesh(u64 asset, const model::MeshBody& body, BakeMesh& mesh) {
    mesh.vertex_count = static_cast<u32>(body.positions.size());
    mesh.positions = body.positions;
    if (body.normals.size() == body.positions.size()) mesh.normals = body.normals;
    if (body.tangents.size() == body.positions.size()) mesh.tangents = body.tangents;
    if (body.uv0.size() == body.positions.size()) mesh.uv0 = body.uv0;
    if (body.colors_rgba8.size() == body.positions.size()) mesh.colour0 = body.colors_rgba8;
    const bool in_range = std::all_of(body.indices.begin(), body.indices.end(), [&](u32 i) { return i < mesh.vertex_count; });
    if (body.indices.size() % 3 != 0 || !in_range) {
        return fail(refusal("BAKE.GATHER.MESH", "Imported model " + hex(asset) + "'s triangles index past its vertices.", hex(asset)));
    }
    mesh.indices = body.indices;
    for (u32 s = 0; s < body.submeshes.size(); ++s) {
        const model::MeshSubmesh& sub = body.submeshes[s];
        if (u64{sub.first_index} + sub.index_count > mesh.indices.size()) {
            return fail(refusal("BAKE.GATHER.MESH", "Imported model " + hex(asset) + " has a submesh past its triangles.", hex(asset)));
        }
        const model::Resource* material = model::find_resource(doc_, sub.material);
        const bool held = material != nullptr
                          && (material->kind == model::ResourceKind::Material || material->kind == model::ResourceKind::MaterialEdit);
        std::optional<ShadersetBinding> binding;
        if (!binding_of(asset, s, binding)) return false;
        const std::size_t mark = diags_.size();
        if (!held) {
            fail(refusal("BAKE.GATHER.MATERIAL", "Imported model " + hex(asset) + " draws with a material the project does not hold.",
                         hex(asset)));
        }
        const u32 index = held ? material_index(static_cast<u64>(material->name), binding)
                               : plain_material(mark, static_cast<u64>(asset), binding);
        if (index == kNoIndex) return false;
        mesh.ranges.push_back({sub.first_index, sub.index_count, index});
    }
    return true;
}

void fill_vertices(BakeMesh& mesh, const std::vector<float>& p, const std::vector<float>& n, const std::vector<float>& t,
                   const std::vector<float>& uv, std::vector<u32> colour0) {
    mesh.vertex_count = static_cast<u32>(p.size() / 3);
    mesh.positions.reserve(mesh.vertex_count);
    for (std::size_t v = 0; v < mesh.vertex_count; ++v) mesh.positions.push_back({p[3 * v], p[3 * v + 1], p[3 * v + 2]});
    if (n.size() == p.size()) {
        mesh.normals.reserve(mesh.vertex_count);
        for (std::size_t v = 0; v < mesh.vertex_count; ++v) mesh.normals.push_back({n[3 * v], n[3 * v + 1], n[3 * v + 2]});
    }
    if (t.size() == std::size_t{mesh.vertex_count} * 4) {
        mesh.tangents.reserve(mesh.vertex_count);
        for (std::size_t v = 0; v < mesh.vertex_count; ++v) mesh.tangents.push_back({t[4 * v], t[4 * v + 1], t[4 * v + 2], t[4 * v + 3]});
    }
    if (uv.size() == std::size_t{mesh.vertex_count} * 2) {
        mesh.uv0.reserve(mesh.vertex_count);
        for (std::size_t v = 0; v < mesh.vertex_count; ++v) mesh.uv0.push_back({uv[2 * v], uv[2 * v + 1]});
    }
    if (colour0.size() == mesh.vertex_count) mesh.colour0 = std::move(colour0);
}

bool Gatherer::read_corpus_mesh(u64 asset, u32 row, BakeMesh& mesh) {
    const DecodedMesh* resource = mesh_resource(asset);
    if (resource == nullptr) return false;
    const codecs::MeshResource& res = resource->reader.resource();
    if (row >= res.meshes.size()) {
        return fail(refusal("BAKE.GATHER.MESH", "Model " + hex(asset) + " has no mesh row " + std::to_string(row) + ".", hex(asset)));
    }
    fill_vertices(mesh, resource->reader.positions(row), resource->reader.normals(row), resource->reader.tangents(row),
                  resource->reader.texcoords(row, 0), resource->reader.colours(row, 0));
    mesh.indices = resource->reader.indices(row);
    const codecs::MeshRow& mesh_row = res.meshes[row];
    for (u32 d = mesh_row.draw_first; d < mesh_row.draw_first + mesh_row.draw_count && d < res.draws.size(); ++d) {
        const codecs::MeshDraw& draw = res.draws[d];
        if (draw.material_index >= res.material_names.size()) {
            return fail(refusal("BAKE.GATHER.MESH", "Model " + hex(asset) + " draws with a material it does not name.", hex(asset)));
        }
        std::optional<ShadersetBinding> binding;
        if (!binding_of(asset, draw.shaderset_index, binding)) return false;
        const u32 material = material_index(res.material_names[draw.material_index], binding);
        if (material == kNoIndex) return false;
        mesh.ranges.push_back({draw.first_index, draw.index_count, material});
    }
    return true;
}

bool Gatherer::read_instances() {
    for (const codecs::StaticInstanceAsset& a : si_.assets) si_asset_of_model_.emplace(a.model, &a);
    const CsNameHash sim = codecs::static_instance_system();
    const std::optional<FieldId> asset_field = codecs::record_field_id(sim, "asset");
    if (!asset_field) return fail(refusal("BAKE.GATHER.SCHEMA", "The static-instance record has no asset field."));
    for (const model::Actor& actor : doc_.actors) actor_of_nodeid_.emplace(static_cast<u64>(actor.nodeid), &actor);
    std::unordered_set<u64> kept;
    for (const auto nodeid : doc_.kept_bakes) kept.insert(static_cast<u64>(nodeid));
    const std::unordered_map<u64, u64> sources = codecs::lightmap_row_sources(doc_, si_);

    // Chart scale is the scale the chart was made at: the stock pose for a prop with its own row.
    const auto stock_chart_scale = [&](u64 nodeid, const model::Actor& actor) {
        const auto pose = import_pose_.find(nodeid);
        return column_scale(affine_from_trs(pose != import_pose_.end() ? pose->second : actor.transform));
    };
    const auto push_ref = [&](u64 asset, u32 row, u64 bake_id, UvSource uv, std::vector<Vec2> source_uv) {
        const u32 mesh = mesh_index(asset, row);
        if (mesh == kNoIndex) return false;
        in_.refs.push_back({mesh, bake_id, uv, std::move(source_uv)});
        return true;
    };
    // What the game draws at full detail, for an instance with no lightmap rows to name its meshes.
    const auto push_drawn_rows = [&](u64 asset, u64 nodeid, u32 first_ref) {
        const DecodedMesh* resource = mesh_resource(asset);
        if (resource == nullptr) return false;
        for (const u32 row : resource->reader.resource().rows_for_distance(0.f)) {
            const u32 m = static_cast<u32>(in_.refs.size()) - first_ref;
            if (!push_ref(asset, row, codecs::lightmap_mesh_key(nodeid, m), UvSource::None, {})) return false;
        }
        return true;
    };
    // A prop placed from another level is charted from its charts there, never from the point its
    // span borrows here.
    const auto donor_uvs = [&](u64 bake_id) {
        std::vector<Vec2> uv;
        const auto donor = donor_charts_.find(bake_id);
        if (donor == donor_charts_.end()) return uv;
        uv.reserve(donor->second.size());
        for (const u32 packed : donor->second) uv.push_back(unpack_lightuv(packed));
        return uv;
    };
    const auto stock_uvs = [&](const codecs::StaticInstanceMesh* row) {
        std::vector<Vec2> uv;
        if (row == nullptr || u64{row->first_lightmap_vertex} + row->lightmap_vertex_count > in_.stock.pool.size()) return uv;
        uv.reserve(row->lightmap_vertex_count);
        for (u32 v = 0; v < row->lightmap_vertex_count; ++v) uv.push_back(unpack_lightuv(in_.stock.pool[row->first_lightmap_vertex + v]));
        return uv;
    };
    // A stock prop owns a lightmap row per LOD tier, all at one pose: only the near tier, what the game
    // draws close up, casts, or the coarse shells would bury the fine one's recessed detail.
    const auto mark_lod_occluders = [&](u64 asset, u32 first_ref) {
        const DecodedMesh* resource = mesh_resource(asset);
        if (resource == nullptr) return;
        const std::vector<u32> near_rows = resource->reader.resource().rows_for_distance(0.f);
        for (u32 r = first_ref; r < in_.refs.size(); ++r) {
            const u32 row = r - first_ref;
            in_.refs[r].occluder = std::find(near_rows.begin(), near_rows.end(), row) != near_rows.end();
        }
    };
    // A static with no UVs to borrow is charted by unfolding its surface at its real size, rather than left
    // unbaked and black: every static of a blank (it keeps none of its source
    // level's lightmap rows), a prop carried from another level without its charts, an import that could not
    // be unwrapped, a corpus model no row names. Stock's own unlit statics (word8 -1) and their copies stay
    // unlit, as the game draws them, except on a blank, which has no stock lighting to match.
    const bool blank = codecs::stock_world_removed(doc_);
    std::size_t projected = 0;
    const bool no_projection = projection_mutant();
    const auto stock_draws_unlit = [&](u64 stock_nodeid) { return !blank && !carry_recipes_.contains(stock_nodeid); };
    const auto project_rowless = [&](BakeInstance& inst, bool keep_unlit) {
        if (keep_unlit || no_projection || inst.first_ref == in_.refs.size()) return;
        for (u32 r = inst.first_ref; r < in_.refs.size(); ++r) {
            if (in_.refs[r].uv != UvSource::None) return;
        }
        for (u32 r = inst.first_ref; r < in_.refs.size(); ++r) {
            MeshRef& ref = in_.refs[r];
            ref.uv = UvSource::Unfolded;
            ref.source_uv = unfolded_lightmap_uvs(in_.meshes[ref.mesh], inst.world);
        }
        inst.flags |= kReceiver | kNewInstance;
        ++projected;
    };
    std::unordered_map<u64, u32> word8_of;
    for (const codecs::StaticInstance& row : si_.instances) word8_of.emplace(row.actor, row.word8);

    for (const model::Actor& actor : doc_.actors) {
        const std::optional<Placement> placed = placement_of(actor, sim, *asset_field);
        if (!placed) continue;
        const u64 nodeid = static_cast<u64>(actor.nodeid);
        BakeInstance inst;
        inst.actor = actor.id;
        inst.nodeid = nodeid;
        inst.model = placed->asset;
        inst.world = affine_from_trs(actor.transform);
        inst.flags = kOccluder | kReceiver;
        for (const model::ComponentInstance& c : actor.components)
            if (c.system == sim) {
                inst.colour = row_colour(c);
                inst.light_mask = row_light_mask(c);
            }
        inst.first_ref = static_cast<u32>(in_.refs.size());
        const std::size_t mark = diags_.size();
        const auto source = sources.find(nodeid);
        const auto project = project_meshes_.find(placed->asset);
        bool complete = true;
        bool keep_unlit = false;
        if (project != project_meshes_.end()) {
            // An imported model, or a copy of one: its mesh and its lightmap UVs are the project's own,
            // whatever rows the static-instance table gave it.
            // One its importer could not unwrap has none, and is charted by projection below.
            const model::MeshBody& body = *project->second;
            const bool unwrapped = body.uv1_lightmap.size() == body.positions.size();
            inst.chart_scale = column_scale(inst.world);
            inst.flags |= kNewInstance;
            const u64 key = codecs::lightmap_mesh_key(nodeid, 0);
            complete = unwrapped ? push_ref(placed->asset, 0, key, UvSource::Imported, body.uv1_lightmap)
                                 : push_ref(placed->asset, 0, key, UvSource::None, {});
        } else if (source != sources.end() && source->second == nodeid) {
            const u32 word8 = word8_of.at(nodeid);
            inst.stock_set = word8 == codecs::kNoLightmap ? i16{-1} : static_cast<i16>(word8);
            if (kept.contains(nodeid)) {
                inst.flags |= kKeepStock;
                any_kept_stock_ = true;
            }
            inst.chart_scale = stock_chart_scale(nodeid, actor);
            const std::vector<codecs::StaticInstanceMesh> rows = codecs::lightmap_meshes_of(si_, nodeid);
            if (rows.empty()) {
                // Stock drew it without a lightmap (word8 -1), yet it stood in the stock bake's scene:
                // it casts shadows and emits, and owns no texels.
                inst.flags = kOccluder;
                keep_unlit = stock_draws_unlit(nodeid);
                complete = push_drawn_rows(placed->asset, nodeid, inst.first_ref);
            }
            for (u32 m = 0; m < rows.size() && complete; ++m) {
                std::vector<Vec2> donor = donor_uvs(rows[m].bake_id);
                UvSource kind = donor.empty() ? UvSource::StockSpan : UvSource::DonorLevel;
                if (kind == UvSource::StockSpan && (codecs::rows_are_cloned(actor) || moved_since_carried(nodeid, actor))) {
                    kind = UvSource::SameLevelDuplicate;
                    donor = stock_uvs(&rows[m]);
                }
                if (kind != UvSource::StockSpan) inst.flags |= kNewInstance;
                complete = push_ref(placed->asset, m, rows[m].bake_id, kind, std::move(donor));
            }
            if (complete) mark_lod_occluders(placed->asset, inst.first_ref);
        } else if (source != sources.end()) {
            const model::Actor* from = actor_of_nodeid_.at(source->second);
            inst.chart_scale = stock_chart_scale(source->second, *from);
            inst.flags |= kNewInstance;
            const std::vector<codecs::StaticInstanceMesh> rows = codecs::lightmap_meshes_of(si_, source->second);
            if (rows.empty()) {   // a copy of a rowless stock instance is rowless too
                inst.flags = kOccluder | kNewInstance;
                keep_unlit = stock_draws_unlit(source->second);
                complete = push_drawn_rows(placed->asset, nodeid, inst.first_ref);
            }
            for (u32 m = 0; m < rows.size() && complete; ++m) {
                std::vector<Vec2> uv = donor_uvs(rows[m].bake_id);
                const bool from_donor = !uv.empty();
                if (!from_donor) uv = stock_uvs(&rows[m]);
                const UvSource kind = from_donor ? UvSource::DonorLevel : uv.empty() ? UvSource::None : UvSource::SameLevelDuplicate;
                complete = push_ref(placed->asset, m, codecs::lightmap_mesh_key(nodeid, m), kind, std::move(uv));
            }
            if (complete) mark_lod_occluders(placed->asset, inst.first_ref);
        } else {
            // A corpus model no placed prop owns a row for: it has no lightmap UVs to take.
            inst.chart_scale = column_scale(inst.world);
            inst.flags |= kNewInstance;
            complete = push_drawn_rows(placed->asset, nodeid, inst.first_ref);
        }
        if (!complete) {
            // Export keeps the word8 of a prop that owns its row, so one lit there cannot drop out of the bake.
            const auto word8 = word8_of.find(nodeid);
            const bool keeps_lit_row = source != sources.end() && source->second == nodeid && word8 != word8_of.end()
                                       && word8->second != codecs::kNoLightmap;
            if (!leave_out(actor, placed->asset, mark, keeps_lit_row)) return false;
            in_.refs.erase(in_.refs.begin() + inst.first_ref, in_.refs.end());
            continue;
        }
        project_rowless(inst, keep_unlit);
        inst.ref_count = static_cast<u32>(in_.refs.size()) - inst.first_ref;
        if (codecs::surface_filled_at_runtime(actor)) inst.flags = (inst.flags & ~kOccluder) | kRuntimeSurface;
        in_.instances.push_back(std::move(inst));
    }
    if (projected != 0) {
        notes_.push_back({Severity::Info, "BAKE.GATHER.PROJECTED_CHARTS",
                          std::to_string(projected) + " static props had no lightmap UVs of their own and were charted by projection",
                          {}, {}});
    }
    // A never-baked level's page has no texels for a selective bake to keep, so the bake lights everything.
    const bool stock_page_baked = lit_page_textures_[0] != codecs::kLightMapNoTexture;
    if ((any_kept_stock_ || (read_stock_page_ && stock_page_baked)) && !occluders_only_ && !read_stock_page()) return false;
    return read_rest_models() && read_backdrop() && diags_.empty();
}

// ER-18: a prop whose model cannot be gathered is left out of the bake instead of refusing the level's bake, and what
// was refused since `mark` rides the bake as one Warning naming the prop. Only mesh failures leave a prop out: textures
// and shadersets heal where they are read, and a material with no bake class still refuses. A prop that keeps a lit
// row of its own still refuses, with what to do: export would keep that row lit with no texels behind it.
bool Gatherer::leave_out(const model::Actor& actor, u64 asset, std::size_t mark, bool keeps_lit_row) {
    const std::string prop = actor.name.empty() ? foundation::id_name(static_cast<u64>(actor.nodeid), foundation::IdKind::Actor) : persistence::shown_actor_name(actor.name);
    std::string why;
    for (std::size_t i = mark; i < diags_.size(); ++i) why += (why.empty() ? "" : " ") + diags_[i].message;
    if (why.empty()) {
        const auto known = left_out_why_.find(asset);
        why = known != left_out_why_.end() ? known->second : "Model " + hex(asset) + " cannot be read for the bake.";
    } else {
        left_out_why_.try_emplace(asset, why);
    }
    const bool meshes_only = std::all_of(diags_.begin() + static_cast<std::ptrdiff_t>(mark), diags_.end(),
                                         [](const Diagnostic& d) { return d.code == "BAKE.GATHER.MESH"; });
    if (keeps_lit_row || !meshes_only || detail::g_gather_prop_refuses) {
        if (diags_.size() == mark) diags_.push_back(refusal("BAKE.GATHER.MESH", why, hex(asset)));
        diags_.back().message += " Prop " + prop + " draws it: give the prop another model, or delete it, then bake again.";
        return false;
    }
    diags_.erase(diags_.begin() + static_cast<std::ptrdiff_t>(mark), diags_.end());
    notes_.push_back({Severity::Warning, "BAKE.GATHER.MESH",
                      "Prop " + prop + " is left out of this bake (it gets no baked light and casts no shadow): " + why, prop, {}});
    return true;
}

// Placements the game draws at rest outside CStaticInstance, gathered for any document so authored
// maps light the same way: CInstanceModelCR rows (the goal's highspec meshes, the shown unscripted
// assets) and CModelCR rows (CGMeshListResource models; rigid rows only on an actor no animation poses,
// and none when the row is hidden at rest), as the preview's scene draws them. Occluders and emitters
// with no texels.
bool Gatherer::read_rest_models() {
    const CsNameHash im = codecs::system_of_type("CInstanceModelCRWin10");
    const CsNameHash cmodel = codecs::system_of_type("CModelCRWin10");
    const CsNameHash script = codecs::system_of_type("CScriptCRWin10");
    const CsNameHash anim = codecs::system_of_type("CAnimationCRWin10");
    const auto field = [](CsNameHash system, std::string_view name) -> std::optional<model::FieldRef> {
        if (static_cast<u64>(system) == 0) return std::nullopt;
        Result<model::FieldRef> ref = model::FieldAccess::resolve(system, name);
        return ref.ok() ? std::optional<model::FieldRef>(ref.value()) : std::nullopt;
    };
    const std::optional<model::FieldRef> im_asset = field(im, "asset");
    const std::optional<model::FieldRef> script_asset = field(script, "scriptasset");
    const std::optional<model::FieldRef> model_asset = field(cmodel, "init.modelasset");
    const std::optional<model::FieldRef> base_anim = field(anim, "init.BaseAnimId.name");
    const std::optional<model::FieldRef> setup_anim = field(anim, "init.SetupAnimId.name");
    const auto u64_field = [](const model::ComponentInstance& c, const std::optional<model::FieldRef>& ref) -> u64 {
        const model::FieldValue* value = ref ? model::FieldAccess::read(c, *ref) : nullptr;
        if (value == nullptr) return 0;
        if (const auto* s = std::get_if<Symbol64>(&value->v)) return static_cast<u64>(*s);
        if (const auto* n = std::get_if<u64>(&value->v)) return *n;
        return 0;
    };
    const auto names_asset = [](u64 id) { return id != 0 && id != ~0ull; };

    constexpr u32 kRowMeshBase = 0x10000;   // keeps these refs' keys apart from the actor's static rows
    // A placement's ordinal keys its refs, so placements are numbered in canonical component order: a save writes
    // that order and a reopen reads it back, whatever order an editing session left the components in.
    const bool memory_order = component_order_ignored_by_mutant();
    const auto placement_order = [memory_order](const model::Actor& actor) {
        if (!memory_order) return model::components_in_canonical_order(actor);
        std::vector<const model::ComponentInstance*> in_memory;
        for (const model::ComponentInstance& c : actor.components) in_memory.push_back(&c);
        return in_memory;
    };
    const std::unordered_map<u64, std::array<f32, 4>> tube_colours = tube_rest_colours(doc_);
    const codecs::RestModels rest_models(doc_);
    for (const model::Actor& actor : doc_.actors) {
        bool scripted = false, goal = false, posed = !base_anim || !setup_anim;
        std::array<f32, 4> goal_colour{1, 1, 1, 1};
        for (const model::ComponentInstance& c : actor.components) {
            if (c.system == script) {
                scripted = true;
                if (!goal && u64_field(c, script_asset) == codecs::kGoalScriptAsset) {
                    goal = true;
                    goal_colour = goal_rest_colour(c);
                }
            }
            if (c.system == anim && (names_asset(u64_field(c, base_anim)) || names_asset(u64_field(c, setup_anim)))) posed = true;
        }
        const u64 nodeid = static_cast<u64>(actor.nodeid);
        const bool runtime_surface = codecs::surface_filled_at_runtime(actor);
        u32 ordinal = 0;
        const auto place = [&](u64 asset, const std::vector<u32>& meshes, const std::array<f32, 4>& colour, u16 light_mask, bool constant_probe) {
            BakeInstance inst;
            inst.colour = colour;
            inst.light_mask = light_mask;
            inst.actor = actor.id;
            inst.nodeid = nodeid;
            inst.model = asset;
            inst.world = affine_from_trs(actor.transform);
            inst.chart_scale = column_scale(inst.world);
            inst.flags = runtime_surface ? kRuntimeSurface : kOccluder;
            inst.constant_probe = constant_probe;
            inst.first_ref = static_cast<u32>(in_.refs.size());
            const u32 base = kRowMeshBase * ++ordinal;
            for (u32 m = 0; m < meshes.size(); ++m)
                in_.refs.push_back({meshes[m], codecs::lightmap_mesh_key(nodeid, base + m), UvSource::None, {}});
            inst.ref_count = static_cast<u32>(meshes.size());
            in_.instances.push_back(std::move(inst));
        };
        for (const model::ComponentInstance* component : placement_order(actor)) {
            const model::ComponentInstance& c = *component;
            if (c.system == im && im_asset && static_cast<u64>(c.instance_name) != codecs::kLowspecInstanceModelRow) {
                const u64 asset = u64_field(c, im_asset);
                if (!names_asset(asset) || (!goal && (scripted || !codecs::instance_model_shown_unscripted(actor, asset)))) continue;
                const std::size_t mark = diags_.size();
                const DecodedMesh* resource = mesh_resource(asset);
                std::vector<u32> meshes;
                if (resource != nullptr) {
                    for (const u32 row : resource->reader.resource().rows_for_distance(0.f)) {
                        const u32 mesh = mesh_index(asset, row);
                        if (mesh == kNoIndex) {
                            resource = nullptr;
                            break;
                        }
                        meshes.push_back(mesh);
                    }
                }
                if (resource == nullptr) {
                    if (!leave_out(actor, asset, mark, false)) return false;
                    continue;
                }
                const auto tube = tube_colours.find(nodeid);
                const std::array<f32, 4> colour = goal ? goal_colour : tube != tube_colours.end() ? tube->second : row_colour(c);
                place(asset, meshes, colour, row_light_mask(c), false);
            } else if (c.system == cmodel && model_asset) {
                const u64 asset = u64_field(c, model_asset);
                // A button's model is left out, as it always was: its state scene sets swap as it is used.
                const codecs::ModelRest rest = rest_models.at_rest(actor, c);
                if (!names_asset(asset) || rest == codecs::ModelRest::Hidden || rest == codecs::ModelRest::Button) continue;
                const std::size_t mark = diags_.size();
                const DecodedMeshList* resource = mesh_list_resource(asset);
                std::vector<u32> meshes;
                bool read = resource != nullptr;
                for (u32 row = 0; read && row < resource->reader.resource().meshes.size(); ++row) {
                    const codecs::MeshListResource& res = resource->reader.resource();
                    const u32 vb = res.meshes[row].vertex_buffer;
                    if (!posed && vb < res.vertex_buffers.size() && res.vertex_buffers[vb].skinned()) continue;
                    const u32 mesh = mesh_list_index(asset, row);
                    read = mesh != kNoIndex;
                    if (read && mesh != kNoMesh) meshes.push_back(mesh);
                }
                if (!read) {
                    if (!leave_out(actor, asset, mark, false)) return false;
                    continue;
                }
                if (!meshes.empty()) place(asset, meshes, {1, 1, 1, 1}, kDynamicModelLightMask, true);
            }
        }
    }
    return true;
}

// A glowing row that surrounds every lit instance without reaching between them is the level's sky dome. It would
// shut the sun and the sky's own light out.
static bool surrounds(const std::vector<Vec3>& positions, Vec3 lo, Vec3 hi) {
    Vec3 row_lo{FLT_MAX, FLT_MAX, FLT_MAX}, row_hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    for (const Vec3& p : positions) {
        if (p.x >= lo.x && p.x <= hi.x && p.y >= lo.y && p.y <= hi.y && p.z >= lo.z && p.z <= hi.z) return false;
        row_lo = {std::min(row_lo.x, p.x), std::min(row_lo.y, p.y), std::min(row_lo.z, p.z)};
        row_hi = {std::max(row_hi.x, p.x), std::max(row_hi.y, p.y), std::max(row_hi.z, p.z)};
    }
    return row_lo.x <= lo.x && row_lo.y <= lo.y && row_lo.z <= lo.z && row_hi.x >= hi.x && row_hi.y >= hi.y && row_hi.z >= hi.z;
}

// The stock lightmaps hold a strip's light in its stored vertex colour, without the 2.2 the game draws it with. This
// undoes the 2.2 every baker pass puts on a vertex colour.
static u32 baked_as_stored(u32 rgba8) {
    u32 out = rgba8 & 0xFF000000u;
    for (u32 shift = 0; shift < 24; shift += 8)
        out |= static_cast<u32>(std::lround(255.f * std::pow(static_cast<f32>((rgba8 >> shift) & 0xFFu) / 255.f, 1 / 2.2f))) << shift;
    return out;
}

// The level's backdrop (its scene mesh list) belongs to no actor, yet the game lightmaps every row that names the
// lit page, each by its own TEXCOORD4 in its own set. Those rows are receivers charted where they are; a row with
// a hidden or deleted piece still takes its texels but casts nothing, as the game no longer draws all of it; a row
// whose every piece is deleted is gone from the level. Light strips are its unlit glowing rows: under a law that
// gives them a strength they emit and occlude, and own no texels. A backdrop taken from another level reads that
// level's lightmap, so it is not ours to bake.
bool Gatherer::read_backdrop() {
    if (occluders_only_ || geometry_only_ || !doc_.backdrop_source.level.empty() || backdrop_ignored_by_mutant()) return true;
    DecodedMeshList list;
    const ResourceTypeHash payload_type{kMeshListPayloadBucket};
    if (!sources_.fetch(static_cast<ResourceTypeHash>(type_hash(kMeshListType)), kLevelOwnName, list.header)
        || !(sources_.fetch(payload_type, kLevelOwnName, list.gpu) || sources_.fetch_payload(kMeshListPayloadBucket, kLevelOwnName, list.gpu))
        || list.gpu.empty()) {
        return true;   // a level with no scene mesh list of its own
    }
    list.scene = scene_;
    constexpr u64 kBackdropAsset = 0xBAC4D409'00000000ull;   // keys the level's list apart from any model asset
    auto [slot, fresh] = mesh_lists_.try_emplace(kBackdropAsset);
    if (!fresh) return true;
    slot->second.emplace(std::move(list));
    DecodedMeshList& decoded = *slot->second;
    std::string error;
    if (!decoded.reader.decode(decoded.header, decoded.gpu, error))
        return fail(refusal("BAKE.GATHER.BACKDROP", "The level's backdrop (scene mesh list) does not decode: " + error + ". Open the project again; if it still fails, the level's files are damaged: restore them from a backup."));
    const codecs::MeshListResource& res = decoded.reader.resource();
    std::unordered_set<u32> rows_with_hidden;
    for (const model::BackdropPiece& p : doc_.hidden_backdrop) rows_with_hidden.insert(p.mesh_row);
    // persist::is_deleted's rule (bakes sits below persistence): the deleted list is sorted and unique.
    const auto deleted = [&](u32 row, u32 first_index) {
        return std::ranges::binary_search(doc_.deleted_backdrop, model::BackdropPiece{row, first_index});
    };
    const f32 strip_scale = light_strip_scale(in_.assignment);
    Vec3 lit_lo{FLT_MAX, FLT_MAX, FLT_MAX}, lit_hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    for (const BakeInstance& i : in_.instances) {
        if ((i.flags & kReceiver) == 0) continue;
        const Vec3 at{i.world.m[0][3], i.world.m[1][3], i.world.m[2][3]};
        lit_lo = {std::min(lit_lo.x, at.x), std::min(lit_lo.y, at.y), std::min(lit_lo.z, at.z)};
        lit_hi = {std::max(lit_hi.x, at.x), std::max(lit_hi.y, at.y), std::max(lit_hi.z, at.z)};
    }
    const auto glows = [&](const MaterialRange& range) {
        const Rgb& e = in_.materials[range.material].emissive_factor;
        return e.r > 0.f || e.g > 0.f || e.b > 0.f;
    };
    for (u32 row = 0; row < res.meshes.size(); ++row) {
        const codecs::MeshListRow& r = res.meshes[row];
        const bool on_page = r.lightmap_page == in_.stock.lit_page && r.lightmap_set <= 0xFFu;
        if (!on_page && strip_scale <= 0.f) continue;
        if (!doc_.deleted_backdrop.empty()) {
            const std::vector<u32> pieces = res.distinct_draws(row);
            const auto piece_deleted = [&](u32 draw) { return deleted(row, res.draws[draw].first_index); };
            if (!pieces.empty() && std::ranges::all_of(pieces, piece_deleted) && !deleted_backdrop_kept_by_mutant()) continue;
            if (std::ranges::any_of(pieces, piece_deleted)) rows_with_hidden.insert(row);
        }
        const u32 mesh = mesh_list_index(kBackdropAsset, row);
        if (mesh == kNoIndex) return false;
        if (mesh == kNoMesh) continue;
        const std::vector<float> uv = on_page ? decoded.reader.texcoords(row, 4) : std::vector<float>{};
        const bool lit = on_page && uv.size() == std::size_t{in_.meshes[mesh].vertex_count} * 2;
        if (!lit && (strip_scale <= 0.f || rows_with_hidden.contains(row) || std::ranges::none_of(in_.meshes[mesh].ranges, glows)
                     || surrounds(in_.meshes[mesh].positions, lit_lo, lit_hi))) continue;
        std::vector<Vec2> source(lit ? uv.size() / 2 : 0);
        for (std::size_t v = 0; v < source.size(); ++v) source[v] = {uv[2 * v], uv[2 * v + 1]};
        BakeInstance inst;
        inst.nodeid = backdrop_nodeid(row);
        inst.model = kBackdropAsset;
        inst.world = Affine3x4{{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
        if (lit) {
            inst.flags = rows_with_hidden.contains(row) ? kReceiver : (kOccluder | kReceiver);
            inst.stock_set = static_cast<i16>(r.lightmap_set);
        } else {
            inst.flags = kOccluder | kLightStrip;
            inst.emission_scale = strip_scale;
            for (u32& c : in_.meshes[mesh].colour0) c = baked_as_stored(c);
            // A strip has a strength of its own, so its material does not dim with the level's light sheets.
            for (MaterialRange& range : in_.meshes[mesh].ranges) {
                if (!in_.materials[range.material].light_sheet) continue;
                BakeMaterial own = in_.materials[range.material];
                own.light_sheet = false;
                own.key = mix64(own.key ^ kLightStripsKey);
                range.material = static_cast<u32>(in_.materials.size());
                in_.materials.push_back(std::move(own));
            }
        }
        inst.light_mask = static_cast<u16>(r.scene_set_mask & 0xFFFFu);
        inst.first_ref = static_cast<u32>(in_.refs.size());
        inst.ref_count = 1;
        in_.refs.push_back({mesh, mix64(inst.nodeid), lit ? UvSource::Backdrop : UvSource::None, std::move(source)});
        in_.instances.push_back(std::move(inst));
    }
    return true;
}

const Gatherer::DecodedMeshList* Gatherer::mesh_list_resource(u64 asset) {
    auto [it, fresh] = mesh_lists_.try_emplace(asset);
    if (!fresh) return it->second ? &*it->second : nullptr;
    DecodedMeshList m;
    const Symbol64 name{asset};
    if (!sources_.fetch(static_cast<ResourceTypeHash>(type_hash(kMeshListType)), name, m.header)
        || !sources_.fetch_payload(kMeshListPayloadBucket, name, m.gpu)) {
        fail(refusal("BAKE.GATHER.MESH", "Model " + hex(asset) + " is in no game level and not in this project, so the bake cannot light it. Delete the props that draw "
                                          "it, or import the model again.", hex(asset)));
        return nullptr;
    }
    std::vector<u8> scene;
    if (sources_.fetch(static_cast<ResourceTypeHash>(type_hash(kSceneType)), name, scene)) {
        if (Result<codecs::SceneResource> decoded = codecs::decode_scene_resource(scene); decoded.ok()) m.scene = std::move(decoded.value());
    }
    it->second.emplace(std::move(m));
    std::string error;
    if (!it->second->reader.decode(it->second->header, it->second->gpu, error)) {
        fail(refusal("BAKE.GATHER.MESH", "Model " + hex(asset) + " does not decode: " + error, hex(asset)));
        it->second.reset();
        return nullptr;
    }
    return &*it->second;
}

// One CGMeshListResource row as a bake mesh: its distinct draws (a repeated range is another material
// pass over the same triangles), each bound through the model's scene table as the preview binds it.
// kNoMesh when no draw of the row names a material; kNoIndex on a refusal.
u32 Gatherer::mesh_list_index(u64 asset, u32 row) {
    const auto key = std::make_pair(asset, row);
    if (const auto it = mesh_of_list_row_.find(key); it != mesh_of_list_row_.end()) return it->second;
    mesh_of_list_row_.emplace(key, kNoIndex);
    const DecodedMeshList& list = *mesh_lists_.at(asset);
    const codecs::MeshListReader& reader = list.reader;
    const codecs::MeshListResource& res = reader.resource();
    BakeMesh mesh;
    fill_vertices(mesh, reader.positions(row), reader.normals(row), reader.tangents(row), reader.texcoords(row, 0), reader.colours(row, 0));
    mesh.indices = reader.indices(row);
    if (std::any_of(mesh.indices.begin(), mesh.indices.end(), [&](u32 i) { return i >= mesh.vertex_count; })) {
        fail(refusal("BAKE.GATHER.MESH", "Model " + hex(asset) + " row " + std::to_string(row) + " indexes past its vertices.", hex(asset)));
        return kNoIndex;
    }
    for (const u32 at : res.distinct_draws(row)) {
        const codecs::MeshListDraw& draw = res.draws[at];
        if (draw.index_count == 0 || draw.shaderset_index >= list.scene.table_2888.size()) continue;
        if (draw.prim_type != 4 || u64{draw.first_index} + draw.index_count > mesh.indices.size()) {
            fail(refusal("BAKE.GATHER.MESH", "Model " + hex(asset) + " row " + std::to_string(row) + " has a draw that is not a triangle list inside its indices.", hex(asset)));
            return kNoIndex;
        }
        const u8* record = list.scene.table_2888[draw.shaderset_index].data();
        u64 shaderset = 0;
        u32 element = 0, material_row = 0;
        std::memcpy(&shaderset, record, 8);
        std::memcpy(&element, record + 16, 4);
        std::memcpy(&material_row, record + 20, 4);
        if (material_row >= list.scene.symbols_2832.size()) continue;
        std::optional<ShadersetBinding> binding;
        if (shaderset != 0) binding = ShadersetBinding{shaderset, element};
        const u32 material = material_index(list.scene.symbols_2832[material_row], binding);
        if (material == kNoIndex) return kNoIndex;
        mesh.ranges.push_back({draw.first_index, draw.index_count, material});
    }
    if (mesh.ranges.empty()) {
        mesh_of_list_row_[key] = kNoMesh;
        return kNoMesh;
    }
    mesh.reads_lightmap = true;
    mesh.key = mesh_content_key(mesh, in_.materials);
    const auto [existing, fresh] = mesh_of_key_.emplace(mesh.key, static_cast<u32>(in_.meshes.size()));
    if (fresh) in_.meshes.push_back(std::move(mesh));
    mesh_of_list_row_[key] = existing->second;
    return existing->second;
}

// A spot or point the game adds live, which a fitted law bakes whole because the level's stock lightmap holds it.
static bool is_baked_live_lamp(const BakeLight& l) noexcept {
    return l.kind != LightKind::Directional && (l.usage & kLightUsageRuntime) != 0 && l.rule.route == LightRoute::InGi;
}

bool Gatherer::read_lights() {
    Result<RoutedLights> routed = route_document_lights(doc_, in_.assignment);
    if (!routed.ok()) {
        for (const Diagnostic& d : routed.diagnostics()) diags_.push_back(d);
        return false;
    }
    for (const Diagnostic& d : routed.diagnostics()) notes_.push_back(d);
    in_.lights = std::move(routed.value().lights);
    const f32 lamp_scale = live_lamp_scale(in_.assignment);
    for (BakeLight& l : in_.lights)
        if (is_baked_live_lamp(l)) l.intensity *= lamp_scale;
    const std::vector<std::pair<u32, LightRule>>& overrides = routed.value().overrides;
    u32 dirocc_lights = 0;
    for (const BakeLight& l : in_.lights) dirocc_lights += l.rule.route == LightRoute::RuntimeDirOcc ? 1u : 0u;
    // BK6a T-D4 / BK5a: dyson's only directional light carries no kSunLightFlag (flags 0x3a15f), yet its
    // stock DirOcc is that light's visibility. A level with no sun-flagged light takes its first baked
    // directional light (row order, no override) as the sun.
    const auto has_override = [&](u32 row) {
        return std::any_of(overrides.begin(), overrides.end(), [row](const auto& o) { return o.first == row; });
    };
    const bool sun_flagged = std::any_of(in_.lights.begin(), in_.lights.end(),
                                         [](const BakeLight& l) { return (l.flags & kSunLightFlag) != 0; });
    if (dirocc_lights == 0 && !sun_flagged && in_.assignment.directional.route == LightRoute::RuntimeDirOcc) {
        for (BakeLight& l : in_.lights) {
            if (l.kind != LightKind::Directional || !l.baked || has_override(l.row)) continue;
            l.rule = in_.assignment.directional;
            dirocc_lights = 1;
            break;
        }
    }
    if (std::optional<Diagnostic> moved = keep_brightest_dir_occ(in_.lights, in_.assignment)) {
        if (moved->severity == Severity::Blocking) return fail(std::move(*moved));
        notes_.push_back(std::move(*moved));
    }
    return true;
}

bool Gatherer::read_volumes() {
    if (scene_.irradiance_volumes.empty()) return true;
    Result<codecs::IrradianceVolumesData> data = codecs::decode_irradiance_volumes(scene_.irradiance_volumes);
    // Volumes the bake cannot read are left as the level ships them: the lightmaps bake without them.
    const auto unread = [&](std::string why) {
        if (gather_heals_off_by_mutant()) return fail(refusal("BAKE.GATHER.VOLUMES", std::move(why)));
        in_.volumes.clear();
        notes_.push_back({Severity::Warning, "BAKE.GATHER.VOLUMES",
                          why + " Players and moving objects keep the level's original lighting; the lightmaps are baked as usual.", {}, {}});
        return true;
    };
    if (!data.ok()) {
        if (gather_heals_off_by_mutant())
            for (const Diagnostic& d : data.diagnostics()) diags_.push_back(d);
        return unread("The level's irradiance volumes (the lighting for players and moving objects) do not decode.");
    }
    for (u32 i = 0; i < data.value().volumes.size(); ++i) {
        const codecs::IrradianceVolume& v = data.value().volumes[i];
        const auto count = [](f32 half, f32 step) {
            return step > 0.f ? static_cast<u32>(std::floor(2.f * (std::fabs(half) - 0.01f) / step)) + 1u : 0u;
        };
        VolumeSpec spec;
        spec.index = i;
        spec.box = Obb{v.center, v.rotation, v.half_extents};
        spec.step = {v.xstep, v.ystep, v.zstep};
        spec.nx = count(v.half_extents.x, v.xstep);
        spec.ny = count(v.half_extents.y, v.ystep);
        spec.nz = count(v.half_extents.z, v.zstep);
        if (u64{spec.nx} * spec.ny * spec.nz != v.samplecount) {
            return unread("Irradiance volume " + std::to_string(i) + " holds " + std::to_string(v.samplecount) + " probes, not the "
                          + std::to_string(u64{spec.nx} * spec.ny * spec.nz) + " its box and spacing give.");
        }
        spec.primary_light_type = v.primarylighttype;
        spec.light_ref = v.dirlightidx;
        spec.shadow_bake = v.shadowbake != 0;
        spec.ignore_dynamic = v.ignoredynamic != 0;
        std::memcpy(spec.row.data(), &v, spec.row.size());
        const u64 first = v.sampleoffset / sizeof(codecs::IrradianceSample);
        if (v.sampleoffset % sizeof(codecs::IrradianceSample) == 0 && first + v.samplecount <= data.value().samples.size()) {
            const auto* bits = reinterpret_cast<const u16*>(data.value().samples.data() + first);
            spec.stock_samples.assign(bits, bits + v.samplecount * 12);
        }
        in_.volumes.push_back(spec);
    }
    // A level whose PVS is missing or does not decode keeps every probe inside (the pre-VOL-PARITY law). A
    // blank map's stock PVS is the source level's and is dropped at export, so it bounds nothing here.
    const model::Resource* pvs = in_.blank_map ? nullptr : opaque_named(doc_, codecs::visibility_emitter().type_name);
    if (pvs != nullptr) {
        const auto* body = std::get_if<model::OpaqueBody>(&pvs->body);
        Result<std::vector<u8>> bytes = body ? codecs::visibility_model_from_body(*body) : Result<std::vector<u8>>(std::vector<u8>{});
        Result<codecs::VisibilityResource> decoded =
            bytes.ok() && !bytes.value().empty() ? codecs::decode_visibility_resource(bytes.value()) : Result<codecs::VisibilityResource>(std::vector<Diagnostic>{});
        if (decoded.has_value()) {
            const codecs::VisibilityResource& v = decoded.value();
            for (std::size_t i = 0; i < v.volumes.size() && i < v.grids.size(); ++i)
                if (v.grids[i].x != 0 && v.grids[i].y != 0 && v.grids[i].z != 0)
                    in_.visibility_volumes.push_back(Obb{v.volumes[i].centre, v.volumes[i].rotation, v.volumes[i].half});
        }
    }
    return true;
}

// An authored set keeps the level's own tables as author_probe_tables' base; a from-scratch level has none.
bool Gatherer::read_probes() {
    std::vector<u8> bytes;
    const auto type = static_cast<ResourceTypeHash>(type_hash(kProbeType));
    const bool fetched = sources_.fetch(type, kLevelOwnName, bytes);
    Result<codecs::ReflectionProbeResource> probes = fetched ? codecs::decode_probe_resource(bytes)
                                                             : Result<codecs::ReflectionProbeResource>(std::vector<Diagnostic>{});
    if (probes.ok()) in_.probe_base = probes.value();
    if (const model::ProbeSetBody* authored = document_probe_set(doc_)) {
        ProbeSet set = probe_set_from_body(*authored);
        // Kept here, before the capture: every later reader of the count (the capture, encode_probes' cube check,
        // the tables, the export's static probe words) then sees the same 256.
        const std::size_t n = set.probes.size();
        if (n > codecs::kMaxReflectionProbes && !detail::g_probe_too_many_refuses) {
            set.probes.resize(codecs::kMaxReflectionProbes);
            set.parallax.resize(codecs::kMaxReflectionProbes);
            notes_.push_back({Severity::Warning, "BAKE.PROBE.TOO_MANY",
                              "The level has " + std::to_string(n) + " reflection probes; the game reads at most "
                                  + std::to_string(codecs::kMaxReflectionProbes) + " (one byte picks the cube), so this bake "
                                  "captures the first " + std::to_string(codecs::kMaxReflectionProbes) + " and leaves out the last "
                                  + std::to_string(n - codecs::kMaxReflectionProbes) + ". Delete probes to choose which stay.",
                              std::string(kProbeType), {}});
        }
        in_.probes = std::move(set.probes);
        in_.probe_parallax = std::move(set.parallax);
        return true;
    }
    if (!fetched || !probes.ok()) {
        if (gather_heals_off_by_mutant()) {
            if (!fetched)
                return fail(refusal("BAKE.GATHER.PROBES", "The level's reflection probes are not in the project, the level or "
                                                          "its parent.", std::string(kProbeType)));
            for (const Diagnostic& d : probes.diagnostics()) diags_.push_back(d);
            return fail(refusal("BAKE.GATHER.PROBES", "The level's reflection probes do not decode.", std::string(kProbeType)));
        }
        // Baked as a level with no probes: its objects reflect the sky until probes are fitted.
        notes_.push_back({Severity::Warning, "BAKE.GATHER.PROBES",
                          std::string("The level's reflection probes ") + (fetched ? "do not read" : "are missing")
                              + ", so the bake treats it as a level with none. Lighting options > Place reflection points for me makes new ones.",
                          std::string(kProbeType), {}});
        return true;
    }
    ProbeSet set = stock_probe_set(probes.value());
    in_.probe_set_is_stock = true;
    in_.probes = std::move(set.probes);
    in_.probe_parallax = std::move(set.parallax);
    return true;
}

// The level's PVS volumes bound where players can be. A blank map ships the all-visible PVS (no volumes),
// and a PVS that does not read leaves the list empty, which judges every static.
void Gatherer::read_playable() {
    if (in_.blank_map) return;
    const model::Resource* pvs = opaque_named(doc_, codecs::visibility_emitter().type_name);
    const auto* body = pvs ? std::get_if<model::OpaqueBody>(&pvs->body) : nullptr;
    if (body == nullptr) return;
    const Result<std::vector<u8>> bytes = codecs::visibility_model_from_body(*body);
    if (!bytes.has_value()) return;
    const Result<codecs::VisibilityResource> decoded = codecs::decode_visibility_resource(bytes.value());
    if (!decoded.has_value()) return;
    for (const codecs::VisibilityBox& v : decoded.value().volumes) in_.playable.push_back({v.centre, v.rotation, v.half});
}

// 4.6 orders: instances by nodeid (stable across save + open), meshes/materials/textures by key. Indices are remapped after.
void Gatherer::finish_order() {
    const auto order_of = [](const auto& items) {
        std::vector<u32> order(items.size());
        for (u32 i = 0; i < order.size(); ++i) order[i] = i;
        std::sort(order.begin(), order.end(), [&items](u32 a, u32 b) { return items[a].key < items[b].key; });
        std::vector<u32> new_index(items.size());
        for (u32 i = 0; i < order.size(); ++i) new_index[order[i]] = i;
        return std::make_pair(order, new_index);
    };
    const auto permute = [](auto& items, const std::vector<u32>& order) {
        std::remove_reference_t<decltype(items)> sorted;
        sorted.reserve(items.size());
        for (const u32 i : order) sorted.push_back(std::move(items[i]));
        items = std::move(sorted);
    };
    const auto remap = [](u32& index, const std::vector<u32>& new_index) {
        if (index != kNoIndex) index = new_index[index];
    };
    const auto [texture_order, texture_index] = order_of(in_.textures);
    const auto [material_order, material_index] = order_of(in_.materials);
    const auto [mesh_order, mesh_index] = order_of(in_.meshes);
    for (BakeMaterial& m : in_.materials) {
        remap(m.albedo_texture, texture_index);
        remap(m.emissive_texture, texture_index);
        remap(m.alpha_texture, texture_index);
    }
    for (BakeMesh& mesh : in_.meshes) {
        for (MaterialRange& r : mesh.ranges) remap(r.material, material_index);
    }
    for (MeshRef& ref : in_.refs) remap(ref.mesh, mesh_index);
    permute(in_.textures, texture_order);
    permute(in_.materials, material_order);
    permute(in_.meshes, mesh_order);
    // An actor may hold a static row and instance-model rows: its model breaks the tie.
    std::stable_sort(in_.instances.begin(), in_.instances.end(),
                     [](const BakeInstance& a, const BakeInstance& b) { return std::tie(a.nodeid, a.model) < std::tie(b.nodeid, b.model); });
    // Refs follow the instances too: they were appended in document order, which a save and reopen can
    // change, and the key and the chart plan's ref indices must be the same on every open of one map.
    std::vector<MeshRef> refs;
    refs.reserve(in_.refs.size());
    for (BakeInstance& inst : in_.instances) {
        const u32 first = static_cast<u32>(refs.size());
        for (u32 r = inst.first_ref; r < inst.first_ref + inst.ref_count; ++r) refs.push_back(std::move(in_.refs[r]));
        inst.first_ref = first;
    }
    in_.refs = std::move(refs);
}

// The engine lights a model from the CGLightMap page its asset row names, and each draw's pixel shader
// reads that page's GI array at its own k (slice = k * set + i). One page therefore serves one k: the
// level's page keeps the k of the level's own props, and props whose shaders read the other k get a
// page of their own (the chart plan keeps their sets apart). A model is on one page, so one instance
// cannot mix k; a mesh that reads no GI, or that only rowless instances draw, takes the level's k, which it
// never reads.
bool Gatherer::assign_gi_encoding() {
    std::vector<u8> received(in_.meshes.size(), 0);
    for (const BakeInstance& b : in_.instances) {
        if ((b.flags & kReceiver) == 0) continue;
        for (u32 r = b.first_ref; r < b.first_ref + b.ref_count; ++r) received[in_.refs[r].mesh] = 1;
    }
    std::vector<u8> slices(in_.meshes.size(), 0);
    for (std::size_t i = 0; i < in_.meshes.size(); ++i) {
        if (!received[i]) continue;
        for (const MaterialRange& r : in_.meshes[i].ranges) {
            const u8 k = r.material < in_.materials.size() ? in_.materials[r.material].gi_slices : 0;
            if (k == 0) continue;
            if (slices[i] != 0 && slices[i] != k) {
                return fail(refusal("BAKE.GATHER.GI_ENCODING",
                                    "Mesh " + hex(in_.meshes[i].key) + " draws with shaders that read the GI lightmap as both 4 and 5 "
                                    "slices per set; one lightmap page cannot serve both. Give the props that draw it "
                                    "materials of one kind, or delete them.", hex(in_.meshes[i].key)));
            }
            slices[i] = k;
        }
    }
    u32 level_votes[6] = {}, all_votes[6] = {};
    for (const BakeInstance& b : in_.instances) {
        if ((b.flags & kReceiver) == 0) continue;
        u8 k = 0;
        for (u32 r = b.first_ref; r < b.first_ref + b.ref_count; ++r) {
            const u8 mesh_k = slices[in_.refs[r].mesh];
            if (mesh_k == 0) continue;
            if (k != 0 && k != mesh_k) {
                return fail(refusal("BAKE.GATHER.GI_ENCODING",
                                    "Model " + hex(b.model) + " draws with shaders that read the GI lightmap as both 4 and 5 "
                                    "slices per set; its instances read one lightmap page, which cannot serve both. Give "
                                    "its props materials of one kind, or delete them.", hex(b.model)));
            }
            k = mesh_k;
        }
        ++all_votes[k];
        if ((b.flags & kNewInstance) == 0) ++level_votes[k];
    }
    const u32* votes = level_votes[4] + level_votes[5] != 0 ? level_votes : all_votes;
    if (votes[4] + votes[5] != 0) in_.encoding = votes[5] > votes[4] ? GiEncodingKind::Five : GiEncodingKind::Four;
    for (std::size_t i = 0; i < in_.meshes.size(); ++i) {
        in_.meshes[i].encoding = slices[i] == 0 ? in_.encoding : slices[i] == 5 ? GiEncodingKind::Five : GiEncodingKind::Four;
    }
    return true;
}

Result<BakeInputs> Gatherer::run(const BakeSettings& settings, const LightAssignment& assignment) {
    Status valid = validate(assignment);
    if (!valid.ok()) return Result<BakeInputs>(std::vector<Diagnostic>(valid.diagnostics().begin(), valid.diagnostics().end()));
    in_.quality = settings.quality;
    geometry_only_ = settings.geometry_only;
    occluders_only_ = settings.occluders_only;
    read_stock_page_ = settings.read_stock_page;
    in_.final_quality = settings.final_quality;
    in_.preset = preset_for(settings.quality, settings.final_quality);
    in_.assignment = assignment;
    if (const u32 bounces = custom_bounces(settings.final_quality); bounces != 0) in_.assignment.bounces = bounces;
    if (is_derived_row(assignment) || is_template_row(assignment)) {
        // the fit's own ambient, as baked when it was fitted
    } else if (const std::optional<Rgb> environment = environment_radiance(doc_)) {
        in_.assignment.ambient_radiance = *environment;
    } else {
        const f32 sky = sky_scale(assignment.sky_law, sky_inputs(doc_));
        in_.assignment.ambient_radiance = {assignment.ambient_radiance.r * sky, assignment.ambient_radiance.g * sky,
                                           assignment.ambient_radiance.b * sky};
    }
    in_.probe_look = probe_look_terms(doc_);
    in_.backdrop = backdrop_fingerprint(doc_);
    in_.blank_map = codecs::stock_world_removed(doc_);
    index_project_resources();
    const bool ok = read_tables() && read_scene() && read_instances() && read_lights() && read_volumes() && read_probes();
    if (!ok || !diags_.empty()) return Result<BakeInputs>(std::move(diags_));
    if (const f32 sheets = light_sheet_scale(in_.assignment); sheets != 1.f)
        for (BakeMaterial& m : in_.materials)
            if (m.light_sheet && !m.law_glow)
                m.emissive_factor = {m.emissive_factor.r * sheets, m.emissive_factor.g * sheets, m.emissive_factor.b * sheets};
    if (settings.final_quality.volume_lights) {
        const std::vector<BakeLight> cells = volume_emitters(codecs::volumetric_lights_of(scene_.volumes_56), static_cast<u32>(in_.lights.size()));
        in_.lights.insert(in_.lights.end(), cells.begin(), cells.end());
    }
    read_playable();
    finish_order();
    if (!assign_gi_encoding()) return Result<BakeInputs>(std::move(diags_));

    // A blank map's new charts follow its source level's density: the one it records, else the caller
    // measures the source level. The stock pieces a blank map keeps (the arena's goal surround) are a
    // handful of rows, not the level's density.
    const StockChartMetrics metrics = in_.blank_map ? StockChartMetrics{} : measure_stock_charts(in_);
    if (metrics.rows_measured != 0) {
        in_.stock.texels_per_metre = metrics.texels_per_metre;
        in_.stock.pad_texels = metrics.pad_texels;
    } else if (recorded_density_) {
        in_.stock.texels_per_metre = recorded_density_->texels_per_metre;
        in_.stock.pad_texels = recorded_density_->pad_texels;
    }
    // Only the caller holds the stock fingerprints; until it says otherwise nothing here is stock.
    in_.stock_state = {};
    in_.keys = bake_keys(in_);
    Result<BakeInputs> out(std::move(in_));
    for (Diagnostic& d : notes_) out.add(std::move(d));
    return out;
}

}  // namespace

std::optional<Diagnostic> keep_brightest_dir_occ(std::vector<BakeLight>& lights, const LightAssignment& assignment) {
    const auto brightness = [](const BakeLight& l) { return (0.2126f * l.colour.r + 0.7152f * l.colour.g + 0.0722f * l.colour.b) * l.intensity; };
    BakeLight* kept = nullptr;
    u32 claims = 0;
    for (BakeLight& l : lights) {
        if (l.rule.route != LightRoute::RuntimeDirOcc) continue;
        ++claims;
        if (kept == nullptr || brightness(l) > brightness(*kept)) kept = &l;
    }
    if (claims <= 1) return std::nullopt;
    if (gather_heals_off_by_mutant()) {
        return Diagnostic{Severity::Blocking, "BAKE.ASSIGNMENT", std::to_string(claims) + " lights in this level use the baked "
                          "directional shadow (two sun-flagged lights, or an override beside the sun); at most one can.", "LightAssignment", {}};
    }
    std::string moved;
    for (BakeLight& l : lights) {
        if (l.rule.route != LightRoute::RuntimeDirOcc || &l == kept) continue;
        LightRule runtime = l.kind == LightKind::Directional ? assignment.secondary_directional : LightRule{LightRoute::RuntimeOnly, l.rule.bounce_in_gi};
        if (runtime.route == LightRoute::RuntimeDirOcc) runtime.route = LightRoute::RuntimeOnly;
        l.rule = runtime;
        moved += (moved.empty() ? "" : ", ") + std::to_string(l.row);
    }
    return Diagnostic{Severity::Warning, "BAKE.ASSIGNMENT",
                      std::to_string(claims) + " lights claim the baked sun shadow, and the game bakes one: light " + std::to_string(kept->row)
                          + " (the brightest) keeps it; light(s) " + moved + " light at runtime without a baked shadow.",
                      "LightAssignment", {}};
}

u64 backdrop_nodeid(u32 mesh_row) noexcept { return mix64(0xBAC4D409'00000000ull | mesh_row); }

Result<std::vector<BakeLight>> document_lights(const model::Document& doc, const LightAssignment& assignment) {
    DocumentLightRig rig;
    const Status status = rig.read(doc, assignment);
    if (!status.ok()) {
        return Result<std::vector<BakeLight>>(std::vector<Diagnostic>(status.diagnostics().begin(), status.diagnostics().end()));
    }
    Result<std::vector<BakeLight>> out(std::vector<BakeLight>(rig.lights().begin(), rig.lights().end()));
    for (const Diagnostic& d : status.diagnostics()) out.add(d);
    return out;
}

Status DocumentLightRig::read(const model::Document& doc, const LightAssignment& assignment) {
    *this = DocumentLightRig{};
    if (doc.lights.empty() && opaque_named(doc, codecs::scene_emitter().type_name) == nullptr) {
        ready_ = true;
        return {};
    }
    Result<RoutedLights> routed = route_document_lights(doc, assignment);
    if (!routed.ok()) return Status(std::vector<Diagnostic>(routed.diagnostics().begin(), routed.diagnostics().end()));
    lights_ = std::move(routed.value().lights);
    const std::vector<codecs::LoweredLight>& lowered = routed.value().table.lights;
    for (u32 row = 0; row < lowered.size(); ++row) {
        // A row lowered from the stored body has no Document light, so nothing carries it.
        if (lowered[row].doc_index >= doc.lights.size()) continue;
        if (const std::optional<ActorId>& carrier = doc.lights[lowered[row].doc_index].attached_to) {
            rows_of_actor_[static_cast<u32>(*carrier)].push_back(row);
        }
    }
    ready_ = true;
    return Status(std::vector<Diagnostic>(routed.diagnostics().begin(), routed.diagnostics().end()));
}

Result<std::vector<BakeLight>> lowered_bake_lights(const codecs::SceneLightTable& table, std::span<const model::SceneLight> doc_lights,
                                                   const LightAssignment& routed) {
    static_assert(sizeof(codecs::SceneLight) == sizeof(codecs::LoweredLight{}.row));
    const std::array<std::array<u8, 12>, 7> slots = directional_slots(table);
    std::vector<BakeLight> lights;
    lights.reserve(table.lights.size());
    for (u32 row = 0; row < table.lights.size(); ++row) {
        const codecs::LoweredLight& lowered = table.lights[row];
        bool baked = true;
        if (!doc_lights.empty()) {
            if (lowered.doc_index >= doc_lights.size()) {
                return Result<std::vector<BakeLight>>(std::vector<Diagnostic>{refusal(
                    "BAKE.LIGHTS.LOWERED", "Light row " + std::to_string(row) + " names Document light " + std::to_string(lowered.doc_index)
                                               + ", but the Document has " + std::to_string(doc_lights.size()) + " lights.")});
            }
            baked = doc_lights[lowered.doc_index].baked;
        }
        codecs::SceneLight fields;
        std::memcpy(&fields, lowered.row.data(), sizeof fields);
        Result<BakeLight> light = bake_light(fields, row, routed);
        if (!light.ok()) return carry_failure<std::vector<BakeLight>>(light);
        BakeLight& l = light.value();
        l.baked = baked;
        l.rule = rule_for(routed, row, l.kind, l.flags, l.usage, baked);
        // One the maker added is in no stock lightmap: it shines live, and baked too it would shine twice.
        if (!lowered.stock_identity && is_baked_live_lamp(l)) l.rule = {LightRoute::RuntimeOnly, true};
        l.dir_slot = directional_slot(slots, l.direction);
        l.sun_gate_open = table.sun_edited && table.sun_slot.has_value() && !table.directional_rows.empty()
                       && table.directional_rows.front() == row;
        lights.push_back(l);
    }
    return lights;
}

// A BLAS is built per mesh key (BK3), so the key must change with any byte of geometry the bake
// reads: an asset-and-row key kept a stale BLAS after an edit that moved every vertex.
u64 mesh_content_key(const BakeMesh& m, std::span<const BakeMaterial> materials) {
    Sha256Stream h;
    const auto put = [&h](const auto& items) {
        const u64 n = items.size();
        h.bytes(&n, sizeof n);
        if (n != 0) h.bytes(items.data(), n * sizeof(items[0]));
    };
    put(m.positions);
    put(m.normals);
    put(m.tangents);
    put(m.uv0);
    put(m.colour0);
    put(m.indices);
    for (const MaterialRange& r : m.ranges) {
        const u64 material = r.material < materials.size() ? materials[r.material].key : ~0ull;
        h.bytes(&r.first_index, sizeof r.first_index);
        h.bytes(&r.index_count, sizeof r.index_count);
        h.bytes(&material, sizeof material);
    }
    const model::Sha256 digest = h.finish();
    u64 key = 0;
    std::memcpy(&key, digest.data(), sizeof key);
    return key;
}

// The first four floats of CGFullScreenEffectSettings (1416 bytes): the ambient tint and intensity
// whose product is k_world_ambient (renderer/look_constants.cpp reads the same bytes; bakes cannot
// link the renderer), then the words C-LOOK measured changing a captured face, at their
// look_constants.cpp offsets. C-LOOK found no field that scales emissive alone, so that term stays 1.
ProbeLookTerms probe_look_terms(const model::Document& doc) {
    ProbeLookTerms terms;
    for (const model::Resource& r : doc.resources) {
        if (r.kind != model::ResourceKind::PostProcessSettings) continue;
        const auto* body = std::get_if<model::PostProcessBody>(&r.body);
        if (body == nullptr || body->raw.size() != 1416) break;
        f32 v[4];
        std::memcpy(v, body->raw.data(), sizeof v);
        terms.world_ambient = {v[0] * v[3], v[1] * v[3], v[2] * v[3]};
        constexpr std::array<std::size_t, 7> kCapturedWordAt = {16, 20, 24, 28, 48, 52, 288};
        for (std::size_t i = 0; i < kCapturedWordAt.size(); ++i) {
            std::memcpy(&terms.captured_words[i], body->raw.data() + kCapturedWordAt[i], sizeof(f32));
        }
        break;
    }
    return terms;
}

SkyInputs sky_inputs(const model::Document& doc) {
    SkyInputs sky;
    for (const model::Resource& r : doc.resources) {
        if (r.kind != model::ResourceKind::PostProcessSettings) continue;
        const auto* body = std::get_if<model::PostProcessBody>(&r.body);
        if (body == nullptr || body->raw.size() != 1416) break;
        f32 fog[4];
        std::memcpy(&sky.exposure, body->raw.data() + 156, sizeof sky.exposure);
        std::memcpy(fog, body->raw.data() + 208, sizeof fog);
        f32 fog_intensity{};
        std::memcpy(&fog_intensity, body->raw.data() + 224, sizeof fog_intensity);
        sky.fog = {fog[0] * fog_intensity, fog[1] * fog_intensity, fog[2] * fog_intensity};
        break;
    }
    return sky;
}

std::optional<Rgb> environment_radiance(const model::Document& doc) {
    const model::SkySettings& sky = doc.level.sky;
    if (!(sky.intensity > 0.f) || !std::isfinite(sky.intensity)) return std::nullopt;
    return Rgb{sky.colour_linear.x * sky.intensity, sky.colour_linear.y * sky.intensity, sky.colour_linear.z * sky.intensity};
}

bool is_derived_row(const LightAssignment& a) noexcept { return a.source.rfind("derived|", 0) == 0; }
bool is_fitted_row(const LightAssignment& a) noexcept { return a.source.rfind("fitted|", 0) == 0; }
bool is_template_row(const LightAssignment& a) noexcept { return a.source.rfind("template|", 0) == 0; }

f32 sky_scale(SkyLaw law, const SkyInputs& sky) noexcept {
    return law == SkyLaw::Exposure && std::isfinite(sky.exposure) ? std::exp2(-sky.exposure) : 1.f;
}

std::optional<AlphaMode> alpha_class(u16 blend_mode, u16 material_type) noexcept {
    constexpr u16 kAlphaTestedType = 10;
    const std::optional<codecs::EngineBlendState> state = codecs::engine_blend_state(blend_mode);
    if (!state || state->write_mask == 0) return std::nullopt;
    if (!state->enable) {
        return state->alpha_to_coverage || material_type == kAlphaTestedType ? AlphaMode::AlphaTest
                                                                             : AlphaMode::Opaque;
    }
    if (state->op != codecs::kEngineBlendAdd) return std::nullopt;
    // A ONE or INV_DEST_COLOR destination keeps what is behind at full weight: the surface only adds.
    return state->dst == codecs::kEngineBlendOne || state->dst == codecs::kEngineBlendInvDestColor
               ? AlphaMode::Additive
               : AlphaMode::Blended;
}

bool passes_light(const BakeMaterial& m) noexcept {
    return !m.casts_shadow || alpha_class(m.blend_mode, m.material_type) == AlphaMode::Additive;
}

bool light_map_is_empty(LevelSources& sources) {
    std::vector<u8> bytes;
    if (!sources.fetch(static_cast<ResourceTypeHash>(type_hash("CGLightMapResourceWin10")), kLevelOwnName, bytes)) return false;
    const Result<codecs::LightMapResource> map = codecs::read_light_map_resource(bytes);
    return map.ok() && std::none_of(map.value().pages.begin(), map.value().pages.end(),
                                    [](const auto& page) { return page[0] != codecs::kLightMapNoTexture; });
}

Result<BakeInputs> gather_bake_inputs(const model::Document& doc, LevelSources& sources, const BakeSettings& settings,
                                      const LightAssignment& assignment, MaterialLawFn law) {
    return Gatherer(doc, sources, law).run(settings, assignment);
}

Result<BakeInputs> gather_bake_inputs(const model::Document& doc, LevelSources& sources, const BakeSettings& settings,
                                      const LightAssignment& assignment) {
    return gather_bake_inputs(doc, sources, settings, assignment, &codecs::material_law);
}

void add_occluder_layer(BakeInputs& into, const BakeInputs& layer, u64 layer_level) {
    const auto remap = [](u32 index, const std::vector<u32>& to) { return index < to.size() ? to[index] : index; };
    const auto merge = [](auto& into_items, const auto& layer_items, auto&& adapt) {
        std::unordered_map<u64, u32> index_of;
        for (u32 i = 0; i < into_items.size(); ++i) index_of.emplace(into_items[i].key, i);
        std::vector<u32> to(layer_items.size());
        for (u32 i = 0; i < layer_items.size(); ++i) {
            const auto [it, added] = index_of.emplace(layer_items[i].key, static_cast<u32>(into_items.size()));
            if (added) {
                into_items.push_back(layer_items[i]);
                adapt(into_items.back());
            }
            to[i] = it->second;
        }
        return to;
    };
    const std::vector<u32> texture_to = merge(into.textures, layer.textures, [](BakeTexture&) {});
    const std::vector<u32> material_to = merge(into.materials, layer.materials, [&](BakeMaterial& m) {
        m.albedo_texture = remap(m.albedo_texture, texture_to);
        m.emissive_texture = remap(m.emissive_texture, texture_to);
        m.alpha_texture = remap(m.alpha_texture, texture_to);
    });
    const std::vector<u32> mesh_to = merge(into.meshes, layer.meshes, [&](BakeMesh& m) {
        for (MaterialRange& range : m.ranges) range.material = remap(range.material, material_to);
    });
    const u64 salt = mix64(layer_level ^ 0xD2D2D2D2D2D2D2D2ull);
    for (const BakeInstance& source : layer.instances) {
        if (u64{source.first_ref} + source.ref_count > layer.refs.size()) continue;
        BakeInstance inst = source;
        inst.actor = ActorId{};
        inst.nodeid = mix64(source.nodeid ^ salt);
        inst.flags = static_cast<u16>(source.flags & ~(kReceiver | kNewInstance));
        inst.stock_set = -1;
        inst.first_ref = static_cast<u32>(into.refs.size());
        for (u32 r = 0; r < source.ref_count; ++r) {
            MeshRef ref = layer.refs[source.first_ref + r];
            ref.mesh = remap(ref.mesh, mesh_to);
            ref.bake_id = mix64(ref.bake_id ^ salt);
            ref.uv = UvSource::None;
            ref.source_uv.clear();
            into.refs.push_back(std::move(ref));
        }
        into.instances.push_back(inst);
    }
}

u64 bake_material_key(u64 material_name, const std::optional<ShadersetBinding>& binding) {
    if (!binding) return material_name;
    return mix64(mix64(material_name ^ 0x9E3779B97F4A7C15ull) ^ binding->shaderset) ^ mix64(u64{binding->element} + 1);
}

Result<std::vector<u8>> lower_document_material_edit(const model::Document& doc, const model::MaterialEditBody& edit,
                                                     std::span<const u8> stock) {
    const codecs::TextureNameOf texture_name = [&doc](ResourceId id) -> std::optional<u64> {
        const model::Resource* texture = model::find_resource(doc, id);
        if (texture == nullptr || texture->kind != model::ResourceKind::Texture) return std::nullopt;
        return static_cast<u64>(texture->name);
    };
    return codecs::lower_material_edit(edit, stock, texture_name);
}

model::Sha256 material_base_sha(std::span<const u8> stock_material) noexcept {
    return sha256_of(stock_material);
}

model::Sha256 texture_base_sha(std::span<const u8> header, std::span<const u8> gpu) noexcept {
    Sha256Stream s;
    s.bytes(header.data(), header.size());
    s.bytes(gpu.data(), gpu.size());
    return s.finish();
}

// CGShaderSetData, as the renderer's shaderset_link reads it:
// a 96-byte head, 1,072-byte elements, then each element's eleven sub-tables in order. Tables 0..4
// hold the per-stage shader inputs and 5..9 the samplers (32-byte rows, 8-aligned); the eleventh
// holds 4-byte words, 4-aligned, whatever its descriptor's stride field says.
Result<std::vector<ElementTextures>> shaderset_texture_defaults(std::span<const u8> bytes) {
    using Out = std::vector<ElementTextures>;
    constexpr std::size_t kHead = 96, kElement = 1072;
    const auto bad = [](const std::string& why) {
        return Result<Out>(std::vector<Diagnostic>{refusal("BAKE.GATHER.SHADERSET", "A shaderset does not decode: " + why + ".")});
    };
    if (bytes.size() < kHead) return bad("shorter than its head");
    const u64 elements = read_u64(bytes, 48);
    const u64 mem_block = read_u64(bytes, 72);
    if (elements > bytes.size() / kElement || read_u64(bytes, 8) != elements * kElement) return bad("its element count disagrees with its size");
    // SShaderInputData: name +0, default texture +8, layer +18, descriptor slot +22. The renderer's
    // pick prefers the lower layer, then the lower slot, then the earlier input.
    struct Bound {
        u64 texture;
        u16 layer, slot;
        u32 order;
        bool operator<(const Bound& o) const noexcept { return std::tie(layer, slot, order) < std::tie(o.layer, o.slot, o.order); }
    };
    Out out(static_cast<std::size_t>(elements));
    std::size_t cursor = kHead + static_cast<std::size_t>(elements) * kElement;
    std::vector<Bound> unrecovered;
    for (std::size_t e = 0; e < out.size(); ++e) {
        const std::size_t element = kHead + e * kElement;
        std::optional<Bound> base, emissive;
        unrecovered.clear();
        u32 order = 0;
        for (u32 table = 0; table < 11; ++table) {
            const u64 count = read_u64(bytes, element + (table < 10 ? 128u + 56u * table : 1016u) + 48);
            if (count == 0) continue;
            const std::size_t stride = table < 10 ? 32u : 4u;
            const std::size_t align = table < 10 ? 8u : 4u;
            cursor = (cursor + align - 1) / align * align;
            if (cursor > bytes.size() || count > (bytes.size() - cursor) / stride) return bad("a sub-table runs past its end");
            for (u64 i = 0; table < 5 && i < count; ++i) {
                const std::size_t at = cursor + static_cast<std::size_t>(i) * 32;
                const u64 texture = read_u64(bytes, at + 8);
                const Bound bound{texture, read_u16(bytes, at + 18), read_u16(bytes, at + 22), order++};
                if (texture == 0 || texture == ~u64{0}) continue;
                const codecs::ShaderInputName name = codecs::classify_shader_input_name(read_u64(bytes, at));
                if (name.role == codecs::ShaderInputRole::BaseColour && (!base || bound < *base)) base = bound;
                if (name.emissive && (!emissive || bound < *emissive)) emissive = bound;
                if (name.role == codecs::ShaderInputRole::Unrecovered) unrecovered.push_back(bound);
            }
            cursor += static_cast<std::size_t>(count) * stride;
        }
        out[e].base_colour = base ? base->texture : 0;
        out[e].emissive = emissive ? emissive->texture : 0;
        std::sort(unrecovered.begin(), unrecovered.end());
        for (const Bound& b : unrecovered) out[e].unrecovered.push_back(b.texture);
    }
    if (cursor + mem_block != bytes.size()) return bad("its tables and mem block do not add up to its size");
    return Result<Out>(std::move(out));
}

u8 shader_gi_slices(u64 shaderset, u32 element) noexcept { return codecs::row_gi_slices(shaderset, element); }

Vec2 shader_uv_scale(u64 shaderset, u32 element) noexcept {
    struct Row { u64 shaderset; u32 element; f32 u, v; };
    static constexpr Row kRows[] = {
#include "uv_scale_table.inc"
    };
    const auto it = std::lower_bound(std::begin(kRows), std::end(kRows), std::make_pair(shaderset, element),
                                     [](const Row& r, const std::pair<u64, u32>& k) { return std::make_pair(r.shaderset, r.element) < k; });
    return it != std::end(kRows) && it->shaderset == shaderset && it->element == element ? Vec2{it->u, it->v} : Vec2{1, 1};
}

BakeUv bake_material_uv(const codecs::MaterialResource& m, Vec2 shader_scale) {
    if (shader_scale.x != 1.f || shader_scale.y != 1.f) return {shader_scale, {}};
    const codecs::MaterialUvTransform t = codecs::material_layer_uv(m, 0).uv;
    return {{t.uscale, t.vscale}, {t.uoffset, t.voffset}};
}

Vec2 bake_sample_uv(const BakeMaterial& m, Vec2 uv) noexcept {
    return {uv.x * m.uv_scale.x + m.uv_offset.x, uv.y * m.uv_scale.y + m.uv_offset.y};
}

// Linear light per stored byte.
static std::array<f32, 256> texture_decode(const BakeTexture& t) {
    std::array<f32, 256> decode{};
    for (u32 v = 0; v < 256; ++v) {
        const f32 c = v / 255.f;
        decode[v] = !t.srgb ? c : c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
    }
    return decode;
}

void set_reflectance(BakeMaterial& m, std::span<const BakeTexture> textures, Reflectance r) {
    if (!m.game_owned || r == Reflectance{}) return;
    double mean[3] = {1, 1, 1};
    if (r.picture > 0.f && m.albedo_texture < textures.size()) {
        const BakeTexture& t = textures[m.albedo_texture];
        const std::array<f32, 256> decode = texture_decode(t);
        const u64 count = u64{t.width} * t.height;
        u64 counts[3][256]{};
        for (u64 i = 0; i < count; ++i)
            for (int c = 0; c < 3; ++c) ++counts[c][t.rgba8[i * 4 + c]];
        for (int c = 0; c < 3; ++c) {
            mean[c] = 0;
            for (u32 v = 0; v < 256; ++v) mean[c] += static_cast<double>(counts[c][v]) * decode[v] / static_cast<double>(std::max<u64>(count, 1));
        }
    }
    const auto share = [&](f32 factor, double picture) { return r.grey + r.picture * factor * static_cast<f32>(picture); };
    m.albedo_factor = {share(m.albedo_factor.r, mean[0]), share(m.albedo_factor.g, mean[1]), share(m.albedo_factor.b, mean[2])};
    m.albedo_texture = kNoIndex;
}

f32 mean_texture_luminance(const BakeTexture& t) {
    const std::array<f32, 256> decode = texture_decode(t);
    const u64 count = u64{t.width} * t.height;
    double sum = 0;
    for (u64 i = 0; i < count; ++i) {
        const u8* p = t.rgba8.data() + i * 4;
        sum += 0.2126 * decode[p[0]] + 0.7152 * decode[p[1]] + 0.0722 * decode[p[2]];
    }
    return count == 0 ? 0.f : static_cast<f32>(sum / static_cast<double>(count));
}

std::vector<f32> lod_emission_gains(const BakeInputs& in) {
    const auto luminance = [](f32 r, f32 g, f32 b) { return 0.2126f * r + 0.7152f * g + 0.0722f * b; };
    std::vector<f32> map_mean(in.textures.size(), -1.f);
    std::vector<f32> radiance(in.materials.size(), 0.f);   // mean emitted luminance per unit area
    for (std::size_t i = 0; i < in.materials.size(); ++i) {
        const BakeMaterial& m = in.materials[i];
        const Rgb own = m.own_emission.value_or(m.emissive_factor);
        radiance[i] = luminance(own.r, own.g, own.b);
        if (radiance[i] == 0.f || m.emissive_texture >= in.textures.size()) continue;
        f32& mean = map_mean[m.emissive_texture];
        if (mean < 0.f) mean = mean_texture_luminance(in.textures[m.emissive_texture]);
        radiance[i] *= mean;
    }
    std::vector<f32> gains(in.instances.size(), 1.f);
    for (std::size_t i = 0; i < in.instances.size(); ++i) {
        const BakeInstance& inst = in.instances[i];
        if (inst.ref_count < 2) continue;
        const std::array<f32, 3> tint = instance_colour_term(inst.colour);
        const f32 tint_luminance = luminance(tint[0], tint[1], tint[2]);
        const auto& w = inst.world.m;
        const auto world = [&](Vec3 p) {
            return Vec3{w[0][0] * p.x + w[0][1] * p.y + w[0][2] * p.z + w[0][3], w[1][0] * p.x + w[1][1] * p.y + w[1][2] * p.z + w[1][3],
                        w[2][0] * p.x + w[2][1] * p.y + w[2][2] * p.z + w[2][3]};
        };
        double all = 0, near = 0;
        for (u32 k = 0; k < inst.ref_count; ++k) {
            const MeshRef& ref = in.refs[inst.first_ref + k];
            const BakeMesh& mesh = in.meshes[ref.mesh];
            for (const MaterialRange& range : mesh.ranges) {
                if (range.material >= radiance.size() || radiance[range.material] == 0.f) continue;
                const bool vertex_colour = in.materials[range.material].emissive_vertex_colour && !mesh.colour0.empty();
                double power = 0;
                for (u32 x = range.first_index; x + 2 < range.first_index + range.index_count; x += 3) {
                    const Vec3 p0 = world(mesh.positions[mesh.indices[x]]), p1 = world(mesh.positions[mesh.indices[x + 1]]),
                               p2 = world(mesh.positions[mesh.indices[x + 2]]);
                    const Vec3 e1{p1.x - p0.x, p1.y - p0.y, p1.z - p0.z}, e2{p2.x - p0.x, p2.y - p0.y, p2.z - p0.z};
                    const double cx = double(e1.y) * e2.z - double(e1.z) * e2.y, cy = double(e1.z) * e2.x - double(e1.x) * e2.z,
                                 cz = double(e1.x) * e2.y - double(e1.y) * e2.x;
                    double colour = 1;
                    if (vertex_colour) {
                        colour = 0;
                        for (u32 c = 0; c < 3; ++c) {
                            const u32 v = mesh.colour0[mesh.indices[x + c]];
                            colour += luminance(std::pow((v & 0xFFu) / 255.f, 2.2f), std::pow(((v >> 8) & 0xFFu) / 255.f, 2.2f),
                                                std::pow(((v >> 16) & 0xFFu) / 255.f, 2.2f)) / 3.0;
                        }
                        colour *= tint_luminance;
                    }
                    power += 0.5 * std::sqrt(cx * cx + cy * cy + cz * cz) * colour;
                }
                power *= radiance[range.material];
                all += power;
                if (ref.occluder) near += power;
            }
        }
        if (near > 0 && all > near) gains[i] = static_cast<f32>(all / near);
    }
    for (std::size_t i = 0; i < in.instances.size(); ++i) gains[i] *= in.instances[i].emission_scale;
    return gains;
}


bool dark_sheet(const BakeMaterial& m) noexcept {
    const Rgb own = m.own_emission.value_or(m.emissive_factor);
    return m.light_sheet && m.emissive_texture != kNoIndex && own.r == 0.f && own.g == 0.f && own.b == 0.f;
}

void light_dark_sheet(BakeMaterial& m, Rgb radiance) noexcept {
    m.emissive_factor = radiance;
    m.emissive_texture = kNoIndex;
    m.emissive_vertex_colour = false;
    m.law_glow = true;
}

Rgb bake_emission(Rgb glow, const Rgb* solved_scale, std::optional<f32> light_output) {
    const Rgb s = solved_scale != nullptr ? *solved_scale : Rgb{1.f, 1.f, 1.f};
    const f32 k = light_output.value_or(1.f);
    return {glow.r * s.r * k, glow.g * s.g * k, glow.b * s.b * k};
}

}  // namespace echo::bakes
