#pragma once
// Host-side wiring of the inspector framework: what the controller, the exe and the tests call, and editors
// never do.
#include <ui/inspect.hpp>
#include <ui/controller.hpp>
#include <ui/handle_math.hpp>
#include <echo/document-model/nested_edit.hpp>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <filesystem>
#include <span>

namespace echo::ui::inspect {

std::span<const TransformDependent> transform_dependents();
std::span<const HandleOverlay>      handle_overlays();

// Viewport handles (B4a). Each frame the viewport resolves the press (resolve_press: gizmo, then handles, then
// itself), begins a handle frame and runs the handles, then draws handle_lines()/handle_dots().
struct HandleFrame {
    Ray  ray;                          // the mouse ray, world
    Vec3 eye;                          // camera position: grab radii are pixels at the handle's distance
    f32  metres_per_pixel = 0.f;       // at 1 m from the eye
    Vec3 forward{};                    // unit length, where the camera looks
    f32  view_angle = 0.f;             // radians from `forward` to a corner of the picture; 0 (a flat view) leaves out no box
    bool pressed = false;              // a left press the viewport granted to handles
    bool down = false;                 // left button held; a drag releases when it is not
    bool escape = false;
    bool delete_pressed = false, duplicate_pressed = false;
    f32  grid = 0.f, angle_deg = 0.f;  // snapping, 0 off
    u32  only_handle = 0;              // tests: nonzero, only the handle with this id can be hovered
};
struct HandleLine { Vec3 a, b; u32 colour_rgba; bool dashed; };
struct HandleDot  { Vec3 at; u32 colour_rgba; f32 radius_px; };
struct HandleText { Vec3 at; u32 colour_rgba; std::string_view text; };   // `text` must live until the frame is drawn

// Prebuilt wires and labels an overlay adds to this frame's handle drawing; cleared by begin_handle_frame.
void add_handle_lines(std::span<const HandleLine>);
void add_handle_text(const HandleText&);

bool handle_hovered();   // a handle lay under the mouse when handles last ran
bool handle_active();    // a handle drag is in progress
bool unselected_handle_hovered();   // the hovered handle's object is not selected (an unselected card, a foreign overlay point)
// Delete, Ctrl+D and Esc belong to the handles while one is hovered or dragged; the global shortcuts skip them then.
bool handles_own_edit_keys();
void set_handle_key_guard(bool on);   // for must-fail mutants only: off, the handles never claim those keys
void begin_handle_frame(const HandleFrame&);
// The component handles of the selection (and of unselected actors whose editor asks, when show_all), then every
// enabled overlay. Their contexts persist across frames, so a drag's staged values span them.
void run_handles(EditorController&, bool show_all);
void reset_handles();    // drops every context and any drag
std::span<const HandleLine> handle_lines();
std::span<const HandleDot>  handle_dots();
std::span<const HandleText> handle_texts();

// Actor pick mode (Scope::pick_actor). A caller stops calling pick_actor once it returns true or state() is Cancelled.
bool                   picking();
std::optional<ActorId> pick_origin();   // the requesting card's actor, for the link line
void                   deliver_pick(ActorId);
void                   cancel_pick();
// Where an actor picker's Pick button (by field name), a card's Advanced toggle (by card title) and a begin_section
// header (by id) were drawn last frame, in screen pixels; nullopt when not drawn (for selftests).
struct ScreenSpot {
    float x = 0.f;
    float y = 0.f;
};
// Rows "<type name>\t<Auto|AdvancedOnly>"; '#' starts a comment. Replaces any table loaded before.
// B1b's component_editability.tsv: a header row, then type rows (empty `field`) whose `decision` is Friendly, Auto or
// AdvancedOnly; widget ReadOnly makes an Auto section read-only. '#' starts a comment. Replaces any table loaded before.
Status load_editability_table(const std::filesystem::path& tsv);
// For must-fail mutants only: off, a spec naming a hidden field as editable is accepted.
void set_hidden_field_guard(bool on);

// `mixed_lanes`: bit i for the i-th number of a vector; every bit for a value which differs as a whole.
struct Spread { u32 mixed_lanes = 0, applies = 1, total = 1; };

namespace detail {
// The same component on another selected object, and what differs there. Read once per publish.
struct OtherCopy { ActorId actor; int index; const model::ComponentInstance* component; };
struct FieldSpread { FieldId field; u32 bit; Spread spread; };

struct ContextState {
    EditorController&              controller;
    std::vector<ActorId>           targets;   // primary first
    int                            component_index = -1;
    bool                           locked = false;
    std::size_t                    revision = 0;   // the controller's publish count the staged values were made at
    std::vector<FieldWrite>        staged;
    std::deque<model::NestedTable> staged_tables;   // whole outer tables staged through a child-table RowRef
    std::deque<model::NestedTable> read_tables;     // by-value reads; pointers into them last until the document changes
    std::size_t                    read_revision = ~std::size_t{0};
    bool                           stale = false;
    HandleState                    last = HandleState::Idle;
    std::optional<NavTarget>       navigation;
    std::shared_ptr<const codecs::ShapeSet> level_shapes;   // Scope::level_shapes(), at level_shapes_revision
    std::size_t                    level_shapes_revision = ~std::size_t{0};
    std::vector<OtherCopy>         others;          // of targets[1..]; both lists at others_revision
    std::vector<FieldSpread>       spreads;
    std::size_t                    others_revision = ~std::size_t{0};
};
}  // namespace detail

// A component card's context. Keep it while the card stays open: a drag's staged values span frames.
class EditContextHost final : public EditContext {
public:
    EditContextHost(EditorController&, std::span<const ActorId> targets, int component_index, bool locked = false);
    ~EditContextHost();
    EditContextHost(const EditContextHost&) = delete;
    EditContextHost& operator=(const EditContextHost&) = delete;
    // Once per frame before drawing. A document change under staged values (undo, redo, any other edit) cancels
    // them. False when the card must not be drawn: its actor or component is gone.
    bool sync();
    // A replace or row edit ran: actor()/component() are stale until the next sync().
    bool stale() const noexcept { return storage_.stale; }
    // The table `table` names under `parent`, staged if any, else as stored; nullptr when the tail does not walk.
    const model::NestedTable* table_view(std::string_view table, const RowRef* parent = nullptr);
    // How a stored field differs over the targets. `bit` other than 0: only that bit of a flags word.
    Spread spread(FieldId, u32 bit = 0) const;
    // Stages `change` of each target's own stored value.
    void   stage_each(FieldId, const std::function<void(model::FieldValue&)>& change);
    std::optional<NavTarget>  take_navigation() { return std::exchange(storage_.navigation, std::nullopt); }

private:
    detail::ContextState storage_;
};

class ActorContextHost final : public ActorContext {
public:
    ActorContextHost(EditorController&, std::span<const ActorId> targets, bool locked = false);
    ~ActorContextHost();
    ActorContextHost(const ActorContextHost&) = delete;
    ActorContextHost& operator=(const ActorContextHost&) = delete;
    bool                     sync();   // false: the actor is gone
    std::optional<NavTarget> take_navigation() { return std::exchange(storage_.navigation, std::nullopt); }

private:
    detail::ContextState storage_;
};

class HandleContextHost final : public HandleContext {
public:
    HandleContextHost(EditContextHost& edit, bool show_all) {
        edit_ = &edit;
        show_all_ = show_all;
    }
};

class OverlayHandleContextHost final : public OverlayHandleContext {
public:
    OverlayHandleContextHost(EditorController&, std::span<const ActorId> selection);
    OverlayHandleContextHost(const OverlayHandleContextHost&) = delete;
    OverlayHandleContextHost& operator=(const OverlayHandleContextHost&) = delete;

private:
    detail::ContextState storage_;
};

// A registry field name of `system`'s record.
std::optional<FieldId> field_id(CsNameHash system, std::string_view field);

// appended (DECAL-PORT): the picker row chooses from a list (its source, or the level's actors for an actor reference
// by nodeid), so a value can be checked against what the picker offers. Event rows name events instead.
inline bool picks_from_list(const FieldSpec& spec, const model::FieldValue& v) {
    const bool wide   = std::holds_alternative<Symbol64>(v.v) || std::holds_alternative<u64>(v.v);
    const bool narrow = std::holds_alternative<u32>(v.v) || std::holds_alternative<ResourceId>(v.v);
    switch (spec.widget) {
        case Widget::Symbol: case Widget::ResourceRef: case Widget::SoundSymbol: return spec.source != nullptr && (wide || narrow);
        case Widget::ActorRef: return wide || (spec.source != nullptr && narrow);
        default: return false;
    }
}

// One component card in plain controls (echo_editors): header slot, fields, lists, then the editor's own body.
void draw_card(EditContextHost&, const ComponentEditor&);

// The automatic section of a type with no friendly editor (s2.4): one spec per named, editable, non-runtime
// field of its record, labelled in plain words. Built once per type; empty for a type editability() does not
// call Auto.
std::span<const FieldSpec> auto_fields(CsNameHash system);
void                       draw_auto_card(EditContextHost&);
// Every field a friendly UI already edits for this instance: covered_fields() plus an Auto type's auto_fields().
bool is_covered(const model::ComponentInstance&, FieldId);

// The s2.7 usability lint. One message per problem, each naming the type and field.
std::vector<std::string> lint_spec(std::string_view type_name, const FieldSpec&);
std::vector<std::string> lint_registered_editors();
// The editability table against the census: one type row per census type, group matching decision, and no
// field row exposing a runtime id or header field. Empty when clean.
std::vector<std::string> lint_editability_table(const std::filesystem::path& table, const std::filesystem::path& census);

// "<type>\t<rows>\t<Friendly|Auto|AdvancedOnly>" per row of the component census (registry/component_census.tsv),
// then a total per editability. Blocking status when the census cannot be read.
Status write_inspect_coverage(const std::filesystem::path& census, std::ostream& out);

}  // namespace echo::ui::inspect
