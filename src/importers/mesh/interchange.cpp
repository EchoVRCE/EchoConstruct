#include <echo/importers/mesh/interchange.hpp>
#include <echo/importers/mesh/lightmap_uv.hpp>

#include <echo/codecs/emitters.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <cmath>
#include <map>
#include <span>
#include <string_view>
#include <unordered_set>

#include "png.hpp"
#include "readers.hpp"
#include "texture_source.hpp"

namespace echo::importers::mesh {
namespace {

Diagnostic diag(Severity severity, std::string code, std::string message, std::string subject,
                std::optional<std::string> spec = std::nullopt) {
    Diagnostic d;
    d.severity = severity;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = std::move(subject);
    d.spec_id = std::move(spec);
    return d;
}

model::FieldValue u32_value(u32 v) {
    model::FieldValue value;
    value.kind = registry::ValueKind::U32;
    value.v = v;
    return value;
}
model::FieldValue f32_value(f32 v) {
    model::FieldValue value;
    value.kind = registry::ValueKind::F32;
    value.v = v;
    return value;
}
model::FieldValue sym_value(Symbol64 v) {
    model::FieldValue value;
    value.kind = registry::ValueKind::Sym;
    value.v = v;
    return value;
}
model::FieldValue vec3_value(Vec3 v) {
    model::FieldValue value;
    value.kind = registry::ValueKind::Vec3;
    value.v = v;
    return value;
}
model::FieldValue quat_value(Quat v) {
    model::FieldValue value;
    value.kind = registry::ValueKind::Quat;
    value.v = v;
    return value;
}

// ── The placement recipe ────────────────────────────────────────────────────────────────
//
// ★★ EVERY CONSTANT BELOW IS MEASURED, AND ITS POPULATION IS THE DEFECT-BEARING SUBSET RATHER THAN
//    THE WHOLE TABLE. `blender_import_tests` phase B censuses these fields over the actors that
//    ACTUALLY CARRY STATIC WORLD GEOMETRY -- the actors this importer is authoring -- and every one
//    of them is single-valued at 100% on that population.
//
// ★★★ AND THE DIFFERENCE BETWEEN THE TWO POPULATIONS IS NOT ACADEMIC. Over ALL 2,087
//     CTransformCR rows of mpl_arena_a, `staticactor` is modal ZERO at 64.9%. Over the 732 rows on
//     actors carrying CStaticInstanceModelCR it is ONE at 100.0%. `staticactor == 0` is the flag
//     CTransformCS::InitTransformCI turns into "no composed static
//     world matrix", so taking the whole-table vote would have authored a level whose geometry
//     collapses -- with every count, name and hash still correct.
//
// ★ `component_flags` AND `lookup_flags` ARE PER TYPE, NOT PER LEVEL. Transform 12 / cull 52 /
//   model 4 / aabb 4 are four different values on the same actor, so one shared constant would be
//   wrong on three of the five components it wrote.
struct Recipe {
    // SncaComponentData::SProperties, shared by every type here.
    static constexpr u32 kActorIdUnset = 0xFFFFu;
    static constexpr u32 kNumPooledUnset = 0xFFFFu;
    static constexpr u64 kUnsetSymbol = 0xFFFFFFFFFFFFFFFFull;
    // The one-byte "unset" the transform's parentxf / model discriminators carry.
    static constexpr u32 kUnsetTypeByte = 255u;

    // STransformCD::SProperties
    static constexpr u32 kTransformLookupFlags = 1;
    static constexpr u32 kTransformComponentFlags = 12;   // PIECompliant | NeedsActorData
    static constexpr u32 kParentType = 0;
    static constexpr u32 kStaticActor = 1;
    static constexpr u32 kTransformOffsetType = 1;

    // SStaticInstanceModelCD::SProperties
    static constexpr u32 kModelLookupFlags = 0;
    static constexpr u32 kModelComponentFlags = 4;        // PIECompliant
    static constexpr u32 kLightMaskBitFlags = 1;
    // ★ A DEFAULT, NOT A LAW. `lodmask` selects which LOD tiers a placement is drawn in, and
    //   the shipped corpus carries tier SUBSETS (3, 7, 15) on a minority of placements --
    //   so this is the value an authored single-tier mesh wants, not a constant of the
    //   format. Published with its own denominator by the harness rather than scored as a
    //   universal, because a law that fails on correct data is the worse failure.
    static constexpr u32 kLodMask = 0xFFFFu;
    static constexpr f32 kLodDistanceScale = 1.0f;
    static constexpr u32 kHlodParentIndexUnset = 0xFFFFu;

    // CFrustumCullCRWin10 / COcclusionCullCRWin10 -- the base record
    static constexpr u32 kCullLookupFlags = 0;
    // PIECompliant | DetachOnParentDisable | IgnorePhysicsOnDetach
    static constexpr u32 kCullComponentFlags = 52;

    // SLevelAABBCD::SProperties
    static constexpr u32 kAabbLookupFlags = 1;
    static constexpr u32 kAabbComponentFlags = 4;
};

// ── Writing a record BY FIELD NAME, from a module that may not link the registry ────────────────
//
// ★ THE PROBLEM THIS SOLVES, AND WHY IT IS NOT A HACK. `FieldAccess::resolve` returns an OPAQUE
//   `FieldRef` with no accessor -- deliberately, so no consumer can name a registry ordinal -- and
//   `DocumentEditor::set_field` takes a `FieldId`. `importers` may not link `spec-registry`
//   (layers.txt), so there is no third way to get from a name to an id.
//
//   `codecs::default_record_fields` DOES hand out every `FieldId` of the record, with no names. So
//   the two are joined once, here: for each name, a one-field probe instance is read through its
//   `FieldRef`, and the id whose probe answers is that name's id. The join costs
//   O(names x fields) ONCE PER EMITTER and nothing per record -- which is the whole reason it is a
//   table built up front rather than a lookup done at every write.
//
// ★ AND AN UNRESOLVED NAME IS A BLOCKING DIAGNOSTIC, NEVER A SKIPPED WRITE. A recipe field whose
//   name the registry no longer knows would otherwise become a silent no-op and the record would
//   ship with that field at its zero value.
class RecordRecipe {
public:
    bool bind(const codecs::CrEmitter& emitter, std::span<const char* const> names,
              std::vector<Diagnostic>& diags) {
        emitter_ = &emitter;
        defaults_ = codecs::default_record_fields(emitter);
        bool ok = true;
        for (const char* name : names) {
            Result<model::FieldRef> ref = model::FieldAccess::resolve(emitter.system, name);
            if (!ref.ok()) {
                for (const Diagnostic& d : ref.diagnostics()) diags.push_back(d);
                ok = false;
                continue;
            }
            bool found = false;
            for (const auto& field : defaults_) {
                model::ComponentInstance probe;
                probe.fields.push_back(field);
                if (model::FieldAccess::read(probe, ref.value()) != nullptr) {
                    ids_.emplace(name, field.first);
                    found = true;
                    break;
                }
            }
            if (!found) {
                diags.push_back(diag(Severity::Blocking, "IMP.RECIPE.FIELD_NOT_IN_RECORD",
                                     std::string("'") + std::string(emitter.type_name)
                                         + "' resolves the field name '" + name
                                         + "' but its default record does not carry that id",
                                     std::string(emitter.type_name)));
                ok = false;
            }
        }
        return ok;
    }

    const codecs::CrEmitter& emitter() const noexcept { return *emitter_; }
    std::span<const std::pair<FieldId, model::FieldValue>> defaults() const noexcept {
        return defaults_;
    }
    // Null only for a name this recipe never bound, which `bind` has already refused.
    const FieldId* id_of(std::string_view name) const noexcept {
        const auto it = ids_.find(name);
        return it == ids_.end() ? nullptr : &it->second;
    }

private:
    const codecs::CrEmitter*                           emitter_{};
    std::vector<std::pair<FieldId, model::FieldValue>> defaults_;
    std::map<std::string, FieldId, std::less<>>        ids_;
};

// The record fields every CR type in this recipe carries, from SncaComponentData::SProperties.
//
// ★ `name` AND `actornodeid` ARE DELIBERATELY ABSENT, AND THE GUARD ABOVE IS WHAT TAUGHT ME
//   THAT. They resolve as field names -- the registry's record layout carries them -- but they
//   are NOT in `default_record_fields`, because the codec keeps ONE seat for a fact that the
//   file lays out twice (03 §4.0): the instance name and the owning actor ride on
//   `ComponentRecord::instance_name` / `::owner`, which `create_component` sets. Writing them
//   as fields would be the second seat this project forbids, and
//   `IMP.RECIPE.FIELD_NOT_IN_RECORD` refused it on the first run rather than letting the write
//   become a silent no-op.
constexpr const char* kCommonFields[] = {"actorid", "numpooled", "lookup_flags",
                                         "component_flags"};

// The set of CR types an authored static-mesh placement carries. `CBaseInstanceModelCS::
// InitBaseInstanceModelCI` addresses an actor's Transform, FrustumCull and OcclusionCull with ONE
// CSymbol64 (03 §3), so the three share the actor's instance name deliberately -- renaming them
// apart is the trap that breaks rendering silently.
struct PlacementRecipes {
    RecordRecipe transform;
    RecordRecipe static_model;
    RecordRecipe frustum_cull;
    RecordRecipe occlusion_cull;
    RecordRecipe level_aabb;

    bool bind(std::vector<Diagnostic>& diags) {
        const auto emitter_for = [&](const char* type_name) -> const codecs::CrEmitter* {
            const auto type = static_cast<ResourceTypeHash>(static_cast<u64>(rad_hash(type_name)));
            const codecs::CrEmitter* e = codecs::cr_emitter_for_type(type);
            if (e == nullptr) {
                diags.push_back(diag(Severity::Blocking, "IMP.RECIPE.NO_EMITTER",
                                     std::string("the codec facade has no emitter for '")
                                         + type_name
                                         + "', so an authored placement of that type cannot be "
                                           "written",
                                     type_name));
            }
            return e;
        };
        static constexpr const char* kTransformNames[] = {
            "actorid",           "numpooled",          "lookup_flags",     "component_flags",
            "init_rotation",     "init_position",      "init_scale",       "parenttype",
            "staticactor",       "parentxf_nodeid",    "parentxf_type",    "parentxf_component",
            "model_nodeid",      "model_type",         "model_component",
            "jointorrefpointname", "transformoffsettype"};
        static constexpr const char* kModelNames[] = {
            "actorid", "numpooled", "lookup_flags", "component_flags", "asset",
            "transformname", "r", "g", "b", "a", "LightMaskBitFlags", "lodmask",
            "loddistancescale", "assetindex", "hlodparent.actor", "hlodparent.name",
            "hlodparentindex"};
        static constexpr const char* kAabbNames[] = {
            "actorid", "numpooled", "lookup_flags", "component_flags", "box.b", "box.t"};

        bool ok = true;
        const auto bind_one = [&](RecordRecipe& recipe, const char* type_name,
                                  std::span<const char* const> names) {
            const codecs::CrEmitter* e = emitter_for(type_name);
            if (e == nullptr) {
                ok = false;
                return;
            }
            if (!recipe.bind(*e, names, diags)) ok = false;
        };
        bind_one(transform, "CTransformCRWin10", kTransformNames);
        bind_one(static_model, "CStaticInstanceModelCRWin10", kModelNames);
        bind_one(frustum_cull, "CFrustumCullCRWin10", kCommonFields);
        bind_one(occlusion_cull, "COcclusionCullCRWin10", kCommonFields);
        bind_one(level_aabb, "CLevelAABBCRWin10", kAabbNames);
        return ok;
    }
};

Vec3 rotate(const Quat& q, Vec3 v) noexcept {
    const Vec3 u{q.x, q.y, q.z};
    const f32 dot_uv = u.x * v.x + u.y * v.y + u.z * v.z;
    const f32 dot_uu = u.x * u.x + u.y * u.y + u.z * u.z;
    const Vec3 cross{u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x};
    const f32 s = q.w * q.w - dot_uu;
    return Vec3{2.f * dot_uv * u.x + s * v.x + 2.f * q.w * cross.x,
                2.f * dot_uv * u.y + s * v.y + 2.f * q.w * cross.y,
                2.f * dot_uv * u.z + s * v.z + 2.f * q.w * cross.z};
}

Quat multiply(const Quat& a, const Quat& b) noexcept {
    return Quat{a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
                a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
                a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
                a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

bool uniform(Vec3 s) noexcept {
    return std::fabs(s.x - s.y) < 1e-5f && std::fabs(s.y - s.z) < 1e-5f;
}

bool identity_rotation(const Quat& q) noexcept {
    return std::fabs(q.x) < 1e-6f && std::fabs(q.y) < 1e-6f && std::fabs(q.z) < 1e-6f
           && std::fabs(std::fabs(q.w) - 1.f) < 1e-6f;
}

// ★ COMPOSITION REFUSES THE CASE IT CANNOT REPRESENT. `parent.scale (non-uniform) * child.rotation`
//   produces SHEAR, and a Trs has nowhere to put shear -- so the composed pose would be silently
//   the wrong shape. Blender writes uniform scales for the overwhelming majority of objects; the
//   minority that does not is named rather than approximated.
bool compose_world(const Trs& parent, const Trs& local, const std::string& child_name, Trs& out,
                   std::vector<Diagnostic>& diags) {
    if (!uniform(parent.scale) && !identity_rotation(local.rot)) {
        diags.push_back(diag(Severity::Blocking, "IMP.NODE.SHEAR_COMPOSE",
                             "node '" + child_name
                                 + "' is rotated under a non-uniformly scaled parent; the composed "
                                   "pose is a shear, which a TRS transform cannot express. Apply "
                                   "the parent's scale in the source and re-export.",
                             child_name, std::string("SR-AXIS-CONVENTION")));
        return false;
    }
    out.rot = multiply(parent.rot, local.rot);
    const Vec3 scaled{local.pos.x * parent.scale.x, local.pos.y * parent.scale.y,
                      local.pos.z * parent.scale.z};
    const Vec3 turned = rotate(parent.rot, scaled);
    out.pos = Vec3{parent.pos.x + turned.x, parent.pos.y + turned.y, parent.pos.z + turned.z};
    out.scale = Vec3{parent.scale.x * local.scale.x, parent.scale.y * local.scale.y,
                     parent.scale.z * local.scale.z};
    return true;
}

// ── The plan: the whole Document, decided before a single field is written ──────────────────────
struct PlannedMesh {
    std::string      name;
    ResourceNameHash id{};
    model::MeshBody  body;
    Aabb             bounds{};
    // Which material each submesh wants, as an index into `materials`; -1 when the source named
    // none. Resolved to a ResourceId during the replay, when the ids exist.
    std::vector<int> submesh_material;
    // ★ `assetindex` IS CONTENT, NOT A DERIVED ECHO OF `asset`. SBaseInstanceModelCD::SResource::
    //   Finalize deduplicates every record's `asset` into a sorted
    //   pool and writes each component's u16 POSITION in it. The ordering is the pool's, and
    //   `blender_import_tests` phase D measures it against the shipped corpus rather than assuming
    //   which of the two 64-bit orderings applies -- signedness is per-table on this project and a
    //   wrong reading round-trips byte-exactly.
    u32              asset_index{};
};

struct PlannedTexture {
    std::string         name;
    ResourceNameHash    id{};
    model::TextureBody  body;
};

struct PlannedMaterial {
    std::string          name;
    ResourceNameHash     id{};
    model::MaterialBody  body;
    // Which planned texture each binding wants, or -1. Resolved to a ResourceId during the replay,
    // when the ids exist -- the same shape the mesh's submesh materials use.
    std::vector<int>     binding_texture;
};

struct PlannedActor {
    std::string   name;
    ActorNameHash nodeid{};
    Trs           world;
    Aabb          world_bounds{};   // the placement's own box, for CLevelAABBCR
    int           mesh{-1};
    int           parent{-1};
};

struct Plan {
    std::vector<PlannedTexture>  textures;
    std::vector<PlannedMesh>     meshes;
    std::vector<PlannedMaterial> materials;
    std::vector<PlannedActor>    actors;
    Aabb                         bounds{};
    bool                         has_bounds{false};
};

// The replay. A BulkTransaction takes the same DocumentEditor a Command does, so an interchange
// import cannot install a Document wholesale any more than the stock one can (03 §6).
class Replay final : public model::BulkTransaction {
public:
    Replay(Plan& plan, const PlacementRecipes& recipes, MeshImportReport& report,
           std::size_t ops_per_slice)
        : plan_(&plan), recipes_(&recipes), report_(&report), budget_(ops_per_slice) {}

    bool step(model::DocumentEditor& editor, std::chrono::milliseconds) override {
        std::size_t spent = 0;
        while (spent < budget_) {
            if (!next(editor)) return false;
            ++spent;
        }
        return true;
    }

    void abort(model::DocumentEditor& editor) override {
        for (ActorId id : actor_ids_) editor.remove_actor(id);
        for (ResourceId id : resource_ids_) editor.remove_resource(id);
        actor_ids_.clear();
        resource_ids_.clear();
    }

private:
    bool next(model::DocumentEditor& editor) {
        switch (phase_) {
            case 0: return create_textures(editor);
            case 1: return create_materials(editor);
            case 2: return create_meshes(editor);
            case 3: return create_actors(editor);
            case 4: return link_parents(editor);
            case 5: return place_components(editor);
            default: return false;
        }
    }

    // Textures first: a material's binding names a ResourceId, and an id that does not exist yet is
    // an id nobody can write.
    bool create_textures(model::DocumentEditor& editor) {
        if (cursor_ >= plan_->textures.size()) {
            advance();
            return true;
        }
        PlannedTexture& t = plan_->textures[cursor_];
        const ResourceId id = editor.create_resource(model::ResourceKind::Texture, t.id);
        texture_ids_.push_back(id);
        resource_ids_.push_back(id);
        editor.set_resource_body(id, t.body);
        ++report_->resources_created;
        ++report_->textures_created;
        ++cursor_;
        return true;
    }

    void advance() {
        cursor_ = 0;
        ++phase_;
    }

    bool create_materials(model::DocumentEditor& editor) {
        if (cursor_ >= plan_->materials.size()) {
            advance();
            return true;
        }
        PlannedMaterial& m = plan_->materials[cursor_];
        for (std::size_t b = 0; b < m.body.bindings.size() && b < m.binding_texture.size(); ++b) {
            const int wanted = m.binding_texture[b];
            m.body.bindings[b].texture =
                wanted >= 0 && static_cast<std::size_t>(wanted) < texture_ids_.size()
                    ? texture_ids_[static_cast<std::size_t>(wanted)]
                    : ResourceId{0};
        }
        const ResourceId id = editor.create_resource(model::ResourceKind::Material, m.id);
        material_ids_.push_back(id);
        resource_ids_.push_back(id);
        editor.set_resource_body(id, m.body);
        ++report_->resources_created;
        ++cursor_;
        return true;
    }

    bool create_meshes(model::DocumentEditor& editor) {
        if (cursor_ >= plan_->meshes.size()) {
            advance();
            return true;
        }
        PlannedMesh& m = plan_->meshes[cursor_];
        // The submesh material ids are only knowable now, so they are filled in here rather than
        // planned as raw integers that something downstream would have to reinterpret.
        for (std::size_t s = 0; s < m.body.submeshes.size(); ++s) {
            const int wanted = m.submesh_material[s];
            m.body.submeshes[s].material =
                wanted >= 0 && static_cast<std::size_t>(wanted) < material_ids_.size()
                    ? material_ids_[static_cast<std::size_t>(wanted)]
                    : ResourceId{0};
        }
        const ResourceId id = editor.create_resource(model::ResourceKind::Mesh, m.id);
        mesh_ids_.push_back(id);
        resource_ids_.push_back(id);
        editor.set_resource_body(id, m.body);
        ++report_->resources_created;
        ++cursor_;
        return true;
    }

    bool create_actors(model::DocumentEditor& editor) {
        if (cursor_ >= plan_->actors.size()) {
            advance();
            return true;
        }
        const PlannedActor& a = plan_->actors[cursor_];
        const ActorId id = editor.create_actor(a.nodeid);
        actor_ids_.push_back(id);
        editor.set_actor_name(id, a.name);
        editor.set_actor_transform(id, a.world);
        editor.set_actor_visible(id, true);
        ++report_->actors_created;
        ++cursor_;
        return true;
    }

    bool link_parents(model::DocumentEditor& editor) {
        if (cursor_ >= plan_->actors.size()) {
            advance();
            return true;
        }
        const PlannedActor& a = plan_->actors[cursor_];
        if (a.parent >= 0 && static_cast<std::size_t>(a.parent) < actor_ids_.size()) {
            editor.set_actor_parent(actor_ids_[cursor_],
                                    actor_ids_[static_cast<std::size_t>(a.parent)]);
        }
        ++cursor_;
        return true;
    }

    // Every field of the record, always. `default_record_fields` supplies the complete set at its
    // zero value and the overrides replace the ones this recipe decides -- so a record can never be
    // short a field, which `author_cr_table` refuses, and a field this packet does not understand
    // is written as its zero rather than left absent.
    void author_component(model::DocumentEditor& editor, ActorId actor,
                          const RecordRecipe& recipe, Symbol64 instance, u32 slot,
                          const std::map<std::string, model::FieldValue>& overrides) {
        const CsNameHash system = recipe.emitter().system;
        editor.create_component(actor, system, instance);
        editor.set_field(actor, system, instance, codecs::slot_field(), u32_value(slot));
        editor.set_field(actor, system, instance, codecs::bitmap_bit_field(), u32_value(0));
        for (const auto& field : recipe.defaults()) {
            editor.set_field(actor, system, instance, field.first, field.second);
        }
        const auto set_named = [&](std::string_view name, const model::FieldValue& v) {
            const FieldId* id = recipe.id_of(name);
            if (id != nullptr) editor.set_field(actor, system, instance, *id, v);
        };
        set_named("actorid", u32_value(Recipe::kActorIdUnset));
        set_named("numpooled", u32_value(Recipe::kNumPooledUnset));
        // `lookup_flags` and `component_flags` are NOT set here: they differ per type and every
        // call site names its own measured value, so a shared default cannot quietly win.
        for (const auto& kv : overrides) set_named(kv.first, kv.second);
        ++report_->components_created;
    }

    bool place_components(model::DocumentEditor& editor) {
        if (cursor_ >= plan_->actors.size()) {
            advance();
            return false;
        }
        const PlannedActor& a = plan_->actors[cursor_];
        const ActorId actor = actor_ids_[cursor_];
        const auto instance = static_cast<Symbol64>(static_cast<u64>(a.nodeid));
        const auto slot = static_cast<u32>(placed_);

        const model::FieldValue unset_symbol =
            sym_value(static_cast<Symbol64>(Recipe::kUnsetSymbol));
        std::map<std::string, model::FieldValue> transform_fields;
        transform_fields.emplace("lookup_flags", u32_value(Recipe::kTransformLookupFlags));
        transform_fields.emplace("component_flags", u32_value(Recipe::kTransformComponentFlags));
        transform_fields.emplace("init_rotation", quat_value(a.world.rot));
        transform_fields.emplace("init_position", vec3_value(a.world.pos));
        transform_fields.emplace("init_scale", vec3_value(a.world.scale));
        transform_fields.emplace("parenttype", u32_value(Recipe::kParentType));
        // ★ THE UNSET SENTINEL IS 0xFFFF...FF AND NOT ZERO. `parentxf`, the model back-reference
        //   and the joint name all default to zero in the record, and zero is a VALID CSymbol64 --
        //   so a transform left at the default declares a parent whose nodeid is 0 rather than no
        //   parent at all. Measured 732/732 as the all-ones sentinel on the shipped rows.
        transform_fields.emplace("parentxf_nodeid", unset_symbol);
        transform_fields.emplace("parentxf_component", unset_symbol);
        transform_fields.emplace("parentxf_type", u32_value(Recipe::kUnsetTypeByte));
        transform_fields.emplace("model_nodeid", unset_symbol);
        transform_fields.emplace("model_component", unset_symbol);
        transform_fields.emplace("model_type", u32_value(Recipe::kUnsetTypeByte));
        transform_fields.emplace("jointorrefpointname", unset_symbol);
        transform_fields.emplace("transformoffsettype", u32_value(Recipe::kTransformOffsetType));
        // ★ THE RENDER GATE. CTransformCS::InitTransformCI writes
        //   `staticactor == 0` into the composed-static-matrix flag, so a world actor left at 0
        //   never gets a static world matrix and its geometry collapses to the origin. This is the
        //   one recipe value that is NOT the corpus's modal value -- stock levels carry both, and
        //   an authored static mesh is by definition the static kind.
        transform_fields.emplace("staticactor", u32_value(Recipe::kStaticActor));
        author_component(editor, actor, recipes_->transform, instance, slot,
                         transform_fields);

        if (a.mesh >= 0 && static_cast<std::size_t>(a.mesh) < plan_->meshes.size()) {
            const PlannedMesh& m = plan_->meshes[static_cast<std::size_t>(a.mesh)];
            std::map<std::string, model::FieldValue> model_fields;
            model_fields.emplace("lookup_flags", u32_value(Recipe::kModelLookupFlags));
            model_fields.emplace("component_flags", u32_value(Recipe::kModelComponentFlags));
            model_fields.emplace("hlodparent.actor", unset_symbol);
            model_fields.emplace("hlodparent.name", unset_symbol);
            model_fields.emplace("hlodparentindex", u32_value(Recipe::kHlodParentIndexUnset));
            model_fields.emplace("asset", sym_value(static_cast<Symbol64>(static_cast<u64>(m.id))));
            model_fields.emplace("transformname", sym_value(instance));
            model_fields.emplace("r", f32_value(1.f));
            model_fields.emplace("g", f32_value(1.f));
            model_fields.emplace("b", f32_value(1.f));
            model_fields.emplace("a", f32_value(1.f));
            model_fields.emplace("LightMaskBitFlags", u32_value(Recipe::kLightMaskBitFlags));
            model_fields.emplace("lodmask", u32_value(Recipe::kLodMask));
            model_fields.emplace("loddistancescale", f32_value(Recipe::kLodDistanceScale));
            model_fields.emplace("assetindex", u32_value(m.asset_index));
            author_component(editor, actor, recipes_->static_model, instance, slot,
                             model_fields);

            std::map<std::string, model::FieldValue> cull_fields;
            cull_fields.emplace("lookup_flags", u32_value(Recipe::kCullLookupFlags));
            cull_fields.emplace("component_flags", u32_value(Recipe::kCullComponentFlags));
            author_component(editor, actor, recipes_->frustum_cull, instance, slot, cull_fields);
            author_component(editor, actor, recipes_->occlusion_cull, instance, slot, cull_fields);

            std::map<std::string, model::FieldValue> aabb_fields;
            aabb_fields.emplace("lookup_flags", u32_value(Recipe::kAabbLookupFlags));
            aabb_fields.emplace("component_flags", u32_value(Recipe::kAabbComponentFlags));
            // ★ THE AABB IS THE PLACEMENT'S WORLD BOX, NOT THE MESH'S OWN. `SLevelAABBCD` is the
            //   per-INSTANCE world AABB the engine culls against, so a mesh-local box would cull
            //   every placement at the origin.
            aabb_fields.emplace("box.b", vec3_value(a.world_bounds.lo));
            aabb_fields.emplace("box.t", vec3_value(a.world_bounds.hi));
            author_component(editor, actor, recipes_->level_aabb, instance, slot,
                             aabb_fields);
            ++placed_;
        }
        ++cursor_;
        return true;
    }

    Plan*                    plan_;
    const PlacementRecipes*  recipes_;
    MeshImportReport*        report_;
    std::size_t              budget_;
    std::size_t              phase_{0};
    std::size_t              cursor_{0};
    std::size_t              placed_{0};
    std::vector<ActorId>     actor_ids_;
    std::vector<ResourceId>  resource_ids_;
    std::vector<ResourceId>  material_ids_;
    std::vector<ResourceId>  mesh_ids_;
    std::vector<ResourceId>  texture_ids_;
};

std::string lowercase_extension(const std::filesystem::path& p) {
    std::string ext = echo::path_utf8(p.extension());
    for (char& c : ext) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return ext;
}

// ── The movable recipe ──────────────────────────────────────────────────────────────────────────
//
// Stock builds a script-movable model as a bare parent actor (CTransformCR only) with one child
// actor per mesh, linked by the actor table. Teleporting the parent moves its scene node, and each
// child's CInstanceModelCS re-reads its transform every Update. Measured by movable_import_tests over
// the bare parents of mpl_arena_a, mpl_combat_dyson and mpl_lobby_b2: 47/47 parents and 103/103
// model children carry every value below. There are no static-instance, lightmap or level-AABB rows:
// CInstanceModelCR is lit by the level's probes.
struct MovableRecipe {
    // Every stock row of these types carries its system's default instance name.
    static constexpr u64 kTransformName = 0xABFE651C8D260515ull;
    static constexpr u64 kInstanceModelName = 0x96D91A362A75AD76ull;
    static constexpr u64 kFrustumCullName = 0x0EFF81786EE23F1Aull;
    static constexpr u64 kOcclusionCullName = 0xF9A77C39836AAAAAull;
    static constexpr u64 kBoundingSphereName = 0x5430D599D93889C7ull;

    // STransformCD::SProperties, the same on the parent and its children. parentxf names the
    // "transform" component with no nodeid: the scene parent's transform.
    static constexpr u32 kTransformLookupFlags = 0;
    static constexpr u32 kTransformComponentFlags = 12;
    static constexpr u32 kParentType = 0;
    static constexpr u32 kStaticActor = 0;
    static constexpr u32 kParentXfType = 0;
    static constexpr u64 kModelComponent = 0x38EE951A26FB816Aull;
    static constexpr u32 kModelType = 0;
    static constexpr u32 kTransformOffsetType = 1;

    // SInstanceModelCD::SProperties
    static constexpr u32 kModelLookupFlags = 0;
    static constexpr u32 kModelComponentFlags = 4;
    static constexpr u32 kLightMaskBitFlags = kMovableLightMaskBitFlags;
    static constexpr u32 kLodMask = 0xFFFFu;
    static constexpr f32 kLodDistanceScale = 1.0f;

    // Frustum cull, occlusion cull and bounding sphere (centre 0, radius 0 on every stock row).
    static constexpr u32 kCullLookupFlags = 1;
    static constexpr u32 kCullComponentFlags = 4;
};

struct MovableRecipes {
    RecordRecipe transform;
    RecordRecipe instance_model;
    RecordRecipe frustum_cull;
    RecordRecipe occlusion_cull;
    RecordRecipe bounding_sphere;

    bool bind(std::vector<Diagnostic>& diags) {
        static constexpr const char* kTransformNames[] = {
            "actorid",       "numpooled",          "lookup_flags",       "component_flags", "parenttype",
            "staticactor",   "parentxf_nodeid",    "parentxf_type",      "parentxf_component",
            "model_nodeid",  "model_type",         "model_component",    "jointorrefpointname",
            "transformoffsettype"};
        static constexpr const char* kModelNames[] = {
            "actorid", "numpooled", "lookup_flags", "component_flags", "asset", "transformname", "r", "g", "b", "a",
            "LightMaskBitFlags", "lodmask", "loddistancescale"};
        static constexpr const char* kSphereNames[] = {
            "actorid", "numpooled", "lookup_flags", "component_flags", "centerx", "centery", "centerz", "radius"};
        bool ok = true;
        const auto bind_one = [&](RecordRecipe& recipe, const char* type_name, std::span<const char* const> names) {
            const auto type = static_cast<ResourceTypeHash>(static_cast<u64>(rad_hash(type_name)));
            const codecs::CrEmitter* e = codecs::cr_emitter_for_type(type);
            if (e == nullptr) {
                diags.push_back(diag(Severity::Blocking, "IMP.RECIPE.NO_EMITTER",
                                     std::string("the codec facade has no emitter for '") + type_name + "'", type_name));
                ok = false;
                return;
            }
            if (!recipe.bind(*e, names, diags)) ok = false;
        };
        bind_one(transform, "CTransformCRWin10", kTransformNames);
        bind_one(instance_model, "CInstanceModelCRWin10", kModelNames);
        bind_one(frustum_cull, "CFrustumCullCRWin10", kCommonFields);
        bind_one(occlusion_cull, "COcclusionCullCRWin10", kCommonFields);
        bind_one(bounding_sphere, "CBoundingSphereCRWin10", kSphereNames);
        return ok;
    }
};

// A whole record: the emitter's defaults, then the recipe's named values.
model::ComponentInstance recipe_row(const RecordRecipe& recipe, u64 instance,
                                    const std::map<std::string, model::FieldValue>& overrides) {
    std::map<u32, model::FieldValue> fields;
    for (const auto& [id, value] : recipe.defaults()) fields[static_cast<u32>(id)] = value;
    fields[static_cast<u32>(codecs::slot_field())] = u32_value(0);
    fields[static_cast<u32>(codecs::bitmap_bit_field())] = u32_value(0);
    const auto set_named = [&](std::string_view name, const model::FieldValue& v) {
        if (const FieldId* id = recipe.id_of(name)) fields[static_cast<u32>(*id)] = v;
    };
    set_named("actorid", u32_value(Recipe::kActorIdUnset));
    set_named("numpooled", u32_value(Recipe::kNumPooledUnset));
    for (const auto& [name, value] : overrides) set_named(name, value);
    model::ComponentInstance row;
    row.system = recipe.emitter().system;
    row.instance_name = static_cast<Symbol64>(instance);
    for (auto& [id, value] : fields) row.fields.emplace_back(static_cast<FieldId>(id), std::move(value));
    return row;
}

model::ComponentInstance movable_transform_row(const MovableRecipes& r) {
    const model::FieldValue unset = sym_value(static_cast<Symbol64>(Recipe::kUnsetSymbol));
    return recipe_row(r.transform, MovableRecipe::kTransformName,
                      {{"lookup_flags", u32_value(MovableRecipe::kTransformLookupFlags)},
                       {"component_flags", u32_value(MovableRecipe::kTransformComponentFlags)},
                       {"parenttype", u32_value(MovableRecipe::kParentType)},
                       {"staticactor", u32_value(MovableRecipe::kStaticActor)},
                       {"parentxf_nodeid", unset},
                       {"parentxf_type", u32_value(MovableRecipe::kParentXfType)},
                       {"parentxf_component", sym_value(static_cast<Symbol64>(MovableRecipe::kTransformName))},
                       {"model_nodeid", unset},
                       {"model_type", u32_value(MovableRecipe::kModelType)},
                       {"model_component", sym_value(static_cast<Symbol64>(MovableRecipe::kModelComponent))},
                       {"jointorrefpointname", unset},
                       {"transformoffsettype", u32_value(MovableRecipe::kTransformOffsetType)}});
}

Result<MovableRecipes> bound_movable_recipes() {
    std::vector<Diagnostic> diags;
    MovableRecipes recipes;
    if (!recipes.bind(diags)) return Result<MovableRecipes>(std::move(diags));
    return Result<MovableRecipes>(std::move(recipes));
}

}  // namespace

Result<MeshImportReport> import_interchange(model::CommandStack& stack,
                                            const InterchangeSource& src) {
    std::vector<Diagnostic> diags;
    MeshImportReport report;
    const std::string subject = echo::path_utf8(src.file);

    // ── 1. The source's own declarations, checked before a byte is read ─────────────────────────
    const std::string ext = lowercase_extension(src.file);
    const bool is_gltf = ext == ".gltf" || ext == ".glb";
    const bool is_obj = ext == ".obj";
    if (!is_gltf && !is_obj) {
        diags.push_back(diag(Severity::Blocking, "IMP.SOURCE.FORMAT",
                             "'" + ext + "' is not an interchange format this importer reads; "
                             "IMP-Interchange reads .gltf, .glb and .obj (07 §3)",
                             subject));
        return Result<MeshImportReport>(std::move(diags));
    }
    report.source_format = ext.substr(1);

    SourceBasis basis = SourceBasis::YupRightHanded;
    f32 unit_scale = src.unit_scale;
    if (is_gltf) {
        // ★ THE FORMAT DECLARES ITS OWN BASIS AND UNIT, SO A CALLER MAY NOT OVERRIDE THEM. glTF
        //   fixes +Y up, right-handed, metres. Honouring a contradicting override here would
        //   silently rotate or rescale a conforming file, and the mistake would look like an
        //   authoring error in Blender for as long as anyone cared to look.
        if (src.basis.has_value() && *src.basis != SourceBasis::YupRightHanded) {
            diags.push_back(diag(Severity::Blocking, "IMP.BASIS.OVERRIDE_REFUSED",
                                 "glTF fixes its basis at +Y up, right-handed, so the caller's "
                                 "Z-up declaration contradicts the file and is refused",
                                 subject, std::string("SR-AXIS-CONVENTION")));
        }
        if (src.unit_scale != 1.0f) {
            diags.push_back(diag(Severity::Blocking, "IMP.UNIT.OVERRIDE_REFUSED",
                                 "glTF fixes its length unit at the metre, so the caller's "
                                 "unit_scale of " + std::to_string(src.unit_scale)
                                     + " contradicts the file and is refused",
                                 subject, std::string("SR-AXIS-CONVENTION")));
        }
        unit_scale = 1.0f;
    } else {
        // ★ OBJ DECLARES NEITHER, SO THE IMPORTER REFUSES RATHER THAN INFERS. A default would be a
        //   guess, and a wrong guess about the up axis is invisible in every count and obvious only
        //   in the picture -- which is the failure class this project keeps paying for.
        if (!src.basis.has_value()) {
            diags.push_back(diag(Severity::Blocking, "IMP.BASIS.UNDECLARED",
                                 "OBJ declares no axis convention and no unit, so the source must "
                                 "state its basis; this importer will not assume one",
                                 subject, std::string("SR-AXIS-CONVENTION")));
        } else {
            basis = *src.basis;
        }
    }
    if (!(unit_scale > 0.f) || !std::isfinite(unit_scale)) {
        diags.push_back(diag(Severity::Blocking, "IMP.UNIT.INVALID",
                             "unit_scale must be finite and greater than zero", subject));
    }
    if (src.prefix.empty()) {
        diags.push_back(diag(Severity::Blocking, "IMP.SOURCE.NO_PREFIX",
                             "the source must name the prefix its actors and resources are "
                             "authored under, or two imports collide in the same document",
                             subject));
    }
    for (const Diagnostic& d : diags) {
        if (d.severity == Severity::Blocking) return Result<MeshImportReport>(std::move(diags));
    }

    const Basis3 matrix = basis_matrix(basis);
    report.basis_determinant = basis_determinant(matrix);
    report.basis_applied = basis == SourceBasis::ZupRightHanded ? "Rx(-90) Z-up -> Y-up"
                                                                : "identity (Y-up)";
    // ★ 03 §2.4's KILL-LIST RULE, ENFORCED RATHER THAN REMEMBERED. A determinant of -1 is a
    //   reflection: it reverses triangle winding and every tangent frame's handedness while leaving
    //   every extent, count and bounding box looking correct.
    if (std::fabs(report.basis_determinant - 1.f) > 1e-5f) {
        diags.push_back(diag(Severity::Blocking, "IMP.BASIS.NOT_A_ROTATION",
                             "the basis conversion has determinant "
                                 + std::to_string(report.basis_determinant)
                                 + "; 03 §2.4 forbids negating a world axis at the importer "
                                   "boundary",
                             subject, std::string("SR-AXIS-CONVENTION")));
        return Result<MeshImportReport>(std::move(diags));
    }

    // ── 2. Read ─────────────────────────────────────────────────────────────────────────────────
    SourceScene scene;
    const bool read = is_gltf ? read_gltf(src.file, scene, diags) : read_obj(src.file, scene, diags);
    if (!read) return Result<MeshImportReport>(std::move(diags));

    report.nodes_present = scene.nodes.size();
    report.meshes_present = scene.meshes.size();
    report.materials_present = scene.materials.size();
    report.images_present = scene.images.size();
    for (const SourceMesh& m : scene.meshes) report.primitives_present += m.primitives.size();

    PlacementRecipes recipes;
    if (!recipes.bind(diags)) return Result<MeshImportReport>(std::move(diags));

    // ── 3. Convert and plan ─────────────────────────────────────────────────────────────────────
    Plan plan;

    // One planned texture per (image, role) pair. The SAME image bound to two inputs with
    // different roles is two textures, because the role picks the format -- and that is the point
    // of keying on the pair rather than on the image alone.
    std::map<std::pair<int, int>, int> texture_of;
    for (const SourceMaterial& m : scene.materials) {
        PlannedMaterial pm;
        pm.name = src.prefix + "/mat/" + (m.name.empty() ? "unnamed" : m.name);
        pm.id = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(pm.name)));
        pm.body.flags = m.double_sided ? 1u : 0u;
        pm.body.bakecolor = m.base_color_factor;
        // ★ THE SHADERSET IS A DECLARED GAP, NOT A ZERO NOBODY MENTIONED. 07 §6 says a from-scratch
        //   level that needs shader bytecode IMPORTS a shaderset from the stock palette, and that
        //   palette is `F0-RefGraph`'s, not this packet's. `ResourceId{0}` is never allocated by
        //   the editor, so it reads as absent everywhere rather than as resource number zero.
        pm.body.shaderset = ResourceId{0};
        for (const auto& s : m.scalars) {
            pm.body.scalar_params.emplace_back(rad_hash(s.first), s.second);
        }
        for (const SourceTextureBinding& b : m.bindings) {
            model::TextureBinding binding;
            // ★ BOUND BY INPUT NAME. The name is the only thing that carries ROLE, and the role is
            //   what picks the storage format below -- never the other way round.
            binding.input_name = rad_hash(b.input_name);
            binding.texture = ResourceId{0};
            pm.body.bindings.push_back(binding);
            pm.binding_texture.push_back(-1);
            if (b.image < 0 || static_cast<std::size_t>(b.image) >= scene.images.size()) continue;

            const SourceImage& img = scene.images[static_cast<std::size_t>(b.image)];
            if (img.bytes.empty()) continue;   // its file is missing: the reader warned, the binding stays untextured
            const TextureRole role = role_of_input(b.input_name);
            const std::pair<int, int> key{b.image, static_cast<int>(role)};
            const auto seen = texture_of.find(key);
            if (seen != texture_of.end()) {
                pm.binding_texture.back() = seen->second;
                continue;
            }

            RgbaImage decoded;
            std::string png_error;
            if (!decode_png(img.bytes, decoded, png_error)) {
                diags.push_back(diag(Severity::Blocking, "IMP.TEXTURE.UNDECODABLE",
                                     "material '" + m.name + "' binds input '" + b.input_name
                                         + "' to image '" + (img.uri.empty() ? img.name : img.uri)
                                         + "' (" + img.mime_type + ", "
                                         + std::to_string(img.bytes.size()) + " bytes), which did "
                                         "not decode: " + png_error,
                                     pm.name));
                continue;
            }
            Result<model::TextureBody> authored = texture_body_from_rgba(decoded, role);
            for (const Diagnostic& d : authored.diagnostics()) diags.push_back(d);
            if (!authored.has_value()) continue;

            PlannedTexture pt;
            pt.name = src.prefix + "/tex/" + (img.name.empty() ? b.input_name : img.name) + "/"
                      + b.input_name;
            pt.id = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(pt.name)));
            pt.body = std::move(authored.value());
            pm.binding_texture.back() = static_cast<int>(plan.textures.size());
            texture_of.emplace(key, static_cast<int>(plan.textures.size()));
            plan.textures.push_back(std::move(pt));
            ++report.images_imported;
            if (role == TextureRole::Colour) {
                ++report.textures_colour;
            } else {
                ++report.textures_noncolour;
            }
        }
        ++report.materials_imported;
        plan.materials.push_back(std::move(pm));
    }

    for (std::size_t mi = 0; mi < scene.meshes.size(); ++mi) {
        const SourceMesh& source = scene.meshes[mi];
        PlannedMesh pm;
        pm.name = src.prefix + "/" + (source.name.empty() ? ("mesh_" + std::to_string(mi))
                                                          : source.name);
        pm.id = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(pm.name)));

        // ★ THE FLAT ARRAYS ARE PARALLEL OR THE MESH IS REFUSED. `MeshBody` is one vertex stream
        //   with per-submesh index ranges, so two primitives that disagree about which attributes
        //   exist cannot both be represented -- and back-filling the missing one with zeros is a
        //   black mesh or an untextured one that nobody can attribute later.
        const SourcePrimitive& first = source.primitives.front();
        bool ragged = false;
        for (const SourcePrimitive& p : source.primitives) {
            ragged = ragged || p.normals.empty() != first.normals.empty()
                     || p.tangents.empty() != first.tangents.empty()
                     || p.uv0.empty() != first.uv0.empty()
                     || p.uv1.empty() != first.uv1.empty()
                     || p.colors_rgba8.empty() != first.colors_rgba8.empty();
        }
        if (ragged) {
            diags.push_back(diag(Severity::Blocking, "IMP.MESH.RAGGED_ATTRIBUTES",
                                 "mesh '" + source.name
                                     + "' has primitives that disagree about which vertex "
                                       "attributes exist; one mesh resource is one vertex stream",
                                 pm.name));
            continue;
        }

        bool first_vertex = true;
        for (const SourcePrimitive& p : source.primitives) {
            const auto base = static_cast<u32>(pm.body.positions.size());
            for (std::size_t v = 0; v < p.positions.size(); ++v) {
                const Vec3 pos = convert_point(matrix, unit_scale, p.positions[v]);
                pm.body.positions.push_back(pos);
                if (first_vertex) {
                    pm.bounds.lo = pos;
                    pm.bounds.hi = pos;
                    first_vertex = false;
                } else {
                    pm.bounds.lo.x = std::min(pm.bounds.lo.x, pos.x);
                    pm.bounds.lo.y = std::min(pm.bounds.lo.y, pos.y);
                    pm.bounds.lo.z = std::min(pm.bounds.lo.z, pos.z);
                    pm.bounds.hi.x = std::max(pm.bounds.hi.x, pos.x);
                    pm.bounds.hi.y = std::max(pm.bounds.hi.y, pos.y);
                    pm.bounds.hi.z = std::max(pm.bounds.hi.z, pos.z);
                }
            }
            for (const Vec3& n : p.normals) pm.body.normals.push_back(convert_direction(matrix, n));
            for (const Vec4& t : p.tangents) {
                const Vec4 converted = convert_tangent(matrix, t);
                if (converted.w < 0.f) ++report.mirrored_tangents;
                pm.body.tangents.push_back(converted);
            }
            for (const Vec2& uv : p.uv0) pm.body.uv0.push_back(uv);
            for (const Vec2& uv : p.uv1) pm.body.uv1_lightmap.push_back(uv);
            for (u32 c : p.colors_rgba8) pm.body.colors_rgba8.push_back(c);

            model::MeshSubmesh submesh;
            submesh.first_index = static_cast<u32>(pm.body.indices.size());
            submesh.index_count = static_cast<u32>(p.indices.size());
            for (u32 i : p.indices) pm.body.indices.push_back(base + i);
            pm.body.submeshes.push_back(submesh);
            pm.submesh_material.push_back(p.material);
            ++report.primitives_imported;
        }

        // The engine reads lightmap UVs per vertex from the level's LIGHTUV buffer (R16G16_UNORM,
        // count == vertex count), so an unwrap splits vertices and is done here, on the mesh, before
        // anything counts them (BK4b). A valid source set is kept; the mesh encoder also carries the
        // set in TEXCOORD4, the one texcoord set stock never aliases onto TEXCOORD0.
        const LightmapUvResult lightmap = ensure_lightmap_uv(pm.body);
        if (lightmap.origin == LightmapUvOrigin::Generated) ++report.meshes_lightmap_uv_generated;
        if (lightmap.origin == LightmapUvOrigin::None) {
            ++report.meshes_without_lightmap_uv;
            diags.push_back(diag(Severity::Warning, "IMP.MESH.NO_LIGHTMAP_UV",
                                 "mesh '" + source.name + "' has no lightmap UVs (" + lightmap.note
                                     + "), so the bake lights it through a projected chart, which is approximate.",
                                 pm.name));
        } else if (!lightmap.note.empty()) {
            diags.push_back(diag(Severity::Info, "IMP.MESH.LIGHTMAP_UV_REPLACED",
                                 "mesh '" + source.name + "': " + lightmap.note + ".", pm.name));
        }

        report.vertices += pm.body.positions.size();
        report.triangles += pm.body.indices.size() / 3;
        ++report.meshes_imported;
        plan.meshes.push_back(std::move(pm));
    }

    // ── Nodes -> actors, with world poses composed in the TARGET basis ──────────────────────────
    std::vector<Trs>  world(scene.nodes.size());
    std::vector<int>  actor_of_node(scene.nodes.size(), -1);
    std::unordered_set<u64> taken;
    for (std::size_t i = 0; i < scene.nodes.size(); ++i) {
        const SourceNode& node = scene.nodes[i];
        // ★ THE POSE IS CONVERTED, THEN COMPOSED -- NEVER THE OTHER WAY ROUND. Converting a
        //   composed pose and composing converted poses agree only because the basis is a
        //   similarity transform, and `convert_trs` is what makes that true; doing the conversion
        //   once per node keeps the parent's converted pose the thing children are built on.
        const Trs local = convert_trs(matrix, unit_scale, node.local);
        if (node.parent < 0) {
            world[i] = local;
        } else if (!compose_world(world[static_cast<std::size_t>(node.parent)], local, node.name,
                                  world[i], diags)) {
            continue;
        }
        if (node.mesh < 0) continue;
        ++report.nodes_with_geometry;

        PlannedActor actor;
        actor.name = src.prefix + "/" + (node.name.empty() ? ("node_" + std::to_string(i))
                                                           : node.name);
        // Two source objects may legitimately share a name; an actor's nodeid is its identity and
        // a duplicate is not addressable, so the second one is suffixed rather than dropped.
        std::string candidate = actor.name;
        for (u32 suffix = 1; !taken.insert(static_cast<u64>(rad_hash(candidate))).second;
             ++suffix) {
            candidate = actor.name + "_" + std::to_string(suffix);
        }
        actor.name = candidate;
        actor.nodeid = static_cast<ActorNameHash>(static_cast<u64>(rad_hash(actor.name)));
        actor.world = world[i];
        actor.mesh = node.mesh;
        actor.parent = node.parent >= 0 ? actor_of_node[static_cast<std::size_t>(node.parent)] : -1;
        actor_of_node[i] = static_cast<int>(plan.actors.size());
        plan.actors.push_back(std::move(actor));
    }

    // The deduplicated model-asset pool this level's CStaticInstanceModelCR table will carry, and
    // each mesh's position in it.
    {
        std::vector<u64> pool;
        for (const PlannedMesh& m : plan.meshes) pool.push_back(static_cast<u64>(m.id));
        std::sort(pool.begin(), pool.end(),
                  [](u64 a, u64 b) { return signed64_less(a, b); });
        pool.erase(std::unique(pool.begin(), pool.end()), pool.end());
        for (PlannedMesh& m : plan.meshes) {
            const auto it = std::lower_bound(pool.begin(), pool.end(), static_cast<u64>(m.id),
                                             [](u64 a, u64 b) { return signed64_less(a, b); });
            m.asset_index = static_cast<u32>(it - pool.begin());
        }
    }

    if (plan.meshes.empty() || plan.actors.empty()) {
        diags.push_back(diag(Severity::Blocking, "IMP.SOURCE.NO_PLACED_GEOMETRY",
                             "the source resolved to " + std::to_string(plan.meshes.size())
                                 + " meshes and " + std::to_string(plan.actors.size())
                                 + " placed actors; there is nothing to import",
                             subject));
        return Result<MeshImportReport>(std::move(diags));
    }

    // The document-space bounds, composed from each actor's own pose so the number is the level's
    // extent and not one mesh's.
    for (PlannedActor& a : plan.actors) {
        const PlannedMesh& m = plan.meshes[static_cast<std::size_t>(a.mesh)];
        bool first_corner = true;
        const Vec3 corners[8] = {
            {m.bounds.lo.x, m.bounds.lo.y, m.bounds.lo.z},
            {m.bounds.hi.x, m.bounds.lo.y, m.bounds.lo.z},
            {m.bounds.lo.x, m.bounds.hi.y, m.bounds.lo.z},
            {m.bounds.hi.x, m.bounds.hi.y, m.bounds.lo.z},
            {m.bounds.lo.x, m.bounds.lo.y, m.bounds.hi.z},
            {m.bounds.hi.x, m.bounds.lo.y, m.bounds.hi.z},
            {m.bounds.lo.x, m.bounds.hi.y, m.bounds.hi.z},
            {m.bounds.hi.x, m.bounds.hi.y, m.bounds.hi.z},
        };
        for (const Vec3& c : corners) {
            const Vec3 scaled{c.x * a.world.scale.x, c.y * a.world.scale.y, c.z * a.world.scale.z};
            const Vec3 turned = rotate(a.world.rot, scaled);
            const Vec3 p{a.world.pos.x + turned.x, a.world.pos.y + turned.y,
                         a.world.pos.z + turned.z};
            if (first_corner) {
                a.world_bounds.lo = p;
                a.world_bounds.hi = p;
                first_corner = false;
            } else {
                a.world_bounds.lo.x = std::min(a.world_bounds.lo.x, p.x);
                a.world_bounds.lo.y = std::min(a.world_bounds.lo.y, p.y);
                a.world_bounds.lo.z = std::min(a.world_bounds.lo.z, p.z);
                a.world_bounds.hi.x = std::max(a.world_bounds.hi.x, p.x);
                a.world_bounds.hi.y = std::max(a.world_bounds.hi.y, p.y);
                a.world_bounds.hi.z = std::max(a.world_bounds.hi.z, p.z);
            }
            if (!plan.has_bounds) {
                plan.bounds.lo = p;
                plan.bounds.hi = p;
                plan.has_bounds = true;
            } else {
                plan.bounds.lo.x = std::min(plan.bounds.lo.x, p.x);
                plan.bounds.lo.y = std::min(plan.bounds.lo.y, p.y);
                plan.bounds.lo.z = std::min(plan.bounds.lo.z, p.z);
                plan.bounds.hi.x = std::max(plan.bounds.hi.x, p.x);
                plan.bounds.hi.y = std::max(plan.bounds.hi.y, p.y);
                plan.bounds.hi.z = std::max(plan.bounds.hi.z, p.z);
            }
        }
    }
    report.world_bounds = plan.bounds;

    // ── 4. Replay through the one write path ────────────────────────────────────────────────────
    stack.clear_diagnostics();
    Replay replay(plan, recipes, report, 64);
    stack.run_bulk(replay, std::chrono::milliseconds(8));
    for (const Diagnostic& d : stack.diagnostics()) diags.push_back(d);

    Result<MeshImportReport> result(std::move(report));
    for (Diagnostic& d : diags) result.add(std::move(d));
    return result;
}

Result<std::vector<model::ComponentInstance>> static_mesh_components(ResourceNameHash mesh,
                                                                    const Aabb& local_bounds) {
    std::vector<Diagnostic> diags;
    PlacementRecipes recipes;
    if (!recipes.bind(diags)) return Result<std::vector<model::ComponentInstance>>(std::move(diags));

    Plan plan;
    PlannedMesh planned_mesh;
    planned_mesh.name = "template";
    planned_mesh.id = mesh;
    planned_mesh.bounds = local_bounds;
    plan.meshes.push_back(std::move(planned_mesh));
    PlannedActor actor;
    actor.name = "template";
    actor.nodeid = static_cast<ActorNameHash>(static_cast<u64>(rad_hash(actor.name)));
    actor.world_bounds = local_bounds;
    actor.mesh = 0;
    plan.actors.push_back(actor);

    // A scratch document: the recipe is authored exactly as an import authors it, then lifted out.
    model::Document     scratch;
    model::CommandStack stack(scratch);
    MeshImportReport    report;
    Replay              replay(plan, recipes, report, 64);
    stack.run_bulk(replay, std::chrono::milliseconds(8));
    for (const Diagnostic& d : stack.diagnostics()) diags.push_back(d);
    for (const Diagnostic& d : diags) {
        if (d.severity == Severity::Blocking) {
            return Result<std::vector<model::ComponentInstance>>(std::move(diags));
        }
    }
    if (scratch.actors.size() != 1) {
        diags.push_back(diag(Severity::Blocking, "IMP.RECIPE.NO_ACTOR",
                             "the placement recipe did not author exactly one actor", "template"));
        return Result<std::vector<model::ComponentInstance>>(std::move(diags));
    }
    return Result<std::vector<model::ComponentInstance>>(scratch.actors.front().components);
}

Result<std::vector<model::ComponentInstance>> movable_root_components() {
    Result<MovableRecipes> recipes = bound_movable_recipes();
    if (!recipes.has_value()) return Result<std::vector<model::ComponentInstance>>(std::vector<Diagnostic>(recipes.diagnostics().begin(), recipes.diagnostics().end()));
    return Result<std::vector<model::ComponentInstance>>(std::vector<model::ComponentInstance>{movable_transform_row(recipes.value())});
}

Result<std::vector<model::ComponentInstance>> movable_mesh_components(ResourceNameHash mesh) {
    Result<MovableRecipes> recipes = bound_movable_recipes();
    if (!recipes.has_value()) return Result<std::vector<model::ComponentInstance>>(std::vector<Diagnostic>(recipes.diagnostics().begin(), recipes.diagnostics().end()));
    const MovableRecipes& r = recipes.value();
    const std::map<std::string, model::FieldValue> cull{{"lookup_flags", u32_value(MovableRecipe::kCullLookupFlags)},
                                                        {"component_flags", u32_value(MovableRecipe::kCullComponentFlags)}};
    std::map<std::string, model::FieldValue> sphere = cull;
    for (const char* axis : {"centerx", "centery", "centerz", "radius"}) sphere.emplace(axis, f32_value(0.f));
    std::vector<model::ComponentInstance> rows;
    rows.push_back(movable_transform_row(r));
    rows.push_back(recipe_row(r.instance_model, MovableRecipe::kInstanceModelName,
                              {{"lookup_flags", u32_value(MovableRecipe::kModelLookupFlags)},
                               {"component_flags", u32_value(MovableRecipe::kModelComponentFlags)},
                               {"asset", sym_value(static_cast<Symbol64>(static_cast<u64>(mesh)))},
                               {"transformname", sym_value(static_cast<Symbol64>(Recipe::kUnsetSymbol))},
                               {"r", f32_value(1.f)},
                               {"g", f32_value(1.f)},
                               {"b", f32_value(1.f)},
                               {"a", f32_value(1.f)},
                               {"LightMaskBitFlags", u32_value(MovableRecipe::kLightMaskBitFlags)},
                               {"lodmask", u32_value(MovableRecipe::kLodMask)},
                               {"loddistancescale", f32_value(MovableRecipe::kLodDistanceScale)}}));
    rows.push_back(recipe_row(r.frustum_cull, MovableRecipe::kFrustumCullName, cull));
    rows.push_back(recipe_row(r.occlusion_cull, MovableRecipe::kOcclusionCullName, cull));
    rows.push_back(recipe_row(r.bounding_sphere, MovableRecipe::kBoundingSphereName, sphere));
    return Result<std::vector<model::ComponentInstance>>(std::move(rows));
}

}  // namespace echo::importers::mesh
