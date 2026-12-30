// W7-SHARE: the release checklist at the top of the Publish mode's Problems panel (Check for Export). Each row says
// what is true now and, when it is not done, carries the one button that settles it. Under it: Show the exported
// file, and Package for players (.zip).
#include <chrono>
#include <future>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include <windows.h>
#include <shellapi.h>

#include <imgui.h>
#include <lucide_icons.h>
#include <echo/persistence/versions.hpp>
#include <ui/app_jobs.hpp>
#include <ui/headset_export.hpp>
#include <ui/publish_info.hpp>
#include <ui/share_zip.hpp>

#include "commands.hpp"
#include "frame_hooks.hpp"
#include "play_changes.hpp"
#include "play_export.hpp"
#include "play_panel.hpp"
#include "publish_meta.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {
namespace fs = std::filesystem;

struct Checklist {
    // Everything read from disk, and when to read it again.
    std::tuple<fs::path, u64, u64, u64, bool> disk_key;
    bool                                      disk_read{};
    std::string                               title;
    bool                                      has_thumbnail{};
    bool                                      has_version{};
    bool                                      newest_version_after_save{};

    std::future<Result<ui::PlayerZip>> zipping;
};
Checklist g_checklist;

void read_disk(Shell& s, Checklist& k) {
    const fs::path& project = s.session().project_path();
    const auto key = std::tuple{project, ui::publish_generation(), persist::versions_generation(), s.controller.edit_revision(), s.session().dirty()};
    if (k.disk_read && key == k.disk_key) return;
    k.disk_read = true;
    k.disk_key = key;
    const Result<ui::PublishInfo> info = ui::read_publish_info(project);
    k.title = info.has_value() ? info.value().title : std::string{};
    k.has_thumbnail = !project_thumbnail_path(project).empty();
    const std::vector<persist::VersionInfo> versions = persist::list_versions(project);
    k.has_version = !versions.empty();
    k.newest_version_after_save = false;
    if (k.has_version && !s.session().dirty()) {
        std::error_code ec;
        const auto version_time = fs::last_write_time(versions.front().file, ec);
        const auto project_time = ec ? fs::file_time_type{} : fs::last_write_time(project, ec);
        k.newest_version_after_save = !ec && version_time >= project_time;
    }
}

ui::ReleaseFacts facts_of(Shell& s, const Checklist& k, std::size_t blocking) {
    const ui::ReleaseSession& session = ui::release_session();
    const bool                ours = session.project == s.session().project_path();
    ui::ReleaseFacts          f;
    f.level_open = s.session().is_open();
    f.problems = blocking;
    f.has_thumbnail = k.has_thumbnail;
    f.title = k.title;
    const ui::PlayMark* mark = last_play_mark();
    f.played = mark != nullptr;
    f.changed_since_play = mark != nullptr && mark->document_revision != s.controller.edit_revision();
    f.has_version = k.has_version;
    f.changed_since_version = !(ours && session.versioned_revision == s.controller.edit_revision()) && !k.newest_version_after_save;
    if (ours) f.exported_file = session.exported_file;
    return f;
}

void settle(Shell& s, ui::ReleaseStep step) {
    switch (step) {
        case ui::ReleaseStep::Name: {
            const fs::path project = s.session().project_path();
            Result<ui::PublishInfo> info = ui::read_publish_info(project);
            if (project.empty() || !info.has_value()) {
                toast(s, LogLevel::Error, "Save the map first: its title is kept beside it.");
                return;
            }
            info.value().title = export_map_name(s);
            if (const Status written = ui::write_publish_info(project, info.value()); !written.ok()) toast(s, LogLevel::Error, "The title could not be saved.");
            return;
        }
        case ui::ReleaseStep::Thumbnail:
            if (const Status taken = capture_view_thumbnail(s); !taken.ok()) {
                toast(s, LogLevel::Error, taken.diagnostics().empty() ? std::string("The picture could not be taken.") : taken.diagnostics().front().message);
            }
            return;
        case ui::ReleaseStep::Played: run_command(s, Command::Play); return;
        case ui::ReleaseStep::Version: run_command(s, Command::SaveVersion); return;
        case ui::ReleaseStep::Exported: run_command(s, Command::Export); return;
        case ui::ReleaseStep::Problems: return;   // the list is right below
    }
}

// Literal labels: the parity and inventory scans read them from this file.
bool fix_button(ui::ReleaseStep step) {
    switch (step) {
        case ui::ReleaseStep::Name: return kit::Button("Use the map's name", kit::Kind::Secondary, kit::Size::Sm);
        case ui::ReleaseStep::Thumbnail: return kit::Button("Use this view", kit::Kind::Secondary, kit::Size::Sm);
        case ui::ReleaseStep::Played: return kit::Button("Play", kit::Kind::Secondary, kit::Size::Sm);
        case ui::ReleaseStep::Version: return kit::Button("Save version", kit::Kind::Secondary, kit::Size::Sm);
        case ui::ReleaseStep::Exported: return kit::Button("Export", kit::Kind::Secondary, kit::Size::Sm);
        case ui::ReleaseStep::Problems: return false;   // the list is right below
    }
    return false;
}

void poll_zip(Shell& s, Checklist& k) {
    if (!k.zipping.valid() || k.zipping.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    const Result<ui::PlayerZip> written = k.zipping.get();
    if (written.ok()) {
        toast(s, LogLevel::Success, "Packaged for players: " + path_utf8(written.value().file));
        const std::wstring select = L"/select,\"" + written.value().file.wstring() + L"\"";
        ShellExecuteW(nullptr, L"open", L"explorer.exe", select.c_str(), nullptr, SW_SHOWNORMAL);
        return;
    }
    for (const Diagnostic& d : written.diagnostics()) {
        if (d.severity != Severity::Blocking) continue;
        toast(s, LogLevel::Error, d.message);
        return;
    }
    toast(s, LogLevel::Error, "The package could not be written.");
}

}  // namespace

void draw_release_checklist(Shell& s, std::size_t blocking) {
    Checklist& k = g_checklist;
    poll_zip(s, k);
    if (!kit::CollapsingHeader("Release checklist", ImGuiTreeNodeFlags_DefaultOpen)) return;
    read_disk(s, k);
    const ui::ReleaseFacts facts = facts_of(s, k, blocking);
    ImGui::PushID("release");
    for (const ui::ReleaseRow& row : ui::release_checklist(facts)) {
        ImGui::PushID(static_cast<int>(row.step));
        kit::TextColored(ImGui::ColorConvertU32ToFloat4(row.done ? tok::ok : tok::warn), kit::format("%s", row.done ? ICON_LC_CHECK : ICON_LC_CIRCLE));
        ImGui::SameLine();
        kit::TextUnformatted(kit::text(row.text.c_str()));
        if (!row.done && row.step != ui::ReleaseStep::Problems) {
            ImGui::SameLine();
            if (fix_button(row.step)) settle(s, row.step);
        }
        ImGui::PopID();
    }
    if (!facts.exported_file.empty()) {
        if (kit::Button(ICON_LC_FOLDER_OPEN "  Show the exported file", kit::Kind::Secondary, kit::Size::Sm, "release.show_exported")) {
            const std::wstring select = L"/select,\"" + facts.exported_file.wstring() + L"\"";
            ShellExecuteW(nullptr, L"open", L"explorer.exe", select.c_str(), nullptr, SW_SHOWNORMAL);
        }
        ImGui::SameLine();
        const bool busy = k.zipping.valid();
        if (kit::Button(ICON_LC_PACKAGE "  Package for players (.zip)", kit::Kind::Secondary, kit::Size::Sm, "release.package",
                        ui::shown_text(busy ? "The package is being written." : nullptr))) {
            k.zipping = ui::app_async([project = s.session().project_path(),
                                       map = ui::ExportedMap{.pc = facts.exported_file, .beside = ui::levels_beside_map(s.session().settings(), s.controller.document(),
                                                                                                                         path_utf8(facts.exported_file.stem()))}] {
                return ui::package_for_players(project, map, ui::player_zip_path(map));
            });
        }
    }
    ImGui::PopID();
}

}  // namespace echo::shell
