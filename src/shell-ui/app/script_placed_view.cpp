// Script-placed buttons in the viewport: a mark on each, a note in the inspector and
// View > Script-placed buttons, which folds them away with the user's Hide.
#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>

#include <echo/renderer/live_scene.hpp>
#include <echo/renderer/preview.hpp>
#include <echo/renderer/scene.hpp>
#include <ui/controller.hpp>
#include <ui/inspect.hpp>
#include <ui/object_ref.hpp>
#include <ui/stock_scripts.hpp>
#include <ui/view_hide.hpp>
#include <ui/views.hpp>

#include "command_hooks.hpp"
#include "shell.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "viewport_tool_hooks.hpp"

namespace echo::shell {

// w7_buttons_tests' must-fail: the marks keep the hidden state they were built with.
bool g_mutant_script_placed_stale_fold = false;

namespace {

constexpr u32 kMarkColour = 0xFFE08CC8u;   // 0xAABBGGRR: violet, unlike the script-point and spawn handles

struct Mark {
    ActorId     button{};
    ActorId     script_actor{};
    u32         actor_index{};   // in doc.actors, checked against `button` before every use
    bool        hidden{};
    std::string script;          // the script's display name
    std::string script_object;   // the label of the object that runs it
    std::string tip;
};

struct Marks {
    const ui::EditorController* controller{};
    u64                         document{~u64{0}}, scene{~u64{0}}, labels{~u64{0}}, visibility{~u64{0}};
    std::vector<Mark>               list;
    std::unordered_map<u32, std::size_t> by_actor;   // ActorId -> list index
};

Marks& marks() {
    static Marks m;
    return m;
}

// `scene` is the viewport's own, so the buttons were found when it was built: nothing here scans the document.
void refresh_marks(const ui::EditorController& controller, const render::SceneData& scene) {
    Marks&                     m = marks();
    const ui::ActorVisibility& visibility = controller.visibility();
    const bool same_scene = m.controller == &controller && m.document == controller.document_generation() && m.scene == scene.revision
                            && m.labels == controller.label_revision();
    if (same_scene && (m.visibility == visibility.generation || g_mutant_script_placed_stale_fold)) return;
    m.visibility = visibility.generation;
    if (!same_scene) {
        m.controller = &controller, m.document = controller.document_generation(), m.scene = scene.revision, m.labels = controller.label_revision();
        m.list.clear(), m.by_actor.clear();
        const model::Document& doc = controller.session().document();
        const ui::NameTable&   names = controller.session().names();
        for (const render::ScriptPlacedButton& placed : scene.script_placed_buttons) {
            if (placed.actor >= doc.actors.size() || placed.script_actor >= doc.actors.size()) continue;
            Mark mark;
            mark.button = doc.actors[placed.actor].id, mark.script_actor = doc.actors[placed.script_actor].id, mark.actor_index = placed.actor;
            mark.script = ui::script_name_on(doc, doc.actors[placed.script_actor].id, placed.script);
            mark.script_object = ui::object_ref_label(doc, doc.actors[placed.script_actor], names);
            mark.tip = "Placed by the script " + mark.script + " on " + mark.script_object
                       + " when its menu opens.\nShown where the file leaves it, not where the game puts it.";
            m.by_actor.emplace(static_cast<u32>(mark.button), m.list.size());
            m.list.push_back(std::move(mark));
        }
    }
    for (Mark& mark : m.list) mark.hidden = visibility.hidden_tree.contains(static_cast<u32>(mark.button));
}

const Mark* mark_of(ActorId actor) {
    const Marks& m = marks();
    const auto   at = m.by_actor.find(static_cast<u32>(actor));
    return at == m.by_actor.end() ? nullptr : &m.list[at->second];
}

// The overlay and the inspector section see no renderer, so the marks are brought up to date here: the viewport
// asks every tool once a frame whether it is active. This one never is, so it takes no click.
bool refresh_from_viewport(const Shell& s) {
    if (s.renderer && s.controller.session().is_open()) refresh_marks(s.controller, s.renderer->live_scene().scene());
    return false;
}
void no_viewport_input(Shell&, ImVec2, ImVec2, bool, bool) {}

bool in_imgui_frame() {
    const ImGuiContext* context = ImGui::GetCurrentContext();
    return context != nullptr && context->WithinFrameScope;
}

bool any_marks() { return !marks().list.empty(); }

void draw_marks(ui::inspect::OverlayHandleContext& ctx) {
    const Marks& m = marks();
    if (m.document != ctx.document_generation()) return;
    const model::Document& doc = ctx.document();
    for (const Mark& mark : m.list) {
        if (mark.hidden || mark.actor_index >= doc.actors.size() || doc.actors[mark.actor_index].id != mark.button) continue;
        Vec3 at = doc.actors[mark.actor_index].transform.pos;
        ui::inspect::HandleStyle style;
        style.colour_rgba = kMarkColour, style.label = mark.tip, style.locked = true, style.owner = mark.button;
        const ui::inspect::HandleState state = ctx.point(0x5C81B700u ^ static_cast<u32>(mark.button), at, style);
        if (state == ui::inspect::HandleState::Hover && in_imgui_frame()) kit::SetTooltip(kit::format("%s", mark.tip.c_str()));
    }
}

bool is_script_placed(const model::Actor& actor) { return mark_of(actor.id) != nullptr; }

void draw_section(ui::inspect::ActorContext& ctx) {
    const Mark* mark = mark_of(ctx.actor().id);
    if (mark == nullptr) return;
    kit::TextWrapped(kit::format("The script %s on %s shows and places this button when its menu opens. The editor shows it where the "
                       "file leaves it, not where the game puts it. The game at rest, the bake and the export leave it out.",
                       mark->script.c_str(), mark->script_object.c_str()));
    if (kit::Button("Select the script's object", kit::Kind::Secondary, kit::Size::Sm))
        ctx.navigate({ui::inspect::NavTarget::Kind::Actor, static_cast<u64>(mark->script_actor)});
}

bool any_shown() {
    return std::ranges::any_of(marks().list, [](const Mark& mark) { return !mark.hidden; });
}

// Shown -> all folded; all folded -> all shown. The user's Hide: view state, one undo step, never in the export.
bool fold_or_show(ui::EditorController& controller, const render::SceneData& scene) {
    refresh_marks(controller, scene);
    std::vector<ActorId> buttons;
    for (const Mark& mark : marks().list) buttons.push_back(mark.button);
    if (buttons.empty()) return false;
    ui::set_actors_hidden(controller, buttons, any_shown());
    refresh_marks(controller, scene);
    return true;
}
bool toggle_script_placed(Shell& s) {
    return s.renderer && s.controller.session().is_open() && fold_or_show(s.controller, s.renderer->live_scene().scene());
}
std::string script_placed_unavailable(const Shell& s) {
    if (!s.controller.session().is_open()) return "Open a level first.";
    return any_marks() ? "" : "This level has no button that a script places.";
}
bool script_placed_checked(const Shell&) { return any_shown(); }

const ViewportToolRegistration kMarksRefresh{{"script_placed.marks", refresh_from_viewport, no_viewport_input}};
const ui::inspect::HandleOverlayRegistration kMarksOverlay{{"Script-placed buttons", any_marks, draw_marks}};
const ui::inspect::ActorSectionRegistration  kPlacedSection{{.title = "Placed by a script", .applies = is_script_placed, .draw = draw_section}};
const ExtCommandRegistration kFoldScriptPlaced{{"view.script_placed_buttons", "View", "Script-placed buttons", "", "kind:script_placed_button",
                                                toggle_script_placed, script_placed_unavailable, script_placed_checked}};

}  // namespace
}  // namespace echo::shell
