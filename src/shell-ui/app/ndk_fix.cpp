// The Android build tools in the editor (scripts on Quest): the status lines in Settings and the Quest report, the
// download the user has to confirm first, Remove, the folder of an NDK the user already has, and the one-click fix
// of a Quest export that stopped for want of them. Nothing here runs at start-up and nothing downloads without the
// dialog's button.
#include <windows.h>
#include <shellapi.h>

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include <echo/quest/steps_script.hpp>
#include <echo/scripting/build.hpp>
#include <echo/scripting/toolchain_install.hpp>
#include <ui/app_jobs.hpp>
#include <ui/fix_registry.hpp>

#include "command_hooks.hpp"
#include "commands.hpp"
#include "panels.hpp"
#include "shell.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "ui_test_hooks.hpp"

namespace echo::quest {
Result<std::unique_ptr<script::Archive>> open_zip_archive(const std::filesystem::path& zip);   // steps_script.cpp
}

namespace echo::shell {

void draw_android_tools_section();
void poll_android_tools_requests();
void stop_android_tools_job();
void draw_headset_window();   // quest_headset_ui.cpp
void stop_headset_job();

namespace {

// The worker runs detached and shares its job with the UI, so closing the editor never waits on it.
struct ToolsJob {
    script::InstallProgress     progress;
    std::atomic<bool>           running{true};
    bool                        removal{};
    Status                      status;   // read only once `running` is false
};

struct AndroidUi {
    std::optional<script::AndroidToolsState> state;   // reset after a change, so the next frame searches again
    std::shared_ptr<ToolsJob>                job;
    std::string                              message;
    bool                                     message_ok{};
    bool                                     open_install{}, open_remove{};
    bool                                     terms_accepted{};
};

AndroidUi& state() {
    static AndroidUi ui;
    return ui;
}

std::string text(const std::filesystem::path& p) {
    const std::u8string s = p.u8string();
    return std::string(s.begin(), s.end());
}

const script::AndroidToolsState& tools(AndroidUi& ui) {
    if (!ui.state) script::forget_android_tools_state();
    if (std::optional<script::AndroidToolsState> latest = script::latest_android_tools_state()) ui.state = std::move(latest);
    if (!ui.state) ui.state = script::AndroidToolsState{.headline = "Looking for the Android build tools..."};
    return *ui.state;
}

// True when the export's fix, the menu or the assistant asked for a dialog since the last call.
bool take_requests(AndroidUi& ui) {
    const bool install = script::take_android_tools_offer(), removal = script::take_android_tools_removal();
    if (ui.job) return false;
    ui.open_install = ui.open_install || install;
    ui.open_remove = ui.open_remove || removal;
    return install || removal;
}

void poll(AndroidUi& ui) {
    take_requests(ui);
    if (!ui.job || ui.job->running) return;
    ui.message_ok = ui.job->status.ok();
    ui.message = !ui.message_ok              ? ui.job->status.diagnostics().front().message
                 : ui.job->removal           ? "EchoConstruct's copy of the Android build tools was removed."
                                             : "The Android build tools are installed.";
    ui.job.reset();
    ui.state.reset();
}

template <typename Work>
void start_job(AndroidUi& ui, bool removal, Work work) {
    ui.message.clear();
    ui.job = std::make_shared<ToolsJob>();
    ui.job->removal = removal;
    ui::app_detach([job = ui.job, work] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        try {
            job->status = work(job->progress);
        } catch (const std::exception& error) {
            job->status = Status({Diagnostic{Severity::Blocking, "SCR.TOOLCHAIN.ANDROID_INSTALL",
                                             std::string("It stopped on an unexpected error: ") + error.what(), {}, {}}});
        }
        job->running = false;
    });
}

void start_install(AndroidUi& ui) {
    start_job(ui, false, [home = script::android_tools_home()](script::InstallProgress& progress) {
        script::AndroidToolsSeams seams;
        seams.open_archive = quest::open_zip_archive;
        return script::install_android_tools(script::kAndroidTools, home, progress, seams).status;
    });
}

void start_removal(AndroidUi& ui, const std::filesystem::path& folder) {
    start_job(ui, true, [home = script::android_tools_home(), folder](script::InstallProgress&) {
        return script::remove_android_tools(home, folder);
    });
}

void open_link(std::string_view address) {
    const std::wstring url(address.begin(), address.end());
    ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void draw_install_dialog(AndroidUi& ui) {
    const char* title = "Get the Android build tools?";
    if (ui.open_install) {
        ImGui::OpenPopup(title);
        ui.open_install = false;
        ui.terms_accepted = false;
    }
    ImGui::SetNextWindowSize(ImVec2(px(580), 0.f), ImGuiCond_Appearing);
    ECHO_TEST_OPEN(title);
    if (!kit::BeginPopupModal(kit::label(title), nullptr, ImGuiWindowFlags_NoSavedSettings)) return;
    const script::AndroidToolsPackage& package = script::kAndroidTools;
    const bool                         pinned = script::android_tools_pinned(package);
    const std::string                  folder = text(script::android_tools_home() / package.folder);
    if (quest::app_runs_map_scripts())
        kit::TextWrapped("Your scripts need these to run on Quest. Without them the Quest map leaves your scripts out.");
    else
        kit::TextWrapped("Quest maps are exported without scripts now, so you don't need these.");
    ImGui::Spacing();
    if (pinned) {
        kit::TextWrapped("EchoConstruct will:");
        kit::BulletText(kit::format("download %s (%s) from Google: %s", std::string(package.name).c_str(),
                          script::megabytes(package.download_bytes).c_str(), std::string(package.url).c_str()));
        kit::BulletText("check its size and the checksum Google publishes, and unpack nothing if either is wrong,");
        kit::BulletText(kit::format("unpack it into %s (%s on disk).", folder.c_str(), script::megabytes(package.unpacked_bytes).c_str()));
        ImGui::Spacing();
        kit::TextWrapped("Nothing else on this computer is changed: no installer runs, no administrator permission "
                           "is asked for, and no system setting is touched. You can cancel at any time and nothing is "
                           "left behind. To remove the tools later, click Remove on the same page; it deletes only "
                           "that folder.");
    } else {
        kit::TextWrapped("This version of EchoConstruct cannot download them for you yet. Get the Android NDK for "
                           "Windows from Google's page, unpack the zip anywhere, then click \"Use a folder I already "
                           "have\" in Settings > Game, Script tools and choose the unpacked folder.");
    }
    ImGui::Spacing();
    kit::TextWrapped("Licence: the Android NDK is Google's software, and Google's download page asks you to agree to "
                       "its terms before downloading.");
    if (kit::Button(ICON_LC_EXTERNAL_LINK "  Read Google's terms", kit::Kind::Tertiary)) open_link(package.licence_url);
    if (pinned) kit::Toggle("I accept Google's terms for the Android NDK", &ui.terms_accepted);
    ImGui::Separator();
    if (pinned) {
        if (kit::Button(ICON_LC_DOWNLOAD "  Download and unpack", kit::Kind::Primary, kit::Size::Md, nullptr,
                        ui::shown_text(ui.terms_accepted ? nullptr : "Accept Google's terms first."))) {
            start_install(ui);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
    }
    if (kit::Button("Not now")) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

void draw_remove_dialog(AndroidUi& ui) {
    const char* title = "Remove the Android build tools?";
    if (ui.open_remove) {
        ImGui::OpenPopup(title);
        ui.open_remove = false;
    }
    ImGui::SetNextWindowSize(ImVec2(px(520), 0.f), ImGuiCond_Appearing);
    ECHO_TEST_OPEN(title);
    if (!kit::BeginPopupModal(kit::label(title), nullptr, ImGuiWindowFlags_NoSavedSettings)) return;
    const std::filesystem::path copy = tools(ui).editor_copy;
    if (copy.empty()) {
        kit::TextWrapped("There is no copy installed by EchoConstruct. Tools found elsewhere on this computer are "
                           "yours; EchoConstruct never deletes them.");
    } else {
        kit::TextWrapped(kit::format("This deletes the folder %s, which EchoConstruct downloaded, and nothing else. Scripts stop "
                           "being built for Quest until you get the tools again.", text(copy).c_str()));
        if (kit::Button(ICON_LC_TRASH_2 "  Remove this folder", kit::Kind::Danger)) {
            start_removal(ui, copy);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
    }
    if (kit::Button("Keep")) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

const char* phase_text(const ToolsJob& job) {
    if (job.removal) return "Removing EchoConstruct's copy of the Android build tools...";
    switch (static_cast<script::InstallPhase>(job.progress.phase.load())) {
    case script::InstallPhase::Detecting: return "Getting ready...";
    case script::InstallPhase::Downloading: return "Downloading the Android build tools from Google...";
    case script::InstallPhase::Verifying: return "Checking the download's checksum...";
    case script::InstallPhase::Installing: return "Unpacking...";
    case script::InstallPhase::Checking: return "Looking for the compiler in what was unpacked...";
    case script::InstallPhase::Finished: break;
    }
    return "Finishing...";
}

Status fix_missing_android_tools(ui::EditorController&, const ui::PreflightFinding&) {
    script::request_android_tools_offer();
    return {};
}
const ui::FixHandlerRegistration kFixHandler{ui::PreflightFix::InstallAndroidToolchain, fix_missing_android_tools};
const ui::KnownFixRegistration   kKnownFix{"SCR.TOOLCHAIN.NDK_MISSING", ui::PreflightFix::InstallAndroidToolchain,
                                           "Get the Android build tools..."};

bool run_android_tools(Shell&) {
    script::request_android_tools_offer();
    return true;
}
// Read by the tests: id, menu, label, shortcut and parity are literals.
const ExtCommandRegistration kAndroidToolsCommand{{"tools.android", "File", "Android build tools for Quest scripts...", "", "kind:android_tools",
                                                   run_android_tools, nullptr, nullptr}};

}  // namespace

void draw_android_tools_section() {
    AndroidUi& ui = state();
    poll(ui);
    const script::AndroidToolsState& found = tools(ui);
    kit::TextUnformatted("Android build tools (scripts on Quest)");
    kit::StatusDot(found.found ? kit::Tone::Ok : kit::Tone::Neutral);
    ImGui::SameLine();
    kit::TextWrapped(kit::format("%s", found.headline.c_str()));
    if (quest::app_runs_map_scripts())
        kit::TextWrapped("A Quest export needs them to put your scripts into the map.");
    else
        kit::TextWrapped("Quest maps are exported without scripts now, so nothing needs them.");

    if (ui.job) {
        const script::InstallProgress& p = ui.job->progress;
        kit::TextWrapped(kit::format("%s", phase_text(*ui.job)));
        if (!ui.job->removal) {
            if (p.phase == static_cast<int>(script::InstallPhase::Downloading) && p.download_size > 0) {
                kit::ProgressBar(static_cast<float>(static_cast<double>(p.downloaded) / static_cast<double>(p.download_size)));
            } else if (p.phase == static_cast<int>(script::InstallPhase::Installing) && p.steps > 0) {
                kit::ProgressBar(static_cast<float>(p.step.load()) / static_cast<float>(p.steps.load()));
            }
            if (kit::Button("Cancel the download", kit::Kind::Secondary, kit::Size::Sm)) ui.job->progress.cancel = true;
        }
    } else {
        if (found.editor_copy.empty()) {
            if (kit::Button(ICON_LC_DOWNLOAD "  Get the Android build tools...", kit::Kind::Secondary)) {
                ui.open_install = true;
            }
        } else if (kit::Button(ICON_LC_TRASH_2 "  Remove...", kit::Kind::Secondary)) {
            ui.open_remove = true;
        }
        ImGui::SameLine();
        if (kit::Button("Use a folder I already have...", kit::Kind::Secondary)) {
            if (const std::filesystem::path picked = pick_folder(found.chosen_folder); !picked.empty()) {
                const Result<std::filesystem::path> saved = script::save_chosen_ndk_folder(script::android_tools_home(), picked);
                ui.message_ok = saved.has_value();
                ui.message = ui.message_ok ? "Scripts for Quest can now be built with the Android NDK at " + text(saved.value()) + "."
                                           : saved.diagnostics().front().message;
                ui.state.reset();
            }
        }
        if (!found.chosen_folder.empty()) {
            ImGui::SameLine();
            if (kit::Button("Forget my folder", kit::Kind::Tertiary)) {
                script::save_chosen_ndk_folder(script::android_tools_home(), {});
                ui.message.clear();
                ui.state.reset();
            }
        }
        ImGui::SameLine();
        if (kit::Button("Look again", kit::Kind::Tertiary)) ui.state.reset();
        item_tooltip("ux5.look_for_ndk");
        if (!found.chosen_folder.empty()) kit::TextDisabled(kit::format("Your folder: %s", text(found.chosen_folder).c_str()));
    }
    if (!ui.message.empty()) {
        kit::BeginBanner(ui.message_ok ? kit::Tone::Ok : kit::Tone::Error, ui::shown_text(ui.message.c_str()));
        kit::EndBanner();
    }
    draw_install_dialog(ui);
    draw_remove_dialog(ui);
}

// Every frame, from the status bar: a request opens the Settings page whose section shows the dialog.
void poll_android_tools_requests() {
    if (take_requests(state())) open_first_run_at_toolchain();
    draw_headset_window();
}

void stop_android_tools_job() {
    stop_headset_job();
    AndroidUi& ui = state();
    if (ui.job && !ui.job->removal) {
        ui.job->progress.cancel = true;
        // A moment for the worker to clear its working folder; what it cannot finish, the next install clears.
        for (int waited = 0; ui.job->running && waited < 30; ++waited) Sleep(100);
    }
    ui.job.reset();
}

}  // namespace echo::shell
