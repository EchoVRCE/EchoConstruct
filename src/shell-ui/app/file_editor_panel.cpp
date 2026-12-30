// E5 + F3 (FW-FILES, design 2.3): the File Editor panel. A JSON file a level loads opens in a Form of labelled fields
// or as text; invalid text cannot be saved. Saved files are project edits (ui/file_edits.hpp) that export ships
// instead of the game's copy. The binary tables with no card of their own open read-only in a Viewer.
#include <ui/app_jobs.hpp>
#include <ui/file_edits.hpp>
#include <ui/file_formats.hpp>

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <array>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <future>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <echo/persistence/project.hpp>
#include <imgui.h>
#include <ui/session.hpp>
#include <ui/shell_layout.hpp>

#include "commands.hpp"
#include "file_editor_api.hpp"
#include "page_work.hpp"
#include "panels.hpp"
#include "selftest_registry.hpp"
#include "shell.hpp"
#include "ui_mode.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "viewport_tools.hpp"

namespace echo::shell {
namespace {

namespace files = ui::files;
using Rows = std::vector<files::FieldRow>;

constexpr std::size_t kMainThreadRowsBytes = 256 * 1024;

struct ClickProbe {
    ImVec2      form{}, text{}, save{}, last_valid{}, bool_row{};
    std::string bool_path;
    bool        bool_drawn{};
};

constexpr const char* kNoKnownRange = "no known range";

struct FileEditorState {
    std::optional<u64>               request;
    FileView                         request_view{FileView::Form};
    bool                             request_explicit{};
    std::optional<files::ViewerFile> request_viewer;
    bool                             loaded{};
    u64                              hash{};
    std::string                      title;
    std::string                      source_path;
    std::optional<std::string>       stock_body;   // with LF line ends; unset when the level files lack the file
    bool                             crlf{};       // the file's own line ends, restored on Save
    std::string                      text;
    std::string                      last_valid;
    bool                             text_dirty{};
    bool                             long_lines_checked{};
    std::string                      refusal;
    std::string                      save_refusal;
    std::string                      form_refusal;
    ui::JsonCheck                    check;        // where the text breaks, for the error line
    bool                             text_valid{}; // check_file_text, the gate Save itself runs
    std::string                      text_problem;
    std::string                      error_line;
    bool                             check_stale{true};
    FileView                         view{FileView::Text};
    Rows                             rows;
    std::string                      rows_error;
    bool                             rows_stale{true};
    std::future<Result<Rows>>        rows_job;
    std::string                      edit_path;
    std::string                      edit_buffer;
    std::optional<files::ViewerFile> viewer;
    u64                              generation_seen{~u64{0}};
    u64                              revision_seen{~u64{0}};
    std::vector<u64>                 level_files;
    std::vector<files::ViewerFile>   viewer_files;
    std::map<u64, std::string>       titles;
    u64                              level_files_at{~u64{0}};
    bool                             schema_tried{};
    std::string                      schema_error;
    ClickProbe                       probe;
};

FileEditorState& state() {
    static FileEditorState st;
    return st;
}

std::string to_lf(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') continue;
        out += text[i];
    }
    return out;
}

std::string to_crlf(std::string_view text) {
    std::string out;
    out.reserve(text.size() + text.size() / 32);
    for (const char c : text) {
        if (c == '\n') out += '\r';
        out += c;
    }
    return out;
}

ImVec2 item_center() {
    const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    return ImVec2((a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f);
}

std::string first_message(std::span<const Diagnostic> diags) { return diags.empty() ? std::string("refused") : diags.front().message; }

const ui::FileEdit* edit_of(Shell& s, u64 hash) {
    const ui::FileEdits& edits = s.session().file_edits();
    const auto it = edits.find(hash);
    return it == edits.end() ? nullptr : &it->second;
}

void load_schema_once() {
    FileEditorState& st = state();
    if (st.schema_tried) return;
    st.schema_tried = true;
    const Status loaded = files::load_json_schema(shipped_data_dir() / "data");
    if (!loaded.ok()) st.schema_error = first_message(loaded.diagnostics());
}

std::string_view stock_text(const FileEditorState& st) { return st.stock_body ? std::string_view(*st.stock_body) : std::string_view(); }

bool same_but_for_layout(const std::string& text, const std::string& saved) { return text == saved || text == ui::pretty_json(saved); }

void load(Shell& s, u64 hash, std::optional<FileView> view) {
    FileEditorState& st = state();
    st.loaded = true;
    st.viewer.reset();
    st.hash = hash;
    st.source_path.clear();
    st.stock_body.reset();
    st.crlf = false;
    st.text.clear();
    st.last_valid.clear();
    st.text_dirty = false;
    st.long_lines_checked = false;
    st.refusal.clear();
    st.save_refusal.clear();
    st.form_refusal.clear();
    st.check_stale = true;
    st.rows_stale = true;
    st.edit_path.clear();
    const std::string_view name = s.session().names().lookup(hash);
    st.title = files::json_file_title(s.session(), hash);

    Result<codecs::JsonResource> stock = ui::read_stock_json(s.session().corpus(), hash, name);
    std::string missing;
    if (stock.has_value()) {
        st.source_path = stock.value().source_path;
        st.crlf = stock.value().body.find("\r\n") != std::string::npos;
        st.stock_body = to_lf(stock.value().body);
    } else {
        for (const Diagnostic& d : stock.diagnostics()) missing += " " + d.message;
    }
    if (const ui::FileEdit* edited = edit_of(s, hash)) {
        if (!stock.has_value()) {
            st.source_path = edited->source_path;
            st.crlf = edited->body.find("\r\n") != std::string::npos;
        }
        st.text = to_lf(edited->body);
    } else if (st.stock_body) {
        st.text = *st.stock_body;
    } else {
        log(s, LogLevel::Info, "Can't open " + st.title + "." + missing);
        st.refusal = "The game has no text for this file, so there is nothing to change here.";
        return;
    }
    if (std::optional<std::string> reason = ui::unreadable_text(std::string_view(st.text))) {
        st.refusal = std::move(*reason);
        st.text.clear();
        return;
    }
    if (files::check_file_text(st.text, st.title).ok()) st.last_valid = st.text;
    st.view = view.value_or(FileView::Form);
    if (!view && st.text.size() <= kMainThreadRowsBytes) {
        // Form when the file has schema rows, else its text.
        Result<Rows> rows = files::json_rows(st.text, st.title, stock_text(st));
        const bool   schema = rows.has_value() && std::ranges::any_of(rows.value(), &files::FieldRow::from_schema);
        st.view = schema ? FileView::Form : FileView::Text;
    }
}

void load_viewer(Shell& s, const files::ViewerFile& file) {
    FileEditorState& st = state();
    st.loaded = true;
    st.hash = file.resource;
    st.title = file.name;
    st.text.clear();
    st.text_dirty = false;
    st.refusal.clear();
    st.view = FileView::Viewer;
    st.viewer = file;
    st.rows_error.clear();
    st.rows.clear();
    st.rows_stale = false;
    Result<Rows> rows = files::viewer_rows(s.session().corpus(), file);
    if (rows.has_value()) {
        st.rows = std::move(rows.value());
    } else {
        st.rows_error = first_message(rows.diagnostics());
    }
}

// Through the controller, as a main-stack command: Ctrl+Z / Ctrl+Y and History reach it.
void commit(Shell& s, std::optional<ui::FileEdit> after, std::string label) {
    FileEditorState& st = state();
    const ui::FileEdit*         current = edit_of(s, st.hash);
    std::optional<ui::FileEdit> before = current != nullptr ? std::optional<ui::FileEdit>(*current) : std::nullopt;
    if (before == after) {
        st.text_dirty = false;
        return;
    }
    const u64 revision = s.session().file_edits_revision();
    s.controller.submit_command(ui::file_edit_command(s.session(), st.hash, std::move(before), std::move(after), label), label);
    if (s.session().file_edits_revision() == revision) return;
    st.text_dirty = false;
    st.revision_seen = s.session().file_edits_revision();
}

void save_text(Shell& s, std::string label) {
    FileEditorState& st = state();
    if (const Status ok = files::check_file_text(st.text, st.title); !ok.ok()) {
        st.save_refusal = first_message(ok.diagnostics());
        return;
    }
    st.save_refusal.clear();
    st.last_valid = st.text;
    st.rows_stale = true;
    if (st.stock_body && same_but_for_layout(st.text, *st.stock_body)) {
        commit(s, std::nullopt, label + " (the game's copy)");
        return;
    }
    commit(s, ui::FileEdit{st.source_path, st.crlf ? to_crlf(st.text) : st.text}, std::move(label));
}

void revert_to_stock(Shell& s) {
    FileEditorState& st = state();
    commit(s, std::nullopt, "Revert " + st.title + " to stock");
    load(s, st.hash, st.view);
}

void form_edit(Shell& s, const files::FieldRow& row, std::string_view value) {
    FileEditorState&    st = state();
    Result<std::string> edited = files::set_field(st.text, st.title, row.path, value, stock_text(st));
    if (!edited.has_value()) {
        st.form_refusal = first_message(edited.diagnostics());
        return;
    }
    st.form_refusal.clear();
    st.text = std::move(edited.value());
    st.text_dirty = true;
    st.check_stale = true;
    save_text(s, "Set " + row.label + " in " + st.title);
}

void recheck() {
    FileEditorState& st = state();
    if (!st.check_stale) return;
    st.check_stale = false;
    const Status text = files::check_file_text(st.text, st.title);
    st.text_valid = text.ok();
    st.text_problem = text.ok() ? std::string() : first_message(text.diagnostics());
    st.error_line.clear();
    if (st.text_valid) return;
    st.check = ui::check_json(st.text);
    if (st.check.ok) return;
    std::size_t start = 0;
    for (int line = 1; line < st.check.line && start != std::string::npos; ++line) {
        start = st.text.find('\n', start);
        if (start != std::string::npos) ++start;
    }
    if (start == std::string::npos) return;
    const std::size_t end = st.text.find('\n', start);
    st.error_line = st.text.substr(start, std::min<std::size_t>(end == std::string::npos ? st.text.size() - start : end - start, 160));
}

// Rows of a small file are built at once; a large one's on a worker, so typing never waits on them.
void refresh_rows() {
    FileEditorState& st = state();
    if (st.rows_job.valid()) {
        if (st.rows_job.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        Result<Rows> rows = st.rows_job.get();
        st.rows_error = rows.has_value() ? std::string() : first_message(rows.diagnostics());
        st.rows = rows.has_value() ? std::move(rows.value()) : Rows{};
    }
    if (!st.rows_stale) return;
    st.rows_stale = false;
    if (st.text.size() > kMainThreadRowsBytes) {
        st.rows_job = ui::app_async([text = st.text, name = st.title, stock = std::string(stock_text(st))] {
            return files::json_rows(text, name, stock);
        });
        return;
    }
    Result<Rows> rows = files::json_rows(st.text, st.title, stock_text(st));
    st.rows_error = rows.has_value() ? std::string() : first_message(rows.diagnostics());
    st.rows = rows.has_value() ? std::move(rows.value()) : Rows{};
}

int resize_text(ImGuiInputTextCallbackData* data) {
    if (data->EventFlag == ImGuiInputTextFlags_CallbackResize) {
        auto* text = static_cast<std::string*>(data->UserData);
        text->resize(static_cast<std::size_t>(data->BufTextLen));
        data->Buf = text->data();
    }
    return 0;
}

std::string symbol_name(Shell& s, u64 v) {
    if (v == 0 || v == ~u64{0}) return "none";
    const std::string_view known = s.session().names().lookup(v);
    return known.empty() ? std::string("unnamed") : std::string(known);
}

bool is_number(const files::FieldRow& row) {
    return row.kind == files::FieldRow::Kind::Int || row.kind == files::FieldRow::Kind::Real;
}

std::string range_tip(const files::FieldRow& row) {
    std::string tip = row.tooltip;
    if (const std::string range = files::range_text(row); is_number(row) && !range.empty()) {
        tip += (tip.empty() ? "" : "\n") + std::string("Range: ") + range + ".";
    } else if (is_number(row)) {
        tip += (tip.empty() ? "" : "\n") + std::string(kNoKnownRange) + ": any number is taken, and it must still be a " +
               (row.kind == files::FieldRow::Kind::Int ? "whole number." : "number.");
    }
    if (!row.from_schema) tip += (tip.empty() ? "" : "\n") + std::string("This is the file's own name for it.");
    if (!row.note.empty()) tip += (tip.empty() ? "" : "\n") + row.note;
    return tip;
}

void draw_value(Shell& s, const files::FieldRow& row, bool editable) {
    FileEditorState& st = state();
    if (row.kind == files::FieldRow::Kind::Symbol) {
        kit::TextUnformatted(kit::text(symbol_name(s, row.symbol).c_str()));
        return;
    }
    if (!editable || row.read_only) {
        kit::TextDisabled(kit::format("%s", row.value.c_str()));
        return;
    }
    if (row.kind == files::FieldRow::Kind::Bool) {
        bool on = row.value == "true";
        if (kit::Checkbox(kit::label("##v"), &on)) form_edit(s, row, on ? "true" : "false");
        if (st.probe.bool_path == row.path) {
            st.probe.bool_row = item_center();
            st.probe.bool_drawn = true;
        }
        return;
    }
    // The buffer is the row's own only while it is being edited; ImGui reads it on activation. It grows as typed, so a
    // long value round-trips whole.
    const bool   mine = st.edit_path == row.path;
    std::string  shown = mine ? std::string() : row.value;
    std::string& buffer = mine ? st.edit_buffer : shown;
    ImGui::SetNextItemWidth(-FLT_MIN);
    kit::InputText(kit::label("##v"), buffer.data(), buffer.capacity() + 1, ImGuiInputTextFlags_CallbackResize, resize_text, &buffer);
    if (ImGui::IsItemActivated()) {
        st.edit_path = row.path;
        if (!mine) st.edit_buffer = std::move(shown);
    }
    if (ImGui::IsItemDeactivatedAfterEdit() && mine) {
        const std::string value = st.edit_buffer;
        st.edit_path.clear();
        form_edit(s, row, value);
    } else if (ImGui::IsItemDeactivated() && mine) {
        st.edit_path.clear();
    }
}

void draw_rows(Shell& s, bool editable) {
    FileEditorState& st = state();
    if (!st.rows_error.empty()) {
        kit::BeginBanner(kit::Tone::Error, ui::shown_text(st.rows_error.c_str()));
        kit::EndBanner();
        return;
    }
    if (st.rows_job.valid()) {
        kit::TextDisabled("Reading the fields...");
        return;
    }
    if (st.rows.empty()) {
        kit::EmptyState(nullptr, nullptr, "This file holds no values.");
        return;
    }
    const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable;
    if (!ImGui::BeginTable("##file_rows", 3, flags, ImVec2(-FLT_MIN, -FLT_MIN))) return;
    ImGui::TableSetupScrollFreeze(0, 1);
    kit::TableSetupColumn(kit::label("Field"), ImGuiTableColumnFlags_WidthStretch, 0.55f);
    kit::TableSetupColumn(kit::label("Value"), ImGuiTableColumnFlags_WidthStretch, 0.3f);
    kit::TableSetupColumn(kit::label("Unit"), ImGuiTableColumnFlags_WidthStretch, 0.15f);
    ImGui::TableHeadersRow();
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(st.rows.size()));
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const files::FieldRow row = st.rows[static_cast<std::size_t>(i)];   // a copy: an edit replaces st.rows
            ImGui::PushID(i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (row.from_schema) {
                kit::TextUnformatted(kit::text(row.label.c_str()));
            } else {
                kit::TextDisabled(kit::format("%s", row.label.c_str()));
            }
            if (const std::string tip = range_tip(row); !tip.empty() && ImGui::IsItemHovered()) kit::SetTooltip(kit::format("%s", tip.c_str()));
            ImGui::TableNextColumn();
            draw_value(s, row, editable);
            ImGui::TableNextColumn();
            if (is_number(row) && !row.min_known && !row.max_known) {
                kit::TextDisabled(kit::format("%s%s%s", row.unit.c_str(), row.unit.empty() ? "" : ", ", kNoKnownRange));
            } else {
                kit::TextDisabled(kit::format("%s", row.unit.c_str()));
            }
            ImGui::PopID();
        }
    }
    ImGui::EndTable();
}

const std::string& title_of(Shell& s, u64 hash) {
    FileEditorState& st = state();
    auto             it = st.titles.find(hash);
    if (it == st.titles.end()) it = st.titles.emplace(hash, files::json_file_title(s.session(), hash)).first;
    return it->second;
}

void file_row(Shell& s, u64 hash) {
    ImGui::PushID(static_cast<int>(hash ^ (hash >> 32)));
    if (kit::Button("Edit file", kit::Kind::Tertiary, kit::Size::Sm)) {
        state().request = hash;
        state().request_explicit = false;
    }
    ImGui::SameLine();
    kit::TextUnformatted(kit::text(title_of(s, hash).c_str()));
    ImGui::PopID();
}

void viewer_row(const files::ViewerFile& file, int index) {
    ImGui::PushID(index);
    if (kit::Button("View", kit::Kind::Tertiary, kit::Size::Sm)) state().request_viewer = file;
    ImGui::SameLine();
    kit::Text(kit::format("%s", file.name.c_str()));
    ImGui::PopID();
}

// Re-read only when the document changes.
void refresh_level_files(Shell& s) {
    FileEditorState&  st = state();
    const u64 content = s.controller.content_revision();
    if (content == st.level_files_at) return;
    st.level_files_at = content;
    st.level_files = files::level_json_files(s.session());
    st.viewer_files = files::viewer_files(s.session());
    st.titles.clear();
}

void take_request(Shell& s) {
    FileEditorState& st = state();
    if (!st.request && !st.request_viewer) return;
    if (st.request && st.loaded && !st.viewer && *st.request == st.hash) {
        if (st.request_explicit) st.view = st.request_view;
        st.request.reset();
        return;
    }
    if (st.loaded && st.text_dirty) {
        kit::TextWrapped(kit::format("'%s' has changes you have not saved.", st.title.c_str()));
        if (kit::Button("Discard them and open the other file", kit::Kind::Danger)) st.text_dirty = false;
        ImGui::SameLine();
        if (kit::Button("Keep editing")) {
            st.request.reset();
            st.request_viewer.reset();
        }
        ImGui::Separator();
        if (st.text_dirty) return;
    }
    if (st.request_viewer) {
        load_viewer(s, *st.request_viewer);
    } else {
        load(s, *st.request, st.request_explicit ? std::optional<FileView>(st.request_view) : std::nullopt);
    }
    st.request.reset();
    st.request_viewer.reset();
    ImGui::SetWindowFocus();
}

void draw_viewer(Shell& s) {
    FileEditorState& st = state();
    kit::TextUnformatted(kit::text(st.title.c_str()));
    ImGui::SameLine();
    kit::TextDisabled(kit::format("(%.*s, read-only: the editor shows this table and never writes it)", static_cast<int>(st.viewer->format->title.size()),
                        st.viewer->format->title.data()));
    ImGui::SameLine();
    if (kit::Button("Close")) {
        st.loaded = false;
        st.viewer.reset();
        return;
    }
    draw_rows(s, false);
}

void draw_switch(bool can_form) {
    FileEditorState& st = state();
    const char*      no_form = !st.text_valid     ? "Fix the JSON first."
                               : st.text_dirty    ? "Save the text first: the form edits the saved file."
                               : !can_form        ? "This file holds no values."
                                                  : nullptr;
    if (kit::Button("Form", st.view == FileView::Form ? kit::Kind::Primary : kit::Kind::Secondary, kit::Size::Sm, nullptr, ui::shown_text(no_form))) st.view = FileView::Form;
    st.probe.form = item_center();
    ImGui::SameLine();
    if (kit::Button("Text", st.view == FileView::Text ? kit::Kind::Primary : kit::Kind::Secondary, kit::Size::Sm)) st.view = FileView::Text;
    st.probe.text = item_center();
}

// The save question was about this text when another map opened, so it must never reach the new one.
void drop_other_maps_file(Shell& s) {
    FileEditorState& st = state();
    if (std::exchange(st.generation_seen, s.session().generation()) == s.session().generation()) return;
    st.loaded = false;
    st.viewer.reset();
    st.text_dirty = false;
}

// Before anything opens or draws a file: another map or an undo replaces what the page shows.
void follow_map(Shell& s) {
    FileEditorState& st = state();
    load_schema_once();
    drop_other_maps_file(s);
    // An undo, redo or reopen changed the saved text: show it, unless the box holds unsaved typing.
    if (const u64 revision = s.session().file_edits_revision(); revision != st.revision_seen) {
        st.revision_seen = revision;
        if (st.loaded && !st.viewer && !st.text_dirty) load(s, st.hash, st.view);
    }
}

// How the text is laid out is no change to the file.
void pretty_print() {
    FileEditorState& st = state();
    st.text = ui::pretty_json(st.text);
    st.check_stale = true;
}

// The game keeps many files as one endless line. Once per opened file, so typing is never laid out anew.
void tidy_long_lines() {
    constexpr std::size_t kLongLine = 240;
    FileEditorState&      st = state();
    if (st.long_lines_checked || st.text_dirty || !st.text_valid) return;
    st.long_lines_checked = true;
    for (std::size_t at = 0; at < st.text.size();) {
        const std::size_t end = std::min(st.text.find('\n', at), st.text.size());
        if (end - at > kLongLine) return pretty_print();
        at = end + 1;
    }
}

void back_to_last_valid(const ui::FileEdit* edited) {
    FileEditorState& st = state();
    st.text = st.last_valid;
    st.text_dirty = edited ? !same_but_for_layout(st.text, to_lf(edited->body)) : !(st.stock_body && same_but_for_layout(st.text, *st.stock_body));
    st.check_stale = true;
}

void draw_text_box() {
    FileEditorState&          st = state();
    const ImGuiInputTextFlags flags = ImGuiInputTextFlags_CallbackResize | ImGuiInputTextFlags_AllowTabInput;
    if (kit::InputTextMultiline(kit::label("##file_text"), st.text.data(), st.text.capacity() + 1, ImVec2(-FLT_MIN, -FLT_MIN), flags,
                                  resize_text, &st.text)) {
        st.text_dirty = true;
        st.check_stale = true;
        st.save_refusal.clear();
    }
}

void draw_file_editor(Shell& s) {
    FileEditorState& st = state();
    follow_map(s);
    if (!s.session().is_open()) {
        kit::TextDisabled("Open a level or project to edit its files.");
        return;
    }
    if (!st.schema_error.empty()) {
        kit::BeginBanner(kit::Tone::Warn, ui::shown_text(("The field table did not load, so forms show key paths only: " + st.schema_error).c_str()));
        kit::EndBanner();
    }
    refresh_level_files(s);
    take_request(s);
    if (!st.loaded) {
        kit::TextWrapped("Press \"Edit file\" beside a file a component names (the Rules files card lists the level's rules "
                           "files; the JSON settings files are listed below) to open it here. Saved files ship with the "
                           "exported map in place of the game's copy.");
        if (st.level_files.empty() && st.viewer_files.empty())
            kit::EmptyState(nullptr, "No files to open", "This level loads no JSON settings files and carries no read-only tables.");
        if (!st.level_files.empty()) {
            kit::SubHeading("JSON files this level loads");
            for (const u64 hash : st.level_files) file_row(s, hash);
        }
        if (!st.viewer_files.empty()) {
            kit::SubHeading("Read-only tables this level carries");
            for (std::size_t i = 0; i < st.viewer_files.size(); ++i) viewer_row(st.viewer_files[i], static_cast<int>(i));
        }
        return;
    }
    if (st.viewer) {
        draw_viewer(s);
        return;
    }

    const ui::FileEdit* edited = edit_of(s, st.hash);
    kit::TextUnformatted(kit::text(st.title.c_str()));
    ImGui::SameLine();
    kit::TextDisabled(kit::format(edited != nullptr ? "(edited: the exported map ships this text)" : "(the game's copy)"));
    if (st.text_dirty) {
        ImGui::SameLine();
        kit::Chip("unsaved", kit::Tone::Warn);
    }
    if (!st.refusal.empty()) {
        kit::TextWrapped(kit::format("%s", st.refusal.c_str()));
        if (edited != nullptr && (st.stock_body ? kit::Button("Revert to stock", kit::Kind::Danger) : kit::Button("Drop the edit", kit::Kind::Danger))) {
            revert_to_stock(s);
        }
        return;
    }

    recheck();
    if (st.text_valid && !st.text_dirty) refresh_rows();
    if (st.view == FileView::Form && (!st.text_valid || st.text_dirty)) st.view = FileView::Text;
    draw_switch(!st.rows.empty() || st.rows_job.valid());
    ImGui::SameLine();
    const char* where = st.text_problem.c_str();
    if (kit::Button("Save", kit::Kind::Primary, kit::Size::Md, nullptr, ui::shown_text(st.text_valid ? nullptr : where))) save_text(s, "Save " + st.title);
    st.probe.save = item_center();
    if (ImGui::IsItemHovered() && st.text_valid) {
        kit::SetTooltip("Keeps this text as the project's copy of the file; Save Project writes it to disk. For a rules "
                          "file, values set in Level are written over this text at export.");
    }
    ImGui::SameLine();
    const char* no_revert = !st.stock_body                         ? "The level files have no stock copy of this file."
                            : edited == nullptr && !st.text_dirty ? "This is already the game's copy."
                                                                  : nullptr;
    if (kit::Button("Revert to stock", kit::Kind::Danger, kit::Size::Md, nullptr, ui::shown_text(no_revert))) revert_to_stock(s);
    ImGui::SameLine();
    if (kit::Button("Pretty-print", kit::Kind::Secondary, kit::Size::Md, nullptr, ui::shown_text(st.text_valid ? nullptr : "Fix the JSON first."))) pretty_print();
    ImGui::SameLine();
    if (kit::Button("Close")) {
        if (st.text_dirty) {
            ImGui::OpenPopup("Discard unsaved text?");
        } else {
            st.loaded = false;
        }
    }
    if (ImGui::BeginPopup("Discard unsaved text?")) {
        kit::TextUnformatted("The text has changes you have not saved.");
        if (kit::Button("Discard", kit::Kind::Danger)) {
            st.loaded = false;
            st.text_dirty = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (kit::Button("Keep editing")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    if (!st.loaded) return;

    if (!st.text_valid) {
        kit::BeginBanner(kit::Tone::Error, ui::shown_text(where));
        kit::EndBanner();
        if (!st.error_line.empty()) kit::TextDisabled(kit::format("%s", st.error_line.c_str()));
        kit::TextWrapped("Invalid text cannot be saved. Fix it, or go back to the last text that was valid.");
        if (kit::Button("Go back to before the mistake", kit::Kind::Secondary, kit::Size::Md, nullptr,
                        ui::shown_text(st.last_valid.empty() ? "This file has not been valid JSON since it opened." : nullptr))) back_to_last_valid(edited);
        st.probe.last_valid = item_center();
    } else {
        st.last_valid = st.text;
    }
    for (const std::string* why : {&st.save_refusal, &st.form_refusal}) {
        if (why->empty()) continue;
        kit::BeginBanner(kit::Tone::Error, ui::shown_text(why->c_str()));
        kit::EndBanner();
    }
    if (st.view == FileView::Form) {
        draw_rows(s, true);
        return;
    }
    draw_text_box();
}

// ---- The Game file page. One file is worked on at a time: opening another asks about unsaved text first.

constexpr const char* kPage = "gamefile";

std::optional<u64> g_open_next;   // asked for by a card that has no Shell; the first page or menu frame opens it

const char* no_file(const Shell&) { return state().loaded && state().refusal.empty() ? nullptr : "This file can't be shown."; }

const char* cannot_change(const Shell& s) {
    if (const char* why = no_file(s)) return why;
    return state().viewer ? "This file can only be looked at." : nullptr;
}

const char* cannot_save(const Shell& s) {
    if (const char* why = cannot_change(s)) return why;
    recheck();
    if (!state().text_valid) return "The text has a mistake. The line under it says where.";
    return state().text_dirty ? nullptr : "Everything is saved.";
}

const char* cannot_revert(const Shell& s) {
    if (state().loaded && state().viewer) return "This file can only be looked at.";
    const bool edited = s.controller.session().file_edits().contains(state().hash);
    return state().loaded && (edited || state().text_dirty) ? nullptr : "This is already the game's own file.";
}

const char* cannot_tidy(const Shell& s) {
    if (const char* why = cannot_change(s)) return why;
    recheck();
    return state().text_valid ? nullptr : "The text has a mistake. The line under it says where.";
}

void ask_revert(Shell& s) {
    AskSpec question;
    question.title = "Go back to the game's own file?";
    question.text = "This drops your changes to " + state().title + ".";
    question.yes = "Go back";
    question.danger = true;
    question.on_yes = [hash = state().hash](Shell& shell, const std::string&) {
        if (state().hash == hash) revert_to_stock(shell);
    };
    ask(s, std::move(question));
}

void check_file(Shell& s) {
    FileEditorState& st = state();
    st.check_stale = true;
    recheck();
    message(s, st.text_valid ? std::string("No mistakes in this file.") : st.text_problem);
}

// True when the page in front may drop its text; otherwise asks, and `then` runs if the user says so.
bool may_drop_text(Shell& s, std::function<void(Shell&)> then) {
    if (!state().loaded || !state().text_dirty) return true;
    AskSpec question;
    question.title = "Save your changes to " + state().title + "?";
    question.text = state().text_valid ? "They are lost if you don't." : "The text has a mistake, so it can't be saved. Your changes are lost if you go on.";
    question.yes = state().text_valid ? "Save" : "Keep editing";
    question.no = "Don't save";
    question.on_yes = [then](Shell& shell, const std::string&) {
        if (!state().text_valid) return;
        save_text(shell, "Save " + state().title);
        if (!state().text_dirty) then(shell);
    };
    question.on_no = [then](Shell& shell) {
        state().text_dirty = false;
        then(shell);
    };
    ask(s, std::move(question));
    return false;
}

bool text_waits(Shell& s) {
    drop_other_maps_file(s);
    return state().loaded && state().text_dirty;
}

std::string keep_text(Shell& s) {
    save_text(s, "Save " + state().title);
    if (!state().text_dirty) return {};
    if (state().save_refusal.empty()) return "The map can't be changed right now, so your text in " + state().title + " isn't saved yet.";
    return "Your text in " + state().title + " has a mistake, so it isn't in the map yet. Correct it, or press Revert on its page.";
}

const PageWorkRegistration kTypedText{{.waiting = text_waits, .keep = keep_text}};

void open_page(Shell& s, u64 hash, std::optional<FileView> view) {
    follow_map(s);
    if (state().loaded && state().hash == hash) {
        if (view && !state().viewer) state().view = *view;
        return open_workspace(s, kPage, hash);
    }
    if (!may_drop_text(s, [hash, view](Shell& shell) { open_page(shell, hash, view); })) return;
    if (state().loaded) close_workspace(s, kPage, state().hash);
    refresh_level_files(s);
    const auto viewer = std::ranges::find(state().viewer_files, hash, &files::ViewerFile::resource);
    if (viewer != state().viewer_files.end()) load_viewer(s, files::ViewerFile(*viewer));
    else load(s, hash, view);
    open_workspace(s, kPage, hash);
}

bool page_row(Shell& s, u64 hash, const std::string& name, const char* icon) {
    const bool        front = state().loaded && state().hash == hash;
    const std::string label = std::string(icon) + "  " + name + (edit_of(s, hash) != nullptr ? " (changed)" : "") + "###file";
    ImGui::PushID(reinterpret_cast<void*>(static_cast<std::uintptr_t>(hash)));
    const bool picked = kit::Selectable(kit::label(label.c_str()), front);
    ImGui::PopID();
    return picked;
}

void draw_page_left(Shell& s, u64) {
    follow_map(s);
    refresh_level_files(s);
    FileEditorState&   st = state();
    std::optional<u64> go;
    kit::SubHeading("Files you can change");
    if (st.level_files.empty()) kit::TextWrapped("This map uses none.");
    for (const u64 hash : st.level_files) {
        if (page_row(s, hash, title_of(s, hash), ICON_LC_FILE_CODE)) go = hash;
    }
    if (!st.viewer_files.empty()) {
        kit::SubHeading("Files you can only look at");
        for (const files::ViewerFile& file : st.viewer_files) {
            if (page_row(s, file.resource, file.name, ICON_LC_FILE)) go = file.resource;
        }
    }
    if (go) open_page(s, *go, std::nullopt);
}

void draw_page_centre(Shell& s, u64) {
    FileEditorState& st = state();
    if (!st.loaded) return;
    if (st.viewer) return draw_rows(s, false);
    if (!st.refusal.empty()) {
        kit::EmptyState(ICON_LC_FILE_CODE, "This file can't be shown", ui::shown_text(st.refusal.c_str()));
        return;
    }
    recheck();
    if (st.view == FileView::Form && (!st.text_valid || st.text_dirty)) st.view = FileView::Text;
    if (st.view == FileView::Text) tidy_long_lines();
    if (st.text_valid) st.last_valid = st.text;
    if (st.text_valid && !st.text_dirty) refresh_rows();

    const float line = ImGui::GetFrameHeightWithSpacing() * (st.text_valid ? 1.f : 2.f);
    ImGui::BeginChild("file", ImVec2(0, -line));
    if (st.view == FileView::Form) draw_rows(s, true);
    else draw_text_box();
    ImGui::EndChild();
    if (!st.text_valid) {
        kit::TextColored(to_vec4(tok::warn), kit::format("%s", st.text_problem.c_str()));
        if (!st.last_valid.empty() && kit::Button("Go back to before the mistake")) back_to_last_valid(edit_of(s, st.hash));
        return;
    }
    const std::string& why = st.save_refusal.empty() ? st.form_refusal : st.save_refusal;
    if (!why.empty()) kit::TextColored(to_vec4(tok::warn), kit::format("%s", why.c_str()));
    else kit::TextDisabled("No mistakes in this file");
}

void draw_page_details(Shell& s, u64) {
    FileEditorState& st = state();
    if (!st.loaded) return;
    kit::PageHeading(ui::shown_text(st.title.c_str()));
    if (st.viewer) {
        kit::TextWrapped(kit::format("%.*s. The editor shows it and never changes it.", static_cast<int>(st.viewer->format->title.size()), st.viewer->format->title.data()));
        return;
    }
    const bool edited = edit_of(s, st.hash) != nullptr;
    if (st.text_dirty) kit::TextWrapped("You have changes that aren't saved.");
    else if (edited) kit::TextWrapped("Your version. The exported map uses it.");
    else kit::TextWrapped("The game's own file. Once you change it, the exported map uses your version.");
    if (!st.refusal.empty()) return;
    static const std::array<ui::UserText, 2> kViews{"Fields", "Text"};
    const bool fields_ready = st.text_valid && !st.text_dirty && (!st.rows.empty() || st.rows_job.valid());
    int        now = 0;
    if (!fields_ready) kit::BeginDisabled(true, "why.gamefile.fields");
    if (choice_field(kit::label("Show as"), kViews, st.view == FileView::Form ? 0 : 1, now)) st.view = now == 0 ? FileView::Form : FileView::Text;
    if (!fields_ready) kit::EndDisabled();
    if (!st.schema_error.empty()) {
        kit::TextWrapped("The list of field names didn't load, so fields show the file's own names.");
        if (kit::TreeNode(kit::label("Details"))) {
            kit::TextWrapped(kit::format("%s", st.schema_error.c_str()));
            ImGui::TreePop();
        }
    }
}

std::string page_title(Shell& s, u64 key) { return s.session().is_open() && state().loaded && state().hash == key ? state().title : std::string(); }

bool page_may_close(Shell& s, u64 key) {
    if (!may_drop_text(s, [key](Shell& shell) { close_workspace(shell, kPage, key); })) return false;
    state().loaded = false;
    state().viewer.reset();
    return true;
}

const WorkspaceRegistration kGameFilePage{{.id = kPage, .icon = ICON_LC_FILE_CODE, .bar = Bar::GameFile, .title = page_title, .left = draw_page_left,
                                           .centre = draw_page_centre, .details = draw_page_details, .may_close = page_may_close,
                                           .left_name = "Game files", .details_name = "About this file"}};
const ToolWindowRegistration kGameFileWindow{{.id = kPage, .title = "Game file", .icon = ICON_LC_FILE_CODE, .group = kToolsHidden, .size = {900, 640},
                                               .least = {480, 320}, .body = [](Shell& s) { draw_page_left(s, 0); }, .workspace = kPage}};
const BarRegistration kSave{{.id = "bar.gamefile.save", .bar = Bar::GameFile, .group = 0, .order = 1, .icon = ICON_LC_SAVE, .label = "Save",
                             .run = [](Shell& s) { save_text(s, "Save " + state().title); }, .unavailable = cannot_save}};
const BarRegistration kRevert{{.id = "bar.gamefile.revert", .bar = Bar::GameFile, .group = 0, .order = 2, .icon = ICON_LC_ROTATE_CCW, .label = "Revert",
                               .run = ask_revert, .unavailable = cannot_revert}};
const BarRegistration kCheck{{.id = "bar.gamefile.check", .bar = Bar::GameFile, .group = 1, .order = 1, .icon = ICON_LC_CIRCLE_CHECK, .label = "Check",
                              .run = check_file, .unavailable = cannot_change}};
const BarRegistration kTidy{{.id = "bar.gamefile.tidy", .bar = Bar::GameFile, .group = 1, .order = 2, .icon = ICON_LC_ALIGN_LEFT, .label = "Tidy up",
                             .run = [](Shell&) { pretty_print(); state().view = FileView::Text; }, .unavailable = cannot_tidy}};

void open_requested(u64 hash) {
    if (new_layout()) {
        g_open_next = hash;
        return;
    }
    state().request = hash;
    state().request_explicit = false;
    show_panel("FileEditor");
}

struct HandlerInstall {
    HandlerInstall() { ui::set_file_edit_handler(open_requested); }
};

const HandlerInstall    kHandlerInstall;
const PanelRegistration kFileEditorPanel{{
    .id = "FileEditor",
    .title = "File Editor",
    .icon = ICON_LC_FILE_CODE,
    .slot = DockSlot::Bottom,
    .order = 20,
    .body = draw_file_editor,
}};

// --selftest-fw-files (6.3): open a schema'd JSON file through open_in_file_editor in the Form view, click a
// true/false field, switch to Text by click, make the text invalid and click Save (refused), then click "Go back to
// before the mistake". `--files-mutant <m>` arms the matching ui::files must-fail.
struct Checks {
    int  failures = 0;
    void operator()(bool ok, const char* what, const std::string& detail = {}) {
        std::printf("  %s fw_files.%s%s%s\n", ok ? "PASS" : "FAIL", what, detail.empty() ? "" : ": ", detail.c_str());
        std::fflush(stdout);
        if (!ok) ++failures;
    }
};

bool frames(const SelftestArgs& args, int n) {
    for (int i = 0; i < n; ++i) {
        if (!args.frame()) return false;
    }
    return true;
}


bool g_test_paint = false;   // stands in for a large picture being painted
const PageWorkRegistration kTestPaint{{.waiting = [](Shell&) { return g_test_paint; }}};

// --selftest-page-text --level <level> --ui new: text typed on the Game file page is asked about when the editor closes
// and when another map opens, and a save waits for a picture without holding the window.
int run_page_text_selftest(Shell& s, const SelftestArgs& args) {
    Checks           check;
    FileEditorState& st = state();
    if (!s.session().is_open()) open_level(s, args.level);
    // The new layout opens a map on a worker and shows it some frames later.
    const auto opened_by = std::chrono::steady_clock::now() + std::chrono::minutes(2);
    while (!s.session().is_open() && std::chrono::steady_clock::now() < opened_by && args.frame()) {}
    const std::vector<u64> all = s.session().is_open() ? files::level_json_files(s.session()) : std::vector<u64>{};
    check(new_layout() && !all.empty(), "page.ready", "pass --ui new and a --level that uses a game file");
    if (check.failures != 0) return check.failures;
    const u64 file = all.front();
    open_page(s, file, FileView::Text);
    frames(args, 4);
    st.text += "\n";
    st.text_dirty = st.check_stale = true;

    ProjectPrompts        kept = project_prompts();
    int                   asked = 0;
    UnsavedChoice         answer = UnsavedChoice::Cancel;
    std::error_code       ec;
    const std::filesystem::path saved = std::filesystem::temp_directory_path(ec) / "echo_page_text.emk2";
    std::filesystem::remove(saved, ec);
    project_prompts().ask_unsaved = [&](const std::string&) { return ++asked, answer; };
    project_prompts().choose_file = [&](bool, const std::string&) { return saved; };

    request_exit(s);
    check(asked == 1 && !s.quit && !s.close_after_carry && st.text_dirty, "page.asked_on_close");
    const u64 map = s.session().generation();
    open_level(s, args.level);
    check(asked == 2 && s.session().generation() == map && st.text_dirty, "page.asked_on_map_switch");

    g_test_paint = true;
    answer = UnsavedChoice::Save;
    int went_on = 0;
    check(!resolve_unsaved(s, [&](Shell&) { ++went_on; }), "page.save_waits");
    const double until = ImGui::GetTime() + 5.0;
    while (!window_is_open("page_work") && ImGui::GetTime() < until && args.frame()) {}
    check(window_is_open("page_work") && went_on == 0 && !std::filesystem::exists(saved, ec), "page.says_what_it_waits_for");
    close_window(s);   // what its X and Esc do
    frames(args, 3);
    g_test_paint = false;
    frames(args, 3);
    check(went_on == 0 && !std::filesystem::exists(saved, ec) && st.text_dirty, "page.cancel_saves_nothing");

    g_test_paint = true;
    (void)resolve_unsaved(s, [&](Shell&) { ++went_on; });
    frames(args, 3);
    g_test_paint = false;
    frames(args, 3);
    const ui::FileEdit* edit = edit_of(s, file);
    check(went_on == 1 && std::filesystem::exists(saved, ec) && !st.text_dirty && edit != nullptr, "page.saved_with_the_text");

    project_prompts() = std::move(kept);
    std::filesystem::remove(saved, ec);
    return check.failures;
}

const SelftestRegistration kPageTextSelftest{"--selftest-page-text", run_page_text_selftest};

}  // namespace

void open_game_files(Shell& s) {
    if (!s.session().is_open()) return message(s, "Open a map first.");
    refresh_level_files(s);
    ChooseSpec spec;
    spec.title = "Game files this map uses";
    spec.empty = "This map uses no game files that can be opened.";
    for (const u64 hash : state().level_files) {
        spec.rows.push_back({.key = hash, .name = title_of(s, hash), .where = edit_of(s, hash) != nullptr ? "changed" : "", .icon = ICON_LC_FILE_CODE});
    }
    for (const files::ViewerFile& file : state().viewer_files) spec.rows.push_back({.key = file.resource, .name = file.name, .where = "only to look at", .icon = ICON_LC_FILE});
    spec.on_pick = [](Shell& shell, u64 key) { open_page(shell, key, std::nullopt); };
    choose(s, std::move(spec));
}

void open_asked_game_file(Shell& s) {
    if (const std::optional<u64> next = std::exchange(g_open_next, std::nullopt); next && s.session().is_open()) open_page(s, *next, std::nullopt);
}

Status open_in_file_editor(Shell& s, u64 resource, FileView view) {
    if (!s.session().is_open() || !files::level_references(s.session(), resource)) {
        return Status({Diagnostic{Severity::Blocking, "FILE.OPEN.UNKNOWN",
                                  "The open level does not reference that file, so the File Editor did not open it. Files the level "
                                  "loads are listed in Game files.",
                                  {}, {}}});
    }
    if (new_layout()) {
        open_page(s, resource, view == FileView::Viewer ? std::nullopt : std::optional(view));
        return Status{};
    }
    FileEditorState& st = state();
    for (const files::ViewerFile& file : files::viewer_files(s.session())) {
        if (file.resource != resource) continue;
        st.request_viewer = file;
        st.request.reset();
        show_panel("FileEditor");
        return Status{};
    }
    st.request = resource;
    st.request_view = view == FileView::Viewer ? FileView::Form : view;
    st.request_explicit = true;
    show_panel("FileEditor");
    return Status{};
}

}  // namespace echo::shell
