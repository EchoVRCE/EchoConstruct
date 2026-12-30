// The map's button bar: the tools, Snap, Duplicate, Delete, Arrange and More.
#include <ui/shell_layout.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>

#include <lucide_icons.h>
#include <ui/ux6_parts.hpp>
#include <ui/view_hide.hpp>

#include "arrange_menu.hpp"
#include "command_hooks.hpp"
#include "commands.hpp"
#include "find_replace.hpp"
#include "panels.hpp"
#include "placement_vary.hpp"
#include "scene_part.hpp"
#include "scene_presets.hpp"
#include "shell.hpp"
#include "user_hidden.hpp"
#include "viewport_tools.hpp"

namespace echo::shell {
namespace {

constexpr const char* kPickFirst = "Click an object in the map first";

// ---- Why a row or button is grey

const char* needs_map(const Shell& s) { return s.controller.session().is_open() ? nullptr : "Open or make a map first"; }

const char* needs_objects(const Shell& s, std::size_t least, const char* why) {
    if (const char* no_map = needs_map(s)) return no_map;
    return s.controller.selection().actors().size() < least ? why : nullptr;
}
const char* needs_object(const Shell& s) { return needs_objects(s, 1, kPickFirst); }
const char* needs_two(const Shell& s) { return needs_objects(s, 2, "Pick two or more objects first"); }
const char* needs_three(const Shell& s) { return needs_objects(s, 3, "Pick three or more objects first"); }
const char* needs_object_or_light(const Shell& s) {
    if (const char* no_map = needs_map(s)) return no_map;
    return s.controller.selection().empty() && s.controller.selection().lights().empty() ? kPickFirst : nullptr;
}
const char* needs_anything(const Shell& s) {
    if (const char* no_map = needs_map(s)) return no_map;
    const ui::Selection& picked = s.controller.selection();
    return picked.empty() && picked.lights().empty() && !picked.scene_object() ? kPickFirst : nullptr;
}

// ---- Commands. What only a closer look can tell, such as a locked object, is said when it is pressed.

template <Command C>
void run(Shell& s) {
    if (command_enabled(s, C)) return run_command(s, C);
    const std::string why = command_state_reason(s, C);
    message(s, why.empty() ? "That can't be done right now." : why);
}
template <Command C, auto Needs>
const char* off(const Shell& s) {
    return command_off_reason(s, C, Needs(s));
}
template <Command C>
const char* key(const Shell&) {
    return command_shortcut_text(C);
}
template <Command C, auto Needs>
MenuEntry command_row(const char* icon, const char* label) {
    return {.icon = icon, .label = label, .run = run<C>, .unavailable = off<C, Needs>, .shortcut = command_shortcut_text(C)};
}

// ---- Tools

template <Tool T>
void set_tool(Shell& s) {
    s.tool = T;
}
template <Tool T>
bool tool_is(const Shell& s) {
    return s.tool == T;
}

const BarRegistration kSelect{{.id = "bar.map.select", .group = 0, .order = 0, .icon = ICON_LC_MOUSE_POINTER_2, .label = "Select",
                               .run = set_tool<Tool::Select>, .checked = tool_is<Tool::Select>, .shortcut = key<Command::SelectTool>}};
const BarRegistration kMove{{.id = "bar.map.move", .group = 0, .order = 1, .icon = ICON_LC_MOVE, .label = "Move",
                             .run = set_tool<Tool::Move>, .checked = tool_is<Tool::Move>, .shortcut = key<Command::MoveTool>}};
const BarRegistration kRotate{{.id = "bar.map.rotate", .group = 0, .order = 2, .icon = ICON_LC_ROTATE_3D, .label = "Rotate",
                               .run = set_tool<Tool::Rotate>, .checked = tool_is<Tool::Rotate>, .shortcut = key<Command::RotateTool>}};
const BarRegistration kScale{{.id = "bar.map.scale", .group = 0, .order = 3, .icon = ICON_LC_SCALE_3D, .label = "Scale",
                              .run = set_tool<Tool::Scale>, .checked = tool_is<Tool::Scale>, .shortcut = key<Command::ScaleTool>}};

// ---- Snap

template <int Centimetres>
void set_step(Shell& s) {
    s.snap = true;
    s.snap_move = static_cast<f32>(Centimetres) / 100.f;
}
template <int Centimetres>
bool step_is(const Shell& s) {
    return s.snap && std::abs(s.snap_move - static_cast<f32>(Centimetres) / 100.f) < 1e-4f;
}

// The question refuses a value past the limits; the box in the bar and in Snap's menu stops at them.
struct StepQuestion {
    const char* box;   // the number box's id
    const char* title;
    const char* text;
    NumberSpec  spec;
    double      least, most;
    const char* not_a_number;
    const char* past_limits;
    f32 Shell::*step;
    double      per_step{1};   // what is typed for a step of 1
};
constexpr StepQuestion kMoveStep{"##move_step", "Move step", "How far a move goes in one step, in metres.", {.unit = "m", .metres_per_unit = 1}, 0.01, 100,
                                 "Type a number, such as 0.75.", "Use 0.01 to 100 metres.", &Shell::snap_move};
constexpr StepQuestion kTurnStep{"##turn_step", "Turn step", "How far an object turns in one step, in degrees.", {.unit = "\xc2\xb0"}, 0.1, 180,
                                 "Type a number, such as 45.", "Use 0.1 to 180 degrees.", &Shell::snap_angle};
constexpr StepQuestion kScaleStep{"##scale_step", "Scale step", "How much bigger or smaller an object gets in one step, in percent.", {.unit = "%"}, 1, 100,
                                  "Type a number, such as 25.", "Use 1 to 100 percent.", &Shell::snap_scale, 100};

template <const StepQuestion& Q>
std::string step_now(const Shell& s) {
    char text[24];
    std::snprintf(text, sizeof text, "%.4g%s%s", static_cast<double>(s.*Q.step) * Q.per_step, Q.spec.metres_per_unit > 0 ? " " : "", Q.spec.unit);
    return text;
}

template <const StepQuestion& Q>
void ask_step(Shell& s) {
    static constexpr auto typed_step = [](const Shell& shell, const std::string& typed) -> std::optional<double> {
        const std::optional<NumberEdit> read = read_number(typed, Q.spec);
        return read ? std::optional(read->on(static_cast<double>(shell.*Q.step) * Q.per_step)) : std::nullopt;
    };
    AskSpec question{.title = Q.title, .text = Q.text, .yes = "Use it", .name = step_now<Q>(s)};
    question.refuse = [](Shell& shell, const std::string& typed) -> std::string {
        const std::optional<double> step = typed_step(shell, typed);
        if (!step) return Q.not_a_number;
        return *step >= Q.least && *step <= Q.most ? "" : Q.past_limits;
    };
    question.on_yes = [](Shell& shell, const std::string& typed) {
        shell.*Q.step = static_cast<f32>(*typed_step(shell, typed) / Q.per_step);
        shell.snap = true;
    };
    ask(s, std::move(question));
}

template <const StepQuestion& Q>
void step_field(Shell& s) {
    NumberSpec spec = Q.spec;
    spec.min = Q.least;
    spec.max = Q.most;
    const double now = static_cast<double>(s.*Q.step) * Q.per_step;
    NumberEdit   edit;
    if (!number_field(kit::label(Q.box), now, spec, edit)) return;
    s.*Q.step = static_cast<f32>(edit.on(now) / Q.per_step);
    s.snap = true;
}

std::string snap_value(const Shell& s) { return s.snap ? step_now<kMoveStep>(s) : "off"; }

template <ui::PivotMode M>
void set_pivot(Shell& s) {
    ui::set_pivot_mode(s.controller, M);
}
template <ui::PivotMode M>
bool pivot_is(const Shell& s) {
    return ui::pivot_mode(s.controller) == M;
}

template <bool PlacementVary::*Choice>
void flip_vary(Shell&) {
    placement_vary_state().*Choice = !(placement_vary_state().*Choice);
}
template <bool PlacementVary::*Choice>
bool vary_is_on(const Shell&) {
    return placement_vary_state().*Choice;
}

std::string percent(f32 size) { return std::to_string(std::lround(size * 100.f)) + "%"; }

constexpr NumberSpec kSizeRangeSpec{.min = 1, .max = 90, .unit = "%", .decimals = 0};

void ask_size_range(Shell& s) {
    const PlacementVary& vary = placement_vary_state();
    AskSpec question{.title = "Random size", .text = "How much bigger or smaller a new object may be, in percent.", .yes = "Use it",
                     .name = percent(vary.size_max - 1.f)};
    question.refuse = [](Shell&, const std::string& typed) -> std::string {
        const std::optional<NumberEdit> range = read_number(typed, kSizeRangeSpec);
        if (!range || range->op != NumberEdit::Op::Set) return "Type a number, such as 20.";
        return range->value < kSizeRangeSpec.min || range->value > kSizeRangeSpec.max ? "Use 1 to 90 percent." : "";
    };
    question.on_yes = [](Shell&, const std::string& typed) {
        const f32      range = static_cast<f32>(read_number(typed, kSizeRangeSpec)->value) / 100.f;
        PlacementVary& now = placement_vary_state();
        now.size_min = 1.f - range;
        now.size_max = 1.f + range;
        now.random_size = true;
    };
    ask(s, std::move(question));
}

bool turns_in_steps(const Shell& s) { return std::abs(s.snap_angle - 15.f) < 1e-3f; }

constexpr float kStepWidth = 66;

void snap_entries(Shell&, std::vector<MenuEntry>& out) {
    out.push_back({.label = "Snap to steps", .run = [](Shell& s) { s.snap = !s.snap; }, .checked = [](const Shell& s) { return s.snap; }});
    out.push_back({.label = "Move step", .run = ask_step<kMoveStep>, .field = step_field<kMoveStep>, .field_width = kStepWidth});
    out.push_back({.label = "Turn step", .run = ask_step<kTurnStep>, .field = step_field<kTurnStep>, .field_width = kStepWidth});
    out.push_back({.label = "Scale step", .run = ask_step<kScaleStep>, .field = step_field<kScaleStep>, .field_width = kStepWidth});
    out.push_back({});
    out.push_back({.label = "0.1 m steps", .run = set_step<10>, .checked = step_is<10>});
    out.push_back({.label = "0.25 m steps", .run = set_step<25>, .checked = step_is<25>});
    out.push_back({.label = "0.5 m steps", .run = set_step<50>, .checked = step_is<50>});
    out.push_back({.label = "1 m steps", .run = set_step<100>, .checked = step_is<100>});
    out.push_back({.label = "Turn in 15 degree steps", .run = [](Shell& s) { s.snap_angle = turns_in_steps(s) ? 1.f : 15.f; }, .checked = turns_in_steps,
                   .tip = "bar.map.snap.turn"});
    out.push_back({});
    out.push_back({.label = "When you place something"});
    out.push_back({.label = "Stand on surfaces", .run = flip_vary<&PlacementVary::align_to_surface>, .checked = vary_is_on<&PlacementVary::align_to_surface>,
                   .tip = "bar.map.snap.surface"});
    out.push_back({.label = "Turn it at random", .run = flip_vary<&PlacementVary::random_turn>, .checked = vary_is_on<&PlacementVary::random_turn>,
                   .tip = "bar.map.snap.random_turn"});
    const PlacementVary& vary = placement_vary_state();
    out.push_back({.label = "Random size, " + percent(vary.size_min) + " to " + percent(vary.size_max), .run = flip_vary<&PlacementVary::random_size>,
                   .checked = vary_is_on<&PlacementVary::random_size>, .tip = "bar.map.snap.random_size"});
    out.push_back({.label = "How random the size is...", .run = ask_size_range});
    out.push_back({});
    out.push_back({.label = "Arrows follow the map", .run = [](Shell& s) { s.local_space = false; }, .checked = [](const Shell& s) { return !s.local_space; }});
    out.push_back({.label = "Arrows follow the object", .run = [](Shell& s) { s.local_space = true; }, .checked = [](const Shell& s) { return s.local_space; }});
    out.push_back({});
    out.push_back({.label = "Turn around the middle", .run = set_pivot<ui::PivotMode::Centre>, .checked = pivot_is<ui::PivotMode::Centre>});
    out.push_back({.label = "Turn around the bottom", .run = set_pivot<ui::PivotMode::BottomCentre>, .checked = pivot_is<ui::PivotMode::BottomCentre>});
    out.push_back({.label = "Turn each on its own", .run = set_pivot<ui::PivotMode::EachOrigin>, .checked = pivot_is<ui::PivotMode::EachOrigin>});
    out.push_back({.label = "Turn around the last picked", .run = set_pivot<ui::PivotMode::LastSelected>, .checked = pivot_is<ui::PivotMode::LastSelected>});
}
const BarRegistration kSnap{{.id = "bar.map.snap", .group = 1, .icon = ICON_LC_MAGNET, .label = "Snap", .entries = snap_entries, .value = snap_value}};
const BarRegistration kMoveStepBox{{.id = "bar.map.move_step", .group = 1, .order = 1, .label = "Move step", .field = step_field<kMoveStep>, .field_width = kStepWidth, .if_room = true}};
const BarRegistration kTurnStepBox{{.id = "bar.map.turn_step", .group = 1, .order = 2, .label = "Turn step", .field = step_field<kTurnStep>, .field_width = kStepWidth, .if_room = true}};
const BarRegistration kScaleStepBox{{.id = "bar.map.scale_step", .group = 1, .order = 3, .label = "Scale step", .field = step_field<kScaleStep>, .field_width = kStepWidth, .if_room = true}};
const BarRegistration kFollowObject{{.id = "bar.map.follow_object", .group = 1, .order = 4, .icon = ICON_LC_AXIS_3D, .label = "Follow object",
                                     .run = [](Shell& s) { s.local_space = !s.local_space; }, .checked = [](const Shell& s) { return s.local_space; }, .if_room = true}};

// ---- Duplicate and Delete

const BarRegistration kDuplicate{{.id = "bar.map.duplicate", .group = 2, .order = 0, .icon = ICON_LC_COPY, .label = "Duplicate",
                                  .run = run<Command::Duplicate>, .unavailable = off<Command::Duplicate, needs_anything>, .shortcut = key<Command::Duplicate>}};
const BarRegistration kDelete{{.id = "bar.map.delete", .group = 2, .order = 1, .icon = ICON_LC_TRASH_2, .label = "Delete",
                               .run = run<Command::Delete>, .unavailable = off<Command::Delete, needs_anything>, .shortcut = key<Command::Delete>}};

// ---- Arrange

template <int Axis, int Side>
void line_up(Shell& s) {
    run_arrange_batch(s, agent::line_up_batch(movable_targets(s, 2), Axis, Side));
}

template <int Axis>
void spread_along(Shell& s) {
    run_arrange_batch(s, agent::spread_batch(movable_targets(s, 3), Axis));
}

// Along the direction the objects already stretch furthest in.
void spread_out(Shell& s) {
    const agent::ArrangeTargets targets = movable_targets(s, 3);
    if (targets.empty()) return;
    const Aabb                  all = agent::arrange_bounds(targets);
    const f32                   size[3] = {all.hi.x - all.lo.x, all.hi.y - all.lo.y, all.hi.z - all.lo.z};
    run_arrange_batch(s, agent::spread_batch(targets, static_cast<int>(std::ranges::max_element(size) - size)));
}

// Onto the last picked, which itself stays put, so it may be locked.
template <std::string (*Batch)(const agent::ArrangeTargets&)>
void put_at_last(Shell& s) {
    run_arrange_batch(s, Batch(movable_targets(s, 2, true)));
}

template <auto Change>
void change_folder(Shell& s) {
    const ui::Selection&       picked = s.controller.selection();
    const std::vector<ActorId> actors(picked.actors().begin(), picked.actors().end());
    const std::vector<LightId> lights(picked.lights().begin(), picked.lights().end());
    (void)Change(s, ObjectIds{actors, lights});
}

void arrange_entries(Shell&, std::vector<MenuEntry>& out) {
    out.push_back({.icon = ICON_LC_FOLDER_PLUS, .label = "Put in a new folder", .run = change_folder<new_folder>, .unavailable = needs_object_or_light,
                   .shortcut = "Ctrl+G"});
    out.push_back({.icon = ICON_LC_FOLDER_MINUS, .label = "Take out of the folder", .run = change_folder<take_out_of_folder>,
                   .unavailable = needs_object_or_light, .shortcut = "Ctrl+Shift+G"});
    out.push_back({});
    out.push_back({.icon = ICON_LC_ALIGN_START_VERTICAL, .label = "Line up left", .run = line_up<0, -1>, .unavailable = needs_two});
    out.push_back({.icon = ICON_LC_ALIGN_CENTER_VERTICAL, .label = "Line up middle, left to right", .run = line_up<0, 0>, .unavailable = needs_two});
    out.push_back({.icon = ICON_LC_ALIGN_END_VERTICAL, .label = "Line up right", .run = line_up<0, 1>, .unavailable = needs_two});
    out.push_back({.icon = ICON_LC_ALIGN_END_HORIZONTAL, .label = "Line up bottom", .run = line_up<1, -1>, .unavailable = needs_two});
    out.push_back({.icon = ICON_LC_ALIGN_CENTER_HORIZONTAL, .label = "Line up middle, up and down", .run = line_up<1, 0>, .unavailable = needs_two});
    out.push_back({.icon = ICON_LC_ALIGN_START_HORIZONTAL, .label = "Line up top", .run = line_up<1, 1>, .unavailable = needs_two});
    out.push_back({.label = "Line up front", .run = line_up<2, 1>, .unavailable = needs_two});
    out.push_back({.label = "Line up middle, front to back", .run = line_up<2, 0>, .unavailable = needs_two});
    out.push_back({.label = "Line up back", .run = line_up<2, -1>, .unavailable = needs_two});
    out.push_back({.label = "Spread out evenly", .run = spread_out, .unavailable = needs_three, .tip = "bar.map.arrange.spread", .new_column = true});
    out.push_back({.label = "Spread out left to right", .run = spread_along<0>, .unavailable = needs_three});
    out.push_back({.label = "Spread out up and down", .run = spread_along<1>, .unavailable = needs_three});
    out.push_back({.label = "Spread out front to back", .run = spread_along<2>, .unavailable = needs_three});
    out.push_back({});
    out.push_back({.icon = ICON_LC_ARROW_DOWN_TO_LINE, .label = "Drop to the floor", .run = [](Shell& s) { run_arrange_batch(s, agent::drop_batch(movable_targets(s, 1))); }, .unavailable = needs_object});
    out.push_back({.label = "Move onto the grid", .run = [](Shell& s) { run_arrange_batch(s, agent::grid_batch(movable_targets(s, 1), s.snap_move)); },
                   .unavailable = needs_object, .tip = "bar.map.arrange.grid"});
    out.push_back({.label = "Put on top of the last picked", .run = put_at_last<agent::on_top_batch>, .unavailable = needs_two});
    out.push_back({.label = "Put beside the last picked", .run = put_at_last<agent::beside_batch>, .unavailable = needs_two});
    out.push_back({.icon = ICON_LC_REPLACE, .label = "Replace with the last picked's model", .run = put_at_last<agent::replace_batch>, .unavailable = needs_two,
                   .tip = "bar.map.arrange.replace"});
    out.push_back({});
    out.push_back({.icon = ICON_LC_GRID_3X3, .label = "Row or grid...", .run = open_row_tool, .unavailable = needs_object_or_light, .tip = "bar.map.arrange.row"});
    out.push_back({.icon = ICON_LC_FLIP_HORIZONTAL_2, .label = "Mirror...", .run = open_mirror_tool, .unavailable = needs_object_or_light, .tip = "bar.map.arrange.mirror"});
    out.push_back({.icon = ICON_LC_DICES, .label = "Scatter...", .run = open_scatter_tool, .unavailable = needs_object, .tip = "bar.map.arrange.scatter"});
}
const BarRegistration kArrange{{.id = "bar.map.arrange", .group = 3, .order = 0, .icon = ICON_LC_ALIGN_START_VERTICAL, .label = "Arrange",
                                .entries = arrange_entries, .unavailable = needs_object_or_light}};

// ---- More

void unlock_everything(Shell& s) {
    const ui::ActorVisibility& view = s.controller.visibility();
    std::vector<ActorId>       actors;
    std::vector<LightId>       lights;
    for (const u32 id : view.locked) actors.push_back(static_cast<ActorId>(id));
    for (const u32 id : view.locked_lights) lights.push_back(static_cast<LightId>(id));
    ui::set_objects_locked(s.controller, actors, lights, false);
}
const char* nothing_locked(const Shell& s) {
    const ui::ActorVisibility& view = s.controller.visibility();
    return view.locked.empty() && view.locked_lights.empty() ? "Nothing is locked" : nullptr;
}

void select_opposite(Shell& s) { run_registered(s, "select.inverse"); }

void more_entries(Shell&, std::vector<MenuEntry>& out) {
    out.push_back({.icon = ICON_LC_EYE_OFF, .label = "Hide", .run = hide_selection, .unavailable = needs_anything,
                   .shortcut = command_shortcut_text(Command::HideSelection)});
    out.push_back({.label = "Hide everything else", .run = isolate_selection, .unavailable = isolate_unavailable_reason,
                   .shortcut = command_shortcut_text(Command::IsolateSelection), .tip = "bar.map.more.hide_others"});
    out.push_back({.icon = ICON_LC_LOCK, .label = "Lock or unlock", .run = toggle_lock_selection, .unavailable = needs_anything,
                   .shortcut = command_shortcut_text(Command::LockSelection), .tip = "bar.map.more.lock"});
    out.push_back({.icon = ICON_LC_LOCK_OPEN, .label = "Unlock everything", .run = unlock_everything, .unavailable = nothing_locked});
    out.push_back({});
    out.push_back(command_row<Command::Cut, needs_anything>(ICON_LC_SCISSORS, "Cut"));
    out.push_back(command_row<Command::Copy, needs_anything>(ICON_LC_CLIPBOARD_COPY, "Copy"));
    out.push_back(command_row<Command::Paste, needs_map>(ICON_LC_CLIPBOARD_PASTE, "Paste"));
    out.push_back({});
    out.push_back(command_row<Command::SelectAll, needs_map>(ICON_LC_BOX_SELECT, "Select everything"));
    out.push_back({.label = "Select all like this", .run = [](Shell& s) { select_similar(s, ui::SimilarBy::Type); }, .unavailable = needs_object});
    out.push_back({.label = "Select all with its material", .run = [](Shell& s) { select_similar(s, ui::SimilarBy::Material); }, .unavailable = needs_object});
    out.push_back({.label = "Select the opposite", .run = select_opposite, .unavailable = needs_map, .shortcut = "Ctrl+I", .tip = "bar.map.more.opposite"});
    out.push_back({});
    out.push_back({.icon = ICON_LC_REPLACE, .label = "Find and replace...", .run = open_find_replace, .unavailable = needs_map,
                   .shortcut = command_shortcut_text(Command::FindReplace)});
    out.push_back({.icon = ICON_LC_BOOKMARK, .label = "Save as my own piece...", .run = save_own_piece, .unavailable = needs_object, .tip = "bar.map.more.piece"});
    out.push_back({.icon = ICON_LC_DOWNLOAD, .label = "Save model to a file...", .run = [](Shell& s) { export_selected_meshes(s, false); },
                   .unavailable = needs_object, .tip = "bar.map.more.save_model"});
    out.push_back({.label = "Save model where it stands...", .run = [](Shell& s) { export_selected_meshes(s, true); }, .unavailable = needs_object,
                   .tip = "bar.map.more.save_model_place"});
    out.push_back({.label = "Save model as one piece...", .run = export_whole_objects, .unavailable = needs_object, .tip = "bar.map.more.save_model_whole"});
    out.push_back({});
    out.push_back({.icon = ICON_LC_BOX, .label = "Add a trigger zone", .run = add_trigger_volume, .unavailable = needs_map, .tip = "bar.map.more.trigger"});
    out.push_back({.icon = ICON_LC_MAP_PIN, .label = "Add a teleport", .run = add_teleport, .unavailable = needs_map, .tip = "bar.map.more.teleport"});
}
// In More while the bar has no room for it.
const BarRegistration kMeasure{{.id = "bar.map.measure", .group = 3, .order = 2, .icon = ICON_LC_RULER, .label = "Measure", .run = toggle_measure_mode,
                                .unavailable = needs_map, .checked = [](const Shell&) { return measure_mode(); }, .if_room = true}};
const BarRegistration kMore{{.id = "bar.map.more", .group = 3, .order = 1, .icon = ICON_LC_ELLIPSIS, .label = "More", .entries = more_entries}};

}  // namespace
}  // namespace echo::shell
