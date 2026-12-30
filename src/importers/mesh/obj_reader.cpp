#include "readers.hpp"

#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <map>
#include <string_view>
#include <unordered_map>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace echo::importers::mesh {
namespace {

// OBJ and MTL don't say how their text is stored: newer programs write UTF-8, older ones the code page of the PC.
std::filesystem::path named_file(std::string_view name) {
    std::filesystem::path as_utf8 = echo::path_from_utf8(name);
    if (echo::path_utf8(as_utf8) == name) return as_utf8;
    DWORD code_page = CP_ACP;   // CP_ACP itself is UTF-8 in this program (long_path_aware.manifest)
    GetLocaleInfoEx(LOCALE_NAME_SYSTEM_DEFAULT, LOCALE_IDEFAULTANSICODEPAGE | LOCALE_RETURN_NUMBER,
                    reinterpret_cast<wchar_t*>(&code_page), sizeof code_page / sizeof(wchar_t));
    std::wstring wide(name.size(), L'\0');
    wide.resize(static_cast<std::size_t>(MultiByteToWideChar(code_page, 0, name.data(), static_cast<int>(name.size()),
                                                             wide.data(), static_cast<int>(wide.size()))));
    return wide;
}

Diagnostic blocking(std::string code, std::string message, std::string subject) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = std::move(subject);
    return d;
}

struct Tokens {
    std::string_view rest;

    std::string_view next() noexcept {
        std::size_t begin = 0;
        while (begin < rest.size() && (rest[begin] == ' ' || rest[begin] == '\t')) ++begin;
        std::size_t end = begin;
        while (end < rest.size() && rest[end] != ' ' && rest[end] != '\t') ++end;
        const std::string_view token = rest.substr(begin, end - begin);
        rest = rest.substr(end);
        return token;
    }
};

bool to_float(std::string_view s, f32& out) noexcept {
    if (s.empty()) return false;
    const std::from_chars_result r = std::from_chars(s.data(), s.data() + s.size(), out);
    return r.ec == std::errc{} && r.ptr == s.data() + s.size();
}

bool to_int(std::string_view s, long& out) noexcept {
    if (s.empty()) return false;
    const std::from_chars_result r = std::from_chars(s.data(), s.data() + s.size(), out);
    return r.ec == std::errc{} && r.ptr == s.data() + s.size();
}

// One face corner: OBJ's three parallel index streams, resolved to zero-based positions or -1.
struct Corner {
    long v{-1};
    long t{-1};
    long n{-1};
    bool operator<(const Corner& o) const noexcept {
        if (v != o.v) return v < o.v;
        if (t != o.t) return t < o.t;
        return n < o.n;
    }
};

class ObjReader {
public:
    ObjReader(const std::filesystem::path& file, std::vector<Diagnostic>& diags)
        : file_(file), diags_(&diags) {}

    bool run(SourceScene& out);

private:
    bool fail(std::string code, std::string message) {
        diags_->push_back(blocking(std::move(code), std::move(message), echo::path_utf8(file_)));
        return false;
    }
    bool fail_line(std::string code, std::string message) {
        return fail(std::move(code), "line " + std::to_string(line_no_) + ": " + message);
    }

    // OBJ indices are 1-based and may be negative (relative to the end of the stream so far).
    bool resolve(long raw, std::size_t stream_size, long& out) {
        if (raw > 0) {
            out = raw - 1;
        } else if (raw < 0) {
            out = static_cast<long>(stream_size) + raw;
        } else {
            return fail_line("IMP.OBJ.INDEX", "index 0 is not addressable in OBJ (1-based)");
        }
        if (out < 0 || static_cast<std::size_t>(out) >= stream_size) {
            return fail_line("IMP.OBJ.INDEX_OUT_OF_RANGE",
                             "index " + std::to_string(raw) + " addresses element "
                                 + std::to_string(out) + " of " + std::to_string(stream_size));
        }
        return true;
    }

    bool keep_refusing() const { return import_heals_off() || import_mutant("obj-refuse"); }

    // The face whose Blocking lines were pushed since `mark` is left out instead: its lines come off the list.
    void skip_face(std::size_t mark) {
        ++skipped_faces_;
        const auto first = diags_->begin() + static_cast<std::ptrdiff_t>(mark);
        for (auto it = first; it != diags_->end(); ++it) {
            if (it->severity == Severity::Blocking && first_skipped_code_.empty()) {
                first_skipped_code_ = it->code;
                first_skipped_reason_ = it->message;
            }
        }
        diags_->erase(std::remove_if(first, diags_->end(),
                                     [](const Diagnostic& d) { return d.severity == Severity::Blocking; }),
                      diags_->end());
    }

    bool read_face(Tokens& tok, std::vector<Corner>& corners);
    bool read_mtl(const std::filesystem::path& reference, SourceScene& out);
    void begin_mesh(SourceScene& out, std::string name);
    void begin_primitive(SourceScene& out, int material);
    bool emit_corner(SourceScene& out, const Corner& c, u32& index);

    std::filesystem::path    file_;
    u64                      referenced_bytes_{};
    std::vector<Diagnostic>* diags_;
    std::size_t              line_no_{0};
    std::size_t              skipped_faces_{0};
    std::string              first_skipped_code_;
    std::string              first_skipped_reason_;
    std::size_t              unreadable_number_lines_{0};

    std::vector<Vec3> v_;
    std::vector<Vec3> vn_;
    std::vector<Vec2> vt_;

    std::map<Corner, u32> corner_index_;   // per primitive
    int                   mesh_{-1};
    int                   prim_{-1};
    bool                  drop_normals_{false};   // per primitive
    std::size_t           groups_without_normals_{0};
    std::size_t           corners_without_uv_{0};
    std::unordered_map<std::string, int> material_index_;

    void warn(std::string code, std::string message) {
        Diagnostic d = blocking(std::move(code), std::move(message), echo::path_utf8(file_));
        d.severity = Severity::Warning;
        diags_->push_back(std::move(d));
    }
};

void ObjReader::begin_mesh(SourceScene& out, std::string name) {
    SourceMesh m;
    m.name = std::move(name);
    out.meshes.push_back(std::move(m));
    mesh_ = static_cast<int>(out.meshes.size()) - 1;
    prim_ = -1;
    corner_index_.clear();
}

void ObjReader::begin_primitive(SourceScene& out, int material) {
    SourcePrimitive p;
    p.material = material;
    out.meshes[static_cast<std::size_t>(mesh_)].primitives.push_back(std::move(p));
    prim_ = static_cast<int>(out.meshes[static_cast<std::size_t>(mesh_)].primitives.size()) - 1;
    corner_index_.clear();
    drop_normals_ = false;
}

bool ObjReader::emit_corner(SourceScene& out, const Corner& c, u32& index) {
    const auto it = corner_index_.find(c);
    if (it != corner_index_.end()) {
        index = it->second;
        return true;
    }
    SourcePrimitive& p = out.meshes[static_cast<std::size_t>(mesh_)]
                             .primitives[static_cast<std::size_t>(prim_)];
    index = static_cast<u32>(p.positions.size());
    p.positions.push_back(v_[static_cast<std::size_t>(c.v)]);
    // ★ A PRIMITIVE'S ATTRIBUTE ARRAYS ARE PARALLEL OR THEY ARE ABSENT. OBJ lets one face carry a
    //   normal and the next not; the Document's MeshBody cannot express that. A zero normal would
    //   shade black, so a partially normalled group drops its normals and the import works them
    //   out from the shape. A face with no texture coordinates takes (0, 0), so the faces that
    //   have them keep their texture.
    const bool mixed_normals = c.n >= 0 ? p.normals.size() != index : !p.normals.empty();
    if (!drop_normals_ && mixed_normals) {
        if (import_heals_off()) {
            return fail_line("IMP.OBJ.MIXED_ATTRIBUTES",
                             "some faces of this group carry normals and some do not");
        }
        p.normals.clear();
        drop_normals_ = true;
        ++groups_without_normals_;
    }
    if (c.n >= 0 && !drop_normals_) p.normals.push_back(vn_[static_cast<std::size_t>(c.n)]);

    const bool mixed_uvs = c.t >= 0 ? p.uv0.size() != index : !p.uv0.empty();
    if (mixed_uvs) {
        if (import_heals_off()) {
            return fail_line("IMP.OBJ.MIXED_ATTRIBUTES",
                             "some faces of this group carry texture coordinates and some do not");
        }
        p.uv0.resize(index, Vec2{});
        ++corners_without_uv_;
    }
    if (c.t >= 0) {
        p.uv0.push_back(vt_[static_cast<std::size_t>(c.t)]);
    } else if (!p.uv0.empty()) {
        p.uv0.push_back(Vec2{});
    }
    corner_index_.emplace(c, index);
    return true;
}

bool ObjReader::read_mtl(const std::filesystem::path& reference, SourceScene& out) {
    const std::filesystem::path path = file_.parent_path() / reference;
    Result<std::vector<u8>> read = read_referenced(file_, reference, referenced_bytes_);
    if (!read.ok()) {
        if (import_heals_off()) {
            return fail("IMP.OBJ.MTL_MISSING",
                        "the OBJ names material library '" + echo::path_utf8(path.filename())
                            + "' and it could not be read from '" + echo::path_utf8(path) + "'");
        }
        warn("IMP.OBJ.MTL_MISSING",
             "the material file '" + echo::path_utf8(path.filename()) + "' is not next to the model ('"
                 + echo::path_utf8(path) + "'), so the model imported with plain materials. Put the "
                 ".mtl file and its pictures beside the .obj and import again to keep its colours.");
        return true;
    }
    const std::vector<u8>& bytes = read.value();
    std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());

    // (MTL keyword, the input name it feeds). The ROLE is the keyword's, never the image file's
    // name or its colour space -- same law as the glTF side.
    const std::pair<const char*, const char*> map_slots[] = {
        {"map_Kd", "basecolor"}, {"map_Ks", "specular"},   {"map_Ke", "emissive"},
        {"map_Ns", "roughness"}, {"map_Bump", "normal"},   {"bump", "normal"},
        {"norm", "normal"},      {"map_d", "opacity"},
    };

    SourceMaterial* current = nullptr;
    std::size_t cursor = 0;
    while (cursor <= text.size()) {
        const std::size_t nl = text.find('\n', cursor);
        std::string_view line = text.substr(cursor, (nl == std::string_view::npos ? text.size() : nl)
                                                        - cursor);
        cursor = (nl == std::string_view::npos) ? text.size() + 1 : nl + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        Tokens tok{line};
        const std::string_view key = tok.next();
        if (key.empty() || key[0] == '#') continue;

        if (key == "newmtl") {
            SourceMaterial m;
            Tokens rest = tok;
            m.name = std::string(rest.next());
            out.materials.push_back(std::move(m));
            material_index_.emplace(out.materials.back().name,
                                    static_cast<int>(out.materials.size()) - 1);
            current = &out.materials.back();
            continue;
        }
        if (current == nullptr) continue;

        if (key == "Kd") {
            f32 c[3]{1.f, 1.f, 1.f};
            bool ok = true;
            for (f32& channel : c) ok = ok && to_float(tok.next(), channel);
            if (ok) current->base_color_factor = Vec4{c[0], c[1], c[2], current->base_color_factor.w};
            continue;
        }
        if (key == "Pr") {   // the PBR extension's roughness, the same perceptual roughness glTF stores
            f32 value = 0.f;
            if (to_float(tok.next(), value)) current->scalars.emplace_back("roughnessFactor", value);
            continue;
        }
        if (key == "Ns" || key == "d") {
            f32 value = 0.f;
            if (!to_float(tok.next(), value)) continue;
            current->scalars.emplace_back(std::string(key), value);
            if (key == "d" && value < 1.f) {   // dissolve: the MTL's opacity
                current->alpha_mode = AlphaMode::Blend;
                current->base_color_factor.w = value < 0.f ? 0.f : value;
            }
            continue;
        }
        for (const auto& slot : map_slots) {
            if (key != slot.first) continue;
            // The last token is the file name; everything before it is an option flag (-bm, -o…).
            std::string name;
            for (;;) {
                const std::string_view t = tok.next();
                if (t.empty()) break;
                name = std::string(t);
            }
            if (name.empty()) break;
            const std::filesystem::path image = named_file(name);
            const std::filesystem::path image_path = path.parent_path() / image;
            name = echo::path_utf8(image);
            Result<std::vector<u8>> img = read_referenced(path, image, referenced_bytes_);
            if (!img.ok()) {
                if (import_heals_off()) {
                    return fail("IMP.OBJ.MTL_TEXTURE",
                                "material '" + current->name + "' input '" + slot.second
                                    + "' names '" + name + "', which could not be read from '"
                                    + echo::path_utf8(image_path) + "'");
                }
                warn("IMP.OBJ.MTL_TEXTURE",
                     "material '" + current->name + "': the picture '" + name + "' is not at '"
                         + echo::path_utf8(image_path) + "', so its " + slot.second
                         + " map was left out. Put the picture there and import again to keep it.");
                break;
            }
            SourceImage si;
            si.name = echo::path_utf8(image.stem());
            si.uri = name;
            si.bytes = std::move(img.value());
            out.images.push_back(std::move(si));
            current->bindings.push_back(
                SourceTextureBinding{slot.second, static_cast<int>(out.images.size()) - 1});
            break;
        }
    }
    return true;
}

// One face line's corners, resolved. "v", "v/t", "v//n", "v/t/n".
bool ObjReader::read_face(Tokens& tok, std::vector<Corner>& corners) {
    for (;;) {
        const std::string_view corner = tok.next();
        if (corner.empty()) break;
        Corner c;
        std::size_t part = 0;
        std::size_t at = 0;
        long raw[3]{0, 0, 0};
        bool present[3]{false, false, false};
        while (at <= corner.size() && part < 3) {
            const std::size_t slash = corner.find('/', at);
            const std::string_view field =
                corner.substr(at, (slash == std::string_view::npos ? corner.size() : slash) - at);
            if (!field.empty()) {
                if (!to_int(field, raw[part])) {
                    return fail_line("IMP.OBJ.FACE", "face corner '" + std::string(corner) + "' has a non-numeric index");
                }
                present[part] = true;
            }
            ++part;
            if (slash == std::string_view::npos) break;
            at = slash + 1;
        }
        if (!present[0]) return fail_line("IMP.OBJ.FACE", "face corner '" + std::string(corner) + "' names no vertex");
        if (!resolve(raw[0], v_.size(), c.v)) return false;
        if (present[1] && !resolve(raw[1], vt_.size(), c.t)) return false;
        if (present[2] && !resolve(raw[2], vn_.size(), c.n)) return false;
        corners.push_back(c);
    }
    if (corners.size() < 3) return fail_line("IMP.OBJ.FACE", "a face has " + std::to_string(corners.size()) + " corners");
    return true;
}

bool ObjReader::run(SourceScene& out) {
    Result<std::vector<u8>> read = fs_bytes::read_all_bytes(file_);
    if (!read.ok()) {
        for (const Diagnostic& d : read.diagnostics()) diags_->push_back(d);
        return fail("IMP.SOURCE.UNREADABLE", "the source file could not be read");
    }
    const std::vector<u8>& bytes = read.value();
    if (bytes.empty()) return fail("IMP.SOURCE.EMPTY", "the source file is zero bytes");
    std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());

    int current_material = -1;
    std::size_t cursor = 0;
    while (cursor <= text.size()) {
        ++line_no_;
        const std::size_t nl = text.find('\n', cursor);
        std::string_view line = text.substr(cursor, (nl == std::string_view::npos ? text.size() : nl)
                                                        - cursor);
        cursor = (nl == std::string_view::npos) ? text.size() + 1 : nl + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        Tokens tok{line};
        const std::string_view key = tok.next();
        if (key.empty() || key[0] == '#') continue;

        // A missing or unreadable number reads as 0, with a Warning: dropping the line would renumber every
        // vertex after it.
        bool unreadable = false;
        if (key == "v" || key == "vn") {
            f32 c[3]{};
            for (f32& channel : c) {
                const std::string_view t = tok.next();
                if (!to_float(t, channel)) {
                    if (keep_refusing()) {
                        return fail_line("IMP.OBJ.NUMBER",
                                         std::string(key) + " needs three numbers");
                    }
                    channel = 0.f;
                    unreadable = true;
                }
            }
            if (unreadable) ++unreadable_number_lines_;
            if (key == "v") {
                v_.push_back(Vec3{c[0], c[1], c[2]});
            } else {
                vn_.push_back(Vec3{c[0], c[1], c[2]});
            }
            continue;
        }
        if (key == "vt") {
            f32 c[2]{};
            for (f32& channel : c) {
                if (!to_float(tok.next(), channel)) {
                    if (keep_refusing()) return fail_line("IMP.OBJ.NUMBER", "vt needs at least two numbers");
                    channel = 0.f;
                    unreadable = true;
                }
            }
            if (unreadable) ++unreadable_number_lines_;
            vt_.push_back(Vec2{c[0], c[1]});
            continue;
        }
        if (key == "o" || key == "g") {
            Tokens rest = tok;
            const std::string_view name = rest.next();
            begin_mesh(out, name.empty() ? ("group_" + std::to_string(out.meshes.size()))
                                         : std::string(name));
            continue;
        }
        if (key == "mtllib") {
            Tokens rest = tok;
            const std::string_view name = rest.next();
            if (name.empty()) return fail_line("IMP.OBJ.MTLLIB", "mtllib names no file");
            if (!read_mtl(named_file(name), out)) return false;
            continue;
        }
        if (key == "usemtl") {
            Tokens rest = tok;
            const std::string name(rest.next());
            auto it = material_index_.find(name);
            if (it == material_index_.end()) {
                if (import_heals_off()) {
                    return fail_line("IMP.OBJ.MATERIAL_UNKNOWN",
                                     "usemtl names '" + name
                                         + "', which no loaded material library declares");
                }
                warn("IMP.OBJ.MATERIAL_UNKNOWN",
                     "line " + std::to_string(line_no_) + ": material '" + name
                         + "' is not in the model's material file, so its faces use a plain "
                           "material of that name.");
                SourceMaterial plain;
                plain.name = name;
                out.materials.push_back(std::move(plain));
                it = material_index_.emplace(name, static_cast<int>(out.materials.size()) - 1).first;
            }
            current_material = it->second;
            if (mesh_ < 0) begin_mesh(out, "mesh_0");
            begin_primitive(out, current_material);
            continue;
        }
        if (key != "f") continue;

        // A face that cannot be read is left out with a Warning; the file is refused only when no face is left.
        std::vector<Corner> corners;
        const std::size_t mark = diags_->size();
        if (!read_face(tok, corners)) {
            if (keep_refusing()) return false;
            skip_face(mark);
            continue;
        }
        if (mesh_ < 0) begin_mesh(out, "mesh_0");
        if (prim_ < 0) begin_primitive(out, current_material);

        std::vector<u32> fan;
        for (const Corner& c : corners) {
            u32 index = 0;
            if (!emit_corner(out, c, index)) return false;
            fan.push_back(index);
        }
        SourcePrimitive& p = out.meshes[static_cast<std::size_t>(mesh_)]
                                 .primitives[static_cast<std::size_t>(prim_)];
        // Fan triangulation, which is exact for the convex faces an exporter emits and is the same
        // choice every OBJ consumer makes. `export_triangulated_mesh` makes it a no-op for Blender.
        for (std::size_t i = 2; i < fan.size(); ++i) {
            p.indices.push_back(fan[0]);
            p.indices.push_back(fan[i - 1]);
            p.indices.push_back(fan[i]);
        }
    }

    // An OBJ carries no scene graph: every object is a root at the identity pose, and the vertices
    // are already in world space.
    for (std::size_t i = 0; i < out.meshes.size(); ++i) {
        SourceMesh& m = out.meshes[i];
        for (std::size_t p = m.primitives.size(); p-- > 0;) {
            if (m.primitives[p].indices.empty()) m.primitives.erase(m.primitives.begin()
                                                                    + static_cast<std::ptrdiff_t>(p));
        }
    }
    for (std::size_t i = out.meshes.size(); i-- > 0;) {
        if (out.meshes[i].primitives.empty()) {
            out.meshes.erase(out.meshes.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }
    if (out.meshes.empty() && skipped_faces_ != 0) {
        return fail(first_skipped_code_, "no face of the file could be read, so nothing was imported. The first problem: "
                                             + first_skipped_reason_);
    }
    if (out.meshes.empty()) return fail("IMP.OBJ.NO_GEOMETRY", "the file declares no faces");
    if (skipped_faces_ != 0) {
        warn("IMP.OBJ.FACES_SKIPPED", std::to_string(skipped_faces_) + " face(s) could not be read and were left out (the first: "
                                          + first_skipped_reason_ + "). The rest of the model imported.");
    }
    if (unreadable_number_lines_ != 0) {
        warn("IMP.OBJ.NUMBER", std::to_string(unreadable_number_lines_)
                                   + " vertex line(s) had a missing or unreadable number, which was read as 0.");
    }
    if (groups_without_normals_ != 0) {
        warn("IMP.OBJ.MIXED_ATTRIBUTES",
             std::to_string(groups_without_normals_)
                 + " group(s) mix faces with and without normals, so their normals were worked out "
                   "from the shape.");
    }
    if (corners_without_uv_ != 0) {
        warn("IMP.OBJ.MIXED_ATTRIBUTES",
             "some faces have no texture coordinates while others in their group do; they show the "
             "corner of the texture.");
    }
    for (std::size_t i = 0; i < out.meshes.size(); ++i) {
        SourceNode n;
        n.name = out.meshes[i].name;
        n.mesh = static_cast<int>(i);
        n.parent = -1;
        out.nodes.push_back(std::move(n));
    }
    return true;
}

}  // namespace

bool read_obj(const std::filesystem::path& file, SourceScene& out, std::vector<Diagnostic>& diags) {
    ObjReader reader(file, diags);
    return reader.run(out);
}

}  // namespace echo::importers::mesh
