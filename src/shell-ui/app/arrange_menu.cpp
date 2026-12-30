#include "arrange_menu.hpp"

#include <algorithm>
#include <imgui.h>
#include <optional>
#include <unordered_set>
#include <vector>
#include <echo/document-model/scene_lights.hpp>
#include <echo/mcp/main_queue.hpp>
#include <echo/persistence/quest_overrides.hpp>

#include "agent/arrange_batch.hpp"
#include "agent/row_source.hpp"
#include "agent/spatial_math.hpp"
#include "agent/tools.hpp"
#include "panels.hpp"
#include "shell.hpp"
#include "ui_mode.hpp"
#include <ui/shell_layout.hpp>
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

enum class ArrangePopup : u8 { None, Mirror, Array, Scatter };

struct ArrangeState {
    ArrangePopup         open{ArrangePopup::None};
    agent::MirrorChoice  mirror;
    agent::ArrayChoice   array;
    agent::ScatterChoice scatter;
    std::string          refusal;   // the last refusal, shown in the popup that caused it
};
ArrangeState g_arrange;

// A selected part whose parent is selected too moves and copies with it, so only the top-level objects are targets;
// the most recently selected comes last.
std::vector<const model::Actor*> selected_roots(Shell& s) {
    const model::Document&   doc    = s.controller.document();
    const ui::Selection&     picked = s.controller.selection();
    std::unordered_set<u32>  chosen;
    for (ActorId id : picked.actors()) chosen.insert(static_cast<u32>(id));
    std::vector<const model::Actor*> roots;
    for (ActorId id : picked.actors()) {
        const model::Actor* actor = model::find_actor(doc, id);
        if (actor == nullptr) continue;
        bool under = false;
        for (std::optional<ActorId> p = actor->parent; p && !under;) {
            under                 = chosen.contains(static_cast<u32>(*p));
            const model::Actor* up = model::find_actor(doc, *p);
            p                     = up ? up->parent : std::nullopt;
        }
        if (!under) roots.push_back(actor);
    }
    if (const std::optional<ActorId> last = picked.primary()) {
        const auto at = std::ranges::find_if(roots, [&](const model::Actor* a) { return a->id == *last; });
        if (at != roots.end()) std::rotate(at, at + 1, roots.end());
    }
    return roots;
}

agent::ArrangeTargets arrange_targets(Shell& s, const std::vector<const model::Actor*>& roots) {
    agent::ArrangeTargets out;
    if (roots.empty()) return out;
    agent::scope_handles_to_map(s.controller);
    const std::shared_ptr<const agent::SceneSnapshot> snap =
        agent::build_snapshot(s.controller, agent::DocVer{}, s.renderer ? &s.renderer->live_scene() : nullptr);
    for (const model::Actor* actor : roots) {
        agent::ArrangeItem item{agent::handle_of(*actor), Aabb{actor->transform.pos, actor->transform.pos}};
        if (snap) {
            if (const std::optional<u32> row = snap->find_handle(item.handle)) item.bounds = snap->row(*row).bounds;
        }
        out.push_back(std::move(item));
    }
    return out;
}

std::string refusal_of(const mcp::Json& reply) {
    if (reply["error"]["message"].is_string()) return reply["error"]["message"].as_string();
    if (reply["message"].is_string()) return reply["message"].as_string();
    for (const mcp::Json& op : reply["ops"].items()) {
        if (op["error"]["message"].is_string()) return op["error"]["message"].as_string();
    }
    return "the edit was refused";
}

std::string refusal_code(const mcp::Json& reply);

// The reason in the user's words; the Log keeps the full line.
std::string plain_refusal(const mcp::Json& reply) {
    constexpr std::pair<std::string_view, const char*> kPlain[] = {
        {"E_TEAM_FULL", "The other team already has all the spawns it can have, so one can't be mirrored."},
        {"E_NO_TEAM_AXIS", "This map has no two sides to mirror between yet. Add a spawn for each team first."},
        {"E_PLACEMENT_UNSATISFIED", "There is no room or no floor for one of them. Try another distance or direction."},
        {"E_NOTHING_CREATED", "One of the objects can't be copied."},
        {"E_TARGET_GONE", "One of the objects isn't in the map any more."},
    };
    const std::string code = refusal_code(reply);
    const auto        known = std::ranges::find(kPlain, std::string_view(code), &std::pair<std::string_view, const char*>::first);
    return known != std::end(kPlain) ? known->second : "That didn't work. The Log says why.";
}

std::string refusal_code(const mcp::Json& reply) {
    if (reply["error"]["code"].is_string()) return reply["error"]["code"].as_string();
    if (reply["code"].is_string()) return reply["code"].as_string();
    for (const mcp::Json& op : reply["ops"].items()) {
        if (op["error"]["code"].is_string()) return op["error"]["code"].as_string();
    }
    return {};
}

// The batch's reply, or nullopt when it never ran.
std::optional<mcp::Json> run_batch(Shell& s, std::string batch_json, bool dry_run = false) {
    if (batch_json.empty()) return std::nullopt;
    if (dry_run) {
        mcp::Json batch = mcp::Json::parse(batch_json).value_or(mcp::Json::object());
        batch.set("dry_run", mcp::Json(true));
        batch_json = batch.dump();
    }
    if (s.controller.edit_locked()) {
        g_arrange.refusal = "The assistant is applying an edit; try again when it finishes.";
        log(s, LogLevel::Warning, g_arrange.refusal);
        return std::nullopt;
    }
    mcp::MainQueue queue;
    // The meshes the viewport draws give each object its size, and Mirror its symmetry.
    agent::Bridge  bridge(s.controller, queue, s.renderer ? &s.renderer->live_scene() : nullptr);
    bridge.set_user_edit(true);
    const ui::Selection&  picked = s.controller.selection();
    std::vector<ActorId>  actors(picked.actors().begin(), picked.actors().end());
    std::vector<LightId>  lights(picked.lights().begin(), picked.lights().end());
    const mcp::ToolResult result = agent::run_edit(bridge, batch_json);
    // An op that copies picks its copies as it goes; the user's own selection stays.
    std::erase_if(actors, [&s](ActorId id) { return model::find_actor(s.controller.document(), id) == nullptr; });
    if (!std::ranges::equal(actors, picked.actors()) || !std::ranges::equal(lights, picked.lights())) s.controller.select_box(actors, lights, ui::SelectMode::Replace);
    mcp::Json             reply  = mcp::Json::parse(result.json).value_or(mcp::Json::object());
    if (result.is_error) reply.set("ok", mcp::Json(false));
    return reply;
}

bool report(Shell& s, const std::optional<mcp::Json>& reply) {
    if (!reply) return false;
    if ((*reply)["ok"].as_bool(false)) {
        g_arrange.refusal.clear();
        for (std::string& notice : agent::arrange_notices(*reply)) log(s, LogLevel::Warning, std::move(notice));
        return true;
    }
    g_arrange.refusal = refusal_of(*reply);
    log(s, LogLevel::Warning, g_arrange.refusal);
    return false;
}

// A level without team sides has no centre to mirror about; the world origin stands in, and the log says so.
bool run_mirror(Shell& s, const agent::ArrangeTargets& targets) {
    std::optional<mcp::Json> reply = run_batch(s, agent::mirror_batch(targets, g_arrange.mirror));
    if (reply && !(*reply)["ok"].as_bool(false) && refusal_code(*reply) == "E_NO_TEAM_AXIS" && g_arrange.mirror.pivot == agent::MirrorPivot::LevelCentre) {
        agent::MirrorChoice origin = g_arrange.mirror;
        origin.pivot               = agent::MirrorPivot::WorldOrigin;
        reply                      = run_batch(s, agent::mirror_batch(targets, origin));
        if (reply && (*reply)["ok"].as_bool(false)) log(s, LogLevel::Info, "This level has no team sides yet, so Mirror used the world origin as its centre.");
    }
    return report(s, reply);
}

void run_targets(Shell& s, std::string (*build)(const agent::ArrangeTargets&)) {
    const bool onto_last = build == agent::on_top_batch || build == agent::beside_batch;
    report(s, run_batch(s, build(movable_targets(s, onto_last ? 2 : 1, onto_last))));
}

void set_quest(Shell& s, agent::QuestChange change) {
    const std::vector<const model::Actor*> roots = selected_roots(s);
    std::vector<std::string>               current;
    for (const model::Actor* a : roots) current.push_back(persist::quest_actor_text(s.controller.document().quest_overrides, a->nodeid));
    report(s, run_batch(s, agent::quest_batch(arrange_targets(s, roots), current, change)));
}

void line_up(Shell& s, int axis, int side) { report(s, run_batch(s, agent::line_up_batch(movable_targets(s, 2), axis, side))); }

void spread(Shell& s, int axis) { report(s, run_batch(s, agent::spread_batch(movable_targets(s, 3), axis))); }

bool all_hidden_on_quest(Shell& s, const std::vector<const model::Actor*>& roots) {
    if (roots.empty()) return false;
    return std::ranges::all_of(roots, [&](const model::Actor* a) {
        return persist::quest_actor_text(s.controller.document().quest_overrides, a->nodeid) == "hide";
    });
}

void open_popup(ArrangePopup which) {
    g_arrange.open = which;
    g_arrange.refusal.clear();
}

void draw_refusal() {
    if (g_arrange.refusal.empty()) return;
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 24.f);
    kit::TextColored(to_vec4(tok::warn), kit::format("%s", g_arrange.refusal.c_str()));
    ImGui::PopTextWrapPos();
}

enum class Clicked : u8 { Nothing, Apply, Cancel };

// The popup's last row: its labelled apply button, then Cancel.
Clicked apply_or_cancel(bool apply) {
    ImGui::SameLine();
    if (kit::Button("Cancel")) return Clicked::Cancel;
    item_tooltip("arrange.cancel");
    return apply ? Clicked::Apply : Clicked::Nothing;
}

void draw_mirror_popup(Shell& s) {
    agent::MirrorChoice& m = g_arrange.mirror;
    kit::TextUnformatted("Copy the selection to the other side");
    int kind = static_cast<int>(m.kind);
    kit::RadioButton("Rotate to the other side", &kind, static_cast<int>(agent::MirrorKind::OtherSide));
    item_tooltip("arrange.mirror.other_side");
    kit::RadioButton("Mirror image to the other side", &kind, static_cast<int>(agent::MirrorKind::MirrorImage));
    item_tooltip("arrange.mirror.image");
    kit::RadioButton("Mirror across X", &kind, static_cast<int>(agent::MirrorKind::AcrossX));
    item_tooltip("arrange.mirror.across_x");
    kit::RadioButton("Mirror across Z", &kind, static_cast<int>(agent::MirrorKind::AcrossZ));
    item_tooltip("arrange.mirror.across_z");
    kit::RadioButton("Turned copies round the centre", &kind, static_cast<int>(agent::MirrorKind::TurnedCopies));
    item_tooltip("arrange.mirror.turned");
    m.kind = static_cast<agent::MirrorKind>(kind);
    if (kit::TreeNode(kit::label("Advanced##mirror"))) {
        kit::TextUnformatted("Centre");
        int pivot = static_cast<int>(m.pivot);
        kit::RadioButton("Level centre", &pivot, static_cast<int>(agent::MirrorPivot::LevelCentre));
        item_tooltip("arrange.pivot.level");
        kit::RadioButton("Selection centre", &pivot, static_cast<int>(agent::MirrorPivot::SelectionCentre));
        item_tooltip("arrange.pivot.selection");
        kit::RadioButton("World origin", &pivot, static_cast<int>(agent::MirrorPivot::WorldOrigin));
        item_tooltip("arrange.pivot.origin");
        m.pivot = static_cast<agent::MirrorPivot>(pivot);
        if (m.kind == agent::MirrorKind::TurnedCopies) {
            int copies = static_cast<int>(m.copies);
            kit::SliderInt(kit::label("Pieces round the turn"), &copies, 2, 12);
            item_tooltip("arrange.mirror.copies");
            m.copies = static_cast<u32>(copies);
        } else {
            kit::Checkbox(kit::label("Swap teams on spawns and goals"), &m.swap_team);
            item_tooltip("arrange.mirror.swap_team");
        }
        ImGui::TreePop();
    }
    draw_refusal();
    const bool apply = kit::Button("Mirror");
    item_tooltip("arrange.mirror.apply");
    const Clicked clicked = apply_or_cancel(apply);
    if (clicked == Clicked::Cancel || (clicked == Clicked::Apply && run_mirror(s, arrange_targets(s)))) ImGui::CloseCurrentPopup();
}

void draw_array_popup(Shell& s) {
    agent::ArrayChoice& a = g_arrange.array;
    int count = static_cast<int>(a.count);
    kit::SliderInt(kit::label("Copies in the row"), &count, 2, 20);
    item_tooltip("arrange.array.count");
    a.count = static_cast<u32>(std::max(count, 2));
    kit::DragFloat3(kit::label("Step (m)"), &a.step.x, 0.05f, -100.f, 100.f, "%.2f");
    item_tooltip("arrange.array.step");
    if (kit::TreeNode(kit::label("Advanced##array"))) {
        kit::DragFloat(kit::label("Turn per copy (deg)"), &a.turn, 1.f, -180.f, 180.f, "%.0f");
        item_tooltip("arrange.array.turn");
        kit::Checkbox(kit::label("Drop each copy onto the floor"), &a.drop_to_floor);
        item_tooltip("arrange.array.drop");
        ImGui::TreePop();
    }
    draw_refusal();
    const bool apply = kit::Button("Make copies");
    item_tooltip("arrange.array.apply");
    const Clicked clicked = apply_or_cancel(apply);
    if (clicked == Clicked::Cancel || (clicked == Clicked::Apply && report(s, run_batch(s, agent::array_batch(arrange_targets(s), a))))) ImGui::CloseCurrentPopup();
}

void draw_scatter_popup(Shell& s) {
    agent::ScatterChoice& c = g_arrange.scatter;
    int count = static_cast<int>(c.count);
    kit::SliderInt(kit::label("How many"), &count, 1, 50);
    item_tooltip("arrange.scatter.count");
    c.count = static_cast<u32>(std::max(count, 1));
    kit::SliderFloat(kit::label("Area radius (m)"), &c.radius, 1.f, 40.f, "%.1f");
    item_tooltip("arrange.scatter.radius");
    kit::Checkbox(kit::label("Random turn"), &c.random_turn);
    item_tooltip("arrange.scatter.turn");
    if (kit::TreeNode(kit::label("Advanced##scatter"))) {
        kit::SliderFloat(kit::label("Spacing (m)"), &c.spacing, 0.f, 10.f, "%.1f");
        item_tooltip("arrange.scatter.spacing");
        kit::Checkbox(kit::label("Random size"), &c.random_size);
        item_tooltip("arrange.scatter.size");
        if (c.random_size) {
            kit::DragFloatRange2(kit::label("Size range"), &c.size_lo, &c.size_hi, 0.01f, 0.1f, 5.f, "%.2f");
            item_tooltip("arrange.scatter.size_range");
        }
        int seed = static_cast<int>(c.seed);
        kit::InputInt(kit::label("Seed"), &seed);
        item_tooltip("arrange.scatter.seed");
        c.seed = static_cast<u32>(std::max(seed, 0));
        ImGui::TreePop();
    }
    draw_refusal();
    const bool apply = kit::Button("Scatter copies");
    item_tooltip("arrange.scatter.apply");
    const Clicked clicked = apply_or_cancel(apply);
    if (clicked == Clicked::Cancel || (clicked == Clicked::Apply && report(s, run_batch(s, agent::scatter_batch(arrange_targets(s), c))))) ImGui::CloseCurrentPopup();
}

constexpr const char* kPopupIds[] = {"", "Mirror##arrange", "Array##arrange", "Scatter##arrange"};

}  // namespace

agent::ArrangeTargets arrange_targets(Shell& s) { return arrange_targets(s, selected_roots(s)); }

agent::ArrangeTargets movable_targets(Shell& s, std::size_t least, bool keep_last) {
    agent::ArrangeTargets targets = arrange_targets(s);
    std::unordered_set<std::string> locked;
    for (const u32 id : s.controller.visibility().locked) {
        if (const model::Actor* actor = model::find_actor(s.controller.document(), static_cast<ActorId>(id))) locked.insert(agent::handle_of(*actor));
    }
    const std::string last = keep_last && !targets.empty() ? targets.back().handle : std::string();
    const std::size_t left_out = std::erase_if(targets, [&](const agent::ArrangeItem& item) { return item.handle != last && locked.contains(item.handle); });
    if (left_out == 0) return targets;
    const bool enough = targets.size() >= least;
    if (!enough) targets.clear();
    const char* said = enough ? "Locked objects stayed where they are." : "These objects are locked. Unlock them to move them.";
    if (new_layout()) message(s, said);
    else log(s, LogLevel::Info, said);
    return targets;
}

bool run_arrange_batch(Shell& s, const std::string& batch_json) {
    const std::optional<mcp::Json> reply = run_batch(s, batch_json);
    const bool                     done = report(s, reply);
    if (done || !reply || !new_layout()) return done;
    const std::string said = plain_refusal(*reply);
    if (said.ends_with("The Log says why.")) message(s, said, "Show the log", [](Shell& sh) { open_tool(sh, "log"); });
    else message(s, said);
    return done;
}

std::vector<agent::CopySource> copy_sources(Shell& s) {
    const std::vector<const model::Actor*> roots = selected_roots(s);
    const agent::ArrangeTargets            targets = arrange_targets(s, roots);
    std::vector<agent::CopySource>         out;
    for (std::size_t i = 0; i < roots.size(); ++i)
        out.push_back({.handle = targets[i].handle, .pos = roots[i]->transform.pos, .heading = agent::yaw_deg_of(roots[i]->transform.rot), .bounds = targets[i].bounds});
    const model::Document& doc = s.controller.document();
    // A light on a picked object, or on a part of one, comes along with it.
    const auto moves_with = [&](std::optional<ActorId> owner) {
        while (owner && !s.controller.selection().contains(*owner)) {
            const model::Actor* actor = model::find_actor(doc, *owner);
            owner = actor != nullptr ? actor->parent : std::nullopt;
        }
        return owner.has_value();
    };
    for (LightId id : s.controller.selection().lights()) {
        const auto light = std::ranges::find(doc.lights, id, &model::SceneLight::id);
        if (light == doc.lights.end() || (light->attached_to && moves_with(*light->attached_to))) continue;
        const Result<Trs> pose = model::light_world_pose(doc, *light);
        if (!pose.has_value()) continue;
        constexpr f32 kHalf = 0.15f;   // about the size of its marker
        const Vec3    at = pose.value().pos;
        out.push_back({.handle  = agent::light_handle(id),
                       .pos     = at,
                       .heading = agent::yaw_deg_of(pose.value().rot),
                       .bounds  = {{at.x - kHalf, at.y - kHalf, at.z - kHalf}, {at.x + kHalf, at.y + kHalf, at.z + kHalf}},
                       .light   = true});
    }
    return out;
}

std::optional<mcp::Json> arrange_reply(Shell& s, const std::string& batch_json, bool dry_run, std::string& refusal) {
    refusal.clear();
    std::optional<mcp::Json> reply = run_batch(s, batch_json, dry_run);
    if (!reply) {
        refusal = "The assistant is changing the map. Try again when it has finished.";
        return std::nullopt;
    }
    if ((*reply)["ok"].as_bool(false)) return reply;
    refusal = plain_refusal(*reply);
    log(s, LogLevel::Info, refusal_of(*reply));
    return std::nullopt;
}

MirrorPlane team_mirror_plane(Shell& s) {
    const auto scene = agent::build_snapshot(s.controller, agent::DocVer{}, s.renderer ? &s.renderer->live_scene() : nullptr);
    if (!scene || !scene->regions().team_axis) return {};
    return {scene->regions().team_axis->center, scene->regions().team_axis->normal};
}

void draw_arrange_menu_items(Shell& s) {
    const std::vector<const model::Actor*> roots = selected_roots(s);
    const std::size_t                      n     = roots.size();
    if (kit::MenuItem(kit::label("Mirror..."), nullptr, false, kit::EnabledIf{n > 0, "why.menu.select_first"})) open_popup(ArrangePopup::Mirror);
    item_tooltip("arrange.mirror");
    if (kit::MenuItem(kit::label("Array..."), nullptr, false, kit::EnabledIf{n > 0, "why.menu.select_first"})) {
        g_arrange.array.step = agent::default_array_step(arrange_targets(s));
        open_popup(ArrangePopup::Array);
    }
    item_tooltip("arrange.array");
    if (kit::MenuItem(kit::label("Scatter..."), nullptr, false, kit::EnabledIf{n > 0, "why.menu.select_first"})) open_popup(ArrangePopup::Scatter);
    item_tooltip("arrange.scatter");
    ImGui::Separator();
    if (kit::BeginMenu(kit::label("Line up"), kit::EnabledIf{n >= 2, "why.menu.select_at_least_two"})) {
        if (kit::MenuItem(kit::label("Left edges (X)"))) line_up(s, 0, -1);
        item_tooltip("arrange.line_up");
        if (kit::MenuItem(kit::label("Centres (X)"))) line_up(s, 0, 0);
        item_tooltip("arrange.line_up");
        if (kit::MenuItem(kit::label("Right edges (X)"))) line_up(s, 0, 1);
        item_tooltip("arrange.line_up");
        ImGui::Separator();
        if (kit::MenuItem(kit::label("Bottoms (Y)"))) line_up(s, 1, -1);
        item_tooltip("arrange.line_up");
        if (kit::MenuItem(kit::label("Middles (Y)"))) line_up(s, 1, 0);
        item_tooltip("arrange.line_up");
        if (kit::MenuItem(kit::label("Tops (Y)"))) line_up(s, 1, 1);
        item_tooltip("arrange.line_up");
        ImGui::Separator();
        if (kit::MenuItem(kit::label("Back edges (Z)"))) line_up(s, 2, -1);
        item_tooltip("arrange.line_up");
        if (kit::MenuItem(kit::label("Centres (Z)"))) line_up(s, 2, 0);
        item_tooltip("arrange.line_up");
        if (kit::MenuItem(kit::label("Front edges (Z)"))) line_up(s, 2, 1);
        item_tooltip("arrange.line_up");
        ImGui::EndMenu();
    }
    if (kit::BeginMenu(kit::label("Spread out evenly"), kit::EnabledIf{n >= 3, "why.menu.select_three"})) {
        if (kit::MenuItem(kit::label("Along X"))) spread(s, 0);
        item_tooltip("arrange.spread");
        if (kit::MenuItem(kit::label("Along Y"))) spread(s, 1);
        item_tooltip("arrange.spread");
        if (kit::MenuItem(kit::label("Along Z"))) spread(s, 2);
        item_tooltip("arrange.spread");
        ImGui::EndMenu();
    }
    if (kit::MenuItem(kit::label("Snap to grid"), nullptr, false, kit::EnabledIf{n > 0, "why.menu.select_first"})) report(s, run_batch(s, agent::grid_batch(arrange_targets(s), s.snap_move)));
    item_tooltip("arrange.grid");
    ImGui::Separator();
    if (kit::MenuItem(kit::label("Drop to floor"), nullptr, false, kit::EnabledIf{n > 0, "why.menu.select_first"})) run_targets(s, agent::drop_batch);
    item_tooltip("arrange.drop");
    if (kit::MenuItem(kit::label("Place on top of the last selected"), nullptr, false, kit::EnabledIf{n >= 2, "why.menu.select_two"})) run_targets(s, agent::on_top_batch);
    item_tooltip("arrange.on_top");
    if (kit::MenuItem(kit::label("Place beside the last selected"), nullptr, false, kit::EnabledIf{n >= 2, "why.menu.select_two"})) run_targets(s, agent::beside_batch);
    item_tooltip("arrange.beside");
    if (kit::MenuItem(kit::label("Replace with the last selected's model"), nullptr, false, kit::EnabledIf{n >= 2, "why.menu.select_two"})) run_targets(s, agent::replace_batch);
    item_tooltip("arrange.replace");
    ImGui::Separator();
    if (kit::BeginMenu(kit::label("Quest"), kit::EnabledIf{n > 0, "why.menu.select_first"})) {
        const bool hidden = all_hidden_on_quest(s, roots);
        if (kit::MenuItem(kit::label("Hide on Quest"), nullptr, hidden)) set_quest(s, hidden ? agent::QuestChange::Show : agent::QuestChange::Hide);
        item_tooltip("arrange.quest.hide");
        if (kit::MenuItem(kit::label("Full detail on Quest"))) set_quest(s, agent::QuestChange::FullDetail);
        item_tooltip("arrange.quest.full");
        if (kit::MenuItem(kit::label("Lower detail on Quest"))) set_quest(s, agent::QuestChange::LowerDetail);
        item_tooltip("arrange.quest.lower");
        if (kit::MenuItem(kit::label("Lowest detail on Quest"))) set_quest(s, agent::QuestChange::LowestDetail);
        item_tooltip("arrange.quest.lowest");
        if (kit::MenuItem(kit::label("Automatic on Quest"))) set_quest(s, agent::QuestChange::Automatic);
        item_tooltip("arrange.quest.auto");
        ImGui::EndMenu();
    }
}

void draw_arrange_submenu(Shell& s) {
    if (!kit::BeginMenu(kit::label("Arrange"), kit::EnabledIf{!s.controller.selection().actors().empty(), "why.menu.select_first"})) return;
    draw_arrange_menu_items(s);
    ImGui::EndMenu();
}

void draw_arrange_popups(Shell& s) {
    if (g_arrange.open != ArrangePopup::None) {
        ImGui::OpenPopup(kPopupIds[static_cast<int>(g_arrange.open)]);
        g_arrange.open = ArrangePopup::None;
    }
    if (ImGui::BeginPopup(kPopupIds[static_cast<int>(ArrangePopup::Mirror)])) {
        draw_mirror_popup(s);
        ImGui::EndPopup();
    }
    if (ImGui::BeginPopup(kPopupIds[static_cast<int>(ArrangePopup::Array)])) {
        draw_array_popup(s);
        ImGui::EndPopup();
    }
    if (ImGui::BeginPopup(kPopupIds[static_cast<int>(ArrangePopup::Scatter)])) {
        draw_scatter_popup(s);
        ImGui::EndPopup();
    }
}

}  // namespace echo::shell
