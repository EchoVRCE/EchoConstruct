#include <ui/model_lods.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <span>
#include <unordered_set>
#include <utility>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/level_table_patches.hpp>
#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/mesh_resource.hpp>
#include <echo/codecs/mesh_surgery.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/document-model/physics.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/persistence/feature_origins.hpp>
#include <echo/persistence/project.hpp>
#include <ui/app_jobs.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/feature_keys.hpp>
#include <ui/mesh_source.hpp>

namespace echo::ui {
namespace {

using Bands = std::vector<model::ModelLodBand>;

constexpr f32    kDefaultRatios[] = {0.5f, 0.25f, 0.12f};
constexpr f32    kNearestLower = 8.0f;     // metres
constexpr f32    kRadiiAway = 4.0f;
constexpr f32    kLevelStep = 1.25f;       // each level starts at least this much further out than the one before
constexpr f32    kLastStart = 0.8f;        // of the distance where the model stops being drawn
constexpr f32    kDrawnForever = 100'000.0f;
constexpr f32    kSmallestBand = 0.5f;     // metres between two borders
constexpr double kWorthALevel = 0.9;       // a level keeping more than this of the one before is left out

struct Prop {
    ActorId           actor{};
    ActorNameHash     nodeid{};
    CsNameHash        system{};
    Symbol64          instance{};
    FieldId           field{};
    model::FieldValue asset;
    Trs               pose{};
    bool              fixed{};   // a static row, with lightmap texels; false for a movable
};

Diagnostic blocking(std::string code, std::string message) { return {Severity::Blocking, std::move(code), std::move(message), {}, {}}; }

template <class T>
Result<T> refuse(std::string code, std::string message) {
    return Result<T>({blocking(std::move(code), std::move(message))});
}

std::vector<Diagnostic> issues_of(std::span<const Diagnostic> issues) { return {issues.begin(), issues.end()}; }

Status status_of(std::span<const Diagnostic> issues) { return Status(issues_of(issues)); }

bool runs_script(const model::Actor& actor) {
    static const CsNameHash script = codecs::system_of_type("CScriptCRWin10");
    return std::ranges::any_of(actor.components, [](const model::ComponentInstance& c) { return c.system == script; });
}

// The rows that place `model`: static props and movables.
std::vector<Prop> props_of(const model::Actor& actor, u64 model) {
    static const std::optional<FieldId> static_asset = codecs::record_field_id(codecs::static_instance_system(), "asset");
    static const CsNameHash             movable = codecs::system_of_type("CInstanceModelCRWin10");
    static const std::optional<FieldId> movable_asset = codecs::record_field_id(movable, "asset");
    std::vector<Prop> out;
    for (const model::ComponentInstance& comp : actor.components) {
        const bool fixed = comp.system == codecs::static_instance_system();
        if (!fixed && comp.system != movable) continue;
        const std::optional<FieldId>& field = fixed ? static_asset : movable_asset;
        if (!field) continue;
        for (const auto& [id, value] : comp.fields) {
            const auto* drawn = id == *field ? std::get_if<Symbol64>(&value.v) : nullptr;
            if (drawn == nullptr || static_cast<u64>(*drawn) != model) continue;
            out.push_back({actor.id, actor.nodeid, comp.system, comp.instance_name, id, value, actor.transform, fixed});
        }
    }
    return out;
}

const model::Resource* resource_named(const model::Document& doc, model::ResourceKind kind, u64 name) {
    for (const model::Resource& r : doc.resources)
        if (r.kind == kind && static_cast<u64>(r.name) == name) return &r;
    return nullptr;
}

const model::Resource* table_of(const model::Document& doc, std::string_view type) {
    return resource_named(doc, model::ResourceKind::Opaque, static_cast<u64>(rad_hash(type)));
}

struct Bounds {
    Vec3 lo{}, hi{};
    bool any{};
    void add(Vec3 p) {
        if (!any) lo = hi = p;
        any = true;
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
    f32 radius() const { return 0.5f * std::hypot(hi.x - lo.x, hi.y - lo.y, hi.z - lo.z); }
};

void set_ratios(ModelLods& lods) {
    const std::size_t near = lods.levels.empty() ? 0 : lods.levels.front().triangles;
    for (LodLevel& level : lods.levels) level.ratio = near == 0 ? 1.0f : std::min(1.0f, static_cast<f32>(level.triangles) / static_cast<f32>(near));
}

// The levels a decoded model file draws.
void read_levels(const codecs::MeshResource& res, ModelLods& out) {
    Bounds bounds;
    for (const u32 row : res.rows_for_distance(0.0f)) {
        const codecs::MeshRow& m = res.meshes[row];
        bounds.add({m.aabb_min[0], m.aabb_min[1], m.aabb_min[2]});
        bounds.add({m.aabb_max[0], m.aabb_max[1], m.aabb_max[2]});
    }
    out.lo = bounds.lo;
    out.hi = bounds.hi;
    out.radius = bounds.radius();
    out.levels.clear();
    const auto triangles_in = [&](u32 first, u32 span) {
        std::size_t indices = 0;
        for (u32 row = first; row < first + span && row < res.meshes.size(); ++row) {
            const codecs::MeshRow& m = res.meshes[row];
            for (u32 d = m.draw_first; d < m.draw_first + m.draw_count; ++d) indices += res.draws[d].index_count;
        }
        return indices / 3;
    };
    for (const codecs::MeshLodTier& tier : res.lod_tiers)
        if (tier.row_span != 0) out.levels.push_back({tier.near0, tier.far0, 1.0f, triangles_in(tier.first_row, tier.row_span)});
    if (out.levels.empty()) out.levels.push_back({0.0f, kDrawnForever, 1.0f, triangles_in(0, static_cast<u32>(res.meshes.size()))});
    set_ratios(out);
}

Result<ModelLods> read_model(u64 model, std::span<const u8> header, std::span<const u8> gpu) {
    codecs::MeshResourceReader reader;
    std::string                error;
    if (!reader.decode(header, gpu, error)) return refuse<ModelLods>("MODEL.LODS.READ", "This model could not be read: " + error);
    ModelLods out;
    out.model = model;
    read_levels(reader.resource(), out);
    return out;
}

// Removes the levels that hardly differ from the one before them; true when any went.
bool drop_needless_levels(Bands& bands, std::span<const std::size_t> triangles) {
    Bands       kept{bands.front()};
    std::size_t last = triangles.front();
    for (std::size_t i = 1; i < bands.size(); ++i) {
        if (triangles[i] == 0 || double(triangles[i]) > double(last) * kWorthALevel) {
            kept.back().to = bands[i].to;
            continue;
        }
        kept.push_back(bands[i]);
        last = triangles[i];
    }
    const bool any = kept.size() != bands.size();
    bands = std::move(kept);
    return any;
}

Diagnostic left_out_note(std::size_t wanted, std::size_t made) {
    const std::string text = made <= 1 ? "This model is already so simple that a lower level would look the same, so none was made."
                                       : std::to_string(made - 1) + " of " + std::to_string(wanted - 1)
                                             + " lower levels were made; the rest would hardly have fewer triangles.";
    return {Severity::Info, "MODEL.LODS.LEFT_OUT", text, {}, {}};
}

struct NewLevelMesh {
    model::MeshBody  body;
    f32              from{}, to{};
    std::vector<u32> near_submesh;
};

}  // namespace

struct LodInputs {
    u64                   model{};
    LodAsk                ask;
    std::filesystem::path corpus;
    u64                   revision{}, generation{};

    // A game model: the map's recipe for it, or none yet and the key the first one gets.
    std::optional<model::ModelEditBody> recipe;
    u64                                 new_key{};
    std::vector<Prop>                   props;
    std::size_t                         left_alone{};   // physics and scripted props, which keep the game's model
    model::Document                     tables;         // the static-instance table and the lightmap UVs

    // An imported model, and the meshes of its levels in lod_tiers order.
    std::optional<model::MeshBody> imported;
    std::vector<model::MeshBody>   level_meshes;
};

struct LodPlan {
    u64                     model{};
    LodAsk::Kind            kind{};
    u64                     revision{}, generation{};
    ModelLods               lods;
    std::vector<Diagnostic> notes;
    bool                    changes{};   // false: nothing to write, the notes say why

    std::optional<model::ModelEditBody> recipe;
    u64                                 new_key{};
    std::vector<Prop>                   props;
    std::optional<model::ModelFragment> instances, lightmap_uvs;   // the tables as they become

    std::optional<model::MeshBody> imported;
    std::size_t                    near_rows{};   // the leading lod_tiers that are more rows of the near level
    std::vector<NewLevelMesh>      meshes;
};

void LodInputsDeleter::operator()(LodInputs* p) const { delete p; }
void LodPlanDeleter::operator()(LodPlan* p) const { delete p; }
const ModelLods& planned_lods(const LodPlan& plan) { return plan.lods; }

Bands ModelLods::bands() const {
    Bands out;
    for (const LodLevel& level : levels) out.push_back({level.from, level.to, level.ratio});
    if (!out.empty()) out.front().ratio = 1.0f;
    return out;
}

Bands default_lod_bands(f32 radius, f32 end) {
    std::array<f32, std::size(kDefaultRatios)> starts{};
    f32 before = 0.0f;
    for (std::size_t i = 0; i < starts.size(); ++i) {
        const f32 wanted = std::max(kNearestLower, kRadiiAway * radius / std::sqrt(kDefaultRatios[i]));
        starts[i] = before = std::max(wanted, before * kLevelStep);
    }
    if (const f32 room = end * kLastStart; starts.back() > room)
        for (f32& start : starts) start *= room / starts.back();
    // Whole tenths read well on the card and survive typing them back in.
    for (f32& start : starts)
        if (start >= 2.0f) start = std::round(start * 10.0f) / 10.0f;
    Bands bands{{0.0f, starts.front(), 1.0f}};
    for (std::size_t i = 0; i < starts.size(); ++i) bands.push_back({starts[i], i + 1 < starts.size() ? starts[i + 1] : end, kDefaultRatios[i]});
    return bands;
}

void move_lod_border(Bands& bands, std::size_t border, f32 metres) {
    if (border + 1 >= bands.size() || !std::isfinite(metres)) return;
    const f32 lo = bands[border].from, hi = bands[border + 1].to;
    const f32 room = std::min(kSmallestBand, (hi - lo) * 0.25f);
    const f32 at = std::clamp(metres, lo + room, hi - room);
    bands[border].to = bands[border + 1].from = at;
}

Result<std::unique_ptr<LodInputs, LodInputsDeleter>> start_lods(const EditorController& c, u64 model, LodAsk ask) {
    using Out = std::unique_ptr<LodInputs, LodInputsDeleter>;
    const model::Document& doc = c.document();
    Out in(new LodInputs);
    in->model = model;
    in->ask = std::move(ask);
    in->corpus = c.session().corpus();
    in->revision = c.edit_revision();
    in->generation = c.document_generation();
    const bool writes = in->ask.kind != LodAsk::Kind::Read;

    if (const model::Resource* mesh = resource_named(doc, model::ResourceKind::Mesh, model)) {
        const auto* body = std::get_if<model::MeshBody>(&mesh->body);
        if (body == nullptr) return refuse<Out>("MODEL.LODS.READ", "This imported model holds no geometry.");
        if (writes && !evidence::feature_offered(feature_keys::kModelsLods))
            return refuse<Out>("MODEL.LODS.NOT_OFFERED", evidence::not_offered_why(feature_keys::kModelsLods));
        in->imported = *body;
        for (const model::MeshLodBand& band : body->lod_tiers) {
            const model::Resource* level = model::find_resource(doc, band.mesh);
            const auto*            level_body = level != nullptr ? std::get_if<model::MeshBody>(&level->body) : nullptr;
            if (level_body == nullptr) return refuse<Out>("MODEL.LODS.READ", "One of this model's detail levels is missing from the map. Import the model again.");
            in->level_meshes.push_back(*level_body);
        }
        return in;
    }

    if (const model::Resource* edit = resource_named(doc, model::ResourceKind::ModelEdit, model)) in->recipe = std::get<model::ModelEditBody>(edit->body);
    if (!writes) return in;
    for (const model::Actor& a : doc.actors) {
        std::vector<Prop> props = props_of(a, model);
        if (props.empty()) continue;
        // In place, the map's own copy changes under every object that draws it; only a new copy needs re-pointing.
        if (!in->recipe && (!model::physics::components(a).empty() || runs_script(a))) {
            ++in->left_alone;
            continue;
        }
        std::ranges::move(props, std::back_inserter(in->props));
    }
    if (in->props.empty()) {
        return refuse<Out>("MODEL.LODS.NOT_EDITABLE", in->left_alone > 0 ? "Only physics or scripted objects draw this model, and those keep the game's own model."
                                                                       : "No object in the map draws this model.");
    }
    if (!in->recipe) {
        const std::string named = c.session().export_map_name();
        const std::string map = named.empty() ? c.session().settings().level_name : named;
        std::unordered_set<u64> taken;
        for (const model::Resource& r : doc.resources) taken.insert(static_cast<u64>(r.name));
        for (u32 n = 0; in->new_key == 0; ++n) {
            Result<keys::MapScopedKey> key = keys::map_scoped(map, "derived/model/", foundation::HexKey(model), "/" + std::to_string(n));
            if (!key.has_value()) return refuse<Out>("MODEL.LODS.NAME", "This map has no name to file the model's levels under. Name the map first.");
            if (!taken.contains(static_cast<u64>(key.value().hash))) in->new_key = static_cast<u64>(key.value().hash);
        }
    }
    for (const std::string_view type : {codecs::static_instance_emitter().type_name, codecs::lightmap_uv_emitter().type_name})
        if (const model::Resource* table = table_of(doc, type)) in->tables.resources.push_back(*table);
    return in;
}

namespace {

std::vector<std::size_t> level_triangles(const codecs::MeshResource& res) {
    std::vector<std::size_t> out;
    for (const codecs::MeshLodTier& tier : res.lod_tiers) {
        std::size_t indices = 0;
        for (u32 row = 0; row < tier.row_span; ++row) {
            const codecs::MeshRow& m = res.meshes[tier.first_row + row];
            for (u32 d = m.draw_first; d < m.draw_first + m.draw_count; ++d) indices += res.draws[d].index_count;
        }
        out.push_back(indices / 3);
    }
    return out;
}

// The tables with the model's new asset row and each prop's texels for the new rows: a level's vertices are the near
// level's, so they keep its lightmap UVs.
Status carry_light(const LodInputs& in, const codecs::DerivedModel& derived, LodPlan& plan) {
    std::vector<codecs::DerivedSpan> spans;
    for (const Prop& p : plan.props)
        if (p.fixed) spans.push_back({static_cast<u64>(p.nodeid), static_cast<u64>(p.nodeid), p.pose, derived.vertex_source});
    if (spans.empty()) return {};
    model::Document tables = in.tables;
    if (!in.recipe) {
        const codecs::ModelCopy copy{in.new_key, in.model};
        Result<std::optional<model::BodyPatch>> row = codecs::copied_model_rows(tables, std::span(&copy, 1));
        if (!row.has_value()) return status_of(row.diagnostics());
        if (row.value()) {
            for (model::Resource& r : tables.resources)
                if (r.kind == row.value()->kind && r.name == row.value()->name) r.body = std::move(row.value()->after);
        }
    }
    const Status carried = codecs::carry_spans(tables, spans);
    const bool   unlit = std::ranges::any_of(carried.diagnostics(), [](const Diagnostic& d) { return d.code == "LIGHTMAP.CARRY.NO_POOL"; });
    if (!carried.ok() && !unlit) return carried;
    if (const model::Resource* r = table_of(tables, codecs::static_instance_emitter().type_name)) plan.instances = r->body;
    if (const model::Resource* r = table_of(tables, codecs::lightmap_uv_emitter().type_name); r != nullptr && !unlit) plan.lightmap_uvs = r->body;
    return {};
}

Status work_out_stock(const LodInputs& in, LodPlan& plan) {
    model::ModelEditBody recipe = in.recipe.value_or(model::ModelEditBody{Symbol64{in.model}, {}, {}, {}, {}, {}, {}});
    CorpusMeshProvider   files(in.corpus, MeshBucket::Instanced);
    render::MeshBlobs    root;
    if (!files.fetch(recipe.base, root)) return Status({blocking("MODEL.ROOT.MISSING", "This model is not in the game files this editor reads.")});
    std::vector<u8> bytes = root.header;
    bytes.insert(bytes.end(), root.gpu.begin(), root.gpu.end());
    const Result<model::Sha256> sha = persist::sha256(bytes);
    if (!sha.has_value()) return status_of(sha.diagnostics());
    if (in.recipe && recipe.base_sha != sha.value())
        return Status({blocking("MODEL.ROOT.CHANGED", "The game model this one was made from has changed since, so its levels can't be worked out.")});
    recipe.base_sha = sha.value();
    const u64 key = in.recipe ? in.model : in.new_key;

    Result<ModelLods> original = read_model(in.model, root.header, root.gpu);
    if (!original.has_value()) return status_of(original.diagnostics());
    const bool edited = !recipe.lod_bands.empty();
    if (in.ask.kind == LodAsk::Kind::Read && !in.recipe) {
        plan.lods = std::move(original.value());
        return {};
    }
    const f32 end = edited ? recipe.lod_bands.back().to : original.value().levels.back().to;
    switch (in.ask.kind) {
        case LodAsk::Kind::Read:     break;
        case LodAsk::Kind::Defaults: recipe.lod_bands = default_lod_bands(original.value().radius, end); break;
        case LodAsk::Kind::Bands:    recipe.lod_bands = in.ask.bands; break;
        case LodAsk::Kind::Original:
            // Taking the levels off the recipe would bring back coarse rows whose lightmap UVs left with the first change.
            if (edited) recipe.lod_bands = original.value().bands();
            break;
    }
    const std::size_t wanted = recipe.lod_bands.size();
    for (;;) {
        Result<codecs::DerivedModel> derived = codecs::derive_model(recipe, root.header, root.gpu, key);
        if (!derived.has_value()) return status_of(derived.diagnostics());
        codecs::MeshResourceReader reader;
        std::string                error;
        if (!reader.decode(derived.value().bytes.header, derived.value().bytes.gpu, error))
            return Status({blocking("MODEL.LODS.READ", "The new levels could not be read back: " + error)});
        if (in.ask.kind == LodAsk::Kind::Defaults && recipe.lod_bands.size() > 1 && drop_needless_levels(recipe.lod_bands, level_triangles(reader.resource()))) continue;
        plan.lods.model = key;
        read_levels(reader.resource(), plan.lods);
        plan.lods.edited = !recipe.lod_bands.empty();
        if (in.ask.kind == LodAsk::Kind::Read) return {};
        if (recipe.lod_bands.size() < wanted) plan.notes.push_back(left_out_note(wanted, recipe.lod_bands.size()));
        if (in.ask.kind == LodAsk::Kind::Defaults && recipe.lod_bands.size() == 1) {
            plan.lods = std::move(original.value());
            return {};
        }
        if (in.ask.kind == LodAsk::Kind::Original && !edited) return {};
        if (in.left_alone > 0) {
            plan.notes.push_back({Severity::Info, "MODEL.LODS.LEFT_ALONE",
                                  std::to_string(in.left_alone) + (in.left_alone == 1 ? " physics or scripted object keeps" : " physics or scripted objects keep")
                                      + " the game's own levels.", {}, {}});
        }
        plan.changes = true;
        plan.recipe = std::move(recipe);
        plan.new_key = in.recipe ? 0 : in.new_key;
        plan.props = in.props;
        return carry_light(in, derived.value(), plan);
    }
}

std::size_t triangles_of(const model::MeshBody& body) {
    std::size_t indices = 0;
    for (const model::MeshSubmesh& sm : body.submeshes) indices += sm.index_count;
    return indices / 3;
}

Status work_out_import(const LodInputs& in, LodPlan& plan) {
    const model::MeshBody& near = *in.imported;
    // The near level: the mesh itself and any further rows it was split into.
    std::vector<const model::MeshBody*> rows{&near};
    std::size_t                         near_rows = 0;
    while (near_rows < near.lod_tiers.size() && near.lod_tiers[near_rows].from_m == 0.0f) rows.push_back(&in.level_meshes[near_rows++]);
    const u64  near_hash = codecs::lod_near_hash(near, std::span(rows).subspan(1));
    const bool current = near.lod_tiers.empty() || near.lod_tiers.front().near_hash == near_hash;

    Bounds      bounds;
    std::size_t near_triangles = 0;
    for (const model::MeshBody* row : rows) {
        near_triangles += triangles_of(*row);
        for (const Vec3 p : row->positions) bounds.add(p);
    }
    ModelLods& lods = plan.lods;
    lods.model = in.model;
    lods.imported = true;
    lods.lo = bounds.lo;
    lods.hi = bounds.hi;
    lods.radius = bounds.radius();
    const f32 end = near.lod_tiers.empty() ? kDrawnForever : near.lod_tiers.back().to_m;
    if (in.ask.kind == LodAsk::Kind::Read) {
        lods.levels.push_back({0.0f, end, 1.0f, near_triangles});
        // A level made for geometry that was edited since is not exported.
        for (std::size_t i = near_rows; current && i < near.lod_tiers.size(); ++i) {
            const model::MeshLodBand& band = near.lod_tiers[i];
            if (lods.levels.back().from != band.from_m) {
                lods.levels.back().to = band.from_m;
                lods.levels.push_back({band.from_m, band.to_m, 1.0f, 0});
            }
            lods.levels.back().triangles += triangles_of(in.level_meshes[i]);
        }
        lods.edited = lods.levels.size() > 1;
        set_ratios(lods);
        return {};
    }
    if (near_rows > 0 && !current) {
        return Status({blocking("MODEL.LODS.SPLIT", "This model is too large for one mesh and was edited after its import, so its levels can't be made again. "
                                                    "Import it again, then make its lower levels.")});
    }

    Bands bands;
    if (in.ask.kind == LodAsk::Kind::Bands) bands = in.ask.bands;
    else if (in.ask.kind == LodAsk::Kind::Defaults) bands = default_lod_bands(lods.radius, end);
    else bands = {{0.0f, kDrawnForever, 1.0f}};
    const auto rises = [&](std::size_t i) {
        return bands[i].to > bands[i].from && bands[i].from == (i == 0 ? 0.0f : bands[i - 1].to) && bands[i].ratio > 0.0f && bands[i].ratio <= 1.0f;
    };
    bool valid = !bands.empty() && bands.size() <= kMostLods;
    for (std::size_t i = 0; valid && i < bands.size(); ++i) valid = rises(i);
    if (!valid) return Status({blocking("MODEL.LOD.BANDS", "Detail levels need one to five rising distances, each with a share of the triangles.")});

    struct Level {
        std::vector<NewLevelMesh> meshes;
        std::size_t               triangles{};
    };
    std::vector<Level> levels(bands.size());
    std::vector<std::size_t> triangles{near_triangles};
    for (std::size_t i = 1; i < bands.size(); ++i) {
        for (std::size_t r = 0; r < rows.size(); ++r) {
            Result<codecs::SimplifiedBody> made = codecs::simplify_mesh_body(*rows[r], bands[i].ratio, bands[i].from);
            if (!made.has_value()) return status_of(made.diagnostics());
            if (made.value().body.indices.empty()) continue;
            NewLevelMesh mesh;
            for (const u32 s : made.value().near_submesh) {
                // A further row's submeshes already follow the first row's materials, or keep their own.
                const std::vector<u32>* follows = r == 0 ? nullptr : &near.lod_tiers[r - 1].near_submesh;
                mesh.near_submesh.push_back(follows == nullptr ? s : s < follows->size() ? (*follows)[s] : model::kBandOwnMaterial);
            }
            levels[i].triangles += triangles_of(made.value().body);
            mesh.body = std::move(made.value().body);
            levels[i].meshes.push_back(std::move(mesh));
        }
        triangles.push_back(levels[i].triangles);
    }
    const Bands asked = bands;
    if (in.ask.kind == LodAsk::Kind::Defaults) drop_needless_levels(bands, triangles);
    if (bands.size() < asked.size()) plan.notes.push_back(left_out_note(asked.size(), bands.size()));

    lods.levels.push_back({0.0f, bands.front().to, 1.0f, near_triangles});
    for (std::size_t i = 1, from = 1; i < bands.size(); ++i, ++from) {
        while (asked[from].from != bands[i].from) ++from;
        lods.levels.push_back({bands[i].from, bands[i].to, 1.0f, levels[from].triangles});
        for (NewLevelMesh& mesh : levels[from].meshes) {
            mesh.from = bands[i].from;
            mesh.to = bands[i].to;
            plan.meshes.push_back(std::move(mesh));
        }
    }
    lods.edited = bands.size() > 1;
    set_ratios(lods);
    if (in.ask.kind == LodAsk::Kind::Defaults && bands.size() == 1) return {};
    if (bands.size() == 1 && near.lod_tiers.size() == near_rows) return {};

    plan.changes = true;
    plan.near_rows = near_rows;
    plan.imported = near;
    plan.imported->lod_tiers.resize(near_rows);
    for (model::MeshLodBand& row : plan.imported->lod_tiers) {
        row.to_m = bands.front().to;
        row.near_hash = near_hash;
    }
    for (const NewLevelMesh& mesh : plan.meshes) plan.imported->lod_tiers.push_back({{}, mesh.from, mesh.to, near_hash, mesh.near_submesh});
    return {};
}

}  // namespace

Result<std::unique_ptr<LodPlan, LodPlanDeleter>> work_out_lods(const LodInputs& in) {
    using Out = std::unique_ptr<LodPlan, LodPlanDeleter>;
    Out plan(new LodPlan);
    plan->model = in.model;
    plan->kind = in.ask.kind;
    plan->revision = in.revision;
    plan->generation = in.generation;
    if (const Status s = in.imported ? work_out_import(in, *plan) : work_out_stock(in, *plan); !s.ok()) return Result<Out>(issues_of(s.diagnostics()));
    return plan;
}

namespace {

class Steps {
public:
    Steps(EditorController& c, std::string label) : c_(c), label_(std::move(label)) {}
    bool add(Result<persist::AuthoredCommand> authored) {
        if (!status.ok()) return false;
        status = authored.has_value() ? c_.submit_command(std::move(authored.value()), label_) : status_of(authored.diagnostics());
        return status.ok();
    }
    const std::string& label() const { return label_; }
    Status             status;

private:
    EditorController& c_;
    std::string       label_;
};

// The engine finds a placed model by its row's index into the table's sorted model list, so every index is taken again
// after a prop's model changed.
void repool(EditorController& c, Steps& steps) {
    const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(codecs::static_instance_system());
    if (emitter == nullptr) return;
    const std::vector<codecs::PooledIndex> pooled = codecs::pooled_indices(*emitter);
    const model::Resource* state = table_of(c.document(), emitter->type_name);
    const auto*            body = state != nullptr ? std::get_if<model::OpaqueBody>(&state->body) : nullptr;
    if (pooled.empty() || body == nullptr) return;
    struct Row {
        const model::Actor*             actor;
        const model::ComponentInstance* comp;
        codecs::RowFields               fields;
    };
    std::vector<Row> rows;
    for (const model::Actor& a : c.document().actors)
        for (const model::ComponentInstance& comp : a.components)
            if (comp.system == codecs::static_instance_system()) rows.push_back({&a, &comp, comp.fields});
    std::vector<codecs::RowFields*> fields;
    for (Row& row : rows) fields.push_back(&row.fields);
    Result<model::OpaqueBody> next = codecs::repool(*emitter, *body, fields);
    if (!next.has_value()) {
        steps.status = status_of(next.diagnostics());
        return;
    }
    std::vector<persist::AuthoredCommand> moved;
    for (const Row& row : rows) {
        for (std::size_t f = 0; f < row.fields.size(); ++f) {
            const auto& [id, after] = row.fields[f];
            if (std::ranges::none_of(pooled, [&](const codecs::PooledIndex& p) { return p.index == id; })) continue;
            const model::FieldValue& before = row.comp->fields[f].second;
            const u32 *was = std::get_if<u32>(&before.v), *now = std::get_if<u32>(&after.v);
            if (was != nullptr && now != nullptr && *was == *now) continue;
            Result<persist::AuthoredCommand> set =
                persist::author_set_field(row.actor->id, row.actor->nodeid, row.comp->system, row.comp->instance_name, id, after, before, steps.label());
            if (!set.has_value()) {
                steps.status = status_of(set.diagnostics());
                return;
            }
            moved.push_back(std::move(set.value()));
        }
    }
    if (steps.add(persist::author_set_resource_body(state->id, state->name, std::move(next.value()), *body, steps.label())) && !moved.empty())
        steps.add(persist::author_compound(std::move(moved), steps.label()));
}

void write_stock(EditorController& c, const LodPlan& plan, Steps& steps) {
    if (plan.new_key != 0) {
        steps.add(persist::author_resource_add(c.document(), model::ResourceKind::ModelEdit, static_cast<ResourceNameHash>(plan.new_key), *plan.recipe, steps.label()));
    } else {
        const persist::ResourceChange change{resource_named(c.document(), model::ResourceKind::ModelEdit, plan.model)->id, model::ModelFragment{*plan.recipe}};
        steps.add(persist::author_resource_set(c.document(), std::span(&change, 1), steps.label()));
    }
    const auto write_table = [&](std::string_view type, const std::optional<model::ModelFragment>& next) {
        const model::Resource* table = next && steps.status.ok() ? table_of(c.document(), type) : nullptr;
        if (table != nullptr) steps.add(persist::author_set_resource_body(table->id, table->name, *next, table->body, steps.label()));
    };
    write_table(codecs::static_instance_emitter().type_name, plan.instances);
    write_table(codecs::lightmap_uv_emitter().type_name, plan.lightmap_uvs);
    if (plan.new_key == 0 || !steps.status.ok()) return;
    std::vector<persist::AuthoredCommand> fields;
    for (const Prop& p : plan.props) {
        model::FieldValue next = p.asset;
        next.v = Symbol64{plan.new_key};
        Result<persist::AuthoredCommand> set = persist::author_set_field(p.actor, p.nodeid, p.system, p.instance, p.field, std::move(next), p.asset, steps.label());
        if (!set.has_value()) {
            steps.status = status_of(set.diagnostics());
            return;
        }
        fields.push_back(std::move(set.value()));
    }
    if (steps.add(persist::author_compound(std::move(fields), steps.label()))) repool(c, steps);
}

model::FeatureOrigin level_record(u64 mesh) {
    model::FeatureOrigin row;
    row.subject = model::FeatureOrigin::Subject::Resource;
    row.key = mesh;
    row.gate = std::string(feature_keys::kModelsLods);
    row.carry = evidence::carries(row.gate);
    return row;
}

void write_import(EditorController& c, const LodPlan& plan, Steps& steps) {
    const ResourceId near_id = resource_named(c.document(), model::ResourceKind::Mesh, plan.model)->id;
    std::unordered_set<u64> taken;
    for (const model::Resource& r : c.document().resources) taken.insert(static_cast<u64>(r.name));
    for (const ImportSource& s : c.import_sources()) taken.insert(s.meshes.begin(), s.meshes.end());

    model::MeshBody                   near = *plan.imported;
    std::vector<model::FeatureOrigin> added, removed;
    u32                               serial = 0;
    for (std::size_t i = 0; i < plan.meshes.size(); ++i) {
        u64 name = 0;
        do {
            Result<keys::MapScopedKey> key = keys::map_scoped(c.session().settings().level_name, "fw_models/" + std::to_string(++serial));
            if (!key.has_value()) {
                steps.status = status_of(key.diagnostics());
                return;
            }
            name = static_cast<u64>(key.value().hash);
        } while (!taken.insert(name).second);
        if (!steps.add(persist::author_resource_add(c.document(), model::ResourceKind::Mesh, static_cast<ResourceNameHash>(name), plan.meshes[i].body, steps.label())))
            return;
        near.lod_tiers[plan.near_rows + i].mesh = resource_named(c.document(), model::ResourceKind::Mesh, name)->id;
        if (evidence::use_record_needed(feature_keys::kModelsLods)) added.push_back(level_record(name));
    }

    // The old levels go, unless a copy or a cut piece of the model still names them.
    std::unordered_set<u32> named;
    const model::MeshBody*  old_near = nullptr;
    for (const model::Resource& r : c.document().resources) {
        const auto* body = std::get_if<model::MeshBody>(&r.body);
        if (body == nullptr) continue;
        if (r.id == near_id) old_near = body;
        else for (const model::MeshLodBand& band : body->lod_tiers) named.insert(static_cast<u32>(band.mesh));
    }
    std::vector<persist::ResourceChange> changes;
    for (std::size_t i = plan.near_rows; i < old_near->lod_tiers.size(); ++i) {
        const ResourceId       id = old_near->lod_tiers[i].mesh;
        const model::Resource* level = model::find_resource(c.document(), id);
        if (level == nullptr || named.contains(static_cast<u32>(id))) continue;
        removed.push_back(level_record(static_cast<u64>(level->name)));
        changes.push_back({id, std::nullopt});
    }
    changes.push_back({near_id, model::ModelFragment{std::move(near)}});
    if (!steps.add(persist::author_resource_set(c.document(), changes, steps.label()))) return;
    if (std::optional<persist::AuthoredCommand> records = persist::author_set_feature_origins(c.document(), added, removed, steps.label()))
        steps.add(std::move(*records));
}

}  // namespace

Status apply_lods(EditorController& c, const LodPlan& plan) {
    if (plan.generation != c.document_generation() || plan.revision != c.edit_revision())
        return Status({blocking("MODEL.LODS.STALE", "The map changed while the levels were being made. Try again.")});
    if (plan.changes) {
        Steps      steps(c, plan.kind == LodAsk::Kind::Defaults ? "Make lower levels" : plan.kind == LodAsk::Kind::Original ? "Reset detail levels" : "Edit detail levels");
        BatchScope batch(c, steps.label(), false);
        if (plan.imported) write_import(c, plan, steps);
        else write_stock(c, plan, steps);
        if (!steps.status.ok()) return steps.status;
        batch.commit();
    }
    return Status(plan.notes);
}

namespace {

Status run_now(EditorController& c, u64 model, LodAsk ask) {
    const auto in = start_lods(c, model, std::move(ask));
    if (!in.has_value()) return status_of(in.diagnostics());
    const auto plan = work_out_lods(*in.value());
    return plan.has_value() ? apply_lods(c, *plan.value()) : status_of(plan.diagnostics());
}

}  // namespace

Status set_model_lods(EditorController& c, Symbol64 model, Bands bands) { return run_now(c, static_cast<u64>(model), {LodAsk::Kind::Bands, std::move(bands)}); }
Status make_model_lods(EditorController& c, Symbol64 model) { return run_now(c, static_cast<u64>(model), {LodAsk::Kind::Defaults, {}}); }

Result<ModelLods> read_model_lods(const EditorController& c, Symbol64 model) {
    const auto in = start_lods(c, static_cast<u64>(model), {});
    if (!in.has_value()) return Result<ModelLods>(issues_of(in.diagnostics()));
    const auto plan = work_out_lods(*in.value());
    if (!plan.has_value()) return Result<ModelLods>(issues_of(plan.diagnostics()));
    return ModelLods(planned_lods(*plan.value()));
}

void ModelLodEditor::launch(EditorController& c, u64 model, LodAsk ask) {
    job_model_ = model;
    kind_ = ask.kind;
    asked_ = ask;
    auto in = start_lods(c, model, std::move(ask));
    if (!in.has_value()) {
        messages_ = issues_of(in.diagnostics());
        shown_.reset();
        return;
    }
    job_ = app_async([inputs = std::shared_ptr<LodInputs>(std::move(in.value()))] { return work_out_lods(*inputs); });
}

void ModelLodEditor::ask(EditorController& c, u64 model, LodAsk ask) {
    if (working()) return;
    messages_.clear();
    // A read still running answers nothing the change needs; its future is waited for here, so it is a short one.
    if (job_.valid()) job_.get();
    launch(c, model, std::move(ask));
}

void ModelLodEditor::update(EditorController& c, u64 model) {
    if (generation_ != c.document_generation()) {
        // Another map: a change worked out for the last one is dropped, never written here.
        if (job_.valid() && job_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        job_ = {};
        kind_ = LodAsk::Kind::Read;
        shown_.reset();
        messages_.clear();
        generation_ = c.document_generation();
        model_ = 0;
    }
    if (job_.valid()) {
        if (job_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        const Planned      plan = job_.get();
        const LodAsk::Kind kind = std::exchange(kind_, LodAsk::Kind::Read);
        if (!plan.has_value()) {
            messages_ = issues_of(plan.diagnostics());
        } else if (kind == LodAsk::Kind::Read) {
            if (job_model_ == model) shown_ = planned_lods(*plan.value());
        } else if (Status applied = apply_lods(c, *plan.value()); std::ranges::any_of(applied.diagnostics(), [](const Diagnostic& d) { return d.code == "MODEL.LODS.STALE"; })) {
            launch(c, job_model_, asked_);
            return;
        } else {
            messages_ = issues_of(applied.diagnostics());
        }
    }
    if (model == model_ && revision_ == c.edit_revision()) return;
    // The same model under the key its first change gave it keeps its message and its last picture until the new read lands.
    if (model != model_ && !(shown_ && shown_->model == model)) shown_.reset();
    model_ = model;
    revision_ = c.edit_revision();
    launch(c, model, {});
}

}  // namespace echo::ui
