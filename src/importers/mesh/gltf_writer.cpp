#include <echo/importers/mesh/gltf_writer.hpp>

#include <echo/foundation/hex_key.hpp>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <ostream>
#include <set>

namespace echo::importers::mesh {
namespace {

Result<std::vector<u8>> refused(std::string code, std::string message) {
    return std::vector<Diagnostic>{{Severity::Blocking, std::move(code), std::move(message), {}, {}}};
}

void escape_into(std::string& out, std::string_view s) {
    for (const char c : s) {
        const auto u = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (u < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\u%04x", u);
            out += buf;
        } else {
            out += c;
        }
    }
}

void append_escaped(std::string& out, std::string_view s) {
    out += '"';
    escape_into(out, s);
    out += '"';
}

constexpr std::size_t kIdDigits = 16;

// JSON text whose ids stay numbers: each id is a kIdDigits-wide hole at its offset, spelled only into the stream.
struct KeyedJson {
    std::string                              text;
    std::vector<std::pair<std::size_t, u64>> ids;   // (offset in text, id), in offset order

    std::size_t size() const { return text.size() + ids.size() * kIdDigits; }
    KeyedJson& operator+=(std::string_view s) {
        text += s;
        return *this;
    }
    KeyedJson& operator+=(char c) {
        text += c;
        return *this;
    }
    KeyedJson& operator+=(const KeyedJson& more) {
        for (const auto& [at, id] : more.ids) ids.emplace_back(text.size() + at, id);
        text += more.text;
        return *this;
    }
};

void append_escaped(KeyedJson& out, std::string_view s) { append_escaped(out.text, s); }

void append_keyed(KeyedJson& out, const GltfKeyText& v) {
    out.text += '"';
    escape_into(out.text, v.lead);
    for (std::size_t i = 0; i < v.ids.size(); ++i) {
        if (i != 0) out.text += ':';
        out.ids.emplace_back(out.text.size(), v.ids[i]);
    }
    escape_into(out.text, v.tail);
    out.text += '"';
}

// The members of one JSON object whose names come from data (extras, input names). read_gltf refuses a duplicate
// name, and two names can agree (two inputs still "unnamed id" before the names flush), so a name already written
// takes " (2)", " (3)", ...: the object can never hold one twice.
class DataMembers {
public:
    explicit DataMembers(KeyedJson& out) : out_(out) {}

    // Writes the separator and the unique name with its ':', ready for the value.
    KeyedJson& name(std::string_view wanted) {
        std::string unique(wanted);
        for (int n = 2; !written_.insert(unique).second; ++n) unique = std::string(wanted) + " (" + std::to_string(n) + ')';
        if (written_.size() > 1) out_ += ',';
        append_escaped(out_, unique);
        out_ += ':';
        return out_;
    }

private:
    KeyedJson&            out_;
    std::set<std::string> written_;
};

void stream_json(std::ostream& out, const KeyedJson& json) {
    std::size_t at = 0;
    for (const auto& [hole, id] : json.ids) {
        out.write(json.text.data() + at, static_cast<std::streamsize>(hole - at));
        out << foundation::HexKey(id, foundation::kHex16);
        at = hole;
    }
    out.write(json.text.data() + at, static_cast<std::streamsize>(json.text.size() - at));
}

struct Glb {
    KeyedJson       json;   // padded to 4 bytes
    std::vector<u8> body;   // padded to 4 bytes
};

std::string num(f32 v) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.9g", static_cast<double>(v));
    return buf;
}

class Binary {
public:
    // Appends `size` bytes at a 4-aligned offset and returns that offset.
    std::size_t put(const void* data, std::size_t size) {
        while (bytes_.size() % 4 != 0) bytes_.push_back(0);
        const std::size_t at = bytes_.size();
        bytes_.resize(at + size);
        if (size != 0) std::memcpy(bytes_.data() + at, data, size);
        return at;
    }
    std::vector<u8>& bytes() { return bytes_; }

private:
    std::vector<u8> bytes_;
};

Vec3 unit_or_up(Vec3 v, std::size_t& fixed) {
    const f32 len = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    if (!(len > 1e-8f) || !std::isfinite(len)) {
        ++fixed;
        return {0.f, 1.f, 0.f};
    }
    return {v.x / len, v.y / len, v.z / len};
}

bool finite(Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
bool finite(Vec2 v) { return std::isfinite(v.x) && std::isfinite(v.y); }

std::string check(const GltfScene& scene) {
    for (const GltfMesh& m : scene.meshes) {
        const std::size_t n = m.positions.size();
        const auto sized = [n](std::size_t count) { return count == 0 || count == n; };
        if (n == 0) return m.name + " has no vertices";
        if (!sized(m.normals.size()) || !sized(m.tangents.size()) || !sized(m.uv0.size()) || !sized(m.uv1.size()))
            return m.name + " has an attribute whose count is not its vertex count";
        if (!m.tangents.empty() && m.normals.empty()) return m.name + " has tangents without normals";
        if (m.indices.empty() || m.indices.size() % 3 != 0) return m.name + " has no whole triangle list";
        for (const u32 i : m.indices)
            if (i >= n) return m.name + " has an index past its vertices";
        for (const Vec3& p : m.positions)
            if (!finite(p)) return m.name + " has a position that is not a finite number";
        for (const std::vector<Vec2>* uv : {&m.uv0, &m.uv1})
            for (const Vec2& t : *uv)
                if (!finite(t)) return m.name + " has a UV that is not a finite number";
        if (m.parts.empty()) return m.name + " has no material parts";
        for (const GltfPart& p : m.parts) {
            if (p.index_count == 0 || p.index_count % 3 != 0 || u64{p.first_index} + p.index_count > m.indices.size())
                return m.name + " has a part outside its indices";
            if (p.material >= scene.materials.size()) return m.name + " has a part naming no material";
        }
    }
    for (const GltfMaterial& mat : scene.materials) {
        for (const std::optional<u32> i : {mat.base_colour, mat.normal})
            if (i && *i >= scene.images.size()) return mat.name + " names an image past the images";
        for (const auto& [input, i] : mat.textures)
            if (i >= scene.images.size()) return mat.name + " names an image past the images";
    }
    for (const GltfImage& img : scene.images)
        if (img.png.empty()) return "image " + img.name + " is empty";
    return {};
}

Result<Glb> build_glb(const GltfScene& scene) {
    using Out = Result<Glb>;
    const auto refuse = [](std::string code, std::string message) {
        return Out(std::vector<Diagnostic>{{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
    };
    if (scene.meshes.empty()) return refuse("GLTF.WRITE.EMPTY", "Nothing to export: no mesh.");
    if (const std::string why = check(scene); !why.empty()) return refuse("GLTF.WRITE.INCONSISTENT", "The mesh export stopped: " + why + ".");

    Binary bin;
    std::string views, accessors, meshes;
    KeyedJson   nodes;
    std::size_t view_count = 0, accessor_count = 0;
    const auto add_view = [&](std::size_t offset, std::size_t length, int target) {
        if (view_count != 0) views += ',';
        views += "{\"buffer\":0,\"byteOffset\":" + std::to_string(offset) + ",\"byteLength\":" + std::to_string(length);
        if (target != 0) views += ",\"target\":" + std::to_string(target);
        views += '}';
        return view_count++;
    };
    const auto add_accessor = [&](std::size_t view, std::size_t offset, std::size_t count, int component, const char* type,
                                  const std::string& bounds) {
        if (accessor_count != 0) accessors += ',';
        accessors += "{\"bufferView\":" + std::to_string(view) + ",\"byteOffset\":" + std::to_string(offset) + ",\"componentType\":" +
                     std::to_string(component) + ",\"count\":" + std::to_string(count) + ",\"type\":\"" + type + '"' + bounds + '}';
        return accessor_count++;
    };
    const auto vertex_accessor = [&](const void* data, std::size_t count, std::size_t stride, const char* type,
                                     const std::string& bounds = {}) {
        const std::size_t view = add_view(bin.put(data, count * stride), count * stride, 34962);
        return add_accessor(view, 0, count, 5126, type, bounds);
    };

    for (std::size_t mi = 0; mi < scene.meshes.size(); ++mi) {
        const GltfMesh& m = scene.meshes[mi];
        const std::size_t n = m.positions.size();
        Vec3 lo{std::numeric_limits<f32>::max(), std::numeric_limits<f32>::max(), std::numeric_limits<f32>::max()};
        Vec3 hi{-lo.x, -lo.y, -lo.z};
        for (const Vec3& p : m.positions) {
            lo = {std::fmin(lo.x, p.x), std::fmin(lo.y, p.y), std::fmin(lo.z, p.z)};
            hi = {std::fmax(hi.x, p.x), std::fmax(hi.y, p.y), std::fmax(hi.z, p.z)};
        }
        std::string attributes = "\"POSITION\":" + std::to_string(vertex_accessor(
            m.positions.data(), n, sizeof(Vec3), "VEC3",
            ",\"min\":[" + num(lo.x) + ',' + num(lo.y) + ',' + num(lo.z) + "],\"max\":[" + num(hi.x) + ',' + num(hi.y) + ',' + num(hi.z) + ']'));
        std::size_t fixed_normals = 0, fixed_tangents = 0;
        if (!m.normals.empty()) {
            std::vector<Vec3> unit(n);
            for (std::size_t i = 0; i < n; ++i) unit[i] = unit_or_up(m.normals[i], fixed_normals);
            attributes += ",\"NORMAL\":" + std::to_string(vertex_accessor(unit.data(), n, sizeof(Vec3), "VEC3"));
        }
        if (!m.tangents.empty()) {
            std::vector<Vec4> unit(n);
            for (std::size_t i = 0; i < n; ++i) {
                const Vec4& t = m.tangents[i];
                const Vec3 xyz = unit_or_up({t.x, t.y, t.z}, fixed_tangents);
                unit[i] = {xyz.x, xyz.y, xyz.z, t.w < 0.f ? -1.f : 1.f};
            }
            attributes += ",\"TANGENT\":" + std::to_string(vertex_accessor(unit.data(), n, sizeof(Vec4), "VEC4"));
        }
        if (!m.uv0.empty()) attributes += ",\"TEXCOORD_0\":" + std::to_string(vertex_accessor(m.uv0.data(), n, sizeof(Vec2), "VEC2"));
        if (!m.uv1.empty()) attributes += ",\"TEXCOORD_1\":" + std::to_string(vertex_accessor(m.uv1.data(), n, sizeof(Vec2), "VEC2"));

        const std::size_t index_view = add_view(bin.put(m.indices.data(), m.indices.size() * 4), m.indices.size() * 4, 34963);
        if (mi != 0) meshes += ',';
        meshes += "{\"name\":";
        append_escaped(meshes, m.name);
        meshes += ",\"primitives\":[";
        for (std::size_t pi = 0; pi < m.parts.size(); ++pi) {
            const GltfPart& p = m.parts[pi];
            const std::size_t indices = add_accessor(index_view, std::size_t{p.first_index} * 4, p.index_count, 5125, "SCALAR", {});
            if (pi != 0) meshes += ',';
            meshes += "{\"attributes\":{" + attributes + "},\"indices\":" + std::to_string(indices) + ",\"material\":" +
                      std::to_string(p.material) + ",\"mode\":4}";
        }
        meshes += "]}";

        if (mi != 0) nodes += ',';
        nodes += "{\"name\":";
        append_escaped(nodes, m.name);
        nodes += ",\"mesh\":" + std::to_string(mi);
        if (m.transform) {
            Trs t = *m.transform;
            const f32 rot_len = std::sqrt(t.rot.x * t.rot.x + t.rot.y * t.rot.y + t.rot.z * t.rot.z + t.rot.w * t.rot.w);
            t.rot = rot_len > 1e-8f ? Quat{t.rot.x / rot_len, t.rot.y / rot_len, t.rot.z / rot_len, t.rot.w / rot_len} : Quat{0.f, 0.f, 0.f, 1.f};
            nodes += ",\"translation\":[" + num(t.pos.x) + ',' + num(t.pos.y) + ',' + num(t.pos.z) + "],\"rotation\":[" + num(t.rot.x) +
                     ',' + num(t.rot.y) + ',' + num(t.rot.z) + ',' + num(t.rot.w) + "],\"scale\":[" + num(t.scale.x) + ',' +
                     num(t.scale.y) + ',' + num(t.scale.z) + ']';
        }
        std::vector<std::pair<std::string, GltfKeyText>> extras = m.extras;
        if (fixed_normals != 0) extras.emplace_back("emk2_zero_normals_set_up", std::to_string(fixed_normals));
        if (fixed_tangents != 0) extras.emplace_back("emk2_zero_tangents_set_up", std::to_string(fixed_tangents));
        if (!extras.empty()) {
            nodes += ",\"extras\":{";
            DataMembers members(nodes);
            for (const auto& [key, value] : extras) append_keyed(members.name(key), value);
            nodes += '}';
        }
        nodes += '}';
    }

    std::string images, textures;
    for (std::size_t i = 0; i < scene.images.size(); ++i) {
        const GltfImage& img = scene.images[i];
        const std::size_t view = add_view(bin.put(img.png.data(), img.png.size()), img.png.size(), 0);
        if (i != 0) {
            images += ',';
            textures += ',';
        }
        images += "{\"name\":";
        append_escaped(images, img.name);
        images += ",\"mimeType\":\"image/png\",\"bufferView\":" + std::to_string(view) + '}';
        textures += "{\"source\":" + std::to_string(i) + '}';
    }

    KeyedJson materials;
    for (std::size_t i = 0; i < scene.materials.size(); ++i) {
        const GltfMaterial& mat = scene.materials[i];
        if (i != 0) materials += ',';
        materials += "{\"name\":";
        if (mat.game_material) append_keyed(materials, GltfKeyText("emk2:", {*mat.game_material}, ":" + mat.name));
        else append_escaped(materials, mat.name);
        materials += ",\"pbrMetallicRoughness\":{\"metallicFactor\":0";
        if (mat.base_colour) materials += ",\"baseColorTexture\":{\"index\":" + std::to_string(*mat.base_colour) + '}';
        materials += '}';
        if (mat.normal) materials += ",\"normalTexture\":{\"index\":" + std::to_string(*mat.normal) + '}';
        if (!mat.textures.empty()) {
            materials += ",\"extras\":{\"emk2_textures\":{";
            DataMembers members(materials);
            for (const auto& [input, image] : mat.textures) members.name(input) += std::to_string(image);
            materials += "}}";
        }
        materials += '}';
    }

    std::vector<u8>& body = bin.bytes();
    while (body.size() % 4 != 0) body.push_back(0);
    std::string scene_nodes;
    for (std::size_t i = 0; i < scene.meshes.size(); ++i) scene_nodes += (i != 0 ? "," : "") + std::to_string(i);
    Glb glb;
    KeyedJson& json = glb.json;
    json += "{\"asset\":{\"version\":\"2.0\",\"generator\":\"EchoConstruct mesh export\"},\"scene\":0,\"scenes\":[{\"nodes\":[" + scene_nodes +
            "]}],\"nodes\":[";
    json += nodes;
    json += "],\"meshes\":[" + meshes + "],\"materials\":[";
    json += materials;
    json += "],\"accessors\":[" + accessors + "],\"bufferViews\":[" + views + "],\"buffers\":[{\"byteLength\":" + std::to_string(body.size()) + "}]";
    if (!scene.images.empty()) json += ",\"images\":[" + images + "],\"textures\":[" + textures + ']';
    json += '}';
    while (json.size() % 4 != 0) json += ' ';
    if (12 + 8 + json.size() + 8 + body.size() > std::numeric_limits<u32>::max())
        return refuse("GLTF.WRITE.TOO_BIG", "The export is larger than a .glb can hold (4 GB).");
    glb.body = std::move(body);
    return glb;
}

void put32(std::vector<u8>& out, u32 v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<u8>(v >> (8 * i)));
}

// The 12-byte header and the JSON chunk's 8-byte header.
std::vector<u8> glb_head(const Glb& glb) {
    std::vector<u8> head;
    put32(head, 0x46546C67u);
    put32(head, 2);
    put32(head, static_cast<u32>(12 + 8 + glb.json.size() + 8 + glb.body.size()));
    put32(head, static_cast<u32>(glb.json.size()));
    put32(head, 0x4E4F534Au);
    return head;
}

std::vector<u8> bin_head(const Glb& glb) {
    std::vector<u8> head;
    put32(head, static_cast<u32>(glb.body.size()));
    put32(head, 0x004E4942u);
    return head;
}

}  // namespace

Status write_glb(std::ostream& out, const GltfScene& scene) {
    Result<Glb> glb = build_glb(scene);
    if (!glb.has_value()) return Status(std::vector<Diagnostic>(glb.diagnostics().begin(), glb.diagnostics().end()));
    const std::vector<u8> head = glb_head(glb.value());
    const std::vector<u8> bin = bin_head(glb.value());
    out.write(reinterpret_cast<const char*>(head.data()), static_cast<std::streamsize>(head.size()));
    stream_json(out, glb.value().json);
    out.write(reinterpret_cast<const char*>(bin.data()), static_cast<std::streamsize>(bin.size()));
    out.write(reinterpret_cast<const char*>(glb.value().body.data()), static_cast<std::streamsize>(glb.value().body.size()));
    return Status{};
}

Result<std::vector<u8>> write_glb(const GltfScene& scene) {
    Result<Glb> glb = build_glb(scene);
    if (!glb.has_value()) return std::vector<Diagnostic>(glb.diagnostics().begin(), glb.diagnostics().end());
    if (!glb.value().json.ids.empty())
        return refused("GLTF.WRITE.IDS", "The mesh export names game materials by id, so it is written to its file, not to memory.");
    std::vector<u8> bytes = glb_head(glb.value());
    bytes.insert(bytes.end(), glb.value().json.text.begin(), glb.value().json.text.end());
    const std::vector<u8> bin = bin_head(glb.value());
    bytes.insert(bytes.end(), bin.begin(), bin.end());
    bytes.insert(bytes.end(), glb.value().body.begin(), glb.value().body.end());
    return bytes;
}

}  // namespace echo::importers::mesh
