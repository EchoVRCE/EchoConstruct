// The agent UI: the install approval card (the only place that approves a request) and the Activity list.

#include <imgui.h>

#include <echo/foundation/primitives.hpp>
#include <echo/persistence/project.hpp>

#include "agent_panel.hpp"
#include "content.hpp"
#include "script_graphs.hpp"
#include "../ui_kit.hpp"
#include "../kit_imgui.hpp"
#include "../shell.hpp"
#include "../ui_mode.hpp"
#include <ui/assistant_ask.hpp>
#include <ui/shell_layout.hpp>

namespace echo::agent {
namespace {

const char* install_words(InstallKind kind) {
    switch (kind) {
    case InstallKind::Play: return "play the map in Echo VR";
    case InstallKind::PlayStageOnly: return "stage the map for Play (no launch)";
    case InstallKind::ExportIntoGame: return "export the map into the game folder";
    case InstallKind::OpenProject: return "open";
    case InstallKind::NewProject: return "make a new map named";
    case InstallKind::SaveTemplate: return "save the open map as a template named";
    }
    return "install the map";
}

void draw_project_request(const InstallRequest& request) {
    const std::string& who = request.client.empty() ? std::string("The assistant") : "The assistant (" + request.client + ")";
    const bool autosave = request.kind == InstallKind::OpenProject && request.from == "autosave";
    ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("%s wants to %s %s%s.", who.c_str(), autosave ? "open the autosave of" : install_words(request.kind), request.map.c_str(),
                       request.kind == InstallKind::SaveTemplate ? (" (the map " + request.destination + ")").c_str() : ""));
    if (autosave) {
        ::echo::shell::kit::TextDisabled(::echo::shell::kit::format("Map file: %s", request.destination.c_str()));
        ::echo::shell::kit::TextDisabled(::echo::shell::kit::format("Autosave: %s", path_utf8(persist::autosave_path_for(path_from_utf8(request.destination))).c_str()));
    } else if (request.kind == InstallKind::OpenProject) {
        ::echo::shell::kit::TextDisabled(::echo::shell::kit::format("File: %s", request.destination.c_str()));
    } else if (!request.from.empty()) {
        ::echo::shell::kit::TextDisabled(::echo::shell::kit::format("Starts from: %s", request.from.c_str()));
    }
    if (!request.notice.empty()) ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("%s", request.notice.c_str()));
    if (request.kind == InstallKind::SaveTemplate) ::echo::shell::kit::TextDisabled("The open map, its file and its unsaved changes stay as they are.");
    else ::echo::shell::kit::TextDisabled("Approve asks about unsaved changes first, as Open and New map do.");
}

std::string question_title(const InstallRequest& r) {
    const std::string who = r.client.empty() ? "the assistant" : r.client;
    const std::string map = r.map.empty() ? "this map" : r.map;
    switch (r.kind) {
    case InstallKind::Play: return "Let " + who + " play " + map + " in Echo VR?";
    case InstallKind::PlayStageOnly: return "Let " + who + " put " + map + " in the game, without starting it?";
    case InstallKind::ExportIntoGame: return "Let " + who + " export " + map + " into the game folder?";
    case InstallKind::OpenProject: return "Let " + who + " open " + (r.from == "autosave" ? "the autosave of " : "") + map + "?";
    case InstallKind::NewProject: return "Let " + who + " make a new map named " + map + "?";
    case InstallKind::SaveTemplate: return "Let " + who + " save this map as a template named " + map + "?";
    }
    return "Let " + who + " change the game folder?";
}

std::string project_text(const InstallRequest& r) {
    std::string text;
    if (r.kind == InstallKind::SaveTemplate) text = "The open map is " + r.destination + ". It, its file and its unsaved changes stay as they are.";
    else if (r.kind == InstallKind::OpenProject) text = "Map file: " + r.destination;
    else if (!r.from.empty()) text = "Starts from: " + r.from.substr(r.from.find(':') + 1);
    if (r.kind == InstallKind::OpenProject && r.from == "autosave")
        text += "\nAutosave: " + path_utf8(persist::autosave_path_for(path_from_utf8(r.destination)));
    if (!r.notice.empty()) text += "\n" + r.notice;
    if (r.kind != InstallKind::SaveTemplate) text += "\nYou are asked about unsaved changes first.";
    return text;
}

std::string install_text(const InstallRequest& r) {
    std::string text;
    if (!r.destination.empty()) text += "It goes to " + r.destination + "\n";
    for (const std::string& written : r.writes) text += "- " + written + "\n";
    text += "The map is used as it is now.";
    if (!r.unchecked.empty()) {
        text += "\nThese script parts have not been seen working in the game yet:";
        for (const std::string& part : r.unchecked) text += "\n- " + part;
    }
    if (!r.notice.empty()) text = r.notice + "\n" + text;
    return text;
}

// Everything a yes to the request stands for; it changes when the open map does.
std::string what_yes_means(const ApprovalQueue& queue, const ApprovalQueue::Ticket& t) {
    const InstallKind kind = t.request.kind;
    std::string       out = std::to_string(t.id) + "\n" + question_title(t.request) + "\n" + (is_project_request(kind) ? project_text(t.request) : install_text(t.request));
    if (kind != InstallKind::OpenProject && kind != InstallKind::NewProject) {
        const DocVer now = queue.version();
        out += "\n" + std::to_string(now.gen) + "." + std::to_string(now.ver);
    }
    return out;
}

std::optional<ApprovalQueue::Ticket> find_awaiting(const ApprovalQueue& queue, u32 id) {
    for (ApprovalQueue::Ticket& t : queue.awaiting())
        if (t.id == id) return std::move(t);
    return std::nullopt;
}

// The script parts were listed when the assistant asked; an edit since may have added one.
void list_parts_again(const ui::EditorController& c, ApprovalQueue& queue) {
    const DocVer now = queue.version();
    for (const ApprovalQueue::Ticket& t : queue.awaiting()) {
        if (is_project_request(t.request.kind) || !t.request.unchecked_known || (t.listed_at.gen == now.gen && t.listed_at.ver == now.ver)) continue;
        const std::vector<UncheckedPart> parts = unchecked_for(c, t.request.map.empty() ? script_map_name(c) : t.request.map);
        queue.set_unchecked(t.id, unchecked_lines(parts), unchecked_warnings(parts).dump());
    }
}

void ask_ticket(shell::Shell& s, ApprovalQueue& queue, u32 id) {
    const std::optional<ApprovalQueue::Ticket> ticket = find_awaiting(queue, id);
    if (!ticket) return;
    const InstallRequest& request = ticket->request;
    // Closing the question answers no: a request left waiting would never be shown again.
    const auto deny = [&queue, id](shell::Shell&) { queue.deny(id); };
    shell::ask(s, {.title = "The assistant asks",
                   .text = question_title(request) + "\n" + (is_project_request(request.kind) ? project_text(request) : install_text(request)),
                   .yes = "Allow", .no = "Don't allow", .on_no = deny, .on_cancel = deny,
                   .on_consent = [&queue, id](shell::Shell&, const shell::Consent& click) { queue.approve(id, UiClick(click)); },
                   .about = [&queue, id, alive = queue.alive()](shell::Shell&) {
                       if (alive.expired()) return std::string();
                       const std::optional<ApprovalQueue::Ticket> now = find_awaiting(queue, id);
                       return now ? what_yes_means(queue, *now) : std::string();
                   },
                   .on_changed = [&queue, id, alive = queue.alive()](shell::Shell& sh) {
                       if (!alive.expired()) ask_ticket(sh, queue, id);
                   }});
}

}  // namespace

void ask_agent_approvals(shell::Shell& s, ApprovalQueue& queue) {
    if (queue.idle()) return;
    list_parts_again(s.controller, queue);
    for (const ApprovalQueue::Ticket& ticket : queue.awaiting()) {
        if (ticket.shown || (!is_project_request(ticket.request.kind) && !ticket.request.unchecked_known)) continue;
        queue.mark_shown(ticket.id);
        return ask_ticket(s, queue, ticket.id);
    }
}

void ask_assistant_question(shell::Shell& s) {
    std::shared_ptr<const ui::AssistantAsk>& unshown = ui::assistant_asks().unshown;
    if (!unshown) return;
    const std::shared_ptr<const ui::AssistantAsk> question = std::exchange(unshown, nullptr);
    if (!shell::new_layout()) return ui::settle_assistant_ask("failed", "This question needs the new layout (View menu).");
    const auto deny = [](shell::Shell&) { ui::settle_assistant_ask("denied"); };
    shell::ask(s, {.title = "The assistant asks", .text = question->text, .yes = "Allow", .no = "Don't allow", .danger = question->danger, .on_no = deny, .on_cancel = deny,
                   .on_consent = [question](shell::Shell& sh, const shell::Consent&) {
                       const Status ran = question->run(sh);
                       if (ran.ok()) return ui::settle_assistant_ask("done");
                       const std::string why = ran.diagnostics().empty() ? std::string() : ran.diagnostics().front().message;
                       shell::message(sh, why);
                       ui::settle_assistant_ask("failed", why);
                   },
                   .about = [question](shell::Shell& sh) { return question->about ? question->about(sh) : question->text; },
                   .on_changed = [](shell::Shell&) { ui::settle_assistant_ask("failed", "The map changed before the user answered; ask again."); }});
}

void draw_agent_approvals(shell::Shell& s, ApprovalQueue& queue) {
    if (queue.idle()) return;
    list_parts_again(s.controller, queue);
    const std::vector<ApprovalQueue::Ticket> waiting = queue.awaiting();
    if (waiting.empty()) return;
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (::echo::shell::kit::Begin(::echo::shell::kit::label("Agent request##agent_approval"), nullptr,
                     ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings)) {
        for (const ApprovalQueue::Ticket& t : waiting) {
            ImGui::PushID(static_cast<int>(t.id));
            const std::string  shown = what_yes_means(queue, t);
            const std::string& who = t.request.client.empty() ? t.request.session : t.request.client;
            if (is_project_request(t.request.kind)) {
                draw_project_request(t.request);
                if (const auto click = shell::ConsentButton("Approve", shell::kit::Kind::Secondary, shown)) queue.approve(t.id, UiClick(*click));
                ImGui::SameLine();
                if (shell::kit::Button("Deny")) queue.deny(t.id);
                ImGui::Separator();
                ImGui::PopID();
                continue;
            }
            ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("An agent (%s) asks to %s%s%s.", who.c_str(), install_words(t.request.kind),
                               t.request.map.empty() ? "" : ": ", t.request.map.c_str()));
            if (!t.request.destination.empty()) ::echo::shell::kit::TextDisabled(::echo::shell::kit::format("Destination: %s", t.request.destination.c_str()));
            const DocVer now = queue.version();
            if (now.gen == t.request.at_request.gen && now.ver > t.request.at_request.ver) {
                ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("The level changed since the agent asked (%llu edits); Approve plays the current level.",
                                   static_cast<unsigned long long>(now.ver - t.request.at_request.ver)));
            }
            for (const std::string& w : t.request.writes) ::echo::shell::kit::BulletText(::echo::shell::kit::format("%s", w.c_str()));
            if (!t.request.unchecked.empty()) {
                ::echo::shell::kit::TextWrapped("Warning: these script parts have no proof they run as the game's own scripts do. "
                                   "Approve ships them anyway, at your risk:");
                for (const std::string& u : t.request.unchecked) ::echo::shell::kit::BulletText(::echo::shell::kit::format("%s", u.c_str()));
            }
            if (!t.request.unchecked_known) ::echo::shell::kit::TextDisabled("Checking which script parts this would ship...");
            shell::kit::BeginDisabled(!t.request.unchecked_known, "why.agent.ship_parts_unchecked");
            if (const auto click = shell::ConsentButton("Approve", shell::kit::Kind::Secondary, shown); click && t.request.unchecked_known)
                queue.approve(t.id, UiClick(*click));
            shell::kit::EndDisabled();
            ImGui::SameLine();
            if (shell::kit::Button("Deny")) queue.deny(t.id);
            ImGui::Separator();
            ImGui::PopID();
        }
    }
    ImGui::End();
}

void draw_framed_view_chip(ui::EditorController& controller) {
    static std::optional<FramedView> shown;
    if (std::optional<FramedView> framed = take_framed_view()) shown = std::move(framed);
    if (!shown) return;
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(viewport->GetCenter().x, viewport->WorkPos.y + viewport->WorkSize.y - ImGui::GetFrameHeight() * 2.f),
                            ImGuiCond_Always, ImVec2(0.5f, 1.f));
    if (::echo::shell::kit::Begin(::echo::shell::kit::label("##agent_framed"), nullptr,
                     ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav)) {
        ::echo::shell::kit::Text(::echo::shell::kit::format("The assistant framed: %s", shown->what.c_str()));
        bool done = false;
        if (shown->back) {
            ImGui::SameLine();
            if (shell::kit::Button("Back")) done = ui::request_camera_pose(controller, *shown->back).ok();
        }
        ImGui::SameLine();
        if (shell::kit::Button("Dismiss")) done = true;
        if (done) shown.reset();
    }
    ImGui::End();
}

void draw_agent_activity(const Bridge& bridge, float height) {
    const std::deque<ActivityLine> lines = bridge.activity();
    if (lines.empty()) {
        ::echo::shell::kit::TextDisabled("The assistant hasn't changed anything yet.");
        return;
    }
    if (ImGui::BeginChild("##agent_activity", ImVec2(0, height), ImGuiChildFlags_Borders)) {
        ImGui::PushTextWrapPos(0.f);
        for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
            if (it->ok) ::echo::shell::kit::TextUnformatted(::echo::shell::kit::text(it->text.c_str()));
            else ::echo::shell::kit::TextDisabled(::echo::shell::kit::format("%s", it->text.c_str()));
        }
        ImGui::PopTextWrapPos();
    }
    ImGui::EndChild();
}

}  // namespace echo::agent
