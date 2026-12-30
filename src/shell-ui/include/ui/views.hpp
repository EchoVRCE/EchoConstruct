#pragma once

// The view models. Toolkit-free: they turn a Document into the rows and the parent/child structure
// a tree control and a property grid need, and they know nothing about windows.
//
// ★ PERFORMANCE IS PART OF THE SHAPE, NOT A LATER PASS. The previous editor died partly of 1–2 s
//   frames, and the two things that get a level-sized document there are per-node allocation and
//   linear scans. So the hierarchy is a COMPRESSED ADJACENCY (one index array plus one child array,
//   built in two linear passes, zero per-node allocation) and the tree control materialises a node
//   only when the user expands its parent. Opening a 1,459-actor map costs one pass over the
//   actors and one insert per ROOT.

#include <array>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <echo/document-model/validate.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/scene_delta.hpp>
#include <ui/names.hpp>

namespace echo::ui {

// Parent -> children over model::Document::actors, addressed by actor INDEX. Siblings are in canonical
// order, ties broken by document order.
class HierarchyModel {
public:
    static constexpr u32 kInvalid = 0xFFFFFFFFu;
    enum class Update : u8 { Unchanged, Updated, Rebuilt };

    void rebuild(const model::Document&);
    // Brings the tree up to date with `doc` after one delta batch, equal to rebuild(doc). The cost is the
    // actors the batch names plus, when the actor set or a parent changed, one pass over the index arrays;
    // it reads no actor the batch does not name. A Reset, a batch naming more than an eighth of the
    // actors, or deltas that disagree with `doc` rebuild instead.
    Update apply(std::span<const model::SceneDelta>, const model::Document& doc);
    void clear();
    bool operator==(const HierarchyModel&) const;   // the tree and its lookups; scratch excluded

    std::span<const u32> roots() const noexcept { return roots_; }
    std::span<const u32> children(u32 actor_index) const noexcept;
    std::size_t          size() const noexcept { return child_begin_.empty() ? 0 : child_begin_.size() - 1; }
    u32                  index_of(ActorId) const noexcept;
    std::size_t          max_depth() const noexcept { return max_depth_; }

private:
    bool sibling_less(const model::Document&, u32 a, u32 b) const noexcept;
    void insert_sibling(const model::Document&, u32 parent, u32 child, std::vector<u32>& cursor);
    void set_depth(u32 actor, u32 depth);
    void index_depths();
    bool redepth(std::span<const u32> seeds);
    void forget_missing(u32 id);
    void note_missing(u32 id, u32 missing_parent);

    std::vector<u32>              roots_;
    std::vector<u32>              child_begin_;   // size actors+1, a prefix sum
    std::vector<u32>              child_pool_;    // every child index, grouped by parent
    std::unordered_map<u32, u32>  by_id_;
    std::size_t                   max_depth_{};
    // Per actor index, so an apply reads no actor the batch does not name.
    std::vector<u32>              ids_;
    std::vector<u32>              parent_of_;     // kInvalid for a root
    std::vector<decltype(model::Actor::nodeid)> nodeid_;   // the canonical sibling key
    std::vector<u32>              depth_;         // 1 for a root; 0 when no root reaches it (a parent cycle)
    std::vector<u32>              depth_count_;   // actors per depth, so max_depth_ survives removals
    // A root whose parent id names no actor, by its id, and the reverse: who waits for that parent to enter.
    std::unordered_map<u32, u32>               missing_parent_;
    std::unordered_map<u32, std::vector<u32>>  waiting_for_;
    // Reused by apply so a steady edit stream allocates nothing level-sized.
    std::vector<u32> remap_, scratch_ids_, scratch_parent_, scratch_depth_, scratch_begin_, scratch_pool_,
                     scratch_cursor_, scratch_roots_;
    std::vector<decltype(model::Actor::nodeid)> scratch_nodeid_;
};

// ★ Where an actor's label came from. A stock archive carries rad_hash(name), never the name, so a
//   readable label is RECOVERED from the symbol pool or it does not exist. Publishing the source
//   with the label is what keeps "1,459 actors, 2 of them named" from reading as 1,459 named ones.
enum class LabelSource : u8 {
    Authored,    // the Document carries a name the editor itself set
    Nodeid,      // rad_hash(name) resolved directly
    NameSymbol,  // the actor's sparse second name symbol resolved
    Prefab,      // only the prefab it was instanced from resolved; the hash is kept alongside
    Hash,        // nothing resolved — the nodeid, in hex
    Minted,      // a kit copy (FWR-113): its kit's and member's real names
};

struct ActorLabel {
    std::string text;
    LabelSource source{LabelSource::Hash};
};

ActorLabel  actor_label_of(const model::Actor&, const NameTable&);
std::string actor_label(const model::Actor&, const NameTable&);
// What a copy of an actor with no name of its own is named after: its recovered name without any
// path, or empty when nothing resolved (the copy then falls back to its source's nodeid).
std::string copy_name_base(const model::Actor&, const NameTable&);
// How the script panels name an object a graph runs on: the level's script host is the game-rules
// object, so it reads "Level rules (<its Hierarchy label>)".
std::string script_object_label(std::string object_label, bool level_host);
// Labels shared by 2+ entries read apart, as same-named lights do: "Crate (2 of 3, at 12, 0, -4)", ranked in list
// order, `at[i]` the place of entry i. Unique labels stay as they are.
void rank_same_named(std::vector<std::string>& labels, std::span<const Vec3> at);
class ActorOutline;
class EditorController;
// "actor <nodeid>" in a message (the assembler's name for an unnamed object) becomes the object's
// Hierarchy label, so the reader knows which row to look for.
std::string name_actors_in(std::string message, const model::Document&, const ActorOutline&);
std::string component_label(const model::ComponentInstance&, const NameTable&);

// Only ~3% of stock actors have a recovered name, so the rest are named after the model they draw, in plain words
// (ui/object_names.hpp), or else by what their components make them ("Script 14", "Prop 12 (3)" for the third copy of
// the twelfth model nobody knows the name of). No label contains a hash or an engine name.
enum class ActorKind : u8 {
    Point, Group, StaticMesh, Prop, Model, AnimatedModel, Effect, Script, Event, List, Disc, Camera,
    GrabPoint, UiPanel, Platform, LodRegion, Team, Gameplay, Count
};
inline constexpr std::size_t kActorKindCount = static_cast<std::size_t>(ActorKind::Count);

std::string_view actor_kind_name(ActorKind) noexcept;     // "Static prop"
std::string_view actor_kind_folder(ActorKind) noexcept;   // "Static props"
std::string_view actor_kind_key(ActorKind) noexcept;      // "static_mesh": its tooltip is ui_text "kind.static_mesh"
ActorKind        actor_kind_of(const model::Actor&, bool has_children) noexcept;
// The model asset symbol the actor draws, 0 when it draws none.
u64 actor_model_asset(const model::Actor&) noexcept;

// The same two for a pass over many objects: what a component type says is looked up once a pass.
class ActorReader {
public:
    ActorReader();
    ~ActorReader();
    ActorKind kind(const model::Actor&, bool has_children);
    u64       model_asset(const model::Actor&);

private:
    struct Known;
    std::unique_ptr<Known> known_;
};

// Project-only display names the user typed, keyed by nodeid (see EditorController::rename_actor).
using EditorLabels = std::unordered_map<u64, std::string>;

// The Hierarchy's eye and lock, keyed by ActorId value. Editor-only view state, like Unity's scene
// visibility and pickability: saved beside the project (ui/view_hide.hpp), never in the document or the export.
struct ActorVisibility {
    std::unordered_set<u32> hidden;        // the actors the eye turned off
    std::unordered_set<u32> isolated;      // hidden by Isolate, without their descendants; leaving isolate clears it
    std::unordered_set<u32> hidden_tree;   // `hidden` and every descendant, plus `isolated`: what the viewport hides
    std::unordered_set<u32> locked;
    std::unordered_set<u32> hidden_lights;   // LightId values: their markers are not drawn; the light still shines
    std::unordered_set<u32> locked_lights;
    u64                     generation{};  // bumped by every change, so the viewport re-sends the sets only then

    void clear() {
        hidden.clear();
        isolated.clear();
        hidden_tree.clear();
        locked.clear();
        hidden_lights.clear();
        locked_lights.clear();
        ++generation;
    }
};

struct OutlineEntry {
    std::string label;             // what every panel shows; never hex-only
    ActorKind   kind{ActorKind::Point};
    u32         mesh_group{};      // 1-based among this kind's distinct model assets; 0 = none
    bool        recovered{};       // a recovered or authored engine name
    bool        renamed{};         // an editor label the user typed
    std::string asset_name;        // the recovered name of its model asset; empty when none resolves
    std::string game_name;         // for one with no name of its own: the game's name for the model, effect or script it is called after

    bool operator==(const OutlineEntry&) const = default;
};

class ActorOutline {
public:
    void rebuild(const model::Document&, const NameTable&, const HierarchyModel&, const EditorLabels&, model::LevelMode mode);
    // Brings the outline up to date after one delta batch. Moves that left the hierarchy as it was
    // change no kind, group or label, so they leave every row as it is; any other batch rebuilds.
    // True when the rows may have changed.
    bool apply(std::span<const model::SceneDelta>, bool hierarchy_changed, const model::Document&, const NameTable&,
               const HierarchyModel&, const EditorLabels&, model::LevelMode mode);
    // The Hierarchy's outline of the controller's document: its session's names and tree, the user's renames and
    // the validation mode. Every outline of an edited document is built through these two, the Hierarchy's own
    // included, so no panel can pick other inputs and drift off the Hierarchy's rows (PT-P7B-AUDIT2 R3-1).
    void rebuild_for(const EditorController&);
    bool apply_for(const EditorController&, std::span<const model::SceneDelta>, bool hierarchy_changed);
    bool operator==(const ActorOutline&) const = default;

    std::size_t         size() const noexcept { return entries_.size(); }
    const OutlineEntry& operator[](u32 actor_index) const { return entries_[actor_index]; }
    // Root actors ordered for the grouped view: by kind, then mesh group, named before generated.
    std::span<const u32> grouped_roots() const noexcept { return grouped_roots_; }
    u32 roots_of_kind(ActorKind k) const noexcept { return roots_per_kind_[static_cast<std::size_t>(k)]; }
    u32 actors_of_kind(ActorKind k) const noexcept { return actors_per_kind_[static_cast<std::size_t>(k)]; }
    // The recovered name of a mesh group's model asset; empty when it does not resolve.
    std::string_view group_asset_name(ActorKind, u32 mesh_group) const noexcept;
    u32 roots_in_group(ActorKind, u32 mesh_group) const noexcept;

private:
    std::vector<OutlineEntry>                 entries_;
    std::vector<u32>                          grouped_roots_;
    std::array<u32, kActorKindCount>          roots_per_kind_{};
    std::array<u32, kActorKindCount>          actors_per_kind_{};
    std::unordered_map<u64, u32>              roots_per_group_;   // (kind << 32 | group) -> roots
    std::unordered_map<u64, std::string>      group_asset_names_;   // (kind << 32 | group) -> asset name
};

// One visible line of the Hierarchy. The tree control draws exactly these through a clipper, so a
// frame costs the rows on screen whatever the level size.
struct OutlineRow {
    enum class Type : u8 { KindFolder, MeshFolder, Actor };
    Type      type{Type::Actor};
    u8        depth{};
    ActorKind kind{ActorKind::Point};
    u32       value{};    // Actor: actor index; MeshFolder: mesh group; KindFolder: unused
    u32       count{};    // folders: roots inside; actors: children
};

struct OutlineView {
    std::string                  search;           // case-insensitive, on label and kind name
    u32                          hidden_kinds{};   // bit per ActorKind the type filter hides
    bool                         group_by_kind{true};
    std::unordered_set<u64>      open_folders;     // folder_key()
    std::unordered_set<u32>      open_actors;      // ActorId values
    bool                         narrowed{};       // a Scene preset or material filter prunes the flat list (scene_presets.cpp)

    bool filtering() const noexcept { return !search.empty() || hidden_kinds != 0 || narrowed; }
};

u64 folder_key(ActorKind, u32 mesh_group) noexcept;
// Each model made for some objects alone (an own material, a cut) -> the model it was made from. They go by its name.
std::unordered_map<u64, u64> model_families(const model::Document&);
// Filtering flattens to the matching actors; otherwise the grouped (or plain) tree, open folders
// and open actors expanded. O(visible tree) without a filter, O(actors) with one.
void flatten_outline(const ActorOutline&, const HierarchyModel&, const model::Document&,
                     const OutlineView&, std::vector<OutlineRow>& out);
bool contains_ignore_case(std::string_view haystack, std::string_view needle) noexcept;

// The title of its card in Details ("Static model"); without one, the engine type spaced for reading.
std::string component_display_name(const model::ComponentInstance&);

// Euler angles in degrees, applied Y (yaw) then X (pitch) then Z (roll) as Unity does.
Vec3 euler_degrees_of(const Quat&) noexcept;
Quat quat_from_euler_degrees(const Vec3&) noexcept;

// ── The property grid ───────────────────────────────────────────────────────────────────────────
enum class RowKind : u8 { Header, Transform, Field, Look };

struct InspectorRow {
    RowKind             kind{RowKind::Field};
    std::string         label;
    std::string         value;
    FieldId             field{};
    registry::ValueKind value_kind{registry::ValueKind::U32};
    bool                editable{false};
    bool                named{false};   // false => we have no name for this field: shown as raw
    bool                advanced{false};   // engine identity: shown only under "Show advanced"
};

std::vector<InspectorRow> inspect_actor(const model::Actor&, const NameTable&);
std::vector<InspectorRow> inspect_component(const model::ComponentInstance&, const NameTable&);

// ── The level's LOOK ────────────────────────────────────────────────────────────────────────────
//
// `CGFullScreenEffectSettings` — exposure, the tone curve, fog, bloom, screen tint, saturation,
// vignette and the outline channels — presented as property-grid rows like anything else, because
// that is what "editable like any other property" has to mean.
//
// ★ THE BYTES ARE DECODED AND RE-ENCODED BY `renderer/look_constants`, WHICH IS THE POINT. That
//   module maps 340 of the resource's 1,416 bytes and preserves the rest BY NEVER WRITING THEM.
//   Reaching into the blob at an offset from here would be a second seat for the layout AND would
//   lose that mechanism, so no offset appears in this file.
//
// A row whose label starts "(" is informational: it is not a field and is not editable.
// The fog ramps are asset references, shown by the asset's name in `names` (or None), never as a number.
std::vector<InspectorRow> inspect_look(std::span<const u8> raw, const NameTable* names = nullptr);

// Applies `text` to the look row named `label` and returns the WHOLE re-encoded body, which is what
// `set_resource_body` takes. False leaves `out` untouched and puts the reason in `error`: the bytes
// did not decode, no row carries that label, or the text does not parse as that row's type. A look
// field is not silently zeroed because the user typed a stray character.
bool edit_look(std::span<const u8> raw, std::string_view label, const std::string& text,
               std::vector<u8>& out, std::string& error, const NameTable* names = nullptr);

// The look row the light card's Fog density slider edits: CFogParams density, one value for the level.
inline constexpr std::string_view kLookFogDensity = "fog.density";

// The layout spec behind a component instance, and whether it is LOCKED. This is a LAYOUT fact, not
// a per-field semantic one, and the caller shows it as such: this project does not yet hold a
// per-field LOCK, and badging one would be a claim we cannot support.
struct LayoutBadge {
    std::string spec;      // "SR-FMT-…", empty when the type has no layout at all
    bool        locked{false};
    std::string type_name;
};
LayoutBadge layout_badge(const model::ComponentInstance&);

// ── Values ──────────────────────────────────────────────────────────────────────────────────────
std::string format_value(const model::FieldValue&, const NameTable&);
// Parses text back into a value of the SAME kind. Returns false and leaves `out` untouched when the
// text does not parse — a field is not silently zeroed because the user typed a stray character.
// A Sym also takes the name it is shown by (FWR-105): a name `names` knows, or an "unnamed <kind> #n" handle, so
// every Sym field reads back what it shows. A name no source knows is refused, never hashed into a reference to
// nothing.
bool parse_value(registry::ValueKind, const std::string& text, model::FieldValue& out,
                 const NameTable* names = nullptr);
bool value_is_editable(registry::ValueKind) noexcept;

std::string format_trs(const Trs&);
bool        parse_vec3(const std::string& text, Vec3& out);

}  // namespace echo::ui
