#include <echo/importers/collision_import.hpp>
#include <echo/foundation/data_overlay.hpp>
#include <echo/foundation/primitives.hpp>

#include <echo/codecs/bvh_resource.hpp>
#include <echo/codecs/matbvh_resource.hpp>
#include <echo/codecs/mesh_resource.hpp>
#include <echo/codecs/physics_resource.hpp>
#include <echo/codecs/placement_model.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <unordered_map>

namespace echo::importers {
namespace {

struct Box {
    Vec3 lo{std::numeric_limits<f32>::max(), std::numeric_limits<f32>::max(), std::numeric_limits<f32>::max()};
    Vec3 hi{-std::numeric_limits<f32>::max(), -std::numeric_limits<f32>::max(), -std::numeric_limits<f32>::max()};

    void add(Vec3 p) {
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
    double volume() const {
        if (hi.x < lo.x) return 0.0;
        return static_cast<double>(hi.x - lo.x) * (hi.y - lo.y) * (hi.z - lo.z);
    }
};

struct Prop {
    u64 nodeid{};
    u64 asset{};
    Trs pose;
    Box render_box;   // world bounds of the placed render mesh; empty when it did not decode
};

template <class T>
const T* field_value(const codecs::ComponentRecord& record, FieldId id) {
    for (const auto& [fid, value] : record.fields) {
        if (fid == id) return std::get_if<T>(&value.v);
    }
    return nullptr;
}

// Static props (actors with a CStaticInstanceModelCR asset), ascending by nodeid. An actor with
// several placement rows keeps every asset; the first is the one a duplicate is matched on.
std::vector<Prop> static_props(const codecs::ActorTable& actors,
                               std::span<const std::pair<const codecs::CrEmitter*, codecs::CrTable>> tables,
                               std::vector<std::vector<u64>>& assets_of_prop) {
    std::vector<Prop> props;
    const codecs::CrEmitter* sim_emitter = nullptr;
    const codecs::CrTable* sim = nullptr;
    for (const auto& [emitter, table] : tables) {
        if (emitter->type_name != "CStaticInstanceModelCRWin10") continue;
        sim_emitter = emitter;
        sim = &table;
    }
    if (sim == nullptr) return props;
    const std::optional<FieldId> asset_field = codecs::record_field_id(sim_emitter->system, "asset");
    if (!asset_field) return props;

    std::unordered_map<u64, const codecs::ActorRow*> rows;
    for (const codecs::ActorRow& row : actors.rows) rows[static_cast<u64>(row.nodeid)] = &row;
    std::map<u64, std::vector<u64>> assets_by_node;
    for (const codecs::ComponentRecord& r : sim->records) {
        const Symbol64* asset = field_value<Symbol64>(r, *asset_field);
        if (asset == nullptr || !rows.contains(static_cast<u64>(r.owner))) continue;
        std::vector<u64>& assets = assets_by_node[static_cast<u64>(r.owner)];
        if (std::find(assets.begin(), assets.end(), static_cast<u64>(*asset)) == assets.end()) {
            assets.push_back(static_cast<u64>(*asset));
        }
    }
    for (auto& [nodeid, assets] : assets_by_node) {
        const codecs::ActorRow& row = *rows.at(nodeid);
        props.push_back({nodeid, assets.front(), {row.rot, row.pos, row.scale}, {}});
        assets_of_prop.push_back(std::move(assets));
    }
    return props;
}

// The extract stores a bucket as `.bin` files named for the asset hash (`0x` + 16 hex digits) or
// for the asset name, whose rad_hash is the hash.
std::unordered_map<u64, std::filesystem::path> index_bucket(const std::filesystem::path& dir) {
    return data_folder_index(dir);
}

bool read_file(const std::filesystem::path& path, std::vector<u8>& out) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return false;
    out.resize(static_cast<std::size_t>(in.tellg()));
    in.seekg(0);
    return static_cast<bool>(in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size())));
}

// Mesh-local vertices of an instanced model's near tier, the rows the renderer draws.
std::optional<std::vector<Vec3>> render_vertices(const std::filesystem::path& header_path,
                                                 const std::filesystem::path& gpu_path) {
    std::vector<u8> header, gpu;
    if (!read_file(header_path, header) || !read_file(gpu_path, gpu)) return std::nullopt;
    codecs::MeshResourceReader reader;
    std::string error;
    if (!reader.decode(header, gpu, error)) return std::nullopt;
    std::vector<Vec3> out;
    for (u32 row : reader.resource().rows_for_distance(0.0f)) {
        if (row >= reader.resource().meshes.size()) continue;
        const std::vector<float> p = reader.positions(row);
        for (std::size_t i = 0; i + 2 < p.size(); i += 3) out.push_back({p[i], p[i + 1], p[i + 2]});
    }
    return out;
}

// The row-major TRS matrix the renderer places a static mesh with (renderer/affine.cpp), so the
// float rounding, and with it the 1 cm cell a vertex lands in, is the same.
std::array<f32, 12> placement_matrix(const Trs& trs) {
    const Quat& q = trs.rot;
    const f32 r[3][3] = {
        {1.f - 2.f * (q.y * q.y + q.z * q.z), 2.f * (q.x * q.y - q.w * q.z), 2.f * (q.x * q.z + q.w * q.y)},
        {2.f * (q.x * q.y + q.w * q.z), 1.f - 2.f * (q.x * q.x + q.z * q.z), 2.f * (q.y * q.z - q.w * q.x)},
        {2.f * (q.x * q.z - q.w * q.y), 2.f * (q.y * q.z + q.w * q.x), 1.f - 2.f * (q.x * q.x + q.y * q.y)}};
    const f32 scale[3] = {trs.scale.x, trs.scale.y, trs.scale.z};
    const f32 pos[3] = {trs.pos.x, trs.pos.y, trs.pos.z};
    std::array<f32, 12> m{};
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) m[row * 4 + col] = r[row][col] * scale[col];
        m[row * 4 + 3] = pos[row];
    }
    return m;
}

u64 cell_key(i64 x, i64 y, i64 z) {
    const auto q = [](i64 c) { return static_cast<u64>(c) & 0x1FFFFF; };
    return q(x) | (q(y) << 21) | (q(z) << 42);
}

u64 cell_of(Vec3 v) { return cell_key(std::lround(v.x * 100.f), std::lround(v.y * 100.f), std::lround(v.z * 100.f)); }

// World render vertices of every static prop as (1 cm cell, prop index), sorted and distinct.
// Stock CBVH geometry is the render mesh placed by the actor (X2 section E: 98.7% of arena_a's
// raycast triangles, 95.9% of dyson's), so a geom's corners land in its own prop's cells.
std::vector<std::pair<u64, u32>> place_render_meshes(const std::filesystem::path& corpus_root, std::vector<Prop>& props,
                                                     const std::vector<std::vector<u64>>& assets_of_prop,
                                                     CollisionImportStats& stats) {
    std::vector<std::pair<u64, u32>> cells;
    if (corpus_root.empty()) return cells;
    const auto headers = index_bucket(corpus_root / "CGInstancedModelResourceWin10");
    const auto gpus = index_bucket(corpus_root / "0xE7A8AB5CEAEF49CB");
    std::unordered_map<u64, std::optional<std::vector<Vec3>>> decoded;
    for (u32 p = 0; p < props.size(); ++p) {
        const std::array<f32, 12> m = placement_matrix(props[p].pose);
        bool placed = false;
        for (u64 asset : assets_of_prop[p]) {
            auto [it, fresh] = decoded.try_emplace(asset);
            if (fresh) {
                const auto h = headers.find(asset);
                const auto g = gpus.find(asset);
                if (h != headers.end() && g != gpus.end()) it->second = render_vertices(h->second, g->second);
            }
            if (!it->second) continue;
            placed = true;
            for (Vec3 v : *it->second) {
                const Vec3 w{m[0] * v.x + m[1] * v.y + m[2] * v.z + m[3], m[4] * v.x + m[5] * v.y + m[6] * v.z + m[7],
                             m[8] * v.x + m[9] * v.y + m[10] * v.z + m[11]};
                props[p].render_box.add(w);
                cells.push_back({cell_of(w), p});
            }
        }
        if (placed) ++stats.props_with_render_mesh;
    }
    std::sort(cells.begin(), cells.end());
    cells.erase(std::unique(cells.begin(), cells.end()), cells.end());
    return cells;
}

// A geom belongs to the prop whose placed render vertices hold >= 90% of its corners. Being near a
// prop is not enough: a floor under a crate has its corners on the floor's render mesh, not the
// crate's. Several props covering one geom (co-located copies) resolve to the tightest render box,
// then to the copy owning the fewest geoms so far, so each of two stacked copies keeps its own.
std::vector<u32> attribute_geoms(const std::vector<codecs::CollisionTriangle>& tris, const std::vector<Prop>& props,
                                 const std::vector<std::pair<u64, u32>>& render_cells, CollisionImportStats& stats) {
    u32 geom_count = 0;
    for (const auto& t : tris) geom_count = std::max(geom_count, t.geom_id + 1);
    std::vector<std::vector<Vec3>> corners(geom_count);
    for (const auto& t : tris) corners[t.geom_id].insert(corners[t.geom_id].end(), {t.v0, t.v1, t.v2});

    std::vector<u32> owner(geom_count, codecs::kWorldOwned);
    std::vector<u32> claimed(props.size(), 0);
    std::unordered_map<u32, std::size_t> hits;
    std::vector<u32> covering;
    for (u32 g = 0; g < geom_count; ++g) {
        const std::vector<Vec3>& vs = corners[g];
        if (vs.empty()) continue;
        ++stats.geoms;
        stats.bvh_triangles += vs.size() / 3;
        hits.clear();
        for (Vec3 v : vs) {
            const u64 key = cell_of(v);
            for (auto it = std::lower_bound(render_cells.begin(), render_cells.end(), std::pair<u64, u32>{key, 0});
                 it != render_cells.end() && it->first == key; ++it) {
                ++hits[it->second];
            }
        }
        covering.clear();
        for (const auto& [p, n] : hits) {
            if (n * 10 >= vs.size() * 9) covering.push_back(p);
        }
        if (covering.empty()) continue;
        if (covering.size() > 1) ++stats.geoms_on_several_props;
        const auto tighter = [&](u32 a, u32 b) {
            const double va = props[a].render_box.volume(), vb = props[b].render_box.volume();
            if (std::fabs(va - vb) > 1e-6 * std::max(va, vb)) return va < vb;
            if (claimed[a] != claimed[b]) return claimed[a] < claimed[b];
            return props[a].nodeid < props[b].nodeid;
        };
        const u32 best = *std::min_element(covering.begin(), covering.end(), tighter);
        owner[g] = best;
        ++claimed[best];
        ++stats.geoms_owned;
        stats.bvh_triangles_owned += vs.size() / 3;
    }
    return owner;
}

Vec3 v_sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 v_add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 v_scale(Vec3 a, f32 s) { return {a.x * s, a.y * s, a.z * s}; }
f32 v_dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 v_cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
std::optional<Vec3> unit(Vec3 v) {
    const f32 len = std::sqrt(v_dot(v, v));
    if (!(len > 1e-12f)) return std::nullopt;
    return v_scale(v, 1.f / len);
}

const codecs::PhysicsArray* array_at(const codecs::PhysicsBody& body, u32 desc_offset) {
    for (const codecs::PhysicsArray& a : body.arrays) {
        if (a.desc_offset == desc_offset) return &a;
    }
    return nullptr;
}

struct SurfaceHit {
    u32 geom{codecs::kWorldOwned};
    f32 facing{};     // cosine between the solver triangle and the raycast triangle
    f32 distance{};
};

// The solver mesh is a simplified copy of the raycast mesh. A solver triangle lies on the raycast
// geom a short ray along its normal meets within 5 cm, when the two faces are parallel. Two rays,
// one from each side, so a crate's underside 2 cm above a floor cannot claim the floor.
constexpr f32 kReach = 0.05f;

std::array<SurfaceHit, 2> surface_hits(const codecs::BvhResource& bvh,
                                       const std::unordered_map<u64, Vec3>& normals, Vec3 centroid, Vec3 n) {
    std::array<SurfaceHit, 2> out{};
    const Vec3 origins[2] = {v_add(centroid, v_scale(n, kReach)), v_sub(centroid, v_scale(n, kReach))};
    const Vec3 dirs[2] = {v_scale(n, -1.f), n};
    for (int side = 0; side < 2; ++side) {
        const codecs::BvhHit hit = codecs::trace_bvh(bvh, origins[side], dirs[side], 2.f * kReach);
        if (!hit.hit) continue;
        const auto found = normals.find((static_cast<u64>(hit.geom_id) << 32) | hit.prim_id);
        if (found == normals.end()) continue;
        out[side] = {hit.geom_id, v_dot(found->second, n), std::fabs(hit.t - kReach)};
    }
    return out;
}

// Owned raycast vertices by 1 cm cell. A solver triangle the normal ray misses still belongs to a
// prop when all three of its corners are that prop's own raycast vertices: moving the prop must
// take it along, or it stays behind as an invisible wall.
struct OwnedCorners {
    std::vector<std::pair<u64, u32>> cells;   // (cell, prop), sorted and distinct
    std::unordered_map<u32, Box> box;         // per prop, over its owned geoms
    std::unordered_map<u32, u32> first_geom;  // per prop, its lowest owned geom

    OwnedCorners(const std::vector<codecs::CollisionTriangle>& tris, const std::vector<u32>& by_prop) {
        for (const auto& t : tris) {
            const u32 p = t.geom_id < by_prop.size() ? by_prop[t.geom_id] : codecs::kWorldOwned;
            if (p == codecs::kWorldOwned) continue;
            const auto [it, fresh] = first_geom.emplace(p, t.geom_id);
            if (!fresh) it->second = std::min(it->second, t.geom_id);
            for (Vec3 v : {t.v0, t.v1, t.v2}) {
                cells.push_back({cell_of(v), p});
                box[p].add(v);
            }
        }
        std::sort(cells.begin(), cells.end());
        cells.erase(std::unique(cells.begin(), cells.end()), cells.end());
    }

    // Props with a vertex within one cell of `v` on every axis, so rounding at a cell edge cannot split a match.
    void props_near(Vec3 v, std::vector<u32>& out) const {
        out.clear();
        const i64 x = std::lround(v.x * 100.f), y = std::lround(v.y * 100.f), z = std::lround(v.z * 100.f);
        for (i64 dx = -1; dx <= 1; ++dx) {
            for (i64 dy = -1; dy <= 1; ++dy) {
                for (i64 dz = -1; dz <= 1; ++dz) {
                    const u64 key = cell_key(x + dx, y + dy, z + dz);
                    for (auto it = std::lower_bound(cells.begin(), cells.end(), std::pair<u64, u32>{key, 0});
                         it != cells.end() && it->first == key; ++it) {
                        out.push_back(it->second);
                    }
                }
            }
        }
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
    }

    // The owned geom a solver triangle falls to, or kWorldOwned. Co-located copies sharing the
    // corners resolve to the tightest box, as geom attribution does. A level (y-up) triangle at a
    // prop's underside is the floor it stands on and stays world-owned.
    u32 geom_under(const std::array<Vec3, 3>& corners, Vec3 normal) const {
        std::vector<u32> common, near;
        props_near(corners[0], common);
        for (int k = 1; k < 3 && !common.empty(); ++k) {
            props_near(corners[k], near);
            std::vector<u32> both;
            std::set_intersection(common.begin(), common.end(), near.begin(), near.end(), std::back_inserter(both));
            common.swap(both);
        }
        const bool level = std::abs(normal.y) >= kLevelNormalY;
        const f32 lowest = std::min({corners[0].y, corners[1].y, corners[2].y});
        u32 best = codecs::kWorldOwned;
        double best_volume = 0.0;
        for (u32 p : common) {
            const Box& b = box.at(p);
            if (level && lowest <= b.lo.y + kUndersideBand) continue;
            if (best == codecs::kWorldOwned || b.volume() < best_volume) {
                best = p;
                best_volume = b.volume();
            }
        }
        return best == codecs::kWorldOwned ? best : first_geom.at(best);
    }

    static constexpr f32 kLevelNormalY = 0.99f;
    static constexpr f32 kUndersideBand = 0.02f;
};

Diagnostic refused(std::string code, std::string message) {
    return {Severity::Blocking, std::move(code), std::move(message), "collision", {}};
}

}  // namespace

Result<CollisionModels> model_collision(
    std::span<const u8> bvh_bytes, std::span<const u8> material_bytes, std::span<const u8> physics_bytes,
    const codecs::ActorTable& actors,
    std::span<const std::pair<const codecs::CrEmitter*, codecs::CrTable>> tables,
    const std::filesystem::path& corpus_root) {
    Result<codecs::BvhResource> bvh = codecs::decode_bvh_resource(bvh_bytes);
    Result<codecs::MaterialTypesResource> materials = codecs::decode_material_types_resource(material_bytes);
    Result<codecs::PhysicsResource> physics = codecs::decode_physics_resource(physics_bytes);
    if (!bvh.has_value() || !materials.has_value() || !physics.has_value()) {
        std::vector<Diagnostic> out;
        const auto take = [&out](const auto& r) {
            for (const Diagnostic& d : r.diagnostics()) out.push_back(d);
        };
        take(bvh);
        take(materials);
        take(physics);
        out.push_back(refused("IMP.COLLISION.DECODE", "a collision file did not decode, so all three stay carried"));
        return Result<CollisionModels>(std::move(out));
    }

    CollisionModels out;
    CollisionImportStats& stats = out.stats;
    std::vector<std::vector<u64>> assets_of_prop;
    std::vector<Prop> props = static_props(actors, tables, assets_of_prop);
    const std::vector<std::pair<u64, u32>> render_cells = place_render_meshes(corpus_root, props, assets_of_prop, stats);
    const std::vector<codecs::CollisionTriangle> tris = codecs::collision_triangles(bvh.value());

    codecs::BvhModel bvh_model;
    bvh_model.stock.assign(bvh_bytes.begin(), bvh_bytes.end());
    const std::vector<u32> by_prop = attribute_geoms(tris, props, render_cells, stats);
    std::map<u32, u32> owner_of_prop;   // prop index -> owner index, owners ascending by nodeid
    for (u32 p : by_prop) {
        if (p != codecs::kWorldOwned) owner_of_prop.emplace(p, 0);
    }
    for (auto& [prop, owner] : owner_of_prop) {
        owner = static_cast<u32>(bvh_model.owners.size());
        bvh_model.owners.push_back({props[prop].nodeid, props[prop].asset, props[prop].pose});
    }
    for (u32 p = 0; p < props.size(); ++p) {
        if (!owner_of_prop.contains(p)) bvh_model.bare_props.push_back({props[p].nodeid, props[p].asset, props[p].pose});
    }
    bvh_model.geom_owner.reserve(by_prop.size());
    for (u32 p : by_prop) bvh_model.geom_owner.push_back(p == codecs::kWorldOwned ? p : owner_of_prop.at(p));
    for (const codecs::ActorRow& row : actors.rows) bvh_model.level_actors.push_back(static_cast<u64>(row.nodeid));
    std::sort(bvh_model.level_actors.begin(), bvh_model.level_actors.end());

    std::unordered_map<u64, Vec3> normals;
    normals.reserve(tris.size());
    for (const auto& t : tris) {
        if (const auto n = unit(v_cross(v_sub(t.v1, t.v0), v_sub(t.v2, t.v0)))) {
            normals.emplace((static_cast<u64>(t.geom_id) << 32) | t.prim_id, *n);
        }
    }

    // Pass one collects each solver triangle's candidate surfaces; the facing convention between
    // the two meshes is then read off the level rather than assumed.
    struct Candidate {
        std::array<SurfaceHit, 2> hits;
        std::array<Vec3, 3>       corners{};
        std::optional<Vec3>       normal;   // empty when the triangle was not examined
    };
    std::vector<std::vector<Candidate>> candidates(physics.value().bodies.size());
    stats.bodies = physics.value().bodies.size();
    for (std::size_t b = 0; b < physics.value().bodies.size(); ++b) {
        const codecs::PhysicsBody& body = physics.value().bodies[b];
        const codecs::PhysicsArray* verts = array_at(body, 0);
        const codecs::PhysicsArray* faces = array_at(body, 16);
        if (verts == nullptr || faces == nullptr) continue;
        const bool placed = body.at_origin();
        if (!placed) ++stats.bodies_not_at_origin;
        candidates[b].resize(faces->count);
        stats.physics_triangles += faces->count;
        if (!placed) continue;
        for (std::size_t t = 0; t < faces->count; ++t) {
            u32 corner[3];
            std::memcpy(corner, faces->bytes.data() + t * faces->stride, sizeof corner);
            Vec3 p[3];
            bool in_range = true;
            for (int k = 0; k < 3; ++k) {
                if (corner[k] >= verts->count) {
                    in_range = false;
                    break;
                }
                std::memcpy(&p[k], verts->bytes.data() + std::size_t{corner[k]} * verts->stride, sizeof(Vec3));
            }
            if (!in_range) continue;
            const auto n = unit(v_cross(v_sub(p[1], p[0]), v_sub(p[2], p[0])));
            if (!n) continue;
            const Vec3 centroid = v_scale(v_add(v_add(p[0], p[1]), p[2]), 1.f / 3.f);
            candidates[b][t].hits = surface_hits(bvh.value(), normals, centroid, *n);
            candidates[b][t].corners = {p[0], p[1], p[2]};
            candidates[b][t].normal = n;
            for (const SurfaceHit& h : candidates[b][t].hits) {
                if (h.facing >= 0.9f) ++stats.physics_facing_same;
                if (h.facing <= -0.9f) ++stats.physics_facing_opposite;
            }
        }
    }
    const f32 facing_sign = stats.physics_facing_opposite > stats.physics_facing_same ? -1.f : 1.f;

    const OwnedCorners owned_corners(tris, by_prop);
    const auto owned_geom = [&](u32 geom) {
        return geom < bvh_model.geom_owner.size() && bvh_model.geom_owner[geom] != codecs::kWorldOwned;
    };
    codecs::PhysicsModel physics_model;
    physics_model.stock.assign(physics_bytes.begin(), physics_bytes.end());
    physics_model.triangle_geom.resize(candidates.size());
    for (std::size_t b = 0; b < candidates.size(); ++b) {
        std::vector<u32>& geoms = physics_model.triangle_geom[b];
        geoms.assign(candidates[b].size(), codecs::kWorldOwned);
        for (std::size_t t = 0; t < candidates[b].size(); ++t) {
            const SurfaceHit* best = nullptr;
            for (const SurfaceHit& h : candidates[b][t].hits) {
                if (h.geom == codecs::kWorldOwned || h.facing * facing_sign < 0.9f) continue;
                if (best == nullptr || h.distance < best->distance) best = &h;
            }
            if (best != nullptr) {
                geoms[t] = best->geom;
                ++stats.physics_on_geom;
                if (owned_geom(best->geom)) {
                    ++stats.physics_on_owned_geom;
                    continue;
                }
            }
            const Candidate& c = candidates[b][t];
            if (!c.normal) continue;
            const u32 by_corners = owned_corners.geom_under(c.corners, *c.normal);
            if (by_corners == codecs::kWorldOwned) continue;
            geoms[t] = by_corners;
            ++stats.physics_on_owned_by_corners;
        }
    }

    out.bvh = codecs::bvh_model_to_body(bvh_model);
    out.material_types = codecs::material_types_model_to_body(std::vector<u8>(material_bytes.begin(), material_bytes.end()));
    out.physics = codecs::physics_model_to_body(physics_model);
    return out;
}

}  // namespace echo::importers
