#include "source_watch_ui.hpp"

#include <algorithm>
#include <cctype>
#include <deque>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <imgui.h>

#include <echo/importers/blend_bridge.hpp>
#include <echo/importers/source_watcher.hpp>
#include <ui/project_assets.hpp>
#include <ui/reimport_job.hpp>
#include <ui/source_watch.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>

#include "import_result.hpp"
#include "library_panel.hpp"
#include "shell.hpp"
#include "ui_kit.hpp"
#include "ui_mode.hpp"
#include "kit_imgui.hpp"
#include <ui/shell_layout.hpp>

namespace echo::shell {

namespace {

namespace fs = std::filesystem;

struct Chip {
    enum class Kind : u8 { Changed, Gone, ChangedWhileClosed };
    fs::path         file;
    std::vector<u64> ids;
    Kind             kind{Kind::Changed};
};

struct Watch {
    importers::RearmGate          gate;
    ui::SourceWatchKey            key{};
    bool                          noted{};
    std::vector<Chip>             chips;
    std::deque<u64>               queue;       // ids waiting for a reimport; a newer change replaces a queued one
    std::optional<ui::ReimportJob> job;
    u64                           job_id{};
    std::vector<ui::ReimportJob>  draining;    // finished or dropped, kept until the load thread returns
    std::set<fs::path>            unwatchable_told;   // one Info per folder per session
    u64                           changes_seen{};
};

Watch& watch() {
    static Watch w;   // the editor runs one Shell
    return w;
}

std::string file_label(const fs::path& file) { return echo::path_utf8(file.filename()); }

const ui::ImportSource* source_of(Shell& s, u64 id) { return ui::find_import_source(s.controller.import_sources(), id); }

void enqueue(Watch& w, u64 id) {
    if (w.job && w.job_id == id) {
        // The running one read the file before this change: run it again after.
        w.queue.erase(std::remove(w.queue.begin(), w.queue.end(), id), w.queue.end());
        w.queue.push_back(id);
        return;
    }
    if (std::find(w.queue.begin(), w.queue.end(), id) == w.queue.end()) w.queue.push_back(id);
}

void add_chip(Watch& w, Chip chip) {
    // One chip per file: two models from one file share it, and a later change replaces the earlier chip.
    const auto same = std::find_if(w.chips.begin(), w.chips.end(), [&](const Chip& c) { return c.file == chip.file; });
    if (same != w.chips.end()) {
        *same = std::move(chip);
    } else {
        w.chips.push_back(std::move(chip));
    }
}

// The map was opened: an "Always" model whose file changed while it was closed is offered, never reimported unasked.
void offer_changed_while_closed(Shell& s, Watch& w) {
    std::set<fs::path> not_read;
    for (const ui::ImportSource& source : s.controller.import_sources()) {
        std::error_code ec;
        if (const fs::path& named = source.origin.not_chosen; !named.empty()) {
            not_read.insert(named);
            continue;
        }
        if (new_layout() && !source.origin.blockout && !source.origin.file.empty() && !fs::exists(source.origin.file, ec)) {
            const auto same = std::ranges::find(w.chips, source.origin.file, &Chip::file);
            if (same != w.chips.end()) same->ids.push_back(ui::import_source_id(source.name));
            else add_chip(w, {source.origin.file, {ui::import_source_id(source.name)}, Chip::Kind::Gone});
            continue;
        }
        if (!source.auto_reimport) continue;
        const std::optional<ui::SourceStamp> now = ui::peek_source(source.origin.file);
        if (!now || (now->size == source.origin.stamp.size && now->write_time == source.origin.stamp.write_time)) continue;
        add_chip(w, {source.origin.file, {ui::import_source_id(source.name)}, Chip::Kind::ChangedWhileClosed});
    }
    if (!not_read.empty()) {
        log(s, LogLevel::Info, (not_read.size() == 1 ? std::string("1 model file") : std::to_string(not_read.size()) + " model files")
                                   + " this map was made from " + (not_read.size() == 1 ? "was" : "were")
                                   + " not looked for. The map has its own copies. To change a model, find its file in Library > Mine.");
    }
}

void take_changes(Shell& s, Watch& w) {
    std::vector<ui::SourceChange> changes = ui::take_source_changes();
    if (changes.empty()) return;
    ++w.changes_seen;
    std::vector<Chip> by_file;
    for (ui::SourceChange& change : changes) {
        if (change.import_source == 0) {
            if (w.unwatchable_told.insert(change.file).second) {
                log(s, LogLevel::Info,
                    "Changes to files in " + echo::path_utf8(change.file) + " can't be watched, so the map won't offer to "
                    "reimport them. After you change one, right-click its model in the Library and read the file again.");
            }
            continue;
        }
        if (source_of(s, change.import_source) == nullptr) continue;
        const auto chip = std::find_if(by_file.begin(), by_file.end(), [&](const Chip& c) { return c.file == change.file; });
        if (chip != by_file.end()) {
            chip->ids.push_back(change.import_source);
        } else {
            by_file.push_back({std::move(change.file), {change.import_source}, Chip::Kind::Changed});
        }
    }
    for (Chip& chip : by_file) {
        std::error_code ec;
        if (!fs::exists(chip.file, ec)) {
            chip.kind = Chip::Kind::Gone;
            add_chip(w, std::move(chip));
            continue;
        }
        const bool always = std::all_of(chip.ids.begin(), chip.ids.end(), [&](u64 id) {
            const ui::ImportSource* source = source_of(s, id);
            return source != nullptr && source->auto_reimport;
        });
        if (always) {
            log(s, LogLevel::Info, file_label(chip.file) + " changed; reimporting it (Always is on for this model).");
            for (const u64 id : chip.ids) enqueue(w, id);
            continue;
        }
        add_chip(w, std::move(chip));
    }
}

void finish_job(Shell& s, Watch& w) {
    using Step = ui::ReimportJob::Step;
    ui::ReimportJob& job = *w.job;
    const Step step = job.poll(s.controller);
    if (step == Step::Reading || step == Step::Unwrapping) return;
    switch (step) {
    case Step::Stale:
        log(s, LogLevel::Warning, "The reimport of " + job.name() + " was dropped: the map it started in was closed.");
        break;
    case Step::Unreadable:
        log(s, LogLevel::Warning, "Could not read " + file_label(job.origin().file) + "; " + job.name()
                                      + " keeps what it has. Save the file again and Reimport.");
        break;
    case Step::Unchanged:
        log(s, LogLevel::Info, file_label(job.origin().file) + " has the same content as before; " + job.name() + " is up to date.");
        break;
    case Step::Failed:
        for (const Diagnostic& d : job.status().diagnostics()) {
            if (d.severity == Severity::Blocking) log(s, LogLevel::Error, d.message);
        }
        log(s, LogLevel::Error, job.name() + " was not reimported; its placements are unchanged.");
        break;
    case Step::Applied:
        show_import_summary(s, w.job_id);
        break;
    default:
        break;
    }
    // A finished job may have restamped the record; the set is read again either way.
    note_import_sources_changed(s);
    ++w.changes_seen;
    if (!job.settled()) w.draining.push_back(std::move(job));
    w.job.reset();
}

void start_next(Shell& s, Watch& w) {
    while (!w.job && !w.queue.empty()) {
        const u64 id = w.queue.front();
        w.queue.pop_front();
        const ui::ImportSource* source = source_of(s, id);
        if (source == nullptr) continue;
        w.job.emplace(s.session(), *source, false);
        w.job_id = id;
    }
}

void draw_chip_rows(Shell& s, Watch& w) {
    std::optional<std::size_t> drop;
    for (std::size_t i = 0; i < w.chips.size(); ++i) {
        Chip& chip = w.chips[i];
        ImGui::PushID(static_cast<int>(i));
        const std::string name = file_label(chip.file);
        if (chip.kind == Chip::Kind::Gone) {
            kit::TextUnformatted(kit::text((name + " was removed or renamed; the map keeps its copy.").c_str()));
            ImGui::SameLine();
            if (kit::Button("Locate the file...", kit::Kind::Secondary, kit::Size::Sm)) {
                // Every model from this file moved with it: one question each.
                bool all = true;
                for (const u64 id : std::vector<u64>(chip.ids.begin(), chip.ids.end())) {
                    const ui::ImportSource* source = source_of(s, id);
                    if (source != nullptr && !locate_model(s, std::string(source->name))) all = false;
                }
                if (all) drop = i;
            }
            ImGui::SameLine();
            if (kit::Button("OK", kit::Kind::Secondary, kit::Size::Sm)) drop = i;
        } else {
            kit::TextUnformatted(kit::text((chip.kind == Chip::Kind::ChangedWhileClosed ? name + " changed while the map was closed."
                                                                              : name + " changed.").c_str()));
            ImGui::SameLine();
            if (kit::Button("Reimport", kit::Kind::Secondary, kit::Size::Sm)) {
                for (const u64 id : chip.ids) enqueue(w, id);
                drop = i;
            }
            ImGui::SameLine();
            if (kit::Button("Always for this model", kit::Kind::Secondary, kit::Size::Sm)) {
                for (const u64 id : chip.ids) {
                    if (const ui::ImportSource* source = source_of(s, id)) s.controller.set_import_auto_reimport(source->name, true);
                    enqueue(w, id);
                }
                log(s, LogLevel::Info, "From now on a change to " + name + " reimports it without asking. Saved with the map.");
                drop = i;
            }
            ImGui::SameLine();
            if (kit::Button("Ignore", kit::Kind::Secondary, kit::Size::Sm)) drop = i;
        }
        ImGui::PopID();
    }
    if (drop) w.chips.erase(w.chips.begin() + static_cast<std::ptrdiff_t>(*drop));
}

// The old layout's floating box. The new one says it once over the map and keeps the rows in Check map.
void draw_chips(Shell& s, Watch& w) {
    if (w.chips.empty()) return;
    const ImGuiViewport* view = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos({view->WorkPos.x + view->WorkSize.x - 16.f, view->WorkPos.y + view->WorkSize.y - 48.f},
                            ImGuiCond_Always, {1.f, 1.f});
    ImGui::SetNextWindowViewport(view->ID);
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize
                                        | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings
                                        | ImGuiWindowFlags_NoFocusOnAppearing;
    if (kit::Begin(kit::label("##source_changes"), nullptr, kFlags)) draw_chip_rows(s, w);
    ImGui::End();
}

void open_with(Shell& s, const fs::path& program, const fs::path& file) {
    const std::wstring args = L"--disable-autoexec \"" + file.wstring() + L"\"";   // for Blender: the file may be somebody else's
    const auto done = reinterpret_cast<INT_PTR>(
        program.empty() ? ShellExecuteW(nullptr, L"open", file.c_str(), nullptr, file.parent_path().c_str(), SW_SHOWNORMAL)
                        : ShellExecuteW(nullptr, L"open", program.c_str(), args.c_str(), file.parent_path().c_str(), SW_SHOWNORMAL));
    if (done <= 32) {
        log(s, LogLevel::Warning, "Windows could not open " + file_label(file)
                                      + ". Open it from your 3D app, then export over it to update the map.");
    }
}

}  // namespace

void tick_source_watch(Shell& s) {
    Watch& w = watch();
    const ui::SourceWatchKey key = ui::source_watch_key(s.controller);
    const bool reopened = key.session != w.key.session || key.document != w.key.document;
    if (w.gate.due({key.session, key.document, key.edits}, w.noted)) {
        if (key.session != w.key.session) {
            w.chips.clear();
            w.queue.clear();
            w.unwatchable_told.clear();
        }
        ui::watch_import_sources(s.controller);
        if (reopened) offer_changed_while_closed(s, w);
    }
    w.key = key;
    w.noted = false;
    const u64 changes_before = w.changes_seen;
    take_changes(s, w);
    if (new_layout() && !w.chips.empty() && (reopened || w.changes_seen != changes_before))
        message(s, file_label(w.chips.back().file) + " changed outside the editor.", "See it", [](Shell& sh) { open_window(sh, "check_map"); });
    std::erase_if(w.draining, [](const ui::ReimportJob& job) { return job.settled(); });
    if (w.job) finish_job(s, w);
    start_next(s, w);
    if (!new_layout()) draw_chips(s, w);
}

bool source_changes_waiting() { return !watch().chips.empty(); }
void draw_source_changes(Shell& s) { draw_chip_rows(s, watch()); }

void note_import_sources_changed(Shell&) { watch().noted = true; }

u64 source_changes_seen() { return watch().changes_seen; }

bool source_reimport_pending(u64 import_source) {
    const Watch& w = watch();
    return (w.job && w.job_id == import_source) || std::find(w.queue.begin(), w.queue.end(), import_source) != w.queue.end();
}

void draw_source_actions(Shell& s, u64 import_source) {
    const ui::ImportSource* source = source_of(s, import_source);
    if (source == nullptr) return;
    const fs::path& file = source->origin.file;
    if (!source->origin.not_chosen.empty()) {
        kit::TextDisabled(kit::format("%s was not read: you have not chosen it on this PC. The map has its own copy. Find the file in Library > Mine.",
                            file_label(source->origin.not_chosen).c_str()));
        return;
    }
    std::error_code ec;
    if (!fs::exists(file, ec)) {
        kit::TextDisabled(kit::format("%s was removed or renamed; the map keeps its copy. Find it again in Library > Mine.",
                            file_label(file).c_str()));
        return;
    }
    std::string ext = echo::path_utf8(file.extension());
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (ext == ".blend") {
        if (kit::Button("Edit in Blender")) {
            // Looked up on the click: it lists Program Files.
            if (const std::optional<fs::path> blender = importers::find_blender()) {
                open_with(s, *blender, file);
            } else {
                log(s, LogLevel::Warning, "Blender was not found on this PC. Install it, or set ECHO_BLENDER to blender.exe's "
                                          "location, then press Edit in Blender again.");
            }
        }
        ImGui::SameLine();
        kit::TextDisabled("Save in Blender and the map offers to reimport it.");
        return;
    }
    if (kit::Button("Open source file")) open_with(s, {}, file);
    ImGui::SameLine();
    kit::TextDisabled("Export over this file from your 3D app to update the map.");
}

void show_import_summary(Shell& s, u64 import_source) {
    const ui::LastReimport* last = ui::last_reimport(import_source);
    if (last == nullptr) return;
    importers::ImportedModel shape;
    shape.materials = last->materials;
    shape.part_submesh_materials = last->part_submesh_materials;
    const ImportResult result = summarize_import(last->name, last->materials, import_uses_default_material(shape), last->placed, {});
    for (const Diagnostic& d : last->placed.diagnostics()) {
        if (d.severity == Severity::Warning) log(s, LogLevel::Warning, d.message);
    }
    const bool short_of_look = result.no_family != 0 || result.texture_missing != 0;
    std::string line = result.line;
    if (line.starts_with("Imported")) line.replace(0, 8, "Reimported");
    log(s, short_of_look ? LogLevel::Warning : LogLevel::Success, line);
}

}  // namespace echo::shell
