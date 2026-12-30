#include <echo/codecs/mesh_encoder.hpp>
#include <echo/document-model/minted_name.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/importers/load_list_seeds.hpp>
#include <echo/importers/resource_closure.hpp>
#include <echo/codecs/particle_effect_edit.hpp>
#include <echo/document-model/particle_params.hpp>

#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/level_table_patches.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/probe_choice.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/codecs/visibility_resource.hpp>
#include <echo/document-model/physics.hpp>
#include <echo/document-model/physics_tunables.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/importers/carry.hpp>
#include <echo/importers/stock_level.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/kit_insert.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <tuple>
#include <type_traits>
#include <variant>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace echo::importers {
namespace fs = std::filesystem;
namespace {

bool g_keep_stale_run = false;

constexpr std::string_view kSimType = "CStaticInstanceModelCRWin10";
constexpr std::string_view kModelType = "CGInstancedModelResourceWin10";
constexpr std::string_view kTextureStreamingType = "CGTextureStreamingResourceWin10";
constexpr std::string_view kArchiveType = "carchiveresourceWin10";
constexpr std::string_view kShaderSetType = "CGShaderSetResourceWin10";
constexpr std::string_view kMaterialType = "CGMaterialResourceWin10";
constexpr std::string_view kTextureType = "cgtextureresourceWin10";
constexpr std::string_view kInstanceModelType = "CInstanceModelCRWin10";
constexpr std::string_view kCacheMagic = "EMK2-PALETTE 5";
constexpr std::size_t      kLevelsKept = 4;

Diagnostic blocking(std::string code, std::string message, std::string subject = {}) {
    return {Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}

template <class T>
Result<T> refuse(std::string code, std::string message, std::string subject = {}) {
    return Result<T>(std::vector<Diagnostic>{blocking(std::move(code), std::move(message), std::move(subject))});
}

template <class T, class U>
Result<T> forward(const Result<U>& failed) {
    return Result<T>(std::vector<Diagnostic>(failed.diagnostics().begin(), failed.diagnostics().end()));
}

bool signed_less(u64 a, u64 b) { return static_cast<i64>(a) < static_cast<i64>(b); }

template <class T>
Result<T> refuse(std::string code, std::string message, u64 subject_id, foundation::IdKind subject_kind) {
    Diagnostic d = blocking(std::move(code), std::move(message), foundation::id_name(subject_id, subject_kind));
    d.subject_id = subject_id;
    d.subject_kind = subject_kind;
    return Result<T>(std::vector<Diagnostic>{std::move(d)});
}

// A corpus directory or file stem is an engine name or "0x<hash>".
bool cache_header_is(std::string_view line, u64 key) {
    return line.size() > kCacheMagic.size() && line.starts_with(kCacheMagic) && line[kCacheMagic.size()] == '\t' &&
           foundation::HexKey(key, foundation::kHex16Up).spells(line.substr(kCacheMagic.size() + 1));
}

u64 hash_of_stem(std::string_view stem) {
    if (stem.starts_with("0x") || stem.starts_with("0X")) {
        u64 value = 0;
        const std::string_view digits = stem.substr(2);
        const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), value, 16);
        if (ec == std::errc{} && end == digits.data() + digits.size()) return value;
    }
    return static_cast<u64>(rad_hash(stem));
}

struct SimFields {
    CsNameHash             system{};
    std::optional<FieldId> asset;
};

const SimFields& sim_fields() {
    static const SimFields fields = [] {
        SimFields out;
        for (const codecs::CrEmitter& e : codecs::cr_emitters()) {
            if (e.type_name == kSimType) out.system = e.system;
        }
        out.asset = codecs::record_field_id(out.system, "asset");
        return out;
    }();
    return fields;
}

template <class T>
const T* field_value(const model::ComponentInstance& comp, FieldId id) {
    for (const auto& [field, value] : comp.fields) {
        if (field == id) return std::get_if<T>(&value.v);
    }
    return nullptr;
}

std::optional<u64> model_of(const std::vector<model::ComponentInstance>& components) {
    const SimFields& sim = sim_fields();
    if (!sim.asset) return std::nullopt;
    for (const model::ComponentInstance& comp : components) {
        if (comp.system != sim.system) continue;
        if (const Symbol64* asset = field_value<Symbol64>(comp, *sim.asset)) return static_cast<u64>(*asset);
    }
    return std::nullopt;
}

const SimFields& instance_model_fields() {
    static const SimFields fields = [] {
        SimFields out;
        out.system = codecs::system_of_type(kInstanceModelType);
        out.asset = codecs::record_field_id(out.system, "asset");
        return out;
    }();
    return fields;
}

// The stock model a prop draws through its own CInstanceModelCR row rather than a static-instance row.
std::optional<u64> instance_model_of(const std::vector<model::ComponentInstance>& components) {
    const SimFields& instance = instance_model_fields();
    if (!instance.asset) return std::nullopt;
    for (const model::ComponentInstance& comp : components) {
        if (comp.system != instance.system) continue;
        const Symbol64* asset = field_value<Symbol64>(comp, *instance.asset);
        if (asset != nullptr && static_cast<u64>(*asset) != 0 && static_cast<u64>(*asset) != ~0ull) return static_cast<u64>(*asset);
    }
    return std::nullopt;
}

std::optional<u32> sim_slot(const std::vector<model::ComponentInstance>& components) {
    for (const model::ComponentInstance& comp : components) {
        if (comp.system != sim_fields().system) continue;
        if (const u32* slot = field_value<u32>(comp, codecs::slot_field())) return *slot;
    }
    return std::nullopt;
}

const model::Resource* static_instance_resource(const model::Document& doc) {
    const auto name = static_cast<ResourceNameHash>(
        static_cast<u64>(rad_hash(codecs::static_instance_emitter().type_name)));
    for (const model::Resource& r : doc.resources) {
        if (r.kind == model::ResourceKind::Opaque && r.name == name) return &r;
    }
    return nullptr;
}

Result<codecs::StaticInstanceResource> decode_document_table(const model::Document& doc) {
    std::vector<u8> bytes;
    if (!document_static_instances(doc, bytes)) {
        return refuse<codecs::StaticInstanceResource>(
            "CB.SI.ABSENT", "This level has no static-instance table, so it cannot take a static prop from another level.");
    }
    return codecs::decode_static_instance_resource(bytes);
}

// "barrier_wall_03" -> "barrier wall"; an unrecovered name keeps its hash.
std::string label_of(const std::string& name) {
    std::string out = name;
    while (!out.empty() && (std::isdigit(static_cast<unsigned char>(out.back())) || out.back() == '_')) out.pop_back();
    if (out.empty() || name.starts_with("0x")) return name;
    std::replace(out.begin(), out.end(), '_', ' ');
    return out;
}

std::string shown_label(const std::string& stored) {
    const persistence::ShownActorName shown = persistence::shown_actor_view(stored);
    return shown.minted() ? std::string(shown.view()) : label_of(stored);
}

std::string category_of(const std::string& name) {
    if (name.starts_with("0x")) return "other";
    const std::size_t cut = name.find('_');
    if (cut == std::string::npos || cut == 0) return "other";
    std::string word = name.substr(0, cut);
    std::transform(word.begin(), word.end(), word.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return word;
}

// A networked physics object whose parent is one too is part of that object and places with it.
bool is_physics_root(const model::Document& doc, const model::Actor& actor) {
    if (!model::physics::is_networked(actor)) return false;
    const model::Actor* parent = actor.parent ? model::find_actor(doc, *actor.parent) : nullptr;
    return parent == nullptr || !model::physics::is_networked(*parent);
}

std::vector<PaletteEntry> index_level(const std::string& level, const model::Document& doc) {
    std::unordered_map<u64, std::size_t> by_model;
    std::unordered_map<u64, std::size_t> by_instance_model;
    std::vector<PaletteEntry> out;
    for (const model::Actor* actor : model::actors_in_canonical_order(doc)) {
        if (is_physics_root(doc, *actor)) {
            PaletteEntry e;
            e.level = level;
            e.label = model::physics::is_disc(*actor) ? "disc" : shown_label(actor->name);
            e.category = std::string(kPhysicsCategory);
            e.actor = static_cast<u64>(actor->nodeid);
            e.placed = 1;
            e.pose = actor->transform;
            e.grab_class = model::physics::grab_class(*actor);
            for (const model::ComponentInstance& comp : actor->components) e.grab_rows += model::physics::is_grab_system(comp.system);
            out.push_back(std::move(e));
            continue;
        }
        std::optional<u64> model = model_of(actor->components);
        // A networked object's parts place with it, through its physics entry.
        const bool instance = !model && !model::physics::is_networked(*actor);
        if (instance) model = instance_model_of(actor->components);
        if (!model) continue;
        const auto [it, fresh] = (instance ? by_instance_model : by_model).emplace(*model, out.size());
        if (!fresh) {
            ++out[it->second].placed;
            continue;
        }
        PaletteEntry e;
        e.level = level;
        e.label = shown_label(actor->name);
        e.category = category_of(actor->name);
        e.model = *model;
        e.actor = static_cast<u64>(actor->nodeid);
        e.placed = 1;
        e.pose = actor->transform;
        e.instance = instance;
        out.push_back(std::move(e));
    }
    // A model the level also draws as static instances keeps one entry, the static one, whose template carries its rows.
    std::erase_if(out, [&](const PaletteEntry& e) { return e.instance && by_model.contains(e.model); });
    return out;
}

u64 corpus_key(const fs::path& corpus, const std::vector<std::string>& levels, std::string_view build) {
    u64 h = 1469598103934665603ull;
    const auto mix = [&h](std::string_view text) {
        for (unsigned char c : text) h = (h ^ c) * 1099511628211ull;
        h = (h ^ 0xFF) * 1099511628211ull;
    };
    mix(kCacheMagic);
    mix(build);
    std::error_code path_ec;
    fs::path normal = fs::absolute(corpus, path_ec).lexically_normal();
    if (!normal.has_filename() && normal.has_relative_path()) normal = normal.parent_path();
    const std::u8string data_path = normal.generic_u8string();
    mix(std::string_view(reinterpret_cast<const char*>(data_path.data()), data_path.size()));
    for (const std::string& level : levels) mix(level);
    for (std::string_view dir : {std::string_view("CActorDataResourceWin10"), std::string_view("CGStaticInstanceResourceWin10"),
                                 kSimType, kInstanceModelType}) {
        std::vector<std::string> rows;
        std::error_code ec;
        for (const fs::directory_entry& f : fs::directory_iterator(corpus / dir, ec)) {
            const auto stamp = f.last_write_time(ec).time_since_epoch().count();
            rows.push_back(echo::path_utf8(f.path().filename()) + ":" + std::to_string(f.file_size(ec)) + ":" + std::to_string(stamp));
        }
        std::sort(rows.begin(), rows.end());
        for (const std::string& row : rows) mix(row);
    }
    return h;
}

void write_cache(const fs::path& file, u64 key, const std::vector<PaletteEntry>& entries) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    // Written beside and renamed over: another editor reading it never sees a cut-short list under a
    // good key line.
    fs::path part = file;
    part += ".part";
    {
        std::ofstream out(part, std::ios::binary | std::ios::trunc);
        out << kCacheMagic << '\t' << foundation::HexKey(key, foundation::kHex16Up) << '\n';
        for (const PaletteEntry& e : entries) {
            const Trs& p = e.pose;
            out << e.level << '\t' << foundation::HexKey(e.model, foundation::kHex16Up) << '\t' << foundation::HexKey(e.actor, foundation::kHex16Up) << '\t' << e.placed << '\t' << e.category << '\t'
                << e.label;
            for (f32 v : {p.rot.x, p.rot.y, p.rot.z, p.rot.w, p.pos.x, p.pos.y, p.pos.z, p.scale.x, p.scale.y, p.scale.z}) {
                out << '\t' << v;
            }
            out << '\t' << e.grab_rows << '\t' << static_cast<u32>(e.grab_class) << '\t' << (e.instance ? 1 : 0) << '\n';
        }
        if (!out.flush()) {
            out.close();
            fs::remove(part, ec);
            return;
        }
    }
    fs::rename(part, file, ec);
    if (ec) fs::remove(part, ec);
}

// Without a `key`, whatever the file was made from.
bool read_cache(const fs::path& file, std::optional<u64> key, std::vector<PaletteEntry>& entries) {
    std::ifstream in(file, std::ios::binary);
    std::string line;
    if (!std::getline(in, line)) return false;
    if (key ? !cache_header_is(line, *key) : !line.starts_with(kCacheMagic)) return false;
    std::vector<PaletteEntry> read;
    while (std::getline(in, line)) {
        std::vector<std::string> cols;
        std::size_t start = 0;
        for (std::size_t tab; (tab = line.find('\t', start)) != std::string::npos; start = tab + 1) {
            cols.push_back(line.substr(start, tab - start));
        }
        cols.push_back(line.substr(start));
        if (cols.size() != 19) return false;
        PaletteEntry e;
        e.level = cols[0];
        e.model = std::strtoull(cols[1].c_str(), nullptr, 16);
        e.actor = std::strtoull(cols[2].c_str(), nullptr, 16);
        e.placed = static_cast<u32>(std::strtoul(cols[3].c_str(), nullptr, 10));
        e.category = cols[4];
        e.label = cols[5];
        f32 v[10];
        for (int i = 0; i < 10; ++i) v[i] = std::strtof(cols[6 + i].c_str(), nullptr);
        e.pose.rot = {v[0], v[1], v[2], v[3]};
        e.pose.pos = {v[4], v[5], v[6]};
        e.pose.scale = {v[7], v[8], v[9]};
        e.grab_rows = static_cast<u32>(std::strtoul(cols[16].c_str(), nullptr, 10));
        e.grab_class = static_cast<model::physics::GrabClass>(std::strtoul(cols[17].c_str(), nullptr, 10));
        e.instance = cols[18] == "1";
        read.push_back(std::move(e));
    }
    entries = std::move(read);
    return true;
}

const model::Resource* lightmap_uv_resource(const model::Document& doc) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(codecs::lightmap_uv_emitter().type_name)));
    for (const model::Resource& r : doc.resources) {
        if (r.kind == model::ResourceKind::Opaque && r.name == name) return &r;
    }
    return nullptr;
}

// A point inside one of `span`'s baked charts: the centroid of its first three UVs, which is its first
// triangle when the mesh's vertices are in first-use order; when those three are not close together
// (so possibly not one triangle), the first vertex's own UV.
std::array<u8, codecs::kLightmapUvBytes> uv_inside_chart(std::span<const u8> pool, const codecs::StaticInstanceMesh& span) {
    const auto uv_at = [&](u32 k) {
        const std::size_t at = (std::size_t{span.first_lightmap_vertex} + k) * codecs::kLightmapUvBytes;
        return std::array<u32, 2>{u32{pool[at]} | u32{pool[at + 1]} << 8, u32{pool[at + 2]} | u32{pool[at + 3]} << 8};
    };
    std::array<u32, 2> uv = uv_at(0);
    if (span.lightmap_vertex_count >= 3) {
        const std::array<u32, 2> b = uv_at(1), c = uv_at(2);
        constexpr u32 kNear = 65535 / 64;
        const auto near = [&](const std::array<u32, 2>& p) {
            return std::max(p[0], uv[0]) - std::min(p[0], uv[0]) <= kNear && std::max(p[1], uv[1]) - std::min(p[1], uv[1]) <= kNear;
        };
        if (near(b) && near(c)) uv = {(uv[0] + b[0] + c[0]) / 3, (uv[1] + b[1] + c[1]) / 3};
    }
    return {static_cast<u8>(uv[0]), static_cast<u8>(uv[0] >> 8), static_cast<u8>(uv[1]), static_cast<u8>(uv[1] >> 8)};
}

// The donor level's lightmap UVs over each of `spans`; empty when its pool does not reach them.
std::vector<std::vector<u32>> donor_charts_of(const model::Document& donor, std::span<const codecs::StaticInstanceMesh> spans) {
    const model::Resource* resource = lightmap_uv_resource(donor);
    const auto* body = resource ? std::get_if<model::OpaqueBody>(&resource->body) : nullptr;
    Result<std::vector<u32>> pool = body ? codecs::lightmap_uvs_from_body(*body) : Result<std::vector<u32>>(std::vector<Diagnostic>{});
    std::vector<std::vector<u32>> charts;
    for (const codecs::StaticInstanceMesh& span : spans) {
        if (!pool.has_value() || u64{span.first_lightmap_vertex} + span.lightmap_vertex_count > pool.value().size()) return {};
        const auto first = pool.value().begin() + span.first_lightmap_vertex;
        charts.emplace_back(first, first + span.lightmap_vertex_count);
    }
    return charts;
}

struct LitDonor {
    const codecs::StaticInstance*     row;
    const codecs::StaticInstanceMesh* span;
    u64                               page;
};

// The stock instance nearest `at` that has baked lighting (a set and a chart) and whose model reads a
// lightmap page: a new instance there borrows its set, a texel of its chart and its page.
std::optional<LitDonor> nearest_lit_donor(const codecs::StaticInstanceResource& table, const model::Document& doc, Vec3 at) {
    std::unordered_map<u64, u64> page_of_model;
    for (const codecs::StaticInstanceAsset& a : table.assets) page_of_model.emplace(a.model, a.lightmap_page);
    std::unordered_map<u64, const model::Actor*> actor_of;
    actor_of.reserve(doc.actors.size());
    for (const model::Actor& a : doc.actors) actor_of.emplace(static_cast<u64>(a.nodeid), &a);
    std::optional<LitDonor> nearest;
    f32 best = 0.f;
    for (const codecs::StaticInstance& row : table.instances) {
        if (row.word8 == codecs::kNoLightmap) continue;
        const codecs::StaticInstanceMesh* span = codecs::find_lightmap_mesh(table, codecs::lightmap_mesh_key(row.actor, 0));
        if (span == nullptr || span->lightmap_vertex_count == 0) continue;
        const auto placed = actor_of.find(row.actor);
        if (placed == actor_of.end()) continue;
        const model::Actor* const actor = placed->second;
        const std::optional<u64> model = model_of(actor->components);
        const auto page = model ? page_of_model.find(*model) : page_of_model.end();
        if (page == page_of_model.end() || page->second == codecs::kNoLightmapPage) continue;
        const Vec3 p = actor->transform.pos;
        const f32 d = (p.x - at.x) * (p.x - at.x) + (p.y - at.y) * (p.y - at.y) + (p.z - at.z) * (p.z - at.z);
        if (!nearest || d < best) {
            nearest = LitDonor{&row, span, page->second};
            best = d;
        }
    }
    return nearest;
}

// Lights a new instance of a model this level never baked, before its row is inserted: it borrows
// the nearest lit stock instance's word8 (the set) and returns the page that instance's model reads,
// so the borrowed texel is read from the page that holds it. Every mesh gets a span of one UV inside
// that instance's chart, put in `added`, with lightmap_uv_bytes following. Nullopt when the level
// has no baked instance to borrow from.
// One lightmap row per mesh of `actor`, each over `uv` repeated in `added`, which goes in at the end of the pool.
void append_lightmap_rows(codecs::StaticInstanceResource& table, std::vector<u8>& added, std::span<const u32> vertex_counts, u64 actor,
                          const std::array<u8, codecs::kLightmapUvBytes>& uv) {
    for (u32 m = 0; m < vertex_counts.size(); ++m) {
        const u32 first = static_cast<u32>(table.lightmap_uv_bytes / codecs::kLightmapUvBytes);
        for (u32 v = 0; v < vertex_counts[m]; ++v) added.insert(added.end(), uv.begin(), uv.end());
        table.lightmap_uv_bytes += u64{vertex_counts[m]} * codecs::kLightmapUvBytes;
        codecs::put_lightmap_mesh(table, {codecs::lightmap_mesh_key(actor, m), first, vertex_counts[m]});
    }
}

std::optional<u64> light_new_instance(codecs::StaticInstanceResource& table, std::span<const u8> pool, std::vector<u8>& added, const model::Document& doc,
                                      const model::ActorImage& placed, std::span<const u32> vertex_counts,
                                      codecs::StaticInstance& instance) {
    const std::optional<LitDonor> donor = nearest_lit_donor(table, doc, placed.transform.pos);   // transforms are world-space (A13)
    if (!donor) return std::nullopt;

    instance.word8 = donor->row->word8;
    append_lightmap_rows(table, added, vertex_counts, instance.actor, uv_inside_chart(pool, *donor->span));
    return donor->page;
}

// The Document-side closure of one static model from a donor table: its asset row, its shaderset
// run and the placed actor's instance row, copied from the donor actor's.
//
// A model with no stock donor (an imported mesh) needs a one-row donor table built for it. Its
// fields split three ways:
//   authored from the mesh:  asset.model (the mesh resource's name); asset.shaderset_row_count and the
//                            run it counts, one shaderset per SGMeshShaderSet of the mesh (the engine
//                            hard-errors on a mismatch); the actor's CLevelAABBCR / CBoundingSphereCR
//                            bounds, baked from the vertices at the actor's CTransformCR init pose,
//                            which is the reference PlacementPoses moves them from.
//   stock constants:         instance.reserved = 0; instance flag is carried,
//                            not interpreted, so take the value most rows of the target level carry
//                            rather than inventing one.
//   derived, never authored: asset.first_shaderset and instance.actor (here); instance.model_slot,
//                            row order (X4) and asset_word, the probe index (probe_choice.hpp), at export.
//   lighting (here):         word8 and one `meshes` row per entry of `lit_vertex_counts` (the vertex
//                            count of each of the model's meshes), see light_new_instance. An empty
//                            list is a model that is not lightmapped: no rows and word8 = kNoLightmap.
//                            asset.lightmap_page is the page the borrowed instance's model reads, and
//                            kNoLightmapPage when the model is unlit, for a stock donor too: the lit
//                            page differs per level, so the donor level's page may name an empty one here.
//                            `donor_charts` (one per lit mesh; empty when there are none to keep)
//                            are recorded beside the pool by the new rows' keys: a bake charts from them.
// `placed` may already own a row: a prop swapped to the model. Its row is replaced, not joined, so the prop is
// lit and exported from a row of its own model with no other prop of it placed. A model the table already has gets
// only that instance row and lighting, and only when no placed prop of it keeps a row (persist::model_has_row_source).
// No resource_map entry is added for any placed model.
Result<std::vector<model::BodyPatch>> static_model_closure(const codecs::StaticInstanceResource& donor, u64 donor_actor,
                                                           u64 model, std::span<const u32> lit_vertex_counts,
                                                           std::span<const std::vector<u32>> donor_charts,
                                                           const model::Document& doc,
                                                           const model::ActorImage& placed) {
    using Patches = std::vector<model::BodyPatch>;
    const model::Resource* resource = static_instance_resource(doc);
    const auto* body = resource ? std::get_if<model::OpaqueBody>(&resource->body) : nullptr;
    Result<codecs::StaticInstanceResource> decoded = decode_document_table(doc);
    if (!decoded.has_value() || body == nullptr) return forward<Patches>(decoded);
    codecs::StaticInstanceResource& table = decoded.value();

    const auto has_model = [model](const codecs::StaticInstanceAsset& a) { return a.model == model; };
    // A model the table has needs no rows while a placed prop of it keeps one: copies export from that prop's row.
    // With none left (every stock prop of it deleted), the placed prop gets a row of its own, as for a model it lacks.
    auto held = std::find_if(table.assets.begin(), table.assets.end(), has_model);
    if (held != table.assets.end() && persist::model_has_row_source(doc, table, model, static_cast<u64>(placed.nodeid))) return Result<Patches>(Patches{});

    const auto asset = std::find_if(donor.assets.begin(), donor.assets.end(), has_model);
    const auto row = std::find_if(donor.instances.begin(), donor.instances.end(),
                                  [donor_actor](const codecs::StaticInstance& r) { return r.actor == donor_actor; });
    const bool donor_complete = asset != donor.assets.end() && row != donor.instances.end()
                                && u64{asset->first_shaderset} + asset->shaderset_row_count <= donor.shadersets.size();

    // The table gives a model one shaderset run, which draws every instance of it in the level: its shaders,
    // emissive included. A row the level already holds keeps its run unless no other object draws the model
    // (a blank map keeps the rows of the scenery it deleted), and then the donor's run replaces it.
    bool held_asset = held != table.assets.end();
    std::optional<Diagnostic> level_run;
    if (held_asset && donor_complete) {
        const auto same_run = [&] {
            return held->shaderset_row_count == asset->shaderset_row_count
                   && u64{held->first_shaderset} + held->shaderset_row_count <= table.shadersets.size()
                   && std::equal(donor.shadersets.begin() + asset->first_shaderset,
                                 donor.shadersets.begin() + asset->first_shaderset + asset->shaderset_row_count,
                                 table.shadersets.begin() + held->first_shaderset,
                                 [](const codecs::KeyValue64& a, const codecs::KeyValue64& b) { return a.key == b.key && a.value == b.value; });
        };
        const bool drawn_here = std::any_of(doc.actors.begin(), doc.actors.end(), [&](const model::Actor& a) {
            return a.nodeid != placed.nodeid && model_of(a.components) == model;
        });
        if (!same_run() && (drawn_here || g_keep_stale_run)) {
            level_run = Diagnostic{Severity::Warning, "CB.SI.LEVEL_RUN",
                      "This level already has objects of this prop's model, and a level draws every object of one model with "
                      "the same shaders. The copy is drawn with this level's shaders, so its glow and surface can look different "
                      "from the level it came from.",
                      foundation::id_name(model, foundation::IdKind::Model), {}, model, foundation::IdKind::Model};
        }
        if (!same_run() && !level_run) {
            const u32 old_first = held->first_shaderset, old_count = held->shaderset_row_count;
            table.shadersets.erase(table.shadersets.begin() + old_first,
                                   table.shadersets.begin() + std::min<std::size_t>(table.shadersets.size(), u64{old_first} + old_count));
            table.assets.erase(held);
            for (codecs::StaticInstanceAsset& a : table.assets) {
                if (a.first_shaderset > old_first) a.first_shaderset -= old_count;
            }
            held = table.assets.end();
            held_asset = false;
        }
    }
    if (!donor_complete) {
        return refuse<Patches>("CB.SI.DONOR", "The prop's own level does not describe its model completely, so it cannot be moved to this level.",
                               model, foundation::IdKind::Model);
    }

    std::size_t at = static_cast<std::size_t>(held - table.assets.begin());
    if (!held_asset) {
        at = static_cast<std::size_t>(
            std::lower_bound(table.assets.begin(), table.assets.end(), model,
                             [](const codecs::StaticInstanceAsset& a, u64 m) { return signed_less(a.model, m); })
            - table.assets.begin());
        // The new model's shaderset run sits where its asset row does, as the stock tables lay them out.
        const u32 run_at = at < table.assets.size() ? table.assets[at].first_shaderset : static_cast<u32>(table.shadersets.size());
        const u32 count = asset->shaderset_row_count;
        for (codecs::StaticInstanceAsset& a : table.assets) {
            if (a.first_shaderset >= run_at) a.first_shaderset += count;
        }
        table.shadersets.insert(table.shadersets.begin() + run_at, donor.shadersets.begin() + asset->first_shaderset,
                                donor.shadersets.begin() + asset->first_shaderset + count);
        codecs::StaticInstanceAsset added = *asset;
        added.first_shaderset = run_at;
        added.lightmap_page = codecs::kNoLightmapPage;
        table.assets.insert(table.assets.begin() + static_cast<std::ptrdiff_t>(at), added);
    }

    codecs::StaticInstance instance = *row;
    instance.actor = static_cast<u64>(placed.nodeid);
    const auto row_of_placed = [&table, actor = instance.actor] {
        return std::find_if(table.instances.begin(), table.instances.end(), [actor](const codecs::StaticInstance& r) { return r.actor == actor; });
    };
    // A prop swapped to the model gets this row in place of its old one. It keeps the old row's model_slot, part of the
    // shipped permutation, and its probe word, which the game chose for where the prop stands, not for its model (the
    // export keeps it while the prop stays there). A new prop takes the next slot so the Document's table stays a
    // permutation even after copies, which get no row until export; the export derives the real slot and probe.
    const bool replaces = row_of_placed() != table.instances.end();
    instance.model_slot = replaces ? row_of_placed()->model_slot : static_cast<u32>(table.instances.size());
    instance.asset_word = replaces ? row_of_placed()->asset_word : codecs::kNoProbeWord;
    const std::size_t replaced_spans = replaces ? codecs::lightmap_meshes_of(table, instance.actor).size() : 0;

    Patches patches;
    Result<Patches> out(Patches{});
    if (level_run) out.add(*level_run);
    const model::Resource* pool_resource = lightmap_uv_resource(doc);
    const auto* pool_body = pool_resource ? std::get_if<model::OpaqueBody>(&pool_resource->body) : nullptr;
    Result<std::vector<u8>> pool = pool_body ? codecs::lightmap_uv_model_from_body(*pool_body)
                                             : Result<std::vector<u8>>(std::vector<Diagnostic>{});
    std::optional<model::OpaqueBody> uv_after;   // set when the pool body changes
    if (replaces && pool_body != nullptr) {
        // The replaced row's carried charts were cut for the old model's meshes.
        model::OpaqueBody dropped = *pool_body;
        Result<bool> changed = codecs::drop_carried_charts(dropped, table, instance.actor);
        if (!changed.has_value()) return forward<Patches>(changed);
        if (changed.value()) uv_after = std::move(dropped);
    }
    instance.word8 = codecs::kNoLightmap;
    std::size_t written_spans = 0;
    if (!lit_vertex_counts.empty()) {
        std::optional<u64> page;
        std::vector<u8> added_uvs;
        bool awaits_bake = false;
        if (pool.has_value() && pool.value().size() == table.lightmap_uv_bytes) {
            // A replaced row still holds its baked lighting here, so the swapped prop is its own nearest lit instance.
            page = light_new_instance(table, pool.value(), added_uvs, doc, placed, lit_vertex_counts, instance);
            // Nothing in the level is baked to borrow from (it never had a bake): the rows carry the donor's
            // charts, and stay unlit until a bake charts them onto the level's page.
            awaits_bake = !page && donor_charts.size() == lit_vertex_counts.size();
            if (awaits_bake) append_lightmap_rows(table, added_uvs, lit_vertex_counts, instance.actor, {});
        }
        if (awaits_bake) {
            out.add({Severity::Warning, "CB.SI.AWAITS_BAKE",
                     "The prop is placed without finished lighting, because this level's lighting was never finished: press Finish lighting "
                     "to light it before playing.",
                     foundation::id_name(model, foundation::IdKind::Model), {}, model, foundation::IdKind::Model});
        }
        if (page || awaits_bake) {
            // A held asset row's page goes too: no other placed prop reads it (none keeps a row of the model).
            if (page) table.assets[at].lightmap_page = *page;
            written_spans = lit_vertex_counts.size();
            codecs::DonorCharts own_charts;
            if (donor_charts.size() == lit_vertex_counts.size()) {
                for (u32 m = 0; m < lit_vertex_counts.size(); ++m) own_charts[codecs::lightmap_mesh_key(instance.actor, m)] = donor_charts[m];
            }
            std::optional<model::BodyPatch> in_place = uv_after ? std::nullopt : codecs::lightmap_uv_rows_added(*pool_body, added_uvs, own_charts);
            if (in_place) {
                patches.push_back(std::move(*in_place));
            } else {
                pool.value().insert(pool.value().end(), added_uvs.begin(), added_uvs.end());
                model::OpaqueBody after = codecs::lightmap_uv_body_with_pool(uv_after.value_or(*pool_body), std::move(pool.value()));
                if (!own_charts.empty()) {
                    Result<codecs::DonorCharts> charts = codecs::recorded_donor_charts(after);
                    if (!charts.has_value()) return forward<Patches>(charts);
                    for (auto& [key, chart] : own_charts) charts.value()[key] = std::move(chart);
                    after = codecs::lightmap_uv_body_with_donor_charts(std::move(after), charts.value());
                }
                uv_after = std::move(after);
            }
        } else {
            out.add({Severity::Warning, "CB.SI.UNLIT",
                     "The prop is placed without baked lighting and will render black in game: this level has no "
                     "baked prop to borrow lighting from, or its project predates the lightmap UV model (re-import "
                     "the level).",
                     foundation::id_name(model, foundation::IdKind::Model), {}, model, foundation::IdKind::Model});
        }
    }
    if (uv_after) {
        model::BodyPatch uvs;
        uvs.kind = pool_resource->kind;
        uvs.name = pool_resource->name;
        uvs.before = *pool_body;
        uvs.after = std::move(*uv_after);
        patches.push_back(std::move(uvs));
    }
    // A replaced span the new rows did not overwrite would light the new model with one of the old model's meshes.
    std::vector<u64> stale_keys;
    for (std::size_t m = written_spans; m < replaced_spans; ++m) stale_keys.push_back(codecs::lightmap_mesh_key(instance.actor, static_cast<u32>(m)));
    std::erase_if(table.meshes, [&](const codecs::StaticInstanceMesh& span) { return std::ranges::find(stale_keys, span.bake_id) != stale_keys.end(); });
    if (replaces) {
        *row_of_placed() = instance;
    } else {
        const auto slot = std::lower_bound(table.instances.begin(), table.instances.end(), instance.actor,
                                           [](const codecs::StaticInstance& r, u64 actor) { return signed_less(r.actor, actor); });
        table.instances.insert(slot, instance);
    }

    Result<std::vector<u8>> bytes = codecs::encode_static_instance_resource(table);
    if (!bytes.has_value()) return forward<Patches>(bytes);
    model::BodyPatch patch;
    patch.kind = resource->kind;
    patch.name = resource->name;
    patch.native = true;
    for (const model::OpaqueRawField& written : codecs::static_instance_model_to_body(std::move(bytes.value())).fields) {
        const auto stored = std::ranges::find(body->fields, written.id, &model::OpaqueRawField::id);   // there: the table was decoded from it
        const u32  id = static_cast<u32>(written.id);
        patch.sizes_before.push_back({id, stored->bytes.size()});
        for (model::FieldSplice& s : model::field_splices(id, stored->bytes, written.bytes)) patch.field_splices.push_back(std::move(s));
    }
    if (!replaces) patch.row_notes.push_back({instance.actor, true});
    patches.insert(patches.begin(), std::move(patch));
    out.value() = std::move(patches);
    return out;
}

// ── The load list ──────────────────────────────────────────────────────────────────────────────

struct Reader {
    std::span<const u8> bytes;
    std::size_t         at{};
    bool                ok{true};
    template <class T>
    T get() {
        T v{};
        if (at + sizeof v > bytes.size()) {
            ok = false;
            return v;
        }
        std::memcpy(&v, bytes.data() + at, sizeof v);
        at += sizeof v;
        return v;
    }
};

template <class T>
void put(std::vector<u8>& out, T v) {
    const auto* p = reinterpret_cast<const u8*>(&v);
    out.insert(out.end(), p, p + sizeof v);
}

u64 row_value(const model::FieldValue& value) {
    if (const auto* symbol = std::get_if<Symbol64>(&value.v)) return static_cast<u64>(*symbol);
    if (const auto* raw = std::get_if<u64>(&value.v)) return *raw;
    return 0;
}

}  // namespace

Result<std::unique_ptr<LoadedLevel>> import_level_document(const fs::path& corpus, const std::string& level,
                                                           bool model_collision) {
    auto loaded = std::make_unique<LoadedLevel>();
    loaded->stack.editor().set_level_name(level);
    loaded->doc.identity.parent = IdentityFactory::null_token();
    Result<ImportReport> report = import_stock_level(loaded->doc, loaded->stack, {corpus, level, {}, model_collision});
    if (!report.has_value()) return forward<std::unique_ptr<LoadedLevel>>(report);
    loaded->stack.take_deltas();
    return Result<std::unique_ptr<LoadedLevel>>(std::move(loaded));
}

std::vector<u64> row_values(const model::Document& doc) { return row_values(doc, load_list_seed_values(doc)); }

std::vector<u64> row_values(const model::Document& doc, std::span<const u64> seeds) {
    std::vector<u64> out;
    for (const model::Actor& a : doc.actors) {
        for (const model::ComponentInstance& comp : a.components) {
            for (const auto& field : comp.fields) {
                const u64 v = row_value(field.second);
                if (v != 0 && v != ~0ull) out.push_back(v);
            }
        }
    }
    for (const u64 v : seeds) {
        if (v != 0 && v != ~0ull) out.push_back(v);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

u64 palette_cache_key(const fs::path& corpus, std::vector<std::string> levels, std::string_view build) {
    std::sort(levels.begin(), levels.end());
    levels.erase(std::unique(levels.begin(), levels.end()), levels.end());
    return corpus_key(corpus, levels, build);
}

bool Palette::read_last(const fs::path& corpus, const fs::path& cache_file) {
    corpus_ = corpus;
    return read_cache(cache_file, std::nullopt, entries_) && !entries_.empty();
}

Result<Palette::BuildStats> Palette::build(const fs::path& corpus, std::vector<std::string> levels, const fs::path& cache_file,
                                           const std::function<void(std::size_t)>& on_level) {
    const auto t0 = std::chrono::steady_clock::now();
    std::sort(levels.begin(), levels.end());
    levels.erase(std::unique(levels.begin(), levels.end()), levels.end());
    corpus_ = corpus;
    loaded_.clear();
    loaded_order_.clear();
    held_template_.reset();
    entry_of_model_.clear();
    BuildStats stats;
    stats.levels = levels.size();
    const u64 key = corpus_key(corpus, levels, running_build_identity());
    if (!cache_file.empty() && read_cache(cache_file, key, entries_)) {
        stats.from_cache = true;
    } else {
        std::vector<Diagnostic> skipped;
        entries_.clear();
        std::size_t done = 0;
        for (const std::string& level : levels) {
            if (on_level) on_level(done++);
            // The index reads actors and the static instances only; attributing collision to every
            // prop of 32 levels would quadruple the cold build for nothing it lists.
            Result<std::unique_ptr<LoadedLevel>> loaded = import_level_document(corpus, level, false);
            if (!loaded.has_value()) {
                ++stats.failed;
                skipped.push_back({Severity::Warning, "CB.INDEX.LEVEL", "The Content panel skipped a level that did not import.", level, {}});
                continue;
            }
            std::vector<PaletteEntry> found = index_level(level, loaded.value()->doc);
            entries_.insert(entries_.end(), std::make_move_iterator(found.begin()), std::make_move_iterator(found.end()));
        }
        if (!cache_file.empty() && stats.failed == 0) write_cache(cache_file, key, entries_);
        stats.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        Result<BuildStats> out(stats);
        for (Diagnostic& d : skipped) out.add(std::move(d));
        return out;
    }
    stats.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return Result<BuildStats>(stats);
}

std::optional<std::size_t> Palette::entry_for(std::string_view level, u64 model) const {
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].model == model && entries_[i].level == level) return i;
    }
    return std::nullopt;
}

std::optional<std::size_t> Palette::entry_drawing(u64 model) {
    if (entry_of_model_.empty()) {
        entry_of_model_.reserve(entries_.size());
        for (std::size_t i = 0; i < entries_.size(); ++i) {
            const auto [at, added] = entry_of_model_.try_emplace(entries_[i].model, i);
            if (!added && entries_[at->second].physics() && !entries_[i].physics()) at->second = i;
        }
    }
    const auto found = entry_of_model_.find(model);
    return found != entry_of_model_.end() ? std::optional<std::size_t>(found->second) : std::nullopt;
}

std::optional<persist::StockTableState> Palette::stock_table_state(std::string_view type_name) {
    if (const auto memo = stock_tables_.find(type_name); memo != stock_tables_.end()) return memo->second;
    std::map<std::string, std::size_t> sizes;
    for (const PaletteEntry& e : entries_) ++sizes[e.level];
    std::vector<std::pair<std::size_t, std::string>> by_size;
    for (const auto& [level, count] : sizes) by_size.emplace_back(count, level);
    std::ranges::sort(by_size, [](const auto& a, const auto& b) { return a.first != b.first ? a.first > b.first : a.second < b.second; });
    std::optional<persist::StockTableState> found;
    for (const auto& [count, level] : by_size) {
        Result<const model::Document*> doc = level_document(level);
        if (!doc.has_value()) continue;
        if (const model::Resource* state = codecs::table_state(*doc.value(), type_name)) {
            found = persist::StockTableState{*state, level};
            break;
        }
    }
    if (!entries_.empty()) stock_tables_.emplace(std::string(type_name), found);
    return found;
}

Result<const model::Document*> Palette::level_document(const std::string& level) {
    if (const auto it = loaded_.find(level); it != loaded_.end()) return Result<const model::Document*>(&it->second->doc);
    Result<std::unique_ptr<LoadedLevel>> loaded = import_level_document(corpus_, level);
    if (!loaded.has_value()) return forward<const model::Document*>(loaded);
    hold_level(level, std::move(loaded.value()));
    return Result<const model::Document*>(&loaded_.at(level)->doc);
}

std::shared_ptr<const LoadedLevel> Palette::held_level(const std::string& level) const {
    const auto it = loaded_.find(level);
    return it != loaded_.end() ? it->second : nullptr;
}

void Palette::hold_level(const std::string& level, std::shared_ptr<const LoadedLevel> loaded) {
    if (loaded_.contains(level)) return;
    if (loaded_order_.size() >= kLevelsKept) {
        loaded_.erase(loaded_order_.front());
        loaded_order_.erase(loaded_order_.begin());
    }
    loaded_order_.push_back(level);
    loaded_.emplace(level, std::move(loaded));
}

namespace {

// "prop 12786D05", "physics object 0A1B2C3D": the labels unnamed entries carried before they were
// numbered within their level.
bool hex_label(const std::string& label) {
    for (std::string_view prefix : {std::string_view("prop "), std::string_view("physics object ")}) {
        if (label.size() == prefix.size() + 8 && label.starts_with(prefix)
            && std::all_of(label.begin() + static_cast<std::ptrdiff_t>(prefix.size()), label.end(),
                           [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; })) {
            return true;
        }
    }
    return false;
}

}  // namespace

void Palette::relabel(const std::function<std::string(u64)>& lookup) {
    std::unordered_map<std::string, u32> unnamed_props, unnamed_objects;
    const auto numbered = [](const std::string& level_name, std::string_view kind, u32& count) {
        std::string level = level_name.starts_with("mpl_") ? level_name.substr(4) : level_name;
        std::replace(level.begin(), level.end(), '_', ' ');
        return level + " " + std::string(kind) + " " + std::to_string(++count);
    };
    for (PaletteEntry& e : entries_) {
        if (!e.label.empty() && !e.label.starts_with("0x") && !hex_label(e.label)) continue;
        if (e.physics()) {
            const std::string name = lookup(e.actor);
            e.label = name.empty() ? numbered(e.level, "physics object", unnamed_objects[e.level]) : label_of(name);
            continue;
        }
        std::string name = lookup(e.actor);
        if (name.empty()) name = lookup(e.model);
        if (name.empty()) {
            e.label = numbered(e.level, "prop", unnamed_props[e.level]);
            e.category = "other";
            continue;
        }
        e.label = label_of(name);
        e.category = category_of(name);
    }
}

namespace {

const model::Resource* opaque_named(const model::Document& doc, std::string_view type_name) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(type_name)));
    for (const model::Resource& res : doc.resources) {
        if (res.kind == model::ResourceKind::Opaque && res.name == name && std::holds_alternative<model::OpaqueBody>(res.body)) {
            return &res;
        }
    }
    return nullptr;
}

// The collision the donor level baked for its prop `actor`, in model space; static collision is
// baked per level, so a placed copy must bring it along.
std::optional<codecs::CarriedCollision> donor_collision(const model::Document& donor, u64 actor) {
    const model::Resource* bvh = opaque_named(donor, codecs::bvh_emitter().type_name);
    if (bvh == nullptr) return std::nullopt;
    const Result<codecs::BvhModel> collision = codecs::bvh_model_from_body(std::get<model::OpaqueBody>(bvh->body));
    if (!collision.has_value()) return std::nullopt;
    const model::Resource* materials = opaque_named(donor, codecs::material_types_emitter().type_name);
    return codecs::collision_of_prop(collision.value(), materials ? &std::get<model::OpaqueBody>(materials->body) : nullptr, actor);
}

// What a copy of `actor`, which draws `model` in `donor`, brings along: its table rows, charts and collision.
ActorClosure donor_closure(const model::Document& donor, std::shared_ptr<const codecs::StaticInstanceResource> donor_table, u64 actor, u64 model) {
    // The donor's own rows give each mesh's vertex count, and their absence says the model is not
    // lightmapped. Its word8 and UVs index the DONOR level's atlas, so neither is drawn with here;
    // the UVs are kept as the charts a bake of this level re-packs.
    std::vector<u32> lit_vertex_counts;
    const std::vector<codecs::StaticInstanceMesh> spans = codecs::lightmap_meshes_of(*donor_table, actor);
    for (const codecs::StaticInstanceMesh& m : spans) lit_vertex_counts.push_back(m.lightmap_vertex_count);
    std::optional<codecs::CarriedCollision> collision = donor_collision(donor, actor);
    if (collision) collision->asset = model;
    return [donor_table = std::move(donor_table), actor, model, lit_vertex_counts, charts = donor_charts_of(donor, spans),
            collision = std::move(collision)](const model::Document& doc, const model::ActorImage& placed) {
        Result<std::vector<model::BodyPatch>> out = static_model_closure(*donor_table, actor, model, lit_vertex_counts, charts, doc, placed);
        if (out.has_value() && collision) {
            if (std::optional<model::BodyPatch> carried = codecs::carry_collision_patch(doc, *collision)) out.value().push_back(std::move(*carried));
        }
        if (out.has_value() && !out.value().empty() && charts.size() != lit_vertex_counts.size()) {
            out.add({Severity::Warning, "CB.SI.DONOR_UV",
                     "The prop's own level has no lightmap UVs for it, so a lighting bake gives each of its meshes one "
                     "constant light value instead of its own lightmap. Re-import that level, then place the prop again.",
                     foundation::id_name(model, foundation::IdKind::Model), {}, model, foundation::IdKind::Model});
        }
        return out;
    };
}

}  // namespace

Result<persist::ActorTemplate> Palette::template_of(std::size_t index) {
    using Template = persist::ActorTemplate;
    if (index >= entries_.size()) return refuse<Template>("CB.ENTRY", "That Content entry no longer exists; the index was rebuilt.");
    if (!holds_template(index)) {
        const PaletteEntry entry = entries_[index];
        Result<const model::Document*> donor = level_document(entry.level);
        if (!donor.has_value()) return forward<Template>(donor);
        Result<Template> tmpl = template_from_entry(*donor.value(), entry);
        if (!tmpl.has_value()) return tmpl;
        hold_template(index, std::move(tmpl.value()));
    }
    return Result<Template>(held_template_->second);
}

Result<persist::ActorTemplate> template_from_entry(const model::Document& donor, const PaletteEntry& entry) {
    using Template = persist::ActorTemplate;
    const model::Actor* actor = model::find_actor_by_nodeid(donor, static_cast<ActorNameHash>(entry.actor));
    if (actor == nullptr) return refuse<Template>("CB.ENTRY.ACTOR", "The prop's level no longer holds the actor it was indexed from; rebuild the index.", entry.level);
    Result<Template> tmpl = persist::template_from_actor(donor, actor->id);
    if (tmpl.has_value() && tmpl.value().name.empty()) {
        // The copy is named after its Content tile, not after its source's nodeid.
        std::string name = entry.label;
        std::transform(name.begin(), name.end(), name.begin(), [](char c) {
            return std::isalnum(static_cast<unsigned char>(c)) ? static_cast<char>(std::tolower(static_cast<unsigned char>(c))) : '_';
        });
        tmpl.value().name = std::move(name);
    }
    if (!tmpl.has_value()) return tmpl;
    Result<std::optional<model::SceneNode>> node = persist::CopiedShapes(donor).node_of(*actor);
    if (!node.has_value()) return forward<Template>(node);
    tmpl.value().scene_node = std::move(node.value());
    if (entry.physics() || entry.instance) return tmpl;

    Result<codecs::StaticInstanceResource> table = decode_document_table(donor);
    if (!table.has_value()) return forward<Template>(table);
    tmpl.value().closure = donor_closure(donor, std::make_shared<const codecs::StaticInstanceResource>(std::move(table.value())),
                                         entry.actor, entry.model);
    return tmpl;
}

Result<std::vector<persist::ActorTemplate>> document_templates(const model::Document& source, std::span<const ActorId> ids,
                                                               const std::unordered_map<u64, u64>& renamed) {
    using Templates = std::vector<persist::ActorTemplate>;
    std::shared_ptr<const codecs::StaticInstanceResource> table;
    std::unordered_map<u64, u64>                          row_of_model;   // model -> an object with a row of its own
    std::unordered_set<u64>                               has_row;
    if (Result<codecs::StaticInstanceResource> decoded = decode_document_table(source); decoded.has_value()) {
        for (codecs::StaticInstanceAsset& asset : decoded.value().assets) {
            if (const auto to = renamed.find(asset.model); to != renamed.end()) asset.model = to->second;
        }
        for (const codecs::StaticInstance& row : decoded.value().instances) has_row.insert(row.actor);
        for (const model::Actor& a : source.actors) {
            const std::optional<u64> drawn = static_model_of(a);
            if (drawn && has_row.contains(static_cast<u64>(a.nodeid))) row_of_model.emplace(*drawn, static_cast<u64>(a.nodeid));
        }
        table = std::make_shared<const codecs::StaticInstanceResource>(std::move(decoded.value()));
    }
    Templates             out;
    persist::CopiedShapes shapes(source);
    for (const ActorId id : ids) {
        Result<persist::ActorTemplate> tmpl = persist::template_from_actor(source, id);
        if (!tmpl.has_value()) return forward<Templates>(tmpl);
        const model::Actor& actor = *model::find_actor(source, id);
        const u64           nodeid = static_cast<u64>(actor.nodeid);
        Result<std::optional<model::SceneNode>> node = shapes.node_of(actor);
        if (!node.has_value()) return forward<Templates>(node);
        tmpl.value().scene_node = std::move(node.value());
        if (const std::optional<u64> drawn = static_model_of(actor); drawn && table) {
            // A copy made in its map shares the row of the object it was copied from.
            const auto shared = row_of_model.find(*drawn);
            if (has_row.contains(nodeid) || shared != row_of_model.end()) {
                tmpl.value().closure = donor_closure(source, table, has_row.contains(nodeid) ? nodeid : shared->second, *drawn);
            } else {
                const auto mesh = std::ranges::find_if(source.resources, [&](const model::Resource& r) {
                    const auto name = renamed.find(static_cast<u64>(r.name));
                    return r.kind == model::ResourceKind::Mesh && (name != renamed.end() ? name->second : static_cast<u64>(r.name)) == *drawn;
                });
                if (mesh != source.resources.end()) {
                    const auto& body = std::get<model::MeshBody>(mesh->body);
                    tmpl.value().closure = document_mesh_closure(*drawn, static_cast<u32>(body.submeshes.size()), static_cast<u32>(body.positions.size()));
                }
            }
        }
        out.push_back(std::move(tmpl.value()));
    }
    return Result<Templates>(std::move(out));
}

namespace {

Quat quat_mul(const Quat& a, const Quat& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

Quat quat_conj(const Quat& q) { return {-q.x, -q.y, -q.z, q.w}; }

Vec3 quat_rotate(const Quat& q, const Vec3& v) {
    const Quat p = quat_mul(quat_mul(q, {v.x, v.y, v.z, 0.f}), quat_conj(q));
    return {p.x, p.y, p.z};
}

// `child` keeps its offset and rotation relative to `from` once `from` is moved to `to`.
Trs relocated(const Trs& child, const Trs& from, const Trs& to) {
    const Quat turn = quat_mul(to.rot, quat_conj(from.rot));
    const Vec3 offset = quat_rotate(turn, {child.pos.x - from.pos.x, child.pos.y - from.pos.y, child.pos.z - from.pos.z});
    Trs out = child;
    out.rot = quat_mul(turn, child.rot);
    out.pos = {to.pos.x + offset.x, to.pos.y + offset.y, to.pos.z + offset.z};
    return out;
}

}  // namespace

Result<std::vector<PaletteChild>> Palette::children_of(std::size_t index, const Trs& at) {
    using Children = std::vector<PaletteChild>;
    if (index >= entries_.size()) return refuse<Children>("CB.ENTRY", "That Content entry no longer exists; the index was rebuilt.");
    const PaletteEntry entry = entries_[index];
    Result<const model::Document*> donor = level_document(entry.level);
    if (!donor.has_value()) return forward<Children>(donor);
    const model::Document& doc = *donor.value();
    const model::Actor* root = model::find_actor_by_nodeid(doc, static_cast<ActorNameHash>(entry.actor));
    if (root == nullptr) return refuse<Children>("CB.ENTRY.ACTOR", "The prop's level no longer holds the actor it was indexed from; rebuild the index.", entry.level);

    std::vector<const model::Actor*> order{root};   // parents first: order[i]'s parent precedes it
    for (std::size_t i = 0; i < order.size(); ++i) {
        for (const model::Actor& a : doc.actors) {
            if (a.parent == order[i]->id) order.push_back(&a);
        }
    }
    Children              out;
    persist::CopiedShapes shapes(doc);
    for (std::size_t i = 1; i < order.size(); ++i) {
        Result<persist::ActorTemplate> tmpl = persist::template_from_actor(doc, order[i]->id);
        if (!tmpl.has_value()) return forward<Children>(tmpl);
        Result<std::optional<model::SceneNode>> node = shapes.node_of(*order[i]);
        if (!node.has_value()) return forward<Children>(node);
        tmpl.value().scene_node = std::move(node.value());
        const auto parent = std::find_if(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(i),
                                         [&](const model::Actor* a) { return a->id == *order[i]->parent; });
        out.push_back({std::move(tmpl.value()), relocated(order[i]->transform, root->transform, at),
                       static_cast<std::size_t>(parent - order.begin())});
    }
    return Result<Children>(std::move(out));
}

Result<persist::ActorTemplate> Palette::grab_donor(const model::Actor& actor) {
    using Class = model::physics::GrabClass;
    const Class wanted = model::physics::grab_class(actor);
    const auto best_of = [&](auto&& admits) {
        const PaletteEntry* best = nullptr;
        for (const PaletteEntry& e : entries_) {
            if (!e.physics() || e.grab_rows == 0 || !admits(e.grab_class)) continue;
            if (best == nullptr || e.grab_rows > best->grab_rows
                || (e.grab_rows == best->grab_rows && std::tie(e.level, e.actor) < std::tie(best->level, best->actor))) {
                best = &e;
            }
        }
        return best;
    };
    const PaletteEntry* donor = best_of([&](Class c) { return c == wanted; });
    if (donor == nullptr && wanted != Class::Disc) donor = best_of([](Class c) { return c != Class::Disc; });
    if (donor == nullptr) {
        return refuse<persist::ActorTemplate>("CB.GRAB.NO_DONOR",
                                              "No stock object of this kind is grabbable, so there are no grab components "
                                              "to copy: the Library has not finished indexing, or no level ships one.");
    }
    const std::string level = donor->level;
    const u64 nodeid = donor->actor;
    Result<const model::Document*> doc = level_document(level);
    if (!doc.has_value()) return forward<persist::ActorTemplate>(doc);
    const model::Actor* a = model::find_actor_by_nodeid(*doc.value(), static_cast<ActorNameHash>(nodeid));
    if (a == nullptr) return refuse<persist::ActorTemplate>("CB.ENTRY.ACTOR", "The grab donor's level no longer holds it; rebuild the index.", level);
    return persist::template_from_actor(*doc.value(), a->id);
}

Result<persist::SourceLevel> Palette::source_level(std::size_t index) {
    if (index >= entries_.size()) return refuse<persist::SourceLevel>("CB.ENTRY", "That Content entry no longer exists; the index was rebuilt.");
    const std::string level = entries_[index].level;
    Result<const model::Document*> doc = level_document(level);
    if (!doc.has_value()) return forward<persist::SourceLevel>(doc);
    return persist::source_level(*doc.value(), level);
}

Result<persist::AuthoredCommand> author_palette_add(Palette& palette, const model::Document& target, std::size_t entry,
                                                    const Trs& at, std::string_view map_name) {
    Result<persist::ActorTemplate> tmpl = palette.template_of(entry);
    if (!tmpl.has_value()) return forward<persist::AuthoredCommand>(tmpl);
    return persist::author_add(target, tmpl.value(), at, map_name);
}

namespace {

template <class Row, class Key>
Key most_common(const std::vector<Row>& rows, Key (*key_of)(const Row&)) {
    std::map<Key, std::size_t> counts;
    for (const Row& row : rows) ++counts.try_emplace(key_of(row)).first->second;
    return std::max_element(counts.begin(), counts.end(), [](const auto& a, const auto& b) { return a.second < b.second; })->first;
}

// The one-row donor static_model_closure copies from, authored for a Document mesh as its comment
// splits the fields.
Result<codecs::StaticInstanceResource> document_mesh_donor(const model::Document& doc, u64 mesh, u32 submeshes,
                                                           u64 actor, std::optional<ShadersetRow> pinned) {
    using Table = codecs::StaticInstanceResource;
    Result<Table> decoded = decode_document_table(doc);
    if (!decoded.has_value()) return decoded;
    const Table& target = decoded.value();
    if (target.shadersets.empty() || target.instances.empty() || submeshes == 0) {
        return refuse<Table>("IMP.SI.NO_SHADERSET",
                             "This level places no static models, so an imported model has no shaderset to draw with in game.",
                             mesh, foundation::IdKind::Mesh);
    }
    const auto shaderset = pinned ? std::pair{pinned->shaderset, pinned->element}
                                  : most_common<codecs::KeyValue64, std::pair<u64, u64>>(
                                        target.shadersets, [](const codecs::KeyValue64& r) { return std::pair{r.key, r.value}; });
    const auto words = most_common<codecs::StaticInstance, std::tuple<u32, u16>>(
        target.instances, [](const codecs::StaticInstance& r) { return std::tuple{r.word8, r.flag}; });

    Table donor;
    donor.assets.push_back({mesh, 0, submeshes, codecs::kNoLightmapPage});
    donor.shadersets.assign(submeshes, codecs::KeyValue64{shaderset.first, shaderset.second});
    codecs::StaticInstance row;
    row.actor = actor;
    std::tie(row.word8, row.flag) = words;
    row.asset_word = codecs::kNoProbeWord;
    donor.instances.push_back(row);
    return Result<Table>(std::move(donor));
}

}  // namespace

ActorClosure document_mesh_closure(u64 mesh, u32 submeshes, u32 vertices, std::optional<ShadersetRow> row) {
    return [mesh, submeshes, vertices, row](const model::Document& doc, const model::ActorImage& placed) {
        const u64 actor = static_cast<u64>(placed.nodeid);
        Result<codecs::StaticInstanceResource> donor = document_mesh_donor(doc, mesh, submeshes, actor, row);
        if (!donor.has_value()) return forward<std::vector<model::BodyPatch>>(donor);
        // An imported mesh is one mesh row over all its vertices (mesh_image_from_body). Whether its
        // stock shaderset samples the lightmap is not decoded, and a row the shader ignores is
        // harmless while a missing one renders black, so it is always lit.
        const u32 counts[] = {vertices};
        return static_model_closure(donor.value(), actor, mesh, counts, {}, doc, placed);
    };
}

std::optional<u64> static_model_of(const model::Actor& actor) { return model_of(actor.components); }

namespace {

struct DrawPathSpec {
    DrawPath         path;
    std::string_view component, field;
};
constexpr std::array<DrawPathSpec, kDrawPathCount> kDrawPaths{{
    {DrawPath::StaticInstance, "CStaticInstanceModelCRWin10", "asset"},
    {DrawPath::InstanceModel, "CInstanceModelCRWin10", "asset"},
    {DrawPath::MeshList, "CModelCRWin10", "init.modelasset"},
}};

struct DrawPathFields {
    CsNameHash             system{};
    std::optional<FieldId> asset;
};
const std::array<DrawPathFields, kDrawPathCount>& draw_path_fields() {
    static const std::array<DrawPathFields, kDrawPathCount> fields = [] {
        std::array<DrawPathFields, kDrawPathCount> out;
        for (std::size_t i = 0; i < kDrawPathCount; ++i) {
            out[i].system = codecs::system_of_type(kDrawPaths[i].component);
            if (static_cast<u64>(out[i].system) != 0) out[i].asset = codecs::record_field_id(out[i].system, kDrawPaths[i].field);
        }
        return out;
    }();
    return fields;
}

}  // namespace

std::string_view draw_path_component(DrawPath path) noexcept { return kDrawPaths[static_cast<std::size_t>(path)].component; }
std::string_view draw_path_field(DrawPath path) noexcept { return kDrawPaths[static_cast<std::size_t>(path)].field; }

namespace {
std::optional<DrawPath> g_dropped_draw_path;
bool                    g_listing_rest_only = false;
}
void set_dropped_draw_path_mutant(std::optional<DrawPath> path) { g_dropped_draw_path = path; }
void set_listing_rest_only_mutant(bool on) { g_listing_rest_only = on; }
void set_keep_stale_run_mutant(bool on) { g_keep_stale_run = on; }

namespace {
std::vector<DrawnModel> drawn_models(const model::Actor& actor, const codecs::RestModels* rest) {
    const std::array<DrawPathFields, kDrawPathCount>& paths = draw_path_fields();
    std::vector<DrawnModel> out;
    for (std::size_t i = 0; i < kDrawPathCount; ++i) {
        const DrawPath path = kDrawPaths[i].path;
        if (!paths[i].asset || g_dropped_draw_path == path) continue;
        for (const model::ComponentInstance& comp : actor.components) {
            if (comp.system != paths[i].system) continue;
            if (rest != nullptr && path == DrawPath::MeshList &&
                !(g_listing_rest_only ? rest->drawn_in_editor(actor, comp) : rest->ever_drawable(actor, comp))) continue;
            const Symbol64* symbol = field_value<Symbol64>(comp, *paths[i].asset);
            const u64 asset = symbol != nullptr ? static_cast<u64>(*symbol) : 0;
            const bool listed = std::ranges::any_of(out, [&](const DrawnModel& d) { return d.asset == asset && d.path == path; });
            if (asset != 0 && asset != ~u64{0} && !listed) out.push_back({asset, path, &comp});
        }
    }
    return out;
}
}  // namespace

std::vector<DrawnModel> drawn_models(const model::Actor& actor) { return drawn_models(actor, nullptr); }
std::vector<DrawnModel> listed_models(const codecs::RestModels& rest, const model::Actor& actor) { return drawn_models(actor, &rest); }

LightmapPageUpgrade point_imported_models_at_the_level_page(model::Document& doc) {
    LightmapPageUpgrade upgrade;
    Result<codecs::StaticInstanceResource> decoded = decode_document_table(doc);
    if (!decoded.has_value()) return upgrade;
    codecs::StaticInstanceResource& table = decoded.value();

    std::unordered_set<u64> imported;
    for (const model::Resource& r : doc.resources) {
        if (std::holds_alternative<model::MeshBody>(r.body)) imported.insert(static_cast<u64>(r.name));
    }
    std::unordered_set<u64> level_pages;
    for (const codecs::StaticInstanceAsset& a : table.assets) {
        if (!imported.contains(a.model) && a.lightmap_page != codecs::kNoLightmapPage) level_pages.insert(a.lightmap_page);
    }
    // An import already on a page the level's own models read is current; any other page is re-derived,
    // and a stale page must not be lent to its neighbours while that happens.
    std::unordered_map<u64, u64> stale;   // model -> the page it read
    for (codecs::StaticInstanceAsset& a : table.assets) {
        if (!imported.contains(a.model) || level_pages.contains(a.lightmap_page)) continue;
        stale.emplace(a.model, a.lightmap_page);
        a.lightmap_page = codecs::kNoLightmapPage;
    }
    if (stale.empty()) return upgrade;

    std::unordered_map<u64, const model::Actor*> stale_actor;   // nodeid -> an actor placing a stale model
    for (const model::Actor& actor : doc.actors) {
        const std::optional<u64> model = model_of(actor.components);
        if (model && stale.contains(*model)) stale_actor.emplace(static_cast<u64>(actor.nodeid), &actor);
    }
    std::unordered_map<u64, const model::Actor*> lit_instance;   // model -> its first lit instance's actor
    for (const codecs::StaticInstance& row : table.instances) {
        const auto actor = stale_actor.find(row.actor);
        if (row.word8 != codecs::kNoLightmap && actor != stale_actor.end()) {
            lit_instance.emplace(*model_of(actor->second->components), actor->second);
        }
    }
    for (codecs::StaticInstanceAsset& a : table.assets) {
        const auto was = stale.find(a.model);
        if (was == stale.end()) continue;
        const auto lit = lit_instance.find(a.model);
        if (lit == lit_instance.end()) {
            upgrade.unlit += was->second != codecs::kNoLightmapPage ? 1 : 0;
            continue;
        }
        const std::optional<LitDonor> donor = nearest_lit_donor(table, doc, lit->second->transform.pos);
        a.lightmap_page = donor ? donor->page : was->second;
        upgrade.relit += a.lightmap_page != was->second ? 1 : 0;
    }
    if (upgrade.relit + upgrade.unlit == 0) return upgrade;

    Result<std::vector<u8>> bytes = codecs::encode_static_instance_resource(table);
    if (!bytes.has_value()) return {};
    const model::Resource* resource = static_instance_resource(doc);
    for (model::Resource& r : doc.resources) {
        if (&r == resource) r.body = codecs::static_instance_model_to_body(std::move(bytes.value()));
    }
    return upgrade;
}

Result<std::vector<std::pair<ShadersetRow, u32>>> level_shaderset_rows(const model::Document& doc) {
    using Rows = std::vector<std::pair<ShadersetRow, u32>>;
    Result<codecs::StaticInstanceResource> table = decode_document_table(doc);
    if (!table.has_value()) return forward<Rows>(table);
    std::map<std::pair<u64, u64>, u32> uses;
    for (const codecs::KeyValue64& r : table.value().shadersets) ++uses[{r.key, r.value}];
    Rows rows;
    for (const auto& [key, count] : uses) rows.push_back({ShadersetRow{key.first, key.second}, count});
    std::stable_sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    return Result<Rows>(std::move(rows));
}

Result<std::vector<ShadersetRowUser>> level_shaderset_row_users(const model::Document& doc) {
    using Users = std::vector<ShadersetRowUser>;
    Result<codecs::StaticInstanceResource> table = decode_document_table(doc);
    if (!table.has_value()) return forward<Users>(table);
    const codecs::StaticInstanceResource& t = table.value();
    Users users;
    for (const codecs::StaticInstanceAsset& a : t.assets) {
        for (u32 i = 0; i < a.shaderset_row_count && std::size_t{a.first_shaderset} + i < t.shadersets.size(); ++i) {
            const codecs::KeyValue64& r = t.shadersets[a.first_shaderset + i];
            users.push_back({ShadersetRow{r.key, r.value}, a.model, i});
        }
    }
    return Result<Users>(std::move(users));
}

namespace {

// `only` empty: every row of the model's run.
Result<std::optional<model::BodyPatch>> retarget_run(const model::Document& doc, u64 model, std::span<const u32> only, ShadersetRow row) {
    using Patch = std::optional<model::BodyPatch>;
    const model::Resource* resource = static_instance_resource(doc);
    const auto* body = resource ? std::get_if<model::OpaqueBody>(&resource->body) : nullptr;
    Result<codecs::StaticInstanceResource> decoded = decode_document_table(doc);
    if (!decoded.has_value()) return forward<Patch>(decoded);
    if (body == nullptr) return refuse<Patch>("CB.SI.ABSENT", "This level has no static-instance table.", model, foundation::IdKind::Model);
    codecs::StaticInstanceResource& table = decoded.value();
    const auto asset = std::find_if(table.assets.begin(), table.assets.end(),
                                    [&](const codecs::StaticInstanceAsset& a) { return a.model == model; });
    if (asset == table.assets.end()) {
        return refuse<Patch>("CB.SI.NO_MODEL",
                             "This prop's model has no row in the level's static-instance table, so it has no material to change.",
                             model, foundation::IdKind::Model);
    }
    if (u64{asset->first_shaderset} + asset->shaderset_row_count > table.shadersets.size()) {
        return refuse<Patch>("CB.SI.RUN", "The model's shaderset rows run past the level's static-instance table.", model, foundation::IdKind::Model);
    }
    for (const u32 i : only) {
        if (i >= asset->shaderset_row_count) {
            return refuse<Patch>("CB.SI.RUN", "The material slot names a row past the model's shaderset run.", model, foundation::IdKind::Model);
        }
    }
    bool changed = false;
    for (u32 i = 0; i < asset->shaderset_row_count; ++i) {
        if (!only.empty() && std::find(only.begin(), only.end(), i) == only.end()) continue;
        codecs::KeyValue64& r = table.shadersets[asset->first_shaderset + i];
        changed |= r.key != row.shaderset || r.value != row.element;
        r = {row.shaderset, row.element};
    }
    if (!changed) return Result<Patch>(Patch{});
    Result<std::vector<u8>> bytes = codecs::encode_static_instance_resource(table);
    if (!bytes.has_value()) return forward<Patch>(bytes);
    model::BodyPatch patch;
    patch.kind = resource->kind;
    patch.name = resource->name;
    patch.before = *body;
    patch.after = codecs::static_instance_model_to_body(std::move(bytes.value()));
    return Result<Patch>(Patch{std::move(patch)});
}

}  // namespace

Result<std::optional<model::BodyPatch>> retarget_model_shadersets(const model::Document& doc, u64 model, ShadersetRow row) {
    return retarget_run(doc, model, {}, row);
}

Result<std::optional<model::BodyPatch>> retarget_model_shaderset_rows(const model::Document& doc, u64 model, std::span<const u32> indices,
                                                                     ShadersetRow row) {
    if (indices.empty()) return Result<std::optional<model::BodyPatch>>(std::optional<model::BodyPatch>{});
    return retarget_run(doc, model, indices, row);
}

Result<std::optional<model::BodyPatch>> set_model_shaderset_run(const model::Document& doc, u64 model, std::span<const ShadersetRow> rows) {
    using Patch = std::optional<model::BodyPatch>;
    const model::Resource* resource = static_instance_resource(doc);
    const auto* body = resource ? std::get_if<model::OpaqueBody>(&resource->body) : nullptr;
    if (body == nullptr) return Result<Patch>(Patch{});
    Result<codecs::StaticInstanceResource> decoded = decode_document_table(doc);
    if (!decoded.has_value()) return forward<Patch>(decoded);
    codecs::StaticInstanceResource& table = decoded.value();
    const auto asset = std::find_if(table.assets.begin(), table.assets.end(),
                                    [&](const codecs::StaticInstanceAsset& a) { return a.model == model; });
    if (asset == table.assets.end()) return Result<Patch>(Patch{});
    const u32 first = asset->first_shaderset;
    const u32 count = asset->shaderset_row_count;
    if (u64{first} + count > table.shadersets.size()) {
        return refuse<Patch>("CB.SI.RUN", "The model's shaderset rows run past the level's static-instance table.", model, foundation::IdKind::Model);
    }
    std::vector<codecs::KeyValue64> run;
    for (const ShadersetRow& r : rows) run.push_back({r.shaderset, r.element});
    const auto old_begin = table.shadersets.begin() + first;
    if (run.size() == count && std::equal(run.begin(), run.end(), old_begin,
                                          [](const codecs::KeyValue64& a, const codecs::KeyValue64& b) { return a.key == b.key && a.value == b.value; })) {
        return Result<Patch>(Patch{});
    }
    const auto at = table.shadersets.erase(old_begin, old_begin + count);
    table.shadersets.insert(at, run.begin(), run.end());
    const auto grown = static_cast<i64>(run.size()) - static_cast<i64>(count);
    for (codecs::StaticInstanceAsset& a : table.assets) {
        if (a.model != model && a.first_shaderset >= first + count) a.first_shaderset = static_cast<u32>(a.first_shaderset + grown);
    }
    asset->shaderset_row_count = static_cast<u32>(run.size());
    Result<std::vector<u8>> bytes = codecs::encode_static_instance_resource(table);
    if (!bytes.has_value()) return forward<Patch>(bytes);
    model::BodyPatch patch;
    patch.kind = resource->kind;
    patch.name = resource->name;
    patch.before = *body;
    patch.after = codecs::static_instance_model_to_body(std::move(bytes.value()));
    return Result<Patch>(Patch{std::move(patch)});
}

bool document_static_instances(const model::Document& doc, std::vector<u8>& out) {
    const model::Resource* resource = static_instance_resource(doc);
    const auto* body = resource ? std::get_if<model::OpaqueBody>(&resource->body) : nullptr;
    if (body == nullptr) return false;
    Result<std::vector<u8>> bytes = codecs::static_instance_model_from_body(*body);
    if (!bytes.has_value()) return false;
    out = std::move(bytes.value());
    return true;
}

namespace {

Result<std::optional<model::Document>> without_unplaced_table_rows(const model::Document& doc,
                                                                  std::span<const model::CarriedBlob> blobs) {
    using Pruned = std::optional<model::Document>;
    const auto archive_type = static_cast<ResourceTypeHash>(static_cast<u64>(rad_hash(kArchiveType)));
    const auto blob = std::find_if(blobs.begin(), blobs.end(), [&](const model::CarriedBlob& b) { return b.file->type == archive_type; });
    std::vector<u8> table_bytes;
    if (blob == blobs.end() || !document_static_instances(doc, table_bytes)) return Result<Pruned>(Pruned{});
    Result<LoadList> list = decode_load_list(blob->bytes);
    if (!list.has_value()) return forward<Pruned>(list);
    Result<codecs::StaticInstanceResource> decoded = codecs::decode_static_instance_resource(table_bytes);
    if (!decoded.has_value()) return forward<Pruned>(decoded);
    codecs::StaticInstanceResource& table = decoded.value();

    const u64 model_type = static_cast<u64>(rad_hash(kModelType));
    std::unordered_set<u64> kept;
    for (const auto& [type, name] : list.value().entries) {
        if (type == model_type) kept.insert(name);
    }
    for (const model::Actor& a : doc.actors) {
        if (const std::optional<u64> m = model_of(a.components)) kept.insert(*m);
    }
    bool pruned = false;
    for (std::size_t i = table.assets.size(); i-- > 0;) {
        const codecs::StaticInstanceAsset gone = table.assets[i];
        if (kept.contains(gone.model)) continue;
        if (u64{gone.first_shaderset} + gone.shaderset_row_count > table.shadersets.size()) {
            return refuse<Pruned>("CB.SI.RUN", "An unplaced model's shaderset rows run past the level's static-instance table.", gone.model, foundation::IdKind::Model);
        }
        pruned = true;
        const auto run = table.shadersets.begin() + gone.first_shaderset;
        table.shadersets.erase(run, run + gone.shaderset_row_count);
        for (codecs::StaticInstanceAsset& a : table.assets) {
            if (a.first_shaderset > gone.first_shaderset) a.first_shaderset -= gone.shaderset_row_count;
        }
        table.assets.erase(table.assets.begin() + static_cast<std::ptrdiff_t>(i));
    }
    if (!pruned) return Result<Pruned>(Pruned{});

    Result<std::vector<u8>> bytes = codecs::encode_static_instance_resource(table);
    if (!bytes.has_value()) return forward<Pruned>(bytes);
    Pruned out(doc);
    const auto at = static_cast<std::size_t>(static_instance_resource(doc) - doc.resources.data());
    out->resources[at].body = codecs::static_instance_model_to_body(std::move(bytes.value()));
    return Result<Pruned>(std::move(out));
}

// ECHO_BAKE_MUTANT=si-listed keeps an absent static-instance table on the load list, for the must-fail.
bool si_listed_mutant() {
    static const bool planted = [] {
        char* value = nullptr;
        std::size_t length = 0;
        if (_dupenv_s(&value, &length, "ECHO_BAKE_MUTANT") != 0 || !value) return false;
        const bool named = std::string_view(value) == "si-listed";
        std::free(value);
        return named;
    }();
    return planted;
}

// The meshes, materials and textures of the Document that something other than a placed model or a material names: a
// component value (a script's), an effect, a screen, another model on Quest.
std::unordered_set<u64> named_in_document(const model::Document& doc) {
    std::unordered_set<u64>                candidates;
    std::vector<bool>                      low_bits(1u << 16);
    for (const model::Resource& r : doc.resources) {
        if (r.kind != model::ResourceKind::Mesh && r.kind != model::ResourceKind::Material && r.kind != model::ResourceKind::Texture) continue;
        const u64 name = static_cast<u64>(r.name);
        candidates.insert(name);
        low_bits[name & 0xFFFF] = true;
    }
    std::unordered_set<u64> named;
    const auto value = [&](u64 v) {
        if (low_bits[v & 0xFFFF] && candidates.contains(v)) named.insert(v);
    };
    const auto bytes = [&](std::span<const u8> data) {
        for (std::size_t at = 0; at + sizeof(u64) <= data.size(); ++at) {
            u64 v;
            std::memcpy(&v, data.data() + at, sizeof v);
            value(v);
        }
    };
    for (const model::Actor& actor : doc.actors) {
        for (const model::ComponentInstance& comp : actor.components) {
            for (const auto& [field, held] : comp.fields) {
                if (const auto* v = std::get_if<u64>(&held.v)) value(*v);
                else if (const auto* s = std::get_if<Symbol64>(&held.v)) value(static_cast<u64>(*s));
                else if (const auto* b = std::get_if<std::vector<u8>>(&held.v)) bytes(*b);
            }
        }
    }
    const model::Resource* table = static_instance_resource(doc);   // it still lists the models of deleted objects
    for (const model::Resource& r : doc.resources) {
        if (const auto* opaque = std::get_if<model::OpaqueBody>(&r.body); opaque != nullptr && &r != table) {
            for (const model::OpaqueRawField& f : opaque->fields) bytes(f.bytes);
        } else if (const auto* canvas = std::get_if<model::UICanvasBody>(&r.body)) {
            bytes(canvas->raw);
        } else if (const auto* particle = std::get_if<model::ParticleBody>(&r.body)) {
            bytes(particle->raw);
        } else if (const auto* effect = std::get_if<model::ParticleEffectEditBody>(&r.body)) {
            for (const auto& [row, texture] : effect->textures) value(static_cast<u64>(texture));
        } else if (const auto* edit = std::get_if<model::ModelEditBody>(&r.body)) {
            for (const auto& [from, to] : edit->materials) value(static_cast<u64>(to));
        }
    }
    for (const model::QuestActorOverride& o : doc.quest_overrides.actors) value(o.asset);
    return named;
}

// Positions in doc.resources, not ids: a copy can share its original's id, and pruning by id takes both.
// `named` stays whatever draws it.
std::vector<std::size_t> unplaced_import_positions(const model::Document& doc, const std::unordered_set<u64>& named = {}) {
    // A movable import is drawn by a CInstanceModelCR row, not a static-instance one (L20: pruning its
    // model shipped a row naming a model the map lacked, and the game crashed loading it).
    const CsNameHash dynamic_system = codecs::system_of_type("CInstanceModelCRWin10");
    const std::optional<FieldId> dynamic_asset = codecs::record_field_id(dynamic_system, "asset");
    std::unordered_set<u64> drawn = named;
    for (const model::Actor& a : doc.actors) {
        if (const std::optional<u64> m = model_of(a.components)) drawn.insert(*m);
        if (!dynamic_asset) continue;
        for (const model::ComponentInstance& comp : a.components) {
            if (comp.system != dynamic_system) continue;
            if (const Symbol64* asset = field_value<Symbol64>(comp, *dynamic_asset)) drawn.insert(static_cast<u64>(*asset));
        }
    }
    // A drawn model draws its detail levels too; no object names those.
    std::unordered_set<u32> drawn_levels;
    for (const model::Resource& r : doc.resources) {
        const auto* mesh = std::get_if<model::MeshBody>(&r.body);
        if (mesh == nullptr || !drawn.contains(static_cast<u64>(r.name))) continue;
        for (const model::MeshLodBand& level : mesh->lod_tiers) drawn_levels.insert(static_cast<u32>(level.mesh));
    }
    const auto unplaced_mesh = [&](const model::Resource& r) {
        return r.kind == model::ResourceKind::Mesh && !drawn.contains(static_cast<u64>(r.name)) && !drawn_levels.contains(static_cast<u32>(r.id));
    };
    if (std::none_of(doc.resources.begin(), doc.resources.end(), unplaced_mesh)) return {};

    // An unplaced mesh takes along the materials only it drew with, and those take the textures
    // only they bound. Materials and textures nothing unplaced used are left alone.
    std::unordered_set<u32> gone_materials, kept_materials, gone_textures, kept_textures;
    for (const model::Resource& r : doc.resources) {
        if (r.kind == model::ResourceKind::Material && named.contains(static_cast<u64>(r.name))) kept_materials.insert(static_cast<u32>(r.id));
        if (r.kind == model::ResourceKind::Texture && named.contains(static_cast<u64>(r.name))) kept_textures.insert(static_cast<u32>(r.id));
        if (const auto* edit = std::get_if<model::MaterialEditBody>(&r.body)) {
            for (const model::TextureBinding& b : edit->textures) kept_textures.insert(static_cast<u32>(b.texture));
        }
        const auto* mesh = std::get_if<model::MeshBody>(&r.body);
        if (r.kind != model::ResourceKind::Mesh || mesh == nullptr) continue;
        auto& into = unplaced_mesh(r) ? gone_materials : kept_materials;
        for (const model::MeshSubmesh& sm : mesh->submeshes) into.insert(static_cast<u32>(sm.material));
    }
    for (u32 id : kept_materials) gone_materials.erase(id);
    const auto unused_material = [&gone_materials](const model::Resource& r) {
        return r.kind == model::ResourceKind::Material && gone_materials.contains(static_cast<u32>(r.id));
    };
    for (const model::Resource& r : doc.resources) {
        const auto* material = std::get_if<model::MaterialBody>(&r.body);
        if (r.kind != model::ResourceKind::Material || material == nullptr) continue;
        auto& into = unused_material(r) ? gone_textures : kept_textures;
        for (const model::TextureBinding& b : material->bindings) into.insert(static_cast<u32>(b.texture));
    }
    for (u32 id : kept_textures) gone_textures.erase(id);
    std::vector<std::size_t> unused;
    for (std::size_t i = 0; i < doc.resources.size(); ++i) {
        const model::Resource& r = doc.resources[i];
        if (unplaced_mesh(r) || unused_material(r)
            || (r.kind == model::ResourceKind::Texture && gone_textures.contains(static_cast<u32>(r.id)))) {
            unused.push_back(i);
        }
    }
    return unused;
}

// The game wants one shaderset row for every draw of a model, and a detail level's draws are the model's own. A level's
// draw takes the row of the near draw it looks like. Placing a model writes its near draws only, and an edit of the near
// mesh switches its levels off, so the rows are counted here, on the way out.
Status give_detail_levels_rows(model::Document& doc) {
    std::unordered_map<u32, const model::MeshBody*> mesh_by_id;
    std::unordered_set<u64>                         placed;
    for (const model::Resource& r : doc.resources) {
        if (const auto* mesh = std::get_if<model::MeshBody>(&r.body)) mesh_by_id.emplace(static_cast<u32>(r.id), mesh);
    }
    for (const model::Actor& a : doc.actors) {
        if (const std::optional<u64> m = model_of(a.components)) placed.insert(*m);
    }
    const auto mesh_of = [&](ResourceId id) -> const model::MeshBody* {
        const auto found = mesh_by_id.find(static_cast<u32>(id));
        return found != mesh_by_id.end() ? found->second : nullptr;
    };
    std::vector<std::pair<u64, std::vector<u32>>> models;   // the near draw each draw takes its row from
    for (const model::Resource& r : doc.resources) {
        const auto* near = std::get_if<model::MeshBody>(&r.body);
        if (near == nullptr || near->lod_tiers.empty() || !placed.contains(static_cast<u64>(r.name))) continue;
        models.emplace_back(static_cast<u64>(r.name), codecs::draw_row_sources(*near, mesh_of));
    }
    for (const auto& [model, source] : models) {
        Result<codecs::StaticInstanceResource> table = decode_document_table(doc);
        if (!table.has_value()) return Status(std::vector<Diagnostic>(table.diagnostics().begin(), table.diagnostics().end()));
        const auto asset = std::ranges::find(table.value().assets, model, &codecs::StaticInstanceAsset::model);
        if (asset == table.value().assets.end() || asset->shaderset_row_count == 0
            || u64{asset->first_shaderset} + asset->shaderset_row_count > table.value().shadersets.size()) continue;
        std::vector<ShadersetRow> rows;
        for (const u32 like : source) {
            const codecs::KeyValue64& row = table.value().shadersets[asset->first_shaderset + std::min(like, asset->shaderset_row_count - 1)];
            rows.push_back({row.key, row.value});
        }
        Result<std::optional<model::BodyPatch>> patch = set_model_shaderset_run(doc, model, rows);
        if (!patch.has_value()) return Status(std::vector<Diagnostic>(patch.diagnostics().begin(), patch.diagnostics().end()));
        if (patch.value()) doc.resources[static_cast<std::size_t>(static_instance_resource(doc) - doc.resources.data())].body = std::move(patch.value()->after);
    }
    return Status{};
}

}  // namespace

std::vector<ResourceId> unplaced_import_resources(const model::Document& doc, std::span<const u64> named_elsewhere) {
    std::unordered_set<u64> named = named_in_document(doc);
    named.insert(named_elsewhere.begin(), named_elsewhere.end());
    std::vector<ResourceId> unused;
    for (std::size_t at : unplaced_import_positions(doc, named)) unused.push_back(doc.resources[at].id);
    return unused;
}

Result<std::vector<model::BodyPatch>> resize_model_lightmap_rows(const model::Document& doc, u64 mesh, u32 vertices) {
    using Patches = std::vector<model::BodyPatch>;
    const model::Resource* resource = static_instance_resource(doc);
    const auto* body = resource ? std::get_if<model::OpaqueBody>(&resource->body) : nullptr;
    if (body == nullptr) return Result<Patches>(Patches{});
    Result<codecs::StaticInstanceResource> decoded = decode_document_table(doc);
    if (!decoded.has_value()) return forward<Patches>(decoded);
    codecs::StaticInstanceResource& table = decoded.value();
    const model::Resource* pool_resource = lightmap_uv_resource(doc);
    const auto* pool_body = pool_resource ? std::get_if<model::OpaqueBody>(&pool_resource->body) : nullptr;
    std::optional<std::vector<u8>> pool;
    bool changed = false;
    for (const model::Actor& a : doc.actors) {
        if (model_of(a.components) != mesh) continue;
        const u64 key = codecs::lightmap_mesh_key(static_cast<u64>(a.nodeid), 0);
        const codecs::StaticInstanceMesh* span = codecs::find_lightmap_mesh(table, key);
        if (span == nullptr || span->lightmap_vertex_count == vertices) continue;
        if (vertices <= span->lightmap_vertex_count) {
            codecs::put_lightmap_mesh(table, {key, span->first_lightmap_vertex, vertices});
            changed = true;
            continue;
        }
        if (!pool) {
            if (pool_body == nullptr) return refuse<Patches>("CB.SI.NO_POOL", "The level has no lightmap UV pool to grow.", mesh, foundation::IdKind::Mesh);
            Result<std::vector<u8>> read = codecs::lightmap_uv_model_from_body(*pool_body);
            if (!read.has_value()) return forward<Patches>(read);
            pool = std::move(read.value());
        }
        if (u64{span->first_lightmap_vertex} + span->lightmap_vertex_count > pool->size() / codecs::kLightmapUvBytes) {
            return refuse<Patches>("CB.SI.LIGHTUV_SPAN", "A lightmap row addresses UVs past the end of the level's pool.", mesh, foundation::IdKind::Mesh);
        }
        const std::array<u8, codecs::kLightmapUvBytes> uv = uv_inside_chart(*pool, *span);
        const u32 first = static_cast<u32>(pool->size() / codecs::kLightmapUvBytes);
        for (u32 v = 0; v < vertices; ++v) pool->insert(pool->end(), uv.begin(), uv.end());
        codecs::put_lightmap_mesh(table, {key, first, vertices});
        table.lightmap_uv_bytes = pool->size();
        changed = true;
    }
    if (!changed) return Result<Patches>(Patches{});
    Result<std::vector<u8>> bytes = codecs::encode_static_instance_resource(table);
    if (!bytes.has_value()) return forward<Patches>(bytes);
    Patches patches;
    patches.push_back({resource->kind, resource->name, *body, codecs::static_instance_model_to_body(std::move(bytes.value()))});
    if (pool) {
        patches.push_back({pool_resource->kind, pool_resource->name, *pool_body, codecs::lightmap_uv_body_with_pool(*pool_body, std::move(*pool))});
    }
    return Result<Patches>(std::move(patches));
}

Result<std::optional<model::Document>> without_unplaced_models(const model::Document& doc,
                                                              std::span<const model::CarriedBlob> blobs) {
    using Pruned = std::optional<model::Document>;
    Result<Pruned> table = without_unplaced_table_rows(doc, blobs);
    if (!table.has_value()) return table;
    Pruned out = std::move(table.value());
    if (std::ranges::any_of(doc.resources, [](const model::Resource& r) {
            const auto* mesh = std::get_if<model::MeshBody>(&r.body);
            return mesh != nullptr && !mesh->lod_tiers.empty();
        })) {
        if (!out) out.emplace(doc);
        if (Status rows = give_detail_levels_rows(*out); !rows.ok()) return Result<Pruned>(std::vector<Diagnostic>(rows.diagnostics().begin(), rows.diagnostics().end()));
    }
    // An undone import leaves its resources in the Document, and the export must not ship them.
    // Mutant ship-unplaced (unbaked_import_unplaced) ships them, as the mesh stage's own does.
    const std::vector<std::size_t> unused = perf::mutant("ship-unplaced") ? std::vector<std::size_t>{} : unplaced_import_positions(doc);
    if (unused.empty() && model::orphaned_copies(doc.resources).empty()) return Result<Pruned>(std::move(out));
    // The table prune above only rewrites a body, so doc's positions still index out's resources.
    if (!out) out.emplace(doc);
    std::vector<bool> gone(out->resources.size(), false);
    for (std::size_t at : unused) gone[at] = true;
    std::vector<model::Resource> kept;
    kept.reserve(out->resources.size() - unused.size());
    std::vector<Diagnostic> notes;
    for (std::size_t i = 0; i < out->resources.size(); ++i) {
        model::Resource& r = out->resources[i];
        if (!gone[i]) {
            kept.push_back(std::move(r));
            continue;
        }
        if (r.kind != model::ResourceKind::Mesh) continue;
        const std::string mesh = std::to_string(static_cast<u64>(r.name));
        notes.push_back({Severity::Info, "ASM.MESH.UNPLACED",
                         "The imported model (mesh " + mesh + ") is not placed anywhere in the level, so the export left it "
                         "out. It stays in the project; place it to ship it.",
                         mesh, {}});
    }
    out->resources = std::move(kept);
    model::adopt_orphaned_copies(out->resources);   // a copy ships without the unplaced model it was made from
    Result<Pruned> pruned(std::move(out));
    for (Diagnostic& d : notes) pruned.add(std::move(d));
    return pruned;
}

void add_load_list_entry(std::vector<std::pair<u64, u64>>& entries, std::pair<u64, u64> entry) {
    const u64  type = entry.first;
    const auto last_of_type = std::find_if(entries.rbegin(), entries.rend(), [&](const auto& x) { return x.first == type; });
    const auto at = last_of_type != entries.rend()
                        ? last_of_type.base()
                        : std::find_if(entries.begin(), entries.end(), [&](const auto& x) { return signed_less(type, x.first); });
    entries.insert(at, entry);
}

Result<LoadList> decode_load_list(std::span<const u8> bytes) {
    Reader r{bytes};
    LoadList list;
    const u32 dependencies = r.get<u32>();
    if (!r.ok || u64{dependencies} * 8 > bytes.size() - r.at) {
        return refuse<LoadList>("CB.ARCHIVE.SHAPE", "the load list's dependency count runs past its file");
    }
    list.dependencies.resize(dependencies);
    for (u64& archive : list.dependencies) archive = r.get<u64>();
    const u32 count = r.get<u32>();
    if (!r.ok || u64{count} * 16 > bytes.size() - r.at) return refuse<LoadList>("CB.ARCHIVE.SHAPE", "the load list's entry count runs past its file");
    list.entries.resize(count);
    for (auto& [type, name] : list.entries) {
        type = r.get<u64>();
        name = r.get<u64>();
    }
    const u32 stamps = r.get<u32>();
    if (!r.ok || u64{stamps} * 16 > bytes.size() - r.at) return refuse<LoadList>("CB.ARCHIVE.SHAPE", "the load list's stamp count runs past its file");
    list.stamps.resize(stamps);
    for (ArchiveStamp& s : list.stamps) {
        s.type = r.get<u64>();
        s.stamp = r.get<u32>();
        s.flag = r.get<u32>();
    }
    list.trailer = r.get<u32>();
    if (!r.ok || r.at != bytes.size()) return refuse<LoadList>("CB.ARCHIVE.SHAPE", "the load list does not end right after its closing word");
    // No order is required: the game ships lists with entries appended after the sorted run
    // (0x576ED3F8428EBC48, 0xDB696852ED977BC0) and loads them, so the order read is the order kept.
    return Result<LoadList>(std::move(list));
}

std::vector<u8> encode_load_list(const LoadList& list) {
    std::vector<u8> out;
    out.reserve(4 + list.dependencies.size() * 8 + 4 + list.entries.size() * 16 + 4 + list.stamps.size() * 16 + 4);
    put(out, static_cast<u32>(list.dependencies.size()));
    for (u64 archive : list.dependencies) put(out, archive);
    put(out, static_cast<u32>(list.entries.size()));
    for (const auto& [type, name] : list.entries) {
        put(out, type);
        put(out, name);
    }
    put(out, static_cast<u32>(list.stamps.size()));
    for (const ArchiveStamp& s : list.stamps) {
        put(out, s.type);
        put(out, s.stamp);
        put(out, s.flag);
    }
    put(out, list.trailer);
    return out;
}

namespace {

// Every Resource body, classified: does it name stock resources by key? A new body fails the
// static_assert below until it is classified here and, if it names stock, given a root channel.
constexpr bool names_stock(std::type_identity<model::MeshBody>) { return false; }
constexpr bool names_stock(std::type_identity<model::MaterialBody>) { return true; }   // stock_textures
constexpr bool names_stock(std::type_identity<model::TextureBody>) { return false; }
constexpr bool names_stock(std::type_identity<model::ShaderSetBody>) { return false; }
constexpr bool names_stock(std::type_identity<model::SoundBankBody>) { return false; }
constexpr bool names_stock(std::type_identity<model::SoundEventBody>) { return false; }
constexpr bool names_stock(std::type_identity<model::FontBody>) { return false; }
constexpr bool names_stock(std::type_identity<model::LanguageTableBody>) { return false; }
constexpr bool names_stock(std::type_identity<std::shared_ptr<model::ScriptGraphBody>>) { return false; }
constexpr bool names_stock(std::type_identity<model::UICanvasBody>) { return false; }
constexpr bool names_stock(std::type_identity<model::ParticleBody>) { return false; }
constexpr bool names_stock(std::type_identity<model::SkeletonBody>) { return false; }
constexpr bool names_stock(std::type_identity<model::AnimSetBody>) { return false; }
constexpr bool names_stock(std::type_identity<model::ProbeSetBody>) { return false; }
constexpr bool names_stock(std::type_identity<model::LightingIntentBody>) { return false; }
constexpr bool names_stock(std::type_identity<model::CollisionIntentBody>) { return false; }
constexpr bool names_stock(std::type_identity<model::NavIntentBody>) { return false; }
constexpr bool names_stock(std::type_identity<model::PostProcessBody>) { return false; }
constexpr bool names_stock(std::type_identity<model::OpaqueBody>) { return false; }   // CR rows reach the list as actor fields and seeds
constexpr bool names_stock(std::type_identity<model::MaterialEditBody>) { return true; }   // base, stock_textures
constexpr bool names_stock(std::type_identity<model::ModelEditBody>) { return true; }      // base, materials
constexpr bool names_stock(std::type_identity<model::ParticleEffectEditBody>) { return true; }   // base, graphs, textures

template <std::size_t... I>
constexpr std::size_t stock_naming_bodies(std::index_sequence<I...>) {
    return (std::size_t{names_stock(std::type_identity<std::variant_alternative_t<I, model::ModelFragment>>{})} + ...);
}
static_assert(stock_naming_bodies(std::make_index_sequence<std::variant_size_v<model::ModelFragment>>{}) == 4,
              "a Resource body that names stock resources needs a root channel in document_resource_roots");

}  // namespace

Result<std::vector<ResourceRoot>> document_resource_roots(const model::Document& doc, std::span<const u64> opened_values) {
    using Out = std::vector<ResourceRoot>;
    const u64 model_type = static_cast<u64>(rad_hash(kModelType));
    const u64 shaderset_type = static_cast<u64>(rad_hash(kShaderSetType));
    const u64 material_type = static_cast<u64>(rad_hash(kMaterialType));
    const u64 texture_type = static_cast<u64>(rad_hash(kTextureType));
    Out roots;

    codecs::StaticInstanceResource placed;
    std::vector<u8>                table_bytes;
    if (document_static_instances(doc, table_bytes)) {
        Result<codecs::StaticInstanceResource> table = codecs::decode_static_instance_resource(table_bytes);
        if (!table.has_value()) return forward<Out>(table);
        placed = std::move(table.value());
    }
    std::unordered_set<u64> placed_models;
    for (const model::Actor& a : doc.actors) {
        if (const std::optional<u64> m = model_of(a.components)) placed_models.insert(*m);
    }
    // A mesh the Document holds, or a placed ModelEdit, ships under its own key: it has no donor.
    std::unordered_set<u64>                  document_meshes;
    std::unordered_set<u64>                  document_materials;
    std::vector<const model::ModelEditBody*> placed_edits;
    for (const model::Resource& r : doc.resources) {
        const u64 name = static_cast<u64>(r.name);
        if (r.kind == model::ResourceKind::Mesh) document_meshes.insert(name);
        if (r.kind == model::ResourceKind::Material || r.kind == model::ResourceKind::MaterialEdit) document_materials.insert(name);
        const auto* edit = std::get_if<model::ModelEditBody>(&r.body);
        if (r.kind == model::ResourceKind::ModelEdit && edit != nullptr && placed_models.contains(name)) {
            document_meshes.insert(name);
            placed_edits.push_back(edit);
        }
    }
    std::unordered_set<Entry, EntryHash> seen;
    const auto once = [&](u64 type, u64 name, RootChannel channel) {
        if (seen.insert({static_cast<u64>(channel) << 56 ^ type, name}).second) roots.push_back({type, name, channel});
    };

    for (const codecs::StaticInstanceAsset& a : placed.assets) {
        if (!document_meshes.contains(a.model)) roots.push_back({model_type, a.model, RootChannel::StaticModel});
    }
    for (const model::ModelEditBody* edit : placed_edits) once(model_type, static_cast<u64>(edit->base), RootChannel::ModelEditBase);
    // The shadersets are named only by the static-instance table, never by a model-side file, so a walk
    // from the model alone cannot reach them.
    for (const codecs::StaticInstanceAsset& a : placed.assets) {
        if (u64{a.first_shaderset} + a.shaderset_row_count > placed.shadersets.size()) {
            return refuse<Out>("CB.LOADLIST.SI_RUN", "A placed model's shaderset rows run past the level's static-instance table.", a.model, foundation::IdKind::Model);
        }
        for (u32 i = 0; i < a.shaderset_row_count; ++i) once(shaderset_type, placed.shadersets[a.first_shaderset + i].key, RootChannel::Shaderset);
    }
    // Every 64-bit value an actor's rows hold that no opened level held: a candidate asset (an instance
    // model, a script). r14_glb_global_root's reward-item rows name 3837 files no list it loads holds.
    std::unordered_set<u64> candidates;
    const auto candidate = [&](u64 v, RootChannel channel) {
        if (v == 0 || v == ~0ull || std::binary_search(opened_values.begin(), opened_values.end(), v) || !candidates.insert(v).second) return;
        roots.push_back({0, v, channel});
    };
    for (const model::Actor& a : doc.actors) {
        for (const model::ComponentInstance& comp : a.components) {
            for (const auto& field : comp.fields) candidate(row_value(field.second), RootChannel::FieldValue);
        }
    }
    // Values outside actor component fields that name assets (load_list_seeds.hpp).
    for (const u64 v : load_list_seed_values(doc)) candidate(v, RootChannel::Seed);
    // A stock map a material binds by key (a conversion's carried maps, an edit's swapped slot).
    for (const model::Resource& r : doc.resources) {
        std::span<const std::pair<Symbol64, Symbol64>> stock;
        if (const auto* body = std::get_if<model::MaterialBody>(&r.body)) stock = body->stock_textures;
        else if (const auto* edit = std::get_if<model::MaterialEditBody>(&r.body)) stock = edit->stock_textures;
        for (const auto& [input, texture] : stock) roots.push_back({texture_type, static_cast<u64>(texture), RootChannel::StockTexture});
    }
    // XLEVEL G1: a ModelEdit slot remapped to a stock material, from this level or another.
    for (const model::ModelEditBody* edit : placed_edits) {
        for (const auto& [slot, material] : edit->materials) {
            if (!document_materials.contains(static_cast<u64>(material))) once(material_type, static_cast<u64>(material), RootChannel::ModelEditMaterial);
        }
    }
    // PARTICLES Â§3.7: a placed effect fork ships its own bytes, lowered over its stock base; the base, its GPU half and
    // the swapped graphs and stock textures load only if some list names them.
    {
        std::unordered_set<u64> particle_values;
        for (const model::Actor& a : doc.actors) {
            for (const model::ComponentInstance& comp : a.components) {
                if (!model::particle::is_particle(comp)) continue;
                for (const auto& field : comp.fields) particle_values.insert(row_value(field.second));
            }
        }
        const u64 effect_type = static_cast<u64>(rad_hash(codecs::kEffectType));
        const u64 graph_type = static_cast<u64>(rad_hash(codecs::kEffectGraphType));
        for (const model::Resource& r : doc.resources) {
            const auto* fork = std::get_if<model::ParticleEffectEditBody>(&r.body);
            if (fork == nullptr || r.kind != model::ResourceKind::ParticleEffectEdit || !particle_values.contains(static_cast<u64>(r.name))) continue;
            once(effect_type, static_cast<u64>(fork->base), RootChannel::ParticleEffectEditBase);
            once(codecs::kEffectGpuType, static_cast<u64>(fork->base), RootChannel::ParticleEffectEditBase);
            for (const auto& [row, graph] : fork->graphs) once(graph_type, static_cast<u64>(graph), RootChannel::ParticleEffectEditBase);
            for (const auto& [row, texture] : fork->textures) {
                if (!std::ranges::any_of(doc.resources, [&](const model::Resource& t) { return t.kind == model::ResourceKind::Texture && t.name == static_cast<ResourceNameHash>(static_cast<u64>(texture)); })) {
                    once(0, static_cast<u64>(texture), RootChannel::ParticleEffectEditBase);
                }
            }
        }
    }
    // XLEVEL G3: a material edit lowers over its stock base, which loads only if some list names it.
    for (const model::Resource& r : doc.resources) {
        if (const auto* edit = std::get_if<model::MaterialEditBody>(&r.body)) once(material_type, static_cast<u64>(edit->base), RootChannel::MaterialEditBase);
    }
    // XLEVEL G2: a backdrop piece's swapped material and the shaderset its scene row names.
    for (const model::BackdropMaterial& swap : doc.backdrop_materials) {
        if (!document_materials.contains(swap.material)) once(material_type, swap.material, RootChannel::BackdropMaterial);
        once(shaderset_type, swap.shaderset, RootChannel::BackdropMaterial);
    }
    // XLEVEL X4: a grafted backdrop's scene rows, which name the donor level's materials and shadersets. They share
    // G2's BackdropMaterial channel (both are backdrop scene rows); `once` keeps a key both name to one root.
    for (const model::BackdropSourceRow& row : doc.backdrop_source.rows) {
        if (!document_materials.contains(row.material)) once(material_type, row.material, RootChannel::BackdropMaterial);
        once(shaderset_type, row.shaderset, RootChannel::BackdropMaterial);
    }
    return Result<Out>(std::move(roots));
}

Result<LoadListReport> extend_load_list(std::vector<model::CarriedBlob>& blobs, std::unique_ptr<model::CarriedFile>& storage,
                                        const model::Document& doc, const fs::path& corpus, std::string_view level_name,
                                        std::string_view parent_name, std::span<const u64> opened_values,
                                        std::span<const std::pair<u64, u64>> shipped, std::span<const std::pair<u64, u64>> withdrawn) {
    const auto archive_type = static_cast<ResourceTypeHash>(static_cast<u64>(rad_hash(kArchiveType)));
    if (std::none_of(blobs.begin(), blobs.end(), [&](const model::CarriedBlob& b) { return b.file->type == archive_type; })) {
        if (!shipped.empty()) {
            return refuse<LoadListReport>("CB.LOADLIST.NONE", "This level has no load list, so the files the map ships beside it would never load.");
        }
        return Result<LoadListReport>(LoadListReport{});
    }
    Result<std::shared_ptr<const CorpusResources>> index = CorpusResources::shared(corpus);
    if (!index.has_value()) return forward<LoadListReport>(index);
    return extend_load_list(blobs, storage, doc, *index.value(), level_name, parent_name, opened_values, shipped, withdrawn);
}

Result<LoadListReport> extend_load_list(std::vector<model::CarriedBlob>& blobs, std::unique_ptr<model::CarriedFile>& storage,
                                        const model::Document& doc, const CorpusResources& corpus, std::string_view level_name,
                                        std::string_view parent_name, std::span<const u64> opened_values,
                                        std::span<const std::pair<u64, u64>> shipped, std::span<const std::pair<u64, u64>> withdrawn) {
    LoadListReport report;
    const auto archive_type = static_cast<ResourceTypeHash>(static_cast<u64>(rad_hash(kArchiveType)));
    const auto blob = std::find_if(blobs.begin(), blobs.end(), [&](const model::CarriedBlob& b) { return b.file->type == archive_type; });
    if (blob == blobs.end()) {
        if (!shipped.empty()) {
            return refuse<LoadListReport>("CB.LOADLIST.NONE", "This level has no load list, so the files the map ships beside it would never load.");
        }
        return Result<LoadListReport>(std::move(report));
    }
    Result<LoadList> list = decode_load_list(blob->bytes);
    if (!list.has_value()) return forward<LoadListReport>(list);
    Result<LoadedSet> loaded = LoadedSet::of(corpus, list.value());
    if (!loaded.has_value()) return forward<LoadListReport>(loaded);
    const LoadedSet& level_loads = loaded.value();
    const auto is_listed = [&](const Entry& e) { return level_loads.listed(e); };
    // A file a dependency archive lists is already loaded, so it is never an addition.
    const auto is_loaded = [&](const Entry& e) { return level_loads.contains(e); };

    const u64 model_type = static_cast<u64>(rad_hash(kModelType));
    std::vector<Entry>& entries = list.value().entries;
    // A mesh the Document holds has no donor: the mesh stage writes it under the resource's own
    // name. Only its header is listed. No stock list names or stamps the gpu sidecar's type
    // (CGInstancedModelResourceWin10gpu), so the engine loads it with its header.
    EntrySet added;
    const u64 texture_streaming_type = static_cast<u64>(rad_hash(kTextureStreamingType));
    for (const model::Resource& r : doc.resources) {
        if (r.kind != model::ResourceKind::Mesh) continue;
        const u64 name = static_cast<u64>(r.name);
        // The mesh stage writes the model's texture-streaming list under the same name, and
        // CGInstancedModel::Load requests it unconditionally.
        if (!is_loaded({texture_streaming_type, name})) added.insert({texture_streaming_type, name});
        if (is_loaded({model_type, name})) continue;
        added.insert({model_type, name});
        report.document_meshes.push_back(name);
    }
    // A ModelEdit a prop places ships the same way (the mesh stage writes the model and the root's streaming
    // list under its key). Its root's closure comes from its donor when the level does not load the root.
    std::unordered_set<u64> placed_models;
    for (const model::Actor& a : doc.actors) {
        if (const std::optional<u64> m = model_of(a.components)) placed_models.insert(*m);
    }
    for (const model::Resource& r : doc.resources) {
        const u64 name = static_cast<u64>(r.name);
        if (r.kind != model::ResourceKind::ModelEdit || !std::holds_alternative<model::ModelEditBody>(r.body) || !placed_models.contains(name)) continue;
        if (!is_loaded({texture_streaming_type, name})) added.insert({texture_streaming_type, name});
        if (!is_loaded({model_type, name})) {
            added.insert({model_type, name});
            report.derived_models.push_back(name);
        }
    }
    // Materials and textures the Document authors are listed the same way: the header entry under
    // the resource's own name, the gpu sidecar loading with it. A material edit's copy is listed too; an edit
    // under the stock key loads wherever the stock material does, and the loader swaps in the map's bytes.
    const u64 material_type = static_cast<u64>(rad_hash(kMaterialType));
    const u64 texture_type = static_cast<u64>(rad_hash(kTextureType));
    for (const model::Resource& r : doc.resources) {
        const bool material = r.kind == model::ResourceKind::Material || r.kind == model::ResourceKind::MaterialEdit;
        const u64 type = material ? material_type : r.kind == model::ResourceKind::Texture ? texture_type : 0;
        if (type == 0 || is_loaded({type, static_cast<u64>(r.name)})) continue;
        if (r.kind == model::ResourceKind::MaterialEdit && corpus.find(type, static_cast<u64>(r.name)) != nullptr) continue;
        added.insert({type, static_cast<u64>(r.name)});
        report.document_materials.push_back(static_cast<u64>(r.name));
    }
    const u64 parent = parent_name.empty() ? 0 : static_cast<u64>(rad_hash(parent_name));
    Result<std::vector<PlannedRoot>> planned = plan_document_roots(corpus, level_loads, parent, doc, opened_values);
    if (!planned.has_value()) return forward<LoadListReport>(planned);
    bool closures = false;
    for (const PlannedRoot& p : planned.value()) {
        switch (p.root.channel) {
            case RootChannel::StaticModel: report.new_models.push_back(p.root.name); break;
            case RootChannel::Shaderset: report.new_shadersets.push_back(p.root.name); break;
            case RootChannel::FieldValue:
            case RootChannel::Seed: report.new_assets.push_back(p.root.name); break;
            case RootChannel::StockTexture:
                if (added.insert({p.root.type, p.root.name}).second) report.stock_textures.push_back(p.root.name);
                break;
            default: break;
        }
        closures = closures || p.root.channel != RootChannel::StockTexture;
    }
    // A CR table the Document declares is one of the level's own files, listed under its name. A
    // table placed from another level (a physics object's NetGhostLOD) is new to the list; one the
    // Document no longer declares (an undone add) leaves it. An emptied table stays declared and listed,
    // except the static-instance one: the assembler leaves it out of the package, and the game refuses a
    // level whose list names a file it lacks (FIXREL4). Stock zero-static levels never list it.
    const u64 self = static_cast<u64>(rad_hash(level_name));
    const CsNameHash static_instance = codecs::system_of_type("CStaticInstanceModelCRWin10");
    const bool any_static_instance = std::any_of(doc.actors.begin(), doc.actors.end(), [&](const model::Actor& a) {
        return std::any_of(a.components.begin(), a.components.end(),
                           [&](const model::ComponentInstance& c) { return c.system == static_instance; });
    });
    std::vector<Entry> dropped;
    std::vector<std::pair<u64, std::string_view>> tables;   // (type, type name)
    for (const codecs::CrEmitter& emitter : codecs::cr_emitters()) tables.emplace_back(static_cast<u64>(emitter.type), emitter.type_name);
    const codecs::ResourceEmitter& occluders = codecs::occluder_mesh_cr_emitter();
    tables.emplace_back(static_cast<u64>(occluders.type), occluders.type_name);
    for (const auto& [type, type_name] : tables) {
        const auto state_name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(type_name)));
        const bool shipped_empty = type_name == "CStaticInstanceModelCRWin10" && !any_static_instance && !si_listed_mutant();
        const bool declared = !shipped_empty && std::any_of(doc.resources.begin(), doc.resources.end(), [&](const model::Resource& r) {
            return r.kind == model::ResourceKind::Opaque && r.name == state_name;
        });
        const Entry entry{type, self};
        if (!declared && is_listed(entry)) {
            dropped.push_back(entry);
            report.dropped_tables.push_back(entry.first);
        }
        if (!declared || is_listed(entry)) continue;
        added.insert(entry);
        report.new_tables.push_back(entry.first);
    }
    for (const auto& entry : shipped) {
        if (!is_listed(entry)) added.insert(entry);
    }
    for (const auto& entry : withdrawn) {
        if (is_listed(entry) && std::find(dropped.begin(), dropped.end(), entry) == dropped.end()) dropped.push_back(entry);
    }
    if (!closures && added.empty() && dropped.empty()) return Result<LoadListReport>(std::move(report));

    for (const PlannedRoot& p : planned.value()) {
        if (p.root.channel == RootChannel::StockTexture) continue;
        if (!p.donor) return refuse<LoadListReport>("CB.LOADLIST.NO_DONOR", std::string("No stock level lists a file the map needs (a ") + root_channel_name(p.root.channel) + " root), so the map could not load it.",
                                                foundation::id_name(p.root.name, foundation::IdKind::Asset) + " (" + root_channel_name(p.root.channel) + ")");
        Result<std::shared_ptr<const ClosureFiles>> closure = corpus.closure(p.root.type, p.root.name);
        if (!closure.has_value()) return forward<LoadListReport>(closure);
        const ClosureFiles& files = *closure.value();
        report.files_scanned += files.files_scanned;
        report.files_missing += files.files_missing;
        RootCost cost{p.root.type, p.root.name, p.root.channel};
        cost.files_missing = files.files_missing;
        for (const Entry& e : files.entries) {
            if (is_loaded(e) || !added.insert(e).second) continue;
            ++cost.additions;
            cost.load_bytes += corpus.file_bytes(e.first, e.second);
        }
        report.load_bytes += cost.load_bytes;
        report.per_root.push_back(cost);
        for (const ArchiveStamp& s : p.donor->list.stamps) {
            auto& stamps = list.value().stamps;
            const bool needed = std::any_of(added.begin(), added.end(), [&](const auto& e) { return e.first == s.type; });
            const bool held = std::any_of(stamps.begin(), stamps.end(), [&](const ArchiveStamp& t) { return t.type == s.type; });
            if (needed && !held) {
                stamps.insert(std::lower_bound(stamps.begin(), stamps.end(), s.type,
                                               [](const ArchiveStamp& t, u64 type) { return signed_less(t.type, type); }),
                              s);
            }
        }
    }
    // A Document mesh's types have no donor to copy a stamp from; any stock list that stamps the type will do.
    for (const auto& [type, name] : added) {
        auto& stamps = list.value().stamps;
        if (std::any_of(stamps.begin(), stamps.end(), [type](const ArchiveStamp& t) { return t.type == type; })) continue;
        const ArchiveStamp* borrowed = nullptr;
        for (const StockList& d : corpus.stock_lists()) {
            const auto it = std::find_if(d.list.stamps.begin(), d.list.stamps.end(), [type](const ArchiveStamp& s) { return s.type == type; });
            if (it != d.list.stamps.end()) {
                borrowed = &*it;
                break;
            }
        }
        if (!borrowed) return refuse<LoadListReport>("CB.LOADLIST.NO_STAMP", "No stock level carries a version stamp for a file type this map adds.", type, foundation::IdKind::Object);
        stamps.insert(std::lower_bound(stamps.begin(), stamps.end(), type,
                                       [](const ArchiveStamp& t, u64 wanted) { return signed_less(t.type, wanted); }),
                      *borrowed);
    }
    report.added.assign(added.begin(), added.end());
    for (const auto& e : dropped) {
        entries.erase(std::find(entries.begin(), entries.end(), e));
        const auto same_type = [&](const auto& x) { return x.first == e.first; };
        const bool type_listed = std::any_of(entries.begin(), entries.end(), same_type) || std::any_of(added.begin(), added.end(), same_type);
        auto& stamps = list.value().stamps;
        if (!type_listed) std::erase_if(stamps, [&](const ArchiveStamp& st) { return st.type == e.first; });
    }
    for (const auto& e : added) add_load_list_entry(entries, e);

    std::vector<u8> bytes = encode_load_list(list.value());
    const model::CarriedFile& stock = *blob->file;
    if (find_level_hash(blob->bytes, self) != stock.identity_offsets
        || (!parent_name.empty() && find_level_hash(blob->bytes, static_cast<u64>(rad_hash(parent_name))) != stock.parent_offsets)) {
        return refuse<LoadListReport>("CB.LOADLIST.IDENTITY", "The level's load list holds its own name somewhere this build does not expect, so it was not extended.");
    }
    Result<model::Sha256> digest = persist::sha256(bytes);
    if (!digest.has_value()) return forward<LoadListReport>(digest);
    storage = std::make_unique<model::CarriedFile>(stock);
    storage->size = bytes.size();
    storage->sha256 = digest.value();
    storage->identity_offsets = find_level_hash(bytes, self);
    storage->parent_offsets = parent_name.empty() ? std::vector<u32>{} : find_level_hash(bytes, static_cast<u64>(rad_hash(parent_name)));
    blob->file = storage.get();
    blob->bytes = std::move(bytes);
    return Result<LoadListReport>(std::move(report));
}

std::unordered_map<u64, u64> listed_model_skeletons(const model::CarriedSet& carried, const fs::path& corpus) {
    Result<std::shared_ptr<const CorpusResources>> index = CorpusResources::shared(corpus);
    return index.has_value() ? listed_model_skeletons(carried, *index.value()) : std::unordered_map<u64, u64>{};
}

}  // namespace echo::importers
