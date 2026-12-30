#include <echo/document-model/document.hpp>

#include <echo/spec-registry/registry.hpp>

#include <map>

#include <algorithm>
#include <array>
#include <cstring>
#include <set>
#include <unordered_map>

namespace echo::model {
namespace {

u64 raw(Symbol64 s) noexcept { return static_cast<u64>(s); }
u64 raw(ActorNameHash s) noexcept { return static_cast<u64>(s); }
u64 raw(CsNameHash s) noexcept { return static_cast<u64>(s); }
u64 raw(ResourceNameHash s) noexcept { return static_cast<u64>(s); }

// f32 is compared by its bit pattern, not by ==: two payloads that compare equal as floats can be
// different bytes (-0.0 vs 0.0), and this equality is the one `origin-equivalence` uses to decide
// that two documents must emit identical bytes.
bool same_f32(f32 a, f32 b) noexcept {
    u32 ab{}, bb{};
    std::memcpy(&ab, &a, sizeof ab);
    std::memcpy(&bb, &b, sizeof bb);
    return ab == bb;
}
bool same(const Vec2& a, const Vec2& b) noexcept { return same_f32(a.x, b.x) && same_f32(a.y, b.y); }
bool same(const Vec3& a, const Vec3& b) noexcept {
    return same_f32(a.x, b.x) && same_f32(a.y, b.y) && same_f32(a.z, b.z);
}
bool same(const Vec4& a, const Vec4& b) noexcept {
    return same_f32(a.x, b.x) && same_f32(a.y, b.y) && same_f32(a.z, b.z) && same_f32(a.w, b.w);
}
bool same(const Quat& a, const Quat& b) noexcept {
    return same_f32(a.x, b.x) && same_f32(a.y, b.y) && same_f32(a.z, b.z) && same_f32(a.w, b.w);
}
bool same(const Trs& a, const Trs& b) noexcept {
    return same(a.rot, b.rot) && same(a.pos, b.pos) && same(a.scale, b.scale);
}
bool same(const Aabb& a, const Aabb& b) noexcept { return same(a.lo, b.lo) && same(a.hi, b.hi); }
bool same(const Obb& a, const Obb& b) noexcept {
    return same(a.pos, b.pos) && same(a.rot, b.rot) && same(a.half, b.half);
}
bool same(const Sphere& a, const Sphere& b) noexcept { return same(a.c, b.c) && same_f32(a.r, b.r); }

template <class T, class F>
bool same_seq(const std::vector<T>& a, const std::vector<T>& b, F eq) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), eq);
}

}  // namespace

// ─────────────────────────────────────────────────────────────────────────────
// Canonical order (03 §2.3)
// ─────────────────────────────────────────────────────────────────────────────
bool actor_order_less(const Actor& a, const Actor& b) noexcept {
    return signed64_less(raw(a.nodeid), raw(b.nodeid));
}

bool component_order_less(const ComponentInstance& a, const ComponentInstance& b) noexcept {
    if (raw(a.system) != raw(b.system)) return signed64_less(raw(a.system), raw(b.system));
    return signed64_less(raw(a.instance_name), raw(b.instance_name));
}

bool resource_order_less(const Resource& a, const Resource& b) noexcept {
    if (a.kind != b.kind) return static_cast<int>(a.kind) < static_cast<int>(b.kind);
    return signed64_less(raw(a.name), raw(b.name));
}

std::vector<const Actor*> actors_in_canonical_order(const Document& doc) {
    std::vector<const Actor*> out;
    out.reserve(doc.actors.size());
    for (const Actor& a : doc.actors) out.push_back(&a);
    std::stable_sort(out.begin(), out.end(),
                     [](const Actor* x, const Actor* y) { return actor_order_less(*x, *y); });
    return out;
}

std::vector<const Resource*> resources_in_canonical_order(const Document& doc) {
    std::vector<const Resource*> out;
    out.reserve(doc.resources.size());
    for (const Resource& r : doc.resources) out.push_back(&r);
    std::stable_sort(out.begin(), out.end(),
                     [](const Resource* x, const Resource* y) { return resource_order_less(*x, *y); });
    return out;
}

std::vector<const ComponentInstance*> components_in_canonical_order(const Actor& actor) {
    std::vector<const ComponentInstance*> out;
    out.reserve(actor.components.size());
    for (const ComponentInstance& c : actor.components) out.push_back(&c);
    std::stable_sort(out.begin(), out.end(), [](const ComponentInstance* x, const ComponentInstance* y) {
        return component_order_less(*x, *y);
    });
    return out;
}

std::vector<std::pair<FieldId, const FieldValue*>>
fields_in_canonical_order(const ComponentInstance& comp) {
    std::vector<std::pair<FieldId, const FieldValue*>> out;
    out.reserve(comp.fields.size());
    for (const auto& [id, value] : comp.fields) out.emplace_back(id, &value);
    std::stable_sort(out.begin(), out.end(), [](const auto& x, const auto& y) {
        return static_cast<u32>(x.first) < static_cast<u32>(y.first);
    });
    return out;
}

// ─────────────────────────────────────────────────────────────────────────────
// Lookup
// ─────────────────────────────────────────────────────────────────────────────
const Actor* find_actor(const Document& doc, ActorId id) noexcept {
    for (const Actor& a : doc.actors) {
        if (a.id == id) return &a;
    }
    return nullptr;
}

const Actor* find_actor_by_nodeid(const Document& doc, ActorNameHash nodeid) noexcept {
    for (const Actor& a : doc.actors) {
        if (a.nodeid == nodeid) return &a;
    }
    return nullptr;
}

const Resource* find_resource(const Document& doc, ResourceId id) noexcept {
    for (const Resource& r : doc.resources) {
        if (r.id == id) return &r;
    }
    return nullptr;
}

const ComponentInstance* find_component(const Actor& actor, CsNameHash system,
                                        Symbol64 instance_name) noexcept {
    for (const ComponentInstance& c : actor.components) {
        if (c.system == system && c.instance_name == instance_name) return &c;
    }
    return nullptr;
}

const ComponentInstance* find_component(const Actor& actor, Symbol64 instance_name) noexcept {
    for (const ComponentInstance& c : actor.components) {
        if (c.instance_name == instance_name) return &c;
    }
    return nullptr;
}

std::size_t components_named(const Actor& actor, Symbol64 instance_name) noexcept {
    std::size_t n = 0;
    for (const ComponentInstance& c : actor.components) {
        if (c.instance_name == instance_name) ++n;
    }
    return n;
}

Result<const ComponentInstance*> resolve_named_component(const Actor& actor,
                                                         Symbol64 instance_name) noexcept {
    const ComponentInstance* found = nullptr;
    std::size_t matches = 0;
    for (const ComponentInstance& c : actor.components) {
        if (c.instance_name != instance_name) continue;
        ++matches;
        if (found == nullptr) found = &c;
    }
    if (matches == 1) return Result<const ComponentInstance*>(found);
    if (matches == 0) {
        return Result<const ComponentInstance*>(std::vector<Diagnostic>{
            {Severity::Blocking, "DM.COMPONENT.NO_COMPONENT",
             "this actor carries no component of that instance name", actor.name, {}}});
    }
    return Result<const ComponentInstance*>(std::vector<Diagnostic>{
        {Severity::Blocking, "DM.COMPONENT.AMBIGUOUS_NAME",
         std::to_string(matches)
             + " component systems on this actor carry that instance name, which the engine allows "
               "and relies on (SR-G2-UNIQUENAME2), so (actor, name) does not identify one "
               "component. Whatever supplied this address must carry the component system too.",
         actor.name, std::string("SR-G2-UNIQUENAME2")}});
}

// ─────────────────────────────────────────────────────────────────────────────
// The resource-kind table (03 §3.1)
// ─────────────────────────────────────────────────────────────────────────────
namespace {
constexpr ResourceKindInfo kResourceKinds[] = {
    {ResourceKind::Mesh,                "CGMeshListResource",        "SR-FMT-MESHLIST", true},
    {ResourceKind::Material,            "CGMaterialResource",        "SR-FMT-MATERIAL", true},
    {ResourceKind::Texture,             "CGTextureResource",         "SR-FMT-TEXTURE", true},
    {ResourceKind::ShaderSet,           "CGShaderSetResource",       "SR-FMT-SHADERSET", true},
    {ResourceKind::SoundBank,           "CWWiseSoundBankResource",   "SR-FMT-SOUNDBANK", false},
    {ResourceKind::SoundEvent,          "CWWiseSoundEventResource",  "SR-FMT-SOUNDEVENT", false},
    {ResourceKind::Font,                "CFontResource",             "SR-FMT-FONT", false},
    {ResourceKind::LanguageTable,       "CLanguageTableResource",    "SR-FMT-LANGTABLE", false},
    {ResourceKind::ScriptGraph,         "CScriptResource",           "SR-FMT-SCRIPTGRAPH", false},
    {ResourceKind::UICanvas,            "CUICanvasResource",         "SR-FMT-UICANVAS", false},
    {ResourceKind::ParticleEffect,      "CGParticleEffectResource",  "SR-FMT-PARTICLE", true},
    {ResourceKind::Skeleton,            "CSkeletonResource",         "SR-FMT-SKELETON", true},
    {ResourceKind::AnimSet,             "canimsetresource",          "SR-FMT-ANIMSET", true},
    {ResourceKind::ReflectionProbeSet,  "CGReflectionProbeResource", "SR-FMT-PROBESET", true},
    // The three intents are AUTHORED INPUTS to bakes (03 §4.2). They have no on-disk type of their
    // own: they are what the bakers read, and the bakers' outputs are DerivedFragments.
    {ResourceKind::LightingIntent,      "",                          "", true},
    {ResourceKind::CollisionIntent,     "",                          "", false},
    {ResourceKind::NavIntent,           "",                          "", false},
    {ResourceKind::PostProcessSettings, "CGFSEffectsResource",       "SR-FMT-POSTPROCESS", true},
    // Opaque carries a LOCKED-layout component record whose FIELD SEMANTICS are still unverified.
    // Its on-disk type is per-instance and is carried by the resource, not by the kind.
    {ResourceKind::Opaque,              "",                          "", true},
    // MATERIALS_SPLITTER §5.1: an edit of a stock resource. Each lowers to its stock type's bytes at export.
    {ResourceKind::MaterialEdit,        "CGMaterialResource",        "", true},
    {ResourceKind::ModelEdit,           "CGInstancedModelResource",  "", true},
    {ResourceKind::ParticleEffectEdit,  "CGParticleEffectResource",  "", true},
};
}  // namespace

std::span<const ResourceKindInfo> resource_kind_table() noexcept { return kResourceKinds; }

namespace {

template <class T, class Key>
bool strictly_ascending(const std::vector<T>& rows, Key key) {
    for (std::size_t i = 1; i < rows.size(); ++i) {
        if (!signed64_less(key(rows[i - 1]), key(rows[i]))) return false;
    }
    return true;
}

void check_params(Status& status, const std::vector<MaterialParam>& params, std::string_view owner) {
    if (!strictly_ascending(params, [](const MaterialParam& p) { return static_cast<u64>(p.name); })) {
        status.add({Severity::Blocking, "DM.MATPARAM.ORDER",
                    "material params must be sorted by name (signed) with no name twice", std::string(owner), {}});
    }
    for (const MaterialParam& p : params) {
        if (p.count < 1 || p.count > 4) {
            status.add({Severity::Blocking, "DM.MATPARAM.COUNT",
                        "a material param holds 1 to 4 floats (its handle size / 4)", std::string(owner), {}});
        }
    }
}

bool is_resource_of(const std::unordered_map<u32, const Resource*>& by_id, ResourceId id, ResourceKind kind) {
    const auto found = by_id.find(static_cast<u32>(id));
    return found != by_id.end() && found->second->kind == kind;
}

// The shapes MATERIALS_SPLITTER §5.1 freezes: sorted, unique, consistent, and every reference live.
void check_material_bodies(Status& status, const Resource& res, const std::unordered_map<u32, const Resource*>& by_id) {
    const bool edit_kind = res.kind == ResourceKind::MaterialEdit || res.kind == ResourceKind::ModelEdit
                        || res.kind == ResourceKind::ParticleEffectEdit;
    const bool edit_body = std::holds_alternative<MaterialEditBody>(res.body) || std::holds_alternative<ModelEditBody>(res.body)
                        || std::holds_alternative<ParticleEffectEditBody>(res.body);
    if (edit_kind || edit_body) {
        const bool matched = (res.kind == ResourceKind::MaterialEdit && std::holds_alternative<MaterialEditBody>(res.body))
                          || (res.kind == ResourceKind::ModelEdit && std::holds_alternative<ModelEditBody>(res.body))
                          || (res.kind == ResourceKind::ParticleEffectEdit && std::holds_alternative<ParticleEffectEditBody>(res.body));
        if (!matched) {
            status.add({Severity::Blocking, "DM.EDIT.KIND_MISMATCH",
                        "a MaterialEdit resource must hold a MaterialEditBody, a ModelEdit resource a ModelEditBody and a "
                        "ParticleEffectEdit resource a ParticleEffectEditBody",
                        {}, {}});
            return;
        }
        if (const auto* fx = std::get_if<ParticleEffectEditBody>(&res.body)) {
            const auto by_row = [](const auto& a, const auto& b) { return a.first < b.first; };
            const auto strictly = [&](const auto& rows) { return std::adjacent_find(rows.begin(), rows.end(), [&](const auto& a, const auto& b) { return !by_row(a, b); }) == rows.end(); };
            if (!strictly(fx->textures) || !strictly(fx->graphs)) {
                status.add({Severity::Blocking, "DM.EDIT.UNSORTED", "a particle effect edit's texture and graph swaps are sorted by row, one per row", {}, {}});
            }
            return;
        }
    }
    if (const auto* material = std::get_if<MaterialBody>(&res.body)) {
        check_params(status, material->params, "material body");
        static const Symbol64 kBaseColourTint = rad_hash("layer0.basecolor.tint");
        for (const MaterialParam& p : material->params) {
            if (p.name == kBaseColourTint) {
                status.add({Severity::Blocking, "DM.MATERIAL.PARAM_BASECOLOR",
                            "an authored material sets its base colour through bakecolor, never through a "
                            "layer0.basecolor.tint param",
                            {}, {}});
            }
        }
    } else if (const auto* mesh = std::get_if<MeshBody>(&res.body)) {
        if (mesh->split_root && (*mesh->split_root == res.id || !is_resource_of(by_id, *mesh->split_root, ResourceKind::Mesh))) {
            status.add({Severity::Blocking, "DM.MESH.SPLIT_ROOT",
                        "a mesh copy's split_root must name another mesh resource in this document", std::to_string(static_cast<u64>(res.name)), {}});
        }
    } else if (const auto* edit = std::get_if<MaterialEditBody>(&res.body)) {
        if (static_cast<u64>(edit->base) == 0) {
            status.add({Severity::Blocking, "DM.MATEDIT.NO_BASE", "a material edit must name its stock material", {}, {}});
        }
        check_params(status, edit->params, "material edit");
        for (const TextureBinding& b : edit->textures) {
            if (!is_resource_of(by_id, b.texture, ResourceKind::Texture)) {
                status.add({Severity::Blocking, "DM.MATEDIT.TEXTURE_DANGLING",
                            "a material edit binds a texture that is not a texture resource in this document", {}, {}});
            }
        }
        if (!strictly_ascending(edit->texture_tints, [](const TextureTint& t) { return static_cast<u64>(t.input); })) {
            status.add({Severity::Blocking, "DM.MATEDIT.TINT_ORDER",
                        "a material edit's texture tints must be sorted by input (signed) with no input twice", {}, {}});
        }
        for (const TextureTint& t : edit->texture_tints) {
            const bool bound = std::any_of(edit->textures.begin(), edit->textures.end(),
                                           [&](const TextureBinding& b) { return b.input_name == t.input; });
            if (!bound) {
                status.add({Severity::Blocking, "DM.MATEDIT.TINT_UNBOUND",
                            "a texture tint's input must also be bound in the edit's textures (to the tinted copy)", {}, {}});
            }
            if (t.mode != TintMode::Multiply && t.mode != TintMode::Recolour && t.mode != TintMode::HueShift) {
                status.add({Severity::Blocking, "DM.MATEDIT.TINT_MODE", "a texture tint names an unknown mode", {}, {}});
            }
        }
    } else if (const auto* model_edit = std::get_if<ModelEditBody>(&res.body)) {
        if (static_cast<u64>(model_edit->base) == 0) {
            status.add({Severity::Blocking, "DM.MODELEDIT.NO_BASE", "a model edit must name its root stock model", {}, {}});
        }
        for (const std::vector<KeptRange>& row : model_edit->kept) {
            for (std::size_t i = 0; i < row.size(); ++i) {
                const bool after_previous = i == 0 || row[i].first >= u64{row[i - 1].first} + row[i - 1].count;
                if (row[i].count == 0 || !after_previous) {
                    status.add({Severity::Blocking, "DM.MODELEDIT.KEPT_ORDER",
                                "a model edit's kept ranges must be non-empty, ascending and non-overlapping", {}, {}});
                    break;
                }
            }
        }
        if (!strictly_ascending(model_edit->materials, [](const auto& m) { return static_cast<u64>(m.first); })) {
            status.add({Severity::Blocking, "DM.MODELEDIT.MATERIAL_ORDER",
                        "a model edit's material replacements must be sorted (signed) with no entry twice", {}, {}});
        }
        const bool colours_ascending = std::adjacent_find(model_edit->colour0_map.begin(), model_edit->colour0_map.end(),
                                                          [](const auto& a, const auto& b) { return a.first >= b.first; })
                                    == model_edit->colour0_map.end();
        if (!colours_ascending) {
            status.add({Severity::Blocking, "DM.MODELEDIT.COLOUR_ORDER",
                        "a model edit's COLOR0 map must be sorted by source colour with no colour twice", {}, {}});
        }
    }
}

}  // namespace

std::vector<CopyOriginal> orphaned_copies(std::span<const Resource> resources, const std::unordered_set<u32>& leaving) {
    std::unordered_set<u32> staying;
    for (const Resource& r : resources) {
        if (r.kind == ResourceKind::Mesh && !leaving.contains(static_cast<u32>(r.id))) staying.insert(static_cast<u32>(r.id));
    }
    std::vector<CopyOriginal>           changes;
    std::unordered_map<u32, ResourceId> heirs;   // an original that is gone -> the copy that takes its place
    for (const Resource& r : resources) {
        const auto* mesh = std::get_if<MeshBody>(&r.body);
        if (mesh == nullptr || !mesh->split_root || !staying.contains(static_cast<u32>(r.id))) continue;
        const ResourceId original = *mesh->split_root;
        if (original != r.id && staying.contains(static_cast<u32>(original))) continue;
        // Id 0 is an original a map file could not name, so two copies of 0 need not be related.
        const bool known = original != ResourceId{0} && original != r.id;
        const auto heir = known ? heirs.try_emplace(static_cast<u32>(original), r.id).first->second : r.id;
        changes.push_back({r.id, heir == r.id ? std::nullopt : std::optional(heir)});
    }
    return changes;
}

std::size_t adopt_orphaned_copies(std::vector<Resource>& resources) {
    const std::vector<CopyOriginal> changes = orphaned_copies(resources);
    std::size_t next = 0;
    for (Resource& r : resources) {
        if (next == changes.size()) break;
        if (r.id == changes[next].mesh) std::get<MeshBody>(r.body).split_root = changes[next++].original;
    }
    return changes.size();
}

bool is_bake_input(ResourceKind kind) noexcept {
    const ResourceKindInfo* info = resource_kind_info(kind);
    return info == nullptr || info->bake_input;
}

const ResourceKindInfo* resource_kind_info(ResourceKind kind) noexcept {
    for (const ResourceKindInfo& row : kResourceKinds) {
        if (row.kind == kind) return &row;
    }
    return nullptr;
}

// ─────────────────────────────────────────────────────────────────────────────
// Validation — every rule is one the engine enforces
// ─────────────────────────────────────────────────────────────────────────────
Status validate(const Document& doc) {
    Status status;
    std::unordered_map<u64, const Actor*> by_nodeid;
    std::unordered_map<u32, const Actor*> by_id;

    for (const Actor& actor : doc.actors) {
        // Id 0 is reserved: the editor allocates from 1 and returns ActorId{0}/ResourceId{0} to
        // signal a rejected create, so a live element carrying 0 would alias that signal.
        if (static_cast<u32>(actor.id) == 0) {
            status.add({Severity::Blocking, "DM.ACTOR.RESERVED_ID",
                        "ActorId 0 is reserved as the rejected-create sentinel", actor.name, {}});
        }
        if (!by_id.emplace(static_cast<u32>(actor.id), &actor).second) {
            status.add({Severity::Blocking, "DM.ACTOR.DUP_ID",
                        "two actors share ActorId " + std::to_string(static_cast<u32>(actor.id)),
                        actor.name, {}});
        }
        if (!by_nodeid.emplace(raw(actor.nodeid), &actor).second) {
            status.add({Severity::Blocking, "DM.ACTOR.DUP_NODEID",
                        "two actors share a nodeid; the engine's actor table is keyed on it and the "
                        "second is unreachable",
                        actor.name, {}});
        }
        if (!actor.name.empty() && rad_hash(actor.name) != static_cast<Symbol64>(raw(actor.nodeid))) {
            status.add({Severity::Blocking, "DM.ACTOR.NODEID_MISMATCH",
                        "nodeid is not rad_hash(name); set the name through the editor so the two "
                        "cannot drift",
                        actor.name, {}});
        }

        // ★ SR-G2-UNIQUENAME2 [VERIFIED]. This check was one scope too wide, not wrong: it keyed on
        //   the instance name alone, which refuses 34 legitimate corpus triples the engine itself
        //   creates. The key table is per COMPONENT SYSTEM, so the key here is (system, name).
        //   Severity stays Blocking — a duplicate INSIDE one system is still a real defect:
        //   AddKeySorted returns 0 and inserts nothing on an exact (actor, name) match, and
        //   InitializeComponentsFromData discards that return, so the second component is created
        //   in the pool and is permanently unaddressable, silently.
        std::map<std::pair<u64, u64>, const ComponentInstance*> seen;
        for (const ComponentInstance& comp : actor.components) {
            const auto key = std::pair<u64, u64>{static_cast<u64>(comp.system),
                                                 raw(comp.instance_name)};
            if (!seen.emplace(key, &comp).second) {
                status.add({Severity::Blocking, "DM.COMPONENT.DUP_NAME",
                            "duplicate component instance name within ONE component system on one "
                            "actor; that system's sorted key table rejects the second insert and "
                            "the component becomes permanently unaddressable",
                            actor.name, std::string("SR-G2-UNIQUENAME2")});
            }
            std::unordered_map<u32, int> field_seen;
            for (const auto& [id, value] : comp.fields) {
                (void)value;
                if (++field_seen[static_cast<u32>(id)] > 1) {
                    status.add({Severity::Blocking, "DM.FIELD.DUP",
                                "duplicate FieldId on one component instance", actor.name, {}});
                }
            }
        }
    }

    for (const Actor& actor : doc.actors) {
        if (actor.parent.has_value() && by_id.find(static_cast<u32>(*actor.parent)) == by_id.end()) {
            status.add({Severity::Blocking, "DM.ACTOR.DANGLING_PARENT",
                        "actor parent refers to an ActorId this document does not contain",
                        actor.name, {}});
        }
    }

    std::unordered_map<u32, const Resource*> res_by_id;
    std::set<std::pair<int, u64>> res_by_key;
    for (const Resource& res : doc.resources) {
        if (static_cast<u32>(res.id) == 0) {
            status.add({Severity::Blocking, "DM.RESOURCE.RESERVED_ID",
                        "ResourceId 0 is reserved as the rejected-create sentinel", {}, {}});
        }
        if (!res_by_id.emplace(static_cast<u32>(res.id), &res).second) {
            status.add({Severity::Blocking, "DM.RESOURCE.DUP_ID",
                        "two resources share a ResourceId", {}, {}});
        }
        if (!res_by_key.emplace(static_cast<int>(res.kind), raw(res.name)).second) {
            status.add({Severity::Blocking, "DM.RESOURCE.DUP_NAME",
                        "two resources of one kind share a name; the package index is keyed on "
                        "(type, name) and the second entry would shadow the first",
                        {}, {}});
        }
    }
    for (const Resource& res : doc.resources) check_material_bodies(status, res, res_by_id);

    // Actors may not be their own ancestor: the engine walks the chain at load.
    for (const Actor& actor : doc.actors) {
        const Actor* walk = &actor;
        for (std::size_t hops = 0; walk->parent.has_value(); ++hops) {
            auto it = by_id.find(static_cast<u32>(*walk->parent));
            if (it == by_id.end()) break;
            walk = it->second;
            if (walk == &actor || hops > doc.actors.size()) {
                status.add({Severity::Blocking, "DM.ACTOR.PARENT_CYCLE",
                            "actor parent chain contains a cycle", actor.name, {}});
                break;
            }
        }
    }
    return status;
}

// ─────────────────────────────────────────────────────────────────────────────
// field_equal — declared by the frozen contract, defined here
// ─────────────────────────────────────────────────────────────────────────────
namespace {

// A ResourceId is an allocation artifact; two documents built by different histories will number
// their resources differently. Equality therefore compares the IDENTITY a reference stands for.
struct ResourceKey {
    bool             present{false};
    ResourceKind     kind{};
    ResourceNameHash name{};
    friend bool operator==(const ResourceKey& a, const ResourceKey& b) noexcept {
        return a.present == b.present && (!a.present || (a.kind == b.kind && a.name == b.name));
    }
};

class IdSpace {
public:
    explicit IdSpace(const Document& doc) {
        for (const Resource& r : doc.resources) {
            resources_[static_cast<u32>(r.id)] = ResourceKey{true, r.kind, r.name};
        }
        for (const Actor& a : doc.actors) actors_[static_cast<u32>(a.id)] = raw(a.nodeid);
    }
    ResourceKey resource(ResourceId id) const {
        auto it = resources_.find(static_cast<u32>(id));
        return it == resources_.end() ? ResourceKey{} : it->second;
    }
    std::optional<u64> actor(std::optional<ActorId> id) const {
        if (!id.has_value()) return std::nullopt;
        auto it = actors_.find(static_cast<u32>(*id));
        return it == actors_.end() ? std::optional<u64>{} : std::optional<u64>{it->second};
    }

private:
    std::unordered_map<u32, ResourceKey> resources_;
    std::unordered_map<u32, u64>         actors_;
};

// Every alternative is compared explicitly: std::variant's operator== would require Vec3 and Quat
// to be equality-comparable, and giving geometry a default operator== would silently compare NaN
// payloads as unequal and -0.0 as equal to 0.0 — the opposite of what byte-exactness needs.
bool same_value(const FieldValue& a, const FieldValue& b, const IdSpace& ia, const IdSpace& ib) {
    if (a.kind != b.kind || a.v.index() != b.v.index()) return false;
    if (const auto* p = std::get_if<u32>(&a.v)) return *p == std::get<u32>(b.v);
    if (const auto* p = std::get_if<i32>(&a.v)) return *p == std::get<i32>(b.v);
    if (const auto* p = std::get_if<f32>(&a.v)) return same_f32(*p, std::get<f32>(b.v));
    if (const auto* p = std::get_if<u64>(&a.v)) return *p == std::get<u64>(b.v);
    if (const auto* p = std::get_if<Symbol64>(&a.v)) return *p == std::get<Symbol64>(b.v);
    if (const auto* p = std::get_if<Vec3>(&a.v)) return same(*p, std::get<Vec3>(b.v));
    if (const auto* p = std::get_if<Quat>(&a.v)) return same(*p, std::get<Quat>(b.v));
    if (const auto* p = std::get_if<std::vector<u8>>(&a.v)) return *p == std::get<std::vector<u8>>(b.v);
    return ia.resource(std::get<ResourceId>(a.v)) == ib.resource(std::get<ResourceId>(b.v));
}

bool same_body(const ModelFragment&, const ModelFragment&, const IdSpace&, const IdSpace&);

bool same_sha(const std::array<u8, 32>& a, const std::array<u8, 32>& b) noexcept { return a == b; }

bool same_params(const std::vector<MaterialParam>& a, const std::vector<MaterialParam>& b) {
    return same_seq(a, b, [](const MaterialParam& x, const MaterialParam& y) {
        return x.name == y.name && x.count == y.count
            && std::equal(x.value.begin(), x.value.end(), y.value.begin(), same_f32);
    });
}

bool same_ref(std::optional<ResourceId> a, std::optional<ResourceId> b, const IdSpace& ia, const IdSpace& ib) {
    return a.has_value() == b.has_value() && (!a || ia.resource(*a) == ib.resource(*b));
}

// The mesh, material and edit bodies are DESTRUCTURED, as same_script below explains: a field added to any of
// them stops this file compiling until someone decides how it compares.
template <class SameMaterial>
bool same_mesh(const MeshBody& a, const MeshBody& b, const IdSpace& ia, const IdSpace& ib, SameMaterial same_material, bool same_origin) {
    const auto& [x_pos, x_nrm, x_tan, x_uv0, x_uv1, x_col, x_idx, x_sub, x_root, x_cut, x_lods] = a;
    const auto& [y_pos, y_nrm, y_tan, y_uv0, y_uv1, y_col, y_idx, y_sub, y_root, y_cut, y_lods] = b;
    return same_seq(x_pos, y_pos, [](const Vec3& x, const Vec3& y) { return same(x, y); })
        && same_seq(x_nrm, y_nrm, [](const Vec3& x, const Vec3& y) { return same(x, y); })
        && same_seq(x_tan, y_tan, [](const Vec4& x, const Vec4& y) { return same(x, y); })
        && same_seq(x_uv0, y_uv0, [](const Vec2& x, const Vec2& y) { return same(x, y); })
        && same_seq(x_uv1, y_uv1, [](const Vec2& x, const Vec2& y) { return same(x, y); })
        && x_col == y_col && x_idx == y_idx
        && same_seq(x_sub, y_sub, [&](const MeshSubmesh& x, const MeshSubmesh& y) {
               return x.first_index == y.first_index && x.index_count == y.index_count && same_material(x.material, y.material);
           })
        && (!same_origin || same_ref(x_root, y_root, ia, ib)) && x_cut == y_cut
        && same_seq(x_lods, y_lods, [&](const MeshLodBand& x, const MeshLodBand& y) {
               return ia.resource(x.mesh) == ib.resource(y.mesh) && same_f32(x.from_m, y.from_m) && same_f32(x.to_m, y.to_m)
                   && x.near_hash == y.near_hash && x.near_submesh == y.near_submesh;
           });
}

bool same_mesh(const MeshBody& a, const MeshBody& b, const IdSpace& ia, const IdSpace& ib) {
    return same_mesh(a, b, ia, ib, [&](ResourceId x, ResourceId y) { return ia.resource(x) == ib.resource(y); }, true);
}

bool same_material(const MaterialBody& a, const MaterialBody& b, const IdSpace& ia, const IdSpace& ib) {
    const auto& [x_blend, x_type, x_flags, x_bake, x_set, x_bind, x_scalars, x_params, x_from, x_from_sha, x_stock, x_label, x_edited, x_look] = a;
    const auto& [y_blend, y_type, y_flags, y_bake, y_set, y_bind, y_scalars, y_params, y_from, y_from_sha, y_stock, y_label, y_edited, y_look] = b;
    return x_blend == y_blend && x_type == y_type && x_flags == y_flags
        && same(x_bake, y_bake) && ia.resource(x_set) == ib.resource(y_set)
        && same_seq(x_bind, y_bind, [&](const TextureBinding& x, const TextureBinding& y) {
               return x.input_name == y.input_name && ia.resource(x.texture) == ib.resource(y.texture);
           })
        && same_seq(x_scalars, y_scalars, [](const auto& x, const auto& y) {
               return x.first == y.first && same_f32(x.second, y.second);
           })
        && same_params(x_params, y_params) && x_from == y_from && same_sha(x_from_sha, y_from_sha) && x_stock == y_stock
        && x_label == y_label && x_edited == y_edited && x_look == y_look;
}

bool same_material_edit(const MaterialEditBody& a, const MaterialEditBody& b, const IdSpace& ia, const IdSpace& ib) {
    const auto& [x_base, x_sha, x_params, x_textures, x_stock, x_tints, x_light, x_label] = a;
    const auto& [y_base, y_sha, y_params, y_textures, y_stock, y_tints, y_light, y_label] = b;
    return x_base == y_base && same_sha(x_sha, y_sha) && same_params(x_params, y_params) && x_label == y_label
        && same_seq(x_textures, y_textures, [&](const TextureBinding& x, const TextureBinding& y) {
               return x.input_name == y.input_name && ia.resource(x.texture) == ib.resource(y.texture);
           })
        && x_stock == y_stock && x_light.has_value() == y_light.has_value() && (!x_light || same_f32(*x_light, *y_light))
        && same_seq(x_tints, y_tints, [](const TextureTint& x, const TextureTint& y) {
               const auto& [xi, xb, xs, xt, xm, xh] = x;
               const auto& [yi, yb, ys, yt, ym, yh] = y;
               return xi == yi && xb == yb && same_sha(xs, ys) && same_f32(xt.r, yt.r) && same_f32(xt.g, yt.g)
                   && same_f32(xt.b, yt.b) && xm == ym && same_f32(xh.from_lo, yh.from_lo) && same_f32(xh.from_hi, yh.from_hi)
                   && same_f32(xh.to, yh.to) && same_f32(xh.sat_scale, yh.sat_scale) && same_f32(xh.feather, yh.feather);
           });
}

bool same_model_edit(const ModelEditBody& a, const ModelEditBody& b) {
    const auto& [x_base, x_sha, x_kept, x_materials, x_colours, x_cuts, x_bands] = a;
    const auto& [y_base, y_sha, y_kept, y_materials, y_colours, y_cuts, y_bands] = b;
    const auto same_cut = [](const ModelCut& x, const ModelCut& y) {
        const auto& [xb, xc] = x;
        const auto& [yb, yc] = y;
        return same_f32(xb.pos.x, yb.pos.x) && same_f32(xb.pos.y, yb.pos.y) && same_f32(xb.pos.z, yb.pos.z) && same_f32(xb.rot.x, yb.rot.x)
            && same_f32(xb.rot.y, yb.rot.y) && same_f32(xb.rot.z, yb.rot.z) && same_f32(xb.rot.w, yb.rot.w) && same_f32(xb.half.x, yb.half.x)
            && same_f32(xb.half.y, yb.half.y) && same_f32(xb.half.z, yb.half.z) && xc == yc;
    };
    const auto same_band = [](const ModelLodBand& x, const ModelLodBand& y) {
        return same_f32(x.from, y.from) && same_f32(x.to, y.to) && same_f32(x.ratio, y.ratio);
    };
    return x_base == y_base && same_sha(x_sha, y_sha) && x_kept == y_kept && x_materials == y_materials
        && x_colours == y_colours && std::ranges::equal(x_cuts, y_cuts, same_cut) && std::ranges::equal(x_bands, y_bands, same_band);
}

bool same_texture(const TextureBody& a, const TextureBody& b) {
    return a.dxgi_format == b.dxgi_format && a.streaming_disabled == b.streaming_disabled
        && same_seq(a.mips, b.mips, [](const TextureMip& x, const TextureMip& y) {
               return x.width == y.width && x.height == y.height && x.blocks == y.blocks;
           });
}

bool same_shaderset(const ShaderSetBody& a, const ShaderSetBody& b) {
    for (std::size_t i = 0; i < a.stages.size(); ++i) {
        if (a.stages[i].name != b.stages[i].name || a.stages[i].bytecode != b.stages[i].bytecode) {
            return false;
        }
    }
    return a.inputs == b.inputs && a.gpu_companion_size == b.gpu_companion_size;
}

bool same_probes(const ProbeSetBody& a, const ProbeSetBody& b) {
    return same_seq(a.placements, b.placements, [](const ProbePlacement& x, const ProbePlacement& y) {
        return same(x.bounds, y.bounds) && same(x.influence, y.influence)
            && x.probe_index == y.probe_index;
    });
}

bool same_lighting(const LightingIntentBody& a, const LightingIntentBody& b) {
    return a.atlas_size == b.atlas_size && a.bounces == b.bounces
        && same_seq(a.volumes, b.volumes, [](const IrradianceVolume& x, const IrradianceVolume& y) {
               return same(x.bounds, y.bounds) && x.primarylighttype == y.primarylighttype;
           })
        && same_seq(a.lights, b.lights, [](const LightParams& x, const LightParams& y) {
               return x.flags == y.flags && x.type == y.type && same(x.pos, y.pos)
                   && same(x.color, y.color) && same_f32(x.intensity, y.intensity)
                   && same_f32(x.range, y.range);
           });
}

bool same_nav(const NavIntentBody& a, const NavIntentBody& b) {
    return same(a.boundingbox, b.boundingbox) && same(a.svoboundingbox, b.svoboundingbox)
        && same(a.seedpoint, b.seedpoint) && a.numlayers == b.numlayers
        && same_f32(a.resolution, b.resolution) && a.use_resolution == b.use_resolution
        && same_seq(a.exclusionvolumes, b.exclusionvolumes, [](const Obb& x, const Obb& y) { return same(x, y); })
        && same_seq(a.blockingvolumes, b.blockingvolumes, [](const Obb& x, const Obb& y) { return same(x, y); });
}

bool same_opaque(const OpaqueBody& a, const OpaqueBody& b) {
    return a.layout == b.layout
        && same_seq(a.fields, b.fields, [](const OpaqueRawField& x, const OpaqueRawField& y) {
               return x.id == y.id && x.kind == y.kind && x.bytes == y.bytes;
           });
}

// ★ DESTRUCTURED, NOT ENUMERATED -- and that is the whole point of the rewrite.
//
// This function used to compare `while_count`, `for_count`, the node ids, the node type hashes and
// three fields of each transition, and NOTHING ELSE. It never looked at variables, functions,
// attachments or per-node properties. `field_equal` drives dirty-tracking, undo and save decisions,
// so a user who changed a script variable's DEFAULT changed a document that compared EQUAL to the
// one before it: not marked dirty, no undo entry, and a save the editor could decline to perform.
// That is silent data loss in the authoring loop, and it was live before `GraphIR` was widened.
//
// The fix is structural rather than remembered. The structured bindings below must name EVERY
// member of GraphIR: add a field to that type and this translation unit STOPS COMPILING until
// someone decides how the new field compares. A hand-written list of members and a growing struct
// fall out of sync exactly once, quietly, and this is what that cost.
bool same_script(const std::shared_ptr<ScriptGraphBody>& a, const std::shared_ptr<ScriptGraphBody>& b,
                 const IdSpace& ia, const IdSpace& ib) {
    if (!a || !b) return a == b;

    const auto& [x_asset, x_nodes, x_trans, x_vars, x_funcs, x_atts, x_data, x_varport,
                 x_varwrite, x_lits, x_derived, x_roots, x_orders, x_pool, x_while, x_for, x_threads,
                 x_thread_data, x_save_counters] = a->ir;
    const auto& [y_asset, y_nodes, y_trans, y_vars, y_funcs, y_atts, y_data, y_varport,
                 y_varwrite, y_lits, y_derived, y_roots, y_orders, y_pool, y_while, y_for, y_threads,
                 y_thread_data, y_save_counters] = b->ir;

    if (x_asset != y_asset || x_while != y_while || x_for != y_for) return false;
    if (x_threads != y_threads || x_thread_data != y_thread_data) return false;
    if (x_save_counters != y_save_counters) return false;

    // Everything whose members are values compares by value: the contract gives each of these types
    // a defaulted operator==, so a field added to any of THEM is covered here without a change.
    if (x_trans != y_trans) return false;
    if (x_vars != y_vars) return false;
    if (x_funcs != y_funcs) return false;
    if (x_atts != y_atts) return false;
    if (x_data != y_data) return false;
    if (x_varport != y_varport) return false;
    if (x_varwrite != y_varwrite) return false;
    if (x_lits != y_lits) return false;
    if (x_derived != y_derived) return false;
    if (x_roots != y_roots) return false;
    if (x_orders != y_orders) return false;
    if (x_pool != y_pool) return false;

    // Nodes are the one exception, and it is not a shortcut: `NodeInst::props` holds
    // `model::FieldValue`, which may carry a ResourceId. Resource ids are ALLOCATION-LOCAL, so two
    // documents that are equal can hold different ones -- comparing them by value would report a
    // spurious difference and mark every reopened project dirty. They go through the IdSpace, the
    // same way every other field in this file does.
    if (x_nodes.size() != y_nodes.size()) return false;
    for (std::size_t i = 0; i < x_nodes.size(); ++i) {
        const script::NodeInst& xn = x_nodes[i];
        const script::NodeInst& yn = y_nodes[i];
        if (!(xn.id == yn.id) || xn.type_class != yn.type_class || xn.type_hash != yn.type_hash
            || xn.has_execute_body != yn.has_execute_body || xn.port_values != yn.port_values) {
            return false;
        }
        if (xn.props.size() != yn.props.size()) return false;
        for (std::size_t k = 0; k < xn.props.size(); ++k) {
            if (xn.props[k].first != yn.props[k].first) return false;
            if (!same_value(xn.props[k].second, yn.props[k].second, ia, ib)) return false;
        }
    }
    return true;
}

bool same_body(const ModelFragment& a, const ModelFragment& b, const IdSpace& ia, const IdSpace& ib) {
    if (a.index() != b.index()) return false;
    if (const auto* p = std::get_if<MeshBody>(&a)) return same_mesh(*p, std::get<MeshBody>(b), ia, ib);
    if (const auto* p = std::get_if<MaterialBody>(&a)) return same_material(*p, std::get<MaterialBody>(b), ia, ib);
    if (const auto* p = std::get_if<TextureBody>(&a)) return same_texture(*p, std::get<TextureBody>(b));
    if (const auto* p = std::get_if<ShaderSetBody>(&a)) return same_shaderset(*p, std::get<ShaderSetBody>(b));
    if (const auto* p = std::get_if<SoundBankBody>(&a)) {
        const auto& q = std::get<SoundBankBody>(b);
        return p->bank_name == q.bank_name && p->payload == q.payload;
    }
    if (const auto* p = std::get_if<SoundEventBody>(&a)) {
        const auto& q = std::get<SoundEventBody>(b);
        return p->event_name == q.event_name && ia.resource(p->bank) == ib.resource(q.bank);
    }
    if (const auto* p = std::get_if<FontBody>(&a)) {
        const auto& q = std::get<FontBody>(b);
        return p->font_name == q.font_name && p->payload == q.payload;
    }
    if (const auto* p = std::get_if<LanguageTableBody>(&a)) return p->strings == std::get<LanguageTableBody>(b).strings;
    if (const auto* p = std::get_if<std::shared_ptr<ScriptGraphBody>>(&a)) {
        return same_script(*p, std::get<std::shared_ptr<ScriptGraphBody>>(b), ia, ib);
    }
    if (const auto* p = std::get_if<UICanvasBody>(&a)) {
        const auto& q = std::get<UICanvasBody>(b);
        return p->raw == q.raw && p->layout == q.layout;
    }
    if (const auto* p = std::get_if<ParticleBody>(&a)) {
        const auto& q = std::get<ParticleBody>(b);
        return p->raw == q.raw && p->layout == q.layout;
    }
    if (const auto* p = std::get_if<ParticleEffectEditBody>(&a)) return *p == std::get<ParticleEffectEditBody>(b);
    if (const auto* p = std::get_if<SkeletonBody>(&a)) {
        const auto& q = std::get<SkeletonBody>(b);
        return p->raw == q.raw && p->layout == q.layout;
    }
    if (const auto* p = std::get_if<AnimSetBody>(&a)) {
        const auto& q = std::get<AnimSetBody>(b);
        return p->raw == q.raw && p->layout == q.layout;
    }
    if (const auto* p = std::get_if<ProbeSetBody>(&a)) return same_probes(*p, std::get<ProbeSetBody>(b));
    if (const auto* p = std::get_if<LightingIntentBody>(&a)) return same_lighting(*p, std::get<LightingIntentBody>(b));
    if (const auto* p = std::get_if<CollisionIntentBody>(&a)) {
        const auto& q = std::get<CollisionIntentBody>(b);
        return ia.resource(p->source_mesh) == ib.resource(q.source_mesh)
            && p->flags_word == q.flags_word && p->walkable == q.walkable;
    }
    if (const auto* p = std::get_if<NavIntentBody>(&a)) return same_nav(*p, std::get<NavIntentBody>(b));
    if (const auto* p = std::get_if<PostProcessBody>(&a)) {
        const auto& q = std::get<PostProcessBody>(b);
        return p->raw == q.raw && p->layout == q.layout;
    }
    if (const auto* p = std::get_if<MaterialEditBody>(&a)) return same_material_edit(*p, std::get<MaterialEditBody>(b), ia, ib);
    if (const auto* p = std::get_if<ModelEditBody>(&a)) return same_model_edit(*p, std::get<ModelEditBody>(b));
    return same_opaque(std::get<OpaqueBody>(a), std::get<OpaqueBody>(b));
}

bool same_gamemode(const GamemodeConfig& a, const GamemodeConfig& b,
                   const IdSpace& ia, const IdSpace& ib) {
    if (a.target_identities != b.target_identities) return false;
    if (a.arena.has_value() != b.arena.has_value()) return false;
    if (a.arena && (a.arena->disc != b.arena->disc || a.arena->goal_count != b.arena->goal_count)) return false;
    if (a.combat.has_value() != b.combat.has_value()) return false;
    if (a.combat && a.combat->mode != b.combat->mode) return false;
    if (a.ai.has_value() != b.ai.has_value()) return false;
    if (a.ai) {
        if (a.ai->bots_expected != b.ai->bots_expected) return false;
        const ResourceKey ka = a.ai->nav_intent ? ia.resource(*a.ai->nav_intent) : ResourceKey{};
        const ResourceKey kb = b.ai->nav_intent ? ib.resource(*b.ai->nav_intent) : ResourceKey{};
        if (!(ka == kb)) return false;
    }
    if (a.scripted_rules.size() != b.scripted_rules.size()) return false;
    for (std::size_t i = 0; i < a.scripted_rules.size(); ++i) {
        if (!(ia.resource(a.scripted_rules[i]) == ib.resource(b.scripted_rules[i]))) return false;
    }
    return true;
}

}  // namespace

// Scene prop rows and level facts take part in field equality.
static bool same_scene_rows(const std::vector<ScenePropRow>& x, const std::vector<ScenePropRow>& y) {
    if (x.size() != y.size()) return false;
    for (std::size_t i = 0; i < x.size(); ++i) {
        if (x[i].table != y[i].table || x[i].bytes != y[i].bytes || x[i].owner_offset != y[i].owner_offset
            || x[i].pose_offset != y[i].pose_offset) {
            return false;
        }
    }
    return true;
}

// SEAMS-1b: the scene node, bytes and words exactly; the pose under the Document's float rule.
static bool same_scene_node(const std::optional<SceneNode>& x, const std::optional<SceneNode>& y) {
    if (x.has_value() != y.has_value()) return false;
    if (!x) return true;
    if (x->names != y->names || x->w0 != y->w0 || x->w8 != y->w8 || x->w52 != y->w52 || x->has_w48 != y->has_w48
        || x->w48_stock != y->w48_stock || !same(x->ref_pose, y->ref_pose) || x->owned_shapes != y->owned_shapes
        || x->shapes.size() != y->shapes.size()) {
        return false;
    }
    for (std::size_t i = 0; i < x->shapes.size(); ++i) {
        const SceneShape& a = x->shapes[i];
        const SceneShape& b = y->shapes[i];
        if (a.key != b.key || a.map1_key != b.map1_key || a.map1_position != b.map1_position || a.node_type != b.node_type || a.names != b.names
            || a.geometry != b.geometry || a.shape_list_entry != b.shape_list_entry) {
            return false;
        }
    }
    return true;
}

static bool same_level(const LevelFacts& x, const LevelFacts& y) {
    const EngineLimitRequest& lx = x.engine_limits;
    const EngineLimitRequest& ly = y.engine_limits;
    if (x.mode != y.mode || x.law != y.law || x.gametype != y.gametype || x.own_post_effects != y.own_post_effects || lx.thread_scratch_mb != ly.thread_scratch_mb
        || lx.physics_zone_stack_mb != ly.physics_zone_stack_mb || lx.stack_max_allocs != ly.stack_max_allocs) {
        return false;
    }
    const Vec3& cx = x.sky.colour_linear;
    const Vec3& cy = y.sky.colour_linear;
    if (cx.x != cy.x || cx.y != cy.y || cx.z != cy.z || x.sky.intensity != y.sky.intensity) return false;
    if (x.kits.size() != y.kits.size()) return false;
    for (std::size_t i = 0; i < x.kits.size(); ++i) {
        if (x.kits[i].key != y.kits[i].key || x.kits[i].counter != y.kits[i].counter || !same(x.kits[i].at, y.kits[i].at)) {
            return false;
        }
    }
    return true;
}

bool draws_alike(const Document& doc, const Resource& a, const Resource& b) {
    if (a.kind != b.kind) return false;
    const IdSpace ids(doc);
    const auto material_alike = [&](const Resource* x, const Resource* y) {
        if (x == y) return true;
        if (x == nullptr || y == nullptr || x->kind != y->kind) return false;
        if (x->kind == ResourceKind::Material) {
            const auto* p = std::get_if<MaterialBody>(&x->body);
            const auto* q = std::get_if<MaterialBody>(&y->body);
            if (p == nullptr || q == nullptr) return false;
            MaterialBody other = *q;
            other.label = p->label;
            other.user_edited = p->user_edited;
            return same_material(*p, other, ids, ids);
        }
        const auto* p = std::get_if<MaterialEditBody>(&x->body);
        const auto* q = std::get_if<MaterialEditBody>(&y->body);
        if (p == nullptr || q == nullptr) return false;
        MaterialEditBody other = *q;
        other.label = p->label;
        return same_material_edit(*p, other, ids, ids);
    };
    if (a.kind == ResourceKind::Mesh) {
        const auto* x = std::get_if<MeshBody>(&a.body);
        const auto* y = std::get_if<MeshBody>(&b.body);
        return x != nullptr && y != nullptr && same_mesh(*x, *y, ids, ids, [&](ResourceId p, ResourceId q) {
            return material_alike(find_resource(doc, p), find_resource(doc, q));
        }, false);
    }
    const auto* x = std::get_if<ModelEditBody>(&a.body);
    const auto* y = std::get_if<ModelEditBody>(&b.body);
    if (x == nullptr || y == nullptr || x->materials.size() != y->materials.size()) return false;
    const auto named = [&](Symbol64 name) {
        const auto at = std::ranges::find_if(doc.resources, [&](const Resource& r) {
            return (r.kind == ResourceKind::MaterialEdit || r.kind == ResourceKind::Material) && raw(r.name) == static_cast<u64>(name);
        });
        return at != doc.resources.end() ? &*at : nullptr;
    };
    ModelEditBody other = *y;
    for (std::size_t i = 0; i < x->materials.size(); ++i) {
        const auto& [from, to] = x->materials[i];
        const auto& [other_from, other_to] = y->materials[i];
        if (from != other_from) return false;
        if (to == other_to) continue;
        const Resource* own = named(to);
        if (own == nullptr || !material_alike(own, named(other_to))) return false;
        other.materials[i].second = to;
    }
    return same_model_edit(*x, other);
}

bool field_equal(const Document& a, const Document& b) noexcept {
    if (!same_level(a.level, b.level) || a.export_name != b.export_name || a.script_const_edits != b.script_const_edits
        || a.canvas_edits != b.canvas_edits) return false;
    if (a.stock_graph_edits != b.stock_graph_edits || a.hidden_backdrop != b.hidden_backdrop
        || a.deleted_backdrop != b.deleted_backdrop) return false;
    if (a.backdrop_materials != b.backdrop_materials || a.backdrop_source != b.backdrop_source) return false;
    if (a.kept_bakes != b.kept_bakes || a.vis_zones != b.vis_zones || a.vis_rules != b.vis_rules) return false;
    if (a.quest_overrides != b.quest_overrides) return false;
    if (a.derived_marks != b.derived_marks || a.feature_origins != b.feature_origins
        || a.damaged_feature_origins != b.damaged_feature_origins) {
        return false;
    }
    if (a.identity.self != b.identity.self || a.identity.parent != b.identity.parent) return false;
    if (a.schema_version.major != b.schema_version.major
        || a.schema_version.minor != b.schema_version.minor) {
        return false;
    }
    if (a.actors.size() != b.actors.size() || a.resources.size() != b.resources.size()) return false;
    if (a.lights.size() != b.lights.size()) return false;

    const IdSpace ia(a);
    const IdSpace ib(b);

    // Row order is engine-visible, so lights compare in Document order.
    for (std::size_t i = 0; i < a.lights.size(); ++i) {
        const SceneLight& x = a.lights[i];
        const SceneLight& y = b.lights[i];
        if (x.name != y.name || x.baked != y.baked || x.row != y.row || !same(x.pose, y.pose)) return false;
        if (ia.actor(x.attached_to) != ib.actor(y.attached_to)) return false;
    }

    const std::vector<const Actor*> aa = actors_in_canonical_order(a);
    const std::vector<const Actor*> ab = actors_in_canonical_order(b);
    for (std::size_t i = 0; i < aa.size(); ++i) {
        const Actor& x = *aa[i];
        const Actor& y = *ab[i];
        if (x.nodeid != y.nodeid || x.name != y.name || x.visible != y.visible) return false;
        if (!same(x.transform, y.transform)) return false;
        if (!same_scene_rows(x.scene_rows, y.scene_rows)) return false;
        if (!same_scene_node(x.scene_node, y.scene_node)) return false;
        if (ia.actor(x.parent) != ib.actor(y.parent)) return false;
        if (x.components.size() != y.components.size()) return false;
        const std::vector<const ComponentInstance*> cx = components_in_canonical_order(x);
        const std::vector<const ComponentInstance*> cy = components_in_canonical_order(y);
        for (std::size_t j = 0; j < cx.size(); ++j) {
            if (cx[j]->system != cy[j]->system || cx[j]->instance_name != cy[j]->instance_name) return false;
            const auto fx = fields_in_canonical_order(*cx[j]);
            const auto fy = fields_in_canonical_order(*cy[j]);
            if (fx.size() != fy.size()) return false;
            for (std::size_t k = 0; k < fx.size(); ++k) {
                if (fx[k].first != fy[k].first) return false;
                if (!same_value(*fx[k].second, *fy[k].second, ia, ib)) return false;
            }
        }
    }

    const std::vector<const Resource*> ra = resources_in_canonical_order(a);
    const std::vector<const Resource*> rb = resources_in_canonical_order(b);
    for (std::size_t i = 0; i < ra.size(); ++i) {
        if (ra[i]->kind != rb[i]->kind || ra[i]->name != rb[i]->name) return false;
        if (!same_body(ra[i]->body, rb[i]->body, ia, ib)) return false;
    }

    return same_gamemode(a.gamemode, b.gamemode, ia, ib);
}

std::optional<Symbol64> stock_component_name(CsNameHash system) {
    struct Stock {
        std::string_view type_name;
        Symbol64 name;
    };
    static constexpr std::array kStock{
        Stock{"CPhysicsCRWin10", Symbol64{0x5B8CC538E22AD937ull}},  // ncaPhysics
        Stock{"CSoundCRWin10", Symbol64{0x38EE950426EA8A62ull}},    // ncaSound
        Stock{"CEventCRWin10", Symbol64{0x38EE95123FFA8A72ull}},    // ncaEvent: all 390 stock rows (27 levels)
    };
    static const std::array<CsNameHash, kStock.size()> systems = [] {
        std::array<CsNameHash, kStock.size()> out{};
        for (std::size_t i = 0; i < kStock.size(); ++i) {
            const registry::CrLayout* layout = registry::cr_layout_for_type(registry::type_key_of_name(kStock[i].type_name));
            if (layout != nullptr) out[i] = registry::system_key_of(*layout);
        }
        return out;
    }();
    if (system == CsNameHash{}) return std::nullopt;
    for (std::size_t i = 0; i < kStock.size(); ++i) {
        if (systems[i] == system) return kStock[i].name;
    }
    return std::nullopt;
}

}  // namespace echo::model
