#pragma once
// F11 custom materials, UI side (F11_DESIGN §5): the Surface section, the New Material dialog and the checked assign
// they share. Plain ImGui over the material API only, with no Shell, so material_surface_tests draws it headless.
#include <span>
#include <ui/material_api.hpp>
#include <ui/material_layers.hpp>
#include <ui/material_presets.hpp>

#include <array>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace echo::shell {

// The drag-and-drop payload of a Project materials row: one ResourceId.
inline constexpr const char* kCustomMaterialPayload = "ECHO_CUSTOM_MATERIAL";

// What one frame drew; the shell leaves it null, material_surface_tests reads it.
struct SurfaceTrace {
    std::vector<std::string> rows;      // socket ids, dialog tab names and dialog entries, as drawn
    std::vector<std::string> reasons;   // every disabled row's why, as rendered
    std::vector<std::string> notes;     // reach, preview and row notes, as rendered
};

// Work the Surface hands to its host because it needs a file dialog or a job.
struct SurfaceRequest {
    enum class Kind : u8 { ReplaceFile, SavePng, Reload };
    Kind       kind{};
    ResourceId material{};
    u64        key{};     // the custom material's own key
    u64        input{};   // the texture socket's shader input
};

// A greyed layer's drawable fixes (P-1): (base, pass) entries that keep every other layer in use.
struct LayerFixit {
    ui::LayerId                  layer{};
    u32                          want{};
    std::vector<ui::Suggestion>  offers;   // empty: no button, only the layer's why
};

struct SurfaceUi {
    ResourceId                      shown{};
    u64                             revision{~u64{0}};
    std::optional<ui::MaterialGraph> graph;     // cached per (material, revision); kept during a drag
    std::string                     metal_note, roughness_note;   // what the shader makes of the slider and the map
    bool                            shiny_moving{};   // MAT.LOOK.SHINY_MOVING holds for the shown material
    std::vector<ActorId>            unbaked;          // the probe-lit static set shiny_moving was judged on
    std::string                     error;      // why there is no graph
    std::string                     refusal;    // the last edit's refusal sentence
    std::string                     label;      // the name field's text
    std::string                     empty_name; // what an empty label shows ("Copy of <base>")
    bool                            label_active{};
    bool                            gesture{};  // a value drag holds the controller's material gesture
    std::optional<ui::MaterialPass> lossy_pass; // a pass change waiting for "Change anyway..."
    std::vector<u64>                map_choices;
    ui::SocketWrite                 write;      // reused so a drag frame allocates nothing here
    bool                            open_advanced{};
    bool                            unusable_last{};   // rows this material cannot use go in one closed group
    std::vector<ui::Layer>          layers;
    std::vector<LayerFixit>         fixits;
    std::shared_ptr<const ui::MaterialCapabilityIndex> fixit_index;   // the index the fixits were asked of
    std::array<u64, 4>              fixit_key{};     // material, base, pass, layers in use
    std::optional<std::size_t>      preset_rebase;   // a preset waiting for "Apply anyway" after its dry run
    std::string                     preset_plan;
    std::optional<SurfaceRequest>   request;    // drained by the host each frame
    SurfaceTrace*                   trace{};
};

// Draws the Surface section of custom material `id`. Every edit is one material API call; a value drag is one
// undo entry through the controller's material gesture. `revision` is the host's document revision; `unbaked` the
// bake status's unbaked imports (bake_ui unbaked_imports).
void draw_surface(ui::EditorController&, SurfaceUi&, ResourceId id, u64 revision, std::span<const ActorId> unbaked);

// One value edit, exactly as the Surface's widgets make it (material_surface_tests scripts a drag with it).
void surface_write(ui::EditorController&, SurfaceUi&, const ui::Socket&, const std::array<f32, 4>& value);

struct NewMaterialUi {
    struct Entry {
        ui::MaterialSummary summary;
        std::string         name;    // the stock name, or its key in hex
        std::string         lower;   // `name` lower-cased, for the search box
    };
    bool                          open_requested{};
    std::vector<ui::AssignTarget> targets;   // empty: create only (Project materials); else create + assign
    codecs::EditScope             scope{codecs::EditScope::Everywhere};
    std::string                   label;
    int                           force_tab{-1};   // 0 Start simple, 1 Game materials, 2 Copy of
    u64                           built_revision{~u64{0}};
    std::vector<Entry>            stock;     // this level first, then other levels, then the not-indexed
    std::vector<Entry>            customs;
    std::vector<ui::PresetOffer>  presets;
    bool                          presets_indexed{};
    std::vector<u32>              shown;     // `stock` indices passing the filters
    std::array<char, 96>          search{};
    int                           pass_filter{};   // 0 any, else MaterialPass + 1
    bool                          this_level_only{};
    std::string                   shown_search;
    int                           shown_pass{-1};
    bool                          shown_level{};
    std::optional<u32>            picked_stock;
    std::optional<std::size_t>    picked_custom;
    std::string                   refusal;
    std::optional<ResourceId>     created;   // the last material the dialog made
    SurfaceTrace*                 trace{};
};

// Opens the dialog on the next draw_new_material. With targets, Create also assigns, in one undo entry.
void open_new_material(NewMaterialUi&, std::vector<ui::AssignTarget> targets, codecs::EditScope scope);
void draw_new_material(ui::EditorController&, NewMaterialUi&, u64 revision);
// Create (and, with targets, fit-check and assign) inside one MaterialAction: one undo entry, or nothing written.
std::optional<ResourceId> create_from_dialog(ui::EditorController&, NewMaterialUi&, const ui::MaterialSource&);

// Assigns `id` to `targets` after assignment_fit agrees for every one; else `refusal` names the first misfit's why
// and nothing is written.
bool assign_checked(ui::EditorController&, std::span<const ui::AssignTarget> targets, ResourceId id, codecs::EditScope,
                    std::string& refusal);

// Runs `edit` with `actors` selected and puts the selection back. "Only the selected ones" is read from the selection,
// and the user may have picked something else since the work behind `edit` was started.
Status edit_for_objects(ui::EditorController&, std::span<const ActorId> actors, const std::function<Status()>& edit);

// The custom material's shown name: its label, or "Copy of <base name>" when the label is empty.
std::string display_label(const ui::EditorController&, const ui::MaterialSummary&);
// What a copy of it is called: Steel, Steel 2, Steel 3, also when the copied one is a copy itself.
std::string copy_label(const ui::EditorController&, const ui::MaterialSummary&);
// The slot's picture came from an image file the user picked, which Reload reads again.
bool texture_has_file(const ui::EditorController&, const ui::SocketId& bound);
const char* pass_label(ui::MaterialPass) noexcept;
const char* origin_label(ui::MaterialOrigin) noexcept;

// The library's rows: every Document material (custom, imported, converted; unused included).
std::vector<ui::MaterialSummary> library_rows(const ui::EditorController&);
// The actors drawing material `key` on a slot.
std::vector<ActorId> material_user_actors(const ui::EditorController&, u64 key);
// Where the Surface's two pictures look (MATERIALS_DESIGN 4.1, 5.5): the first selected object drawing `key`. None
// when no selected object draws it: the Moving ball is then lit in front of the camera and Standing still is absent.
std::optional<ActorId> picture_target(const ui::EditorController&, std::span<const ActorId> selected, u64 key);

// Must-fail plants for material_surface_tests (F11_DESIGN §10 M2); None in the editor.
enum class SurfaceMutant : u8 { None, DropWhy, DirectWrite, NoAction, FixitWithoutSuggestion, FlatSockets, LibraryCustomsOnly, PictureAnyUser };
void set_surface_mutant(SurfaceMutant) noexcept;

// material_panel.cpp: runs a Surface request (file pickers and the texture import job) and installs finished jobs.
struct Shell;
void run_surface_request(Shell&, const SurfaceRequest&);
void poll_surface_jobs(Shell&);
// material_list.cpp: the Moving and Standing still pictures above a Surface. `host` 0 is Project materials, 1 the
// Material panel; each keeps its own two pictures.
void draw_surface_pictures(Shell&, u32 host, const ui::MaterialSummary&);

}  // namespace echo::shell
