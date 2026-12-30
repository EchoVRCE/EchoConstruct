#pragma once
// MATED P6: the Material Editor window's columns, drawn from the material APIs only and with no Shell, so
// material_editor_tests draws them headless. material_editor.cpp hosts them in the docked window. Design: 4.6.
#include "material_editor.hpp"

#include <ui/material_ball.hpp>
#include <ui/material_capability.hpp>
#include <ui/material_composite.hpp>
#include <ui/material_file.hpp>
#include <ui/material_quest_plan.hpp>
#include <ui/material_recipe.hpp>
#include <ui/material_uv.hpp>

#include <array>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace echo::shell {

// Where recipe edits go: the Shell's RecipeCommitQueue, or a test double.
class RecipeSink {
public:
    virtual ~RecipeSink() = default;
    virtual void preview(const ui::EditorController&, const ui::RecipeEdit&) = 0;
    virtual void commit(const ui::EditorController&, const ui::RecipeEdit&) = 0;
    virtual bool cancel_pending() = 0;
    virtual ui::RecipeCommitQueue::Slot slot_state(const codecs::MaterialRef&, Symbol64 input) const = 0;
    virtual const std::string& last_error() const = 0;
};

class QueueSink final : public RecipeSink {
public:
    explicit QueueSink(ui::RecipeCommitQueue& queue) : queue_(queue) {}
    void preview(const ui::EditorController& c, const ui::RecipeEdit& e) override { queue_.preview(c, e); }
    void commit(const ui::EditorController& c, const ui::RecipeEdit& e) override { queue_.commit(c, e); }
    bool cancel_pending() override { return queue_.cancel_pending(); }
    ui::RecipeCommitQueue::Slot slot_state(const codecs::MaterialRef& ref, Symbol64 input) const override {
        return queue_.slot_state(ref, input);
    }
    const std::string& last_error() const override { return queue_.last_error(); }
private:
    ui::RecipeCommitQueue& queue_;
};

// Work the window hands to its host because it needs a file dialog, the selection or the swatch.
struct EditorRequest {
    enum class Kind : u8 { ReplaceMap, SaveMapPng, AddImageLayer, ExportFile, ImportFile, SelectUsers, NewMaterial, ShowLayers, ReloadMap };
    Kind       kind{};
    ResourceId material{};
    u64        key{};
    u64        input{};
};

// One drawn control, preformatted when the model is built so a frame formats nothing.
struct EditorRow {
    std::array<char, 24> format{};   // the slider's printf format, with the unit
    std::string quest_chip;          // "" when Quest keeps it
    std::string map_words;           // a map row's binding: its map's name and facts, or the look's own map
    const ui::QuestLoss* quest{};    // into EditorModel::quest.losses
};

struct EditorModel {
    ResourceId                       material{};
    u64                              revision{~u64{0}};
    std::optional<ui::MaterialGraph> graph;
    ui::MaterialSchema               schema;
    std::vector<EditorRow>           rows;   // parallel to schema.controls
    ui::QuestMaterialPlan            quest;
    u32                              quest_world{};   // quest_world_generation() when `quest` was asked
    std::string                      quest_stand_in;  // "as <stand-in>", "" when there is none
    std::string                      quest_marked;    // "(N controls marked)", "" when none is
    ui::UvPlan                       uv_plan;
    ui::MaterialUv                   uv;
    std::string                      error;   // why there is no graph
};

struct PaintUi {
    std::size_t                           control{ui::kNoSocket};   // the Map control whose layers are open
    ui::RecipeEdit                        edit;
    std::optional<ui::RecipeSlotFormat>   format;
    std::string                           why;
    u64                                   loaded_revision{~u64{0}};
    bool                                  committed_this_frame{};
};

// A map the Layers list offers as a source or a mask: one of this material's own slots, by the slot's label.
struct LayerMapChoice {
    std::string               label;
    u64                       texture{};
    std::optional<ResourceId> resource;   // a project texture (only those can be masks)
};
struct PaintLayersUi {
    std::vector<ui::PaintLayer>          stack;
    std::vector<LayerMapChoice>          maps;
    std::array<bool, ui::kMapTargets>    has_target{};
    std::shared_ptr<ui::PaintLayerBaker> baker;   // made on first use; tick_material_layer_bakes polls it too
    u64                                  baker_map{};   // the document_generation it bakes for
    std::vector<std::shared_ptr<ui::PaintLayerBaker>> landing;   // still painting materials that are no longer shown
};

struct LibraryUi {
    int                                         tab{};   // 0 project, 1 game, 2 saved
    std::vector<ui::MaterialSummary>            project;
    u64                                         project_revision{~u64{0}};
    std::array<char, 96>                        search{};
    std::string                                 shown_search{"\x01"};
    std::vector<ui::MaterialSummary>            game;
    double                                      next_game_read{};
    std::unique_ptr<ui::MaterialLibraryIndex>   index;
    double                                      next_scan{};
    std::unique_ptr<ui::EcmatImportJob>         import;
};

struct MaterialEditorUi {
    ResourceId                        shown{};
    EditorModel                       model;
    PaintUi                           paint;
    PaintLayersUi                     layers;
    LibraryUi                         library;
    bool                              gesture{};   // a value drag holds the controller's material gesture
    // An imported model's tiling while its drag is held: the meshes are rewritten once, on release.
    std::optional<ui::UvTransform>    uv_pending;
    ResourceId                        uv_pending_material{};
    std::optional<ui::MaterialPass>   lossy_pass;
    std::string                       refusal;
    std::string                       notice;      // Info: e.g. the map's copy of a game material was made
    std::string                       label;
    bool                              label_active{};
    ui::SocketWrite                   write;       // reused: a drag frame allocates nothing here
    std::vector<u64>                  map_choices;
    u32                               want{};      // the "Add a feature" checkboxes
    std::vector<ui::Suggestion>       offers;
    bool                              find_offers{};   // `want` changed; asked once the game's materials are read
    std::string                       save_name;
    int                               save_scope{};   // 0 project library, 1 my library
    bool                              save_overwrite_offered{};
    std::optional<EditorRequest>      request;     // drained by the host each frame
    bool                              layers_view{};   // the host shows layers in a view of their own: the body leaves them out
};

// The left column: Project materials, game materials and the two saved libraries. Picking one shows it.
void draw_material_editor_library(ui::EditorController&, MaterialEditorUi&, u64 revision);
// Its Game and Saved lists alone, after poll_material_library. Customize and Use show the material they make.
void draw_game_materials(ui::EditorController&, MaterialEditorUi&);
void draw_saved_materials(ui::EditorController&, MaterialEditorUi&);
// The Look column for ui.shown. `sink` may be null (no recipe queue: Paint is read-only).
void draw_material_editor_body(ui::EditorController&, MaterialEditorUi&, RecipeSink*, u64 revision);

// ---- For the Paint page (bar_paint.cpp), which draws the same state itself.
// Once a frame, before anything reads ui.model: ends a finished drag and reads the material again after an edit.
void sync_material_editor(ui::EditorController&, MaterialEditorUi&, const RecipeSink*, u64 revision);
// Reads the saved materials again every few seconds and moves an import on. A finished one becomes ui.shown.
void poll_material_library(ui::EditorController&, MaterialEditorUi&);
void use_saved_material(const ui::EditorController&, MaterialEditorUi&, const ui::LibraryEntry&);
// Saves under ui.save_name. False: ui.refusal says why, and ui.save_overwrite_offered that the name is taken.
bool save_material_to_library(const ui::EditorController&, MaterialEditorUi&, bool overwrite);
ui::PaintLayer          new_paint_layer(const PaintLayersUi&, ui::LayerSourceKind);
importers::RecipeSource new_recipe_source(importers::SourceKind, u64 stock_texture = 0);
void apply_material_layers(ui::EditorController&, MaterialEditorUi&);     // ui.layers.stack as it is now: one undo step
void preview_material_layers(ui::EditorController&, MaterialEditorUi&);   // while a slider is held: the small pictures only
void draw_layer_thumbs(const MaterialEditorUi&);
void set_material_uv_group_value(ui::EditorController&, MaterialEditorUi&, std::size_t group, const ui::UvTransform&);
void reset_material_uv_group_value(ui::EditorController&, MaterialEditorUi&, std::size_t group);
void draw_material_quest_badge(const MaterialEditorUi&);

// Exactly what a value slider does on one drag frame (material_editor_tests scripts a drag with it).
void material_editor_drag_value(ui::EditorController&, MaterialEditorUi&, std::size_t control, const std::array<f32, 4>& value);
// Exactly what a layer's opacity slider does: preview while dragging, commit on release.
void material_editor_paint_opacity(ui::EditorController&, MaterialEditorUi&, RecipeSink&, std::size_t layer, f32 opacity, bool released);
// Tests: one frame of a held tiling drag at `value` (released false), or its release (the value is ignored).
void material_editor_drag_tiling(ui::EditorController&, MaterialEditorUi&, const ui::UvTransform& value, bool released);
// Opens Paint on Map control `control` of the shown material.
void material_editor_open_paint(ui::EditorController&, MaterialEditorUi&, std::size_t control);
// The host's answer to AddImageLayer: the source's sha, appended as the top layer and committed.
void material_editor_add_image_layer(ui::EditorController&, MaterialEditorUi&, RecipeSink&, const std::string& sha);

// Installs a finished layer bake. The window polls while it draws; a host that keeps it closed calls this each frame.
void poll_material_layers(ui::EditorController&, MaterialEditorUi&);
// Ends a finished value drag as one undo step, also when its field is no longer drawn.
void end_released_edit(ui::EditorController&, MaterialEditorUi&);
// Exactly what a paint layer's opacity slider does: preview while dragging, bake on release.
void material_editor_layer_opacity(ui::EditorController&, MaterialEditorUi&, std::size_t layer, f32 opacity, bool released);

// Undo while a recipe commit is pending cancels that commit and leaves the command stack alone.
bool undo_with_recipes(ui::EditorController&, RecipeSink*);
// "Customize": a project material from a stock look, assigned to `targets`, as ONE undo entry (or nothing).
// A new material that looks like `from`, on `targets`, in one undo step.
Result<ResourceId> customize_material(ui::EditorController&, const ui::MaterialSource& from, std::span<const ui::AssignTarget>, codecs::EditScope,
                                      std::string label = {});
Result<ResourceId> customize_stock_material(ui::EditorController&, u64 stock, std::span<const ui::AssignTarget>, codecs::EditScope,
                                            std::string label = {});

std::size_t material_editor_model_builds() noexcept;   // tests: how many times a model was built
// Tests only: the Quest plan the window shows (null restores ui::quest_material_plan).
void set_material_editor_quest_source(ui::QuestMaterialPlan (*)(const ui::EditorController&, ResourceId));
void set_material_editor_quest_world_source(u32 (*)());   // tests: stands in for ui::quest_world_generation
enum class EditorMutant : u8 { None, RebuildEachFrame, RebuildInGesture, TickNoop };
void set_material_editor_mutant(EditorMutant) noexcept;
// Must-fail: an imported model's tiling drag rewrites the meshes on every changed frame, as before REAUDIT-FIX.
inline bool g_mutant_uv_write_each_frame = false;

struct Shell;
// Once per frame (C-M1), after tick_source_watch: finishes the layer bakes the material window queued, so they run
// with the window closed (W6-MATTEX). O(1) with no pending bake. Defined in material_list.cpp, which knows Shell.
void tick_material_layer_bakes(Shell&);
// What the Shell tick does with the shell's controller: every live Layers baker made for `c` is polled, so a
// finished bake installs whether or not the window draws. Per frame: one atomic load per live baker.
void tick_material_layer_bakes(ui::EditorController&);
void stop_material_layer_bakes();   // shutdown_material calls it
// TEX.TINT.STALE_BASE heal. Once per opened document, every material edit's texture tint whose game texture changed
// since it was made is tinted again from the new version with the same colour, on a worker. The results install as
// one undo entry with an Info notice naming each texture; one that cannot be re-made gets a Warning naming it, and
// the export keeps refusing it in words. Encodes are cached by texture, version and colour. tick_material_layer_bakes
// calls this every frame: one compare while nothing is pending.
void tick_stale_tints(ui::EditorController&);
bool stale_tints_pending(const ui::EditorController&);
// The next tick scans again (tests; anything that swaps the game files under an open document).
void recheck_stale_tints(const ui::EditorController&);
inline bool g_mutant_stale_tint_skip = false;   // must-fail (--mattex6-mutant retint-skip): stale tints stay stale

// The Moving picture's last request from the Material editor, for --selftest-fw-materials.
struct MaterialBallProbe {
    ui::BallShape shape{};
    ui::BallLight light{};
    u64           moving_requests{};
};

}  // namespace echo::shell
