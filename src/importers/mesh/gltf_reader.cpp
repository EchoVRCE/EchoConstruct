#include "readers.hpp"

#include <echo/foundation/outside_name.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <optional>

#include "json.hpp"

namespace echo::importers::mesh {
namespace {

Diagnostic blocking(std::string code, std::string message, std::string subject) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = std::move(subject);
    return d;
}

Diagnostic warning(std::string code, std::string message, std::string subject) {
    Diagnostic d = blocking(std::move(code), std::move(message), std::move(subject));
    d.severity = Severity::Warning;
    return d;
}

// KHR_texture_transform: uv' = T * R * S * uv, with the spec's R = [cos sin; -sin cos].
struct UvTransform {
    double offset_u{0.0}, offset_v{0.0};
    double rotation{0.0};
    double scale_u{1.0}, scale_v{1.0};

    bool operator==(const UvTransform&) const = default;

    void bake_into(std::vector<Vec2>& uvs) const {
        const double c = std::cos(rotation);
        const double s = std::sin(rotation);
        for (Vec2& uv : uvs) {
            const double su = scale_u * uv.x;
            const double sv = scale_v * uv.y;
            uv = Vec2{static_cast<f32>(c * su + s * sv + offset_u),
                      static_cast<f32>(-s * su + c * sv + offset_v)};
        }
    }
};

struct TextureUse {
    const char*                member;
    u32                        tex_coord{0};
    std::optional<UvTransform> transform;   // empty = identity
};

// glTF component types, from the specification's accessor.componentType enumeration.
constexpr u32 kByte = 5120;
constexpr u32 kUByte = 5121;
constexpr u32 kShort = 5122;
constexpr u32 kUShort = 5123;
constexpr u32 kUInt = 5125;
constexpr u32 kFloat = 5126;

u32 component_bytes(u32 type) noexcept {
    switch (type) {
        case kByte:
        case kUByte: return 1;
        case kShort:
        case kUShort: return 2;
        case kUInt:
        case kFloat: return 4;
        default: return 0;
    }
}

u32 components_of(std::string_view type) noexcept {
    if (type == "SCALAR") return 1;
    if (type == "VEC2") return 2;
    if (type == "VEC3") return 3;
    if (type == "VEC4") return 4;
    if (type == "MAT4") return 16;   // a skin's inverse bind matrices
    return 0;
}

int base64_digit(char c) noexcept {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

bool base64_decode(std::string_view in, std::vector<u8>& out, bool url_safe = false) {
    out.clear();
    out.reserve(in.size() / 4 * 3);
    u32 acc = 0;
    int bits = 0;
    std::size_t pad = 0;
    for (char c : in) {
        if (c == '\n' || c == '\r' || c == ' ' || c == '\t') continue;
        if (c == '=') {
            ++pad;
            continue;
        }
        if (pad != 0) return false;   // data after padding
        const int d = url_safe && c == '-' ? 62 : url_safe && c == '_' ? 63 : base64_digit(c);
        if (d < 0) return false;
        acc = (acc << 6) | static_cast<u32>(d);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<u8>((acc >> bits) & 0xFFu));
        }
    }
    return pad <= 2;
}

// Percent-decoding. A glTF uri is a URI reference, and Blender writes one for any image name with a
// space in it -- so treating it as a raw path finds nothing and reports a missing file that is
// present.
std::string uri_unescape(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    for (std::size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            const auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            const int hi = hex(in[i + 1]);
            const int lo = hex(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>(hi * 16 + lo));
                i += 2;
                continue;
            }
        }
        out.push_back(in[i]);
    }
    return out;
}

Diagnostic info_line(std::string code, std::string message, std::string subject) {
    Diagnostic d = blocking(std::move(code), std::move(message), std::move(subject));
    d.severity = Severity::Info;
    return d;
}

// Column-major: columns 0..2 are the basis, column 3 the translation.
struct Affine {
    f32 m[16]{1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f};
};

Affine operator*(const Affine& a, const Affine& b) noexcept {
    Affine out;
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            f32 sum = 0.f;
            for (int k = 0; k < 4; ++k) sum += a.m[k * 4 + row] * b.m[col * 4 + k];
            out.m[col * 4 + row] = sum;
        }
    }
    return out;
}

Affine affine_of(const Trs& t) noexcept {
    const Quat& q = t.rot;
    const f32 xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
    const f32 xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
    const f32 wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    const f32 basis[3][3] = {{1.f - 2.f * (yy + zz), 2.f * (xy + wz), 2.f * (xz - wy)},
                             {2.f * (xy - wz), 1.f - 2.f * (xx + zz), 2.f * (yz + wx)},
                             {2.f * (xz + wy), 2.f * (yz - wx), 1.f - 2.f * (xx + yy)}};
    const f32 scale[3] = {t.scale.x, t.scale.y, t.scale.z};
    Affine out;
    for (int c = 0; c < 3; ++c) {
        for (int r = 0; r < 3; ++r) out.m[c * 4 + r] = basis[c][r] * scale[c];
    }
    out.m[12] = t.pos.x;
    out.m[13] = t.pos.y;
    out.m[14] = t.pos.z;
    return out;
}

Vec3 column(const Affine& a, int c) noexcept { return Vec3{a.m[c * 4], a.m[c * 4 + 1], a.m[c * 4 + 2]}; }
f32 dot3(Vec3 p, Vec3 q) noexcept { return p.x * q.x + p.y * q.y + p.z * q.z; }
Vec3 cross3(Vec3 p, Vec3 q) noexcept {
    return Vec3{p.y * q.z - p.z * q.y, p.z * q.x - p.x * q.z, p.x * q.y - p.y * q.x};
}
Vec3 normalized(Vec3 v, Vec3 fallback) noexcept;

// How a matrix carries a mesh's vectors. Normals go through the inverse transpose: the cofactor matrix, whose columns
// are the cross products of the basis columns, divided by the determinant. Only the sign of that divisor matters once
// the result is normalised.
struct VectorMap {
    explicit VectorMap(const Affine& a) noexcept
        : c0(column(a, 0)), c1(column(a, 1)), c2(column(a, 2)), k0(cross3(c1, c2)), k1(cross3(c2, c0)), k2(cross3(c0, c1)),
          sign(dot3(c0, k0) < 0.f ? -1.f : 1.f) {}

    bool mirrors() const noexcept { return sign < 0.f; }
    Vec3 linear(Vec3 v) const noexcept {
        return {c0.x * v.x + c1.x * v.y + c2.x * v.z, c0.y * v.x + c1.y * v.y + c2.y * v.z, c0.z * v.x + c1.z * v.y + c2.z * v.z};
    }
    Vec3 normal(Vec3 v) const noexcept {
        const Vec3 t{k0.x * v.x + k1.x * v.y + k2.x * v.z, k0.y * v.x + k1.y * v.y + k2.y * v.z, k0.z * v.x + k1.z * v.y + k2.z * v.z};
        return normalized(Vec3{t.x * sign, t.y * sign, t.z * sign}, v);
    }
    Vec4 tangent(Vec4 t) const noexcept {
        const Vec3 d = normalized(linear(Vec3{t.x, t.y, t.z}), Vec3{t.x, t.y, t.z});
        return {d.x, d.y, d.z, t.w * sign};
    }

    Vec3 c0, c1, c2, k0, k1, k2;
    f32  sign;
};

Vec3 normalized(Vec3 v, Vec3 fallback) noexcept {
    const f32 len = std::sqrt(dot3(v, v));
    return len > 1e-12f ? Vec3{v.x / len, v.y / len, v.z / len} : fallback;
}

enum class Basis { Rigid, Sheared, Mirrored, Degenerate };

// Rigid: a Trs carries the pose exactly, and `out` is it. Trs has nowhere for shear or a negative
// determinant, so the nearest Trs of any other basis is a silently different pose.
Basis decompose(const Affine& a, Trs& out) noexcept {
    Vec3 col[3] = {column(a, 0), column(a, 1), column(a, 2)};
    f32 len[3];
    for (int c = 0; c < 3; ++c) {
        len[c] = std::sqrt(dot3(col[c], col[c]));
        if (!(len[c] > 1e-8f)) return Basis::Degenerate;
        col[c] = Vec3{col[c].x / len[c], col[c].y / len[c], col[c].z / len[c]};
    }
    if (std::fabs(dot3(col[0], col[1])) > 1e-3f || std::fabs(dot3(col[0], col[2])) > 1e-3f
        || std::fabs(dot3(col[1], col[2])) > 1e-3f) {
        return Basis::Sheared;
    }
    if (dot3(col[0], cross3(col[1], col[2])) < 0.f) return Basis::Mirrored;
    out.pos = Vec3{a.m[12], a.m[13], a.m[14]};
    out.scale = Vec3{len[0], len[1], len[2]};
    // Shepperd's method: pick the largest diagonal term so the divisor is never near zero.
    const f32 trace = col[0].x + col[1].y + col[2].z;
    Quat q;
    if (trace > 0.f) {
        const f32 s = std::sqrt(trace + 1.f) * 2.f;
        q.w = 0.25f * s;
        q.x = (col[1].z - col[2].y) / s;
        q.y = (col[2].x - col[0].z) / s;
        q.z = (col[0].y - col[1].x) / s;
    } else if (col[0].x > col[1].y && col[0].x > col[2].z) {
        const f32 s = std::sqrt(1.f + col[0].x - col[1].y - col[2].z) * 2.f;
        q.w = (col[1].z - col[2].y) / s;
        q.x = 0.25f * s;
        q.y = (col[1].x + col[0].y) / s;
        q.z = (col[2].x + col[0].z) / s;
    } else if (col[1].y > col[2].z) {
        const f32 s = std::sqrt(1.f + col[1].y - col[0].x - col[2].z) * 2.f;
        q.w = (col[2].x - col[0].z) / s;
        q.x = (col[1].x + col[0].y) / s;
        q.y = 0.25f * s;
        q.z = (col[2].y + col[1].z) / s;
    } else {
        const f32 s = std::sqrt(1.f + col[2].z - col[0].x - col[1].y) * 2.f;
        q.w = (col[0].y - col[1].x) / s;
        q.x = (col[2].x + col[0].z) / s;
        q.y = (col[2].y + col[1].z) / s;
        q.z = 0.25f * s;
    }
    out.rot = q;
    return Basis::Rigid;
}

// The rotation nearest a non-rigid basis that keeps its -Z axis, the way a light points.
Quat light_rotation(const Affine& a) noexcept {
    const Vec3 z = normalized(column(a, 2), Vec3{0.f, 0.f, 1.f});
    const Vec3 c0 = column(a, 0);
    const f32 along = dot3(c0, z);
    const Vec3 x = normalized(Vec3{c0.x - along * z.x, c0.y - along * z.y, c0.z - along * z.z},
                              std::fabs(z.x) < 0.9f ? normalized(cross3(Vec3{0.f, 1.f, 0.f}, z), z)
                                                    : normalized(cross3(Vec3{0.f, 0.f, 1.f}, z), z));
    const Vec3 y = cross3(z, x);
    Affine rigid;
    for (int r = 0; r < 3; ++r) {
        rigid.m[r] = (&x.x)[r];
        rigid.m[4 + r] = (&y.x)[r];
        rigid.m[8 + r] = (&z.x)[r];
    }
    Trs t;
    return decompose(rigid, t) == Basis::Rigid ? t.rot : Quat{};
}

bool uniform_scale(Vec3 s) noexcept {
    return std::fabs(s.x - s.y) < 1e-5f && std::fabs(s.y - s.z) < 1e-5f;
}

bool identity_rotation(const Quat& q) noexcept {
    return std::fabs(q.x) < 1e-6f && std::fabs(q.y) < 1e-6f && std::fabs(q.z) < 1e-6f
           && std::fabs(std::fabs(q.w) - 1.f) < 1e-6f;
}

// TRIANGLE_STRIP (5) and TRIANGLE_FAN (6) as a triangle list, in the spec's winding. A strip's
// repeated index (the usual way to join strips) makes a zero-area triangle, which is dropped.
std::vector<u32> triangle_list(const std::vector<u32>& in, u32 mode) {
    std::vector<u32> out;
    if (in.size() < 3) return out;
    if (import_mutant("strip-as-list")) return {in.begin(), in.end() - in.size() % 3};
    out.reserve((in.size() - 2) * 3);
    for (std::size_t i = 0; i + 2 < in.size(); ++i) {
        u32 a = 0, b = 0, c = 0;
        if (mode == 6) {
            a = in[i + 1];
            b = in[i + 2];
            c = in[0];
        } else {
            a = in[i];
            b = in[i + 1 + (i % 2)];
            c = in[i + 2 - (i % 2)];
        }
        if (a == b || b == c || a == c) continue;
        out.insert(out.end(), {a, b, c});
    }
    return out;
}

u32 read_index(u32 component_type, const u8* p) noexcept {
    if (component_type == kUByte) return *p;
    if (component_type == kUShort) {
        u16 u = 0;
        std::memcpy(&u, p, 2);
        return u;
    }
    u32 u = 0;
    std::memcpy(&u, p, 4);
    return u;
}

u32 primitive_mode(const json::Value& prim) {
    const json::Value* mode = prim.find("mode");
    return mode != nullptr ? static_cast<u32>(mode->as_number(4.0)) : 4u;
}

struct AccessorView {
    u32         count{};
    u32         comps{};
    u32         component_type{};
    bool        normalized{};
    const u8*   base{};
    std::size_t stride{};
};

class GltfReader {
public:
    GltfReader(const std::filesystem::path& file, std::vector<Diagnostic>& diags)
        : file_(file), diags_(&diags) {}

    bool run(SourceScene& out);

private:
    bool fail(std::string code, std::string message) {
        diags_->push_back(blocking(std::move(code), std::move(message), echo::path_utf8(file_)));
        return false;
    }

    void warn(std::string code, std::string message) {
        diags_->push_back(warning(std::move(code), std::move(message), echo::path_utf8(file_)));
    }

    void info(std::string code, std::string message) {
        diags_->push_back(info_line(std::move(code), std::move(message), echo::path_utf8(file_)));
    }

    // The heals below leave a part, attribute, buffer, node or material out instead of refusing the file. Under
    // ECHO_IMPORT_MUTANT=refuse or the heal's own mutant the refusal stays.
    bool keep_refusing(std::string_view mutant) const { return import_heals_off() || import_mutant(mutant); }

    // The Blocking lines pushed since `mark`, taken off the list and joined into one reason for the Warning that
    // says what was left out. taken_code_ is the first one's code.
    std::string take_refusals(std::size_t mark) {
        std::string reasons;
        taken_code_.clear();
        const auto first = diags_->begin() + static_cast<std::ptrdiff_t>(mark);
        for (auto it = first; it != diags_->end(); ++it) {
            if (it->severity != Severity::Blocking) continue;
            if (taken_code_.empty()) taken_code_ = it->code;
            if (!reasons.empty()) reasons += "; ";
            reasons += it->message;
        }
        diags_->erase(std::remove_if(first, diags_->end(),
                                     [](const Diagnostic& d) { return d.severity == Severity::Blocking; }),
                      diags_->end());
        return reasons;
    }

    // A node that cannot be read is left out with its children; false when its refusal stays.
    bool skip_node(std::size_t mark) {
        if (keep_refusing("node-refuse")) return false;
        const std::string why = take_refusals(mark);
        warn("IMP.GLTF.NODE_SKIPPED", "a node could not be read, so it and its children were left out (" + why + ").");
        return true;
    }

    const json::Value* array_at(std::string_view member, std::size_t index) const {
        const json::Value* arr = root_.find(member);
        if (arr == nullptr || !arr->is_array()) return nullptr;
        const json::Array& items = arr->as_array();
        return index < items.size() ? &items[index] : nullptr;
    }

    std::size_t array_size(std::string_view member) const {
        const json::Value* arr = root_.find(member);
        return (arr != nullptr && arr->is_array()) ? arr->as_array().size() : 0;
    }

    // An index member that must be present, a whole number and inside its array.
    bool index_of(const json::Value& owner, std::string_view member, std::string_view array_name,
                  u32& out) {
        const json::Value* v = owner.find(member);
        if (v == nullptr || !v->is_number()) {
            return fail("IMP.GLTF.INDEX_MISSING",
                        std::string("'") + std::string(member) + "' is missing or not a number");
        }
        const double raw = v->as_number(-1.0);
        if (raw < 0.0 || raw != std::floor(raw) || raw > 4294967294.0) {
            return fail("IMP.GLTF.INDEX_INVALID",
                        std::string("'") + std::string(member) + "' is not a whole array index");
        }
        const auto idx = static_cast<u32>(raw);
        if (idx >= array_size(array_name)) {
            return fail("IMP.GLTF.INDEX_OUT_OF_RANGE",
                        std::string("'") + std::string(member) + "' = " + std::to_string(idx)
                            + " but the file declares " + std::to_string(array_size(array_name))
                            + " entries in '" + std::string(array_name) + "'");
        }
        out = idx;
        return true;
    }

    bool load_bytes(std::vector<u8>& bytes);
    bool split_glb(const std::vector<u8>& bytes, std::string& json_text);
    bool load_buffers();
    bool load_buffer(std::size_t i);
    bool keep_whole_triangles(std::vector<u32>& indices, std::size_t vertex_count, std::string_view mesh_name);
    bool walk_entry(const json::Value& entry, int parent, SourceScene& out, int depth, std::vector<bool>& seen);
    bool resolve_external(std::string_view uri, std::vector<u8>& out, const char* what);
    bool accessor_view(u32 index, AccessorView& view);
    bool view_bytes(const json::Value& owner, const std::string& what, std::size_t elem_bytes,
                    u32 count, const u8*& base, std::size_t& stride);
    bool densify(const json::Value& acc, const std::string& what, std::size_t elem_bytes,
                 AccessorView& view);
    bool read_scalars(u32 accessor, std::vector<u32>& out);
    bool read_vectors(u32 accessor, u32 want_comps, std::vector<f32>& out);
    bool read_mesh(const json::Value& mesh, SourceMesh& out);
    bool read_primitive(const json::Value& prim, SourcePrimitive& out, std::string_view mesh_name);
    bool read_material(const json::Value& mat, SourceMaterial& out);
    bool read_texture_use(const json::Value& info, const std::string& material, TextureUse& use);
    std::optional<UvTransform> uv0_transform(const std::vector<TextureUse>& uses,
                                             const std::string& material);
    bool read_image(const json::Value& img, SourceImage& out);
    bool read_nodes(SourceScene& out);
    bool read_lights(SourceScene& out);
    bool node_local(const json::Value& node, Trs& out, std::string_view name, Affine& local,
                    bool& rigid);
    bool walk_node(u32 index, int parent, SourceScene& out, int depth, std::vector<bool>& seen);
    void drop_unsurfaced_meshes(SourceScene& out);
    void bake_non_rigid_nodes(SourceScene& out);
    int bake_mesh_copy(SourceScene& out, int mesh, const Affine& world, const std::string& node_name);
    void pose_skinned_meshes(SourceScene& out);
    bool read_joints(const json::Value& node, const std::vector<Affine>& world, std::vector<Affine>& out);

    std::filesystem::path         file_;
    u64                           referenced_bytes_{};
    std::vector<Diagnostic>*      diags_;
    json::Value                   root_;
    std::vector<std::vector<u8>>  buffers_;
    std::vector<u8>               glb_bin_;
    bool                          is_glb_{false};
    // One per material, in file order: the transform baked into TEXCOORD_0 of its primitives.
    std::vector<std::optional<UvTransform>> material_uv0_transform_;
    std::string                   taken_code_;
    std::string                   first_part_code_;      // why the first left-out part was refused
    std::string                   first_part_reason_;
    std::size_t                   parts_read_{0};
    std::size_t                   parts_dropped_{0};
    // Parallel to the output's nodes: each node's local pose as the file wrote it, and whether a
    // Trs carries it exactly.
    struct SkinnedNode {
        const json::Value* node{};
        std::size_t        placed_as{};   // its index in SourceScene::nodes
    };
    std::vector<SkinnedNode>      skinned_;
    std::vector<int>              placed_as_;   // file node -> SourceScene::nodes, -1 outside the scene
    std::vector<Affine>           local_affine_;
    std::vector<bool>             local_rigid_;
    // Accessors read through a sparse block or with no bufferView; a deque so views stay valid.
    std::deque<std::vector<u8>>   dense_;
    std::size_t                   dense_bytes_{};
    std::size_t                   unsurfaced_meshes_{0};
};

bool GltfReader::load_bytes(std::vector<u8>& bytes) {
    Result<std::vector<u8>> read = fs_bytes::read_all_bytes(file_);
    if (!read.ok()) {
        for (const Diagnostic& d : read.diagnostics()) diags_->push_back(d);
        return fail("IMP.SOURCE.UNREADABLE", "the source file could not be read");
    }
    bytes = std::move(read.value());
    if (bytes.empty()) return fail("IMP.SOURCE.EMPTY", "the source file is zero bytes");
    return true;
}

// The GLB container: a 12-byte header then length-prefixed chunks. Every length is checked against
// the file's real size before it is used, because a truncated GLB is the ordinary way this arrives
// broken and a trusted length is a read past the end of the buffer.
bool GltfReader::split_glb(const std::vector<u8>& bytes, std::string& json_text) {
    if (bytes.size() < 12) return fail("IMP.GLB.TRUNCATED", "shorter than a GLB header");
    u32 magic = 0;
    u32 version = 0;
    u32 total = 0;
    std::memcpy(&magic, bytes.data(), 4);
    std::memcpy(&version, bytes.data() + 4, 4);
    std::memcpy(&total, bytes.data() + 8, 4);
    if (magic != 0x46546C67u) return fail("IMP.GLB.MAGIC", "the GLB magic is not 'glTF'");
    if (version != 2) {
        return fail("IMP.GLB.VERSION",
                    "GLB container version " + std::to_string(version) + ", only 2 is defined");
    }
    if (total != bytes.size()) {
        return fail("IMP.GLB.LENGTH",
                    "the GLB header declares " + std::to_string(total) + " bytes and the file holds "
                        + std::to_string(bytes.size()));
    }
    std::size_t cursor = 12;
    bool have_json = false;
    while (cursor + 8 <= bytes.size()) {
        u32 chunk_len = 0;
        u32 chunk_type = 0;
        std::memcpy(&chunk_len, bytes.data() + cursor, 4);
        std::memcpy(&chunk_type, bytes.data() + cursor + 4, 4);
        cursor += 8;
        if (chunk_len > bytes.size() - cursor) {
            return fail("IMP.GLB.CHUNK_TRUNCATED",
                        "a GLB chunk declares " + std::to_string(chunk_len)
                            + " bytes and only " + std::to_string(bytes.size() - cursor)
                            + " remain");
        }
        if (chunk_type == 0x4E4F534Au) {   // 'JSON'
            if (have_json) return fail("IMP.GLB.CHUNK_REPEATED", "two JSON chunks in one GLB");
            json_text.assign(reinterpret_cast<const char*>(bytes.data() + cursor), chunk_len);
            have_json = true;
        } else if (chunk_type == 0x004E4942u) {   // 'BIN\0'
            if (!glb_bin_.empty()) return fail("IMP.GLB.CHUNK_REPEATED", "two BIN chunks in one GLB");
            glb_bin_.assign(bytes.begin() + static_cast<std::ptrdiff_t>(cursor),
                            bytes.begin() + static_cast<std::ptrdiff_t>(cursor + chunk_len));
        }
        // Any other chunk type is defined as ignorable by the specification.
        cursor += chunk_len;
        cursor = (cursor + 3u) & ~std::size_t{3};
    }
    if (!have_json) return fail("IMP.GLB.NO_JSON", "the GLB carries no JSON chunk");
    return true;
}

bool GltfReader::resolve_external(std::string_view uri, std::vector<u8>& out, const char* what) {
    static constexpr std::string_view kDataPrefix = "data:";
    if (uri.substr(0, kDataPrefix.size()) == kDataPrefix) {
        const std::size_t comma = uri.find(',');
        if (comma == std::string_view::npos) {
            return fail("IMP.GLTF.DATA_URI", std::string(what) + " has a data URI with no comma");
        }
        const std::string_view meta = uri.substr(kDataPrefix.size(), comma - kDataPrefix.size());
        const bool base64 = meta.size() >= 7 && meta.substr(meta.size() - 7) == ";base64";
        const bool lenient = !keep_refusing("uri-refuse");
        std::string_view payload = uri.substr(comma + 1);
        // Writers percent-escape a payload, and RFC 2397 allows one that is not base64 at all: the bytes themselves.
        std::string unescaped;
        if (lenient && payload.find('%') != std::string_view::npos) {
            unescaped = uri_unescape(payload);
            payload = unescaped;
        }
        if (!base64) {
            if (!lenient) {
                return fail("IMP.GLTF.DATA_URI",
                            std::string(what) + " has a non-base64 data URI, which is not supported");
            }
            out.assign(payload.begin(), payload.end());
            return true;
        }
        if (!base64_decode(payload, out, lenient)) {
            return fail("IMP.GLTF.DATA_URI", std::string(what) + " has malformed base64 payload");
        }
        return true;
    }
    // A relative reference, resolved against the glTF's own directory. An absolute URI with a
    // scheme is refused: an importer that fetches over the network is an ambient input.
    if (uri.find("://") != std::string_view::npos) {
        return fail("IMP.GLTF.REMOTE_URI",
                    std::string(what) + " names a remote URI '" + std::string(uri)
                        + "'; import reads local files only");
    }
    const std::filesystem::path reference = echo::path_from_utf8(uri_unescape(uri));
    const std::filesystem::path resolved = file_.parent_path() / reference;
    Result<std::vector<u8>> read = read_referenced(file_, reference, referenced_bytes_);
    if (!read.ok()) {
        return fail("IMP.GLTF.URI_MISSING",
                    std::string(what) + " names '" + std::string(uri) + "', resolved to '"
                        + echo::path_utf8(resolved) + "', which could not be read");
    }
    out = std::move(read.value());
    return true;
}

// A buffer that cannot be read is left empty with a Warning: the parts stored in it fail their own reads and are left
// out, and the file is refused only when no part survives.
bool GltfReader::load_buffers() {
    const std::size_t n = array_size("buffers");
    buffers_.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t mark = diags_->size();
        if (load_buffer(i)) continue;
        if (keep_refusing("buffer-refuse")) return false;
        buffers_[i].clear();
        const std::string why = take_refusals(mark);
        warn("IMP.GLTF.BUFFER_SKIPPED",
             "buffers[" + std::to_string(i) + "] could not be read (" + why + "), so the parts stored in it were left out.");
    }
    return true;
}

bool GltfReader::load_buffer(std::size_t i) {
    const std::string what = "buffers[" + std::to_string(i) + "]";
    const json::Value* buf = array_at("buffers", i);
    if (buf == nullptr || !buf->is_object()) return fail("IMP.GLTF.BUFFER", what + " is not an object");
    const json::Value* len = buf->find("byteLength");
    if (len == nullptr || !len->is_number()) return fail("IMP.GLTF.BUFFER", what + " has no byteLength");
    const auto declared = static_cast<std::size_t>(len->as_number(0.0));
    const json::Value* uri = buf->find("uri");
    if (uri == nullptr) {
        if (i != 0 || !is_glb_) return fail("IMP.GLTF.BUFFER", what + " has no uri and is not the GLB binary chunk");
        buffers_[i] = glb_bin_;
    } else if (uri->is_string()) {
        if (!resolve_external(uri->as_string(), buffers_[i], what.c_str())) return false;
    } else {
        return fail("IMP.GLTF.BUFFER", what + ".uri is not a string");
    }
    // ★ THE DECLARED LENGTH IS CHECKED, NOT TRUSTED. A buffer shorter than its byteLength is
    //   exactly what a truncated download looks like, and every accessor bound below is
    //   computed against the REAL size: the parts that lie in the missing tail are left out.
    if (buffers_[i].size() < declared) {
        const std::string message = what + " declares " + std::to_string(declared) + " bytes and resolves to "
                                    + std::to_string(buffers_[i].size());
        if (keep_refusing("buffer-refuse")) return fail("IMP.GLTF.BUFFER_TRUNCATED", message);
        warn("IMP.GLTF.BUFFER_TRUNCATED", message + "; the parts stored past its end were left out.");
        return true;
    }
    buffers_[i].resize(declared);
    return true;
}

bool GltfReader::accessor_view(u32 index, AccessorView& view) {
    const json::Value* acc = array_at("accessors", index);
    if (acc == nullptr || !acc->is_object()) {
        return fail("IMP.GLTF.ACCESSOR", "accessors[" + std::to_string(index) + "] is missing");
    }
    if (acc->has("sparse") && import_heals_off()) {
        return fail("IMP.GLTF.SPARSE",
                    "accessors[" + std::to_string(index)
                        + "] is sparse, which this importer does not read");
    }
    const json::Value* type = acc->find("type");
    if (type == nullptr || !type->is_string()) {
        return fail("IMP.GLTF.ACCESSOR",
                    "accessors[" + std::to_string(index) + "] has no type");
    }
    view.comps = components_of(type->as_string());
    if (view.comps == 0) {
        return fail("IMP.GLTF.ACCESSOR_TYPE",
                    "accessors[" + std::to_string(index) + "] has type '"
                        + std::string(type->as_string()) + "', which is not a vector type");
    }
    const json::Value* ctype = acc->find("componentType");
    view.component_type = ctype != nullptr ? static_cast<u32>(ctype->as_number(0.0)) : 0;
    const u32 csize = component_bytes(view.component_type);
    if (csize == 0) {
        return fail("IMP.GLTF.ACCESSOR_TYPE",
                    "accessors[" + std::to_string(index) + "] has componentType "
                        + std::to_string(view.component_type));
    }
    const json::Value* count = acc->find("count");
    if (count == nullptr || !count->is_number() || count->as_number(0.0) < 1.0) {
        return fail("IMP.GLTF.ACCESSOR",
                    "accessors[" + std::to_string(index) + "] has no positive count");
    }
    view.count = static_cast<u32>(count->as_number(0.0));
    view.normalized = acc->find("normalized") != nullptr
                      && acc->find("normalized")->as_bool(false);

    const std::string what = "accessors[" + std::to_string(index) + "]";
    const std::size_t elem_bytes = static_cast<std::size_t>(csize) * view.comps;
    if (acc->has("sparse") || (acc->find("bufferView") == nullptr && !import_heals_off())) {
        return densify(*acc, what, elem_bytes, view);
    }
    const u8* base = nullptr;
    if (!view_bytes(*acc, what, elem_bytes, view.count, base, view.stride)) return false;
    view.base = base;
    return true;
}

// Sparse accessors are read in full rather than half-read: a sparse accessor whose overrides were
// ignored would be a mesh that is structurally valid and geometrically wrong. An accessor with no
// bufferView starts as zeros, as the specification says.
bool GltfReader::densify(const json::Value& acc, const std::string& what, std::size_t elem_bytes,
                         AccessorView& view) {
    // No stored bytes back the count here, so a small file could ask for any amount of memory.
    constexpr std::size_t kMaxDenseBytes = std::size_t{1} << 30;
    dense_bytes_ += elem_bytes * view.count;
    if (dense_bytes_ > kMaxDenseBytes) return fail("IMP.GLTF.SPARSE", what + " takes the file's sparse data past 1 GB");
    std::vector<u8>& dense = dense_.emplace_back(elem_bytes * view.count, u8{0});
    if (acc.find("bufferView") != nullptr) {
        const u8*   base = nullptr;
        std::size_t stride = 0;
        if (!view_bytes(acc, what, elem_bytes, view.count, base, stride)) return false;
        for (u32 i = 0; i < view.count; ++i) {
            std::memcpy(dense.data() + elem_bytes * i, base + stride * i, elem_bytes);
        }
    }
    if (const json::Value* sparse = acc.find("sparse"); sparse != nullptr) {
        const json::Value* count = sparse->find("count");
        const json::Value* indices = sparse->find("indices");
        const json::Value* values = sparse->find("values");
        if (count == nullptr || !count->is_number() || count->as_number(0.0) < 1.0
            || indices == nullptr || !indices->is_object() || values == nullptr
            || !values->is_object()) {
            return fail("IMP.GLTF.SPARSE",
                        what + " has a sparse block without a count, indices and values");
        }
        const auto n = static_cast<u32>(count->as_number(0.0));
        const json::Value* itype = indices->find("componentType");
        const u32 index_type = itype != nullptr ? static_cast<u32>(itype->as_number(0.0)) : 0u;
        if (index_type != kUByte && index_type != kUShort && index_type != kUInt) {
            return fail("IMP.GLTF.SPARSE",
                        what + " has sparse indices of componentType " + std::to_string(index_type));
        }
        const u8*   index_base = nullptr;
        std::size_t index_stride = 0;
        const u8*   value_base = nullptr;
        std::size_t value_stride = 0;
        if (!view_bytes(*indices, what + ".sparse.indices", component_bytes(index_type), n,
                        index_base, index_stride)
            || !view_bytes(*values, what + ".sparse.values", elem_bytes, n, value_base,
                           value_stride)) {
            return false;
        }
        for (u32 k = 0; k < n; ++k) {
            const u32 target = read_index(index_type, index_base + index_stride * k);
            if (target >= view.count) {
                return fail("IMP.GLTF.SPARSE",
                            what + " overrides element " + std::to_string(target) + " of "
                                + std::to_string(view.count));
            }
            if (import_mutant("sparse-ignored")) continue;
            std::memcpy(dense.data() + elem_bytes * target, value_base + value_stride * k,
                        elem_bytes);
        }
    }
    view.base = dense.data();
    view.stride = elem_bytes;
    return true;
}

// The bytes of `count` elements that `owner` (an accessor, or a sparse block's indices or values)
// places through its bufferView and byteOffset.
bool GltfReader::view_bytes(const json::Value& owner, const std::string& what,
                            std::size_t elem_bytes, u32 count, const u8*& base,
                            std::size_t& stride) {
    u32 bv_index = 0;
    if (!index_of(owner, "bufferView", "bufferViews", bv_index)) return false;
    const json::Value* bv = array_at("bufferViews", bv_index);
    u32 buf_index = 0;
    if (!index_of(*bv, "buffer", "buffers", buf_index)) return false;

    const auto bv_offset = static_cast<std::size_t>(
        bv->find("byteOffset") != nullptr ? bv->find("byteOffset")->as_number(0.0) : 0.0);
    const auto bv_length = static_cast<std::size_t>(
        bv->find("byteLength") != nullptr ? bv->find("byteLength")->as_number(0.0) : 0.0);
    const auto acc_offset = static_cast<std::size_t>(
        owner.find("byteOffset") != nullptr ? owner.find("byteOffset")->as_number(0.0) : 0.0);
    const auto declared_stride = static_cast<std::size_t>(
        bv->find("byteStride") != nullptr ? bv->find("byteStride")->as_number(0.0) : 0.0);

    const std::vector<u8>& buffer = buffers_[buf_index];
    if (bv_offset > buffer.size() || bv_length > buffer.size() - bv_offset) {
        return fail("IMP.GLTF.VIEW_OUT_OF_RANGE",
                    "bufferViews[" + std::to_string(bv_index) + "] spans ["
                        + std::to_string(bv_offset) + ", " + std::to_string(bv_offset + bv_length)
                        + ") of a " + std::to_string(buffer.size()) + "-byte buffer");
    }
    stride = declared_stride != 0 ? declared_stride : elem_bytes;
    if (stride < elem_bytes) {
        return fail("IMP.GLTF.STRIDE",
                    "bufferViews[" + std::to_string(bv_index) + "] declares a "
                        + std::to_string(stride) + "-byte stride for "
                        + std::to_string(elem_bytes) + "-byte elements");
    }
    // The last element's LAST BYTE, not the last element's start plus a stride: the final element
    // of a strided view legitimately ends before the view does.
    const std::size_t span = acc_offset + stride * (count - 1) + elem_bytes;
    if (span > bv_length) {
        return fail("IMP.GLTF.ACCESSOR_OUT_OF_RANGE",
                    what + " needs " + std::to_string(span) + " bytes of a "
                        + std::to_string(bv_length) + "-byte bufferView");
    }
    base = buffer.data() + bv_offset + acc_offset;
    return true;
}

f32 read_component(const AccessorView& v, const u8* p) noexcept {
    switch (v.component_type) {
        case kFloat: {
            f32 f = 0.f;
            std::memcpy(&f, p, 4);
            return f;
        }
        case kByte: {
            std::int8_t s = 0;
            std::memcpy(&s, p, 1);
            return v.normalized ? std::max(static_cast<f32>(s) / 127.f, -1.f)
                                : static_cast<f32>(s);
        }
        case kUByte: {
            const f32 u = static_cast<f32>(*p);
            return v.normalized ? u / 255.f : u;
        }
        case kShort: {
            std::int16_t s = 0;
            std::memcpy(&s, p, 2);
            return v.normalized ? std::max(static_cast<f32>(s) / 32767.f, -1.f)
                                : static_cast<f32>(s);
        }
        case kUShort: {
            u16 u = 0;
            std::memcpy(&u, p, 2);
            return v.normalized ? static_cast<f32>(u) / 65535.f : static_cast<f32>(u);
        }
        case kUInt: {
            u32 u = 0;
            std::memcpy(&u, p, 4);
            return static_cast<f32>(u);
        }
        default: return 0.f;
    }
}

bool GltfReader::read_vectors(u32 accessor, u32 want_comps, std::vector<f32>& out) {
    AccessorView v;
    if (!accessor_view(accessor, v)) return false;
    if (v.comps != want_comps) {
        return fail("IMP.GLTF.ACCESSOR_TYPE",
                    "accessors[" + std::to_string(accessor) + "] has " + std::to_string(v.comps)
                        + " components where " + std::to_string(want_comps) + " were required");
    }
    const u32 csize = component_bytes(v.component_type);
    out.resize(static_cast<std::size_t>(v.count) * want_comps);
    for (u32 i = 0; i < v.count; ++i) {
        const u8* elem = v.base + v.stride * i;
        for (u32 c = 0; c < want_comps; ++c) {
            out[static_cast<std::size_t>(i) * want_comps + c] =
                read_component(v, elem + static_cast<std::size_t>(c) * csize);
        }
    }
    return true;
}

bool GltfReader::read_scalars(u32 accessor, std::vector<u32>& out) {
    AccessorView v;
    if (!accessor_view(accessor, v)) return false;
    if (v.comps != 1) {
        return fail("IMP.GLTF.ACCESSOR_TYPE",
                    "accessors[" + std::to_string(accessor) + "] is not SCALAR");
    }
    if (v.component_type != kUByte && v.component_type != kUShort && v.component_type != kUInt) {
        return fail("IMP.GLTF.INDEX_COMPONENT",
                    "accessors[" + std::to_string(accessor)
                        + "] is an index accessor with a signed or floating component type");
    }
    out.resize(v.count);
    for (u32 i = 0; i < v.count; ++i) {
        const u8* p = v.base + v.stride * i;
        u32 value = 0;
        if (v.component_type == kUByte) {
            value = *p;
        } else if (v.component_type == kUShort) {
            u16 u = 0;
            std::memcpy(&u, p, 2);
            value = u;
        } else {
            std::memcpy(&value, p, 4);
        }
        out[i] = value;
    }
    return true;
}

bool GltfReader::read_primitive(const json::Value& prim, SourcePrimitive& out,
                                std::string_view mesh_name) {
    // mode defaults to 4 (TRIANGLES). Strips (5) and fans (6) become a triangle list below; lines
    // and points never reach here (read_mesh leaves them out). Read as triangles they would be
    // a mesh whose geometry is nonsense.
    const u32 mode_value = primitive_mode(prim);
    if (mode_value != 4 && (import_heals_off() || mode_value > 6)) {
        return fail("IMP.GLTF.PRIMITIVE_MODE",
                    std::string("mesh '") + std::string(mesh_name) + "' has a primitive with mode "
                        + std::to_string(mode_value) + "; only 4 (TRIANGLES) is imported");
    }
    const json::Value* attrs = prim.find("attributes");
    if (attrs == nullptr || !attrs->is_object()) {
        return fail("IMP.GLTF.PRIMITIVE",
                    std::string("mesh '") + std::string(mesh_name)
                        + "' has a primitive with no attributes");
    }

    u32 pos_accessor = 0;
    if (!index_of(*attrs, "POSITION", "accessors", pos_accessor)) return false;
    std::vector<f32> scratch;
    if (!read_vectors(pos_accessor, 3, scratch)) return false;
    const std::size_t vertex_count = scratch.size() / 3;
    out.positions.resize(vertex_count);
    for (std::size_t i = 0; i < vertex_count; ++i) {
        out.positions[i] = Vec3{scratch[i * 3], scratch[i * 3 + 1], scratch[i * 3 + 2]};
    }

    // An optional attribute that cannot be read is left out with a Warning; the part imports without it.
    const auto skip_attribute = [&](std::size_t mark, const char* name) -> bool {
        if (keep_refusing("attr-refuse")) return false;
        const std::string why = take_refusals(mark);
        warn("IMP.GLTF.ATTRIBUTE_SKIPPED", std::string("mesh '") + std::string(mesh_name) + "': its " + name
                                               + " could not be read and was left out (" + why + ").");
        return true;
    };
    const auto count_matches = [&](const char* name, u32 comps) -> bool {
        if (scratch.size() / comps == vertex_count) return true;
        return fail("IMP.GLTF.ATTRIBUTE_COUNT",
                    std::string("mesh '") + std::string(mesh_name) + "' attribute " + name + " has "
                        + std::to_string(scratch.size() / comps) + " elements against "
                        + std::to_string(vertex_count) + " positions");
    };
    const auto read_optional_vec = [&](const char* name, u32 comps, auto&& sink) -> bool {
        if (attrs->find(name) == nullptr) return true;
        const std::size_t mark = diags_->size();
        u32 accessor = 0;
        if (!index_of(*attrs, name, "accessors", accessor) || !read_vectors(accessor, comps, scratch)
            || !count_matches(name, comps)) {
            return skip_attribute(mark, name);
        }
        sink(scratch, vertex_count);
        return true;
    };

    if (!read_optional_vec("NORMAL", 3, [&](const std::vector<f32>& s, std::size_t n) {
            out.normals.resize(n);
            for (std::size_t i = 0; i < n; ++i) {
                out.normals[i] = Vec3{s[i * 3], s[i * 3 + 1], s[i * 3 + 2]};
            }
        })) {
        return false;
    }
    if (!read_optional_vec("TANGENT", 4, [&](const std::vector<f32>& s, std::size_t n) {
            out.tangents.resize(n);
            for (std::size_t i = 0; i < n; ++i) {
                out.tangents[i] = Vec4{s[i * 4], s[i * 4 + 1], s[i * 4 + 2], s[i * 4 + 3]};
            }
        })) {
        return false;
    }
    if (!read_optional_vec("TEXCOORD_0", 2, [&](const std::vector<f32>& s, std::size_t n) {
            out.uv0.resize(n);
            for (std::size_t i = 0; i < n; ++i) out.uv0[i] = Vec2{s[i * 2], s[i * 2 + 1]};
        })) {
        return false;
    }
    if (!read_optional_vec("TEXCOORD_1", 2, [&](const std::vector<f32>& s, std::size_t n) {
            out.uv1.resize(n);
            for (std::size_t i = 0; i < n; ++i) out.uv1[i] = Vec2{s[i * 2], s[i * 2 + 1]};
        })) {
        return false;
    }
    if (array_size("skins") != 0
        && (!read_optional_vec("JOINTS_0", 4, [&](const std::vector<f32>& s, std::size_t n) {
               out.joints.resize(n);
               for (std::size_t i = 0; i < n; ++i) {
                   for (std::size_t k = 0; k < 4; ++k) out.joints[i][k] = static_cast<u32>(std::clamp(s[i * 4 + k], 0.f, 65535.f));
               }
           })
            || !read_optional_vec("WEIGHTS_0", 4, [&](const std::vector<f32>& s, std::size_t n) {
                   out.weights.resize(n);
                   for (std::size_t i = 0; i < n; ++i) out.weights[i] = Vec4{s[i * 4], s[i * 4 + 1], s[i * 4 + 2], s[i * 4 + 3]};
               }))) {
        return false;
    }
    // COLOR_0 is VEC3 or VEC4 in the specification; the Document's colour is RGBA8, so an absent
    // alpha is opaque rather than zero -- a zero alpha would make the vertex colour invisible.
    if (attrs->find("COLOR_0") != nullptr) {
        const std::size_t mark = diags_->size();
        u32 accessor = 0;
        AccessorView probe;
        const bool viewed = index_of(*attrs, "COLOR_0", "accessors", accessor) && accessor_view(accessor, probe);
        const u32 comps = probe.comps == 4 ? 4u : 3u;
        if (viewed && read_vectors(accessor, comps, scratch) && count_matches("COLOR_0", comps)) {
            out.colors_rgba8.resize(vertex_count);
        } else if (!skip_attribute(mark, "COLOR_0")) {
            return false;
        }
        for (std::size_t i = 0; i < out.colors_rgba8.size(); ++i) {
            const auto quantise = [](f32 v) -> u32 {
                const f32 c = std::clamp(v, 0.f, 1.f);
                return static_cast<u32>(c * 255.f + 0.5f);
            };
            const u32 r = quantise(scratch[i * comps]);
            const u32 g = quantise(scratch[i * comps + 1]);
            const u32 b = quantise(scratch[i * comps + 2]);
            const u32 a = comps == 4 ? quantise(scratch[i * comps + 3]) : 255u;
            out.colors_rgba8[i] = r | (g << 8) | (b << 16) | (a << 24);
        }
    }

    if (prim.find("indices") != nullptr) {
        u32 accessor = 0;
        if (!index_of(prim, "indices", "accessors", accessor)) return false;
        if (!read_scalars(accessor, out.indices)) return false;
    } else {
        out.indices.resize(vertex_count);
        for (std::size_t i = 0; i < vertex_count; ++i) out.indices[i] = static_cast<u32>(i);
    }
    if (mode_value == 5 || mode_value == 6) out.indices = triangle_list(out.indices, mode_value);
    if (!keep_whole_triangles(out.indices, vertex_count, mesh_name)) return false;

    if (prim.find("material") != nullptr) {
        const std::size_t mark = diags_->size();
        u32 material = 0;
        if (index_of(prim, "material", "materials", material)) {
            out.material = static_cast<int>(material);
            if (const std::optional<UvTransform>& t = material_uv0_transform_[material]) t->bake_into(out.uv0);
        } else if (keep_refusing("attr-refuse")) {
            return false;
        } else {
            const std::string why = take_refusals(mark);
            warn("IMP.GLTF.MATERIAL_PLAIN", "mesh '" + std::string(mesh_name) + "': a part names a material the file does not have ("
                                                + why + "), so it imports with a plain one.");
        }
    }
    return true;
}

// A triangle naming a vertex the part does not have, and a last triangle cut short, are left out with a Warning. The
// part is refused only when no triangle is left.
bool GltfReader::keep_whole_triangles(std::vector<u32>& indices, std::size_t vertex_count, std::string_view mesh_name) {
    const std::string mesh = "mesh '" + std::string(mesh_name) + "'";
    if (keep_refusing("oob-refuse")) {
        if (indices.size() % 3 != 0) {
            return fail("IMP.GLTF.INDEX_COUNT", mesh + " has " + std::to_string(indices.size())
                                                    + " indices, which is not a whole number of triangles");
        }
        for (u32 i : indices) {
            if (i >= vertex_count) {
                return fail("IMP.GLTF.INDEX_OUT_OF_RANGE",
                            mesh + " indexes vertex " + std::to_string(i) + " of " + std::to_string(vertex_count));
            }
        }
        return true;
    }
    const std::size_t cut = indices.size() % 3;
    indices.resize(indices.size() - cut);
    std::size_t kept = 0;
    for (std::size_t t = 0; t < indices.size(); t += 3) {
        const u32 a = indices[t], b = indices[t + 1], c = indices[t + 2];
        if (a >= vertex_count || b >= vertex_count || c >= vertex_count) continue;
        indices[kept++] = a;
        indices[kept++] = b;
        indices[kept++] = c;
    }
    const std::size_t dropped = (indices.size() - kept) / 3;
    indices.resize(kept);
    if (kept == 0) {
        return fail(dropped != 0 ? "IMP.GLTF.INDEX_OUT_OF_RANGE" : "IMP.GLTF.INDEX_COUNT",
                    mesh + " has a part with no whole triangle whose corners are all in the part");
    }
    if (dropped != 0) {
        warn("IMP.GLTF.TRIANGLES_SKIPPED", mesh + ": " + std::to_string(dropped)
                                               + " triangle(s) naming a vertex the part does not have were left out.");
    }
    if (cut != 0) {
        warn("IMP.GLTF.TRIANGLES_SKIPPED", mesh + ": the last " + std::to_string(cut)
                                               + " index(es) did not make a whole triangle and were left out.");
    }
    return true;
}

bool GltfReader::read_mesh(const json::Value& mesh, SourceMesh& out) {
    const json::Value* name = mesh.find("name");
    out.name = name != nullptr ? std::string(name->as_string()) : std::string();
    const json::Value* prims = mesh.find("primitives");
    if (prims == nullptr || !prims->is_array() || prims->as_array().empty()) {
        return fail("IMP.GLTF.MESH", "mesh '" + out.name + "' declares no primitives");
    }
    std::size_t skipped = 0;
    for (const json::Value& prim : prims->as_array()) {
        if (primitive_mode(prim) < 4 && !import_heals_off()) {
            ++skipped;
            continue;
        }
        SourcePrimitive sp;
        const std::size_t mark = diags_->size();
        ++parts_read_;
        if (read_primitive(prim, sp, out.name)) {
            out.primitives.push_back(std::move(sp));
            continue;
        }
        if (keep_refusing("isolate-refuse")) return false;
        ++parts_dropped_;
        const std::string why = take_refusals(mark);
        if (first_part_code_.empty()) {
            first_part_code_ = taken_code_;
            first_part_reason_ = why;
        }
        warn("IMP.GLTF.PART_SKIPPED", "mesh '" + out.name + "': a part could not be read and was left out (" + why
                                          + "). The rest of the model imported.");
    }
    if (skipped != 0) {
        warn("IMP.GLTF.LINES_SKIPPED",
             "mesh '" + out.name + "': " + std::to_string(skipped)
                 + " part(s) made of lines or points were left out, because the game draws only "
                   "surfaces. The rest of the mesh imported.");
    }
    return true;
}

// Meshes left with no surface (all lines or points, or every part unreadable) are removed, and nodes that drew them keep
// their place in the hierarchy without a mesh.
void GltfReader::drop_unsurfaced_meshes(SourceScene& out) {
    std::vector<int> renumbered(out.meshes.size(), -1);
    std::vector<SourceMesh> kept;
    for (std::size_t i = 0; i < out.meshes.size(); ++i) {
        if (out.meshes[i].primitives.empty()) {
            ++unsurfaced_meshes_;
            continue;
        }
        renumbered[i] = static_cast<int>(kept.size());
        kept.push_back(std::move(out.meshes[i]));
    }
    out.meshes = std::move(kept);
    if (unsurfaced_meshes_ == 0) return;
    for (SourceNode& node : out.nodes) {
        if (node.mesh >= 0) node.mesh = renumbered[static_cast<std::size_t>(node.mesh)];
    }
}

bool GltfReader::read_material(const json::Value& mat, SourceMaterial& out) {
    const json::Value* name = mat.find("name");
    out.name = name != nullptr ? std::string(name->as_string()) : std::string();
    out.double_sided = mat.find("doubleSided") != nullptr
                       && mat.find("doubleSided")->as_bool(false);
    if (const json::Value* mode = mat.find("alphaMode"); mode != nullptr && mode->is_string()) {
        const std::string_view m = mode->as_string();
        out.alpha_mode = m == "BLEND" ? AlphaMode::Blend : m == "MASK" ? AlphaMode::Mask : AlphaMode::Opaque;
    }
    if (const json::Value* cutoff = mat.find("alphaCutoff"); cutoff != nullptr && cutoff->is_number()) {
        out.alpha_cutoff = std::clamp(static_cast<f32>(cutoff->as_number(0.5)), 0.f, 1.f);
    }

    // ★ EVERY BINDING IS NAMED BY THE INPUT IT FEEDS. The pairs below are (glTF member, input
    //   name); nothing here inspects an image's colour space, its index or its file name.
    struct TexSlot {
        const char*      member;
        const char*      input;
        const json::Value* owner;
    };
    const json::Value* pbr = mat.find("pbrMetallicRoughness");
    // Base colour first: uv0_transform() bakes the first TEXCOORD_0 user's transform.
    const TexSlot slots[] = {
        {"baseColorTexture", "basecolor", pbr},
        {"metallicRoughnessTexture", "metallicroughness", pbr},
        {"normalTexture", "normal", &mat},
        {"occlusionTexture", "occlusion", &mat},
        {"emissiveTexture", "emissive", &mat},
    };
    std::vector<TextureUse> uses;
    for (const TexSlot& slot : slots) {
        if (slot.owner == nullptr) continue;
        const json::Value* ref = slot.owner->find(slot.member);
        if (ref == nullptr || !ref->is_object()) continue;
        u32 texture = 0;
        if (!index_of(*ref, "index", "textures", texture)) return false;
        const json::Value* tex = array_at("textures", texture);
        if (tex == nullptr || tex->find("source") == nullptr) {
            return fail("IMP.GLTF.TEXTURE",
                        "material '" + out.name + "' input '" + slot.input
                            + "' names a texture with no image source");
        }
        u32 image = 0;
        if (!index_of(*tex, "source", "images", image)) return false;
        out.bindings.push_back(SourceTextureBinding{slot.input, static_cast<int>(image)});
        TextureUse use{slot.member};
        if (!read_texture_use(*ref, out.name, use)) return false;
        uses.push_back(use);
    }
    if (const json::Value* normal = mat.find("normalTexture"); normal != nullptr && normal->is_object()) {
        if (const json::Value* scale = normal->find("scale"); scale != nullptr && scale->is_number()) {
            out.normal_scale = static_cast<f32>(scale->as_number(1.0));
        }
    }
    material_uv0_transform_.push_back(uv0_transform(uses, out.name));

    if (pbr != nullptr) {
        const json::Value* factor = pbr->find("baseColorFactor");
        if (factor != nullptr && factor->is_array() && factor->as_array().size() == 4) {
            const json::Array& a = factor->as_array();
            out.base_color_factor = Vec4{static_cast<f32>(a[0].as_number(1.0)),
                                         static_cast<f32>(a[1].as_number(1.0)),
                                         static_cast<f32>(a[2].as_number(1.0)),
                                         static_cast<f32>(a[3].as_number(1.0))};
        }
        const std::pair<const char*, f32> scalars[] = {{"metallicFactor", 1.f},
                                                       {"roughnessFactor", 1.f}};
        for (const auto& s : scalars) {
            const json::Value* v = pbr->find(s.first);
            if (v != nullptr && v->is_number()) {
                out.scalars.emplace_back(s.first, static_cast<f32>(v->as_number(s.second)));
            }
        }
    }
    const json::Value* emissive = mat.find("emissiveFactor");
    if (emissive != nullptr && emissive->is_array() && emissive->as_array().size() == 3) {
        f32 strength = 1.f;
        const json::Value* extensions = mat.find("extensions");
        const json::Value* boost = extensions != nullptr ? extensions->find("KHR_materials_emissive_strength") : nullptr;
        const json::Value* value = boost != nullptr ? boost->find("emissiveStrength") : nullptr;
        if (value != nullptr && value->is_number()) strength = std::max(0.f, static_cast<f32>(value->as_number(1.0)));
        const json::Array& a = emissive->as_array();
        out.emissive = Vec3{std::max(0.f, static_cast<f32>(a[0].as_number(0.0))) * strength,
                            std::max(0.f, static_cast<f32>(a[1].as_number(0.0))) * strength,
                            std::max(0.f, static_cast<f32>(a[2].as_number(0.0))) * strength};
    }
    if (const json::Value* extensions = mat.find("extensions"); extensions != nullptr && extensions->is_object()) {
        for (const auto& [extension, value] : extensions->as_object()) {
            if (extension == "KHR_materials_emissive_strength") continue;   // folded into emissive above
            if (extension == "KHR_materials_unlit") {
                out.unlit = true;
            } else if (extension == "KHR_materials_transmission") {
                const json::Value* factor = value.is_object() ? value.find("transmissionFactor") : nullptr;
                if (factor != nullptr && factor->is_number()) {
                    out.transmission = std::clamp(static_cast<f32>(factor->as_number(0.0)), 0.f, 1.f);
                }
            } else {
                out.dropped_extensions.push_back(extension);
            }
        }
    }
    return true;
}

bool GltfReader::read_texture_use(const json::Value& info, const std::string& material,
                                  TextureUse& use) {
    const std::string where = "material '" + material + "' " + use.member;
    const auto read_set = [&](const json::Value& v, const char* what) -> bool {
        const double raw = v.as_number(-1.0);
        if (!v.is_number() || raw < 0.0 || raw != std::floor(raw) || raw > 255.0) {
            return fail("IMP.GLTF.TEXCOORD", where + " " + what + " is not a whole texcoord set index");
        }
        use.tex_coord = static_cast<u32>(raw);
        return true;
    };
    if (const json::Value* tc = info.find("texCoord"); tc != nullptr && !read_set(*tc, "texCoord")) return false;

    const json::Value* extensions = info.find("extensions");
    const json::Value* ext = extensions != nullptr ? extensions->find("KHR_texture_transform") : nullptr;
    if (ext == nullptr) return true;
    if (!ext->is_object()) {
        return fail("IMP.GLTF.TEXTURE_TRANSFORM", where + " KHR_texture_transform is not an object");
    }
    UvTransform t;
    const auto read_pair = [&](const char* name, double& a, double& b) -> bool {
        const json::Value* v = ext->find(name);
        if (v == nullptr) return true;
        if (!v->is_array() || v->as_array().size() != 2 || !v->as_array()[0].is_number()
            || !v->as_array()[1].is_number()) {
            return fail("IMP.GLTF.TEXTURE_TRANSFORM",
                        where + " KHR_texture_transform." + name + " is not two numbers");
        }
        a = v->as_array()[0].as_number(a);
        b = v->as_array()[1].as_number(b);
        return true;
    };
    if (!read_pair("offset", t.offset_u, t.offset_v) || !read_pair("scale", t.scale_u, t.scale_v)) return false;
    if (const json::Value* r = ext->find("rotation"); r != nullptr) {
        if (!r->is_number()) {
            return fail("IMP.GLTF.TEXTURE_TRANSFORM", where + " KHR_texture_transform.rotation is not a number");
        }
        t.rotation = r->as_number(0.0);
    }
    if (const json::Value* tc = ext->find("texCoord");
        tc != nullptr && !read_set(*tc, "KHR_texture_transform.texCoord")) {
        return false;
    }
    if (t != UvTransform{}) use.transform = t;
    return true;
}

// The game's materials sample every texture through one UV set (TEXCOORD_0) with no transform of
// their own, so one transform per material can be baked; TEXCOORD_1 is the lightmap set and is
// never touched.
std::optional<UvTransform> GltfReader::uv0_transform(const std::vector<TextureUse>& uses,
                                                     const std::string& material) {
    const TextureUse* baked = nullptr;
    for (const TextureUse& use : uses) {
        if (use.tex_coord == 0) {
            if (baked == nullptr) baked = &use;
            continue;
        }
        if (use.transform.has_value()) {
            warn("IMP.GLTF.TEXTURE_TRANSFORM_UNBAKED",
                 "material '" + material + "' " + use.member + " has a KHR_texture_transform on TEXCOORD_"
                     + std::to_string(use.tex_coord)
                     + "; only TEXCOORD_0 carries material UVs (TEXCOORD_1 is the lightmap set and "
                       "imports as exported), so this transform is not applied");
        }
    }
    if (baked == nullptr) return std::nullopt;

    std::string differing;
    for (const TextureUse& use : uses) {
        if (use.tex_coord != 0 || &use == baked || use.transform == baked->transform) continue;
        if (!differing.empty()) differing += ", ";
        differing += use.member;
    }
    if (!differing.empty()) {
        warn("IMP.GLTF.TEXTURE_TRANSFORM_CONFLICT",
             "material '" + material + "': KHR_texture_transform differs between " + baked->member
                 + " and " + differing + " on the shared TEXCOORD_0; the mesh holds one baked UV set, so "
                 + baked->member + "'s transform was baked and " + differing
                 + " will be misplaced. Give them the same Mapping node in Blender, or bake the "
                   "texture to the UVs");
    }
    return baked->transform;
}

bool GltfReader::read_image(const json::Value& img, SourceImage& out) {
    const json::Value* name = img.find("name");
    out.name = name != nullptr ? std::string(name->as_string()) : std::string();
    const json::Value* mime = img.find("mimeType");
    out.mime_type = mime != nullptr ? std::string(mime->as_string()) : std::string();
    const json::Value* uri = img.find("uri");
    if (uri != nullptr && uri->is_string()) {
        out.uri = std::string(uri->as_string());
        return resolve_external(out.uri, out.bytes, ("image '" + out.name + "'").c_str());
    }
    if (img.find("bufferView") == nullptr) {
        return fail("IMP.GLTF.IMAGE",
                    "image '" + out.name + "' has neither a uri nor a bufferView");
    }
    u32 bv_index = 0;
    if (!index_of(img, "bufferView", "bufferViews", bv_index)) return false;
    const json::Value* bv = array_at("bufferViews", bv_index);
    u32 buf_index = 0;
    if (!index_of(*bv, "buffer", "buffers", buf_index)) return false;
    const auto offset = static_cast<std::size_t>(
        bv->find("byteOffset") != nullptr ? bv->find("byteOffset")->as_number(0.0) : 0.0);
    const auto length = static_cast<std::size_t>(
        bv->find("byteLength") != nullptr ? bv->find("byteLength")->as_number(0.0) : 0.0);
    const std::vector<u8>& buffer = buffers_[buf_index];
    if (offset > buffer.size() || length > buffer.size() - offset) {
        return fail("IMP.GLTF.VIEW_OUT_OF_RANGE",
                    "image '" + out.name + "' spans past the end of its buffer");
    }
    out.bytes.assign(buffer.begin() + static_cast<std::ptrdiff_t>(offset),
                     buffer.begin() + static_cast<std::ptrdiff_t>(offset + length));
    return true;
}

// A `matrix` node is decomposed. One a Trs cannot carry (shear, a mirror) keeps its full matrix in
// `local`, and bake_non_rigid_nodes builds that shape into the vertices of the node's own mesh copy.
bool GltfReader::node_local(const json::Value& node, Trs& out, std::string_view name, Affine& local,
                            bool& rigid) {
    rigid = true;
    const json::Value* matrix = node.find("matrix");
    if (matrix != nullptr) {
        if (!matrix->is_array() || matrix->as_array().size() != 16) {
            const std::string message = std::string("node '") + std::string(name) + "' has a matrix that is not 16 numbers";
            if (keep_refusing("node-refuse")) return fail("IMP.GLTF.NODE_MATRIX", message);
            warn("IMP.GLTF.NODE_MATRIX", message + ", so it sits at its parent's origin.");
            matrix = nullptr;
        }
    }
    if (matrix != nullptr) {
        const json::Array& a = matrix->as_array();
        for (std::size_t i = 0; i < 16; ++i) local.m[i] = static_cast<f32>(a[i].as_number(0.0));
        switch (decompose(local, out)) {
            case Basis::Rigid: return true;
            case Basis::Degenerate:
                return fail("IMP.GLTF.NODE_MATRIX",
                            std::string("node '") + std::string(name)
                                + "' has zero size along one axis, so it draws nothing");
            case Basis::Sheared:
                if (import_heals_off()) {
                    return fail("IMP.GLTF.NODE_SHEAR",
                                std::string("node '") + std::string(name)
                                    + "' has a sheared basis, which a TRS pose cannot express");
                }
                break;
            case Basis::Mirrored:
                if (import_heals_off()) {
                    return fail("IMP.GLTF.NODE_MIRRORED",
                                std::string("node '") + std::string(name)
                                    + "' has a mirrored basis; a TRS pose cannot express a reflection");
                }
                break;
        }
        out = Trs{};
        rigid = false;
        return true;
    }
    const json::Value* t = node.find("translation");
    if (t != nullptr && t->is_array() && t->as_array().size() == 3) {
        const json::Array& a = t->as_array();
        out.pos = Vec3{static_cast<f32>(a[0].as_number(0.0)), static_cast<f32>(a[1].as_number(0.0)),
                       static_cast<f32>(a[2].as_number(0.0))};
    }
    const json::Value* r = node.find("rotation");
    if (r != nullptr && r->is_array() && r->as_array().size() == 4) {
        const json::Array& a = r->as_array();
        out.rot = Quat{static_cast<f32>(a[0].as_number(0.0)), static_cast<f32>(a[1].as_number(0.0)),
                       static_cast<f32>(a[2].as_number(0.0)), static_cast<f32>(a[3].as_number(1.0))};
    }
    const json::Value* s = node.find("scale");
    if (s != nullptr && s->is_array() && s->as_array().size() == 3) {
        const json::Array& a = s->as_array();
        out.scale = Vec3{static_cast<f32>(a[0].as_number(1.0)),
                         static_cast<f32>(a[1].as_number(1.0)),
                         static_cast<f32>(a[2].as_number(1.0))};
    }
    local = affine_of(out);
    return true;
}

// Builds the world shape of every node whose pose a Trs cannot carry (shear, a mirror, a rotation
// under a non-uniformly scaled parent) into its own copy of its mesh, and places that copy by its
// world position alone. Such a node, and every node below it, becomes a root with its exact world
// pose. The conditions mirror compose_world in interchange.cpp, which refuses what is left.
void GltfReader::bake_non_rigid_nodes(SourceScene& out) {
    const std::size_t n = out.nodes.size();
    std::vector<Affine> world(n);
    std::vector<Vec3>   world_scale(n);
    std::vector<bool>   baked(n, false);
    for (std::size_t i = 0; i < n; ++i) {
        SourceNode& node = out.nodes[i];
        const int parent = node.parent;
        const auto p = static_cast<std::size_t>(parent);
        world[i] = parent < 0 ? local_affine_[i] : world[p] * local_affine_[i];
        const bool parent_baked = parent >= 0 && baked[p];
        const bool shears = parent >= 0 && !parent_baked && !uniform_scale(world_scale[p])
                            && !(local_rigid_[i] && identity_rotation(node.local.rot));
        Trs exact;
        const Basis basis = decompose(world[i], exact);
        if (!parent_baked && !shears && local_rigid_[i]
            && (basis == Basis::Rigid || basis == Basis::Degenerate)) {
            const Vec3 s = node.local.scale;
            world_scale[i] = parent < 0 ? s
                                        : Vec3{world_scale[p].x * s.x, world_scale[p].y * s.y,
                                               world_scale[p].z * s.z};
            continue;
        }
        node.parent = -1;
        if (basis == Basis::Rigid && node.mesh < 0) {
            node.local = exact;
            world_scale[i] = exact.scale;
            continue;
        }
        // A mesh is baked even when its world pose decomposes: the decomposition tolerates a
        // little shear, and the bake is exact.
        baked[i] = true;
        node.local = Trs{};
        node.local.pos = Vec3{world[i].m[12], world[i].m[13], world[i].m[14]};
        world_scale[i] = Vec3{1.f, 1.f, 1.f};
        if (node.light >= 0) node.local.rot = basis == Basis::Rigid ? exact.rot : light_rotation(world[i]);
        if (node.mesh < 0) continue;
        const std::string mesh_name = out.meshes[static_cast<std::size_t>(node.mesh)].name;
        node.mesh = bake_mesh_copy(out, node.mesh, world[i], node.name);
        if (parent_baked && basis == Basis::Rigid) continue;   // its parent's line explains it
        const char* why = basis == Basis::Mirrored  ? "mirrored"
                          : basis == Basis::Sheared ? "sheared"
                                                    : "rotated inside a parent that is stretched unevenly";
        info("IMP.GLTF.NODE_BAKED",
             "node '" + node.name + "' is " + why
                 + ", which the game's placement cannot express, so its shape was built into its own "
                   "copy of mesh '" + mesh_name + "'. It imports exactly as drawn.");
    }
}

// A copy of a mesh for one node, under a name no other mesh has.
SourceMesh copy_for_node(const SourceScene& out, int mesh, const std::string& node_name) {
    SourceMesh copy = out.meshes[static_cast<std::size_t>(mesh)];
    std::string name = copy.name + "_" + node_name;
    const auto taken = [&](const std::string& candidate) {
        return std::any_of(out.meshes.begin(), out.meshes.end(),
                           [&](const SourceMesh& m) { return m.name == candidate; });
    };
    for (u32 suffix = 2; taken(name); ++suffix) {
        name = copy.name + "_" + node_name + "_" + std::to_string(suffix);
    }
    copy.name = std::move(name);
    return copy;
}

int GltfReader::bake_mesh_copy(SourceScene& out, int mesh, const Affine& world,
                               const std::string& node_name) {
    SourceMesh      copy = copy_for_node(out, mesh, node_name);
    const VectorMap map(world);
    for (SourcePrimitive& prim : copy.primitives) {
        for (Vec3& p : prim.positions) p = map.linear(p);
        for (Vec3& v : prim.normals) v = map.normal(v);
        for (Vec4& t : prim.tangents) t = map.tangent(t);
        // A mirror turns the winding around; glTF readers flip it back by the determinant, and a
        // baked mesh has no determinant left to flip by.
        if (map.mirrors() && !import_mutant("mirror-keeps-winding")) {
            for (std::size_t k = 0; k + 2 < prim.indices.size(); k += 3) {
                std::swap(prim.indices[k + 1], prim.indices[k + 2]);
            }
        }
    }
    out.meshes.push_back(std::move(copy));
    return static_cast<int>(out.meshes.size() - 1);
}

// The matrix each joint of a node's skin applies to the mesh's vertices.
bool GltfReader::read_joints(const json::Value& node, const std::vector<Affine>& world, std::vector<Affine>& out) {
    u32 index = 0;
    if (!index_of(node, "skin", "skins", index)) return false;
    const json::Value& skin = *array_at("skins", index);
    const json::Value* joints = skin.find("joints");
    if (joints == nullptr || !joints->is_array()) return fail("IMP.GLTF.SKIN", "the skeleton names no joints");
    const json::Array& items = joints->as_array();
    std::vector<f32>   inverse_bind;
    if (skin.find("inverseBindMatrices") != nullptr) {
        u32 accessor = 0;
        if (!index_of(skin, "inverseBindMatrices", "accessors", accessor) || !read_vectors(accessor, 16, inverse_bind)) return false;
        if (inverse_bind.size() < items.size() * 16) return fail("IMP.GLTF.SKIN", "the skeleton has fewer bind matrices than joints");
    }
    out.reserve(items.size());
    for (std::size_t j = 0; j < items.size(); ++j) {
        const double joint = items[j].as_number(-1.0);
        if (!(joint >= 0.0 && joint < static_cast<double>(placed_as_.size())) || placed_as_[static_cast<std::size_t>(joint)] < 0) {
            return fail("IMP.GLTF.SKIN", "joint " + std::to_string(j) + " of the skeleton is not in the scene");
        }
        Affine bind;
        if (!inverse_bind.empty()) std::memcpy(bind.m, &inverse_bind[j * 16], sizeof bind.m);
        out.push_back(world[static_cast<std::size_t>(placed_as_[static_cast<std::size_t>(joint)])] * bind);
    }
    return true;
}

// The game's props don't bend, so a mesh on a skeleton becomes a fixed shape in the pose the file stands in. It hangs
// on a node of its own: its joints alone place it, and the node it came from may have children.
void GltfReader::pose_skinned_meshes(SourceScene& out) {
    if (skinned_.empty()) return;
    std::vector<Affine> world(out.nodes.size());
    for (std::size_t i = 0; i < world.size(); ++i) {
        const int parent = out.nodes[i].parent;
        world[i] = parent < 0 ? local_affine_[i] : world[static_cast<std::size_t>(parent)] * local_affine_[i];
    }
    std::size_t posed = 0;
    std::string first;
    for (const SkinnedNode& skinned : skinned_) {
        const SourceNode source = out.nodes[skinned.placed_as];
        if (source.mesh < 0) continue;
        const std::size_t   mark = diags_->size();
        std::vector<Affine> joints;
        if (!read_joints(*skinned.node, world, joints)) {
            warn("IMP.GLTF.SKIN_SKIPPED", "'" + source.name + "' bends with a skeleton that could not be read (" + take_refusals(mark)
                                              + "). It imports as a fixed shape without its pose.");
            continue;
        }
        const Affine& own = world[skinned.placed_as];
        const Vec3    pivot = column(own, 3);
        SourceMesh    copy = copy_for_node(out, source.mesh, source.name);
        for (SourcePrimitive& prim : copy.primitives) {
            const bool        weighted = !prim.joints.empty() && !prim.weights.empty();
            std::vector<bool> mirrored(prim.positions.size());
            for (std::size_t v = 0; v < prim.positions.size(); ++v) {
                Affine blend = own;
                if (weighted) {
                    const Vec4& w = prim.weights[v];
                    const f32   weights[4] = {w.x, w.y, w.z, w.w};
                    f32         sum = 0.f;
                    Affine      mix;
                    std::fill(std::begin(mix.m), std::end(mix.m), 0.f);
                    for (std::size_t k = 0; k < 4; ++k) {
                        if (!(weights[k] > 0.f) || prim.joints[v][k] >= joints.size()) continue;
                        sum += weights[k];
                        for (int e = 0; e < 16; ++e) mix.m[e] += weights[k] * joints[prim.joints[v][k]].m[e];
                    }
                    if (sum > 0.f) {
                        for (f32& e : mix.m) e /= sum;
                        blend = mix;
                    }
                }
                const VectorMap map(blend);
                const Vec3      p = map.linear(prim.positions[v]), at = column(blend, 3);
                prim.positions[v] = Vec3{p.x + at.x - pivot.x, p.y + at.y - pivot.y, p.z + at.z - pivot.z};
                if (!prim.normals.empty()) prim.normals[v] = map.normal(prim.normals[v]);
                if (!prim.tangents.empty()) prim.tangents[v] = map.tangent(prim.tangents[v]);
                mirrored[v] = map.mirrors();
            }
            for (std::size_t k = 0; k + 2 < prim.indices.size(); k += 3) {
                if (mirrored[prim.indices[k]]) std::swap(prim.indices[k + 1], prim.indices[k + 2]);
            }
        }
        out.meshes.push_back(std::move(copy));
        out.nodes[skinned.placed_as].mesh = -1;
        SourceNode fixed;
        fixed.name = source.name;
        fixed.local.pos = pivot;
        fixed.mesh = static_cast<int>(out.meshes.size() - 1);
        local_affine_.push_back(affine_of(fixed.local));
        local_rigid_.push_back(true);
        out.nodes.push_back(std::move(fixed));
        if (posed++ == 0) first = source.name;
    }
    if (posed != 0) {
        warn("IMP.GLTF.SKIN_FIXED", "'" + first + "'" + (posed > 1 ? " and " + std::to_string(posed - 1) + " more bend" : " bends")
                                        + " with a skeleton. Imported models don't move that way in the game, so this one "
                                          "imports as a fixed shape, in the pose it has in the file.");
    }
}

bool GltfReader::walk_node(u32 index, int parent, SourceScene& out, int depth,
                           std::vector<bool>& seen) {
    if (depth > 256) {
        return fail("IMP.GLTF.NODE_DEPTH", "the node graph is deeper than 256 levels");
    }
    if (seen[index]) {
        // glTF nodes form a forest. A revisit is a cycle or a shared child, and both make the
        // flattened parent link ambiguous.
        return fail("IMP.GLTF.NODE_GRAPH",
                    "nodes[" + std::to_string(index) + "] is reached twice; the node graph is not a"
                    " tree");
    }
    seen[index] = true;
    const json::Value* node = array_at("nodes", index);
    if (node == nullptr || !node->is_object()) {
        return fail("IMP.GLTF.NODE", "nodes[" + std::to_string(index) + "] is not an object");
    }
    SourceNode sn;
    const json::Value* name = node->find("name");
    sn.name = name != nullptr ? std::string(name->as_string())
                              : ("node_" + std::to_string(index));
    sn.parent = parent;
    Affine local;
    bool   rigid = true;
    if (!node_local(*node, sn.local, sn.name, local, rigid)) return false;
    if (node->find("mesh") != nullptr) {
        const std::size_t mark = diags_->size();
        u32 mesh = 0;
        if (index_of(*node, "mesh", "meshes", mesh)) {
            sn.mesh = static_cast<int>(mesh);
        } else if (keep_refusing("node-refuse")) {
            return false;
        } else {
            const std::string why = take_refusals(mark);
            warn("IMP.GLTF.NODE_MESH_SKIPPED",
                 "node '" + sn.name + "' names a mesh the file does not have (" + why + "); the node imports without it.");
        }
    }
    const json::Value* extensions = node->find("extensions");
    const json::Value* punctual = extensions != nullptr ? extensions->find("KHR_lights_punctual") : nullptr;
    const json::Value* light = punctual != nullptr ? punctual->find("light") : nullptr;
    if (light != nullptr) {
        const double li = light->as_number(-1.0);
        if (!light->is_number() || li < 0.0 || li >= static_cast<double>(out.lights.size())) {
            return fail("IMP.GLTF.LIGHT", "node '" + sn.name + "' names a light that is not in KHR_lights_punctual");
        }
        sn.light = static_cast<int>(li);
    }
    const auto self = static_cast<int>(out.nodes.size());
    placed_as_[index] = self;
    if (node->find("skin") != nullptr) skinned_.push_back({node, out.nodes.size()});
    out.nodes.push_back(std::move(sn));
    local_affine_.push_back(local);
    local_rigid_.push_back(rigid);

    const json::Value* children = node->find("children");
    if (children != nullptr && children->is_array()) {
        for (const json::Value& child : children->as_array()) {
            const std::size_t mark = diags_->size();
            if (!walk_entry(child, self, out, depth + 1, seen) && !skip_node(mark)) return false;
        }
    }
    return true;
}

// A child or scene-root entry: a whole index inside 'nodes', walked with its subtree.
bool GltfReader::walk_entry(const json::Value& entry, int parent, SourceScene& out, int depth,
                            std::vector<bool>& seen) {
    const std::string what = parent < 0 ? "a scene root" : "a child index";
    if (!entry.is_number()) return fail(parent < 0 ? "IMP.GLTF.SCENE" : "IMP.GLTF.NODE", what + " is not a number");
    const double raw = entry.as_number(-1.0);
    if (raw < 0.0 || raw >= static_cast<double>(array_size("nodes"))) {
        return fail("IMP.GLTF.INDEX_OUT_OF_RANGE",
                    what + " " + std::to_string(static_cast<long long>(raw)) + " is outside 'nodes'");
    }
    return walk_node(static_cast<u32>(raw), parent, out, depth, seen);
}

bool GltfReader::read_lights(SourceScene& out) {
    const json::Value* extensions = root_.find("extensions");
    const json::Value* punctual = extensions != nullptr ? extensions->find("KHR_lights_punctual") : nullptr;
    const json::Value* lights = punctual != nullptr ? punctual->find("lights") : nullptr;
    if (lights == nullptr || !lights->is_array()) return true;
    for (const json::Value& l : lights->as_array()) {
        SourceLight sl;
        const json::Value* name = l.find("name");
        sl.name = name != nullptr ? std::string(name->as_string()) : "light_" + std::to_string(out.lights.size());
        const json::Value* type = l.find("type");
        const std::string_view kind = type != nullptr ? type->as_string() : std::string_view{};
        if (kind == "point") sl.kind = LightKind::Point;
        else if (kind == "spot") sl.kind = LightKind::Spot;
        else if (kind == "directional") sl.kind = LightKind::Directional;
        else return fail("IMP.GLTF.LIGHT", "light '" + sl.name + "' has type '" + std::string(kind) + "'");
        if (const json::Value* color = l.find("color"); color != nullptr && color->is_array() && color->as_array().size() == 3) {
            const json::Array& c = color->as_array();
            sl.colour_linear = {static_cast<f32>(c[0].as_number(1.0)), static_cast<f32>(c[1].as_number(1.0)),
                                static_cast<f32>(c[2].as_number(1.0))};
        }
        if (const json::Value* v = l.find("intensity")) sl.intensity = static_cast<f32>(v->as_number(1.0));
        if (const json::Value* v = l.find("range")) sl.range = static_cast<f32>(v->as_number(0.0));
        if (const json::Value* spot = l.find("spot")) {
            if (const json::Value* v = spot->find("innerConeAngle")) sl.inner_cone = static_cast<f32>(v->as_number(0.0));
            if (const json::Value* v = spot->find("outerConeAngle")) sl.outer_cone = static_cast<f32>(v->as_number(0.7853982));
        }
        const bool finite = std::isfinite(sl.intensity) && std::isfinite(sl.range) && std::isfinite(sl.inner_cone)
                            && std::isfinite(sl.outer_cone) && std::isfinite(sl.colour_linear.r)
                            && std::isfinite(sl.colour_linear.g) && std::isfinite(sl.colour_linear.b);
        if (!finite) return fail("IMP.GLTF.LIGHT", "light '" + sl.name + "' holds a value that is not a finite number");
        out.lights.push_back(std::move(sl));
    }
    return true;
}

bool GltfReader::read_nodes(SourceScene& out) {
    const std::size_t node_count = array_size("nodes");
    std::vector<bool> seen(node_count, false);
    placed_as_.assign(node_count, -1);
    const json::Value* scene_index = root_.find("scene");
    std::size_t chosen = 0;
    if (scene_index != nullptr && scene_index->is_number()) {
        chosen = static_cast<std::size_t>(scene_index->as_number(0.0));
    }
    const json::Value* scene = array_at("scenes", chosen);
    if (scene == nullptr) {
        // No scene at all: every node is a root. This is legal glTF and is what a library file
        // looks like.
        for (u32 i = 0; i < static_cast<u32>(node_count); ++i) {
            const std::size_t mark = diags_->size();
            if (!seen[i] && !walk_node(i, -1, out, 0, seen) && !skip_node(mark)) return false;
        }
        return true;
    }
    const json::Value* roots = scene->find("nodes");
    if (roots != nullptr && roots->is_array()) {
        for (const json::Value& r : roots->as_array()) {
            const std::size_t mark = diags_->size();
            if (!walk_entry(r, -1, out, 0, seen) && !skip_node(mark)) return false;
        }
    }
    return true;
}

bool GltfReader::run(SourceScene& out) {
    std::vector<u8> bytes;
    if (!load_bytes(bytes)) return false;

    // ★★ THE CONTAINER IS CHOSEN BY THE FILE'S EXTENSION, NOT BY SNIFFING ITS FIRST FOUR BYTES,
    //    AND A CONTROL IS WHAT FORCED THE CHANGE. Sniffing made `IMP.GLB.MAGIC` UNREACHABLE: a .glb
    //    whose magic had been corrupted simply failed the sniff, fell through to the JSON path and
    //    was reported as malformed JSON -- so the guard that exists to say "this .glb is not a GLB"
    //    could never fire, and the diagnostic the user saw named the wrong thing. The mutation
    //    control caught it on its first run; a redundant guard hides its own mutation.
    std::string json_text;
    std::string ext = echo::path_utf8(file_.extension());
    for (char& c : ext) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    is_glb_ = ext == ".glb";
    if (is_glb_) {
        if (!split_glb(bytes, json_text)) return false;
    } else {
        json_text.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }

    json::ParseError err;
    if (!json::parse(json_text, root_, err)) {
        return fail("IMP.GLTF.JSON",
                    "the glTF JSON is malformed at byte " + std::to_string(err.offset) + ": "
                        + err.reason);
    }
    if (!root_.is_object()) return fail("IMP.GLTF.JSON", "the glTF root is not a JSON object");

    const json::Value* asset = root_.find("asset");
    const json::Value* version = asset != nullptr ? asset->find("version") : nullptr;
    if (version == nullptr || version->as_string().substr(0, 2) != "2.") {
        return fail("IMP.GLTF.VERSION",
                    "asset.version is '"
                        + std::string(version != nullptr ? version->as_string() : "")
                        + "'; this importer reads glTF 2.x");
    }
    // ★ A REQUIRED EXTENSION IS A REFUSAL, NOT A WARNING. `extensionsRequired` means the file is
    //   MEANINGLESS without it -- Draco compression puts the geometry somewhere this reader does
    //   not look, and reading the uncompressed fallback that is not there yields an empty mesh.
    const json::Value* required = root_.find("extensionsRequired");
    if (required != nullptr && required->is_array()) {
        std::string names;
        std::string packings;
        bool        only_packed = true;
        for (const json::Value& e : required->as_array()) {
            if (e.as_string() == "KHR_lights_punctual") continue;    // read below
            if (e.as_string() == "KHR_texture_transform") continue;  // baked into TEXCOORD_0
            if (!names.empty()) names += ", ";
            names += std::string(e.as_string());
            const std::string_view packing = packed_gltf_label(e.as_string());
            only_packed = only_packed && !packing.empty();
            if (!packing.empty() && packings.find(packing) == std::string::npos) {
                packings += (packings.empty() ? "" : " and ") + std::string(packing);
            }
        }
        // Blender unpacks these, so model_import sends the file through it; anything else stays a refusal.
        if (!names.empty() && only_packed && !import_mutant("packed-not-routed")) {
            return fail("IMP.GLTF.PACKED", echo::path_utf8(file_.filename()) + " is packed with " + packings);
        }
        if (!names.empty()) return fail("IMP.GLTF.EXTENSION_REQUIRED",
                    "the file requires extensions this importer does not implement: " + names);
    }

    if (!load_buffers()) return false;

    const std::size_t image_count = array_size("images");
    for (std::size_t i = 0; i < image_count; ++i) {
        SourceImage si;
        const std::size_t mark = diags_->size();
        if (!read_image(*array_at("images", i), si)) {
            if (keep_refusing("image-refuse")) return false;
            // Kept with no bytes: its materials import with the grey stand-in, and a Reimport picks the file up.
            const std::string why = take_refusals(mark);
            si.bytes.clear();
            const std::string label = !si.uri.empty() && !si.uri.starts_with("data:")
                                          ? echo::path_utf8(echo::path_from_utf8(uri_unescape(si.uri)).filename())
                                          : si.name.empty() ? "image " + std::to_string(i) : si.name;
            if (taken_code_ == "IMP.GLTF.URI_MISSING") {
                warn("IMP.GLTF.IMAGE_MISSING", "Texture '" + label + "' was not found next to the model, so a grey stand-in is used. "
                                               "Put the file there and Reimport to get it.");
            } else {
                warn("IMP.GLTF.IMAGE_UNREADABLE", "Texture '" + label + "' could not be read (" + why + "), so a grey stand-in is used. "
                                                  "Export the model again from your 3D app and Reimport.");
            }
        }
        out.images.push_back(std::move(si));
    }
    const std::size_t material_count = array_size("materials");
    for (std::size_t i = 0; i < material_count; ++i) {
        SourceMaterial sm;
        const std::size_t mark = diags_->size();
        if (!read_material(*array_at("materials", i), sm)) {
            if (keep_refusing("material-refuse")) return false;
            const std::string why = take_refusals(mark);
            warn("IMP.GLTF.MATERIAL_PLAIN",
                 "material '" + sm.name + "' could not be read (" + why + "), so it imports as a plain material.");
            std::string name = std::move(sm.name);
            sm = SourceMaterial{};
            sm.name = std::move(name);
            material_uv0_transform_.resize(i + 1);
            material_uv0_transform_[i].reset();
        }
        out.materials.push_back(std::move(sm));
    }
    const std::size_t mesh_count = array_size("meshes");
    for (std::size_t i = 0; i < mesh_count; ++i) {
        SourceMesh sm;
        const std::size_t mark = diags_->size();
        if (!read_mesh(*array_at("meshes", i), sm)) {
            if (keep_refusing("isolate-refuse")) return false;
            ++parts_read_;
            ++parts_dropped_;
            const std::string why = take_refusals(mark);
            if (first_part_code_.empty()) {
                first_part_code_ = taken_code_;
                first_part_reason_ = why;
            }
            warn("IMP.GLTF.PART_SKIPPED", "mesh '" + sm.name + "' could not be read and was left out (" + why + ").");
            sm.primitives.clear();
        }
        out.meshes.push_back(std::move(sm));
    }
    if (!read_lights(out) || !read_nodes(out)) return false;
    drop_unsurfaced_meshes(out);
    if (out.meshes.empty()) {
        if (!first_part_code_.empty()) {
            return fail(first_part_code_, "no part of the file could be read, so nothing was imported. The first problem: "
                                              + first_part_reason_);
        }
        if (unsurfaced_meshes_ != 0) {
            return fail("IMP.GLTF.PRIMITIVE_MODE",
                        "every mesh in the file is made of lines or points, and the game draws only "
                        "surfaces. Export the model as faces (a mesh, not a curve or a point cloud).");
        }
        return fail("IMP.GLTF.NO_GEOMETRY", "the file declares no meshes");
    }
    if (parts_dropped_ * 2 > parts_read_) {
        warn("IMP.GLTF.MOSTLY_UNREADABLE", "most of this model could not be read: " + std::to_string(parts_dropped_)
                                               + " of " + std::to_string(parts_read_)
                                               + " parts were left out. Open it in your 3D program and export it again.");
    }
    pose_skinned_meshes(out);
    if (!import_heals_off()) bake_non_rigid_nodes(out);
    return true;
}

}  // namespace

Result<std::vector<u8>> read_referenced(const std::filesystem::path& model, const std::filesystem::path& reference, u64& spent) {
    constexpr u64               kMaxReferencedBytes = 4ull << 30;
    const std::filesystem::path file = model.parent_path() / reference;
    const auto refused = [&](std::string why) {
        return Result<std::vector<u8>>(std::vector{Diagnostic{Severity::Blocking, "IMP.REFERENCE", std::move(why), echo::path_utf8(reference), {}}});
    };
    if (!is_local_reference(reference)) return refused("a model reads files on this computer only");
    std::error_code ec;
    const u64 size = std::filesystem::file_size(file, ec);
    if (ec) return refused("the file is not there");
    spent += size;
    if (spent > kMaxReferencedBytes) return refused("the files this model names add up to more than 4 GB");
    return fs_bytes::read_all_bytes(file);
}

bool import_heals_off() {
    static const bool off = [] {
        char*       value = nullptr;
        std::size_t length = 0;
        if (_dupenv_s(&value, &length, "ECHO_IMPORT_MUTANT") != 0 || value == nullptr) return false;
        const bool on = std::strcmp(value, "refuse") == 0;
        std::free(value);
        return on;
    }();
    return off;
}

bool import_mutant(std::string_view name) {
    static const std::string armed = [] {
        char*       value = nullptr;
        std::size_t length = 0;
        if (_dupenv_s(&value, &length, "ECHO_IMPORT_MUTANT") != 0 || value == nullptr) return std::string();
        std::string out(value);
        std::free(value);
        return out;
    }();
    return !armed.empty() && armed == name;
}

bool read_gltf(const std::filesystem::path& file, SourceScene& out,
               std::vector<Diagnostic>& diags) {
    GltfReader reader(file, diags);
    return reader.run(out);
}

}  // namespace echo::importers::mesh
