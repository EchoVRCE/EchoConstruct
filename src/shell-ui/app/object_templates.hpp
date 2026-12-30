#pragma once
#include <optional>
#include <span>

namespace echo::ui::needs { struct NeedRule; }
// Object kinds and what the stock objects of each kind carry, from the stock census the Add Component
// suggestions use, and templates that place a new object of a kind. Everything above the menu hooks draws
// nothing, for validation and tool callers; Shell's header still brings in ImGui's types.
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/persistence/edit_ops.hpp>
#include <ui/finding_producers.hpp>
#include <ui/object_needs.hpp>
#include <ui/prop_models.hpp>

#include "shell.hpp"

namespace echo::shell::kit { enum class Kind : std::uint8_t; }

namespace echo::shell {

struct ComponentNeed {
    CsNameHash  system{};
    std::string name;
    u32         percent{};   // of the kind's stock objects that carry it, rounded down
    bool        addable{};   // Add Component can add it
};

// A kind is named by an object's primary component: the first gameplay component it carries from a fixed
// priority list (spawn point, goal, disc, ...), else its component the fewest stock objects carry.
struct ObjectKind {
    CsNameHash                 system{};
    std::string                name;          // "Spawn point"
    std::string                description;   // one line: what it is for
    u32                        stock_count{};
    bool                       needs_mesh{};  // its example draws a model, which only the Content panel copies
    std::vector<ComponentNeed> required;      // carried by at least 90%, the kind's own component included
    std::vector<ComponentNeed> typical;       // carried by at least 50% and under 90%
    // The commonest makeup among the kind's stock objects that carry every required component: that
    // object's field values are the template's defaults, so they always agree with each other.
    std::string                example_level;
    u64                        example_nodeid{};
    std::string                summary;       // the required and typical lists as one paragraph
    std::string_view           why_not_alone;   // not empty: a copy of one isn't known to work, and this says so once it is placed
    bool                       curated{};     // named by the gameplay priority list; these kinds lead object_kinds()
};

enum class CensusState : u8 { NotStarted, Working, Ready, Unavailable };

// Starts the census on first use, or again when the data folder or level list changes, and adopts a
// finished one. Cheap enough to call every frame.
void        refresh_stock_census(Shell&);
// Cancels and joins a running census. Before exit: its thread imports levels through function-local statics that
// static teardown destroys before the census's own global would join it.
void        stop_stock_census();
CensusState stock_census_state();
u64         stock_census_generation();   // changes whenever object_kinds() is rebuilt

// Gameplay kinds first in priority order, then by how many stock objects there are. Empty until Ready.
// The span and requirements_for's pointer stay valid until the generation changes.
std::span<const ObjectKind> object_kinds();
const ObjectKind*           requirements_for(CsNameHash kind);

// The kind's example object cut down to its required and typical components, renamed after the kind,
// with its stock level's identities (for linking references) and its world transform there.
struct KindTemplate {
    persist::ActorTemplate actor;
    persist::SourceLevel   source;
    Trs                    world{};
};

// Reads the example's stock level on first use (seconds, on the calling thread), then serves it from memory.
// nullptr with `why` filled when the kind is unknown or the level cannot be read.
const KindTemplate* template_for(Shell&, CsNameHash kind, Status& why);

// Places a new object of the kind at `at` as one undo step and selects it. Refuses kinds that need a mesh.
Status create_from_template(Shell&, CsNameHash kind, const Trs& at);
// As create_from_template, but never reads a stock level on the calling thread: an unloaded template starts
// loading on a worker and the call refuses with UI.TEMPLATE.LOADING until it is ready (the agent's batches).
Status create_from_loaded_template(Shell&, CsNameHash kind, const Trs& at);
// Starts reading what create_from_loaded_template needs for the kind called `name`; false until that has ended.
bool template_ready(Shell&, std::string_view name);
// The template picker's placing, for one kind: at once when its template is in memory, else after a worker reads the
// example's stock level (draw_template_picker places it on a later frame). `rot` replaces the example's rotation; its
// scale stays, since a volume's scale is its size. false, with the reason logged, when nothing was asked for.
bool request_from_template(Shell&, CsNameHash kind, Vec3 point, std::optional<Quat> rot = std::nullopt);
// The kind whose name is `name`, ignoring case ("spawn point"); nullptr until the census is Ready.
const ObjectKind* kind_named(std::string_view name);

// The kind's required components `actor` lacks that Add Component can add.
std::vector<CsNameHash> missing_required(const model::Actor& actor, CsNameHash kind);
// make_object_a's checks, without writing: refuses a kind that needs a model on an actor without one, and warns of
// required components the editor cannot add. Empty when `kind` is not a census kind.
Status kind_refusals(const model::Actor& actor, CsNameHash kind);
// Adds them, as one undo step; the ones the editor cannot add are named in a warning.
Status make_object_a(Shell&, ActorId, CsNameHash kind);
// W3-F4: a new object of a prop kind (one whose stock objects draw a model) drawing `model`, one of the project's
// imports (ui::prop_models), with the kind's required components and its collision built as `shape`. ONE undo step;
// selects it. Refuses kinds whose stock objects draw no model.
Status create_prop(Shell&, CsNameHash kind, const ui::PropModel& model, Vec3 at, codecs::CollisionShape shape);

// Menu hooks. `surface`: where a new object goes; none places it at the camera's focus point.
void draw_template_menu_items(Shell&, std::optional<Vec3> surface);
// Every frame, outside any menu: the template picker, and placing an object whose template finished loading.
void draw_template_picker(Shell&);
// The prop picker's model rows drag with this payload (an index into the list the picker shows); the viewport's
// drop target hands it to drop_prop_model with the surface under the mouse.
inline constexpr const char* kPropModelPayload = "EMK2_PROP_MODEL";
void drop_prop_model(Shell&, std::size_t index, Vec3 at);

// Guided setup (FW-GUIDE, design 3.5). The Inspector's "What this object needs", the hierarchy badge, the Getting
// started count and the setup strip each read one cached evaluation; nothing is evaluated per frame.
// Add Component's GUI path: the component plus the kind's other required ones, as the agent's add_component adds them.
Status add_component_with_required(Shell&, ActorId, CsNameHash system, std::string label);
void   refresh_needs_section(Shell&, std::span<const ActorId> targets);   // once per Inspector frame
bool   has_blocking_need(Shell&, ActorId);                              // from the cached Problems rows
std::size_t            objects_left_to_set_up(Shell&);
std::optional<ActorId> next_object_to_set_up(Shell&);
// The Inspector's and the strip's fix path, the call the agent's needs.fix makes: one undo step however many objects.
Status fix_need_for(Shell&, std::span<const ActorId>, const ui::needs::NeedRule&, std::optional<std::string> picked);
// Opens when the object has an Unmet Pick need. draw_setup_strip opens it for whatever a placement just selected,
// so every placement route (templates, volumes, paste, the agent) gets it without a call of its own.
void   open_setup_strip(Shell&, ActorId);
void   draw_setup_strip(Shell&);
// Every need button of the Inspector and the strip: a literal stem (data/ui/label_wrappers.tsv makes it the
// ui_inventory key), then `subject` and `count` when given, then "##id". Formats on the stack: no allocation.
bool need_button(const char* stem, std::string_view subject, std::size_t count, std::string_view id, kit::Kind kind);
std::vector<std::string> need_choices(const model::Actor&, const ui::needs::NeedRule&);   // a Pick's named values
struct NeedsSectionStats {
    std::size_t   builds{};            // cache rebuilds since start: one per change, none per frame
    std::size_t   draws{};             // draws since the last take
    double        slowest_draw_ms{};   // since the last take
    std::array<float, 128> recent_draw_ms{};   // the last draws' times since the last take, at draws % 128
    std::uint64_t draw_allocations{};  // inside the draws since the last take, while alloc_count_begin runs
};
// needs_wiring.cpp: the NeedContext the agent's `needs`, Problems and the Inspector share.
ui::needs::NeedContext needs_context(const model::Document&, const ui::ProducerContext&,
                                     std::span<const ui::PreflightFinding> existing, const ui::ActorFindingIndex*);
enum class SetupMutant : u8 { None, AddOneOnly, TemplateIncomplete, TemplateTwoUndos, StripModal, FixAllEach, StripNoHook };
extern SetupMutant g_setup_mutant;   // --fw-guide-mutant

}  // namespace echo::shell
