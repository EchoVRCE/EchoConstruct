#include <ui/picture_panel.hpp>

#include <ui/decal_place.hpp>
#include <ui/handle_math.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace echo::ui {
namespace fs = std::filesystem;
namespace {

constexpr f32 kHalfThickness = 0.01f;

struct Vertex {
    f32 position[3];
    f32 normal[3];
    f32 uv[2];
};
static_assert(sizeof(Vertex) == 32);

std::string base64(const u8* bytes, std::size_t size) {
    constexpr std::string_view kDigits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (std::size_t i = 0; i < size; i += 3) {
        const std::size_t have = std::min<std::size_t>(3, size - i);
        const u32 group = u32(bytes[i]) << 16 | (have > 1 ? u32(bytes[i + 1]) << 8 : 0) | (have > 2 ? u32(bytes[i + 2]) : 0);
        for (std::size_t k = 0; k < 4; ++k) out += k <= have ? kDigits[group >> (18 - 6 * k) & 63] : '=';
    }
    return out;
}

// A path as a glTF uri: everything that means something in a uri or in JSON is escaped.
std::string uri_of(const fs::path& file) {
    std::string out;
    for (const char c : echo::path_utf8(file)) {
        const auto u = static_cast<unsigned char>(c);
        if (std::isalnum(u) != 0 || std::string_view("/:.-_~").find(c) != std::string_view::npos) {
            out += c;
        } else if (c == '\\') {
            out += '/';
        } else {
            char code[4];
            std::snprintf(code, sizeof code, "%%%02X", u);
            out += code;
        }
    }
    return out;
}

std::string json_text(std::string_view text) {
    std::string out;
    for (const char c : text) {
        if (c == '"' || c == '\\') out += '\\';
        out += c;
    }
    return out;
}

std::string number(f32 v) {
    char text[32];
    std::snprintf(text, sizeof text, "%.6g", v);
    return text;
}

u64 hash_of(std::string_view text) {
    u64 hash = 0xcbf29ce484222325ull;
    for (const char c : text) hash = (hash ^ static_cast<unsigned char>(c)) * 0x100000001b3ull;
    return hash;
}

std::string material_json(const std::string& name, const PicturePanel& panel) {
    std::string out = "{\"name\":\"" + name + "\",\"pbrMetallicRoughness\":{\"baseColorTexture\":{\"index\":0},\"metallicFactor\":0,\"roughnessFactor\":1}";
    if (panel.see_through && panel.alpha == importers::TextureAlpha::Binary) out += ",\"alphaMode\":\"MASK\"";
    if (panel.see_through && panel.alpha == importers::TextureAlpha::Graded) out += ",\"alphaMode\":\"BLEND\"";
    if (panel.glows) out += ",\"extensions\":{\"KHR_materials_unlit\":{}}";
    return out + "}";
}

}  // namespace

// Any scale, so the thickness is compared with the height, which write_picture_panel makes 1 m.
bool is_picture_panel(const model::MeshBody& mesh) {
    if (mesh.indices.size() != 12 || mesh.positions.empty()) return false;
    const auto [bottom, top] = std::ranges::minmax(mesh.positions, {}, &Vec3::y);
    const auto [back, front] = std::ranges::minmax(mesh.positions, {}, &Vec3::z);
    const f32  height = top.y - bottom.y, thickness = height * 2 * kHalfThickness, slack = thickness * 0.05f;
    return height > 0 && std::abs(front.z - back.z - thickness) < slack && std::ranges::all_of(mesh.positions, [&](const Vec3& p) {
        return std::min(p.y - bottom.y, top.y - p.y) < slack && std::min(p.z - back.z, front.z - p.z) < slack;
    });
}

Result<std::vector<u8>> picture_panel_png(const model::Document& doc, u64 material) {
    for (const model::Resource& r : doc.resources) {
        const auto* const body = std::get_if<model::MaterialBody>(&r.body);
        if (body == nullptr || static_cast<u64>(r.name) != material || body->bindings.empty()) continue;
        const model::Resource* const texture = model::find_resource(doc, body->bindings.front().texture);
        if (const auto* const picture = texture != nullptr ? std::get_if<model::TextureBody>(&texture->body) : nullptr)
            return importers::export_texture_png(*picture, codecs::InputRole::Albedo);
    }
    return std::vector<Diagnostic>{{Severity::Blocking, "UI.PICTURE.GONE", "This picture is no longer in the map. Import it again.", {}, {}}};
}

bool is_picture_file(const fs::path& file) {
    constexpr std::array<std::string_view, 10> kTypes{".png", ".jpg", ".jpeg", ".bmp", ".tif", ".tiff", ".gif", ".tga", ".hdr", ".dds"};
    std::string type = echo::path_utf8(file.extension());
    std::ranges::transform(type, type.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return std::ranges::find(kTypes, type) != kTypes.end();
}

PictureSpot picture_spot(Vec3 point, Vec3 normal, Vec3 camera_up, Vec3 camera_forward) {
    const bool lying = std::abs(normal.y) > 0.99f;
    // A decal shows along its -z, a panel along its +z.
    return {point, decal_placement(point, {-normal.x, -normal.y, -normal.z}, lying ? camera_up : Vec3{0, 1, 0}, camera_forward).rot};
}

Trs hung_picture(const model::MeshBody& panel, const PictureSpot& spot, Vec3 scale) {
    const auto [left, right] = std::ranges::minmax(panel.positions, {}, &Vec3::x);
    const auto [bottom, top] = std::ranges::minmax(panel.positions, {}, &Vec3::y);
    const f32  back = std::ranges::min(panel.positions, {}, &Vec3::z).z;
    Trs        pose;
    pose.pos = spot.point;
    pose.rot = spot.turn;
    pose.scale = scale;
    const Vec3 middle = inspect::local_to_world(pose, {(left.x + right.x) * 0.5f, (bottom.y + top.y) * 0.5f, back});
    const Vec3 off = inspect::rotate(spot.turn, {0.f, 0.f, kDecalSurfaceOffset});
    pose.pos = {2 * spot.point.x - middle.x + off.x, 2 * spot.point.y - middle.y + off.y, 2 * spot.point.z - middle.z + off.z};
    return pose;
}

Result<fs::path> write_picture_panel(const fs::path& picture, const PicturePanel& panel, const fs::path& folder) {
    const auto refused = [](std::string message) {
        return Result<fs::path>(std::vector<Diagnostic>{{Severity::Blocking, "UI.PICTURE.WRITE", std::move(message), {}, {}}});
    };
    const f32 x = panel.width_per_height * 0.5f, z = kHalfThickness;
    const std::array<Vertex, 8> vertices{{
        {{-x, 0, z}, {0, 0, 1}, {0, 1}}, {{x, 0, z}, {0, 0, 1}, {1, 1}}, {{x, 1, z}, {0, 0, 1}, {1, 0}}, {{-x, 1, z}, {0, 0, 1}, {0, 0}},
        {{x, 0, -z}, {0, 0, -1}, {0, 1}}, {{-x, 0, -z}, {0, 0, -1}, {1, 1}}, {{-x, 1, -z}, {0, 0, -1}, {1, 0}}, {{x, 1, -z}, {0, 0, -1}, {0, 0}},
    }};
    constexpr std::array<u16, 12> kIndices{0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7};
    std::vector<u8> buffer(sizeof vertices + sizeof kIndices);
    std::memcpy(buffer.data(), vertices.data(), sizeof vertices);
    std::memcpy(buffer.data() + sizeof vertices, kIndices.data(), sizeof kIndices);

    std::error_code   ec;
    const fs::path    source = fs::absolute(picture, ec);
    const std::string stem = echo::path_utf8(picture.stem());
    const std::string name = json_text(stem);
    std::string text = "{\"asset\":{\"version\":\"2.0\",\"generator\":\"EchoConstruct picture\"},\"scene\":0,\"scenes\":[{\"nodes\":[0]}],";
    if (panel.glows) text += "\"extensionsUsed\":[\"KHR_materials_unlit\"],";
    text += "\"nodes\":[{\"name\":\"" + name + "\",\"mesh\":0}],\"meshes\":[{\"name\":\"" + name
          + "\",\"primitives\":[{\"attributes\":{\"POSITION\":0,\"NORMAL\":1,\"TEXCOORD_0\":2},\"indices\":3,\"material\":0}]}],";
    text += "\"materials\":[" + material_json(name, panel) + "],\"textures\":[{\"source\":0}],\"images\":[{\"uri\":\"" + uri_of(source) + "\"}],";
    text += "\"accessors\":[{\"bufferView\":0,\"componentType\":5126,\"count\":8,\"type\":\"VEC3\",\"min\":[" + number(-x) + ",0," + number(-z)
          + "],\"max\":[" + number(x) + ",1," + number(z) + "]},"
          + "{\"bufferView\":0,\"byteOffset\":12,\"componentType\":5126,\"count\":8,\"type\":\"VEC3\"},"
          + "{\"bufferView\":0,\"byteOffset\":24,\"componentType\":5126,\"count\":8,\"type\":\"VEC2\"},"
          + "{\"bufferView\":1,\"componentType\":5123,\"count\":12,\"type\":\"SCALAR\"}],";
    text += "\"bufferViews\":[{\"buffer\":0,\"byteLength\":" + std::to_string(sizeof vertices) + ",\"byteStride\":32},{\"buffer\":0,\"byteOffset\":"
          + std::to_string(sizeof vertices) + ",\"byteLength\":" + std::to_string(sizeof kIndices) + "}],";
    text += "\"buffers\":[{\"byteLength\":" + std::to_string(buffer.size()) + ",\"uri\":\"data:application/octet-stream;base64,"
          + base64(buffer.data(), buffer.size()) + "\"}]}";

    char own_folder[17];
    std::snprintf(own_folder, sizeof own_folder, "%016llx", static_cast<unsigned long long>(hash_of(text)));
    const fs::path target = folder / own_folder / echo::path_from_utf8(stem + ".gltf");
    fs::create_directories(target.parent_path(), ec);
    if (ec) return refused("The editor cannot write to " + echo::path_utf8(folder) + ".");
    const Status written = fs_bytes::write_all_bytes(target, std::span(reinterpret_cast<const u8*>(text.data()), text.size()));
    if (!written.ok()) return refused("The editor cannot write to " + echo::path_utf8(folder) + ".");
    return target;
}

}  // namespace echo::ui
