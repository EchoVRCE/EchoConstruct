#include <echo/bakes/bake.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <span>
#include <type_traits>
#include <variant>

#include <unordered_set>

#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/scene_emit.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/document-model/document.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/work_counters.hpp>

namespace echo::bakes {
namespace {

class Fnv64 {
public:
    Fnv64() = default;
    explicit Fnv64(u64 state) noexcept : hash_(state) {}
    // FNV-1a over 8-byte words, not bytes: the tables it walks run to tens of MB on a level, and
    // the per-byte fold took fingerprints_of to 77 ms on arena (15 ms this way) against the 30 ms gate.
    void bytes(const void* data, std::size_t size) noexcept {
        const auto* p = static_cast<const u8*>(data);
        std::size_t i = 0;
        for (; i + 8 <= size; i += 8) {
            u64 word;
            std::memcpy(&word, p + i, 8);
            hash_ = (hash_ ^ word) * 0x100000001B3ull;
            hash_ ^= hash_ >> 29;
        }
        for (; i < size; ++i) hash_ = (hash_ ^ p[i]) * 0x100000001B3ull;
        hash_ = (hash_ ^ size) * 0x100000001B3ull;
    }
    template <class T>
    void pod(const T& value) noexcept {
        static_assert(std::is_trivially_copyable_v<T>);
        bytes(&value, sizeof value);
    }
    template <class T>
    void span(const std::vector<T>& values) noexcept {
        pod(static_cast<u64>(values.size()));
        if (!values.empty()) bytes(values.data(), values.size() * sizeof(T));
    }
    u64 value() const noexcept { return hash_; }

private:
    u64 hash_{0xCBF29CE484222325ull};
};

// Resource ids are renumbered when a project is reopened; the referenced resource's name is what stays.
void add_reference(Fnv64& h, const model::Document& doc, ResourceId id) {
    const model::Resource* r = model::find_resource(doc, id);
    h.pod(r != nullptr);
    if (r != nullptr) h.pod(r->name);
}

void add_field(Fnv64& h, const model::Document& doc, const model::FieldValue& field) {
    h.pod(field.kind);
    h.pod(static_cast<u32>(field.v.index()));
    std::visit([&h, &doc](const auto& v) {
        using V = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<V, std::vector<u8>>) {
            h.span(v);
        } else if constexpr (std::is_same_v<V, ResourceId>) {
            add_reference(h, doc, v);
        } else {
            h.pod(v);
        }
    }, field.v);
}

// The systems whose rows the gather places at rest outside CStaticInstance (Gatherer::read_rest_models):
// the goal's and the shown instance models, and CModelCR models. They occlude and emit in the bake.
struct RestModelSystems {
    CsNameHash instance_model = codecs::system_of_type("CInstanceModelCRWin10");
    CsNameHash component_model = codecs::system_of_type("CModelCRWin10");
};

bool is_rest_model_row(const model::ComponentInstance& c, const RestModelSystems& rest) {
    if (static_cast<u64>(c.system) == 0) return false;
    return (c.system == rest.instance_model && static_cast<u64>(c.instance_name) != codecs::kLowspecInstanceModelRow)
           || c.system == rest.component_model;
}

bool owns_rest_model(const model::Actor& actor, const RestModelSystems& rest) {
    return std::any_of(actor.components.begin(), actor.components.end(),
                       [&rest](const model::ComponentInstance& c) { return is_rest_model_row(c, rest); });
}

u64 symbol_in(const model::ComponentInstance& c, const std::optional<FieldId>& field) {
    for (const auto& [id, value] : c.fields) {
        const auto* symbol = field && id == *field ? std::get_if<Symbol64>(&value.v) : nullptr;
        if (symbol != nullptr) return static_cast<u64>(*symbol);
    }
    return 0;
}

// A moving object that draws only models of the map's own. The gather leaves it out by the same rule
// (Gatherer::read_rest_models), so moving, colouring or deleting it leaves the finished lighting as it is.
bool moves_unbaked(const model::Actor& actor, const RestModelSystems& rest, const std::unordered_set<u64>& own_meshes) {
    static const CsNameHash script = codecs::system_of_type("CScriptCRWin10");
    static const std::optional<FieldId> script_asset = codecs::record_field_id(script, "scriptasset");
    static const std::optional<FieldId> model_asset = codecs::record_field_id(codecs::system_of_type("CInstanceModelCRWin10"), "asset");
    bool scripted = false;
    for (const model::ComponentInstance& c : actor.components) {
        if (c.system != script) continue;
        if (symbol_in(c, script_asset) == codecs::kGoalScriptAsset) return false;
        scripted = true;
    }
    return std::ranges::all_of(actor.components, [&](const model::ComponentInstance& c) {
        if (!is_rest_model_row(c, rest)) return true;
        const u64 model = c.system == rest.instance_model ? symbol_in(c, model_asset) : 0;
        return own_meshes.contains(model) && (scripted || !codecs::instance_model_shown_unscripted(actor, model));
    });
}

// The lightmap holds static props (actors with a static-instance component) and the at-rest models
// the gather places, and the scene's lights sit where their owning actors stand. Nothing else an actor
// carries reaches a bake: a spawn point, a script or a physics object moves nothing baked.
u64 actor_hash(const model::Document& doc, const model::Actor& actor, bool prop, bool rest_model, bool owns_light, CsNameHash sim,
               const RestModelSystems& rest) {
    Fnv64 h;
    h.pod(actor.nodeid);
    h.pod(prop);
    h.pod(owns_light);
    h.pod(actor.parent.has_value());
    if (actor.parent) {
        const model::Actor* parent = model::find_actor(doc, *actor.parent);
        h.pod(parent != nullptr ? parent->nodeid : ActorNameHash{});
    }
    h.pod(actor.transform.pos);
    if (!prop && !rest_model) return h.value();
    h.pod(actor.transform.rot);
    h.pod(actor.transform.scale);
    h.pod(actor.visible);
    // The slot is the prop's row in its component table: a duplicate or delete renumbers every later
    // prop's slot, and nothing baked reads it. The pooled indices renumber the same way when an import
    // adds its model to the pool; the keys they index (asset, hlodparent) are hashed.
    const FieldId slot = codecs::slot_field();
    static const std::optional<FieldId> asset_index = codecs::record_field_id(sim, "assetindex");
    static const std::optional<FieldId> hlod_index = codecs::record_field_id(sim, "hlodparentindex");
    for (const model::ComponentInstance* component : model::components_in_canonical_order(actor)) {
        const bool rest_row = is_rest_model_row(*component, rest);
        if (component->system != sim && !rest_row) continue;
        if (rest_row) {
            h.pod(component->system);
            h.pod(component->instance_name);
            for (const auto& [id, value] : model::fields_in_canonical_order(*component)) {
                h.pod(id);
                add_field(h, doc, *value);
            }
            continue;
        }
        h.pod(component->instance_name);
        for (const auto& [id, value] : model::fields_in_canonical_order(*component)) {
            if (id == slot || id == asset_index || id == hlod_index) continue;
            // Collision rides on the same row but light never reads it (EMITLAW: render geometry and
            // material class decide what light passes).
            if (codecs::is_collision_field(id)) continue;
            h.pod(id);
            add_field(h, doc, *value);
        }
    }
    return h.value();
}

// The actors a Document light follows (D10). The stored scene's light_owners is read by import only (R2-8).
std::unordered_set<u32> light_owners(const model::Document& doc) {
    std::unordered_set<u32> owners;
    for (const model::SceneLight& light : doc.lights) {
        if (light.attached_to) owners.insert(static_cast<u32>(*light.attached_to));
    }
    return owners;
}

// The lights the bake gathers: each lowered row (owner pose applied) with its Document light's baked flag, and
// where each reaches. A Document that does not lower hashes its lights as authored, so an edit still moves the
// fingerprint; it has no reach, so surface_states treats any light edit there as level-wide.
void add_lowered_lights(Fnv64& h, const model::Document& doc, std::vector<LightReach>& reach) {
    const Result<codecs::SceneLightTable> lowered = codecs::lower_scene_lights(doc);
    h.pod(lowered.has_value());
    if (lowered.has_value()) {
        h.pod(static_cast<u64>(lowered.value().lights.size()));
        for (const codecs::LoweredLight& l : lowered.value().lights) {
            const bool baked = l.doc_index < doc.lights.size() && doc.lights[l.doc_index].baked;
            h.pod(l.row);
            h.pod(baked);
            static_assert(sizeof(codecs::SceneLight) == sizeof l.row);
            codecs::SceneLight row;
            std::memcpy(&row, l.row.data(), sizeof row);
            Fnv64 one;
            one.pod(l.row);
            one.pod(baked);
            reach.push_back({one.value(), row.position, row.range, row.kind == 2 || (row.flags & 0x100000u) != 0});
        }
        std::sort(reach.begin(), reach.end(), [](const LightReach& a, const LightReach& b) { return a.hash < b.hash; });
        return;
    }
    h.pod(static_cast<u64>(doc.lights.size()));
    for (const model::SceneLight& l : doc.lights) {
        h.pod(l.row);
        h.pod(l.baked);
        h.pod(l.attached_to.has_value());
        if (l.attached_to) h.pod(*l.attached_to);
        h.pod(l.pose);
    }
}

bool is_static_prop(const model::Actor& actor, CsNameHash sim) {
    return std::any_of(actor.components.begin(), actor.components.end(),
                       [sim](const model::ComponentInstance& c) { return c.system == sim; });
}

// The project bodies gather reads: the meshes placed props name, their submeshes' materials and the
// textures those materials bind. An imported model with no prop left changes nothing baked.
std::unordered_set<const model::Resource*> project_bodies_read(const model::Document& doc, CsNameHash sim) {
    std::unordered_set<const model::Resource*> read;
    const std::optional<FieldId> asset_field = codecs::record_field_id(sim, "asset");
    if (!asset_field) return read;
    std::unordered_set<u64> placed;
    for (const model::Actor& actor : doc.actors) {
        for (const model::ComponentInstance& c : actor.components) {
            if (c.system != sim) continue;
            for (const auto& [id, value] : c.fields) {
                const auto* asset = id == *asset_field ? std::get_if<Symbol64>(&value.v) : nullptr;
                if (asset != nullptr) placed.insert(static_cast<u64>(*asset));
            }
        }
    }
    for (const model::Resource& r : doc.resources) {
        const auto* mesh = std::get_if<model::MeshBody>(&r.body);
        if (mesh == nullptr || placed.count(static_cast<u64>(r.name)) == 0) continue;
        read.insert(&r);
        for (const model::MeshSubmesh& sub : mesh->submeshes) {
            const model::Resource* material = model::find_resource(doc, sub.material);
            const auto* body = material != nullptr ? std::get_if<model::MaterialBody>(&material->body) : nullptr;
            if (body == nullptr || !read.insert(material).second) continue;
            for (const model::TextureBinding& b : body->bindings) {
                if (const model::Resource* texture = model::find_resource(doc, b.texture)) read.insert(texture);
            }
        }
    }
    // Stock props draw the edited and converted stock materials, and the maps those bind (tints among them).
    for (const model::Resource& r : doc.resources) {
        std::span<const model::TextureBinding> bound;
        if (const auto* edit = std::get_if<model::MaterialEditBody>(&r.body)) {
            bound = edit->textures;
        } else if (const auto* body = std::get_if<model::MaterialBody>(&r.body); body != nullptr && body->converted_from) {
            read.insert(&r);
            bound = body->bindings;
        }
        for (const model::TextureBinding& b : bound) {
            if (const model::Resource* texture = model::find_resource(doc, b.texture)) read.insert(texture);
        }
    }
    return read;
}

void add_mesh(Fnv64& h, const model::Document& doc, const model::MeshBody& mesh) {
    h.span(mesh.positions);
    h.span(mesh.normals);
    h.span(mesh.tangents);
    h.span(mesh.uv0);
    h.span(mesh.uv1_lightmap);
    h.span(mesh.colors_rgba8);
    h.span(mesh.indices);
    h.pod(static_cast<u64>(mesh.submeshes.size()));
    for (const model::MeshSubmesh& s : mesh.submeshes) {
        h.pod(s.first_index);
        h.pod(s.index_count);
        add_reference(h, doc, s.material);
    }
}

// What a re-import changes on the props drawing the mesh: a new shape hatches those props, not the level.
u64 mesh_shape(const model::MeshBody& mesh) {
    Fnv64 h;
    h.span(mesh.positions);
    h.span(mesh.normals);
    h.span(mesh.uv0);
    h.span(mesh.uv1_lightmap);
    h.span(mesh.colors_rgba8);
    h.span(mesh.indices);
    for (const model::MeshSubmesh& s : mesh.submeshes) {
        h.pod(s.first_index);
        h.pod(s.index_count);
    }
    return h.value();
}

void add_params(Fnv64& h, const std::vector<model::MaterialParam>& params) {
    h.pod(static_cast<u64>(params.size()));
    for (const model::MaterialParam& p : params) {
        h.pod(p.name);
        h.pod(p.count);
        h.pod(p.value);
    }
}

void add_material(Fnv64& h, const model::Document& doc, const model::MaterialBody& material) {
    h.pod(material.blendmode);
    h.pod(material.mattype);
    h.pod(material.flags);
    h.pod(material.bakecolor);
    add_reference(h, doc, material.shaderset);
    h.pod(static_cast<u64>(material.bindings.size()));
    for (const model::TextureBinding& b : material.bindings) {
        h.pod(b.input_name);
        add_reference(h, doc, b.texture);
    }
    h.pod(static_cast<u64>(material.scalar_params.size()));
    for (const auto& [name, value] : material.scalar_params) {
        h.pod(name);
        h.pod(value);
    }
    // Hashed only when authored, so a material without them keeps the fingerprint it had before they existed.
    if (!material.params.empty()) add_params(h, material.params);
    if (material.converted_from) {
        h.pod(*material.converted_from);
        h.pod(material.converted_from_sha);
    }
    if (!material.stock_textures.empty()) h.span(material.stock_textures);
}

void add_material_edit(Fnv64& h, const model::Document& doc, const model::MaterialEditBody& edit) {
    h.pod(edit.base);
    h.pod(edit.base_sha);
    add_params(h, edit.params);
    h.pod(static_cast<u64>(edit.textures.size()));
    for (const model::TextureBinding& b : edit.textures) {
        h.pod(b.input_name);
        add_reference(h, doc, b.texture);
    }
    h.span(edit.stock_textures);
    h.pod(static_cast<u64>(edit.texture_tints.size()));
    for (const model::TextureTint& t : edit.texture_tints) {
        h.pod(t.input);
        h.pod(t.base_texture);
        h.pod(t.base_sha);
        h.pod(t.tint);
        h.pod(t.mode);
    }
}

void add_model_edit(Fnv64& h, const model::ModelEditBody& edit) {
    h.pod(edit.base);
    h.pod(edit.base_sha);
    h.pod(static_cast<u64>(edit.kept.size()));
    for (const std::vector<model::KeptRange>& row : edit.kept) {
        h.pod(static_cast<u64>(row.size()));
        h.span(row);
    }
    h.span(edit.materials);
    h.span(edit.colour0_map);
    // A cut changes the geometry the bake lights, so it marks the prop's lighting out of date.
    for (const model::ModelCut& cut : edit.cuts) {
        h.pod(cut.box.pos);
        h.pod(cut.box.rot);
        h.pod(cut.box.half);
        h.pod(static_cast<u8>(cut.caps));
    }
    // lod_bands stays out: only the near level casts and is charted, and the export lights every coarser level from the
    // near one's texels, so new levels or distances need no new bake.
}

void add_texture(Fnv64& h, const model::TextureBody& texture) {
    h.pod(texture.dxgi_format);
    h.pod(static_cast<u64>(texture.mips.size()));
    for (const model::TextureMip& mip : texture.mips) {
        h.pod(mip.width);
        h.pod(mip.height);
        h.span(mip.blocks);
    }
}

void add_shader_set(Fnv64& h, const model::ShaderSetBody& shaders) {
    for (const model::ShaderStage& stage : shaders.stages) {
        h.pod(stage.name);
        h.span(stage.bytecode);
    }
    h.span(shaders.inputs);
    h.pod(shaders.gpu_companion_size);
}

// The static-instance table ("Change material") is one of these.
void add_opaque(Fnv64& h, const model::OpaqueBody& opaque) {
    h.pod(opaque.layout);
    h.pod(static_cast<u64>(opaque.fields.size()));
    for (const model::OpaqueRawField& field : opaque.fields) {
        h.pod(field.id);
        h.pod(field.kind);
        h.span(field.bytes);
    }
}

// Gather reads exactly these Opaque tables (bake_inputs.cpp, opaque_named). Every other Opaque body
// is a component table of systems the bake never sees: dynamic actors are not occluders (D13) and
// are lit from the volumes at runtime, so neither key has a term for them and hashing their tables
// would report a physics-object duplicate as "out of date" with both keys unchanged.
bool g_tables_whole_mutant = false;

// The gather tables split by owner: what every surface reads (`shared`), and by nodeid the lightmap rows each
// placed prop draws with (its row source's UV spans), its carry recipe and its donor charts. A copy appends its
// own rows, so hashing the whole tables level-wide would read every surface out of date after a copy, and a
// "new objects only" bake could never cover it. nullopt: a table does not decode, so hash them whole.
struct SplitTables {
    u64 shared{};
    std::unordered_map<u64, u64> own_rows;
};

std::optional<SplitTables> split_gather_tables(const model::Document& doc, const model::OpaqueBody& si, const model::OpaqueBody& uv) {
    Result<std::vector<u8>> table_bytes = codecs::static_instance_model_from_body(si);
    Result<std::vector<u8>> pool = codecs::lightmap_uv_model_from_body(uv);
    if (!table_bytes.ok() || !pool.ok()) return std::nullopt;
    Result<codecs::StaticInstanceResource> table = codecs::decode_static_instance_resource(table_bytes.value());
    Result<codecs::CarryRecipes> recipes = codecs::recorded_carry_recipes(uv);
    Result<codecs::DonorCharts> donors = codecs::recorded_donor_charts(uv);
    if (!table.ok() || !recipes.ok() || !donors.ok()) return std::nullopt;
    const codecs::StaticInstanceResource& t = table.value();
    const std::span<const u8> vertices = pool.value();

    // The instance and mesh rows and the actor set are emitted from each prop's own fields (hashed per actor);
    // the pool's size word follows the rows.
    Fnv64 shared;
    shared.span(t.assets);
    shared.span(t.shadersets);
    shared.span(t.resource_map);
    for (const codecs::StaticTableHeader& h : t.headers) {
        shared.pod(h.alignment);
        shared.pod(h.flags);
        shared.pod(h.grow_chunk);
        shared.pod(h.map_word);
    }
    shared.pod(t.word_168);
    for (const model::OpaqueRawField& field : si.fields) {
        if (field.id == FieldId{1}) continue;   // the table, read above
        shared.pod(field.id);
        shared.span(field.bytes);
    }
    for (const model::OpaqueRawField& field : uv.fields) {
        if (field.id == FieldId{1} || field.id == FieldId{6} || field.id == FieldId{8}) continue;   // pool, donors, recipes
        shared.pod(field.id);
        shared.span(field.bytes);
    }

    const auto rows_of = [&](u64 owner) {
        Fnv64 h;
        for (u32 m = 0;; ++m) {
            const codecs::StaticInstanceMesh* row = codecs::find_lightmap_mesh(t, codecs::lightmap_mesh_key(owner, m));
            if (row == nullptr) break;
            const std::size_t first = std::size_t{row->first_lightmap_vertex} * 4, bytes = std::size_t{row->lightmap_vertex_count} * 4;
            if (first + bytes > vertices.size()) return std::optional<u64>();
            h.pod(row->bake_id);
            h.pod(row->lightmap_vertex_count);
            h.bytes(vertices.data() + first, bytes);
        }
        return std::optional<u64>(h.value());
    };
    SplitTables out;
    out.shared = shared.value();
    for (const auto& [nodeid, source] : codecs::lightmap_row_sources(doc, t)) {
        const std::optional<u64> rows = rows_of(source);
        if (!rows) return std::nullopt;
        Fnv64 h;
        h.pod(source);
        h.pod(*rows);
        out.own_rows[nodeid] = h.value();
    }
    const auto fold = [&](u64 nodeid, const auto& add) {
        Fnv64 h(out.own_rows[nodeid]);
        add(h);
        out.own_rows[nodeid] = h.value();
    };
    for (const auto& [nodeid, recipe] : recipes.value()) {
        fold(nodeid, [&](Fnv64& h) {
            h.pod(recipe.owner);
            h.span(recipe.owner_counts);
            h.pod(recipe.pose);
            for (const auto& row : recipe.rows) {
                h.pod(static_cast<u64>(row.size()));
                h.span(row);
            }
        });
    }
    for (const auto& [nodeid, charts] : donors.value()) fold(nodeid, [&](Fnv64& h) { h.span(charts); });
    return out;
}

bool gather_reads_opaque(ResourceNameHash name) {
    static const std::array<ResourceNameHash, 3> read = {
        static_cast<ResourceNameHash>(rad_hash_seeded(~0ull, codecs::static_instance_emitter().type_name)),
        static_cast<ResourceNameHash>(rad_hash_seeded(~0ull, codecs::lightmap_uv_emitter().type_name)),
        static_cast<ResourceNameHash>(rad_hash_seeded(~0ull, codecs::scene_emitter().type_name)),
    };
    return std::find(read.begin(), read.end(), name) != read.end();
}

template <class B>
constexpr bool kNeverBakeInput = std::is_same_v<B, model::SoundBankBody> || std::is_same_v<B, model::SoundEventBody>
                                 || std::is_same_v<B, model::FontBody> || std::is_same_v<B, model::LanguageTableBody>
                                 || std::is_same_v<B, std::shared_ptr<model::ScriptGraphBody>>
                                 || std::is_same_v<B, model::UICanvasBody>
                                 || std::is_same_v<B, model::ParticleEffectEditBody>
                                 || std::is_same_v<B, model::CollisionIntentBody>
                                 || std::is_same_v<B, model::NavIntentBody>;

// A body kind added to ModelFragment stops this compiling until it is hashed or ruled out.
template <class B>
void add_surface_body([[maybe_unused]] Fnv64& h, [[maybe_unused]] const model::Document& doc, [[maybe_unused]] const B& body) {
    if constexpr (std::is_same_v<B, model::MeshBody>) {
        add_mesh(h, doc, body);
    } else if constexpr (std::is_same_v<B, model::MaterialBody>) {
        add_material(h, doc, body);
    } else if constexpr (std::is_same_v<B, model::TextureBody>) {
        add_texture(h, body);
    } else if constexpr (std::is_same_v<B, model::ShaderSetBody>) {
        add_shader_set(h, body);
    } else if constexpr (std::is_same_v<B, model::OpaqueBody>) {
        add_opaque(h, body);
    } else if constexpr (std::is_same_v<B, model::MaterialEditBody>) {
        add_material_edit(h, doc, body);
    } else if constexpr (std::is_same_v<B, model::ModelEditBody>) {
        add_model_edit(h, body);
    } else if constexpr (std::is_same_v<B, model::ParticleBody> || std::is_same_v<B, model::SkeletonBody>
                         || std::is_same_v<B, model::AnimSetBody>) {
        h.pod(body.layout);
        h.span(body.raw);
    } else {
        static_assert(kNeverBakeInput<B>, "decide whether this body kind can change the baked lighting");
    }
}

}  // namespace

u64 backdrop_fingerprint(const model::Document& doc) {
    if (doc.backdrop_source.level.empty() && doc.hidden_backdrop.empty() && doc.backdrop_materials.empty()) return 0;
    Fnv64 h;
    h.bytes(doc.backdrop_source.level.data(), doc.backdrop_source.level.size());
    h.span(doc.hidden_backdrop);
    h.pod(static_cast<u64>(doc.backdrop_materials.size()));
    for (const model::BackdropMaterial& m : doc.backdrop_materials) {
        h.pod(m.piece);
        h.pod(m.material);
        h.pod(m.shaderset);
        h.pod(m.element);
    }
    return h.value();
}

namespace {

// Every bake-input resource, the walk that dominates fingerprints_of: the tables run to tens of MB.
void walk_resources(const model::Document& doc, CsNameHash sim, FingerprintMemo& memo) {
    const std::unordered_set<const model::Resource*> project_read = project_bodies_read(doc, sim);
    Fnv64 lights, surfaces, volumes, probes;
    const auto opaque = [&](std::string_view type_name) -> const model::OpaqueBody* {
        const auto name = static_cast<ResourceNameHash>(rad_hash_seeded(~0ull, type_name));
        for (const model::Resource& r : doc.resources) {
            if (r.name == name) return std::get_if<model::OpaqueBody>(&r.body);
        }
        return nullptr;
    };
    const model::OpaqueBody* si = opaque(codecs::static_instance_emitter().type_name);
    const model::OpaqueBody* uv = opaque(codecs::lightmap_uv_emitter().type_name);
    std::optional<SplitTables> split;
    if (si != nullptr && uv != nullptr && !g_tables_whole_mutant) split = split_gather_tables(doc, *si, *uv);
    memo.own_rows.clear();
    memo.mesh_shapes.clear();
    if (split) {
        surfaces.pod(split->shared);
        memo.own_rows = std::move(split->own_rows);
    }
    for (const model::Resource* r : model::resources_in_canonical_order(doc)) {
        if (!model::is_bake_input(r->kind)) continue;
        std::visit([&](const auto& body) {
            using B = std::decay_t<decltype(body)>;
            if constexpr (std::is_same_v<B, model::LightingIntentBody>) {
                lights.pod(r->name);
                lights.span(body.lights);
                lights.pod(body.atlas_size);
                lights.pod(body.bounces);
                volumes.pod(r->name);
                volumes.span(body.volumes);
            } else if constexpr (std::is_same_v<B, model::ProbeSetBody>) {
                probes.pod(r->name);
                probes.span(body.placements);
            } else if constexpr (std::is_same_v<B, model::PostProcessBody>) {
                return;   // the look reaches a bake only through probe_look_terms, hashed below (C-LOOK)
            } else if constexpr (std::is_same_v<B, model::OpaqueBody>) {
                if (!gather_reads_opaque(r->name)) return;
                if (split && (&body == si || &body == uv)) return;
                surfaces.pod(r->kind);
                surfaces.pod(r->name);
                add_opaque(surfaces, body);
            } else if constexpr (std::is_same_v<B, model::MeshBody> || std::is_same_v<B, model::MaterialBody>
                                 || std::is_same_v<B, model::TextureBody>) {
                if (project_read.count(r) == 0) return;
                surfaces.pod(r->kind);
                surfaces.pod(r->name);
                add_surface_body(surfaces, doc, body);
                if constexpr (std::is_same_v<B, model::MeshBody>) memo.mesh_shapes[static_cast<u64>(r->name)] = mesh_shape(body);
            } else {
                surfaces.pod(r->kind);
                surfaces.pod(r->name);
                add_surface_body(surfaces, doc, body);
            }
        }, r->body);
    }
    memo.walked_lights = lights.value();
    memo.surfaces = surfaces.value();
    memo.volumes = volumes.value();
    memo.probes = probes.value();
}

}  // namespace

LightingFingerprints fingerprints_of(const model::Document& doc, FingerprintMemo& memo) {
    LightingFingerprints out;
    out.backdrop = backdrop_fingerprint(doc);
    for (const auto nodeid : doc.kept_bakes) out.kept.push_back(static_cast<u64>(nodeid));
    const CsNameHash sim = codecs::static_instance_system();
    const std::unordered_set<u32> owners = light_owners(doc);
    const RestModelSystems rest;
    const std::optional<FieldId> asset_field = codecs::record_field_id(sim, "asset");
    std::unordered_map<u64, u64> prop_asset;   // by nodeid
    std::unordered_set<u64> own_meshes;
    for (const model::Resource& r : doc.resources)
        if (r.kind == model::ResourceKind::Mesh) own_meshes.insert(static_cast<u64>(r.name));
    for (const model::Actor& actor : doc.actors) {
        const bool prop = is_static_prop(actor, sim);
        if (prop && asset_field) {
            for (const model::ComponentInstance& c : actor.components) {
                if (c.system != sim) continue;
                for (const auto& [id, value] : c.fields) {
                    const auto* asset = id == *asset_field ? std::get_if<Symbol64>(&value.v) : nullptr;
                    if (asset != nullptr) prop_asset[static_cast<u64>(actor.nodeid)] = static_cast<u64>(*asset);
                }
            }
        }
        const bool rest_model = !perf::mutant("rest_model_unfingerprinted") && owns_rest_model(actor, rest)
                                && !moves_unbaked(actor, rest, own_meshes);
        const bool owns_light = owners.count(static_cast<u32>(actor.id)) != 0;
        if (prop || rest_model || owns_light) {
            out.instances.push_back(
                {actor.nodeid, actor.id, actor_hash(doc, actor, prop, rest_model, owns_light, sim, rest), actor.transform.pos});
        }
    }
    std::sort(out.instances.begin(), out.instances.end(), [](const InstanceFingerprint& a, const InstanceFingerprint& b) {
        return a.nodeid != b.nodeid ? a.nodeid < b.nodeid : a.hash < b.hash;
    });

    Fnv64 look;
    // Exactly the terms the probes key carries: C-LOOK (probe_look_tests) fails if a look field that
    // changes a captured face is missing here, or one that changes none is present.
    const ProbeLookTerms look_terms = probe_look_terms(doc);
    look.pod(look_terms.world_ambient);
    look.pod(look_terms.emissive_look_scale);
    look.pod(look_terms.captured_words);
    out.probe_look = look.value();

    if (!memo.resources_valid) {
        walk_resources(doc, sim, memo);
        memo.resources_valid = true;
        memo.lights_valid = false;   // the lights tail folds onto the walk's lights hash
    }
    if (!memo.lights_valid) {
        Fnv64 lights(memo.walked_lights);
        // Hashed only when authored, so a map without one keeps the fingerprint it had before the field existed.
        if (const std::optional<Rgb> environment = environment_radiance(doc)) lights.pod(*environment);
        memo.light_reach.clear();
        add_lowered_lights(lights, doc, memo.light_reach);
        memo.lights = lights.value();
        memo.lights_valid = true;
    }
    out.lights = memo.lights;
    out.light_reach = memo.light_reach;
    out.materials = memo.surfaces;
    for (InstanceFingerprint& f : out.instances) {
        const auto own = memo.own_rows.find(static_cast<u64>(f.nodeid));
        if (own != memo.own_rows.end()) {
            Fnv64 h(f.hash);
            h.pod(own->second);
            f.hash = h.value();
        }
        const auto asset = prop_asset.find(static_cast<u64>(f.nodeid));
        const auto shape = asset != prop_asset.end() ? memo.mesh_shapes.find(asset->second) : memo.mesh_shapes.end();
        if (shape != memo.mesh_shapes.end()) {
            Fnv64 h(f.hash);
            h.pod(shape->second);
            f.hash = h.value();
        }
    }
    out.volumes = memo.volumes;
    out.probe_positions = memo.probes;
    return out;
}

LightingFingerprints fingerprints_of(const model::Document& doc) {
    FingerprintMemo memo;
    return fingerprints_of(doc, memo);
}

void forget_edited(FingerprintMemo& memo, const model::Document& doc, std::span<const model::SceneDelta> deltas) {
    using model::DeltaKind;
    for (const model::SceneDelta& d : deltas) {
        switch (d.kind) {
            case DeltaKind::TransformChanged:
                // A light follows its owner's pose; nothing else in the memo reads a transform.
                if (std::any_of(doc.lights.begin(), doc.lights.end(),
                                [&](const model::SceneLight& l) { return l.attached_to == d.actor; })) {
                    memo.lights_valid = false;
                }
                break;
            case DeltaKind::LightChanged: memo.lights_valid = false; break;
            // A component edit can change which project meshes a placed prop draws.
            case DeltaKind::ComponentChanged: memo.resources_valid = false; break;
            // It replaces one ComponentChanged per renumbered actor, so it forgets what they did.
            case DeltaKind::SlotsShifted:
                if (!perf::mutant("ignore_slots_shifted")) memo.resources_valid = false;
                break;
            default: memo = {}; return;
        }
    }
}


bool level_lighting_changed(const LightingFingerprints& now, const LightingFingerprints& baked) {
    return now.lights != baked.lights || now.materials != baked.materials || now.layers != baked.layers
           || now.volumes != baked.volumes || now.calibration != baked.calibration;
}

StaleSummary compare(const LightingFingerprints& now, const LightingFingerprints& baked) {
    StaleSummary s;
    auto a = now.instances.begin();
    auto b = baked.instances.begin();
    while (a != now.instances.end() || b != baked.instances.end()) {
        if (b == baked.instances.end() || (a != now.instances.end() && a->nodeid < b->nodeid)) {
            ++s.changed_instances;
            ++s.added_instances;
            s.hatch.push_back(a->actor);
            ++a;
        } else if (a == now.instances.end() || b->nodeid < a->nodeid) {
            ++s.changed_instances;   // removed: nothing left to hatch
            ++b;
        } else {
            if (a->hash != b->hash) {
                ++s.changed_instances;
                s.hatch.push_back(a->actor);
            }
            ++a;
            ++b;
        }
    }
    std::sort(s.hatch.begin(), s.hatch.end());
    s.lights_changed = now.lights != baked.lights;
    s.materials_changed = now.materials != baked.materials;
    s.look_changed = now.probe_look != baked.probe_look;
    s.layers_changed = now.layers != baked.layers;
    s.settings_changed = level_lighting_changed(now, baked);
    s.lighting_stale = s.changed_instances != 0 || s.settings_changed;
    s.probes_stale = s.lighting_stale || s.look_changed || now.probe_positions != baked.probe_positions || now.backdrop != baked.backdrop;
    return s;
}

namespace {
bool g_self_only_mutant = false;
bool g_origins_mutant = false;
bool g_light_hatch_mutant = false;

f32 gap(f32 lo_a, f32 hi_a, f32 lo_b, f32 hi_b) { return std::max({0.f, lo_a - hi_b, lo_b - hi_a}); }

f32 gap_squared(const Aabb& a, const Aabb& b) {
    const f32 x = gap(a.lo.x, a.hi.x, b.lo.x, b.hi.x);
    const f32 y = gap(a.lo.y, a.hi.y, b.lo.y, b.hi.y);
    const f32 z = gap(a.lo.z, a.hi.z, b.lo.z, b.hi.z);
    return x * x + y * y + z * z;
}

Aabb point_box(const Vec3& p) { return {p, p}; }

Aabb shifted(const Aabb& box, const Vec3& from, const Vec3& to) {
    const Vec3 d{to.x - from.x, to.y - from.y, to.z - from.z};
    return {{box.lo.x + d.x, box.lo.y + d.y, box.lo.z + d.z}, {box.hi.x + d.x, box.hi.y + d.y, box.hi.z + d.z}};
}

const Aabb* bounds_of(std::span<const NodeBounds> bounds, ActorNameHash nodeid) {
    const auto at = std::lower_bound(bounds.begin(), bounds.end(), nodeid,
                                     [](const NodeBounds& b, ActorNameHash id) { return b.nodeid < id; });
    return at != bounds.end() && at->nodeid == nodeid ? &at->box : nullptr;
}
}  // namespace

void set_surface_states_mutant(std::string_view name) {
    g_self_only_mutant = name == "self-only";
    g_origins_mutant = name == "origins";
    g_light_hatch_mutant = name == "light-hatch";
    g_tables_whole_mutant = name == "tables-whole";
}

std::vector<InstanceBakeState> surface_states(const LightingFingerprints& now, const LightingFingerprints& baked,
                                              std::span<const NodeBounds> bounds) {
    std::vector<InstanceBakeState> out;
    out.reserve(now.instances.size());
    for (const InstanceFingerprint& f : now.instances) out.push_back({f.actor, SurfaceState::Current});
    if (g_origins_mutant) bounds = {};

    const auto box_now = [&](const InstanceFingerprint& f) {
        const Aabb* box = bounds_of(bounds, f.nodeid);
        return box != nullptr ? *box : point_box(f.position);
    };
    const auto box_before = [&](const InstanceFingerprint& was, const InstanceFingerprint* is) {
        const Aabb* box = bounds_of(bounds, was.nodeid);
        if (box == nullptr) return point_box(was.position);
        return is != nullptr ? shifted(*box, is->position, was.position) : *box;
    };
    struct Reach { Aabb box; f32 needs{}, may{}; };   // distances from the box; needs: a light's range (light-hatch mutant)
    std::vector<Reach> changes;
    bool everything = now.materials != baked.materials || now.volumes != baked.volumes
                      || now.calibration != baked.calibration || now.layers != baked.layers;

    auto a = now.instances.begin();
    auto b = baked.instances.begin();
    while (a != now.instances.end() || b != baked.instances.end()) {
        const bool only_now = b == baked.instances.end() || (a != now.instances.end() && a->nodeid < b->nodeid);
        const bool only_baked = !only_now && (a == now.instances.end() || b->nodeid < a->nodeid);
        if (only_now) {
            out[static_cast<std::size_t>(a - now.instances.begin())].state = SurfaceState::NeedsBake;
            changes.push_back({box_now(*a), 0.f, kNeighbourRadius});
            ++a;
        } else if (only_baked) {
            changes.push_back({box_before(*b, nullptr), 0.f, kNeighbourRadius});
            ++b;
        } else {
            if (a->hash != b->hash) {
                out[static_cast<std::size_t>(a - now.instances.begin())].state = SurfaceState::NeedsBake;
                changes.push_back({box_now(*a), 0.f, kNeighbourRadius});
                changes.push_back({box_before(*b, &*a), 0.f, kNeighbourRadius});
            }
            ++a;
            ++b;
        }
    }

    if (now.lights != baked.lights) {
        // No reach on either side (lowering refused) or an edit no row shows (sun, environment): level-wide.
        bool row_changed = false;
        const auto add_light = [&](const LightReach& l) {
            row_changed = true;
            if (l.everywhere) everything = true;
            else changes.push_back({point_box(l.position), l.range, l.range + kNeighbourRadius});
        };
        auto x = now.light_reach.begin();
        auto y = baked.light_reach.begin();
        while (x != now.light_reach.end() || y != baked.light_reach.end()) {
            if (y == baked.light_reach.end() || (x != now.light_reach.end() && x->hash < y->hash)) add_light(*x++);
            else if (x == now.light_reach.end() || y->hash < x->hash) add_light(*y++);
            else { ++x; ++y; }
        }
        if (!row_changed || now.light_reach.empty() || baked.light_reach.empty()) everything = true;
    }

    // Only an object's own change (added, moved, edited) makes it NeedsBake: a light or
    // level-wide change leaves the objects it reaches MayBeOutdated, and the status says to run Bake Lighting.
    if (!g_self_only_mutant) {
        for (std::size_t i = 0; i < out.size(); ++i) {
            if (out[i].state == SurfaceState::NeedsBake) continue;
            if (everything) {
                out[i].state = g_light_hatch_mutant ? SurfaceState::NeedsBake : SurfaceState::MayBeOutdated;
                continue;
            }
            const Aabb at = box_now(now.instances[i]);
            for (const Reach& c : changes) {
                const f32 d2 = gap_squared(at, c.box);
                if (g_light_hatch_mutant && c.needs > 0.f && d2 <= c.needs * c.needs) {
                    out[i].state = SurfaceState::NeedsBake;
                    break;
                }
                if (d2 <= c.may * c.may) out[i].state = SurfaceState::MayBeOutdated;
            }
        }
    }
    std::sort(out.begin(), out.end(), [](const InstanceBakeState& l, const InstanceBakeState& r) { return l.actor < r.actor; });
    return out;
}

std::vector<ActorId> out_of_date_actors(std::span<const InstanceBakeState> states) {
    std::vector<ActorId> out;
    for (const InstanceBakeState& s : states)
        if (s.state == SurfaceState::NeedsBake) out.push_back(s.actor);
    std::sort(out.begin(), out.end());
    return out;
}

StockState stock_state(const LightingFingerprints& now, const LightingFingerprints& stock) {
    // calibration is left out: it changes our bakes, never the stock bytes.
    StockState s;
    const bool scene_is_stock = now.instances == stock.instances && now.lights == stock.lights && now.materials == stock.materials
                                && now.volumes == stock.volumes && now.layers == stock.layers;
    // An empty light map is no stock lighting to keep; the level's own probes still are.
    s.lightmap_is_stock = scene_is_stock && !stock.lightmap_empty;
    s.probes_are_stock = scene_is_stock && now.probe_look == stock.probe_look
                         && now.probe_positions == stock.probe_positions && now.backdrop == stock.backdrop;
    return s;
}

}  // namespace echo::bakes
