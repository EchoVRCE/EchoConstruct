// PREFABS (PREFABS_DESIGN_v2 §5.4) and MOVECARD-1: Make it move ▸ (Hierarchy and viewport menus) and Library ▸ Prefabs.
// An ordinary prop's Inspector has no mover control; this is the one way to make an object slide, rotate, open as a
// door or lift as a platform, each a working mover (rows plus its graph) in one undo step.
#include "prefab_ui.hpp"

#include <algorithm>
#include <format>
#include <memory>
#include <utility>
#include <vector>

#include <echo/scripting/graph_commands.hpp>
#include <imgui.h>
#include <ui/event_xref.hpp>
#include <ui/gated_insert.hpp>
#include <ui/mover_path.hpp>
#include <ui/object_names.hpp>

#include "frame_hooks.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "viewport_tools.hpp"

namespace echo::shell {
namespace {

constexpr const char* kSelectFirst = "Select an object (a placed or imported model), then apply; or right-click it, Make it move.";

u64 mix(u64 x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

// The selection as a set: a sum of mixed ids does not depend on the order and needs no sorted copy.
u64 target_set_hash(std::span<const ActorId> targets) {
    u64 sum = 0;
    for (const ActorId id : targets) sum += mix(static_cast<u32>(id));
    return sum;
}

struct RowsKey {
    u64                      targets{};
    std::size_t              count{};
    u64                      edits{}, graphs{}, document{};
    const ui::PrefabLibrary* library{};
    std::size_t              prefabs{};   // an imported prefab file appends one
    bool operator==(const RowsKey&) const = default;
};

const char* blocked_reason(Shell& s, std::span<const ActorId> targets) {
    if (!s.session().is_open()) return "Open or make a map first.";
    for (const ActorId id : targets)
        if (move_blocked(s, id)) return "A selected object is locked: unlock it first.";
    return nullptr;
}

const ui::PrefabLibrary* library_or_reason(Shell& s, const char** why) {
    static std::string reason;
    const ui::PrefabLibrary* library = ui::prefabs_for(s.controller, &reason);
    if (library == nullptr) {
        *why = reason.c_str();
    } else if (library->prefabs.empty()) {
        *why = library->problems.empty() ? "There are no saved objects yet." : library->problems.front().c_str();
    }
    return library;
}

// Save the selected object, as Make into left it and the user then set it up, as a prefab Make into lists.
void draw_save_prefab(Shell& s, const ui::PrefabLibrary& library, std::span<const ActorId> targets) {
    static char name[64] = "";
    static int  scope    = 0;
    static bool replace  = false;
    kit::SubHeading("Save this object");
    kit::TextWrapped(kit::format("%s", "Saves the selected door, platform or movable object, with its offset, time, events and switches, as a saved object "
                             "you can apply to other models from Make into."));
    ImGui::SetNextItemWidth(220.0f);
    kit::InputTextWithHint(kit::label("##prefab_save_name"), "Name", name, sizeof name);
    kit::RadioButton("This project", &scope, 0);
    ImGui::SameLine();
    kit::RadioButton("All my projects", &scope, 1);
    kit::Checkbox(kit::label("Replace the saved object of that name"), &replace);
    const char* blocked = targets.size() != 1 ? "Select one object made with Make into." : name[0] == '\0' ? "Type a name first." : nullptr;
    if (!kit::Button("Save the selected object", kit::Kind::Secondary, kit::Size::Sm, "prefab.save_selection", ui::shown_text(blocked))) return;
    const Result<ui::Prefab> prefab = ui::prefab_from_object(s.controller, library, targets.front(), name);
    if (!prefab.ok()) {
        toast(s, LogLevel::Warning, prefab.diagnostics().empty() ? std::string("The object was not saved.") : prefab.diagnostics().front().message);
        return;
    }
    const Result<std::filesystem::path> saved =
        ui::save_prefab(s.controller, prefab.value(), scope == 0 ? ui::PrefabScope::Project : ui::PrefabScope::User, replace);
    if (!saved.ok()) {
        toast(s, LogLevel::Warning, saved.diagnostics().empty() ? std::string("The object was not saved.") : saved.diagnostics().front().message);
        return;
    }
    toast(s, LogLevel::Success, std::format("Saved '{}'. Select another model and pick it under Make into.", prefab.value().title));
    name[0] = '\0';
}

}  // namespace

const std::vector<MakeIntoRow>& make_into_rows(ui::EditorController& c, std::span<const ActorId> targets) {
    static std::vector<MakeIntoRow> rows;
    static RowsKey                  cached;
    static bool                     built = false;
    const ui::PrefabLibrary*                   library = ui::prefabs_for(c, nullptr);
    const std::shared_ptr<script::GraphStore>& store = c.session().graphs();
    const RowsKey key{target_set_hash(targets), targets.size(), c.edit_revision(), store != nullptr ? store->revision() : 0,
                      c.document_generation(), library, library != nullptr ? library->prefabs.size() : 0};
    if (ui::g_mutant_prefab_menu_allocates) rows = std::vector<MakeIntoRow>{};
    else if (built && key == cached) return rows;
    built  = true;
    cached = key;
    rows.resize(library != nullptr ? library->prefabs.size() : 0);
    for (std::size_t p = 0; p < rows.size(); ++p) {
        const ui::Prefab& prefab = library->prefabs[p];
        MakeIntoRow&      row = rows[p];
        row.prefab        = static_cast<u16>(p);
        row.refusal       = ui::PrefabRefusal::None;
        row.first_refused = ActorId{};
        row.reason.clear();
        for (const ActorId id : targets) {
            const ui::PrefabRefusal refusal = ui::prefab_target_check(c, ui::editor_event_registry(), prefab, id);
            if (refusal == ui::PrefabRefusal::None) continue;
            row.refusal       = refusal;
            row.first_refused = id;
            row.reason        = ui::prefab_refusal_text(c, prefab, id, refusal);
            break;
        }
    }
    return rows;
}

bool make_into(Shell& s, const ui::Prefab& prefab, std::span<const ActorId> targets) {
    if (targets.empty()) return false;
    // A copy: the targets may be the live selection, which the apply can change.
    const std::vector<ActorId> ids(targets.begin(), targets.end());
    const Result<ui::PrefabApplied> applied =
        ui::apply_prefab(s.controller, ui::editor_event_registry(), prefab, ids, {}, false, "Make into " + prefab.title);
    if (!applied.ok()) {
        toast(s, LogLevel::Warning,
              applied.diagnostics().empty() ? "Make into " + prefab.title + " was refused." : applied.diagnostics().front().message);
        return false;
    }
    if (!prefab.starter.empty()) ui::g_mover_drive_request = ids.front();
    const std::size_t made = applied.value().objects.size();
    toast(s, LogLevel::Success,
          made != 1                ? std::format("{}: done on {} objects. Undo takes them back.", prefab.title, made)
          : prefab.starter.empty() ? std::format("{}: done. Undo takes it back.", prefab.title)
                                   : std::format("{}: done. Its Movement card holds the settings; undo takes it back.", prefab.title));
    for (const Diagnostic& d : applied.value().notices) toast(s, LogLevel::Info, d.message);
    return true;
}

namespace {

// A fixed prop's path waits for its movable copy here; the map stays free to edit meanwhile.
struct WaitingPath {
    ui::MovableCopy copy;
    u64             session;
    double          since;
    bool            noted = false;
};
std::vector<WaitingPath> g_waiting_paths;

constexpr double kNoteAfter = 0.3;   // s: a copy that is ready sooner needs no note

void give_path(Shell& s, ActorId id, ui::MovableCopy* copy);

void tick_waiting_paths(Shell& s) {
    ui::EditorController& c = s.controller;
    std::erase_if(g_waiting_paths, [&](const WaitingPath& w) { return w.session != c.session().generation(); });
    if (g_waiting_paths.empty()) return;
    WaitingPath&        next = g_waiting_paths.front();
    const model::Actor* prop = model::find_actor(c.document(), next.copy.prop());
    const bool          ready = next.copy.ready(c);
    if (prop != nullptr && !next.noted && ImGui::GetTime() - next.since > kNoteAfter) {
        next.noted = true;
        toast(s, LogLevel::Info, "Making a movable copy of \"" + ui::shown_object_name(*prop) + "\". You can go on working.");
    }
    if (!ready || c.edit_locked() || ImGui::IsAnyMouseDown()) return;
    WaitingPath done = std::move(next);
    g_waiting_paths.erase(g_waiting_paths.begin());
    if (prop != nullptr) give_path(s, done.copy.prop(), &done.copy);
}

}  // namespace

void make_path(Shell& s, ActorId id) {
    const model::Actor* actor = model::find_actor(s.controller.document(), id);
    if (actor == nullptr) return;
    if (ui::is_path_mover(*actor)) {
        ui::g_mover_drive_request = id;
        toast(s, LogLevel::Success, "It already has a path. Drag its points in the map, or add and remove them under Movement.");
        return;
    }
    if (ui::is_fixed_game_prop(s.controller.document(), *actor)) {
        if (std::ranges::any_of(g_waiting_paths, [&](const WaitingPath& w) { return w.copy.prop() == id; })) return;
        g_waiting_paths.push_back({ui::MovableCopy(s.controller, id), s.controller.session().generation(), ImGui::GetTime()});
        return;
    }
    give_path(s, id, nullptr);
}

namespace {

void give_path(Shell& s, ActorId id, ui::MovableCopy* copy) {
    ui::EditorController&      c = s.controller;
    const model::Actor*        actor = model::find_actor(c.document(), id);
    const std::vector<ActorId> picked(c.selection().actors().begin(), c.selection().actors().end());
    const Vec3 at = actor->transform.pos;
    const std::optional<ui::MoverShape> slide = ui::mover_shape(*actor);
    const bool slides = slide && (slide->offset.x != 0.0f || slide->offset.y != 0.0f || slide->offset.z != 0.0f);
    ui::PathPlan plan;
    plan.points  = {slides ? slide->start : at, slides ? slide->end : Vec3{at.x + 3.0f, at.y, at.z}};
    plan.seconds = {slides ? slide->duration : 2.0f};
    const Status made = ui::make_path_mover(c, ui::editor_event_registry(), id, std::move(plan), "Make it move: Path", &id, copy);
    if (!made.ok()) {
        toast(s, LogLevel::Warning, made.diagnostics().empty() ? std::string("Path was refused.") : made.diagnostics().front().message);
        return;
    }
    // Another object picked while the copy was made stays picked.
    if (copy != nullptr && std::ranges::find(picked, copy->prop()) == picked.end()) c.select(picked, ui::SelectMode::Replace);
    else ui::g_mover_drive_request = id;
    ui::g_show_path_request = id;
    for (const Diagnostic& d : made.diagnostics()) toast(s, LogLevel::Info, d.message);
    toast(s, LogLevel::Success, "It moves back and forth between 2 points from the start of the round. Drag them in the map, or add more under "
                                "Movement. Undo takes it back.");
}

constexpr f32 kLongestFrame = 0.1f;    // s: a frame that took longer doesn't skip the part it hid
constexpr f32 kLongestShown = 30.0f;   // s: saving and Check map wait while an object is shown away from its place

struct ShownPath {
    ui::PathPlan  plan;
    ui::Transform rest;
    f32           at{}, length{};
    u64           generation{}, edits{};
};
ShownPath g_shown;
bool      g_moving_it = false;

void stop_shown_path(ui::EditorController& c) {
    ui::g_shown_path.reset();
    c.cancel_transform_preview();
}

// What the object's own rows do: its path, or a slide there and back.
std::optional<ui::PathPlan> shown_plan(const ui::EditorController& c, const model::Actor& actor) {
    if (std::optional<ui::PathShape> path = ui::path_shape(c.document(), c.session().graphs().get(), c.session().export_map_name(), actor)) return std::move(path->plan);
    const std::optional<ui::MoverShape> slide = ui::mover_shape(actor);
    if (!slide || !(slide->duration > 0.0f)) return std::nullopt;
    return ui::PathPlan{{slide->start, slide->end}, {slide->duration}, ui::PathLoop::BackAndForth};
}

void show_path(ui::EditorController& c, ActorId id) {
    static const bool listening = [&c] {
        // A drag or an undo ends every preview and tells it here; the object is theirs from then on.
        c.on_preview([](ActorId, const ui::Transform&) { if (!g_moving_it) ui::g_shown_path.reset(); });
        return true;
    }();
    (void)listening;
    const model::Actor* actor = model::find_actor(c.document(), id);
    if (actor == nullptr) return;
    std::optional<ui::PathPlan> plan = shown_plan(c, *actor);
    if (!plan) return;
    const std::size_t legs = plan->seconds.size() * (plan->loop == ui::PathLoop::BackAndForth ? 2 : 1);
    f32 travel = 0.0f;
    for (const f32 leg : plan->seconds) travel += leg;
    if (plan->loop == ui::PathLoop::BackAndForth) travel *= 2.0f;
    f32 trip = travel + static_cast<f32>(legs) * ui::kPathLegGuard;
    // It stands at the end for a moment: before it is back, or before the next round as in the game.
    trip += plan->loop == ui::PathLoop::Once ? 1.0f : ui::path_slack(plan->loop, legs, travel);
    c.begin_transform_preview(std::span(&id, 1));
    g_shown = {std::move(*plan), actor->transform, 0.0f, std::min(trip, kLongestShown), c.document_generation(), c.edit_revision()};
    ui::g_shown_path = id;
}

}  // namespace

void tick_shown_path(Shell& s) {
    ui::EditorController& c = s.controller;
    tick_waiting_paths(s);
    if (const std::optional<ActorId> asked = std::exchange(ui::g_show_path_request, std::nullopt)) {
        const bool same = ui::g_shown_path == asked;
        if (ui::g_shown_path) stop_shown_path(c);
        if (!same && !c.previewing()) show_path(c, *asked);
    }
    if (!ui::g_shown_path) return;
    g_shown.at += std::min(ImGui::GetIO().DeltaTime, kLongestFrame);
    if (g_shown.at >= g_shown.length || g_shown.generation != c.document_generation() || g_shown.edits != c.edit_revision()) return stop_shown_path(c);
    ui::Transform now = g_shown.rest;
    now.pos     = ui::path_position(g_shown.plan, g_shown.at);
    g_moving_it = true;
    c.preview_transform(*ui::g_shown_path, now);
    g_moving_it = false;
}

void draw_make_into_menu(Shell& s, std::span<const ActorId> targets) {
    if (!kit::BeginMenu(kit::label(ICON_LC_WAND_SPARKLES "  Make it move"))) {
        item_tooltip("prefab.make_into");
        return;
    }
    const char*              why = nullptr;
    const ui::PrefabLibrary* library = library_or_reason(s, &why);
    if (why != nullptr) {
        kit::TextDisabled(kit::format("%s", why));
        ImGui::EndMenu();
        return;
    }
    const char* blocked = blocked_reason(s, targets);
    for (const MakeIntoRow& row : make_into_rows(s.controller, targets)) {
        const ui::Prefab& prefab = library->prefabs[row.prefab];
        const char*       reason = blocked != nullptr ? blocked : row.reason.empty() ? nullptr : row.reason.c_str();
        ImGui::PushID(static_cast<int>(row.prefab));
        const bool chosen = kit::MenuItem(kit::label(prefab.title.c_str()), nullptr, false, kit::enabled_unless(ui::shown_text(reason)));
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
            kit::SetTooltip(kit::format("%s", reason != nullptr ? reason : prefab.sentence.c_str()));
        ImGui::PopID();
        if (chosen) {
            make_into(s, prefab, targets);
            break;
        }
    }
    ImGui::Separator();
    const bool one = targets.size() == 1;
    if (kit::MenuItem(kit::label("Path..."), nullptr, false, kit::enabled_unless(ui::shown_text(blocked != nullptr ? blocked : one ? nullptr : "A path moves one object: select just one.")))) make_path(s, targets.front());
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled)) {
        kit::SetTooltip(kit::format("%s", blocked != nullptr ? blocked
                                : !one             ? "A path moves one object: select just one."
                                                   : "Travels through points you place, once, back and forth or round in a loop, each leg "
                                                     "in its own time. Its collision moves with it."));
    }
    ImGui::EndMenu();
}

void draw_prefab_tab(Shell& s) {
    const char*              why = nullptr;
    const ui::PrefabLibrary* library = library_or_reason(s, &why);
    if (why != nullptr) {
        kit::EmptyState(ICON_LC_DOOR_OPEN, "No saved objects", ui::shown_text(why));
        return;
    }
    static std::vector<std::string> card_ids;   // rebuilt only when a saved prefab changes the library
    static const ui::PrefabLibrary* card_library = nullptr;
    if (card_library != library || card_ids.size() != library->prefabs.size()) {
        card_library = library;
        card_ids.clear();
        for (const ui::Prefab& prefab : library->prefabs) card_ids.push_back("prefab." + prefab.key);
    }
    const std::span<const ActorId> targets = s.controller.selection().actors();
    const char* blocked = targets.empty() ? kSelectFirst : blocked_reason(s, targets);
    if (targets.empty()) kit::TextDisabled(kit::format("%s", kSelectFirst));
    for (const MakeIntoRow& row : make_into_rows(s.controller, targets)) {
        const ui::Prefab& prefab = library->prefabs[row.prefab];
        const char*       reason = blocked != nullptr ? blocked : row.reason.empty() ? nullptr : row.reason.c_str();
        ImGui::PushID(static_cast<int>(row.prefab));
        if (kit::BeginCard(ui::shown_text(card_ids[row.prefab].c_str()), ui::shown_text(prefab.title.c_str()), {.icon = ICON_LC_DOOR_OPEN, .collapsible = false})) {
            kit::TextWrapped(kit::format("%s", prefab.sentence.c_str()));
            if (kit::Button("Apply to selection", kit::Kind::Primary, kit::Size::Sm, "prefab.apply_selection", ui::shown_text(reason))) make_into(s, prefab, targets);
            if (reason != nullptr && !targets.empty()) kit::DisabledReason(ui::shown_text(reason));
        }
        kit::EndCard();
        ImGui::PopID();
    }
    draw_save_prefab(s, *library, targets);
    if (!library->problems.empty()) {
        kit::SubHeading("Not loaded");
        for (const std::string& problem : library->problems) kit::TextDisabled(kit::format("%s", problem.c_str()));
    }
}

}  // namespace echo::shell
