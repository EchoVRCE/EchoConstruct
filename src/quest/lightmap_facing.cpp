// Which way the surface at each texel of a PC light map faces (LightMapFacing), read from the meshes that show it.
#include "emit_detail.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/lightmap_resource.hpp>
#include <echo/codecs/mesh_resource.hpp>
#include <echo/codecs/meshlist_resource.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/codecs/texture_resource.hpp>

#include "joined_model.hpp"

namespace echo::quest::emit {

namespace {

struct TextureSize {
    u32 width{}, height{}, slices{};
};

std::optional<TextureSize> size_of(std::span<const u8> pc_header) {
    constexpr std::size_t kWidthAt = 196, kHeightAt = 200, kSlicesAt = 208;
    if (pc_header.size() < codecs::TextureResource::kPayloadStart) return std::nullopt;
    TextureSize s;
    std::memcpy(&s.width, pc_header.data() + kWidthAt, 4);
    std::memcpy(&s.height, pc_header.data() + kHeightAt, 4);
    std::memcpy(&s.slices, pc_header.data() + kSlicesAt, 4);
    return s;
}

struct UvVertex {
    double x{}, y{};   // in texels
    Vec3   normal{};
};

double turn(const UvVertex& a, const UvVertex& b, double x, double y) { return (b.x - a.x) * (y - a.y) - (b.y - a.y) * (x - a.x); }

// One light map being filled: `faces` holds its sets one after another.
struct Canvas {
    LightMapFacing* map{};
    u32             sets{};

    void put(std::size_t first, u32 x, u32 y, const std::array<double, 3>& n) const {
        std::array<std::int8_t, 3>& to = map->faces[first + std::size_t{y} * map->width + x];
        const double length = std::hypot(n[0], n[1], n[2]);
        if (to != std::array<std::int8_t, 3>{} || !(length > 1e-6)) return;
        for (std::size_t i = 0; i < 3; ++i) to[i] = static_cast<std::int8_t>(std::lround(n[i] / length * 127));
    }

    void triangle(u32 set, const std::array<UvVertex, 3>& v) const {
        if (set >= sets) return;
        const std::size_t first = std::size_t{set} * map->width * map->height;
        const double      area = turn(v[0], v[1], v[2].x, v[2].y);
        const auto normal_at = [&](double a, double b, double c) {
            return std::array<double, 3>{a * v[0].normal.x + b * v[1].normal.x + c * v[2].normal.x, a * v[0].normal.y + b * v[1].normal.y + c * v[2].normal.y,
                                         a * v[0].normal.z + b * v[1].normal.z + c * v[2].normal.z};
        };
        const auto texel = [](double at, u32 size) { return static_cast<u32>(std::clamp(at, 0.0, double(size - 1))); };
        const auto [left, right] = std::minmax({v[0].x, v[1].x, v[2].x});
        const auto [top, bottom] = std::minmax({v[0].y, v[1].y, v[2].y});
        bool drawn = false;
        if (area != 0)
            for (u32 y = texel(top, map->height); y <= texel(bottom, map->height); ++y)
                for (u32 x = texel(left, map->width); x <= texel(right, map->width); ++x) {
                    const double a = turn(v[1], v[2], x + 0.5, y + 0.5) / area, b = turn(v[2], v[0], x + 0.5, y + 0.5) / area, c = 1 - a - b;
                    if (a < 0 || b < 0 || c < 0) continue;
                    put(first, x, y, normal_at(a, b, c));
                    drawn = true;
                }
        if (!drawn)   // thinner than a texel
            put(first, texel((v[0].x + v[1].x + v[2].x) / 3, map->width), texel((v[0].y + v[1].y + v[2].y) / 3, map->height), normal_at(1, 1, 1));
    }

    // Texels no surface covers take the nearest one's, since filtering reads across a surface's edge.
    void spread() const {
        const std::array<std::int8_t, 3> none{};
        std::vector<u32> front, next;
        for (u32 set = 0; set < sets; ++set) {
            const std::span<std::array<std::int8_t, 3>> faces = std::span(map->faces).subspan(std::size_t{set} * map->width * map->height, std::size_t{map->width} * map->height);
            front.clear();
            for (u32 i = 0; i < faces.size(); ++i)
                if (faces[i] != none) front.push_back(i);
            while (!front.empty()) {
                next.clear();
                for (const u32 i : front) {
                    const u32 x = i % map->width, y = i / map->width;
                    const auto reach = [&](bool inside, u32 to) {
                        if (!inside || faces[to] != none) return;
                        faces[to] = faces[i];
                        next.push_back(to);
                    };
                    reach(x > 0, i - 1);
                    reach(x + 1 < map->width, i + 1);
                    reach(y > 0, i - map->width);
                    reach(y + 1 < map->height, i + map->width);
                }
                front.swap(next);
            }
        }
    }
};

template <typename Uv, typename Normal>
void draw_mesh(const Canvas& canvas, u32 set, std::span<const u32> indices, std::size_t vertices, const Uv& uv, const Normal& normal) {
    for (std::size_t i = 0; i + 2 < indices.size(); i += 3) {
        std::array<UvVertex, 3> v;
        bool inside = true;
        for (std::size_t k = 0; k < 3 && inside; ++k) {
            const u32 at = indices[i + k];
            inside = at < vertices;
            if (!inside) break;
            const std::array<float, 2> place = uv(at);
            v[k] = {double(place[0]) * canvas.map->width, double(place[1]) * canvas.map->height, normal(at)};
        }
        if (inside) canvas.triangle(set, v);
    }
}

// Turns a normal with its object: the inverse transpose of the placement, not yet of unit length.
struct Turn {
    std::array<double, 9> m{1, 0, 0, 0, 1, 0, 0, 0, 1};

    Vec3 operator()(const float* n) const {
        const auto row = [&](std::size_t r) { return static_cast<f32>(m[r * 3] * n[0] + m[r * 3 + 1] * n[1] + m[r * 3 + 2] * n[2]); };
        return {row(0), row(1), row(2)};
    }
};

Turn turn_of(const Quat& rotation, const Vec3& scale) {
    const auto over = [](f32 s) { return s != 0 ? 1.0f / s : 0.0f; };
    return Turn{affine_of(rotation, {}, {over(scale.x), over(scale.y), over(scale.z)}).linear};
}

class Reader {
public:
    Reader(std::span<const Unit> units, const RowSource& pc) : pc_(pc) {
        for (const Unit& u : units)
            for (const EmitRow& r : u.rows)
                if (!r.bytes.empty()) rows_.emplace(AssetKey{r.type, r.name}, r.bytes);
    }

    std::unordered_map<u64, LightMapFacing> read() {
        std::unordered_map<u64, LightMapFacing> out;
        const u64 table_type = win10_type("CGLightMapResource");
        std::vector<u64> levels;
        for (const auto& [key, bytes] : rows_)
            if (key.first == table_type) levels.push_back(key.second);
        std::ranges::sort(levels);
        for (const u64 level : levels) {
            const Result<codecs::LightMapResource> table = codecs::read_light_map_resource(rows_.at({table_type, level}));
            if (!table.ok()) continue;
            std::vector<Canvas> pages;
            for (const auto& page : table.value().pages) pages.push_back(canvas(page[0], page[1], out));
            if (std::ranges::none_of(pages, [](const Canvas& c) { return c.map != nullptr; })) continue;
            draw_props(level, pages);
            draw_scene(level, pages);
            for (const Canvas& c : pages)
                if (c.map != nullptr) c.spread();
        }
        return out;
    }

private:
    // The map's own row, else the game's; empty when neither has it.
    std::vector<u8> row(u64 type, u64 name) const {
        if (const auto at = rows_.find({type, name}); at != rows_.end()) return {at->second.begin(), at->second.end()};
        if (!pc_.has(type, name)) return {};
        Result<std::vector<u8>> stock = pc_.read(type, name);
        return stock.ok() ? std::move(stock.value()) : std::vector<u8>{};
    }

    // Empty unless the map brings this light map in the form that needs the facing.
    Canvas canvas(u64 light, u64 occlusion, std::unordered_map<u64, LightMapFacing>& out) {
        const u64  type = win10_type("cgtextureresource");
        const auto light_row = rows_.find({type, light}), occlusion_row = rows_.find({type, occlusion});
        if (light_row == rows_.end() || occlusion_row == rows_.end()) return {};
        const std::optional<TextureSize> size = size_of(light_row->second), sets = size_of(occlusion_row->second);
        if (!size || !sets || sets->slices == 0 || size->slices != sets->slices * kLobeSlices || size->width == 0 || size->height == 0) return {};
        LightMapFacing& map = out[light];
        map.width = size->width;
        map.height = size->height;
        map.faces.resize(std::size_t{size->width} * size->height * sets->slices);
        return {&map, sets->slices};
    }

    void draw_props(u64 level, std::span<const Canvas> pages) {
        const Result<codecs::StaticInstanceResource> statics = codecs::decode_static_instance_resource(row(win10_type("CGStaticInstanceResource"), level));
        if (!statics.ok()) return;
        std::unordered_map<u64, u64> page_of;
        for (const codecs::StaticInstanceAsset& a : statics.value().assets) page_of.emplace(a.model, a.lightmap_page);

        struct Prop {
            u64  model{}, actor{};
            u32  set{};
            Turn turn;
        };
        std::vector<Prop> props;
        std::unordered_map<u64, u32> set_of;
        for (const codecs::StaticInstance& i : statics.value().instances) set_of.emplace(i.actor, i.word8);
        for (const auto& [actor, model] : records<Symbol64>("CStaticInstanceModelCR", level, "asset")) {
            const auto set = set_of.find(actor);
            const auto page = page_of.find(static_cast<u64>(model));
            if (set == set_of.end() || page == page_of.end() || page->second >= pages.size() || pages[page->second].map == nullptr) continue;
            props.push_back({static_cast<u64>(model), actor, set->second, {}});
        }
        if (props.empty()) return;
        std::unordered_map<u64, Vec3> scales;
        for (const auto& [actor, scale] : records<Vec3>("CTransformCR", level, "init_scale")) scales.emplace(actor, scale);
        std::unordered_map<u64, Turn> turns;
        for (const auto& [actor, rotation] : records<Quat>("CTransformCR", level, "init_rotation"))
            if (const auto scale = scales.find(actor); scale != scales.end()) turns.emplace(actor, turn_of(rotation, scale->second));
        for (Prop& p : props)
            if (const auto at = turns.find(p.actor); at != turns.end()) p.turn = at->second;
        std::ranges::sort(props, {}, [](const Prop& p) { return std::make_pair(p.model, p.actor); });

        const std::vector<u8> pool = row(static_cast<u64>(codecs::lightmap_uv_emitter().type), level);
        const u64 model_type = win10_type("CGInstancedModelResource"), gpu_type = static_cast<u64>(rad_hash("CGInstancedModelResourceWin10gpu"));
        for (std::size_t i = 0; i < props.size();) {
            const u64         model = props[i].model;
            const std::size_t first = i;
            while (i < props.size() && props[i].model == model) ++i;
            const std::vector<u8>      header = row(model_type, model), gpu = row(gpu_type, model);
            codecs::MeshResourceReader mesh;
            std::string                error;
            if (!mesh.decode(header, gpu, error)) continue;
            for (u32 m = 0; m < mesh.resource().meshes.size(); ++m) {   // the nearest detail comes first, and keeps its texels
                const std::vector<float> normals = mesh.normals(m);
                const std::vector<u32>   indices = mesh.indices(m);
                for (std::size_t p = first; p < i; ++p) {
                    const codecs::StaticInstanceMesh* span = codecs::find_lightmap_mesh(statics.value(), codecs::lightmap_mesh_key(props[p].actor, m));
                    if (span == nullptr || normals.size() != std::size_t{span->lightmap_vertex_count} * 3) continue;
                    if ((std::size_t{span->first_lightmap_vertex} + span->lightmap_vertex_count) * codecs::kLightmapUvBytes > pool.size()) continue;
                    const auto uv = [&](u32 v) {
                        std::uint16_t at[2];
                        std::memcpy(at, pool.data() + (std::size_t{span->first_lightmap_vertex} + v) * codecs::kLightmapUvBytes, sizeof at);
                        return std::array<float, 2>{at[0] / 65535.f, at[1] / 65535.f};
                    };
                    draw_mesh(pages[page_of.at(model)], props[p].set, indices, span->lightmap_vertex_count, uv,
                              [&](u32 v) { return props[p].turn(&normals[std::size_t{v} * 3]); });
                }
            }
        }
    }

    // The level's own mesh list stands in the world as it is, its place in the light map in its fifth texture coordinate.
    void draw_scene(u64 level, std::span<const Canvas> pages) {
        constexpr u8 kLightUv = 4;
        const std::vector<u8>  header = row(win10_type("CGMeshListResource"), level), gpu = row(static_cast<u64>(rad_hash("CGMeshListResourceWin10gpu")), level);
        codecs::MeshListReader list;
        std::string            error;
        if (header.empty() || !list.decode(header, gpu, error)) return;
        for (u32 m = 0; m < list.resource().meshes.size(); ++m) {
            const codecs::MeshListRow& r = list.resource().meshes[m];
            if (r.lightmap_page >= pages.size() || pages[r.lightmap_page].map == nullptr) continue;
            const std::vector<float> uvs = list.texcoords(m, kLightUv), normals = list.normals(m);
            if (uvs.size() / 2 != normals.size() / 3) continue;
            const Turn as_it_is;
            draw_mesh(pages[r.lightmap_page], r.lightmap_set, list.indices(m), uvs.size() / 2,
                      [&](u32 v) { return std::array<float, 2>{uvs[std::size_t{v} * 2], uvs[std::size_t{v} * 2 + 1]}; }, [&](u32 v) { return as_it_is(&normals[std::size_t{v} * 3]); });
        }
    }

    // One field of every record of a component table, by its owner.
    template <typename T>
    std::vector<std::pair<u64, T>> records(std::string_view type, u64 level, std::string_view field) {
        std::vector<std::pair<u64, T>> out;
        const u64                hash = win10_type(type);
        const codecs::CrEmitter* emitter = codecs::cr_emitter_for_type(static_cast<ResourceTypeHash>(hash));
        const std::optional<FieldId> id = emitter ? codecs::record_field_id(emitter->system, field) : std::nullopt;
        if (!id) return out;
        const Result<codecs::CrTable> table = codecs::decode_cr_table(*emitter, row(hash, level));
        if (!table.ok()) return out;
        for (const codecs::ComponentRecord& r : table.value().records)
            for (const auto& [name, value] : r.fields)
                if (const T* v = name == *id ? std::get_if<T>(&value.v) : nullptr) out.emplace_back(static_cast<u64>(r.owner), *v);
        return out;
    }

    const RowSource&                                                pc_;
    std::unordered_map<AssetKey, std::span<const u8>, AssetKeyHash> rows_;
};

}  // namespace

std::unordered_map<u64, LightMapFacing> light_map_facing(std::span<const Unit> units, const RowSource& pc) { return Reader(units, pc).read(); }

}  // namespace echo::quest::emit
