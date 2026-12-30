// The Library (bottom drawer, both frames): Props | Kits | Prefabs | Effects | Imported | Materials over the existing
// bodies. In the new frame the old Content, Assets and ProjectMaterials ids are aliases that open it at their tab; in
// classic they stay panels of their own, so saved layouts keep them.
#include "library_panel.hpp"

#include <filesystem>
#include <span>
#include <string>
#include <vector>

#include <imgui.h>
#include <echo/document-model/kit.hpp>
#include <ui/generated_content.hpp>
#include <ui/kit_catalog.hpp>
#include <ui/own_piece.hpp>
#include <ui/prefabs.hpp>
#include <ui/share_files.hpp>
#include <ui/shell_layout.hpp>

#include <windows.h>
#include <commdlg.h>

#include "alloc_counter.hpp"
#include "commands.hpp"
#include "panels.hpp"
#include "prefab_ui.hpp"
#include "shell.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "ui_mode.hpp"

namespace echo::shell {
namespace {

LibraryTab   g_tab = LibraryTab::Props;
LibraryStats g_stats;
bool         g_count_allocations = false;
bool         g_blank = false;
bool         g_new_frame_only = false;

void pick(bool pressed, LibraryTab tab) {
    if (pressed) g_tab = tab;
}

// Kits and prefabs as .eckit files (W4-SHARE). The kit list is read from the kits folder only when it may have
// changed: first use, and after this panel saves or opens a kit.
struct KitChoice {
    std::string key, title;
};
std::vector<KitChoice> g_kit_choices;
bool                   g_kit_choices_stale = true;
std::size_t            g_share_pick[2]{};   // the prefab and the kit picked to send
char                   g_kit_title[96] = "";
constexpr const char*  kSaveKitPopup = "Save selection as kit";

const std::vector<KitChoice>& kit_choices() {
    static const std::vector<kits::Kit>* listed = nullptr;
    const std::vector<kits::Kit>&        installed = ui::installed_kits();
    if (g_kit_choices_stale || &installed != listed) {   // another list once the kits are made from the game's files
        g_kit_choices_stale = false;
        listed = &installed;
        g_kit_choices.clear();
        for (const kits::Kit& k : installed) g_kit_choices.push_back({k.key, k.title.empty() ? k.key : k.title});
    }
    return g_kit_choices;
}

std::filesystem::path pick_share_file(bool save, const std::string& suggested) {
    std::wstring buffer = save ? echo::utf16_from_utf8(suggested) + L".eckit" : std::wstring();
    buffer.resize(MAX_PATH);
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = GetActiveWindow();
    ofn.lpstrFilter = L"Kit or prefab file (*.eckit)\0*.eckit\0";
    ofn.lpstrFile = buffer.data();
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrDefExt = L"eckit";
    ofn.Flags = OFN_NOCHANGEDIR | (save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
    const BOOL chosen = save ? GetSaveFileNameW(&ofn) : GetOpenFileNameW(&ofn);
    return chosen ? std::filesystem::path(buffer.c_str()) : std::filesystem::path{};
}

void report(Shell& s, std::span<const Diagnostic> diagnostics) {
    for (const Diagnostic& d : diagnostics) {
        const LogLevel level = d.severity == Severity::Blocking ? LogLevel::Error : d.severity == Severity::Warning ? LogLevel::Warning : LogLevel::Info;
        log(s, level, d.message);
    }
}

void export_share(Shell& s, bool kits_tab, const std::string& key, const std::string& title) {
    const std::filesystem::path file = pick_share_file(true, key);
    if (file.empty()) return;
    Result<ui::ShareFile> written = kits_tab ? ui::export_kit_file(s.controller, key, {}, ui::share_guard(s.controller), file)
                                             : ui::export_prefab_file(key, file);
    if (!written.ok()) {
        report(s, written.diagnostics());
        if (new_layout() && !written.diagnostics().empty()) message(s, written.diagnostics().front().message);
        return;
    }
    log(s, LogLevel::Success, "Wrote " + title + " to " + echo::path_utf8(file) + ". Game objects go in it by name only, never as files.");
    if (new_layout()) message(s, title + " is in " + echo::path_utf8(file.filename()) + ". Your friend opens it with Open a shared piece, under Mine in the Library.");
}

void open_share(Shell& s, std::filesystem::path file = {}) {
    if (file.empty()) file = pick_share_file(false, {});
    if (file.empty()) return;
    Result<ui::ShareImported> imported = ui::import_share_file(s.controller, file);
    if (!imported.ok()) {
        report(s, imported.diagnostics());
        if (new_layout() && !imported.diagnostics().empty()) message(s, imported.diagnostics().front().message);
        return;
    }
    report(s, imported.value().notes);
    if (imported.value().kind == ui::ShareKind::Prefab) {
        log(s, LogLevel::Success, "Added the prefab '" + imported.value().prefab_key + "' to Library > Prefabs.");
        if (new_layout()) message(s, "It is added. To use it, right-click an object and choose Make this object a...");
        return;
    }
    g_kit_choices_stale = true;
    log(s, LogLevel::Success, "Installed the kit '" + imported.value().kit_key + "' with " + std::to_string(imported.value().imports.size()) + " model(s).");
    // A success in the log is shown too, so what the user should read comes after it.
    if (new_layout()) {
        message(s, ui::available_kits_dir().empty() ? "The piece is added. It shows under Mine in the Library when the editor has finished preparing your game's files."
                                                    : "The piece is in the Library now, under Mine.");
    }
}

const char* save_kit_unavailable(Shell& s) {
    if (!s.session().is_open()) return "Open a level or project first.";
    if (s.controller.selection().actors().empty()) return "Select the objects to keep as a kit first.";
    return nullptr;
}

void draw_save_kit_popup(Shell& s) {
    if (!kit::BeginPopupModal(kit::label(kSaveKitPopup), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
    kit::TextUnformatted("The kit keeps the selected objects as the game ships them, by name: it holds no game file.");
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 18);
    kit::InputTextWithHint(kit::label("##kit_title"), "Kit name", g_kit_title, sizeof g_kit_title);
    const char* why = g_kit_title[0] == '\0' ? "Name the kit first." : save_kit_unavailable(s);
    if (kit::Button("Save kit", kit::Kind::Primary, kit::Size::Sm, "library.save_kit", ui::shown_text(why))) {
        Result<ui::SavedKit> saved = ui::save_selection_as_kit(s.controller, g_kit_title);
        if (saved.ok()) {
            report(s, saved.value().notes);
            g_kit_choices_stale = true;
            if (new_layout()) message(s, std::string(g_kit_title) + " is in the list of sets now.");
            log(s, LogLevel::Success, "Saved the kit '" + saved.value().key + "' in " + echo::path_utf8(ui::kits_save_dir()) + ".");
            ImGui::CloseCurrentPopup();
        } else {
            report(s, saved.diagnostics());
            if (new_layout() && !saved.diagnostics().empty()) message(s, saved.diagnostics().front().message);
        }
    }
    ImGui::SameLine();
    if (kit::Button("Cancel", kit::Kind::Secondary, kit::Size::Sm)) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

// Kits and Prefabs tabs: pick one, write it as a file; open a kit or prefab file; keep the selection as a kit.
void draw_share_row(Shell& s, bool kits_tab) {
    const ui::PrefabLibrary* prefabs = kits_tab ? nullptr : ui::prefab_library(nullptr);
    const std::size_t count = kits_tab ? kit_choices().size() : prefabs != nullptr ? prefabs->prefabs.size() : 0;
    std::size_t&      picked = g_share_pick[kits_tab];
    if (picked >= count) picked = 0;
    const auto key_of = [&](std::size_t i) -> const std::string& { return kits_tab ? g_kit_choices[i].key : prefabs->prefabs[i].key; };
    const auto title_of = [&](std::size_t i) -> const std::string& { return kits_tab ? g_kit_choices[i].title : prefabs->prefabs[i].title; };
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12);
    if (kit::BeginCombo(kit::label("##share_pick"), kit::opt_text(count == 0 ? "" : title_of(picked).c_str()))) {
        for (std::size_t i = 0; i < count; ++i) {
            ImGui::PushID(static_cast<int>(i));
            if (kit::Selectable(kit::label(title_of(i).c_str()), i == picked)) picked = i;
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    const char* export_why = count != 0 ? nullptr : kits_tab ? "No kit is installed." : "No prefab loaded.";
    if (kit::Button(ICON_LC_UPLOAD "  Export file...", kit::Kind::Secondary, kit::Size::Sm, "library.share_export", ui::shown_text(export_why)))
        export_share(s, kits_tab, key_of(picked), title_of(picked));
    ImGui::SameLine();
    if (kit::Button(ICON_LC_DOWNLOAD "  Open a kit or prefab file...", kit::Kind::Secondary, kit::Size::Sm, "library.share_open")) open_share(s);
    if (kits_tab) {
        ImGui::SameLine();
        if (kit::Button(ICON_LC_PACKAGE_PLUS "  Save selection as kit...", kit::Kind::Secondary, kit::Size::Sm, "library.save_selection_kit",
                        ui::shown_text(save_kit_unavailable(s)))) {
            g_kit_title[0] = '\0';
            ImGui::OpenPopup(kSaveKitPopup);
        }
    }
    draw_save_kit_popup(s);
}

void draw_tab_body(Shell& s) {
    switch (g_tab) {
        case LibraryTab::Props:
        case LibraryTab::Kits:
        case LibraryTab::Effects:   draw_content_body(s, g_tab); break;
        case LibraryTab::Imported:  draw_assets_body(s); break;
        case LibraryTab::Materials: draw_project_materials_body(s); break;
        case LibraryTab::Prefabs:   draw_prefab_tab(s); break;
        case LibraryTab::Count:     break;
    }
}

void draw_library(Shell& s) {
    if (g_new_frame_only && !new_frame()) return;
    if (const int asked = take_alias_tab("Library"); asked >= 0 && asked < static_cast<int>(LibraryTab::Count))
        g_tab = static_cast<LibraryTab>(asked);
    kit::BeginSegmented("##library_tabs");
    pick(kit::SegmentButton("Props", g_tab == LibraryTab::Props), LibraryTab::Props);
    pick(kit::SegmentButton("Kits", g_tab == LibraryTab::Kits), LibraryTab::Kits);
    pick(kit::SegmentButton("Prefabs", g_tab == LibraryTab::Prefabs), LibraryTab::Prefabs);
    item_tooltip("library.prefabs");
    pick(kit::SegmentButton("Effects", g_tab == LibraryTab::Effects), LibraryTab::Effects);
    pick(kit::SegmentButton("Imported", g_tab == LibraryTab::Imported), LibraryTab::Imported);
    pick(kit::SegmentButton("Materials", g_tab == LibraryTab::Materials), LibraryTab::Materials);
    kit::EndSegmented();
    ImGui::SameLine();
    if (kit::Button(ICON_LC_IMPORT "  Import model...", kit::Kind::Secondary, kit::Size::Sm, "library.import")) open_import_dialog(s);
    if (g_tab == LibraryTab::Kits || g_tab == LibraryTab::Prefabs) draw_share_row(s, g_tab == LibraryTab::Kits);

    const float top = ImGui::GetCursorPosY();
    if (g_count_allocations) alloc_count_begin();
    if (!g_blank) draw_tab_body(s);
    g_stats.allocations = g_count_allocations ? alloc_count_end() : 0;
    g_stats.body_height = ImGui::GetCursorPosY() - top;
    g_stats.tab = g_tab;
    g_stats.frame = ImGui::GetFrameCount();
}

const PanelRegistration kLibraryPanel{{
    .id = "Library",
    .title = "Library",
    .icon = ICON_LC_LIBRARY,
    .slot = DockSlot::Bottom,
    .order = 0,
    .body = draw_library,
}};

}  // namespace

void show_library(Shell&, LibraryTab tab) {
    if (new_frame()) {
        g_tab = tab;
        show_panel("Library");
        return;
    }
    switch (tab) {
        case LibraryTab::Props:
        case LibraryTab::Kits:
        case LibraryTab::Effects:
        case LibraryTab::Prefabs:
            set_content_tab(tab);
            show_panel("Content");
            break;
        case LibraryTab::Imported:  show_panel("Assets"); break;
        case LibraryTab::Materials: show_panel("ProjectMaterials"); break;
        case LibraryTab::Count:     break;
    }
}

void share_set_file(Shell& s, const std::string& key, const std::string& title) { export_share(s, true, key, title); }

void share_piece_file(Shell& s, const std::filesystem::path& folder) {
    const auto refused = [](Shell& shell, std::span<const Diagnostic> why) {
        report(shell, why);
        if (!why.empty()) message(shell, why.front().message);
    };
    const Result<ui::OwnPiece> piece = ui::read_piece(folder);
    if (!piece.has_value()) return refused(s, piece.diagnostics());
    Result<ui::PieceKit> made = ui::piece_as_kit(s.session().corpus(), piece.value());
    if (!made.has_value()) return refused(s, made.diagnostics());

    const std::size_t objects = made.value().objects;
    AskSpec question;
    question.title = "Share as a file";
    question.text = "The file holds " + std::to_string(objects) + (objects == 1 ? " object" : " objects") + " of the game's level "
                  + level_display_name(made.value().kit.source) + ", the way the game made " + (objects == 1 ? "it" : "them")
                  + ". What you moved, changed or renamed is not in it.";
    if (!made.value().without.empty()) {
        question.text += "\n\nAlso not in it:";
        for (const std::string& what : made.value().without) question.text += "\n" + what;
        question.text += "\n\nYour friend can add your model and picture files with Import in the Library.";
    }
    question.yes = "Save the file...";
    question.on_yes = [refused, kit = std::move(made.value().kit), name = echo::path_utf8(folder.filename())](Shell& shell, const std::string&) {
        const std::filesystem::path file = pick_share_file(true, name);
        if (file.empty()) return;
        if (const Status written = ui::write_kit_file(kit, file); !written.ok()) return refused(shell, written.diagnostics());
        message(shell, kit.title + " is in " + echo::path_utf8(file.filename()) + ". Your friend opens it with Open a shared piece, under Mine in the Library.");
    };
    ask(s, std::move(question));
}

void draw_shared_parts(Shell& s) {
    constexpr const char* kPopup = "##shared_parts";
    if (kit::Button("Sets and moving objects...", kit::Kind::Tertiary, kit::Size::Sm, "library.shared_parts")) ImGui::OpenPopup(kPopup);
    ImGui::SetNextWindowSizeConstraints({0.f, 0.f}, {ImGui::GetFontSize() * 48, ImGui::GetMainViewport()->Size.y * 0.7f});
    if (!ImGui::BeginPopup(kPopup)) return;
    for (const bool sets : {true, false}) {
        ImGui::PushID(sets);
        if (sets) kit::SubHeading("Sets of game objects");
        else kit::SubHeading("Doors, platforms and other moving objects");
        ImGui::NewLine();
        draw_share_row(s, sets);
        ImGui::PopID();
    }
    draw_prefab_tab(s);
    ImGui::EndPopup();
}

void open_set_file(Shell& s, const std::filesystem::path& file) {
    g_kit_choices_stale = false;
    open_share(s, file);
    if (g_kit_choices_stale) reread_sets();
}

}  // namespace echo::shell
