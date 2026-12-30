#pragma once
// The inspector framework (WEEK_PLAN_1016 s2.3, frozen at B0a). Changes are additive only: new enum values
// at the end, new members at the end with defaults.
#include <echo_contracts.hpp>
#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
namespace echo::model   { struct Document; struct NestedRow; }
namespace echo::persist { struct AuthoredCommand; }
namespace echo::ui      { class EditorController; class NameTable; }
namespace echo::codecs { struct ShapeSet; }

namespace echo::ui::inspect {

using Transform = Trs;   // an actor's world transform, as controller.hpp names it
namespace detail { struct ContextState; }   // inspect_setup.hpp

// Widgets. Auto picks from the field's ValueKind (F32->drag, Vec3->xyz, Quat->euler, Sym->symbol picker,
// I64/U64->Int64). Auto NEVER picks a colour widget: a colour is always declared.
enum class Widget : u8 {
    Auto, Float, Int, Bool, Enum, Flags, Slider,
    Vec3, Position, Scale /*shows full size*/, Rotation /*Quat stored, Euler deg shown*/, Direction,
    ColourRgb, ColourRgba, ColourHdr /*rgb + separate intensity, never clamps >1*/,
    Symbol, ActorRef, ResourceRef, Text, Event,
    ReadOnly, Hidden,
    Vec2, Vec4, Int64, SoundSymbol                                   // appended (SCRIPTING R2)
};
enum class ColourSpace   : u8 { Linear, Srgb };                       // how the STORED value is encoded
enum class ColourPacking : u8 { F32, Rgba8 /*u32, 0xAABBGGRR*/ };
enum class HandleState   : u8 { Idle, Hover, Dragging, Released, Cancelled };
enum class HandleAction  : u8 { None, Delete, Duplicate };
enum class Editability   : u8 { Friendly, Auto, AdvancedOnly };

struct EnumItem   { u32 value; std::string_view label; std::string_view tooltip = {}; };   // small enums/flags only
struct SymbolItem { u64 value; std::string label; std::string tooltip; bool note = false; };   // pickers: 64-bit hashes, owned strings; a note row is text, not a choice

class Scope; class EditContext; class ActorContext; class HandleContext; class OverlayHandleContext;
using SymbolSource = void (*)(const Scope&, u32 filter, std::vector<SymbolItem>& out);   // called lazily, cached per frame

// One friendly row. In ComponentEditor::fields `field` is a registry field name resolved ONCE at registration
// through FieldAccess. In ListSpec::columns and keyed() it is a nested LEAF name, validated at registration
// with model::NestedAccess::resolve(system, table, leaf) and turned into a FieldId per instance and row at
// draw time (nested FieldIds are positional). Unknown name: startup diagnostic naming type+field, row dropped.
struct FieldSpec {
    std::string_view field;
    std::string_view label;
    std::string_view tooltip   = {};
    Widget           widget    = Widget::Auto;
    f32              min = 0.f, max = 0.f, speed = 0.f;   // min==max: unbounded
    bool             log_scale = false;
    std::string_view unit      = {};                      // "m", "s", "deg", "%", "m/s"
    std::span<const EnumItem> items = {};                 // Enum / Flags
    bool             read_only = false;
    // appended
    SymbolSource     source = nullptr;                    // Event / ActorRef / Symbol / ResourceRef / SoundSymbol pickers
    bool             allow_new = false;                   // picker shows "New..." (calls mint)
    u32              source_filter = ~0u;                 // e.g. EventSourceKind mask
    u64            (*mint)(const Scope&, std::string_view name, std::string& refusal) = nullptr;   // 0: refusal says why
    u32              max_len = 0;   bool ascii_only = false;              // Text: <=63 ASCII for engine strings
    u64              resource_type = 0;   u8 resource_origin = 0;         // 0 any, 1 stock install, 2 project
    std::string_view disabled_reason = {};                                // non-empty: disabled, reason as tooltip
    u8               override_state = 0;                                  // 0 n/a, 1 default (greyed, "+"), 2 overridden ("x" revert)
    ColourSpace      colour_space   = ColourSpace::Linear;
    ColourPacking    colour_packing = ColourPacking::F32;
    std::array<std::string_view, 3> channel_fields = {};                 // colour stored as split leaves: g, b, a
    std::string_view group = {};                                          // collapsible sub-heading inside the section
    bool             advanced = false;                                    // drawn in the section's collapsed "Advanced"
    u32              flag_bit = 0;   // Bool over one named bit of a u32 flags word; the other bits are kept per target
    bool             radians  = false;   // stored in radians; the row shows, limits and edits degrees
    bool             squared  = false;   // stored as a squared distance; the row shows, limits and edits the distance
    bool             none_all_ones = false;   // a picker's "None" writes ~0, as stock rows store an unset component reference
    u8               texture_role = 0;   // codecs::InputRole an image file imported into this texture slot encodes as; 0: no import
};

// The engine posts nothing for event ~0, so an event picker's "None" writes it; every other reference uses 0.
inline constexpr u64 kNoEvent = ~0ull;
inline u64 none_value(const FieldSpec& spec) { return spec.widget == Widget::Event || spec.none_all_ones ? kNoEvent : 0ull; }

// appended (EDITORUX10): an ActorRef over a symbol field holds the target actor's nodeid, and the stock rows store
// ~0 for "no actor". level_actors lists the level's actors by name for such a picker.
inline constexpr u64 kNoActor = ~0ull;
void        level_actors(const Scope&, u32 filter, std::vector<SymbolItem>& out);
std::string actor_ref_label(const Scope&, u64 nodeid);   // the actor's name; "None" for 0 or kNoActor
std::string actor_label(const Scope&, const model::Actor&);   // its reference label (object_ref.hpp), never its index

// appended (EDITORUX12): one row of a card's "inputs" controls table with its bindings, by name, e.g.
// "ThrusterGamepadBackward: Gamepad DPadDown, Keyboard S". An unnamed hash shows as hex.
std::string input_action_label(const EditContext&, u32 row);

// A nested CTable shown as a list (e.g. `boxes`). count/capacity/grow_chunk/alignment/flags are never shown;
// they are derived. Rows can carry child tables (RowRef::parent addresses them).
struct ListSpec {
    std::string_view table, label, item_label;            // "boxes", "Boxes", "Box" -> "Box 1"
    std::span<const FieldSpec> columns;                   // leaf fields of one row
    u32  min_rows = 0, max_rows = 0;                      // max 0: unbounded
    // appended
    bool reorderable = false;                             // false where row order is semantic (SCRIPTING R3)
    void (*init_row)(const Scope&, model::NestedRow& row) = nullptr;   // defaults for "+"; nullptr: copy last row, else zeros
    void (*row_label)(const EditContext&, u32 row, std::string& out) = nullptr;   // e.g. "Box 2 (4 x 2 x 1 m)"
};

struct RowRef { std::string_view table; u32 row; const RowRef* parent = nullptr; };   // parent: row of the outer table
struct BoxBinding { RowRef row; std::string_view centre, orientation, half_size; };  // leaf names
struct HandleStyle {
    u32              colour_rgba = 0;
    bool             dashed = false;
    std::string_view label = {};
    ActorId          link_to = {};
    bool             locked = false;   // hovers (for its tooltip) but never drags, and never takes a press
    // appended: the object an overlay handle edits. Over another object's icon, an overlay handle takes the click
    // only while this object or link_to is selected.
    ActorId          owner = {};
};
struct NavTarget { enum class Kind : u8 { Actor, GraphNode, ScriptAsset, Event } kind; u64 id; u64 sub = 0; };
struct ActorMove { ActorId id; Transform before, after; };

// Shared by component cards and actor sections. All edits go through a context; an editor never builds
// commands itself except through submit().
class Scope {
public:
    const model::Document&   document() const;
    const model::Actor&      actor() const;                // primary target
    std::span<const ActorId> targets() const;              // primary first; size() > 1 = multi-select
    const NameTable&         names() const;
    bool                     locked() const;               // locked actor, D2 layer, read-only level -> widgets disabled with reason
    bool   value_widget(const FieldSpec&, model::FieldValue& v, bool* reverted = nullptr);  // non-registry values; true on commit frame
    Status submit(persist::AuthoredCommand, std::string_view label);                       // S3 params, ties, overlay, mode settings
    Status add_component(CsNameHash system, model::ComponentInstance init, std::string_view label);   // B0c; COMPONENT.NO_TABLE distinct
    Status change_static_model(u64 next_model, std::string_view label);   // F3: the edited static prop's model, one undo step
    Status make_movable(std::string_view label);                          // the edited imported static model made movable, one undo step
    Status make_mover(Vec3 offset, f32 duration, std::string_view label);  // every target gets the animated mover rows, one undo step
    Status remove_component(int component_index, std::string_view label);                              // B0c
    bool   pick_actor(ActorId& out);                       // enters B4a's viewport/hierarchy pick mode; true on the pick frame; Esc cancels
    void   navigate(const NavTarget&);
    HandleState state() const;                             // phase of the widget drawn last (drag begin/end for custom code)
    std::string_view map_name() const;                     // appended (RCOMBAT): the map's export name, for new actors' names
    // appended (F2): level-owned shapes (a detail zone's box or sphere). The composed set, read once per document
    // change (nullptr when the level's shapes do not compose); one shape's SShapeLists row set in one undo entry.
    const codecs::ShapeSet* level_shapes() const;
    Status                  set_level_shape_row(u64 shape_key, std::span<const u8> row, std::string_view label);
    // appended (EDITORUX7): the card's own row (nullptr in actor sections), and EditorController::model_skeleton.
    const model::ComponentInstance* edited_component() const;
    u64                             model_skeleton(u64 model) const;
    // appended (XLEVEL): other levels' models on `own`'s skeleton (EditorController::other_level_models), skipping
    // values already in `out`; a skinned `own` with none gets a note row saying so. Nothing until the catalog exists.
    void                            add_other_level_models(u64 own, std::vector<SymbolItem>& out) const;
    // appended (GM-P4): the controller, for the edits shared with the agent ops (screen_edits).
    EditorController&               controller() const;
    // appended (B0a): the host's state. Contexts are built only by the hosts in inspect_setup.hpp.
protected:
    detail::ContextState* state_ = nullptr;
};

class ActorContext : public Scope {};                      // actor sections: no component()

class EditContext : public Scope {
public:
    const model::ComponentInstance& component() const;
    int                             component_index() const;
    // Drawing (echo_editors). Return true on the frame the value was committed (drag release / enter / pick).
    bool field(const FieldSpec&);
    bool list(const ListSpec&);
    // Keyed rows (script params): finds the row whose key_leaf == key; draws value_leaf with a DRAW-TIME spec.
    // A missing row draws the default (override_state 1) and is inserted through replace() only on commit,
    // never on draw.
    bool keyed(std::string_view table, std::string_view key_leaf, u64 key, std::string_view value_leaf, const FieldSpec&,
               const RowRef* parent = nullptr);
    // Values and rows (inspect_context.cpp, testable).
    const model::FieldValue* value(std::string_view field) const;                 // staged if any, else stored
    const model::FieldValue* value(RowRef, std::string_view leaf) const;
    std::optional<FieldId>   row_field(RowRef, std::string_view leaf) const;
    u32                      row_count(std::string_view table, const RowRef* parent = nullptr) const;
    std::optional<u32>       find_row(std::string_view table, std::string_view key_leaf, u64 key, const RowRef* parent = nullptr) const;
    void   stage(FieldId, model::FieldValue);                                       // live preview, no undo entry
    void   stage(RowRef, std::string_view leaf, model::FieldValue);
    Status commit(std::string_view label);                                          // all staged -> ONE undo entry
    void   cancel();                                                                // drop staged, restore preview
    void   stage_bit(FieldId, u32 bit, bool on);   // appended (B5b): one bit of a flags word on every target
    bool   dragging() const;                                                        // staged values pending
    Status replace(model::ComponentInstance next, std::string_view label);          // refused with INSPECT.DRAG_ACTIVE while dragging()
    Status insert_row(RowRef at, model::NestedRow row, std::string_view label);    // via write_nested + replace
    Status erase_row(RowRef, std::string_view label);                               // refuses below min_rows
    Status move_row(RowRef from, u32 to, std::string_view label);                   // refuses unless the ListSpec is reorderable
};

// Viewport handles. Coordinates are WORLD; bound handles convert to the stored space themselves.
class HandleContext {
public:
    const model::Document&          document() const;
    const model::Actor&             actor() const;
    const model::ComponentInstance& component() const;
    EditContext&                    edit();
    bool                            show_all() const;     // drawn for an unselected actor (handles_when_unselected + overlay toggle)
    // Bound: the context stages on drag, commits ONE undo entry on Released, cancels on Esc/undo. Returns the phase.
    HandleState box(u32 id, const BoxBinding&, HandleStyle = {});
    HandleState point(u32 id, RowRef, std::string_view leaf, ActorId frame = {}, HandleStyle = {});   // frame {}: stored world
    // Free-form (graph literals, Tier C points): the caller writes on Released through edit().submit().
    HandleState point(u32 id, Vec3& world, HandleStyle = {});
    HandleState pose(u32 id, Vec3& world, Quat& ori, HandleStyle = {});
    HandleState sphere(u32 id, Vec3& centre, f32& radius, HandleStyle = {});
    HandleState line(u32 id, Vec3& a, Vec3& b, HandleStyle = {});
    std::optional<u32> active_handle() const;              // inspector row <-> viewport highlight
    HandleAction       action(u32 id);                     // Delete / Duplicate pressed on a handle (row add/remove from viewport)
    // appended (B0a)
    HandleState box(u32 id, Obb& world, HandleStyle = {});   // F2, free-form: the caller writes on Released
protected:
    EditContext* edit_ = nullptr;
    bool         show_all_ = false;
};
class OverlayHandleContext {                               // global overlays ("Show script points")
public:
    const model::Document& document() const;
    std::span<const ActorId> selection() const;
    HandleState point(u32 id, Vec3& world, HandleStyle = {});
    HandleState pose(u32 id, Vec3& world, Quat& ori, HandleStyle = {});
    HandleState line(u32 id, Vec3& a, Vec3& b, HandleStyle = {});
    Status submit(persist::AuthoredCommand, std::string_view label);
    // appended (B0a)
    // appended (VZ5a): free-form box handles (the caller writes on Released), a Delete/Duplicate on a focused
    // handle, and the controller's document generation for caches keyed on the open document.
    HandleState  box(u32 id, Obb& world, HandleStyle = {});
    HandleAction action(u32 id);
    u64          document_generation() const;
    u64          content_revision() const;   // stays for a pure move: see EditorController
protected:
    detail::ContextState* state_ = nullptr;
};

struct ComponentEditor {
    std::string_view                  type_name;          // "CEventCR" (registry name without the Win10 suffix)
    std::string_view                  title;              // "Trigger volume"
    std::string_view                  icon = {};          // ICON_LC_*
    std::span<const FieldSpec>        fields = {};
    std::span<const ListSpec>         lists = {};
    std::span<const std::string_view> hidden = {};        // runtime-only fields beyond the global list (s2.5)
    void (*draw)(EditContext&)        = nullptr;          // custom body, after fields/lists
    void (*handles)(HandleContext&)   = nullptr;
    int                               order = 100;
    // appended
    std::string (*title_of)(const EditContext&) = nullptr;  // dynamic card title ("Script: Arena rules")
    void        (*header)(EditContext&)         = nullptr;  // header slot (picker, badge, enable checkbox)
    bool        handles_when_unselected         = false;
    // appended (P2b): the collapsed card's chip, written into buf (cap bytes, NUL included); an empty buf shows none.
    void (*summary)(const EditContext&, char* buf, std::size_t cap) = nullptr;
};
// appended (P2b): "Label value · Label value" from the first `count` basic number, bool or enum fields with a value.
void summarize_fields(const EditContext&, std::span<const FieldSpec> fields, int count, char* buf, std::size_t cap);
struct ActorSection {
    std::string_view title;
    std::string_view icon = {};
    bool (*applies)(const model::Actor&) = nullptr;
    void (*draw)(ActorContext&)          = nullptr;
    int  order = 100;
    // A row this section presents itself: while the section applies, the row draws no component card of its own
    // (it stays in the raw footer). One card per concept (UX-A 3.3).
    bool (*claims)(const model::ComponentInstance&) = nullptr;
    bool (*applies_with)(const EditorController&, const model::Actor&) = nullptr;   // a test that reads the editor's records
};
struct HandleOverlay { std::string_view name; bool (*enabled)(); void (*handles)(OverlayHandleContext&); };

// Move hook: called once per move commit from the controller's SINGLE move-commit path, which every transform
// writer goes through. `extra` is folded into the same author_compound (one undo entry). Not called on
// undo/redo. One pass: commands in `extra` that move actors do not re-trigger hooks.
using TransformDependent = void (*)(const model::Document&, std::span<const ActorMove>,
                                    std::vector<persist::AuthoredCommand>& extra);

// Static registration (PanelRegistration pattern). Duplicate type_name: diagnostic, first wins.
struct ComponentEditorRegistration    { explicit ComponentEditorRegistration(const ComponentEditor&); };
struct ActorSectionRegistration       { explicit ActorSectionRegistration(const ActorSection&); };
struct HandleOverlayRegistration      { explicit HandleOverlayRegistration(const HandleOverlay&); };
struct TransformDependentRegistration { explicit TransformDependentRegistration(TransformDependent); };
void register_transform_dependent(TransformDependent);
// What goes along with a move: the start and end points of the object's own moving rows, then the hooks' edits. A move
// written outside the controller's commit (a marker drag, a placed copy) calls it too and folds `out` into its own
// author_compound, so all of it is one undo step. `doc` holds the moved actors.
void add_transform_dependents(const model::Document& doc, std::span<const ActorMove>, std::vector<persist::AuthoredCommand>& out);

const ComponentEditor*        editor_for(CsNameHash system);     // nullptr: no friendly editor
std::span<const ActorSection> actor_sections();
std::span<const FieldId>      covered_fields(const model::ComponentInstance&);  // cached per (system, nested row-count signature)
bool                          is_runtime_only(CsNameHash system, std::string_view field);
// Every named field of the component's codec record, raw and runtime ones included, labelled by its record name:
// what set_fields falls back to for a key no card row edits.
std::span<const FieldSpec>    record_fields(CsNameHash system);
Editability                   editability(CsNameHash system);   // registered editor -> Friendly; else component_editability.tsv; unlisted -> AdvancedOnly
std::span<const std::string>  registration_diagnostics();       // tests assert on these

// appended (W2-INSPECT): the Inspector folds the cards of one concept into one card (UX-A 3.3). The table names
// registry types; an unknown name is a startup diagnostic and its row is dropped.
struct CardGroup { std::string_view name; bool folded; };
std::span<const CardGroup>      card_groups();                     // in drawing order
const CardGroup*                card_group_of(CsNameHash system);  // nullptr: the type has a card of its own
std::optional<std::string_view> card_title_override(CsNameHash system);
}  // namespace echo::ui::inspect
