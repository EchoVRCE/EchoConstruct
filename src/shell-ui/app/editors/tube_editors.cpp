// The Inspector's Launch tube section (FW design 3.2). Every edit goes through ui::tubes, the path the launch_tube
// entity adapter also takes, so the GUI and the agent cannot differ.
#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <imgui.h>

#include "editor_kit.hpp"

#include <ui/controller.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/feature_keys.hpp>
#include <ui/inspect.hpp>
#include <ui/tube_assembly.hpp>
#include "../kit_imgui.hpp"

namespace echo::ui::inspect {
using namespace editor_kit;
namespace {

namespace tubes = ui::tubes;

// The selected tube's exit and flight-path handles in the viewport, while its section is open. A released drag is
// left here, and the section applies it on its next draw through the same ui::tubes calls as its fields.
struct TubeHandles {
    ActorId                              selected{};
    int                                  drawn_frame = -1;
    std::optional<ActorId>               exit;
    Vec3                                 exit_at{};
    std::optional<std::pair<Vec3, Vec3>> flight;
    bool                                 flight_editable = false;
    std::optional<Vec3>                  exit_released;
    std::optional<std::pair<bool, Vec3>> flight_released;   // (end, world)
};

TubeHandles& tube_handles() {
    static TubeHandles h;
    return h;
}

constexpr u32 kExitHandle = 3'020'001, kFlightLine = 3'020'002, kFlightBegin = 3'020'003, kFlightEnd = 3'020'004;

bool applies_to_tube(const EditorController& c, const model::Actor& a) {
    return tubes::tube_for(tubes::tube_assembly(c), a.id) != nullptr;
}

void show_status(const Status& s) {
    if (!s.ok() && !s.diagnostics().empty()) ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("%s", s.diagnostics().front().message.c_str()));
}

std::optional<Vec3> position_of(const model::Document& doc, ActorId id) {
    for (const model::Actor& a : doc.actors)
        if (a.id == id) return a.transform.pos;
    return std::nullopt;
}

void draw_tube(ActorContext& ctx) {
    EditorController&      c = ctx.controller();
    const tubes::Assembly& a = tubes::tube_assembly(c);
    const tubes::Tube*     t = tubes::tube_for(a, ctx.actor().id);
    if (t == nullptr) return;
    const tubes::Tube      tube = *t;
    const model::Document& doc  = c.document();
    TubeHandles&           handles = tube_handles();
    static Status          last;

    if (handles.selected == ctx.actor().id) {
        if (handles.exit_released && tube.exit && handles.exit == tube.exit) {
            const Vec3 to = *handles.exit_released;
            last = tubes::move_one_object(c, tube, *tube.exit, {to.x - handles.exit_at.x, to.y - handles.exit_at.y, to.z - handles.exit_at.z}, 0.f);
        }
        if (handles.flight_released) last = tubes::set_flight_point(c, tube, handles.flight_released->first, handles.flight_released->second);
    }
    handles.exit_released.reset();
    handles.flight_released.reset();

    // A shared member belongs to every tube (design 3.2): list them all, and never offer one tube's move or handles.
    const bool shared = tubes::is_shared(a, ctx.actor().id);
    if (shared) {
        ::echo::shell::kit::Text(::echo::shell::kit::format("Shared by all %zu tubes", a.tubes.size()));
        if (const auto why = a.shared_why.find(static_cast<u32>(ctx.actor().id)); why != a.shared_why.end()) ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("%s", why->second.c_str()));
        for (const tubes::Tube& each : a.tubes)
            ::echo::shell::kit::BulletText(::echo::shell::kit::format("%s team, tube %u: %s", std::string(tubes::team_name(each.team)).c_str(), each.index, tubes::member_name(doc, each.seed).c_str()));
    } else {
        ::echo::shell::kit::Text(::echo::shell::kit::format("%s team, tube %u", std::string(tubes::team_name(tube.team)).c_str(), tube.index));
    }

    kit::SubHeading("Move / Turn the whole tube");
    static Vec3 offset{};
    static f32  turn = 0.f;
    const bool  whole = !shared && a.move_refusal.empty() && tube.move_refusal.empty() && evidence::feature_offered(feature_keys::kTubesMoveWhole);
    if (shared) ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("%s", "No tube's move takes an object every tube shares. Move and Turn here act on it alone."));
    else if (!a.move_refusal.empty()) ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("%s", a.move_refusal.c_str()));
    else if (!tube.move_refusal.empty()) ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("%s", tube.move_refusal.c_str()));
    else if (!whole) ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("%s", evidence::not_offered_why(feature_keys::kTubesMoveWhole).c_str()));
    else if (const std::string_view note = evidence::feature_note(feature_keys::kTubesMoveWhole); !note.empty()) ::echo::shell::kit::TextDisabled(::echo::shell::kit::format("%s", note.data()));
    ::echo::shell::kit::DragFloat3(::echo::shell::kit::label("Move by (m)"), &offset.x, 0.05f);
    ::echo::shell::kit::DragFloat(::echo::shell::kit::label("Turn by (deg)"), &turn, 0.5f, -180.f, 180.f);
    if (kit::Button(ui::shown_text(whole ? "Move whole tube" : "Move selected object"), kit::Kind::Secondary, kit::Size::Sm)) {
        last = whole ? tubes::move_whole_tube(c, tube, offset, turn) : tubes::move_one_object(c, tube, ctx.actor().id, offset, turn);
        if (last.ok()) offset = {}, turn = 0.f;
    }

    const std::optional<Vec3> exit_at = !shared && tube.exit ? position_of(doc, *tube.exit) : std::nullopt;
    if (exit_at) {
        ::echo::shell::kit::Text(::echo::shell::kit::format("Exit: %s", tubes::member_name(doc, *tube.exit).c_str()));
        const tubes::ExitPushPathPlacer placer = tubes::exit_push_path_placer();
        const char* why = placer == nullptr ? "Push paths are placed by the editor window, and this host has none." : nullptr;
        if (kit::Button("Add a push path from this exit", kit::Kind::Secondary, kit::Size::Sm, nullptr, ui::shown_text(why)) && placer != nullptr)
            last = tubes::add_exit_push_path(c, tube);
    }

    const auto points  = shared ? std::nullopt : tubes::flight_points(doc, tube);
    const bool offered = evidence::feature_offered(feature_keys::kTubesFlightPath);
    if (!shared) kit::SubHeading("Flight path");
    if (points) {
        Vec3 begin = points->first, end = points->second;
        if (!offered) {
            ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("%s", evidence::not_offered_why(feature_keys::kTubesFlightPath).c_str()));
            ::echo::shell::kit::BeginDisabled(true, "why.tube.ends_fixed");
        } else if (const std::string_view note = evidence::feature_note(feature_keys::kTubesFlightPath); !note.empty()) {
            ::echo::shell::kit::TextDisabled(::echo::shell::kit::format("%s", note.data()));
        }
        ::echo::shell::kit::DragFloat3(::echo::shell::kit::label("Start"), &begin.x, 0.05f);
        if (ImGui::IsItemDeactivatedAfterEdit()) last = tubes::set_flight_point(c, tube, false, begin);
        ::echo::shell::kit::DragFloat3(::echo::shell::kit::label("End"), &end.x, 0.05f);
        if (ImGui::IsItemDeactivatedAfterEdit()) last = tubes::set_flight_point(c, tube, true, end);
        if (!offered) ::echo::shell::kit::EndDisabled();
    } else if (!shared) {
        kit::EmptyState(nullptr, "No flight path", "This tube has no launcher platform rows.");
    }

    if (!a.shared.empty()) {
        kit::SubHeading("Shared with other tubes");
        for (const ActorId id : a.shared) {
            const auto why = a.shared_why.find(static_cast<u32>(id));
            ::echo::shell::kit::BulletText(::echo::shell::kit::format("%s: %s", tubes::member_name(doc, id).c_str(), why == a.shared_why.end() ? "" : why->second.c_str()));
        }
    }
    if (!a.unassigned.empty()) {
        // Rule 4: a tubes-kit object no rule puts in one tube is listed, never hidden behind a count.
        if (::echo::shell::kit::TreeNode(::echo::shell::kit::Id("not_in_any_tube"), ::echo::shell::kit::format("Not in any tube (%zu)", a.unassigned.size()))) {
            for (const ActorId id : a.unassigned) ::echo::shell::kit::BulletText(::echo::shell::kit::format("%s", tubes::member_name(doc, id).c_str()));
            ImGui::TreePop();
        }
    }
    show_status(last);

    handles.selected        = ctx.actor().id;
    handles.drawn_frame     = ImGui::GetFrameCount();
    handles.exit            = exit_at ? tube.exit : std::nullopt;
    handles.exit_at         = exit_at.value_or(Vec3{});
    handles.flight          = points;
    handles.flight_editable = offered;
}

bool tube_handles_visible() {
    const TubeHandles& h = tube_handles();
    return ImGui::GetCurrentContext() != nullptr && h.drawn_frame >= 0 && h.drawn_frame + 1 >= ImGui::GetFrameCount();
}

void draw_tube_handles(OverlayHandleContext& h) {
    TubeHandles& t = tube_handles();
    if (std::ranges::find(h.selection(), t.selected) == h.selection().end()) return;
    if (t.exit) {
        Vec3 at = t.exit_at;
        if (h.point(kExitHandle, at, {.label = "Tube exit", .owner = *t.exit}) == HandleState::Released) t.exit_released = at;
    }
    if (!t.flight) return;
    Vec3 begin = t.flight->first, end = t.flight->second;
    (void)h.line(kFlightLine, begin, end, {.dashed = true, .locked = true, .owner = t.selected});
    const bool locked = !t.flight_editable;
    const HandleState begin_state = h.point(kFlightBegin, begin, {.label = "Flight start", .locked = locked, .owner = t.selected});
    const HandleState end_state   = h.point(kFlightEnd, end, {.label = "Flight end", .locked = locked, .owner = t.selected});
    if (begin_state == HandleState::Released) t.flight_released = std::pair{false, begin};
    else if (end_state == HandleState::Released) t.flight_released = std::pair{true, end};
}

const ActorSectionRegistration kLaunchTubeSection{
    {.title = "Launch tube", .applies = [](const model::Actor&) { return true; }, .draw = draw_tube, .order = 20, .applies_with = applies_to_tube}};
const HandleOverlayRegistration kLaunchTubeHandles{{"Launch tube", tube_handles_visible, draw_tube_handles}};

}  // namespace
}  // namespace echo::ui::inspect
