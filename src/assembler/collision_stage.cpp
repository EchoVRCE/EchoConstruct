// The collision stage: a level's CPhysicsResource (solver bodies) and its CBVHResource (the Embree
// static raycast). Both, or neither.
//
// ★★★ THE PAIRING IS DIRECTIONAL, AND IT IS MEASURED. Over all 32 shipped levels
//    :
//       levels with solver bodies and NO real raycast structure ....  0 of 32
//       levels with a real raycast structure and no solver bodies ..  2 of 32
//     So "ship both" is the wrong rule and this stage does not enforce it. The rule is that
//     BODIES IMPLY A BVH: a level may carry a raycast structure with no solver bodies (a parent
//     level whose sections hold the geometry does exactly that), but never the reverse. Shipping
//     bodies without the BVH is the half-collidable level that no count anywhere reports.
//
// ★★ WHAT THIS STAGE WILL NOT DO. It will not synthesise an SPhGeoFull from render geometry. That
//    structure carries pre-baked narrow-phase data the level loader does NOT rebuild -- kDOP
//    bounds, edge features, the cluster table, adjacency, independent sets, the @176 mid-phase
//    tree -- and an "empty but well-formed" body is a body the solver treats as asleep
//    (`CPhBody::StaticMultibody*` binary-searches a node array; count 0 returns 0xFFFF at once).
//    A level that shipped one would look complete, export clean, and let players fall through the
//    world. So a CollisionIntent this stage cannot bake is a REFUSAL that names the missing
//    generator, never a plausible empty body -- the same rule the lighting lane follows for
//    LightingIntent, and for the same reason.

#include <echo/assembler/collision_stage.hpp>

#include <echo/assembler/package.hpp>
#include <echo/bakes/static_body.hpp>
#include <echo/codecs/bvh_resource.hpp>
#include <echo/codecs/collision_cut.hpp>
#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/collision_slabs.hpp>
#include <echo/codecs/coplanar_merge.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/matbvh_resource.hpp>
#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/physics_resource.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/minted_name.hpp>
#include <echo/document-model/physics.hpp>
#include <echo/foundation/parallel_ranges.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/work_counters.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <limits>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

namespace echo {

// C1 (OWNERFIX6 3.2): per collision resource, its model and stock decode, before any cut. The key is (stack serial,
// resource, generation), and equal keys mean equal bytes, undo and redo included. Two per type keep an undo/redo pair.
struct CollisionStockKey {
    u64                 stack{};
    model::ResourceKind kind{};
    u64                 name{};
    u64                 generation{};
};

template <class Model, class Stock>
struct CollisionStockDecodes {
    std::shared_ptr<const Result<Model>> model;
    std::shared_ptr<const Result<Stock>> stock;   // null when the model did not decode, or when decoded uncached
    std::shared_ptr<Result<Model>>       own;     // the same model when decoded uncached: the caller may cut it in place
};

template <class Model, class Stock>
struct CollisionStockSlots {
    std::array<std::pair<CollisionStockKey, CollisionStockDecodes<Model, Stock>>, 2> recent{};   // [0] newest
};

struct CollisionStockCache {
    std::mutex                                                          lock;
    u64                                                                 stack = 0;
    CollisionStockSlots<codecs::BvhModel, codecs::BvhResource>           bvh;
    CollisionStockSlots<std::vector<u8>, codecs::MaterialTypesResource>  materials;
    CollisionStockSlots<codecs::PhysicsModel, codecs::PhysicsResource>   physics;
};

// C2: bake_static_body results keyed by their whole input bytes and compared by bytes on a hit (the hash only picks
// the bucket). The least recently used go first once the memo holds more than kMaxBytes.
struct CollisionBakeMemo {
    struct Entry {
        u64                                              hash{};
        std::shared_ptr<const std::vector<u8>>           key;
        std::shared_ptr<const Result<bakes::StaticBody>> body;
        std::size_t                                      bytes{};
    };
    static constexpr std::size_t                             kMaxBytes = std::size_t{64} << 20;
    std::mutex                                               lock;
    std::list<Entry>                                         recent;   // newest first
    std::unordered_multimap<u64, std::list<Entry>::iterator> by_hash;
    std::size_t                                              bytes = 0;
};

namespace {

constexpr std::string_view kPhysicsType = "CPhysicsResourceWin10";
constexpr std::string_view kBvhType = "CBVHResourceWin10";

Diagnostic diag(Severity sev, std::string code, std::string message, std::string subject) {
    Diagnostic d;
    d.severity = sev;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = std::move(subject);
    return d;
}

// ★ THE EMPTY CPhData A LEVEL WITH NO COLLISION SHIPS, and every field of it is a measurement of
//   the 32 shipped levels rather than a reading of a struct comment:
//     BoneCount  0                        on 32/32
//     FromLevel  1                        on 32/32 -- and the WHOLE-CORPUS modal is 0, which no
//                                         level carries. Taking the corpus modal here would have
//                                         emitted a value no shipped level has.
//     zone       (300,300,300,3,0.5,0)    on 8/8 levels that declare ZERO bodies. The levels that
//                                         DO carry bodies use (inf,inf,inf,...) on 23 of 24, so
//                                         the zone is chosen by body count, not by a global modal.
//     bodies     0, then nine zero table counts -> 72 bytes total.
//   The result round-trips byte-exact against 540 stock 72-byte files.
std::vector<u8> author_empty_phdata() {
    std::vector<u8> out(72, 0);
    const u32 from_level = 1;
    std::memcpy(out.data() + 4, &from_level, 4);
    const float zone[6] = {300.0f, 300.0f, 300.0f, 3.0f, 0.5f, 0.0f};
    std::memcpy(out.data() + 8, zone, sizeof zone);
    // +32 is the body count and +36..+71 the nine trailing table counts: all zero already.
    return out;
}

// ── X5: collision that follows the props ─────────────────────────────────────────────────────────
// The Document holds the stock files and who owns each piece (codecs/collision_model.hpp). An
// owner that has not moved keeps its geometry bit-for-bit; a moved one is re-transformed rigidly
// from its import pose; a deleted one is dropped; a new actor drawing an owned asset gets a copy.

struct Affine {
    double m[3][4]{};

    Vec3 apply(Vec3 p) const {
        const double x = p.x, y = p.y, z = p.z;
        return {static_cast<f32>(m[0][0] * x + m[0][1] * y + m[0][2] * z + m[0][3]),
                static_cast<f32>(m[1][0] * x + m[1][1] * y + m[1][2] * z + m[1][3]),
                static_cast<f32>(m[2][0] * x + m[2][1] * y + m[2][2] * z + m[2][3])};
    }
};

Affine affine_of(const Trs& t) {
    const double x = t.rot.x, y = t.rot.y, z = t.rot.z, w = t.rot.w;
    const double r[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                            {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                            {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)}};
    const double s[3] = {t.scale.x, t.scale.y, t.scale.z};
    const double p[3] = {t.pos.x, t.pos.y, t.pos.z};
    Affine a;
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) a.m[i][j] = r[i][j] * s[j];
        a.m[i][3] = p[i];
    }
    return a;
}

std::optional<Affine> inverse(const Affine& a) {
    const auto& m = a.m;
    const double c00 = m[1][1] * m[2][2] - m[1][2] * m[2][1];
    const double c01 = m[1][2] * m[2][0] - m[1][0] * m[2][2];
    const double c02 = m[1][0] * m[2][1] - m[1][1] * m[2][0];
    const double det = m[0][0] * c00 + m[0][1] * c01 + m[0][2] * c02;
    if (std::fabs(det) < 1e-12) return std::nullopt;
    const double k = 1.0 / det;
    Affine out;
    auto& o = out.m;
    o[0][0] = c00 * k;
    o[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) * k;
    o[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) * k;
    o[1][0] = c01 * k;
    o[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) * k;
    o[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) * k;
    o[2][0] = c02 * k;
    o[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) * k;
    o[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) * k;
    for (int i = 0; i < 3; ++i) o[i][3] = -(o[i][0] * m[0][3] + o[i][1] * m[1][3] + o[i][2] * m[2][3]);
    return out;
}

Affine compose(const Affine& a, const Affine& b) {
    Affine out;
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 4; ++j) {
            out.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j];
        }
        out.m[i][3] += a.m[i][3];
    }
    return out;
}

bool flattened(const Trs& t) { return t.scale.x == 0.0f || t.scale.y == 0.0f || t.scale.z == 0.0f; }

// World-from-import-pose: where a soup baked at `from` lands when its prop stands at `to`. An axis `from` scales to
// zero left the soup flat across it with nothing to scale back up, so along that axis the soup keeps its shipped
// extent (ASM.COLLISION.POSE).
std::optional<Affine> delta(Trs from, Trs to) {
    if (!perf::mutant("pose-refuse")) {
        float* const from_axes[3] = {&from.scale.x, &from.scale.y, &from.scale.z};
        float* const to_axes[3] = {&to.scale.x, &to.scale.y, &to.scale.z};
        for (int k = 0; k < 3; ++k) {
            if (*from_axes[k] != 0.0f) continue;
            *from_axes[k] = 1.0f;
            *to_axes[k] = *to_axes[k] < 0.0f ? -1.0f : 1.0f;
        }
    }
    const std::optional<Affine> undo = inverse(affine_of(from));
    if (!undo) return std::nullopt;
    return compose(affine_of(to), *undo);
}

bool same_pose(const Trs& a, const Trs& b) { return std::memcmp(&a, &b, sizeof(Trs)) == 0; }

const model::Resource* opaque_named(const model::Document& doc, std::string_view type_name) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(type_name)));
    for (const model::Resource& res : doc.resources) {
        if (res.kind == model::ResourceKind::Opaque && res.name == name) return &res;
    }
    return nullptr;
}

enum class OwnerState { Unmoved, Moved, Deleted };

struct Copy {
    u32                                source_owner;
    Affine                             placement;
    const codecs::CollisionPresetSpec* restyle{};   // the copy's own preset, when it changes what the source shipped
};

// Whether `spec` changes a body that carries `shipped`.
bool restyles(const codecs::CollisionPresetSpec* spec, const codecs::BodyFilter& shipped) {
    return spec != nullptr && (!spec->solver || spec->filter != shipped);
}

// M3c: an actor drawing a Document mesh, with its triangles placed in the world.
struct GeneratedSoup {
    u64                                nodeid{};
    const codecs::CollisionPresetSpec* spec{};
    u64                                surface{};
    std::vector<Vec3>                  positions;
    std::vector<std::array<u32, 3>>    triangles;   // those with area; winding kept under a mirroring scale
    bool                               smoothing{}; // an edited slab or placed shape: owns no collision, draws nothing
};

struct CollisionEdits {
    std::vector<OwnerState>   state;       // per owner
    std::vector<Affine>       moved;       // per owner; meaningful when Moved
    std::vector<Copy>         copies;      // new actors drawing an owned asset, canonical order
    std::vector<GeneratedSoup> generated;    // canonical order; only presets that emit something
    // Per owner: the preset chosen on it when that changes what it shipped, else null.
    std::vector<const codecs::CollisionPresetSpec*> restyle;
    bool                      world_removed{};
    // Custom specs, one per distinct filter, so that a spec's address names its filter here as it does
    // for the fixed presets. Boxed: the addresses must survive this struct being moved.
    std::vector<std::unique_ptr<codecs::CollisionPresetSpec>> custom;

    const codecs::CollisionPresetSpec* intern(const codecs::CollisionPresetSpec& spec) {
        if (spec.preset != codecs::CollisionPreset::Custom) return codecs::collision_preset_spec(static_cast<u32>(spec.preset));
        if (const codecs::CollisionPresetSpec* fixed = codecs::preset_with_filter(spec.filter)) return fixed;
        for (const auto& held : custom) {
            if (*held == spec) return held.get();
        }
        return custom.emplace_back(std::make_unique<codecs::CollisionPresetSpec>(spec)).get();
    }

    OwnerState state_of(u32 owner) const {
        if (owner == codecs::kWorldOwned) return world_removed ? OwnerState::Deleted : OwnerState::Unmoved;
        return state[owner];
    }
    bool any() const {
        return world_removed || !copies.empty() || !generated.empty()
            || std::any_of(state.begin(), state.end(), [](OwnerState s) { return s != OwnerState::Unmoved; })
            || std::any_of(restyle.begin(), restyle.end(), [](const auto* spec) { return spec != nullptr; });
    }
    bool displaced(u32 owner) const { return state_of(owner) != OwnerState::Unmoved; }
    const codecs::CollisionPresetSpec* restyle_of(u32 owner) const {
        return owner == codecs::kWorldOwned ? nullptr : restyle[owner];
    }
    bool leaves_raycast(u32 owner) const {
        const codecs::CollisionPresetSpec* spec = restyle_of(owner);
        return spec != nullptr && !spec->raycast;
    }
};

// How a message names an actor: as the Hierarchy shows it, renames included, so the user can find it there, with
// the stored name in brackets when a rename differs from it.
std::string actor_reference(const AssembleCtx& ctx, const model::Actor& actor) {
    const std::string stored = actor.name.empty() ? std::string() : persistence::shown_actor_name(actor.name);
    if (const ActorLabeler& label = actor_labeler(ctx)) {
        if (std::string shown = label(actor); !shown.empty()) {
            if (stored.empty() || stored == shown || perf::mutant("of6-names-bracket-dropped")) return "'" + shown + "'";
            return "'" + shown + "' (" + stored + ")";
        }
    }
    if (!stored.empty()) return "'" + stored + "'";
    return "actor " + std::to_string(static_cast<u64>(actor.nodeid));
}

void report_no_collision(AssembleCtx& ctx, const model::Actor& actor, std::string_view edit) {
    const std::string id = std::to_string(static_cast<u64>(actor.nodeid));
    ctx.report(diag(Severity::Warning, "ASM.COLLISION.NONE",
                    actor_reference(ctx, actor) + " was " + std::string(edit) + ", but this object has no collision in the game: "
                        "players and discs pass through it. Use a prop that has collision if it must be solid.",
                    id));
}

double determinant(const Affine& a) {
    const auto& m = a.m;
    return m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0])
         + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
}

bool has_area(const Vec3& a, const Vec3& b, const Vec3& c) {
    const double ux = b.x - a.x, uy = b.y - a.y, uz = b.z - a.z;
    const double vx = c.x - a.x, vy = c.y - a.y, vz = c.z - a.z;
    const double nx = uy * vz - uz * vy, ny = uz * vx - ux * vz, nz = ux * vy - uy * vx;
    return nx * nx + ny * ny + nz * nz > 1e-12;   // an area above half a square millimetre
}

// A Custom pick is words the user typed. One no shipped level body carries is exported as typed, with a
// warning, since nothing shows what the game does with it.
void warn_unshipped_custom(AssembleCtx& ctx, const model::Actor& actor, const codecs::CollisionPresetSpec& spec) {
    if (spec.preset != codecs::CollisionPreset::Custom) return;
    const bool flags_shipped = codecs::is_shipped_level_channel(spec.filter.flags);
    const bool exclusion_shipped = codecs::is_shipped_level_exclusion(spec.filter.exclusion);
    if (flags_shipped && exclusion_shipped) return;
    char words[96];
    std::snprintf(words, sizeof words, "flags 0x%08X, type 0x%08X, exclusion 0x%08X", spec.filter.flags,
                  spec.filter.type_mask, spec.filter.exclusion);
    const char* unshipped = flags_shipped ? "exclusion mask" : exclusion_shipped ? "flags word" : "flags word or exclusion mask";
    ctx.report(diag(Severity::Warning, "ASM.COLLISION.CUSTOM",
                    actor_reference(ctx, actor) + " has Custom collision (" + words + "). No shipped level body carries this "
                        + unshipped + ", so how the game treats it is untested. It is exported as typed.",
                    std::to_string(static_cast<u64>(actor.nodeid))));
}

// The collision of an actor drawing a model with these model-space triangles, or nothing when its
// preset emits none. `fallback` is the setting when the component carries none of its own.
// The soup is built from `place` applied to the model: the actor's transform for level collision, identity for
// a movable's own body, which the game places with the actor.
std::optional<GeneratedSoup> generated_soup(AssembleCtx& ctx, CollisionEdits& edits, const model::Actor& actor,
                                          const model::ComponentInstance& comp, const Affine& place,
                                          std::span<const Vec3> positions, std::span<const u32> indices,
                                          const codecs::ImportedCollision& fallback) {
    const std::optional<codecs::CollisionPresetSpec> picked = codecs::chosen_collision_spec(comp);
    const codecs::CollisionPresetSpec* spec =
        edits.intern(picked ? *picked : *codecs::collision_preset_spec(static_cast<u32>(fallback.preset)));
    if (!spec->solver && !spec->raycast) return std::nullopt;
    warn_unshipped_custom(ctx, actor, *spec);
    const std::string id = std::to_string(static_cast<u64>(actor.nodeid));
    GeneratedSoup soup;
    soup.nodeid = static_cast<u64>(actor.nodeid);
    soup.spec = spec;
    soup.surface = codecs::chosen_collision_surface(comp).value_or(fallback.surface);
    soup.positions.reserve(positions.size());
    for (const Vec3& p : positions) soup.positions.push_back(place.apply(p));
    Result<std::vector<std::array<u32, 3>>> triangles =
        collision_triangles(soup.positions, indices, determinant(place) < 0.0, actor_reference(ctx, actor), id);
    for (const Diagnostic& d : triangles.diagnostics()) ctx.report(d);
    if (!triangles.has_value()) return std::nullopt;
    soup.triangles = std::move(triangles.value());
    if (soup.triangles.empty()) {
        // A model whose every triangle was left out already has its ASM.COLLISION.MESH Warning.
        if (!triangles.diagnostics().empty()) return std::nullopt;
        ctx.report(diag(Severity::Warning, "ASM.COLLISION.NONE",
                        actor_reference(ctx, actor) + " has no collision in the game: at its scale no triangle of its model has "
                        "any area, so players and discs pass through it.", id));
        return std::nullopt;
    }
    // Built from the placed positions, so a scaled or mirrored instance gets the hull of what it draws.
    const codecs::CollisionShape shape = codecs::chosen_collision_shape(comp);
    if (shape != codecs::CollisionShape::Exact) {
        static constexpr const char* kShapeWords[] = {"", "convex hull", "simplified shape", "box", "sphere", "capsule"};
        codecs::CollisionMesh coarser = codecs::shaped_collision(shape, soup.positions, soup.triangles);
        if (coarser.triangles.empty()) {
            ctx.report(diag(Severity::Info, "ASM.COLLISION.SHAPE",
                            actor_reference(ctx, actor) + " keeps a collision of every face: its model is flat or too small "
                            "for a " + kShapeWords[static_cast<u32>(shape)] + ".",
                            id));
        } else {
            soup.positions = std::move(coarser.positions);
            soup.triangles = std::move(coarser.triangles);
        }
    }
    soup.triangles = codecs::merge_coplanar(soup.positions, soup.triangles).triangles;
    return soup;
}

CollisionOrderFaults g_order_faults;

// Derived model key -> root stock model, for the derived models that collide as their root.
std::unordered_map<u64, u64> collision_roots(const model::Document& doc) {
    if (!g_order_faults.root_before_carried) return codecs::keep_all_roots(doc);
    std::unordered_map<u64, u64> roots;
    for (const model::Resource& res : doc.resources) {
        const auto* edit = res.kind == model::ResourceKind::ModelEdit ? std::get_if<model::ModelEditBody>(&res.body) : nullptr;
        if (edit != nullptr) roots.emplace(static_cast<u64>(res.name), static_cast<u64>(edit->base));
    }
    return roots;
}

bool takes_body_from_model(const model::Actor& actor) {
    const std::optional<model::physics::Body> body = model::physics::body(actor);
    return body && body->uses_instance_model();
}

std::optional<CollisionEdits> collect_edits(AssembleCtx& ctx, const codecs::BvhModel& model) {
    const model::Document& doc = ctx.doc();
    CollisionEdits edits;
    edits.world_removed = model.world_removed;
    edits.state.resize(model.owners.size(), OwnerState::Unmoved);
    edits.moved.resize(model.owners.size());
    edits.restyle.resize(model.owners.size(), nullptr);
    Result<codecs::CollisionIndex> index = codecs::CollisionIndex::build(doc);
    for (const Diagnostic& d : index.diagnostics()) ctx.report(d);
    if (!index.has_value()) return std::nullopt;
    // The preset an actor carries, when it changes the words its shipped triangles sit in.
    const auto restyle_of_actor = [&](const model::Actor& actor) -> const codecs::CollisionPresetSpec* {
        const codecs::ActorCollision collision = index.value().of(actor);
        if (collision.component == nullptr || collision.movable) return nullptr;   // emit_movable_bodies builds a movable's
        const std::optional<codecs::CollisionPresetSpec> picked = codecs::chosen_collision_spec(*collision.component);
        if (!picked) return nullptr;
        const codecs::CollisionPresetSpec* spec = edits.intern(*picked);
        const bool unchanged = spec->raycast
                            && std::none_of(collision.shipped.begin(), collision.shipped.end(),
                                            [&](const codecs::BodyFilter& f) { return restyles(spec, f); });
        if (unchanged) return nullptr;
        warn_unshipped_custom(ctx, actor, *spec);
        return spec;
    };
    std::unordered_map<u64, u32> first_owner_of_asset;
    for (u32 i = 0; i < model.owners.size(); ++i) {
        const codecs::CollisionOwner& owner = model.owners[i];
        first_owner_of_asset.emplace(owner.asset, i);
        const model::Actor* actor = model::find_actor_by_nodeid(doc, static_cast<ActorNameHash>(owner.nodeid));
        // A released prop's stock triangles go; the prop itself is placed below like a new actor.
        if (actor == nullptr || codecs::is_released(model, owner.nodeid)) {
            edits.state[i] = OwnerState::Deleted;
            continue;
        }
        edits.restyle[i] = restyle_of_actor(*actor);
        if (same_pose(actor->transform, owner.import_pose)) continue;
        const std::optional<Affine> d = delta(owner.import_pose, actor->transform);
        if (!d) {
            ctx.report(diag(Severity::Blocking, "ASM.COLLISION.POSE",
                            actor_reference(ctx, *actor) + " shipped with a rotation the editor cannot undo, so its collision "
                            "cannot follow it to where you moved it. Put it back where it was, or delete it, then export again.",
                            std::to_string(owner.nodeid)));
            return std::nullopt;
        }
        if (flattened(owner.import_pose)) {
            ctx.report(diag(Severity::Info, "ASM.COLLISION.POSE",
                            actor_reference(ctx, *actor) + " shipped at zero size along one axis, so its collision is flat; "
                            "that flat collision now moves with it.",
                            std::to_string(owner.nodeid)));
        }
        edits.state[i] = OwnerState::Moved;
        edits.moved[i] = *d;
    }
    for (const codecs::CollisionOwner& bare : model.bare_props) {
        const model::Actor* actor = model::find_actor_by_nodeid(doc, static_cast<ActorNameHash>(bare.nodeid));
        if (actor != nullptr && !same_pose(actor->transform, bare.import_pose)) report_no_collision(ctx, *actor, "moved");
    }

    const codecs::CrEmitter* sim = nullptr;
    for (const codecs::CrEmitter& e : codecs::cr_emitters()) {
        if (e.type_name == "CStaticInstanceModelCRWin10") sim = &e;
    }
    const std::optional<FieldId> asset_field =
        sim != nullptr ? codecs::record_field_id(sim->system, "asset") : std::nullopt;
    const codecs::CrEmitter* movable = nullptr;
    for (const codecs::CrEmitter& e : codecs::cr_emitters()) {
        if (e.type_name == "CInstanceModelCRWin10") movable = &e;
    }
    const std::optional<FieldId> movable_asset_field =
        movable != nullptr ? codecs::record_field_id(movable->system, "asset") : std::nullopt;
    if (!asset_field) {
        ctx.report(diag(Severity::Blocking, "ASM.COLLISION.LAYOUT",
                        "The editor cannot build this map's collision: its own table of the game's records lacks the "
                        "field that says which model a static object draws (CStaticInstanceModelCR 'asset'). This is "
                        "a fault in the editor, not in your level; please report it.",
                        "collision"));
        return std::nullopt;
    }
    std::unordered_map<u64, const model::MeshBody*> document_meshes;
    for (const model::Resource& res : doc.resources) {
        const auto* mesh = std::get_if<model::MeshBody>(&res.body);
        if (res.kind == model::ResourceKind::Mesh && mesh != nullptr) document_meshes.emplace(static_cast<u64>(res.name), mesh);
    }
    const std::unordered_map<u64, u64> root_of = collision_roots(doc);
    const auto mesh_soup = [&](const model::Actor& actor, const model::ComponentInstance& comp, const model::MeshBody& body,
                               const codecs::ImportedCollision& fallback) {
        const std::optional<codecs::JoinedMesh> joined = codecs::near_level_joined(body, [&](ResourceId id) -> const model::MeshBody* {
            const auto row = document_meshes.find(static_cast<u64>(id));
            return row != document_meshes.end() ? row->second : nullptr;
        });
        const std::span<const Vec3> positions = joined ? std::span<const Vec3>(joined->positions) : std::span<const Vec3>(body.positions);
        const std::span<const u32> indices = joined ? std::span<const u32>(joined->indices) : std::span<const u32>(body.indices);
        if (std::optional<GeneratedSoup> soup = generated_soup(ctx, edits, actor, comp, affine_of(actor.transform), positions, indices, fallback)) {
            edits.generated.push_back(std::move(*soup));
        }
    };
    const auto generate = [&](const model::Actor& actor, const model::ComponentInstance& comp,
                              const codecs::CarriedCollision& carried) {
        const codecs::ImportedCollision donor{codecs::CollisionPreset::BlockAll, carried.surface};
        if (std::optional<GeneratedSoup> soup = generated_soup(ctx, edits, actor, comp, affine_of(actor.transform), carried.positions,
                                                              carried.indices, donor)) {
            edits.generated.push_back(std::move(*soup));
        }
    };
    // §6.6: a level actor keeps the stock collision it ships, unless a split released it. Every other actor
    // resolves its asset (a) to a carried soup, so a copy of a split part carries only that part; (b) through a
    // keep-all derived model to its root, then to the first stock owner of that asset; (c) to a Document mesh.
    for (const model::Actor* actor : model::actors_in_canonical_order(doc)) {
        const auto nodeid = static_cast<u64>(actor->nodeid);
        const bool released = codecs::is_released(model, nodeid) && !g_order_faults.skip_released_level_actors;
        if (!released && std::binary_search(model.level_actors.begin(), model.level_actors.end(), nodeid)) continue;
        for (const model::ComponentInstance& comp : actor->components) {
            // An unbaked import ships as a movable that carries its static collision (ui::ship_unbaked_imports_as_movables);
            // no other movable has collision fields.
            if (movable_asset_field && comp.system == movable->system && !g_order_faults.skip_unbaked_twins) {
                // A movable whose physics row takes the model's body gets that body instead (emit_movable_bodies),
                // which moves with it; a static soup would stay at the export pose.
                if (takes_body_from_model(*actor)) continue;
                const std::optional<codecs::ImportedCollision> twin = codecs::imported_collision_of(comp);
                for (const auto& [field, value] : comp.fields) {
                    const Symbol64* drawn = std::get_if<Symbol64>(&value.v);
                    if (!twin || field != *movable_asset_field || drawn == nullptr) continue;
                    if (const auto mesh = document_meshes.find(static_cast<u64>(*drawn)); mesh != document_meshes.end()) {
                        mesh_soup(*actor, comp, *mesh->second, *twin);
                    }
                }
                continue;
            }
            if (comp.system != sim->system) continue;
            for (const auto& [field, value] : comp.fields) {
                if (field != *asset_field) continue;
                const Symbol64* drawn = std::get_if<Symbol64>(&value.v);
                if (drawn == nullptr) continue;
                const codecs::CarriedCollision* carried = codecs::carried_collision_of(model, static_cast<u64>(*drawn));
                if (carried != nullptr && !g_order_faults.root_before_carried) {
                    generate(*actor, comp, *carried);
                    continue;
                }
                const auto root = root_of.find(static_cast<u64>(*drawn));
                const u64 asset = root != root_of.end() ? root->second : static_cast<u64>(*drawn);
                if (const auto source = first_owner_of_asset.find(asset); source != first_owner_of_asset.end()) {
                    const std::optional<Affine> d = delta(model.owners[source->second].import_pose, actor->transform);
                    if (d) edits.copies.push_back({source->second, *d, restyle_of_actor(*actor)});
                    continue;
                }
                if (const auto mesh = document_meshes.find(asset); mesh != document_meshes.end()) {
                    mesh_soup(*actor, comp, *mesh->second, {});
                    continue;
                }
                if (carried != nullptr) {
                    generate(*actor, comp, *carried);
                    continue;
                }
                report_no_collision(ctx, *actor, "placed");
            }
        }
    }
    for (const codecs::SmoothingCollision& s : model.smoothing) {
        const std::vector<codecs::Triangle> triangles = codecs::smoothing_triangles(s);
        GeneratedSoup soup;
        soup.nodeid = s.key;
        soup.spec = edits.intern(codecs::custom_collision_spec(s.filter));
        soup.surface = s.surface;
        soup.smoothing = true;
        std::map<std::tuple<f32, f32, f32>, u32> welded;
        for (const codecs::Triangle& t : triangles) {
            if (!has_area(t[0], t[1], t[2])) continue;
            std::array<u32, 3> ix{};
            for (int k = 0; k < 3; ++k) {
                const auto [at, added] = welded.try_emplace({t[k].x, t[k].y, t[k].z}, static_cast<u32>(soup.positions.size()));
                if (added) soup.positions.push_back(t[k]);
                ix[k] = at->second;
            }
            soup.triangles.push_back(ix);
        }
        if (!soup.triangles.empty() && (soup.spec->solver || soup.spec->raycast)) edits.generated.push_back(std::move(soup));
    }
    return edits;
}

// A collision resource's stock decode: the editor's cached one, else decoded here on first use.
template <class T>
class StockDecode {
public:
    StockDecode(std::shared_ptr<const Result<T>> cached, std::function<Result<T>()> decode)
        : cached_(std::move(cached)), decode_(std::move(decode)) {}

    const Result<T>& get() {
        if (cached_ != nullptr) return *cached_;
        if (!own_) own_.emplace(decode_());
        return *own_;
    }
    // The value to keep: moved out of a decode made here (its last use), else copied from the cache.
    T take() {
        get();
        if (cached_ != nullptr) return cached_->value();
        return std::move(own_->value());
    }

private:
    std::shared_ptr<const Result<T>> cached_;
    std::function<Result<T>()>       decode_;
    std::optional<Result<T>>         own_;
};

std::size_t tree_depth(const codecs::BvhResource& bvh) {
    if (bvh.nodes.empty()) return 0;
    std::size_t deepest = 0;
    std::vector<std::pair<u32, std::size_t>> stack{{0u, 1}};
    while (!stack.empty()) {
        const auto [index, depth] = stack.back();
        stack.pop_back();
        deepest = std::max(deepest, depth);
        for (u32 ref : bvh.nodes[index].child) {
            if ((ref & codecs::kBvhLeafBit) == 0u && ref / 8 < bvh.nodes.size()) stack.push_back({ref / 8, depth + 1});
        }
    }
    return deepest;
}

// The deepest tree a shipped level carries; the engine's fixed traversal stack is proven to that.
constexpr std::size_t kMaxBvhDepth = 36;

codecs::BvhTriangle moved_triangle(const codecs::BvhTriangle& t, const Affine& m, u32 geom_id) {
    codecs::CollisionTriangle c{m.apply(t.v0), m.apply(t.v1()), m.apply(t.v2()), geom_id, t.prim_id};
    return codecs::to_bvh_triangle(c);
}

struct GeneratedGeom {
    u32 geom;
    u32 triangles;
    u64 surface;
};

struct DerivedBvh {
    codecs::BvhResource              resource;
    std::vector<std::pair<u32, u32>> copied_geoms;   // (source geom, new geom), in copy order
    std::vector<GeneratedGeom>        generated_geoms;
    // The standing props' triangles near the cuts, where the export leaves them: what can own collision there.
    std::vector<std::array<Vec3, 3>>  prop_render;
};

std::vector<std::array<Vec3, 3>> prop_render_near_cuts(const codecs::BvhModel& model, const codecs::CutIndex& cuts,
                                                       std::span<const codecs::BvhTriangle> live, const CollisionEdits& edits) {
    std::vector<std::array<Vec3, 3>> out;
    if (cuts.empty()) return out;
    const auto keep = [&](const std::array<Vec3, 3>& tri) {
        if (codecs::reaches_cuts(tri, cuts)) out.push_back(tri);
    };
    for (const codecs::BvhTriangle& t : live) {
        const u32 owner = t.geom_id < model.geom_owner.size() ? model.geom_owner[t.geom_id] : codecs::kWorldOwned;
        if (owner == codecs::kWorldOwned) continue;
        const OwnerState state = edits.state_of(owner);
        if (state == OwnerState::Unmoved) keep({t.v0, t.v1(), t.v2()});
        else if (state == OwnerState::Moved) {
            const codecs::BvhTriangle placed = moved_triangle(t, edits.moved[owner], t.geom_id);
            keep({placed.v0, placed.v1(), placed.v2()});
        }
    }
    for (const GeneratedSoup& soup : edits.generated) {
        if (soup.smoothing) continue;
        for (const std::array<u32, 3>& ix : soup.triangles) keep({soup.positions[ix[0]], soup.positions[ix[1]], soup.positions[ix[2]]});
    }
    return out;
}

// Each world-owned lane of `tree` that `backdrop` contains becomes a padding lane, as the stock leaves pad theirs: zero
// edges fail the engine's determinant test, so the lane never hits, and the nodes and every other lane stay as shipped.
void pad_backdrop_lanes(codecs::BvhResource& tree, const codecs::BvhModel& model, const codecs::CoincidentTriangles& backdrop) {
    const auto stock_padding = std::find_if(tree.triangles.begin(), tree.triangles.end(),
                                            [](const codecs::BvhTriangle& t) { return t.is_padding(); });
    const std::optional<codecs::BvhTriangle> padding =
        stock_padding != tree.triangles.end() ? std::optional(*stock_padding) : std::nullopt;
    for (codecs::BvhTriangle& t : tree.triangles) {
        if (t.is_padding()) continue;
        if (t.geom_id < model.geom_owner.size() && model.geom_owner[t.geom_id] != codecs::kWorldOwned) continue;
        if (!backdrop.contains({t.v0, t.v1(), t.v2()})) continue;
        t = padding.value_or(codecs::BvhTriangle{t.v0, {}, {}, {}});
    }
}

// `backdrop`: when set, the world-owned triangles it contains are dropped (deleted backdrop pieces).
std::optional<DerivedBvh> derive_bvh(AssembleCtx& ctx, const codecs::BvhModel& model, const CollisionEdits& edits,
                                     const codecs::CoincidentTriangles* backdrop, StockDecode<codecs::BvhResource>& stock_bvh,
                                     bool physics_only) {
    const Result<codecs::BvhResource>& stock = stock_bvh.get();
    for (const Diagnostic& d : stock.diagnostics()) ctx.report(d);
    if (!stock.has_value()) return std::nullopt;
    const std::vector<codecs::BvhTriangle> live = codecs::live_triangles(stock.value());

    const auto owner_of = [&](u32 geom) {
        return geom < model.geom_owner.size() ? model.geom_owner[geom] : codecs::kWorldOwned;
    };
    std::vector<std::vector<u32>> by_owner(model.owners.size());
    std::vector<codecs::BvhTriangle> out;
    out.reserve(live.size());
    std::size_t cut_triangles = 0, dropped_triangles = 0;
    const codecs::CutIndex cuts(model.cuts);
    std::vector<std::array<Vec3, 3>> prop_render = prop_render_near_cuts(model, cuts, live, edits);
    const codecs::RenderIndex owners(prop_render);
    u32 next_geom = static_cast<u32>(model.geom_owner.size());
    for (u32 i = 0; i < live.size(); ++i) {
        const codecs::BvhTriangle& t = live[i];
        next_geom = std::max(next_geom, t.geom_id + 1);
        const u32 owner = owner_of(t.geom_id);
        if (owner != codecs::kWorldOwned) by_owner[owner].push_back(i);
        if (edits.leaves_raycast(owner)) continue;
        if (!edits.displaced(owner)) {
            if (backdrop != nullptr && owner == codecs::kWorldOwned && backdrop->contains({t.v0, t.v1(), t.v2()})) {
                ++dropped_triangles;
                continue;
            }
            // The fragments keep the triangle's geomID and primID, so its CMaterialTypesBVH row still names them.
            if (const auto pieces = codecs::cut_unowned({t.v0, t.v1(), t.v2()}, owners, cuts)) {
                ++cut_triangles;
                for (const auto& f : *pieces) out.push_back(codecs::to_bvh_triangle({f[0], f[1], f[2], t.geom_id, t.prim_id}));
                continue;
            }
            out.push_back(t);
        }
        else if (edits.state_of(owner) == OwnerState::Moved) out.push_back(moved_triangle(t, edits.moved[owner], t.geom_id));
    }

    DerivedBvh derived;
    derived.prop_render = std::move(prop_render);
    std::map<u32, u32> renamed;
    for (const Copy& copy : edits.copies) {
        if (copy.restyle != nullptr && !copy.restyle->raycast) continue;
        renamed.clear();
        for (u32 i : by_owner[copy.source_owner]) {
            const auto [it, fresh] = renamed.try_emplace(live[i].geom_id, next_geom);
            if (fresh) {
                derived.copied_geoms.emplace_back(live[i].geom_id, next_geom);
                ++next_geom;
            }
            out.push_back(moved_triangle(live[i], copy.placement, it->second));
        }
    }

    std::vector<u32> stock_geom_triangles(next_geom, 0);
    for (const codecs::BvhTriangle& t : live) ++stock_geom_triangles[t.geom_id];
    const u32 largest_stock = stock_geom_triangles.empty()
                                  ? 0u
                                  : *std::max_element(stock_geom_triangles.begin(), stock_geom_triangles.end());
    for (const GeneratedSoup& soup : edits.generated) {
        if (!soup.smoothing && soup.triangles.size() > largest_stock) {
            const std::string id = std::to_string(soup.nodeid);
            ctx.report(diag(Severity::Warning, "ASM.COLLISION.LARGE",
                            "actor " + id + " has " + std::to_string(soup.triangles.size())
                                + " collision triangles, more than any single object this level ships (the largest has "
                                + std::to_string(largest_stock)
                                + "). Collision cost grows with it; a simpler model is cheaper for every player.",
                            id));
        }
        if (!soup.spec->raycast) continue;
        const u32 geom = next_geom++;
        for (u32 prim = 0; prim < soup.triangles.size(); ++prim) {
            const std::array<u32, 3>& t = soup.triangles[prim];
            out.push_back(codecs::to_bvh_triangle(
                {soup.positions[t[0]], soup.positions[t[1]], soup.positions[t[2]], geom, prim}));
        }
        derived.generated_geoms.push_back({geom, static_cast<u32>(soup.triangles.size()), soup.surface});
    }
    const bool raycast_unchanged =
        !edits.world_removed && cut_triangles == 0 && derived.copied_geoms.empty() && derived.generated_geoms.empty()
        && std::none_of(edits.state.begin(), edits.state.end(), [](OwnerState s) { return s != OwnerState::Unmoved; })
        && std::none_of(edits.restyle.begin(), edits.restyle.end(),
                        [](const auto* spec) { return spec != nullptr && !spec->raycast; });
    if (raycast_unchanged) {
        // Only solver bodies were added, or backdrop triangles dropped: the stock tree stays as it shipped.
        if (physics_only) return derived;   // only the CBVH encode reads the tree
        derived.resource = stock_bvh.take();
        if (dropped_triangles != 0) pad_backdrop_lanes(derived.resource, model, *backdrop);
        return derived;
    }

    const std::span<const codecs::BvhTriangle> triangles(out);
    std::optional<codecs::BvhResource> tree;
    std::size_t depth = 0;
    if (physics_only) {
        // Only the depth refusal reaches the editor: count build_bvh's depth on its own splits, build no tree.
        Result<std::size_t> counted = codecs::bvh_depth(triangles);
        for (const Diagnostic& d : counted.diagnostics()) ctx.report(d);
        if (!counted.has_value()) return std::nullopt;
        depth = perf::mutant("of6-editor-depth-skipped") ? 0 : counted.value();
    } else {
        Result<codecs::BvhResource> built = codecs::build_bvh(triangles);
        for (const Diagnostic& d : built.diagnostics()) ctx.report(d);
        if (!built.has_value()) return std::nullopt;
        depth = tree_depth(built.value());
        tree = std::move(built.value());
    }
    if (depth > kMaxBvhDepth) {
        std::string densest;
        std::size_t most = 0;
        for (const GeneratedSoup& soup : edits.generated) {
            if (soup.smoothing || soup.triangles.size() <= most) continue;
            if (const model::Actor* a = model::find_actor_by_nodeid(ctx.doc(), static_cast<ActorNameHash>(soup.nodeid))) {
                most = soup.triangles.size();
                densest = actor_reference(ctx, *a);
            }
        }
        const std::string fix = densest.empty()
            ? "Remove some placed objects, or give them a coarser Collision shape in Details."
            : "The most detailed is " + densest + " (" + std::to_string(most) + " collision triangles): set its Collision "
              "shape to Tight wrap or Simplified in Details, or remove some detailed objects.";
        ctx.report(diag(Severity::Blocking, "ASM.COLLISION.DEPTH",
                        "The level's collision is too detailed to export: its raycast tree would be " + std::to_string(depth)
                            + " levels deep, and the game is only known to handle " + std::to_string(kMaxBvhDepth) + ". " + fix,
                        "CBVHResourceWin10"));
        return std::nullopt;
    }
    if (tree) derived.resource = std::move(*tree);
    return derived;
}

std::optional<codecs::MaterialTypesResource> derive_material_types(AssembleCtx& ctx,
                                                                  StockDecode<codecs::MaterialTypesResource>& stock_materials,
                                                                  const codecs::BvhModel& model,
                                                                  const CollisionEdits& edits, const DerivedBvh& bvh) {
    const Result<codecs::MaterialTypesResource>& stock = stock_materials.get();
    for (const Diagnostic& d : stock.diagnostics()) ctx.report(d);
    if (!stock.has_value()) return std::nullopt;
    std::vector<codecs::MaterialTypeEntry> entries;
    entries.reserve(stock.value().entries.size());
    std::map<u32, std::vector<const codecs::MaterialTypeEntry*>> by_geom;
    for (const codecs::MaterialTypeEntry& e : stock.value().entries) {
        by_geom[e.geom_id].push_back(&e);
        const u32 owner = e.geom_id < model.geom_owner.size() ? model.geom_owner[e.geom_id] : codecs::kWorldOwned;
        if (edits.state_of(owner) != OwnerState::Deleted) entries.push_back(e);
    }
    // A copied geom takes its source's entries; a source geom with none stays without, which is
    // not the same as the ~0 "unset" material.
    for (const auto& [source, fresh] : bvh.copied_geoms) {
        const auto found = by_geom.find(source);
        if (found == by_geom.end()) continue;
        for (const codecs::MaterialTypeEntry* e : found->second) entries.push_back({fresh, e->prim_id, e->material});
    }
    for (const GeneratedGeom& g : bvh.generated_geoms) {
        for (u32 prim = 0; prim < g.triangles; ++prim) entries.push_back({g.geom, prim, g.surface});
    }
    Result<codecs::MaterialTypesResource> built = codecs::build_material_types(std::move(entries));
    for (const Diagnostic& d : built.diagnostics()) ctx.report(d);
    if (!built.has_value()) return std::nullopt;
    return std::move(built.value());
}

// ── Solver bodies ─────────────────────────────────────────────────────────────────────────────────
// Every body an edit touches ships in the level form bakes/static_body.hpp describes, the only form
// a shipped level body has. The edit works hull by hull: a whole hull whose owner stays keeps its
// bytes (the parts of a hull an edit splits re-derive their edge metrics, so their float fields differ
// from stock), a moved owner's hull is re-placed where it stands in its body, a deleted owner's hull
// goes, and a copy's hulls join the source's body while the stock budget allows, then an overflow body
// with the source body's settings.

constexpr u32 kVertices = 0, kTriangles = 16, kEdges = 32, kNodes = 168, kVertexOwner = 216, kEdgeOwner = 232,
              kCorners = 392, kTriangleMaterial = 616;
// 38 of the 94 level bodies also carry +248 and +408, the tables CPhGeo::PrepareTriangleHierarchy and
// PrepareSkinning fill. Loading never runs either (the reader only fixes up a present array's pointer),
// and neither is recomputable from the stored geometry (0/38), so a new body ships without them as the
// other 56 do. +248 is the triangle hierarchy's inner nodes: the narrow phase reads node
// n >= triangle count as +248[n - count], whose children are triangle indices. A body whose triangles
// change would walk stock indices into the new array, so a reshaped body drops both tables; one whose
// geometry is unchanged keeps them.
constexpr u32 kCarriedRecords = 248, kCarriedFrames = 408;
enum class RuntimeTables { Carry, Drop };
constexpr std::size_t kTriangleWords = 13;
constexpr std::size_t kSymbolOffset = 0;   // the body's CSymbol64, first in the tail; unique per file
// A per-model physics file is not level data: 1,571 of the 1,571 stock files with bone 0 carry 0 at +4 and a 300 m
// zone box at +8, where a level file carries 1 and an unbounded one.
constexpr std::size_t kFromLevelOffset = 4, kZoneExtentOffset = 8;
constexpr f32 kInstanceZoneExtent = 300.0f;
// 2,297 of the 2,470 stock Block All instance bodies carry 1e-4 at tail +152, where level bodies carry 0. What it
// sets is not known.
constexpr std::size_t kInstanceTailWord152 = 152;
constexpr f32 kInstanceTail152 = 1e-4f;

// What moves a body. The game carries an object's new place to its body only while the static bit is clear
// (CPhysicsNode::PushTransformToPhysics), so a movable's body has the settings of the arena's sliding tube doors. Without
// bit 11 in the flags the solver never moves it itself: it doesn't fall, and nothing pushes it.
constexpr std::size_t kMassOffset = 56, kDensityOffset = 140, kVolumeInGeo = 148;
constexpr u32 kDoorsType = 0x40;   // the doors' type and exclusion: they don't stop each other
constexpr u32 kChosenBits = 0xF000u | codecs::kChannelBitPlainDynamicCollides | codecs::kChannelBitQueryVisible;
struct TailWord {
    u16 offset;
    u32 word;
};
// The words 22 or more of the 23 stock door bodies (flags 0x900AF080, type and exclusion 0x40) share and a level wall's
// tail has otherwise. Without the names, the filter and the density.
constexpr TailWord kDoorSettings[] = {
    {8, 0x80fbd5f8}, {12, 0xfeda460f}, {20, 0x06400240}, {24, 0x00000102}, {40, 0x80000000}, {136, 0x00000000},
    {144, 0x3f800000}, {148, 0x3f800000}, {160, 0x3f800000}, {176, 0x00000001}, {200, 0x00000000}, {204, 0x00000000},
    {208, 0x3ecccccd}, {212, 0x47c35000}, {216, 0x3e23d70a}, {220, 0x000927c0}, {224, 0x3e4ccccd}, {228, 0x000f4240},
    {232, 0x00000007}, {244, 0x3f800000}, {252, 0x43fa0000}, {256, 0x40000000}, {260, 0x40000000}, {276, 0x3e4ccccd},
    {284, 0x40000000}, {288, 0x3f800000}, {296, 0x41f00000}, {300, 0x3f2aaaab}, {304, 0x3f800000}, {308, 0x3e4ccccd},
    {312, 0x3e99999a}, {316, 0x3c23d70a}, {320, 0x3f000000}, {324, 0x00000001}, {340, 0x00000001}, {352, 0x00000001},
    {356, 0x00000001}, {364, 0x00000001}, {368, 0x00000002}, {372, 0x00000002}, {376, 0x3f800000}, {380, 0x3f800000},
    {388, 0x3f800000}, {392, 0x3dcccccd}, {396, 0x3dcccccd}, {400, 0x00000008}, {404, 0x3f800000}, {408, 0x3f800000},
    {412, 0x3f800000}, {416, 0x3f800000}, {420, 0x3f800000}, {424, 0x3f800000}, {428, 0x3f800000}, {432, 0x3f800000},
    {436, 0x3f800000}, {440, 0x3f800000}, {444, 0x3f800000}, {448, 0x3f800000}, {460, 0x3f800000}, {464, 0x00000001},
    {476, 0x41200000}, {480, 0x40800000}, {484, 0x00000001}, {488, 0x27f68a61}, {492, 0x25e69d19}, {496, 0x7146ed99},
    {500, 0xf45c30ad}, {504, 0x6a46ed99}, {508, 0xf45a30a3}, {512, 0xcc12e9af}, {516, 0x572b2406}, {520, 0x3f800000},
    {524, 0x3f800000}, {556, 0x3e999aa6}, {568, 0x3f3332ad}, {572, 0x3e999aa6}, {596, 0x3f3332ad}, {600, 0x3f000086},
    {604, 0x3f6665e0}, {608, 0x3f3332ad}, {612, 0x3f000086}, {620, 0x3f3332ad}, {624, 0x3dccd0ff}, {636, 0x3f3332ad},
    {660, 0x3f6665e0}, {696, 0x3f000086}, {704, 0x3f000086}, {708, 0x3f000086}, {712, 0x3f000086}, {780, 0x3e999aa6},
    {788, 0x3f3332ad}, {796, 0x3e999aa6},
};

const codecs::PhysicsArray* array_at(const codecs::PhysicsBody& body, u32 desc_offset) {
    for (const codecs::PhysicsArray& a : body.arrays) {
        if (a.desc_offset == desc_offset) return &a;
    }
    return nullptr;
}

bool carries(const codecs::PhysicsBody& body, u32 desc_offset) {
    const codecs::PhysicsArray* a = array_at(body, desc_offset);
    return a != nullptr && a->count != 0;
}

bool same_array(const codecs::PhysicsBody& a, const codecs::PhysicsBody& b, u32 desc_offset) {
    const codecs::PhysicsArray* x = array_at(a, desc_offset);
    const codecs::PhysicsArray* y = array_at(b, desc_offset);
    return x != nullptr && y != nullptr && x->bytes == y->bytes;
}

template <class T>
T read_at(const codecs::PhysicsArray& a, std::size_t row, std::size_t byte = 0) {
    T v;
    std::memcpy(&v, a.bytes.data() + row * a.stride + byte, sizeof(T));
    return v;
}

template <class T>
void put(std::vector<u8>& out, const T& value) {
    const auto* p = reinterpret_cast<const u8*>(&value);
    out.insert(out.end(), p, p + sizeof(T));
}

template <class T>
void patch(std::vector<u8>& bytes, std::size_t offset, const T& value) {
    std::memcpy(bytes.data() + offset, &value, sizeof(T));
}

struct Piece {
    bakes::StaticHull hull;
    u32               owner;   // codecs::kWorldOwned for the level's own geometry
    std::size_t       edges;
};

Result<std::vector<Piece>> refuse_pieces(std::string message) {
    return Result<std::vector<Piece>>(
        {diag(Severity::Blocking, "ASM.COLLISION.BODY", std::move(message), "CPhysicsResourceWin10")});
}

// Why a rebuild cannot read `body` as a level body, or nothing when it can.
std::optional<std::string> not_level_form(const codecs::PhysicsBody& body) {
    const codecs::PhysicsArray* faces = array_at(body, kTriangles);
    const codecs::PhysicsArray* nodes = array_at(body, kNodes);
    const codecs::PhysicsArray* materials = array_at(body, kTriangleMaterial);
    if ((body.geo_flag & 1u) == 0 || array_at(body, kVertices) == nullptr || faces == nullptr
        || array_at(body, kEdges) == nullptr || nodes == nullptr || array_at(body, kCorners) == nullptr
        || materials == nullptr || body.geo_header.size() != 648) {
        return "an edited solver body carries no triangle geometry";
    }
    for (const codecs::PhysicsArray& a : body.arrays) {
        if (a.count == 0) continue;
        switch (a.desc_offset) {
            case kVertices: case kTriangles: case kEdges: case kNodes: case kVertexOwner: case kEdgeOwner:
            case kCorners: case kTriangleMaterial: case kCarriedRecords: case kCarriedFrames:
                break;
            default:
                return "an edited solver body carries array +" + std::to_string(a.desc_offset)
                     + ", which no shipped level body has";
        }
    }
    if (nodes->count == 0 || materials->count != faces->count) {
        return "an edited solver body has no hulls, or its material table does not match its triangles";
    }
    return std::nullopt;
}

// The body's hulls, each split by `group_of` over its triangles' geoms. A hull left whole comes back
// exactly as stored, with the edge metrics the baker wrote.
template <class GroupOf>
Result<std::vector<Piece>> level_pieces(const codecs::PhysicsBody& body, std::span<const u32> triangle_geom,
                                        GroupOf group_of) {
    const codecs::PhysicsArray* verts = array_at(body, kVertices);
    const codecs::PhysicsArray* faces = array_at(body, kTriangles);
    const codecs::PhysicsArray* edges = array_at(body, kEdges);
    const codecs::PhysicsArray* nodes = array_at(body, kNodes);
    const codecs::PhysicsArray* corners = array_at(body, kCorners);
    const codecs::PhysicsArray* materials = array_at(body, kTriangleMaterial);
    if (std::optional<std::string> problem = not_level_form(body)) return refuse_pieces(std::move(*problem));
    if (triangle_geom.size() != faces->count) {
        return refuse_pieces("an edited solver body's ownership table does not match its triangles");
    }

    std::vector<Piece> pieces;
    u64 next_v = 0, next_t = 0;
    for (u64 h = 0; h < nodes->count; ++h) {
        const auto ranges = read_at<std::array<u16, 6>>(*nodes, h);
        const u32 v0 = ranges[0], vc = ranges[1], e0 = ranges[2], ec = ranges[3], t0 = ranges[4], tc = ranges[5];
        if (v0 != next_v || t0 != next_t || u64{v0} + vc > verts->count || u64{t0} + tc > faces->count
            || u64{e0} + ec > edges->count) {
            return refuse_pieces("a solver body's hulls do not tile its vertices and triangles");
        }
        next_v = v0 + vc;
        next_t = t0 + tc;

        std::vector<u32> owners;   // in order of first appearance
        for (u32 t = t0; t < t0 + tc; ++t) {
            const u32 owner = group_of(triangle_geom[t]);
            if (std::find(owners.begin(), owners.end(), owner) == owners.end()) owners.push_back(owner);
        }
        for (u32 owner : owners) {
            std::vector<u32> tris, used_v, used_c;
            for (u32 t = t0; t < t0 + tc; ++t) {
                if (group_of(triangle_geom[t]) != owner) continue;
                tris.push_back(t);
                for (int k = 0; k < 3; ++k) {
                    const u32 v = read_at<u32>(*faces, t, 4 * k);
                    const u32 c = read_at<u32>(*faces, t, 12 + 4 * k);
                    if (v < v0 || v >= v0 + vc) return refuse_pieces("a solver triangle names a vertex outside its hull");
                    if (c != bakes::kNoIndex && c >= corners->count) {
                        return refuse_pieces("a solver triangle names a corner row out of range");
                    }
                    used_v.push_back(v);
                    if (c != bakes::kNoIndex) used_c.push_back(c);
                }
            }
            for (auto* list : {&used_v, &used_c}) {
                std::sort(list->begin(), list->end());
                list->erase(std::unique(list->begin(), list->end()), list->end());
            }
            const auto local = [](const std::vector<u32>& list, u32 id) {
                return id == bakes::kNoIndex
                           ? bakes::kNoIndex
                           : static_cast<u32>(std::lower_bound(list.begin(), list.end(), id) - list.begin());
            };
            Piece piece;
            piece.owner = owner;
            for (u32 v : used_v) piece.hull.vertices.push_back(read_at<Vec3>(*verts, v));
            for (u32 c : used_c) piece.hull.corner_directions.push_back(read_at<Vec3>(*corners, c));
            for (u32 t : tris) {
                std::array<u32, 3> tri{}, corner{};
                for (int k = 0; k < 3; ++k) {
                    tri[k] = local(used_v, read_at<u32>(*faces, t, 4 * k));
                    corner[k] = local(used_c, read_at<u32>(*faces, t, 12 + 4 * k));
                }
                piece.hull.triangles.push_back(tri);
                piece.hull.corners.push_back(corner);
                piece.hull.materials.push_back(read_at<u64>(*materials, t));
            }
            piece.edges = bakes::static_hull_edge_count(piece.hull);
            if (owners.size() == 1 && piece.edges == ec) {
                for (u32 e = e0; e < e0 + ec; ++e) {
                    const auto stored = read_at<bakes::PreparedEdge>(*edges, e);
                    piece.hull.edge_metrics.push_back({stored.length, stored.dihedral, stored.opp_distance});
                }
            }
            pieces.push_back(std::move(piece));
        }
    }
    if (next_v != verts->count || next_t != faces->count) {
        return refuse_pieces("a solver body's hulls do not tile its vertices and triangles");
    }
    return pieces;
}

bool isometry(const Affine& m) {
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            const double d = m.m[0][i] * m.m[0][j] + m.m[1][i] * m.m[1][j] + m.m[2][i] * m.m[2][j];
            if (std::fabs(d - (i == j ? 1.0 : 0.0)) > 1e-6) return false;
        }
    }
    return true;
}

// Re-places a hull. Corner directions are normals, so they take the inverse transpose; a mirroring
// placement reverses each triangle's winding so the faces still point out. Only an isometry keeps
// the baker's edge metrics.
void place(bakes::StaticHull& hull, const Affine& m) {
    for (Vec3& v : hull.vertices) v = m.apply(v);
    if (!isometry(m)) hull.edge_metrics.clear();
    const std::optional<Affine> inv = inverse(m);
    if (inv) {
        for (Vec3& d : hull.corner_directions) {
            const double x = inv->m[0][0] * d.x + inv->m[1][0] * d.y + inv->m[2][0] * d.z;
            const double y = inv->m[0][1] * d.x + inv->m[1][1] * d.y + inv->m[2][1] * d.z;
            const double z = inv->m[0][2] * d.x + inv->m[1][2] * d.y + inv->m[2][2] * d.z;
            const double len = std::sqrt(x * x + y * y + z * z);
            if (len > 0) d = {static_cast<f32>(x / len), static_cast<f32>(y / len), static_cast<f32>(z / len)};
        }
    }
    const auto& a = m.m;
    const double det = a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1])
                     - a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0])
                     + a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]);
    if (det < 0) {
        for (auto& t : hull.triangles) std::swap(t[1], t[2]);
        for (auto& c : hull.corners) std::swap(c[1], c[2]);
    }
}

codecs::PhysicsBody level_body(const codecs::PhysicsBody& source, const bakes::StaticBody& s, RuntimeTables tables) {
    codecs::PhysicsBody body;
    body.geo_flag = source.geo_flag;
    body.tail = source.tail;
    body.geo_header = source.geo_header;
    patch(body.geo_header, 64, static_cast<u32>(s.vertices.size()));
    patch(body.geo_header, 68, static_cast<u32>(s.triangles.size()));
    patch(body.geo_header, 72, static_cast<u32>(s.edges.size()));
    for (const codecs::PhysicsArraySpec& spec : codecs::physics_array_specs()) {
        codecs::PhysicsArray a;
        a.desc_offset = spec.desc_offset;
        a.stride = spec.stride;
        std::vector<u8>& b = a.bytes;
        switch (spec.desc_offset) {
            case kVertices: for (const Vec3& v : s.vertices) put(b, v); break;
            case kTriangles: for (const auto& t : s.triangles) put(b, t); break;
            case kEdges: for (const bakes::PreparedEdge& e : s.edges) put(b, e); break;
            case kNodes: for (const bakes::StaticNode& n : s.nodes) put(b, n); break;
            case kVertexOwner: for (u32 v : s.vertex_owner) put(b, v); break;
            case kEdgeOwner: for (u32 v : s.edge_owner) put(b, v); break;
            case kCorners: for (const Vec3& v : s.corner_directions) put(b, v); break;
            case kTriangleMaterial: for (u64 v : s.materials) put(b, v); break;
            case kCarriedRecords: case kCarriedFrames:
                if (tables == RuntimeTables::Carry) {
                    if (const codecs::PhysicsArray* kept = array_at(source, spec.desc_offset)) b = kept->bytes;
                }
                break;
            default: break;
        }
        a.count = b.size() / spec.stride;
        body.arrays.push_back(std::move(a));
    }
    return body;
}

// Names never enter a bake: callers patch the symbol into the baked body, so one memoised bake serves every name.
struct Baker {
    CollisionBakeMemo* memo = nullptr;
    u64                calls = 0;   // bakes asked for in this derive, in plan order
};

template <class T>
void append_bytes(std::vector<u8>& out, const std::vector<T>& v) {
    static_assert(std::is_trivially_copyable_v<T>);
    const u64 n = v.size();
    const auto* count = reinterpret_cast<const u8*>(&n);
    out.insert(out.end(), count, count + sizeof n);
    const auto* data = reinterpret_cast<const u8*>(v.data());
    out.insert(out.end(), data, data + v.size() * sizeof(T));
}

std::vector<u8> bake_key(const std::vector<bakes::StaticHull>& hulls) {
    std::vector<u8> key;
    for (const bakes::StaticHull& h : hulls) {
        append_bytes(key, h.vertices);
        append_bytes(key, h.triangles);
        append_bytes(key, h.corners);
        append_bytes(key, h.corner_directions);
        append_bytes(key, h.materials);
        append_bytes(key, h.edge_metrics);
    }
    return key;
}

u64 bytes_hash(std::span<const u8> bytes) {
    u64 h = 0x9E3779B97F4A7C15ull ^ bytes.size();
    std::size_t i = 0;
    for (; i + 8 <= bytes.size(); i += 8) {
        u64 word;
        std::memcpy(&word, bytes.data() + i, 8);
        h = (h ^ word) * 0xFF51AFD7ED558CCDull;
        h ^= h >> 29;
    }
    for (; i < bytes.size(); ++i) h = (h ^ bytes[i]) * 0x100000001B3ull;
    return h;
}

std::size_t held_bytes(const Result<bakes::StaticBody>& baked) {
    if (!baked.has_value()) return 256;
    const bakes::StaticBody& s = baked.value();
    const auto size = [](const auto& v) { return v.size() * sizeof(v[0]); };
    return size(s.vertices) + size(s.triangles) + size(s.edges) + size(s.nodes) + size(s.vertex_owner) + size(s.edge_owner)
         + size(s.corner_directions) + size(s.materials);
}

std::shared_ptr<const Result<bakes::StaticBody>> bake_hulls(CollisionBakeMemo* cache, u64 ordinal,
                                                             const std::vector<bakes::StaticHull>& hulls) {
    if (cache == nullptr) return std::make_shared<const Result<bakes::StaticBody>>(bakes::bake_static_body(hulls));
    CollisionBakeMemo& memo = *cache;
    std::vector<u8> key_bytes;
    if (perf::mutant("of6-bake-memo-by-index")) {
        const auto* at = reinterpret_cast<const u8*>(&ordinal);
        key_bytes.assign(at, at + sizeof ordinal);
    } else {
        key_bytes = bake_key(hulls);
    }
    const auto key = std::make_shared<const std::vector<u8>>(std::move(key_bytes));
    const u64 hash = bytes_hash(*key);
    std::vector<std::pair<std::shared_ptr<const std::vector<u8>>, std::shared_ptr<const Result<bakes::StaticBody>>>> candidates;
    {
        std::lock_guard hold(memo.lock);
        const auto [first, last] = memo.by_hash.equal_range(hash);
        for (auto at = first; at != last; ++at) candidates.emplace_back(at->second->key, at->second->body);
    }
    for (const auto& [held_key, body] : candidates) {
        if (*held_key != *key) continue;
        std::lock_guard hold(memo.lock);
        const auto [first, last] = memo.by_hash.equal_range(hash);
        for (auto at = first; at != last; ++at) {
            if (at->second->key == held_key) memo.recent.splice(memo.recent.begin(), memo.recent, at->second);
        }
        return body;
    }
    auto body = std::make_shared<const Result<bakes::StaticBody>>(bakes::bake_static_body(hulls));
    const std::size_t bytes = key->size() + held_bytes(*body);
    if (bytes > CollisionBakeMemo::kMaxBytes) return body;
    std::lock_guard hold(memo.lock);
    memo.recent.push_front({hash, key, body, bytes});
    memo.by_hash.emplace(hash, memo.recent.begin());
    memo.bytes += bytes;
    while (memo.bytes > CollisionBakeMemo::kMaxBytes) {
        const auto oldest = std::prev(memo.recent.end());
        const auto [first, last] = memo.by_hash.equal_range(oldest->hash);
        for (auto at = first; at != last; ++at) {
            if (at->second == oldest) {
                memo.by_hash.erase(at);
                break;
            }
        }
        memo.bytes -= oldest->bytes;
        memo.recent.erase(oldest);
    }
    return body;
}

std::vector<bakes::StaticHull> hulls_of(const std::vector<Piece>& pieces) {
    std::vector<bakes::StaticHull> hulls;
    hulls.reserve(pieces.size());
    for (const Piece& p : pieces) hulls.push_back(p.hull);
    return hulls;
}

Result<codecs::PhysicsBody> bake_level_body(Baker& baker, const codecs::PhysicsBody& source, const std::vector<Piece>& pieces,
                                            RuntimeTables tables) {
    const std::shared_ptr<const Result<bakes::StaticBody>> baked = bake_hulls(baker.memo, baker.calls++, hulls_of(pieces));
    if (!baked->has_value()) {
        return Result<codecs::PhysicsBody>(std::vector<Diagnostic>(baked->diagnostics().begin(), baked->diagnostics().end()));
    }
    return level_body(source, baked->value(), tables);
}

struct Budget {
    std::size_t vertices = 0, triangles = 0, edges = 0;

    bool admits(const Piece& p) const {
        return vertices + p.hull.vertices.size() <= bakes::kMaxBodyVertices
            && triangles + p.hull.triangles.size() <= bakes::kMaxBodyTriangles
            && edges + p.edges <= bakes::kMaxBodyEdges;
    }
    void add(const Piece& p) {
        vertices += p.hull.vertices.size();
        triangles += p.hull.triangles.size();
        edges += p.edges;
    }
};

u64 symbol_of(const codecs::PhysicsBody& body) {
    u64 s = 0;
    if (body.tail.size() >= kSymbolOffset + 8) std::memcpy(&s, body.tail.data() + kSymbolOffset, 8);
    return s;
}

// Stock names every body of a file differently; a body this stage adds takes the first hash of
// `base` + n that no body has yet.
u64 fresh_symbol(std::vector<u64>& taken, const std::string& base) {
    u64 symbol = 0;
    for (u32 n = static_cast<u32>(taken.size()); symbol == 0 || std::count(taken.begin(), taken.end(), symbol); ++n) {
        symbol = static_cast<u64>(rad_hash(base + std::to_string(n)));
    }
    taken.push_back(symbol);
    return symbol;
}

// The bodies one physics derive ships, and its reports, in derive order. With one thread each step happens as it
// comes. With more, the bakes are planned, run together in finish(), and every step is then replayed in order,
// stopping at the first failed bake where a sequential derive returns: the same bodies, reports and failure.
class BodyPlan {
public:
    struct BakeAs {
        RuntimeTables                     tables = RuntimeTables::Drop;
        bool                              drop_if_reshaped = false;
        std::optional<u64>                symbol;
        std::optional<codecs::BodyFilter> filter;
    };

    BodyPlan(AssembleCtx& ctx, Baker& baker, codecs::PhysicsResource& out, unsigned threads)
        : ctx_(ctx), baker_(baker), out_(out), threads_(threads) {}

    void report(Diagnostic d) {
        if (deferred()) {
            steps_.emplace_back(std::move(d));
        } else {
            ctx_.report(d);
        }
    }

    void keep(const codecs::PhysicsBody& body) {
        if (deferred()) {
            steps_.emplace_back(body);
        } else {
            out_.bodies.push_back(body);
        }
    }

    // False when the bake failed, which only a sequential plan knows here.
    bool bake(const codecs::PhysicsBody& source, const std::vector<Piece>& pieces, const BakeAs& as) {
        Bake job{&source, hulls_of(pieces), baker_.calls++, as, nullptr};
        if (deferred()) {
            steps_.emplace_back(std::move(job));
            return true;
        }
        job.baked = bake_hulls(baker_.memo, job.ordinal, job.hulls);
        return assemble(job);
    }

    // Runs the planned bakes and replays the plan; false when a bake failed.
    bool finish() {
        if (!deferred()) return true;
        std::vector<Bake*> jobs;
        for (Step& step : steps_) {
            if (Bake* job = std::get_if<Bake>(&step)) jobs.push_back(job);
        }
        // Bakes differ widely in cost, so each thread takes the next unbaked job rather than a fixed share.
        std::atomic<std::size_t> next = 0;
        foundation::parallel_ranges(jobs.size(), threads_, [&](std::size_t, std::size_t, std::size_t) {
            for (std::size_t i = next++; i < jobs.size(); i = next++) {
                jobs[i]->baked = bake_hulls(baker_.memo, jobs[i]->ordinal, jobs[i]->hulls);
            }
        });
        if (perf::mutant("of6-bake-assemble-reversed")) std::reverse(steps_.begin(), steps_.end());
        for (Step& step : steps_) {
            if (const Diagnostic* d = std::get_if<Diagnostic>(&step)) {
                ctx_.report(*d);
            } else if (codecs::PhysicsBody* body = std::get_if<codecs::PhysicsBody>(&step)) {
                out_.bodies.push_back(std::move(*body));
            } else if (!assemble(std::get<Bake>(step))) {
                return false;
            }
        }
        return true;
    }

    // Ends a derive that cannot ship; what was planned before the stop still reports, in order.
    std::nullopt_t stop() {
        finish();
        return std::nullopt;
    }

private:
    struct Bake {
        const codecs::PhysicsBody*                       source = nullptr;
        std::vector<bakes::StaticHull>                   hulls;
        u64                                              ordinal = 0;
        BakeAs                                           as;
        std::shared_ptr<const Result<bakes::StaticBody>> baked;
    };
    using Step = std::variant<Diagnostic, codecs::PhysicsBody, Bake>;

    bool deferred() const { return threads_ > 1; }

    // One bake serves both table forms: a reshaped body drops the runtime tables that index its stock shape.
    bool assemble(const Bake& job) {
        if (!job.baked->has_value()) {
            for (const Diagnostic& d : job.baked->diagnostics()) ctx_.report(d);
            return false;
        }
        const bakes::StaticBody& baked = job.baked->value();
        codecs::PhysicsBody body = level_body(*job.source, baked, job.as.tables);
        if (job.as.drop_if_reshaped
            && (!same_array(body, *job.source, kVertices) || !same_array(body, *job.source, kTriangles))) {
            body = level_body(*job.source, baked, RuntimeTables::Drop);
        }
        if (job.as.symbol) patch(body.tail, kSymbolOffset, *job.as.symbol);
        if (job.as.filter) body.set_filter(*job.as.filter);
        out_.bodies.push_back(std::move(body));
        return true;
    }

    AssembleCtx&             ctx_;
    Baker&                   baker_;
    codecs::PhysicsResource& out_;
    unsigned                 threads_;
    std::vector<Step>        steps_;
};

std::string generated_base(const codecs::PhysicsBody& source) { return std::to_string(symbol_of(source)) + "/generated/"; }

// The stock body a mesh-generated collision's solver bodies take their settings from: a level body whose
// vertices are world positions, preferring one of the 56 that ship without +248/+408 (whose settings
// stock already pairs with their absence), then the level's Block All word.
const codecs::PhysicsBody* solver_template(const codecs::PhysicsResource& file) {
    const codecs::PhysicsBody* best = nullptr;
    int best_rank = -1;
    for (const codecs::PhysicsBody& body : file.bodies) {
        if (not_level_form(body) || !body.at_origin() || !codecs::is_shipped_level_channel(body.channel())) continue;
        const bool plain = !carries(body, kCarriedRecords) && !carries(body, kCarriedFrames);
        const int rank = 2 * plain + (body.channel() == codecs::kChannelBlockAll);
        if (rank > best_rank) {
            best = &body;
            best_rank = rank;
        }
    }
    return best;
}

// A generated soup as stock-sized hulls, spatially grouped (bakes::pack_static_hulls).
// A level piece with the cuts and the triangles `dropped` contains taken out of it, repacked per material; nothing when
// neither reaches it. The pieces lose their stock corner rows and edge metrics, as generated hulls have none.
std::optional<std::vector<Piece>> cut_piece(const Piece& p, const codecs::RenderIndex& owners,
                                            const codecs::CutIndex& cuts, const codecs::CoincidentTriangles* dropped) {
    std::map<u64, std::pair<std::vector<Vec3>, std::vector<std::array<u32, 3>>>> by_material;
    bool cut = false;
    for (std::size_t t = 0; t < p.hull.triangles.size(); ++t) {
        const std::array<u32, 3>& ix = p.hull.triangles[t];
        const std::array<Vec3, 3> tri{p.hull.vertices[ix[0]], p.hull.vertices[ix[1]], p.hull.vertices[ix[2]]};
        std::optional<std::vector<std::array<Vec3, 3>>> pieces;
        if (dropped != nullptr && dropped->contains(tri)) pieces.emplace();
        else if (!cuts.empty()) pieces = codecs::cut_unowned(tri, owners, cuts);
        cut = cut || pieces.has_value();
        auto& [positions, triangles] = by_material[p.hull.materials[t]];
        for (const std::array<Vec3, 3>& f : pieces ? *pieces : std::vector<std::array<Vec3, 3>>{tri}) {
            const u32 base = static_cast<u32>(positions.size());
            positions.insert(positions.end(), f.begin(), f.end());
            triangles.push_back({base, base + 1, base + 2});
        }
    }
    if (!cut) return std::nullopt;
    std::vector<Piece> out;
    for (auto& [material, soup] : by_material) {
        if (soup.second.empty()) continue;
        for (bakes::StaticHull& hull : bakes::pack_static_hulls(soup.first, soup.second, material)) {
            Piece& q = out.emplace_back();
            q.owner = p.owner;
            q.edges = bakes::static_hull_edge_count(hull);
            q.hull = std::move(hull);
        }
    }
    return out;
}

// A body's box, kept so a generated body stays under the engine's zone-cell limit (bakes::kMaxZoneCells).
struct Extent {
    Vec3 lo{std::numeric_limits<f32>::infinity(), std::numeric_limits<f32>::infinity(),
            std::numeric_limits<f32>::infinity()};
    Vec3 hi{-std::numeric_limits<f32>::infinity(), -std::numeric_limits<f32>::infinity(),
            -std::numeric_limits<f32>::infinity()};

    Extent with(const Piece& p) const {
        Extent e = *this;
        for (const Vec3& v : p.hull.vertices) {
            e.lo = {std::min(e.lo.x, v.x), std::min(e.lo.y, v.y), std::min(e.lo.z, v.z)};
            e.hi = {std::max(e.hi.x, v.x), std::max(e.hi.y, v.y), std::max(e.hi.z, v.z)};
        }
        return e;
    }
    bool fits() const { return bakes::zone_cell_count(lo, hi) <= bakes::kMaxZoneCells; }
};

bool fits_one_body(std::span<const Vec3> positions, const std::array<u32, 3>& t) {
    const Vec3 a = positions[t[0]], b = positions[t[1]], c = positions[t[2]];
    const Vec3 lo{std::min({a.x, b.x, c.x}), std::min({a.y, b.y, c.y}), std::min({a.z, b.z, c.z})};
    const Vec3 hi{std::max({a.x, b.x, c.x}), std::max({a.y, b.y, c.y}), std::max({a.z, b.z, c.z})};
    return bakes::zone_cell_count(lo, hi) <= bakes::kMaxZoneCells;
}

// Halves each triangle too large for one body at the midpoint of its longest edge until every piece fits,
// keeping the winding; a shared edge gets one midpoint. A triangle with a non-finite vertex, or a piece still
// too large after kMaxSplitDepth halvings, is kept for ASM.COLLISION.EXTENT. Returns how many were split.
std::size_t split_oversized_triangles(std::vector<Vec3>& positions, std::vector<std::array<u32, 3>>& triangles) {
    constexpr int kMaxSplitDepth = 16;
    std::map<std::pair<u32, u32>, u32> midpoints;
    const auto midpoint = [&](u32 i, u32 j) {
        const auto [at, added] = midpoints.try_emplace({std::min(i, j), std::max(i, j)}, static_cast<u32>(positions.size()));
        if (added) {
            const Vec3 p = positions[i], q = positions[j];
            positions.push_back({(p.x + q.x) * 0.5f, (p.y + q.y) * 0.5f, (p.z + q.z) * 0.5f});
        }
        return at->second;
    };
    const auto length2 = [&](u32 i, u32 j) {
        const Vec3 p = positions[i], q = positions[j];
        return (p.x - q.x) * (p.x - q.x) + (p.y - q.y) * (p.y - q.y) + (p.z - q.z) * (p.z - q.z);
    };
    std::size_t split = 0;
    std::vector<std::array<u32, 3>> out;
    out.reserve(triangles.size());
    std::vector<std::pair<std::array<u32, 3>, int>> pending;
    for (const std::array<u32, 3>& whole : triangles) {
        const bool finite = std::all_of(whole.begin(), whole.end(), [&](u32 v) {
            return std::isfinite(positions[v].x) && std::isfinite(positions[v].y) && std::isfinite(positions[v].z);
        });
        if (!finite || fits_one_body(positions, whole)) {
            out.push_back(whole);
            continue;
        }
        ++split;
        pending.push_back({whole, 0});
        while (!pending.empty()) {
            const auto [t, depth] = pending.back();
            pending.pop_back();
            if (depth == kMaxSplitDepth || fits_one_body(positions, t)) {
                out.push_back(t);
                continue;
            }
            int longest = 0;
            for (int k = 1; k < 3; ++k) {
                if (length2(t[k], t[(k + 1) % 3]) > length2(t[longest], t[(longest + 1) % 3])) longest = k;
            }
            const u32 a = t[longest], b = t[(longest + 1) % 3], c = t[(longest + 2) % 3];
            const u32 m = midpoint(a, b);
            pending.push_back({{a, m, c}, depth + 1});
            pending.push_back({{m, b, c}, depth + 1});
        }
    }
    triangles = std::move(out);
    return split;
}

// `split`: how many of the soup's triangles were too large for one body and were split first.
std::vector<Piece> generated_hulls(const GeneratedSoup& soup, std::size_t& split) {
    split = 0;
    std::vector<Vec3> positions;
    std::vector<std::array<u32, 3>> triangles;
    const bool oversized = !g_order_faults.keep_oversized_triangles
                        && std::any_of(soup.triangles.begin(), soup.triangles.end(),
                                       [&](const std::array<u32, 3>& t) { return !fits_one_body(soup.positions, t); });
    if (oversized) {
        positions = soup.positions;
        triangles = soup.triangles;
        split = split_oversized_triangles(positions, triangles);
    }
    std::vector<Piece> pieces;
    for (bakes::StaticHull& hull : bakes::pack_static_hulls(oversized ? positions : soup.positions,
                                                            oversized ? triangles : soup.triangles, soup.surface)) {
        Piece piece;
        piece.owner = codecs::kWorldOwned;
        piece.edges = bakes::static_hull_edge_count(hull);
        piece.hull = std::move(hull);
        pieces.push_back(std::move(piece));
    }
    return pieces;
}

Diagnostic oversized_diagnostic(AssembleCtx& ctx, const GeneratedSoup& soup) {
    const std::string id = std::to_string(soup.nodeid);
    const model::Actor* actor =
        soup.smoothing ? nullptr : model::find_actor_by_nodeid(ctx.doc(), static_cast<ActorNameHash>(soup.nodeid));
    const std::string message = actor != nullptr
        ? actor_reference(ctx, *actor) + " has a collision triangle too large for the game even after the editor split it, "
          "so the level would not load. Scale it down, or split its model's largest faces into smaller ones and "
          "re-import it."
        : "Part of the level's smoothed ground has a collision triangle too large for the game even after the editor "
          "split it, so the level would not load. Make that ground smaller.";
    return diag(Severity::Blocking, "ASM.COLLISION.EXTENT", message, id);
}

// Mesh-generated triangles go into new level bodies, one run per preset word, each filled to the stock
// budget with the template's settings under its own name.
bool add_generated_bodies(AssembleCtx& ctx, const codecs::PhysicsResource& file, const CollisionEdits& edits,
                         std::vector<u64>& taken, BodyPlan& plan) {
    const std::vector<GeneratedSoup>& generated = edits.generated;
    const bool any_solver = std::any_of(generated.begin(), generated.end(), [](const GeneratedSoup& s) { return s.spec->solver; });
    if (!any_solver) return true;
    const codecs::PhysicsBody* source = solver_template(file);
    if (source == nullptr) {
        plan.report(diag(Severity::Warning, "ASM.COLLISION.NO_TEMPLATE",
                        "this level ships no solver body a model's mesh-generated collision can copy its settings from, "
                        "so such models are not solid to players, discs or props here",
                        "CPhysicsResourceWin10"));
        return true;
    }
    const std::string base = generated_base(*source);
    // Fixed presets in table order, then Custom filters in first-use order.
    std::vector<const codecs::CollisionPresetSpec*> styles;
    for (const codecs::CollisionPresetSpec& preset : codecs::collision_presets()) styles.push_back(&preset);
    for (const auto& held : edits.custom) styles.push_back(held.get());
    for (const codecs::CollisionPresetSpec* style : styles) {
        const codecs::CollisionPresetSpec& preset = *style;
        if (!preset.solver) continue;
        std::vector<Piece> pieces;
        Budget budget;
        Extent extent;
        const auto emit = [&] {
            if (pieces.empty()) return true;
            const u64 symbol = fresh_symbol(taken, base);
            if (!plan.bake(*source, pieces, {.tables = RuntimeTables::Drop, .symbol = symbol, .filter = preset.filter})) {
                return false;
            }
            pieces.clear();
            budget = {};
            extent = {};
            return true;
        };
        bool first_soup = true;
        for (const GeneratedSoup& soup : generated) {
            if (soup.spec != &preset) continue;
            if (!first_soup && g_order_faults.solver_first_soup_only) continue;
            first_soup = false;
            std::size_t split = 0;
            for (Piece& p : generated_hulls(soup, split)) {
                if (!Extent{}.with(p).fits()) {
                    plan.report(oversized_diagnostic(ctx, soup));
                    return false;
                }
                if ((!budget.admits(p) || !extent.with(p).fits()) && !emit()) return false;
                budget.add(p);
                extent = extent.with(p);
                pieces.push_back(std::move(p));
            }
            if (split != 0) {
                const std::string id = std::to_string(soup.nodeid);
                plan.report(diag(Severity::Info, "ASM.COLLISION.SPLIT",
                                "actor " + id + " had " + std::to_string(split)
                                    + " collision triangles too large for the game's physics; each was split into smaller "
                                      "ones that cover the same surface",
                                id));
            }
        }
        if (!emit()) return false;
    }
    return true;
}

// Whether `takes(geom, world triangle)` holds for any of the body's solver triangles.
template <class Takes>
bool takes_a_triangle(const codecs::PhysicsBody& body, std::span<const u32> triangle_geom, Takes takes) {
    const codecs::PhysicsArray* verts = array_at(body, kVertices);
    const codecs::PhysicsArray* faces = array_at(body, kTriangles);
    if (verts == nullptr || faces == nullptr) return false;
    for (u64 t = 0; t < faces->count && t < triangle_geom.size(); ++t) {
        std::array<Vec3, 3> tri{};
        for (int k = 0; k < 3; ++k) {
            const u32 v = read_at<u32>(*faces, t, 4 * k);
            if (v >= verts->count) return false;
            tri[k] = read_at<Vec3>(*verts, v);
        }
        if (takes(triangle_geom[t], tri)) return true;
    }
    return false;
}

std::optional<codecs::PhysicsResource> derive_physics(AssembleCtx& ctx, const codecs::PhysicsModel& model,
                                                      const codecs::BvhModel& bvh, const CollisionEdits& edits,
                                                      std::span<const std::array<Vec3, 3>> prop_render,
                                                      const codecs::CoincidentTriangles* backdrop,
                                                      StockDecode<codecs::PhysicsResource>& stock_physics, Baker& baker,
                                                      unsigned bake_threads) {
    const Result<codecs::PhysicsResource>& stock = stock_physics.get();
    const codecs::CutIndex cuts(bvh.cuts);
    const codecs::RenderIndex owners(prop_render);
    for (const Diagnostic& d : stock.diagnostics()) ctx.report(d);
    if (!stock.has_value()) return std::nullopt;
    const codecs::PhysicsResource& file = stock.value();
    if (model.triangle_geom.size() != file.bodies.size()) {
        ctx.report(diag(Severity::Blocking, "ASM.COLLISION.BODIES",
                        "This level's saved collision data no longer matches the game's collision file (it lists "
                            + std::to_string(model.triangle_geom.size()) + " bodies, the file has "
                            + std::to_string(file.bodies.size()) + "), so the editor cannot rebuild it. Open the level "
                            "again from the game folder.",
                        "CPhysicsResourceWin10"));
        return std::nullopt;
    }
    codecs::PhysicsResource out;
    out.header = file.header;
    out.trailer = file.trailer;
    BodyPlan plan(ctx, baker, out, bake_threads);
    const auto owner_of = [&](u32 geom) {
        return geom == codecs::kWorldOwned || geom >= bvh.geom_owner.size() ? codecs::kWorldOwned : bvh.geom_owner[geom];
    };
    const auto copied = [&](u32 owner) {
        return owner != codecs::kWorldOwned
            && std::any_of(edits.copies.begin(), edits.copies.end(), [&](const Copy& c) { return c.source_owner == owner; });
    };
    const auto fail = [&](const auto& result) {
        for (const Diagnostic& d : result.diagnostics()) plan.report(d);
        return !result.has_value();
    };
    // A stock body the rebuild cannot read is named by the objects whose edits reach it: undoing those edits ships
    // the body as the game has it.
    const auto unreadable = [&](const std::vector<u32>& geoms, const Result<std::vector<Piece>>& pieces) {
        if (pieces.has_value()) return fail(pieces);
        std::vector<std::string> names;
        bool deleted = false;
        for (const u32 g : geoms) {
            const u32 owner = owner_of(g);
            if (owner == codecs::kWorldOwned || (!edits.displaced(owner) && !copied(owner) && edits.restyle_of(owner) == nullptr)) continue;
            const model::Actor* actor = model::find_actor_by_nodeid(ctx.doc(), static_cast<ActorNameHash>(bvh.owners[owner].nodeid));
            if (actor == nullptr) {
                deleted = true;
                continue;
            }
            std::string name = actor_reference(ctx, *actor);
            if (std::find(names.begin(), names.end(), name) == names.end()) names.push_back(std::move(name));
        }
        std::string objects;
        for (std::size_t i = 0; i < names.size() && i < 3; ++i) objects += (i == 0 ? "" : ", ") + names[i];
        if (names.size() > 3) objects += " and " + std::to_string(names.size() - 3) + " more";
        if (deleted) objects += objects.empty() ? "an object you deleted" : ", and an object you deleted";
        const std::string why = pieces.diagnostics().empty() ? std::string() : " (" + pieces.diagnostics().front().message + ")";
        plan.report(diag(Severity::Blocking, "ASM.COLLISION.BODY",
                        objects.empty()
                            ? "The game's collision where your placed objects cut into the level is stored in a form the editor "
                              "cannot rebuild" + why + ". Move those objects clear of the level's own surfaces, then export again."
                            : "The game's collision of " + objects + " is stored in a form the editor cannot rebuild" + why
                                  + ", so your change to it cannot be exported. Undo that change (its move, copy, delete or "
                                    "collision type), then export again.",
                        "CPhysicsResourceWin10"));
        return true;
    };

    std::vector<std::pair<std::size_t, std::vector<Piece>>> overflow;   // (source body, pieces)
    // Pieces whose preset changes their body's word leave it for bodies of their own, per (source body, preset).
    std::vector<std::tuple<std::size_t, const codecs::CollisionPresetSpec*, std::vector<Piece>>> restyled;
    const auto restyle_into = [&](std::size_t b, const codecs::CollisionPresetSpec* spec, Piece piece) {
        if (!spec->solver) return;
        for (auto& [body, s, pieces] : restyled) {
            if (body == b && s == spec) {
                pieces.push_back(std::move(piece));
                return;
            }
        }
        restyled.emplace_back(b, spec, std::vector<Piece>{std::move(piece)});
    };
    for (std::size_t b = 0; b < file.bodies.size(); ++b) {
        const std::vector<u32>& geoms = model.triangle_geom[b];
        const codecs::BodyFilter shipped = file.bodies[b].filter();
        const auto restyled_here = [&](u32 owner) { return restyles(edits.restyle_of(owner), shipped); };
        const auto stays_in_place = [&](u32 owner) { return !edits.displaced(owner) && !restyled_here(owner); };
        // A body losing a triangle to `backdrop` is repacked as a cut one is.
        const bool cut_here = (!cuts.empty() || backdrop != nullptr)
            && takes_a_triangle(file.bodies[b], geoms, [&](u32 g, const std::array<Vec3, 3>& tri) {
                   const u32 owner = owner_of(g);
                   if (!stays_in_place(owner)) return false;
                   return (backdrop != nullptr && owner == codecs::kWorldOwned && backdrop->contains(tri))
                       || (!cuts.empty() && codecs::cut_unowned(tri, owners, cuts).has_value());
               });
        const bool affected = cut_here || std::any_of(geoms.begin(), geoms.end(), [&](u32 g) {
            const u32 owner = owner_of(g);
            return edits.displaced(owner) || copied(owner) || restyled_here(owner);
        });
        if (!affected) {
            plan.keep(file.bodies[b]);
            continue;
        }
        const bool all_deleted = std::all_of(geoms.begin(), geoms.end(), [&](u32 g) {
            const u32 owner = owner_of(g);
            return edits.state_of(owner) == OwnerState::Deleted && !copied(owner);
        });
        if (all_deleted) continue;
        // A hull splits only where an edit separates its owners; copies come from the split by owner.
        // A cut body is split by every owner, so that only the collision staying in place is cut.
        Result<std::vector<Piece>> pieces = level_pieces(file.bodies[b], geoms, [&](u32 g) {
            const u32 owner = owner_of(g);
            return cut_here || edits.displaced(owner) || restyled_here(owner) ? owner : codecs::kWorldOwned;
        });
        if (unreadable(geoms, pieces)) return plan.stop();
        std::vector<Piece> sources;
        if (std::any_of(geoms.begin(), geoms.end(), [&](u32 g) { return copied(owner_of(g)); })) {
            Result<std::vector<Piece>> by_owner = level_pieces(file.bodies[b], geoms, owner_of);
            if (unreadable(geoms, by_owner)) return plan.stop();
            sources = std::move(by_owner.value());
        }

        const std::vector<Piece>& stock_pieces = pieces.value();
        std::vector<Piece> kept;
        std::vector<Piece> added;
        std::vector<Piece> cut_pieces;
        Budget budget;
        for (const Piece& p : stock_pieces) {
            const OwnerState state = edits.state_of(p.owner);
            if (state == OwnerState::Deleted) continue;
            if (cut_here && stays_in_place(p.owner)) {
                const codecs::CoincidentTriangles* dropped = p.owner == codecs::kWorldOwned ? backdrop : nullptr;
                if (std::optional<std::vector<Piece>> cut = cut_piece(p, owners, cuts, dropped)) {
                    std::move(cut->begin(), cut->end(), std::back_inserter(cut_pieces));
                    continue;
                }
            }
            if (restyled_here(p.owner)) {
                Piece q = p;
                if (state == OwnerState::Moved) place(q.hull, edits.moved[p.owner]);
                restyle_into(b, edits.restyle_of(p.owner), std::move(q));
                continue;
            }
            Piece& q = kept.emplace_back(p);
            if (state == OwnerState::Moved) place(q.hull, edits.moved[p.owner]);
            budget.add(q);
        }
        // Splitting a hull duplicates the edges its parts share. When that passes the budget, the moved
        // parts (every owned part of a cut body, which is split by every owner) leave for the overflow; what
        // stays is a subset of stock's hulls and fits.
        if (budget.vertices > bakes::kMaxBodyVertices || budget.triangles > bakes::kMaxBodyTriangles
            || budget.edges > bakes::kMaxBodyEdges) {
            const auto moved_part = [&](const Piece& p) {
                return p.owner != codecs::kWorldOwned && (cut_here || edits.state[p.owner] == OwnerState::Moved);
            };
            budget = {};
            std::vector<Piece> staying;
            for (Piece& p : kept) {
                if (moved_part(p)) {
                    added.push_back(std::move(p));
                } else {
                    budget.add(p);
                    staying.push_back(std::move(p));
                }
            }
            kept = std::move(staying);
        }
        std::move(cut_pieces.begin(), cut_pieces.end(), std::back_inserter(added));
        for (const Copy& copy : edits.copies) {
            for (const Piece& p : sources) {
                if (p.owner != copy.source_owner) continue;
                if (restyles(copy.restyle, shipped)) {
                    Piece q = p;
                    place(q.hull, copy.placement);
                    restyle_into(b, copy.restyle, std::move(q));
                    continue;
                }
                place(added.emplace_back(p).hull, copy.placement);   // the delta runs from the stock pose
            }
        }
        std::vector<Piece>* spill = nullptr;
        Budget spill_budget;
        for (Piece& p : added) {
            if (spill == nullptr && budget.admits(p)) {
                budget.add(p);
                kept.push_back(std::move(p));
                continue;
            }
            if (spill == nullptr || !spill_budget.admits(p)) {
                spill = &overflow.emplace_back(b, std::vector<Piece>{}).second;
                spill_budget = {};
            }
            spill_budget.add(p);
            spill->push_back(std::move(p));
        }
        if (kept.empty()) continue;
        const bool drop_if_reshaped = !g_order_faults.keep_stale_runtime_tables
            && (carries(file.bodies[b], kCarriedRecords) || carries(file.bodies[b], kCarriedFrames));
        if (!plan.bake(file.bodies[b], kept, {.tables = RuntimeTables::Carry, .drop_if_reshaped = drop_if_reshaped})) {
            return plan.stop();
        }
    }

    // An overflow body is what the stock baker makes when a body's hulls pass the edge budget: the
    // same settings under its own name.
    std::vector<u64> taken;
    for (const codecs::PhysicsBody& body : file.bodies) taken.push_back(symbol_of(body));
    for (const auto& [b, pieces] : overflow) {
        const u64 symbol = fresh_symbol(taken, std::to_string(symbol_of(file.bodies[b])) + "/overflow/");
        if (!plan.bake(file.bodies[b], pieces, {.tables = RuntimeTables::Drop, .symbol = symbol})) return plan.stop();
    }
    // A restyled body is the source body's settings under its own name with the preset's word, filled
    // to the stock budget like an overflow body.
    for (auto& [b, spec, pieces] : restyled) {
        std::vector<std::vector<Piece>> runs(1);
        Budget run_budget;
        for (Piece& p : pieces) {
            if (!runs.back().empty() && !run_budget.admits(p)) {
                runs.emplace_back();
                run_budget = {};
            }
            run_budget.add(p);
            runs.back().push_back(std::move(p));
        }
        for (const std::vector<Piece>& run : runs) {
            const u64 symbol = fresh_symbol(taken, std::to_string(symbol_of(file.bodies[b])) + "/collision/");
            if (!plan.bake(file.bodies[b], run, {.tables = RuntimeTables::Drop, .symbol = symbol, .filter = spec->filter})) {
                return plan.stop();
            }
        }
    }
    if (!add_generated_bodies(ctx, file, edits, taken, plan)) return plan.stop();
    if (!plan.finish()) return std::nullopt;
    return out;
}

// The unedited level goes through the codecs too: they round-trip every shipped level byte-exact
// (collision_codec_tests), so the Document's stock files are never handed to the builder as-is.
// `physics_only` (the editor's shipped_collision) emits CPhysics alone: shipped_collision reads nothing else.
void emit_collision(AssembleCtx& ctx, const codecs::BvhResource& bvh, const codecs::MaterialTypesResource& materials,
                    const codecs::PhysicsResource& physics, bool physics_only) {
    if (physics_only) {
        Result<std::vector<u8>> physics_bytes = codecs::author_physics_resource(physics);
        for (const Diagnostic& d : physics_bytes.diagnostics()) ctx.report(d);
        if (!physics_bytes.has_value()) return;
        const codecs::ResourceEmitter& physics_emitter = codecs::physics_emitter();
        ctx.pkg().add(physics_emitter.type, kSelfNamed, physics_emitter.layout, physics_bytes.value());
        ctx.pkg().write_identity(physics_emitter.type, kSelfNamed, kIdentityNameSlot, ctx.doc().identity.self);
        return;
    }
    Result<std::vector<u8>> bvh_bytes = codecs::encode_bvh_resource(bvh);
    Result<std::vector<u8>> material_bytes = codecs::encode_material_types_resource(materials);
    Result<std::vector<u8>> physics_bytes = codecs::author_physics_resource(physics);
    for (const Diagnostic& d : bvh_bytes.diagnostics()) ctx.report(d);
    for (const Diagnostic& d : material_bytes.diagnostics()) ctx.report(d);
    for (const Diagnostic& d : physics_bytes.diagnostics()) ctx.report(d);
    if (!bvh_bytes.has_value() || !material_bytes.has_value() || !physics_bytes.has_value()) return;
    const codecs::ResourceEmitter& bvh_emitter = codecs::bvh_emitter();
    const codecs::ResourceEmitter& material_emitter = codecs::material_types_emitter();
    const codecs::ResourceEmitter& physics_emitter = codecs::physics_emitter();
    ctx.pkg().add(bvh_emitter.type, kSelfNamed, bvh_emitter.layout, bvh_bytes.value());
    ctx.pkg().add(material_emitter.type, kSelfNamed, material_emitter.layout, material_bytes.value());
    ctx.pkg().add(physics_emitter.type, kSelfNamed, physics_emitter.layout, physics_bytes.value());
    for (const codecs::ResourceEmitter* e : {&bvh_emitter, &material_emitter, &physics_emitter}) {
        ctx.pkg().write_identity(e->type, kSelfNamed, kIdentityNameSlot, ctx.doc().identity.self);
    }
}

// BACKDEL4: a deleted backdrop piece takes the world collision built from it. Stock CBVH carries the backdrop's render
// triangles corner for corner, so CBVH and the level bodies drop the world-owned triangles that coincide with a deleted
// piece's (bodies repacked as cut_piece does). Every other triangle, and every prop's, stays.
constexpr f32 kBackdropTolerance = 0.001f;
bool g_skip_backdrop_drop = false;

// The deleted pieces' triangles, or nothing when no world-owned stock triangle in CBVH or the level bodies matches one.
std::unique_ptr<codecs::CoincidentTriangles> deleted_backdrop_cover(const codecs::BvhModel& bvh,
                                                                    const codecs::PhysicsModel& physics,
                                                                    std::span<const std::array<Vec3, 3>> piece_render,
                                                                    StockDecode<codecs::BvhResource>& stock_bvh,
                                                                    StockDecode<codecs::PhysicsResource>& stock_physics) {
    if (piece_render.empty() || g_skip_backdrop_drop) return nullptr;
    auto cover = std::make_unique<codecs::CoincidentTriangles>(piece_render, kBackdropTolerance);
    const auto world = [&](u32 geom) { return geom >= bvh.geom_owner.size() || bvh.geom_owner[geom] == codecs::kWorldOwned; };
    if (const Result<codecs::BvhResource>& stock = stock_bvh.get(); stock.has_value()) {
        for (const codecs::BvhTriangle& t : codecs::live_triangles(stock.value())) {
            if (world(t.geom_id) && cover->contains({t.v0, t.v1(), t.v2()})) return cover;
        }
    }
    if (const Result<codecs::PhysicsResource>& stock = stock_physics.get(); stock.has_value()) {
        for (const codecs::SolverTriangle& t : codecs::solver_triangles(stock.value())) {
            if (t.body >= physics.triangle_geom.size() || t.index >= physics.triangle_geom[t.body].size()) continue;
            if (world(physics.triangle_geom[t.body][t.index]) && cover->contains(t.corners)) return cover;
        }
    }
    return nullptr;
}

// The cache key of `res`, or nothing when the caller passed no cache or no generation for it.
std::optional<CollisionStockKey> stock_key(const model::Document& doc, const CollisionCaches& caches, const model::Resource& res) {
    const auto index = static_cast<std::size_t>(&res - doc.resources.data());
    if (caches.stock == nullptr || caches.generations.size() != doc.resources.size() || index >= doc.resources.size()) {
        return std::nullopt;
    }
    return CollisionStockKey{caches.stack, res.kind, static_cast<u64>(res.name), caches.generations[index]};
}

bool same_stock(const CollisionStockKey& a, const CollisionStockKey& b) {
    return a.stack == b.stack && a.kind == b.kind && a.name == b.name
        && (a.generation == b.generation || perf::mutant("of6-stock-cache-by-source"));
}

// The model of a collision resource and, when cached, its stock decode: the cache's for an equal key, else decoded here
// (outside the lock) and offered to the cache. Without a key the model is decoded uncached and the stock left to the caller.
template <class Model, class Stock, class DecodeModel, class DecodeStock>
CollisionStockDecodes<Model, Stock> stock_decodes(CollisionStockCache* cache, CollisionStockSlots<Model, Stock> CollisionStockCache::*slots,
                                                  const std::optional<CollisionStockKey>& key, DecodeModel decode_model,
                                                  DecodeStock decode_stock) {
    CollisionStockDecodes<Model, Stock> fresh;
    if (!key) {
        fresh.own = std::make_shared<Result<Model>>(decode_model());
        fresh.model = fresh.own;
        return fresh;
    }
    {
        std::lock_guard hold(cache->lock);
        if (cache->stack != key->stack) {
            cache->stack = key->stack;
            cache->bvh = {};
            cache->materials = {};
            cache->physics = {};
        }
        for (const auto& [held, decodes] : (cache->*slots).recent) {
            if (decodes.model != nullptr && same_stock(held, *key)) return decodes;
        }
    }
    fresh.model = std::make_shared<const Result<Model>>(decode_model());
    if (fresh.model->has_value()) fresh.stock = std::make_shared<const Result<Stock>>(decode_stock(fresh.model->value()));
    std::lock_guard hold(cache->lock);
    if (cache->stack == key->stack) {
        auto& recent = (cache->*slots).recent;
        recent[1] = std::move(recent[0]);
        recent[0] = {*key, fresh};
    }
    return fresh;
}

// Returns whether the Document holds the collision model (and so owns the three files).
bool derive_collision(AssembleCtx& ctx, const CollisionCaches& caches) {
    const model::Document& doc = ctx.doc();
    const model::Resource* bvh_res = opaque_named(doc, codecs::bvh_emitter().type_name);
    const model::Resource* mat_res = opaque_named(doc, codecs::material_types_emitter().type_name);
    const model::Resource* phys_res = opaque_named(doc, codecs::physics_emitter().type_name);
    if (bvh_res == nullptr && mat_res == nullptr && phys_res == nullptr) return false;
    const auto* bvh_body = bvh_res != nullptr ? std::get_if<model::OpaqueBody>(&bvh_res->body) : nullptr;
    const auto* mat_body = mat_res != nullptr ? std::get_if<model::OpaqueBody>(&mat_res->body) : nullptr;
    const auto* phys_body = phys_res != nullptr ? std::get_if<model::OpaqueBody>(&phys_res->body) : nullptr;
    if (bvh_body == nullptr || mat_body == nullptr || phys_body == nullptr) {
        std::string missing;
        const auto note_missing = [&](const void* body, std::string_view what) {
            if (body != nullptr) return;
            missing += missing.empty() ? "" : ", ";
            missing += what;
        };
        note_missing(bvh_body, "the raycast tree (CBVH)");
        note_missing(mat_body, "the surface table (CMaterialTypesBVH)");
        note_missing(phys_body, "the physics bodies (CPhysics)");
        ctx.report(diag(Severity::Blocking, "ASM.COLLISION.PARTIAL",
                        "This level's collision data is incomplete: it lacks " + missing + ". The three are rebuilt "
                            "together, so the editor cannot export the level's collision. Open the level again from the "
                            "game folder.",
                        "collision"));
        return true;
    }
    const auto bvh_read = stock_decodes(caches.stock, &CollisionStockCache::bvh, stock_key(doc, caches, *bvh_res),
                                        [&] { return codecs::bvh_model_from_body(*bvh_body); },
                                        [](const codecs::BvhModel& m) { return codecs::decode_bvh_resource(m.stock); });
    const auto mat_read = stock_decodes(caches.stock, &CollisionStockCache::materials, stock_key(doc, caches, *mat_res),
                                        [&] { return codecs::material_types_model_from_body(*mat_body); },
                                        [](const std::vector<u8>& bytes) { return codecs::decode_material_types_resource(bytes); });
    const auto phys_read = stock_decodes(caches.stock, &CollisionStockCache::physics, stock_key(doc, caches, *phys_res),
                                         [&] { return codecs::physics_model_from_body(*phys_body); },
                                         [](const codecs::PhysicsModel& m) { return codecs::decode_physics_resource(m.stock); });
    for (const Diagnostic& d : bvh_read.model->diagnostics()) ctx.report(d);
    for (const Diagnostic& d : mat_read.model->diagnostics()) ctx.report(d);
    for (const Diagnostic& d : phys_read.model->diagnostics()) ctx.report(d);
    if (!bvh_read.model->has_value() || !mat_read.model->has_value() || !phys_read.model->has_value()) return true;
    const std::vector<u8>&      materials = mat_read.model->value();
    const codecs::PhysicsModel& physics = phys_read.model->value();
    StockDecode<codecs::BvhResource> stock_bvh(bvh_read.stock,
                                               [&] { return codecs::decode_bvh_resource(bvh_read.model->value().stock); });
    StockDecode<codecs::MaterialTypesResource> stock_materials(mat_read.stock,
                                                               [&] { return codecs::decode_material_types_resource(materials); });
    StockDecode<codecs::PhysicsResource> stock_physics(phys_read.stock, [&] { return codecs::decode_physics_resource(physics.stock); });

    std::vector<codecs::CollisionCut> smoothing_cuts;
    for (const codecs::SmoothingCollision& s : bvh_read.model->value().smoothing) {
        const std::vector<codecs::CollisionCut> cuts = codecs::smoothing_cuts(s);
        smoothing_cuts.insert(smoothing_cuts.end(), cuts.begin(), cuts.end());
    }
    const codecs::BvhModel*         bvh = &bvh_read.model->value();
    std::optional<codecs::BvhModel> cut_copy;   // a cached model is shared, so its cuts go on a copy
    if (!smoothing_cuts.empty()) {
        codecs::BvhModel& cut = bvh_read.own != nullptr ? bvh_read.own->value() : cut_copy.emplace(*bvh);
        cut.cuts.insert(cut.cuts.end(), smoothing_cuts.begin(), smoothing_cuts.end());
        bvh = &cut;
    }
    const std::unique_ptr<codecs::CoincidentTriangles> backdrop =
        deleted_backdrop_cover(*bvh, physics, deleted_backdrop_triangles(ctx), stock_bvh, stock_physics);
    const std::optional<CollisionEdits> edits = collect_edits(ctx, *bvh);
    if (!edits) return true;
    if (!edits->any() && bvh->cuts.empty() && backdrop == nullptr) {
        const Result<codecs::BvhResource>&           bvh_stock = stock_bvh.get();
        const Result<codecs::MaterialTypesResource>& materials_stock = stock_materials.get();
        const Result<codecs::PhysicsResource>&       physics_stock = stock_physics.get();
        for (const Diagnostic& d : bvh_stock.diagnostics()) ctx.report(d);
        for (const Diagnostic& d : materials_stock.diagnostics()) ctx.report(d);
        for (const Diagnostic& d : physics_stock.diagnostics()) ctx.report(d);
        if (bvh_stock.has_value() && materials_stock.has_value() && physics_stock.has_value()) {
            emit_collision(ctx, bvh_stock.value(), materials_stock.value(), physics_stock.value(), caches.physics_only);
        }
        return true;
    }
    const std::optional<DerivedBvh> derived = derive_bvh(ctx, *bvh, *edits, backdrop.get(), stock_bvh, caches.physics_only);
    if (!derived) return true;
    const std::optional<codecs::MaterialTypesResource> derived_materials =
        derive_material_types(ctx, stock_materials, *bvh, *edits, *derived);
    // The export passes no caches, so its bakes run in derive order on this thread. Enforced rather than asserted:
    // release builds define NDEBUG.
    const unsigned bake_threads = caches.bake == nullptr ? 1u : caches.bake_threads;
    Baker baker{caches.bake};
    const std::optional<codecs::PhysicsResource> derived_physics =
        derive_physics(ctx, physics, *bvh, *edits, derived->prop_render, backdrop.get(), stock_physics, baker, bake_threads);
    if (!derived_materials || !derived_physics) return true;
    emit_collision(ctx, derived->resource, *derived_materials, *derived_physics, caches.physics_only);
    return true;
}

// The level file whose header, trailer and first solver body a movable's own file copies its settings from;
// bake_instance_body gives the body the stock per-model form.
std::optional<codecs::PhysicsResource> instance_body_template(const model::Document& doc) {
    const model::Resource* res = opaque_named(doc, codecs::physics_emitter().type_name);
    const auto* opaque = res != nullptr ? std::get_if<model::OpaqueBody>(&res->body) : nullptr;
    if (opaque == nullptr) return std::nullopt;
    Result<codecs::PhysicsModel> model = codecs::physics_model_from_body(*opaque);
    if (!model.has_value()) return std::nullopt;
    Result<codecs::PhysicsResource> file = codecs::decode_physics_resource(model.value().stock);
    if (!file.has_value()) return std::nullopt;
    const codecs::PhysicsBody* source = solver_template(file.value());
    if (source == nullptr) return std::nullopt;
    codecs::PhysicsResource out;
    out.header = file.value().header;
    out.trailer = file.value().trailer;
    out.bodies.push_back(*source);
    return out;
}

Affine identity_affine() {
    Affine a;
    for (int i = 0; i < 3; ++i) a.m[i][i] = 1.0;
    return a;
}

// Each movable_bodies() mesh ships its own CPhysicsResource under the engine's lookup name, built in model space
// from the drawing actor's collision choice and split to the stock body budget like level bodies.
void emit_movable_bodies(AssembleCtx& ctx) {
    if (g_order_faults.skip_movable_bodies) return;
    const std::vector<MovableBody> wanted = movable_bodies(ctx.doc());
    if (wanted.empty()) return;
    const std::optional<codecs::PhysicsResource> source = instance_body_template(ctx.doc());
    if (!source) {
        ctx.report(diag(Severity::Warning, "ASM.COLLISION.NO_BODY_TEMPLATE",
                        "this level ships no solver body a movable object's own collision can copy its settings from, "
                        "so movable objects are not solid to players, discs or props here",
                        "CPhysicsResourceWin10"));
        return;
    }
    const codecs::ResourceEmitter& emitter = codecs::physics_emitter();
    const Affine model_space = identity_affine();
    CollisionEdits specs;
    const auto row_of = [&ctx](ResourceId id) -> const model::MeshBody* {
        const model::Resource* r = model::find_resource(ctx.doc(), id);
        return r != nullptr ? std::get_if<model::MeshBody>(&r->body) : nullptr;
    };
    for (const MovableBody& m : wanted) {
        const std::optional<codecs::JoinedMesh> joined = codecs::near_level_joined(*m.body, row_of);
        const std::optional<GeneratedSoup> soup =
            joined ? generated_soup(ctx, specs, *m.actor, *m.drawn, model_space, joined->positions, joined->indices, {})
                   : generated_soup(ctx, specs, *m.actor, *m.drawn, model_space, m.body->positions, m.body->indices, {});
        if (!soup) continue;
        codecs::PhysicsResource file;
        file.header = instance_file_header(source->header);
        file.trailer = source->trailer;
        Result<std::vector<codecs::PhysicsBody>> bodies = bake_instance_parts(
            source->bodies.front(), soup->positions, soup->triangles, bakes::kMaxBodyTriangles, actor_reference(ctx, *m.actor));
        for (const Diagnostic& d : bodies.diagnostics()) ctx.report(d);
        if (!bodies.has_value()) continue;
        for (codecs::PhysicsBody& body : bodies.value()) {
            body.set_filter(soup->spec->filter);
            patch(body.tail, kSymbolOffset, built_body_symbol(m.name, file.bodies.size()));
            let_move(body);
            file.bodies.push_back(std::move(body));
        }
        Result<std::vector<u8>> bytes = codecs::author_physics_resource(file);
        for (const Diagnostic& d : bytes.diagnostics()) ctx.report(d);
        if (bytes.has_value()) ctx.pkg().add(emitter.type, static_cast<ResourceNameHash>(m.name), emitter.layout, bytes.value());
    }
}

class EmitCollision final : public AssemblerStage {
public:
    EmitCollision() {
        emits_.push_back(static_cast<ResourceTypeHash>(static_cast<u64>(rad_hash(kPhysicsType))));
        emits_.push_back(static_cast<ResourceTypeHash>(static_cast<u64>(rad_hash(kBvhType))));
        emits_.push_back(codecs::material_types_emitter().type);
    }

    std::string_view name() const override { return "EmitCollision"; }
    std::span<const ResourceTypeHash> emits() const override { return emits_; }
    bool writes_identity() const override { return true; }

    void emit(AssembleCtx& ctx) const override {
        const model::Document& doc = ctx.doc();
        const bool modelled = derive_collision(ctx, CollisionCaches{});
        emit_movable_bodies(ctx);

        std::size_t intents = 0;
        std::size_t meshes = 0;
        for (const model::Resource& res : doc.resources) {
            if (res.kind == model::ResourceKind::CollisionIntent) ++intents;
            if (res.kind == model::ResourceKind::Mesh) ++meshes;
        }

        // An intent this stage cannot bake is left out with a Warning, never emitted as a well-formed empty
        // body: the solver treats that as asleep and players fall through with every count still correct.
        // The export refuses only when the level asked for collision and none at all survives.
        const Severity bad_part = perf::mutant("collision-refuse") ? Severity::Blocking : Severity::Warning;
        std::size_t dropped = 0;
        for (const model::Resource& res : doc.resources) {
            if (res.kind != model::ResourceKind::CollisionIntent) continue;
            const auto* body = std::get_if<model::CollisionIntentBody>(&res.body);
            const std::string subject = std::to_string(static_cast<u64>(res.name));
            ++dropped;
            if (body == nullptr) {
                ctx.report(diag(bad_part, "ASM.COLLISION.BODY",
                                "A collision part holds no collision data, so the export left it out.", subject));
                continue;
            }
            // The one part of the intent this tree CAN check today: the channel word.
            if (!codecs::is_shipped_level_channel(body->flags_word)) {
                char word[16];
                std::snprintf(word, sizeof word, "0x%08X", body->flags_word);
                ctx.report(diag(bad_part, "ASM.COLLISION.CHANNEL",
                                "The collision part's channel word " + std::string(word)
                                    + " is not one of the five the game's own levels use.",
                                subject));
            }
            ctx.report(diag(bad_part, "ASM.COLLISION.NO_GENERATOR",
                            "A collision part could not be built (its SPhGeoFull needs pre-baked narrow-phase data that "
                            "nothing in the editor generates yet), so the export left it out. Give the props a collision "
                            "preset in Details to make them solid.",
                            subject));
        }
        const BuilderState& built = static_cast<const BuilderState&>(ctx.pkg());
        const bool any_collision = std::ranges::any_of(built.artifacts, [](const BuilderState::Artifact& a) {
            return a.type == codecs::physics_emitter().type;
        });
        if (dropped > 0 && !any_collision) {
            ctx.report(diag(Severity::Blocking, "ASM.COLLISION.NONE",
                            "The level asks for collision through " + std::to_string(dropped)
                                + " collision part(s), none could be built, and nothing else in it is solid, so players "
                                  "would fall through. Give the props a collision preset in Details, or remove the "
                                  "collision parts.",
                            "collision"));
        }

        // ★ AN AUTHORED LEVEL WITH GEOMETRY AND NO DECLARED COLLISION IS WORTH SAYING OUT LOUD.
        //   It is not an error -- 8 of 32 shipped levels carry no solver bodies -- but on a level
        //   that DOES have render geometry it is far more likely to be an omission than a choice,
        //   and silence here is how a level ships that looks right and cannot be stood on.
        if (intents == 0 && meshes > 0 && !modelled) {
            ctx.report(diag(Severity::Warning, "ASM.COLLISION.ABSENT",
                            "this level carries " + std::to_string(meshes)
                                + " mesh resource(s) and declares no CollisionIntent, so this stage "
                                  "emits NOTHING and the level ships no collision at all. Nothing "
                                  "in it will be solid",
                            "level"));
        }

        // ★★★ THIS STAGE EMITS NOTHING FOR A DOCUMENT THAT DECLARES NO COLLISION, AND THE FIRST
        //     VERSION OF IT DID THE OPPOSITE. It emitted the empty pair unconditionally, on the
        //     reasoning that the empty pair is a shape 6 shipped levels have. It is -- for levels
        //     that HAVE no collision. A stock level import carries no CollisionIntent either,
        //     because nothing in this tree imports CPhysics into the Document; so the
        //     unconditional version would have written a 72-byte empty CPhData over a level that
        //     ships 13,962,648 bytes of solver bodies, and the export would have looked complete.
        //     The rule is the mesh stage's rule: branch on CONTENT, and absent content means emit
        //     nothing. `author_empty_phdata` stays because it is proven against 540 stock files and
        //     is what a level that DECLARES no collision will ship once the Document can say so --
        //     but "the Document does not mention collision" is not that declaration.
        if (intents == 0) return;

        // Reaching here means an intent exists and every one of them was left out above, so nothing is
        // emitted for them. The spec lookup is still checked, because a missing roster row is a different
        // failure from a missing generator and the two must not be reported as one.
        const std::optional<SpecId> phys_spec =
            codecs::spec_id_of_name("SR-FMT-CPHYSICSRESOURCEWIN10");
        const std::optional<SpecId> bvh_spec = codecs::spec_id_of_name("SR-FMT-CBVHRESOURCEWIN10");
        if (!phys_spec.has_value() || !bvh_spec.has_value()) {
            ctx.report(diag(Severity::Blocking, "ASM.COLLISION.NO_SPEC",
                            "The editor cannot write this map's collision: its own file-format list lacks the entries for "
                            "the game's collision files (SR-FMT-CPHYSICSRESOURCEWIN10, SR-FMT-CBVHRESOURCEWIN10). This is "
                            "a fault in the editor's installation, not in your level; reinstall the editor or report it.",
                            "collision"));
        }
    }

private:
    std::vector<ResourceTypeHash> emits_;
};

}  // namespace

void set_collision_order_faults(const CollisionOrderFaults& faults) { g_order_faults = faults; }

u64 instance_body_name(u64 asset) noexcept { return static_cast<u64>(rad_hash_seeded(asset, "~instance_phys")); }

namespace {

Vec3 face_normal(const std::vector<Vec3>& v, const std::array<u32, 3>& t) {
    const Vec3 &a = v[t[0]], &b = v[t[1]], &c = v[t[2]];
    const double ux = b.x - a.x, uy = b.y - a.y, uz = b.z - a.z;
    const double wx = c.x - a.x, wy = c.y - a.y, wz = c.z - a.z;
    const double nx = uy * wz - uz * wy, ny = uz * wx - ux * wz, nz = ux * wy - uy * wx;
    const double len = std::sqrt(nx * nx + ny * ny + nz * nz);
    if (len == 0) return {};
    return {static_cast<f32>(nx / len), static_cast<f32>(ny / len), static_cast<f32>(nz / len)};
}

// Stock +392 rows: one per (vertex, face plane), along the plane's normal. On the stock door and box bodies every row
// is the face normal of each triangle that names it, and belongs to one vertex.
std::vector<std::array<u32, 3>> corner_rows(const bakes::PreparedGeo& g, std::vector<Vec3>& directions) {
    constexpr double kCoplanar = 0.99999;
    std::vector<std::vector<u32>> rows_at(g.vertices.size());
    std::vector<std::array<u32, 3>> rows(g.triangles.size());
    for (std::size_t t = 0; t < g.triangles.size(); ++t) {
        const Vec3 n = face_normal(g.vertices, g.triangles[t]);
        for (int k = 0; k < 3; ++k) {
            std::vector<u32>& at = rows_at[g.triangles[t][k]];
            const auto same = std::find_if(at.begin(), at.end(), [&](u32 r) {
                const Vec3& d = directions[r];
                return double{d.x} * n.x + double{d.y} * n.y + double{d.z} * n.z >= kCoplanar;
            });
            if (same != at.end()) {
                rows[t][k] = *same;
            } else {
                rows[t][k] = static_cast<u32>(directions.size());
                at.push_back(rows[t][k]);
                directions.push_back(n);
            }
        }
    }
    return rows;
}

// Merges vertices with bit-identical positions (a render mesh splits them per normal and UV; the solver's edges and
// adjacency need them shared) and drops the triangles that collapse. Kept vertices stay in input order.
void weld(std::span<const Vec3> positions, std::span<const std::array<u32, 3>> triangles, std::vector<Vec3>& out_vertices,
          std::vector<std::array<u32, 3>>& out_triangles) {
    const auto bits = [&](u32 i) {
        std::array<u32, 3> b;
        std::memcpy(b.data(), &positions[i], sizeof b);
        return b;
    };
    std::vector<bool> used(positions.size());
    for (const auto& t : triangles)
        for (u32 c : t)
            if (c < used.size()) used[c] = true;
    std::vector<u32> order;
    for (u32 i = 0; i < used.size(); ++i)
        if (used[i]) order.push_back(i);
    std::vector<u32> by_position = order;
    std::sort(by_position.begin(), by_position.end(), [&](u32 a, u32 b) { return std::pair(bits(a), a) < std::pair(bits(b), b); });
    std::vector<u32> first_at(positions.size());
    for (std::size_t i = 0; i < by_position.size(); ++i) {
        const bool repeat = i > 0 && bits(by_position[i]) == bits(by_position[i - 1]);
        first_at[by_position[i]] = repeat ? first_at[by_position[i - 1]] : by_position[i];
    }
    std::vector<u32> remap(positions.size());
    for (u32 i : order) {
        if (first_at[i] != i) {
            remap[i] = remap[first_at[i]];
        } else {
            remap[i] = static_cast<u32>(out_vertices.size());
            out_vertices.push_back(positions[i]);
        }
    }
    for (const auto& t : triangles) {
        if (t[0] >= remap.size() || t[1] >= remap.size() || t[2] >= remap.size()) continue;
        const std::array<u32, 3> w{remap[t[0]], remap[t[1]], remap[t[2]]};
        if (w[0] != w[1] && w[1] != w[2] && w[0] != w[2]) out_triangles.push_back(w);
    }
}

}  // namespace

Result<std::vector<std::array<u32, 3>>> collision_triangles(std::span<const Vec3> positions, std::span<const u32> indices,
                                                            bool mirrored, const std::string& object, const std::string& subject) {
    std::vector<std::array<u32, 3>> triangles;
    std::size_t missing = 0;
    std::size_t total = 0;
    for (std::size_t i = 0; i + 2 < indices.size(); i += 3) {
        ++total;
        std::array<u32, 3> t{indices[i], indices[i + 1], indices[i + 2]};
        if (t[0] >= positions.size() || t[1] >= positions.size() || t[2] >= positions.size()) {
            if (perf::mutant("mesh-refuse")) {
                return Result<std::vector<std::array<u32, 3>>>({diag(Severity::Blocking, "ASM.COLLISION.MESH",
                    object + " draws a model whose triangle names a vertex it does not have", subject)});
            }
            ++missing;
            continue;
        }
        if (mirrored) std::swap(t[1], t[2]);
        if (has_area(positions[t[0]], positions[t[1]], positions[t[2]])) triangles.push_back(t);
    }
    const bool none_left = triangles.empty();
    Result<std::vector<std::array<u32, 3>>> result(std::move(triangles));
    if (missing != 0 && none_left) {
        result.add(diag(Severity::Warning, "ASM.COLLISION.MESH",
                        object + " has no collision in the game: " + std::to_string(missing) + " of the "
                            + std::to_string(total) + " triangles of its model name a corner the model does not have"
                            + (missing == total ? "" : ", and the rest have no area")
                            + ", so players and discs pass through it. Re-import its model to restore it.",
                        subject));
    } else if (missing != 0) {
        result.add(diag(Severity::Warning, "ASM.COLLISION.MESH",
                        std::to_string(missing) + " of the " + std::to_string(total) + " triangles of " + object
                            + "'s model name a corner the model does not have, so they were left out of its collision "
                              "and players and discs pass through those spots. Re-import its model to restore them.",
                        subject));
    }
    return result;
}

std::optional<Vec3> follow_import_pose(const Trs& import_pose, const Trs& now, Vec3 point) {
    const std::optional<Affine> d = delta(import_pose, now);
    if (!d) return std::nullopt;
    return d->apply(point);
}

Result<std::vector<codecs::PhysicsBody>> bake_instance_parts(const codecs::PhysicsBody& settings, std::span<const Vec3> positions,
                                                             std::span<const std::array<u32, 3>> triangles,
                                                             std::size_t part_size, const std::string& object) {
    const bool refuse_bad_part = perf::mutant("instance-body-refuse");
    std::vector<codecs::PhysicsBody> bodies;
    std::vector<Diagnostic> notes;
    std::vector<Diagnostic> failures;
    std::size_t dropped = 0;
    part_size = std::max<std::size_t>(part_size, 1);
    for (std::size_t first = 0; first < triangles.size(); first += part_size) {
        const auto part = triangles.subspan(first, std::min(part_size, triangles.size() - first));
        Result<codecs::PhysicsBody> body = bake_instance_body(settings, positions, part);
        if (body.has_value()) {
            notes.insert(notes.end(), body.diagnostics().begin(), body.diagnostics().end());
            bodies.push_back(std::move(body.value()));
            continue;
        }
        if (refuse_bad_part) return Result<std::vector<codecs::PhysicsBody>>(std::vector(body.diagnostics().begin(), body.diagnostics().end()));
        ++dropped;
        failures.insert(failures.end(), body.diagnostics().begin(), body.diagnostics().end());
    }
    if (bodies.empty()) {
        if (failures.empty())
            failures.push_back(diag(Severity::Blocking, "ASM.COLLISION.INSTANCE_BODY", object + " has no collision triangles", "CPhysicsResourceWin10"));
        return Result<std::vector<codecs::PhysicsBody>>(std::move(failures));
    }
    Result<std::vector<codecs::PhysicsBody>> result(std::move(bodies));
    for (Diagnostic& d : notes) result.add(std::move(d));
    if (dropped > 0) {
        result.add(diag(Severity::Warning, "ASM.COLLISION.INSTANCE_BODY",
                        std::to_string(dropped) + " part(s) of " + object + "'s collision could not be built ("
                            + (failures.empty() ? std::string("no triangle with area") : failures.front().message)
                            + "), so players pass through those parts; the rest of it stays solid",
                        "CPhysicsResourceWin10"));
    }
    return result;
}

Result<codecs::PhysicsBody> bake_instance_body(const codecs::PhysicsBody& settings, std::span<const Vec3> positions,
                                               std::span<const std::array<u32, 3>> triangles) {
    const auto refuse_body = [](std::string message) {
        return Result<codecs::PhysicsBody>({diag(Severity::Blocking, "ASM.COLLISION.INSTANCE_BODY", std::move(message), "CPhysicsResourceWin10")});
    };
    if (settings.geo_header.size() != 648 || settings.tail.size() <= kInstanceTailWord152 + 4) {
        return refuse_body("the body a movable's collision copies its settings from has no SPhGeoFull header or tail");
    }
    std::vector<Vec3> vertices;
    std::vector<std::array<u32, 3>> welded;
    weld(positions, triangles, vertices, welded);
    if (welded.empty()) return refuse_body("a movable's collision mesh has no triangle with area");
    Result<bakes::PreparedGeo> prepared = bakes::prepare_geo(vertices, welded);
    if (!prepared.has_value()) {
        return Result<codecs::PhysicsBody>(std::vector<Diagnostic>(prepared.diagnostics().begin(), prepared.diagnostics().end()));
    }
    const bakes::PreparedGeo& g = prepared.value();
    std::vector<Vec3> directions;
    const std::vector<std::array<u32, 3>> corners =
        g_order_faults.instance_body_static_form ? std::vector<std::array<u32, 3>>{} : corner_rows(g, directions);

    codecs::PhysicsBody body;
    body.geo_flag = 1;
    body.geo_header = settings.geo_header;
    body.tail = settings.tail;
    patch(body.geo_header, 64, static_cast<u32>(g.vertices.size()));
    patch(body.geo_header, 68, static_cast<u32>(g.triangles.size()));
    patch(body.geo_header, 72, static_cast<u32>(g.edges.size()));
    for (std::size_t k = 0; k < g.kdop.size(); ++k) patch(body.geo_header, 76 + 4 * k, g.kdop[k]);
    patch(body.geo_header, 148, g.volume);
    patch(body.geo_header, 152, g.radius);
    patch(body.geo_header, 156, g.centroid);
    patch(body.geo_header, 376, g.flags);
    patch(body.tail, kInstanceTailWord152, kInstanceTail152);

    const bool tables = !g_order_faults.instance_body_static_form;
    for (const codecs::PhysicsArraySpec& spec : codecs::physics_array_specs()) {
        codecs::PhysicsArray a;
        a.desc_offset = spec.desc_offset;
        a.stride = spec.stride;
        std::vector<u8>& b = a.bytes;
        const auto put = [&b](const auto& v) {
            const auto* p = reinterpret_cast<const u8*>(&v);
            b.insert(b.end(), p, p + sizeof v);
        };
        switch (spec.desc_offset) {
            case kVertices: for (const Vec3& v : g.vertices) put(v); break;
            case kTriangles:
                for (std::size_t i = 0; i < g.triangles.size(); ++i) {
                    const auto& t = g.triangles[i];
                    const auto& e = g.triangle_edges[i];
                    const std::array<u32, 3> c = corners.empty() ? std::array<u32, 3>{bakes::kNoIndex, bakes::kNoIndex, bakes::kNoIndex} : corners[i];
                    put(std::array<u32, 13>{t[0], t[1], t[2], c[0], c[1], c[2], e[0], e[1], e[2], bakes::kNoIndex, bakes::kNoIndex, 0, 0});
                }
                break;
            case kEdges: for (const bakes::PreparedEdge& e : g.edges) put(e); break;
            case 184: if (tables) for (const Vec3& v : g.normals) put(v); break;
            case 200: if (tables) for (const Vec3& v : g.rest) put(v); break;
            case 216: for (u32 v : g.vertex_owner) put(v); break;
            case 232: for (u32 v : g.edge_owner) put(v); break;
            case 248: if (tables) for (u32 v : g.clusters) put(v); break;
            case 264: if (tables) for (u32 v : g.adjacency) put(v); break;
            case 280: if (tables) for (const auto& v : g.adj_vertices) put(v); break;
            case 296: if (tables) for (const auto& v : g.adj_edges) put(v); break;
            case 312: if (tables) for (const auto& v : g.adj_triangles) put(v); break;
            case 328: if (tables) for (const auto& v : g.adj_tets) put(v); break;
            case 344: if (tables) for (u32 v : g.set_edges) put(v); break;
            case 360: if (tables) for (const auto& v : g.set_spans) put(v); break;
            case kCorners: for (const Vec3& v : directions) put(v); break;
            case 408: if (tables) for (const auto& v : g.skin) put(v); break;
            default: break;
        }
        a.count = b.size() / spec.stride;
        patch(body.geo_header, spec.desc_offset + 8, a.count);
        body.arrays.push_back(std::move(a));
    }
    return body;
}

bool generated_level_body(const codecs::PhysicsResource& level, const codecs::PhysicsBody& body) {
    const codecs::PhysicsBody* source = solver_template(level);
    if (source == nullptr) return false;
    const std::string base = generated_base(*source);
    const u64         symbol = symbol_of(body);
    // fresh_symbol numbers from the count of the bodies before it, taken ones skipped
    for (std::size_t n = 0; n < 2 * level.bodies.size() + 2; ++n) {
        if (static_cast<u64>(rad_hash(base + std::to_string(n))) == symbol) return true;
    }
    return false;
}

u64 built_body_symbol(u64 file_name, std::size_t body) {
    return static_cast<u64>(rad_hash(std::to_string(file_name) + "/body/" + std::to_string(body)));
}

void let_move(codecs::PhysicsBody& body) {
    codecs::BodyFilter filter = body.filter();
    if ((filter.flags & codecs::kChannelBitStatic) == 0) return;   // words the maker typed for a loose body
    constexpr u32 kRays = codecs::kTypeTouchRay | codecs::kTypeBullet;
    const bool stops_rays = codecs::custom_collision_spec(filter).raycast;
    filter.flags = (codecs::kChannelPropAsset & ~kChosenBits) | (filter.flags & kChosenBits);
    if (filter.type_mask == 0) filter.type_mask = kDoorsType;
    if (filter.exclusion == codecs::kExclusionPlayers) {
        filter.exclusion = codecs::kExclusionPlayersPassMoving;
    } else if ((filter.exclusion & codecs::kExclusionWhitelist) == 0) {
        filter.exclusion |= kDoorsType;
    } else if (stops_rays && (filter.exclusion & kRays) == 0) {
        filter.exclusion |= kRays;   // a fixed one stops them through the raycast tree, which a moving body isn't in
    }
    for (const TailWord& w : kDoorSettings) patch(body.tail, w.offset, w.word);
    body.set_filter(filter);
    f32 mass = 0, volume = 0;
    std::memcpy(&mass, body.tail.data() + kMassOffset, sizeof mass);
    std::memcpy(&volume, body.geo_header.data() + kVolumeInGeo, sizeof volume);
    if (volume != 0) patch(body.tail, kDensityOffset, mass / volume);
}

std::vector<u8> instance_file_header(std::span<const u8> level_header) {
    std::vector<u8> header(level_header.begin(), level_header.end());
    if (header.size() < kZoneExtentOffset + 12) return header;
    patch(header, kFromLevelOffset, u32{0});
    for (std::size_t k = 0; k < 3; ++k) patch(header, kZoneExtentOffset + 4 * k, kInstanceZoneExtent);
    return header;
}

std::vector<MovableBody> movable_bodies(const model::Document& doc) {
    static const CsNameHash drawn_system = codecs::system_of_type("CInstanceModelCRWin10");
    static const std::optional<FieldId> asset_field = codecs::record_field_id(drawn_system, "asset");
    std::vector<MovableBody> out;
    if (!asset_field) return out;
    std::unordered_map<u64, const model::MeshBody*> meshes;
    for (const model::Resource& res : doc.resources) {
        const auto* mesh = std::get_if<model::MeshBody>(&res.body);
        if (res.kind == model::ResourceKind::Mesh && mesh != nullptr) meshes.emplace(static_cast<u64>(res.name), mesh);
    }
    std::unordered_set<u64> decided;
    for (const model::Actor* actor : model::actors_in_canonical_order(doc)) {
        if (!takes_body_from_model(*actor)) continue;
        for (const model::ComponentInstance& comp : actor->components) {
            if (comp.system != drawn_system) continue;
            for (const auto& [field, value] : comp.fields) {
                const Symbol64* asset = field == *asset_field ? std::get_if<Symbol64>(&value.v) : nullptr;
                const auto mesh = asset != nullptr ? meshes.find(static_cast<u64>(*asset)) : meshes.end();
                if (mesh == meshes.end() || !decided.insert(mesh->first).second) continue;
                const std::optional<codecs::CollisionPresetSpec> spec = codecs::chosen_collision_spec(comp);
                if (spec && !spec->solver) continue;
                out.push_back({mesh->first, instance_body_name(mesh->first), actor, &comp, mesh->second});
            }
        }
    }
    return out;
}

void set_skip_backdrop_drop(bool skip) noexcept { g_skip_backdrop_drop = skip; }

std::unique_ptr<AssemblerStage> make_collision_stage() {
    return std::make_unique<EmitCollision>();
}

Result<codecs::PhysicsBody> rebake_level_body(const codecs::PhysicsBody& body) {
    const codecs::PhysicsArray* faces = array_at(body, kTriangles);
    const std::vector<u32> world(faces != nullptr ? faces->count : 0, codecs::kWorldOwned);
    Result<std::vector<Piece>> pieces = level_pieces(body, world, [](u32 geom) { return geom; });
    if (!pieces.has_value()) {
        return Result<codecs::PhysicsBody>(std::vector<Diagnostic>(pieces.diagnostics().begin(), pieces.diagnostics().end()));
    }
    Baker uncached;
    return bake_level_body(uncached, body, pieces.value(), RuntimeTables::Carry);
}

CollisionStockCache& collision_stock_cache() {
    static CollisionStockCache cache;
    return cache;
}

CollisionBakeMemo& collision_bake_memo() {
    static CollisionBakeMemo memo;
    return memo;
}

std::size_t collision_bake_memo_bytes() {
    CollisionBakeMemo& memo = collision_bake_memo();
    std::lock_guard hold(memo.lock);
    return memo.bytes;
}

ShippedCollision shipped_collision(const model::Document& doc, std::span<const codecs::Triangle> removed_backdrop,
                                   const CollisionCaches& caches) {
    BuilderState builder;
    CtxState     ctx(doc, builder);
    ctx.deleted_backdrop = removed_backdrop;
    ShippedCollision out;
    out.modelled = derive_collision(ctx, caches);
    if (!out.modelled) return out;
    const BuilderState::Artifact* physics = nullptr;
    for (const BuilderState::Artifact& a : builder.artifacts)
        if (a.type == codecs::physics_emitter().type) physics = &a;
    Result<codecs::PhysicsResource> decoded =
        physics != nullptr ? codecs::decode_physics_resource(physics->bytes) : Result<codecs::PhysicsResource>(std::vector<Diagnostic>{});
    if (physics == nullptr || !decoded.has_value()) {
        for (const Diagnostic& d : ctx.diagnostics)
            if (d.severity == Severity::Blocking) out.refusals.push_back(d);
        for (const Diagnostic& d : decoded.diagnostics()) out.refusals.push_back(d);
        if (out.refusals.empty()) out.refusals.push_back(diag(Severity::Blocking, "ASM.COLLISION.NONE", "the export emits no CPhysics", "collision"));
        return out;
    }
    for (const codecs::SolverTriangle& t : codecs::solver_triangles(decoded.value())) {
        out.solver.push_back(t.corners);
        out.filters.push_back(t.filter);
    }
    return out;
}

}  // namespace echo
