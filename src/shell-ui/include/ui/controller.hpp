#pragma once
#include <ui/gamemode_parts.hpp>
#include <ui/audio_parts.hpp>
#include <ui/inspect.hpp>

// The editor's one entry point for every user action. Framework-free: the ImGui panels, --selftest
// and --bench all drive this class, so a check that passes headless exercises the path a click takes.

#include <array>
#include <chrono>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <echo/persistence/stock_kiosks.hpp>
#include <echo/persistence/mode_checklist.hpp>
#include <echo/persistence/inherited.hpp>
#include <echo/bakes/colour_sources.hpp>
#include <echo/codecs/collision_slabs.hpp>
#include <echo/codecs/material_author.hpp>
#include <echo/codecs/material_convert.hpp>
#include <echo/codecs/material_params.hpp>
#include <echo/codecs/physics_resource.hpp>
#include <echo/codecs/volumetric_lights.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/document-model/scene_delta.hpp>
#include <echo/document-model/scene_lights.hpp>
#include <echo/document-model/validate.hpp>
#include <echo/importers/model_import.hpp>
#include <ui/content_stamp.hpp>
#include <ui/publish_info.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/importers/resource_catalog.hpp>
#include <echo/importers/shape_key_clash.hpp>
#include <echo/importers/texture_import.hpp>
#include <echo/importers/texture_tint.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/inherited.hpp>
#include <echo/persistence/kit_insert.hpp>
#include <echo/foundation/hex_key.hpp>
#include <ui/object_glow.hpp>
#include <ui/physics_stock.hpp>
#include <ui/project_assets.hpp>
#include <ui/map_files.hpp>
#include <ui/session.hpp>
#include <ui/split_job.hpp>

namespace echo::bakes {
struct ProbeSet;
}

namespace echo::importers {
struct DecodedMip;
}

namespace echo::render {
struct TextureProvider;
struct MeshProvider;
}

namespace echo::codecs {
struct ActorCollision;
struct SceneResource;
struct StaticInstanceResource;
struct MaterialFamily;
struct MaterialResource;
class RestModels;
}

namespace echo::shell {
class ClipboardData;   // ui/clipboard_data.hpp
}

namespace echo::ui {
struct OwnPiece;   // ui/own_piece.hpp

struct EditorSidecars;
struct SlotIndex;   // controller_materials.cpp: one slot read's actor, resource and table lookups
struct SlotGate;    // controller_materials.cpp: what one (model, slot) asks of a catalog material

struct StockRulesFile;
class QuestLibrary;

using model::DeltaKind;
using model::SceneDelta;
using Transform = Trs;   // an actor's WORLD transform (A13); never composed through the parent chain

// `other` carried by the move that took `start` to `now`: the drag's follow rule, so a gizmo moving
// several roots about one pivot matches how their descendants follow. Scale multiplies per axis.
Transform follow_transform(const Transform& start, const Transform& now, const Transform& other) noexcept;

enum class SelectMode : u8 { Replace, Add, Toggle, Remove };

// UI_GIZMOS G4 (frozen §3.3): an ownerless scene light or shape group, as its gizmo names it. Light: index is the
// row in Document::lights and key its engine id; ShapeGroup: index into GizmoModel::shape_groups() and key its map1 key.
// ReflectionProbe: index and key are its row in the document's own probe set.
// BackdropDraw: index = LiveScene::backdrop_draws() row, read-only (the level's scene mesh list has no export path).
struct SceneObjectRef { enum class Type : u8 { Light, ShapeGroup, CollisionBody, StaticStrip, ReflectionProbe, BackdropDraw, VolumetricLight } type; u32 index; u64 key; };   // ownerless only

// The instance names of the tube doors' CPlatformCR pair in mpl_arena_a: platformcomponent_open / _close.
inline constexpr Symbol64 kMoverOpen{0x226F59E3A6111642ull};
inline constexpr Symbol64 kMoverClose{0x52CF6567AEC114F1ull};
// A turn-only mover's path. The engine advances a platform by speed / |end - begin| and spins it while the row runs,
// so a spin needs a path to end it; 1 mm is far below what a player sees.
inline constexpr Vec3 kMoverTurnPath{0.0f, 0.001f, 0.0f};
// One CPlatformCR row of a multi-row mover (a path leg): the tube rows' values, from `begin` to `end` at `speed` m/s.
struct PlatformLeg {
    Symbol64 name{};
    Vec3     begin{}, end{};
    f32      speed{};
};
inline bool g_mutant_path_no_stop = false;   // must-fail (W2-PATH): set_platform_legs writes legs that never stop at their end
inline bool g_mutant_physics_owner_name = false;   // must-fail: make_movable names the physics row by its owner's nodeid
inline bool g_mutant_mover_no_spin = false;   // must-fail (MOVECARD-1): make_mover drops the turn, so a Rotate never turns
inline bool g_mutant_mover_unmoved = false;   // must-fail: make_mover writes the object's own place as the open point
inline bool g_mutant_texture_import_unpackaged = false;   // must-fail: import_component_texture names a texture it never adds
inline bool g_mutant_texture_import_split_undo = false;   // must-fail: the texture's add is its own undo step
inline bool g_mutant_scope_movable_ok = false;   // must-fail: an only_selected edit refused MAT.SCOPE.MOVABLE reports success and changes nothing
inline bool g_mutant_mover_bare_replace = false;   // must-fail: make_mover replaces a held platform row with a bare one

// BACKDEL1: a backdrop piece as a multi-select holds it: its row in LiveScene::backdrop_draws() and its piece.
struct BackdropPick { u32 draw; model::BackdropPiece piece; };

class Selection {
public:
    std::span<const ActorId> actors() const noexcept { return order_; }
    bool                     contains(ActorId id) const noexcept;
    bool                     empty() const noexcept { return order_.empty(); }
    std::size_t              size() const noexcept { return order_.size(); }
    std::optional<ActorId>   primary() const noexcept;   // the most recently selected actor
    // BAKE_LIGHTS LS0: lights select as themselves (D11), beside the actors; empty()/size() count actors only.
    std::span<const LightId> lights() const noexcept { return lights_; }
    bool                     contains_light(LightId) const noexcept;
    // Set only by select_scene_object; any other selection change clears it. A Light one also holds its LightId.
    std::optional<SceneObjectRef> scene_object() const noexcept { return scene_object_; }
    // BACKDEL1: the backdrop pieces held, in pick order (the last is the Inspector's); empty unless scene_object() is
    // a BackdropDraw.
    std::span<const BackdropPick> backdrop() const noexcept;

private:
    friend class EditorController;
    void apply(std::span<const ActorId>, SelectMode);
    bool erase(ActorId);
    bool erase_light(LightId);
    void clear();   // actors and lights

    std::vector<ActorId>    order_;
    std::unordered_set<u32> members_;
    std::vector<LightId>    lights_;
    std::optional<SceneObjectRef> scene_object_;
    std::vector<BackdropPick>     backdrop_;
};

// UI_GIZMOS G4: the rows of Document::lights attached to `owner`, in row order (the inspector's Light section).
std::vector<u32> owned_light_rows(const model::Document&, ActorId owner);

enum class PaletteEntryId : u32 {};

namespace detail {
// P-C's must-fail arms (preflight_tests): the renumbering as one undo entry per spawn, or always in blue's range.
enum class SpawnIdsMutant : u8 { None, TwoGroups, DefaultBlue };
inline SpawnIdsMutant g_spawn_ids_mutant = SpawnIdsMutant::None;
// ERRFIX-7 must-fail plant: heal_silent_sounds leaves an empty Sound position as it is.
void plant_keep_silent_sounds_for_test(bool on);
// FW-ORIGIN's paste arms (fw_origin_tests): paste carries no record, or looks records up in the target by nodeid.
enum class PasteOriginsMutant : u8 { None, Unmarked, LookupByNodeid, KeepsUnlinked };
inline PasteOriginsMutant g_paste_origins_mutant = PasteOriginsMutant::None;
// W3-ERR-IMPORT's must-fail arm (rules_tests): a rule value past its range is refused again instead of clamped.
inline bool g_rules_range_refuses = false;
// material_panel_tests' must-fail arm: a material described for want of a name reads as its hex key.
inline bool g_material_names_hex = false;
}  // namespace detail

struct Issue {
    Severity               severity{Severity::Blocking};
    std::string            code;
    std::string            message;   // a plain sentence naming the object and the fix
    std::optional<ActorId> actor;     // clicking the issue selects it
    std::vector<std::string> details;   // extra lines; a retitled issue keeps its producer's message first
    std::string            go_to;     // the panel or field that fixes it by hand (finding_text.hpp); empty = none
    bool                   of_action{};   // about one edit or start, whose caller says it: no problem of the map
};

struct ExportOptions {
    std::string           map_name;   // the new map's name; empty = the document's level name
    std::filesystem::path output;     // the .kfclvl to write
    std::string           gametype;   // listed first in the map file; empty = a custom mode's, else the level's (default_gametype)
    // The combat sub-mode the loader selects for this map under its own name: "", "payload" or
    // "capture_point" (manifest "submode").
    std::string           submode;
    // The R4 acknowledgement: a map named after a stock level replaces it for everyone who installs it.
    bool                  force_replace_stock{};
    std::filesystem::path install_root;   // the game folder; its stock index decides the rows (D2c)
    // Ships a graph on the level's owner instead of refusing SCR.EXPORT.HOST_LEVEL_OWNER. Only the
    // in-game control map sets it (l1_maps rung SV1_OWNER_ADJ, which must stay silent); the editor never does.
    bool                  allow_level_owner_script_host{};
    std::string           canvas_mutant;   // tests: "ignore-edits" ships each screen copy as its stock canvas
    // A custom host family (ui::HostCopyPlan): each stock level named here is re-pointed at its copy wherever a
    // carried file names it, and the export is refused if any stock name is left. `must_link` names the stock
    // level the map exists to re-point (a host copy's replaced sub-level): refused when neither a carried file nor a
    // script the copy ships (a verified rebuild under the copies' names) names it.
    std::vector<std::pair<std::string, std::string>> level_renames;
    std::string                                      must_link;
    // A script-streamed sub-level's copy (stock_copy_renames): the manifest names the nearest stock ancestor that
    // level_renames does not copy, since registering under its stock parent would stream that parent in.
    bool                                             parent_outside_family{};
    ExportPublish                                    publish;   // W2-PUBLISH: title, version, description, tags, picture
    // Scripts as DLLs for the Quest half to rebuild from, never written into a map. Only play_job's for_quest sets it.
    bool                                             compiled_scripts{};
};

// data/modes/combat_submodes.tsv's offered keys, read once; empty when the file is missing.
const std::vector<std::string>& combat_submode_keys();

// Structural edits build journaled commands; E1 supplies them (add / delete / duplicate / reparent).
// Distribution supplies export (B1). An unset entry refuses its edit with a plain Issue.
struct EditOps {
    std::function<Result<persist::AuthoredCommand>(const model::Document&, PaletteEntryId,
                                                   const Transform&)> add;
    std::function<Result<persist::AuthoredCommand>(const model::Document&,
                                                   std::span<const ActorId>)> remove;
    std::function<Result<persist::AuthoredCommand>(const model::Document&,
                                                   std::span<const ActorId>)> duplicate;
    std::function<Result<persist::AuthoredCommand>(const model::Document&,
                                                   std::span<const ActorId>, ActorId parent)> reparent;
    // Wraps one gesture's commands into ONE undo entry named `label` (Move, Rotate or Scale).
    // Unset: each command is its own entry.
    std::function<Result<persist::AuthoredCommand>(std::vector<persist::AuthoredCommand>,
                                                   std::string label)> compound;
    // Places one copied actor at its world transform (Paste once the originals are gone).
    std::function<Result<persist::AuthoredCommand>(const model::Document&, const persist::ActorTemplate&,
                                                   const Transform&)> add_template;
    // The Content entry's descendants (the disc's child), placed with it and parented under it as
    // the same undo entry. Unset or empty: the entry is one actor.
    std::function<Result<std::vector<importers::PaletteChild>>(PaletteEntryId, const Transform&)> palette_children;
    // The Content entry's own template (Palette::template_of): with its children's, it tells which
    // of the placed actors' references name a part of the object.
    std::function<Result<persist::ActorTemplate>(PaletteEntryId)> palette_template;
    // The Content entry's level, read for the placed copy's references to its actors
    // (Palette::source_level). Unset: only references to the object's own parts are linked.
    std::function<Result<persist::SourceLevel>(PaletteEntryId)> palette_source;
    // Grabbable on for an object with no kept grab rows: the stock object of its kind whose grab rows
    // are copied (Palette::grab_donor).
    std::function<Result<persist::ActorTemplate>(const model::Actor&)> grab_donor;
    // The Content entry of stock `level` that draws `model`, as a template (Palette::entry_for, template_of):
    // a copy pasted from that level into another brings its model's rows along through the entry's closure.
    std::function<Result<persist::ActorTemplate>(const std::string& level, u64 model)> stock_template;
    // The stock level whose Content entry draws `model` (Palette::entry_drawing); no value when the index holds no
    // level that draws it. Refuses while the index cannot answer.
    std::function<Result<std::optional<std::string>>(u64 model)> stock_level_of;
};

// What Copy took: every copied actor (the selection's roots and their descendants) as a template,
// so a paste still works after the originals are deleted or another level is open.
struct ActorClipboard {
    std::shared_ptr<const OwnPiece> piece;   // the same objects with the user's content they use, for another map
    struct Entry {
        persist::ActorTemplate actor;
        Transform              world;
        std::optional<std::size_t> parent;   // index of its parent in `entries`, when that was copied too
        bool                   data_only{};  // no mesh or other resource: safe to paste into another level
        u64                    model{};      // the model it draws; 0 for none
        bool                   group{};      // a parent that draws nothing
        std::vector<ActorId>   originals{};  // the object copied, then each paste that took its place after a Cut
    };
    struct Light {
        model::SceneLight          light;
        Trs                        world;
        std::optional<std::size_t> owner;   // index in `entries` of the object it moves with, when that was copied too
    };
    std::vector<Entry>   entries;
    std::vector<Light>   lights;             // the selected ones, and those that move with a copied object
    u64                  document{};         // EditorController::document_generation() at the copy
    std::string          level;              // the source level's name
    persist::SourceLevel source;             // its actors, for the pasted copies' references to them
    std::vector<model::FeatureOrigin> origins;   // the copied actors' records, read from the document copied (2.7)
};

// LY-15: Copy also puts the copied objects on the system clipboard as a tagged text block, so Paste in another
// project (another editor) rebuilds them from its own game files. The block names each object by its stock key
// (level, model) and never holds game bytes; an object that uses a Duplicate asset copy carries that copy's
// derived_from marks, so the copy can never arrive anywhere as the user's own asset.
struct ClipboardPayload {
    enum class Kind : u8 { Model, Group, Other };   // Other: settings only its project has (a point, a volume)
    struct Entry {
        std::string                name;
        Kind                       kind{Kind::Other};
        u64                        model{};   // the model it draws; 0 for none
        Transform                  world{};
        std::optional<std::size_t> parent;    // index of an earlier entry
        std::vector<model::DerivedMark> marks;   // of the copies its model reaches
    };
    u32                format{};
    std::string        build;      // the copying editor's build, quoted when its format is newer
    u64                copy_id{};  // tells this editor's own last copy apart from another editor's
    std::string        level;      // the stock level the keys belong to
    std::vector<Entry> entries;
};
inline constexpr u32 kClipboardFormat = 1;
std::string_view clipboard_build_name() noexcept;
void             encode_clipboard_payload(std::ostream&, const ClipboardPayload&);
enum class PayloadRead : u8 { Ok, NotOurs, Newer, Damaged };
// NotOurs: text from another app. Newer: a later format; `out.build` names the build that wrote it.
PayloadRead decode_clipboard_payload(std::string_view text, ClipboardPayload& out);

// The system clipboard as the controller sees it. Unset (tests, the MCP without a window): Copy and Paste stay
// inside this editor. echo_editor installs the Windows clipboard (app/object_fixes.cpp).
struct ClipboardTransport {
    std::function<void(const shell::ClipboardData&)> write;   // the opaque payload, for kit::SetClipboard (FWR-122)
    std::function<std::optional<std::string>()> read;
    std::function<u64()>                       sequence;   // changes whenever the clipboard's content does
};
void                      set_clipboard_transport(ClipboardTransport);
const ClipboardTransport& clipboard_transport() noexcept;
// --obj6-mutant paste-refuse: a payload from another project is refused, as before LY-15.
void set_cross_paste_refuse_mutant(bool) noexcept;
bool cross_paste_refuse_mutant() noexcept;

struct MapBuilder {
    std::function<Result<std::filesystem::path>(const EditorSession&, const ExportOptions&)> export_map;
};

class CorpusShaderSetProvider;

// One field of one actor's component (WEEK_PLAN_1016 s2.3).
struct FieldWrite { ActorId actor; int component_index; FieldId field; model::FieldValue value; };

// "emk2:<game material, 16 lowercase hex>:<readable name, ':' as '_'>": an exported slot's name, which a re-import
// reads back to relink the slot to its game material.
std::string mesh_slot_token(u64 game_material, std::string_view readable);
// F11 material_api_tests' must-fails only; None in the product.
enum class MaterialApiMutant : u8 { None, LookupCustomKey, UngatedFrontRow, BaseKeyedSet, OwnScopeInAction, NoPrecheck, PlantedUnbacked,
                                    CopyCustomOnUnique, SubmeshWholeSlot, RowsHideMeshLists };
void set_material_api_mutant(MaterialApiMutant);
MaterialApiMutant material_api_mutant() noexcept;

// Test only: decode_tint_base decodes the input's current tint instead of its base.
void set_hue_shift_from_tint_mutant(bool);

// Regenerate sound ids (QUEST-PARITY R6): one changed id of a custom sound, by role.
struct SoundIdChange {
    std::string sound;
    std::string role;   // sound | media | event | action | attenuation | bank
    u32         from{}, to{};
};
// One reference to a regenerated event that was rewritten with it; `where` uses sound_uses' wording.
struct SoundRefChange {
    std::string where;   // "the ambient sound 'Fan hum'", "the script 'horn_door'"
    std::string sound;
    u32         from{}, to{};
};
struct SoundIdRegen {
    std::vector<SoundIdChange>  changes;      // empty: the ids were already clear
    std::vector<SoundRefChange> references;
};

bool only_moves(std::span<const SceneDelta> deltas) noexcept;   // at least one, and each a TransformChanged

class EditorController {
public:
    using DeltaListener     = std::function<void(std::span<const SceneDelta>)>;
    using PreviewListener   = std::function<void(ActorId, const Transform&)>;
    using SelectionListener = std::function<void(const Selection&)>;

    EditorController();

    EditorSession&       session() noexcept { return session_; }
    const EditorSession& session() const noexcept { return session_; }
    const Selection&     selection() const noexcept { return selection_; }
    const model::Document& document() const noexcept { return session_.document(); }

    void set_edit_ops(EditOps ops) { ops_ = std::move(ops); }
    void set_map_builder(MapBuilder builder) { builder_ = std::move(builder); }

    // Opening, closing and loading replace the document: listeners receive one Reset.
    // `omit`: nodeids the level opens without (EditorSession::open_stock_level).
    Status open_stock_level(const std::filesystem::path& corpus_root, std::string_view stem, std::span<const u64> omit = {});
    // EditorSession::open_quest_level; `cache_dir` empty = the app cache.
    Status open_quest_level(const quest::QuestSource& source, std::string_view quest_level, const std::filesystem::path& pc_corpus,
                            const std::filesystem::path& cache_dir = {});
    // The document half of a Quest open whose stage ran elsewhere (begin_library_quest_open's background job).
    Status open_staged_quest_level(const std::filesystem::path& pc_corpus, const Result<StagedQuestLevel>& staged);
    std::vector<u64> quest_game_levels() { return session_.quest_game_levels(); }
    // The Quest data File > Open Quest Level and the quest.* agent ops open levels from (ui/quest_library.hpp).
    QuestLibrary&       quest_library() noexcept { return *quest_library_; }
    const QuestLibrary& quest_library() const noexcept { return *quest_library_; }
    Status open_project(const std::filesystem::path&);
    Status new_project(std::string_view level_name, std::string_view parent_name);
    Status save_project(const std::filesystem::path&);
    // The six editor sidecars as a save of `saved` would write them (2.7, K1): the open document for Save, the
    // copy's for the 0.2 copy. The ledger is computed from `saved`, not stored.
    EditorSidecars save_sidecars(const model::Document& saved) const;
    // The document's autosave, with the labels beside it. `untitled` stands in for the project
    // path while the work has never been saved.
    Status autosave(const std::filesystem::path& untitled = {});
    // autosave() split as EditorSession splits it: the timer copies on the UI thread and writes the copy on a worker.
    struct AutosaveJob {
        EditorSession::AutosaveSnapshot       session;
        std::shared_ptr<const EditorSidecars> parts;   // without the material layers, which are written on the UI thread
        u64                                   generation{};   // the document the copy was taken from
    };
    std::optional<AutosaveJob> autosave_job(const std::filesystem::path& untitled = {}) const;
    static Status write_autosave_job(AutosaveJob&);
    void autosave_job_written(const AutosaveJob&, const Status& written);
    // Opens a crash's autosave as `project` (empty: never saved); it reads unsaved until saved.
    Status recover_autosave(const std::filesystem::path& autosave, const std::filesystem::path& project);
    // Bumped whenever the document is replaced; ActorIds are only comparable within one generation.
    u64    document_generation() const noexcept { return generation_; }
    void   close();
    // The document as it stands becomes where undo stops: a template's construction is not undoable work.
    void   start_history_here();

    void select(std::span<const ActorId>, SelectMode);
    // The viewport's drag box: actors and lights in one selection change.
    void select_box(std::span<const ActorId>, std::span<const LightId>, SelectMode);
    void clear_selection();

    // A drag moves pixels only (listeners on_preview); mouse-up commits ONE undoable gesture.
    // The controller owns hierarchy follow (A13): begin takes the dragged actors plus all their
    // descendants, and a dragged actor whose ancestor is also dragged just follows that ancestor.
    // A descendant locked in the Hierarchy stays put, and so does everything beneath it.
    // preview_transform names one of preview_roots() and its new world transform T; every
    // descendant is sent on_preview(D * its start), D = T * inverse(root start). Commit writes every
    // moved actor through EditOps::compound (one undo entry). Under a non-uniform scale change a
    // rotated descendant's scale is multiplied per axis, which is approximate; commit says so.
    void begin_transform_preview(std::span<const ActorId>);
    void preview_transform(ActorId root, const Transform&);
    // `lights`: world poses of the same gesture; they join its one undo entry (ui/move_edit.hpp).
    Status commit_transform(std::span<const std::pair<LightId, Transform>> lights = {});
    void cancel_transform_preview();
    bool previewing() const noexcept { return !preview_start_.empty(); }
    bool previewing(ActorId id) const { return preview_start_.contains(static_cast<u32>(id)); }   // or an ancestor is
    // MCP A3e (MCP_DESIGN 8.7): held while a sliced agent batch is open across frames. The user's edits, undo, redo
    // and level changes are refused with a status line, and finished re-imports wait (8.3 item 6).
    void set_edit_lock(bool locked) noexcept { session_.set_edit_lock(locked); }
    bool edit_locked() const noexcept { return session_.edit_locked(); }
    std::span<const ActorId> preview_roots() const noexcept { return preview_roots_; }

    // Places the entry's actor at `at` with its descendants, as ONE undo entry, and selects it.
    Status add_from_palette(PaletteEntryId, const Transform&);
    // File > Import Model. Each part becomes a Mesh resource named
    // keys::map_scoped(level, "model/<name>[/<part>]"), kept by the project outside undo like an
    // added file (an unused one is M3d's to remove). Then one static-mesh actor per part is placed
    // at `at`, each an undoable add, and the placed actors are selected.
    //
    // `materials` (M3b): the model's textures and materials become Document resources the same
    // way, named "model/<name>/tex/..." and ".../mat/...". Each material is bound to the level's
    // closest stock shaderset family (ui/material_library.hpp); its source inputs are renamed to
    // that family's and the parts' shaderset rows are pinned to it.
    struct ImportedMaterials {
        std::vector<importers::ImportedTexture>  textures;
        std::vector<importers::ImportedMaterial> materials;
        std::vector<std::vector<int>>            part_submesh_materials;
    };
    // `origin` records where the model came from, so the Assets panel can re-import it. `lights` (the
    // file's own) are added in the same undo entry, attached to the first placed object so they move with it.
    // `movable` places the model the way stock places script-movable props: a root object a graph can
    // move, with every part under it, lit by the level's probes instead of a lightmap and without collision.
    // Per part, from the file (ImportedModel::part_object, part_lod_tier): the object it came from names its placed
    // object; with Keep levels of detail a part above tier 0 is placed as no object but as a level of detail of its
    // object's tier-0 part, a Mesh resource keyed map_scoped(level, "fw_models/<n>") with a models.lods record (FWR-45).
    // Both lists may be empty: parts are then named "<name>_part_<n>" and all placed.
    // With `objects` (Separate objects), the placement keeps the file's tree in the same undo entry: a mesh-less
    // object above placed geometry is an empty parent, and a file with several top-level objects goes under one
    // parent named after the import (design 3.8 Edge cases).
    struct ImportedLayout {
        std::vector<std::string>               part_names;
        std::vector<u32>                       part_lod_tier;
        std::vector<importers::ImportedObject> objects;       // ImportedModel::objects
        std::vector<int>                       part_object;   // per part, its index in objects; -1: none
    };
    static ImportedLayout imported_layout(const importers::ImportedModel&);
    Status place_imported_model(std::string_view name, std::vector<model::MeshBody> parts,
                                std::span<const Aabb> part_bounds, const Transform& at,
                                ImportedMaterials materials = {}, std::optional<ImportOrigin> origin = std::nullopt,
                                std::span<const importers::ImportedLight> lights = {}, bool movable = false,
                                codecs::CollisionShape shape = codecs::CollisionShape::Exact, const ImportedLayout& layout = {});

    // One of an import's lights as an add attached to `owner`: a Both light named after the source's,
    // with its colour, intensity, range and cone.
    Result<persist::AuthoredCommand> author_imported_light(const importers::ImportedLight&, ActorId owner,
                                                           const std::string& label) const;
    // The Assets panel (M3d). Records of where each imported model came from, kept beside the
    // project like the labels.
    const ImportSources& import_sources() const noexcept { return import_sources_; }
    // An unplaced import's meshes, the materials and textures nothing else in the Document uses, and its record, as
    // ONE undo step that brings all of them back. Callers check ui::import_in_use_reason first.
    Status remove_import(std::string_view name);
    // An import's opaque material whose base map has alpha (UI.IMPORT.TEXTURE_ALPHA), with the pass state its stock row
    // cuts out (on/off alpha) or sees through (graded alpha) with. Offered only when that row has the pass (P-1).
    struct TextureAlphaOffer {
        u64                 material{};   // the Material resource's name
        model::MaterialBody body;         // the pass state: mattype, blendmode, flags and the opacity param
        u16                 mattype{}, blendmode{};   // as imported: the offer stands while the material still draws so
        bool                cut_out{};
        std::string         label;
    };
    // The offers this session's imports made whose material still draws as imported.
    std::vector<TextureAlphaOffer> texture_alpha_offers() const;
    // The UseTextureAlpha fix: the material takes the offer's pass state. ONE undo entry.
    Status use_texture_alpha(u64 material);
    // A re-import kept the editor's value of these sockets over the file's (UI.REIMPORT.KEPT_EDITS). `file` is the body
    // the file makes now; the offer stands while the material's edited set is still `kept`.
    struct KeptEditsOffer {
        u64                      material{};   // the Material resource's name
        model::MaterialBody      file;
        decltype(model::MaterialBody::user_edited) kept;   // the member's own type, so the offer compares to it exactly
        std::string              label;
        std::string              kept_labels;   // `kept` by the labels the material panel shows
    };
    std::vector<KeptEditsOffer> kept_edits_offers() const;
    // The UseFileValues fix: the material takes the file's values and forgets its edits. ONE undo entry.
    Status use_file_values(u64 material);
    // Records faces of an imported mesh given their own material, or back faces added to it, for re-import.
    // `add` false only re-points overrides already recorded for those faces (a whole face group reassigned).
    void record_face_overrides(u64 mesh, std::span<const FaceOverride> faces, bool add = true);
    const MaterialLedger& material_ledger() const noexcept { return material_ledger_; }
    // Removes every imported mesh no actor draws, with the materials and textures only those used,
    // as ONE undo entry. The export already leaves exactly these out.
    Status remove_unused_imports();
    // Sounds imported from WAV files (ui/custom_sounds.hpp), kept outside undo as imported models are; each
    // change is unsaved work. Import copies the WAV to <project dir>/sounds/<name>.wav and refuses a project
    // never saved, a name taken by a game sound or another project sound, and audio over 60 s. A deleted
    // sound's WAV is removed at the next save, so reverting keeps it.
    // `quest_data` set (the app's quest_packages): the new ids also avoid the Quest stock banks' ids.
    Result<const CustomSound*> import_custom_sound(const std::filesystem::path& wav, std::string_view name /*"" = file stem*/,
                                                   const std::filesystem::path& quest_data = {});
    // Re-picks the ids of `name` (every sound when empty) that collide with the PC or Quest stock banks, and rewrites
    // every reference to a changed event, as one undo step.
    Result<SoundIdRegen> regenerate_custom_sound_ids(std::optional<std::string> name, const std::filesystem::path& quest_data);
    Result<bool> set_custom_sound(std::string_view name, std::optional<f32> volume_db, std::optional<bool> positional_3d,
                                  std::optional<f32> max_distance_m, std::optional<bool> loop);
    Result<bool> delete_custom_sound(std::string_view name);
    // The Assets panel's drag: one more placement of the imported model whose parts are `meshes`, each part copied
    // from an object already drawing it (its collision and materials as that one has them), with the first copied
    // part's rotation and scale, at `at`. A movable import's root comes along with its parts. ONE undo entry, the
    // copy selected. A part no object draws is left out with a warning. When no part is drawn (every placement
    // deleted) the parts are placed from the import's own meshes as its first placement was: static, Block All,
    // unbaked. `with_lights` also copies the lights attached to each copied object (the file's lights sit on the
    // import's first object), each a new light at the same offset from the copy.
    Status place_import_instance(std::span<const u64> meshes, std::string_view name, Vec3 at, bool with_lights = false);
    // Replaces the level's reflection-probe set (Fit reflection probes to layout); one undo step.
    Status set_reflection_probes(const bakes::ProbeSet&, std::string label = "Fit reflection probes to layout");
    // Drops the level's own probe set, so it ships the original reflections again; one undo step.
    Status remove_reflection_probes();
    // The level's own probes select as SceneObjectRef ReflectionProbe. Each edit is one undo step through
    // set_reflection_probes; a row the document's own set lacks (the stock set has none) refuses UI.PROBE.ROW.
    Status move_reflection_probe(u32 row, Vec3 position);    // its parallax box moves with it
    Status set_reflection_probe_extent(u32 row, Vec3 half);  // the parallax box's half size, about its centre
    Status delete_reflection_probe(u32 row);                 // later rows renumber; clears the selection
    // Replaces the recorded model `name`'s geometry with `model` (its lightmap unwrap finished) as
    // ONE undo entry. Every placement keeps its actor, pose, collision preset and material: each
    // part's submeshes keep their Document materials, and each placement's bounds and lightmap rows
    // follow the new geometry. When the part count changed, the first min(old, new) parts update and the rest keep
    // their geometry (UI.REIMPORT.PARTS Warning); refused only when the file makes no part.
    Status reimport_model(std::string_view name, const importers::ImportedModel& model, const ImportOrigin& origin);
    // "Locate the file...": the recorded model `name` reads its file from `file` from now on (the file moved).
    // The caller re-imports from it.
    Status locate_import_source(std::string_view name, const std::filesystem::path& file);
    // The model's materials as an import makes them: each bound to the level's closest stock family, named under `base`.
    struct ImportMaterialSet;
    // `keep_family[m]`, when set, binds material m onto that row's family instead of the closest one (a re-import of a
    // material whose base or pass the user changed).
    Status build_import_materials(std::string_view name, const std::string& base, ImportedMaterials& materials,
                                  std::span<const model::MeshBody> parts, ImportMaterialSet& out,
                                  std::span<const std::optional<importers::ShadersetRow>> keep_family = {});
    // The file's body for a re-imported material, with the sockets the user edited taken from `now` (MATERIALS §5.8).
    model::MaterialBody merge_reimported_body(const model::Resource& now, model::MaterialBody file) const;
    // The file was touched but its content is as imported: remember the new write time.
    void   restamp_import_source(std::string_view name, const SourceStamp& stamp);
    // The watcher chip's "Always for this model": a change to the file reimports it without asking. Saved with the record.
    void   set_import_auto_reimport(std::string_view name, bool on);

    // The stock look of an imported model. A shaderset binds per MODEL in the level's static-instance table, so
    // the change applies to every prop in the level that draws the selected prop's model (A9).
    struct PropMaterial {
        u64                                    model{};
        std::size_t                            props_sharing{};   // placed props drawing this model
        std::vector<importers::ShadersetRow>   rows;              // the model's run, one per submesh
    };
    std::optional<PropMaterial> prop_material(ActorId) const;
    Status set_prop_material(ActorId, importers::ShadersetRow);
    // BAKE.UNBAKED_IN_GAME's fix: each of the imported static's materials drawn by a row that samples no GI moves to
    // the level's closest lit row (closest_lit_family), its textures renamed to that row's inputs (rebind_family), and
    // every run row that draws it switches with it. One undo entry. A bake is needed before the game shows the light.
    Status use_lit_shader(ActorId);

    // Material slots: one per distinct material the prop's game model draws, in draw order. A slot's identity is
    // the root model's material entry, so it survives a swap and a make unique. An imported model has one slot per
    // distinct material its submeshes name, and its rows are those submeshes' indices.
    struct PropMaterialSlot {
        u64                     root{};       // the root model's material entry
        u64                     material{};   // what the slot draws now
        u64                     named{};      // the game material it is, or copies: the one its name is looked up by
        std::vector<u32>        rows;        // the indices of the model's shaderset run its draws use
        importers::ShadersetRow shader;       // the run row of its first draw: the shader it draws with
        bool                    imported{};    // a slot of an imported model
        bool                    approximate{}; // a movable import's slot: the stock look converted onto its own shader
    };
    std::vector<PropMaterialSlot> prop_material_slots(ActorId) const;
    // The same for many actors (a scene read's rows): the level's static table is decoded once. Unknown ids get no slots.
    std::vector<std::vector<PropMaterialSlot>> prop_material_slots(std::span<const ActorId>) const;
    // Every material the level's static props draw, once, with the shaderset row it draws with there.
    struct LevelMaterial {
        u64                     material{};
        importers::ShadersetRow shader;
        bool                    movable_only{};   // drawn only by movable models: no static shader row to take
        // All levels: whether the level draws it already, the first roster level that does (-1: this level only) and
        // how many do. `why_not` set: the slot cannot take it, and the reason the picker shows.
        bool                    loaded_here{true};
        int                     level{-1};
        u32                     level_count{};
        std::string             why_not;
    };
    // Also lists the materials only movable game models draw.
    std::vector<LevelMaterial> level_materials() const;
    // Swaps one slot of the selected props' model for `material`, which brings its own shader row, as ONE undo
    // entry. Everywhere changes every prop of the model; OnlySelected first gives the selection its own copy of
    // the model (make unique), so no other prop changes. Every id must draw the same game model.
    // An imported model's slot takes a stock material for every prop of the model: a static import draws the game's
    // own material and shader row; a movable one (or a material only movable models draw) a conversion of it onto
    // the import's own shader. Each swap gives the slot its own copy, so its textures and colours edit apart.
    Status swap_prop_material(std::span<const ActorId>, u32 slot, u64 material, codecs::EditScope);

    // XLEVEL: the All-levels catalog (built by the Content palette's index task; null until then) and the corpus index
    // export and pick costs share.
    void set_resource_catalog(std::shared_ptr<const importers::ResourceCatalog>);
    std::shared_ptr<const importers::ResourceCatalog> resource_catalog() const { return resource_catalog_; }
    std::shared_ptr<const importers::CorpusResources> corpus_resources() const;
    enum class PickScope : u8 { ThisLevel, AllLevels };
    // What the slot can take. This level: level_materials(). All levels adds every catalog material, each with the
    // first of its shader rows (most levels first) whose GI slices match the slot's (MAT.SLOT.GI_MISMATCH: the
    // model's other lit slots' k, else the level's) and whose vertex shader the model's vertices feed. A material no
    // row passes is listed with `why_not`. An imported model's slots offer this level only.
    std::vector<LevelMaterial> prop_material_choices(std::span<const ActorId>, u32 slot, PickScope) const;
    // What one assignment target reads: a prop (its slots, as prop_material_slots) or an imported mesh (its
    // import's slots). `import` is drawn_import_of's answer and `placed` the static model a prop places.
    struct SlotSource {
        std::optional<ActorId>    prop;
        std::optional<ResourceId> mesh;
    };
    struct SlotRead {
        std::optional<std::pair<u64, bool>> import;
        std::optional<u64>                  placed;
        std::size_t                         same_as{};   // the first source of the call whose read this one equals
        std::vector<PropMaterialSlot>       slots;
    };
    // Many sources in one read: one actor index and one resource index for the call, each model read once.
    std::vector<SlotRead> read_slots(std::span<const SlotSource>) const;
    // prop_material_choices(AllLevels) for a prop with these slots and placed model, `level` being level_materials().
    std::vector<LevelMaterial> slot_material_choices(const std::vector<PropMaterialSlot>& slots, std::optional<u64> placed, u32 slot,
                                                     std::vector<LevelMaterial> level) const;
    // The catalog side of slot_material_choices, one material at a time: the gate is built once per (slots, placed,
    // slot) and is null when the list holds no catalog entry. slot_material_choice is the entry the list holds for a
    // material `level` does not list, nullopt when it holds none.
    std::shared_ptr<const SlotGate>  slot_gate(const std::vector<PropMaterialSlot>& slots, std::optional<u64> placed, u32 slot) const;
    std::optional<LevelMaterial>     slot_material_choice(const SlotGate&, u64 material) const;
    // What picking (material, row) pulls into the map: the closure entries the open level does not load. Computed on
    // one background job, latest request wins (a hovered list queues no backlog), memoized per level and key.
    // `pending` until computed; `wait` blocks for it.
    struct PickCost {
        bool pending{};
        u32  files{};
        u64  load_bytes{};
        u32  missing{};   // files the donor lists that the corpus lacks: the counts are a floor
    };
    PickCost pick_cost(u64 material, importers::ShadersetRow, bool wait = false) const;

    // BACKDROP2: the materials a backdrop piece can take (the backdrop's own looks and every material a static prop
    // draws, with that draw's shader row) whose vertex shader the piece's vertices can feed. All levels adds every
    // catalog material, each with its first row that reads no GI or the level's k and that the piece's vertices feed;
    // a material no row passes is listed with `why_not`.
    std::vector<LevelMaterial> backdrop_material_choices(model::BackdropPiece, PickScope = PickScope::ThisLevel) const;
    // One undo step. `material` 0 gives the piece back its own material.
    Status swap_backdrop_material(model::BackdropPiece, u64 material);
    // XLEVEL X4: the backdrop dropdown's None is every piece of the level's own backdrop hidden (the zero-index draws
    // export already ships); Its own shows them all again. One undo step either way. Empty when the list is unread.
    std::vector<model::BackdropPiece> backdrop_pieces() const;
    // BACKDEL1: backdrop pieces select as a set (Hierarchy Shift/Ctrl, viewport click and box). Add re-picks a held
    // piece as the Inspector's; Toggle and Remove drop held ones. An empty result clears the selection.
    void   select_backdrop(std::span<const BackdropPick> picks, SelectMode mode);
    // One undo step: `pieces`, or the selected backdrop pieces when it is empty, leave the exported level and the
    // viewport (Document::deleted_backdrop). The selection clears.
    Status delete_backdrop_pieces(std::vector<model::BackdropPiece> pieces = {});
    Status restore_deleted_backdrop();   // every deleted piece back, one undo step
    // The Inspector's Show piece / Hide piece and the agent's backdrop.hide: the named pieces hidden (not drawn, left out of
    // the export) or shown again, as one undo step. A piece already in that state is skipped; refused when none changes.
    Status set_backdrop_pieces_hidden(std::span<const model::BackdropPiece> pieces, bool hide);
    Status show_all_backdrop_pieces();
    Status reset_backdrop_materials();
    bool   backdrop_is_none() const;
    Status set_backdrop_none(bool none);
    // XLEVEL X4 proper: another stock level's backdrop on a blank map (Document::backdrop_source). Every roster level
    // but this one whose scene mesh list has draws, by name. Only arena and dyson have their backdrop shaders ported to
    // the viewport, so every other donor previews approximately while the game draws it correctly.
    struct BackdropDonor {
        std::string level;
        u64         bytes{};           // its mesh list and gpu sidecar, which the export ships
        bool        preview_exact{};
    };
    std::vector<BackdropDonor> backdrop_donors() const { return backdrop_donors(session_.corpus(), session_.settings().level_name); }
    // For the New Map wizard, before the map exists: the donors for a map made from `own_level` in `corpus`.
    std::vector<BackdropDonor> backdrop_donors(const std::filesystem::path& corpus, const std::string& own_level) const;
    // One undo step; it clears the hidden pieces and material swaps of the backdrop it replaces. "" is the level's own.
    Status set_backdrop_source(const std::string& level);

    // Make unique (MATERIALS_SPLITTER §6.3): the selected static props draw their own copy of their model, and
    // of every material it draws, shared by the selection and no other prop. A stock model becomes a keep-all
    // ModelEdit; a derived or imported model the selection already wholly uses is changed in place. One undo
    // entry. Refuses physics props (MAT.UNIQUE.PHYSICS), scripted ones (MAT.UNIQUE.SCRIPTED) and non-props;
    // a selection already unique changes nothing (MAT.UNIQUE.ALREADY, Info).
    Status make_props_unique(std::span<const ActorId>);
    // Splitter (MATERIALS_SPLITTER §6.10-§6.12, packet S3). start_split checks the request and runs the
    // SplitJob; apply_split installs its result as one undo entry and selects the piece (waiting for the job
    // when it has not finished). Delete faces is a split whose piece is never placed. Refuses physics props
    // (UI.SPLIT.PHYSICS), scripted ones (UI.SPLIT.SCRIPTED), non-props, every face (UI.SPLIT.EVERY_FACE) and a
    // copy of a changed game model (MODEL.STALE_BASE); with every_copy those props are skipped and named.
    u32    split_copies(ActorId) const;   // K: the props whose model has the prop's root
    Status start_split(SplitRequest);
    bool   split_pending() const noexcept { return pending_split_ != nullptr; }
    bool   split_ready() const;
    Status apply_split();
    Status split_faces(SplitRequest);   // start_split, then apply_split
    void   cancel_split() noexcept { pending_split_.reset(); }
    std::chrono::microseconds last_split_job() const noexcept { return split_job_time_; }
    // A split part's collision: cut from its root's stock soup, or its own render triangles ("Match visible
    // faces"). One undo entry.
    Status set_collision_shape(ActorId, bool visible_faces);

    // Smoothing collision (F3). The slabs are the stock level's unowned solver collision, built once per level; the
    // records are the Document's edits of them and the shapes placed with "Add Smoothing Collision".
    // Both are decoded together, once per physics resource, on this thread unless a worker's decode was adopted.
    const std::vector<codecs::CollisionSlab>& collision_slabs();
    const std::vector<codecs::SolverTriangle>& collision_solver_triangles();   // stock
    // Decoding takes seconds on an arena, so the overlay decodes copies of the level's collision model and physics
    // bodies on a worker and hands the result back. The source is the physics body the decode is keyed on.
    struct CollisionDecode {
        std::vector<codecs::CollisionSlab>  slabs;
        std::vector<codecs::SolverTriangle> solver;
    };
    struct CollisionBodies {
        const void*       source{};
        model::OpaqueBody bvh;
        model::OpaqueBody physics;
    };
    std::optional<CollisionBodies>         collision_bodies() const;   // nothing when the level lacks either body
    struct CollisionBodyRefs {
        const model::OpaqueBody* bvh{};
        const model::OpaqueBody* physics{};
    };
    // The same bodies in `doc` (a worker's copy of the Document), not copied; nothing when it lacks either.
    static std::optional<CollisionBodyRefs> collision_bodies_in(const model::Document& doc);
    const void*                            collision_source() const;
    std::shared_ptr<const CollisionDecode> cached_collision_decode() const;   // null unless decoded for the source
    void adopt_collision_decode(const void* source, std::shared_ptr<const CollisionDecode>);   // ignored unless current
    // Bumps once per published change that touches the collision model (edit, undo, redo) and on every new level.
    u64 collision_revision() const noexcept { return collision_revision_; }
    u64 scene_revision() const noexcept { return scene_revision_; }
    // Bumps on every published change: the collision the export ships follows props, imports and their settings.
    u64 edit_revision() const noexcept { return edit_revision_; }
    // edit_revision without the frames of a material value's drag: for what reads no material's values.
    u64 object_revision() const noexcept { return edit_revision_ - dragged_values_; }
    // Bumps on every published change but one that only moved, turned or scaled objects; a new parent bumps it. Whatever
    // does not read where an object stands keys on this, so a drag never restarts whole-map work. A material's value
    // dragged bumps it once, in end_material_edit; edit_revision and looks_revision follow each frame of it.
    u64 content_revision() const noexcept { return content_revision_; }
    // content_revision without the edits that a move takes along: a moving platform's start and end points, and lights.
    // For what an object is and looks like.
    u64 looks_revision() const noexcept { return looks_revision_; }
    ContentStamp content_stamp() const noexcept { return {document_generation(), content_revision_, counters_.side_edits}; }
    // Bumps on a published change that can change a shown name: any delta but a transform, and a light's only when
    // it was added or removed or what its shown name reads changed. A sliced naming pass restarts on it (OWNERFIX6 F3).
    u64 name_revision() const noexcept { return name_revision_; }
    struct ShippedCollisionInput {
        std::shared_ptr<const model::Document> document;
        std::filesystem::path                  corpus;
        std::string                            level;
        u64                                    stack{};        // CommandStack::serial() at the copy
        std::vector<u64>                       generations;    // per document->resources entry, at the copy
    };
    std::optional<ShippedCollisionInput> shipped_collision_input() const;   // a copy of the Document; nothing without a level
    // A worker's copy of the Document kept between launches. A refresh copies only the resources whose command-stack
    // generation moved since the last one (equal generations on one stack mean equal bytes) and writes the rest of the
    // Document over the old copy, so unchanged resource bytes are never copied again.
    struct DocumentSnapshot {
        std::shared_ptr<model::Document> document;
        u64                              stack{};         // CommandStack::serial() at the refresh
        std::vector<u64>                 generations;     // per document->resources entry, at the refresh
        std::optional<ContentStamp>      content;         // after a pure move only the objects' transforms are written
    };
    // The same copy refreshed in `reuse` when nothing else holds it, else afresh into `reuse`; `reuse` is untouched
    // without a level.
    std::optional<ShippedCollisionInput> shipped_collision_input(DocumentSnapshot& reuse) const;
    std::vector<codecs::SmoothingCollision>   smoothing_collision() const;
    // The record for `key`: the Document's when edited, else the stock slab's untouched record.
    std::optional<codecs::SmoothingCollision> smoothing_record(u64 key);
    // smoothing_record for each key, in order, from one read of the Document.
    std::vector<std::optional<codecs::SmoothingCollision>> smoothing_records(std::span<const u64> keys);
    Status set_smoothing_records(std::vector<codecs::SmoothingCollision> records, const std::string& label);
    // Moves or resizes the slab or shape `key` to `box`; one undo entry.
    Status set_smoothing_box(u64 key, const Obb& box);
    Status set_smoothing_filter(u64 key, const codecs::BodyFilter& filter);
    // A slab is kept as deleted so its stock triangles stay cut; a placed shape is dropped.
    Status delete_smoothing(u64 key);
    // Every piece in keys deleted as one undo entry (the agent's delete of many slabs at once).
    Status delete_smoothing(std::span<const u64> keys);
    Result<u64> add_smoothing_shape(codecs::SmoothingKind kind, const Obb& box, const codecs::BodyFilter& filter);
    // F2: one level-owned shape (a LOD zone's box or sphere) set to `row`, its SShapeLists row layout, in the
    // stored scene; one undo entry. Refuses what codecs::scene_body_with_shape_row refuses.
    Status set_level_shape_row(u64 shape_key, std::span<const u8> row, const std::string& label);
    // The stored scene's volumetric light volumes (SGVolumetricLightParams, the +56 table: light shafts and their
    // glow) removed; one undo entry. Nothing to do without a stored scene or with the table already empty.
    Status clear_volumetric_light_volumes(const std::string& label);
    // The stored scene's sound zones removed: its sound volumes, the +2720 table and its sound portal groups; one
    // undo entry. Nothing to do without a stored scene or with all three already empty.
    Status clear_sound_zones(const std::string& label);
    // Drops every shape the stored scene holds that no live actor owns (trigger, zone and LOD shapes left by the
    // stock world): its graph node, its SShapeLists row and its +872 entry. One undo entry; nothing when none.
    Status clear_level_shapes(const std::string& label);
    // The stored scene rewritten by `edit`; one undo entry. Nothing to do without a stored scene or when `edit`
    // changes nothing. Refuses a scene that does not re-encode to its own bytes: it would be rewritten whole.
    Status edit_stored_scene(const std::function<void(codecs::SceneResource&)>& edit, const std::string& label);
    // VOLLIGHT: the stored scene's volumetric light rows (the +56 table), decoded once per scene change. They select
    // as SceneObjectRef VolumetricLight by row. Each edit below is one undo entry that rewrites the stored scene;
    // an unedited table exports its stored bytes. A row whose verts move loses its PVS bits and is drawn from
    // every cell; added rows likewise.
    std::span<const codecs::VolumetricLight> volumetric_lights() const;
    Status      set_volumetric_light(u32 row, const codecs::VolumetricLight&, const std::string& label);
    Result<u32> add_volumetric_light(Vec3 centre);
    Result<u32> duplicate_volumetric_light(u32 row);
    Status      delete_volumetric_light(u32 row);   // later rows renumber; clears the selection
    // The part's shape: true for "Match visible faces"; nullopt when the prop is not a split part with collision.
    std::optional<bool> collision_shape(ActorId) const;

    // The Inspector's Colour section (MATERIALS_SPLITTER §6.0): writes `source`, the one colour_sources named,
    // never the shared material and never a team index. `srgb_or_linear` is the picker's colour, sRGB unless
    // its alpha is negative (linear rgb, the instance colour law's marker). A team colour writes the REAL4 the
    // current team index selects on every distinct tube or goal script among `actors`; a tint writes each
    // actor's colour rows; a built-in mesh colour rewrites that value in an imported model. One undo entry.
    Status set_colour_source(std::span<const ActorId>, const bakes::ColourSource&, std::array<f32, 4> srgb_or_linear);

    // The Material panel (MATERIALS_SPLITTER §6.1, §6.2). Everywhere: a stock material's edit is the MaterialEdit named
    // with its stock key, and a per-prop copy's is the copy. OnlySelected: the selected props that draw the material are
    // made unique first and the change goes to their copy; with the make unique it is one undo entry. Route 4 conversion
    // is Everywhere only (MAT.SCOPE.ONLY_SELECTED).
    struct PanelMaterial {
        codecs::MaterialRef                  ref;              // the stock key, and its MaterialEdit once edited
        std::string                          name;             // material_display_name(ref.stock)
        codecs::ShadersetRowKey              row;              // the first row the selection draws it with
        codecs::MaterialRoutes               routes;
        std::vector<codecs::PropertyInfo>    properties;       // stock with the edit applied, LINEAR
        Vec3                                 emission{};       // what it emits with the edit applied (codecs::material_emission)
        std::vector<model::MaterialParam>    edited;           // the edit's own params
        std::vector<codecs::ShaderInputInfo> inputs;           // the row's inputs: the route-2 slots
        std::vector<model::TextureTint>      tints;
        std::size_t                          users{};          // props in this level drawing it, moving and scripted ones too
        std::size_t                          selected_users{};
        bool                                 dynamic{};
        std::string                          locked;           // non-empty: nothing here can change, and why
    };
    // One entry per stock material the selected static props draw, in first-draw order.
    std::vector<PanelMaterial> panel_materials(std::span<const ActorId>) const;
    // The same, and which of them each id draws (indices into materials, first-draw order): one pass for many objects.
    struct PanelMaterialsByActor {
        std::vector<PanelMaterial>            materials;
        std::vector<std::vector<std::size_t>> of_actor;
        std::vector<std::vector<std::size_t>> far_of_actor;   // of them, those only the model's versions for further away draw
    };
    PanelMaterialsByActor panel_materials_by_actor(std::span<const ActorId>) const;
    // The game files panel_materials_by_actor would still have to read. read_material_files reads them on any thread;
    // once kept, panel_materials_by_actor finds them in memory.
    struct MaterialFiles {
        struct File {
            u64                            key{};
            bool                           shaderset{};   // else a material
            std::filesystem::path          path;
            std::optional<std::vector<u8>> bytes;
        };
        std::string       level;   // what they were asked for: those of another map are not kept
        std::vector<File> files;
    };
    MaterialFiles unread_material_files(std::span<const ActorId>) const;
    static MaterialFiles read_material_files(MaterialFiles);
    void keep_material_files(MaterialFiles) const;
    // GOALFLASH-SCALE §4.4: what each drawn material can blink, by name, for Goal flash. A material's facts are kept
    // while its stock key, row and edit generations hold, so a prop move recomputes none and a material edit one.
    struct GlowTint {
        u64                parameter{};
        std::string        name;
        std::array<f32, 4> value{};   // authored, the material's edit applied, LINEAR
        u8                 count{};
    };
    struct GlowFacts {
        std::vector<GlowTint> tints;   // every emissive tint (emissive_params.tsv)
        std::vector<GlowTint> flash;   // what Goal flash sets (codecs::flash_parameters), with its authored value
        bool                  first{}; // flash is a flash_first colour
        Vec3                  emission{};
        bool                  lit{};   // has a tint and glows now
    };
    struct GlowIndex {
        std::vector<ActorId>                 actors;     // the document's, in order
        std::unordered_map<ActorId, u32>     position;   // into actors
        std::vector<const GlowFacts*>        facts;      // per distinct material, first-draw order
        std::vector<u64>                     material;
        std::vector<std::vector<u32>>        of_actor;   // per actor: indices into facts, first-draw order
        std::vector<ModelPath>               path;       // per actor, from its model component (glow_paths.tsv)
    };
    const GlowIndex& glow_index() const;
    u64 glow_fact_computations() const noexcept { return glow_fact_computations_; }   // fact builds since construction
    // After the last change of a material edit still open: selected objects that now look the same as another copy of
    // their model draw that one.
    Status share_equal_looks(std::span<const ActorId> ids) { return material_edit_open() ? share_equal_looks(ids, material_edit_key_) : Status{}; }
    // Why an only_selected edit of `ref` with `actors` selected is refused (ok: it is not): MAT.SCOPE.MOVABLE when no
    // selected static prop or import draws it and a selected object is movable, MAT.SCOPE.NO_USER when nothing selected draws it.
    Status only_selected_refusal(const codecs::MaterialRef& ref, std::span<const ActorId> actors) const;
    // The stock keys of those among `materials` that only_selected_refusal refuses, in one pass over the map.
    std::vector<u64> shared_only_materials(std::span<const PanelMaterial> materials, std::span<const ActorId> actors) const;
    // The one name every view gives a material (Material panel, picker, refusals, find, the agent's rows): its game
    // name, else its row's colour texture, else "Material on <model>" (or <object>) of the first level object drawing
    // it, else "<shaderset> #<element>", else a description of its stock colour and what draws it ("Blue-grey material
    // on 3 moving props"), numbered ", 2" in key order when it would read like another. A copy reads as its base.
    // Never empty, never a key. Built for every level material once per document change.
    std::string material_display_name(u64 material) const;
    u64         material_name_builds() const noexcept { return material_name_builds_; }
    // The small picture beside a material's name: its colour texture (0: none) times `colour`, LINEAR (none: white).
    // A material without either shows the colour it glows in; with nothing known both are empty.
    struct MaterialSwatch {
        u64                               texture{};
        std::optional<std::array<f32, 3>> colour;
    };
    MaterialSwatch material_swatch(u64 material) const;
    // Every material edit, and every colour-source edit, until end_material_edit is ONE undo entry (a drag).
    void   begin_material_edit();
    void   end_material_edit() noexcept;
    bool   material_edit_open() const noexcept { return material_edit_key_ != CommandId{}; }
    bool   content_change_held() const noexcept { return content_change_held_; }   // end_material_edit will count it
    Status set_material_param(const codecs::MaterialRef&, codecs::EditScope, Symbol64 handle, std::array<f32, 4> linear);
    // Static props drawing a per-prop copy of `base`: an only_selected edit of it, or of another material they draw,
    // made the copy.
    std::vector<ActorId> props_drawing_copies_of(u64 base) const;
    Status reset_material_param(const codecs::MaterialRef&, codecs::EditScope, Symbol64 handle);
    // The light a material gives the bake as a multiple of the light solver's value; nullopt is the solver's value.
    std::optional<f32> bake_light_output(const codecs::MaterialRef&) const;
    Status set_bake_light_output(const codecs::MaterialRef&, codecs::EditScope, std::optional<f32> output);
    // Removes the material's edit and the tinted maps only it used.
    Status reset_material(const codecs::MaterialRef&, codecs::EditScope);
    // Route 2: the map an input's tint is made from (audit R2-4: the binding, else the element default).
    struct TintTarget {
        u64                    material{};
        Symbol64               input{};
        u64                    base_texture{};
        codecs::TintBaseSource source{};
        std::array<u8, 32>     base_sha{};   // sha256(header || gpu) of the base, which TEX.TINT.STALE_BASE compares
    };
    Result<TintTarget> texture_tint_target(const codecs::MaterialRef&, Symbol64 input) const;
    // The decoded map every tint of `target` is made from: the stock base, never the slot's current tint.
    Result<importers::DecodedChain> decode_tint_base(const codecs::MaterialRef&, const TintTarget&) const;
    // One small mip of a stock texture for measuring its colours (importers::decode_mip); no edit.
    Result<importers::DecodedMip> decode_texture_mip(u64 texture, u32 max_side) const;
    // The bytes the export authors for a Document material body on the row its objects draw; nullopt without a row.
    std::optional<std::vector<u8>> document_material_bytes(ResourceId material) const;
    // What a material slot draws now, for measuring its pixels: its imported or tinted Document texture, else the
    // map texture.use_map chose, else the material's own map. `texture` is what decode_texture_mip(s) take (a
    // Document texture by its name); `key_hash` changes whenever the pixels measured at `max_side` can. `key` is no
    // longer produced (row 39): a reader keys by key_hash.
    struct SlotPixels {
        u64            texture{};
        std::string    key;
        model::Sha256  key_hash{};
    };
    Result<SlotPixels> slot_pixels(const codecs::MaterialRef&, Symbol64 input, u32 max_side) const;
    // decode_texture_mip over many textures on a worker pool. `done(i, mip)` runs on a worker thread, once per index
    // started before `deadline`; the rest are skipped. Returns how many were started.
    std::size_t decode_texture_mips(std::span<const u64> textures, u32 max_side, std::chrono::steady_clock::time_point deadline,
                                    const std::function<void(std::size_t, Result<importers::DecodedMip>)>& done) const;
    // Installs `tinted` (tint_texture of `target.base_texture`) as one undo entry. A white Multiply is the identity
    // (TEX.TINT.IDENTITY), so it resets the input instead and `tinted` is not read.
    Status apply_texture_tint(const codecs::MaterialRef&, codecs::EditScope, const TintTarget&, Rgb linear, model::TintMode,
                              model::TextureBody tinted, const model::HueShift& hue = {});
    // A HueShift of the input's BASE map (never of its current tint), encoded here, synchronously.
    Status set_material_texture_hue_shift(codecs::MaterialRef, codecs::EditScope, u64 input, Rgb picked_srgb, const model::HueShift&);
    // apply_texture_tint with the decode and encode done here, synchronously, in the mode default_tint_mode picks.
    Status set_material_texture_tint(std::span<const ActorId>, codecs::MaterialRef, codecs::EditScope, u64 input, Rgb srgb);
    // Route 4: the material becomes an authored MaterialBody on the closest colourable row, and the run rows of the
    // models that draw it switch to that row. Refused, with the reason, where those rows can't be switched alone or
    // the target reads GI differently. A target with no slot for some stock maps (plan.dropped) converts only with
    // drop_maps; otherwise it refuses MAT.CONVERT.DROPS_MAPS with dropped_maps_sentence.
    Status convert_material_to_standard(std::span<const ActorId>, codecs::MaterialRef, codecs::EditScope, bool glow, bool drop_maps = false);
    // The plan convert_material_to_standard would apply, or the sentence it would refuse with; nothing changes.
    Result<codecs::ConvertPlan> plan_material_conversion(const codecs::MaterialRef&, bool glow) const;
    static std::string dropped_maps_sentence(const codecs::ConvertPlan&);
    // What the Material panel offers for a control routed to Convert: refused (why), a lossless conversion, or a lossy
    // one that runs only as an explicit choice naming the dropped maps. material_routes reaches Convert only after
    // routes 1 to 3 failed for that control, so a lossless route 2 never sits behind this offer.
    enum class ConvertOffer : u8 { Refused, Lossless, LossyByChoice };
    struct ConvertChoice {
        ConvertOffer offer{ConvertOffer::Refused};
        std::string  sentence;
    };
    ConvertChoice convert_choice(const PanelMaterial&, bool glow) const;

    // Texture slots (MATERIALS_SPLITTER §6.8, P8): Replace, Use a texture from this map, Save as PNG, Reload and
    // Reset, each change one undo entry. A slot samples the edit's Document map (imported or tinted), else the
    // edit's choice of map texture, else the material's binding, else the shaderset element's default.
    enum class SlotKind : u8 { Stock, Imported, Tinted, MapTexture };
    struct MaterialSlot {
        Symbol64                     input{};
        codecs::InputRole            role{};
        SlotKind                     kind{SlotKind::Stock};
        u64                          texture{};        // a Document texture's name, or the stock key (MapTexture included); 0: none
        std::optional<ResourceId>    document;         // the bound Texture resource: Imported, Tinted, or a streamed MapTexture's copy
        u32                          import_format{};  // what Replace encodes to (stock_input_format); 0 with `why`
        std::optional<importers::CensusSlot> census;   // the census row import_format came from
        std::string                  why;              // non-empty: the slot can't be replaced, and why
        std::optional<TextureSource> source;           // Imported: the file, for Reload
        SourceState                  source_state{SourceState::NotRecorded};
    };
    Result<MaterialSlot> material_slot(const codecs::MaterialRef&, Symbol64 input) const;
    // Replace and Reload decode and encode here. It reads nothing from the controller, so it runs off the UI thread.
    struct SlotImport {
        std::filesystem::path      file;
        SourceStamp                stamp;   // taken before the file is read: a write during the import shows as Changed
        importers::TextureImportResult texture;
    };
    // With `census`, a gradient alpha on a BC1 slot encodes to the alpha-capable format the census lists for it.
    static Result<SlotImport> import_slot_file(const std::filesystem::path&, u32 dxgi_format, codecs::InputRole,
                                               std::optional<importers::CensusSlot> census = {}, codecs::BcEncoder* gpu = nullptr);
    // Binds the import to the slot as map_scoped(level, "tex/<stem>/<n>"), dropping the slot's tint or map texture.
    // When the slot already holds an import of the same file this is Reload: that texture's body changes in place.
    Status replace_material_texture(const codecs::MaterialRef&, codecs::EditScope, Symbol64 input, SlotImport imported);
    // Synchronous import_slot_file + replace_material_texture, for tests and scripts; the panel runs the import as a job.
    Status replace_material_texture_file(const codecs::MaterialRef&, codecs::EditScope, Symbol64 input, const std::filesystem::path&);
    Status reload_material_texture(const codecs::MaterialRef&, codecs::EditScope, Symbol64 input);
    // The stock maps the level's static props' materials bind to inputs of `role`, sorted by key.
    std::vector<u64> map_textures(codecs::InputRole) const;
    Status use_map_texture(const codecs::MaterialRef&, codecs::EditScope, Symbol64 input, u64 stock_texture);
    // Back to the material's own map; the slot's imported or tinted map is removed with it.
    Status reset_material_texture(const codecs::MaterialRef&, codecs::EditScope, Symbol64 input);
    // An image file as a new project texture that a component's texture field names (a Decal's Colour, ...): the
    // texture and the field write are one undo step. Encodes as a material slot of `role` off the census. Returns its name.
    Result<u64> import_component_texture(ActorId, int component_index, FieldId, codecs::InputRole, const std::filesystem::path&);
    // Its two halves. The encode reads nothing from the controller, so the Decal card runs it off the UI thread
    // (ComponentTextureJob); the apply is the one undo step and names the texture after imported.file.
    static Result<SlotImport> encode_component_texture(codecs::InputRole, const std::filesystem::path&);
    Result<u64> apply_component_texture(ActorId, int component_index, FieldId, SlotImport imported);
    // Save as PNG: the largest mip of what the slot samples.
    Result<std::vector<u8>> material_slot_png(const codecs::MaterialRef&, Symbol64 input) const;
    struct MeshExportOptions {
        bool keep_world_position{};   // each node carries its prop's world pose; otherwise every node sits at the origin
        bool every_lod{};             // one node per LOD tier, named <name>_LOD<n>; otherwise the near tier only
        // Also every object parented under each selected one, each node placed relative to the selected object as
        // the game shows it (the selected object's scale kept, its position and rotation dropped unless kept above).
        bool whole_object{};
        std::optional<std::size_t> part;   // only this entry of mesh_export_parts(the one selected object, whole_object)
        bool maps{true};   // false: the slots only name their game material, for a copy that is linked back to it
    };
    // The models an export writes for `object`, one node each: its static instance model first, then its CInstanceModelCR
    // rows (not the lowspec row, which PC never draws), then with whole_object its child objects' models. Names are unique:
    // the object's name, plus "/<model name>" when that object draws more than one model.
    struct MeshExportPart {
        ActorId     actor{};
        u64         model{};
        std::string name;
        bool        primary{};   // the actor's first model: the one prop_material_slots describes
    };
    std::vector<MeshExportPart> mesh_export_parts(ActorId object, bool whole_object) const;
    // Export mesh: the props' geometry as one binary glTF, one node per model (per LOD with every_lod), with UV0, the
    // lightmap UV as TEXCOORD_1, normals and tangents. Each material slot is named "emk2:<game material>:<readable name>"
    // (GltfMaterial::game_material; the readable name is the names table's, else an import's source material name) and
    // embeds the maps it samples. Each node's extras carry emk2_part "<object nodeid>:<model>", both 16 hex. A model
    // that cannot be written while others can is left out with a warning in the result's diagnostics, as are mesh-list
    // (CModelCR) models. The bytes go to `out`, a file or a SameBytes/HashInput sink: the ids are spelled only there.
    Status export_mesh_glb(std::ostream& out, std::span<const ActorId>, MeshExportOptions) const;
    // export_mesh_glb written to `file` (through a temporary beside it). Refuses MESH.EXPORT.GAME_FOLDER for a file inside
    // `game_folder`: exports never go into the game install.
    Status export_mesh_file(std::span<const ActorId>, MeshExportOptions, const std::filesystem::path& file,
                            const std::filesystem::path& game_folder) const;
    const TextureSources& texture_sources() const noexcept { return texture_sources_; }

    // M3c, the Inspector's Collision section for imported models: sets the preset, or the surface
    // type, on every actor in `actors` that carries imported collision, as ONE undo entry. Actors
    // without it are skipped.
    Status set_collision(std::span<const ActorId> actors, codecs::CollisionPreset);
    Status set_collision_surface(std::span<const ActorId> actors, u64 surface);
    // The Custom preset: these exact flags and masks, set with the preset as one undo entry.
    Status set_collision_custom(std::span<const ActorId> actors, const codecs::BodyFilter&);
    // How the collision is built from the model's triangles, on the actors whose collision is generated from a
    // model (imported or carried); others are skipped. One undo entry.
    Status set_collision_shape(std::span<const ActorId> actors, codecs::CollisionShape);
    // Make grabbable / Make not grabbable on level surfaces: each actor that owns collision gets its body word's
    // stock twin across bit19 (codecs::plan_grab_edit), as ONE undo entry. Refuses, changing nothing, when an
    // actor has no stock twin or ships in bodies of different words.
    Status set_surface_grabbable(std::span<const ActorId> actors, bool grabbable);
    // The corpus shaderset bytes the picker and the import read, keyed by asset.
    bool shaderset_bytes(u64 shaderset, std::vector<u8>& out) const;
    // Serves stock materials and instanced-model headers by (type hash, key), as stock_materials reads them.
    codecs::StockFileRead stock_file_reader() const;
    u8 level_lit_k() const;   // the GI k lit static rows of this level read; 0 when none is lit
    // The imported mesh (name, drawn movable) an actor draws, or that `mesh` is; nullopt for anything else.
    std::optional<std::pair<u64, bool>> drawn_import_of(ActorId) const;
    std::optional<std::pair<u64, bool>> drawn_import_of(ResourceId mesh) const;
    std::vector<codecs::MeshVertexElement> backdrop_vertex_elements(model::BackdropPiece) const;
    Status delete_selected();
    // MCP A3: the agent's object writes. Each is one undo entry (one step of an open BatchScope). `to` holds one
    // world transform per actor in `ids`; an unchanged one is skipped.
    Status move_actors(std::span<const ActorId> ids, std::span<const Transform> to);
    Status delete_actors(std::span<const ActorId> ids);
    // Removes the level's inherited (non-kit) rows of one sound table, or its stored sound volumes, as one
    // undo entry. `kits` resolves the level's kit instances; an unreadable one refuses (IH.KIT_UNKNOWN).
    // `keep_script_host_sounds`: a template's strip (persist::sound_rows); the Level Rules command leaves it off.
    Status remove_inherited_sound(persist::InheritedSound, std::span<const kits::Kit> kits, bool keep_script_host_sounds = false);
    // Sorted nodeids owning a carried CR15NetCustomization or CDialogue2 record (persist::sound_owners); empty when unread.
    std::span<const u64> sound_owners() const noexcept;
    // 0 when the level's load list gives `model` no skeleton (a rigid model); otherwise a key equal for models built on
    // byte-identical skeletons (importers::listed_model_skeletons).
    // A model the level does not list takes the catalog's key (same hash), so other levels' models gate alike.
    u64 model_skeleton(u64 model) const;
    // The Model card's All levels: catalog models built on `own`'s skeleton key (rigid: every rigid one), `own` excluded.
    std::vector<const importers::CatalogModel*> other_level_models(u64 own) const;
    Status remove_sound_volumes();
    Status duplicate_selected();
    Status duplicate_selected(Vec3 light_aside);   // as above; selected lights land `light_aside` from their sources
    Status duplicate(std::span<const ActorId>);   // copies each subtree and selects the copies

    // BAKE_LIGHTS_AUTHORING §6.2, frozen by LS0; packet LU builds the bodies (light_ops.cpp). Every edit is one
    // journaled undo entry through persist::author_*_light, refused before journaling when illegal (§4.1).
    // Script verbs: light.add, light.set, light.move, light.use, light.attach, light.dup, light.delete.
    Result<LightId> add_light(LightKind, model::LightUse, const Trs& at);   // selects it
    Status set_light_fields(LightId, const model::LightFields&);           // Inspector drags coalesce to one entry
    // LU (approved addition to the LS0 freeze): ends the Inspector gesture, so the next set_light_fields starts a
    // new undo entry. Selecting, undo, redo and every other light edit end it too.
    void   end_light_edit() noexcept { light_edit_key_ = {}; }
    Status set_light_use(LightId, model::LightUse);
    // One change to many lights as one undo entry; `use` also sets what each is used for. `edit` must leave `sun`
    // alone: a level has one, so set_light_fields moves it.
    Status edit_lights(std::span<const LightId>, const std::function<void(model::LightFields&)>& edit,
                       std::optional<model::LightUse> use, std::string label);
    Status set_light_pose(LightId, const Trs&);                            // commits a gizmo drag
    Status rename_light(LightId, std::string);
    Status attach_light(LightId, std::optional<ActorId>);                  // keeps the world pose
    Result<std::vector<LightId>> duplicate_lights(std::span<const LightId>);
    // Lights wave 2 (additive): each copy lands `aside` (world metres) from its source. The viewport passes the
    // view's right axis, so a copy sits beside its source on screen; the one-argument form keeps 0.5 m along +X.
    // A copy moves with its source's owner, or with that object's copy when `owner_copies` (object id -> copy) has one.
    Result<std::vector<LightId>> duplicate_lights(std::span<const LightId>, Vec3 aside,
                                                  const std::unordered_map<u32, ActorId>& owner_copies = {});
    // One copy of a set of objects and lights. An object's parts, and the lights that move with it, come along and keep
    // their places in it.
    struct CopySet {
        std::vector<ActorId> objects;
        std::vector<Trs>     object_places;   // beside `objects`; empty: where the originals stand
        std::vector<LightId> lights;
        std::vector<Trs>     light_places;    // beside `lights`; not used for a light that moves with a copied object
    };
    struct ObjectCopies {   // each original beside its copy, parts included
        std::vector<ActorId> originals, actors;
        std::vector<LightId> light_originals, lights;
    };
    // Copies each set, as one undo step, and selects the copies. Links between members of a set point at its copies,
    // links to anything else stay. A script that names a member gets a copy of its own per set, and a note says so
    // (copy_note). Inside an open BatchScope it joins that step, and a refusal leaves the rollback to that scope.
    Result<std::vector<ObjectCopies>> copy_objects(std::span<const CopySet>, const std::string& label);
    // `lights` and those that move with one of `actors`, in the document's order.
    std::vector<LightId> lights_with(std::span<const ActorId> actors, std::span<const LightId> lights) const;
    Status delete_lights(std::span<const LightId>);                        // legal on every level (D4)
    Status make_level_all_visible();                                       // optional user choice (packet AV)
    void   select_light(LightId, bool add_to_selection);
    // UI_GIZMOS G4 (frozen §3.3). Clears the actor selection; select(actors) clears this. A light is found by its
    // engine id, then by row, and selected as that Document light, so the light tools edit it; an attached one
    // selects its owner (F5); one that is gone clears the selection. A shape group is read-only: Delete and
    // Duplicate refuse it.
    void select_scene_object(std::optional<SceneObjectRef>);
    std::optional<SceneObjectRef> scene_object() const noexcept { return selection_.scene_object(); }
    // F on the selected lights: each light's range sphere, or 1 m about it for a directional or range-less light.
    std::optional<Aabb> selected_light_bounds() const;
    // A gizmo drag moves the light's preview only (listeners on_light_preview); set_light_pose commits it.
    void   preview_light_pose(LightId, const Trs& world);
    using LightPreviewListener = std::function<void(LightId, const Trs&)>;
    void   on_light_preview(LightPreviewListener listener) { light_preview_listeners_.push_back(std::move(listener)); }

    // Copy keeps the selection's subtrees; Cut copies and then deletes them. Paste duplicates the
    // originals while they still exist in this document, else re-adds the copies in place as ONE
    // undo entry. Into another level only objects that carry no mesh or other resource paste; the
    // rest are refused until the Content browser can copy what they use.
    Status copy_selection();
    Status cut_selection();
    Status paste();
    const ActorClipboard& clipboard() const noexcept { return clipboard_; }
    bool   can_paste() const;   // reads the system clipboard only when its sequence number moved

    // The names Edit > Undo and Redo show; empty when there is nothing to undo or redo.
    std::string undo_label();
    // "Undo history before <edit> isn't available after reopening" while there is nothing to undo
    // because a reopened project's history starts after that edit; empty otherwise.
    std::string undo_unavailable_notice();
    std::string redo_label();
    Status reparent(std::span<const ActorId>, ActorId parent);   // engine parenting only
    bool   undo();
    bool   redo();
    // The history Edit > Undo and Redo walk, one step per undo() or redo(): the done steps oldest
    // first, then the undone ones, next redo first. Renames and rule edits sit where they were made.
    struct HistoryStep {
        std::string label;
        bool        done{};
        bool        agent{};   // an agent batch made it
    };
    std::vector<HistoryStep> history_steps();
    // Undoes or redoes one step at a time until `done` steps are done; false when a step refuses.
    bool jump_history(std::size_t done);

    // The Hierarchy's rename: a project-only display label, as in Unity. It never touches the
    // nodeid, which stock scripts reference by hash. An empty label restores the generated name.
    // Undoable in order with document edits; saved beside the project as `<project>.labels`.
    Status rename_actor(ActorId, std::string_view label);
    // Names an object the last document step added: undone and redone together with that step.
    Status name_added_actor(ActorId, std::string_view label);
    // Places a piece of any map with the user's own content it uses, as one undo step, and selects it. Content this map
    // holds already is shared; a name taken by something else is numbered. `at`: where its middle and lowest point go;
    // nullopt keeps its places.
    Status place_piece(const OwnPiece&, std::optional<Vec3> at, const std::string& label);
    // Many renames as ONE undo step named `label` (Find and replace, batch rename). Refused whole when an object is
    // gone; an object named twice takes its last name.
    Status rename_actors(std::span<const std::pair<ActorId, std::string>> renames, std::string label);
    // An undo step for data kept beside the level (the Scene list's folders). Calls `put(true)` now, put(false) on
    // undo and put(true) on redo. `joins_doc_step`: undone and redone together with the document step just made.
    Status push_side_edit(std::string label, std::function<void(bool after)> put, bool joins_doc_step = false);

    // G3b: sets one value of the level's stock rules file `stock` (Level & Rules); a value equal to
    // the stock one removes the edit. Refused and listed in Issues when out of the field's range. A
    // cross-field rule the edit breaks (a private mercy lead below the public one) is listed as a
    // warning, and export refuses until it is fixed. Undoable in order with document edits.
    Status set_rule(const StockRulesFile& stock, const std::string& path, double value);

    // G1: places a new spawn point for `team` beside a spawn it copies, numbered by the gameplay
    // facade (slot + 100 * team), and selects it so the gizmo can move it. One undo entry.
    // With no spawn in the level to copy, it copies one from a stock level (donor_level_names) and places it at
    // `where` when given, else where the donor stood; an info line names the level it came from.
    Status add_spawn(model::gameplay::Team team, std::optional<Trs> where = std::nullopt);
    // add_spawn placed exactly at `at`, even when the level has a spawn to copy beside (the agent's create).
    Status add_spawn_at(model::gameplay::Team team, const Trs& at);
    // The one-click fix of VAL.SPAWN.TEAM_EMPTY: adds the validator's spawn_shortfall() (an arena's primary
    // too) in rows from `near`, borrowing from a stock level as add_spawn does. One undo entry per spawn point.
    Status add_missing_spawns(Vec3 near);
    // The one-click fix of VAL.SPAWN.DUPLICATE_ID (controller_spawn_ids.cpp): of `actors`, the lowest-id spawn point
    // keeps its id and each other one carrying the same id takes the lowest free id in that id's team range. One undo
    // entry; refused, changing nothing, when the id is in no team range or the range has too few free ids.
    Status give_free_spawn_ids(std::span<const ActorId> actors);
    // The one-click fix of a missing mode object (ValidationIssue::restores_kit): kit `key` inserted missing-only, so
    // the deleted stock pieces come back beside the ones left, or at `near` when none are.
    Status restore_from_kit(std::string_view key, Vec3 near);
    // A map made from a template against what that template keeps today (controller_kits.cpp): the source's
    // objects its shell keeps that the map lacks, and the map's sounds whose transform collapsed (a zero
    // orientation or scale). Empty for a map not made from a template.
    struct TemplateGap {
        std::string          template_title;
        std::string          source;          // the template's source level
        std::vector<u64>     missing;         // source nodeids, ascending
        std::vector<ActorId> silent_sounds;
    };
    TemplateGap template_gap() const;
    // Puts back what template_gap finds as one undo step: each missing object with its components, placed at
    // its stock offset from the nearest kept gameplay piece (a goal) as that piece now stands, scale included,
    // and each collapsed sound at its stock pose. No other object changes.
    Status restore_template_pieces();
    // A template map's Sounds with an empty position (saved before new components started at identity) are given their
    // stock position as one undo step, with Info TEMPLATE.SOUND_HEALED. open_project runs it, so
    // TEMPLATE.SOUND_EMPTY_POSITION does not reach Before you go for a reopened map.
    Status heal_silent_sounds();
    // Test hook: the first Sound with a position gets scale 0, as a project saved before 0.1.19 holds it.
    Status silence_first_sound_for_test();
    // PLACE: a new object at `at` carrying a CEventCR with one box, selected so the box-volume card and
    // handles edit it. One undo entry.
    Status add_trigger_volume(const Trs& at);
    // W4-F5b: a trigger volume whose enter event is the land zone's (gamemode_parts.hpp). One undo entry, selected.
    Status add_land_zone(LandZone, const Trs& at);
    // The volumes above and the audio objects below: a new object at `at` holding `volume`, named after `name`, as one
    // undo entry `label`.
    Status add_event_volume(const Trs& at, Result<model::ComponentInstance> volume, std::string_view name, std::string_view label);
    // W4-F15a (audio_parts.hpp): an ambient sound playing `event` (from the game's banks) within that event's stock
    // audible distance, or a sound point scripts post events on. One undo entry each, selected.
    Status add_ambient_sound(u32 event, const Trs& at);
    Status add_sound_point(const Trs& at);
    // PARTICLES P5: stock effect `effect` (an EffectCatalog name) at `at` on a new object, or with `on` on that object,
    // offset to `at`'s position. The fields placement does not set come from the effect's donor row. One undo entry,
    // the object selected. FROZEN: the agent's create form (P4) calls it.
    Status add_particle_effect(u64 effect, const Trs& at, std::optional<ActorId> on);
    // B7 (persist::author_sound_zones): the stored scene's sound zones; nullopt without a readable scene file.
    std::optional<codecs::SoundVolumesData> sound_zones() const;
    // The reverbs a zone may send to: the banks' auxiliary buses and those this level's zones already use, sorted.
    std::vector<u32> sound_zone_buses() const;
    // A zone of one box and one aux send, one undo entry; `index` gets its position. No `bus`: the one this level's
    // zones use most, else the banks' first auxiliary bus.
    Status add_sound_zone(const persist::SoundZoneBox&, std::optional<u32> bus, f32 level, u32* index = nullptr);
    // One zone edited (persist::apply_sound_zone_edit), one undo entry. A bus must be one sound_zone_buses lists.
    Status set_sound_zone(u32 index, const persist::SoundZoneEdit&);
    Status delete_sound_zone(u32 index);
    // The object's ambient sound set to `fields`, one undo entry. A new event must be in the game's banks (refused while
    // the sound list is unread); the distance must be above 0.
    Status set_ambient_sound(ActorId, AmbientSoundFields fields);
    // Validation's AUDIO.NEVER_AUDIBLE fix: the audible distance stock levels use for the object's sound.
    Status fix_ambient_sound_distance(ActorId);
    // PLACE2: a copy of a stock spawn orb at `at` and a new destination locator beside it, the orb's
    // destination pointed at the new locator; the orb is selected. One undo entry.
    Status add_teleport(const Trs& at);
    // FROMSCRATCH K3 (§10.5): inserts kit `key` at `at` as ONE undo entry (controller_kits.cpp).
    Status add_kit(std::string_view key, const Trs& at, persist::KitFill fill);
    // K8: several kits as ONE undo entry, in insertion order (a required kit first): "Add Combat too".
    // A kit that needs another kit's content the level lacks brings that kit along in the same entry,
    // with an Info KIT.REQUIRES.ADDED naming it; KIT.REQUIRES stays only when that kit cannot be read, or with
    // `bring_required` off (place_kit_attempt brings the needed kit from its shelf instead).
    Status add_kits(std::span<const std::string> keys, const Trs& at, persist::KitFill fill, bool bring_required = true);
    // K8: the same insertions for kits already in memory (the Content panel tests), and data/kits.
    Status add_kit(const kits::Kit&, const persist::KitData&, const Trs& at, persist::KitFill fill);
    Status add_kits(std::span<const kits::Kit>, const persist::KitData&, const Trs& at, persist::KitFill fill,
                    bool bring_required = true);
    // U2: the stock canvas kiosks on the roster's levels, and one inserted verbatim as an in-memory kit.
    Result<std::vector<persist::StockKiosk>> stock_kiosks(const std::filesystem::path& roster) const;
    Status add_stock_kiosk(const persist::StockKiosk&, const Trs& at);
    // The kiosks the Library and the Add menu offer (data/ui/library_kiosks.tsv).
    Result<std::vector<persist::LibraryKiosk>> library_kiosks(const std::filesystem::path& roster) const;
    Status add_library_kiosk(const persist::LibraryKiosk&, const Trs& at);
    // U1b: "Add Button". Inserts the first template (read_stock_button_templates) that plans as a kit.
    Result<std::vector<persist::StockKiosk>> stock_button_templates(const std::filesystem::path& roster) const;
    // Loads up to kButtonSurveyLevels stock levels and picks the template to copy. Touches no controller state,
    // so the UI runs it on a worker. `skipped` gets a warning for each level that failed to load.
    static Result<persist::StockButtonPick> survey_stock_buttons(const std::filesystem::path& corpus,
                                                                 std::span<const persist::StockKiosk> templates,
                                                                 Status& skipped);
    Status add_stock_button(const persist::StockButtonPick&, const Trs& at);
    Status add_stock_button(std::span<const persist::StockKiosk> templates, const Trs& at);   // survey, then add
    // R-SCREEN: "New screen". Surveys the levels of the stock kiosks, then the rest of the roster's levels, for a
    // stock screen to copy (pick_stock_screen), until kButtonSurveyLevels levels hold a pressable screen and one of
    // them can be copied; touches no controller state, so a worker may run it.
    static Result<persist::StockButtonPick> survey_stock_screens(const std::filesystem::path& corpus,
                                                                 std::span<const persist::StockKiosk> kiosks,
                                                                 const std::filesystem::path& roster, Status& skipped);
    // SCREENUI P5 "Add to this level" from the library: up to kLibraryDonors actors showing `canvas` whose kit builds
    // (stock_kiosk_kit), on the levels of `levels` whose archive loads it, world screens first within a level.
    // `levels` is searched in order, so the open level's stock name goes first to copy within the level. Worker-safe,
    // like survey_stock_screens.
    static constexpr std::size_t kLibraryDonors = 8;
    static Result<std::vector<persist::StockButtonPick>> find_library_screen(const std::filesystem::path& corpus, u64 canvas,
                                                                             std::span<const std::string> levels, Status& skipped);
    // Adds the first donor that inserts (a kit can build and still not place, e.g. KIT.FRAME_UNKNOWN); a failed try
    // changes nothing. Refuses with the first donor's reason when none inserts.
    Status add_kit_shown_at_start(const kits::Kit&, const Trs& at);
    Status add_library_screen(std::span<const persist::StockButtonPick> donors, const Trs& at, bool visible_at_start);
    // A donor this level already holds is copied as copy_screen copies it, without the changes made to it; the kit
    // path would refuse it KIT.ALREADY_HAS, a rule for kits, not for another copy of a screen.
    Status add_stock_screen(const persist::StockButtonPick&, const Trs& at, bool visible_at_start = false);
    // "Another of this screen": the screen and every piece its library kit lists (persist::stock_kiosk_kit) copied as
    // Duplicate copies them, with new names and rows and links among the pieces following the copies, the screen
    // standing at `at`. visible_at_start clears DisableComponentOnInit on every piece of the copy, whatever the source
    // starts as; a script the copy runs can still hide it later. With `stock`, the screen's own game level, the copy
    // looks as the game made it, whatever was changed on the screen. One undo entry; the copies are selected.
    Status copy_screen(ActorId screen, const Trs& at, bool visible_at_start, const model::Document* stock = nullptr);
    // Clears DisableComponentOnInit on `actors`, as copy_screen's visible_at_start does. No undo entry when all start on.
    Status show_at_level_start(std::span<const ActorId> actors);
    // Points scripts naming a kit member's stock nodeid at the piece the kit minted for it (persist::
    // author_follow_minted_members). One undo entry; OK and no entry when nothing names one.
    Status follow_minted_members(std::span<const std::string> keys);
    static std::filesystem::path kits_directory();
    // The data folder that holds `folder` ("objects", "evidence"): beside the kits in a checkout, beside the program
    // once the kits are generated in the user's own folder, which has kits, modes and templates only.
    static std::filesystem::path data_folder_with(std::string_view folder);
    const EditorLabels& editor_labels() const noexcept { return labels_; }
    bool labels_dirty() const noexcept { return labels_ != saved_labels_; }   // unsaved renames
    u64  label_revision() const noexcept { return label_revision_; }          // bumps on every rename, undo or redo

    // Cleared whenever the document is replaced: ActorIds repeat across documents, so a kept set
    // would hide or lock an unrelated actor in the next level.
    ActorVisibility&       visibility() noexcept { return visibility_; }
    const ActorVisibility& visibility() const noexcept { return visibility_; }

    // The Inspector's in-place edit: `text` typed into `row`. Transform rows edit `actor`'s
    // position, Field rows the field of `actor`'s component at `component_index`, Look rows the
    // level look. A value that does not parse changes nothing and returns Blocking.
    Status commit_inspector_text(const InspectorRow& row, std::string_view text, ActorId actor = {},
                                 int component_index = -1);
    // Inspector framework entries (WEEK_PLAN_1016 s2.3). Field writes on any number of actors are ONE undo entry.
    Status commit_component_fields(std::span<const FieldWrite>, std::string label);
    Status replace_component(ActorId, int component_index, model::ComponentInstance next, std::string label);
    Status swap_static_model(ActorId, Symbol64 instance, u64 next_model, std::string label);   // F3: rows rebuilt from the new model
    // A stock model this level draws nowhere has no asset row; the swap then writes the model's rows from a stock level
    // (EditOps::stock_level_of, stock_template) and gives the prop its own row of it, in the same undo entry, with an
    // Info (UI.MODEL.ROWS_CARRIED). No other prop is placed. A model no stock level draws is refused by name
    // (UI.MODEL.NO_STOCK_LEVEL).
    Status add_component(ActorId, CsNameHash system, model::ComponentInstance init, std::string label);   // B0c
    // Each system added with its default fields, all as ONE undo entry; a refusal takes back the earlier adds.
    Status add_components(ActorId, std::span<const CsNameHash> systems, std::string label);
    struct ComponentAdd {
        ActorId    actor{};
        CsNameHash system{};
    };
    Status add_components(std::span<const ComponentAdd>, std::string label);   // the same for many objects, one undo entry
    // The parts an object still lacks to work in the game: add_components() adds them in the same undo entry.
    using MissingParts = std::vector<CsNameHash> (*)(const model::Actor&);
    static void set_missing_parts(MissingParts);
    // W3-F4: completes the prop the last placement put down (ui::place_prop): `systems` that `drawn` lacks are added
    // to it and every one of `parts` has its collision built as `shape`, inside that placement's undo entry, so the
    // prop is one undo step. Refused, writing nothing, when the last edit is not a placement still open for joining.
    Status finish_placed_prop(ActorId drawn, std::span<const ActorId> parts, std::span<const CsNameHash> systems,
                              codecs::CollisionShape shape, std::string label);
    // FWR-56: `parts` (authored in order, each against the level the earlier ones leave) joined to the last
    // placement's undo entry as one compound. Refused, writing nothing, when the last edit is not a placement still
    // open for joining (finish_placed_prop's check). No parts: nothing to join, nothing written.
    Status join_last_placement(std::vector<persist::AuthoredCommand> parts, std::string label);
    // The serial the newest placement keyed its undo entry with, while that entry is still the last edit and open for
    // joining; 0 once anything else follows. An observer of edits tells "a placement just finished" by its change.
    u64 open_placement_serial() const;
    // W3-F4: the static prop's row `instance` changed to `next_model` (author_swap_static_model) and the prop then
    // completed as finish_placed_prop does, as ONE undo entry. A refusal anywhere leaves the level and history as they were.
    Status swap_static_model_as_prop(ActorId, Symbol64 instance, u64 next_model, std::span<const CsNameHash> systems,
                                     codecs::CollisionShape shape, std::string label);
    // An imported static model made a movable one as ONE undo entry, laid out as stock's moving arena doors: transform
    // staticactor 0, CInstanceModelCR in place of the static row and its level box, a bounding sphere, a CPhysicsCR body
    // taken from the model (so collision moves with the object) and a CR15NetIdCR network id. UI.MOVABLE.* refusals.
    Status make_movable(ActorId, std::string label);
    // Each object gets the arena tube doors' mover rows as ONE undo entry: two CPlatformCR rows, kMoverOpen sliding it
    // from its place by `offset` in `duration` seconds and kMoverClose sliding it back (linear, they stop at the end),
    // which the mover starter's EnablePlatformNodes run. An imported Static model is made movable first; rows of an
    // earlier call are replaced. UI.MOVER.* refusals; a refused object leaves every object unchanged.
    // `turn` (degrees per axis) also turns it by that much on the open and back on the close, through the rows' spin;
    // a turn alone (offset zero) is allowed and slides it by kMoverTurnPath.
    Status make_mover(std::span<const ActorId>, Vec3 offset, f32 duration, std::string label, Vec3 turn = {});
    // One object's platform rows set to `legs` (each added, or replaced in place) and the rows named in `drop` removed,
    // as ONE undo entry, with make_mover's checks: an imported Static model is made movable first. W2-PATH's legs.
    Status set_platform_legs(ActorId, std::span<const PlatformLeg> legs, std::span<const Symbol64> drop, std::string label);
    // The per-object checks make_movable and make_mover's loop run, without writing (PREFABS: the Make it move menu).
    Status movable_refusal(ActorId) const;
    Status mover_refusal(ActorId) const;
    Status remove_component(ActorId, int component_index, std::string label);                             // B0c
    // A drag's field values before commit: no undo entry, cleared by commit or cancel.
    void   preview_component_fields(std::span<const FieldWrite>);
    void   cancel_component_preview();
    std::span<const FieldWrite> component_preview() const noexcept { return component_preview_; }
    Status submit_command(persist::AuthoredCommand, std::string label);
    std::span<const kits::CarriedSourceRow> carried_rows() const noexcept { return carried_rows_; }   // the mode checklist's
    const model::Resource* look_resource() const noexcept;   // the PostProcessSettings resource

    // PH1, the Inspector's Physics section: sets `knob` on every actor in `actors` that carries it,
    // as ONE undo entry. An out-of-range value changes nothing and is listed in Issues.
    Status set_physics(std::span<const ActorId> actors, model::physics::Knob, f32 value);
    // Puts each actor back to its own stock value; an actor with no stock value is left as it is.
    // Resetting Mass also restores Override mass, in the same undo entry.
    Status reset_physics(std::span<const ActorId> actors, model::physics::Knob);
    // "Players can pick it up": adds or removes the grab stack on every object in `actors` not already so, as ONE undo
    // entry. On also gives an object what it lacks (an imported model a body that moves, any body its network part);
    // off takes that part off an imported one again. The selection is kept.
    Status set_grabbable(std::span<const ActorId> actors, bool on);
    // "Moves when hit": the network part alone. Off refuses while players can pick the object up.
    Status set_moves_when_hit(std::span<const ActorId> actors, bool on);
    // Why the object can never move freely; ok when it does or can.
    Status loose_refusal(ActorId) const;
    // The open level's stock physics values, read from the corpus on first use per document.
    const PhysicsStock& physics_stock();

    Result<std::filesystem::path> export_map(const ExportOptions&);
    // The last custom-mode package export_map wrote, as its digest (FWR-119); nullopt before one.
    std::optional<foundation::HexKey> last_package_digest() const { return last_package_digest_; }
    // Play and Export call this first: while an error is listed it returns every error sentence and
    // adds a "stopped" summary to issues().
    Status refuse_on_validation_errors(std::string_view what);
    // The game mode's checks Export runs before it writes (model::mode::mode_issues); Preflight lists the same.
    // Cached: recomputed only when the document, the mode, the graphs or the project's events change.
    std::vector<Diagnostic> mode_checks() const;
    std::size_t             mode_check_builds() const noexcept { return mode_check_builds_; }
    // The mode the checks and Export see: the stored spec with the rule edits and the preset's family.
    model::mode::ModeSpec mode() const;
    // The game mode Play and Export use: the one chosen in Level & Rules, else a stock source's family, else
    // the mode the validator reads from the pieces. Its key is the family patterns and templates are offered for.
    const model::gameplay::Preset& play_preset() const;
    // Replaces the stored mode, and the rule edits when `rules` is given, as one undo step. With `keep_open`
    // the next keep_open call under the same label joins that step (typing a value) until seal_mode_step().
    Status set_mode(model::mode::ModeSpec next, std::optional<model::rules::Edits> rules, std::string_view label, bool keep_open = false);
    void   seal_mode_step();
    // A document command and a mode change as ONE undo step (the mode graph's Build and Unbuild): undo takes back
    // both, redo puts back both. With `rules` the rule edits are replaced in the same step (a preset applied and built).
    Status submit_with_mode(persist::AuthoredCommand, model::mode::ModeSpec next, std::string label,
                            std::optional<model::rules::Edits> rules = std::nullopt, CommandId join = {});

    // What the edit path actually did; --bench prints these to prove the path taken.
    struct Counters {
        std::size_t delta_batches{};
        std::size_t deltas{};
        std::size_t resets{};
        std::size_t hierarchy_rebuilds{};
        std::size_t publishes{};   // every document edit, undo, redo, open or close, whether or not it moved an actor
        std::size_t side_edits{};  // rule and label edits and their undo and redo, which publish nothing
    };
    const Counters& counters() const noexcept { return counters_; }

    std::span<const Issue> issues() const noexcept { return issues_; }
    void                   clear_issues() { issues_.clear(); }
    template <class Pred>
    void                   remove_issues_if(Pred pred) { std::erase_if(issues_, pred); }
    // For work that finishes outside an edit (Play, Export on a worker). UI thread only, like every edit.
    void                   report_issue(Issue issue) { issues_.push_back(std::move(issue)); }

    // The level's own problems (V1), re-checked after every edit. Export and Play refuse while any
    // of them is an error; the refusal repeats their sentences.
    const model::Validator& validation() const noexcept { return validator_; }
    // Custom mode: what keeps its settings from reaching every live instance of the rules graph. With
    // `write`, first writes them there (S3 param writers; one undo step for added rows, one for values).
    std::vector<Diagnostic> sync_mode_settings(bool write);
    // What the validator checks against: the carried set, the import poses and the bake's verdict.
    model::ValidationContext validation_context() const;
    // The open level's imported pose of an object, or nullptr (no scene import table, or the object was added since).
    const Trs* import_pose(u64 nodeid) const {
        if (!import_poses_) return nullptr;
        const auto it = import_poses_->find(nodeid);
        return it != import_poses_->end() ? &it->second : nullptr;
    }
    struct ShapeKeyCheck {
        std::string                       level, parent;
        std::vector<model::ShapeKeyClash> clashes;
        std::vector<std::string>          unread;
        bool                              keys_known{};   // the map's set composed and every co-loaded level read
        std::unordered_set<u64>           own;            // the composed set's shape ids
        const importers::CoLoadedShapeKeys* co_loaded{};
    };
    // The map's shape ids (the composed set the export writes) against the levels the game loads with it;
    // those levels' keys are read once per (level, parent).
    const ShapeKeyCheck& shape_key_check() const;
    // Every map0 key, any array, of the levels the game loads with the open level under `parent`.
    std::unordered_set<u64> co_loaded_shape_keys(std::string_view parent) const;

    // Level & Rules' Parent: one journaled edit, published and re-validated like any other.
    void set_parent_level(std::string_view name);
    // Level & Rules' Game mode (arena, combat, social; empty clears it): the stored mode the checklist reads.
    void set_level_mode(std::string_view mode_key);
    // The bake controller's verdict on the shipped lighting and reflections; re-checks the issues when
    // it changes. Reset to unknown on every open.
    void set_bake_delta(model::BakeDelta delta);
    const model::BakeDelta& bake_delta() const noexcept { return bake_delta_; }

    void subscribe(DeltaListener listener) { delta_listeners_.push_back(std::move(listener)); }
    void on_preview(PreviewListener listener) { preview_listeners_.push_back(std::move(listener)); }
    void on_selection(SelectionListener listener) {
        selection_listeners_.push_back(std::move(listener));
    }

    // The stock levels a piece the open level cannot copy from itself (a spawn, a blank object, a spawn orb) is
    // borrowed from, in order: the kits' source levels (data/kits names where each kit's pieces were captured),
    // the open level's mode first, then every other named level of the corpus. donor_level loads one (cached).
    std::vector<std::string> donor_level_names() const;
    const model::Document*   donor_level(const std::string& name) const;

    // One template placed at `at`, its references to `source`'s actors linked, as ONE undo entry named
    // `label`; selects the new object.
    Status place_template(const persist::ActorTemplate&, const Transform& at, const persist::SourceLevel& source,
                          const std::string& label);

private:
    Status apply_authored(Result<persist::AuthoredCommand>, std::string_view what);
    // add_spawn's body. `exactly_at` puts the copy at `where` even beside a source in this level; `id`
    // replaces the planned one (an arena's primary is kUnsetId). A `group` key joins the add to that undo step.
    Status place_spawn(model::gameplay::Team team, std::optional<Trs> where, bool exactly_at, std::optional<u32> id,
                       CommandId group = {});
    // add_kits' body: places exactly `group`; add_kits brings the kits a member needs and calls it again.
    Status add_kits_once(std::span<const kits::Kit>, const persist::KitData&, const Trs& at, persist::KitFill fill);
    // The single move-commit path: every transform writer ends here, and the TransformDependent hooks run here.
    Status commit_moves(std::vector<inspect::ActorMove>, std::span<const ActorNameHash> nodeids, const std::string& label,
                        std::vector<persist::AuthoredCommand> light_moves = {});
    Result<persist::AuthoredCommand> author_light_pose(const model::SceneLight&, const Trs& world) const;
    Status add_imported_lights(std::span<const importers::ImportedLight>, ActorId owner, CommandId key, const std::string& label);
    // Swaps each placed slot whose material `game_of` names to that game material (an import's Blender round trip).
    Status relink_game_materials(std::span<const ActorId> placed, const std::unordered_map<u64, u64>& game_of);
    // Gives each import record without a placement template one read off its copies, when every part has a copy.
    void   capture_import_placements();
    Status paste_copies(ActorClipboard&);
    // Gives every copied set its own copy of the scripts that name one of its originals, naming the copies instead. A
    // script whose named originals are all gone (they were cut) keeps its name and is pointed at the copies.
    // The script that moves a copied object along its path is on the level's script object, so it is copied as well.
    Status give_own_scripts(std::span<const ObjectCopies>, const std::string& label);
    Status delete_picked(bool keep_mover_scripts);   // kept by Cut: Paste points them at the pasted objects
    // Deletes the objects, their parts and the scripts that only move them.
    Result<persist::AuthoredCommand> author_removal(std::span<const ActorId>);
    Result<persist::AuthoredCommand> author_pasted_lights(const ActorClipboard&, std::span<const ActorId> placed);
    Status paste_from_other_project(const ClipboardPayload&);
    Status paste_piece(const OwnPiece&);
    Result<u32> bring_sound(const CustomSoundSet& from, const CustomSound&, const std::string& label);   // its event here
    ClipboardPayload payload_of(const ActorClipboard&) const;
    void   publish_clipboard();   // the system clipboard gets clipboard_ under a fresh copy id
    void   repair_opened_map(Status&, const std::string& agent_keys);   // a map file and an autosave get the same repairs
    void   heal_parent_links(Status&);   // on open: parent cycles and missing parents go to the top, one undo step
    void   heal_objective_rules(Status&);   // on open: a payload map saved with a capture point's clocks, one undo step
    void   heal_placed_objects(Status&);   // on open: placed objects an older editor saved get what new ones get, one undo step
    // placed_actor_template from the open level, else from the first donor level that has one (named in `borrowed_from`).
    Result<persist::ActorTemplate> placed_template(std::string name, std::string& borrowed_from) const;
    std::optional<Status> swap_with_stock_rows(ActorId, Symbol64 instance, u64 next_model, const std::string& label,
                                               std::span<const Diagnostic> refusal);
    // The map name an edit files its copies under (`own`: the map's own, never the stock level's). A map with
    // none is given the derived one now, with an Info, and it stays editable in the Play panel.
    std::string edit_map_name(bool own = false);
    // Adds `templates.size()` actors through `add_one(i)`, parents each under `parents[i]` (an earlier
    // index) and points the copies' references to `source`'s actors where they belong in this level
    // (persist::author_link_copies), as ONE undo entry, placed whole or not at all: any failure once a copy is
    // placed (an add, a reparent, the link or `finish`) takes the whole placement back out, so no copy is left
    // unlinked or without the records it carries. Selects the roots it placed. `finish` adds more under the same
    // undo key once every copy is placed and linked (placed[i] is templates[i]'s copy).
    Status place_linked(std::span<const persist::ActorTemplate* const> templates,
                        const std::function<Result<persist::AuthoredCommand>(std::size_t)>& add_one,
                        std::span<const std::optional<std::size_t>> parents, const std::string& label,
                        const persist::SourceLevel& source,
                        const std::function<Status(std::span<const ActorId>, CommandId)>& finish = {},
                        std::span<const model::FeatureOrigin> carried_from = {});
    // Links the placed copies' references under `key` and reports the dangling ones. `carried_from` are the
    // records the copies' templates had where they were copied (ActorClipboard::origins); the copies carry them
    // through persist::carried_origins in the same entry. They are never looked up by nodeid in this document.
    Status link_copies(std::span<const persist::PlacedCopy> copies, const persist::SourceLevel& source,
                       CommandId key, const std::string& label,
                       std::span<const model::FeatureOrigin> carried_from = {});
    // A copy's reference to an actor this level lacks: one Warning each, in issues(). `dangling` are
    // the ones placement found by value; the typed gameplay references are checked here.
    void report_missing_references(std::span<const ActorId> copies, Status& status,
                                   std::span<const persist::DanglingReference> dangling = {});
    Status apply_to_session(Result<persist::AuthoredCommand>);   // raises the writes it rejected
    void   show_preview(ActorId, const Transform&);
    void   clear_preview();
    bool   prune_selection();
    Status refuse(std::string code, std::string message);
    Status refuse_locked();
    void   remove_deleted_custom_wavs();
    void   publish_changes();                 // drains the stack's deltas to every listener
    void   publish_reset();
    void   note_family_rows();
    void   notify_selection();
    Status after_document_replaced(Status);
    Status open_or_refuse(const std::function<Status()>& open);
    Status open_project_file(const std::filesystem::path&);
    Status recover_autosave_file(const std::filesystem::path& autosave, const std::filesystem::path& project);
    Status author_physics(std::span<const std::pair<ActorId, f32>>, model::physics::Knob,
                          std::vector<persist::AuthoredCommand>& parts);
    Status commit_physics(std::vector<persist::AuthoredCommand> parts, model::physics::Knob);
    struct CollisionFieldEdit {
        FieldId           field;
        model::FieldValue next;
    };
    // A non-zero `join` adds the edit to that open group's undo entry.
    Status author_collision(std::span<const ActorId>, std::span<const CollisionFieldEdit>,
                            std::string_view label, CommandId join = {});
    Status collision_parts(const model::Actor&, const codecs::ActorCollision&, std::span<const CollisionFieldEdit>,
                           std::string_view label, std::vector<persist::AuthoredCommand>& parts);
    void   set_label(u64 nodeid, const std::string& label);
    void   publish_label_change(u64 nodeid);

    // A rename is undone when the document's undo depth still equals the depth it was made at:
    // then nothing done since is newer, so the two histories interleave in the order they happened.
    struct LabelChange {
        u64         nodeid{};
        std::string before;
        std::string after;
    };
    struct LabelEdit {
        std::vector<LabelChange> changes;   // applied in order, undone in reverse
        std::size_t              doc_depth{};
        u64                      serial{};
        std::string              label{"Rename"};
        std::function<void(bool after)> put;         // push_side_edit's step, which has no changes
        bool                     joins_doc_step{};   // as RuleEdit's
    };
    void put_labels(const LabelEdit&, bool after);
    // Rule edits interleave the same way; `serial` orders a rename and a rule edit made at one depth.
    struct RuleEdit {
        model::rules::EditKey      key;
        std::optional<std::string> before;   // nullopt = the stock value
        std::optional<std::string> after;
        std::size_t                doc_depth{};
        u64                        serial{};
        bool                       joins_doc_step{};   // undone and redone together with the document step at doc_depth
        bool                       agent{};            // an agent batch's mode edit
        // set_mode's whole-mode step, which then ignores `key`: both sides of the mode and of the rule edits.
        struct ModeSwap {
            model::mode::ModeSpec before, after;
            model::rules::Edits   rules_before, rules_after;
            std::string           label;
            bool                  open{};
        };
        std::optional<ModeSwap> mode;
        std::vector<LabelEdit>  names;   // renames made in the same batch, undone and redone with it
    };
    enum class SideEdit : u8 { None, Label, Rule };
    SideEdit next_side_edit(bool redo);
    void     put_rule(const model::rules::EditKey&, const std::optional<std::string>&);
    void     put_mode(const model::mode::ModeSpec&, const model::rules::Edits&);
    std::string side_label(SideEdit, bool redo) const;

    friend class BatchScope;
    friend struct MaterialApiAccess;   // material_api.cpp: the F11 API composes the private material plumbing
    EditorSession                          session_;
    std::shared_ptr<QuestLibrary>          quest_library_;   // shared_ptr: deletes a type this header only declares
    EditorLabels                           labels_;
    ImportSources                          import_sources_;
    std::vector<std::filesystem::path>     custom_wavs_to_delete_;   // deleted sounds' WAVs, removed at the next save
    std::vector<TextureAlphaOffer>         texture_alpha_offers_;
    std::vector<KeptEditsOffer>            kept_edits_offers_;
    MaterialLedger                         material_ledger_;
    TextureSources                         texture_sources_;
    EditorLabels                           saved_labels_;   // as last saved or opened
    bool                                   opened_with_spawns_{};   // model::ValidationContext::opened_with_spawns
    std::vector<std::string>               family_rows_held_;       // model::ValidationContext::family_rows_held
    u64                                    label_revision_{};
    std::shared_ptr<const CollisionDecode> collision_decode_;
    const void*                            collision_decode_source_{};   // the physics body it was read from
    const CollisionDecode&                 current_collision_decode();
    u64                                    collision_revision_{};
    u64                                    scene_revision_{};   // bumps on every resource change and reset
    u64                                    edit_revision_{};
    u64                                    content_revision_{};
    struct VolumeCache {
        u64                                  generation{~u64{0}};
        u64                                  revision{~u64{0}};
        std::vector<codecs::VolumetricLight> rows;
    };
    mutable VolumeCache                    volume_cache_;
    Status edit_volume_table(const std::function<void(std::vector<codecs::SceneRecord<296>>&, std::vector<u32>&)>&,
                             const std::string& label);
    ActorVisibility                        visibility_;
    std::vector<LabelEdit>                 label_undo_;
    std::vector<LabelEdit>                 label_redo_;
    std::vector<RuleEdit>                  rule_undo_;
    std::vector<RuleEdit>                  rule_redo_;
    u64                                    side_serial_{};
    Selection                              selection_;
    EditOps                                ops_;
    std::vector<FieldWrite>                component_preview_;
    ActorClipboard                         clipboard_;
    std::optional<foundation::HexKey>      last_package_digest_;
    u64                                    generation_{};
    std::optional<PhysicsStock>            physics_stock_;
    u64                                    physics_stock_generation_{};
    u64                                    paste_serial_{};
    u64                                    own_copy_id_{};
    mutable u64                            system_clipboard_seen_{~0ull};
    mutable bool                           system_clipboard_pastes_{};
    u32                                    looks_revision_{};
    std::optional<u64>                     lights_copied_over_;   // the system clipboard's sequence when lights alone were copied
    struct ShadersetFiles;
    ShadersetFiles& shaderset_files() const;
    std::optional<std::filesystem::path> unread_shaderset(u64 shaderset) const;
    void keep_shaderset(u64 shaderset, std::vector<u8> bytes) const;
    const std::vector<u8>* kept_shaderset(u64 shaderset) const;   // null: not in the game files; good until the next one is read
    mutable std::shared_ptr<ShadersetFiles> shadersets_;   // built on first use per level
    mutable std::string                    shadersets_level_;
    MapBuilder                             builder_;
    std::vector<Issue>                     issues_;
    void note_action(Issue issue) {
        issue.of_action = true;
        issues_.push_back(std::move(issue));
    }
    model::Validator                       validator_;
    std::vector<std::string>               not_yet_editable_;   // per open: importers::not_yet_editable
    std::optional<model::ImportPoses>      import_poses_;       // per open: the scene's import poses
    model::BakeDelta                       bake_delta_;
    mutable std::optional<ShapeKeyCheck>   shape_key_check_;    // cleared on open
    const importers::CoLoadedShapeKeys& co_loaded_keys(const std::string& level, const std::string& parent) const;
    mutable std::unordered_map<std::string, importers::CoLoadedShapeKeys> co_loaded_keys_;   // "level|parent"; cleared on open
    std::optional<std::vector<u64>>        sound_owners_;   // nullopt: the carried file did not decode
    std::shared_ptr<const importers::ResourceCatalog>         resource_catalog_;
    mutable std::shared_ptr<const importers::CorpusResources> corpus_resources_;
    struct CostJob;
    std::shared_ptr<CostJob>                                  cost_job_;
    std::unordered_map<u64, u64>           model_skeletons_;        // per open: importers::listed_model_skeletons
    std::vector<kits::CarriedSourceRow>    carried_rows_;    // the open level's carried CR rows, for the mode checklist
    std::vector<std::string>               carried_unread_;  // readable names of the carried tables whose rows did not read
    Counters                               counters_;
    struct ModeChecksKey {
        std::size_t publishes{}, side_edits{};
        const void* store{};
        u64         store_revision{};
        std::size_t project_events{};
        std::string request_family, map_name;
        bool        events_unchecked{};
        bool operator==(const ModeChecksKey&) const = default;
    };
    struct ModeChecksCache {
        ModeChecksKey           key;
        std::vector<Diagnostic> checks;
    };
    mutable std::optional<ModeChecksCache> mode_checks_cache_;
    mutable std::size_t                    mode_check_builds_{};
    std::unordered_map<u32, Transform>     preview_start_;       // roots and their descendants
    std::unordered_map<u32, Transform>     preview_now_;
    std::unordered_map<u32, std::vector<ActorId>> preview_followers_;   // root -> its descendants
    std::vector<ActorId>                   preview_roots_;
    std::vector<ActorId>                   preview_order_;       // each root, then its descendants
    std::unordered_set<u32>                preview_approximate_;
    std::vector<DeltaListener>             delta_listeners_;
    std::vector<PreviewListener>           preview_listeners_;
    std::vector<LightPreviewListener>      light_preview_listeners_;
    CommandId                              light_edit_key_{};      // the live Inspector gesture; zero: none
    u64                                    light_edit_serial_{};
    CommandId                              material_edit_key_{};   // the open material gesture; zero: none
    u64                                    material_edit_serial_{};
    struct ModelDraws;
    std::shared_ptr<const ModelDraws> model_draws(u64 model) const;
    std::vector<PropMaterialSlot> material_slots_of(const model::Actor&, const SlotIndex&) const;
    std::vector<u64> materials_drawn(u64 model) const;   // model_draws' materials, first-draw order, unique
    std::shared_ptr<const std::vector<u8>> stock_material(u64 material) const;
    u64 stock_key_of(u64 material) const;   // the game material a copy or a converted one's copy was made from, else itself
    std::vector<u64> mesh_list_materials(u64 mesh_list) const;
    std::optional<codecs::ShadersetRowKey> mesh_list_row(u64 mesh_list, u64 material) const;
    std::vector<u64> drawn_materials(const importers::DrawnModel&) const;   // by the path that draws it, unique
    std::optional<codecs::ShadersetRowKey> material_row(u64 material) const;
    // The caller already holds the document's rest models: a walk over every actor asks per material.
    std::optional<codecs::ShadersetRowKey> material_row(u64 material, const codecs::RestModels& rest) const;
    std::vector<codecs::ShaderInputInfo> row_inputs(const codecs::ShadersetRowKey&, codecs::ColourUse& use) const;
    std::size_t material_users(u64 material, std::size_t* mesh_list_users = nullptr) const;
    // material_users of every material, in one pass over the map.
    std::unordered_map<u64, std::size_t> all_material_users(const codecs::RestModels& rest) const;
    // A route-4 body's own params; nullopt resets the handle.
    Status set_converted_param(const model::Resource& converted, codecs::EditScope, Symbol64 handle, std::optional<std::array<f32, 4>> linear);
    // The base colour a conversion starts from: the stock material's tint (codecs::plan_conversion).
    Vec4 converted_base_colour(const model::MaterialBody&) const;
    struct ConversionSetup;
    // Every route-4 refusal that comes before the plan is a diagnostic; the plan's own refusal is inside.
    Result<ConversionSetup> conversion_setup(const codecs::MaterialRef&, bool glow) const;
    // Every material `actor` draws, in draw order (repeats included), with a call making the row it draws it with.
    using DrawnMaterialFn = std::function<void(u64 material, const std::function<codecs::ShadersetRowKey()>& row)>;
    void for_each_drawn_material(const model::Actor&, const codecs::RestModels&, const DrawnMaterialFn&) const;
    // The material as `family`'s row reads it, its edit applied (a converted one's Document body); nullopt when unreadable.
    std::optional<codecs::MaterialResource> edited_material(u64 material, const codecs::MaterialFamily* family) const;
    bool has_static_instance_table() const;
    GlowFacts compute_glow_facts(u64 material, const codecs::ShadersetRowKey& row) const;
    struct GlowCache;
    mutable std::shared_ptr<GlowCache> glow_cache_;
    mutable u64                        glow_fact_computations_{};
    struct MaterialSources;
    mutable std::shared_ptr<MaterialSources> material_sources_;   // corpus readers, rebuilt per level
    mutable std::string                    material_cache_level_;
    mutable std::unordered_map<u64, std::shared_ptr<const ModelDraws>>      model_draws_;
    struct DerivedDraws {
        Symbol64                                   base{};
        std::vector<std::pair<Symbol64, Symbol64>> materials;
        std::shared_ptr<const ModelDraws>          draws;
    };
    mutable std::unordered_map<u64, DerivedDraws>                           derived_draws_;
    mutable std::unordered_map<u64, std::shared_ptr<const std::vector<u8>>> stock_materials_;
    mutable std::unordered_map<u64, std::vector<u64>>                       mesh_list_materials_;
    struct MaterialNames {
        std::string                          level;
        const void*                          document{};
        std::size_t                          resets{};
        u64                                  revision{}, labels{};
        std::unordered_map<u64, std::string> names;
    };
    mutable MaterialNames material_names_;
    mutable u64           material_name_builds_{};
    u64                   material_names_revision_{};
    struct MaterialDrawers;
    bool        renames_materials(const SceneDelta&) const;
    void        build_material_names() const;
    std::string material_name_of(u64 material, const MaterialDrawers&, bool& described) const;
    void   check_material_cache() const;
    std::vector<PropMaterialSlot> import_material_slots(u64 mesh, bool movable) const;
    std::vector<PropMaterialSlot> import_material_slots(u64 mesh, bool movable, const SlotIndex&) const;
    Status swap_import_material(u64 mesh, bool movable, u32 slot, u64 material, std::optional<u32> submesh = {});
    render::TextureProvider& corpus_textures() const;   // check_material_cache first
    render::MeshProvider&    corpus_models() const;     // check_material_cache first
    TextureSources saved_texture_sources() const;        // the records whose texture the Document still holds
    // The slot's edit to change: the current MaterialEdit, or a fresh one on the stock bytes; refused when stale.
    Result<model::MaterialEditBody> slot_edit_base(const codecs::MaterialRef&, codecs::EditScope) const;
    // Writes `next` (the input's bindings already set) and drops the slot's earlier Document map, as one undo entry.
    // `added_source`: the game texture `added` copies; its derived_from mark is journaled in the same step as the add.
    Status write_slot(const codecs::MaterialRef&, Symbol64 input, model::MaterialEditBody next,
                      std::optional<std::pair<u64, model::TextureBody>> added, const std::string& label,
                      std::optional<model::DerivedMark> added_source = std::nullopt);
    // A map copy is shared by every slot that uses the same stock map; only its last binding drops it.
    bool texture_bound_elsewhere(ResourceId texture, ResourceId except) const;
    bool is_collision_model(ResourceId resource) const;
    // The stock map whose "Use map texture" copy is named `name`, among this map's maps of `role`.
    std::optional<u64> map_copy_source(u64 name, codecs::InputRole role) const;
    Status apply_grouped(Result<persist::AuthoredCommand>, CommandId, const std::string& label, std::string_view what);
    void   add_missing_parts(std::span<const ComponentAdd>, CommandId, const std::string& label);
    Status write_movable_rows(ActorId, CommandId, const std::string& label);
    Status finish_moving_import(ActorId, CommandId, const std::string& label);
    void   heal_moving_imports(Status&);
    Status repool_static_instances(CommandId key);
    Status make_loose(ActorId, const persist::ActorTemplate& donor, CommandId key, const std::string& label);
    Status set_loose_parts(std::span<const ActorId>, bool on, bool grab);
    // Make unique with its steps under `key` (zero: a key of its own), so a following edit can join the same undo entry.
    // `step`: what the undo list calls that edit; then a material the user named gets a copy too, "Red paint 2".
    Status make_props_unique(std::span<const ActorId>, CommandId key, const std::string& step = {});
    Status share_equal_looks(std::span<const ActorId>, CommandId key);
    // ER-15: the static props drawing material `from` draw `to` instead, as steps under `key`.
    Status repoint_stock_draws(u64 from, u64 to, CommandId key, const std::string& label);
    // Blocking, naming each prop, when a physics or scripted prop draws `material` through a game model.
    Status stock_draw_refusal(u64 material);
    // OnlySelected: makes the selected props drawing `ref` unique, then runs `edit` on each copy they draw.
    Status edit_selected_copies(const codecs::MaterialRef& ref, const std::string& step, const std::function<Status(const codecs::MaterialRef&)>& edit);
    u64    edit_base_of(u64 material) const;   // the stock material a MaterialEdit copy was made from; itself otherwise
    std::vector<ActorId> static_users_of(const codecs::MaterialRef& ref, std::span<const ActorId> actors) const;
    Status write_material_edit(u64 stock, std::optional<model::MaterialEditBody> next, CommandId key, const std::string& label);
    std::vector<SelectionListener>         selection_listeners_;
    struct PendingSplit;
    std::shared_ptr<PendingSplit>          pending_split_;
    bool                                   split_watching_{};   // the split's delta listener is subscribed
    bool                                   hold_publish_{};     // apply_authored leaves publishing to its caller
    bool                                   content_change_held_{};   // a dragged material value isn't in content_revision_ yet
    u32                                    dragged_values_{};   // publishes that were such a frame
    std::chrono::microseconds              split_job_time_{};
    u64                                    name_revision_{};
    std::unordered_map<LightId, std::string> light_names_seen_;   // what each light's shown name reads, at the last publish
    void                                   seed_light_names();
    bool                                   light_name_changed(LightId);
    // The open map's file: the mark that it is open here, and what it was when last read or written.
    struct OnDisk {
        std::filesystem::path          project;
        std::shared_ptr<const MapMark> mark;
        std::optional<MapStamp>        stamp;
    };
    OnDisk on_disk_;
};

// What a copy did about the scripts on it, for the user; empty when there is nothing to say.
std::string copy_note(std::span<const Diagnostic>);

// Headless entry points; echo_editor forwards `--selftest` and `--bench` here before any window
// exists. Both write their report to `out` and return the process exit code (0 = PASS).
// MCP A3 (MCP_DESIGN 8.3): one agent batch as one History step labelled "Agent: <label>". Main thread only.
// Rolls back on destruction unless commit() ran. Issues the controller raises inside the scope move into
// issues() here (Blocking ones that survive a commit stay in the panel too); the user's selection is restored
// unless the batch called keep_selection().
class BatchScope {
public:
    BatchScope(EditorController&, std::string label);
    // agent == false (a user's compound action, F11 MaterialAction): no "Agent: " prefix, and the selection and the
    // issues raised inside stay as they are.
    BatchScope(EditorController&, std::string label, bool agent);
    BatchScope(const BatchScope&)            = delete;
    BatchScope& operator=(const BatchScope&) = delete;
    ~BatchScope();

    void commit();
    void rollback();
    // rollback() spread over calls: reverts the batch's commands newest first until `keep_commands` are left,
    // and closes the scope once none is left. True when closed.
    bool        unwind_to(std::size_t keep_commands);
    std::size_t commands() const;   // the batch's commands so far
    bool empty() const;
    bool open() const noexcept { return open_; }
    void keep_selection() noexcept { keep_selection_ = true; }
    // The batch's edits reach the window together when it closes, not one by one.
    void publish_once() noexcept { c_.hold_publish_ = publish_once_ = true; }
    std::span<const Issue> issues() const noexcept { return issues_; }
    bool side_edited() const;   // a mode, rule or label edit since the scope opened
    // The map the scope was opened on is closed. Its steps went with it: the scope is empty, and closing it does nothing.
    bool map_replaced() const noexcept { return c_.session().generation() != map_; }

private:
    void close(bool committed);
    bool nested() const noexcept { return held_ >= 0; }
    void revert_side_edits();
    void join_side_edits(bool joins_doc_step);

    EditorController&    c_;
    std::string          label_;
    std::size_t          depth_{};
    // The mode, rule and rename edits (side edits) the batch makes are part of its one step: a rollback reverts
    // them, a commit folds the mode and rule edits into one whole-mode step joined to the batch's document step.
    std::size_t                              rule_steps_{};
    std::size_t                              label_steps_{};
    model::mode::ModeSpec                    mode_before_;
    model::rules::Edits                      rules_before_;
    std::vector<EditorController::RuleEdit>  rule_redo_;
    std::vector<EditorController::LabelEdit> label_redo_;
    std::size_t          issue_count_{};
    std::vector<ActorId> selection_;
    std::vector<Issue>   issues_;
    bool                 open_{true};
    bool                 keep_selection_{};
    bool                 agent_{true};
    bool                 publish_once_{};
    // Opened inside another scope, this one is part of that one's undo step: the commands above depth_ at that time. -1 outside.
    i32                  held_{-1};
    u64                  map_{};   // EditorSession::generation()
};

struct HeadlessOptions {
    std::filesystem::path corpus;         // extracted level corpus root
    std::filesystem::path symbol_pool;    // default recon/name_recovery/symbol_pool.txt under cwd
    std::filesystem::path roster;         // default registry/level_roster.tsv under cwd
    std::filesystem::path level_names;    // default recon/name_recovery/level_names.json under cwd
    std::filesystem::path recovered_names;   // NameRecovery's names.json; empty = not loaded
    std::string           level{"mpl_arena_a"};
    std::string           bench_script;   // --bench <script>: "edit", "drag", "open", or a file
    std::size_t           iterations{100};
};

void load_headless_sources(EditorSession&, const HeadlessOptions&);   // corpus, names, roster
int  run_selftest(const HeadlessOptions&, std::ostream& out);
int run_bench(const HeadlessOptions&, std::ostream& out);

// Parses `--selftest`, `--bench <script>`, `--corpus <dir>`, `--names <file>`, `--roster <file>`,
// `--levels <file>`, `--level <stem>`, `--iterations <n>`. Returns nullopt when neither --selftest nor --bench is present.
enum class HeadlessMode : u8 { Selftest, Bench };
struct HeadlessCommand {
    HeadlessMode    mode{HeadlessMode::Selftest};
    HeadlessOptions options;
};
std::optional<HeadlessCommand> parse_headless(std::span<const std::string> args);
int run_headless(const HeadlessCommand&, std::ostream& out);

}  // namespace echo::ui
