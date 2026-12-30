// The script compiler in the editor: the background check on every launch, the status bar item, the
// section Settings and setup's compiler page share, and the install the user has to confirm first.
#include <windows.h>
#include <shellapi.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <future>
#include <memory>
#include <optional>
#include <thread>

#include <echo/scripting/build.hpp>
#include <echo/scripting/toolchain_install.hpp>

#include "commands.hpp"
#include "panels.hpp"
#include "ready_lines.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "ui_test_hooks.hpp"
#include <ui/app_jobs.hpp>
#include <ui/quest_script_promote.hpp>

namespace echo::shell {

// app/ndk_fix.cpp: the Android build tools (scripts on Quest).
void draw_android_tools_section();
void poll_android_tools_requests();
void stop_android_tools_job();

namespace {

// Both workers run detached and share their job with the UI, so closing the editor never waits on vswhere
// (up to two minutes when it hangs) or on Microsoft's installer: whichever side lets go last frees the job.
struct InstallJob {
    script::InstallProgress progress;
    std::atomic<bool>       running{true};
    script::InstallOutcome  outcome;   // read only once `running` is false
};

struct ToolchainQuery {
    std::atomic<bool>       done{false};
    script::ToolchainReport report;   // read only once `done` is true
};

struct ToolchainUi {
    std::shared_ptr<ToolchainQuery>                     query;
    std::optional<script::ToolchainReport>              report;   // the last finished check
    std::shared_ptr<InstallJob>                         install;
    std::string                                         install_message;
    bool                                                install_ok{};
    bool                                                open_consent{};
    bool                                                consent_after_check{};   // open_toolchain_install's re-check
    bool                                                licence_accepted{};
    bool                                                show_manual{};
    float                                               status_chip_w{};
    bool                                                prompt_armed{};
    std::optional<bool>                                 startup_prompt;   // toolchain.ini, read once
};

ToolchainUi& state() {
    static ToolchainUi ui;
    return ui;
}

void poll(ToolchainUi& ui) {
    if (ui.query && ui.query->done) {
        ui.report = std::move(ui.query->report);
        ui.query.reset();
        if (ui.consent_after_check) {
            ui.consent_after_check = false;
            const script::ToolchainState found = ui.report->state;
            ui.open_consent = found != script::ToolchainState::Ready && found != script::ToolchainState::CheckFailed;
        }
    }
    if (ui.install && !ui.install->running) {
        script::InstallOutcome& done = ui.install->outcome;
        ui.install_ok = done.status.ok();
        if (ui.install_ok) {
            ui.install_message = "Installed. " + script::toolchain_headline(done.after) +
                                 (done.restart_suggested ? " Microsoft's installer suggests restarting Windows when convenient; "
                                                           "the compiler already works."
                                                         : "");
        } else {
            ui.install_message = done.status.diagnostics().front().message;
        }
        ui.report = std::move(done.after);
        ui.install.reset();
        ui::recheck_script_compiler();
    }
}

std::filesystem::path prompt_file() { return user_settings_file("toolchain.ini"); }

bool startup_prompt_enabled(ToolchainUi& ui) {
    if (!ui.startup_prompt) {
        ui.startup_prompt = false;   // only scripts on Quest need them
        std::ifstream in(prompt_file());
        std::string   line;
        while (std::getline(in, line)) {
            if (line.rfind("startup_prompt=", 0) == 0) ui.startup_prompt = line.substr(15) != "0";
        }
    }
    return *ui.startup_prompt;
}

void save_startup_prompt(bool on) {
    std::ofstream out(prompt_file(), std::ios::trunc);
    if (out) out << "startup_prompt=" << (on ? 1 : 0) << "\n";
}

const char* phase_text(const script::InstallProgress& p) {
    switch (static_cast<script::InstallPhase>(p.phase.load())) {
    case script::InstallPhase::Detecting: return "Checking what is installed...";
    case script::InstallPhase::Downloading: return "Downloading Microsoft's Build Tools installer...";
    case script::InstallPhase::Verifying: return "Checking that Microsoft signed the installer...";
    case script::InstallPhase::Installing:
        return "Microsoft's installer is running. Approve the Windows administrator prompt if it asks; its own "
               "window shows the progress. This can take a while.";
    case script::InstallPhase::Checking: return "Looking for the compiler again...";
    case script::InstallPhase::Finished: break;
    }
    return "Finishing...";
}

void start_install(ToolchainUi& ui) {
    ui.install_message.clear();
    ui.install = std::make_shared<InstallJob>();
    ui::app_detach([job = ui.install] {
        try {
            job->outcome = script::install_script_toolchain(job->progress);
        } catch (const std::exception& error) {
            job->outcome.status = Status({Diagnostic{Severity::Blocking, "SCR.TOOLCHAIN.INSTALL",
                                                     std::string("The install stopped on an unexpected error: ") + error.what(), {}, {}}});
        }
        job->running = false;
    });
}

void draw_consent(ToolchainUi& ui) {
    const char* title = "Install the script tools?";
    if (ui.open_consent) {
        ImGui::OpenPopup(title);
        ui.open_consent = false;
        ui.licence_accepted = false;
    }
    ImGui::SetNextWindowSize(ImVec2(px(560), 0.f), ImGuiCond_Appearing);
    ECHO_TEST_OPEN(title);
    if (!kit::BeginPopupModal(kit::label(title), nullptr, ImGuiWindowFlags_NoSavedSettings)) return;
    kit::TextWrapped("EchoConstruct will:");
    kit::BulletText(kit::format("download Microsoft's official Visual Studio 2022 Build Tools installer from Microsoft (%s),",
                      std::string(script::kBuildToolsBootstrapperUrl).c_str()));
    kit::BulletText("check that it is signed by Microsoft, and refuse to run it otherwise,");
    kit::BulletText(kit::format("run it to add two components: %s, and the Windows 11 SDK (10.0.22621.0).",
                      std::string(script::kBuildToolsComponentName).c_str()));
    ImGui::Spacing();
    kit::TextWrapped("Size: about 3-4 GB of disk space, most of it downloaded by Microsoft's installer.");
    kit::TextWrapped("Windows asks for administrator permission. Microsoft's installer then shows its own progress "
                       "window, where you can also cancel. If Visual Studio 2022 Build Tools is already installed, the "
                       "components are added to it; nothing else is removed or replaced.");
    kit::TextWrapped("EchoConstruct changes no system settings. Only Microsoft's installer makes changes, the same "
                       "ones it makes when you run it yourself.");
    ImGui::Spacing();
    kit::TextWrapped("Licence: the Build Tools are Microsoft software under the Microsoft Visual Studio 2022 Build "
                       "Tools licence terms. The installer runs without asking about them, so read them here first.");
    if (kit::Button(ICON_LC_EXTERNAL_LINK "  Read Microsoft's licence terms", kit::Kind::Tertiary)) {
        const std::wstring url(script::kBuildToolsLicenceUrl.begin(), script::kBuildToolsLicenceUrl.end());
        ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    kit::Toggle("I accept Microsoft's licence terms for the Visual Studio 2022 Build Tools", &ui.licence_accepted);
    ImGui::Separator();
    if (kit::Button(ICON_LC_DOWNLOAD "  Download and install", kit::Kind::Primary, kit::Size::Md, nullptr,
                    ui::shown_text(ui.licence_accepted ? nullptr : "Accept the licence terms first."))) {
        start_install(ui);
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (kit::Button("Cancel")) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

}  // namespace

void start_toolchain_check() {
    ToolchainUi& ui = state();
    if (ui.query || ui.install) return;
    ui.query = std::make_shared<ToolchainQuery>();
    ui::app_detach([query = ui.query] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        const script::ScopedToolCancel cancel(ui::app_closing);
        try {
            query->report = script::detect_script_toolchain();
        } catch (const std::exception& error) {
            query->report.state = script::ToolchainState::CheckFailed;
            query->report.problem = std::string("the check stopped on an unexpected error: ") + error.what();
        }
        query->done = true;
    });
}

const script::ToolchainReport* toolchain_report() {
    ToolchainUi& ui = state();
    poll(ui);
    return ui.report ? &*ui.report : nullptr;
}

void draw_toolchain_section() {
    ToolchainUi& ui = state();
    poll(ui);
    if (!ui.report && !ui.query && !ui.install) start_toolchain_check();

    if (!ui.report) {
        kit::TextDisabled("Looking for the script tools...");
    } else {
        const bool ready = ui.report->state == script::ToolchainState::Ready;
        kit::StatusDot(ready ? kit::Tone::Ok : kit::Tone::Warn);
        ImGui::SameLine();
        kit::TextWrapped(kit::format("%s", script::toolchain_headline(*ui.report).c_str()));
        if (!ready) {
            const std::string details = script::toolchain_details(*ui.report);
            kit::BeginBanner(kit::Tone::Warn, ui::shown_text(details.c_str()));
            kit::TextWrapped("PC maps with scripts work without it. Only scripts on Quest need it.");
            kit::EndBanner();
        }
    }

    if (ui.install) {
        const script::InstallProgress& p = ui.install->progress;
        kit::TextWrapped(kit::format("%s", phase_text(p)));
        if (p.phase == static_cast<int>(script::InstallPhase::Downloading) && p.download_size > 0) {
            kit::ProgressBar(static_cast<float>(static_cast<double>(p.downloaded) / static_cast<double>(p.download_size)));
        } else if (p.phase == static_cast<int>(script::InstallPhase::Installing) && p.steps > 1) {
            kit::TextDisabled(kit::format("Step %d of %d", p.step.load(), p.steps.load()));
        }
    } else {
        if (kit::Button(ui::shown_text(ui.query ? "Checking..." : ICON_LC_REFRESH_CW "  Check again"), kit::Kind::Secondary, kit::Size::Md, nullptr,
                        ui::shown_text(ui.query ? "The check is running." : nullptr))) {
            start_toolchain_check();
            ui::recheck_script_compiler();
        }
        const bool missing = ui.report && ui.report->state != script::ToolchainState::Ready;
        if (missing && ui.report->state != script::ToolchainState::CheckFailed) {
            ImGui::SameLine();
            if (kit::Button(ICON_LC_DOWNLOAD "  Install for me...", kit::Kind::Primary)) ui.open_consent = true;
        }
        if (missing) {
            ImGui::SameLine();
            if (kit::Button(ui::shown_text(ui.show_manual ? "Hide manual steps" : "Manual steps"), kit::Kind::Tertiary)) ui.show_manual = !ui.show_manual;
        }
    }
    if (!ui.install_message.empty()) {
        kit::BeginBanner(ui.install_ok ? kit::Tone::Ok : kit::Tone::Error, ui::shown_text(ui.install_message.c_str()));
        kit::EndBanner();
    }
    if (ui.show_manual) {
        static const std::string steps = script::script_toolchain_manual_steps();
        kit::InputTextMultiline(kit::label("##manual"), const_cast<char*>(steps.c_str()), steps.size() + 1,
                                  ImVec2(-1.f, ImGui::GetTextLineHeight() * 12.f), ImGuiInputTextFlags_ReadOnly);
        if (kit::Button(ICON_LC_COPY "  Copy steps", kit::Kind::Secondary, kit::Size::Sm)) ImGui::SetClipboardText(steps.c_str());
        ImGui::SameLine();
        kit::TextDisabled("The same steps are in Help > Guide");
    }
    draw_consent(ui);
    ImGui::Separator();
    draw_android_tools_section();
}

float draw_toolchain_status_item(float right_edge) {
    ToolchainUi& ui = state();
    poll(ui);
    poll_android_tools_requests();
    const char* text = ui.install                ? ICON_LC_DOWNLOAD " Installing script compiler"
                       : !ui.report              ? ICON_LC_LOADER " Script compiler"
                       : ui.report->state == script::ToolchainState::Ready ? ICON_LC_CIRCLE_CHECK " Script compiler"
                                                                             : ICON_LC_TRIANGLE_ALERT " No script compiler";
    // the chip's width is known once drawn: right-align by last frame's
    const float width = ui.status_chip_w > 0.f ? ui.status_chip_w : ImGui::CalcTextSize(text).x;
    ImGui::SameLine(right_edge - width);
    if (kit::ChipLink("##toolchain_status", ui::shown_text(text))) open_first_run_at_toolchain();
    ui.status_chip_w = ImGui::GetItemRectSize().x;
    if (ImGui::IsItemHovered()) {
        kit::SetTooltip(kit::format("%s\nClick for details.", ui.report ? script::toolchain_headline(*ui.report).c_str()
                                                              : "Checking whether the script compiler is installed..."));
    }
    return right_edge - width;
}

void open_toolchain_install() {
    open_first_run_at_toolchain();
    ask_toolchain_install();
}

void ask_toolchain_install() {
    ToolchainUi& ui = state();
    if (ui.install) return;
    // the compiler may have been installed since the last check, so look again before offering the download
    ui.consent_after_check = true;
    start_toolchain_check();
}

void arm_toolchain_prompt() { state().prompt_armed = true; }

bool take_toolchain_prompt() {
    ToolchainUi& ui = state();
    if (!ui.prompt_armed) return false;
    poll(ui);
    if (!ui.report) return false;
    ui.prompt_armed = false;
    return ui.report->state != script::ToolchainState::Ready && startup_prompt_enabled(ui);
}

void draw_toolchain_startup_option() {
    ToolchainUi& ui = state();
    bool on = startup_prompt_enabled(ui);
    if (kit::Toggle("Offer them when the editor starts", &on)) {
        ui.startup_prompt = on;
        save_startup_prompt(on);
    }
}

void stop_toolchain_install() {
    ToolchainUi& ui = state();
    if (ui.install) ui.install->progress.cancel = true;
    ui.install.reset();
    ui.query.reset();
    stop_android_tools_job();
    script::stop_android_tools_search();
}

}  // namespace echo::shell
