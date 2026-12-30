// The Quest static merge on synthetic levels, and on a stock level when an extract is given:
//   static_merge_tests [--extract <dir> --level <name> [--out <dir>]]
#include <echo/assembler/package.hpp>
#include <echo/codecs/bc_decode.hpp>
#include <echo/codecs/bvh_resource.hpp>
#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/irradiance_volumes.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/codecs/visibility_resource.hpp>
#include <echo/quest/budget.hpp>
#include <echo/quest/static_merge.hpp>

#include "../src/quest/coarse_normals.hpp"
#include "../src/quest/joined_model.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>

using namespace echo;
using quest::AssetKey;
namespace fs = std::filesystem;

namespace {

int g_fail = 0;

void check(bool ok, const std::string& what) {
    g_fail += !ok;
    std::printf("  %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
}

u64 hash_of(std::string_view name) { return static_cast<u64>(rad_hash(name)); }

u64 name_hash(const std::string& stem) { return stem.starts_with("0x") ? std::stoull(stem, nullptr, 16) : hash_of(stem); }

std::vector<u8> read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    std::vector<u8> bytes(in ? static_cast<std::size_t>(in.tellg()) : 0);
    in.seekg(0);
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return bytes;
}

Package seal(BuilderState& builder) {
    Result<Package> sealed = seal_package(builder);
    if (!sealed.ok()) {
        std::printf("FAIL sealing: %s\n", sealed.diagnostics()[0].message.c_str());
        std::exit(1);
    }
    return std::move(sealed.value());
}

// One level of a stock extract: its own rows as a package, every other row by key.
struct StockLevel {
    std::unordered_map<AssetKey, fs::path, quest::AssetKeyHash> files;
    std::optional<Package> package;
    std::vector<AssetKey>  load_list;
    u64                    level{};

    StockLevel(const fs::path& root, const std::string& name) : level(hash_of(name)) {
        BuilderState builder;
        for (const fs::directory_entry& type : fs::directory_iterator(root)) {
            const u64 type_hash = name_hash(type.path().filename().string());
            for (const fs::directory_entry& file : fs::directory_iterator(type.path())) {
                const AssetKey key{type_hash, name_hash(file.path().stem().string())};
                files.emplace(key, file.path());
                if (key.second != level || type.path().filename() == "carchiveresourceWin10") continue;
                builder.artifacts.push_back({static_cast<ResourceTypeHash>(key.first), static_cast<ResourceNameHash>(key.second), SpecId{}, read_file(file.path())});
            }
        }
        package = seal(builder);
        load_list = quest::read_load_list(root / "carchiveresourceWin10" / (name + ".bin"), platform::Platform::Win10).value();
    }

    std::optional<std::vector<u8>> read(AssetKey key) const {
        const auto it = files.find(key);
        if (it == files.end()) return std::nullopt;
        return read_file(it->second);
    }
};

using Rows = std::map<AssetKey, std::span<const u8>>;
Rows rows_of(const Package& p) {
    Rows        out;
    std::size_t at = 0;
    for (const Package::IndexEntry& e : p.index()) {
        out.emplace(AssetKey{static_cast<u64>(e.type), static_cast<u64>(e.name)}, p.bytes().subspan(at, e.bytes));
        at += e.bytes;
    }
    return out;
}

const u64 kModel = hash_of("CGInstancedModelResourceWin10"), kModelGpu = 0xE7A8AB5CEAEF49CBull;
const u64 kProps = hash_of("CStaticInstanceModelCRWin10"), kTransforms = hash_of("CTransformCRWin10"), kBoxes = hash_of("CLevelAABBCRWin10");
const u64 kStatics = static_cast<u64>(codecs::static_instance_emitter().type), kLightUv = static_cast<u64>(codecs::lightmap_uv_emitter().type);
const u64 kVisibility = static_cast<u64>(codecs::visibility_emitter().type);

// Rows the merge must hand on byte for byte: collision, physics and every other table.
std::size_t rows_changed(const Rows& before, const Rows& after) {
    const std::set<u64> may_change{kModel, kModelGpu, kProps, kStatics, kLightUv, kVisibility};
    std::size_t         changed = 0;
    for (const auto& [key, bytes] : before)
        if (!may_change.contains(key.first)) changed += !after.contains(key) || !std::ranges::equal(bytes, after.at(key));
    return changed;
}

template <typename T>
T field_of(const codecs::CrEmitter& e, const codecs::ComponentRecord& row, const char* name) {
    const FieldId id = codecs::record_field_id(e.system, name).value();
    for (const auto& [key, value] : row.fields)
        if (key == id) return std::get<T>(value.v);
    return {};
}

// A vertex as the player sees it, whichever model holds it.
struct Vertex {
    u64                  material{};
    u32                  light{};   // its baked light coordinate
    std::array<float, 3> at{}, normal{};
};

std::array<float, 3> world_normal(const quest::Affine& back, const float* n) {
    std::array<double, 3> out{};
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) out[r] += back.linear[c * 3 + r] * n[c];
    const double length = std::max(1e-9, std::sqrt(out[0] * out[0] + out[1] * out[1] + out[2] * out[2]));
    return {static_cast<float>(out[0] / length), static_cast<float>(out[1] / length), static_cast<float>(out[2] / length)};
}
float apart(const std::array<float, 3>& a, const std::array<float, 3>& b) { return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]); }
using Reader = std::function<std::optional<std::vector<u8>>(AssetKey)>;

std::map<u64, std::vector<Vertex>> drawn_by(const Rows& rows, u64 level, const Reader& read) {
    const auto records = [&](u64 type) { return codecs::decode_cr_table(*codecs::cr_emitter_for_type(static_cast<ResourceTypeHash>(type)), rows.at({type, level})).value().records; };
    const codecs::StaticInstanceResource statics = codecs::decode_static_instance_resource(rows.at({kStatics, level})).value();
    const std::span<const u8>            pool = rows.contains({kLightUv, level}) ? rows.at({kLightUv, level}) : std::span<const u8>{};
    const codecs::CrEmitter&             transform = *codecs::cr_emitter_for_type(static_cast<ResourceTypeHash>(kTransforms));
    const codecs::CrEmitter&             prop = *codecs::cr_emitter_for_type(static_cast<ResourceTypeHash>(kProps));
    std::map<u64, quest::Affine>         world;
    for (const codecs::ComponentRecord& r : records(kTransforms))
        world[static_cast<u64>(r.owner)] = quest::affine_of(field_of<Quat>(transform, r, "init_rotation"), field_of<Vec3>(transform, r, "init_position"), field_of<Vec3>(transform, r, "init_scale"));
    std::map<u64, std::vector<Vertex>>                         out;
    std::map<u64, std::pair<std::vector<u8>, std::vector<u8>>> models;
    for (const codecs::ComponentRecord& r : records(kProps)) {
        const u64  actor = static_cast<u64>(r.owner), name = static_cast<u64>(field_of<Symbol64>(prop, r, "asset"));
        const auto fetch = [&](u64 type) {
            const auto it = rows.find({type, name});
            return it != rows.end() ? std::vector<u8>(it->second.begin(), it->second.end()) : read({type, name}).value();
        };
        if (!models.contains(name)) models[name] = {fetch(kModel), fetch(kModelGpu)};
        codecs::MeshResourceReader model;
        std::string                error;
        if (!model.decode(models[name].first, models[name].second, error)) std::printf("  a model does not read: %s\n", error.c_str());
        const codecs::MeshResource& res = model.resource();
        for (u32 m = 0; m < res.meshes.size(); ++m) {
            const codecs::StaticInstanceMesh* span = codecs::find_lightmap_mesh(statics, codecs::lightmap_mesh_key(actor, m));
            const std::vector<float>          xyz = model.positions(m), normals = model.normals(m);
            const quest::Affine               back = quest::inverse(world.at(actor));
            for (u32 d = res.meshes[m].draw_first; d < res.meshes[m].draw_first + res.meshes[m].draw_count; ++d) {
                for (u32 v = res.draws[d].first_vertex; v < res.draws[d].first_vertex + res.draws[d].vertex_count; ++v) {
                    const auto at = world.at(actor).point({xyz[v * 3], xyz[v * 3 + 1], xyz[v * 3 + 2]});
                    Vertex     vertex{res.material_names[res.draws[d].material_index], 0, {static_cast<float>(at[0]), static_cast<float>(at[1]), static_cast<float>(at[2])}};
                    if (!normals.empty()) vertex.normal = world_normal(back, &normals[v * 3]);
                    if (span != nullptr) std::memcpy(&vertex.light, pool.data() + (std::size_t{span->first_lightmap_vertex} + v) * 4, 4);
                    out[actor].push_back(vertex);
                }
            }
        }
    }
    return out;
}

// How far, in metres, any merged vertex lies from the vertex it was: one of a member, with the same material, light and
// normal (to about half a degree). With `turned`, a vertex may have a new normal, and it counts them.
float farthest_move(const Rows& before, const Rows& after, u64 level, const quest::MergeReport& report, const Reader& read, std::size_t* turned = nullptr) {
    const auto was = drawn_by(before, level, read), now = drawn_by(after, level, read);
    using Bin = std::tuple<u64, u32, i64, i64, i64>;   // 1 cm boxes
    const auto bin = [](const Vertex& v, int x, int y, int z) {
        return Bin{v.material, v.light, std::llround(v.at[0] * 100) + x, std::llround(v.at[1] * 100) + y, std::llround(v.at[2] * 100) + z};
    };
    float farthest = 0;
    for (const quest::MergedGroup& g : report.groups) {
        std::map<Bin, std::vector<const Vertex*>> held;
        for (const u64 member : g.members)
            for (const Vertex& v : was.at(member)) held[bin(v, 0, 0, 0)].push_back(&v);
        for (const Vertex& v : now.at(g.host)) {
            float nearest = 1e9f, nearest_turned = 1e9f;
            for (int k = 0; k < 27; ++k)
                if (const auto it = held.find(bin(v, k % 3 - 1, k / 3 % 3 - 1, k / 9 - 1)); it != held.end())
                    for (const Vertex* p : it->second) {
                        float& closest = apart(p->normal, v.normal) < 0.01f ? nearest : nearest_turned;
                        closest = std::min(closest, apart(p->at, v.at));
                    }
            if (turned != nullptr && nearest > 0.001f) {
                ++*turned;
                nearest = nearest_turned;
            }
            farthest = std::max(farthest, nearest);
        }
    }
    return farthest;
}

template <class T>
T take(Result<T> made, const char* what) {
    if (made.has_value()) return std::move(made).value();
    std::printf("  FAIL %s does not build: %s\n", what, made.diagnostics().empty() ? "" : made.diagnostics().front().message.c_str());
    std::exit(1);
}

struct Placed {
    std::string name;
    Vec3        at, scale{1, 1, 1};
    Quat        turn{0, 0, 0, 1};
    std::string follows{};   // an import: the transform it names, and a box of its own
    std::string group{};     // the parent it hangs under, which has no rows of its own
    bool        hidden{};    // placed switched off
    std::string part{};      // the type of a table that names it
    std::string shape{};     // draws a box model of this name, with a material of its own
    f32         tint{};      // of that material
};

// A level of copies of one lit eight-corner box, without visibility cells unless `zone` asks for one that shows them all.
struct BoxLevel {
    u64                    level = hash_of("box level");
    std::vector<AssetKey>  load_list{{kModel, hash_of("box")}, {hash_of("CGMaterialResourceWin10"), hash_of("paint")}};
    std::optional<Package> package;

    // With two materials, each draws one of the box's two sides and states all eight corners, as an import's do. With a
    // zone, the box has a second level of detail, from 10 m, with one side only.
    explicit BoxLevel(const std::vector<Placed>& props, const std::vector<u8>& notes = {}, u32 materials = 1, std::optional<codecs::VisibilityBox> zone = {},
                      const std::map<u64, std::vector<u8>>& level_rows = {}) {
        BuilderState builder;
        const auto   add = [&](u64 type, u64 name, std::vector<u8> bytes) {
            builder.artifacts.push_back({static_cast<ResourceTypeHash>(type), static_cast<ResourceNameHash>(name), SpecId{}, std::move(bytes)});
        };
        model::MeshBody body;
        for (u32 i = 0; i < 8; ++i) {
            const Vec3 corner{i & 1 ? 1.0f : -1.0f, i & 2 ? 1.0f : -1.0f, i & 4 ? 1.0f : -1.0f};
            body.positions.push_back(corner);
            body.normals.push_back({corner.x * 0.57735f, corner.y * 0.57735f, corner.z * 0.57735f});
            body.uv0.push_back({i & 1 ? 1.0f : 0.0f, i & 2 ? 1.0f : 0.0f});
        }
        for (const u32 i : {0u, 2u, 3u, 0u, 3u, 1u, 4u, 5u, 7u, 4u, 7u, 6u}) body.indices.push_back(i);
        const u64                 paints[] = {hash_of("paint"), hash_of("other paint")};
        const u32                 slots[] = {0, 1};
        for (u32 m = 0; m < materials; ++m) body.submeshes.push_back({m * 6, 12 / materials, ResourceId{}});
        model::MeshBody           coarse = body;
        coarse.indices.resize(6);
        for (auto* corners : {&coarse.positions, &coarse.normals}) corners->resize(4);
        coarse.uv0.resize(4);
        coarse.submeshes = {{0, 6, ResourceId{}}};
        std::vector<codecs::LodBandBody> coarser;
        if (zone) {
            body.lod_tiers.push_back({ResourceId{}, 10, 1000, codecs::lod_near_hash(body), {0}});
            coarser.push_back({&coarse, {slots, 1}});
        }
        const codecs::MeshImage   image = take(codecs::mesh_image_from_body(body, {paints, materials}, {slots, materials}, nullptr, coarser), "the box");
        codecs::MeshBlobPair      box = take(codecs::author_mesh_resource(image), "the box model");
        const u32                 vertices = image.resource.vertex_buffers[0].vertex_count;
        for (const Placed& p : props) {
            if (p.part.empty()) continue;
            std::vector<u8> bytes(8);
            const u64       id = hash_of(p.name);
            std::memcpy(bytes.data(), &id, 8);
            add(hash_of(p.part), level, std::move(bytes));
        }
        add(kModel, hash_of("box"), std::move(box.header));
        add(kModelGpu, hash_of("box"), std::move(box.gpu));
        const auto add_material = [&](u64 name, f32 tint) {
            codecs::MaterialResource material;
            std::memcpy(&material.color_bits[0], &tint, sizeof tint);
            add(hash_of("CGMaterialResourceWin10"), name, codecs::encode_material_resource(material));
        };
        for (u32 m = 0; m < materials; ++m) add_material(paints[m], static_cast<f32>(m));
        for (const Placed& p : props) {
            if (p.shape.empty()) continue;
            const u64            paint = hash_of(p.shape + " paint");
            codecs::MeshBlobPair shape = take(codecs::author_mesh_resource(take(codecs::mesh_image_from_body(body, {&paint, 1}, {slots, 1}, nullptr, {}), "a shape")), "a shape's model");
            add(kModel, hash_of(p.shape), std::move(shape.header));
            add(kModelGpu, hash_of(p.shape), std::move(shape.gpu));
            add_material(paint, p.tint);
        }
        if (!notes.empty()) add(hash_of("a table nobody knows"), level, notes);
        for (const auto& [type, bytes] : level_rows) add(type, level, bytes);
        if (zone) {
            codecs::VisibilityResource seen;
            seen.grids = {{1, 1, 1}};
            seen.volumes = {*zone};
            seen.categories[codecs::kStaticInstanceCategory] = {0, static_cast<u32>(props.size())};
            seen.string_words = 1;
            seen.bits = {~0u};
            add(kVisibility, level, codecs::encode_visibility_resource(seen));
        }

        const codecs::CrEmitter& transform = *codecs::cr_emitter_for_type(static_cast<ResourceTypeHash>(kTransforms));
        const codecs::CrEmitter& prop = *codecs::cr_emitter_for_type(static_cast<ResourceTypeHash>(kProps));
        const codecs::CrEmitter& box_row = *codecs::cr_emitter_for_type(static_cast<ResourceTypeHash>(kBoxes));
        codecs::CrTable          boxes = take(codecs::empty_cr_table(box_row), "an empty table");
        codecs::CrTable          transforms = take(codecs::empty_cr_table(transform), "an empty table"), models = take(codecs::empty_cr_table(prop), "an empty table");
        for (std::size_t pool = 0; pool < codecs::pooled_indices(prop).size(); ++pool)   // empty: rows, capacity, growth, alignment, flags
            for (const auto [kind, value] : {std::pair{registry::ValueKind::U32, 0}, {registry::ValueKind::U64, 0}, {registry::ValueKind::U64, 0},
                                             {registry::ValueKind::U32, 8}, {registry::ValueKind::U32, 1}}) {
                model::FieldValue& state = models.table_state.emplace_back(static_cast<FieldId>(models.table_state.size()), model::FieldValue{}).second;
                state.kind = kind;
                if (kind == registry::ValueKind::U32) state.v = static_cast<u32>(value);
                else state.v = static_cast<u64>(value);
            }
        for (codecs::CrTable* t : {&transforms, &models, &boxes})
            for (codecs::TableSlotMeta& slot_meta : t->slots) slot_meta.capacity = props.size();
        codecs::ActorTable       actors;
        actors.header_slots.assign(13, codecs::TableSlotMeta{1, 0, 0, 1});
        actors.header_slots[1].capacity = 0;
        actors.group_template = {0, 32, 0, 1};
        for (const Placed& p : props) {
            if (p.group.empty() || std::ranges::find(actors.rows, static_cast<Symbol64>(hash_of(p.group)), &codecs::ActorRow::nodeid) != actors.rows.end()) continue;
            actors.rows.push_back({static_cast<Symbol64>(hash_of(p.group)), static_cast<Symbol64>(codecs::kUnsetSymbol), static_cast<Symbol64>(codecs::kUnsetSymbol), 0xFFFF, 0xFFFF});
        }
        codecs::StaticInstanceResource statics;
        const u32 shadersets = materials + (zone ? 1 : 0);
        statics.assets = {{hash_of("box"), 0, shadersets, 10}};
        for (u32 m = 0; m < shadersets; ++m) statics.shadersets.push_back({hash_of("shader"), 1});
        for (const Placed& p : props) {
            if (p.shape.empty()) continue;
            statics.assets.push_back({hash_of(p.shape), static_cast<u32>(statics.shadersets.size()), 1, 10});
            statics.shadersets.push_back({hash_of("shader"), 1});
        }
        std::ranges::sort(statics.assets, {}, [](const codecs::StaticInstanceAsset& a) { return static_cast<i64>(a.model); });
        std::vector<u8> light;
        const Symbol64  unset = static_cast<Symbol64>(codecs::kUnsetSymbol);
        for (u32 i = 0; i < props.size(); ++i) {
            const u64  id = hash_of(props[i].name);
            const auto row = [&](const codecs::CrEmitter& e, const std::vector<std::pair<const char*, decltype(model::FieldValue::v)>>& values) {
                codecs::ComponentRecord r;
                r.owner = static_cast<ActorNameHash>(id);
                r.instance_name = props[i].follows.empty() ? unset : static_cast<Symbol64>(id);
                r.slot = i;
                r.fields = codecs::default_record_fields(e);
                for (const auto& [name, value] : values)
                    std::ranges::find(r.fields, codecs::record_field_id(e.system, name).value(), [](const auto& f) { return f.first; })->second.v = value;
                return r;
            };
            transforms.records.push_back(row(transform, {{"init_position", props[i].at}, {"init_scale", props[i].scale}, {"init_rotation", props[i].turn},
                                                         {"staticactor", u32{1}}, {"parentxf_nodeid", unset}, {"model_nodeid", unset}, {"offset", Vec3{}}}));
            models.records.push_back(row(prop, {{"asset", static_cast<Symbol64>(hash_of(props[i].shape.empty() ? "box" : props[i].shape))},{"lodmask", u32{65535}}, {"loddistancescale", 1.0f}, {"numpooled", u32{65535}},
                                                {"hlodparent.actor", unset}, {"hlodparentindex", u32{65535}}, {"transformname", props[i].follows.empty() ? unset : static_cast<Symbol64>(hash_of(props[i].follows))}, {"component_flags", props[i].hidden ? u32{5} : u32{4}}}));
            models.records.back().bitmap_bit = props[i].hidden;
            if (!props[i].follows.empty()) {
                const Vec3 at = props[i].at;
                boxes.records.push_back(row(box_row, {{"box.b", Vec3{at.x - 1, at.y - 1, at.z - 1}}, {"box.t", Vec3{at.x + 1, at.y + 1, at.z + 1}}}));
                boxes.records.back().slot = static_cast<u32>(boxes.records.size() - 1);
            }
            codecs::ActorRow actor;
            actor.nodeid = static_cast<Symbol64>(id);
            actor.name = actor.prefabid = unset;
            actor.numpooled = actor.parent = 0xFFFF;
            if (!props[i].group.empty())
                actor.parent = static_cast<u32>(std::ranges::find(actors.rows, static_cast<Symbol64>(hash_of(props[i].group)), &codecs::ActorRow::nodeid) - actors.rows.begin());
            actors.rows.push_back(actor);
            statics.instances.push_back({id, 0, 1, 1, i, 0});
            codecs::put_lightmap_mesh(statics, {codecs::lightmap_mesh_key(id, 0), i * vertices, vertices});
            if (zone) codecs::put_lightmap_mesh(statics, {codecs::lightmap_mesh_key(id, 1), i * vertices, 4});   // the same corners
            for (u32 v = 0; v < vertices * 4; ++v) light.push_back(static_cast<u8>(v % 4 == 0 ? i : v % 4 == 1 ? v / 4 : 0));
        }
        std::ranges::sort(statics.instances, {}, [](const codecs::StaticInstance& s) { return static_cast<i64>(s.actor); });
        statics.lightmap_uv_bytes = light.size();

        std::vector<codecs::RowFields*> fields;
        for (codecs::ComponentRecord& r : models.records) fields.push_back(&r.fields);
        const std::vector<codecs::ComponentRecord> records = std::exchange(models.records, {});
        const model::OpaqueBody state = take(codecs::repool(prop, codecs::table_meta_to_body(prop, models), fields), "the prop pools");
        models = take(codecs::table_meta_from_body(prop, state), "the prop table state");
        models.records = records;
        add(kTransforms, level, take(codecs::author_cr_table(transform, transforms), "the placements"));
        add(kProps, level, take(codecs::author_cr_table(prop, models), "the props"));
        if (!boxes.records.empty()) add(kBoxes, level, take(codecs::author_cr_table(box_row, boxes), "the boxes"));
        add(static_cast<u64>(codecs::actor_table_emitter().type), level, take(codecs::author_actor_table(actors), "the object table"));
        add(kStatics, level, take(codecs::encode_static_instance_resource(statics), "the static table"));
        add(kLightUv, level, std::move(light));
        package = seal(builder);
    }

    quest::MergeOutput merge(const quest::MergeOptions& options = {}) const { return quest::merge_static(*package, load_list, level, options).value(); }
};

const Reader kNothingElse = [](AssetKey) { return std::optional<std::vector<u8>>{}; };

std::optional<quest::KeptReason> kept(const quest::MergeReport& report, const char* name) {
    for (const auto& [actor, why] : report.kept)
        if (actor == hash_of(name)) return why;
    return std::nullopt;
}

void turned_and_mirrored() {
    std::printf("Turned and stretched copies, and a mirrored one\n");
    const BoxLevel           level({{"a", {0, 0, 0}}, {"b", {5, 1, 0}, {2, 1, 0.5f}, {0, 0.6f, 0, 0.8f}}, {"c", {-7, 0, 3}, {1, 1, 3}, {0.6f, 0, 0, 0.8f}}, {"mirrored", {9, 0, 0}, {-1, 1, 1}}});
    const quest::MergeOutput out = level.merge();
    if (!out.report.discarded.empty()) std::printf("  %s\n", out.report.discarded.c_str());
    check(out.report.groups.size() == 1 && out.report.groups[0].members.size() == 3 && out.report.draws_before == 4 && out.report.draws_after == 2, "three copies become one draw");
    check(kept(out.report, "mirrored") == quest::KeptReason::Mirrored, "the mirrored one stays separate");
    const float moved = farthest_move(rows_of(*level.package), rows_of(out.package), level.level, out.report, kNothingElse);
    check(moved <= 0.001f, "every vertex keeps its place, normal, material and baked light (farthest " + std::to_string(moved * 1000) + " mm)");
}

void objects_with_a_job() {
    std::printf("Objects a script, a list or the user needs\n");
    std::vector<u8> list(8);
    const u64       listed = hash_of("listed");
    std::memcpy(list.data(), &listed, 8);
    const BoxLevel      level({{"plain 1", {0, 0, 0}}, {"plain 2", {3, 0, 0}}, {"listed", {6, 0, 0}}, {"scripted", {9, 0, 0}}, {"chosen", {12, 0, 0}}}, list);
    const u64           scripted = hash_of("scripted"), chosen = hash_of("chosen");
    quest::MergeOptions options;
    options.script_objects = {&scripted, 1};
    options.keep_separate = {&chosen, 1};
    const quest::MergeReport report = level.merge(options).report;
    check(report.groups.size() == 1 && report.groups[0].members.size() == 2, "only the plain two merge");
    check(kept(report, "listed") == quest::KeptReason::Referenced && kept(report, "scripted") == quest::KeptReason::Scripted &&
              kept(report, "chosen") == quest::KeptReason::UserKept, "each of the others says why it stays");
}

void objects_that_do_something() {
    std::printf("Objects that move, have physics, sound or a trigger, or start hidden\n");
    std::vector<Placed> props;
    for (const auto& [name, part] : {std::pair{"wall 1", ""}, {"wall 2", ""}, {"hidden", ""}, {"ball", "CPhysicsCRWin10"}, {"door", "CAnimationCRWin10"},
                                     {"shared", "CR15NetActorCRWin10"}, {"button", "CR15TriggerCRWin10"}, {"fan", "CSoundCRWin10"}}) {
        props.push_back({name, {static_cast<f32>(props.size()) * 3, 0, 0}});
        props.back().part = part;
        props.back().hidden = props.back().name == "hidden";
    }
    const BoxLevel           level(props);
    const quest::MergeOutput out = level.merge();
    check(out.report.groups.size() == 1 && out.report.groups[0].members.size() == 2 && !kept(out.report, "wall 1") && !kept(out.report, "wall 2"), "only the two plain walls merge");
    check(kept(out.report, "hidden") == quest::KeptReason::StartsHidden && kept(out.report, "ball") == quest::KeptReason::Physics && kept(out.report, "door") == quest::KeptReason::Animated &&
              kept(out.report, "shared") == quest::KeptReason::Networked && kept(out.report, "button") == quest::KeptReason::Trigger && kept(out.report, "fan").has_value(),
          "each of the others stays, and says why");
    check(rows_changed(rows_of(*level.package), rows_of(out.package)) == 0, "no part of theirs changes");
}

// The level holds its collision in one table, by place and not by object.
void collision_of_joined_walls() {
    std::printf("Collision where walls were joined\n");
    std::vector<Placed>                    props;
    std::vector<codecs::CollisionTriangle> solid;
    for (u32 i = 0; i < 4; ++i) {
        const f32 x = static_cast<f32>(i) * 3;
        props.push_back({"wall " + std::to_string(i), {x, 0, 0}});
        solid.push_back({{x - 1, -1, 1}, {x + 1, -1, 1}, {x, 1, 1}, i, 0});
    }
    const u64                collision = static_cast<u64>(codecs::bvh_emitter().type);
    const BoxLevel           level(props, {}, 1, {}, {{collision, take(codecs::encode_bvh_resource(take(codecs::build_bvh(solid), "the collision tree")), "the collision")}});
    const quest::MergeOutput out = level.merge();
    check(out.report.groups.size() == 1 && out.report.groups[0].members.size() == 4, "four walls become one mesh");
    const Rows                        after = rows_of(out.package);
    const auto                        row = after.find({collision, level.level});
    const codecs::BvhResource         walls = row != after.end() ? take(codecs::decode_bvh_resource(row->second), "the written collision") : codecs::BvhResource{};
    std::size_t                       hits = 0;
    for (const Placed& p : props) hits += codecs::trace_bvh(walls, {p.at.x, 0, 5}, {0, 0, -1}, 10).hit;
    check(hits == 4 && !codecs::trace_bvh(walls, {1.5f, 0, 5}, {0, 0, -1}, 10).hit, "something thrown still hits each of the four, and nothing between them");
}

// Rows as the importer writes them (interchange.cpp, place_components).
void imported_diamonds() {
    std::printf("Eight copies of an imported model\n");
    std::vector<Placed> props;
    for (int i = 0; i < 9; ++i) {
        const std::string name = i == 8 ? "follower" : "diamond " + std::to_string(i + 1);
        props.push_back({name, {static_cast<f32>(i) * 4, 0, 0}, {1, 1, 1}, {0, 0, 0, 1}, i == 8 ? "another transform" : name});
    }
    const BoxLevel           level(props);
    const quest::MergeOutput out = level.merge();
    check(out.report.groups.size() == 1 && out.report.groups[0].members.size() == 8, "become one mesh");
    check(kept(out.report, "follower") == quest::KeptReason::Moves, "one drawn at another transform stays separate");
    const Rows after = rows_of(out.package);
    const auto boxes = codecs::decode_cr_table(*codecs::cr_emitter_for_type(static_cast<ResourceTypeHash>(kBoxes)), after.at({kBoxes, level.level}));
    const u64  host = out.report.groups.empty() ? 0 : out.report.groups[0].host;
    std::size_t stated = 0;
    for (const codecs::ComponentRecord& r : boxes.value().records) {
        const Vec3 top = field_of<Vec3>(*codecs::cr_emitter_for_type(static_cast<ResourceTypeHash>(kBoxes)), r, "box.t");
        if (static_cast<u64>(r.owner) == host) check(top.x == 0 && top.y == 0 && top.z == 0, "the merged mesh does not keep the box of one diamond");
        else stated += top.x != 0;
    }
    check(stated == 8, "no other box changes");
}

// Add shapes gives each shape a model and a material of its own, equal but for their names.
void placed_shapes() {
    std::printf("Eight equal shapes, each with a material of its own\n");
    std::vector<Placed> props;
    for (int i = 0; i < 9; ++i) {
        props.push_back({i == 8 ? "repainted" : "shape " + std::to_string(i + 1), {static_cast<f32>(i) * 4, 0, 0}});
        props.back().shape = "box model " + std::to_string(i + 1);
        props.back().tint = i == 8 ? 0.5f : 1.0f;
    }
    const quest::MergeReport report = BoxLevel(props).merge().report;
    check(report.groups.size() == 1 && report.groups[0].members.size() == 8 && report.draws_after == 2, "become one mesh");
    check(kept(report, "repainted") == quest::KeptReason::NothingToMergeWith, "one with another colour stays separate");
}

void two_materials() {
    std::printf("Copies of a model with two materials\n");
    const BoxLevel           level({{"a", {0, 0, 0}}, {"b", {4, 0, 0}}, {"c", {8, 0, 0}}}, {}, 2);
    const quest::MergeOutput out = level.merge();
    u32                      vertices = 0;
    for (const quest::MergedGroup& g : out.report.groups) vertices += g.vertices;
    check(out.report.draws_before == 6 && out.report.draws_after == 2 && vertices == 24, "each material's mesh holds only its own vertices (" + std::to_string(vertices) + ")");
    check(farthest_move(rows_of(*level.package), rows_of(out.package), level.level, out.report, kNothingElse) <= 0.001f, "every vertex keeps its place and baked light");
}

void grouped_objects() {
    std::printf("Objects under a parent\n");
    std::vector<Placed> props;
    for (const char* name : {"wall 1", "wall 2", "lift 1", "lift 2"}) {
        props.push_back({name, {static_cast<f32>(props.size()) * 4, 0, 0}});
        props.back().group = props.size() <= 2 ? "building" : "lift";
    }
    const u64           scripted = hash_of("lift");
    quest::MergeOptions options;
    options.script_objects = {&scripted, 1};
    const quest::MergeReport report = BoxLevel(props).merge(options).report;
    check(report.groups.size() == 1 && report.groups[0].members.size() == 2 && !kept(report, "wall 1"), "merge when nothing can move the parent");
    check(kept(report, "lift 1") == quest::KeptReason::Parented && kept(report, "lift 2") == quest::KeptReason::Parented, "stay separate when a script holds it");
}

// Two light volumes 100 m apart, the far one two stops brighter, and objects without baked light at both. The PC game lights
// all copies of a model from one of them, and a joined mesh must not change that by more than half a stop.
void lit_by_volumes() {
    std::printf("Objects lit by light volumes\n");
    // The far three make a mesh of two rows that reach out in different directions: the middle of its sphere is not its box's.
    const f32                   turned = 0.70710678f;
    BoxLevel                    level({{"a", {-10, 0, 0}}, {"b", {-6, 0, 0}}, {"c", {100, 0, 0}}, {"d", {105, 0, 0}, {2.5f, 2.5f, 2.5f}, {0, turned, 0, turned}},
                                       {"e", {100, -5, 0}, {2.5f, 2.5f, 2.5f}, {-turned, 0, 0, turned}}}, {}, 2);
    const u64                   copy = hash_of("box copy"), scene_type = static_cast<u64>(codecs::scene_emitter().type);
    std::map<AssetKey, std::vector<u8>> rows;
    for (const auto& [key, bytes] : rows_of(*level.package)) rows[key] = {bytes.begin(), bytes.end()};
    rows[{kModel, copy}] = rows.at({kModel, hash_of("box")});
    rows[{kModelGpu, copy}] = rows.at({kModelGpu, hash_of("box")});
    level.load_list.push_back({kModel, copy});
    codecs::StaticInstanceResource statics = codecs::decode_static_instance_resource(rows.at({kStatics, level.level})).value();
    statics.meshes.clear();
    statics.assets.push_back({copy, 2, 2, 10});
    statics.shadersets.resize(4, codecs::KeyValue64(statics.shadersets[0]));
    std::ranges::sort(statics.assets, {}, [](const codecs::StaticInstanceAsset& a) { return static_cast<i64>(a.model); });
    for (const codecs::StaticInstance& i : statics.instances) statics.actor_set.push_back(i.actor);
    statics.resource_map = {{hash_of("box"), copy}};
    rows[{kStatics, level.level}] = take(codecs::encode_static_instance_resource(statics), "the static table");
    codecs::IrradianceVolumesData light;
    for (const f32 x : {0.0f, 100.0f}) {
        codecs::IrradianceVolume v;
        v.samplecount = 1;
        v.xstep = v.ystep = v.zstep = 40;
        v.diffusesampleoffset = static_cast<u32>(light.diffusesamples.size() * sizeof(codecs::DiffuseSample));
        const u16 brightness = codecs::float_to_half(x == 0 ? 0.1f : 0.4f);
        light.diffusesamples.push_back({brightness, brightness, brightness});
        v.center = {x, 0, 0};
        v.rotation = {0, 0, 0, 1};
        v.half_extents = {20, 20, 20};
        light.volumes.push_back(v);
        for (std::vector<u64>* names : {&light.dirshadowvolumenames, &light.lightshadowvolumenames, &light.diffusetexturenames}) names->push_back(1);
    }
    light.texturenames.assign(4, 1);
    light.samples.resize(1);
    light.dirshadowsamples.resize(1);
    light.lightshadowsamples.resize(1);
    codecs::SceneResource scene;   // the carried sections hold their serialized empty forms
    scene.shape_lists.assign(6 * (2 * 8 + 4), 0);
    scene.sound_volumes.assign(4, 0);
    scene.sound_portal_groups.assign(4, 0);
    scene.irradiance_volumes = take(codecs::encode_irradiance_volumes(light), "the light volumes");
    rows[{scene_type, level.level}] = take(codecs::encode_scene_resource(scene), "the scene");
    BuilderState builder;
    for (const auto& [key, bytes] : rows) builder.artifacts.push_back({static_cast<ResourceTypeHash>(key.first), static_cast<ResourceNameHash>(key.second), SpecId{}, bytes});
    level.package = seal(builder);

    const auto light_kept = [](const quest::MergeReport& report) {
        return std::ranges::all_of(report.relit, [](const auto& object) { return object.second <= 0.5f; });
    };
    const quest::MergeOutput out = level.merge();
    if (!out.report.discarded.empty()) std::printf("  %s\n", out.report.discarded.c_str());
    check(out.report.groups.size() == 3 && out.report.kept.empty() && out.report.new_volumes == 1 && light_kept(out.report),
          "become three meshes, one with a new small light volume, and look as on PC");
    const Rows after = rows_of(out.package);
    const auto placed = take(codecs::decode_scene_resource(after.at({scene_type, level.level})), "the new scene");
    const auto volumes = take(codecs::decode_irradiance_volumes(placed.irradiance_volumes), "the new light volumes").volumes;
    const Vec3 added = volumes.back().center;   // the box's middle is at 102.5, -2.5, 0
    check(volumes.size() == 3 && std::hypot(added.x - 101.25f, added.y + 1.25f, added.z) < 0.1f,
          "the new volume is at the middle of the mesh's sphere, where the game looks for it");
    const codecs::StaticInstanceResource now = codecs::decode_static_instance_resource(after.at({kStatics, level.level})).value();
    bool                                 whole = now.actor_set.size() == 3 && now.resource_map.size() == 3 && now.assets.size() == 6;
    for (const codecs::KeyValue64& e : now.resource_map)
        whole &= after.contains({kModel, e.value}) && std::ranges::equal(after.at({kModelGpu, e.key}), after.at({kModelGpu, e.value})) &&
                 std::ranges::find(out.load_list, AssetKey{kModel, e.value}) != out.load_list.end();
    check(whole, "each mesh has the second copy the game lights that way");
    check(!after.contains({kModel, copy}) && !after.contains({kModel, hash_of("box")}), "the old model and its copy are gone");

    quest::MergeOptions full;
    full.max_light_volumes = 2;
    const quest::MergeReport report = level.merge(full).report;
    // Without the far three among the copies, the game would light the near two from the darker volume.
    check(report.new_volumes == 0 && report.groups.empty() && report.kept.size() == 5 && light_kept(report),
          "with no room for a volume, all five stay separate");
}

// A model's coarser level often smooths its normals over edges its finest level shows as hard.
void coarse_level_edges() {
    std::printf("The edges of a coarser level\n");
    // Rings of `sides` flat faces around y. `hard`: each face has corners of its own and its own normal.
    const auto ring = [](model::MeshBody& body, u32 sides, bool hard) {
        const u32 first = static_cast<u32>(body.indices.size());
        for (u32 side = 0; side < sides; ++side) {
            const u32 at = static_cast<u32>(body.positions.size());
            for (u32 corner = 0; corner < 4; ++corner) {
                const float turn = 6.2831853f / sides, a = turn * ((side + corner % 2) % sides), n = hard ? turn * (side + 0.5f) : a;
                body.positions.push_back({std::cos(a), corner < 2 ? -1.0f : 1.0f, std::sin(a)});
                body.normals.push_back({std::cos(n), 0, std::sin(n)});
                body.uv0.push_back({corner % 2 ? 1.0f : 0.0f, corner < 2 ? 0.0f : 1.0f});
            }
            for (const u32 i : {0u, 2u, 1u, 1u, 2u, 3u}) body.indices.push_back(at + i);
        }
        body.submeshes.push_back({first, static_cast<u32>(body.indices.size()) - first, ResourceId{}});
    };
    // How many of the coarse ring's normals change, and whether each then points straight out of its face.
    const auto harden = [&](u32 fine_sides, bool fine_hard, u32 coarse_sides) {
        model::MeshBody body;
        ring(body, fine_sides, fine_hard);
        ring(body, coarse_sides, false);
        const u64                paints[] = {hash_of("fine"), hash_of("coarse")};
        const u32                slots[] = {0, 1};
        codecs::MeshBlobPair     blobs = take(codecs::author_mesh_resource(take(codecs::mesh_image_from_body(body, paints, slots), "the rings")), "the rings");
        const quest::SourceModel model = take(quest::read_source_model(std::move(blobs.header), blobs.gpu), "the rings");
        quest::DrawMesh          fine = quest::used_mesh(model, 0, 0), coarse = quest::used_mesh(model, 0, 1);
        const quest::LevelDraw   finest{0, 0, &fine}, level{0, 1, &coarse};
        quest::harden_edges(model, {&finest, 1}, {&level, 1});
        std::size_t changed = 0;
        bool        straight = true;
        for (const auto& n : coarse.normals) {
            if (n == std::array<float, 3>{}) continue;
            ++changed;
            straight &= std::abs(std::max(std::abs(n[0] + n[2]), std::abs(n[0] - n[2])) - std::sqrt(2.0f)) < 0.01f;
        }
        return std::pair(changed, straight);
    };
    check(harden(4, true, 4) == std::pair(std::size_t{16}, true), "a square pillar gets flat faces");
    check(harden(24, false, 8).first == 0, "a round pipe stays smooth");
}

// Guards: over the triangle limit, only copies as far from any player as PC's own swap get a coarser level.
void detail_beside_the_player() {
    std::printf("Detail beside the player\n");
    const BoxLevel      level({{"near 1", {0, 0, 0}}, {"near 2", {3, 0, 0}}, {"far 1", {100, 0, 0}}, {"far 2", {103, 0, 0}}}, {}, 1, codecs::VisibilityBox{{0, 0, 0}, {0, 0, 0, 1}, {10, 10, 10}});
    quest::MergeOptions options;
    options.cell_triangle_target = 12;
    const quest::MergeOutput out = level.merge(options);
    std::size_t              nearby = 0, away = 0;
    for (const auto& [actor, vertices] : drawn_by(rows_of(out.package), level.level, kNothingElse))
        for (const Vertex& v : vertices) ++(v.at[0] < 50 ? nearby : away);
    check(nearby == 16 && away == 8 && out.report.lost_detail == 2 && out.report.lost_detail_nearby == 0,
          "copies beside the player stay full, far ones get simpler (" + std::to_string(nearby) + " and " + std::to_string(away) + " corners)");
}

// Guards: scenery gets simpler before a model the user placed does, and the report names one that had to.
void detail_of_the_users_models() {
    std::printf("Detail of the user's own models\n");
    const BoxLevel level({{"scenery 1", {0, 0, 0}}, {"scenery 2", {3, 0, 0}}, {"mine 1", {6, 0, 0}}, {"mine 2", {9, 0, 0}}}, {}, 1, codecs::VisibilityBox{{0, 0, 0}, {0, 0, 0, 1}, {10, 10, 10}});
    const u64      mine[] = {hash_of("mine 2"), hash_of("mine 1")};
    const auto     merged = [&](u32 triangles) {
        quest::MergeOptions options;
        options.cell_triangle_target = triangles;
        options.placed = mine;
        return level.merge(options);
    };
    const quest::MergeOutput some = merged(12), all = merged(8);
    std::size_t              corners = 0;
    for (const auto& [actor, vertices] : drawn_by(rows_of(some.package), level.level, kNothingElse))
        for (const Vertex& v : vertices) corners += v.at[0] > 4.5f;
    check(corners == 16 && some.report.lost_detail == 2 && some.report.simpler.empty(), "stays full while scenery can get simpler (" + std::to_string(corners) + " corners)");
    const std::vector<quest::SimplerModel>& named = all.report.simpler;
    check(named.size() == 1 && named[0].copies == 2 && named[0].simpler == 2 && named[0].triangles == 4 && named[0].triangles_now == 2, "is named when it can't");
}

void vertex_limit() {
    std::printf("A group over the vertex limit\n");
    std::vector<Placed> row;
    for (int i = 0; i < 10; ++i) row.push_back({"box " + std::to_string(i), {static_cast<f32>(i) * 3, 0, 0}});
    quest::MergeOptions options;
    options.max_vertices = 32;
    const quest::MergeReport report = BoxLevel(row).merge(options).report;
    std::size_t              members = 0;
    for (const quest::MergedGroup& g : report.groups) members += g.members.size();
    check(report.groups.size() > 1 && members + report.kept.size() == 10 && std::ranges::all_of(report.groups, [](const quest::MergedGroup& g) { return g.vertices <= 32; }),
          "is cut into groups that fit, and no object is lost");
}

void gives_up_safely() {
    std::printf("A level the merge can't do\n");
    const BoxLevel      level({{"a", {0, 0, 0}}, {"b", {3, 0, 0}}});
    quest::MergeOptions options;
    options.scripts_unbounded = "A script can reach any object.";
    const quest::MergeOutput out = level.merge(options);
    check(out.report.discarded == options.scripts_unbounded && std::ranges::equal(out.package.bytes(), level.package->bytes()) && out.load_list == level.load_list,
          "comes back byte for byte, with the reason");
    const std::atomic<bool> stop{true};
    options = {};
    options.cancel = &stop;
    check(!quest::merge_static(*level.package, level.load_list, level.level, options).ok(), "a cancelled merge gives no level");
}

// Cells in which an object left on the map is not shown exactly where it, or any member of its merged model, was.
std::size_t cells_changed(const Rows& before, const Rows& after, u64 level, const quest::MergeReport& report) {
    const auto slots = [&](const Rows& rows) {
        std::map<u64, u32> out;
        const auto         statics = codecs::decode_static_instance_resource(rows.at({kStatics, level}));
        for (const codecs::StaticInstance& i : statics.value().instances) out[i.actor] = static_cast<u32>(i.model_slot);
        return out;
    };
    const std::map<u64, u32>         was_slot = slots(before), now_slot = slots(after);
    const auto                       was = codecs::decode_visibility_resource(before.at({kVisibility, level})), now = codecs::decode_visibility_resource(after.at({kVisibility, level}));
    std::map<u64, std::vector<u64>>  members;
    for (const quest::MergedGroup& g : report.groups) members[g.host] = g.members;
    std::size_t changed = 0;
    for (const auto& [actor, slot] : now_slot) {
        const auto             it = members.find(actor);
        const std::vector<u64> from = it == members.end() ? std::vector<u64>{actor} : it->second;
        for (u64 cell = 0; cell < was.value().cell_count(); ++cell) {
            const bool shown = std::ranges::any_of(from, [&](u64 m) { return codecs::visibility_bit(was.value(), cell, codecs::kStaticInstanceCategory, was_slot.at(m)); });
            changed += codecs::visibility_bit(now.value(), cell, codecs::kStaticInstanceCategory, slot) != shown;
        }
    }
    return changed;
}

void write_changed_rows(const Rows& before, const Rows& after, const fs::path& dir) {
    for (const auto& [key, bytes] : after) {
        if (before.contains(key) && std::ranges::equal(before.at(key), bytes)) continue;
        char name[64];
        std::snprintf(name, sizeof name, "0x%016llX/0x%016llX.bin", key.first, key.second);
        fs::create_directories((dir / name).parent_path());
        std::ofstream(dir / name, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
}

void stock_level(const std::map<std::string, std::string>& args) {
    const StockLevel level(args.at("--extract"), args.at("--level"));
    const Reader     read = [&](AssetKey key) { return level.read(key); };
    quest::MergeOptions options;
    options.read = read;
    if (args.contains("--cell-triangles")) options.cell_triangle_target = static_cast<u32>(std::stoul(args.at("--cell-triangles")));
    if (args.contains("--draw-cost")) options.triangles_per_draw = static_cast<u32>(std::stoul(args.at("--draw-cost")));
    const auto                       start = std::chrono::steady_clock::now();
    const Result<quest::MergeOutput> first = quest::merge_static(*level.package, level.load_list, level.level, options);
    const double                     seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    const quest::MergeReport&        report = first.value().report;
    std::map<int, int>               kept;
    std::size_t                      members = 0;
    for (const auto& [actor, why] : report.kept) ++kept[static_cast<int>(why)];
    for (const quest::MergedGroup& g : report.groups) members += g.members.size();
    std::printf("%s: %zu groups (%zu memberships), %zu kept, busiest cell %u: draws %u -> %u, triangles %llu -> %llu, %u with less detail, %.2f s %s\n", args.at("--level").c_str(),
                report.groups.size(), members, report.kept.size(), report.busiest_cell, report.draws_before, report.draws_after,
                static_cast<unsigned long long>(report.triangles_before), static_cast<unsigned long long>(report.triangles_after), report.lost_detail, seconds, report.discarded.c_str());
    for (const auto& [why, count] : kept) std::printf("  kept for reason %d: %d\n", why, count);
    check(report.discarded.empty() && !report.groups.empty(), "the level merges");
    check(seconds < 3.0, "in under 3 seconds");
    const Result<quest::MergeOutput> second = quest::merge_static(*level.package, level.load_list, level.level, options);
    check(std::ranges::equal(first.value().package.bytes(), second.value().package.bytes()) && first.value().load_list == second.value().load_list, "two runs write the same bytes");
    const Rows before = rows_of(*level.package), after = rows_of(first.value().package);
    check(rows_changed(before, after) == 0, "collision, physics and every other table stay as they were");
    std::size_t turned = 0;
    const float moved = farthest_move(before, after, level.level, report, read, &turned);
    check(moved <= 0.001f, "every merged vertex keeps its place, material and baked light (farthest " + std::to_string(moved * 1000) + " mm; " + std::to_string(turned) + " have a new normal)");
    check(cells_changed(before, after, level.level, report) == 0, "every object shows in exactly the cells its members showed in");
    if (args.contains("--out")) write_changed_rows(before, after, args.at("--out"));
}

}  // namespace

int main(int argc, char** argv) {
    std::map<std::string, std::string> args;
    for (int i = 1; i + 1 < argc; i += 2) args[argv[i]] = argv[i + 1];
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    turned_and_mirrored();
    objects_with_a_job();
    objects_that_do_something();
    collision_of_joined_walls();
    imported_diamonds();
    placed_shapes();
    two_materials();
    grouped_objects();
    lit_by_volumes();
    coarse_level_edges();
    detail_beside_the_player();
    detail_of_the_users_models();
    vertex_limit();
    gives_up_safely();
    if (args.contains("--level")) stock_level(args);
    std::printf("%s\n", g_fail == 0 ? "ALL PASS" : "FAILED");
    return g_fail == 0 ? 0 : 1;
}
