// The Material panel's edits (MATERIALS_SPLITTER §6.1, §6.2, §6.11): route 1 params, route 2 texture tints and
// route 4 conversion of stock materials, at Everywhere scope, each gesture one undo entry.
#include <algorithm>
#include <ui/app_jobs.hpp>
#include <ui/finding_text.hpp>
#include <ui/duplicate_asset.hpp>
#include <ui/material_api.hpp>
#include <echo/codecs/resource_refs.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/planted_text.hpp>
#include <echo/persistence/derived_marks.hpp>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <atomic>
#include <mutex>
#include <thread>
#include <future>
#include <condition_variable>
#include <unordered_set>

#include <echo/foundation/primitives.hpp>
#include <echo/codecs/material_author.hpp>
#include <echo/codecs/material_coverage.hpp>
#include <echo/codecs/material_law.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/mesh_resource.hpp>
#include <echo/codecs/meshlist_resource.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/codecs/vertex_colour_use.hpp>
#include <echo/codecs/material_convert_rows.hpp>
#include <echo/codecs/material_convert.hpp>
#include <echo/document-model/nested_access.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/importers/texture_tint.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/persistence/derived_marks.hpp>
#include <echo/document-model/duplicate_resource.hpp>
#include <echo/renderer/shaderset_link.hpp>
#include <ui/controller.hpp>
#include <ui/material_api.hpp>
#include <ui/material_library.hpp>
#include "material_refusals.hpp"
#include "material_sidecar.hpp"
#include <ui/document_providers.hpp>
#include <ui/mesh_source.hpp>
#include <ui/views.hpp>

namespace echo::ui {

namespace {
struct LevelTable;
}

struct EditorController::ModelDraws {
    struct Draw {
        u64 material{};
        u32 shaderset_index{};
        u32 index{};
        u32 vertex_buffer{};
        bool distant{};   // in a version the game shows from further away
    };
    std::vector<Draw>                                   draws;
    std::vector<std::vector<codecs::MeshVertexElement>> vertex_buffers;
    std::vector<std::pair<u64, u32>>                    own_rows;   // the model file's rows: shaderset (+0), element (+16)
    bool draws_material(u64 material) const {
        return std::any_of(draws.begin(), draws.end(), [&](const Draw& d) { return d.material == material; });
    }
    // FWR-185, the one resolver for the row of (object, material): the row the game binds for `draw` of this model
    // drawn on `path`. A static instance reads the level's table run; a movable reads its own model file's row, the
    // same on every level. Never a lookup by material.
    std::optional<codecs::ShadersetRowKey> row(importers::DrawPath path, u64 model, const Draw& draw, const LevelTable& level) const;
};

struct EditorController::MaterialSources {
    explicit MaterialSources(const std::filesystem::path& corpus)
        : models(corpus, MeshBucket::Instanced), lists(corpus, MeshBucket::MeshList), materials(corpus), textures(corpus) {}
    CorpusMeshProvider     models;
    CorpusMeshProvider     lists;
    CorpusMaterialProvider materials;
    CorpusTextureProvider  textures;
    // Per mesh list: the shader row its scene draws each material with.
    std::unordered_map<u64, std::vector<std::pair<u64, codecs::ShadersetRowKey>>> list_rows;
    std::unordered_map<u64, std::vector<u8>> model_headers;   // stock_file_reader's; every material question asks for the whole level's
};

namespace detail {
// stock_copy.cpp: appends the derived_from mark the copy (copy_kind, copy) of (source_kind, source) carries, if any.
Status copy_mark(const EditorController&, model::ResourceKind source_kind, u64 source, model::ResourceKind copy_kind, u64 copy,
                 std::vector<model::DerivedMark>& marks);
extern bool g_slots_mutant_refuse_converted;   // controller_material_slots.cpp
bool g_mutant_table_cache_keeps_edits = false;   // must-fail (fw_mat_cache): an edit of the static table keeps the old decode
bool g_mutant_table_cache_keeps_levels = false;  // must-fail (fw_mat_cache): a level switch keeps the old level's decode
bool g_mutant_signature_memo_keeps_levels = false;   // must-fail (fw_mat_cache): a level switch or reload keeps the input signatures
bool g_mutant_signature_memo_keeps_corpus = false;   // must-fail (fw_mat_cache): a corpus change keeps them
bool g_mutant_census_drops_movables = false;   // must-fail (fw_materials census-drops-movables): convert and game_material_of count static draws only
std::atomic<std::size_t> g_input_signature_reads{0};  // shaderset fetches into the input-signature memo
std::atomic<std::size_t> g_catalog_gates{0};          // catalog materials gated for a slot
}  // namespace detail

namespace mated {
// material_api.cpp: binds `body` under `name` to a Document material's slot (a game material's row is marked first), the added map
// marked from `source` when it is one.
Status bind_body_texture_marked(EditorController&, ResourceId material, Symbol64 input, u64 name, model::TextureBody body,
                                std::optional<model::DerivedMark> source, CommandId key);
}  // namespace mated

namespace {

constexpr std::string_view kMaterialLabel = "Change material";

Status blocked(std::string code, std::string message) {
    Status status;
    status.add({Severity::Blocking, std::move(code), std::move(message), {}, {}});
    return status;
}

Status scope_refusal(codecs::EditScope scope) {
    if (scope == codecs::EditScope::Everywhere) return {};
    return blocked("MAT.SCOPE.ONLY_SELECTED",
                   "Converting a material for only the selected props isn't supported yet. Choose Everywhere to convert it on "
                   "every prop that uses it.");
}

f32 srgb_to_linear(f32 c) {
    c = std::clamp(c, 0.f, 1.f);
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

bool before_signed(Symbol64 a, Symbol64 b) {
    return static_cast<i64>(static_cast<u64>(a)) < static_cast<i64>(static_cast<u64>(b));
}

bool empty_edit(const model::MaterialEditBody& e) {
    return e.params.empty() && e.textures.empty() && e.stock_textures.empty() && e.texture_tints.empty() && !e.bake_light_output;
}

bool same_edit(const model::MaterialEditBody& a, const model::MaterialEditBody& b) {
    const auto same_binding = [](const model::TextureBinding& x, const model::TextureBinding& y) {
        return x.input_name == y.input_name && x.texture == y.texture;
    };
    return a.base == b.base && a.base_sha == b.base_sha && a.label == b.label && a.params == b.params && a.stock_textures == b.stock_textures
           && a.texture_tints == b.texture_tints && a.bake_light_output == b.bake_light_output
           && std::ranges::equal(a.textures, b.textures, same_binding);
}

const model::Resource* named_resource(const model::Document& doc, model::ResourceKind kind, u64 name) {
    for (const model::Resource& r : doc.resources)
        if (r.kind == kind && static_cast<u64>(r.name) == name) return &r;
    return nullptr;
}

const model::MaterialEditBody* edit_body(const model::Document& doc, u64 stock, ResourceId* id = nullptr) {
    const model::Resource* r = named_resource(doc, model::ResourceKind::MaterialEdit, stock);
    const auto* body = r != nullptr ? std::get_if<model::MaterialEditBody>(&r->body) : nullptr;
    if (body != nullptr && id != nullptr) *id = r->id;
    return body;
}

MaterialApiMutant g_material_api_mutant = MaterialApiMutant::None;

// A copy (a custom material or a per-prop copy) draws with its game material's shader rows, so rows are looked up by
// the material it copies.
u64 lookup_key(const model::Document& doc, u64 material) {
    if (g_material_api_mutant == MaterialApiMutant::LookupCustomKey) return material;
    const model::MaterialEditBody* copy = edit_body(doc, material);
    return copy != nullptr && static_cast<u64>(copy->base) != material ? static_cast<u64>(copy->base) : material;
}

std::optional<codecs::StaticInstanceResource> static_table(const model::Document& doc) {
    std::vector<u8> bytes;
    if (!importers::document_static_instances(doc, bytes)) return std::nullopt;
    Result<codecs::StaticInstanceResource> table = codecs::decode_static_instance_resource(bytes);
    if (!table.has_value()) return std::nullopt;
    return std::move(table.value());
}

// The k a lit material on this level reads: the most common non-zero k of its static-instance rows; 0 when none is lit.
u8 level_gi_k(const codecs::StaticInstanceResource& table) {
    u32 counts[256]{};
    for (const codecs::KeyValue64& row : table.shadersets) ++counts[codecs::row_gi_slices(row.key, static_cast<u32>(row.value))];
    u8 best = 0;
    for (u32 k = 1; k < 256; ++k) {
        if (counts[k] > counts[best]) best = static_cast<u8>(k);
    }
    return counts[best] > 0 && best != 0 ? best : 0;
}

// The level's decoded table, the first asset of each model in it, and level_gi_k.
struct LevelTable {
    std::optional<codecs::StaticInstanceResource> table;
    std::unordered_map<u64, std::size_t>          asset_of;
    u8                                            lit_k{};
};
using StaticTable = std::shared_ptr<const LevelTable>;

StaticTable decode_level_table(const model::Document& doc) {
    auto level = std::make_shared<LevelTable>();
    level->table = static_table(doc);
    if (level->table) {
        level->lit_k = level_gi_k(*level->table);
        level->asset_of.reserve(level->table->assets.size());
        for (std::size_t i = 0; i < level->table->assets.size(); ++i) level->asset_of.try_emplace(level->table->assets[i].model, i);
    }
    return level;
}

// FWR-173: the level's table is decoded once per state of its resource. Every write mints that resource a fresh
// generation from the stack's sequence and undo/redo restore it, so an equal (stack, generation) holds equal bytes,
// inside an open undo step too. A level switch or reload is a new document generation and a new stack.
StaticTable cached_static_table(const EditorController& c) {
    struct Cache {
        const model::Document* doc{};
        u64                    stack{}, document{}, table{};
        StaticTable            decoded;
    };
    thread_local Cache cache;
    const model::Document& doc = c.document();
    if (!c.session().is_open()) return decode_level_table(doc);
    static const auto table_name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(codecs::static_instance_emitter().type_name)));
    const model::CommandStack& stack = c.session().commands();
    const u64 table = detail::g_mutant_table_cache_keeps_edits ? 0 : stack.resource_generation({model::ResourceKind::Opaque, table_name});
    const u64 serial = detail::g_mutant_table_cache_keeps_levels ? 0 : stack.serial();
    const u64 generation = detail::g_mutant_table_cache_keeps_levels ? 0 : c.document_generation();
    if (cache.decoded == nullptr || cache.doc != &doc || cache.stack != serial || cache.document != generation || cache.table != table) {
        cache = {&doc, serial, generation, table, decode_level_table(doc)};
    }
    return cache.decoded;
}

// The table position of row `index` of `model`'s run.
std::optional<std::size_t> run_position(const LevelTable& level, u64 model, u32 index) {
    const auto asset = level.asset_of.find(model);
    if (asset == level.asset_of.end()) return std::nullopt;
    const auto& run = level.table->assets[asset->second];
    if (index >= run.shaderset_row_count) return std::nullopt;
    const std::size_t at = std::size_t{run.first_shaderset} + index;
    if (at >= level.table->shadersets.size()) return std::nullopt;
    return at;
}

std::optional<codecs::ShadersetRowKey> row_of(const LevelTable& level, u64 model, u32 shaderset_index) {
    const std::optional<std::size_t> at = run_position(level, model, shaderset_index);
    if (!at) return std::nullopt;
    const codecs::KeyValue64& row = level.table->shadersets[*at];
    return codecs::ShadersetRowKey{row.key, static_cast<u32>(row.value & 0xFFFFFFFFu)};
}

// The whole row (shaderset and element word) at `index` of `model`'s run.
std::optional<importers::ShadersetRow> run_row(const LevelTable& level, u64 model, u32 index) {
    const std::optional<std::size_t> at = run_position(level, model, index);
    if (!at) return std::nullopt;
    return importers::ShadersetRow{level.table->shadersets[*at].key, level.table->shadersets[*at].value};
}

std::optional<codecs::MaterialResource> decode_material(const std::vector<u8>& bytes) {
    codecs::MaterialReader reader;
    std::string            error;
    if (!reader.decode(bytes, error)) return std::nullopt;
    return reader.resource();
}

// The bytes the export authors for `body` on `family`'s row (material_stage); nullopt when a bound texture is gone.
std::optional<std::vector<u8>> authored_body(const model::Document& doc, const model::MaterialBody& body, const codecs::MaterialFamily* family) {
    if (family == nullptr) return std::nullopt;
    std::vector<std::pair<u64, u64>> bindings;
    for (const model::TextureBinding& b : body.bindings) {
        const model::Resource* texture = model::find_resource(doc, b.texture);
        if (texture == nullptr || texture->kind != model::ResourceKind::Texture) return std::nullopt;
        bindings.emplace_back(static_cast<u64>(b.input_name), static_cast<u64>(texture->name));
    }
    for (const auto& [input, texture] : body.stock_textures) bindings.emplace_back(static_cast<u64>(input), static_cast<u64>(texture));
    return codecs::author_material(body, bindings, family);
}

// A converted material as the game reads it: the bytes the export authors for the row its models now draw.
std::optional<codecs::MaterialResource> converted_resource(const model::Document& doc, const model::MaterialBody& body,
                                                           const codecs::MaterialFamily* family) {
    const std::optional<std::vector<u8>> bytes = authored_body(doc, body, family);
    return bytes ? decode_material(*bytes) : std::nullopt;
}

// "Change colour", "Reset shine": one value as the undo list names it, in the words Details uses.
std::string value_step(std::string_view verb, const codecs::PropertyInfo* value) {
    using Control = codecs::PropertyControl;
    std::string words = "raw value";
    if (value != nullptr && value->label == "Roughness") words = "shine";
    else if (value != nullptr && value->control == Control::ColourGuess) words = "colour";
    else if (value != nullptr && value->control != Control::Advanced && value->control != Control::ReadOnly && !value->label.empty()) {
        words = value->label;
        words[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(words[0])));
    }
    return std::string(verb) + " " + words;
}

std::string value_step(std::string_view verb, const std::vector<u8>* material, Symbol64 handle) {
    const std::optional<codecs::MaterialResource> res = material != nullptr ? decode_material(*material) : std::nullopt;
    const std::vector<codecs::PropertyInfo> values = res ? codecs::material_properties(*res, nullptr) : std::vector<codecs::PropertyInfo>{};
    const auto value = std::ranges::find(values, handle, &codecs::PropertyInfo::name);
    return value_step(verb, value != values.end() ? &*value : nullptr);
}

bool is_base_colour(Symbol64 handle) {
    return handle == rad_hash("layer0.basecolor.tint") || handle == rad_hash("basecolor.tint");
}

bool same_colour(const Vec4& a, const Vec4& b) { return a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w; }

// One source per value (MATERIALS v2.1 §5.2): an edit replaces the file scalar the author would otherwise apply. The
// file's glow fed both glow handles, so the one not written keeps the value it drew, as a param.
void drop_scalar_twins(model::MaterialBody& next, std::string_view label, std::span<const codecs::PropertyInfo> properties, Symbol64 written) {
    const auto erase = [&](std::string_view name) {
        const Symbol64 key = rad_hash(name);
        std::erase_if(next.scalar_params, [&](const auto& s) { return s.first == key; });
    };
    if (label == "Metal") {
        erase("metallicFactor");
    } else if (label == "Roughness") {
        erase("roughnessFactor");
    } else if (label == "Glow colour" || label == "Glow strength") {
        const Symbol64 red = rad_hash("emissive.r");
        if (std::ranges::none_of(next.scalar_params, [&](const auto& s) { return s.first == red; })) return;
        for (const codecs::PropertyInfo& p : properties) {
            if ((p.label != "Glow colour" && p.label != "Glow strength") || p.name == written) continue;
            if (std::ranges::any_of(next.params, [&](const model::MaterialParam& q) { return q.name == p.name; })) continue;
            model::MaterialParam kept{p.name, p.count, {}};
            std::copy_n(p.value.begin(), std::min<std::size_t>(p.count, 4), kept.value.begin());
            next.params.push_back(kept);
        }
        for (const char* channel : {"emissive.r", "emissive.g", "emissive.b"}) erase(channel);
    }
}

void mark_edited(std::vector<EditedSocket>& edited, EditedSocket socket, bool on) {
    const auto at = std::ranges::lower_bound(edited, socket);
    const bool present = at != edited.end() && *at == socket;
    if (on && !present) edited.insert(at, std::move(socket));
    if (!on && present) edited.erase(at);
}

// The first model the object's instance-model rows draw: what an imported movable is placed by.
std::optional<u64> movable_model_of(const model::Actor& actor) {
    for (const importers::DrawnModel& drawn : importers::drawn_models(actor))
        if (drawn.path == importers::DrawPath::InstanceModel) return drawn.asset;
    return std::nullopt;
}

// The imported mesh an object draws: through the static-instance table, or as a movable (CInstanceModelCR).
struct DrawnImport {
    const model::Resource* mesh{};
    bool                   movable{};
};
DrawnImport drawn_import(const model::Document& doc, const model::Actor& actor) {
    std::optional<u64> drawn = importers::static_model_of(actor);
    const bool movable = !drawn;
    if (movable) drawn = movable_model_of(actor);
    if (!drawn) return {};
    const model::Resource* mesh = named_resource(doc, model::ResourceKind::Mesh, *drawn);
    if (mesh == nullptr || !std::holds_alternative<model::MeshBody>(mesh->body)) return {};
    return {mesh, movable};
}

std::array<u8, 32> sha_of(std::span<const u8> bytes) {
    Result<model::Sha256> sha = persist::sha256(bytes);
    return sha.has_value() ? sha.value() : std::array<u8, 32>{};
}

}  // namespace

// FWR-174: a slot read of many targets indexes the document's actors and resources once, so each target costs hash
// lookups. A read of one target scans, as before: one scan is cheaper than building an index.
struct SlotIndex {
    SlotIndex(const EditorController& c, bool indexed) : controller(c), doc(c.document()), indexed_(indexed) {
        if (!indexed_) return;
        by_id_.reserve(doc.resources.size());
        by_name_.reserve(doc.resources.size());
        for (const model::Resource& r : doc.resources) {
            by_id_.try_emplace(static_cast<u64>(r.id), &r);
            by_name_.try_emplace(Named{r.kind, static_cast<u64>(r.name)}, &r);
        }
    }

    const model::Actor* actor(ActorId id) const {
        if (!indexed_) return model::find_actor(doc, id);
        if (actors_.empty()) {
            actors_.reserve(doc.actors.size());
            for (const model::Actor& a : doc.actors) actors_.try_emplace(static_cast<u64>(a.id), &a);
        }
        const auto hit = actors_.find(static_cast<u64>(id));
        return hit != actors_.end() ? hit->second : nullptr;
    }

    const model::Resource* resource(ResourceId id) const {
        if (!indexed_) return model::find_resource(doc, id);
        const auto hit = by_id_.find(static_cast<u64>(id));
        return hit != by_id_.end() ? hit->second : nullptr;
    }

    // named_resource's answer: the first resource of that kind and name.
    const model::Resource* named(model::ResourceKind kind, u64 name) const {
        if (!indexed_) return named_resource(doc, kind, name);
        const auto hit = by_name_.find(Named{kind, name});
        return hit != by_name_.end() ? hit->second : nullptr;
    }

    const model::MaterialEditBody* edit_body(u64 material) const {
        const model::Resource* r = named(model::ResourceKind::MaterialEdit, material);
        return r != nullptr ? std::get_if<model::MaterialEditBody>(&r->body) : nullptr;
    }

    DrawnImport drawn_import(const model::Actor& actor) const {
        std::optional<u64> drawn = importers::static_model_of(actor);
        const bool movable = !drawn;
        if (movable) drawn = movable_model_of(actor);
        if (!drawn) return {};
        const model::Resource* mesh = named(model::ResourceKind::Mesh, *drawn);
        if (mesh == nullptr || !std::holds_alternative<model::MeshBody>(mesh->body)) return {};
        return {mesh, movable};
    }

    // drawn_import_of(mesh)'s flag: whether the first object that draws the mesh draws it as a movable.
    bool drawn_movable(const model::Resource& mesh) const {
        if (!indexed_) {
            for (const model::Actor& a : doc.actors)
                if (const DrawnImport drawn = drawn_import(a); drawn.mesh == &mesh) return drawn.movable;
            return false;
        }
        if (!drawers_read_) {
            drawers_read_ = true;
            for (const model::Actor& a : doc.actors)
                if (const DrawnImport drawn = drawn_import(a); drawn.mesh != nullptr) drawers_.try_emplace(drawn.mesh, drawn.movable);
        }
        const auto hit = drawers_.find(&mesh);
        return hit != drawers_.end() && hit->second;
    }

    const LevelTable& table() const {
        if (table_ == nullptr) table_ = cached_static_table(controller);
        return *table_;
    }

    const EditorController& controller;
    const model::Document&  doc;

private:
    struct Named {
        model::ResourceKind kind{};
        u64                 name{};
        bool operator==(const Named&) const = default;
    };
    struct NamedHash {
        std::size_t operator()(const Named& n) const noexcept {
            return std::hash<u64>{}(n.name ^ (static_cast<u64>(n.kind) << 56));
        }
    };
    bool                                                         indexed_{};
    std::unordered_map<u64, const model::Resource*>              by_id_;
    std::unordered_map<Named, const model::Resource*, NamedHash> by_name_;
    mutable std::unordered_map<u64, const model::Actor*>         actors_;
    mutable bool                                                 drawers_read_{};
    mutable std::unordered_map<const model::Resource*, bool>     drawers_;
    mutable StaticTable                                          table_;
};

namespace detail {
bool g_stale_mutant_refuse = false;   // must-fail (--mattex6-mutant stale-refuse): an edit made on older game files is refused, as before

std::string game_material_name(const EditorController& c, u64 stock) {
    std::string name(c.session().names().lookup(stock));
    return name.empty() ? "this material" : name;
}

// An edit is a list of changed settings, so after a game update it carries onto the material's new version as long as
// each setting it changes is still there.
Result<model::MaterialEditBody> carried_edit(const EditorController& c, const model::MaterialEditBody& edit, u64 stock,
                                             const std::vector<u8>& now_bytes, const model::Sha256& now_sha) {
    if (edit.base_sha == now_sha) return edit;
    std::optional<codecs::MaterialResource> trial = g_stale_mutant_refuse ? std::nullopt : decode_material(now_bytes);
    if (!trial || !codecs::apply_material_params(*trial, edit.params).ok()) {
        return Result<model::MaterialEditBody>(std::vector<Diagnostic>{
            {Severity::Blocking, "MAT.STALE_BASE",
             "The game's files changed since you edited " + game_material_name(c, stock) + ", and settings you changed are not in its "
             "new version. Reset it to start again from the game's current material.", {}, {}}});
    }
    model::MaterialEditBody carried = edit;
    carried.base_sha = now_sha;
    return carried;
}

Diagnostic carried_notice(const EditorController& c, u64 stock) {
    return {Severity::Info, "MAT.BASE.CARRIED",
            "The game's files changed since you edited " + game_material_name(c, stock) + ". Your changes now apply to its current version.", {}, {}};
}
}  // namespace detail

void EditorController::check_material_cache() const {
    // FWR-173: called on every material read, so the corpus, level and quest stage it was built for are compared in
    // place; the stamp string is built only when one of them changes.
    struct Built {
        const EditorController*            owner{};
        const MaterialSources*             sources{};
        std::filesystem::path::string_type corpus, quest;
        std::string                        level;
    };
    thread_local Built built;
    const std::filesystem::path::string_type& corpus = session_.corpus().native();
    const std::filesystem::path::string_type& quest = session_.quest_stage().native();
    const std::string& level_name = session_.settings().level_name;
    if (material_sources_ != nullptr && built.owner == this && built.sources == material_sources_.get() && built.corpus == corpus &&
        built.quest == quest && built.level == level_name)
        return;
    const std::string level = echo::path_utf8(session_.corpus()) + "|" + level_name + "|" + echo::path_utf8(session_.quest_stage());
    if (material_sources_ != nullptr && level == material_cache_level_) {
        built = {this, material_sources_.get(), corpus, quest, level_name};
        return;
    }
    material_cache_level_ = level;
    material_sources_ = std::make_shared<MaterialSources>(session_.corpus());
    model_draws_.clear();
    derived_draws_.clear();
    stock_materials_.clear();
    mesh_list_materials_.clear();
    built = {this, material_sources_.get(), corpus, quest, level_name};
}

// Texture slots (P8): what the controller's slot code reads through the corpus caches here.
render::TextureProvider& EditorController::corpus_textures() const {
    return material_sources_->textures;
}

render::MeshProvider& EditorController::corpus_models() const { return material_sources_->models; }

std::vector<u64> EditorController::map_textures(codecs::InputRole role) const {
    std::set<u64> keys;
    if (!session_.is_open()) return {};
    check_material_cache();
    std::set<u64> materials;
    for (const model::Actor& a : document().actors) {
        const std::optional<u64> model = importers::static_model_of(a);
        if (!model || named_resource(document(), model::ResourceKind::Mesh, *model) != nullptr) continue;
        for (const ModelDraws::Draw& d : model_draws(*model)->draws)
            if (d.material != 0) materials.insert(d.material);
    }
    for (const u64 material : materials) {
        const std::shared_ptr<const std::vector<u8>> bytes = stock_material(material);
        const std::optional<codecs::MaterialResource> res = bytes ? decode_material(*bytes) : std::nullopt;
        if (!res) continue;
        for (const auto& [input, texture] : res->texture_bindings)
            if (texture != 0 && codecs::shader_input_role(input) == role) keys.insert(texture);
    }
    return {keys.begin(), keys.end()};
}

std::optional<codecs::ShadersetRowKey> EditorController::ModelDraws::row(importers::DrawPath path, u64 model, const Draw& draw,
                                                                         const LevelTable& level) const {
    if (path == importers::DrawPath::StaticInstance) return level.table ? row_of(level, model, draw.shaderset_index) : std::nullopt;
    if (path != importers::DrawPath::InstanceModel || draw.shaderset_index >= own_rows.size()) return std::nullopt;
    const auto [shaderset, element] = own_rows[draw.shaderset_index];
    if (shaderset == 0) return std::nullopt;
    return codecs::ShadersetRowKey{shaderset, element};
}

std::shared_ptr<const EditorController::ModelDraws> EditorController::model_draws(u64 model) const {
    // A ModelEdit draws its root's draws through its material remap. Cached with the recipe it was made from, which
    // undo and a later make unique can change under the same key; callers iterate the result in place.
    const model::Resource* derived = session_.is_open() ? named_resource(document(), model::ResourceKind::ModelEdit, model) : nullptr;
    if (const auto* edit = derived != nullptr ? std::get_if<model::ModelEditBody>(&derived->body) : nullptr) {
        DerivedDraws& cached = derived_draws_[model];
        if (cached.draws != nullptr && cached.base == edit->base && cached.materials == edit->materials) return cached.draws;
        auto out = std::make_shared<ModelDraws>(*model_draws(static_cast<u64>(edit->base)));
        for (ModelDraws::Draw& d : out->draws) {
            const auto copy = std::ranges::find_if(edit->materials, [&](const auto& m) { return static_cast<u64>(m.first) == d.material; });
            if (copy != edit->materials.end()) d.material = static_cast<u64>(copy->second);
        }
        cached = {edit->base, edit->materials, out};
        return out;
    }
    if (const auto hit = model_draws_.find(model); hit != model_draws_.end()) return hit->second;
    auto out = std::make_shared<ModelDraws>();
    render::MeshBlobs blobs;
    codecs::MeshResourceReader reader;
    std::string error;
    if (material_sources_->models.fetch(Symbol64{model}, blobs) && reader.decode(blobs.header, blobs.gpu, error)) {
        const codecs::MeshResource& res = reader.resource();
        if (Result<codecs::ModelLoadFacts> facts = codecs::model_load_facts(blobs.header); facts.has_value()) out->own_rows = facts.value().shaderset_rows;
        for (const codecs::MeshVertexBuffer& vb : res.vertex_buffers) out->vertex_buffers.push_back(vb.elements);
        const std::vector<u32> near_rows = res.rows_for_distance(0.f);
        for (u32 r = 0; r < res.meshes.size(); ++r) {
            const codecs::MeshRow& row = res.meshes[r];
            const bool distant = std::ranges::find(near_rows, r) == near_rows.end();
            for (u32 d = row.draw_first; d < row.draw_first + row.draw_count && d < res.draws.size(); ++d) {
                const codecs::MeshDraw& draw = res.draws[d];
                if (draw.material_index >= res.material_names.size()) continue;
                out->draws.push_back({res.material_names[draw.material_index], draw.shaderset_index, d, row.vertex_buffer, distant});
            }
        }
    }
    model_draws_.emplace(model, out);
    return out;
}

std::vector<u64> EditorController::materials_drawn(u64 model) const {
    std::vector<u64> materials;
    if (const model::Resource* own = session_.is_open() ? named_resource(document(), model::ResourceKind::Mesh, model) : nullptr) {
        for (const model::MeshSubmesh& part : std::get<model::MeshBody>(own->body).submeshes) {
            const model::Resource* material = model::find_resource(document(), part.material);
            if (material != nullptr && std::ranges::find(materials, static_cast<u64>(material->name)) == materials.end())
                materials.push_back(static_cast<u64>(material->name));
        }
        return materials;
    }
    for (const ModelDraws::Draw& d : model_draws(model)->draws)
        if (std::find(materials.begin(), materials.end(), d.material) == materials.end()) materials.push_back(d.material);
    return materials;
}

codecs::StockFileRead EditorController::stock_file_reader() const {
    check_material_cache();
    const u64 material_type = static_cast<u64>(rad_hash("CGMaterialResourceWin10"));
    const u64 model_type = static_cast<u64>(rad_hash("CGInstancedModelResourceWin10"));
    return [this, material_type, model_type](u64 type, u64 key, std::vector<u8>& out) {
        if (type == material_type) {
            const std::shared_ptr<const std::vector<u8>> bytes = stock_material(key);
            if (!bytes) return false;
            out = *bytes;
            return true;
        }
        if (type != model_type) return false;
        auto at = material_sources_->model_headers.find(key);
        if (at == material_sources_->model_headers.end()) {
            std::vector<u8> header;
            if (!material_sources_->models.fetch_header(Symbol64{key}, header)) return false;
            at = material_sources_->model_headers.emplace(key, std::move(header)).first;
        }
        out = at->second;
        return true;
    };
}

u64 EditorController::stock_key_of(u64 material) const {
    if (!session_.is_open()) return material;
    // A per-prop copy (a MaterialEdit under its own key) reads the game material it was copied from.
    const model::MaterialEditBody* copy = edit_body(document(), material);
    if (copy != nullptr && static_cast<u64>(copy->base) != material) return stock_key_of(static_cast<u64>(copy->base));
    // So does a converted material's own copy (ER-15), which keeps the game key it was converted from.
    const model::Resource* own = named_resource(document(), model::ResourceKind::Material, material);
    const auto* converted = own != nullptr ? std::get_if<model::MaterialBody>(&own->body) : nullptr;
    if (converted != nullptr && converted->converted_from && static_cast<u64>(*converted->converted_from) != material && game_material_of(*this, material)) {
        return stock_key_of(static_cast<u64>(*converted->converted_from));
    }
    return material;
}

std::shared_ptr<const std::vector<u8>> EditorController::stock_material(u64 key) const {
    const u64 material = stock_key_of(key);
    if (const auto hit = stock_materials_.find(material); hit != stock_materials_.end()) return hit->second;
    auto bytes = std::make_shared<std::vector<u8>>();
    if (!material_sources_->materials.fetch(Symbol64{material}, *bytes)) bytes.reset();
    stock_materials_.emplace(material, bytes);
    return bytes;
}

// A mesh list (what CModelCR draws) takes each draw's material from its own scene's +2832 table.
std::vector<u64> EditorController::mesh_list_materials(u64 mesh_list) const {
    if (const auto hit = mesh_list_materials_.find(mesh_list); hit != mesh_list_materials_.end()) return hit->second;
    std::vector<u64> materials;
    std::vector<std::pair<u64, codecs::ShadersetRowKey>> rows;
    render::MeshBlobs blobs;
    if (material_sources_->lists.fetch(Symbol64{mesh_list}, blobs) && !blobs.scene.empty()) {
        Result<codecs::SceneResource> scene = codecs::decode_scene_resource(blobs.scene);
        if (scene.has_value()) {
            materials = scene.value().symbols_2832;
            // A +2888 record is one shader row: its shaderset, the element in it, and the +2832 entry it draws.
            // Only records a draw addresses are rows the level draws; the scene also lists rows no draw uses.
            std::vector<bool> drawn(scene.value().table_2888.size());
            codecs::MeshListReader list;
            std::string error;
            if (list.decode(blobs.header, blobs.gpu, error)) {
                for (const codecs::MeshListDraw& draw : list.resource().draws)
                    if (draw.shaderset_index < drawn.size()) drawn[draw.shaderset_index] = true;
            }
            for (std::size_t i = 0; i < drawn.size(); ++i) {
                if (!drawn[i]) continue;
                const codecs::SceneRecord<24>& record = scene.value().table_2888[i];
                u64 shaderset = 0;
                u32 element = 0, entry = 0;
                std::memcpy(&shaderset, record.data(), 8);
                std::memcpy(&element, record.data() + 16, 4);
                std::memcpy(&entry, record.data() + 20, 4);
                if (shaderset != 0 && entry < materials.size()) rows.push_back({materials[entry], codecs::ShadersetRowKey{shaderset, element}});
            }
        }
    }
    material_sources_->list_rows.emplace(mesh_list, std::move(rows));
    mesh_list_materials_.emplace(mesh_list, materials);
    return materials;
}

std::optional<codecs::ShadersetRowKey> EditorController::mesh_list_row(u64 mesh_list, u64 material) const {
    mesh_list_materials(mesh_list);
    const auto& rows = material_sources_->list_rows[mesh_list];
    const auto row = std::ranges::find_if(rows, [&](const auto& r) { return r.first == material; });
    return row == rows.end() ? std::nullopt : std::optional(row->second);
}

std::vector<u64> EditorController::drawn_materials(const importers::DrawnModel& drawn) const {
    if (drawn.path != importers::DrawPath::MeshList) return materials_drawn(drawn.asset);
    std::vector<u64> materials;
    for (const u64 material : mesh_list_materials(drawn.asset))
        if (material != 0 && material != ~u64{0} && std::ranges::find(materials, material) == materials.end()) materials.push_back(material);
    return materials;
}

// What the level's objects show of one material: how many draw it, of which kind, whether every one moves, the
// first drawn model and object that resolve a name, and the first row it is drawn with.
struct EditorController::MaterialDrawers {
    std::size_t                            count{};
    std::optional<ActorKind>               kind;
    bool                                   mixed_kinds{};
    bool                                   all_moving{true};
    std::string                            model_name, object_name;
    std::optional<codecs::ShadersetRowKey> row;
    const model::Actor*                    last{};
};

namespace {

// The plain word for a colour from a small fixed palette; a washed-out hue reads "<hue>-grey".
std::string colour_word(std::array<f32, 3> linear) {
    const f32 peak = std::max({linear[0], linear[1], linear[2]});
    if (peak > 1.f)
        for (f32& c : linear) c /= peak;
    std::array<f32, 3> srgb{};
    for (std::size_t i = 0; i < 3; ++i) srgb[i] = std::pow(std::clamp(linear[i], 0.f, 1.f), 1.f / 2.2f);
    const f32 hi = std::max({srgb[0], srgb[1], srgb[2]}), lo = std::min({srgb[0], srgb[1], srgb[2]});
    const f32 sat = hi > 0.f ? (hi - lo) / hi : 0.f;
    if (hi < 0.12f) return "Black";
    if (sat < 0.12f) return hi > 0.85f ? "White" : hi > 0.6f ? "Light grey" : hi > 0.3f ? "Grey" : "Dark grey";
    const f32 span = hi - lo;
    const f32 hue = hi == srgb[0]   ? 60.f * std::fmod((srgb[1] - srgb[2]) / span + 6.f, 6.f)
                    : hi == srgb[1] ? 60.f * ((srgb[2] - srgb[0]) / span + 2.f)
                                    : 60.f * ((srgb[0] - srgb[1]) / span + 4.f);
    std::string word = hue < 15.f || hue >= 345.f ? "Red"
                       : hue < 40.f               ? (hi < 0.55f ? "Brown" : "Orange")
                       : hue < 65.f               ? "Yellow"
                       : hue < 160.f              ? "Green"
                       : hue < 195.f              ? "Teal"
                       : hue < 255.f              ? "Blue"
                       : hue < 290.f              ? "Purple"
                                                  : "Pink";
    if (sat < 0.35f) word += "-grey";
    return word;
}

std::string counted_noun(std::string_view kind, std::size_t n) {
    std::string noun(kind);
    for (char& ch : noun) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (n == 1) return noun;
    const bool sibilant = noun.ends_with('s') || noun.ends_with('x') || noun.ends_with("sh") || noun.ends_with("ch");
    return noun + (sibilant ? "es" : "s");
}

}  // namespace

std::string EditorController::material_name_of(u64 material, const MaterialDrawers& drawers, bool& described) const {
    const NameTable& names = session_.names();
    described = false;
    if (const std::string_view name = names.lookup(edit_base_of(material)); !name.empty()) return std::string(name);
    const std::optional<codecs::ShadersetRowKey> row = drawers.row ? drawers.row : material_row(material);
    bool textured = false;
    if (row) {
        codecs::ColourUse use{};
        for (const codecs::ShaderInputInfo& in : row_inputs(*row, use)) {
            if (in.role != codecs::InputRole::Albedo || !in.overridable || in.element_default == 0) continue;
            textured = true;
            if (const std::string_view texture = names.lookup(in.element_default); !texture.empty()) return std::string(texture);
            break;
        }
    }
    if (!drawers.model_name.empty()) return "Material on " + drawers.model_name;
    if (!drawers.object_name.empty()) return "Material on " + drawers.object_name;
    if (row) {
        if (const std::string_view set = names.lookup(row->shaderset); !set.empty()) return std::string(set) + " #" + std::to_string(row->element);
    }
    described = true;
    if (detail::g_material_names_hex) return "material " + foundation::planted_text("material-hex-label", {.value = material});
    // The game's own colour, not an edit's: the name stays put while the user recolours it.
    std::optional<std::array<f32, 3>> colour;
    const std::shared_ptr<const std::vector<u8>> bytes = row ? stock_material(material) : nullptr;
    if (const std::optional<codecs::MaterialResource> res = bytes ? decode_material(*bytes) : std::nullopt) {
        const codecs::MaterialFamily* family = codecs::material_family(row->shaderset, row->element);
        codecs::ColourUse use{};
        const std::vector<codecs::ShaderInputInfo> inputs = row_inputs(*row, use);
        const codecs::MaterialRoutes routes = codecs::material_routes(*res, family, inputs, use);
        if (routes.colour.route == codecs::Route::Handle) {
            for (const codecs::PropertyInfo& p : codecs::material_properties(*res, family))
                if (p.name == routes.colour.handle_or_input) colour = std::array<f32, 3>{p.value[0], p.value[1], p.value[2]};
        }
    }
    // A textured material's colour multiplies its texture: white shows the texture as it is, so it names no colour.
    const std::string word = colour ? colour_word(*colour) : std::string();
    const std::string look = textured ? (word.empty() || word == "White" ? "Textured material" : word + "-tinted textured material")
                             : colour ? word + " material"
                                      : "Material";
    if (drawers.count == 0) return look + " not drawn in this level";
    const std::string_view kind = drawers.kind && !drawers.mixed_kinds ? actor_kind_name(*drawers.kind) : "object";
    return look + " on " + std::to_string(drawers.count) + (drawers.all_moving ? " moving " : " ") + counted_noun(kind, drawers.count);
}

// A name reads the game's own material, its rows and the actors drawing it, never an edit's values: a colour drag
// or a move renames nothing. An edit body under a key the table lacks (a new per-prop copy) does.
bool EditorController::renames_materials(const SceneDelta& delta) const {
    switch (delta.kind) {
    case model::DeltaKind::TransformChanged:
    case model::DeltaKind::LightChanged: return false;
    case model::DeltaKind::ResourceChanged: {
        const model::Resource* res = model::find_resource(document(), delta.resource);
        const bool material = res != nullptr && (res->kind == model::ResourceKind::Material || res->kind == model::ResourceKind::MaterialEdit);
        return !material || !material_names_.names.contains(static_cast<u64>(res->name));
    }
    default: return true;
    }
}

void EditorController::build_material_names() const {
    ++material_name_builds_;
    material_names_.names.clear();
    const NameTable& names = session_.names();
    const StaticTable table_held = cached_static_table(*this);
    std::map<u64, MaterialDrawers> drawing;   // key order: the order descriptions are numbered in
    for (const LevelMaterial& m : level_materials()) drawing.try_emplace(m.material);
    for (const model::Actor& actor : document().actors) {
        const bool moving = !importers::static_model_of(actor);
        std::optional<std::string> object;
        std::optional<ActorKind>   actor_kind;
        for (const importers::DrawnModel& drawn : importers::drawn_models(actor)) {
            const auto note = [&](u64 material, const auto& row_here) {
                if (material == 0 || material == ~u64{0}) return;
                auto at = drawing.find(material);
                if (at == drawing.end()) at = drawing.find(edit_base_of(material));
                if (at == drawing.end()) return;
                MaterialDrawers& d = at->second;
                if (!d.row) d.row = row_here();
                if (d.model_name.empty()) d.model_name = names.lookup(drawn.asset);
                if (d.last == &actor) return;
                d.last = &actor;
                ++d.count;
                d.all_moving = d.all_moving && moving;
                if (!actor_kind) actor_kind = actor_kind_of(actor, false);
                if (!d.kind) d.kind = actor_kind;
                else if (*d.kind != *actor_kind) d.mixed_kinds = true;
                if (!object) {
                    const ActorLabel label = actor_label_of(actor, names);
                    // A prefab label carries the nodeid after two spaces; only the prefab's name is a name.
                    object = label.source == LabelSource::Hash ? std::string() : label.text.substr(0, label.text.find("  "));
                }
                if (d.object_name.empty()) d.object_name = *object;
            };
            if (drawn.path != importers::DrawPath::MeshList) {
                const std::shared_ptr<const ModelDraws> draws = model_draws(drawn.asset);
                for (const ModelDraws::Draw& draw : draws->draws) note(draw.material, [&] { return draws->row(drawn.path, drawn.asset, draw, *table_held); });
                continue;
            }
            for (const u64 material : drawn_materials(drawn)) note(material, [&] { return mesh_list_row(drawn.asset, material); });
        }
    }
    std::unordered_map<std::string, u32> used;
    std::vector<std::pair<u64, std::string>> descriptions;
    for (const auto& [material, drawers] : drawing) {
        bool described = false;
        std::string name = material_name_of(material, drawers, described);
        if (described) descriptions.emplace_back(material, std::move(name));
        else ++used[material_names_.names.emplace(material, std::move(name)).first->second];
    }
    for (auto& [material, name] : descriptions) {
        if (const u32 n = ++used[name]; n > 1) name += ", " + std::to_string(n);
        material_names_.names.emplace(material, std::move(name));
    }
}

std::string EditorController::material_display_name(u64 material) const {
    if (!session_.is_open()) return "Material";
    check_material_cache();
    MaterialNames& cache = material_names_;
    if (cache.level != material_cache_level_ || cache.document != &document() || cache.revision != material_names_revision_ ||
        cache.resets != counters_.resets || cache.labels != label_revision_) {
        build_material_names();
        cache.level = material_cache_level_;
        cache.document = &document();
        cache.revision = material_names_revision_;
        cache.resets = counters_.resets;
        cache.labels = label_revision_;
    }
    if (const auto hit = cache.names.find(material); hit != cache.names.end()) return hit->second;
    if (const auto hit = cache.names.find(edit_base_of(material)); hit != cache.names.end()) return hit->second;
    bool described = false;
    return cache.names.emplace(material, material_name_of(material, MaterialDrawers{}, described)).first->second;
}

std::optional<codecs::ShadersetRowKey> EditorController::material_row(u64 material) const {
    return material_row(material, codecs::RestModels(document()));
}

std::optional<codecs::ShadersetRowKey> EditorController::material_row(u64 material, const codecs::RestModels& rest) const {
    const StaticTable table_held = cached_static_table(*this);
    if (const std::optional<codecs::StaticInstanceResource>& table = table_held->table) {
        for (const auto& asset : table->assets) {
            for (const ModelDraws::Draw& d : model_draws(asset.model)->draws) {
                if (d.material != material) continue;
                if (std::optional<codecs::ShadersetRowKey> row = row_of(*table_held, asset.model, d.shaderset_index)) return row;
            }
        }
    }
    // A material no static prop draws: the row a movable's own model file draws it with (FWR-185), or the row a mesh
    // list's scene draws it with; the rows the panel lists it with. Ahead of the Document body, so a slot keeps its
    // row once an edit of the material exists.
    for (const model::Actor& actor : document().actors) {
        for (const importers::DrawnModel& drawn : importers::listed_models(rest, actor)) {
            if (drawn.path == importers::DrawPath::MeshList) {
                if (std::optional<codecs::ShadersetRowKey> row = mesh_list_row(drawn.asset, material)) return row;
            } else if (drawn.path == importers::DrawPath::InstanceModel) {
                const std::shared_ptr<const ModelDraws> draws = model_draws(drawn.asset);
                for (const ModelDraws::Draw& d : draws->draws)
                    if (d.material == material)
                        if (std::optional<codecs::ShadersetRowKey> row = draws->row(drawn.path, drawn.asset, d, *table_held)) return row;
            }
        }
    }
    // An imported model's material is a Document body no stock model draws: its rows are the ones its meshes draw with.
    const model::Resource* body = named_resource(document(), model::ResourceKind::Material, material);
    if (body == nullptr) body = named_resource(document(), model::ResourceKind::MaterialEdit, material);
    if (body != nullptr) {
        const std::vector<std::pair<u64, u32>> rows = codecs::document_material_rows(document(), body->id);
        if (!rows.empty()) return codecs::ShadersetRowKey{rows.front().first, rows.front().second};
    }
    // An unassigned copy shows its game material's row; a material only other levels draw, its catalog's first row.
    // Only one step: a hand-edited chain of copies (DM.MATERIAL.CUSTOM_BASE) must not recurse.
    if (const u64 base = lookup_key(document(), material); base != material && lookup_key(document(), base) == base) return material_row(base, rest);
    if (const importers::CatalogMaterial* known = resource_catalog_ != nullptr ? resource_catalog_->material(material) : nullptr;
        known != nullptr && !known->rows.empty()) {
        return codecs::ShadersetRowKey{known->rows.front().row.shaderset, static_cast<u32>(known->rows.front().row.element)};
    }
    return std::nullopt;
}

std::vector<codecs::ShaderInputInfo> EditorController::row_inputs(const codecs::ShadersetRowKey& row, codecs::ColourUse& use) const {
    std::vector<codecs::ShaderInputInfo> inputs;
    use = codecs::ColourUse::Unknown;
    const std::vector<u8>* bytes = kept_shaderset(row.shaderset);
    if (bytes == nullptr) return inputs;
    use = codecs::row_colour_use(*bytes, row.element);
    std::vector<render::ShaderSetElement> elements;
    std::string error;
    if (!render::decode_shaderset(*bytes, elements, error) || row.element >= elements.size()) return inputs;
    for (const render::ShaderInput& in : elements[row.element].inputs) {
        const bool seen = std::any_of(inputs.begin(), inputs.end(), [&](const codecs::ShaderInputInfo& i) { return static_cast<u64>(i.name) == in.inputname; });
        if (seen) continue;
        inputs.push_back({Symbol64{in.inputname}, codecs::shader_input_role(in.inputname), in.engineresource == 0,
                          in.textureassetid == ~u64{0} ? 0 : in.textureassetid});
    }
    return inputs;
}

std::size_t EditorController::material_users(u64 material, std::size_t* mesh_list_users) const {
    std::size_t users = 0, lists = 0;
    const codecs::RestModels rest(document());
    for (const model::Actor& actor : document().actors) {
        bool by_row = false, by_list = false;
        for (const importers::DrawnModel& drawn : importers::listed_models(rest,actor)) {
            if (drawn.path == importers::DrawPath::MeshList) {
                const std::vector<u64> used = mesh_list_materials(drawn.asset);
                by_list = by_list || std::ranges::find(used, material) != used.end();
            } else {
                by_row = by_row || model_draws(drawn.asset)->draws_material(material);
            }
        }
        if (by_row && g_material_api_mutant == MaterialApiMutant::RowsHideMeshLists) by_list = false;
        users += by_row || by_list ? 1 : 0;
        // A mesh list counts whatever else its object draws with: it is what a conversion cannot switch.
        lists += by_list ? 1 : 0;
    }
    if (mesh_list_users != nullptr) *mesh_list_users = lists;
    return users;
}

std::unordered_map<u64, std::size_t> EditorController::all_material_users(const codecs::RestModels& rest) const {
    std::unordered_map<u64, std::size_t> users;
    std::unordered_map<u64, std::vector<u64>> by_model, by_mesh_list;
    std::vector<u64> own;
    for (const model::Actor& actor : document().actors) {
        own.clear();
        for (const importers::DrawnModel& drawn : importers::listed_models(rest, actor)) {
            const bool list = drawn.path == importers::DrawPath::MeshList;
            const auto [known, fresh] = (list ? by_mesh_list : by_model).try_emplace(drawn.asset);
            if (fresh && list) known->second = mesh_list_materials(drawn.asset);
            else if (fresh) for (const ModelDraws::Draw& d : model_draws(drawn.asset)->draws) known->second.push_back(d.material);
            own.insert(own.end(), known->second.begin(), known->second.end());
        }
        std::ranges::sort(own);
        own.erase(std::unique(own.begin(), own.end()), own.end());
        for (const u64 material : own) ++users[material];
    }
    return users;
}

void EditorController::for_each_drawn_material(const model::Actor& actor, const codecs::RestModels& rest,
                                               const DrawnMaterialFn& fn) const {
    const StaticTable table = cached_static_table(*this);
    if (const DrawnImport drawn = drawn_import(document(), actor); drawn.mesh != nullptr) {
        const auto& mesh = std::get<model::MeshBody>(drawn.mesh->body);
        const u64 mesh_name = static_cast<u64>(drawn.mesh->name);
        for (u32 i = 0; i < mesh.submeshes.size(); ++i) {
            const model::Resource* m = model::find_resource(document(), mesh.submeshes[i].material);
            if (m == nullptr || (m->kind != model::ResourceKind::Material && m->kind != model::ResourceKind::MaterialEdit)) continue;
            const u64 material = static_cast<u64>(m->name);
            fn(material, [&] {
                const std::optional<codecs::ShadersetRowKey> run = drawn.movable ? std::nullopt : row_of(*table, mesh_name, i);
                return run ? *run : material_row(material).value_or(codecs::ShadersetRowKey{});
            });
        }
        return;
    }
    for (const importers::DrawnModel& drawn : importers::listed_models(rest, actor)) {
        if (drawn.path != importers::DrawPath::MeshList) {
            const std::shared_ptr<const ModelDraws> draws = model_draws(drawn.asset);
            for (const ModelDraws::Draw& d : draws->draws) {
                fn(d.material, [&] { return draws->row(drawn.path, drawn.asset, d, *table).value_or(codecs::ShadersetRowKey{}); });
            }
            continue;
        }
        // A mesh list's material is read through its scene's own row.
        for (const u64 material : drawn_materials(drawn)) {
            fn(material, [&] {
                const std::optional<codecs::ShadersetRowKey> row = mesh_list_row(drawn.asset, material);
                return row ? *row : material_row(material, rest).value_or(codecs::ShadersetRowKey{});
            });
        }
    }
}

bool EditorController::has_static_instance_table() const { return cached_static_table(*this)->table.has_value(); }

std::optional<codecs::MaterialResource> EditorController::edited_material(u64 material, const codecs::MaterialFamily* family) const {
    if (const model::Resource* converted = named_resource(document(), model::ResourceKind::Material, material)) {
        const auto* body = std::get_if<model::MaterialBody>(&converted->body);
        return body ? converted_resource(document(), *body, family) : std::nullopt;
    }
    const std::shared_ptr<const std::vector<u8>> bytes = stock_material(material);
    std::optional<codecs::MaterialResource> res = bytes ? decode_material(*bytes) : std::nullopt;
    if (!res) return std::nullopt;
    if (const model::MaterialEditBody* edit = edit_body(document(), material)) {
        codecs::MaterialResource edited = *res;
        if (codecs::apply_material_params(edited, edit->params).ok()) return edited;
    }
    return res;
}

EditorController::MaterialSwatch EditorController::material_swatch(u64 material) const {
    MaterialSwatch swatch;
    if (!session_.is_open()) return swatch;
    check_material_cache();
    const std::optional<codecs::ShadersetRowKey> row = material_row(material);
    if (!row) return swatch;
    const codecs::MaterialFamily* family = codecs::material_family(row->shaderset, row->element);
    const std::optional<codecs::MaterialResource> res = edited_material(material, family);
    if (!res) return swatch;
    codecs::ColourUse use{};
    const std::vector<codecs::ShaderInputInfo> inputs = row_inputs(*row, use);
    for (const codecs::ShaderInputInfo& input : inputs) {
        if (input.role != codecs::InputRole::Albedo) continue;
        if (const Result<codecs::TintBase> map = codecs::tint_base_texture(*res, input); map.has_value()) swatch.texture = map.value().texture;
        if (swatch.texture != 0) break;
    }
    const std::vector<codecs::PropertyInfo> properties = codecs::material_properties(*res, family);
    const auto set_by = [&](const codecs::RouteChoice& route) -> std::optional<std::array<f32, 3>> {
        if (route.route != codecs::Route::Handle) return std::nullopt;
        const auto p = std::ranges::find(properties, route.handle_or_input, &codecs::PropertyInfo::name);
        return p != properties.end() ? std::optional(std::array<f32, 3>{p->value[0], p->value[1], p->value[2]}) : std::nullopt;
    };
    const codecs::MaterialRoutes routes = codecs::material_routes(*res, family, inputs, use);
    swatch.colour = set_by(routes.colour);
    if (swatch.texture == 0 && !swatch.colour) swatch.colour = set_by(routes.glow_colour);
    return swatch;
}

std::vector<EditorController::PanelMaterial> EditorController::panel_materials(std::span<const ActorId> ids) const {
    return std::move(panel_materials_by_actor(ids).materials);
}

EditorController::MaterialFiles EditorController::unread_material_files(std::span<const ActorId> ids) const {
    MaterialFiles unread;
    if (!session_.is_open()) return unread;
    check_material_cache();
    if (!cached_static_table(*this)->table) return unread;
    unread.level = material_cache_level_;
    std::unordered_set<u64>  materials, stock, shadersets;
    const codecs::RestModels rest(document());
    for (const ActorId id : ids) {
        const model::Actor* actor = model::find_actor(document(), id);
        if (actor == nullptr) continue;
        for_each_drawn_material(*actor, rest, [&](u64 material, const std::function<codecs::ShadersetRowKey()>& row) {
            if (material == 0 || material == ~u64{0} || !materials.insert(material).second) return;
            const u64 shaderset = row().shaderset;
            if (shadersets.insert(shaderset).second)
                if (std::optional<std::filesystem::path> path = unread_shaderset(shaderset)) unread.files.push_back({shaderset, true, std::move(*path), {}});
            const u64 key = stock_key_of(material);
            if (!stock_materials_.contains(key) && stock.insert(key).second)
                if (std::optional<std::filesystem::path> path = material_sources_->materials.file_of(Symbol64{key})) unread.files.push_back({key, false, std::move(*path), {}});
        });
    }
    return unread;
}

EditorController::MaterialFiles EditorController::read_material_files(MaterialFiles unread) {
    for (MaterialFiles::File& file : unread.files) {
        std::vector<u8> bytes;
        if (read_game_file(file.path, bytes)) file.bytes = std::move(bytes);
    }
    return unread;
}

void EditorController::keep_material_files(MaterialFiles read) const {
    if (!session_.is_open()) return;
    check_material_cache();
    if (read.level != material_cache_level_) return;
    for (MaterialFiles::File& file : read.files) {
        if (!file.bytes) continue;
        if (file.shaderset) keep_shaderset(file.key, std::move(*file.bytes));
        else stock_materials_.try_emplace(file.key, std::make_shared<const std::vector<u8>>(std::move(*file.bytes)));
    }
}

EditorController::PanelMaterialsByActor EditorController::panel_materials_by_actor(std::span<const ActorId> ids) const {
    PanelMaterialsByActor result;
    std::vector<PanelMaterial>& out = result.materials;
    result.of_actor.resize(ids.size());
    result.far_of_actor.resize(ids.size());
    if (!session_.is_open()) return result;
    check_material_cache();
    if (!cached_static_table(*this)->table) return result;
    std::vector<std::size_t>* actor_entries = nullptr;
    std::unordered_map<u64, std::size_t> entry_of;
    const auto add_user = [&out, &actor_entries, &entry_of](u64 material, std::vector<u64>& counted, const auto& row) {
        if (material == 0 || material == ~u64{0} || std::find(counted.begin(), counted.end(), material) != counted.end()) return;
        counted.push_back(material);
        const auto [entry, fresh] = entry_of.try_emplace(material, out.size());
        if (fresh) {
            PanelMaterial added;
            added.ref.stock = material;
            added.row = row();
            out.push_back(std::move(added));
        }
        ++out[entry->second].selected_users;
        actor_entries->push_back(entry->second);
    };
    const auto import_users = [&](ResourceId material) {
        std::size_t users = 0;
        for (const model::Actor& actor : document().actors) {
            const DrawnImport drawn = drawn_import(document(), actor);
            const auto*       mesh = drawn.mesh != nullptr ? std::get_if<model::MeshBody>(&drawn.mesh->body) : nullptr;
            if (mesh && std::any_of(mesh->submeshes.begin(), mesh->submeshes.end(), [&](const model::MeshSubmesh& s) { return s.material == material; })) ++users;
        }
        return users;
    };
    const codecs::RestModels rest(document());
    for (std::size_t k = 0; k < ids.size(); ++k) {
        actor_entries = &result.of_actor[k];
        const model::Actor* actor = model::find_actor(document(), ids[k]);
        if (actor == nullptr) continue;
        std::vector<u64> counted;
        for_each_drawn_material(*actor, rest, [&](u64 material, const std::function<codecs::ShadersetRowKey()>& row) {
            add_user(material, counted, row);
        });
        if (drawn_import(document(), *actor).mesh != nullptr) continue;
        std::unordered_set<u64> up_close;
        for (const importers::DrawnModel& drawn : importers::listed_models(rest, *actor)) {
            if (drawn.path == importers::DrawPath::MeshList) {
                for (const u64 material : drawn_materials(drawn)) up_close.insert(material);
            } else {
                for (const ModelDraws::Draw& d : model_draws(drawn.asset)->draws)
                    if (!d.distant) up_close.insert(d.material);
            }
        }
        for (const std::size_t entry : result.of_actor[k])
            if (!up_close.contains(out[entry].ref.stock)) result.far_of_actor[k].push_back(entry);
    }
    const std::unordered_map<u64, std::size_t> all_users = all_material_users(rest);
    const auto users_of = [&all_users](u64 material) {
        const auto found = all_users.find(material);
        return found != all_users.end() ? found->second : std::size_t{0};
    };
    for (PanelMaterial& p : out) {
        p.name = material_display_name(p.ref.stock);
        const codecs::MaterialFamily* family = codecs::material_family(p.row.shaderset, p.row.element);
        codecs::ColourUse use{};
        p.inputs = row_inputs(p.row, use);
        // A converted or imported material is a Document body, read back through its row's family; the stock
        // bytes are not needed, so an import (no stock material at all) gets the same rows a stock one does.
        if (const model::Resource* converted = named_resource(document(), model::ResourceKind::Material, p.ref.stock)) {
            p.ref.document = converted->id;
            const auto* body = std::get_if<model::MaterialBody>(&converted->body);
            const bool imported = body != nullptr && !body->converted_from;
            p.users = imported ? import_users(converted->id) : users_of(p.ref.stock);
            const std::optional<codecs::MaterialResource> authored = body ? converted_resource(document(), *body, family) : std::nullopt;
            if (!authored) {
                p.locked = "This converted material can't be read back for the row its props draw, so it can't be edited. Use Undo "
                           "to go back to the game's own material.";
                continue;
            }
            p.routes = codecs::material_routes(*authored, family, p.inputs, use);
            p.dynamic = codecs::material_is_dynamic(*authored);
            p.edited = body->params;
            // An import's colour is its own file's, not a stock one's: there is nothing for Reset to return it to.
            if (!imported && p.routes.colour.route == codecs::Route::Handle && is_base_colour(p.routes.colour.handle_or_input) &&
                !same_colour(body->bakecolor, converted_base_colour(*body))) {
                p.edited.push_back({p.routes.colour.handle_or_input, 3, {body->bakecolor.x, body->bakecolor.y, body->bakecolor.z, 0.f}});
            }
            p.properties = codecs::material_properties(*authored, family);
            p.emission = codecs::material_emission(*authored);
            continue;
        }
        p.users = users_of(p.ref.stock);
        const std::shared_ptr<const std::vector<u8>> bytes = stock_material(p.ref.stock);
        std::optional<codecs::MaterialResource> res = bytes ? decode_material(*bytes) : std::nullopt;
        if (!res) {
            p.locked = "This material is not in the game files this editor reads, so it can't be edited.";
            continue;
        }
        p.routes = codecs::material_routes(*res, family, p.inputs, use);
        p.dynamic = codecs::material_is_dynamic(*res);
        ResourceId edit_id{};
        if (const model::MaterialEditBody* edit = edit_body(document(), p.ref.stock, &edit_id)) {
            p.ref.document = edit_id;
            p.edited = edit->params;
            p.tints = edit->texture_tints;
            if (Result<model::MaterialEditBody> carried = detail::carried_edit(*this, *edit, p.ref.stock, *bytes, sha_of(*bytes)); !carried.has_value()) {
                p.locked = carried.diagnostics().front().message;
            }
            codecs::MaterialResource edited = *res;
            if (codecs::apply_material_params(edited, edit->params).ok()) res = std::move(edited);
        }
        p.properties = codecs::material_properties(*res, family);
        p.emission = codecs::material_emission(*res);
    }
    return result;
}

void EditorController::begin_material_edit() {
    u64 x = ++material_edit_serial_ + 0x4D41'5450'3341'0000ull;   // "MATP3A"
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    material_edit_key_ = CommandId{(x ^ (x >> 31)) | 1};
}

void EditorController::end_material_edit() noexcept {
    material_edit_key_ = {};
    if (!std::exchange(content_change_held_, false)) return;
    ++scene_revision_;
    ++content_revision_;
    note_document_edited();
}

Status EditorController::write_material_edit(u64 stock, std::optional<model::MaterialEditBody> next, CommandId key,
                                             const std::string& label) {
    ResourceId id{};
    const model::MaterialEditBody* current = edit_body(document(), stock, &id);
    // A per-prop copy stays, empty or not: a derived model draws it by name.
    if (next && empty_edit(*next) && static_cast<u64>(next->base) == stock) next.reset();
    if (current == nullptr) {
        if (!next) return {};
        return apply_grouped(persist::author_resource_add(document(), model::ResourceKind::MaterialEdit, static_cast<ResourceNameHash>(stock),
                                                          model::ModelFragment{std::move(*next)}, label),
                             key, label, "material edit");
    }
    if (next && same_edit(*next, *current)) return {};
    // Same base, new stamp: carried_edit moved it onto the game's new version (a Rebase changes the base too).
    const bool carried_over = next && next->base == current->base && next->base_sha != current->base_sha;
    persist::ResourceChange change{id, std::nullopt};
    if (next) change.after = model::ModelFragment{std::move(*next)};
    Status written = apply_grouped(persist::author_resource_set(document(), std::span(&change, 1), label), key, label, "material edit");
    if (carried_over && written.ok()) written.add(detail::carried_notice(*this, stock));
    return written;
}

Status EditorController::set_material_param(const codecs::MaterialRef& ref, codecs::EditScope scope, Symbol64 handle,
                                            std::array<f32, 4> linear) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    if (const model::Resource* converted = named_resource(document(), model::ResourceKind::Material, ref.stock);
        converted != nullptr && (scope != codecs::EditScope::OnlySelected || !only_selected_refusal(ref, selection().actors()).ok())) {
        return set_converted_param(*converted, scope, handle, linear);
    }
    if (scope == codecs::EditScope::OnlySelected) {
        return edit_selected_copies(ref, value_step("Change", stock_material(ref.stock).get(), handle),
                                    [&](const codecs::MaterialRef& copy) { return set_material_param(copy, codecs::EditScope::Everywhere, handle, linear); });
    }
    check_material_cache();
    const std::shared_ptr<const std::vector<u8>> bytes = stock_material(ref.stock);
    const std::optional<codecs::MaterialResource> res = bytes ? decode_material(*bytes) : std::nullopt;
    if (!res) return blocked("MAT.STOCK.MISSING", "This material is not in the game files this editor reads, so it can't be edited.");
    const std::array<u8, 32> sha = sha_of(*bytes);
    const model::MaterialEditBody* current = edit_body(document(), ref.stock);
    Result<model::MaterialEditBody> carried = current != nullptr ? detail::carried_edit(*this, *current, ref.stock, *bytes, sha)
                                                                  : Result<model::MaterialEditBody>(model::MaterialEditBody{Symbol64{ref.stock}, sha, {}, {}, {}, {}});
    if (!carried.has_value()) return Status(std::vector<Diagnostic>(carried.diagnostics().begin(), carried.diagnostics().end()));
    model::MaterialEditBody next = std::move(carried.value());
    const std::optional<std::array<f32, 4>> stock_value = codecs::read_param(*res, handle);
    const std::vector<codecs::PropertyInfo> properties = codecs::material_properties(*res, nullptr);
    const auto property = std::find_if(properties.begin(), properties.end(), [&](const codecs::PropertyInfo& p) { return p.name == handle; });
    if (!stock_value || property == properties.end()) {
        return blocked("MAT.PARAM.UNKNOWN", "This material has no such property, so it can't be changed.");
    }
    model::MaterialParam param{handle, property->count, {}};
    std::copy_n(linear.begin(), param.count, param.value.begin());
    const bool stock_equal = std::memcmp(param.value.data(), stock_value->data(), sizeof(f32) * param.count) == 0;
    std::erase_if(next.params, [&](const model::MaterialParam& p) { return p.name == handle; });
    if (!stock_equal) {
        next.params.push_back(param);
        std::ranges::sort(next.params, [](const model::MaterialParam& a, const model::MaterialParam& b) { return before_signed(a.name, b.name); });
    }
    codecs::MaterialResource trial = *res;
    if (Status applied = codecs::apply_material_params(trial, next.params); !applied.ok()) {
        for (const Diagnostic& d : applied.diagnostics()) issues_.push_back({d.severity, d.code, d.message, {}});
        return applied;
    }
    return write_material_edit(ref.stock, std::move(next), material_edit_key_, value_step("Change", &*property));
}

model::MaterialBody EditorController::merge_reimported_body(const model::Resource& now, model::MaterialBody file) const {
    const auto* body = std::get_if<model::MaterialBody>(&now.body);
    if (body == nullptr) return file;
    file.label = body->label;
    file.look = body->look;   // a body fact, set when the body was made (N1)
    file.converted_from = body->converted_from;
    file.converted_from_sha = body->converted_from_sha;
    file.user_edited = body->user_edited;
    std::vector<codecs::PropertyInfo> properties;
    const std::optional<codecs::ShadersetRowKey> row = material_row(static_cast<u64>(now.name));
    const codecs::MaterialFamily* family = row ? codecs::material_family(row->shaderset, row->element) : nullptr;
    if (const std::optional<codecs::MaterialResource> authored = converted_resource(document(), *body, family)) {
        properties = codecs::material_properties(*authored, family);
    }
    for (const EditedSocket& socket : body->user_edited) {
        if (socket == "colour") {
            file.bakecolor = body->bakecolor;
        } else if (socket == "pass") {
            file.blendmode = body->blendmode;
            file.mattype = body->mattype;
            file.flags = (body->flags & ~0x200u) | (file.flags & 0x200u);
        } else if (socket == "base") {
            file.shaderset = body->shaderset;
        } else if (socket.key() && socket.key()->kind == SocketKeyKind::Tex) {
            const u64 input = socket.key()->value;
            std::erase_if(file.bindings, [&](const model::TextureBinding& t) { return static_cast<u64>(t.input_name) == input; });
            std::erase_if(file.stock_textures, [&](const auto& t) { return static_cast<u64>(t.first) == input; });
            for (const model::TextureBinding& t : body->bindings) {
                if (static_cast<u64>(t.input_name) == input) file.bindings.push_back(t);
            }
            for (const auto& t : body->stock_textures) {
                if (static_cast<u64>(t.first) == input) file.stock_textures.push_back(t);
            }
            if (!file.bindings.empty() || !file.stock_textures.empty()) file.flags |= 0x200u;
        } else {
            for (const codecs::PropertyInfo& p : properties) {
                if (socket_id_of(p.label, p.name) != socket) continue;
                std::erase_if(file.params, [&](const model::MaterialParam& q) { return q.name == p.name; });
                for (const model::MaterialParam& q : body->params) {
                    if (q.name == p.name) file.params.push_back(q);
                }
                drop_scalar_twins(file, p.label, properties, p.name);
            }
        }
    }
    std::ranges::sort(file.params, [](const model::MaterialParam& a, const model::MaterialParam& b) { return before_signed(a.name, b.name); });
    return file;
}

Status EditorController::set_converted_param(const model::Resource& converted, codecs::EditScope scope, Symbol64 handle,
                                             std::optional<std::array<f32, 4>> linear) {
    // One resource every prop drawing it reads: the callers give the selection its own copy first when it can have one.
    const bool widened = scope != codecs::EditScope::Everywhere;
    if (widened && g_mutant_converted_scope_refused) {
        return blocked("MAT.CONVERTED.SCOPE", "A converted material is shared by every prop that uses it. Choose Everywhere to change it.");
    }
    const auto* body = std::get_if<model::MaterialBody>(&converted.body);
    const std::optional<codecs::ShadersetRowKey> row = material_row(static_cast<u64>(converted.name));
    const codecs::MaterialFamily* family = row ? codecs::material_family(row->shaderset, row->element) : nullptr;
    const std::optional<codecs::MaterialResource> authored = body ? converted_resource(document(), *body, family) : std::nullopt;
    if (!authored) {
        return blocked("MAT.CONVERTED.UNREADABLE", "This converted material can't be read back for the row its props draw, so it can't be edited.");
    }
    model::MaterialBody next = *body;
    const std::vector<codecs::PropertyInfo> properties = codecs::material_properties(*authored, family);
    const auto property = std::ranges::find_if(properties, [&](const codecs::PropertyInfo& p) { return p.name == handle; });
    // The export authors a body's base colour from bakecolor and refuses it as a param.
    const bool colour = is_base_colour(handle) && !g_mutant_body_colour_to_params;
    if (colour) {
        next.bakecolor = linear ? Vec4{(*linear)[0], (*linear)[1], (*linear)[2], 1.f} : converted_base_colour(*body);
    }
    std::erase_if(next.params, [&](const model::MaterialParam& p) { return p.name == handle; });
    if (linear && !colour) {
        if (property == properties.end()) return blocked("MAT.PARAM.UNKNOWN", "This material has no such property, so it can't be changed.");
        model::MaterialParam param{handle, property->count, {}};
        std::copy_n(linear->begin(), param.count, param.value.begin());
        next.params.push_back(param);
    }
    const std::string_view property_label = colour ? std::string_view("Colour") : property != properties.end() ? std::string_view(property->label) : std::string_view();
    if (linear) drop_scalar_twins(next, property_label, properties, handle);
    mark_edited(next.user_edited, socket_id_of(property_label, handle), linear.has_value());
    if (codecs::g_mutant_look_from_scalars) next.look = model::legacy_body_look(next);
    std::ranges::sort(next.params, [](const model::MaterialParam& a, const model::MaterialParam& b) { return before_signed(a.name, b.name); });
    const auto same_param = [](const model::MaterialParam& a, const model::MaterialParam& b) {
        return a.name == b.name && a.count == b.count && std::memcmp(a.value.data(), b.value.data(), sizeof(f32) * a.count) == 0;
    };
    if (std::ranges::equal(next.params, body->params, same_param) && same_colour(next.bakecolor, body->bakecolor) &&
        next.scalar_params == body->scalar_params && next.user_edited == body->user_edited) {
        return {};
    }
    const std::string label = value_step(linear ? "Change" : "Reset", property != properties.end() ? &*property : nullptr);
    // ER-15: the copy and the edit are one undo entry, and a refused edit takes the copy back out.
    std::optional<MaterialAction> step;
    if (!material_edit_open()) step.emplace(*this, label);
    const Result<EditableMaterial> target = take_editable(*this, converted.id, label);
    if (!target.has_value()) return Status(std::vector<Diagnostic>(target.diagnostics().begin(), target.diagnostics().end()));
    const Result<ResourceId> written_to = write_target(*this, target.value());
    if (!written_to.has_value()) return Status(std::vector<Diagnostic>(written_to.diagnostics().begin(), written_to.diagnostics().end()));
    persist::ResourceChange change{written_to.value(), model::ModelFragment{std::move(next)}};
    Status status = apply_grouped(persist::author_resource_set(document(), std::span(&change, 1), label), material_edit_key_, label, "material edit");
    if (!status.ok()) return status;
    if (step) step->commit();
    for (const Diagnostic& d : target.value().notice().diagnostics()) status.add(d);
    if (widened && status.ok()) {
        status.add({Severity::Info, "MAT.CONVERTED.SCOPE",
                    "A converted material is shared by every prop that uses it, so the change applies everywhere it is drawn.", {}, {}});
    }
    return status;
}

std::optional<std::vector<u8>> EditorController::document_material_bytes(ResourceId material) const {
    const model::Resource* r = model::find_resource(document(), material);
    const auto* body = r != nullptr ? std::get_if<model::MaterialBody>(&r->body) : nullptr;
    if (body == nullptr) return std::nullopt;
    const std::optional<codecs::ShadersetRowKey> row = material_row(static_cast<u64>(r->name));
    return authored_body(document(), *body, row ? codecs::material_family(row->shaderset, row->element) : nullptr);
}

Vec4 EditorController::converted_base_colour(const model::MaterialBody& body) const {
    const std::shared_ptr<const std::vector<u8>> bytes = body.converted_from ? stock_material(static_cast<u64>(*body.converted_from)) : nullptr;
    const std::optional<codecs::MaterialResource> stock = bytes ? decode_material(*bytes) : std::nullopt;
    const std::optional<std::array<f32, 4>> tint = stock ? codecs::read_param(*stock, rad_hash("layer0.basecolor.tint")) : std::nullopt;
    return tint ? Vec4{(*tint)[0], (*tint)[1], (*tint)[2], 1.f} : Vec4{1.f, 1.f, 1.f, 1.f};
}

Status EditorController::reset_material_param(const codecs::MaterialRef& ref, codecs::EditScope scope, Symbol64 handle) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    if (const model::Resource* converted = named_resource(document(), model::ResourceKind::Material, ref.stock);
        converted != nullptr && (scope != codecs::EditScope::OnlySelected || !only_selected_refusal(ref, selection().actors()).ok())) {
        return set_converted_param(*converted, scope, handle, std::nullopt);
    }
    if (scope == codecs::EditScope::OnlySelected) {
        return edit_selected_copies(ref, value_step("Reset", stock_material(ref.stock).get(), handle),
                                    [&](const codecs::MaterialRef& copy) { return reset_material_param(copy, codecs::EditScope::Everywhere, handle); });
    }
    const model::MaterialEditBody* current = edit_body(document(), ref.stock);
    if (current == nullptr) return {};
    model::MaterialEditBody next = *current;
    if (std::erase_if(next.params, [&](const model::MaterialParam& p) { return p.name == handle; }) == 0) return {};
    return write_material_edit(ref.stock, std::move(next), material_edit_key_, value_step("Reset", stock_material(ref.stock).get(), handle));
}

Status EditorController::reset_material(const codecs::MaterialRef& ref, codecs::EditScope scope) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    if (named_resource(document(), model::ResourceKind::Material, ref.stock) != nullptr) {
        return blocked("MAT.CONVERTED.RESET", "A converted material goes back to the game's own material with Undo; Reset on a "
                                              "property returns that property to its converted value.");
    }
    if (scope == codecs::EditScope::OnlySelected) {
        return edit_selected_copies(ref, "Reset material", [&](const codecs::MaterialRef& copy) { return reset_material(copy, codecs::EditScope::Everywhere); });
    }
    ResourceId id{};
    const model::MaterialEditBody* current = edit_body(document(), ref.stock, &id);
    if (current == nullptr) return {};
    std::vector<persist::ResourceChange> changes{{id, std::nullopt}};
    // A per-prop copy goes back to its game material but stays: a derived model draws it by name.
    if (static_cast<u64>(current->base) != ref.stock) {
        if (empty_edit(*current)) return {};
        model::MaterialEditBody reset{current->base, current->base_sha, {}, {}, {}, {}};
        reset.label = current->label;
        changes.front().after = model::ModelFragment{std::move(reset)};
    }
    for (const model::TextureBinding& b : current->textures) {
        const bool listed = std::any_of(changes.begin(), changes.end(), [&](const persist::ResourceChange& c) { return c.id == b.texture; });
        if (!listed && !texture_bound_elsewhere(b.texture, id)) changes.push_back({b.texture, std::nullopt});
    }
    return apply_grouped(persist::author_resource_set(document(), changes, "Reset material"), material_edit_key_, "Reset material", "material reset");
}

Result<EditorController::TintTarget> EditorController::texture_tint_target(const codecs::MaterialRef& ref, Symbol64 input) const {
    using Out = Result<TintTarget>;
    const auto refusal = [](std::string code, std::string message) {
        return Out(std::vector<Diagnostic>{{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
    };
    if (!session_.is_open()) return refusal("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    check_material_cache();
    if (const model::Resource* own = detail::g_slots_mutant_refuse_converted ? nullptr : named_resource(document(), model::ResourceKind::Material, ref.stock)) {
        // A Document material's slot tints from the game map it carries (by key, or through a marked copy of it), or
        // from the user's own map itself.
        const auto* body = std::get_if<model::MaterialBody>(&own->body);
        u64 base = 0;
        if (body != nullptr) {
            for (const auto& [slot, texture] : body->stock_textures)
                if (slot == input) base = static_cast<u64>(texture);
            for (const model::TextureBinding& b : body->bindings) {
                const model::Resource* texture = b.input_name == input ? model::find_resource(document(), b.texture) : nullptr;
                if (texture == nullptr) continue;
                const model::DerivedMark* mark = model::find_derived_mark(document(), model::ResourceKind::Texture, texture->name);
                base = mark != nullptr ? mark->stock_name : static_cast<u64>(texture->name);
            }
        }
        if (base == 0) {
            return refusal("MAT.TINT.EMPTY_SLOT", "This slot has no map to tint. Give it one with Replace or Use map texture, then tint it.");
        }
        std::array<u8, 32> sha{};
        if (render::TextureBlobs blobs; material_sources_->textures.fetch(Symbol64{base}, blobs)) {
            std::vector<u8> whole = blobs.resource;
            whole.insert(whole.end(), blobs.sidecar.begin(), blobs.sidecar.end());
            sha = sha_of(whole);
        }
        return Out(TintTarget{ref.stock, input, base, codecs::TintBaseSource{}, sha});
    }
    const std::shared_ptr<const std::vector<u8>> bytes = stock_material(ref.stock);
    const std::optional<codecs::MaterialResource> res = bytes ? decode_material(*bytes) : std::nullopt;
    if (!res) return refusal("MAT.STOCK.MISSING", "This material is not in the game files this editor reads, so it can't be edited.");
    const std::optional<codecs::ShadersetRowKey> row = material_row(ref.stock);
    if (!row) return refusal("MAT.TINT.NO_ROW", "No static prop in this level draws this material, so its texture can't be tinted here.");
    codecs::ColourUse use{};
    const std::vector<codecs::ShaderInputInfo> inputs = row_inputs(*row, use);
    const auto info = std::find_if(inputs.begin(), inputs.end(), [&](const codecs::ShaderInputInfo& i) { return i.name == input; });
    if (info == inputs.end()) return refusal("MAT.TINT.NO_INPUT", "This material's shader has no such texture slot.");
    Result<codecs::TintBase> base = codecs::tint_base_texture(*res, *info);
    if (!base.has_value()) return Out(std::vector<Diagnostic>(base.diagnostics().begin(), base.diagnostics().end()));
    render::TextureBlobs blobs;
    if (!material_sources_->textures.fetch(Symbol64{base.value().texture}, blobs)) {
        return refusal("TEX.DECODE.MISSING", "The texture to tint is not in the game files this editor reads.");
    }
    std::vector<u8> whole = blobs.resource;
    whole.insert(whole.end(), blobs.sidecar.begin(), blobs.sidecar.end());
    return Out(TintTarget{ref.stock, input, base.value().texture, base.value().source, sha_of(whole)});
}

namespace {

const model::TextureBody* document_texture(const model::Document& doc, u64 name) {
    const model::Resource* r = named_resource(doc, model::ResourceKind::Texture, name);
    return r != nullptr ? std::get_if<model::TextureBody>(&r->body) : nullptr;
}

// A Document texture's pixels at one mip: its format and size as well as its blocks, as the old text key held.
model::Sha256 document_mip_key(u32 dxgi_format, const model::TextureMip& mip) {
    std::vector<u8> keyed(mip.blocks.begin(), mip.blocks.end());
    for (const u32 v : {dxgi_format, mip.width, mip.height}) {
        for (int shift = 0; shift < 32; shift += 8) keyed.push_back(static_cast<u8>(v >> shift));
    }
    return sha_of(keyed);
}

// A shaderset row's vertex inputs, or why there are none: MAT.CONVERT.SHADERSET when the file is not in the game files,
// else what parsing it said.
using InputSignature = Result<std::vector<codecs::VertexInputElement>>;

struct ShadersetRowHash {
    std::size_t operator()(const std::pair<u64, u32>& row) const noexcept {
        return std::hash<u64>{}(row.first ^ (u64{row.second} * 0x9E3779B97F4A7C15ull));
    }
};

// FWR-175: a shaderset row's vertex-input signature, fetched and parsed once per (shaderset, element) while a level is
// open, since the corpus's shaderset files do not change under an open level. The picker's gate and every convert offer
// read it. A level switch or reload is a new stack serial and document generation, and a corpus change a new corpus path.
struct InputSignatures {
    const EditorController*                                                   owner{};
    u64                                                                       stack{}, document{};
    std::filesystem::path::string_type                                        corpus;
    std::unordered_map<std::pair<u64, u32>, InputSignature, ShadersetRowHash> by_row;
};

InputSignatures& input_signatures(const EditorController& c) {
    thread_local InputSignatures memo;
    static const std::filesystem::path::string_type no_corpus;
    const bool keep_levels = detail::g_mutant_signature_memo_keeps_levels;
    const u64 stack = keep_levels ? 0 : c.session().commands().serial();
    const u64 document = keep_levels ? 0 : c.document_generation();
    const std::filesystem::path::string_type& corpus = detail::g_mutant_signature_memo_keeps_corpus ? no_corpus : c.session().corpus().native();
    if (memo.owner != &c || memo.stack != stack || memo.document != document || memo.corpus != corpus) {
        memo.owner = &c;
        memo.stack = stack;
        memo.document = document;
        memo.corpus = corpus;
        memo.by_row.clear();
    }
    return memo;
}

const InputSignature& input_signature(InputSignatures& memo, const EditorController& c, u64 shaderset, u32 element) {
    const std::pair<u64, u32> row{shaderset, element};
    if (const auto hit = memo.by_row.find(row); hit != memo.by_row.end()) return hit->second;
    detail::g_input_signature_reads.fetch_add(1, std::memory_order_relaxed);
    std::vector<u8> bytes;
    InputSignature reads = c.shaderset_bytes(shaderset, bytes)
                               ? codecs::vs_input_signature(bytes, element)
                               : InputSignature(std::vector<Diagnostic>{
                                     {Severity::Blocking, "MAT.CONVERT.SHADERSET", "A shader this conversion needs is not in the game files this editor reads. Keep the game's own material, or check the game files in Settings.", {}, {}}});
    return memo.by_row.emplace(row, std::move(reads)).first->second;
}

}  // namespace

bool g_mutant_slot_key_hash_empty = false;   // test only (agent_textures key-hash-empty): a Document texture's pixels key is empty

Result<EditorController::SlotPixels> EditorController::slot_pixels(const codecs::MaterialRef& ref, Symbol64 input, u32 max_side) const {
    using Out = Result<SlotPixels>;
    if (!session_.is_open()) return Out(std::vector<Diagnostic>{{Severity::Blocking, "UI.EDIT.NO_LEVEL", "Open a level or project first.", {}, {}}});
    if (const model::MaterialEditBody* edit = edit_body(document(), ref.stock)) {
        for (const model::TextureBinding& b : edit->textures) {
            if (b.input_name != input) continue;
            const model::Resource*    r    = model::find_resource(document(), b.texture);
            const auto*               body = r != nullptr ? std::get_if<model::TextureBody>(&r->body) : nullptr;
            const model::TextureMip*  mip  = body != nullptr ? importers::body_mip(*body, max_side) : nullptr;
            if (mip == nullptr) break;
            return Out(SlotPixels{static_cast<u64>(r->name), {}, g_mutant_slot_key_hash_empty ? model::Sha256{} : document_mip_key(body->dxgi_format, *mip)});
        }
        for (const auto& [slot, map] : edit->stock_textures) {
            if (slot != input) continue;
            check_material_cache();
            render::TextureBlobs blobs;
            if (!material_sources_->textures.fetch(map, blobs)) break;
            std::vector<u8> whole = blobs.resource;
            whole.insert(whole.end(), blobs.sidecar.begin(), blobs.sidecar.end());
            return Out(SlotPixels{static_cast<u64>(map), {}, sha_of(whole)});
        }
    }
    const Result<TintTarget> target = texture_tint_target(ref, input);
    if (!target.has_value()) return Out(std::vector<Diagnostic>(target.diagnostics().begin(), target.diagnostics().end()));
    return Out(SlotPixels{target.value().base_texture, {}, target.value().base_sha});
}

Result<importers::DecodedMip> EditorController::decode_texture_mip(u64 texture, u32 max_side) const {
    using Out = Result<importers::DecodedMip>;
    if (!session_.is_open()) return Out(std::vector<Diagnostic>{{Severity::Blocking, "UI.EDIT.NO_LEVEL", "Open a level or project first.", {}, {}}});
    if (const model::TextureBody* body = document_texture(document(), texture)) return importers::decode_body_mip(*body, max_side);
    check_material_cache();
    render::TextureBlobs blobs;
    if (!material_sources_->textures.fetch(Symbol64{texture}, blobs)) {
        return Out(std::vector<Diagnostic>{{Severity::Blocking, "TEX.DECODE.MISSING", "The texture is not in the game files this editor reads.", {}, {}}});
    }
    const importers::PackfileFetch fetch = [this](u64 packfile, u32, std::vector<u8>& out) {
        return material_sources_->textures.fetch_packfile(Symbol64{packfile}, out);
    };
    return importers::decode_mip(blobs.resource, blobs.sidecar, fetch, max_side);
}

std::size_t EditorController::decode_texture_mips(std::span<const u64> textures, u32 max_side, std::chrono::steady_clock::time_point deadline,
                                                  const std::function<void(std::size_t, Result<importers::DecodedMip>)>& done) const {
    if (textures.empty()) return 0;
    if (!session_.is_open()) {
        for (std::size_t i = 0; i < textures.size(); ++i) done(i, Result<importers::DecodedMip>(std::vector<Diagnostic>{{Severity::Blocking, "UI.EDIT.NO_LEVEL", "Open a level or project first.", {}, {}}}));
        return textures.size();
    }
    check_material_cache();
    // Looked up here: the workers must not walk the Document.
    std::vector<const model::TextureBody*> bodies(textures.size());
    for (std::size_t i = 0; i < textures.size(); ++i) bodies[i] = document_texture(document(), textures[i]);
    // The texture sources are not thread-safe: workers take turns reading them and decode in parallel.
    std::mutex sources;
    const importers::PackfileFetch fetch = [this, &sources](u64 packfile, u32, std::vector<u8>& out) {
        const std::lock_guard lock(sources);
        return material_sources_->textures.fetch_packfile(Symbol64{packfile}, out);
    };
    std::atomic<std::size_t> next{0}, started{0};
    const auto work = [&] {
        for (std::size_t i = next++; i < textures.size(); i = next++) {
            if (std::chrono::steady_clock::now() >= deadline) return;
            ++started;
            if (bodies[i] != nullptr) {
                done(i, importers::decode_body_mip(*bodies[i], max_side));
                continue;
            }
            render::TextureBlobs blobs;
            bool found;
            {
                const std::lock_guard lock(sources);
                found = material_sources_->textures.fetch(Symbol64{textures[i]}, blobs);
            }
            if (!found) {
                done(i, Result<importers::DecodedMip>(std::vector<Diagnostic>{{Severity::Blocking, "TEX.DECODE.MISSING", "The texture is not in the game files this editor reads.", {}, {}}}));
                continue;
            }
            done(i, importers::decode_mip(blobs.resource, blobs.sidecar, fetch, max_side));
        }
    };
    const std::size_t workers = std::min<std::size_t>(textures.size(), std::max(1u, std::thread::hardware_concurrency()));
    std::vector<std::thread> pool;
    for (std::size_t w = 1; w < workers; ++w) pool.emplace_back(work);
    work();
    for (std::thread& t : pool) t.join();
    return started;
}

Status EditorController::apply_texture_tint(const codecs::MaterialRef& ref, codecs::EditScope scope, const TintTarget& target,
                                            Rgb linear, model::TintMode mode, model::TextureBody tinted, const model::HueShift& hue) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    if (scope == codecs::EditScope::OnlySelected) {
        return edit_selected_copies(ref, "Change colour", [&](const codecs::MaterialRef& copy) {
            TintTarget on_copy = target;
            on_copy.material = copy.stock;
            return apply_texture_tint(copy, codecs::EditScope::Everywhere, on_copy, linear, mode, tinted, hue);
        });
    }
    // The tinted map's name: the first free one under this map's tint prefix for the base.
    const auto tint_name = [&]() -> std::optional<u64> {
        const std::string map = edit_map_name();
        for (u32 n = 0;; ++n) {
            Result<keys::MapScopedKey> candidate = keys::map_scoped(map, "tex/tint/", foundation::HexKey(target.base_texture), "/" + std::to_string(n));
            if (!candidate.has_value()) return std::nullopt;
            const u64 hash = static_cast<u64>(candidate.value().hash);
            if (named_resource(document(), model::ResourceKind::Texture, hash) == nullptr) return hash;
        }
    };
    check_material_cache();
    if (const model::Resource* own = detail::g_slots_mutant_refuse_converted ? nullptr : named_resource(document(), model::ResourceKind::Material, ref.stock)) {
        render::TextureBlobs blobs;
        const bool game_base = material_sources_->textures.fetch(Symbol64{target.base_texture}, blobs);
        if (mode == model::TintMode::Multiply && linear == Rgb{1.f, 1.f, 1.f}) {
            // No tint: the slot goes back to the game map by its key; a map of the user's own is already untinted.
            return game_base ? use_map_texture(ref, codecs::EditScope::Everywhere, target.input, target.base_texture) : Status{};
        }
        const std::optional<u64> name = tint_name();
        if (!name) return blocked("TEX.TINT.NAME", "This map has no name to file the tinted texture under. Name the map first.");
        std::vector<model::DerivedMark> marks;
        if (Status s = detail::copy_mark(*this, model::ResourceKind::Texture, target.base_texture, model::ResourceKind::Texture, *name, marks); !s.ok()) {
            return s;
        }
        std::optional<model::DerivedMark> source;
        if (!marks.empty()) source = marks.front();
        return mated::bind_body_texture_marked(*this, own->id, target.input, *name, std::move(tinted), std::move(source), material_edit_key_);
    }
    const std::shared_ptr<const std::vector<u8>> bytes = stock_material(ref.stock);
    if (!bytes) return blocked("MAT.STOCK.MISSING", "This material is not in the game files this editor reads, so it can't be edited.");
    const std::array<u8, 32> sha = sha_of(*bytes);
    ResourceId edit_id{};
    const model::MaterialEditBody* current = edit_body(document(), ref.stock, &edit_id);
    Result<model::MaterialEditBody> carried = current != nullptr ? detail::carried_edit(*this, *current, ref.stock, *bytes, sha)
                                                                  : Result<model::MaterialEditBody>(model::MaterialEditBody{Symbol64{ref.stock}, sha, {}, {}, {}, {}});
    if (!carried.has_value()) return Status(std::vector<Diagnostic>(carried.diagnostics().begin(), carried.diagnostics().end()));
    model::MaterialEditBody next = std::move(carried.value());
    const bool carried_over = current != nullptr && current->base == next.base && current->base_sha != next.base_sha;
    const bool replaced = std::any_of(next.stock_textures.begin(), next.stock_textures.end(), [&](const auto& p) { return p.first == target.input; })
                          || (std::any_of(next.textures.begin(), next.textures.end(), [&](const model::TextureBinding& b) { return b.input_name == target.input; })
                              && std::none_of(next.texture_tints.begin(), next.texture_tints.end(), [&](const model::TextureTint& t) { return t.input == target.input; }));
    if (replaced) {
        return blocked("MAT.TINT.REPLACED", "This slot uses another texture now. Reset the slot to tint the material's own map.");
    }
    std::vector<persist::ResourceChange> removed;
    std::vector<ResourceNameHash>        replaced_tints;
    const bool was_tinted = std::any_of(next.texture_tints.begin(), next.texture_tints.end(), [&](const model::TextureTint& t) { return t.input == target.input; });
    for (const model::TextureBinding& b : next.textures) {
        if (b.input_name != target.input || !was_tinted) continue;
        removed.push_back({b.texture, std::nullopt});
        if (const model::Resource* old = model::find_resource(document(), b.texture)) replaced_tints.push_back(old->name);
    }
    std::erase_if(next.textures, [&](const model::TextureBinding& b) { return b.input_name == target.input; });
    std::erase_if(next.texture_tints, [&](const model::TextureTint& t) { return t.input == target.input; });

    const bool identity = mode == model::TintMode::Multiply && linear == Rgb{1.f, 1.f, 1.f};
    if (identity && !was_tinted) return {};
    const std::string label = identity ? "Reset colour" : "Change colour";
    const CommandId key = material_edit_key_ != CommandId{} ? material_edit_key_ : CommandId{0x4000'0000'0000'0000ull | ++paste_serial_};
    const std::size_t depth = session_.commands().undo_depth();
    const auto take_back = [&](Status failed) {
        if (session_.commands().undo_depth() != depth) session_.commands().undo();
        publish_changes();
        return failed;
    };
    if (!identity) {
        const std::optional<u64> name = tint_name();
        if (!name) return blocked("TEX.TINT.NAME", "This map has no name to file the tinted texture under. Name the map first.");
        const u64 texture_name = *name;
        std::vector<model::DerivedMark> marks;
        if (Status s = detail::copy_mark(*this, model::ResourceKind::Texture, target.base_texture, model::ResourceKind::Texture, texture_name, marks);
            !s.ok())
            return take_back(s);
        Status added = apply_grouped(persist::author_resource_add(document(), model::ResourceKind::Texture, static_cast<ResourceNameHash>(texture_name),
                                                                  model::ModelFragment{std::move(tinted)}, label),
                                     key, label, "texture tint");
        if (!added.ok()) return take_back(added);
        if (!marks.empty()) {
            Status marked = apply_grouped(Result<persist::AuthoredCommand>(persist::author_derived_marks(document(), marks, label)), key, label, "texture tint");
            if (!marked.ok()) return take_back(marked);
        }
        const model::Resource* texture = named_resource(document(), model::ResourceKind::Texture, texture_name);
        if (texture == nullptr) return take_back(blocked("TEX.TINT.ENCODE", "The tinted texture could not be added."));
        next.textures.push_back({target.input, texture->id});
        next.texture_tints.push_back({target.input, Symbol64{target.base_texture}, target.base_sha, linear, mode,
                                      mode == model::TintMode::HueShift ? hue : model::HueShift{}});
        std::ranges::sort(next.texture_tints, [](const model::TextureTint& a, const model::TextureTint& b) { return before_signed(a.input, b.input); });
    }
    Status written;
    if (current == nullptr) {
        written = write_material_edit(ref.stock, std::move(next), key, label);
    } else {
        std::vector<persist::ResourceChange> changes = std::move(removed);
        persist::ResourceChange edit{edit_id, std::nullopt};
        if (!empty_edit(next) || static_cast<u64>(next.base) != ref.stock) edit.after = model::ModelFragment{std::move(next)};
        const bool kept = edit.after.has_value();
        changes.insert(changes.begin(), std::move(edit));
        written = apply_grouped(persist::author_resource_set(document(), changes, label), key, label, "texture tint");
        if (carried_over && kept && written.ok()) written.add(detail::carried_notice(*this, ref.stock));
        for (const ResourceNameHash old : replaced_tints) {
            if (!written.ok() || model::find_derived_mark(document(), model::ResourceKind::Texture, old) == nullptr
                || named_resource(document(), model::ResourceKind::Texture, static_cast<u64>(old)) != nullptr)
                continue;
            const Status forgotten = apply_grouped(Result<persist::AuthoredCommand>(persist::author_forget_derived_mark(document(), model::ResourceKind::Texture, old, label)), key, label, "texture tint");
            if (!forgotten.ok()) return take_back(forgotten);
        }
    }
    return written.ok() ? written : take_back(written);
}

Status EditorController::set_material_texture_tint(std::span<const ActorId>, codecs::MaterialRef ref, codecs::EditScope scope, u64 input,
                                                   Rgb srgb) {
    Result<TintTarget> target = texture_tint_target(ref, Symbol64{input});
    if (!target.has_value()) return apply_authored(Result<persist::AuthoredCommand>(std::vector<Diagnostic>(target.diagnostics().begin(), target.diagnostics().end())), "texture tint");
    const model::TextureBody* own_map = document_texture(document(), target.value().base_texture);
    Result<importers::DecodedChain> chain = own_map != nullptr ? importers::decode_texture_body(*own_map)
                                                               : decode_stock_texture(material_sources_->textures, Symbol64{target.value().base_texture});
    if (!chain.has_value()) return apply_authored(Result<persist::AuthoredCommand>(std::vector<Diagnostic>(chain.diagnostics().begin(), chain.diagnostics().end())), "texture tint");
    const Rgb linear{srgb_to_linear(srgb.r), srgb_to_linear(srgb.g), srgb_to_linear(srgb.b)};
    const model::TintMode mode = importers::default_tint_mode(chain.value());
    model::TextureBody tinted;
    if (!(mode == model::TintMode::Multiply && linear == Rgb{1.f, 1.f, 1.f})) {
        Result<model::TextureBody> encoded = importers::tint_texture(chain.value(), chain.value().dxgi_format, linear, mode);
        if (!encoded.has_value()) return apply_authored(Result<persist::AuthoredCommand>(std::vector<Diagnostic>(encoded.diagnostics().begin(), encoded.diagnostics().end())), "texture tint");
        tinted = std::move(encoded.value());
    }
    return apply_texture_tint(ref, scope, target.value(), linear, mode, std::move(tinted));
}

bool g_hue_shift_from_tint = false;

void set_hue_shift_from_tint_mutant(bool on) { g_hue_shift_from_tint = on; }

Result<importers::DecodedChain> EditorController::decode_tint_base(const codecs::MaterialRef& ref, const TintTarget& target) const {
    if (!session_.is_open()) return Result<importers::DecodedChain>(std::vector<Diagnostic>{{Severity::Blocking, "UI.EDIT.NO_LEVEL", "Open a level or project first.", {}, {}}});
    if (g_hue_shift_from_tint) {
        if (const model::MaterialEditBody* edit = edit_body(document(), ref.stock, nullptr)) {
            for (const model::TextureBinding& b : edit->textures) {
                const model::Resource* tinted = b.input_name == target.input ? model::find_resource(document(), b.texture) : nullptr;
                if (const auto* body = tinted ? std::get_if<model::TextureBody>(&tinted->body) : nullptr) return importers::decode_texture_body(*body);
            }
        }
    }
    if (const model::TextureBody* own_map = document_texture(document(), target.base_texture)) return importers::decode_texture_body(*own_map);
    check_material_cache();
    return decode_stock_texture(material_sources_->textures, Symbol64{target.base_texture});
}

Status EditorController::set_material_texture_hue_shift(codecs::MaterialRef ref, codecs::EditScope scope, u64 input, Rgb picked_srgb,
                                                        const model::HueShift& hue) {
    const auto refused = [this](std::span<const Diagnostic> why) {
        return apply_authored(Result<persist::AuthoredCommand>(std::vector<Diagnostic>(why.begin(), why.end())), "texture hue shift");
    };
    Result<TintTarget> target = texture_tint_target(ref, Symbol64{input});
    if (!target.has_value()) return refused(target.diagnostics());
    Result<importers::DecodedChain> chain = decode_tint_base(ref, target.value());
    if (!chain.has_value()) return refused(chain.diagnostics());
    Result<model::TextureBody> encoded = importers::hue_shift_texture(chain.value(), chain.value().dxgi_format, hue);
    if (!encoded.has_value()) return refused(encoded.diagnostics());
    const Rgb linear{srgb_to_linear(picked_srgb.r), srgb_to_linear(picked_srgb.g), srgb_to_linear(picked_srgb.b)};
    return apply_texture_tint(ref, scope, target.value(), linear, model::TintMode::HueShift, std::move(encoded.value()), hue);
}

std::string EditorController::dropped_maps_sentence(const codecs::ConvertPlan& plan) {
    std::map<codecs::InputRole, std::size_t> by_role;
    for (const auto& [input, texture] : plan.dropped) ++by_role[codecs::shader_input_role(input)];
    std::vector<std::string> parts;
    for (const auto& [role, n] : by_role) {
        const char* what = role == codecs::InputRole::Normal    ? "bump"
                           : role == codecs::InputRole::Surface ? "surface"
                           : role == codecs::InputRole::Albedo  ? "colour"
                           : role == codecs::InputRole::Opacity ? "see-through"
                                                                : "other";
        parts.push_back(std::to_string(n) + " " + what + (n == 1 ? " map" : " maps"));
    }
    std::string maps;
    for (std::size_t i = 0; i < parts.size(); ++i) maps += (i == 0 ? "" : i + 1 == parts.size() ? " and " : ", ") + parts[i];
    return "It loses " + maps + " that way, so it will look flatter.";
}

struct EditorController::ConversionSetup {
    codecs::MaterialResource       stock;
    std::vector<std::size_t>       rows;   // into table.shadersets: the run rows that switch
    codecs::StaticInstanceResource table;
    Result<codecs::ConvertPlan>    plan;
};

Result<EditorController::ConversionSetup> EditorController::conversion_setup(const codecs::MaterialRef& ref, bool glow) const {
    const auto refused = [](std::string code, std::string message) {
        return Result<ConversionSetup>(std::vector<Diagnostic>{{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
    };
    check_material_cache();
    const std::shared_ptr<const std::vector<u8>> bytes = stock_material(ref.stock);
    const std::optional<codecs::MaterialResource> res = bytes ? decode_material(*bytes) : std::nullopt;
    if (!res) return refused("MAT.STOCK.MISSING", "This material is not in the game files this editor reads, so it can't be edited.");
    if (named_resource(document(), model::ResourceKind::Material, ref.stock) != nullptr) {
        return refused("MAT.CONVERTED", "This material is already colourable.");
    }
    if (edit_body(document(), ref.stock) != nullptr) {
        return refused("MAT.CONVERT.EDITED", "Reset your changes to this material first. Then it can be made colourable.");
    }
    const StaticTable table_held = cached_static_table(*this);
    const std::optional<codecs::StaticInstanceResource>& table = table_held->table;
    if (!table) return refused("UI.MATERIAL.NO_TABLE", "This level has no static-prop table, so its props' materials can't change here. Open a game level, or a map made from one.");
    // Only the run rows this material's draws index switch (N4: the set_prop_material table write, per row).
    std::vector<codecs::DrawVertexLayout> draws;
    std::vector<std::size_t> rows;   // into table->shadersets
    std::size_t shared_rows = 0, rowless = 0;
    for (const auto& asset : table->assets) {
        const std::shared_ptr<const ModelDraws> md = model_draws(asset.model);
        if (!md->draws_material(ref.stock)) continue;
        std::vector<u32> mine, others;
        for (const ModelDraws::Draw& d : md->draws) (d.material == ref.stock ? mine : others).push_back(d.shaderset_index);
        for (const ModelDraws::Draw& d : md->draws) {
            if (d.material != ref.stock) continue;
            const std::size_t at = std::size_t{asset.first_shaderset} + d.shaderset_index;
            const codecs::ShadersetRowKey row = d.shaderset_index < asset.shaderset_row_count && at < table->shadersets.size()
                                                    ? codecs::ShadersetRowKey{table->shadersets[at].key, static_cast<u32>(table->shadersets[at].value & 0xFFFFFFFFu)}
                                                    : codecs::ShadersetRowKey{};
            draws.push_back({asset.model, d.index, d.vertex_buffer < md->vertex_buffers.size() ? md->vertex_buffers[d.vertex_buffer] : std::vector<codecs::MeshVertexElement>{},
                             row});
        }
        for (const u32 index : mine) {
            if (index >= asset.shaderset_row_count || std::size_t{asset.first_shaderset} + index >= table->shadersets.size()) {
                ++rowless;
                continue;
            }
            if (std::find(others.begin(), others.end(), index) != others.end()) ++shared_rows;
            const std::size_t at = std::size_t{asset.first_shaderset} + index;
            if (std::find(rows.begin(), rows.end(), at) == rows.end()) rows.push_back(at);
        }
    }
    // FWR-185: a movable draws with its own model file's row, which no conversion can switch, so a material a movable
    // draws converts onto that row's family and its static rows switch to the same row.
    const std::size_t static_draws = draws.size();
    std::optional<codecs::ShadersetRowKey> movable_row;
    bool movable_unknown = false, movable_rows_differ = false;
    std::unordered_set<u64> movable_models;
    const codecs::RestModels rest(document());
    for (const model::Actor& actor : detail::g_mutant_census_drops_movables ? std::span<const model::Actor>{} : std::span(document().actors)) {
        for (const importers::DrawnModel& drawn : importers::listed_models(rest, actor)) {
            if (drawn.path != importers::DrawPath::InstanceModel || !movable_models.insert(drawn.asset).second) continue;
            const std::shared_ptr<const ModelDraws> md = model_draws(drawn.asset);
            for (const ModelDraws::Draw& d : md->draws) {
                if (d.material != ref.stock) continue;
                const std::optional<codecs::ShadersetRowKey> row = md->row(drawn.path, drawn.asset, d, *table_held);
                if (!row) continue;
                // ASM.MAT.ROWS's test: one material file fits two rows whose families lay out the same values.
                const codecs::MaterialFamily* f = codecs::material_family(row->shaderset, row->element);
                const codecs::MaterialFamily* first = movable_row ? codecs::material_family(movable_row->shaderset, movable_row->element) : f;
                movable_unknown = movable_unknown || f == nullptr;
                movable_rows_differ = movable_rows_differ || (f != nullptr && first != nullptr &&
                                                              (f->properties.size() != first->properties.size() || !std::ranges::equal(f->handles, first->handles)));
                if (!movable_row) movable_row = row;
                draws.push_back({drawn.asset, d.index, d.vertex_buffer < md->vertex_buffers.size() ? md->vertex_buffers[d.vertex_buffer] : std::vector<codecs::MeshVertexElement>{},
                                 *row});
            }
        }
    }
    std::size_t moving = 0;
    material_users(ref.stock, &moving);
    if (draws.empty()) return refused("MAT.CONVERT.NO_DRAWS", "The game draws this object in its own way, so this can't be changed. You can put a shape or a model of your own in its place.");
    const codecs::MaterialFamily* movable_family = movable_row ? codecs::material_family(movable_row->shaderset, movable_row->element) : nullptr;
    if (movable_row) {
        const bool static_capable = std::ranges::any_of(codecs::material_families(), [&](const codecs::MaterialFamily& f) { return &f == movable_family; });
        if (movable_rows_differ) {
            return refused("MAT.CONVERT.MOVABLE_ROW", "Moving props draw this material with shaders that lay out its values differently, and each keeps "
                                                      "the shader its own model names, so no one converted material fits them all. It was not converted.");
        }
        if (movable_unknown || movable_family == nullptr) {
            return refused("MAT.CONVERT.MOVABLE_ROW", "A moving prop draws this material with a shader this editor can't write a material for, and a "
                                                      "moving prop keeps the shader its own model names. It was not converted.");
        }
        if (static_draws > 0 && !static_capable) {
            return refused("MAT.CONVERT.MOVABLE_ROW", "Moving props draw this material with a shader only moving props can use, and static props draw "
                                                      "it too, so no one converted material fits both. It was not converted.");
        }
    }
    // The ruling routes CModelCR draws through their scene's +2888 rows, which the Document does not carry yet.
    if (moving > 0) {
        return refused("MAT.CONVERT.MOVING_PROPS", std::to_string(moving) + " moving or scripted props also draw this material. Their shader "
                                                   "rows live in their scene, which this editor can't switch yet, so it was not converted.");
    }
    if (shared_rows > 0 || rowless > 0) {
        return refused("MAT.CONVERT.SHARED_ROW", "A model draws this material and another one with the same shader row, so converting this one "
                                                 "alone would change the other too. It was not converted.");
    }
    codecs::ConvertRequest request{&*res, Symbol64{ref.stock}, sha_of(*bytes), glow, false, draws};
    const codecs::VsInputsOf vs_inputs = [this](const codecs::ShadersetRowKey& row) {
        return input_signature(input_signatures(*this), *this, row.shaderset, row.element);
    };
    const std::span<const codecs::MaterialFamily> families = movable_family != nullptr ? std::span(movable_family, 1) : codecs::material_families();
    Result<codecs::ConvertPlan> plan = codecs::plan_conversion(request, families, vs_inputs);
    if (plan.has_value() && movable_family != nullptr) {
        plan.value().sentence = static_draws == 0 ? "This keeps the shader the moving props draw this material with, and makes its colour editable."
                                                  : "This switches the static props to the shader the moving props draw this material with, so they "
                                                    "all draw one converted material.";
    }
    return Result<ConversionSetup>(ConversionSetup{*res, std::move(rows), *table, std::move(plan)});
}

Result<codecs::ConvertPlan> EditorController::plan_material_conversion(const codecs::MaterialRef& ref, bool glow) const {
    if (!session_.is_open()) {
        return Result<codecs::ConvertPlan>(std::vector<Diagnostic>{{Severity::Blocking, "UI.EDIT.NO_LEVEL", "Open a level or project before editing.", {}, {}}});
    }
    Result<ConversionSetup> setup = conversion_setup(ref, glow);
    if (!setup.has_value()) return Result<codecs::ConvertPlan>(std::vector<Diagnostic>(setup.diagnostics().begin(), setup.diagnostics().end()));
    return std::move(setup.value().plan);
}

EditorController::ConvertChoice EditorController::convert_choice(const PanelMaterial& pm, bool glow) const {
    const Result<codecs::ConvertPlan> plan = plan_material_conversion(pm.ref, glow);
    if (!plan.has_value()) {
        if (plan.diagnostics().empty()) return {ConvertOffer::Refused, {}};
        const Diagnostic& why = plan.diagnostics().front();
        // The other refusals name the shader, row or vertex input that did not fit, which says nothing to a map maker.
        if (!why.code.starts_with("MAT.CONVERT.") || why.code == "MAT.CONVERT.NO_DRAWS" || why.code == "MAT.CONVERT.EDITED") return {ConvertOffer::Refused, why.message};
        return {ConvertOffer::Refused, std::string("This can't get a ") + (glow ? "glow colour" : "colour") +
                                           " of its own without breaking how the game draws it. You can put a shape or a model of your own in its place."};
    }
    if (plan.value().dropped.empty()) return {ConvertOffer::Lossless, plan.value().sentence};
    return {ConvertOffer::LossyByChoice, dropped_maps_sentence(plan.value())};
}

Status EditorController::convert_material_to_standard(std::span<const ActorId>, codecs::MaterialRef ref, codecs::EditScope scope, bool glow,
                                                      bool drop_maps) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    if (Status refused = scope_refusal(scope); !refused.ok()) return refused;
    Result<ConversionSetup> setup = conversion_setup(ref, glow);
    if (!setup.has_value()) return blocked(setup.diagnostics().front().code, setup.diagnostics().front().message);
    const codecs::MaterialResource& res = setup.value().stock;
    const std::vector<std::size_t>& rows = setup.value().rows;
    const codecs::StaticInstanceResource* table = &setup.value().table;
    const Result<codecs::ConvertPlan>& plan = setup.value().plan;
    if (!plan.has_value()) return apply_authored(Result<persist::AuthoredCommand>(std::vector<Diagnostic>(plan.diagnostics().begin(), plan.diagnostics().end())), "conversion");
    if (!plan.value().dropped.empty() && !drop_maps) return blocked(std::string(codecs::kConvertDropsMaps), dropped_maps_sentence(plan.value()));

    const std::string label = glow ? "Let material glow" : "Make material colourable";
    const CommandId key{0x4000'0000'0000'0000ull | ++paste_serial_};
    const std::size_t depth = session_.commands().undo_depth();
    Status status = apply_grouped(persist::author_resource_add(document(), model::ResourceKind::Material, static_cast<ResourceNameHash>(ref.stock),
                                                               model::ModelFragment{codecs::convert_material(res, plan.value())}, label),
                                  key, label, "conversion");
    if (status.ok()) {
        const model::Resource* run_table = named_resource(document(), model::ResourceKind::Opaque,
                                                          static_cast<u64>(rad_hash(codecs::static_instance_emitter().type_name)));
        const auto* before = run_table != nullptr ? std::get_if<model::OpaqueBody>(&run_table->body) : nullptr;
        codecs::StaticInstanceResource switched = *table;
        for (const std::size_t at : rows) switched.shadersets[at] = {plan.value().target.shaderset, plan.value().target.element};
        Result<std::vector<u8>> encoded = codecs::encode_static_instance_resource(switched);
        if (before == nullptr || !encoded.has_value()) {
            status.add({Severity::Blocking, "UI.MATERIAL.NO_TABLE", "This level's static-instance table could not be rewritten.", {}, {}});
        } else {
            status = apply_grouped(persist::author_set_resource_body(run_table->id, run_table->name,
                                                                     codecs::static_instance_model_to_body(std::move(encoded.value())), *before, label),
                                   key, label, "conversion");
        }
    }
    if (!status.ok() && session_.commands().undo_depth() != depth) {
        session_.commands().undo();
        publish_changes();
    }
    if (status.ok()) status.add({Severity::Info, "MAT.CONVERT.DONE", plan.value().sentence, {}, {}});
    return status;
}

Status EditorController::use_lit_shader(ActorId id) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const model::Document& doc = document();
    const model::Actor* actor = model::find_actor(doc, id);
    const std::optional<u64> mesh_name = actor ? importers::static_model_of(*actor) : std::nullopt;
    const model::Resource* mesh = mesh_name ? named_resource(doc, model::ResourceKind::Mesh, *mesh_name) : nullptr;
    const auto* own = mesh ? std::get_if<model::MeshBody>(&mesh->body) : nullptr;
    if (own == nullptr) return refuse("UI.LIT.NOT_IMPORTED", "Only an imported static model's materials can move to a lit shader.");
    std::optional<codecs::StaticInstanceResource> table = static_table(doc);
    const model::Resource* run_table = named_resource(doc, model::ResourceKind::Opaque, static_cast<u64>(rad_hash(codecs::static_instance_emitter().type_name)));
    const auto* before = run_table ? std::get_if<model::OpaqueBody>(&run_table->body) : nullptr;
    if (!table || before == nullptr) return refuse("UI.MATERIAL.NO_TABLE", "This level has no static-prop table, so its props' materials can't change here. Open a game level, or a map made from one.");
    const ShadersetBytes fetch = [this](u64 s, std::vector<u8>& out) { return shaderset_bytes(s, out); };
    Result<std::vector<StockMaterial>> families = stock_materials(doc, fetch, stock_file_reader());
    if (!families.has_value()) return blocked(families.diagnostics().front().code, families.diagnostics().front().message);
    const auto family_at = [&](const codecs::KeyValue64& e) -> const StockMaterial* {
        for (const StockMaterial& f : families.value()) {
            if (f.row.shaderset == e.key && f.row.element == e.value) return &f;
        }
        return nullptr;
    };

    // Every run row of every imported model that draws `material` (its submesh indices), in the table's order.
    const auto rows_drawing = [&](ResourceId material) {
        std::vector<std::size_t> rows;
        for (const model::Resource& r : doc.resources) {
            const auto* body = r.kind == model::ResourceKind::Mesh ? std::get_if<model::MeshBody>(&r.body) : nullptr;
            if (body == nullptr) continue;
            const auto asset = std::find_if(table->assets.begin(), table->assets.end(), [&](const auto& a) { return a.model == static_cast<u64>(r.name); });
            if (asset == table->assets.end()) continue;
            for (std::size_t k = 0; k < body->submeshes.size() && k < asset->shaderset_row_count; ++k) {
                if (body->submeshes[k].material == material) rows.push_back(std::size_t{asset->first_shaderset} + k);
            }
        }
        return rows;
    };

    struct Rebind { ResourceId material; const StockMaterial* from; const StockMaterial* target; };
    std::vector<Rebind> rebinds;
    std::vector<std::string> moved;
    codecs::StaticInstanceResource switched = *table;
    std::vector<ResourceId> seen;
    for (const model::MeshSubmesh& s : own->submeshes) {
        if (std::find(seen.begin(), seen.end(), s.material) != seen.end()) continue;
        seen.push_back(s.material);
        const model::Resource* m = model::find_resource(doc, s.material);
        const auto* body = m ? std::get_if<model::MaterialBody>(&m->body) : nullptr;
        if (body == nullptr) continue;
        const std::string name = shown_symbol(static_cast<u64>(m->name), &doc);
        const std::vector<std::size_t> rows = rows_drawing(s.material);
        if (rows.empty() || rows.front() >= table->shadersets.size()) continue;
        const StockMaterial* from = family_at(table->shadersets[rows.front()]);
        if (from == nullptr || from->lit) continue;
        for (const std::size_t at : rows) {
            if (at >= table->shadersets.size() || table->shadersets[at].key != table->shadersets[rows.front()].key
                || table->shadersets[at].value != table->shadersets[rows.front()].value) {
                return refuse("UI.LIT.MIXED_ROWS", "Material " + std::string(name) + " is drawn with more than one shader, so it was not moved.");
            }
        }
        const std::optional<std::size_t> to = closest_lit_family(families.value(), *from, *body);
        if (!to) {
            return refuse("UI.LIT.NO_ROW", "No shader in this level reads baked lighting and takes material " + std::string(name)
                                               + "'s textures, so it was not moved. Give it another look in Details > Look.");
        }
        const StockMaterial& target = families.value()[*to];
        rebinds.push_back({s.material, from, &target});
        for (const std::size_t at : rows) switched.shadersets[at] = {target.row.shaderset, target.row.element};
        moved.push_back(name);
    }
    if (rebinds.empty())
        return Status(std::vector{Diagnostic{Severity::Info, "UI.LIT.NOTHING", "Every material of this model already uses finished lighting.", {}, {}}});

    const std::string label = "Use a lit shader";
    const CommandId key{0x4000'0000'0000'0000ull | ++paste_serial_};
    const std::size_t depth = session_.commands().undo_depth();
    // ER-15: a converted material still under the game's key takes the map's own copy before it is rebound.
    Status status = mated::with_material_key(*this, key, [&]() -> Status {
        Status out;
        for (const Rebind& r : rebinds) {
            const Result<EditableMaterial> own = take_editable(*this, r.material, label);
            if (!own.has_value()) return Status(std::vector<Diagnostic>(own.diagnostics().begin(), own.diagnostics().end()));
            // The material moves to a lit shader family: that changes it even when the rebound body reads the same
            // (a material with no maps to rebind), so this write takes the own copy (FWR-166, FWR-167 B2).
            const Result<ResourceId> moved = write_target(*this, own.value());
            if (!moved.has_value()) return Status(std::vector<Diagnostic>(moved.diagnostics().begin(), moved.diagnostics().end()));
            const model::Resource* m = model::find_resource(document(), moved.value());
            const auto* body = m ? std::get_if<model::MaterialBody>(&m->body) : nullptr;
            if (body == nullptr) return refuse("UI.LIT.COPY_MISSING", "A material this model draws is missing after its copy, so no material moved.");
            const Status written = write_material_body(*this, own.value(), rebind_family(*body, *r.from, *r.target), label);
            for (const Diagnostic& d : written.diagnostics()) out.add(d);
            if (!written.ok()) return out;
            for (const Diagnostic& d : own.value().notice().diagnostics()) out.add(d);
        }
        return out;
    });
    // A copy adds a resource, so the table is looked up again rather than through the pointers taken above.
    const model::Resource* table_now =
        status.ok() ? named_resource(document(), model::ResourceKind::Opaque, static_cast<u64>(rad_hash(codecs::static_instance_emitter().type_name))) : nullptr;
    const auto* table_before = table_now ? std::get_if<model::OpaqueBody>(&table_now->body) : nullptr;
    if (status.ok()) {
        Result<std::vector<u8>> encoded = codecs::encode_static_instance_resource(switched);
        if (!encoded.has_value() || table_before == nullptr) {
            status.add({Severity::Blocking, "UI.MATERIAL.NO_TABLE", "This level's static-instance table could not be rewritten.", {}, {}});
        } else {
            const Status table_written = apply_grouped(persist::author_set_resource_body(table_now->id, table_now->name,
                                                                                       codecs::static_instance_model_to_body(std::move(encoded.value())),
                                                                                       *table_before, label),
                                                       key, label, "lit shader");
            for (const Diagnostic& d : table_written.diagnostics()) status.add(d);
        }
    }
    if (!status.ok() && session_.commands().undo_depth() != depth) {
        session_.commands().undo();
        publish_changes();
    }
    if (status.ok()) {
        std::string names;
        for (const std::string& n : moved) names += (names.empty() ? "" : ", ") + n;
        status.add({Severity::Info, "UI.LIT.DONE", "Materials " + names + " now use the finished lighting. Finish the lighting again to light them in the game.", {}, {}});
    }
    return status;
}

namespace {

// The stock look of `stock` on a body drawn with the import's own shader: the row family's colour, and the stock
// albedo and normal maps under the input names the import's own material uses for them.
model::MaterialBody approximate_body(const model::MaterialBody& own, u64 stock, const std::vector<u8>& bytes,
                                     const codecs::MaterialResource& res, const codecs::MaterialFamily* family) {
    model::MaterialBody body = own;
    if (family != nullptr) {
        body = codecs::wear_stock_family(own, *family);
    } else {
        body.bindings.clear();
        body.stock_textures.clear();
        body.scalar_params.clear();
        body.bakecolor = Vec4{1.f, 1.f, 1.f, 1.f};
    }
    body.params.clear();
    const auto own_input = [&](codecs::InputRole role, u64 fallback) {
        for (const model::TextureBinding& b : own.bindings)
            if (codecs::shader_input_role(static_cast<u64>(b.input_name)) == role) return static_cast<u64>(b.input_name);
        for (const auto& [input, texture] : own.stock_textures)
            if (codecs::shader_input_role(static_cast<u64>(input)) == role) return static_cast<u64>(input);
        return fallback;
    };
    for (const auto& [input, texture] : res.texture_bindings) {
        const codecs::InputRole role = codecs::shader_input_role(input);
        if (role != codecs::InputRole::Albedo && role != codecs::InputRole::Normal) continue;
        body.stock_textures.emplace_back(Symbol64{own_input(role, input)}, Symbol64{texture});
    }
    if (!body.stock_textures.empty()) body.flags |= 0x200u;   // bit 9: the shader reads the material's own maps
    body.converted_from = Symbol64{stock};
    body.converted_from_sha = sha_of(bytes);
    body.look = model::BodyLook::StockLook;
    return body;
}

}  // namespace

std::vector<EditorController::PropMaterialSlot> EditorController::import_material_slots(u64 mesh_name, bool movable) const {
    return import_material_slots(mesh_name, movable, SlotIndex(*this, false));
}

std::vector<EditorController::PropMaterialSlot> EditorController::import_material_slots(u64 mesh_name, bool movable,
                                                                                         const SlotIndex& index) const {
    std::vector<PropMaterialSlot> out;
    const model::Resource* mesh = index.named(model::ResourceKind::Mesh, mesh_name);
    const auto* body = mesh != nullptr ? std::get_if<model::MeshBody>(&mesh->body) : nullptr;
    if (body == nullptr) return out;
    const LevelTable* table = movable ? nullptr : &index.table();
    for (u32 i = 0; i < body->submeshes.size(); ++i) {
        const model::Resource* material = index.resource(body->submeshes[i].material);
        if (material == nullptr) continue;
        const u64 name = static_cast<u64>(material->name);
        auto slot = std::ranges::find_if(out, [&](const PropMaterialSlot& s) { return s.material == name; });
        if (slot == out.end()) {
            PropMaterialSlot fresh;
            fresh.root = fresh.material = fresh.named = name;
            fresh.imported = true;
            if (const auto* copy = std::get_if<model::MaterialEditBody>(&material->body)) {
                fresh.named = static_cast<u64>(copy->base);
            } else if (const auto* own = std::get_if<model::MaterialBody>(&material->body); own != nullptr && own->converted_from) {
                fresh.named = static_cast<u64>(*own->converted_from);
                fresh.approximate = true;
            }
            if (table != nullptr) fresh.shader = run_row(*table, mesh_name, i).value_or(importers::ShadersetRow{});
            out.push_back(std::move(fresh));
            slot = std::prev(out.end());
        }
        slot->rows.push_back(i);
    }
    return out;
}

Status EditorController::swap_import_material(u64 mesh_name, bool movable, u32 slot, u64 material, std::optional<u32> submesh) {
    const std::vector<PropMaterialSlot> slots = import_material_slots(mesh_name, movable);
    if (slot >= slots.size()) return blocked("MAT.SLOT.RANGE", "This model has no material slot " + std::to_string(slot + 1) + ".");
    const PropMaterialSlot chosen = slots[slot];
    if (submesh && std::ranges::find(chosen.rows, *submesh) == chosen.rows.end())
        return blocked("MAT.SLOT.RANGE", "Slot " + std::to_string(slot + 1) + " has no part " + std::to_string(*submesh + 1) + ".");
    const auto rows = submesh ? decltype(chosen.rows){*submesh} : chosen.rows;
    ResourceId custom_id{};
    const model::MaterialEditBody* custom = lookup_key(document(), material) != material ? edit_body(document(), material, &custom_id) : nullptr;
    // A converted game material (FWR-165) is the map's own Material: like a custom one, the slot draws it itself, on
    // the game material's row. Any other converted material belongs to an imported model (FWR-167 B1).
    const model::Resource* converted = custom == nullptr ? named_resource(document(), model::ResourceKind::Material, material) : nullptr;
    const auto* converted_body = converted != nullptr ? std::get_if<model::MaterialBody>(&converted->body) : nullptr;
    if (converted_body == nullptr || !converted_body->converted_from) converted = nullptr;
    if (converted != nullptr) custom_id = converted->id;
    const std::optional<u64> game = converted != nullptr ? game_material_of(*this, material) : std::nullopt;
    const u64 lookup = game ? *game : lookup_key(document(), material);
    bool binds_itself = custom != nullptr || converted != nullptr;
    std::vector<LevelMaterial> level = level_materials();
    auto target = std::ranges::find_if(level, [&](const LevelMaterial& m) { return m.material == lookup; });
    const importers::CatalogMaterial* foreign = nullptr;
    if (target == level.end()) {
        foreign = resource_catalog_ != nullptr ? resource_catalog_->material(lookup) : nullptr;
        if (foreign == nullptr || foreign->rows.empty()) {
            return blocked("MAT.SLOT.NO_ROW", "No object in this level draws that material, so the shader it needs is unknown. Pick another.");
        }
        level.push_back({material, foreign->rows.front().row, false, false, foreign->levels.front(), static_cast<u32>(foreign->levels.size()), {}});
        target = std::prev(level.end());
    }
    // Only a static import is drawn through the static-instance table, where a slot can take the stock row itself.
    // Another level's row is converted instead: taking it could change the GI layout or vertex inputs the slot reads.
    const bool exact = !movable && !target->movable_only && foreign == nullptr;
    if (binds_itself && !exact && game) {
        // FWR-167 N5: as before the copy rule, the slot takes a conversion of the game material drawn with its own shader.
        material = *game;
        converted = nullptr;
        custom_id = {};
        binds_itself = false;
    }
    if (binds_itself && !exact) {
        const std::optional<std::string>& label = custom != nullptr ? custom->label : converted_body->label;
        const std::string name = label && !label->empty() ? *label : "this material";
        if (custom == nullptr) return blocked("MAT.CUSTOM.OWN_MODEL", own_model_refusal(*this, material));
        return blocked("MAT.CUSTOM.CONVERTS", "This object can't draw " + name +
                                                  " with its game shader. Edit the object's own material, or Swap to a game material (it will be "
                                                  "converted).");
    }
    if (binds_itself && chosen.material == material) return {};
    if (!binds_itself && chosen.named == material && chosen.approximate == !exact) return {};
    check_material_cache();
    const std::shared_ptr<const std::vector<u8>> bytes = stock_material(material);
    const std::optional<codecs::MaterialResource> res = bytes ? decode_material(*bytes) : std::nullopt;
    if (!res) return blocked("MAT.STOCK.MISSING", "This material is not in the game files this editor reads, so it can't be used.");

    const std::string map = edit_map_name();
    std::unordered_set<u64> taken;
    for (const model::Resource& r : document().resources) taken.insert(static_cast<u64>(r.name));
    std::optional<u64> name;
    for (u32 n = 0; !name; ++n) {
        Result<keys::MapScopedKey> key =
            keys::map_scoped(map, exact ? "derived/slot/" : "derived/slot-approx/", foundation::HexKey(material), "/" + std::to_string(n));
        if (!key.has_value()) return blocked("MAT.UNIQUE.NAME", "This map has no name to file the slot's material under. Name the map first.");
        if (!taken.contains(static_cast<u64>(key.value().hash))) name = static_cast<u64>(key.value().hash);
    }
    model::ResourceKind kind = model::ResourceKind::MaterialEdit;
    model::MaterialEditBody copy;
    copy.base = Symbol64{material};
    copy.base_sha = sha_of(*bytes);
    model::ModelFragment body{std::move(copy)};
    if (!exact) {
        // The import's own material keeps the blend and pass its shader draws; a slot holding a stock copy borrows
        // another of the model's own materials, or the defaults.
        const model::MaterialBody* own = nullptr;
        if (const model::Resource* mesh = named_resource(document(), model::ResourceKind::Mesh, mesh_name)) {
            const auto& submeshes = std::get<model::MeshBody>(mesh->body).submeshes;
            for (std::size_t i = 0; own == nullptr && i < submeshes.size(); ++i) {
                const model::Resource* m = model::find_resource(document(), submeshes[i].material);
                own = m != nullptr ? std::get_if<model::MaterialBody>(&m->body) : nullptr;
            }
        }
        const codecs::MaterialFamily* family =
            target->movable_only ? nullptr : codecs::material_family(target->shader.shaderset, static_cast<u32>(target->shader.element));
        kind = model::ResourceKind::Material;
        body = model::ModelFragment{approximate_body(own != nullptr ? *own : model::MaterialBody{}, material, *bytes, *res, family)};
    }

    const bool opened = !material_edit_open();
    if (opened) begin_material_edit();
    const CommandId key = material_edit_key_;
    const std::size_t depth = session_.commands().undo_depth();
    const std::string label(kMaterialLabel);
    const auto take_back = [&](Status failed) {
        if (opened && session_.commands().undo_depth() != depth) {
            session_.commands().undo();
            publish_changes();
        }
        if (opened) end_material_edit();
        return failed;
    };
    // A custom material binds itself: a derived copy over it would chain copies.
    if (!binds_itself) {
        std::vector<model::DerivedMark> marks;
        if (Status s = detail::copy_mark(*this, model::ResourceKind::Material, material, kind, *name, marks); !s.ok()) return take_back(s);
        if (Status s = apply_grouped(persist::author_resource_add(document(), kind, static_cast<ResourceNameHash>(*name), std::move(body), label),
                                     key, label, "material swap");
            !s.ok())
            return take_back(s);
        if (!marks.empty()) {
            if (Status s = apply_grouped(Result<persist::AuthoredCommand>(persist::author_derived_marks(document(), marks, label)), key, label, "material swap");
                !s.ok())
                return take_back(s);
        }
    }
    if (exact) {
        Result<std::optional<model::BodyPatch>> patch = importers::retarget_model_shaderset_rows(document(), mesh_name, rows, target->shader);
        if (!patch.has_value()) {
            Status refused;
            for (const Diagnostic& d : patch.diagnostics()) refused.add(d);
            return take_back(refused);
        }
        if (patch.value()) {
            const model::BodyPatch& p = *patch.value();
            const auto table = std::ranges::find_if(document().resources, [&](const model::Resource& r) { return r.kind == p.kind && r.name == p.name; });
            if (table == document().resources.end()) return take_back(blocked("UI.MATERIAL.NO_TABLE", "This level has no static-prop table, so its props' materials can't change here. Open a game level, or a map made from one."));
            if (Status s = apply_grouped(persist::author_set_resource_body(table->id, table->name, p.after, p.before, label), key, label, "material swap");
                !s.ok())
                return take_back(s);
        }
    }
    const model::Resource* added = binds_itself ? model::find_resource(document(), custom_id) : named_resource(document(), kind, *name);
    const model::Resource* mesh = named_resource(document(), model::ResourceKind::Mesh, mesh_name);
    if (added == nullptr || mesh == nullptr) return take_back(blocked("MAT.SLOT.NO_COPY", "The slot's new material was added, but it can't be found."));
    model::MeshBody next = std::get<model::MeshBody>(mesh->body);
    for (const u32 r : rows) next.submeshes[r].material = added->id;
    std::vector<persist::ResourceChange> recipe;
    recipe.push_back({mesh->id, model::ModelFragment{std::move(next)}});
    if (Status s = apply_grouped(persist::author_resource_set(document(), recipe, label), key, label, "material swap"); !s.ok()) return take_back(s);
    if (opened) end_material_edit();
    std::size_t props = 0;
    for (const model::Actor& a : document().actors) {
        const DrawnImport drawn = drawn_import(document(), a);
        props += drawn.mesh != nullptr && static_cast<u64>(drawn.mesh->name) == mesh_name ? 1 : 0;
    }
    Status done;
    done.add({Severity::Info, "MAT.SLOT.DONE",
              (submesh ? "Part " + std::to_string(*submesh + 1) : "Slot " + std::to_string(slot + 1)) + " now draws the new material on " + std::to_string(props) + (props == 1 ? " object" : " objects") +
                  (exact ? ", with the game's own shader."
                         : ", approximately: this object can't draw with the game's shader for it, so the material's colour and maps were "
                           "converted onto the model's own shader."),
              {}, {}});
    return done;
}

void set_material_api_mutant(MaterialApiMutant m) { g_material_api_mutant = m; }
MaterialApiMutant material_api_mutant() noexcept { return g_material_api_mutant; }

std::optional<std::pair<u64, bool>> EditorController::drawn_import_of(ActorId id) const {
    const model::Actor* actor = session_.is_open() ? model::find_actor(document(), id) : nullptr;
    const DrawnImport drawn = actor != nullptr ? drawn_import(document(), *actor) : DrawnImport{};
    if (drawn.mesh == nullptr) return std::nullopt;
    return std::pair{static_cast<u64>(drawn.mesh->name), drawn.movable};
}

std::optional<std::pair<u64, bool>> EditorController::drawn_import_of(ResourceId mesh) const {
    if (!session_.is_open()) return std::nullopt;
    const model::Resource* r = model::find_resource(document(), mesh);
    if (r == nullptr || r->kind != model::ResourceKind::Mesh) return std::nullopt;
    for (const model::Actor& a : document().actors) {
        const DrawnImport drawn = drawn_import(document(), a);
        if (drawn.mesh == r) return std::pair{static_cast<u64>(r->name), drawn.movable};
    }
    return std::pair{static_cast<u64>(r->name), false};
}

std::vector<EditorController::PropMaterialSlot> EditorController::prop_material_slots(ActorId id) const {
    return std::move(prop_material_slots(std::span<const ActorId>(&id, 1)).front());
}

std::vector<std::vector<EditorController::PropMaterialSlot>> EditorController::prop_material_slots(std::span<const ActorId> ids) const {
    std::vector<SlotSource> sources;
    sources.reserve(ids.size());
    for (const ActorId id : ids) sources.push_back({.prop = id});
    std::vector<SlotRead> reads = read_slots(sources);
    std::vector<std::vector<PropMaterialSlot>> all;
    all.reserve(reads.size());
    for (SlotRead& read : reads) all.push_back(std::move(read.slots));
    return all;
}

std::vector<EditorController::SlotRead> EditorController::read_slots(std::span<const SlotSource> sources) const {
    std::vector<SlotRead> out(sources.size());
    for (std::size_t k = 0; k < out.size(); ++k) out[k].same_as = k;
    if (!session_.is_open()) return out;
    const SlotIndex index(*this, sources.size() > 1);
    // A target's slots follow from the model it draws, and a batch's copies share a few models.
    std::unordered_map<u64, std::size_t> read_static, read_movable;
    std::unordered_map<const model::Resource*, std::size_t> read_mesh;
    const auto first_read = [&out](auto& reads, const auto& key, std::size_t k) {
        const auto [seen, fresh] = reads.try_emplace(key, k);
        if (!fresh) out[k] = out[seen->second];
        return fresh;
    };
    for (std::size_t k = 0; k < sources.size(); ++k) {
        SlotRead& read = out[k];
        if (sources[k].prop) {
            const model::Actor* actor = index.actor(*sources[k].prop);
            if (actor == nullptr) continue;
            read.placed = importers::static_model_of(*actor);
            const std::optional<u64> movable = read.placed ? std::nullopt : movable_model_of(*actor);
            if (!read.placed && !movable) continue;
            if (!first_read(read.placed ? read_static : read_movable, read.placed ? *read.placed : *movable, k)) continue;
            if (const DrawnImport drawn = index.drawn_import(*actor); drawn.mesh != nullptr)
                read.import = std::pair{static_cast<u64>(drawn.mesh->name), drawn.movable};
            read.slots = material_slots_of(*actor, index);
        } else if (sources[k].mesh) {
            const model::Resource* mesh = index.resource(*sources[k].mesh);
            if (mesh == nullptr || mesh->kind != model::ResourceKind::Mesh) continue;
            if (!first_read(read_mesh, mesh, k)) continue;
            read.import = std::pair{static_cast<u64>(mesh->name), index.drawn_movable(*mesh)};
            read.slots = import_material_slots(read.import->first, read.import->second, index);
        }
    }
    return out;
}

std::vector<EditorController::PropMaterialSlot> EditorController::material_slots_of(const model::Actor& actor, const SlotIndex& index) const {
    std::vector<PropMaterialSlot> out;
    if (const DrawnImport imported = index.drawn_import(actor); imported.mesh != nullptr) {
        return import_material_slots(static_cast<u64>(imported.mesh->name), imported.movable, index);
    }
    const std::optional<u64> drawn = importers::static_model_of(actor);
    if (!drawn || index.named(model::ResourceKind::Mesh, *drawn) != nullptr) return out;
    const LevelTable& table = index.table();
    if (!table.table) return out;
    check_material_cache();
    const model::Resource* derived = index.named(model::ResourceKind::ModelEdit, *drawn);
    const auto* edit = derived != nullptr ? std::get_if<model::ModelEditBody>(&derived->body) : nullptr;
    const u64 root = edit != nullptr ? static_cast<u64>(edit->base) : *drawn;
    for (const ModelDraws::Draw& d : model_draws(root)->draws) {
        auto slot = std::ranges::find_if(out, [&](const PropMaterialSlot& s) { return s.root == d.material; });
        if (slot == out.end()) {
            PropMaterialSlot fresh;
            fresh.root = fresh.material = d.material;
            if (edit != nullptr)
                for (const auto& [from, to] : edit->materials)
                    if (static_cast<u64>(from) == d.material) fresh.material = static_cast<u64>(to);
            fresh.shader = run_row(table, *drawn, d.shaderset_index).value_or(importers::ShadersetRow{});
            const model::MaterialEditBody* copy = index.edit_body(fresh.material);
            fresh.named = copy != nullptr ? static_cast<u64>(copy->base) : fresh.material;
            out.push_back(std::move(fresh));
            slot = std::prev(out.end());
        }
        if (std::ranges::find(slot->rows, d.shaderset_index) == slot->rows.end()) slot->rows.push_back(d.shaderset_index);
    }
    return out;
}

std::vector<EditorController::LevelMaterial> EditorController::level_materials() const {
    std::vector<LevelMaterial> out;
    if (!session_.is_open()) return out;
    const StaticTable table_held = cached_static_table(*this);
    const std::optional<codecs::StaticInstanceResource>& table = table_held->table;
    if (!table) return out;
    check_material_cache();
    const SlotIndex index(*this, true);
    std::unordered_set<u64> seen;
    for (const auto& asset : table->assets) {
        for (const ModelDraws::Draw& d : model_draws(asset.model)->draws) {
            if (d.material == 0 || seen.contains(d.material)) continue;
            // A per-prop copy belongs to the props made unique; the material it copies is listed instead.
            const model::MaterialEditBody* copy = index.edit_body(d.material);
            if (copy != nullptr && static_cast<u64>(copy->base) != d.material) continue;
            const std::optional<importers::ShadersetRow> row = run_row(*table_held, asset.model, d.shaderset_index);
            if (!row) continue;
            seen.insert(d.material);
            out.push_back({d.material, *row});
        }
    }
    std::array<std::unordered_set<u64>, importers::kDrawPathCount> read;
    for (const model::Actor& a : document().actors) {
        for (const importers::DrawnModel& drawn : importers::drawn_models(a)) {
            if (drawn.path == importers::DrawPath::StaticInstance || index.named(model::ResourceKind::Mesh, drawn.asset) != nullptr) continue;
            if (!read[static_cast<std::size_t>(drawn.path)].insert(drawn.asset).second) continue;
            for (const u64 material : drawn_materials(drawn)) {
                if (material != 0 && seen.insert(material).second) out.push_back({material, {}, true});
            }
        }
    }
    return out;
}

Status EditorController::swap_prop_material(std::span<const ActorId> ids, u32 slot, u64 material, codecs::EditScope scope) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const model::Actor* first = ids.empty() ? nullptr : model::find_actor(document(), ids.front());
    if (const DrawnImport imported = first != nullptr ? drawn_import(document(), *first) : DrawnImport{}; imported.mesh != nullptr) {
        for (const ActorId id : ids) {
            const model::Actor* actor = model::find_actor(document(), id);
            if (actor == nullptr || drawn_import(document(), *actor).mesh != imported.mesh) {
                return blocked("MAT.SLOT.MIXED", "The selected objects draw different models. Select objects of one model to swap a material slot.");
            }
        }
        return swap_import_material(static_cast<u64>(imported.mesh->name), imported.movable, slot, material);
    }
    const std::optional<u64> drawn = first != nullptr ? importers::static_model_of(*first) : std::nullopt;
    if (!drawn) return blocked("UI.MATERIAL.NOT_A_PROP", "The selection is not a static prop, so it has no material slots.");
    for (const ActorId id : ids) {
        const model::Actor* actor = model::find_actor(document(), id);
        if (actor == nullptr || importers::static_model_of(*actor) != drawn) {
            return blocked("MAT.SLOT.MIXED", "The selected props draw different models. Select props of one model to swap a material slot.");
        }
    }
    const std::vector<PropMaterialSlot> slots = prop_material_slots(ids.front());
    if (slot >= slots.size()) return blocked("MAT.SLOT.RANGE", "This model has no material slot " + std::to_string(slot + 1) + ".");
    const PropMaterialSlot& chosen = slots[slot];
    if (chosen.material == material) return {};
    const u64 lookup = lookup_key(document(), material);
    const auto is_material = [&](const LevelMaterial& m) { return m.material == lookup; };
    std::vector<LevelMaterial> level = level_materials();
    if (resource_catalog_ != nullptr && std::ranges::none_of(level, is_material)) level = prop_material_choices(ids, slot, PickScope::AllLevels);
    const auto target = std::ranges::find_if(level, is_material);
    if (target == level.end()) {
        if (resource_catalog_ == nullptr) {
            return blocked("MAT.SLOT.NO_ROW", "No prop in this level draws that material, so the shader it needs is unknown. Pick another.");
        }
        return blocked("MAT.SLOT.NOT_INDEXED", "No prop in any level draws that material, so the shader it needs is unknown. Pick another.");
    }
    if (!target->why_not.empty()) {
        const bool gi = target->why_not.starts_with("Lit");
        return blocked(gi ? "MAT.SLOT.GI_MISMATCH" : "MAT.SLOT.VS_INPUT", target->why_not);
    }
    for (std::size_t i = 0; i < slots.size(); ++i) {
        if (i == slot) continue;
        for (const u32 r : chosen.rows) {
            if (std::ranges::find(slots[i].rows, r) == slots[i].rows.end()) continue;
            return blocked("MAT.SLOT.SHARED_ROW", "Slot " + std::to_string(slot + 1) + " shares its shader row with slot " + std::to_string(i + 1) +
                                                      " in this model, so it can't be swapped on its own.");
        }
    }
    std::vector<ActorId> users;
    std::size_t selected_users = 0;
    for (const model::Actor& a : document().actors) {
        if (importers::static_model_of(a) != drawn) continue;
        users.push_back(a.id);
        selected_users += std::ranges::find(ids, a.id) != ids.end() ? 1 : 0;
    }
    const bool whole_model = scope == codecs::EditScope::Everywhere || selected_users >= users.size();
    const bool derived = named_resource(document(), model::ResourceKind::ModelEdit, *drawn) != nullptr;
    // A game model's materials are named in its own file, so even Everywhere needs a model copy to swap one;
    // a copy the whole model's props already share is changed in place.
    std::vector<ActorId> to_copy;
    if (!whole_model) to_copy.assign(ids.begin(), ids.end());
    else if (!derived) to_copy = users;

    // Every step of the swap redraws the map's tables, so they reach the window together.
    struct PublishOnce {
        EditorController& c;
        const bool        held{std::exchange(c.hold_publish_, true)};
        ~PublishOnce() {
            c.hold_publish_ = held;
            if (!held) c.publish_changes();
        }
    } const once{*this};

    const bool opened = !material_edit_open();
    if (opened) begin_material_edit();
    const CommandId key = material_edit_key_;
    const std::size_t depth = session_.commands().undo_depth();
    const std::string label(kMaterialLabel);
    const auto take_back = [&](Status failed) {
        if (opened && session_.commands().undo_depth() != depth) {
            session_.commands().undo();
            publish_changes();
        }
        if (opened) end_material_edit();
        return failed;
    };
    if (!to_copy.empty()) {
        if (Status made = make_props_unique(to_copy, key); !made.ok()) return take_back(made);
    }
    const model::Actor* now = model::find_actor(document(), ids.front());
    const std::optional<u64> copy = now != nullptr ? importers::static_model_of(*now) : std::nullopt;
    const model::Resource* edit = copy ? named_resource(document(), model::ResourceKind::ModelEdit, *copy) : nullptr;
    const auto* body = edit != nullptr ? std::get_if<model::ModelEditBody>(&edit->body) : nullptr;
    if (body == nullptr) return take_back(blocked("MAT.SLOT.NO_COPY", "The props were given their own model copy, but it can't be found."));
    model::ModelEditBody next = *body;
    const auto entry = std::ranges::find_if(next.materials, [&](const auto& m) { return static_cast<u64>(m.first) == chosen.root; });
    if (entry != next.materials.end()) {
        entry->second = Symbol64{material};
    } else {
        next.materials.emplace_back(Symbol64{chosen.root}, Symbol64{material});
        std::ranges::sort(next.materials, [](const auto& a, const auto& b) { return before_signed(a.first, b.first); });
    }
    std::vector<persist::ResourceChange> recipe;
    recipe.push_back({edit->id, model::ModelFragment{std::move(next)}});
    if (Status s = apply_grouped(persist::author_resource_set(document(), recipe, label), key, label, "material swap"); !s.ok()) return take_back(s);

    Result<std::optional<model::BodyPatch>> patch = importers::retarget_model_shaderset_rows(document(), *copy, chosen.rows, target->shader);
    if (!patch.has_value()) {
        Status refused;
        for (const Diagnostic& d : patch.diagnostics()) refused.add(d);
        return take_back(refused);
    }
    if (patch.value()) {
        const model::BodyPatch& p = *patch.value();
        const auto table = std::ranges::find_if(document().resources, [&](const model::Resource& r) { return r.kind == p.kind && r.name == p.name; });
        if (table == document().resources.end()) return take_back(blocked("UI.MATERIAL.NO_TABLE", "This level has no static-prop table, so its props' materials can't change here. Open a game level, or a map made from one."));
        if (Status s = apply_grouped(persist::author_set_resource_body(table->id, table->name, p.after, p.before, label), key, label, "material swap");
            !s.ok())
            return take_back(s);
    }
    if (opened) end_material_edit();
    const std::size_t changed = whole_model ? users.size() : selected_users;
    Status done;
    done.add({Severity::Info, "MAT.SLOT.DONE",
              "Slot " + std::to_string(slot + 1) + " now draws the new material on " + std::to_string(changed) + (changed == 1 ? " prop." : " props."), {}, {}});
    return done;
}


struct EditorController::CostJob {
    struct Key {
        std::string level;
        u64         material{};
        u64         shaderset{};
        u64         element{};
        auto operator<=>(const Key&) const = default;
    };
    std::shared_ptr<const importers::CorpusResources> corpus;
    std::mutex                                        mutex;
    std::condition_variable                           done;
    std::map<Key, PickCost>                           memo;
    std::map<std::string, std::shared_ptr<const importers::LoadedSet>> loaded;
    std::optional<Key>                                pending;
    bool                                              busy{};
    std::future<void>                                 worker;   // last member: its destructor waits for the job

    PickCost compute(const Key& key) {
        PickCost cost;
        std::shared_ptr<const importers::LoadedSet>& set = loaded[key.level];
        if (set == nullptr) {
            const importers::StockList* stock = corpus->stock_list(static_cast<u64>(rad_hash(key.level)));
            Result<importers::LoadedSet> of = importers::LoadedSet::of(*corpus, stock != nullptr ? stock->list : importers::LoadList{});
            set = std::make_shared<const importers::LoadedSet>(of.has_value() ? std::move(of.value()) : importers::LoadedSet{});
        }
        importers::EntrySet already;
        const importers::ResourceRoot roots[] = {
            {static_cast<u64>(rad_hash("CGMaterialResourceWin10")), key.material, importers::RootChannel::ModelEditMaterial},
            {static_cast<u64>(rad_hash("CGShaderSetResourceWin10")), key.shaderset, importers::RootChannel::Shaderset},
        };
        for (const importers::ResourceRoot& root : roots) {
            if (root.name == 0) continue;
            Result<importers::ClosureCost> c = importers::resource_closure(*corpus, *set, root, &already);
            if (!c.has_value()) {
                ++cost.missing;
                continue;
            }
            cost.files += static_cast<u32>(c.value().additions.size());
            cost.load_bytes += c.value().load_bytes;
            cost.missing += c.value().files_missing;
            already.insert(c.value().additions.begin(), c.value().additions.end());
        }
        return cost;
    }

    void run() {
        std::unique_lock lock(mutex);
        while (pending) {
            const Key key = *pending;
            pending.reset();
            if (memo.contains(key)) continue;
            lock.unlock();
            const PickCost cost = compute(key);
            lock.lock();
            memo.emplace(key, cost);
            done.notify_all();
        }
        busy = false;
        done.notify_all();
    }
};

void EditorController::set_resource_catalog(std::shared_ptr<const importers::ResourceCatalog> catalog) { resource_catalog_ = std::move(catalog); }

std::shared_ptr<const importers::CorpusResources> EditorController::corpus_resources() const {
    if (corpus_resources_ != nullptr && corpus_resources_->root() == session_.corpus()) return corpus_resources_;
    Result<std::shared_ptr<const importers::CorpusResources>> opened = importers::CorpusResources::shared(session_.corpus());
    corpus_resources_ = opened.has_value() ? opened.value() : nullptr;
    return corpus_resources_;
}

EditorController::PickCost EditorController::pick_cost(u64 material, importers::ShadersetRow row, bool wait) const {
    if (!session_.is_open()) return {};
    const std::shared_ptr<const importers::CorpusResources> corpus = corpus_resources();
    if (corpus == nullptr) return {};
    auto& job = const_cast<std::shared_ptr<CostJob>&>(cost_job_);
    if (job == nullptr || job->corpus != corpus) {
        job = std::make_shared<CostJob>();
        job->corpus = corpus;
    }
    const CostJob::Key key{session_.settings().level_name, material, row.shaderset, row.element};
    std::unique_lock lock(job->mutex);
    if (const auto hit = job->memo.find(key); hit != job->memo.end()) return hit->second;
    job->pending = key;
    if (!job->busy) {
        job->busy = true;
        job->worker = ui::app_async([raw = job.get()] { raw->run(); });
    }
    if (!wait) return {true};
    job->done.wait(lock, [&] { return job->memo.contains(key) || !job->busy; });
    const auto hit = job->memo.find(key);
    return hit != job->memo.end() ? hit->second : PickCost{true};
}

namespace {

u8 gi_k_of(const importers::ShadersetRow& row) { return codecs::row_gi_slices(row.shaderset, static_cast<u32>(row.element)); }

}  // namespace

// What one (model, slot) asks of a catalog material: the GI slices its lit rows must read, and the vertex data the
// slot's draws feed. An imported slot takes every catalog material on the import's own shader.
struct SlotGate {
    bool                                   imported{};
    u8                                     required{};
    bool                                   from_model{};   // `required` comes from the model's other lit slots
    std::vector<codecs::MeshVertexElement> provided;
};

namespace {

// The entry slot_material_choices lists for catalog material `m` (which has rows) on the slot `gate` describes.
EditorController::LevelMaterial gate_material(const EditorController& c, InputSignatures& signatures, const importers::CatalogMaterial& m,
                                              const SlotGate& gate) {
    EditorController::LevelMaterial entry{m.material, m.rows.front().row, false, false, m.levels.front(), static_cast<u32>(m.levels.size()), {}};
    // swap_import_material converts a material no object here draws onto the import's own shader, so neither the GI
    // layout nor the vertex inputs change and every catalog material fits.
    if (gate.imported) return entry;
    detail::g_catalog_gates.fetch_add(1, std::memory_order_relaxed);
    const auto vertices_feed = [&](const importers::ShadersetRow& row) {
        if (gate.provided.empty()) return false;
        const InputSignature& reads = input_signature(signatures, c, row.shaderset, static_cast<u32>(row.element & 0xFFFFFFFFu));
        return reads.has_value() && !codecs::first_missing_input(reads.value(), gate.provided);
    };
    bool gi_blocked = false;
    const importers::CatalogShaderRow* fit = nullptr;
    for (const importers::CatalogShaderRow& r : m.rows) {
        if (r.gi_k != 0 && r.gi_k != gate.required) {
            gi_blocked = true;
            continue;
        }
        if (!vertices_feed(r.row)) continue;
        fit = &r;
        break;
    }
    if (g_material_api_mutant == MaterialApiMutant::UngatedFrontRow) {
        entry.shader = m.rows.front().row;
    } else if (fit != nullptr) {
        entry.shader = fit->row;
    } else if (gi_blocked && gate.required == 0) {
        entry.why_not = "Lit, and this level has no finished lighting for it to use.";
    } else if (gi_blocked) {
        entry.why_not = "Lit for a level whose lighting reads " + std::to_string(m.rows.front().gi_k) + " slices per set; " +
                        (gate.from_model ? "this model's other lit slots read " : "this level reads ") + std::to_string(gate.required) +
                        ", so its lighting would be wrong.";
    } else {
        entry.why_not = "Its shader needs vertex data this model does not have.";
    }
    return entry;
}

}  // namespace

u8 EditorController::level_lit_k() const { return cached_static_table(*this)->lit_k; }

std::shared_ptr<const SlotGate> EditorController::slot_gate(const std::vector<PropMaterialSlot>& slots, std::optional<u64> drawn, u32 slot) const {
    if (resource_catalog_ == nullptr || slot >= slots.size()) return nullptr;
    auto gate = std::make_shared<SlotGate>();
    if (slots[slot].imported) {
        gate->imported = true;
        return gate;
    }
    if (!drawn) return nullptr;
    const StaticTable table = cached_static_table(*this);
    if (!table->table) return nullptr;
    for (std::size_t i = 0; i < slots.size() && gate->required == 0; ++i) {
        if (i != slot) gate->required = gi_k_of(slots[i].shader);
    }
    gate->from_model = gate->required != 0;
    if (!gate->from_model) gate->required = table->lit_k;

    check_material_cache();
    const std::shared_ptr<const ModelDraws> draws = model_draws(*drawn);
    for (const ModelDraws::Draw& d : draws->draws) {
        if (slots[slot].rows.empty() || d.shaderset_index != slots[slot].rows.front() || d.vertex_buffer >= draws->vertex_buffers.size()) continue;
        gate->provided = draws->vertex_buffers[d.vertex_buffer];
        break;
    }
    return gate;
}

std::optional<EditorController::LevelMaterial> EditorController::slot_material_choice(const SlotGate& gate, u64 material) const {
    const importers::CatalogMaterial* known = resource_catalog_ != nullptr ? resource_catalog_->material(material) : nullptr;
    if (known == nullptr || known->rows.empty()) return std::nullopt;
    return gate_material(*this, input_signatures(*this), *known, gate);
}

std::vector<EditorController::LevelMaterial> EditorController::prop_material_choices(std::span<const ActorId> ids, u32 slot, PickScope scope) const {
    std::vector<LevelMaterial> level = level_materials();
    if (scope == PickScope::ThisLevel || ids.empty() || resource_catalog_ == nullptr) return level;
    const model::Actor* first = model::find_actor(document(), ids.front());
    const std::optional<u64> placed = first != nullptr ? importers::static_model_of(*first) : std::nullopt;
    return slot_material_choices(prop_material_slots(ids.front()), placed, slot, std::move(level));
}

std::vector<EditorController::LevelMaterial> EditorController::slot_material_choices(const std::vector<PropMaterialSlot>& slots,
                                                                                     std::optional<u64> drawn, u32 slot,
                                                                                     std::vector<LevelMaterial> out) const {
    const std::shared_ptr<const SlotGate> gate = slot_gate(slots, drawn, slot);
    if (gate == nullptr) return out;
    std::unordered_set<u64> here;
    for (LevelMaterial& m : out) {
        here.insert(m.material);
        if (gate->imported) continue;
        if (const importers::CatalogMaterial* known = resource_catalog_->material(m.material)) {
            m.level = known->levels.front();
            m.level_count = static_cast<u32>(known->levels.size());
        }
    }
    InputSignatures& signatures = input_signatures(*this);
    for (const importers::CatalogMaterial& m : resource_catalog_->materials()) {
        if (here.contains(m.material) || m.rows.empty()) continue;
        out.push_back(gate_material(*this, signatures, m, *gate));
    }
    return out;
}

}  // namespace echo::ui
