#include <echo/assembler/vis_walls.hpp>

#include <echo/assembler/vis_gather.hpp>
#include <echo/bakes/bake_types.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/codecs/mesh_resource.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/still_placement.hpp>
#include <echo/codecs/tables.hpp>
#include <echo/document-model/document.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <optional>
#include <string_view>
#include <unordered_map>

namespace echo {
namespace {

using visbuild::OraclePoint;
using visbuild::OracleTriangle;

constexpr u64 kUnsetSymbol = ~u64{0};
constexpr u64 kModelGpuBucket = 0xE7A8AB5CEAEF49CBull;
constexpr f32 kNeverEnds = 1.0e5f;   // the last distance of a stock model that is drawn at any distance
constexpr u32 kDoubleSided = 1;      // material flags
constexpr u32 kStartsDisabled = 1;   // component_flags

struct D3 {
    double x, y, z;
};
D3     operator-(D3 a, D3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
D3     cross(D3 a, D3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
double dot(D3 a, D3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
double length(D3 a) { return std::sqrt(dot(a, a)); }
D3     of(const Vec3& v) { return {v.x, v.y, v.z}; }

struct LocalTriangle {
    std::array<D3, 3> p{};
    D3                normal{};   // unit, the side it is seen from
    bool              two_sided{};
};

// A corner order that disagrees with the stored normals leaves the visible side in doubt.
std::optional<LocalTriangle> triangle_of(std::array<D3, 3> p, std::array<D3, 3> normals, bool two_sided) {
    const D3     n = cross(p[1] - p[0], p[2] - p[0]);
    const double twice_area = length(n);
    if (!(twice_area > 1.0e-9)) return std::nullopt;
    for (const D3& stored : normals)
        if (!(dot(stored, n) > 0)) return std::nullopt;
    return LocalTriangle{p, {n.x / twice_area, n.y / twice_area, n.z / twice_area}, two_sided};
}

using Polygon = std::vector<D3>;

double area_of(const Polygon& p, D3 normal) {
    double twice = 0;
    for (std::size_t i = 2; i < p.size(); ++i) twice += dot(cross(p[i - 1] - p[0], p[i] - p[0]), normal);
    return std::fabs(twice) / 2;
}

// The part of a convex polygon where dot(p, edge) <= offset.
Polygon clip(const Polygon& p, D3 edge, double offset) {
    Polygon out;
    for (std::size_t i = 0; i < p.size(); ++i) {
        const D3 &   a = p[i], &b = p[(i + 1) % p.size()];
        const double da = dot(a, edge) - offset, db = dot(b, edge) - offset;
        if (da <= 0) out.push_back(a);
        if ((da < 0 && db > 0) || (da > 0 && db < 0)) {
            const double t = da / (da - db);
            out.push_back({a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t});
        }
    }
    return out;
}

// True when the triangles of another detail level that lie in the same plane leave nothing of this one uncovered.
bool covered_by(const LocalTriangle& t, const std::vector<LocalTriangle>& level) {
    constexpr double      kSamePlane = 1.0e-3;
    constexpr std::size_t kMaxPieces = 256;
    std::vector<Polygon>  pieces{{t.p.begin(), t.p.end()}};
    for (const LocalTriangle& other : level) {
        const double facing = dot(other.normal, t.normal);
        if (facing < 0.99999 && !(other.two_sided && facing < -0.99999)) continue;
        if (t.two_sided && !other.two_sided) continue;
        if (std::ranges::any_of(other.p, [&](const D3& p) { return std::fabs(dot(p - t.p[0], t.normal)) > kSamePlane; })) continue;
        std::vector<Polygon> next;
        for (Polygon& piece : pieces) {
            Polygon rest = std::move(piece);
            for (int e = 0; e < 3 && rest.size() >= 3; ++e) {
                const D3     outward = cross(other.p[(e + 1) % 3] - other.p[e], other.normal);
                const double offset = dot(other.p[e], outward);
                Polygon      outside = clip(rest, {-outward.x, -outward.y, -outward.z}, -offset);
                if (outside.size() >= 3 && area_of(outside, t.normal) > 1.0e-6) next.push_back(std::move(outside));
                rest = clip(rest, outward, offset);
            }
        }
        pieces = std::move(next);
        if (pieces.empty()) return true;
        if (pieces.size() > kMaxPieces) return false;
    }
    return false;
}

struct Surface {
    bool opaque{};
    bool two_sided{};
};

Surface surface_of(u16 blend_mode, u16 material_type, u32 flags) {
    const bool drawn = codecs::material_type_is_main_pass(material_type) && !codecs::material_type_is_transparent(material_type);
    return {drawn && bakes::alpha_class(blend_mode, material_type) == bakes::AlphaMode::Opaque, (flags & kDoubleSided) != 0};
}

// The triangles of a model that hide what is behind them from any distance, in model space. Empty for a model that
// stops being drawn somewhere, or that cannot be read.
class WallModels {
public:
    WallModels(const model::Document& doc, const StockFileFetch* files) : files_(files) {
        for (const model::Resource& r : doc.resources) {
            by_name_.emplace(static_cast<u64>(r.name), &r);
            by_id_.emplace(static_cast<u64>(r.id), &r);
        }
    }

    const std::vector<LocalTriangle>& triangles(u64 asset, u32 lodmask) {
        const auto [it, fresh] = models_.try_emplace({asset, lodmask});
        if (!fresh) return it->second;
        const auto found = by_name_.find(asset);
        if (found == by_name_.end()) {
            it->second = stock(asset, lodmask, {});
        } else if (const auto* mesh = std::get_if<model::MeshBody>(&found->second->body)) {
            it->second = imported(*mesh);
        } else if (const auto* edit = std::get_if<model::ModelEditBody>(&found->second->body)) {
            if (edit->kept.empty() && edit->cuts.empty() && edit->lod_bands.empty())
                it->second = stock(static_cast<u64>(edit->base), lodmask, edit->materials);
        }
        return it->second;
    }

private:
    using Replaced = std::vector<std::pair<Symbol64, Symbol64>>;

    Surface document_surface(const model::Resource& r) {
        if (const auto* body = std::get_if<model::MaterialBody>(&r.body)) return surface_of(body->blendmode, body->mattype, body->flags);
        if (const auto* edit = std::get_if<model::MaterialEditBody>(&r.body)) return stock_surface(static_cast<u64>(edit->base));
        return {};
    }

    Surface stock_surface(u64 name) {
        if (const auto it = surfaces_.find(name); it != surfaces_.end()) return it->second;
        Surface                out;
        std::vector<u8>        bytes;
        codecs::MaterialReader reader;
        std::string            error;
        if (files_ != nullptr && (*files_)(static_cast<u64>(rad_hash("CGMaterialResourceWin10")), name, bytes) && reader.decode(bytes, error)) {
            const codecs::MaterialResource& m = reader.resource();
            out = surface_of(m.blend_mode, m.material_type, m.flags);
        }
        surfaces_.emplace(name, out);
        return out;
    }

    Surface surface_named(u64 name) {
        const auto it = by_name_.find(name);
        return it != by_name_.end() ? document_surface(*it->second) : stock_surface(name);
    }

    std::vector<LocalTriangle> imported(const model::MeshBody& mesh) {
        std::vector<LocalTriangle> out;
        if (!mesh.lod_tiers.empty() || mesh.normals.size() != mesh.positions.size()) return out;
        for (const model::MeshSubmesh& part : mesh.submeshes) {
            const auto material = by_id_.find(static_cast<u64>(part.material));
            if (material == by_id_.end()) continue;
            const Surface surface = document_surface(*material->second);
            if (!surface.opaque || u64{part.first_index} + part.index_count > mesh.indices.size()) continue;
            for (u32 i = 0; i + 2 < part.index_count; i += 3) {
                const u32* c = &mesh.indices[part.first_index + i];
                if (std::max({c[0], c[1], c[2]}) >= mesh.positions.size()) continue;
                const auto t = triangle_of({of(mesh.positions[c[0]]), of(mesh.positions[c[1]]), of(mesh.positions[c[2]])},
                                           {of(mesh.normals[c[0]]), of(mesh.normals[c[1]]), of(mesh.normals[c[2]])}, surface.two_sided);
                if (t) out.push_back(*t);
            }
        }
        return out;
    }

    std::vector<LocalTriangle> row_triangles(const codecs::MeshResourceReader& reader, u32 row, const Replaced& replaced) {
        std::vector<LocalTriangle>  out;
        const codecs::MeshResource& model = reader.resource();
        const codecs::MeshRow&      mesh = model.meshes[row];
        bool                        two_sided = true;
        for (u32 d = mesh.draw_first; d < mesh.draw_first + mesh.draw_count; ++d) {
            if (d >= model.draws.size() || model.draws[d].material_index >= model.material_names.size()) return out;
            u64 material = model.material_names[model.draws[d].material_index];
            const auto swap = std::ranges::find(replaced, static_cast<Symbol64>(material), &std::pair<Symbol64, Symbol64>::first);
            if (swap != replaced.end()) material = static_cast<u64>(swap->second);
            const Surface surface = surface_named(material);
            if (!surface.opaque) return out;
            two_sided &= surface.two_sided;
        }
        const std::vector<float> p = reader.positions(row), n = reader.normals(row);
        const std::vector<u32>   indices = reader.indices(row);
        if (mesh.draw_count == 0 || n.size() != p.size()) return out;
        for (std::size_t i = 0; i + 2 < indices.size(); i += 3) {
            std::array<D3, 3> corner{}, normal{};
            bool              inside = true;
            for (std::size_t k = 0; k < 3 && inside; ++k) {
                const std::size_t at = std::size_t{indices[i + k]} * 3;
                inside = at + 2 < p.size();
                if (!inside) break;
                corner[k] = {p[at], p[at + 1], p[at + 2]};
                normal[k] = {n[at], n[at + 1], n[at + 2]};
            }
            if (!inside) continue;
            if (const auto t = triangle_of(corner, normal, two_sided)) out.push_back(*t);
        }
        return out;
    }

    std::vector<LocalTriangle> stock(u64 asset, u32 lodmask, const Replaced& replaced) {
        std::vector<u8>            header, gpu;
        codecs::MeshResourceReader reader;
        std::string                error;
        if (files_ == nullptr || !(*files_)(static_cast<u64>(rad_hash("CGInstancedModelResourceWin10")), asset, header)
            || !(*files_)(kModelGpuBucket, asset, gpu) || !reader.decode(header, gpu, error)) {
            return {};
        }
        std::vector<std::vector<LocalTriangle>> levels;
        f32                                     drawn_to = 0;
        const std::vector<codecs::MeshLodTier>& tiers = reader.resource().lod_tiers;
        for (std::size_t i = 0; i < tiers.size(); ++i) {
            const codecs::MeshLodTier& tier = tiers[i];
            if (tier.row_span == 0) continue;
            if (tier.near0 > drawn_to || i >= 16 || (lodmask >> i & 1u) == 0) return {};
            drawn_to = std::max(drawn_to, tier.far0);
            std::vector<LocalTriangle>& level = levels.emplace_back();
            for (u32 row = tier.first_row; row < tier.first_row + tier.row_span; ++row) {
                if (row >= reader.resource().meshes.size()) return {};
                std::ranges::move(row_triangles(reader, row, replaced), std::back_inserter(level));
            }
        }
        if (levels.empty() || drawn_to < kNeverEnds) return {};
        std::vector<LocalTriangle> out = std::move(levels.front());
        std::erase_if(out, [&](const LocalTriangle& t) {
            return std::any_of(levels.begin() + 1, levels.end(), [&](const std::vector<LocalTriangle>& level) { return !covered_by(t, level); });
        });
        return out;
    }

    const StockFileFetch*                                     files_;
    std::unordered_map<u64, const model::Resource*>           by_name_, by_id_;
    std::unordered_map<u64, Surface>                          surfaces_;
    std::map<std::pair<u64, u32>, std::vector<LocalTriangle>> models_;   // by asset and detail mask
};

struct StaticModelFields {
    CsNameHash             system = codecs::static_instance_system();
    std::optional<FieldId> asset = codecs::record_field_id(system, "asset");
    std::optional<FieldId> transform = codecs::record_field_id(system, "transformname");
    std::optional<FieldId> lodmask = codecs::record_field_id(system, "lodmask");
    std::optional<FieldId> distance_scale = codecs::record_field_id(system, "loddistancescale");
    std::optional<FieldId> far_parent = codecs::record_field_id(system, "hlodparent.actor");
};

template <class T>
std::optional<T> field(const model::ComponentInstance& c, const std::optional<FieldId>& id) {
    if (!id) return std::nullopt;
    for (const auto& [name, value] : c.fields)
        if (name == *id)
            if (const T* v = std::get_if<T>(&value.v)) return *v;
    return std::nullopt;
}

bool unset(std::optional<Symbol64> s) { return s && static_cast<u64>(*s) == kUnsetSymbol; }

// The component types that neither move, hide nor animate their object, with their flags field.
const std::unordered_map<u64, std::optional<FieldId>>& harmless_types() {
    static const std::unordered_map<u64, std::optional<FieldId>> types = [] {
        std::unordered_map<u64, std::optional<FieldId>> out;
        for (const std::string_view type : {"CTransformCRWin10", "CFrustumCullCRWin10", "COcclusionCullCRWin10", "CBoundingSphereCRWin10",
                                            "CLevelAABBCRWin10", "CStaticInstanceModelCRWin10", "CR15CollisionCRWin10",
                                            "COccluderMeshCRWin10", "CTextureStreamingCRWin10"}) {
            const CsNameHash system = codecs::system_of_type(type);
            if (static_cast<u64>(system) != 0) out.emplace(static_cast<u64>(system), codecs::record_field_id(system, "component_flags"));
        }
        return out;
    }();
    return types;
}

// The actor table's state bits are only known to be harmless in the setting the game's static props have.
bool plain_state(const model::ComponentInstance& extras) {
    using codecs::ActorExtra;
    constexpr std::array<std::pair<ActorExtra, u32>, 5> kStaticProp{
        {{ActorExtra::Bit0, 0}, {ActorExtra::Bit1, 0}, {ActorExtra::Bit2, 0}, {ActorExtra::Bit3, 1}, {ActorExtra::Bit4, 1}}};
    return std::ranges::all_of(kStaticProp, [&](const auto& bit) {
        return field<u32>(extras, codecs::actor_extra_field(bit.first)).value_or(bit.second) == bit.second;
    });
}

// The name of the transform the object stands at for good; nothing when it could move. No transform counts as unset.
std::optional<u64> still_transform(const model::Actor& actor) {
    const model::ComponentInstance* own = vis_only_transform(actor);
    if (own != nullptr) return codecs::transform_stands_still(own->fields) ? std::optional(static_cast<u64>(own->instance_name)) : std::nullopt;
    const bool none = std::ranges::none_of(actor.components, [](const auto& c) { return c.system == codecs::system_of_type("CTransformCRWin10"); });
    return none ? std::optional(kUnsetSymbol) : std::nullopt;
}

// A parent holds world placements, so it changes nothing unless it can move.
bool parents_stand_still(const model::Document& doc, const model::Actor& actor, const ScriptReach& scripts) {
    std::optional<ActorId> above = actor.parent;
    for (std::size_t hops = 0; above; ++hops) {
        const model::Actor* parent = model::find_actor(doc, *above);
        if (parent == nullptr || hops > doc.actors.size() || !parent->visible || vis_dynamic_actor(*parent) || !still_transform(*parent)
            || scripts.reaches(static_cast<u64>(parent->nodeid))) {
            return false;
        }
        for (const model::ComponentInstance& c : parent->components)
            if (c.system == codecs::actor_extras_system() ? !plain_state(c) : !harmless_types().contains(static_cast<u64>(c.system))) return false;
        above = parent->parent;
    }
    return true;
}

// Placed for good and drawn from the start.
bool is_still(const model::Document& doc, const model::Actor& actor, const StaticModelFields& model, const ScriptReach& scripts) {
    if (!actor.visible || vis_dynamic_actor(actor) || scripts.reaches(static_cast<u64>(actor.nodeid)) || !parents_stand_still(doc, actor, scripts)) return false;
    const std::optional<u64> own = still_transform(actor);
    if (!own) return false;
    bool draws = false;
    for (const model::ComponentInstance& c : actor.components) {
        if (c.system == codecs::actor_extras_system()) {
            if (!plain_state(c)) return false;
            continue;
        }
        const auto type = harmless_types().find(static_cast<u64>(c.system));
        if (type == harmless_types().end()) return false;
        if (field<u32>(c, type->second).value_or(0) & kStartsDisabled) return false;
        if (c.system != model.system) continue;
        draws = true;
        const auto follows = field<Symbol64>(c, model.transform);
        if (!follows || !codecs::model_follows_object(static_cast<u64>(*follows), static_cast<u64>(actor.nodeid), *own)) return false;
        if (!unset(field<Symbol64>(c, model.far_parent))) return false;
    }
    return draws;
}

OraclePoint placed(const Trs& t, D3 p) {
    const D3 v{p.x * t.scale.x, p.y * t.scale.y, p.z * t.scale.z}, u{t.rot.x, t.rot.y, t.rot.z};
    const D3 half = cross(u, v), twice{2 * half.x, 2 * half.y, 2 * half.z}, turned = cross(u, twice);
    return {t.pos.x + v.x + t.rot.w * twice.x + turned.x, t.pos.y + v.y + t.rot.w * twice.y + turned.y,
            t.pos.z + v.z + t.rot.w * twice.z + turned.z};
}

}  // namespace

VisScenery vis_scenery(const model::Document& doc, const StockFileFetch* files, const ScriptReach* scripts, VisWallSource walls) {
    VisScenery out;
    if (scripts == nullptr) {
        out.why_none = "The map's scripts were not read.";
        return out;
    }
    if (!scripts->any_actor.empty()) {
        out.why_none = scripts->any_actor;
        return out;
    }
    const std::optional<std::unordered_map<u64, Trs>> imported = codecs::import_pose_map(doc);
    const StaticModelFields                           fields;
    WallModels                                        models(doc, files);
    for (const model::Actor& actor : doc.actors) {
        if (!is_still(doc, actor, fields, *scripts)) continue;
        out.still.insert(static_cast<u64>(actor.nodeid));
        if (walls == VisWallSource::None) continue;
        const Trs& t = actor.transform;
        const bool mirrored = !(t.scale.x > 0 && t.scale.y > 0 && t.scale.z > 0);
        const bool stock = imported && imported->contains(static_cast<u64>(actor.nodeid));
        if (mirrored || (stock && walls == VisWallSource::UsersObjects)) continue;
        const std::size_t before = out.walls.size();
        for (const model::ComponentInstance& c : actor.components) {
            if (c.system != fields.system || field<f32>(c, fields.distance_scale) != 1.f) continue;
            const auto asset = field<Symbol64>(c, fields.asset);
            const auto lodmask = field<u32>(c, fields.lodmask);
            if (!asset || !lodmask) continue;
            for (const LocalTriangle& w : models.triangles(static_cast<u64>(*asset), *lodmask))
                out.walls.push_back({placed(t, w.p[0]), placed(t, w.p[1]), placed(t, w.p[2]), w.two_sided, true});
        }
        out.wall_objects += out.walls.size() != before;
    }
    return out;
}

}  // namespace echo
