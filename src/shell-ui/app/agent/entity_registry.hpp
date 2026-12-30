#pragma once
// The entity registry: one adapter per kind of thing in a level, each exposing the fields
// its editor shows as typed descriptors. `find` and `describe` read through it; set_fields writes through the same
// descriptors (the write hook). FROZEN: adapters, find and the set_fields packet build against this.
#include <array>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "agent/json_util.hpp"
#include "agent/scene_index.hpp"
#include "agent/where.hpp"

namespace echo::ui {
class EditorController;
}
namespace echo::render {
class LiveScene;
}

namespace echo::agent {

struct HueHistogram;
struct OpContext;

// hue in degrees [0, 360), sat and val in [0, 1].
struct ColourHsv {
    f32 hue{}, sat{}, val{};
};
struct ColourFilter {
    f32 hue_lo{}, hue_hi{360.0f};   // degrees; lo > hi wraps through 0
    f32 min_sat{0.25f}, min_val{0.1f};
    bool matches(const ColourHsv& c) const noexcept {
        if (c.sat < min_sat || c.val < min_val) return false;
        return hue_lo <= hue_hi ? c.hue >= hue_lo && c.hue <= hue_hi : c.hue >= hue_lo || c.hue <= hue_hi;
    }
};

enum class FieldType : u8 { Number, Bool, Enum, Colour, Vec3, Ref, Text };
inline constexpr std::string_view kFieldTypeNames[] = {"number", "bool", "enum", "colour", "vec3", "ref", "text"};
inline std::string_view field_type_name(FieldType t) noexcept { return kFieldTypeNames[static_cast<std::size_t>(t)]; }

struct FieldDescriptor {
    KeyText                            label;   // the key find, describe and set_fields take; unique within an entity
    FieldType                          type{};
    std::string                        units;   // "m", "deg", "%"; a colour's stored space: "linear" or "srgb"
    std::optional<std::pair<double, double>> range;
    std::vector<std::string>           items;   // Enum: the item labels
    bool                               editable{};
    std::string                        why_readonly;   // when !editable: the reason code or the card's own text
    bool                               computed{};     // derived on demand (pixels.*): read only when filtered or asked for
    bool                               nullable{};     // set_fields takes null: back to the default (the override erased)
    std::vector<KeyText>               aliases;        // other names find, filters and set_fields take for it (panel labels)
};

// One thing a kind enumerates. `id` plus `sub` is what the edit ops take: an actor handle plus the card title for a
// component, the l: handle from find or create for a light, "mat:<hex>" plus the input symbol for a texture slot.
struct Entity {
    KeyText             id;
    KeyText             sub;
    std::optional<Vec3> pos;           // kinds placed in the world
    std::optional<u16>  region;        // the snapshot region index
    std::string         unreachable;   // a reason code when nothing in the editor can change it
    std::string         why;
    std::array<u64, 3>  key{};         // adapter-private (row index, actor id, symbol)
};

struct FieldRead {
    Json                                value;    // null: no value
    std::optional<std::array<f32, 3>>   linear;   // a colour field's linear rgb
    std::shared_ptr<const HueHistogram> pixels;   // a computed pixel field's texel histogram
};

struct CollisionPieces;

// Where a `find` looks: the actors its `where` matches, and the spatial part of it for placed kinds that are not
// actors. `shell` is null when there is no controller (the pure tests).
struct EntityScope {
    const ui::EditorController*  shell{};
    const SceneSnapshot*         snap{};
    const render::LiveScene*     live{};        // the viewport's scene for computed geometry reads; null off the main thread
    Where                        where;
    std::vector<Region>          regions;       // the regions `where` names
    std::unordered_map<u32, u16> actors;        // ActorId value -> region, for the actors `where` matches
    bool                         actor_terms{};  // `where` has terms only an actor can match (names, kinds, material...)
    bool unscoped{true};                         // no `where`: everything is in scope
    ColourFilter coverage_colour;                // what pixels.coverage measures; find sets it from its colour filter
    // Set by find: a computed read that misses its cache queues for EntityAdapter::decode_queued instead of decoding.
    bool queue_pixels{};
    // The collision listing a worker captured for this find; null: the collision kind reads it through `shell`.
    std::shared_ptr<const CollisionPieces> collision;
    // bake_stale_json's answer captured on the main thread; unset: computed from `shell`.
    std::optional<Json> bake_stale;
    bool has_actor(ActorId id) const noexcept { return actors.contains(static_cast<u32>(id)); }
    // A point is in scope when it is inside every spatial term. Never, when `where` has actor-only terms.
    bool has_point(Vec3) const noexcept;
    std::string region_name(u16 region) const;
};
// Whether the bake is stale for `scope`: its captured bake_stale, else the controller's bake delta; null when unknown.
Json bake_stale_json(const EntityScope& scope);
// E_ARGS on a malformed `where`, E_TARGET_UNKNOWN naming a term the snapshot does not hold (Regions::why included).
// `live` (the viewport's scene, main thread) lets `intersects_box` test drawn triangles and group_by "source" name meshes.
Result<EntityScope> entity_scope(const ui::EditorController*, const SceneSnapshot&, const Json& where, const render::LiveScene* live = nullptr);

class EntityAdapter {
public:
    virtual ~EntityAdapter() = default;
    virtual std::string_view kind() const = 0;
    virtual std::string_view summary() const = 0;
    // The fields every entity of the kind has. A kind whose entities carry their own fields (component cards,
    // materials) returns the shared ones and says so through fields_vary().
    virtual std::vector<FieldDescriptor> kind_fields() const = 0;
    virtual bool fields_vary() const { return false; }
    // A fields_vary() kind whose per-entity fields are never editable needs no "*" write path.
    virtual bool entity_fields_read_only() const { return false; }
    // The entities in scope, in a stable order; `emit` returns false to stop early.
    virtual void enumerate(const EntityScope&, const std::function<bool(Entity&&)>& emit) const = 0;
    // Why the last enumerate could not list the kind, in the words the editor shows the user; empty when it listed.
    // find refuses with it (E_LISTING_FAILED) when the kind is named, and reports it under "errors" otherwise.
    virtual std::string listing_error() const { return {}; }
    // listing_error for one find; a kind whose listing travels in the scope answers from it.
    virtual std::string listing_error(const EntityScope&) const { return listing_error(); }
    virtual std::vector<FieldDescriptor> fields(const EntityScope&, const Entity&) const { return kind_fields(); }
    virtual FieldRead read(const EntityScope&, const Entity&, const FieldDescriptor&) const = 0;
    // The entity an edit op names; the default enumerates an unscoped walk.
    virtual std::optional<Entity> resolve(const EntityScope&, std::string_view id, std::string_view sub) const;
    // set_fields' hook: `fields` is {label: value} in the descriptor's units, checked against fields(). Declared for
    // the set_fields packet; the default refuses E_NOT_IMPLEMENTED.
    virtual Status write(OpContext&, const Entity&, const Json& fields) const;
    // Kinds whose computed fields decode textures: queues_pixels() is true, and decode_queued decodes what reads queued
    // under scope.queue_pixels (in parallel, starting none after `deadline`) into the cache later reads hit.
    virtual bool queues_pixels() const { return false; }
    struct PixelProgress {
        std::size_t queued{}, decoded{}, failed{}, left{};
    };
    virtual PixelProgress decode_queued(const EntityScope&, std::chrono::steady_clock::time_point) const { return {}; }
    // The labels write() handles; "*" covers every per-entity field of a fields_vary() kind. write_gaps checks every
    // editable descriptor against it.
    virtual std::vector<std::string_view> written_labels() const { return {}; }
};

void                                register_entity_adapter(std::unique_ptr<EntityAdapter>);
std::span<const EntityAdapter* const> entity_adapters();
const EntityAdapter*                find_entity_adapter(std::string_view kind);
// What the registry cannot enumerate yet: {kind, why}.
std::span<const std::pair<std::string_view, std::string_view>> not_covered_kinds();

// `find` {kinds?, where?, filters?, fields?, max?, pixels?, cursor?, summary?, group_by?, to_file?, except?, and?, or?} over `adapters` (all registered when empty). Not thread-safe:
// adapters read the controller.
Result<Json> find_entities(const EntityScope&, const Json& args, std::span<const EntityAdapter* const> adapters = {});
// `describe` {kind} | {id, sub?}.
Result<Json> describe_entities(const EntityScope&, const Json& args, std::span<const EntityAdapter* const> adapters = {});
// The colour-typed descriptors of up to `max_entities` in scope whose read carries neither a colour nor pixels, as
// "kind/label": a colour find could not see them.
std::vector<std::string> unfilterable_colour_fields(const EntityAdapter&, const EntityScope&, std::size_t max_entities = 64);
// set_fields' check of `fields` ({label: value}; keys starting with '$' are write options, not fields) against an
// entity's descriptors, before anything is written: E_FIELD_UNKNOWN; a read-only field refuses with the code its
// reason starts with ("E_TEAM_INDEX: ...", "PARTICLE.NO_INPUT: ..."), else E_FIELD_READONLY; E_FIELD_TYPE,
// E_FIELD_RANGE, E_FIELD_ENUM. A null value passes for a nullable descriptor.
Status check_field_writes(std::span<const FieldDescriptor>, const Json& fields);
// A label as find's `fields` and filters take it (a label, a glob, or a typed wildcard such as "*colour*") names `d`.
bool field_label_matches(std::string_view pattern, const FieldDescriptor& d);
// Registry consistency: editable descriptors no write path handles, as "kind/label" ("kind/*" for a fields_vary kind).
std::vector<std::string> write_gaps(std::span<const EntityAdapter* const> adapters = {});

// Must-fail switch for agent_parity_tests: the quest entity lets pc_level and quest_level both go off.
inline bool g_mutant_quest_targets_unchecked = false;

}  // namespace echo::agent
