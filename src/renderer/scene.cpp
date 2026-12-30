#include <echo/renderer/scene.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include <echo/bakes/rest_colour.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/model_rest.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/nested_access.hpp>

namespace echo::render {
namespace {

// ★ EDITOR CHROME, NOT SHADING. These three are the only authored magnitudes in this file and none
//   of them is in a shading, post or exposure path: they size and tint the placement MARKERS the
//   viewport draws where the Document says an actor is. They carry no claim about how anything
//   looks in game — that is what the frame graph's empty stages are for.
//
//   kActorMarkerMetres is a marker EXTENT, not an actor's size: until `CStaticInstanceModelCR`,
//   `CLevelAABBCR` and `CBoundingSphereCR` are decoded the Document holds no extent for an actor at
//   all. Half a metre reads correctly against the one-metre floor grid, which is how the viewport
//   makes the Y-up-metres convention visible instead of merely asserted.
constexpr f32 kActorMarkerMetres = 0.5f;
constexpr f32 kClassSaturation = 0.55f;
constexpr f32 kClassValue = 0.90f;

u32 pack_rgba(f32 r, f32 g, f32 b, f32 a) noexcept {
    const auto q = [](f32 v) {
        return static_cast<u32>(std::lround(std::clamp(v, 0.f, 1.f) * 255.f));
    };
    return q(r) | (q(g) << 8) | (q(b) << 16) | (q(a) << 24);
}

u32 hue_to_rgba(f32 hue_degrees) noexcept {
    const f32 h = std::fmod(hue_degrees, 360.f) / 60.f;
    const f32 c = kClassValue * kClassSaturation;
    const f32 x = c * (1.f - std::fabs(std::fmod(h, 2.f) - 1.f));
    const f32 m = kClassValue - c;
    f32       rgb[3]{};
    switch (static_cast<int>(h)) {
        case 0:  rgb[0] = c; rgb[1] = x; break;
        case 1:  rgb[0] = x; rgb[1] = c; break;
        case 2:  rgb[1] = c; rgb[2] = x; break;
        case 3:  rgb[1] = x; rgb[2] = c; break;
        case 4:  rgb[0] = x; rgb[2] = c; break;
        default: rgb[0] = c; rgb[2] = x; break;
    }
    return pack_rgba(rgb[0] + m, rgb[1] + m, rgb[2] + m, 1.f);
}

u64 mix(u64 h, u64 v) noexcept {
    h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    return h;
}

std::string hex64(u64 v) {
    char buffer[19];
    std::snprintf(buffer, sizeof buffer, "0x%016llX", static_cast<unsigned long long>(v));
    return std::string(buffer);
}

// ★ THE INSTANCE MATRIX IS THE PLACEMENT'S REAL WORLD TRANSFORM, WITH NO MARKER SCALE IN IT.
//   It used to fold kActorMarkerMetres in, which was invisible while everything drawn was a marker
//   -- and then real geometry arrived and every mesh rendered at HALF SIZE, so a continuous arena
//   came out as disconnected fragments floating apart. The marker's size now lives in the marker
//   cube's own vertices, where it belongs, and one matrix serves both markers and meshes.
void grow(Aabb& box, Vec3 p, f32 pad) noexcept {
    box.lo.x = std::min(box.lo.x, p.x - pad);
    box.lo.y = std::min(box.lo.y, p.y - pad);
    box.lo.z = std::min(box.lo.z, p.z - pad);
    box.hi.x = std::max(box.hi.x, p.x + pad);
    box.hi.y = std::max(box.hi.y, p.y + pad);
    box.hi.z = std::max(box.hi.z, p.z + pad);
}

// Tukey's fence, per axis: the interquartile range extended by 1.5 IQR either side. A placement
// outside it is an outlier by the standard definition rather than by a number chosen here, which
// matters because this is the box the default camera frames. Clamped to the true bounds so `focus`
// is always a subset of what exists, and widened when a level is so uniform that the fence
// collapses to a point.
Aabb focus_bounds(const SceneData& scene, const Aabb& bounds) {
    if (scene.actor_world.size() < 8) return bounds;

    std::vector<f32> axis(scene.actor_world.size());
    Aabb             out = bounds;
    f32* const       lo[3] = {&out.lo.x, &out.lo.y, &out.lo.z};
    f32* const       hi[3] = {&out.hi.x, &out.hi.y, &out.hi.z};
    const f32        bound_lo[3] = {bounds.lo.x, bounds.lo.y, bounds.lo.z};
    const f32        bound_hi[3] = {bounds.hi.x, bounds.hi.y, bounds.hi.z};

    for (int a = 0; a < 3; ++a) {
        for (std::size_t i = 0; i < scene.actor_world.size(); ++i) {
            const Vec3 p = affine_translation(scene.actor_world[i]);
            axis[i] = a == 0 ? p.x : (a == 1 ? p.y : p.z);
        }
        const std::size_t q1 = axis.size() / 4;
        const std::size_t q3 = (axis.size() * 3) / 4;
        std::nth_element(axis.begin(), axis.begin() + static_cast<std::ptrdiff_t>(q1), axis.end());
        const f32 low = axis[q1];
        std::nth_element(axis.begin(), axis.begin() + static_cast<std::ptrdiff_t>(q3), axis.end());
        const f32 high = axis[q3];
        const f32 fence = 1.5f * (high - low);
        *lo[a] = std::max(bound_lo[a], low - fence);
        *hi[a] = std::min(bound_hi[a], high + fence);
        if (*hi[a] - *lo[a] < 1.f) {
            const f32 centre = 0.5f * (*lo[a] + *hi[a]);
            *lo[a] = std::max(bound_lo[a], centre - 0.5f);
            *hi[a] = std::min(bound_hi[a], centre + 0.5f);
        }
    }
    return out;
}


// ── The per-instance field map, resolved once ───────────────────────────────────────────────────
//
// ★ RESOLVE ONCE, READ MANY (14 §12). `resolve` refuses an unknown name at the one moment the name
//   still exists to name in the diagnostic; `read` cannot fail, so the extract loop below has no
//   error path to swallow. The resolution is done here, at first use, and never per row.
//
// ★ AND THE READ IS LINEAR ON PURPOSE — DO NOT "OPTIMISE" IT. `ComponentInstance::fields` is
//   documented "canonical order: by FieldId", but `DocumentEditor::set_field` APPENDS a field the
//   instance did not already carry, so the comment is aspirational. A binary search would read
//   every imported row correctly and silently miss the field the user just edited, which is exactly
//   the change this viewport exists to show. `FieldAccess::read` scans; nothing here second-guesses
//   it, and nothing here caches a field position.
struct PlacementFields {
    bool           ok{};
    CsNameHash     sim_system{};
    CsNameHash     xf_system{};
    model::FieldRef asset;
    model::FieldRef transformname;
    bool           colour_ok{};
    model::FieldRef light_mask;
    bool           light_mask_ok{};
    model::FieldRef colour[4];   // r, g, b, a
    model::FieldRef init_position;
    model::FieldRef init_rotation;
    model::FieldRef init_scale;
    // The per-actor / dynamic side. Resolved separately and allowed to be absent: a build whose
    // registry has no CModelCR layout draws the static level and says so through `model_rows`,
    // rather than refusing to draw anything.
    bool           model_ok{};
    CsNameHash     model_system{};
    model::FieldRef modelasset;
    model::FieldRef model_transformname;
    bool           anim_ok{};
    CsNameHash     anim_system{};
    model::FieldRef base_anim;
    model::FieldRef setup_anim;
    CsNameHash     net_physics_system{};
    CsNameHash     texture_override_system{};
    CsNameHash     shared_canvas_system{};
    // CCanvasUICR's `model` and `texture`: an Override row names the texture its canvas replaces (render.kiosk_model).
    bool           canvas_ok{};
    CsNameHash     canvas_system{};
    model::FieldRef canvas_model;
    model::FieldRef canvas_texture;
    // CInstanceModelCR: the same record shape as the static row from `asset` on.
    bool           im_ok{};
    CsNameHash     im_system{};
    model::FieldRef im_asset;
    model::FieldRef im_transformname;
    model::FieldRef im_lodmask;
    model::FieldRef im_colour[4];
    bool           im_light_mask_ok{};
    model::FieldRef im_light_mask;
    bool           script_ok{};
    CsNameHash     script_system{};
    model::FieldRef scriptasset;
    // The script row's per-actor variable overrides the goal colour reads.
    bool                  overrides_ok{};
    model::NestedFieldRef int_id, int_name, int_value;
    model::NestedFieldRef real4_id, real4_name, real4_value[4];
};

// The archive type names are data keys, not level identity and not resource kinds: no ceiling class
// is enumerated here and no level name appears.
constexpr std::string_view kStaticInstanceType = "CStaticInstanceModelCRWin10";
constexpr std::string_view kTransformType = "CTransformCRWin10";
constexpr std::string_view kModelType = "CModelCRWin10";
constexpr std::string_view kAnimationType = "CAnimationCRWin10";
constexpr std::string_view kNetPhysicsType = "CR15NetPhysicsCRWin10";
constexpr std::string_view kInstanceModelType = "CInstanceModelCRWin10";
constexpr std::string_view kScriptType = "CScriptCRWin10";
constexpr std::string_view kTextureOverrideType = "CTextureOverrideCRWin10";
constexpr std::string_view kSharedCanvasType = "CSharedCanvasUICRWin10";
constexpr std::string_view kCanvasType = "CCanvasUICRWin10";

CsNameHash system_of(std::string_view type_name) noexcept {
    for (const codecs::CrEmitter& emitter : codecs::cr_emitters()) {
        if (emitter.type_name == type_name) return emitter.system;
    }
    return CsNameHash{};
}

const PlacementFields& placement_fields() {
    static const PlacementFields resolved = [] {
        PlacementFields out;
        out.sim_system = system_of(kStaticInstanceType);
        out.xf_system = system_of(kTransformType);
        if (static_cast<u64>(out.sim_system) == 0 || static_cast<u64>(out.xf_system) == 0) return out;

        const auto take = [](CsNameHash system, std::string_view name, model::FieldRef& slot) {
            Result<model::FieldRef> ref = model::FieldAccess::resolve(system, name);
            if (!ref.ok()) return false;
            slot = ref.value();
            return true;
        };
        // A build whose registry lacks any of these draws markers and says so through the counters;
        // it does not guess an ordinal, because it cannot.
        out.ok = take(out.sim_system, "asset", out.asset)
                 && take(out.sim_system, "transformname", out.transformname)
                 && take(out.xf_system, "init_position", out.init_position)
                 && take(out.xf_system, "init_rotation", out.init_rotation)
                 && take(out.xf_system, "init_scale", out.init_scale);
        out.colour_ok = take(out.sim_system, "r", out.colour[0]) && take(out.sim_system, "g", out.colour[1])
                        && take(out.sim_system, "b", out.colour[2]) && take(out.sim_system, "a", out.colour[3]);
        out.light_mask_ok = take(out.sim_system, "LightMaskBitFlags", out.light_mask);

        out.model_system = system_of(kModelType);
        out.model_ok = static_cast<u64>(out.model_system) != 0
                       && take(out.model_system, "init.modelasset", out.modelasset)
                       && take(out.model_system, "init.transformname", out.model_transformname);

        out.im_system = system_of(kInstanceModelType);
        out.im_ok = static_cast<u64>(out.im_system) != 0 && take(out.im_system, "asset", out.im_asset)
                    && take(out.im_system, "transformname", out.im_transformname)
                    && take(out.im_system, "lodmask", out.im_lodmask)
                    && take(out.im_system, "r", out.im_colour[0]) && take(out.im_system, "g", out.im_colour[1])
                    && take(out.im_system, "b", out.im_colour[2]) && take(out.im_system, "a", out.im_colour[3]);
        out.im_light_mask_ok = out.im_ok && take(out.im_system, "LightMaskBitFlags", out.im_light_mask);

        out.texture_override_system = system_of(kTextureOverrideType);
        out.shared_canvas_system = system_of(kSharedCanvasType);
        out.canvas_system = system_of(kCanvasType);
        out.canvas_ok = static_cast<u64>(out.canvas_system) != 0 && take(out.canvas_system, "model", out.canvas_model)
                        && take(out.canvas_system, "texture", out.canvas_texture);
        out.script_system = system_of(kScriptType);
        out.script_ok = static_cast<u64>(out.script_system) != 0 && take(out.script_system, "scriptasset", out.scriptasset);
        const auto take_nested = [&](std::string_view table, std::string_view name, model::NestedFieldRef& slot) {
            Result<model::NestedFieldRef> ref = model::NestedAccess::resolve(out.script_system, table, name);
            if (!ref.ok()) return false;
            slot = ref.value();
            return true;
        };
        out.overrides_ok = out.script_ok && take_nested("intdata", "id", out.int_id)
                           && take_nested("intdata", "name", out.int_name) && take_nested("intdata", "value", out.int_value)
                           && take_nested("real4data", "id", out.real4_id) && take_nested("real4data", "name", out.real4_name)
                           && take_nested("real4data", "val_x", out.real4_value[0])
                           && take_nested("real4data", "val_y", out.real4_value[1])
                           && take_nested("real4data", "val_z", out.real4_value[2])
                           && take_nested("real4data", "val_w", out.real4_value[3]);

        out.anim_system = system_of(kAnimationType);
        out.anim_ok = static_cast<u64>(out.anim_system) != 0
                      && take(out.anim_system, "init.BaseAnimId.name", out.base_anim)
                      && take(out.anim_system, "init.SetupAnimId.name", out.setup_anim);
        // ECHO_SCENE_HIDE_PHYSICS_POSED: the dynamic-prop selftest's must-fail, the rule before physics bodies posed.
        if (std::size_t n = 0; getenv_s(&n, nullptr, 0, "ECHO_SCENE_HIDE_PHYSICS_POSED") != 0 || n == 0) {
            out.net_physics_system = system_of(kNetPhysicsType);
        }
        return out;
    }();
    return resolved;
}

// A placement row may name the transform that poses it. Stock levels never do -- `transformname` is
// the 0xFFFF.. sentinel on 732/732 rows of mpl_arena_a and 736/736 of mpl_combat_dyson, measured --
// so the row is posed by its actor's own transform. The named path exists because an authored map
// can use it, and a row that names a transform which is NOT there is counted as dangling rather
// than silently falling back.
bool names_an_animation(const model::ComponentInstance& row, model::FieldRef field) {
    const model::FieldValue* value = model::FieldAccess::read(row, field);
    if (value == nullptr) return false;
    u64 id = 0xFFFFFFFFFFFFFFFFull;
    if (const auto* s = std::get_if<Symbol64>(&value->v)) id = static_cast<u64>(*s);
    else if (const auto* n = std::get_if<u64>(&value->v)) id = *n;
    return id != 0xFFFFFFFFFFFFFFFFull && id != 0;
}

// Unknowable (no CAnimationCR layout) counts as posed, so nothing is hidden on a missing registry.
// [INFERRED] A networked physics body is posed by its simulation (CPhysicsCS::UpdatePhysicsPosesMT), not by an
// animation: the game draws the fission flamingo (seen in the game), whose CAnimationCR names no
// animation. Of the 47 unposed arena rows hidden for matching the game frames, only the disc's 2 carry one.
bool actor_is_posed(const model::Actor& actor, const PlacementFields& fields) {
    if (!fields.anim_ok) return true;
    for (const model::ComponentInstance& row : actor.components) {
        if (static_cast<u64>(fields.net_physics_system) != 0 && row.system == fields.net_physics_system) return true;
    }
    for (const model::ComponentInstance& row : actor.components) {
        if (row.system != fields.anim_system) continue;
        if (names_an_animation(row, fields.base_anim) || names_an_animation(row, fields.setup_anim)) return true;
    }
    return false;
}

void resolve_placement_pose(const model::Actor& actor, const model::ComponentInstance& row,
                            const PlacementFields& fields, model::FieldRef name_field, Trs& trs,
                            SceneData& scene) {
    const model::FieldValue* name_value = model::FieldAccess::read(row, name_field);
    const auto* xf_name = name_value != nullptr ? std::get_if<Symbol64>(&name_value->v) : nullptr;
    if (xf_name == nullptr || static_cast<u64>(*xf_name) == 0xFFFFFFFFFFFFFFFFull) return;

    const model::ComponentInstance* pose = model::find_component(actor, fields.xf_system, *xf_name);
    if (pose == nullptr) {
        ++scene.placements_dangling;
        return;
    }
    ++scene.placements_posed;
    if (const model::FieldValue* v = model::FieldAccess::read(*pose, fields.init_position)) {
        if (const auto* p = std::get_if<Vec3>(&v->v)) trs.pos = *p;
    }
    if (const model::FieldValue* v = model::FieldAccess::read(*pose, fields.init_rotation)) {
        if (const auto* q = std::get_if<Quat>(&v->v)) trs.rot = *q;
    }
    if (const model::FieldValue* v = model::FieldAccess::read(*pose, fields.init_scale)) {
        if (const auto* p = std::get_if<Vec3>(&v->v)) trs.scale = *p;
    }
}

// ★ THE CENSUS IS KEYED ON (KIND, KEY), NOT ON KEY. An asset hash is a 64-bit rad_hash of a
//   resource NAME, and the static and dynamic mesh buckets are different namespaces -- nothing
//   stops one hash appearing in both. Keyed on the hash alone, the second kind to arrive would be
//   folded into the first's class and fetched from the wrong bucket, which draws a plausible mesh
//   in the right place. One map per kind makes that unrepresentable rather than unlikely.
using ClassIndex = std::array<std::unordered_map<u64, u32>, 3>;   // one per ClassKind

u32 class_index(SceneData& scene, ClassIndex& index_of, u64 key, ClassKind kind,
                const std::vector<CsNameHash>& systems) {
    std::unordered_map<u64, u32>& bucket = index_of.at(static_cast<std::size_t>(kind));
    auto found = bucket.find(key);
    if (found != bucket.end()) {
        ++scene.classes[found->second].count;
        return found->second;
    }
    SceneClass entry;
    entry.kind = kind;
    entry.key = key;
    entry.rgba = hue_to_rgba(static_cast<f32>(key % 360ull));
    if (kind == ClassKind::MeshAsset) {
        entry.names.push_back("mesh " + hex64(key));
    } else if (kind == ClassKind::DynamicMeshAsset) {
        entry.names.push_back("model " + hex64(key));
    } else {
        entry.systems = systems;
        entry.names.reserve(systems.size());
        for (CsNameHash system : systems) {
            const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(system);
            entry.names.emplace_back(emitter != nullptr ? std::string(emitter->type_name)
                                                        : hex64(static_cast<u64>(system)));
        }
    }
    const u32 slot = static_cast<u32>(scene.classes.size());
    bucket.emplace(key, slot);
    scene.classes.push_back(std::move(entry));
    ++scene.classes[slot].count;
    return slot;
}

bool same_pose(const Trs& a, const Trs& b) noexcept {
    const auto near = [](f32 x, f32 y) { return std::fabs(x - y) <= 1e-4f * (1.f + std::fabs(x)); };
    return near(a.pos.x, b.pos.x) && near(a.pos.y, b.pos.y) && near(a.pos.z, b.pos.z)
           && near(a.scale.x, b.scale.x) && near(a.scale.y, b.scale.y) && near(a.scale.z, b.scale.z)
           && std::fabs(std::fabs(a.rot.x * b.rot.x + a.rot.y * b.rot.y + a.rot.z * b.rot.z
                                  + a.rot.w * b.rot.w) - 1.f) <= 1e-4f;
}

void index_actors(const model::Document& doc, SceneData& scene) {
    const std::size_t n = doc.actors.size();
    scene.actor_ids.resize(n);
    scene.actor_nodeids.resize(n);
    scene.actor_parent.assign(n, SceneData::kNoActor);
    scene.actor_world.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        const model::Actor& actor = doc.actors[i];
        scene.actor_ids[i] = actor.id;
        scene.actor_nodeids[i] = static_cast<u64>(actor.nodeid);
        scene.actor_world[i] = affine_from_trs(actor.transform);
        if (!actor.parent) continue;
        const model::Actor* parent = model::find_actor(doc, *actor.parent);
        if (parent == nullptr || parent == &actor) continue;
        scene.actor_parent[i] = static_cast<u32>(parent - doc.actors.data());
        ++scene.parented_actors;
    }
}

// A registry without the colour fields, or a row missing one, keeps the white default.
void read_instance_colour(const model::ComponentInstance& row, const model::FieldRef (&colour)[4], GpuInstance& inst) {
    for (int k = 0; k < 4; ++k) {
        const model::FieldValue* value = model::FieldAccess::read(row, colour[k]);
        const f32* channel = value != nullptr ? std::get_if<f32>(&value->v) : nullptr;
        if (channel != nullptr) inst.colour[k] = *channel;
    }
}

u16 read_light_mask(const model::ComponentInstance& row, bool field_ok, const model::FieldRef& field) {
    if (!field_ok) return SceneData::kAllLightMask;
    const model::FieldValue* value = model::FieldAccess::read(row, field);
    const u32* mask = value != nullptr ? std::get_if<u32>(&value->v) : nullptr;
    return mask != nullptr ? static_cast<u16>(*mask) : SceneData::kAllLightMask;
}

// CInstanceModelCR rows are drawn on actors running the goal script (38965d90ab25e230), the one
// script whose start state is decoded: it enables one of its two rows and disables the other by
// R15GameExpression `usinglowspec`, which the engine sets only for OVR device class 3. The PC client
// never assigns that class, so it draws the highspec row (REFL_R2.md Round 4). Rows on an actor with
// no CScriptCR are drawn too: no script can disable them (the orange spawn tube's 913363fe pieces,
// which stock probe 19 shows, REFL_R13.md Round 4). The other scripts that own instance models are
// not decoded, so their rows stay undrawn rather than guessed visible.
constexpr u64 kGoalScript = codecs::kGoalScriptAsset;

const model::ComponentInstance* goal_script_row(const model::Actor& actor, const PlacementFields& fields) {
    if (!fields.script_ok) return nullptr;
    for (const model::ComponentInstance& row : actor.components) {
        if (row.system != fields.script_system) continue;
        const model::FieldValue* value = model::FieldAccess::read(row, fields.scriptasset);
        if (value == nullptr) continue;
        if (const auto* n = std::get_if<u64>(&value->v); n != nullptr && *n == kGoalScript) return &row;
        if (const auto* s = std::get_if<Symbol64>(&value->v); s != nullptr && static_cast<u64>(*s) == kGoalScript) return &row;
    }
    return nullptr;
}

// The goal's rest colour (bakes::goal_rest_colour, shared with the baker so both light it alike).
std::array<f32, 4> goal_rest_colour(const model::ComponentInstance& script, const PlacementFields& fields,
                                    bool& team_overridden) {
    team_overridden = false;
    if (!fields.overrides_ok) return bakes::goal_rest_colour(model::ComponentInstance{});
    return bakes::goal_rest_colour(script, &team_overridden);
}

bool runs_any_script(const model::Actor& actor, const PlacementFields& fields) {
    if (static_cast<u64>(fields.script_system) == 0) return true;
    for (const model::ComponentInstance& row : actor.components)
        if (row.system == fields.script_system) return true;
    return false;
}

u64 script_asset_of(const model::ComponentInstance& row, const PlacementFields& fields) {
    const model::FieldValue* value = fields.script_ok ? model::FieldAccess::read(row, fields.scriptasset) : nullptr;
    if (value == nullptr) return 0;
    if (const auto* symbol = std::get_if<Symbol64>(&value->v)) return static_cast<u64>(*symbol);
    if (const auto* number = std::get_if<u64>(&value->v)) return *number;
    return 0;
}

// `parents` is SceneData::actor_parent. A button RestModels hides has no script of its own, so the script that
// shows it runs on an actor above it.
std::vector<ScriptPlacedButton> script_placed(const model::Document& doc, const codecs::RestModels& rest_models, const PlacementFields& fields,
                                              std::span<const u32> parents) {
    static const CsNameHash button_system = codecs::system_of_type("CR15ButtonInteractCRWin10");
    std::vector<ScriptPlacedButton> placed;
    if (static_cast<u64>(button_system) == 0 || static_cast<u64>(fields.script_system) == 0 || !fields.model_ok) return placed;
    for (std::size_t i = 0; i < doc.actors.size(); ++i) {
        const model::Actor& actor = doc.actors[i];
        bool button = false, hidden_model = false;
        for (const model::ComponentInstance& row : actor.components) {
            button = button || row.system == button_system;
            hidden_model = hidden_model || (row.system == fields.model_system && !rest_models.visible(actor, row));
        }
        if (!button || !hidden_model || runs_any_script(actor, fields)) continue;
        std::size_t hops = 0;
        u32         above = parents[i];
        while (above != SceneData::kNoActor && hops++ < doc.actors.size() && !runs_any_script(doc.actors[above], fields)) above = parents[above];
        if (above == SceneData::kNoActor || hops > doc.actors.size()) continue;
        ScriptPlacedButton entry{static_cast<u32>(i), above, 0};
        for (const model::ComponentInstance& row : doc.actors[above].components) {
            if (row.system != fields.script_system) continue;
            const u64 script = script_asset_of(row, fields);
            if (entry.script == 0) entry.script = script;
            if (codecs::script_model_reach(script) != codecs::ScriptModelReach::NamedActors) continue;
            entry.script = script;
            break;
        }
        placed.push_back(entry);
    }
    return placed;
}

// Unscripted CInstanceModelCR assets the game shows at rest. Each was drawn alone against captured
// game frames (PREVIEW_IM.md Round 2): 475c9237 is p01's far score digit (error to the game on the
// pixels it changes 34.3 -> 8.4 on p01, 40.9 -> 12.3 on p02); 5a44593f is the same pair of rows
// mirrored at -z, out of every calibrated view [I]; 105f5b95 is seen through the far goal (12.7 -> 9.0).
// The other unscripted rows stay behind the unscripted switch: drawn alone they move away from the
// game or fall outside every calibrated view. What the game shows there comes from runtime state the
// preview does not have (PREVIEW_IM.md Round 3):
// - score panels 23da3467 (material 76b00a83): layer0_emissive_map is 34dfbe67, a 256x256 UV-grid
//   test card (the lime); the game draws the canvas UI there ("00", team-coloured frame), which
//   scoreboard scripts fill by SetText2 on the "canvasui" component;
// - side-wall screens 29c56ea1 (material 0bc0b575, alpha-tested): layer0_emissive_map is 2a8695c0,
//   an all-zero BC1 image (opaque black), and the input 532a71a6 names c2b6e8ba, which no package
//   ships; the game shows the wall behind.
// Rows on LOD-region members are shown too (codecs::instance_model_shown_unscripted): the launch-tube
// ends eb381ce7 / 00682f34 / 9116ed6e are always in the player's view. Their glow is drawn with the
// row's stored white where the game is dim orange, a colour a tube script sets at runtime [I].
bool shown_at_rest(const model::Actor& actor, u64 asset) { return codecs::instance_model_shown_unscripted(actor, asset); }

// The game's CCanvasUICS puts a canvas RT on the model of the actor whose CTextureOverrideCR
// row it names, so that model is the canvas's surface. Arena's scoreboard and screens are CInstanceModelCR
// actors of this kind that the undecoded-script rule or the unscripted switch above would leave undrawn.
// CSharedCanvasUICS::UpdateOverrideTexture puts its source's RT on the model of
// its own actor the same way, so a CSharedCanvasUICR actor's model is a surface too: arena's score panels.
bool instance_model_tier_drawn(const model::ComponentInstance& row) {
    return static_cast<u64>(row.instance_name) != codecs::kLowspecInstanceModelRow;
}

void emit_instance(GpuInstance& inst, const Affine& world, const SceneClass& klass, u32 klass_index,
                   bool visible) {
    std::memcpy(inst.world, world.m, sizeof inst.world);
    inst.rgba = klass.rgba;
    inst.klass = klass_index;
    inst.flags = visible ? kInstanceVisible : 0u;
}

std::atomic<KioskModelGate> g_kiosk_model_gate{nullptr};

// ECHO_SCENE_KIOSK_MUTANT: fw_kiosk's must-fails, "on-strip", "no-frame", "gate-off-drawn" and "no-redraw".
struct KioskMutant {
    char text[16]{};
    bool is(std::string_view arm) const noexcept { return arm == text; }
};

KioskMutant read_kiosk_mutant() noexcept {
    KioskMutant mutant;
    std::size_t len = 0;
    if (getenv_s(&len, mutant.text, sizeof mutant.text, "ECHO_SCENE_KIOSK_MUTANT") != 0) mutant.text[0] = '\0';
    return mutant;
}

bool kiosk_gate_answer(const KioskMutant& mutant) {
    const KioskModelGate gate = g_kiosk_model_gate.load(std::memory_order_acquire);
    return (gate != nullptr && gate()) || mutant.is("gate-off-drawn");
}

u64 symbol_field(const model::ComponentInstance& row, const model::FieldRef& field) {
    const model::FieldValue* value = model::FieldAccess::read(row, field);
    const auto*              symbol = value != nullptr ? std::get_if<Symbol64>(&value->v) : nullptr;
    const u64                key = symbol != nullptr ? static_cast<u64>(*symbol) : 0;
    return key == ~u64{0} ? 0 : key;
}

bool carries_model_row(const model::Actor& actor, const PlacementFields& fields) {
    return std::any_of(actor.components.begin(), actor.components.end(), [&](const model::ComponentInstance& c) {
        return c.system == fields.sim_system || c.system == fields.model_system || c.system == fields.im_system;
    });
}

// The CModelCR an Override row targets: the one it names, else the actor's first.
u64 receiver_model(const model::Actor& actor, u64 named, const PlacementFields& fields) {
    for (const model::ComponentInstance& c : actor.components)
        if (c.system == fields.model_system && (named == 0 || static_cast<u64>(c.instance_name) == named))
            if (const u64 asset = symbol_field(c, fields.modelasset); asset != 0) return asset;
    return 0;
}

// Per actor, the screen model drawn at its kiosk spot (0: none). A page is a model-less Override row on a receiver
// that carries no model row; its model is the first receiver in document order whose Override row replaces the
// same texture on a CModelCR. One pass over the document's components.
std::vector<u64> kiosk_models(const model::Document& doc, const PlacementFields& fields) {
    std::vector<u64> model_of_actor;
    if (!fields.canvas_ok || !fields.model_ok) return model_of_actor;
    std::unordered_map<u64, u64>     surface_of_texture;
    std::vector<std::pair<u32, u64>> pages;   // (actor index, replaced texture)
    for (u32 i = 0; i < doc.actors.size(); ++i) {
        const model::Actor& actor = doc.actors[i];
        if (!codecs::canvas_receiver(actor)) continue;
        const bool bare = !carries_model_row(actor, fields);
        for (const model::ComponentInstance& c : actor.components) {
            if (c.system != fields.canvas_system) continue;
            const u64 texture = symbol_field(c, fields.canvas_texture);
            if (texture == 0) continue;
            const u64 named = symbol_field(c, fields.canvas_model);
            if (bare) {
                if (named == 0) pages.emplace_back(i, texture);
            } else if (!surface_of_texture.contains(texture)) {
                if (const u64 surface = receiver_model(actor, named, fields); surface != 0) surface_of_texture.emplace(texture, surface);
            }
        }
    }
    for (const auto& [actor, texture] : pages) {
        const auto surface = surface_of_texture.find(texture);
        if (surface == surface_of_texture.end()) continue;
        if (model_of_actor.empty()) model_of_actor.assign(doc.actors.size(), 0);
        if (model_of_actor[actor] == 0) model_of_actor[actor] = surface->second;
    }
    return model_of_actor;
}

}  // namespace

void set_kiosk_model_gate(KioskModelGate gate) noexcept { g_kiosk_model_gate.store(gate, std::memory_order_release); }

bool kiosk_model_gate_changed(const SceneData& scene) {
    const KioskMutant mutant = read_kiosk_mutant();
    return !mutant.is("no-redraw") && kiosk_gate_answer(mutant) != scene.kiosk_model_gate_on;
}

bool kiosk_on_strip_mutant() noexcept { return read_kiosk_mutant().is("on-strip"); }

std::vector<ScriptPlacedButton> script_placed_buttons(const model::Document& doc) {
    SceneData scene;
    index_actors(doc, scene);
    return script_placed(doc, codecs::RestModels(doc), placement_fields(), scene.actor_parent);
}

SceneData build_scene(const model::Document& doc, u64 revision) {
    const auto started = std::chrono::steady_clock::now();

    SceneData scene;
    scene.revision = revision;
    scene.actors = static_cast<u32>(doc.actors.size());
    scene.instances.resize(doc.actors.size());
    scene.placement_actor.resize(doc.actors.size());
    scene.placement_component.assign(doc.actors.size(), SceneData::kNoComponent);
    for (u32 i = 0; i < scene.placement_actor.size(); ++i) scene.placement_actor[i] = i;
    scene.placement_light_mask.assign(doc.actors.size(), SceneData::kAllLightMask);
    index_actors(doc, scene);

    // The per-instance field map, through `FieldAccess` (14 §12). The renderer never links the
    // spec registry and cannot name a field ordinal: a `FieldRef` has no public constructor, so
    // "no registry ordinals here" is unrepresentable rather than merely forbidden.
    const PlacementFields& fields = placement_fields();
    // ECHO_SCENE_NO_CANVAS_RECEIVERS: canvas_bind_tests' oracle for main's frame, the same document classified
    // as main did, with no canvas receiver. Stripping the CTextureOverrideCR rows instead would also change
    // every receiver actor's component set, and with it its marker's class and colour.
    std::size_t no_receivers_env = 0;
    const bool  classify_receivers = getenv_s(&no_receivers_env, nullptr, 0, "ECHO_SCENE_NO_CANVAS_RECEIVERS") != 0 || no_receivers_env == 0;
    // ECHO_SCENE_SCREEN_SURFACE_HIDDEN=1: canvas_bind_screen_surface_hidden's must-fail.
    std::size_t hide_surfaces_env = 0;
    const bool  show_screen_surfaces = getenv_s(&hide_surfaces_env, nullptr, 0, "ECHO_SCENE_SCREEN_SURFACE_HIDDEN") != 0 || hide_surfaces_env == 0;
    const KioskMutant kiosk_mutant = read_kiosk_mutant();
    scene.kiosk_model_gate_on = kiosk_gate_answer(kiosk_mutant);
    const std::vector<u64> kiosk_model_of = scene.kiosk_model_gate_on ? kiosk_models(doc, fields) : std::vector<u64>{};

    ClassIndex              class_of_key;
    std::vector<CsNameHash> systems;
    scene.bounds.lo = Vec3{+1e30f, +1e30f, +1e30f};
    scene.bounds.hi = Vec3{-1e30f, -1e30f, -1e30f};

    const std::unordered_map<u64, std::array<f32, 4>> tube_colours = bakes::tube_rest_colours(doc);
    const codecs::RestModels rest_models(doc);
    if (classify_receivers) scene.script_placed_buttons = script_placed(doc, rest_models, fields, scene.actor_parent);
    std::size_t next_script_placed = 0;
    // A moving model that draws an imported mesh (a door made movable) is the user's own object and shows at rest.
    std::unordered_set<u64> imported_meshes;
    for (const model::Resource& r : doc.resources)
        if (r.kind == model::ResourceKind::Mesh) imported_meshes.insert(static_cast<u64>(r.name));
    for (std::size_t i = 0; i < doc.actors.size(); ++i) {
        const model::Actor& actor = doc.actors[i];
        const Affine&       world = scene.actor_world[i];
        const Vec3          at = affine_translation(world);

        systems.clear();
        for (const model::ComponentInstance& component : actor.components) {
            if (systems.empty() || systems.back() != component.system) systems.push_back(component.system);
        }
        std::sort(systems.begin(), systems.end(), [](CsNameHash a, CsNameHash b) {
            return static_cast<u64>(a) < static_cast<u64>(b);
        });
        systems.erase(std::unique(systems.begin(), systems.end()), systems.end());

        u64 component_key = 0xCBF29CE484222325ull;
        for (CsNameHash system : systems) component_key = mix(component_key, static_cast<u64>(system));

        // ★ WHAT AN ACTOR IS BUILT FROM BEATS WHAT COMPONENTS IT CARRIES. Where the actor holds a
        //   placement row, its class is the MESH ASSET that row references; only actors with no
        //   placement fall back to the component-system set. Colouring a capture by asset makes a
        //   level's structure legible -- the two goal assemblies of an arena are visibly the same
        //   meshes mirrored -- which component-class colour never showed.
        bool first_placement = true;
        for (const model::ComponentInstance& component : actor.components) {
            if (fields.ok && component.system == fields.sim_system) {
                ++scene.placement_rows;
            } else {
                continue;
            }

            const model::FieldValue* asset_value =
                model::FieldAccess::read(component, fields.asset);
            const auto* asset = asset_value != nullptr ? std::get_if<Symbol64>(&asset_value->v) : nullptr;

            Trs trs = actor.transform;
            resolve_placement_pose(actor, component, fields, fields.transformname, trs, scene);

            const u64 key = asset != nullptr ? static_cast<u64>(*asset) : component_key;
            const ClassKind kind = asset != nullptr ? ClassKind::MeshAsset : ClassKind::ComponentSet;
            const u32 klass_index = class_index(scene, class_of_key, key, kind, systems);

            if (first_placement) {
                first_placement = false;
                emit_instance(scene.instances[i], world, scene.classes[klass_index], klass_index,
                              actor.visible);
                scene.placement_component[i] = static_cast<u32>(&component - actor.components.data());
                if (fields.colour_ok) read_instance_colour(component, fields.colour, scene.instances[i]);
                scene.placement_light_mask[i] = read_light_mask(component, fields.light_mask_ok, fields.light_mask);
            } else {
                // A second placement on one actor is appended AFTER the actor-indexed prefix, so
                // instances[i] stays doc.actors[i] and selection is untouched.
                GpuInstance extra{};
                emit_instance(extra, world, scene.classes[klass_index], klass_index, actor.visible);
                if (fields.colour_ok) read_instance_colour(component, fields.colour, extra);
                scene.instances.push_back(extra);
                scene.placement_actor.push_back(static_cast<u32>(i));
                scene.placement_component.push_back(static_cast<u32>(&component - actor.components.data()));
                scene.placement_light_mask.push_back(read_light_mask(component, fields.light_mask_ok, fields.light_mask));
            }
            if (!same_pose(trs, actor.transform)) ++scene.placements_off_actor;
            grow(scene.bounds, at, kActorMarkerMetres);
        }

        // ★★ THE PER-ACTOR / DYNAMIC MESHES, ON THE SAME POSE PATH AS THE STATIC ONES.
        //    A `CModelCR` row names a CGMeshListResource in `init.modelasset` and is posed by the
        //    actor it hangs off -- the importer already made that join, on `actornodeid`, and
        //    `tests/preview_main.cpp` MEASURES that `actorid` is the 0xFFFF sentinel on every stock
        //    row of both types rather than taking it on trust. `init.transformname` is the same
        //    authoring hook the static row has and is resolved the same way, so a row that names a
        //    transform which is not there is counted as dangling instead of silently posed.
        const bool posed = actor_is_posed(actor, fields);
        // [INFERRED] A model that a canvas override or shared canvas re-textures is a screen surface; the
        // preview shows it at rest so its screen can be seen and edited (SCREENS-KIOSK: the 34dfbe67 receivers).
        while (next_script_placed < scene.script_placed_buttons.size() && scene.script_placed_buttons[next_script_placed].actor < i) ++next_script_placed;
        const bool script_placed_button = next_script_placed < scene.script_placed_buttons.size() && scene.script_placed_buttons[next_script_placed].actor == i;
        // D1: a script-placed button is shown as well, where the file leaves it. The must-fail's switch hides both.
        const bool screen_surface = classify_receivers && show_screen_surfaces && (codecs::canvas_receiver(actor) || script_placed_button);
        for (const model::ComponentInstance& component : actor.components) {
            if (!fields.model_ok || component.system != fields.model_system) continue;
            ++scene.model_rows;

            const model::FieldValue* asset_value =
                model::FieldAccess::read(component, fields.modelasset);
            const auto* asset =
                asset_value != nullptr ? std::get_if<Symbol64>(&asset_value->v) : nullptr;
            // A row whose asset is unset names no mesh; it stays a marker rather than becoming a
            // class keyed on a sentinel that every such row would share.
            if (asset == nullptr || static_cast<u64>(*asset) == 0xFFFFFFFFFFFFFFFFull) continue;

            Trs trs = actor.transform;
            resolve_placement_pose(actor, component, fields, fields.model_transformname, trs, scene);

            const u32 klass_index = class_index(scene, class_of_key, static_cast<u64>(*asset),
                                                ClassKind::DynamicMeshAsset, systems);
            const u32 rest_flags = (posed ? 0u : kInstanceUnposed)
                                   | (screen_surface || rest_models.visible(actor, component) ? 0u : kInstanceHiddenAtRest);
            if (first_placement) {
                first_placement = false;
                emit_instance(scene.instances[i], world, scene.classes[klass_index], klass_index,
                              actor.visible);
                scene.placement_component[i] = static_cast<u32>(&component - actor.components.data());
                scene.instances[i].flags |= rest_flags;
            } else {
                GpuInstance extra{};
                emit_instance(extra, world, scene.classes[klass_index], klass_index, actor.visible);
                extra.flags |= rest_flags;
                scene.instances.push_back(extra);
                scene.placement_actor.push_back(static_cast<u32>(i));
                scene.placement_component.push_back(static_cast<u32>(&component - actor.components.data()));
                scene.placement_light_mask.push_back(SceneData::kAllLightMask);
            }
            if (!same_pose(trs, actor.transform)) ++scene.placements_off_actor;
            grow(scene.bounds, at, kActorMarkerMetres);
        }

        const model::ComponentInstance* goal_script = fields.im_ok ? goal_script_row(actor, fields) : nullptr;
        const bool goal_actor = goal_script != nullptr;
        const bool unscripted_actor = fields.im_ok && !runs_any_script(actor, fields);
        const bool receiver_actor = classify_receivers && fields.im_ok && !goal_actor && codecs::canvas_receiver(actor);
        // Main drew a scripted receiver's actor as its marker, so its receiver placements go after the prefix.
        const bool keeps_marker = receiver_actor && !unscripted_actor;
        for (const model::ComponentInstance& component : actor.components) {
            if (!fields.im_ok || component.system != fields.im_system) continue;
            ++scene.instance_model_rows;
            if (!instance_model_tier_drawn(component)) continue;
            const model::FieldValue* asset_value = model::FieldAccess::read(component, fields.im_asset);
            const auto* asset = asset_value != nullptr ? std::get_if<Symbol64>(&asset_value->v) : nullptr;
            if (asset == nullptr || static_cast<u64>(*asset) == 0xFFFFFFFFFFFFFFFFull) continue;
            const bool imported = imported_meshes.contains(static_cast<u64>(*asset));
            if (!(goal_actor || unscripted_actor || receiver_actor || imported)) continue;
            const bool shown = !goal_actor && (imported || shown_at_rest(actor, static_cast<u64>(*asset)));
            const bool receiver = receiver_actor && !(unscripted_actor && shown);
            ++(goal_actor     ? scene.instance_model_rows_placed
               : receiver       ? scene.instance_model_rows_canvas
               : shown          ? scene.instance_model_rows_shown
                                : scene.instance_model_rows_unscripted);

            Trs trs = actor.transform;
            resolve_placement_pose(actor, component, fields, fields.im_transformname, trs, scene);
            const u32 klass_index =
                class_index(scene, class_of_key, static_cast<u64>(*asset), ClassKind::MeshAsset, systems);
            GpuInstance extra{};
            const bool own_slot = first_placement && !keeps_marker;
            GpuInstance& inst = own_slot ? scene.instances[i] : extra;
            emit_instance(inst, world, scene.classes[klass_index], klass_index, actor.visible);
            // A receiver keeps the switch main draws it under, so Game UI off is main's frame.
            inst.flags |= receiver              ? kCanvasReceiverRow | (unscripted_actor ? kUnscriptedInstanceModelRow : kInstanceModelRow)
                          : goal_actor || shown ? kInstanceModelRow
                                                : kUnscriptedInstanceModelRow;
            read_instance_colour(component, fields.im_colour, inst);
            if (const auto tube = tube_colours.find(static_cast<u64>(actor.nodeid)); tube != tube_colours.end())
                std::memcpy(inst.colour, tube->second.data(), sizeof inst.colour);
            if (goal_actor) {
                bool team_overridden = false;
                const std::array<f32, 4> rest = goal_rest_colour(*goal_script, fields, team_overridden);
                std::memcpy(inst.colour, rest.data(), sizeof inst.colour);
                if (team_overridden) ++scene.instance_model_team_overrides;
            }
            const u16 light_mask = read_light_mask(component, fields.im_light_mask_ok, fields.im_light_mask);
            if (own_slot) {
                scene.placement_light_mask[i] = light_mask;
                scene.placement_component[i] = static_cast<u32>(&component - actor.components.data());
            } else {
                scene.instances.push_back(extra);
                scene.placement_actor.push_back(static_cast<u32>(i));
                scene.placement_component.push_back(static_cast<u32>(&component - actor.components.data()));
                scene.placement_light_mask.push_back(light_mask);
            }
            first_placement = first_placement && !own_slot;
            if (!same_pose(trs, actor.transform)) ++scene.placements_off_actor;
            grow(scene.bounds, at, kActorMarkerMetres);
        }

        // render.kiosk_model: a page actor carries no model row, so its screen model takes the actor's own slot and
        // replaces its marker, posed by the actor's frame as the strip it stands in for is.
        if (first_placement && !kiosk_model_of.empty() && kiosk_model_of[i] != 0) {
            first_placement = false;
            const u32 klass_index = class_index(scene, class_of_key, kiosk_model_of[i], ClassKind::DynamicMeshAsset, systems);
            Affine    frame = world;
            if (kiosk_mutant.is("no-frame")) frame.m[3] = frame.m[7] = frame.m[11] = 0.f;
            emit_instance(scene.instances[i], frame, scene.classes[klass_index], klass_index, actor.visible);
            scene.kiosk_model_placements.push_back(static_cast<u32>(i));
            grow(scene.bounds, at, kActorMarkerMetres);
        }

        if (first_placement) {
            // No placement row: the actor is still drawn, keyed by the components it carries.
            const u32 klass_index =
                class_index(scene, class_of_key, component_key, ClassKind::ComponentSet, systems);
            emit_instance(scene.instances[i], world, scene.classes[klass_index], klass_index,
                          actor.visible);
            grow(scene.bounds, at, kActorMarkerMetres);
        }
        if (actor.visible) ++scene.visible;
    }
    for (const SceneClass& klass : scene.classes) {
        if (klass.kind == ClassKind::MeshAsset) ++scene.distinct_assets;
        if (klass.kind == ClassKind::DynamicMeshAsset) ++scene.distinct_dynamic_assets;
    }

    if (doc.actors.empty()) {
        scene.bounds.lo = Vec3{-1.f, -1.f, -1.f};
        scene.bounds.hi = Vec3{1.f, 1.f, 1.f};
    }
    scene.focus = focus_bounds(scene, scene.bounds);
    scene.actor_instances = static_cast<u32>(doc.actors.size());

    // Sort the census by population so the legend leads with what the level is mostly made of, then
    // repoint every instance at its class's new index.
    std::vector<u32> order(scene.classes.size());
    for (u32 i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](u32 a, u32 b) {
        if (scene.classes[a].count != scene.classes[b].count) {
            return scene.classes[a].count > scene.classes[b].count;
        }
        return scene.classes[a].key < scene.classes[b].key;
    });
    std::vector<u32> remap(scene.classes.size());
    std::vector<SceneClass> sorted;
    sorted.reserve(scene.classes.size());
    for (u32 slot = 0; slot < order.size(); ++slot) {
        remap[order[slot]] = slot;
        sorted.push_back(std::move(scene.classes[order[slot]]));
    }
    scene.classes = std::move(sorted);
    for (u32 p = 0; p < scene.instances.size(); ++p) {
        scene.instances[p].klass = remap[scene.instances[p].klass];
        scene.instances[p].pad = p;
    }

    scene.build_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    return scene;
}

void select_instance(SceneData& scene, std::size_t actor_index) noexcept {
    for (GpuInstance& inst : scene.instances) inst.flags &= ~static_cast<u32>(kInstanceSelected);
    if (actor_index < scene.instances.size()) scene.instances[actor_index].flags |= kInstanceSelected;
}

namespace {

// `05` §6.1: the pose set is generated per map from the level's own content, never chosen by the
// party under test. These five are functions of the bounds alone — an extreme vista, the two
// cardinal elevations, and the enclosed-interior pose at the centre.
constexpr std::string_view kPoseNames[] = {"overview", "top", "front", "side", "centre"};

}  // namespace

std::size_t preview_pose_count() noexcept { return std::size(kPoseNames); }

std::string_view preview_pose_name(std::size_t index) noexcept {
    return index < std::size(kPoseNames) ? kPoseNames[index] : std::string_view{};
}

FlyCamera preview_pose(const Aabb& bounds, std::size_t index, f32 aspect) noexcept {
    FlyCamera cam;
    cam.frame(bounds, aspect);
    const Vec3 centre = vec3_scale(vec3_add(bounds.lo, bounds.hi), 0.5f);
    const f32  reach = vec3_length(vec3_sub(cam.eye, centre));
    switch (index) {
        case 1:   // top: straight down the world up axis
            cam.eye = Vec3{centre.x, centre.y + reach, centre.z};
            break;
        case 2:   // front: on -Z, looking towards +Z
            cam.eye = Vec3{centre.x, centre.y, centre.z - reach};
            break;
        case 3:   // side: on -X, looking towards +X
            cam.eye = Vec3{centre.x - reach, centre.y, centre.z};
            break;
        case 4:   // centre: inside the level, looking along +Z
            cam.eye = centre;
            cam.yaw = 0.f;
            cam.pitch = 0.f;
            return cam;
        default:
            return cam;
    }
    cam.look_at(centre);
    return cam;
}

}  // namespace echo::render
