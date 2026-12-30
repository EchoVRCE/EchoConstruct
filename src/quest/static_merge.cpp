#include <echo/quest/static_merge.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <exception>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <queue>
#include <set>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>

#include <echo/assembler/package.hpp>
#include <echo/assembler/script_reach.hpp>
#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/codecs/mesh_surgery.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/codecs/still_placement.hpp>
#include <echo/codecs/visibility_resource.hpp>
#include <echo/foundation/primitives.hpp>

#include "coarse_normals.hpp"
#include "joined_model.hpp"
#include "light_volumes.hpp"
#include "player_reach.hpp"

namespace echo::quest {
namespace {

using codecs::ComponentRecord;
using codecs::CrEmitter;
using codecs::CrTable;
using codecs::StaticInstance;

constexpr u64 kUnset = codecs::kUnsetSymbol;
constexpr u32 kNotPooled = 0xFFFF, kNoParent = 0xFFFF, kEveryDetail = 0xFFFF;
constexpr double kLarge = 30.0;                          // metres across: a wall's coarser levels are made for farther away than a player gets
constexpr double kNearest = 1.0;                         // metres: from closer, a player may see that a joined mesh is simpler
constexpr double kOwnFarthest = 8.5;                     // metres
constexpr double kInside = 8;                            // times as noticed as an object of its size a player passes by
constexpr u32 kDisabledOnInit = 0x01;                   // component_flags
constexpr u64 kModelGpuType = 0xE7A8AB5CEAEF49CBull;     // the vertex and index bytes beside a CGInstancedModelResource

u64 type_of(std::string_view name) { return static_cast<u64>(rad_hash(name)); }
u64 model_type() {
    static const u64 type = type_of("CGInstancedModelResourceWin10");
    return type;
}
u64 material_type() {
    static const u64 type = type_of("CGMaterialResourceWin10");
    return type;
}
constexpr std::array<std::string_view, 2> kTextureTypes{"cgtextureresourceWin10", "cgtextureresourceWin10gpu"};

struct Failure {
    std::string what;
};
template <typename T>
T need(Result<T> result, const char* what) {
    if (!result.ok()) throw Failure{std::string(what) + (result.diagnostics().empty() ? "" : ": " + result.diagnostics()[0].message)};
    return std::move(result.value());
}
void require(bool ok, const char* what) {
    if (!ok) throw Failure{what};
}

// Runs task(0..count-1) on a few threads. Each task writes only its own slot, so the result does not depend on them.
template <typename Task>
void in_parallel(std::size_t count, Task task) {
    std::atomic<std::size_t> next{0};
    std::exception_ptr       failed;
    std::mutex               mutex;
    const auto work = [&] {
        try {
            for (std::size_t i = next++; i < count; i = next++) task(i);
        } catch (...) {
            const std::scoped_lock lock(mutex);
            failed = std::current_exception();
        }
    };
    std::vector<std::thread> workers;
    const std::size_t        threads = std::min<std::size_t>({count, 8, std::max(1u, std::thread::hardware_concurrency())});
    for (std::size_t t = 1; t < threads; ++t) workers.emplace_back(work);
    work();
    for (std::thread& t : workers) t.join();
    if (failed) std::rethrow_exception(failed);
}

// One component table of the level, its fields read by name.
struct Table {
    const CrEmitter* emitter{};
    CrTable          rows;

    template <typename T>
    T get(const ComponentRecord& row, std::string_view name) const {
        const std::optional<FieldId> id = codecs::record_field_id(emitter->system, name);
        for (const auto& [key, value] : row.fields)
            if (id && key == *id)
                if (const T* held = std::get_if<T>(&value.v)) return *held;
        throw Failure{"a placement table lacks a field the merge reads"};
    }
    template <typename T>
    void set(ComponentRecord& row, std::string_view name, const T& to) const {
        const std::optional<FieldId> id = codecs::record_field_id(emitter->system, name);
        for (auto& [key, value] : row.fields)
            if (id && key == *id) value.v = to;
    }
    u64 symbol(const ComponentRecord& row, std::string_view name) const { return static_cast<u64>(get<Symbol64>(row, name)); }
};

// The visibility cells that show something. A level without cells counts as one that shows everything.
using Cells = std::vector<u64>;
u32 count_of(const Cells& cells) {
    u32 n = 0;
    for (const u64 word : cells) n += static_cast<u32>(std::popcount(word));
    return n;
}
void join(Cells& into, const Cells& other) {
    for (std::size_t w = 0; w < into.size(); ++w) into[w] |= other[w];
}
bool shows(const Cells& cells, u32 cell) { return cells[cell / 64] >> (cell % 64) & 1; }

// One draw of one prop at the detail level the prop is merged at.
struct Unit {
    u32                  prop{}, mesh_row{}, draw{}, vertices{}, triangles{}, bytes{};
    std::array<float, 3> centre{};
};
using Units = std::vector<Unit>;

// What the merge needs to know of one draw of a model.
struct DrawFacts {
    std::vector<u8> state;     // its draw_state; the rest is empty without one
    DrawMesh        mesh;
    u32             bytes{};   // of vertices and indices, once joined
};

struct Level {   // one detail level of a model
    std::map<std::pair<u32, u32>, DrawFacts> facts;   // by mesh row and draw
    u32   first_row{}, rows{}, triangles{}, draws{};
    bool  made{};   // by the merge: the finest level's own materials on fewer triangles
    float from{};   // metres: the PC game draws it from this far on
    u32   joined_triangles{};   // left once joined
    float strays{};             // how far its surface is from the finest level's, in the model's units
    bool  other_look{};         // draws a material the finest level doesn't, such as one baked picture for the whole model
};

struct Model {
    std::optional<SourceModel> source;
    std::vector<Level>         levels;   // finest first
    std::optional<KeptReason>  kept;
    std::vector<Point>         shape;    // some of the finest level's vertices, spread evenly
    std::vector<bool>          sorted;   // per material: see-through, so drawn back to front and never joined
    u64                        bytes{};  // vertices and indices of all its levels
};

// The game lights an object without a lightmap from one of the level's light volumes. The object then draws a second copy
// of its model, and all objects of that copy share the volume nearest to the middle of the sphere around them.
struct Sphere {
    Point  centre{};
    double radius{};
};
constexpr i64 kNoVolume = LightVolumes::kNone;
constexpr i64 kNewVolume = -2;   // and below: a volume of the merge's own, one number for each light

struct Prop {
    u64                                actor{};
    u64                                model_name{}, drawn_name{};   // they differ for an object lit by a volume
    const Model*                       model{};
    const codecs::StaticInstanceAsset* asset{};
    StaticInstance                     instance;
    std::size_t                        row{};     // in the static model table
    Affine                             world;
    Cells                              cells;
    std::vector<u32>                   usable;    // the detail levels it can be merged at, finest first
    std::size_t                        level{}, finest{};   // into `usable`; the user may have set the finest
    std::size_t                        far{};     // the coarsest that PC, too, shows from the nearest place a player can get to
    double                             reach{}, size{};   // metres from that place, and across
    bool                               around_player{};   // a ring or tube to fly through
    std::vector<u8>                    look;      // what the placement itself adds to how it draws
    std::optional<KeptReason>          kept;
    bool                               lit{};     // has baked light of its own
    bool                               volume_lit{};
    i64                                picked{kNoVolume}, volume{kNoVolume};   // the light volume it gets in the PC game, and once joined
    LightRange                         light;     // on it in the PC game
    bool                               merged{};
};

// The mesh rows of one new model, drawn by `host`.
struct Joined {
    std::vector<Units> rows;
    u32                host{};
    std::set<u32>      members;
    i64                volume{kNoVolume};   // the light volume it needs, as Prop::volume
};

struct Placement {
    Affine world;
    u64    name{};
    bool   plain{};   // stands still, tied to nothing
};

// Static draws and triangles in every cell that counts, 0 in the others.
struct Load {
    std::vector<u32> draws;
    std::vector<u64> triangles;
};

KeptReason reason_of(std::string_view table) {
    const auto has = [&](std::string_view word) { return table.find(word) != std::string_view::npos; };
    if (has("Script") || has("CListCR") || has("Plugin")) return KeptReason::Scripted;
    if (has("Net")) return KeptReason::Networked;
    if (has("Physics") || has("Grab") || has("Bounce")) return KeptReason::Physics;
    if (has("Anim")) return KeptReason::Animated;
    if (has("Touch") || has("Interact") || has("Trigger") || has("Kill")) return KeptReason::Trigger;
    if (has("TextureOverride") || has("CanvasUI")) return KeptReason::Overridden;
    return KeptReason::UnknownComponent;
}

template <typename T>
void append_bytes(std::vector<u8>& out, const T& value) {
    const auto* at = reinterpret_cast<const u8*>(&value);
    out.insert(out.end(), at, at + sizeof value);
}

u64 triangles_of(const Units& units) {
    u64 n = 0;
    for (const Unit& u : units) n += u.triangles;
    return n;
}

class Merge {
public:
    Merge(const Package& package, std::span<const AssetKey> load_list, u64 level, const MergeOptions& options)
        : package_(package), load_list_(load_list.begin(), load_list.end()), level_(level), opt_(options), placed_(options.placed.begin(), options.placed.end()) {
        std::size_t at = 0;
        for (const Package::IndexEntry& e : package.index()) {
            rows_.push_back({{static_cast<u64>(e.type), static_cast<u64>(e.name)}, e.layout, package.bytes().subspan(at, e.bytes)});
            row_at_.emplace(rows_.back().key, rows_.size() - 1);
            at += e.bytes;
        }
    }

    MergeOutput run() {
        read_level();
        judge_placements();
        judge_references();
        judge_models();
        do {
            do plan();
            while (trim_memory());
            raise_detail();
            assign_hosts();
        } while (!build_models() || !volumes_stay());
        MergeReport report = report_now();
        if (joined_.empty()) return {package_, load_list_, std::move(report)};
        edit_placements();
        edit_visibility();
        edit_light();
        drop_unused_models();
        Package merged = seal();
        verify(merged);
        return {std::move(merged), std::move(load_list_), std::move(report)};
    }

    bool cancelled() const { return opt_.cancel != nullptr && opt_.cancel->load(); }

private:
    struct Row {
        AssetKey            key;
        SpecId              layout{};
        std::span<const u8> bytes;
    };

    void check_cancel() const { require(!cancelled(), "cancelled"); }

    std::span<const u8> level_row(ResourceTypeHash type) const {
        const auto it = row_at_.find({static_cast<u64>(type), level_});
        return it == row_at_.end() ? std::span<const u8>{} : rows_[it->second].bytes;
    }

    std::optional<std::vector<u8>> asset(AssetKey key) const {
        if (const auto it = row_at_.find(key); it != row_at_.end()) return std::vector<u8>(rows_[it->second].bytes.begin(), rows_[it->second].bytes.end());
        return opt_.read ? opt_.read(key) : std::nullopt;
    }

    Table table(std::string_view name) const {
        for (const CrEmitter& e : codecs::cr_emitters()) {
            if (e.type_name != name) continue;
            const std::span<const u8> bytes = level_row(e.type);
            return {&e, bytes.empty() ? CrTable{} : need(codecs::decode_cr_table(e, bytes), "a placement table")};
        }
        throw Failure{"a placement table has no codec"};
    }

    static Placement read_transform(const Table& t, const ComponentRecord& row) {
        return {affine_of(t.get<Quat>(row, "init_rotation"), t.get<Vec3>(row, "init_position"), t.get<Vec3>(row, "init_scale")), static_cast<u64>(row.instance_name),
                codecs::transform_stands_still(row.fields)};
    }

    Cells no_cells() const { return Cells((cell_count_ + 63) / 64, 0); }

    void read_level() {
        const std::span<const u8> instances = level_row(codecs::static_instance_emitter().type);
        if (instances.empty()) return;
        statics_ = need(codecs::decode_static_instance_resource(instances), "the static prop table");
        models_table_ = table("CStaticInstanceModelCRWin10");
        actors_ = need(codecs::decode_actor_table(level_row(codecs::actor_table_emitter().type)), "the object table");
        for (u32 i = 0; i < actors_.rows.size(); ++i) actor_at_.emplace(static_cast<u64>(actors_.rows[i].nodeid), i);
        const Table transforms = table("CTransformCRWin10");
        for (const ComponentRecord& row : transforms.rows.records) {
            const auto [it, only] = placement_of_.emplace(static_cast<u64>(row.owner), read_transform(transforms, row));
            if (!only) it->second.plain = false;
        }

        if (const std::span<const u8> bytes = level_row(codecs::visibility_emitter().type); !bytes.empty())
            visibility_ = need(codecs::decode_visibility_resource(bytes), "the visibility data");
        if (const std::span<const u8> bytes = level_row(codecs::scene_emitter().type); !bytes.empty() && !statics_.actor_set.empty())
            volumes_ = need(LightVolumes::read({bytes.begin(), bytes.end()}), "the light volumes");
        const bool has_cells = visibility_ && visibility_->cell_count() != 0;
        if (has_cells) cell_count_ = static_cast<u32>(visibility_->cell_count());

        std::unordered_map<u64, const StaticInstance*>              instance_of;
        std::unordered_map<u64, const codecs::StaticInstanceAsset*> asset_of;
        for (const StaticInstance& i : statics_.instances) instance_of.emplace(i.actor, &i);
        for (const codecs::StaticInstanceAsset& a : statics_.assets) asset_of.emplace(a.model, &a);
        std::unordered_map<u64, u64> volume_copy;
        for (const codecs::KeyValue64& entry : statics_.resource_map) volume_copy.emplace(entry.key, entry.value);
        const std::set<u64> volume_lit(statics_.actor_set.begin(), statics_.actor_set.end());
        props_.resize(models_table_.rows.records.size());
        for (std::size_t r = 0; r < props_.size(); ++r) {
            Prop& p = props_[r];
            p.row = r;
            p.actor = static_cast<u64>(models_table_.rows.records[r].owner);
            p.model_name = p.drawn_name = models_table_.symbol(models_table_.rows.records[r], "asset");
            if (const auto copy = volume_copy.find(p.model_name); copy != volume_copy.end() && volume_lit.contains(p.actor)) {
                p.volume_lit = true;
                p.drawn_name = copy->second;
            } else if (volume_lit.contains(p.actor)) {
                p.kept = KeptReason::OwnLighting;
            }
            p.lit = codecs::find_lightmap_mesh(statics_, codecs::lightmap_mesh_key(p.actor, 0)) != nullptr;
            const auto instance = instance_of.find(p.actor);
            const auto model = asset_of.find(p.drawn_name);
            if (instance != instance_of.end()) p.instance = *instance->second;
            if (model != asset_of.end()) p.asset = model->second;
            if (instance == instance_of.end() || model == asset_of.end() || p.instance.model_slot != r) p.kept = KeptReason::Undecodable;
            p.cells = no_cells();
            for (u32 cell = 0; cell < cell_count_; ++cell)
                if (!has_cells || codecs::visibility_bit(*visibility_, cell, codecs::kStaticInstanceCategory, static_cast<u32>(r)))
                    p.cells[cell / 64] |= u64{1} << (cell % 64);
        }
        std::ranges::sort(props_, {}, &Prop::actor);
        counted_.assign(cell_count_, true);
        if (has_cells && opt_.game_zones != nullptr && opt_.game_zones->cell_count() != 0) leave_out_outer_cells();
    }

    // A model's sphere grows over the stored spheres of its mesh rows, all detail levels, in their order.
    // Its centre is not the middle of the model's box.
    static Sphere sphere_of(const codecs::MeshResource& model, const Affine& world) {
        std::optional<Sphere> all;
        for (const codecs::MeshRow& mesh : model.meshes) {
            const Sphere row{{mesh.sphere[0], mesh.sphere[1], mesh.sphere[2]}, mesh.sphere[3]};
            all = all ? around(*all, row) : row;
        }
        require(all.has_value(), "a model has no meshes");
        return {world.point(all->centre), largest_scale(world) * all->radius};
    }

    static double largest_scale(const Affine& world) {
        double scale = 0;
        for (int k = 0; k < 3; ++k) scale = std::max(scale, std::hypot(world.linear[k], world.linear[3 + k], world.linear[6 + k]));
        return scale;
    }

    static Sphere around(const Sphere& a, const Sphere& b) {
        std::array<double, 3> apart;
        for (int k = 0; k < 3; ++k) apart[k] = b.centre[k] - a.centre[k];
        const double distance = std::hypot(apart[0], apart[1], apart[2]);
        if (a.radius >= b.radius + distance) return a;
        if (b.radius >= a.radius + distance) return b;
        Sphere out{a.centre, (a.radius + distance + b.radius) / 2};
        for (int k = 0; k < 3; ++k) out.centre[k] += apart[k] / distance * (out.radius - a.radius);
        return out;
    }

    Sphere sphere_of_prop(const Prop& p) const { return sphere_of(p.model->source->image.resource, placement_of_.at(p.actor).world); }

    // The objects lit by volumes, by the copied model they draw, in the game's order.
    std::map<u64, std::vector<Prop*>> copies_by_model() {
        std::map<u64, std::vector<Prop*>> out;
        for (Prop& p : props_)
            if (p.volume_lit && p.model != nullptr && p.model->source && placement_of_.contains(p.actor)) out[p.drawn_name].push_back(&p);
        for (auto& [model, copies] : out) std::ranges::sort(copies, {}, &Prop::row);
        return out;
    }

    template <typename Counts>
    std::optional<Sphere> sphere_around(const std::vector<Prop*>& copies, Counts counts) const {
        std::optional<Sphere> out;
        for (Prop* p : copies)
            if (counts(p)) out = out ? around(*out, sphere_of_prop(*p)) : sphere_of_prop(*p);
        return out;
    }

    // A zone of the game's, or a piece of one. The added zones only overlap their edges.
    bool within_game_zones(const codecs::VisibilityBox& box) const {
        constexpr double kRounding = 0.99;
        const Affine     place = affine_of(box.rotation, box.centre, box.half);
        std::vector<Vec3> corners;
        for (const double x : {-kRounding, kRounding})
            for (const double y : {-kRounding, kRounding})
                for (const double z : {-kRounding, kRounding}) corners.push_back(to_vec3(place.point({x, y, z})));
        return std::ranges::any_of(opt_.game_zones->volumes, [&](const codecs::VisibilityBox& zone) {
            return std::ranges::all_of(corners, [&](Vec3 corner) { return codecs::visibility_box_holds(zone, corner); });
        });
    }

    static Vec3 to_vec3(const std::array<double, 3>& p) { return {static_cast<f32>(p[0]), static_cast<f32>(p[1]), static_cast<f32>(p[2])}; }

    // Nobody stands in the zones an edit adds around the level, unless the user built something there.
    void leave_out_outer_cells() {
        u32 first = 0;
        for (std::size_t v = 0; v < visibility_->volumes.size(); ++v) {
            const codecs::VisibilityGrid& grid = visibility_->grids[v];
            const u32 cells = grid.x * grid.y * grid.z;
            const bool outside = !within_game_zones(visibility_->volumes[v]);
            for (u32 cell = first; outside && cell < first + cells; ++cell)
                counted_[cell] = !std::ranges::all_of(props_, [&](const Prop& p) { return shows(p.cells, cell); });
            first += cells;
        }
        for (const u64 actor : opt_.placed) {
            const auto placement = placement_of_.find(actor);
            if (placement == placement_of_.end()) continue;
            const Vec3 at = to_vec3(placement->second.world.offset);
            if (!codecs::visibility_cells_at(*opt_.game_zones, at).empty()) continue;
            for (const u64 cell : codecs::visibility_cells_at(*visibility_, at)) counted_[cell] = true;
        }
    }

    // What the prop's own placement rows say.
    void judge_placements() {
        const auto listed = [](std::span<const u64> ids, u64 id) { return std::ranges::binary_search(ids, id); };
        std::set<u64> far_models;
        for (const ComponentRecord& row : models_table_.rows.records) far_models.insert(models_table_.symbol(row, "hlodparent.actor"));
        for (std::size_t i = 1; i < props_.size(); ++i)
            if (props_[i].actor == props_[i - 1].actor) props_[i].kept = props_[i - 1].kept = KeptReason::OwnDetail;
        for (Prop& p : props_) {
            if (p.kept) continue;
            const ComponentRecord& row = models_table_.rows.records[p.row];
            if (listed(opt_.keep_separate, p.actor)) p.kept = KeptReason::UserKept;
            else if (listed(opt_.script_objects, p.actor)) p.kept = KeptReason::Scripted;
            else if ((models_table_.get<u32>(row, "component_flags") & kDisabledOnInit) != 0) p.kept = KeptReason::StartsHidden;
            else if (models_table_.get<u32>(row, "lodmask") != kEveryDetail || models_table_.symbol(row, "hlodparent.actor") != kUnset || far_models.contains(p.actor))
                p.kept = KeptReason::OwnDetail;
            else if (models_table_.get<u32>(row, "numpooled") != kNotPooled) p.kept = KeptReason::Moves;
            else p.kept = place(p);
            if (p.kept) continue;
            for (const char* name : {"r", "g", "b", "a"}) append_bytes(p.look, models_table_.get<f32>(row, name));
            for (const char* name : {"LightMaskBitFlags", "component_flags", "lookup_flags"}) append_bytes(p.look, models_table_.get<u32>(row, name));
            append_bytes(p.look, p.asset->lightmap_page);
            append_bytes(p.look, p.instance.word8);
            append_bytes(p.look, p.instance.flag);
            append_bytes(p.look, p.instance.reserved);
            append_bytes(p.look, p.lit);
        }
    }

    // The prop's world placement, or why it can't be known.
    std::optional<KeptReason> place(Prop& p) const {
        const auto at = actor_at_.find(p.actor);
        const auto placement = placement_of_.find(p.actor);
        if (at == actor_at_.end() || placement == placement_of_.end()) return KeptReason::Undecodable;
        const codecs::ActorRow& row = actors_.rows[at->second];
        if (!placement->second.plain || row.bits[0] || row.numpooled != kNotPooled) return KeptReason::Moves;
        const u64 follows = models_table_.symbol(models_table_.rows.records[p.row], "transformname");
        if (!codecs::model_follows_object(follows, p.actor, placement->second.name)) return KeptReason::Moves;
        // A parent holds world placements, so it changes nothing unless it can move. A group has no transform of its own.
        for (u32 parent = row.parent, depth = 0; parent != kNoParent; parent = actors_.rows[parent].parent) {
            if (parent >= actors_.rows.size() || ++depth > actors_.rows.size()) return KeptReason::Undecodable;
            const codecs::ActorRow& above = actors_.rows[parent];
            const u64               id = static_cast<u64>(above.nodeid);
            const auto              held = placement_of_.find(id);
            if (std::ranges::binary_search(opt_.keep_separate, id)) return KeptReason::UserKept;
            if (above.bits[0] || above.numpooled != kNotPooled || (held != placement_of_.end() && !held->second.plain) || std::ranges::binary_search(opt_.script_objects, id))
                return KeptReason::Parented;
        }
        p.world = placement->second.world;
        const double volume = p.world.determinant();
        if (volume < -1e-12) return KeptReason::Mirrored;
        return volume > 1e-12 ? std::nullopt : std::optional(KeptReason::Undecodable);
    }

    // Any row outside the plain placement tables that names an object gives it a job the merge would break: a component
    // the merge does not know, a list a script walks, an event. An object is looked for by its id and by its name symbol.
    void judge_references() {
        std::unordered_map<u64, std::vector<u64>> stands_for;   // id to look for -> the objects it means
        std::unordered_map<u64, std::vector<u64>> held_by;      // a parent, at any height -> the props under it
        for (const Prop& p : props_) {
            if (p.kept) continue;
            for (u32 at = actor_at_.at(p.actor); at != kNoParent; at = actors_.rows[at].parent) {
                const u64 id = static_cast<u64>(actors_.rows[at].nodeid), name = static_cast<u64>(actors_.rows[at].name);
                std::vector<u64>* const under = id == p.actor ? nullptr : &held_by[id];
                if (under != nullptr) under->push_back(p.actor);
                if (under != nullptr && under->size() > 1) continue;
                stands_for[id].push_back(id);
                if (name != kUnset && name != id) stands_for[name].push_back(id);
            }
        }
        std::vector<u64> ids;
        for (const auto& [id, objects] : stands_for) ids.push_back(id);
        const IdScan scan(ids);

        std::set<u64> placement{static_cast<u64>(codecs::static_instance_emitter().type), static_cast<u64>(codecs::actor_table_emitter().type)};
        for (const char* name : {"CTransformCRWin10", "CFrustumCullCRWin10", "COcclusionCullCRWin10", "CBoundingSphereCRWin10", "CLevelAABBCRWin10", "CStaticInstanceModelCRWin10"})
            placement.insert(type_of(name));
        struct Block {
            std::size_t row{}, from{};
        };
        constexpr std::size_t kBlock = 1u << 20;
        std::vector<Block>    blocks;
        for (std::size_t r = 0; r < rows_.size(); ++r)
            if (rows_[r].key.first != kModelGpuType && !(rows_[r].key.second == level_ && placement.contains(rows_[r].key.first)))
                for (std::size_t from = 0; from < rows_[r].bytes.size(); from += kBlock) blocks.push_back({r, from});
        std::vector<std::vector<u64>> found(blocks.size());
        in_parallel(blocks.size(), [&](std::size_t b) {
            const std::span<const u8> bytes = rows_[blocks[b].row].bytes.subspan(blocks[b].from);
            scan.scan(bytes.first(std::min(bytes.size(), kBlock + sizeof(u64) - 1)), [&](u64 id) { found[b].push_back(id); });
        });

        std::unordered_map<u64, KeptReason> named;
        const auto name_actor = [&](u64 actor, KeptReason why) {
            const auto [it, fresh] = named.emplace(actor, why);
            if (!fresh) it->second = std::min(it->second, why);   // several tables may name it: the enum lists the most telling first
        };
        for (std::size_t b = 0; b < blocks.size(); ++b) {
            const CrEmitter* component = codecs::cr_emitter_for_type(static_cast<ResourceTypeHash>(rows_[blocks[b].row].key.first));
            const KeptReason why = component != nullptr ? reason_of(component->type_name) : KeptReason::Referenced;
            for (const u64 id : found[b])
                for (const u64 actor : stands_for.at(id)) name_actor(actor, why);
        }
        for (const codecs::ActorAlias& alias : actors_.aliases) name_actor(static_cast<u64>(alias.target), KeptReason::Referenced);

        std::set<u64> under_named;
        for (const auto& [parent, props] : held_by)
            if (named.contains(parent)) under_named.insert(props.begin(), props.end());
        for (Prop& p : props_) {
            if (p.kept) continue;
            if (const auto it = named.find(p.actor); it != named.end()) p.kept = it->second;
            else if (under_named.contains(p.actor)) p.kept = KeptReason::Parented;
        }
    }

    // Every placed shape and import brings a material of its own, often the same one under another name. The game draws
    // equal bytes alike, so the first of them stands for all.
    void find_equal_materials() {
        std::map<std::string_view, u64> first;
        for (const Row& row : rows_) {
            if (row.key.first != material_type()) continue;
            const std::string_view bytes(reinterpret_cast<const char*>(row.bytes.data()), row.bytes.size());
            equal_material_.emplace(row.key.second, first.emplace(bytes, row.key.second).first->second);
        }
    }

    void judge_models() {
        find_equal_materials();
        std::unordered_map<u64, double> scales;   // of the largest copy
        for (const Prop& p : props_) {
            if (p.asset == nullptr) continue;
            models_[p.drawn_name];
            if (!p.kept) scales[p.drawn_name] = std::max(scales[p.drawn_name], largest_scale(p.world));
        }
        std::vector<std::pair<const u64, Model>*> order;
        for (auto& entry : models_) order.push_back(&entry);
        in_parallel(order.size(), [&](std::size_t i) {
            const auto scale = scales.find(order[i]->first);
            order[i]->second = read_model(order[i]->first, scale == scales.end() ? 0 : scale->second);
        });

        for (Prop& p : props_)
            if (const auto it = models_.find(p.drawn_name); it != models_.end()) p.model = &it->second;
        std::map<u64, i64> volumes;
        for (const auto& [model, copies] : copies_by_model()) volumes.emplace(model, volumes_.at(sphere_around(copies, [](const Prop*) { return true; })->centre));
        for (Prop& p : props_) {
            if (p.kept) continue;
            p.kept = p.model->kept;
            if (p.kept) continue;
            if (p.volume_lit) {
                p.picked = p.volume = volumes.at(p.drawn_name);
                if (p.picked == kNoVolume) {   // another level's volume lights it, and which one can't be known here
                    p.kept = KeptReason::OwnLighting;
                    continue;
                }
                // Copies all over the map share one volume, so far ones get the light at its edge. A joined mesh gets the
                // volume baked for where it stands, or a new one when that looks different.
                const Point middle = sphere_of(p.model->source->image.resource, p.world).centre;
                if (!volumes_.holds(p.picked, middle)) p.volume = volumes_.at(middle);
                for (const Point& at : p.model->shape) p.light.add(volumes_.light(p.picked, p.world.point(at)));
                if (light_error(p, p.volume) > opt_.max_light_error) p.volume = kNewVolume;
            }
            append_bytes(p.look, p.volume_lit);
            if (p.asset->shaderset_row_count != p.model->source->shaderset_count()) p.kept = KeptReason::Undecodable;
            int steps = 0;   // of the game's levels, which the user asked to leave out
            if (opt_.lod_bias != nullptr)
                if (const auto bias = opt_.lod_bias->find(p.actor); bias != opt_.lod_bias->end()) steps = std::max(0, -bias->second);
            p.size = size_of(p);
            for (u32 l = 0; l < p.model->levels.size() && !p.kept; ++l) {
                const Level& level = p.model->levels[l];
                if (!can_draw(p, level)) continue;
                if (!p.usable.empty() && !level.made && steps > 0) {
                    p.usable.clear();
                    --steps;
                }
                if (p.usable.empty() || level.made || p.size < kLarge) p.usable.push_back(l);
            }
            if (!p.kept && p.usable.empty()) p.kept = KeptReason::Undecodable;
            if (p.kept) continue;
            p.finest = p.far = p.level;
        }
        share_new_volumes();
        measure_reach();
    }

    // How near a player gets to each prop, and so which levels PC never shows any nearer than a player here sees them.
    void measure_reach() {
        std::vector<Prop*> choices;
        for (Prop& p : props_)
            if (!p.kept && p.finest + 1 < p.usable.size()) choices.push_back(&p);
        if (choices.empty()) return;
        const PlayerReach players = player_reach();
        in_parallel(choices.size(), [&](std::size_t i) {
            Prop& p = *choices[i];
            const Point middle = sphere_of_prop(p).centre;
            p.reach = players.distance(middle);
            p.around_player = players.reaches(middle) && is_ring(p, middle);
            const double scale = largest_scale(p.world) * models_table_.get<f32>(models_table_.rows.records[p.row], "loddistancescale");
            while (p.far + 1 < p.usable.size() && p.model->levels[p.usable[p.far + 1]].from * scale <= p.reach) ++p.far;
        });
    }

    // Open in the middle, and a player there has its surface at arm's length on some side.
    static bool is_ring(const Prop& p, const Point& middle) {
        constexpr double kRoom = 0.6, kArm = 4;   // metres
        double           nearest = std::numeric_limits<double>::max();
        for (const Point& at : p.model->shape) {
            const Point world = p.world.point(at);
            nearest = std::min(nearest, std::hypot(world[0] - middle[0], world[1] - middle[1], world[2] - middle[2]));
        }
        return nearest >= kRoom && nearest <= kArm;
    }

    PlayerReach player_reach() const {
        std::vector<codecs::Triangle> walls;
        if (const std::span<const u8> bytes = level_row(codecs::physics_emitter().type); !bytes.empty())
            if (const Result<codecs::PhysicsResource> physics = codecs::decode_physics_resource(bytes); physics.ok())
                for (const codecs::SolverTriangle& t : codecs::solver_triangles(physics.value()))
                    if (stops_players(t.filter)) walls.push_back(t.corners);
        std::vector<Vec3> starts;
        for (const ComponentRecord& row : table("CR15SpawnPointCRWin10").rows.records)
            if (const auto at = placement_of_.find(static_cast<u64>(row.owner)); at != placement_of_.end()) starts.push_back(to_vec3(at->second.world.offset));
        std::vector<codecs::VisibilityBox> zones;
        std::size_t                        first = 0;
        for (std::size_t v = 0; visibility_ && v < visibility_->volumes.size(); ++v) {
            const codecs::VisibilityGrid& grid = visibility_->grids[v];
            const std::size_t             cells = std::size_t{grid.x} * grid.y * grid.z;
            const auto                    counted = counted_.begin() + static_cast<std::ptrdiff_t>(first);
            if (std::find(counted, counted + static_cast<std::ptrdiff_t>(cells), true) != counted + static_cast<std::ptrdiff_t>(cells)) zones.push_back(visibility_->volumes[v]);
            first += cells;
        }
        return PlayerReach(walls, starts, zones);
    }

    // How far the light of a volume is from the one the prop has in the PC game, where it looks most different.
    double light_error(const Prop& p, i64 volume) const {
        double most = 0;
        for (const Point& at : p.model->shape) {
            const Point world = p.world.point(at);
            most = std::max(most, stops_between(volumes_.light(p.picked, world), volumes_.light(volume, world)));
        }
        return most;
    }

    // Sorts the props that need light of their own into as few lights as keep each within the limit. The lights most props
    // share get a volume; the other props stay separate.
    void share_new_volumes() {
        struct Shared {
            LightRange         range;
            std::vector<Prop*> props;
        };
        std::vector<Prop*> alone;
        for (Prop& p : props_)
            if (!p.kept && p.volume == kNewVolume) alone.push_back(&p);
        std::ranges::stable_sort(alone, {}, [](const Prop* p) { return std::ranges::max(p->light.middle()); });
        std::vector<Shared> lights;
        for (Prop* p : alone) {
            const auto fits = std::ranges::find_if(lights, [&](const Shared& l) {
                LightRange both = l.range;
                both.add(p->light);
                return both.stops() <= 2 * opt_.max_light_error;
            });
            Shared& light = fits != lights.end() ? *fits : lights.emplace_back();
            light.range.add(p->light);
            light.props.push_back(p);
        }
        std::ranges::stable_sort(lights, std::greater{}, [](const Shared& l) { return l.props.size(); });
        const std::size_t room = opt_.max_light_volumes - std::min<std::size_t>(opt_.max_light_volumes, volumes_.count());
        for (std::size_t i = 0; i < lights.size(); ++i)
            for (Prop* p : lights[i].props) {
                if (i < room && lights[i].range.stops() <= 2 * opt_.max_light_error) p->volume = kNewVolume - static_cast<i64>(i);
                else p->kept = KeptReason::OwnLighting;
            }
    }

    // The diagonal of the prop's box in the world.
    static double size_of(const Prop& p) {
        std::array<double, 3> lo, hi;
        lo.fill(std::numeric_limits<double>::max());
        hi.fill(std::numeric_limits<double>::lowest());
        for (const codecs::MeshRow& mesh : p.model->source->image.resource.meshes)
            for (int corner = 0; corner < 8; ++corner) {
                std::array<double, 3> at;
                for (int k = 0; k < 3; ++k) at[k] = corner >> k & 1 ? mesh.aabb_max[k] : mesh.aabb_min[k];
                at = p.world.point(at);
                for (int k = 0; k < 3; ++k) {
                    lo[k] = std::min(lo[k], at[k]);
                    hi[k] = std::max(hi[k], at[k]);
                }
            }
        return std::hypot(hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]);
    }

    // Drops the triangles whose loss nobody sees: the rest strays from the game's mesh by at most two pixels of a headset
    // kNearest away, and keeps its normals, textures and paint in place. The user's own dense models gain most. The game's
    // coarser levels show one baked picture in place of the materials, so the finest level gets simpler forms of its own.
    static void drop_unseen_detail(const SourceModel& source, const codecs::MeshResourceReader& reader, double scale, Model& model) {
        Level game = model.levels.front();
        for (Level& level : model.levels) simplify_level(reader, kNearest / scale, level);
        constexpr double   kMadeFor[] = {3, 8, 20};   // metres
        std::vector<Level> made;
        for (const double metres : kMadeFor) {
            Level simpler = model.levels.front();
            simpler.made = true;
            simpler.from = static_cast<float>(metres / scale);
            simplify_level(reader, simpler.from, simpler);
            const u32 finer = made.empty() ? model.levels.front().joined_triangles : made.back().joined_triangles;
            if (simpler.joined_triangles * 10 <= finer * 9) made.push_back(std::move(simpler));
        }
        keep_flat_faces(source, game, model.levels.front());
        for (Level& level : made) keep_flat_faces(source, game, level);
        model.levels.insert(model.levels.begin() + 1, std::make_move_iterator(made.begin()), std::make_move_iterator(made.end()));
    }

    // A face that lost the bevel around it would take the bevel's normals and shine in streaks.
    static void keep_flat_faces(const SourceModel& source, Level& game, Level& simpler) {
        std::vector<LevelDraw> before, after;
        for (auto& [at, facts] : simpler.facts) {
            if (facts.mesh.vertices.empty()) return;
            before.push_back({at.first, at.second, &game.facts.at(at).mesh});
            after.push_back({at.first, at.second, &facts.mesh});
        }
        if (simpler.joined_triangles == simpler.triangles) return;
        std::vector<std::size_t> held;
        for (const LevelDraw& d : after) held.push_back(d.mesh->vertices.size());
        harden_edges(source, before, after);
        std::size_t i = 0;
        for (auto& [at, facts] : simpler.facts) {
            const u64 corners = facts.mesh.corners.size();
            facts.bytes = static_cast<u32>(u64{facts.bytes} * (facts.mesh.vertices.size() + corners) / (held[i++] + corners));
        }
    }

    static void simplify_level(const codecs::MeshResourceReader& reader, double from, Level& level) {
        level.joined_triangles = 0;
        for (auto& [at, facts] : level.facts) {
            const u32 first = reader.resource().draws[at.second].first_vertex;
            if (!facts.mesh.vertices.empty()) simplify_draw(reader, at.first, first, from, facts);
            level.joined_triangles += static_cast<u32>(facts.mesh.corners.size() / 3);
        }
    }

    static void simplify_draw(const codecs::MeshResourceReader& reader, u32 row, u32 first, double from, DrawFacts& facts) {
        DrawMesh&                mesh = facts.mesh;
        const std::vector<float> positions = reader.positions(row), normals = reader.normals(row), uv[] = {reader.texcoords(row, 0), reader.texcoords(row, 1)};
        const std::vector<u32>   paint = reader.colours(row, 0), paint2 = reader.colours(row, 1);
        std::vector<u32>         second_paint;
        model::MeshBody          whole;
        for (std::size_t i = 0; i < mesh.vertices.size(); ++i) {
            const std::size_t v = std::size_t{first} + mesh.vertices[i];
            const bool        turned = !mesh.normals.empty() && mesh.normals[i] != std::array<float, 3>{};
            whole.positions.push_back({positions[v * 3], positions[v * 3 + 1], positions[v * 3 + 2]});
            if (turned) whole.normals.push_back({mesh.normals[i][0], mesh.normals[i][1], mesh.normals[i][2]});
            else if (!normals.empty()) whole.normals.push_back({normals[v * 3], normals[v * 3 + 1], normals[v * 3 + 2]});
            if (!uv[0].empty()) whole.uv0.push_back({uv[0][v * 2], uv[0][v * 2 + 1]});
            if (!uv[1].empty()) whole.uv1_lightmap.push_back({uv[1][v * 2], uv[1][v * 2 + 1]});
            if (!paint.empty()) whole.colors_rgba8.push_back(paint[v]);
            if (!paint2.empty()) second_paint.push_back(paint2[v]);
        }
        whole.indices = mesh.corners;
        whole.submeshes.push_back({0, static_cast<u32>(whole.indices.size()), ResourceId{}});
        const Result<codecs::SimplifiedBody> simpler = codecs::simplify_mesh_body(whole, 0.0f, static_cast<float>(from), second_paint);
        if (!simpler.ok() || simpler.value().body.indices.empty()) return;
        DrawMesh left;
        left.corners = simpler.value().body.indices;
        for (const u32 vertex : simpler.value().near_vertex) {
            left.vertices.push_back(mesh.vertices[vertex]);
            if (!mesh.normals.empty()) left.normals.push_back(mesh.normals[vertex]);
        }
        facts.bytes = static_cast<u32>(u64{facts.bytes} * (left.vertices.size() + left.corners.size()) / (mesh.vertices.size() + mesh.corners.size()));
        mesh = std::move(left);
    }

    Model read_model(u64 name, double scale) const {
        Model out;
        out.kept = KeptReason::Undecodable;
        std::optional<std::vector<u8>> header = asset({model_type(), name}), gpu = asset({kModelGpuType, name});
        if (!header || !gpu) return out;
        out.bytes = gpu->size();
        codecs::MeshResourceReader reader;
        std::string                error;
        const bool                 read = scale > 0 && reader.decode(*header, *gpu, error);
        Result<SourceModel>        source = read_source_model(std::move(*header), *gpu);
        if (!source.ok()) return out;
        for (u64& material : source.value().image.resource.material_names)
            if (const auto equal = equal_material_.find(material); equal != equal_material_.end()) material = equal->second;
        const codecs::MeshResource& res = source.value().image.resource;
        for (const codecs::MeshLodTier& tier : res.lod_tiers) {
            if (tier.row_span == 0) continue;
            if (u64{tier.first_row} + tier.row_span > res.meshes.size()) return out;
            Level level;
            level.first_row = tier.first_row;
            level.rows = tier.row_span;
            level.from = tier.near0;
            for (u32 r = tier.first_row; r < tier.first_row + tier.row_span; ++r) {
                level.triangles += res.index_buffers[res.meshes[r].index_buffer].index_count / 3;
                level.draws += res.meshes[r].draw_count;
            }
            out.levels.push_back(std::move(level));
        }
        if (out.levels.empty()) return out;
        out.kept.reset();
        for (const u64 material : res.material_names) judge_material(material, out);
        if (!out.kept) read_draws(source.value(), out);
        if (!out.kept) out.shape = shape_of(source.value(), out);
        if (!out.kept && read) {
            drop_unseen_detail(source.value(), reader, scale, out);
            compare_levels(source.value(), out);
        }
        out.source = std::move(source.value());
        return out;
    }

    // The places of the vertices one draw uses, in the order of its mesh.
    static std::vector<std::array<float, 3>> places_of(const SourceModel& source, const Level& level, u32 mesh_row, u32 draw) {
        const codecs::MeshResource&       res = source.image.resource;
        const u32                         buffer = res.meshes[mesh_row].vertex_buffer;
        const codecs::MeshVertexBuffer&   vb = res.vertex_buffers[buffer];
        const codecs::MeshVertexElement*  position = vb.find(codecs::MeshUsage::Position);
        std::vector<std::array<float, 3>> out;
        for (const u32 vertex : level.facts.at({mesh_row, draw}).mesh.vertices) {
            const std::size_t index = std::size_t{res.draws[draw].first_vertex} + vertex;
            std::memcpy(out.emplace_back().data(), source.image.vertex_streams[buffer].data() + vb.stream_offset[position->stream] + vb.vertex_size(position->stream) * index + position->offset, sizeof out[0]);
        }
        return out;
    }

    // How a player would notice each coarser level: its surface, and materials the finest level doesn't draw.
    static void compare_levels(const SourceModel& source, Model& model) {
        constexpr std::size_t       kPoints = 100;
        const codecs::MeshResource& res = source.image.resource;
        std::set<u32>               fine_materials;
        const std::size_t           step = model.shape.size() / kPoints + 1;
        for (Level& level : model.levels) {
            const bool                         finest = &level == &model.levels.front();
            std::vector<std::array<float, 3>>  corners;   // three per triangle
            for (u32 r = level.first_row; r < level.first_row + level.rows; ++r)
                for (u32 d = res.meshes[r].draw_first; d < res.meshes[r].draw_first + res.meshes[r].draw_count; ++d) {
                    if (finest) fine_materials.insert(res.draws[d].material_index);
                    else level.other_look |= !fine_materials.contains(res.draws[d].material_index);
                    const std::vector<std::array<float, 3>> places = finest ? std::vector<std::array<float, 3>>{} : places_of(source, level, r, d);
                    for (const u32 corner : places.empty() ? std::vector<u32>{} : level.facts.at({r, d}).mesh.corners) corners.push_back(places[corner]);
                }
            double farthest = 0;
            for (std::size_t i = 0; i < model.shape.size() && !corners.empty(); i += step) {
                const std::array<float, 3> at{static_cast<float>(model.shape[i][0]), static_cast<float>(model.shape[i][1]), static_cast<float>(model.shape[i][2])};
                double                     nearest = std::numeric_limits<double>::max();
                for (std::size_t c = 0; c < corners.size(); c += 3)
                    nearest = std::min(nearest, codecs::point_triangle_distance2(at.data(), corners[c].data(), corners[c + 1].data(), corners[c + 2].data()));
                farthest = std::max(farthest, nearest);
            }
            level.strays = static_cast<float>(std::sqrt(farthest));
        }
    }

    static std::vector<Point> shape_of(const SourceModel& source, const Model& model) {
        constexpr std::size_t        kPoints = 300;
        const codecs::MeshResource&  res = source.image.resource;
        const Level&                 finest = model.levels.front();
        std::vector<Point>           all, out;
        for (u32 r = finest.first_row; r < finest.first_row + finest.rows; ++r)
            for (u32 d = res.meshes[r].draw_first; d < res.meshes[r].draw_first + res.meshes[r].draw_count; ++d)
                for (const std::array<float, 3>& at : places_of(source, finest, r, d)) all.push_back({at[0], at[1], at[2]});
        const std::size_t step = all.size() / kPoints + 1;
        for (std::size_t i = 0; i < all.size(); i += step) out.push_back(all[i]);
        return out;
    }

    static void read_draws(const SourceModel& source, Model& out) {
        const codecs::MeshResource& res = source.image.resource;
        std::vector<LevelDraw>      finest;
        for (Level& level : out.levels) {
            std::vector<LevelDraw> draws;
            bool                   whole = true;
            for (u32 r = level.first_row; r < level.first_row + level.rows; ++r)
                for (u32 d = res.meshes[r].draw_first; d < res.meshes[r].draw_first + res.meshes[r].draw_count; ++d) {
                    DrawFacts& facts = level.facts[{r, d}];
                    facts.state = draw_state(source, r, d);
                    if (!facts.state.empty()) facts.mesh = used_mesh(source, r, d);
                    whole &= !facts.mesh.vertices.empty();
                    draws.push_back({r, d, &facts.mesh});
                }
            if (!whole) continue;
            if (finest.empty()) finest = std::move(draws);
            else harden_edges(source, finest, draws);
        }
        for (Level& level : out.levels)
            for (auto& [at, facts] : level.facts) {
                const codecs::MeshVertexBuffer& vb = res.vertex_buffers[res.meshes[at.first].vertex_buffer];
                u32                             vertex_bytes = 0;
                for (u32 s = 0; s < 4; ++s) vertex_bytes += vb.vertex_size(s);
                facts.bytes = static_cast<u32>(facts.mesh.vertices.size() * vertex_bytes + facts.mesh.corners.size() * sizeof(u16));
            }
    }

    // Glass and the like must be drawn back to front, object by object. Light that only adds up may come in any order.
    void judge_material(u64 name, Model& model) const {
        const std::optional<std::vector<u8>> bytes = asset({material_type(), name});
        codecs::MaterialReader               reader;
        std::string                          error;
        if (!bytes || !reader.decode(*bytes, error)) {
            model.kept = KeptReason::Undecodable;
            return;
        }
        const codecs::MaterialResource&               material = reader.resource();
        const std::optional<codecs::EngineBlendState> blend = codecs::engine_blend_state(material.blend_mode);
        const bool adds = blend && blend->enable && blend->op == codecs::kEngineBlendAdd && blend->dst == codecs::kEngineBlendOne;
        const bool solid = blend && !blend->enable && !codecs::material_type_is_transparent(material.material_type);
        model.sorted.push_back(!adds && !solid);
    }

    // Every mesh row of the level can be transformed, and a lit prop has baked light for each: without it a mesh is black.
    bool can_draw(const Prop& p, const Level& level) const {
        const codecs::MeshResource& res = p.model->source->image.resource;
        for (u32 r = level.first_row; r < level.first_row + level.rows; ++r) {
            const codecs::MeshRow& mesh = res.meshes[r];
            if (p.lit) {
                const codecs::StaticInstanceMesh* span = codecs::find_lightmap_mesh(statics_, codecs::lightmap_mesh_key(p.actor, r));
                if (span == nullptr || span->lightmap_vertex_count != res.vertex_buffers[mesh.vertex_buffer].vertex_count) return false;
            }
            for (u32 d = mesh.draw_first; d < mesh.draw_first + mesh.draw_count; ++d)
                if (level.facts.at({r, d}).mesh.vertices.empty()) return false;
        }
        return true;
    }

    const DrawMesh& mesh_of(const Unit& u) const { return level_of(props_[u.prop]).facts.at({u.mesh_row, u.draw}).mesh; }

    std::vector<u8> group_key(const Prop& p, const Unit& unit) const {
        std::vector<u8>        key = p.look;
        append_bytes(key, p.volume);
        const std::vector<u8>& state = level_of(p).facts.at({unit.mesh_row, unit.draw}).state;
        key.insert(key.end(), state.begin(), state.end());
        append_bytes(key, statics_.shadersets.at(std::size_t{p.asset->first_shaderset} + p.model->source->image.resource.draws[unit.draw].shaderset_index));
        return key;
    }

    std::vector<Units> group_units() {
        std::vector<Units>               out;
        std::map<std::vector<u8>, Units> buckets;   // by key. Reflections don't count: no shader of the Quest game reads them
        for (u32 i = 0; i < props_.size(); ++i) {
            const Prop& p = props_[i];
            if (p.kept) continue;
            const Level&                level = level_of(p);
            const codecs::MeshResource& res = p.model->source->image.resource;
            for (u32 r = level.first_row; r < level.first_row + level.rows; ++r) {
                const codecs::MeshRow& mesh = res.meshes[r];
                std::array<double, 3>  middle;
                for (int k = 0; k < 3; ++k) middle[k] = 0.5 * (double(mesh.aabb_min[k]) + mesh.aabb_max[k]);
                middle = p.world.point(middle);
                for (u32 d = mesh.draw_first; d < mesh.draw_first + mesh.draw_count; ++d) {
                    const DrawFacts& facts = level.facts.at({r, d});
                    const Unit unit{i, r, d, static_cast<u32>(facts.mesh.vertices.size()), static_cast<u32>(facts.mesh.corners.size() / 3), facts.bytes * (p.volume_lit ? 2 : 1),
                                    {static_cast<float>(middle[0]), static_cast<float>(middle[1]), static_cast<float>(middle[2])}};
                    if (has_extra_shaders(res.draws[d]) || (p.model->sorted[res.draws[d].material_index] && !join_see_through_)) out.push_back({unit});
                    else buckets[group_key(p, unit)].push_back(unit);
                }
            }
        }
        for (auto& [key, units] : buckets) split(std::move(units), out);
        return out;
    }

    // Cuts a group where the triangles hidden pay for the extra draw, and wherever the vertex limit demands it.
    void split(Units units, std::vector<Units>& out) const {
        u64   vertices = 0;
        Cells all = no_cells();
        for (const Unit& u : units) {
            vertices += u.vertices;
            join(all, props_[u.prop].cells);
        }
        const bool  forced = vertices > opt_.max_vertices;
        const i64   draw_cost = opt_.triangles_per_draw, total = static_cast<i64>(triangles_of(units));
        const i64   whole = i64{count_of(all)} * (total + draw_cost);
        i64         best = forced ? std::numeric_limits<i64>::min() : 0;
        u64         best_balance = 0;
        std::size_t best_at = 0;
        Units       best_order;
        for (int axis = 0; axis < 3 && units.size() > 1; ++axis) {
            Units order = units;
            std::ranges::stable_sort(order, {}, [axis](const Unit& u) { return u.centre[axis]; });
            std::vector<u32> seen_right(order.size());
            Cells            seen = no_cells();
            for (std::size_t i = order.size(); i-- > 0;) {
                join(seen, props_[order[i].prop].cells);
                seen_right[i] = count_of(seen);
            }
            seen = no_cells();
            i64         left = 0;
            u64         left_vertices = 0;
            std::size_t axis_best = 0;
            for (std::size_t i = 1; i < order.size(); ++i) {
                join(seen, props_[order[i - 1].prop].cells);
                left += order[i - 1].triangles;
                left_vertices += order[i - 1].vertices;
                const i64 gain = whole - i64{count_of(seen)} * (left + draw_cost) - i64{seen_right[i]} * (total - left + draw_cost);
                const u64 balance = std::min(left_vertices, vertices - left_vertices);
                if (gain > best || (forced && gain == best && balance > best_balance)) {
                    best = gain;
                    best_balance = balance;
                    axis_best = i;
                }
            }
            if (axis_best == 0) continue;
            best_at = axis_best;
            best_order = std::move(order);
        }
        if (best_at == 0) {
            out.push_back(std::move(units));
            return;
        }
        const auto cut = best_order.begin() + static_cast<std::ptrdiff_t>(best_at);
        split(Units(best_order.begin(), cut), out);
        split(Units(cut, best_order.end()), out);
    }

    // Groups the draws, lowering the detail of the heaviest members while the busiest cell holds too many triangles or draws.
    void plan() {
        do {
            check_cancel();
            group();
        } while (lower_detail());
    }

    void group() {
        std::vector<Units> groups = group_units();
        // Drawn at a coarser level or much simpler, a prop gets a new model even alone.
        for (Prop& p : props_) p.merged = !p.kept && (p.usable[p.level] != 0 || much_simpler(*p.model));
        for (Units& group : groups) {
            std::ranges::sort(group, {}, [](const Unit& u) { return std::tuple(u.prop, u.mesh_row, u.draw); });
            if (group.size() > 1)
                for (const Unit& u : group) props_[u.prop].merged = true;
        }
        joined_.clear();
        std::map<u32, Joined> remainders;   // the draws a merged prop shares with nobody: one model, a row for each
        std::map<i64, Joined> new_lights;   // a model has one light volume, so all draws of a new one make one model
        for (Units& group : groups) {
            const u32 prop = group.front().prop;
            if (!props_[prop].merged) continue;
            const i64 volume = props_[prop].volume;
            Joined&   j = volume <= kNewVolume ? new_lights[volume] : group.size() == 1 ? remainders[prop] : joined_.emplace_back();
            j.volume = volume;
            for (const Unit& u : group) j.members.insert(u.prop);
            j.rows.push_back(std::move(group));
        }
        for (auto& [prop, rest] : remainders) joined_.push_back(std::move(rest));
        for (auto& [volume, all] : new_lights) joined_.push_back(std::move(all));
    }

    // Only for a model without coarser levels: alone, one that has them is better left to change level with the distance.
    static bool much_simpler(const Model& model) {
        constexpr u32 kWorthIt = 1000;   // triangles
        const Level&  finest = model.levels.front();
        return std::ranges::count(model.levels, false, &Level::made) == 1 && finest.triangles - finest.joined_triangles >= std::max(kWorthIt, finest.triangles / 4);
    }

    Load load(bool merged) const {
        Load       out{std::vector<u32>(cell_count_), std::vector<u64>(cell_count_)};
        const auto add = [&](const Cells& cells, std::size_t draws, u64 triangles) {
            for (u32 c = 0; c < cell_count_; ++c) {
                if (!counted_[c] || !shows(cells, c)) continue;
                out.draws[c] += static_cast<u32>(draws);
                out.triangles[c] += triangles;
            }
        };
        for (const Prop& p : props_)
            if (!(merged && p.merged) && p.model != nullptr && !p.model->levels.empty()) add(p.cells, p.model->levels[0].draws, p.model->levels[0].triangles);
        if (!merged) return out;
        for (const Joined& j : joined_) {
            u64 triangles = 0;
            for (const Units& row : j.rows) triangles += triangles_of(row);
            add(cells_of(j), j.rows.size(), triangles);
        }
        return out;
    }

    Cells cells_of(const Joined& j) const {
        Cells cells = no_cells();
        for (const u32 m : j.members) join(cells, props_[m].cells);
        return cells;
    }

    // Takes detail from what the most loaded cell shows, first to bring its triangles under the target, then its draws.
    // False when both fit or nothing coarser is left.
    bool lower_detail() {
        const Load now = load(true);
        const auto heaviest = std::ranges::max_element(now.triangles);
        const auto busiest = std::ranges::max_element(now.draws);
        if (*heaviest > opt_.cell_triangle_target && lower_triangles(static_cast<u32>(heaviest - now.triangles.begin()), *heaviest - opt_.cell_triangle_target)) return true;
        if (*busiest <= opt_.cell_draw_target) return false;
        const u32 cell = static_cast<u32>(busiest - now.draws.begin());
        if (lower_draws(cell, false) || !std::exchange(join_see_through_, true)) return true;
        return *busiest > opt_.cell_draw_limit && lower_draws(cell, true);
    }

    static const Level& level_of(const Prop& p) { return p.model->levels[p.usable[p.level]]; }

    // How much a player notices the prop at that level: its size times how far the level strays, as they look on screen from
    // the nearest place a player can get to. Other materials may change all of it. A ring or tube fills the view of the
    // player who flies through it.
    static double notice(const Prop& p, std::size_t to) {
        const Level& level = p.model->levels[p.usable[to]];
        const double strays = level.other_look ? p.size : level.strays * largest_scale(p.world), away = std::max(p.reach, kNearest);
        return p.size * strays / (away * away) * (p.around_player ? kInside : 1);
    }

    // What detail goes first: what PC, too, shows as coarse from where a player can get to; then the shape of scenery, then
    // that of what the user placed; and last the real materials, for the game's coarse levels draw one baked picture instead.
    // What the user placed keeps a shape made for kOwnFarthest until nothing else is left.
    enum class Loss : u8 { AsOnPc, Shape, OwnShape, Materials, OwnRest };
    struct Step {
        Prop*       prop{};
        std::size_t to{};
        Loss        loss{};
        double      price{};   // noticed for each triangle saved
        bool        operator>(const Step& other) const { return std::tuple(loss, price, prop) > std::tuple(other.loss, other.price, other.prop); }
    };

    // The cheapest coarser level of the prop, or nothing.
    std::optional<Step> next_step(Prop& p) const {
        std::optional<Step> best;
        const Level&        now = level_of(p);
        const bool          own = placed_.contains(p.actor);
        for (std::size_t to = p.level + 1; to < p.usable.size(); ++to) {
            const Level& level = p.model->levels[p.usable[to]];
            if (level.joined_triangles >= now.joined_triangles) continue;
            const bool rest = level.other_look || level.from * largest_scale(p.world) > kOwnFarthest;
            const Loss loss = to <= p.far ? Loss::AsOnPc : own ? (rest ? Loss::OwnRest : Loss::OwnShape) : level.other_look ? Loss::Materials : Loss::Shape;
            const Step step{&p, to, loss, std::max(0.0, notice(p, to) - notice(p, p.level)) / (now.joined_triangles - level.joined_triangles)};
            if (!best || *best > step) best = step;
        }
        return best;
    }

    // Takes steps, the least noticed for what they save first, until `over` triangles are gone.
    bool lower_triangles(std::optional<u32> cell, u64 over) {
        std::priority_queue<Step, std::vector<Step>, std::greater<>> steps;
        const auto offer = [&](Prop& p) {
            if (const std::optional<Step> step = next_step(p)) steps.push(*step);
        };
        for (Prop& p : props_)
            if (!p.kept && (!cell || shows(p.cells, *cell))) offer(p);
        const bool any = !steps.empty();
        while (!steps.empty()) {
            const Step step = steps.top();
            steps.pop();
            const u32 held = level_of(*step.prop).joined_triangles;
            step.prop->level = step.to;
            const u64 saved = held - level_of(*step.prop).joined_triangles;
            if (saved >= over) break;
            over -= saved;
            offer(*step.prop);
        }
        return any;
    }

    // A model drawn in several pieces often has a coarser level drawn in one, and copies at different levels share nothing.
    // Tries each model's coarser levels, the ones with most pieces first, and keeps those that save a draw. Only with
    // `nearer` does it take a level from closer than PC shows it.
    bool lower_draws(u32 cell, bool nearer) {
        const u32  target = nearer ? opt_.cell_draw_limit : opt_.cell_draw_target;
        const auto coarsest = [&](const Prop& p) { return std::max(p.level, nearer ? p.usable.size() - 1 : p.far); };
        std::map<u64, std::vector<Prop*>> copies;
        for (Prop& p : props_)
            if (!p.kept && shows(p.cells, cell) && coarsest(p) > p.level) copies[p.model_name].push_back(&p);
        std::vector<const std::vector<Prop*>*> models;
        for (const auto& [name, props] : copies) models.push_back(&props);
        std::ranges::stable_sort(models, std::greater{}, [](const std::vector<Prop*>* props) { return level_of(*props->front()).draws; });

        u32        draws = load(true).draws[cell];
        const auto finest = draws;
        for (const std::vector<Prop*>* props : models) {
            if (draws <= target) break;
            check_cancel();
            std::vector<std::size_t> was, most;
            for (const Prop* p : *props) {
                was.push_back(p->level);
                most.push_back(coarsest(*p));
            }
            for (std::size_t level = std::ranges::min(was) + 1; level <= std::ranges::max(most); ++level) {
                for (std::size_t i = 0; i < props->size(); ++i) (*props)[i]->level = std::min(std::max(was[i], level), most[i]);
                group();
                const u32 now = load(true).draws[cell];
                if (now < draws) {
                    draws = now;
                    break;
                }
                for (std::size_t i = 0; i < props->size(); ++i) (*props)[i]->level = was[i];
            }
        }
        group();
        return draws < finest;
    }

    // The copies of a model at one level, and the finer level that gives back most for its triangles.
    struct Raise {
        std::vector<Prop*> copies;
        std::size_t        to{};
        double             price{};
        bool               nearer{}, materials{};   // than PC shows it; and its real ones come back
        auto               order() const { return std::tuple(nearer, materials, price); }
    };

    static void find_raise(Raise& r) {
        const Prop& like = *r.copies.front();
        const auto  look = [&](std::size_t l) { return like.model->levels[like.usable[l]].other_look; };
        r.nearer = like.level > like.far;
        for (std::size_t to = like.finest; to < like.level; ++to) {
            const double more = double(like.model->levels[like.usable[to]].joined_triangles) - level_of(like).joined_triangles;
            double       price = 0;
            for (const Prop* p : r.copies) price += (notice(*p, p->level) - notice(*p, to)) / std::max(1.0, more) / static_cast<double>(r.copies.size());
            const bool materials = look(like.level) && !look(to);
            if (std::pair(materials, price) < std::pair(r.materials, r.price)) continue;
            r.to = to;
            r.price = price;
            r.materials = materials;
        }
    }

    // Detail taken for the busiest cell also goes from copies it doesn't show, such as a start room's. Gives back what keeps
    // every cell within the limits: real materials first, then shape, each where a player notices most for its triangles.
    void raise_detail() {
        const Load was_load = load(true);
        const u32  most_draws = std::max(opt_.cell_draw_target, std::ranges::max(was_load.draws));
        const u64  most_triangles = std::max<u64>(opt_.cell_triangle_target, std::ranges::max(was_load.triangles)), most_bytes = std::max(opt_.max_scenery_bytes, scenery_bytes());
        std::set<std::pair<u64, std::size_t>> settled;   // models and levels of which no more copies fit
        while (true) {
            check_cancel();
            std::map<std::tuple<u64, std::size_t, bool>, Raise> raises;
            for (Prop& p : props_)
                if (!p.kept && p.level > p.finest && !settled.contains({p.model_name, p.level})) raises[{p.model_name, p.level, p.level > p.far}].copies.push_back(&p);
            if (raises.empty()) break;
            for (auto& [name, r] : raises) find_raise(r);
            Raise& best = std::ranges::max_element(raises, {}, [](const auto& entry) { return entry.second.order(); })->second;
            std::ranges::stable_sort(best.copies, std::greater{}, [](const Prop* p) { return notice(*p, p->level); });
            const std::size_t was = best.copies.front()->level;
            const auto        fits = [&](std::size_t count) {   // with that many copies raised
                for (std::size_t i = 0; i < best.copies.size(); ++i) best.copies[i]->level = i < count ? best.to : was;
                group();
                const Load now = load(true);
                return std::ranges::max(now.draws) <= most_draws && std::ranges::max(now.triangles) <= most_triangles && scenery_bytes() <= most_bytes;
            };
            if (fits(best.copies.size())) continue;
            settled.emplace(best.copies.front()->model_name, was);
            std::size_t fit = 0, over = best.copies.size();
            while (over - fit > 1) {
                const std::size_t half = (fit + over) / 2;
                (fits(half) ? fit : over) = half;
            }
            fits(fit);
        }
        group();
    }

    // The bytes of the models `drawn` objects need, each held once however many draw it.
    template <typename Drawn>
    std::map<u64, u64> models_of(Drawn drawn) const {
        std::map<u64, u64> held;
        for (const Prop& p : props_) {
            if (p.model == nullptr || !drawn(p)) continue;
            held.emplace(p.model_name, p.model->bytes);
            held.emplace(p.drawn_name, p.model->bytes);
        }
        return held;
    }
    std::map<u64, u64> models_left() const {
        return models_of([](const Prop& p) { return !p.merged; });
    }

    u64 scenery_bytes() const {
        u64 bytes = 0;
        for (const auto& [name, size] : models_left()) bytes += size;
        for (const Joined& j : joined_)
            for (const Units& row : j.rows)
                for (const Unit& u : row) bytes += u.bytes;
        return bytes;
    }

    // Copies of an object share one mesh until they are joined, so joining many can cost more memory than a headset has.
    // Over the limit, detail goes first and then copies go back to sharing. True when the plan must be made again.
    bool trim_memory() {
        const u64 held = scenery_bytes();
        if (held <= opt_.max_scenery_bytes) return false;
        const u64 over = held - opt_.max_scenery_bytes;
        u64       triangles = 0;
        for (const Joined& j : joined_)
            for (const Units& row : j.rows) triangles += triangles_of(row);
        return lower_triangles(std::nullopt, triangles * over / held + 1) || share_copies(over);
    }

    // The models that free the most memory for each draw added go first.
    bool share_copies(u64 over) {
        struct Copies {
            std::vector<Prop*> props;
            u64                bytes{};   // all of them, joined
        };
        std::map<u64, Copies> copies;
        for (Prop& p : props_)
            if (p.merged) copies[p.drawn_name].props.push_back(&p);
        for (const Joined& j : joined_)
            for (const Units& row : j.rows)
                for (const Unit& u : row) copies[props_[u.prop].drawn_name].bytes += u.bytes;
        std::vector<Copies*> heaviest;
        for (auto& [model, c] : copies) heaviest.push_back(&c);
        std::ranges::stable_sort(heaviest, std::greater{}, [](const Copies* c) { return c->bytes / (c->props.size() * c->props.front()->model->levels[0].draws); });

        const std::map<u64, u64> left = models_left();
        bool                     any = false;
        for (Copies* c : heaviest) {
            const Prop& like = *c->props.front();
            const u64   each = c->bytes / c->props.size(), whole = left.contains(like.drawn_name) ? 0 : like.model->bytes * (like.volume_lit ? 2 : 1);
            const u64   count = std::min<u64>(c->props.size(), (over + whole + each - 1) / each);
            if (count * each <= whole) continue;
            std::ranges::stable_sort(c->props, {}, [](const Prop* p) { return count_of(p->cells); });
            for (u64 i = 0; i < count; ++i) c->props[i]->kept = KeptReason::SharesMesh;
            any = true;
            const u64 saved = count * each - whole;
            if (saved >= over) break;
            over -= saved;
        }
        return any;
    }

    // A new model hangs on one of its own members or, when each of those already carries one, joins the first member's.
    void assign_hosts() {
        std::map<u32, std::size_t> hosted;
        std::vector<Joined>        out;
        for (Joined& j : joined_) {
            const auto free = std::ranges::find_if(j.members, [&](u32 m) { return !hosted.contains(m); });
            if (free != j.members.end()) {
                j.host = *free;
                hosted.emplace(j.host, out.size());
                out.push_back(std::move(j));
                continue;
            }
            Joined& into = out[hosted.at(*j.members.begin())];
            for (Units& row : j.rows) into.rows.push_back(std::move(row));
            into.members.insert(j.members.begin(), j.members.end());
        }
        joined_ = std::move(out);
    }

    // False when a model could not be built: its members were set apart and the plan must be made again.
    bool build_models() {
        built_.assign(joined_.size(), std::nullopt);
        in_parallel(joined_.size(), [&](std::size_t i) {
            if (cancelled()) return;
            const Joined&                         j = joined_[i];
            const Affine                          to_host = inverse(props_[j.host].world);
            std::map<u32, Affine>                 placed;
            std::vector<std::vector<JoinedPiece>> rows;
            for (const u32 m : j.members) placed.emplace(m, to_host * props_[m].world);
            for (const Units& units : j.rows) {
                std::vector<JoinedPiece>& row = rows.emplace_back();
                for (const Unit& u : units) row.push_back({&*props_[u.prop].model->source, u.mesh_row, u.draw, &mesh_of(u), u.prop == j.host ? nullptr : &placed.at(u.prop)});
            }
            Result<JoinedModel> model = join_model(rows);
            if (model.ok()) built_[i] = std::move(model.value());
        });
        check_cancel();
        bool all = true;
        for (std::size_t i = 0; i < joined_.size(); ++i) {
            if (built_[i]) continue;
            all = false;
            for (const u32 m : joined_[i].members) props_[m].kept = KeptReason::Undecodable;
        }
        return all;
    }

    // One volume lights a whole model, so joining may move that choice, for the joined models and for copies left separate.
    bool volumes_stay() {
        bool all = true;
        const auto set_apart = [&](const Joined& j) {
            for (const u32 m : j.members) props_[m].kept = KeptReason::OwnLighting;
            all = false;
        };
        volumes_.drop_added();
        volume_of_.clear();
        std::vector<std::pair<Point, i64>> centres(joined_.size());   // of each joined model, and the volume it must get
        for (std::size_t i = 0; i < joined_.size(); ++i) {
            const Joined& j = joined_[i];
            if (!props_[j.host].volume_lit) continue;
            centres[i] = {centre_of(i), j.volume};
            if (j.volume <= kNewVolume) volume_of_[j.volume] = centres[i].second = add_volume(j, centres[i].first);
        }
        for (std::size_t i = 0; i < joined_.size(); ++i)
            if (props_[joined_[i].host].volume_lit && (centres[i].second == kNoVolume || volumes_.at(centres[i].first) != centres[i].second)) set_apart(joined_[i]);
        return keep_choice_of_copies() && all;
    }

    // Copies left separate share one volume too. Where joining the others would move the game's choice, the farthest of those
    // stay separate as well, until it is the choice of the PC game again.
    bool keep_choice_of_copies() {
        bool all = true;
        for (const auto& [model, copies] : copies_by_model()) {
            std::vector<Prop*> joined;
            std::set<Prop*>    left;
            for (Prop* p : copies) {
                if (p->merged) joined.push_back(p);
                else left.insert(p);
            }
            while (!left.empty() && !joined.empty()) {
                const Point middle = sphere_around(copies, [&](Prop* p) { return left.contains(p); })->centre;
                if (volumes_.at(middle) == joined.front()->picked) break;
                const auto farthest = std::ranges::max_element(joined, {}, [&](const Prop* p) {
                    const Point at = sphere_of_prop(*p).centre;
                    return std::hypot(at[0] - middle[0], at[1] - middle[1], at[2] - middle[2]);
                });
                (*farthest)->kept = KeptReason::OwnLighting;
                left.insert(*farthest);
                joined.erase(farthest);
                all = false;
            }
        }
        return all;
    }

    Point centre_of(std::size_t joined) const {
        codecs::MeshResourceReader reader;
        std::string                error;
        require(reader.decode_header(built_[joined]->blobs.header, error), "a merged model does not read back");
        return sphere_of(reader.resource(), props_[joined_[joined].host].world).centre;
    }

    // A small volume around the middle of a joined model, so that no other object picks it. Outside the level's own volumes
    // it would be the nearest one for everything around it.
    i64 add_volume(const Joined& j, const Point& centre) {
        constexpr double kHalf = 0.1;   // metres
        LightRange       light;
        for (const u32 m : j.members) light.add(props_[m].light);
        Point lo = centre, hi = centre;
        for (int k = 0; k < 3; ++k) {
            lo[k] -= kHalf;
            hi[k] += kHalf;
        }
        const i64 around = volumes_.at(centre);
        if (around == kNoVolume || !volumes_.holds(around, lo) || !volumes_.holds(around, hi)) return kNoVolume;
        return volumes_.add(lo, hi, light.middle());
    }

    u64 model_name(std::size_t i) const { return rad_hash_seeded(level_, "_merged_" + std::to_string(i + 1)); }
    u64 volume_copy_name(std::size_t i) const { return rad_hash_seeded(model_name(i), "_volume_lit"); }

    void replace(ResourceTypeHash type, std::vector<u8> bytes) { edits_[{static_cast<u64>(type), level_}] = std::move(bytes); }

    void edit_placements() {
        std::set<u64>              merged_actors, own_spans, placed, replaced, volume_models;
        std::map<u64, std::size_t> host_of;   // host actor -> its joined model
        for (const Prop& p : props_) {
            if (!p.merged) {
                placed.insert({p.model_name, p.drawn_name});
                if (p.volume_lit) volume_models.insert(p.model_name);
                continue;
            }
            merged_actors.insert(p.actor);
            replaced.insert({p.model_name, p.drawn_name});
            for (u32 r = 0; r < p.model->source->image.resource.meshes.size(); ++r) own_spans.insert(codecs::lightmap_mesh_key(p.actor, r));
        }
        for (std::size_t i = 0; i < joined_.size(); ++i) host_of.emplace(props_[joined_[i].host].actor, i);
        clear_bounds(host_of);
        const std::unordered_map<u64, u32> slot_of = edit_model_table(merged_actors, host_of);

        codecs::StaticInstanceResource out = statics_;
        std::erase_if(out.meshes, [&](const codecs::StaticInstanceMesh& m) { return own_spans.contains(m.bake_id); });
        std::erase_if(out.instances, [&](const StaticInstance& i) { return merged_actors.contains(i.actor); });
        std::erase_if(out.actor_set, [&](u64 actor) { return merged_actors.contains(actor) && !host_of.contains(actor); });
        std::erase_if(out.resource_map, [&](const codecs::KeyValue64& e) { return replaced.contains(e.key) && !volume_models.contains(e.key); });
        std::set<u64> remapped;
        for (const codecs::KeyValue64& entry : out.resource_map) remapped.insert(entry.key);
        std::erase_if(out.assets, [&](const codecs::StaticInstanceAsset& a) { return replaced.contains(a.model) && !placed.contains(a.model) && !remapped.contains(a.model); });

        const std::span<const u8> old_pool = level_row(codecs::lightmap_uv_emitter().type);
        std::vector<u8>           pool(old_pool.begin(), old_pool.end());
        for (std::size_t i = 0; i < joined_.size(); ++i) {
            const Joined&  j = joined_[i];
            const Prop&    host = props_[j.host];
            StaticInstance instance = host.instance;
            instance.asset_word = probe_of(j);
            out.instances.push_back(instance);
            codecs::StaticInstanceAsset model{model_name(i), static_cast<u32>(out.shadersets.size()), 0, host.asset->lightmap_page};
            if (host.volume_lit) {
                out.resource_map.push_back({model_name(i), volume_copy_name(i)});
                edits_[{model_type(), volume_copy_name(i)}] = built_[i]->blobs.header;
                edits_[{kModelGpuType, volume_copy_name(i)}] = built_[i]->blobs.gpu;
            }
            for (u32 r = 0; r < j.rows.size(); ++r) {
                if (props_[j.rows[r].front().prop].lit) codecs::put_lightmap_mesh(out, join_lightmap(codecs::lightmap_mesh_key(host.actor, r), j.rows[r], old_pool, pool));
            }
            for (const auto& [joined_row, source_row] : built_[i]->shaderset_source)
                out.shadersets.push_back(statics_.shadersets.at(std::size_t{props_[j.rows[joined_row].front().prop].asset->first_shaderset} + source_row));
            model.shaderset_row_count = static_cast<u32>(built_[i]->shaderset_source.size());
            out.assets.push_back(model);
            if (host.volume_lit) {
                model.model = volume_copy_name(i);
                out.assets.push_back(model);
            }
            edits_[{model_type(), model_name(i)}] = std::move(built_[i]->blobs.header);
            edits_[{kModelGpuType, model_name(i)}] = std::move(built_[i]->blobs.gpu);
        }

        // The game binary-searches these tables by signed key.
        std::ranges::sort(out.assets, {}, [](const codecs::StaticInstanceAsset& a) { return static_cast<i64>(a.model); });
        std::ranges::sort(out.instances, {}, [](const StaticInstance& i) { return static_cast<i64>(i.actor); });
        std::ranges::sort(out.resource_map, {}, [](const codecs::KeyValue64& e) { return static_cast<i64>(e.key); });
        std::vector<codecs::KeyValue64> shadersets;
        for (codecs::StaticInstanceAsset& a : out.assets) {
            const auto from = out.shadersets.begin() + a.first_shaderset;
            a.first_shaderset = static_cast<u32>(shadersets.size());
            shadersets.insert(shadersets.end(), from, from + a.shaderset_row_count);
        }
        out.shadersets = std::move(shadersets);
        for (StaticInstance& i : out.instances) i.model_slot = slot_of.at(i.actor);
        out.lightmap_uv_bytes = pool.size();
        replace(codecs::static_instance_emitter().type, need(codecs::encode_static_instance_resource(out), "the static prop table"));
        if (pool.size() != old_pool.size()) replace(codecs::lightmap_uv_emitter().type, std::move(pool));
    }

    // Bounds an import states cover its own model only. Without them the game takes the merged model's.
    void clear_bounds(const std::map<u64, std::size_t>& host_of) {
        for (const auto& [name, fields] : {std::pair{"CLevelAABBCRWin10", std::vector{"box.b", "box.t"}}, {"CBoundingSphereCRWin10", {"centerx", "centery", "centerz", "radius"}}}) {
            Table bounds = table(name);
            bool  changed = false;
            for (ComponentRecord& row : bounds.rows.records) {
                if (!host_of.contains(static_cast<u64>(row.owner))) continue;
                for (const char* field : fields) {
                    const FieldId id = codecs::record_field_id(bounds.emitter->system, field).value();
                    auto&         value = std::ranges::find(row.fields, id, [](const auto& held) { return held.first; })->second.v;
                    const auto    clear = [&](const auto& zero) {
                        const auto* held = std::get_if<std::decay_t<decltype(zero)>>(&value);
                        if (held == nullptr || std::memcmp(held, &zero, sizeof zero) == 0) return;
                        value = zero;
                        changed = true;
                    };
                    clear(Vec3{});
                    clear(f32{});
                }
            }
            if (changed) replace(bounds.emitter->type, need(codecs::author_cr_table(*bounds.emitter, bounds.rows), "a bounds table"));
        }
    }

    // Copies the members' baked light, vertex for vertex, into one run at the end of `pool`.
    codecs::StaticInstanceMesh join_lightmap(u64 key, const Units& units, std::span<const u8> old_pool, std::vector<u8>& pool) const {
        codecs::StaticInstanceMesh out{key, static_cast<u32>(pool.size() / codecs::kLightmapUvBytes), 0};
        for (const Unit& u : units) {
            const Prop&                       p = props_[u.prop];
            const codecs::StaticInstanceMesh* span = codecs::find_lightmap_mesh(statics_, codecs::lightmap_mesh_key(p.actor, u.mesh_row));
            const codecs::MeshDraw&           draw = p.model->source->image.resource.draws[u.draw];
            const std::size_t                 first = std::size_t{span->first_lightmap_vertex} + draw.first_vertex;
            require((first + draw.vertex_count) * codecs::kLightmapUvBytes <= old_pool.size(), "a lightmap span lies outside its table");
            for (const u32 v : mesh_of(u).vertices) {
                const std::span<const u8> uv = old_pool.subspan((first + v) * codecs::kLightmapUvBytes, codecs::kLightmapUvBytes);
                pool.insert(pool.end(), uv.begin(), uv.end());
            }
            out.lightmap_vertex_count += u.vertices;
        }
        return out;
    }

    // The component table keeps one row per prop still drawn, in the old order. Returns each one's new slot.
    std::unordered_map<u64, u32> edit_model_table(const std::set<u64>& merged_actors, const std::map<u64, std::size_t>& host_of) {
        std::vector<ComponentRecord> records;
        std::unordered_map<u64, u32> slot_of;
        for (std::size_t r = 0; r < models_table_.rows.records.size(); ++r) {
            ComponentRecord row = std::move(models_table_.rows.records[r]);
            const u64       actor = static_cast<u64>(row.owner);
            const auto      host = host_of.find(actor);
            if (merged_actors.contains(actor) && host == host_of.end()) continue;
            if (host != host_of.end()) models_table_.set(row, "asset", static_cast<Symbol64>(model_name(host->second)));
            row.slot = static_cast<u32>(records.size());
            slot_of.emplace(actor, row.slot);
            slot_source_.push_back(static_cast<u32>(r));
            records.push_back(std::move(row));
        }
        models_table_.rows.records.clear();
        const CrEmitter&                emitter = *models_table_.emitter;
        std::vector<codecs::RowFields*> fields;
        for (ComponentRecord& row : records) fields.push_back(&row.fields);
        const model::OpaqueBody state = need(codecs::repool(emitter, codecs::table_meta_to_body(emitter, models_table_.rows), fields), "the static model table");
        models_table_.rows = need(codecs::table_meta_from_body(emitter, state), "the static model table");
        models_table_.rows.records = std::move(records);
        replace(emitter.type, need(codecs::author_cr_table(emitter, models_table_.rows), "the static model table"));
        return slot_of;
    }

    // The reflection probe most of the group's triangles use.
    u16 probe_of(const Joined& j) const {
        std::map<u16, u64> triangles;
        for (const Units& row : j.rows)
            for (const Unit& u : row) triangles[props_[u.prop].instance.asset_word] += u.triangles;
        return std::ranges::max_element(triangles, {}, [](const auto& entry) { return entry.second; })->first;
    }

    void edit_visibility() {
        if (!visibility_) return;
        codecs::VisibilityResource seen = *visibility_;
        const u32                  base = seen.categories[codecs::kStaticInstanceCategory].offset;
        const std::size_t          words = std::max<std::size_t>(seen.string_words, 1);
        const auto                 shown = [](const std::vector<u32>& bits, std::size_t at, u32 bit) { return (bits[at + bit / 32] >> (bit % 32) & 1) != 0; };
        // A host shows where any member of its model did, which may leave out the host's own old place.
        for (const Joined& j : joined_) {
            const u32 host = base + static_cast<u32>(props_[j.host].row);
            for (const auto strings : {&codecs::VisibilityResource::bits, &codecs::VisibilityResource::shadow_bits, &codecs::VisibilityResource::cascade_bits}) {
                const std::vector<u32>& was = (*visibility_).*strings;
                std::vector<u32>&       now = seen.*strings;
                for (std::size_t at = 0; at + words <= was.size(); at += words) {
                    const bool any = std::ranges::any_of(j.members, [&](u32 m) { return shown(was, at, base + static_cast<u32>(props_[m].row)); });
                    const u32  mask = 1u << (host % 32);
                    now[at + host / 32] = any ? now[at + host / 32] | mask : now[at + host / 32] & ~mask;
                }
            }
        }
        codecs::VisibilityRemap remap;
        remap.instance_source.assign(slot_source_.begin(), slot_source_.end());
        replace(codecs::visibility_emitter().type, codecs::encode_visibility_resource(codecs::remap_visibility(seen, remap)));
    }

    void edit_light() {
        if (volumes_.added() == 0) return;
        LightVolumes::Written written = need(volumes_.write(level_), "the light volumes");
        replace(codecs::scene_emitter().type, std::move(written.scene));
        for (LightVolumes::Texture& t : written.textures) {
            edits_[{type_of(kTextureTypes[0]), t.name}] = std::move(t.resource);
            edits_[{type_of(kTextureTypes[1]), t.name}] = std::move(t.gpu);
            load_list_.emplace_back(type_of(kTextureTypes[0]), t.name);
        }
    }

    // The old models leave the map, unless another row still names one: a moving object may draw the same model.
    void drop_unused_models() {
        std::set<u64> gone;
        for (const Prop& p : props_)
            if (p.merged) gone.insert({p.model_name, p.drawn_name});
        for (const auto& [name, size] : models_left()) gone.erase(name);
        const std::vector<u64>              ids(gone.begin(), gone.end());
        const IdScan                        scan(ids);
        std::vector<const std::vector<u8>*> edited;
        for (const auto& [key, bytes] : edits_)
            if (key.first != kModelGpuType) edited.push_back(&bytes);
        std::vector<std::set<u64>> found(rows_.size() + edited.size());
        in_parallel(found.size(), [&](std::size_t i) {
            const bool old = i < rows_.size();
            if (old && (rows_[i].key.first == kModelGpuType || edits_.contains(rows_[i].key))) return;
            scan.scan(old ? rows_[i].bytes : std::span<const u8>(*edited[i - rows_.size()]), [&](u64 id) { found[i].insert(id); });
        });
        for (const std::set<u64>& named : found)
            for (const u64 name : named) gone.erase(name);

        const auto is_gone = [&](const AssetKey& key) { return (key.first == model_type() || key.first == kModelGpuType) && gone.contains(key.second); };
        for (const Row& row : rows_)
            if (is_gone(row.key)) removed_.insert(row.key);
        const bool lists_gpu = std::ranges::any_of(load_list_, [](const AssetKey& key) { return key.first == kModelGpuType; });
        std::erase_if(load_list_, is_gone);
        const auto list = [&](u64 name) {
            load_list_.emplace_back(model_type(), name);
            if (lists_gpu) load_list_.emplace_back(kModelGpuType, name);
        };
        for (std::size_t i = 0; i < joined_.size(); ++i) {
            list(model_name(i));
            if (props_[joined_[i].host].volume_lit) list(volume_copy_name(i));
        }
    }

    Package seal() {
        BuilderState builder;
        SpecId       model_layout{};
        for (const Row& row : rows_) {
            if (row.key.first == model_type()) model_layout = row.layout;
            if (!removed_.contains(row.key) && !edits_.contains(row.key))
                builder.artifacts.push_back({static_cast<ResourceTypeHash>(row.key.first), static_cast<ResourceNameHash>(row.key.second), row.layout, {row.bytes.begin(), row.bytes.end()}});
        }
        for (auto& [key, bytes] : edits_) {
            const auto   was = row_at_.find(key);
            const SpecId layout = was != row_at_.end() ? rows_[was->second].layout : key.first == model_type() ? model_layout : SpecId{};
            builder.artifacts.push_back({static_cast<ResourceTypeHash>(key.first), static_cast<ResourceNameHash>(key.second), layout, std::move(bytes)});
        }
        return need(seal_package(builder), "the merged map");
    }

    // Reads the written rows back and checks what the game takes for granted.
    void verify(const Package& merged) const {
        std::map<AssetKey, std::span<const u8>> rows;
        std::size_t                             at = 0;
        for (const Package::IndexEntry& e : merged.index()) {
            rows.emplace(AssetKey{static_cast<u64>(e.type), static_cast<u64>(e.name)}, merged.bytes().subspan(at, e.bytes));
            at += e.bytes;
        }
        const auto written = [&](ResourceTypeHash type) {
            const auto it = rows.find({static_cast<u64>(type), level_});
            return it == rows.end() ? std::span<const u8>{} : it->second;
        };
        const CrEmitter&                     emitter = *models_table_.emitter;
        const codecs::StaticInstanceResource table = need(codecs::decode_static_instance_resource(written(codecs::static_instance_emitter().type)), "the written static prop table");
        const Table                          models{&emitter, need(codecs::decode_cr_table(emitter, written(emitter.type)), "the written static model table")};
        require(need(codecs::misplaced_pooled_indices(emitter, models.rows), "the written model list").empty(), "a placement points at the wrong model");
        require(models.rows.records.size() == table.instances.size(), "the two static tables differ in length");
        std::unordered_map<u64, const codecs::StaticInstanceAsset*> assets;
        for (const codecs::StaticInstanceAsset& a : table.assets) {
            assets.emplace(a.model, &a);
            require(u64{a.first_shaderset} + a.shaderset_row_count <= table.shadersets.size(), "a model's shaders lie outside their table");
        }
        for (const StaticInstance& i : table.instances) {
            const ComponentRecord& row = models.rows.records.at(i.model_slot);
            require(static_cast<u64>(row.owner) == i.actor && assets.contains(models.symbol(row, "asset")), "a placement does not match its model");
        }
        std::map<u64, u64> volume_copies;
        for (const codecs::KeyValue64& e : table.resource_map) volume_copies.emplace(e.key, e.value);
        for (const StaticInstance& i : table.instances) {
            if (!std::ranges::binary_search(table.actor_set, static_cast<i64>(i.actor), {}, [](u64 actor) { return static_cast<i64>(actor); })) continue;
            const auto copy = volume_copies.find(models.symbol(models.rows.records.at(i.model_slot), "asset"));
            require(copy != volume_copies.end() && assets.contains(copy->second), "an object lit by a volume has no copy of its model");
        }
        require(table.lightmap_uv_bytes == written(codecs::lightmap_uv_emitter().type).size(), "the lightmap table's size is wrong");
        for (const codecs::StaticInstanceMesh& m : table.meshes)
            require((u64{m.first_lightmap_vertex} + m.lightmap_vertex_count) * codecs::kLightmapUvBytes <= table.lightmap_uv_bytes, "a lightmap span lies outside its table");
        if (visibility_) {
            const codecs::VisibilityResource vis = need(codecs::decode_visibility_resource(written(codecs::visibility_emitter().type)), "the written visibility data");
            require(vis.categories[codecs::kStaticInstanceCategory].count == table.instances.size(), "the visibility data does not match the placements");
        }
        in_parallel(joined_.size(), [&](std::size_t i) {
            const Joined&                j = joined_[i];
            const std::span<const u8>    header = rows.at({model_type(), model_name(i)});
            const codecs::ModelLoadFacts facts = need(codecs::model_load_facts(header), "a merged model");
            require(facts.shadersets == assets.at(model_name(i))->shaderset_row_count, "a merged model's shader count is wrong");
            codecs::MeshResourceReader reader;
            std::string                error;
            require(reader.decode(header, rows.at({kModelGpuType, model_name(i)}), error), "a merged model does not read back");
            require(reader.resource().meshes.size() == j.rows.size(), "a merged model lost a mesh");
            for (u32 r = 0; r < j.rows.size(); ++r) {
                require(reader.resource().index_buffers[r].index_count == triangles_of(j.rows[r]) * 3, "a merged model lost triangles");
                if (!props_[j.rows[r].front().prop].lit) continue;
                const codecs::StaticInstanceMesh* span = codecs::find_lightmap_mesh(table, codecs::lightmap_mesh_key(props_[j.host].actor, r));
                require(span != nullptr && span->lightmap_vertex_count == reader.resource().vertex_buffers[r].vertex_count, "a merged model's lightmap does not fit it");
            }
        });
    }

    MergeReport report_now() const {
        MergeReport report;
        for (std::size_t i = 0; i < joined_.size(); ++i) {
            const Joined& j = joined_[i];
            MergedGroup   group{"Merged mesh " + std::to_string(i + 1), props_[j.host].actor, {}, 0, 0};
            for (const u32 m : j.members) group.members.push_back(props_[m].actor);
            for (const Units& row : j.rows)
                for (const Unit& u : row) {
                    group.vertices += u.vertices;
                    group.triangles += u.triangles;
                }
            report.groups.push_back(std::move(group));
        }
        for (const Prop& p : props_) {
            const bool sorted = p.model != nullptr && std::ranges::find(p.model->sorted, true) != p.model->sorted.end();
            if (!p.merged) report.kept.emplace_back(p.actor, p.kept.value_or(sorted ? KeptReason::Transparent : KeptReason::NothingToMergeWith));
            else if (p.usable[p.level] != 0) {
                ++report.lost_detail;
                report.lost_detail_nearby += p.level > p.far;
            }
            if (!p.merged || p.volume == p.picked) continue;
            const double stops = p.volume > kNewVolume ? light_error(p, p.volume) : light_error(p, volume_of_.at(p.volume));
            report.relit.emplace_back(p.actor, static_cast<float>(stops));
        }
        report.simpler = simpler_models();
        for (const auto& [name, size] : models_of([](const Prop&) { return true; })) report.bytes_before += size;
        report.bytes_after = scenery_bytes();
        report.bytes_limit = opt_.max_scenery_bytes;
        report.triangles_limit = opt_.cell_triangle_target;
        report.joined_see_through = join_see_through_;
        report.new_volumes = static_cast<u32>(volumes_.added());
        const Load before = load(false), after = load(true);
        report.busiest_cell = static_cast<u32>(std::ranges::max_element(after.draws) - after.draws.begin());
        report.draws_before = before.draws[report.busiest_cell];
        report.draws_after = after.draws[report.busiest_cell];
        const std::ptrdiff_t heaviest = std::ranges::max_element(after.triangles) - after.triangles.begin();   // often another cell
        report.triangles_before = before.triangles[heaviest];
        report.triangles_after = after.triangles[heaviest];
        return report;
    }

    // Models the user placed that lost shape a player can see, the ones with the most triangles in the map first.
    std::vector<SimplerModel> simpler_models() const {
        std::map<u64, SimplerModel> by_model;
        for (const Prop& p : props_) {
            if (!p.merged || !placed_.contains(p.actor)) continue;
            SimplerModel& m = by_model[p.model_name];
            const u32     now = level_of(p).joined_triangles;
            if (m.copies++ == 0) m = {p.actor, 1, p.model->levels[p.usable[p.finest]].triangles, now, 0};
            m.triangles_now = std::min(m.triangles_now, now);
            m.simpler += p.level > p.far;
        }
        std::vector<SimplerModel> out;
        for (const auto& [name, m] : by_model)
            if (m.simpler != 0) out.push_back(m);
        std::ranges::stable_sort(out, std::greater{}, [](const SimplerModel& m) { return u64{m.copies} * m.triangles; });
        return out;
    }

    const Package&                                                package_;
    std::vector<AssetKey>                                         load_list_;
    u64                                                           level_;
    const MergeOptions&                                           opt_;
    std::set<u64>                                                 placed_;
    std::vector<Row>                                              rows_;
    std::map<AssetKey, std::size_t>                               row_at_;
    codecs::StaticInstanceResource                                statics_;
    Table                                                         models_table_;
    codecs::ActorTable                                            actors_;
    std::unordered_map<u64, u32>                                  actor_at_;
    std::unordered_map<u64, Placement>                            placement_of_;
    std::optional<codecs::VisibilityResource>                     visibility_;
    LightVolumes                                                  volumes_;
    std::map<i64, i64>                                            volume_of_;   // Prop::volume of a new one -> its place in volumes_
    u32                                                           cell_count_{1};
    std::vector<bool>                                             counted_;   // per cell: a player can stand there
    std::vector<Prop>                                             props_;   // by actor id
    std::map<u64, Model>                                          models_;
    std::unordered_map<u64, u64>                                  equal_material_;   // the map's own materials -> the one that stands for it
    std::vector<Joined>                                           joined_;
    bool                                                          join_see_through_{};   // still over it: see-through draws of one material join, as in stock Quest levels
    std::vector<std::optional<JoinedModel>>                       built_;
    std::vector<u32>                                              slot_source_;   // per row left, its old slot
    std::map<AssetKey, std::vector<u8>>                           edits_;
    std::set<AssetKey>                                            removed_;
};

}  // namespace

Result<MergeOutput> merge_static(const Package& package, std::span<const AssetKey> load_list, u64 level, const MergeOptions& options) {
    const auto unmerged = [&](std::string why) {
        MergeOutput out{package, {load_list.begin(), load_list.end()}, {}};
        out.report.discarded = std::move(why);
        return out;
    };
    if (!options.scripts_unbounded.empty()) return unmerged(options.scripts_unbounded);
    Merge       merge(package, load_list, level, options);
    std::string why;
    try {
        return merge.run();
    } catch (const Failure& f) {
        why = f.what;
    } catch (const std::exception& e) {
        why = e.what();
    }
    if (merge.cancelled()) return std::vector<Diagnostic>{{Severity::Blocking, "QUEST.MERGE.CANCELLED", "the export was cancelled", {}, std::nullopt}};
    return unmerged("Static objects were not merged (" + why + "). The map was exported with every object separate.");
}

}  // namespace echo::quest
