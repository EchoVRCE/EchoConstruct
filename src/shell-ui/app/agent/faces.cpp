#include "agent/faces.hpp"

#include <algorithm>
#include <cmath>
#include <map>

#include <echo/renderer/live_scene.hpp>

#include "agent/spatial_math.hpp"

namespace echo::agent {

namespace {

template <class T>
Result<T> refuse(std::string message) {
    return Result<T>(std::vector<Diagnostic>{agent_error("E_ARGS", std::move(message), {})});
}

Vec3 apply(const std::array<f32, 12>& m, Vec3 v) {
    return {m[0] * v.x + m[1] * v.y + m[2] * v.z + m[3], m[4] * v.x + m[5] * v.y + m[6] * v.z + m[7], m[8] * v.x + m[9] * v.y + m[10] * v.z + m[11]};
}

f32 determinant(const std::array<f32, 12>& m) {
    return m[0] * (m[5] * m[10] - m[6] * m[9]) - m[1] * (m[4] * m[10] - m[6] * m[8]) + m[2] * (m[4] * m[9] - m[5] * m[8]);
}

Vec3 min(Vec3 a, Vec3 b) { return {std::min(a.x, b.x), std::min(a.y, b.y), std::min(a.z, b.z)}; }
Vec3 max(Vec3 a, Vec3 b) { return {std::max(a.x, b.x), std::max(a.y, b.y), std::max(a.z, b.z)}; }

constexpr f32 kClassCos = 0.8660254f;   // 30 degrees

std::optional<Vec3> direction_of(const Json& v) {
    if (v.is_string()) {
        if (v.as_string() == "up") return Vec3{0, 1, 0};
        if (v.as_string() == "down") return Vec3{0, -1, 0};
        return std::nullopt;
    }
    Vec3 d;
    if (!read_vec3(v, d) || length(d) < 1e-6f) return std::nullopt;
    return normalized(d);
}

std::optional<u64> material_of(const Json& v) {
    if (!v.is_string()) return std::nullopt;
    std::string_view text = v.as_string();
    if (text.starts_with("mat:")) text.remove_prefix(4);
    if (text.starts_with("0x")) text.remove_prefix(2);
    if (text.empty() || text.size() > 16) return std::nullopt;
    u64 out = 0;
    for (const char c : text) {
        const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (digit < 0) return std::nullopt;
        out = out << 4 | static_cast<u64>(digit);
    }
    return out;
}

}  // namespace

std::optional<PropFaces> prop_faces(const render::LiveScene& live, ActorId actor, std::string& why) {
    const u32 index = live.actor_index(actor);
    if (index == render::LiveScene::kNone) {
        why = "draws nothing in the viewport";
        return std::nullopt;
    }
    why = "is a marker with no faces";
    for (const u32 p : live.placements_of(index)) {
        if (p >= live.document_placements() || live.is_marker(p)) continue;
        const bool editable = std::ranges::none_of(live.group_batches(p), [](const render::MeshBatch& b) {
            return b.skinned || b.mesh_row == render::MeshBatch::kNoMeshRow;
        });
        if (!editable) {
            why = "draws a skinned or row-less mesh, which face mode cannot edit";
            continue;
        }
        std::shared_ptr<const render::ModelFaces> faces = live.model_faces(p);
        if (!faces) continue;
        PropFaces out;
        out.placement = p;
        out.faces = std::move(faces);
        std::copy(std::begin(live.scene().instances[p].world), std::end(live.scene().instances[p].world), out.world.begin());
        return out;
    }
    return std::nullopt;
}

WorldFace world_face(const PropFaces& prop, u32 model_triangle) {
    const render::ModelFaces& faces = *prop.faces;
    WorldFace f;
    const render::RowTriangle row = faces.row_triangle(model_triangle);
    f.mesh_row = row.mesh_row, f.triangle = row.triangle, f.model_triangle = model_triangle;
    const std::array<Vec3, 3> local = faces.corners(model_triangle);
    for (int i = 0; i < 3; ++i) f.corners[i] = apply(prop.world, local[i]);
    const Vec3 n = cross(f.corners[1] - f.corners[0], f.corners[2] - f.corners[0]);
    const f32  twice = length(n);
    f.area = 0.5f * twice;
    // A mirrored placement flips the winding; the model's normal still says which side is the front.
    f.normal = twice > 0 ? n * ((determinant(prop.world) < 0 ? -1.f : 1.f) / twice) : Vec3{};
    f.centre = (f.corners[0] + f.corners[1] + f.corners[2]) * (1.f / 3.f);
    f.material = faces.draws()[faces.draw_of(model_triangle)].material;
    return f;
}

std::optional<u32> model_triangle_of(const render::ModelFaces& faces, u32 mesh_row, u32 triangle) {
    for (const render::FaceDraw& d : faces.draws()) {
        if (d.mesh_row == mesh_row && triangle >= d.row_triangle_base && triangle < d.row_triangle_base + d.triangle_count) {
            return d.first_triangle + (triangle - d.row_triangle_base);
        }
    }
    return std::nullopt;
}

std::string_view facing_class(Vec3 n) noexcept {
    if (n.y >= kClassCos) return "up";
    if (n.y <= -kClassCos) return "down";
    if (std::fabs(n.y) <= 0.5f) return "side";
    return "slope";
}

Result<FaceSelector> parse_face_selector(const Json& v, std::string_view op) {
    const std::string usage = std::string(op) +
                              ": a face selector is {box:{center,half}, facing:[x,y,z]|\"up\"|\"down\", within_deg?, material:\"mat:<hex>\", "
                              "seed:[mesh_row,triangle], spread:face|connected|grow|material}; give at least one term";
    if (!v.is_object() || v.keys().empty()) return refuse<FaceSelector>(usage);
    FaceSelector s;
    for (std::size_t i = 0; i < v.keys().size(); ++i) {
        const std::string& key = v.keys()[i];
        const Json&        term = v.items()[i];
        if (key == "box") {
            Vec3 c, h;
            if (!read_vec3(term["center"], c) || !read_vec3(term["half"], h) || h.x < 0 || h.y < 0 || h.z < 0) return refuse<FaceSelector>(usage);
            s.box = Aabb{c - h, c + h};
        } else if (key == "facing") {
            s.facing = direction_of(term);
            if (!s.facing) return refuse<FaceSelector>(usage);
        } else if (key == "within_deg") {
            if (!term.is_number() || term.as_number() < 0 || term.as_number() > 180) return refuse<FaceSelector>(std::string(op) + ": within_deg is 0..180");
            s.within_deg = static_cast<f32>(term.as_number());
        } else if (key == "material") {
            s.material = material_of(term);
            if (!s.material) return refuse<FaceSelector>(std::string(op) + ": material is the \"mat:<hex>\" id find and the faces read return");
        } else if (key == "seed") {
            if (!term.is_array() || term.size() != 2 || !term[std::size_t{0}].is_number() || !term[1].is_number()) return refuse<FaceSelector>(usage);
            s.seed = std::array<u32, 2>{static_cast<u32>(term[std::size_t{0}].as_number()), static_cast<u32>(term[1].as_number())};
        } else if (key == "spread") {
            if (!term.is_string() || (term.as_string() != "face" && term.as_string() != "connected" && term.as_string() != "grow" && term.as_string() != "material")) {
                return refuse<FaceSelector>(std::string(op) + ": spread is face, connected, grow or material");
            }
            s.spread = term.as_string();
        } else {
            return refuse<FaceSelector>(std::string(op) + ": unknown selector term \"" + key + "\"; " + usage);
        }
    }
    if (!s.box && !s.facing && !s.material && !s.seed) return refuse<FaceSelector>(usage);
    return s;
}

bool face_selected(const FaceSelector& s, const WorldFace& f) {
    if (s.box && !(f.centre.x >= s.box->lo.x && f.centre.x <= s.box->hi.x && f.centre.y >= s.box->lo.y && f.centre.y <= s.box->hi.y &&
                   f.centre.z >= s.box->lo.z && f.centre.z <= s.box->hi.z)) {
        return false;
    }
    if (s.facing && dot(f.normal, *s.facing) < std::cos(s.within_deg * 3.14159265f / 180.f) - 1e-6f) return false;
    if (s.material && f.material != *s.material) return false;
    return true;
}

Result<std::vector<u32>> select_faces(const PropFaces& prop, const FaceSelector& s, std::string_view op) {
    const render::ModelFaces& faces = *prop.faces;
    std::vector<u32> candidates;
    if (s.seed) {
        const std::optional<u32> seed = model_triangle_of(faces, (*s.seed)[0], (*s.seed)[1]);
        if (!seed) {
            return refuse<std::vector<u32>>(std::string(op) + ": seed [" + std::to_string((*s.seed)[0]) + "," + std::to_string((*s.seed)[1]) +
                                            "] is not a triangle of this prop's model");
        }
        const u32 seeds[] = {*seed};
        if (s.spread == "face") candidates = faces.face_at(*seed);
        else if (s.spread == "material") candidates = faces.same_material(*seed);
        else if (s.spread == "grow") faces.flood(seeds, faces.normal(*seed), render::kGrowDegrees, candidates);
        else faces.flood(seeds, Vec3{}, -1.f, candidates);
    } else {
        candidates.resize(faces.triangle_count());
        for (u32 t = 0; t < faces.triangle_count(); ++t) candidates[t] = t;
    }
    std::vector<u32> out;
    for (const u32 t : candidates)
        if (face_selected(s, world_face(prop, t))) out.push_back(t);
    std::ranges::sort(out);
    return out;
}

Json face_json(const std::string& handle, const WorldFace& f) {
    Json j = Json::object();
    j.set("h", handle);
    j.set("mesh_row", static_cast<u64>(f.mesh_row));
    j.set("triangle", static_cast<u64>(f.triangle));
    j.set("normal", vec_json(f.normal, 3));
    j.set("facing", std::string(facing_class(f.normal)));
    set_id(j, "material", HexKey(f.material), IdKind::Material, "mat:");
    j.set("area", num(f.area, 4));
    j.set("centre", vec_json(f.centre, 3));
    return j;
}

Json shape_json(const PropFaces& prop) {
    const render::ModelFaces& faces = *prop.faces;
    Aabb world{{1e30f, 1e30f, 1e30f}, {-1e30f, -1e30f, -1e30f}}, local = world;
    std::map<std::string_view, double> by_class{{"up", 0}, {"down", 0}, {"side", 0}, {"slope", 0}};
    std::map<u64, double>              by_material;
    double                             total = 0;
    for (u32 t = 0; t < faces.triangle_count(); ++t) {
        const WorldFace f = world_face(prop, t);
        for (const Vec3& c : faces.corners(t)) local = {min(local.lo, c), max(local.hi, c)};
        for (const Vec3& c : f.corners) world = {min(world.lo, c), max(world.hi, c)};
        by_class[facing_class(f.normal)] += f.area;
        by_material[f.material] += f.area;
        total += f.area;
    }
    Json out = Json::object();
    out.set("triangles", static_cast<u64>(faces.triangle_count()));
    if (faces.triangle_count() == 0) return out;
    Json aabb = Json::object();
    aabb.set("lo", vec_json(world.lo, 3)), aabb.set("hi", vec_json(world.hi, 3)), aabb.set("size", vec_json(world.hi - world.lo, 3));
    out.set("aabb", std::move(aabb));
    Json obb = Json::object(), axes = Json::array();
    Vec3 half;
    f32* halves[] = {&half.x, &half.y, &half.z};
    const f32 local_half[] = {(local.hi.x - local.lo.x) * 0.5f, (local.hi.y - local.lo.y) * 0.5f, (local.hi.z - local.lo.z) * 0.5f};
    for (int i = 0; i < 3; ++i) {
        const Vec3 column{prop.world[i], prop.world[4 + i], prop.world[8 + i]};
        *halves[i] = local_half[i] * length(column);
        axes.push(vec_json(normalized(column), 4));
    }
    obb.set("center", vec_json(apply(prop.world, center_of(local)), 3)), obb.set("half", vec_json(half, 3)), obb.set("axes", std::move(axes));
    out.set("obb", std::move(obb));
    out.set("area", num(total, 3));
    Json facing = Json::object();
    std::string_view dominant = "up";
    for (const auto& [name, area] : by_class) {
        facing.set(std::string(name), num(total > 0 ? area / total : 0, 3));
        if (area > by_class[dominant]) dominant = name;
    }
    out.set("facing", std::move(facing));
    // "floor-like" etc. only when one class holds most of the area; otherwise the object is a mix (a box, a room).
    const double share = total > 0 ? by_class[dominant] / total : 0;
    const std::string_view like = dominant == "up" ? "floor-like" : dominant == "down" ? "ceiling-like" : dominant == "side" ? "wall-like" : "sloped";
    out.set("looks", std::string(share >= 0.6 ? like : std::string_view("mixed")));
    std::vector<std::pair<double, u64>> ranked;
    for (const auto& [m, area] : by_material) ranked.emplace_back(area, m);
    std::ranges::sort(ranked, std::greater<>());
    Json materials = Json::array();
    for (std::size_t i = 0; i < ranked.size() && i < 5; ++i) {
        Json m = Json::object();
        set_id(m, "material", HexKey(ranked[i].second), IdKind::Material, "mat:");
        m.set("share", num(total > 0 ? ranked[i].first / total : 0, 3));
        materials.push(std::move(m));
    }
    out.set("materials", std::move(materials));
    out.set("material_count", static_cast<u64>(ranked.size()));
    return out;
}

}  // namespace echo::agent
