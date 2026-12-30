#include "runtime_ui.hpp"

#include <windows.h>
#include <shellapi.h>

#include <string>
#include <utility>

#include <imgui.h>

#include <ui/play_job.hpp>
#include <ui/runtime_manager.hpp>
#include <ui/shell_layout.hpp>

#include "kit_imgui.hpp"
#include "panels.hpp"
#include "play_panel.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "wait_time.hpp"

namespace echo::shell {
namespace {
namespace fs = std::filesystem;
using Step = ui::RuntimeNow::Step;

bool g_question_up = false;
bool g_working = false;   // told when it ends, if Settings isn't open then

fs::path game_bin() {
    const fs::path game = game_folder();
    return game.empty() ? fs::path{} : game / L"bin" / L"win10";
}

void answer(bool yes) {
    g_question_up = false;
    g_working = yes;
    ui::runtime_manager().answer(yes);
}

void ask_user(Shell& s, const ui::RuntimeNow& now) {
    const std::string action = ui::runtime_action_name(now.action);
    std::string       small = action;
    small.front() = static_cast<char>(small.front() - 'A' + 'a');
    const bool put_back = now.action == ui::RuntimeAction::PutBack;
    AskSpec    question{.title = put_back           ? "Put the game folder back as it was?"
                                 : now.by_assistant ? "Let the assistant " + small + " EVR-Runtime?"
                                                    : action + " EVR-Runtime?",
                        .text = ui::runtime_question(now),
                        .yes = action,
                        .on_no = [](Shell&) { answer(false); },
                        .on_cancel = [](Shell&) { answer(false); }};
    if (now.by_assistant) question.on_consent = [](Shell&, const Consent&) { answer(true); };
    else question.on_yes = [](Shell&, const std::string&) { answer(true); };
    g_question_up = true;
    ask(s, std::move(question));
}

void prepare(Shell& s, ui::RuntimeAction action) {
    if (const Status refused = ui::runtime_manager().prepare(action, false); !refused.ok()) message(s, refused.diagnostics().front().message);
}

void draw_action(Shell& s, ui::RuntimeAction action, kit::Kind kind) {
    if (kit::Button(ui::shown_text(std::string(ui::runtime_action_name(action)) + "..."), kind)) prepare(s, action);
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::PushStyleColor(ImGuiCol_Text, tok::text_2);
    kit::TextWrapped(kit::format("%s", ui::runtime_action_text(action)));
    ImGui::PopStyleColor();
}

void draw_running(const ui::RuntimeNow& now) {
    const bool downloading = now.total_bytes > 0 && now.done_bytes < now.total_bytes;
    draw_wait(now.step == Step::Preparing ? ui::UserText("Asking GitHub for the newest version")
              : downloading               ? ui::UserText("Downloading EVR-Runtime")
                                          : ui::UserText("Working in the game folder"),
              {.share = downloading ? static_cast<float>(static_cast<double>(now.done_bytes) / static_cast<double>(now.total_bytes)) : -1.f});
    if ((downloading || now.step == Step::Preparing) && kit::Button("Stop")) ui::runtime_manager().stop();
}

void keep_own_runtime(const std::string& own_build) {
    play_settings().own_runtime = own_build;
    save_play_settings();
    evr::accept_own_build(own_build);
    refresh_install_checks();
    ui::runtime_manager().look(game_bin());
}

void draw_own_build(Shell& s, const evr::Installed& found) {
    if (found.state == evr::State::OwnBuild) {
        if (kit::Button("Use it anyway...")) ask_own_runtime(s, found.own_build, {});
    } else if (kit::Button("Ask me again")) {
        return keep_own_runtime({});
    }
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    if (found.state == evr::State::OwnBuild) kit::TextWrapped("EchoConstruct can't check who made it.");
    else kit::TextWrapped("You chose to use this own build. Play asks again when hid.dll, evr-runtime.dll or EvrMapLoader.dll changes, but not for other files.");
}

// Settings asks the question once GitHub has answered.
void install_from_settings(Shell& s) {
    const ui::RuntimeNow now = ui::runtime_manager().now();
    open_runtime_setting(s);
    if (!now.interrupted) prepare(s, now.installed.state == evr::State::Damaged ? ui::RuntimeAction::Repair : ui::RuntimeAction::Install);
}

}  // namespace

void ask_own_runtime(Shell& s, const std::string& own_build, std::function<void(Shell&)> then) {
    if (question_is_open()) return;
    ask(s, {.title = "Use this EVR-Runtime?",
            .text = ui::kOwnBuildText,
            .yes = "Use it anyway",
            .on_consent = [own_build, then = std::move(then)](Shell& sh, const Consent&) {   // only a person's click, never the assistant
                keep_own_runtime(own_build);
                if (then) then(sh);
            }});
}

void ask_for_runtime(Shell& s, const std::string& why) {
    if (question_is_open()) return;
    ask(s, {.title = "This needs EVR-Runtime",
            .text = why,
            .yes = "Install...",
            .no = "Open its download page",
            .on_yes = [](Shell& sh, const std::string&) { install_from_settings(sh); },
            .on_no = [](Shell&) { ShellExecuteA(nullptr, "open", ui::kRuntimeReleases, nullptr, nullptr, SW_SHOWNORMAL); }});
}

void draw_scripts_need_runtime(Shell& s) {
    const ui::RuntimeNow now = ui::runtime_manager().now();
    const bool           looked = !now.installed.bin.empty() && now.step != Step::Looking;
    const auto           need = looked ? ui::runtime_need(now.installed, now.older_loader, true) : std::nullopt;
    kit::TextWrapped("This map has scripts. Everyone who plays it needs EVR-Runtime with the new map loader.");
    if (need && need->can_install) {
        kit::TextWrapped("The Echo VR on this PC doesn't have it yet. You can export the map anyway.");
        if (kit::Button("Install...", kit::Kind::Secondary, kit::Size::Sm)) install_from_settings(s);
        ImGui::SameLine();
    }
    kit::TextLinkOpenURL(kit::label("EVR-Runtime's download page"), kit::text(ui::kRuntimeReleases));
}

void tick_runtime(Shell& s) {
    static double looked_at = -1.0;
    const double  time = ImGui::GetTime();
    if (looked_at >= 0.0 && time - looked_at < 0.5) return;
    looked_at = time;
    ui::RuntimeManager&  manager = ui::runtime_manager();
    const ui::RuntimeNow now = manager.now();
    if (const fs::path bin = game_bin(); !bin.empty() && bin != now.installed.bin && !manager.busy()) return manager.look(bin);
    if (now.step == Step::Asking && !g_question_up && !question_is_open()) {
        if (!dialog_is_open()) return open_runtime_setting(s);
        // Enter says yes to the user's own question, and in another window that Enter may be meant for a text box.
        if (!now.by_assistant && !window_is_open("settings")) return;
        return ask_user(s, now);
    }
    if (g_working && now.step == Step::Idle) {
        g_working = false;
        if (!window_is_open("settings")) now.failed ? error_message(s, now.said) : message(s, now.said);
    }
}

void draw_runtime_details(Shell& s) {
    ui::RuntimeManager&  manager = ui::runtime_manager();
    const ui::RuntimeNow now = manager.now();
    if (now.step == Step::Preparing || now.step == Step::Working) return draw_running(now);
    if (!now.said.empty()) {
        kit::BeginBanner(now.failed ? kit::Tone::Error : kit::Tone::Ok, ui::shown_text(now.said));
        kit::EndBanner();
    }
    const evr::State state = now.installed.state;
    if (now.interrupted) {
        kit::BeginBanner(kit::Tone::Warn, "The last change to the game folder was cut short.");
        kit::EndBanner();
    }
    if (!now.interrupted && !now.installed.own_build.empty() && (state == evr::State::OwnBuild || state == evr::State::Ready)) draw_own_build(s, now.installed);
    if (now.older_loader && ui::offers_official(now)) kit::TextWrapped("Its map loader is too old for maps with scripts.");
    if (ui::offers_official(now)) {
        if (kit::Button("Install...", now.older_loader ? kit::Kind::Primary : kit::Kind::Secondary)) prepare(s, ui::RuntimeAction::Install);
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        kit::TextWrapped("Uses the newest official EVR-Runtime instead of this one.");
    }
    if (const std::optional<ui::RuntimeAction> offer = ui::runtime_offer(now)) draw_action(s, *offer, *offer == ui::RuntimeAction::Remove ? kit::Kind::Secondary : kit::Kind::Primary);
    const bool nevr = state == evr::State::OldRuntime || state == evr::State::Both;
    if (nevr) kit::TextWrapped("The editor doesn't touch nEVR. Take it out the way its makers say, then press Check again.");
    if (state == evr::State::ForeignHid) kit::TextWrapped("The editor doesn't touch other mods. Take that mod out of the game folder, then press Check again.");
    if (!now.old_maps.empty()) {
        const std::size_t count = now.old_maps.size();
        if (kit::Button(ui::shown_text(count == 1 ? std::string("Copy my old map") : "Copy my " + std::to_string(count) + " old maps"))) manager.copy_old_maps();
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        kit::TextWrapped("They are in nEVR's folder, where EVR-Runtime doesn't look.");
    }
    ImGui::AlignTextToFramePadding();
    if (nevr) {
        kit::TextLinkOpenURL(kit::label("How to take nEVR out"), kit::text(ui::kNevrSite));
        ImGui::SameLine();
    }
    kit::TextLinkOpenURL(kit::label("About EVR-Runtime"), kit::text(ui::kRuntimeSite));
    ImGui::SameLine();
    if (kit::Button("Check again", kit::Kind::Tertiary, kit::Size::Sm)) manager.look(game_bin(), true);
}

}  // namespace echo::shell
