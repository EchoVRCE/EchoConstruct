// A map as a small file of the user's changes: written from Export, built again by Open.
#include "changes_map.hpp"

#include <algorithm>
#include <chrono>
#include <cwctype>
#include <future>
#include <string>
#include <vector>

#include <echo/persistence/edit_ops.hpp>
#include <ui/app_jobs.hpp>
#include <ui/changes_file.hpp>
#include <ui/game_guard.hpp>
#include <ui/generated_content.hpp>
#include <ui/shell_layout.hpp>
#include <ui/user_templates.hpp>

#include "kit_imgui.hpp"
#include "opening_card.hpp"
#include "page_work.hpp"
#include "panels.hpp"
#include "play_export.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "wait_time.hpp"

namespace echo::shell {
namespace {
namespace fs = std::filesystem;

constexpr const char* kWaitKey = "small_file";

struct Writing {
    std::future<Result<ui::ChangesFileWritten>> running;
    std::chrono::steady_clock::time_point       since;
    fs::path                                    file;
    std::string                                 map;      // whose result this is
    bool                                        failed{};
    std::vector<std::string>                    lines;    // how it ended, then what stays on this PC
};
Writing g_writing;

// The base is built on a worker, where the editor's own edits (install_edit_ops) may not be used: they read the open map.
ui::EditOps base_ops() {
    ui::EditOps ops;
    ops.remove = [](const model::Document& doc, std::span<const ActorId> ids) { return persist::author_delete(doc, ids); };
    ops.duplicate = [](const model::Document& doc, std::span<const ActorId> ids) { return persist::author_duplicate(doc, ids, doc.export_name); };
    ops.add_template = [](const model::Document& doc, const persist::ActorTemplate& copy, const ui::Transform& at) { return persist::author_add(doc, copy, at, doc.export_name); };
    ops.reparent = [](const model::Document& doc, std::span<const ActorId> ids, ActorId parent) { return persist::author_reparent(doc, ids, parent); };
    ops.compound = [](std::vector<persist::AuthoredCommand> parts, std::string label) { return persist::author_compound(std::move(parts), std::move(label)); };
    return ops;
}

std::string why(std::span<const Diagnostic> diagnostics) {
    const auto found = std::ranges::find(diagnostics, Severity::Blocking, &Diagnostic::severity);
    return found != diagnostics.end() ? found->message : std::string(kNoReason);
}

std::string size_text(u64 bytes) { return bytes < 1024 * 1024 ? std::to_string((bytes + 1023) / 1024) + " KB" : std::to_string(bytes / (1024 * 1024)) + " MB"; }

double seconds_since(std::chrono::steady_clock::time_point then) { return std::chrono::duration<double>(std::chrono::steady_clock::now() - then).count(); }

// A folder nobody uses yet, named after the file.
fs::path new_folder_for(const fs::path& file) {
    const fs::path home = ui::new_maps_dir();
    const std::string name = path_utf8(file.stem());
    for (int n = 1;; ++n) {
        const fs::path  folder = home / path_from_utf8(n == 1 ? name : name + "_" + std::to_string(n));
        std::error_code ec;
        if (!fs::exists(fs::symlink_status(folder, ec))) return folder;
    }
}

}  // namespace

bool is_changes_map(const fs::path& file) {
    std::wstring type = file.extension().wstring();
    std::ranges::transform(type, type.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return type == path_from_utf8(ui::kChangesFileExtension).wstring();
}

std::optional<fs::path> build_changes_map(Shell& s, const fs::path& file) {
    if constexpr (!kChangesFiles) {
        error_message(s, "This version of EchoConstruct can't open small map files yet.");
        return std::nullopt;
    }
    const fs::path templates = ui::available_templates_dir();
    if (s.settings.corpus.empty() || templates.empty()) {
        error_message(s, "The map can't be built yet: EchoConstruct has not read your game files. Do that first, then open it again.");
        return std::nullopt;
    }
    const auto          cancel = std::make_shared<ui::OpeningCancel>();
    const ui::LocalGame here{s.settings.corpus, templates, s.session().names_shared(), base_ops(), ui::game_hashes_file(), cancel};
    const auto          built = std::make_shared<std::optional<Result<ui::ChangesFileOpened>>>();   // a cancelled opening outlives this call
    set_opening_name(path_utf8(file.stem()));
    const bool ended = run_behind_opening_card([built, here, file, folder = new_folder_for(file)] { built->emplace(ui::open_changes_file(file, folder, here)); },
                                               [&] { return cancel->cancel(); });
    if (!ended) {
        set_opening_name({});   // how long it ran says nothing about the next time
        hide_opening_card();
        message(s, "Opening was cancelled.");
        return std::nullopt;
    }
    const Result<ui::ChangesFileOpened>& opened = **built;
    if (!opened.has_value()) {
        hide_opening_card();
        error_message(s, why(opened.diagnostics()));
        return std::nullopt;
    }
    for (const Diagnostic& d : opened.value().notes) log(s, LogLevel::Info, d.message);
    return opened.value().project;
}

const char* why_no_changes_map(Shell& s) {
    if (g_writing.running.valid()) return "The small file is being made.";
    return s.session().project_path().empty() ? "Save the map first: the small file goes beside it." : nullptr;
}

void start_changes_map(Shell& s) {
    if (why_no_changes_map(s) != nullptr) return;
    (void)keep_page_work(s);   // what can't go in stays on its page, and the user has been told
    g_writing = {};
    g_writing.map = path_utf8(s.session().project_path());
    g_writing.file = fs::path(s.session().project_path()).replace_extension(path_from_utf8(ui::kChangesFileExtension));
    Result<ui::ChangesFileRequest> request = ui::changes_file_request(s.controller, base_ops(), ui::available_templates_dir());
    if (!request.has_value()) {
        g_writing.failed = true;
        g_writing.lines = {why(request.diagnostics())};
        return;
    }
    request.value().hash_cache = ui::game_hashes_file();
    g_writing.since = std::chrono::steady_clock::now();
    g_writing.running = ui::app_async([request = std::move(request.value()), file = g_writing.file]() mutable { return ui::write_changes_file(std::move(request), file); });
}

void tick_changes_map() {
    if (!g_writing.running.valid() || g_writing.running.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    const Result<ui::ChangesFileWritten> written = g_writing.running.get();
    g_writing.failed = !written.has_value();
    if (g_writing.failed) {
        g_writing.lines = {why(written.diagnostics())};
        return;
    }
    note_wait(kWaitKey, seconds_since(g_writing.since));
    g_writing.lines = {"The small file is " + path_utf8(g_writing.file.filename()) + " (" + size_text(written.value().bytes) + "), beside your map. Friends open it with Open. They need Echo VR too."};
    for (const Diagnostic& d : written.value().notes) g_writing.lines.push_back(d.message);
}

void draw_changes_map(Shell& s) {
    if (g_writing.map != path_utf8(s.session().project_path())) return;
    if (g_writing.running.valid()) return draw_wait("Making the small file", {.key = kWaitKey, .seconds = seconds_since(g_writing.since)});
    if (g_writing.lines.empty()) return;
    if (g_writing.failed) {
        kit::BeginBanner(kit::Tone::Error, ui::shown_text("The small file was not made. " + g_writing.lines.front()));
        kit::EndBanner();
        return;
    }
    ImGui::PushStyleColor(ImGuiCol_Text, tok::text_2);
    for (const std::string& line : g_writing.lines) kit::TextWrapped(kit::format("%s", line.c_str()));
    ImGui::PopStyleColor();
    if (kit::Button("Show in folder", kit::Kind::Secondary, kit::Size::Sm)) show_in_explorer(g_writing.file, true);
}

}  // namespace echo::shell
