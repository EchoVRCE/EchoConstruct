#include <echo/importers/model_import.hpp>

#include <cstdio>
#include <echo/codecs/platform_types.hpp>
#include <echo/importers/texture_cache.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/primitives.hpp>

#include <echo/importers/blend_bridge.hpp>
#include <echo/importers/mesh/interchange.hpp>
#include <echo/importers/texture_import.hpp>

#include <algorithm>
#include <atomic>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <cmath>
#include <map>
#include <optional>
#include <variant>
#include <system_error>

#include "mesh/readers.hpp"
#include "mesh/texture_source.hpp"

namespace echo::importers {
namespace fs = std::filesystem;
namespace {

Result<ImportedModel> refuse(std::string code, std::string message, const fs::path& file) {
    return Result<ImportedModel>(std::vector<Diagnostic>{
        {Severity::Blocking, std::move(code), std::move(message), echo::path_utf8(file), {}}});
}

std::string lower_extension(const fs::path& p) {
    std::string ext = echo::path_utf8(p.extension());
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
    return ext;
}

Vec3 sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 mul(Vec3 a, f32 s) { return {a.x * s, a.y * s, a.z * s}; }
f32  dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
Vec3 normalized(Vec3 v) {
    const f32 len = std::sqrt(dot(v, v));
    return len > 0.f ? mul(v, 1.f / len) : Vec3{0.f, 1.f, 0.f};
}

// A node's world transform as three columns and a translation, so non-uniform scale down a
// hierarchy composes exactly instead of being approximated by a TRS.
struct Affine {
    Vec3 col[3]{{1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}, {0.f, 0.f, 1.f}};
    Vec3 pos{};

    Vec3 linear(Vec3 v) const { return add(add(mul(col[0], v.x), mul(col[1], v.y)), mul(col[2], v.z)); }
    Vec3 point(Vec3 v) const { return add(linear(v), pos); }
    f32  determinant() const { return dot(col[0], cross(col[1], col[2])); }
    // Normals transform by the cofactor matrix (det * inverse transpose); its columns are these.
    Vec3 normal(Vec3 n) const {
        return add(add(mul(cross(col[1], col[2]), n.x), mul(cross(col[2], col[0]), n.y)),
                   mul(cross(col[0], col[1]), n.z));
    }
};

Affine from_trs(const Trs& t) {
    const Quat& q = t.rot;
    Affine a;
    a.col[0] = mul({1.f - 2.f * (q.y * q.y + q.z * q.z), 2.f * (q.x * q.y + q.w * q.z),
                    2.f * (q.x * q.z - q.w * q.y)}, t.scale.x);
    a.col[1] = mul({2.f * (q.x * q.y - q.w * q.z), 1.f - 2.f * (q.x * q.x + q.z * q.z),
                    2.f * (q.y * q.z + q.w * q.x)}, t.scale.y);
    a.col[2] = mul({2.f * (q.x * q.z + q.w * q.y), 2.f * (q.y * q.z - q.w * q.x),
                    1.f - 2.f * (q.x * q.x + q.y * q.y)}, t.scale.z);
    a.pos = t.pos;
    return a;
}

// The rotation turning +Z onto unit `d` along the shortest arc.
Quat rotation_onto(Vec3 d) {
    if (d.z < -0.999999f) return {1.f, 0.f, 0.f, 0.f};
    const f32 w = 1.f + d.z;
    const f32 len = std::sqrt(d.y * d.y + d.x * d.x + w * w);
    return {-d.y / len, d.x / len, 0.f, w / len};
}

constexpr f32 kRadToDeg = 57.29577951f;
constexpr f32 kMaxImportedConeDeg = 178.f;   // the engine refuses a cone of 179 degrees or more

ImportedLight imported_light(const mesh::SourceLight& source, const Affine& world, const mesh::Basis3& basis, f32 unit_scale) {
    ImportedLight out;
    out.name = source.name;
    model::LightFields& f = out.fields;
    f.kind = source.kind;
    f.colour_linear = source.colour_linear;
    // Ranges are in file units; scaling a light with its model keeps the irradiance it lays on it.
    f.intensity = std::max(source.intensity, 0.f) * unit_scale * unit_scale;
    if (source.kind != LightKind::Directional) {
        const f32 range = source.range > 0.f ? source.range * unit_scale : std::sqrt(f.intensity / kImportedLightCutoff);
        f.range = std::max(range, 0.05f);
        f.fade_range = f.range;
    }
    if (source.kind == LightKind::Spot) {
        f.cone_outer_deg = std::clamp(2.f * source.outer_cone * kRadToDeg, 0.1f, kMaxImportedConeDeg);
        f.cone_inner_deg = std::clamp(2.f * source.inner_cone * kRadToDeg, 0.f, f.cone_outer_deg);
    }
    out.pose.pos = mesh::convert_point(basis, unit_scale, world.point({}));
    out.pose.rot = rotation_onto(normalized(mesh::convert_direction(basis, normalized(world.linear({0.f, 0.f, -1.f})))));
    return out;
}

Affine compose(const Affine& parent, const Affine& local) {
    Affine out;
    for (int i = 0; i < 3; ++i) out.col[i] = parent.linear(local.col[i]);
    out.pos = parent.point(local.pos);
    return out;
}

void grow(Aabb& box, Vec3 p, bool& first) {
    if (first) {
        box = {p, p};
        first = false;
        return;
    }
    box.lo = {std::min(box.lo.x, p.x), std::min(box.lo.y, p.y), std::min(box.lo.z, p.z)};
    box.hi = {std::max(box.hi.x, p.x), std::max(box.hi.y, p.y), std::max(box.hi.z, p.z)};
}

// The stock row a material draws with is picked when it is placed, so a texture takes its role's format
// (design 6.8): colour BC7 sRGB, other data BC7, and a normal map the census format of stock normal inputs.

codecs::InputRole import_role(std::string_view input) {
    if (input == "normal") return codecs::InputRole::Normal;
    return mesh::role_of_input(input) == mesh::TextureRole::Colour ? codecs::InputRole::Albedo : codecs::InputRole::Surface;
}

Result<u32> import_format(codecs::InputRole role) {
    if (role == codecs::InputRole::Normal) return stock_input_format(0, 0, static_cast<u64>(rad_hash("layer0_normal_map")));
    return target_texture_format(codecs::Platform::Win10, role, 0);
}

// The decoder is picked by extension: the file's own, else the glTF mime type (a GLB or data-URI image has no file name).
std::string image_file_name(const mesh::SourceImage& img) {
    if (!img.uri.empty() && !img.uri.starts_with("data:") && echo::path_from_utf8(img.uri).has_extension()) return echo::path_utf8(echo::path_from_utf8(img.uri).filename());
    const std::string stem = img.name.empty() ? "image" : img.name;
    // glTF requires mimeType only on bufferView images; a data URI carries its media type itself.
    std::string_view mime = img.mime_type;
    if (mime.empty() && img.uri.starts_with("data:")) mime = std::string_view(img.uri).substr(5, img.uri.find_first_of(";,", 5) - 5);
    if (mime == "image/png") return stem + ".png";
    if (mime == "image/jpeg") return stem + ".jpg";
    return stem;
}

// Blender's Emission-shaded materials (every surface of a Sketchfab-style scene) export their look on the
// emissive side: the image as emissiveTexture, the base colour black. A non-black base without its own map draws
// the emissive image as its base colour too. The emission itself rides as emissive.r/g/b scalars, which material_author turns into the row's glow.
void carry_emission(const mesh::SourceMaterial& m, ImportedMaterial& im) {
    const f32 peak = std::max({m.emissive.x, m.emissive.y, m.emissive.z});
    if (peak <= 0.f) return;
    im.body.scalar_params.emplace_back(rad_hash("emissive.r"), m.emissive.x);
    im.body.scalar_params.emplace_back(rad_hash("emissive.g"), m.emissive.y);
    im.body.scalar_params.emplace_back(rad_hash("emissive.b"), m.emissive.z);
    const auto bound = [&](std::string_view input) {
        return std::find_if(im.body.bindings.begin(), im.body.bindings.end(),
                            [&](const model::TextureBinding& b) { return b.input_name == rad_hash(input); });
    };
    const bool black_base = m.base_color_factor.x <= 0.f && m.base_color_factor.y <= 0.f && m.base_color_factor.z <= 0.f;
    const auto emissive_map = bound("emissive");
    if (emissive_map != im.body.bindings.end() && bound("basecolor") == im.body.bindings.end() && !black_base) {
        const int texture = im.binding_textures[static_cast<std::size_t>(emissive_map - im.body.bindings.begin())];
        model::TextureBinding base;
        base.input_name = rad_hash("basecolor");
        im.body.bindings.push_back(base);
        im.binding_textures.push_back(texture);
    } else if (emissive_map == im.body.bindings.end()) {
        // Uniform glow: the row's own emissive art must not show through.
        im.body.stock_textures.emplace_back(Symbol64{static_cast<u64>(rad_hash("layer0_emissive_map"))}, Symbol64{static_cast<u64>(rad_hash("common_white"))});
    }
    // Blender's Emission shader shows colour x strength and reflects nothing. Echo adds albedo x baked light on
    // top of the glow, so a black base stays black: a lit albedo here double-counts every emitter in the room.
    if (black_base) im.body.bakecolor = Vec4{0.f, 0.f, 0.f, m.base_color_factor.w};
}

std::string extension_words(std::string_view extension) {
    static constexpr std::pair<std::string_view, std::string_view> kWords[] = {
        {"KHR_materials_ior", "index of refraction"},       {"KHR_materials_volume", "volume (thickness and absorption)"},
        {"KHR_materials_specular", "specular strength"},    {"KHR_materials_clearcoat", "clearcoat"},
        {"KHR_materials_sheen", "sheen"},
    };
    for (const auto& [name, words] : kWords) {
        if (extension == name) return std::string(words) + " (" + std::string(extension) + ")";
    }
    return std::string(extension);
}

// FNV-1a-64 of the image file bytes: it keys the texture's resource name, so a changed picture under the same
// name gets a new texture on reimport while an unchanged one keeps (and reuses) its old one.
u64 image_content_hash(std::span<const u8> bytes) {
    u64 h = 0xcbf29ce484222325ull;
    for (const u8 c : bytes) h = (h ^ c) * 0x100000001b3ull;
    return h;
}

// What the user knows the image by: its file name, else the name the file gives it.
std::string image_label(const mesh::SourceImage& img) {
    if (!img.uri.empty() && !img.uri.starts_with("data:")) return echo::path_utf8(echo::path_from_utf8(img.uri).filename());
    return img.name.empty() ? std::string("embedded image") : img.name;
}

std::vector<model::TextureBinding>::iterator binding_of(ImportedMaterial& im, std::string_view input) {
    return std::find_if(im.body.bindings.begin(), im.body.bindings.end(),
                        [&](const model::TextureBinding& b) { return b.input_name == rad_hash(input); });
}

// Only the materials some triangle uses are kept; `submesh_material` is renumbered to match.
// MAT.LOOK.IMPORT_METAL: the metal at which the shiny-moving lint starts (ui::kShinyMetal).
constexpr f32 kImportMetalNoted = 0.5f;

// `submesh_object[i]` names the object submesh i belongs to.
void import_materials(const mesh::SourceScene& scene, std::vector<int>& submesh_material, std::span<const std::string> submesh_object,
                      ImportedModel& out) {
    std::vector<int>         kept(scene.materials.size(), -1);
    std::vector<std::string> first_user;   // by out.materials index: the first object drawing with it
    for (std::size_t i = 0; i < submesh_material.size(); ++i) {
        int& m = submesh_material[i];
        if (m < 0) continue;
        if (kept[static_cast<std::size_t>(m)] < 0) {
            kept[static_cast<std::size_t>(m)] = static_cast<int>(out.materials.size());
            out.materials.push_back({});
            first_user.push_back(i < submesh_object.size() ? submesh_object[i] : std::string());
        }
        m = kept[static_cast<std::size_t>(m)];
    }
    out.materials_ignored = scene.materials.size() - out.materials.size();

    std::map<std::pair<int, codecs::InputRole>, int> texture_of;   // (image, role) -> textures index
    std::vector<TextureAlpha>                        texture_alpha;   // by textures index
    for (std::size_t source = 0; source < scene.materials.size(); ++source) {
        if (kept[source] < 0) continue;
        const mesh::SourceMaterial& m = scene.materials[source];
        ImportedMaterial& im = out.materials[static_cast<std::size_t>(kept[source])];
        const std::string& user = first_user[static_cast<std::size_t>(kept[source])];
        im.name = !m.name.empty() ? m.name : !user.empty() ? user + " material" : std::string("unnamed material");
        im.file.name = m.name;
        im.file.base_colour = m.base_color_factor;
        im.body.flags = m.double_sided ? 1u : 0u;
        im.body.bakecolor = m.base_color_factor;
        im.alpha = m.alpha_mode == mesh::AlphaMode::Blend  ? MaterialAlpha::Blend
                   : m.alpha_mode == mesh::AlphaMode::Mask ? MaterialAlpha::Mask
                                                           : MaterialAlpha::Opaque;
        im.alpha_cutoff = m.alpha_cutoff;
        const f32 transmission = detail::import_fix_mutant() == detail::ImportFixMutant::TransmissionIgnored ? 0.f : m.transmission;
        if (transmission > 0.f && im.alpha == MaterialAlpha::Opaque) {
            im.alpha = MaterialAlpha::Blend;
            im.glass = true;
            im.body.bakecolor.w = 1.f + (kTransmissionOpacity - 1.f) * transmission;
        } else if (transmission > 0.f) {
            im.dropped.push_back("Transmission (the file's alpha mode decides the pass)");
        }
        im.unlit = m.unlit && detail::import_fix_mutant() != detail::ImportFixMutant::UnlitIgnored;
        const bool name_asks = detail::import_fix_mutant() != detail::ImportFixMutant::UnnamedAsks;
        for (const std::string& extension : m.dropped_extensions) {
            if (name_asks) im.dropped.push_back(extension_words(extension));
        }
        if (m.double_sided && name_asks) {
            im.notes.push_back({Severity::Info, "UI.IMPORT.BOTH_SIDES",
                                "'" + im.name + "' asks for both sides in the file; the game draws only the front of every face.", {}, {}});
        }
        const auto metal = std::find_if(m.scalars.begin(), m.scalars.end(), [](const auto& s) { return s.first == "metallicFactor"; });
        const bool metal_map = std::any_of(m.bindings.begin(), m.bindings.end(),
                                           [](const mesh::SourceTextureBinding& b) { return b.input_name == "metallicroughness"; });
        if (metal != m.scalars.end() && metal->second >= kImportMetalNoted && !metal_map
            && detail::import_fix_mutant() != detail::ImportFixMutant::MetalUnnoted) {
            char value[16];
            std::snprintf(value, sizeof value, "%.2f", metal->second);
            im.notes.push_back({Severity::Info, "MAT.LOOK.IMPORT_METAL",
                                "'" + im.name + "' is metal in the file (metallicFactor " + value + ") with no metal texture: the game "
                                "draws it reflecting the room rather than its colour, and on a moving object it looks like a mirror.", {}, {}});
        }
        for (const auto& [name, value] : m.scalars) im.body.scalar_params.emplace_back(rad_hash(name), value);
        // A body with nothing of its own reads as one wearing its stock family (material_author keeps that row's look).
        if (m.scalars.empty()) im.body.scalar_params.emplace_back(rad_hash("metallicFactor"), 0.f);
        const bool has_roughness = std::any_of(m.scalars.begin(), m.scalars.end(), [](const auto& s) { return s.first == "roughnessFactor"; }) ||
                                   std::any_of(m.bindings.begin(), m.bindings.end(), [](const mesh::SourceTextureBinding& b) {
                                       return b.input_name == "metallicroughness" || b.input_name == "roughness";
                                   });
        if (!has_roughness) {
            out.material_notes.push_back("'" + im.name + "' has no roughness in the file, so it imports fully rough (roughness 1, "
                                         "the glTF default). Change Roughness in Details > Look if it should shine.");
        }
        for (const mesh::SourceTextureBinding& b : m.bindings) {
            if (b.image < 0 || static_cast<std::size_t>(b.image) >= scene.images.size()) continue;
            const mesh::SourceImage& img = scene.images[static_cast<std::size_t>(b.image)];
            if (b.input_name == "basecolor" && im.file.base_texture.empty()) im.file.base_texture = image_label(img);
            if (img.bytes.empty()) continue;   // its file is missing: the reader warned, and the stand-in is drawn
            const codecs::InputRole role = import_role(b.input_name);
            const std::pair key{b.image, role};
            auto found = texture_of.find(key);
            if (found == texture_of.end()) {
                const bool named_by_uri = !img.uri.empty() && !img.uri.starts_with("data:");
                const std::string label = named_by_uri ? img.uri : img.name.empty() ? "image" + std::to_string(b.image) : img.name;
                const std::string where = "'" + im.name + "' " + b.input_name + ": " + label;
                const auto refuse_image = [&](std::span<const Diagnostic> why) {
                    out.material_notes.push_back(where + " was not imported: " + (why.empty() ? std::string("refused.") : why.front().message)
                                                 + " The material imports without it.");
                };
                const Result<u32> format = import_format(role);
                if (!format.has_value()) {
                    refuse_image(format.diagnostics());
                    continue;
                }
                const std::string file_name = image_file_name(img);
                TextureImportRequest request;
                request.file = img.bytes;
                request.file_name = file_name;
                request.dxgi_format = format.value();
                request.role = role;
                request.bc7_quality = codecs::BcQuality::Quick;   // Fast's quality at 1/25 of its time
                Result<TextureImportResult> imported = import_texture_cached(request);
                if (!imported.has_value()) {
                    refuse_image(imported.diagnostics());
                    continue;
                }
                for (const Diagnostic& note : imported.value().notes) out.material_notes.push_back(where + ": " + note.message);
                std::string stem = img.name.empty() && named_by_uri ? echo::path_utf8(echo::path_from_utf8(img.uri).stem()) : img.name;
                if (stem.empty()) stem = "image" + std::to_string(b.image);
                found = texture_of.emplace(key, static_cast<int>(out.textures.size())).first;
                texture_alpha.push_back(imported.value().alpha);
                out.textures.push_back({stem + "/" + b.input_name, image_content_hash(img.bytes), std::move(imported.value().body)});
            }
            model::TextureBinding binding;
            binding.input_name = rad_hash(b.input_name);
            im.body.bindings.push_back(binding);
            im.binding_textures.push_back(found->second);
        }
        const bool base_asked = std::any_of(m.bindings.begin(), m.bindings.end(), [](const mesh::SourceTextureBinding& b) { return b.input_name == "basecolor"; });
        im.file.texture_missing = base_asked && binding_of(im, "basecolor") == im.body.bindings.end();
        carry_emission(m, im);
        const auto base_map = binding_of(im, "basecolor");
        const Vec4& factor = m.base_color_factor;
        const bool emits = std::max({m.emissive.x, m.emissive.y, m.emissive.z}) > 0.f;
        if (base_map == im.body.bindings.end() && base_asked) {
            for (f32* c : {&im.body.bakecolor.x, &im.body.bakecolor.y, &im.body.bakecolor.z}) *c *= kDefaultImportAlbedo;
            im.approximated.push_back("base colour at 0.8 of the file's (its base map was not imported)");
        } else if (base_map == im.body.bindings.end() && factor.x == 1.f && factor.y == 1.f && factor.z == 1.f && factor.w >= 1.f && !emits
                   && detail::import_fix_mutant() != detail::ImportFixMutant::WhiteKept) {
            im.body.bakecolor = Vec4{kDefaultImportAlbedo, kDefaultImportAlbedo, kDefaultImportAlbedo, im.body.bakecolor.w};
            im.notes.push_back({Severity::Info, "UI.IMPORT.UNUSABLE_WHITE",
                                "'" + im.name + "' is plain white (1.0) with no texture in the file, which the baked light turns into glare; "
                                "it imports at 0.8, the editor's default base colour.", {}, {}});
        }
        if (im.alpha == MaterialAlpha::Opaque && base_map != im.body.bindings.end()
            && detail::import_fix_mutant() != detail::ImportFixMutant::TextureAlphaIgnored) {
            const int texture = im.binding_textures[static_cast<std::size_t>(base_map - im.body.bindings.begin())];
            if (texture >= 0 && static_cast<std::size_t>(texture) < texture_alpha.size()) im.base_alpha = texture_alpha[static_cast<std::size_t>(texture)];
        }
        // Carried to placement, where bind_to_family moves it onto the row's normalmap.intensity.
        const bool binds_normal = std::any_of(im.body.bindings.begin(), im.body.bindings.end(),
                                              [](const model::TextureBinding& b) { return b.input_name == rad_hash("normal"); });
        if (binds_normal && m.normal_scale != 1.f) im.body.scalar_params.emplace_back(rad_hash("normalTexture.scale"), m.normal_scale);
    }
}

struct Placed {
    const mesh::SourcePrimitive* primitive;
    Affine                       world;
    std::size_t                  node;
};

// Blender names a duplicate "<name>.001".
std::string_view without_blender_suffix(std::string_view name) {
    const std::size_t dot = name.rfind('.');
    if (dot == std::string_view::npos || dot + 4 != name.size()) return name;
    for (char c : name.substr(dot + 1)) {
        if (c < '0' || c > '9') return name;
    }
    return name.substr(0, dot);
}

f32 gap_between(const Aabb& a, const Aabb& b) {
    const f32 dx = std::max({0.f, a.lo.x - b.hi.x, b.lo.x - a.hi.x});
    const f32 dy = std::max({0.f, a.lo.y - b.hi.y, b.lo.y - a.hi.y});
    const f32 dz = std::max({0.f, a.lo.z - b.hi.z, b.lo.z - a.hi.z});
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

// Area-weighted vertex normals, for a source that carries none on some primitive.
void compute_normals(model::MeshBody& body) {
    body.normals.assign(body.positions.size(), Vec3{});
    for (std::size_t i = 0; i + 2 < body.indices.size(); i += 3) {
        const u32  a = body.indices[i], b = body.indices[i + 1], c = body.indices[i + 2];
        const Vec3 face = cross(sub(body.positions[b], body.positions[a]),
                                sub(body.positions[c], body.positions[a]));
        for (u32 v : {a, b, c}) body.normals[v] = add(body.normals[v], face);
    }
    for (Vec3& n : body.normals) n = normalized(n);
}

// Box projection for a source with no texture UVs: each vertex takes the two axes its normal is
// most across, one UV per metre. Without UVs every textured material samples one texel, and a stock
// glow or emissive material's mask there is black.
void box_project_uvs(model::MeshBody& body) {
    body.uv0.resize(body.positions.size());
    for (std::size_t v = 0; v < body.positions.size(); ++v) {
        const Vec3 p = body.positions[v];
        const Vec3 n = body.normals[v];
        const f32  ax = std::abs(n.x), ay = std::abs(n.y), az = std::abs(n.z);
        if (ax >= ay && ax >= az) body.uv0[v] = {n.x >= 0.f ? -p.z : p.z, -p.y};
        else if (ay >= az) body.uv0[v] = {p.x, n.y >= 0.f ? p.z : -p.z};
        else body.uv0[v] = {n.z >= 0.f ? p.x : -p.x, -p.y};
    }
}

// Per-vertex tangents from the UV gradients, summed over the vertex's triangles by area as
// MikkTSpace does, orthogonalised against the normal. `w` is the bitangent sign in the glTF sense
// (B = w * cross(N, T)) of the SOURCE space, which is what convert_tangent carries for an authored
// tangent, so a `handedness` of -1 (a mirroring basis) flips the engine-space sign back. A vertex
// whose UVs give no gradient takes any unit vector perpendicular to its normal.
void compute_tangents(model::MeshBody& body, f32 handedness) {
    const std::size_t n = body.positions.size();
    std::vector<Vec3> tangent(n, Vec3{}), bitangent(n, Vec3{});
    const bool uvs = body.uv0.size() == n;
    for (std::size_t i = 0; uvs && i + 2 < body.indices.size(); i += 3) {
        const u32  a = body.indices[i], b = body.indices[i + 1], c = body.indices[i + 2];
        const Vec3 e1 = sub(body.positions[b], body.positions[a]), e2 = sub(body.positions[c], body.positions[a]);
        const f32  du1 = body.uv0[b].x - body.uv0[a].x, dv1 = body.uv0[b].y - body.uv0[a].y;
        const f32  du2 = body.uv0[c].x - body.uv0[a].x, dv2 = body.uv0[c].y - body.uv0[a].y;
        const f32  det = du1 * dv2 - du2 * dv1;
        if (std::fabs(det) < 1e-12f) continue;
        // Scaling by |det| instead of dividing leaves each triangle weighted by its UV area.
        const f32  sign = det < 0.f ? -1.f : 1.f;
        const Vec3 t = mul(sub(mul(e1, dv2), mul(e2, dv1)), sign);
        const Vec3 bt = mul(sub(mul(e2, du1), mul(e1, du2)), sign);
        for (u32 v : {a, b, c}) {
            tangent[v] = add(tangent[v], t);
            bitangent[v] = add(bitangent[v], bt);
        }
    }
    body.tangents.resize(n);
    for (std::size_t v = 0; v < n; ++v) {
        const Vec3 normal = v < body.normals.size() ? body.normals[v] : Vec3{0.f, 0.f, 1.f};
        Vec3 t = sub(tangent[v], mul(normal, dot(normal, tangent[v])));
        if (dot(t, t) < 1e-20f) {
            const Vec3 axis = std::fabs(normal.x) < 0.9f ? Vec3{1.f, 0.f, 0.f} : Vec3{0.f, 1.f, 0.f};
            t = sub(axis, mul(normal, dot(normal, axis)));
        }
        t = normalized(t);
        const f32 w = dot(cross(normal, t), bitangent[v]) < 0.f ? -1.f : 1.f;
        body.tangents[v] = Vec4{t.x, t.y, t.z, w * handedness};
    }
}

// Splits at triangle granularity so no part exceeds the 16-bit index range. A primitive keeps its
// own submesh in every part it spans.
// `submesh_object` empty: parts split only at kMaxPartVertices. Otherwise a part never spans two objects, and each
// part records its object and that object's tier.
void split_into_parts(const model::MeshBody& merged, const std::vector<int>& submesh_material,
                      const std::vector<int>& submesh_object, const std::vector<u32>& object_tier, ImportedModel& out) {
    const std::size_t vertex_count = merged.positions.size();
    const bool        by_object = !submesh_object.empty();
    int               part_object = -1;
    std::vector<u32>  remap(vertex_count, 0);
    std::vector<u32>  stamp(vertex_count, 0);
    u32               part_id = 0;
    model::MeshBody   part;
    Aabb              bounds{};
    bool              first = true;

    const auto take_vertex = [&](u32 source) -> u32 {
        if (stamp[source] == part_id + 1) return remap[source];
        stamp[source] = part_id + 1;
        const auto index = static_cast<u32>(part.positions.size());
        remap[source] = index;
        part.positions.push_back(merged.positions[source]);
        grow(bounds, merged.positions[source], first);
        if (!merged.normals.empty()) part.normals.push_back(merged.normals[source]);
        if (!merged.tangents.empty()) part.tangents.push_back(merged.tangents[source]);
        if (!merged.uv0.empty()) part.uv0.push_back(merged.uv0[source]);
        if (!merged.uv1_lightmap.empty()) part.uv1_lightmap.push_back(merged.uv1_lightmap[source]);
        if (!merged.colors_rgba8.empty()) part.colors_rgba8.push_back(merged.colors_rgba8[source]);
        return index;
    };
    const auto close_submesh = [&]() {
        if (part.submeshes.empty()) return;
        model::MeshSubmesh& sm = part.submeshes.back();
        sm.index_count = static_cast<u32>(part.indices.size()) - sm.first_index;
        if (sm.index_count == 0) part.submeshes.pop_back();
    };
    int source_material = -1;
    const auto open_submesh = [&]() {
        model::MeshSubmesh sm;
        // Carried through the split in the id field and moved out when the part closes.
        sm.material = static_cast<ResourceId>(static_cast<u32>(source_material));
        sm.first_index = static_cast<u32>(part.indices.size());
        part.submeshes.push_back(sm);
    };
    const auto close_part = [&]() {
        close_submesh();
        if (part.indices.empty()) return;
        std::vector<int> materials;
        for (const model::MeshSubmesh& sm : part.submeshes) materials.push_back(static_cast<int>(static_cast<u32>(sm.material)));
        for (model::MeshSubmesh& sm : part.submeshes) sm.material = ResourceId{0};
        out.part_submesh_materials.push_back(std::move(materials));
        out.parts.push_back(std::move(part));
        out.part_bounds.push_back(bounds);
        if (by_object) {
            out.part_object.push_back(part_object);
            out.part_lod_tier.push_back(object_tier[static_cast<std::size_t>(part_object)]);
        }
        part = model::MeshBody{};
        first = true;
        ++part_id;
    };

    for (std::size_t s = 0; s < merged.submeshes.size(); ++s) {
        const model::MeshSubmesh& source = merged.submeshes[s];
        source_material = submesh_material[s];
        if (by_object && submesh_object[s] != part_object) {
            close_part();
            part_object = submesh_object[s];
        }
        open_submesh();
        const std::size_t end = std::size_t{source.first_index} + source.index_count;
        for (std::size_t i = source.first_index; i + 3 <= end; i += 3) {
            if (part.positions.size() + 3 > kMaxPartVertices) {
                close_part();
                open_submesh();
            }
            for (int k = 0; k < 3; ++k) part.indices.push_back(take_vertex(merged.indices[i + k]));
        }
        close_submesh();
    }
    close_part();
}

}  // namespace

class LightmapUnwrapJob {
public:
    LightmapUnwrapJob(model::MeshBody merged, std::vector<int> submesh_material, std::vector<int> submesh_object,
                      std::vector<u32> object_tier)
        : merged_(std::move(merged)), submesh_material_(std::move(submesh_material)), submesh_object_(std::move(submesh_object)),
          object_tier_(std::move(object_tier)), worker_([this](std::stop_token stop) { run(stop); }) {}

    bool ready() const { return done_.load(std::memory_order_acquire); }
    void cancel() { worker_.request_stop(); }
    // The finished parts and lightmap fields, or nullptr when the unwrap was cancelled.
    ImportedModel* wait() {
        done_.wait(false, std::memory_order_acquire);
        return cancelled_ ? nullptr : &result_;
    }

private:
    void run(std::stop_token stop) {
        const mesh::LightmapUvResult lightmap = mesh::ensure_lightmap_uv(merged_, stop);
        cancelled_ = lightmap.cancelled;
        if (!cancelled_) {
            result_.lightmap_uv = lightmap.origin;
            result_.lightmap_uv_stats = lightmap.stats;
            result_.lightmap_uv_note = lightmap.note;
            result_.has_lightmap_uv = lightmap.origin != mesh::LightmapUvOrigin::None;
            result_.vertices = merged_.positions.size();
            split_into_parts(merged_, submesh_material_, submesh_object_, object_tier_, result_);
        }
        merged_ = {};
        done_.store(true, std::memory_order_release);
        done_.notify_all();
    }

    model::MeshBody   merged_;
    std::vector<int>  submesh_material_;
    std::vector<int>  submesh_object_;
    std::vector<u32>  object_tier_;
    ImportedModel     result_;
    bool              cancelled_{};
    std::atomic<bool> done_{false};
    std::jthread      worker_;   // last: it starts once everything above is built, and joins first
};

std::optional<u64> exported_game_material(std::string_view material_name) {
    constexpr std::string_view kPrefix = "emk2:";
    constexpr std::size_t      kDigits = 16;
    if (!material_name.starts_with(kPrefix) || material_name.size() <= kPrefix.size() + kDigits
        || material_name[kPrefix.size() + kDigits] != ':') {
        return std::nullopt;
    }
    u64 id = 0;
    for (char c : material_name.substr(kPrefix.size(), kDigits)) {
        const int digit = c >= '0' && c <= '9'   ? c - '0'
                          : c >= 'a' && c <= 'f' ? c - 'a' + 10
                          : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                                 : -1;
        if (digit < 0) return std::nullopt;
        id = id << 4 | static_cast<u64>(digit);
    }
    if (id == 0) return std::nullopt;
    return id;
}

std::optional<LodNodeName> lod_node_name(std::string_view node_name) {
    const std::string_view name = without_blender_suffix(node_name);
    constexpr std::string_view kMarker = "_LOD";
    const std::size_t at = name.rfind(kMarker);
    const std::size_t digits = at == std::string_view::npos ? 0 : name.size() - at - kMarker.size();
    if (at == std::string_view::npos || at == 0 || digits == 0 || digits > 2) return std::nullopt;
    u32 tier = 0;
    for (char c : name.substr(at + kMarker.size())) {
        if (c < '0' || c > '9') return std::nullopt;
        tier = tier * 10 + static_cast<u32>(c - '0');
    }
    return LodNodeName{std::string(name.substr(0, at)), tier};
}

bool lightmap_uv_ready(const ImportedModel& model) { return !model.lightmap_job || model.lightmap_job->ready(); }

bool finish_lightmap_uv(ImportedModel& model) {
    if (!model.lightmap_job) return true;
    ImportedModel* done = model.lightmap_job->wait();
    if (done == nullptr) return false;
    model.parts = std::move(done->parts);
    model.part_bounds = std::move(done->part_bounds);
    model.part_submesh_materials = std::move(done->part_submesh_materials);
    model.part_object = std::move(done->part_object);
    model.part_lod_tier = std::move(done->part_lod_tier);
    model.lightmap_uv = done->lightmap_uv;
    model.lightmap_uv_stats = done->lightmap_uv_stats;
    model.lightmap_uv_note = std::move(done->lightmap_uv_note);
    model.has_lightmap_uv = done->has_lightmap_uv;
    model.vertices = done->vertices;
    model.lightmap_job.reset();
    return true;
}

void cancel_lightmap_uv(ImportedModel& model) {
    if (model.lightmap_job) model.lightmap_job->cancel();
}

namespace {
std::atomic<detail::RowsMutant> g_rows_mutant{detail::RowsMutant::None};
}  // namespace

void detail::set_rows_mutant(RowsMutant mutant) noexcept { g_rows_mutant.store(mutant); }

std::vector<ImportMaterialFileRow> import_material_rows(const ImportedModel& model) {
    std::vector<ImportMaterialFileRow> rows;
    rows.reserve(model.materials.size());
    std::map<std::string, int> seen;   // two file materials may share a name: the second reads "<name> (2)"
    for (const ImportedMaterial& m : model.materials) {
        ImportMaterialFileRow row;
        const int repeat = ++seen[m.name];
        row.slot = repeat == 1 ? m.name : m.name + " (" + std::to_string(repeat) + ")";
        if (g_rows_mutant.load() == detail::RowsMutant::IndexLabels) row.slot = "Slot " + std::to_string(rows.size() + 1);
        row.file_material = m.file.name;
        row.base_texture = m.file.base_texture;
        row.texture_missing = m.file.texture_missing;
        row.base_colour = m.file.base_colour;
        rows.push_back(std::move(row));
    }
    return rows;
}

bool format_declares_up_axis(const fs::path& file) {
    return lower_extension(file) != ".obj";   // Blender turns an .fbx upright as it converts it
}

void glow_from_base(ImportedMaterial& im) {
    const auto is_emission = [](const auto& s) {
        return s.first == rad_hash("emissive.r") || s.first == rad_hash("emissive.g") || s.first == rad_hash("emissive.b");
    };
    auto& scalars = im.body.scalar_params;
    scalars.erase(std::remove_if(scalars.begin(), scalars.end(), is_emission), scalars.end());
    scalars.emplace_back(rad_hash("emissive.r"), im.body.bakecolor.x);
    scalars.emplace_back(rad_hash("emissive.g"), im.body.bakecolor.y);
    scalars.emplace_back(rad_hash("emissive.b"), im.body.bakecolor.z);
    const auto base = binding_of(im, "basecolor");
    if (binding_of(im, "emissive") == im.body.bindings.end()) {
        if (base != im.body.bindings.end()) {
            const int texture = im.binding_textures[static_cast<std::size_t>(base - im.body.bindings.begin())];
            model::TextureBinding emissive;
            emissive.input_name = rad_hash("emissive");
            im.body.bindings.push_back(emissive);
            im.binding_textures.push_back(texture);
        } else {
            const Symbol64 slot{static_cast<u64>(rad_hash("layer0_emissive_map"))};
            const bool whitened = std::any_of(im.body.stock_textures.begin(), im.body.stock_textures.end(), [&](const auto& s) { return s.first == slot; });
            if (!whitened) im.body.stock_textures.emplace_back(slot, Symbol64{static_cast<u64>(rad_hash("common_white"))});
        }
    }
    im.body.bakecolor = Vec4{0.f, 0.f, 0.f, im.body.bakecolor.w};
}

ImportedMaterial default_imported_material() {
    ImportedMaterial m;
    m.name = "default";
    m.body.bakecolor = Vec4{kDefaultImportAlbedo, kDefaultImportAlbedo, kDefaultImportAlbedo, 1.0f};
    // Dielectric and fully rough: material_author gives an import with no roughnessFactor sqrtroughness 1.
    m.body.scalar_params.emplace_back(rad_hash("metallicFactor"), 0.0f);
    return m;
}

std::size_t give_bare_submeshes_the_default_material(model::Document& doc, ResourceNameHash name) {
    const auto is_bare = [&](const model::MeshSubmesh& sm) {
        const model::Resource* r = model::find_resource(doc, sm.material);
        // A slot swapped to a game material wears a MaterialEdit copy; that is a material too.
        return r == nullptr || (r->kind != model::ResourceKind::Material && r->kind != model::ResourceKind::MaterialEdit);
    };
    const auto has_bare = [&](const model::Resource& r) {
        const auto* body = std::get_if<model::MeshBody>(&r.body);
        return r.kind == model::ResourceKind::Mesh && body != nullptr && std::any_of(body->submeshes.begin(), body->submeshes.end(), is_bare);
    };
    if (std::none_of(doc.resources.begin(), doc.resources.end(), has_bare)) return 0;

    std::optional<ResourceId> material;
    u32 next_id = 1;
    for (const model::Resource& r : doc.resources) {
        next_id = std::max(next_id, static_cast<u32>(r.id) + 1);
        if (r.name != name) continue;
        if (r.kind != model::ResourceKind::Material) return 0;
        material = r.id;
    }
    if (!material) {
        material = static_cast<ResourceId>(next_id);
        doc.resources.push_back({*material, model::ResourceKind::Material, name, default_imported_material().body});
    }
    std::size_t changed = 0;
    for (model::Resource& r : doc.resources) {
        if (!has_bare(r)) continue;
        ++changed;
        for (model::MeshSubmesh& sm : std::get<model::MeshBody>(r.body).submeshes) {
            if (is_bare(sm)) sm.material = *material;
        }
    }
    return changed;
}

namespace {

constexpr std::string_view kModelExtensions[] = {".glb", ".gltf", ".obj", ".blend", ".fbx"};

constexpr std::string_view kInstallBlender = "Install Blender (free, from blender.org) and import the file again";

std::string blender_missing(std::string_view ext) {
    if (ext == ".blend") {
        return "Blender was not found on this PC, and opening a .blend file needs it. In "
               "Blender, use File > Export > glTF 2.0 and choose the .glb format, then "
               "import that .glb file here instead.";
    }
    return "Blender was not found on this PC, and the editor opens " + std::string(ext) + " files through it. "
           + std::string(kInstallBlender) + ", or in your 3D tool export as glTF (.glb) and import that.";
}

// Blender turns `file` into a plain GLB the reader takes. `missing` is the whole refusal when there is no Blender.
Status convert_through_blender(const ModelImportOptions& options, const std::string& missing, fs::path& glb,
                               std::vector<std::string>& light_notes) {
    Status status;
    const std::optional<fs::path> blender =
        options.blender.empty() ? find_blender() : std::optional<fs::path>(options.blender);
    if (!blender) {
        status.add({Severity::Blocking, "IMP.BLEND.NO_BLENDER", missing, echo::path_utf8(options.file), {}});
        return status;
    }
    const fs::path work = options.work_dir.empty() ? fs::temp_directory_path() / "emk2_import" : options.work_dir;
    glb = work / (options.file.stem() += ".glb");
    status = export_blend_to_glb(*blender, options.file, glb);
    for (const Diagnostic& d : status.diagnostics()) {
        if (d.code == "IMP.BLEND.LIGHT_SKIPPED") light_notes.push_back(d.message);
    }
    return status;
}

}  // namespace

std::span<const std::string_view> model_file_extensions() { return kModelExtensions; }

bool is_model_file(const fs::path& file) {
    const std::string ext = lower_extension(file);
    if (mesh::import_mutant("fbx-not-accepted") && ext == ".fbx") return false;
    return std::ranges::find(kModelExtensions, ext) != std::end(kModelExtensions);
}

std::string model_file_extensions_text() {
    std::string text;
    const std::size_t count = std::size(kModelExtensions);
    for (std::size_t i = 0; i < count; ++i) {
        if (i != 0) text += i + 1 == count ? " and " : ", ";
        text += kModelExtensions[i];
    }
    return text;
}

std::string model_file_needs(const fs::path& file) {
    const std::string ext = lower_extension(file);
    if ((ext != ".blend" && ext != ".fbx") || find_blender()) return {};
    return blender_missing(ext);
}

LightmapUvUpgrade give_imported_meshes_lightmap_uv(model::Document& doc) {
    LightmapUvUpgrade upgrade;
    for (model::Resource& r : doc.resources) {
        auto* body = std::get_if<model::MeshBody>(&r.body);
        if (r.kind != model::ResourceKind::Mesh || body == nullptr || !body->uv1_lightmap.empty()) continue;
        model::MeshBody unwrapped = *body;
        const mesh::LightmapUvResult result = mesh::ensure_lightmap_uv(unwrapped);
        if (result.origin == mesh::LightmapUvOrigin::None || unwrapped.positions.size() > kMaxPartVertices) {
            ++upgrade.unlit;
            continue;
        }
        *body = std::move(unwrapped);
        ++upgrade.upgraded;
    }
    return upgrade;
}

Result<keys::MapScopedKey> texture_resource_key(std::string_view level, std::string_view stem, const ImportedTexture& texture) {
    return keys::map_scoped(level, std::string(stem) + "/tex/" + texture.name + "/", foundation::HexKey(texture.content_hash));
}

Result<ImportedModel> import_model(const ModelImportOptions& options) {
    const fs::path& file = options.file;
    if (!std::isfinite(options.scale) || options.scale <= 0.f) {
        return refuse("IMP.MODEL.SCALE", "The scale must be a number above zero.", file);
    }
    std::error_code ec;
    if (!fs::is_regular_file(file, ec)) {
        return refuse("IMP.MODEL.NO_FILE", "There is no file at " + echo::path_utf8(file) + ".", file);
    }

    ImportedModel out;
    std::vector<Diagnostic> diags;
    mesh::SourceScene scene;
    bool read = false;
    mesh::SourceBasis basis = mesh::SourceBasis::YupRightHanded;
    const std::string ext = lower_extension(file);
    const auto refused_by = [](const Status& status) {
        return Result<ImportedModel>(std::vector<Diagnostic>(status.diagnostics().begin(), status.diagnostics().end()));
    };
    if (ext == ".blend" || ext == ".fbx") {
        fs::path glb;
        const Status converted = convert_through_blender(options, blender_missing(ext), glb, out.light_notes);
        if (!converted.ok()) return refused_by(converted);
        out.format = ext.substr(1);
        read = mesh::read_gltf(glb, scene, diags);
    } else if (ext == ".glb" || ext == ".gltf") {
        out.format = ext.substr(1);
        read = mesh::read_gltf(file, scene, diags);
        const auto packed = std::ranges::find(diags, std::string_view("IMP.GLTF.PACKED"), &Diagnostic::code);
        if (!read && packed != diags.end()) {
            // The reader's message is "<file> is packed with <what>".
            const std::string missing = packed->message + ", which the editor unpacks through Blender, and Blender was not "
                                        "found on this PC. " + std::string(kInstallBlender)
                                        + ", or export the model again as glTF with compression turned off.";
            fs::path glb;
            const Status converted = convert_through_blender(options, missing, glb, out.light_notes);
            if (!converted.ok()) return refused_by(converted);
            diags.clear();
            scene = {};
            read = mesh::read_gltf(glb, scene, diags);
        }
    } else if (ext == ".obj") {
        out.format = "obj";
        basis = options.up == UpAxis::Z ? mesh::SourceBasis::ZupRightHanded
                                        : mesh::SourceBasis::YupRightHanded;
        read = mesh::read_obj(file, scene, diags);
    } else {
        return refuse("IMP.MODEL.FORMAT",
                      "The editor imports " + model_file_extensions_text() + " files; '" + ext
                          + "' is not one of them. In your 3D tool, export as glTF (.glb) and import that.",
                      file);
    }
    if (!read) return Result<ImportedModel>(std::move(diags));
    out.basis = basis == mesh::SourceBasis::ZupRightHanded ? "Z-up, turned to Y-up" : "Y-up, as the file declares";
    const mesh::Basis3 matrix = mesh::basis_matrix(basis);

    // A mesh export's Every LOD file holds one object per tier, all in one place. Without Keep levels of detail an
    // import draws a single tier, so a tier above 0 is left out when its _LOD0 is in the file; a lone _LOD2 (the rest
    // deleted in Blender) still imports. With it every tier is kept, and a missing tier below the highest is refused.
    std::unordered_set<std::string> lod0_bases;
    std::unordered_map<std::string, std::vector<bool>> lod_tiers_of_base;
    std::vector<std::string> lod_bases_in_order;
    for (const mesh::SourceNode& node : scene.nodes) {
        const std::optional<LodNodeName> lod = lod_node_name(node.name);
        if (!lod || node.mesh < 0) continue;
        if (lod->tier == 0) lod0_bases.insert(lod->base);
        std::vector<bool>& tiers = lod_tiers_of_base[lod->base];
        if (tiers.empty()) lod_bases_in_order.push_back(lod->base);
        if (tiers.size() <= lod->tier) tiers.resize(std::size_t{lod->tier} + 1, false);
        tiers[lod->tier] = true;
    }
    if (options.keep_lods) {
        for (const std::string& base : lod_bases_in_order) {
            const std::vector<bool>& tiers = lod_tiers_of_base[base];
            const auto missing = std::ranges::find(tiers, false);
            if (missing == tiers.end()) continue;
            const std::string tier = std::to_string(missing - tiers.begin());
            return refuse("IMP.MODEL.LOD_GAP",
                          "'" + base + "' has levels of detail up to _LOD" + std::to_string(tiers.size() - 1) + " but no _LOD"
                              + tier + ". Export every level from " + base + "_LOD0 up, or turn off Keep levels of detail.",
                          file);
        }
    }
    std::size_t far_lods_skipped = 0;
    std::vector<Affine> world(scene.nodes.size());
    std::vector<Placed> placed;
    for (std::size_t i = 0; i < scene.nodes.size(); ++i) {
        const mesh::SourceNode& node = scene.nodes[i];
        const Affine local = from_trs(node.local);
        world[i] = node.parent >= 0 ? compose(world[static_cast<std::size_t>(node.parent)], local) : local;
        if (node.light >= 0 && static_cast<std::size_t>(node.light) < scene.lights.size()) {
            out.lights.push_back(imported_light(scene.lights[static_cast<std::size_t>(node.light)], world[i], matrix, options.scale));
        }
        if (node.mesh < 0 || static_cast<std::size_t>(node.mesh) >= scene.meshes.size()) continue;
        if (const std::optional<LodNodeName> lod = lod_node_name(node.name);
            !options.keep_lods && lod && lod->tier > 0 && lod0_bases.contains(lod->base)) {
            ++far_lods_skipped;
            continue;
        }
        for (const mesh::SourcePrimitive& p : scene.meshes[static_cast<std::size_t>(node.mesh)].primitives) {
            if (!p.positions.empty()) placed.push_back({&p, world[i], i});
        }
    }
    if (placed.empty()) {
        return refuse("IMP.MODEL.EMPTY", echo::path_utf8(file.filename()) + " holds no placed geometry.", file);
    }
    if (far_lods_skipped != 0) {
        out.placement_notes.push_back(std::to_string(far_lods_skipped) + (far_lods_skipped == 1 ? " far LOD object" : " far LOD objects")
                                      + " (_LOD1 and up) left out: an imported model draws one level of detail, its _LOD0.");
    }
    out.meshes = scene.meshes.size();
    out.materials_ignored = scene.materials.size();

    const auto all_have = [&](auto member, const char* name) {
        std::size_t with = 0;
        for (const Placed& p : placed) with += (p.primitive->*member).size() == p.primitive->positions.size() ? 1 : 0;
        if (with != 0 && with != placed.size()) out.dropped_attributes.emplace_back(name);
        return with == placed.size();
    };
    const bool normals = all_have(&mesh::SourcePrimitive::normals, "normals");
    const bool tangents = normals && all_have(&mesh::SourcePrimitive::tangents, "tangents");
    const bool uv0 = all_have(&mesh::SourcePrimitive::uv0, "uv0");
    const bool uv1 = all_have(&mesh::SourcePrimitive::uv1, "lightmap uv");
    const bool colors = all_have(&mesh::SourcePrimitive::colors_rgba8, "vertex colours");

    // Separate objects and Keep levels of detail: every node with placed geometry is an object, and so is each of its
    // ancestors, so a mesh-less node stays only as the parent of one that has geometry.
    const bool by_object = options.separate_objects || options.keep_lods;
    std::vector<int> object_index_of_node(scene.nodes.size(), -1);
    std::vector<u32> object_tier;
    if (by_object) {
        std::vector<bool> kept(scene.nodes.size(), false);
        for (const Placed& p : placed) {
            for (int n = static_cast<int>(p.node); n >= 0 && !kept[static_cast<std::size_t>(n)];
                 n = scene.nodes[static_cast<std::size_t>(n)].parent) {
                kept[static_cast<std::size_t>(n)] = true;
            }
        }
        for (std::size_t n = 0; n < scene.nodes.size(); ++n) {
            if (!kept[n]) continue;
            object_index_of_node[n] = static_cast<int>(out.objects.size());
            out.objects.push_back({scene.nodes[n].name, -1});
            const std::optional<LodNodeName> lod = lod_node_name(scene.nodes[n].name);
            object_tier.push_back(lod ? lod->tier : 0);
        }
        for (std::size_t n = 0; n < scene.nodes.size(); ++n) {
            const int parent = scene.nodes[n].parent;
            if (object_index_of_node[n] >= 0 && parent >= 0) {
                out.objects[static_cast<std::size_t>(object_index_of_node[n])].parent =
                    object_index_of_node[static_cast<std::size_t>(parent)];
            }
        }
    }

    model::MeshBody merged;
    std::vector<int> submesh_material;
    std::vector<int> submesh_object_index;
    std::vector<std::string> submesh_object;
    std::vector<ObjectBox> objects;
    std::vector<int> object_of_node(scene.nodes.size(), -1);
    for (const Placed& p : placed) {
        const mesh::SourcePrimitive& prim = *p.primitive;
        const auto base = static_cast<u32>(merged.positions.size());
        const bool mirrored = p.world.determinant() < 0.f;
        bool first_vertex = object_of_node[p.node] < 0;
        if (first_vertex) {
            object_of_node[p.node] = static_cast<int>(objects.size());
            objects.push_back({scene.nodes[p.node].name, {}, 0});
        }
        ObjectBox& object = objects[static_cast<std::size_t>(object_of_node[p.node])];
        // Primitives may share one vertex array (a mesh export's do): each takes only the vertices it indexes, in order.
        std::vector<u32> merged_of(prim.positions.size());
        std::vector<u32> taken;
        if (prim.indices.empty()) {
            for (u32 v = 0; v < merged_of.size(); ++v) merged_of[v] = v;
            taken = merged_of;
        } else {
            std::vector<bool> indexed(prim.positions.size(), false);
            for (u32 index : prim.indices)
                if (index < indexed.size()) indexed[index] = true;
            for (u32 v = 0; v < indexed.size(); ++v) {
                if (!indexed[v]) continue;
                merged_of[v] = static_cast<u32>(taken.size());
                taken.push_back(v);
            }
        }
        object.vertices += taken.size();
        for (const u32 v : taken) {
            merged.positions.push_back(mesh::convert_point(matrix, options.scale, p.world.point(prim.positions[v])));
            grow(object.bounds, merged.positions.back(), first_vertex);
            if (normals) {
                merged.normals.push_back(
                    normalized(mesh::convert_direction(matrix, normalized(p.world.normal(prim.normals[v])))));
            }
            if (tangents) {
                const Vec4 t = prim.tangents[v];
                const Vec3 xyz = normalized(p.world.linear({t.x, t.y, t.z}));
                merged.tangents.push_back(
                    mesh::convert_tangent(matrix, {xyz.x, xyz.y, xyz.z, mirrored ? -t.w : t.w}));
            }
            if (uv0) merged.uv0.push_back(prim.uv0[v]);
            if (uv1) merged.uv1_lightmap.push_back(prim.uv1[v]);
            if (colors) merged.colors_rgba8.push_back(prim.colors_rgba8[v]);
        }
        model::MeshSubmesh submesh;
        submesh.first_index = static_cast<u32>(merged.indices.size());
        const std::size_t index_count = prim.indices.empty() ? prim.positions.size() : prim.indices.size();
        for (std::size_t i = 0; i + 2 < index_count; i += 3) {
            u32 tri[3];
            for (int k = 0; k < 3; ++k) tri[k] = prim.indices.empty() ? static_cast<u32>(i + k) : prim.indices[i + k];
            if (tri[0] >= prim.positions.size() || tri[1] >= prim.positions.size() || tri[2] >= prim.positions.size()) {
                return refuse("IMP.MODEL.INDEX_RANGE",
                              echo::path_utf8(file.filename()) + " has a triangle that names a vertex it does not have.",
                              file);
            }
            // A mirroring node transform reverses winding; swap so faces still point outwards.
            if (mirrored && !mesh::import_mutant("mirror-keeps-winding")) std::swap(tri[1], tri[2]);
            for (u32 index : tri) merged.indices.push_back(base + merged_of[index]);
        }
        submesh.index_count = static_cast<u32>(merged.indices.size()) - submesh.first_index;
        if (submesh.index_count != 0) {
            merged.submeshes.push_back(submesh);
            submesh_material.push_back(prim.material >= 0 && static_cast<std::size_t>(prim.material) < scene.materials.size()
                                           ? prim.material : -1);
            submesh_object.push_back(object.name);
            if (by_object) submesh_object_index.push_back(object_index_of_node[p.node]);
        }
    }
    if (merged.indices.empty()) {
        return refuse("IMP.MODEL.EMPTY", echo::path_utf8(file.filename()) + " holds no triangles.", file);
    }
    if (!normals) {
        compute_normals(merged);
        out.normals_computed = true;
    }
    if (!uv0) {
        box_project_uvs(merged);
        out.uvs_generated = true;
        out.placement_notes.push_back("No texture UVs in the file: box-projected UVs were generated (1 per metre), "
                                      "so textured and glow materials draw on it.");
    }
    if (!tangents) {
        compute_tangents(merged, mesh::basis_determinant(matrix) < 0.f ? -1.f : 1.f);
        out.tangents_computed = true;
    }
    if (!options.defer_lightmap_uv) {
        const mesh::LightmapUvResult lightmap = mesh::ensure_lightmap_uv(merged);
        out.lightmap_uv = lightmap.origin;
        out.lightmap_uv_stats = lightmap.stats;
        out.lightmap_uv_note = lightmap.note;
        out.has_lightmap_uv = lightmap.origin != mesh::LightmapUvOrigin::None;
    }
    out.vertices = merged.positions.size();
    out.triangles = merged.indices.size() / 3;

    import_materials(scene, submesh_material, submesh_object, out);
    split_into_parts(merged, submesh_material, submesh_object_index, object_tier, out);
    if (options.defer_lightmap_uv) {
        // These parts are the preview's; the job re-splits the unwrapped mesh, whose seams add vertices.
        for (model::MeshBody& part : out.parts) part.uv1_lightmap.clear();
        out.lightmap_job = std::make_shared<LightmapUnwrapJob>(std::move(merged), std::move(submesh_material),
                                                               std::move(submesh_object_index), std::move(object_tier));
    }
    bool first = true;
    for (const Aabb& b : out.part_bounds) {
        grow(out.bounds, b.lo, first);
        grow(out.bounds, b.hi, first);
    }
    const DropAnchor anchor = drop_anchor(objects);
    out.drop_bounds = anchor.bounds;
    if (!anchor.outlying.empty()) {
        const ObjectBox& far = objects[anchor.outlying.front()];
        const std::string name = far.name.empty() ? "an unnamed object" : "'" + far.name + "'";
        out.placement_notes.push_back(std::to_string(anchor.outlying.size()) + (anchor.outlying.size() == 1 ? " object lies" : " objects lie")
                                      + " far from the rest of the model (" + name + ", "
                                      + std::to_string(static_cast<long>(gap_between(anchor.bounds, far.bounds)))
                                      + " m away). The drop point ignores it; it keeps its place relative to the rest.");
    }
    // A read that succeeded kept only Warnings (what it healed); the dialog, the agent and a reimport report them.
    Result<ImportedModel> imported(std::move(out));
    for (Diagnostic& d : diags) imported.add(std::move(d));
    return imported;
}

DropAnchor drop_anchor(std::span<const ObjectBox> objects) {
    DropAnchor anchor;
    if (objects.empty()) return anchor;
    const auto diagonal = [](const Aabb& b) {
        const Vec3 d = sub(b.hi, b.lo);
        return dot(d, d);
    };
    std::size_t seed = 0;
    for (std::size_t i = 1; i < objects.size(); ++i) {
        if (diagonal(objects[i].bounds) > diagonal(objects[seed].bounds)) seed = i;
    }
    std::vector<bool> joined(objects.size(), false);
    joined[seed] = true;
    anchor.bounds = objects[seed].bounds;
    for (bool grew = true; grew;) {
        grew = false;
        const Vec3 size = sub(anchor.bounds.hi, anchor.bounds.lo);
        const f32 reach = std::max({kDropReach, size.x, size.y, size.z});
        for (std::size_t i = 0; i < objects.size(); ++i) {
            if (joined[i] || gap_between(anchor.bounds, objects[i].bounds) > reach) continue;
            joined[i] = true;
            grew = true;
            bool unused = false;
            grow(anchor.bounds, objects[i].bounds.lo, unused);
            grow(anchor.bounds, objects[i].bounds.hi, unused);
        }
    }
    for (std::size_t i = 0; i < objects.size(); ++i) {
        if (!joined[i]) anchor.outlying.push_back(i);
    }
    return anchor;
}

}  // namespace echo::importers
