#include "versions.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <future>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <imgui.h>
#include <ui/app_jobs.hpp>
#include <ui/share_files.hpp>
#include <ui/share_zip.hpp>

#include "commands.hpp"
#include "frame_hooks.hpp"
#include "panels.hpp"
#include "shell.hpp"
#include "ui_kit.hpp"
#include "ui_mode.hpp"
#include "kit_imgui.hpp"
#include <ui/shell_layout.hpp>

namespace echo::shell {
namespace {
namespace fs = std::filesystem;

using VersionWrite = Result<std::optional<persist::VersionInfo>>;

struct VersionsUi {
    bool                              open{};
    char                              label[96]{};
    std::vector<persist::VersionInfo> listed;   // read on open, after a save and after a restore; never per frame
    u64                               bytes{};
    fs::path                          listed_for;
    std::future<VersionWrite>         writing;   // a large project's version, on a worker
    fs::path                          writing_for;
    std::optional<std::size_t>        confirm;   // the row whose Restore is being confirmed
    u64                               listed_generation{~0ull};   // persist::versions_generation() at the read
    u64                               writing_revision{};         // the edit revision the version being written holds
    fs::path                          note_for;                   // the version whose note is being typed
    char                              note[2001]{};
    bool                              note_opening{};
};
VersionsUi g_versions;

void refresh_list(const fs::path& project) {
    g_versions.listed = persist::list_versions(project);
    g_versions.bytes = persist::versions_bytes(project);
    g_versions.listed_for = project;
    g_versions.listed_generation = persist::versions_generation();
    g_versions.confirm.reset();
}

std::string size_text(u64 bytes) {
    char text[32];
    if (bytes >= (1ull << 20)) std::snprintf(text, sizeof text, "%.1f MB", static_cast<double>(bytes) / (1 << 20));
    else std::snprintf(text, sizeof text, "%.0f KB", static_cast<double>(bytes) / 1024.0);
    return text;
}

std::string_view kind_noun(persist::VersionKind kind) {
    switch (kind) {
        case persist::VersionKind::Manual: return "Saved";
        case persist::VersionKind::Export: return "Export";
        case persist::VersionKind::BeforeRestore: return "Before restore";
    }
    return "Saved";
}

void report_failure(Shell& s, std::span<const Diagnostic> diagnostics, std::string_view fallback) {
    for (const Diagnostic& d : diagnostics) {
        if (d.severity == Severity::Blocking) {
            toast(s, LogLevel::Error, d.message);
            return;
        }
    }
    toast(s, LogLevel::Error, fallback);
}

void report_write(Shell& s, const VersionWrite& written) {
    if (!written.ok()) {
        report_failure(s, written.diagnostics(), "The version could not be saved.");
        return;
    }
    if (written.value()) toast(s, LogLevel::Success, "Saved version \"" + written.value()->label + "\".");
    // An export version equal to the newest is not kept: the work is in a version either way.
    ui::ReleaseSession& release = ui::release_session();
    if (release.project != s.session().project_path()) release = {s.session().project_path(), {}, ~0ull};
    release.versioned_revision = g_versions.writing_revision;
}

void finish_writing(Shell& s, bool wait) {
    if (!g_versions.writing.valid()) return;
    if (!wait && g_versions.writing.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    report_write(s, g_versions.writing.get());
    if (g_versions.writing_for == s.session().project_path()) refresh_list(g_versions.writing_for);
}

Status start_version(Shell& s, std::string_view label, persist::VersionKind kind) {
    finish_writing(s, true);
    wait_for_autosave(s);
    Result<ui::VersionCapture> capture = ui::capture_version(s.controller, label, kind);
    if (!capture.ok()) return Status(std::vector<Diagnostic>(capture.diagnostics().begin(), capture.diagnostics().end()));
    g_versions.writing_revision = s.controller.edit_revision();
    if (capture.value().bytes > ui::kBackgroundVersionBytes) {
        g_versions.writing_for = capture.value().project;
        g_versions.writing = ui::app_async([job = std::move(capture.value())]() mutable { return ui::write_version(job); });
        return {};
    }
    const VersionWrite written = ui::write_version(capture.value());
    report_write(s, written);
    refresh_list(capture.value().project);
    if (written.ok()) return {};
    return Status(std::vector<Diagnostic>(written.diagnostics().begin(), written.diagnostics().end()));
}

void restore(Shell& s, const persist::VersionInfo& version) {
    finish_writing(s, true);
    wait_for_autosave(s);
    const fs::path project = s.session().project_path();
    const Status status = ui::restore_project_version(s.controller, version.file);
    if (status.ok()) toast(s, LogLevel::Success, "Restored \"" + version.label + "\". Save to make it the project; your work before it is the version \"Before restore\".");
    else report_failure(s, status.diagnostics(), "The version could not be restored.");
    refresh_list(project);
}

void ask_restore(Shell& s, const persist::VersionInfo& version) {
    ask(s, {.title = "Go back to \"" + version.label + "\"?", .text = "Your map as it is now is kept first, as the version \"Before restore\".", .yes = "Go back",
            .on_yes = [version](Shell& sh, const std::string&) {
                if (ui::version_unavailable_reason(sh.controller).empty()) restore(sh, version);
            }});
}

void ask_save(Shell& s) {
    ask(s, {.title = "Keep the map as it is now", .text = "You can go back to it later.", .yes = "Keep it", .name = "Version",
            .on_yes = [](Shell& sh, const std::string& name) {
                if (const Status saved = save_version(sh, name); !saved.ok()) report_failure(sh, saved.diagnostics(), "The version could not be saved.");
            }});
}

void draw_version_row(Shell& s, const persist::VersionInfo& version, const char* why_not) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted(ui::shown_text(version.label));
    if (!version.note.empty()) kit::TextDisabled(kit::format("%s", version.note.c_str()));
    ImGui::TableNextColumn();
    kit::TextDisabled(kit::format("%s", version.saved_utc.empty() ? "-" : version.saved_utc.c_str()));
    ImGui::TableNextColumn();
    kit::TextDisabled(kit::format("%s, %s", std::string(kind_noun(version.kind)).c_str(), size_text(version.bytes).c_str()));
    ImGui::TableNextColumn();
    if (kit::Button("Go back to it", kit::Kind::Secondary, kit::Size::Sm, nullptr, ui::shown_text(why_not))) ask_restore(s, version);
    ImGui::SameLine();
    if (kit::Button("What changed...", kit::Kind::Tertiary, kit::Size::Sm, "versions.note")) g_versions.note_for = version.file;
}

void draw_note_field() {
    const auto version = std::ranges::find(g_versions.listed, g_versions.note_for, &persist::VersionInfo::file);
    if (g_versions.note_for.empty() || version == g_versions.listed.end()) return;
    kit::SubHeading(ui::shown_text("What changed in \"" + version->label + "\"?"));
    std::string text = version->note;
    if (!text_field(kit::label("##version_note"), text, "Players see this in the map's list of changes", 4)) return;
    if (const Status saved = persist::set_version_note(version->file, text); !saved.ok()) refuse_field(saved.diagnostics().front().message);
    else refresh_list(g_versions.listed_for);
}

void draw_kept_versions(Shell& s) {
    if (!s.session().is_open()) return kit::TextWrapped("Open a map to see its versions.");
    const fs::path& project = s.session().project_path();
    if (project != g_versions.listed_for || persist::versions_generation() != g_versions.listed_generation) refresh_list(project);
    std::string why_not = ui::version_unavailable_reason(s.controller);
    if (g_versions.writing.valid()) why_not = "A version is being saved.";
    if (!why_not.empty()) kit::TextWrapped(kit::format("%s", why_not.c_str()));
    if (g_versions.listed.empty()) {
        if (why_not.empty()) kit::TextWrapped("No versions yet. Keep one before a big change, and every Export keeps one by itself.");
        return;
    }
    const float rows_h = ImGui::GetFrameHeightWithSpacing() * 1.7f * static_cast<float>(std::min<std::size_t>(g_versions.listed.size() + 1, 8));
    if (ImGui::BeginTable("##versions", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY, ImVec2(0, rows_h))) {
        kit::TableSetupColumn(kit::label("Name"));
        kit::TableSetupColumn(kit::label("Saved (UTC)"), ImGuiTableColumnFlags_WidthFixed, px(150));
        kit::TableSetupColumn(kit::label("Kind"), ImGuiTableColumnFlags_WidthFixed, px(150));
        kit::TableSetupColumn(kit::label("##actions"), ImGuiTableColumnFlags_WidthFixed, px(230));
        ImGui::TableHeadersRow();
        for (std::size_t i = 0; i < g_versions.listed.size(); ++i) {
            ImGui::PushID(static_cast<int>(i));
            draw_version_row(s, g_versions.listed[i], why_not.empty() ? nullptr : why_not.c_str());
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    draw_note_field();
    kit::TextDisabled(kit::format("%s on disk. The newest 20 made by Export are kept, and every other one.", size_text(g_versions.bytes).c_str()));
}

void draw_window(Shell& s) {
    draw_kept_versions(s);
    kit::SubHeading("If the editor stops by accident");
    draw_recovery_copy(s);
}

void draw_window_footer(Shell& s) {
    const std::string why_not = !s.session().is_open() ? "Open a map first." : ui::version_unavailable_reason(s.controller);
    if (kit::Button("Keep this version...", kit::Kind::Primary, kit::Size::Md, nullptr, ui::shown_text(why_not.empty() ? nullptr : why_not.c_str()))) ask_save(s);
    ImGui::SameLine();
    const float room = ImGui::GetContentRegionAvail().x - kit::ButtonWidth("Done", kit::Kind::Secondary);
    if (room > 0) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + room);
    if (kit::Button("Done")) close_window(s);
}

const WindowRegistration kVersionsWindow({.id = "versions", .title = "Versions", .size = ImVec2(820, 0), .body = draw_window, .footer = draw_window_footer});

}  // namespace

void draw_recovery_copy(Shell& s) {
    if (switch_field(kit::label("Keep a recovery copy"), s.settings.autosave, s.settings.autosave)) save_settings(s);
    item_tooltip("ux5.autosave");
    if (!s.settings.autosave) return;
    NumberEdit   edit;
    const double minutes = std::max(s.settings.autosave_seconds / 60, 1u);
    if (number_field(kit::label("Made this long after a change"), minutes, {.min = 1, .max = kMaxAutosaveSeconds / 60.0, .unit = "min", .decimals = 0}, edit))
        s.settings.autosave_seconds = static_cast<u32>(edit.on(minutes)) * 60;
    if (field_state() == FieldState::Final) save_settings(s);
}

void open_versions(Shell& s) {
    if (new_layout()) return open_window(s, "versions");
    g_versions.open = true;
    refresh_list(s.session().project_path());
}

Status save_version(Shell& s, std::string_view label) {
    return start_version(s, label.empty() ? std::string_view("Version") : label, persist::VersionKind::Manual);
}

void note_export_version(Shell& s, const std::filesystem::path& exported) {
    ui::ReleaseSession& release = ui::release_session();
    if (release.project != s.session().project_path()) release = {s.session().project_path(), {}, ~0ull};
    release.exported_file = exported;
    if (!ui::version_unavailable_reason(s.controller).empty()) return;
    const Status status = start_version(s, "Export", persist::VersionKind::Export);
    if (!status.ok()) report_failure(s, status.diagnostics(), "The export's version could not be saved.");
}

void draw_versions(Shell& s) {
    finish_writing(s, false);
    if (!g_versions.open) return;
    ImGui::SetNextWindowSize(ImVec2(640, 420), ImGuiCond_FirstUseEver);
    if (!kit::Begin(kit::label("Versions"), &g_versions.open, ImGuiWindowFlags_NoCollapse)) {
        ImGui::End();
        return;
    }
    const fs::path& project = s.session().project_path();
    if (project != g_versions.listed_for || persist::versions_generation() != g_versions.listed_generation) refresh_list(project);
    const std::string why_not = ui::version_unavailable_reason(s.controller);
    const bool writing = g_versions.writing.valid();

    ImGui::SetNextItemWidth(320);
    kit::InputTextWithHint(kit::label("##version_label"), "Label (optional)", g_versions.label, sizeof g_versions.label);
    ImGui::SameLine();
    kit::BeginDisabled(!why_not.empty() || writing, "why.version.cannot_save");
    if (kit::Button("Save version")) {
        const Status status = save_version(s, g_versions.label);
        if (status.ok()) g_versions.label[0] = '\0';
        else report_failure(s, status.diagnostics(), "The version could not be saved.");
    }
    kit::EndDisabled();
    if (!why_not.empty()) kit::SetItemTooltip([&] { return kit::format("%s", why_not.c_str()); });
    if (writing) {
        ImGui::SameLine();
        kit::TextDisabled("Saving version...");
    }
    kit::TextDisabled(kit::format("%zu versions, %s on disk. Saved and \"Before restore\" versions are kept; the newest 20 export versions are kept.",
                        g_versions.listed.size(), size_text(g_versions.bytes).c_str()));

    if (ImGui::BeginTable("##versions", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY)) {
        kit::TableSetupColumn(kit::label("Saved (UTC)"), ImGuiTableColumnFlags_WidthFixed, 150);
        kit::TableSetupColumn(kit::label("Label"));
        kit::TableSetupColumn(kit::label("What changed"));
        kit::TableSetupColumn(kit::label("Kind"), ImGuiTableColumnFlags_WidthFixed, 100);
        kit::TableSetupColumn(kit::label("Size"), ImGuiTableColumnFlags_WidthFixed, 70);
        kit::TableSetupColumn(kit::label("##restore"), ImGuiTableColumnFlags_WidthFixed, 130);
        ImGui::TableHeadersRow();
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(g_versions.listed.size()));
        while (clipper.Step()) {
            for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                const persist::VersionInfo& v = g_versions.listed[static_cast<std::size_t>(row)];
                ImGui::PushID(row);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                kit::TextUnformatted(kit::text(v.saved_utc.empty() ? "-" : v.saved_utc.c_str()));
                ImGui::TableNextColumn();
                kit::TextUnformatted(kit::text(v.label.c_str()));
                ImGui::TableNextColumn();
                kit::TextUnformatted(kit::text(v.note.c_str()));
                if (!v.note.empty()) kit::SetItemTooltip([&] { return kit::format("%s", v.note.c_str()); });
                ImGui::TableNextColumn();
                kit::TextUnformatted(kit::text(std::string(kind_noun(v.kind)).c_str()));
                ImGui::TableNextColumn();
                kit::TextUnformatted(kit::text(size_text(v.bytes).c_str()));
                ImGui::TableNextColumn();
                kit::BeginDisabled(writing || !why_not.empty(), "why.version.cannot_save");
                if (kit::Button("Restore", kit::Kind::Secondary, kit::Size::Sm)) g_versions.confirm = static_cast<std::size_t>(row);
                kit::EndDisabled();
                ImGui::SameLine();
                if (kit::Button("Note", kit::Kind::Secondary, kit::Size::Sm, "versions.note")) {
                    g_versions.note_for = v.file;
                    std::snprintf(g_versions.note, sizeof g_versions.note, "%s", v.note.c_str());
                    g_versions.note_opening = true;
                }
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }

    if (std::exchange(g_versions.note_opening, false)) ImGui::OpenPopup("Version note");
    if (kit::BeginPopupModal(kit::label("Version note"), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        kit::TextUnformatted("What changed in this version? Players see it in the package's changelog.");
        kit::InputTextMultiline(kit::label("##version_note"), g_versions.note, sizeof g_versions.note, ImVec2(px(420), px(110)));
        if (kit::Button("Save note", kit::Kind::Primary)) {
            const Status saved = persist::set_version_note(g_versions.note_for, g_versions.note);
            if (!saved.ok()) report_failure(s, saved.diagnostics(), "The note could not be saved.");
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (kit::Button("Cancel")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    if (g_versions.confirm && *g_versions.confirm < g_versions.listed.size()) {
        ImGui::OpenPopup("Restore version");
    }
    if (kit::BeginPopupModal(kit::label("Restore version"), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        if (!g_versions.confirm || *g_versions.confirm >= g_versions.listed.size()) {
            ImGui::CloseCurrentPopup();
        } else {
            const persist::VersionInfo chosen = g_versions.listed[*g_versions.confirm];
            kit::Text(kit::format("Restore \"%s\" (%s)?", chosen.label.c_str(), chosen.saved_utc.c_str()));
            kit::TextUnformatted("Your current work is kept first, as the version \"Before restore\".");
            if (kit::Button("Restore")) {
                ImGui::CloseCurrentPopup();
                restore(s, chosen);
            }
            ImGui::SameLine();
            if (kit::Button("Cancel")) {
                g_versions.confirm.reset();
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::EndPopup();
    }
    ImGui::End();
}

}  // namespace echo::shell
