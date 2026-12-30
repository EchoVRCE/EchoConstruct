#include <echo/foundation/app_data.hpp>
#include <echo/foundation/outside_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <future>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <windows.h>
#include <commdlg.h>

#include <echo/bakes/bake_types.hpp>
#include <echo/bakes/light_fit.hpp>
#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/play.hpp>
#include <echo/persistence/level_data.hpp>
#include <echo/persistence/project.hpp>
#include <ui/app_jobs.hpp>
#include <ui/map_files.hpp>
#include <ui/own_piece.hpp>
#include <ui/project_assets.hpp>
#include <ui/quest_library.hpp>
#include <ui/map_file_open.hpp>
#include <ui/scripts_by_others.hpp>
#include <ui/user_templates.hpp>

#include "../material_sidecar.hpp"
#include "changes_map.hpp"
#include "commands.hpp"
#include "level_sections.hpp"
#include "map_pictures.hpp"
#include "opening_card.hpp"
#include <ui/finding_text.hpp>
#include <ui/shell_layout.hpp>
#include "page_work.hpp"
#include "panels.hpp"
#include "play_export.hpp"
#include "polish_probe.hpp"
#include "prefab_ui.hpp"
#include "selftest_registry.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace fs = std::filesystem;
namespace {

using Clock = std::chrono::steady_clock;
using AutosaveJob = ui::EditorController::AutosaveJob;

// After this many undo steps the autosave comes within seconds instead of waiting out the interval.
constexpr std::size_t kSignificantEdits = 20;
constexpr auto        kSignificantEditDelay = std::chrono::seconds(5);
constexpr std::size_t kRecentLimit = 8;

constexpr std::array kTemplates{
    LevelTemplate{"mpl_arena_a", "Arena", "The Echo Arena: zero-g disc game, two goals.", "my_arena"},
    LevelTemplate{"mpl_combat_dyson", "Combat: Dyson", "Combat map with a central tower and flanking lanes.", "my_dyson"},
    LevelTemplate{"mpl_combat_combustion", "Combat: Combustion", "Combat map around an engine core.", "my_combustion"},
    LevelTemplate{"mpl_combat_fission", "Combat: Fission", "Combat map in a reactor station.", "my_fission"},
    LevelTemplate{"mpl_combat_gauss", "Combat: Gauss", "Combat map on a rail-gun platform.", "my_gauss"},
    LevelTemplate{"mpl_lobby_b2", "Social Lobby", "The social space players meet in between matches.", "my_lobby"},
};

// The game levels without a template of their own.
struct KnownLevel {
    std::string_view level;
    const char*      name;
};
constexpr std::array kKnownLevels{
    KnownLevel{"mpl_combat_celebration_room_blue", "Combat: Blue team's victory room"},
    KnownLevel{"mpl_combat_celebration_room_orange", "Combat: Orange team's victory room"},
    KnownLevel{"mpl_combat_war_room", "Combat: War room"},
    KnownLevel{"mpl_combat_fission_cargobay", "Fission: Cargo bay"},
    KnownLevel{"mpl_combat_fission_climax", "Fission: Climax"},
    KnownLevel{"mpl_combat_fission_pantheon", "Fission: Pantheon"},
    KnownLevel{"mpl_combat_fission_prologue", "Fission: Prologue"},
    KnownLevel{"mpl_combat_gauss_section01a", "Gauss: Section 1a"},
    KnownLevel{"mpl_combat_gauss_section01b", "Gauss: Section 1b"},
    KnownLevel{"mpl_combat_gauss_section02", "Gauss: Section 2"},
    KnownLevel{"mpl_combat_gauss_section03", "Gauss: Section 3"},
    KnownLevel{"mpl_lobby_b_arena", "Lobby: Arena"},
    KnownLevel{"mpl_lobby_b_combat", "Lobby: Combat"},
    KnownLevel{"mpl_tutorial_air_brake", "Tutorial: Air brake"},
    KnownLevel{"mpl_tutorial_arena", "Tutorial: Arena"},
    KnownLevel{"mpl_tutorial_boost", "Tutorial: Boost"},
    KnownLevel{"mpl_tutorial_hands", "Tutorial: Hands"},
    KnownLevel{"mpl_tutorial_lobby", "Tutorial: Lobby"},
    KnownLevel{"mpl_tutorial_master", "Tutorial: Whole course"},
    KnownLevel{"mpl_tutorial_micro_thrusters", "Tutorial: Thrusters"},
    KnownLevel{"mpl_tutorial_movement", "Tutorial: Movement"},
    KnownLevel{"mnu_master", "Main menu"},
    KnownLevel{"mnu_master_mp_ingame", "Menu during a match"},
};

// What the last autosave held, compared every frame without building anything.
struct AutosaveMark {
    u64         generation{~0ull};
    u64         revision{};
    u64         labels{};
    std::string map_name;
};

struct ProjectUi {
    bool                 shortcuts_open{};
    bool                 about_open{};
    std::array<char, kfclvl::kMaxMapNameLength + 1> level_name{};
    std::string          level_name_error;
    bool                 level_name_editing{};

    fs::path             recovery;
    u64                  untitled_generation{~0ull};
    fs::path             untitled;           // where this never-saved document autosaves
    std::shared_ptr<const ui::MapMark> untitled_mark;   // tells other editors that autosave is in use
    AutosaveMark         autosaved;
    std::size_t          autosaved_groups{};   // undo steps when it was taken
    bool                 autosave_pending{};
    Clock::time_point    autosave_due{};
    std::unique_ptr<AutosaveJob> autosave_job;   // the worker's copy; lives until the write is collected
    std::future<Status>  autosave_write;
};

std::string g_autosave_mutant;

ProjectUi& ui_state() {
    static ProjectUi state;
    return state;
}

void report(Shell& s, const Status& status, std::string_view doing) {
    for (const Diagnostic& d : status.diagnostics()) {
        const LogLevel level = d.severity == Severity::Blocking  ? LogLevel::Error
                               : d.severity == Severity::Warning ? LogLevel::Warning
                                                                 : LogLevel::Info;
        log(s, level, std::string(doing) + ": " + d.message);
    }
}

HWND owner_window() { return static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw); }

fs::path native_file_dialog(bool save_dialog, const std::string& suggested_name) {
    wchar_t         buffer[MAX_PATH]{};
    const fs::path  home = ui::new_maps_dir();
    std::error_code ec;
    if (save_dialog) {
        fs::create_directories(home, ec);
        // The full path: with a bare name Windows opens the folder it remembers, not the maps folder.
        const std::wstring suggested = (home / ui::own_folder_file(home / echo::path_from_utf8(suggested_name)).filename()).wstring();
        if (suggested.size() < MAX_PATH) std::copy(suggested.begin(), suggested.end(), buffer);
    }
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = owner_window();
    ofn.lpstrFilter = kChangesFiles && !save_dialog ? L"EchoConstruct map (*.emk2, *.kfclvl, *.ecchanges)\0*.emk2;*.kfclvl;*.ecchanges\0All files\0*.*\0"
                      : save_dialog                 ? L"EchoConstruct project (*.emk2)\0*.emk2\0All files\0*.*\0"
                                                    : L"EchoConstruct map (*.emk2, *.kfclvl)\0*.emk2;*.kfclvl\0All files\0*.*\0";
    ofn.lpstrFile = buffer;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrDefExt = L"emk2";
    ofn.lpstrInitialDir = fs::is_directory(home, ec) ? home.c_str() : nullptr;
    ofn.Flags = OFN_NOCHANGEDIR | (save_dialog ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
    const BOOL chosen = save_dialog ? GetSaveFileNameW(&ofn) : GetOpenFileNameW(&ofn);
    if (!chosen) return {};
    return save_dialog ? ui::own_folder_file(buffer) : fs::path(buffer);
}

// MessageBox has no custom buttons; this renames them as the box first activates.
HHOOK        g_box_hook{};
const wchar_t* g_yes_text{};
const wchar_t* g_no_text{};
const wchar_t* g_cancel_text{};

// A message box makes its buttons as wide as Windows' own words need; ours may need more.
void widen_box_buttons(HWND box) {
    constexpr int kPadding = 16;
    int           moved = 0;
    for (const int id : {IDCANCEL, IDNO, IDYES}) {   // from right to left
        const HWND button = GetDlgItem(box, id);
        if (button == nullptr) continue;
        wchar_t   text[64]{};
        RECT      words{}, at{};
        const HDC dc = GetDC(button);
        SelectObject(dc, reinterpret_cast<HFONT>(SendMessageW(button, WM_GETFONT, 0, 0)));
        GetWindowTextW(button, text, static_cast<int>(std::size(text)));
        DrawTextW(dc, text, -1, &words, DT_CALCRECT | DT_SINGLELINE);
        ReleaseDC(button, dc);
        GetWindowRect(button, &at);
        MapWindowPoints(nullptr, box, reinterpret_cast<POINT*>(&at), 2);
        const int width = static_cast<int>(at.right - at.left), wanted = std::max(width, static_cast<int>(words.right) + kPadding);
        moved += wanted - width;
        MoveWindow(button, at.left - moved, at.top, wanted, at.bottom - at.top, FALSE);
    }
}

LRESULT CALLBACK rename_box_buttons(int code, WPARAM wparam, LPARAM lparam) {
    const HWND box = reinterpret_cast<HWND>(wparam);
    if (code == HCBT_ACTIVATE && GetDlgItem(box, IDYES) != nullptr) {   // the editor's own window may come first
        SetDlgItemTextW(box, IDYES, g_yes_text);
        SetDlgItemTextW(box, IDNO, g_no_text);
        SetDlgItemTextW(box, IDCANCEL, g_cancel_text);
        widen_box_buttons(box);
        UnhookWindowsHookEx(g_box_hook);
        g_box_hook = nullptr;
    }
    return CallNextHookEx(nullptr, code, wparam, lparam);
}

int message_box(const std::string& text, UINT buttons, const wchar_t* yes, const wchar_t* no, const wchar_t* cancel = L"Cancel") {
    g_yes_text = yes;
    g_no_text = no;
    g_cancel_text = cancel;
    g_box_hook = SetWindowsHookExW(WH_CBT, rename_box_buttons, nullptr, GetCurrentThreadId());
    const std::wstring wide = echo::utf16_from_utf8(text);
    // The game may be in front, or the editor minimised: a question nobody sees looks like a hang.
    if (IsIconic(owner_window())) ShowWindow(owner_window(), SW_RESTORE);
    SetForegroundWindow(owner_window());
    FLASHWINFO flash{sizeof flash, owner_window(), FLASHW_TRAY | FLASHW_TIMERNOFG, 0, 0};   // Windows may refuse the line above
    FlashWindowEx(&flash);
    const int answer = MessageBoxW(owner_window(), wide.c_str(), L"EchoConstruct", buttons | MB_SETFOREGROUND);
    if (g_box_hook != nullptr) UnhookWindowsHookEx(g_box_hook);
    g_box_hook = nullptr;
    return answer;
}

UnsavedChoice native_ask_unsaved(const std::string& project) {
    const int answer = message_box("Save the changes to " + project + " before closing it?\n\n"
                                   "If you don't save, your changes are lost.",
                                   MB_YESNOCANCEL | MB_ICONWARNING, L"&Save", L"Do&n't Save");
    return answer == IDYES ? UnsavedChoice::Save : answer == IDNO ? UnsavedChoice::DontSave : UnsavedChoice::Cancel;
}

bool native_ask_recover(const std::string& question) {
    return message_box(question, MB_YESNO | MB_ICONQUESTION, L"&Recover", L"&Discard") == IDYES;
}

std::optional<bool> native_ask_autosave(const std::string& question) {
    return message_box(question, MB_YESNO | MB_ICONQUESTION, L"&Open it", L"&Keep saved") == IDYES;
}

StockChoice native_ask_replace_stock(const std::string& question, bool offer_copy) {
    if (!offer_copy) {
        return message_box(question, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2, L"&Replace", L"&Cancel") == IDYES ? StockChoice::Replace
                                                                                                                 : StockChoice::Cancel;
    }
    const int answer = message_box(question, MB_YESNOCANCEL | MB_ICONWARNING | MB_DEFBUTTON3, L"&Replace", L"Save as a &copy");
    return answer == IDYES ? StockChoice::Replace : answer == IDNO ? StockChoice::SaveCopy : StockChoice::Cancel;
}

bool native_ask_discard(const std::string& name) {
    return message_box("Delete the autosave of " + name + "? Its changes cannot be recovered afterwards.\n\n"
                       "Keep leaves it to be offered again at the next start.",
                       MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2, L"&Delete", L"&Keep") == IDYES;
}

std::optional<bool> native_ask_use_files(const std::string& question, const std::string& list) {
    const int answer = message_box(question, MB_YESNOCANCEL | MB_ICONQUESTION, L"&Yes", L"&No", L"&Show the files");
    if (answer != IDCANCEL) return answer == IDYES;
    return message_box(list + "\n" + question, MB_YESNO | MB_ICONQUESTION, L"&Yes", L"&No") == IDYES;
}

bool native_ask_scripts_by_others(const std::string& question, bool play) {
    return message_box(question, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2, play ? L"&Play" : L"&Export", L"&Not now") == IDYES;
}

QuestScriptsChoice native_ask_quest_scripts(const std::string& question, bool offer_tools) {
    if (!offer_tools)
        return message_box(question, MB_YESNO | MB_ICONQUESTION, L"&Export", L"&Cancel") == IDYES ? QuestScriptsChoice::Without : QuestScriptsChoice::Cancel;
    const int answer = message_box(question, MB_YESNOCANCEL | MB_ICONQUESTION, L"&Get the tools", L"&Export without scripts");
    return answer == IDYES ? QuestScriptsChoice::GetTools : answer == IDNO ? QuestScriptsChoice::Without : QuestScriptsChoice::Cancel;
}

ExportedChoice native_ask_replace_exported(const std::string& question) {
    const int answer = message_box(question, MB_YESNOCANCEL | MB_ICONQUESTION | MB_DEFBUTTON2, L"&Replace", L"&Keep both");
    return answer == IDYES ? ExportedChoice::Replace : answer == IDNO ? ExportedChoice::KeepBoth : ExportedChoice::Cancel;
}

// One question for all the files a map names that this PC has no record of.
void ask_about_named_files(const fs::path& project) {
    constexpr std::size_t       kListed = 25;   // what fits on a small screen
    const std::vector<fs::path> files = ui::files_to_ask_about(project);
    if (files.empty()) return;
    std::set<fs::path> folders;
    std::string        list;
    for (std::size_t i = 0; i < files.size(); ++i) {
        folders.insert(files[i].parent_path());
        if (i < kListed) list += echo::path_utf8(files[i]) + "\n";
    }
    if (files.size() > kListed) list += "and " + std::to_string(files.size() - kListed) + " more\n";
    const std::string question = "This map uses " + (files.size() == 1 ? std::string("1 file") : std::to_string(files.size()) + " files") + " from "
                                 + echo::path_utf8(*folders.begin())
                                 + (folders.size() == 1 ? "" : folders.size() == 2 ? " and 1 other folder" : " and " + std::to_string(folders.size() - 1) + " other folders")
                                 + ". Use " + (files.size() == 1 ? "it?" : "them?");
    const std::optional<bool> use = project_prompts().ask_use_files(question, list);
    if (!use) return;
    if (*use) note_chosen_files(files);
    else note_files_declined(project);
}

void remember_project(Shell& s, const fs::path& path) {
    auto& recent = s.settings.recent;
    recent.erase(std::remove(recent.begin(), recent.end(), path), recent.end());
    recent.insert(recent.begin(), path);
    if (recent.size() > kRecentLimit) recent.resize(kRecentLimit);
    save_settings(s);   // at once: after a crash the start looks here for work to recover
}

bool is_stock_name(const Shell& s, std::string_view name) {
    return std::any_of(s.levels.begin(), s.levels.end(),
                       [&](const ui::StockLevelEntry& level) { return level.stem == name || level.name == name; });
}

std::string sanitized(std::string_view text) { return dist::sanitized_map_name(text); }

void remove_autosave_files(const fs::path& project) {
    if (project.empty()) return;
    std::error_code ignored;
    ui::remove_autosave(project);
    // A never-saved Quest level autosaves its level data beside the untitled path; a saved project's
    // level_data belongs to the project file and stays.
    if (project.parent_path().lexically_normal() == recovery_folder().lexically_normal() && !fs::exists(project, ignored)
        && !ui::is_link(persist::level_data_dir(project))) {
        fs::remove_all(persist::level_data_dir(project), ignored);
    }
}

fs::path default_recovery_folder() {
    const fs::path root = echo::app_data_root();
    return (root.empty() ? echo::resolve_app_data_root(fs::temp_directory_path()) : root) / "Recovery";
}

bool autosave_current(const AutosaveMark& mark, Shell& s) {
    return mark.generation == s.controller.document_generation() && mark.revision == s.doc_revision
           && mark.labels == s.controller.label_revision() && mark.map_name == s.session().map_name();
}

void mark_autosaved(ProjectUi& ui, Shell& s) {
    ui.autosave_pending = false;
    ui.autosaved = {s.controller.document_generation(), s.doc_revision, s.controller.label_revision(), s.session().map_name()};
    ui.autosaved_groups = s.session().history_group_count();
}

void finish_background_autosave(Shell& s, bool wait) {
    ProjectUi& ui = ui_state();
    if (!ui.autosave_write.valid()) return;
    if (!wait && ui.autosave_write.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    const Status status = ui.autosave_write.get();
    s.controller.autosave_job_written(*ui.autosave_job, status);
    ui.autosave_job.reset();
    if (!status.ok()) ui.autosaved = {};   // tried again after the usual wait
    report(s, status, "Autosave");
}

bool primary_button(const char* label, bool enabled) {
    ImGui::PushStyleColor(ImGuiCol_Button, tok::accent);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, tok::accent_hover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, tok::accent_pressed);
    ImGui::PushStyleColor(ImGuiCol_Text, tok::bg_base);
    kit::BeginDisabled(!enabled, "why.project.command_off");
    const bool pressed = kit::Button(ui::shown_text(label));
    kit::EndDisabled();
    ImGui::PopStyleColor(4);
    return pressed;
}

void begin_centred_window() {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.4f),
                            ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
}

constexpr ImGuiWindowFlags kDialogFlags = ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_AlwaysAutoResize
                                          | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings;

// Keys a panel, tool or the viewport handles itself rather than through the Command table: their ui_text rows hold
// the words and the keys. A new local key adds its row here.
constexpr const char* kLocalKeys[] = {"help.fly",    "help.orbit",   "help.pan",       "help.zoom",        "help.select",
                                      "help.faces",  "help.measure", "help.rename",    "help.cancel",      "help.fov",
                                      "help.snap_step", "help.snap_invert", "help.app_menu"};

void draw_shortcuts_window() {
    ProjectUi& ui = ui_state();
    if (!ui.shortcuts_open) return;
    begin_centred_window();
    if (kit::Begin(kit::label(ICON_LC_KEYBOARD "  Keyboard Shortcuts###shortcuts"), &ui.shortcuts_open, kDialogFlags)
        && ImGui::BeginTable("##keys", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
        for (const polish_probe::ShortcutRow& row : polish_probe::shortcut_rows()) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (row.icon.empty()) kit::TextUnformatted(kit::text(row.label.data(), row.label.data() + row.label.size()));
            else kit::Text(kit::format("%.*s  %.*s", int(row.icon.size()), row.icon.data(), int(row.label.size()), row.label.data()));
            ImGui::TableNextColumn();
            kit::TextColored(to_vec4(tok::text_dim), kit::format("%.*s", int(row.keys.size()), row.keys.data()));
        }
        ImGui::EndTable();
    }
    ImGui::End();
}

void draw_about_window() {
    ProjectUi& ui = ui_state();
    if (!ui.about_open) return;
    begin_centred_window();
    if (kit::Begin(kit::label(ICON_LC_INFO "  About###about"), &ui.about_open, kDialogFlags)) {
        kit::PushFont(kit::Font::Title);
        kit::TextUnformatted("EchoConstruct");
        kit::PopFont();
        kit::TextUnformatted("A map editor for Echo VR");
        kit::TextUnformatted(kit::text("Version " ECHO_VERSION));
        kit::Text(kit::format("Lighting fits: fit method %u, light baker %u", bakes::kLightFitMethodVersion, bakes::kBakerVersion));
        ImGui::Spacing();
        kit::TextUnformatted(kit::text(ui_text("about.text")));
    }
    ImGui::End();
}

}  // namespace

ProjectPrompts& project_prompts() {
    static ProjectPrompts prompts{native_file_dialog, native_ask_unsaved, native_ask_recover, native_ask_discard, native_ask_replace_stock,
                                  {}, {}, native_ask_use_files, native_ask_scripts_by_others, native_ask_autosave, native_ask_quest_scripts,
                                  native_ask_replace_exported};
    return prompts;
}

void install_noninteractive_prompts() {
    const auto answered = [](const char* answer, const std::string& question) {
        std::fprintf(stderr, "non-interactive: answered %s to: %s\n", answer, question.c_str());
    };
    ProjectPrompts& p = project_prompts();
    p.choose_file = [answered](bool, const std::string& name) {
        answered("Cancel", "choose a project file for " + name);
        return fs::path{};
    };
    p.ask_unsaved = [answered](const std::string& project) {
        answered("Don't Save", "save the changes to " + project);
        return UnsavedChoice::DontSave;
    };
    p.ask_recover = [answered](const std::string& question) {
        answered("Discard", question);
        return false;
    };
    p.ask_discard = [answered](const std::string& name) {
        answered("Keep", "delete the autosave of " + name);
        return false;
    };
    p.ask_replace_stock = [answered](const std::string& question, bool) {
        answered("Cancel", question);
        return StockChoice::Cancel;
    };
    p.ask_quest_scripts = [answered](const std::string& question, bool) {
        answered("Export without scripts", question);
        return QuestScriptsChoice::Without;
    };
    p.ask_replace_exported = [answered](const std::string& question) {
        answered("Cancel", question);
        return ExportedChoice::Cancel;
    };
    p.ask_use_files = [answered](const std::string& question, const std::string&) {
        answered("nothing", question);
        return std::nullopt;
    };
    p.ask_scripts_by_others = [answered](const std::string& question, bool) {
        answered("Not now", question);
        return false;
    };
    p.ask_autosave = [answered](const std::string& question) {
        answered("nothing", question);
        return std::nullopt;
    };
    p.choose_export_file = [answered](const std::string& name) {
        answered("Cancel", "choose an export file for " + name);
        return fs::path{};
    };
    p.choose_mesh_file = [answered](const std::string& name) {
        answered("Cancel", "choose a mesh file for " + name);
        return fs::path{};
    };
}

std::span<const LevelTemplate> level_templates() { return kTemplates; }

std::string level_display_name(std::string_view level) {
    if (level.starts_with("template:")) level.remove_prefix(std::string_view("template:").size());
    for (const LevelTemplate& t : kTemplates)
        if (level == t.stem) return t.title;
    for (const KnownLevel& known : kKnownLevels)
        if (level == known.level) return known.name;
    if (level.empty()) return "this level";
    if (level.starts_with("0x")) return "an unnamed stock level";
    if (!level.starts_with("mpl_")) return std::string(level);
    std::string name(level.substr(std::string_view("mpl_").size()));   // mpl_tutorial_lobby: Tutorial lobby
    std::ranges::replace(name, '_', ' ');
    if (!name.empty()) name.front() = static_cast<char>(std::toupper(static_cast<unsigned char>(name.front())));
    return name;
}

std::string_view level_kind(std::string_view level) {
    for (const auto& [start, kind] : {std::pair<std::string_view, std::string_view>{"mpl_arena", "Arena"}, {"mpl_combat", "Combat"},
                                      {"mpl_lobby", "Lobby"}, {"mpl_tutorial", "Tutorial"}, {"mnu_", "Menu"}})
        if (level.starts_with(start)) return kind;
    return {};
}

void set_recovery_folder(fs::path folder) { ui_state().recovery = std::move(folder); }

fs::path recovery_folder() {
    ProjectUi& ui = ui_state();
    if (ui.recovery.empty()) ui.recovery = default_recovery_folder();
    return ui.recovery;
}

fs::path untitled_project_path(Shell& s) {
    if (!s.session().project_path().empty()) return {};
    ProjectUi& ui = ui_state();
    // Fixed for the document's life, so renaming the level does not leave an orphaned autosave.
    if (ui.untitled_generation != s.controller.document_generation()) {
        ui.untitled_generation = s.controller.document_generation();
        const std::string& named = s.session().map_name();
        ui.untitled = ui::free_autosave_base(recovery_folder(), sanitized(named.empty() ? s.session().settings().level_name : named), ui.untitled_mark);
    }
    return ui.untitled;
}

fs::path autosave_untitled(Shell& s) {
    const fs::path untitled = untitled_project_path(s);
    std::error_code ignored;
    if (!untitled.empty()) fs::create_directories(untitled.parent_path(), ignored);
    return untitled;
}

Status autosave_now(Shell& s) {
    wait_for_autosave(s);
    keep_page_work_for_autosave(s);
    mark_autosaved(ui_state(), s);
    const Status status = s.controller.autosave(autosave_untitled(s));
    if (!status.ok()) ui_state().autosaved = {};
    report(s, status, "Autosave");
    return status;
}

// The copy is taken here, on the UI thread; serializing and writing it happen on the worker.
void start_background_autosave(Shell& s) {
    ProjectUi& ui = ui_state();
    keep_page_work_for_autosave(s);
    mark_autosaved(ui, s);
    std::optional<AutosaveJob> job = s.controller.autosave_job(autosave_untitled(s));
    if (!job) return;
    ui.autosave_job   = std::make_unique<AutosaveJob>(std::move(*job));
    ui.autosave_write = ui::app_async([job = ui.autosave_job.get()] { return ui::EditorController::write_autosave_job(*job); });
}

void wait_for_autosave(Shell& s) { finish_background_autosave(s, true); }

static std::string local_time(fs::file_time_type written) {
    const std::time_t at = std::chrono::system_clock::to_time_t(std::chrono::clock_cast<std::chrono::system_clock>(written));
    std::tm local{};
    if (localtime_s(&local, &at) != 0) return {};
    char text[32];
    return std::strftime(text, sizeof text, "%d %b %Y, %H:%M", &local) ? std::string(text) : std::string();
}

std::string autosaved_at(const fs::path& autosave) {
    std::error_code ec;
    const fs::file_time_type written = fs::last_write_time(autosave, ec);
    return ec ? std::string() : local_time(written);
}

void set_autosave_mutant(std::string_view arm) {
    g_autosave_mutant = arm;
    ui::EditorSession::mutant_autosave_over_project = arm == "autosave-over-project";
}

bool autosave_mutant(std::string_view arm) { return !g_autosave_mutant.empty() && g_autosave_mutant == arm; }

fs::path autosave_file(Shell& s) {
    const fs::path& project = s.session().project_path();
    return persist::autosave_path_for(project.empty() ? untitled_project_path(s) : project);
}

// opened_message() keeps one text, so all an opened map has to say goes into one.
static std::string opened_map_text(Shell& s, const Status& opened) {
    constexpr std::pair<std::string_view, std::string_view> kRepairs[] = {
        {"UI.OPEN.ZONES_REPAIRED", "trigger zones"}, {"UI.OPEN.PLACED_REPAIRED", "placed objects"}, {"UI.OPEN.MOVERS_REPAIRED", "moving objects"}};
    std::string text;
    for (const auto& [code, what] : kRepairs)
        if (std::ranges::any_of(opened.diagnostics(), [&code](const Diagnostic& d) { return d.code == code; }))
            text += (text.empty() ? "Repaired from an older EchoConstruct: " : ", ") + std::string(what);
    if (!text.empty()) text += ". Undo puts it back.";
    const auto add = [&text](const std::string& more) {
        if (!text.empty() && !more.empty()) text += ' ';
        text += more;
    };
    for (const Diagnostic& d : s.session().diagnostics())
        if (d.code == "PRJ.MESH.COPIES_REPAIRED") add(d.message);
    add(ui::opened_scripts_text(s.session()));
    return text;
}

Status recover_autosave_now(Shell& s, const fs::path& autosave, const fs::path& project) {
    wait_for_autosave(s);
    ask_about_named_files(autosave);
    const Status status = s.controller.recover_autosave(autosave, project);
    if (!status.ok()) return status;
    if (const std::string text = opened_map_text(s, status); !text.empty()) opened_message(s, text);
    if (project.empty()) {
        ProjectUi& ui = ui_state();
        ui.untitled_generation = s.controller.document_generation();
        ui.untitled = autosave;
        ui.untitled.replace_extension();
        ui.untitled_mark = ui::mark_map_open(ui.untitled);
    }
    return status;
}

void discard_autosave(Shell& s) {
    if (!s.session().is_open()) return;
    wait_for_autosave(s);
    const fs::path& project = s.session().project_path();
    ui_state().autosaved = {};
    if (project.empty()) remove_autosave_files(untitled_project_path(s));
    else if (!ui::undecided_autosave(project)) remove_autosave_files(project);
}

void autosave_tick(Shell& s) {
    finish_background_autosave(s, false);
    ProjectUi& ui = ui_state();
    if (!s.session().is_open() || !has_unsaved_edits(s)) {
        ui.autosave_pending = false;
        // Undone back to the saved state: an autosave from before the undo is stale, and recovering
        // it would bring the undone edits back.
        if (s.session().is_open() && ui.autosaved.generation == s.controller.document_generation()) discard_autosave(s);
        return;
    }
    if (!s.settings.autosave) {
        ui.autosave_pending = false;
        return;
    }
    if (ui.autosave_write.valid()) return;   // one write at a time; edits made meanwhile schedule the next
    const auto now = Clock::now();
    if (!ui.autosave_pending && !autosave_current(ui.autosaved, s)) {
        ui.autosave_pending = true;
        ui.autosave_due = now + std::chrono::seconds(s.settings.autosave_seconds);
    }
    if (!ui.autosave_pending) return;
    const std::size_t groups = s.session().history_group_count();
    const std::size_t edits  = groups > ui.autosaved_groups ? groups - ui.autosaved_groups : ui.autosaved_groups - groups;
    if (edits >= kSignificantEdits) ui.autosave_due = std::min(ui.autosave_due, now + kSignificantEditDelay);
    if (now >= ui.autosave_due) start_background_autosave(s);
}

void note_projects_from_before(const Settings& settings) {
    if (!start_earlier_projects()) return;
    std::vector<fs::path> projects;
    for (const fs::path& project : settings.recent) {
        projects.push_back(project);
        projects.push_back(persist::autosave_path_for(project));
    }
    // Only this editor writes in these.
    for (const fs::path& folder : {recovery_folder(), ui::user_templates_dir(), ui::own_pieces_dir()}) {
        std::error_code ec;
        for (fs::recursive_directory_iterator at(folder, ec), end; !ec && at != end; at.increment(ec)) {
            const std::string name = echo::path_utf8(at->path().filename());
            if (name.ends_with(".emk2") || name.ends_with(".emk2.autosave")) projects.push_back(at->path());
        }
    }
    note_earlier_projects(projects);
}

namespace {

std::optional<bool> ask_about_autosave(const fs::path& project) {
    return project_prompts().ask_autosave(echo::path_utf8(project.stem()) + " has newer changes that were never saved.\n\n"
                                          "Autosave: " + autosaved_at(persist::autosave_path_for(project)) + "\nSaved map: " + local_time(ui::last_saved(project))
                                          + "\n\nOpen the autosave? If you keep the saved map, the changes are kept as a map of their own beside it.");
}

// "Keep saved map": the autosave becomes a map the user finds in the folder and among the recent ones.
void keep_autosave_apart(Shell& s, const fs::path& project) {
    const auto mark = ui::mark_map_open(project);
    if (!mark) return;   // another editor has the map open by now, and the autosave is its own
    const Result<fs::path> kept = ui::keep_undecided_autosave(project);
    if (!kept.has_value()) {
        for (const Diagnostic& d : kept.diagnostics()) log(s, LogLevel::Error, d.message);
        return;
    }
    if (kept.value().empty()) return;
    remember_project(s, kept.value());
    remember_project(s, project);
    const std::string text = ui::kept_autosave_text(kept.value());
    log(s, LogLevel::Info, text);
    message(s, text);
}

}  // namespace

void offer_recovery(Shell& s) {
    ui::remove_unused_map_stages();   // of maps closed since, or left by a crash
    if (autosave_mutant("recovery-unoffered")) return;
    wait_for_autosave(s);
    struct Candidate {
        fs::path                 autosave;
        fs::path                 project;   // empty: never saved
        fs::file_time_type      written;
    };
    std::vector<Candidate> found;
    std::error_code        ec;
    std::vector<fs::path>  cut_short;
    for (const fs::directory_entry& entry : fs::directory_iterator(recovery_folder(), ec)) {
        const std::string name = echo::path_utf8(entry.path().filename()), tail = ".saving.ready";
        if (name.ends_with(".emk2.autosave" + tail)) cut_short.push_back(entry.path().parent_path() / echo::path_from_utf8(name.substr(0, name.size() - tail.size())));
    }
    for (const fs::path& autosave : cut_short)
        if (!ui::map_open_elsewhere(fs::path(autosave).replace_extension())) report(s, ui::finish_started_save(autosave), "Autosave");
    for (const fs::directory_entry& entry : fs::directory_iterator(recovery_folder(), ec)) {
        const std::string name = echo::path_utf8(entry.path().filename());
        if (!name.ends_with(".emk2.autosave") || ui::map_open_elsewhere(fs::path(entry.path()).replace_extension())) continue;
        found.push_back({entry.path(), {}, entry.last_write_time(ec)});
    }
    for (const fs::path& project : s.settings.recent) {
        const fs::path autosave = persist::autosave_path_for(project);
        if (ui::map_open_elsewhere(project)) continue;
        (void)ui::finish_started_save(project);   // a save cut short may be newer than the autosave; opening the map tells what is in its way
        if (ui::undecided_autosave(project)) found.push_back({autosave, project, fs::last_write_time(autosave, ec)});
    }
    std::sort(found.begin(), found.end(), [](const Candidate& a, const Candidate& b) { return a.written > b.written; });

    for (const Candidate& c : found) {
        const std::string name = c.project.empty() ? echo::path_utf8(c.autosave.filename()) : echo::path_utf8(c.project.filename());
        const bool        saved = !c.project.empty() && fs::exists(c.project, ec);
        if (saved) {
            const std::optional<bool> open = ask_about_autosave(c.project);
            if (open == false) keep_autosave_apart(s, c.project);
            if (open != true) continue;
        }
        const std::string when = autosaved_at(c.autosave);
        const std::string question = "EchoConstruct closed before your changes to " + name + " were saved. They were autosaved"
                                     + (when.empty() ? std::string() : " on " + when) + ".\n\nRecover unsaved changes?";
        if (!saved && !project_prompts().ask_recover(question)) {
            if (project_prompts().ask_discard(name)) {
                fs::path base = c.autosave;
                base.replace_extension();   // "<project>.emk2"
                remove_autosave_files(base);
            }
            continue;
        }
        const Status status = recover_autosave_now(s, c.autosave, c.project);
        report(s, status, "Recover " + name);
        if (status.ok()) {
            log(s, LogLevel::Info, "Recovered the unsaved changes to " + name + ". Save to keep them.");
            return;
        }
    }
}

bool resolve_unsaved(Shell& s, std::function<void(Shell&)> again) {
    wait_for_autosave(s);
    if (!s.session().is_open() || !has_unsaved_edits(s)) return true;
    switch (project_prompts().ask_unsaved(level_title(s))) {
        case UnsavedChoice::Save:
            if (page_work_running(s)) {
                after_page_work(s, [again = std::move(again)](Shell& shell) {
                    save_now(shell);
                    if (has_unsaved_edits(shell)) return;
                    if (again) again(shell);
                    else if (new_layout()) message(shell, "Your map is saved. You can go on now.");
                });
                return false;
            }
            save_now(s);
            return !has_unsaved_edits(s);
        case UnsavedChoice::DontSave:
            discard_autosave(s);
            return true;
        case UnsavedChoice::Cancel:
            return false;
    }
    return false;
}

void request_exit(Shell& s) {
    if (s.close_after_carry) {   // closed again while waiting: quit now
        s.quit = true;
        return;
    }
    if (!resolve_unsaved(s, request_exit)) return;
    s.exit_carry_warnings.clear();
    if (g_mutant_exit_skips_settle) {
        if (ui::mated::store_carries_pending()) s.close_after_carry = true;
        else s.quit = true;
        return;
    }
    // Settled even with nothing pending: a carry that ended after this frame's tick still has its warning queued.
    s.close_after_carry = true;
    settle_close_after_carry(s);
}

void open_shortcuts_window() { ui_state().shortcuts_open = true; }

// Built on first use: the Command table and ui_text are fixed once the app has started.
std::span<const polish_probe::ShortcutRow> polish_probe::shortcut_rows() {
    static const std::vector<ShortcutRow> rows = [] {
        std::vector<ShortcutRow> out;
        for (const CommandInfo& info : command_table()) {
            if (info.shortcut[0] != 0) out.push_back({info.icon, info.label, info.shortcut});
        }
        if (!g_mutant_no_local_keys) {
            for (const char* key : kLocalKeys) out.push_back({{}, ui_text(key), ui_shortcut(key)});
        }
        return out;
    }();
    return rows;
}
void open_about_window() { ui_state().about_open = true; }

std::string refuse_map_name(Shell&, std::string_view name) {
    if (kfclvl::is_valid_map_name(name)) return {};
    return "A map name uses lower-case letters, digits and _ only, starts with a letter, and is at most "
           + std::to_string(kfclvl::kMaxMapNameLength) + " characters long.";
}

std::string default_map_name(Shell& s) {
    const ui::EditorSession& session = s.session();
    if (session.derives_map_name()) return session.export_map_name();   // the name the library paths export under
    const std::u8string      stem = session.project_path().stem().u8string();
    return dist::derived_map_name(std::string(stem.begin(), stem.end()), session.settings().level_name,
                                  [&](std::string_view name) { return is_stock_name(s, name); });
}

namespace {
std::string g_new_mutant;   // --new-mutant rename-stock (--selftest-ui6-new-map's must-fail arm)
}  // namespace

Status new_from_template(Shell& s, std::string_view stem, std::string_view map_name) {
    Status status;
    if (s.settings.corpus.empty()) {
        status.add({Severity::Blocking, "UI.NEW.NO_CORPUS", ui_text("console.no_corpus"), {}, {}});
        return status;
    }
    if (std::string why = map_name.empty() ? std::string() : refuse_map_name(s, map_name); !why.empty()) {
        status.add({Severity::Blocking, "UI.NEW.MAP_NAME", std::move(why), {}, {}});
        return status;
    }
    if (!resolve_unsaved(s)) {
        status.add({Severity::Info, "UI.NEW.CANCELLED", "The new map was not created.", {}, {}});
        return status;
    }
    set_opening_name(map_name.empty() ? level_display_name(stem) : std::string(map_name));
    status = s.controller.open_stock_level(s.settings.corpus, stem);
    report(s, status, "New map from " + std::string(stem));
    if (!status.ok()) return status;
    // An empty name gets the default one, the name Export uses when the Level field is empty.
    std::string name = map_name.empty() ? default_map_name(s) : std::string(map_name);
    // A stock level may be overwritten, and the user is told so here and again at Export and Play.
    const bool replaces_stock = is_stock_name(s, name);
    if (replaces_stock && g_new_mutant == "rename-stock") name += "_copy";
    s.session().set_map_name(name);
    log(s, LogLevel::Info, "New map " + name + ", started from " + std::string(stem) + ". Save it to keep it.");
    if (map_name.empty()) {
        Diagnostic named{Severity::Info, "UI.NEW.MAP_NAME_DEFAULT",
                         "No map name was given, so this map is named " + name + ". Change it in the Level field.", name, {}};
        log(s, LogLevel::Info, named.message);
        status.add(std::move(named));
    }
    if (replaces_stock) {
        Diagnostic notice{Severity::Info, "UI.NEW.STOCK_NAME",
                          "This map will replace " + name + " when you export or play it. Export asks first and offers "
                          "Save as a copy.",
                          name, {}};
        log(s, LogLevel::Info, notice.message);
        status.add(std::move(notice));
    }
    return status;
}

bool g_focus_level_name = false;

void focus_level_name_field() { g_focus_level_name = true; }

void draw_level_name_field(Shell& s) {
    ProjectUi& ui = ui_state();
    const bool open = s.session().is_open();
    const float width = px(200);
    ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - width - ImGui::CalcTextSize("Level").x
                    - ImGui::GetStyle().ItemSpacing.x);
    ImGui::AlignTextToFramePadding();
    kit::TextColored(to_vec4(open ? tok::text_dim : tok::text_disabled), "Level");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(width);
    if (!ui.level_name_editing) {
        std::snprintf(ui.level_name.data(), ui.level_name.size(), "%s", open ? s.session().map_name().c_str() : "");
    }
    const std::string hint = open ? default_map_name(s) : std::string();
    kit::BeginDisabled(!open, "why.level.none_open");
    if (open && std::exchange(g_focus_level_name, false)) ImGui::SetKeyboardFocusHere();
    kit::InputTextWithHint(kit::label("##level_name"), kit::opt_text(hint.c_str()), ui.level_name.data(), ui.level_name.size(),
                             ImGuiInputTextFlags_CharsNoBlank);
    ui.level_name_editing = ImGui::IsItemActive();
    kit::EndDisabled();
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        const std::string typed = ui.level_name.data();
        ui.level_name_error = rename_level(s, typed);
        if (!ui.level_name_error.empty()) log(s, LogLevel::Warning, ui.level_name_error);
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 24.f);
        kit::TextUnformatted(kit::text(ui_text("menu.level_name")));
        if (!ui.level_name_error.empty()) kit::TextColored(to_vec4(tok::error), kit::format("%s", ui.level_name_error.c_str()));
        else if (open && is_stock_name(s, s.session().map_name())) kit::TextColored(to_vec4(tok::warn), kit::format("%s", ui_text("menu.level_name.stock")));
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

void draw_project_windows(Shell& s) {
    draw_new_map_wizard(s);
    draw_shortcuts_window();
    draw_about_window();
    autosave_tick(s);
    tick_shown_path(s);
}

void open_level(Shell& s, const std::string& stem) {
    if (s.settings.corpus.empty()) {
        log(s, LogLevel::Error, ui_text("console.no_corpus"));
        return;
    }
    if (!resolve_unsaved(s, [stem](Shell& shell) { open_level(shell, stem); })) return;
    set_opening_name(level_display_name(stem));
    const Status status = s.controller.open_stock_level(s.settings.corpus, stem);
    report(s, status, "Open level " + stem);
}

void open_quest_level(Shell& s, const std::string& quest_level) {
    if (!resolve_unsaved(s, [quest_level](Shell& shell) { open_quest_level(shell, quest_level); })) {
        s.controller.quest_library().record_open(quest_level, "cancelled", "the unsaved-changes prompt was declined");
        return;
    }
    const Status status = ui::begin_library_quest_open(s.controller, quest_level);
    if (!status.ok() || !status.diagnostics().empty()) report(s, status, "Open Quest level " + quest_level);
}

void report_quest_open(Shell& s, const Status& status) {
    const auto& last = s.controller.quest_library().last_open();
    report(s, status, "Open Quest level " + (last ? last->level : std::string()));
}

namespace {

bool is_damaged_project_code(std::string_view code) {
    return code == "UI.OPEN.DAMAGED" || code == "PRJ.READ.TRUNCATED" || code == "PRJ.READ.BADSECTION" || code == "PRJ.READ.GRAPHS_CORRUPT"
           || code == "PRJ.READ.EVENTS_CORRUPT" || code == "PRJ.ACTOR.BAD_PARENT_INDEX" || code.starts_with("PRJ.SNAPSHOT.");
}

// The autosave beside a map file that will not read is the newest copy of that work. It opens under the map's own
// path, so the next save writes over the damaged file; until then the damaged file is left as it is.
bool open_autosave_of_damaged(Shell& s, const fs::path& path, const Status& refused) {
    if (autosave_mutant("damaged-unoffered")) return false;
    const bool damaged = std::ranges::any_of(refused.diagnostics(), [](const Diagnostic& d) {
        return d.severity == Severity::Blocking && is_damaged_project_code(d.code);
    });
    std::error_code ec;
    const fs::path  autosave = persist::autosave_path_for(path);
    if (!damaged || !fs::exists(autosave, ec)) return false;
    const std::string name = echo::path_utf8(path.filename());
    const std::string when = autosaved_at(autosave);
    const std::string question = name + " is damaged and could not be opened. Its autosave"
                                 + (when.empty() ? std::string() : " from " + when)
                                 + " is beside it.\n\nOpen the autosave instead?\n\nThe damaged file stays as it is until you save.";
    if (!project_prompts().ask_recover(question)) return false;
    const Status recovered = recover_autosave_now(s, autosave, path);
    report(s, recovered, "Open the autosave of " + name);
    if (!recovered.ok()) return false;
    log(s, LogLevel::Warning, name + " was damaged, so its autosave was opened instead. Save to replace the damaged file.");
    return true;
}

}  // namespace

namespace {

fs::path g_from_older_version;   // the open project, until its first save

// This version writes <project>.unnamed beside every map it opens; 0.2.1 and older never did.
bool saved_by_older_version(const fs::path& project) {
    std::error_code ec;
    return fs::exists(project, ec) && !fs::exists(fs::path(project) += ".unnamed", ec);
}

// Older editors can't read what this one saves, so the first save over their file leaves a copy of it.
bool keep_older_original(Shell& s, const fs::path& project) {
    if (g_from_older_version.empty() || g_from_older_version != project) return true;
    const Result<fs::path> kept = ui::keep_older_copy(project);
    if (!kept.has_value()) {
        log(s, LogLevel::Error, "The map was not saved: " + kept.diagnostics().front().message + ". Free some space, or use File, Save as and pick another drive.");
        return false;
    }
    log(s, LogLevel::Success, "This map came from an older EchoConstruct. The old file is kept as " + echo::path_utf8(kept.value().filename()) + ".");
    g_from_older_version.clear();
    return true;
}

}  // namespace

// Older programs hand over "ARENA~1.EMK"; the files beside the map carry its long name.
static fs::path long_name(const fs::path& file) {
    wchar_t     name[MAX_PATH];
    const DWORD length = file.native().find(L'~') != std::wstring::npos ? ::GetLongPathNameW(file.c_str(), name, MAX_PATH) : 0;
    return length > 0 && length < MAX_PATH ? fs::path(name) : file;
}

static void open_exported_map(Shell& s, const fs::path& file) {
    const std::string name = echo::path_utf8(file.filename());
    if (s.settings.corpus.empty()) {
        message(s, "Choose your game in Settings first. An exported map opens on top of the game's files.");
        return;
    }
    set_opening_name(echo::path_utf8(file.stem()));
    const Status status = ui::open_map_file(s.controller, file, s.settings.corpus);
    if (status.ok()) {
        g_from_older_version.clear();
        std::string       text = ui::map_file_note();
        const std::string scripts = ui::opened_scripts_text(s.session());
        if (!scripts.empty()) text += " " + scripts;
        log(s, LogLevel::Info, text);
        opened_message(s, text);
    } else {
        hide_opening_card();
    }
    report(s, status, "Open exported map " + name);
}

void open_project(Shell& s, const fs::path& file) {
    if (!kChangesFiles && is_changes_map(file)) {
        (void)build_changes_map(s, file);   // says that this version can't
        return;
    }
    if (!resolve_unsaved(s, [file](Shell& shell) { open_project(shell, file); })) return;
    fs::path path = long_name(file);
    if (ui::is_exported_map(path)) return open_exported_map(s, path);
    if (is_changes_map(file)) {
        const std::optional<fs::path> built = build_changes_map(s, file);
        if (!built) return;
        path = *built;
    }
    const bool          older = saved_by_older_version(path);
    std::optional<bool> open_autosave;
    if (!ui::map_open_elsewhere(path)) {
        (void)ui::finish_started_save(path);   // it may be newer than the autosave; opening the map tells what is in its way
        std::error_code ec;
        if (fs::exists(path, ec) && ui::undecided_autosave(path)) open_autosave = ask_about_autosave(path);
    }
    if (open_autosave == true) {
        const Status recovered = recover_autosave_now(s, persist::autosave_path_for(path), path);
        report(s, recovered, "Open the autosave of " + echo::path_utf8(path.stem()));
        if (recovered.ok()) {
            g_from_older_version = older ? path : fs::path();
            remember_project(s, path);
            const std::string opened = "The autosave of " + echo::path_utf8(path.stem()) + " is open. Save to keep it.";
            log(s, LogLevel::Info, opened);
            const std::string more = opened_map_text(s, recovered);
            opened_message(s, more.empty() ? opened : opened + " " + more);
            return;
        }
    }
    ask_about_named_files(path);
    set_opening_name(echo::path_utf8(path.stem()));
    const Status status = s.controller.open_project(path);
    if (status.ok()) g_from_older_version = older ? path : fs::path();
    if (status.ok()) {
        for (const Diagnostic& d : s.session().diagnostics())
            if (d.code != "PRJ.MESH.COPIES_REPAIRED" && ui::finding_text(d.code).log_only) log(s, LogLevel::Info, d.message);
        if (const std::string scripts = ui::opened_scripts_text(s.session()); !scripts.empty()) log(s, LogLevel::Info, scripts);
        if (const std::string text = opened_map_text(s, status); !text.empty()) opened_message(s, text);
    }
    if (!status.ok()) hide_opening_card();   // a question may follow
    report(s, status, "Open project " + echo::path_utf8(path.filename()));
    if (status.ok() || open_autosave_of_damaged(s, path, status)) remember_project(s, path);
    if (status.ok() && open_autosave) keep_autosave_apart(s, path);
}

namespace {

// --selftest-ui6-damaged-open: a map file cut short opens from the autosave beside it, and a newer autosave is asked about once.
// --autosave-mutant damaged-unoffered skips the offer, so "open.damaged.autosave_offered" must FAIL.
int run_damaged_open_selftest(Shell& s, const SelftestArgs& args) {
    set_autosave_mutant(args.mutant("autosave"));
    int        failures = 0;
    const auto check = [&failures](bool ok, const char* what) {
        std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
        if (!ok) ++failures;
    };
    std::error_code ec;
    const fs::path  dir = fs::temp_directory_path(ec) / "echo_ui6_damaged_open";
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const fs::path project = dir / "damaged.emk2";
    const bool     saved = s.controller.new_project("emk2_ui6_test", "").ok() && s.controller.save_project(project).ok();
    // write_autosave writes the same container save does, so a copy of the save stands in for the autosave.
    const bool copied = saved && fs::copy_file(project, persist::autosave_path_for(project), fs::copy_options::overwrite_existing, ec);
    // Cut just past the header: the section table no longer fits (PRJ.READ.TRUNCATED).
    if (copied) fs::resize_file(project, 20, ec);
    check(copied && !ec, "open.damaged fixture: a saved map, its autosave, and the map cut short");

    ProjectPrompts&      prompts = project_prompts();
    const ProjectPrompts kept = prompts;
    bool                 asked = false;
    prompts.ask_unsaved = [](const std::string&) { return UnsavedChoice::DontSave; };
    prompts.ask_recover = [&asked](const std::string&) { return asked = true; };
    open_project(s, project);
    prompts = kept;
    check(asked && s.session().is_open() && fs::equivalent(s.session().project_path(), project, ec),
          "open.damaged.autosave_offered");

    const fs::path arena = dir / "arena.emk2", autosave = persist::autosave_path_for(arena), kept_map = dir / "arena (unsaved changes).emk2";
    int            questions = 0;
    const auto     open_after_crash = [&](std::optional<bool> answer) {
        s.controller.close();
        fs::copy_file(kept_map, autosave, fs::copy_options::overwrite_existing, ec);
        fs::last_write_time(autosave, fs::file_time_type::clock::now() + std::chrono::seconds(2), ec);
        prompts.ask_unsaved = [](const std::string&) { return UnsavedChoice::DontSave; };
        prompts.ask_autosave = [&questions, answer](const std::string&) { return ++questions, answer; };
        open_project(s, arena);
        prompts = kept;
    };
    s.controller.new_project("emk2_ui6_test", "");
    s.session().set_map_name("unsaved_work");
    const bool work = s.controller.save_project(kept_map).ok() && s.controller.new_project("emk2_ui6_test", "").ok();
    s.session().set_map_name("saved_work");
    check(work && s.controller.save_project(arena).ok(), "open.autosave fixture: a saved map and an autosave that is newer");
    open_after_crash(true);
    check(questions == 1 && s.session().map_name() == "unsaved_work" && s.session().project_path() == arena && fs::exists(autosave, ec), "open.autosave.opened");
    open_after_crash(false);
    check(questions == 2 && s.session().map_name() == "saved_work" && !fs::exists(autosave, ec) && fs::exists(dir / "arena (unsaved changes 2).emk2", ec)
              && std::ranges::count(s.settings.recent, dir / "arena (unsaved changes 2).emk2") == 1, "open.autosave.kept_apart");
    open_project(s, arena);
    check(questions == 2, "open.autosave.asked_once");

    set_autosave_mutant("");
    s.controller.close();
    fs::remove_all(dir, ec);
    std::printf("damaged open selftest: %d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}

const SelftestRegistration kDamagedOpenSelftest{"--selftest-ui6-damaged-open", run_damaged_open_selftest};

// --selftest-ui6-new-map: New Map from a game level keeps that level's own name, and fills in an empty one.
// --new-mutant rename-stock renames a game level's name, so "new.stock_name.accepted" must FAIL.
int run_new_map_selftest(Shell& s, const SelftestArgs& args) {
    g_new_mutant = std::string(args.mutant("new"));
    int        failures = 0;
    const auto check = [&failures](bool ok, const char* what) {
        std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
        if (!ok) ++failures;
    };
    const auto has = [](const Status& status, Severity severity, std::string_view code) {
        return std::ranges::any_of(status.diagnostics(), [&](const Diagnostic& d) { return d.severity == severity && d.code == code; });
    };
    ProjectPrompts&      prompts = project_prompts();
    const ProjectPrompts kept = prompts;
    prompts.ask_unsaved = [](const std::string&) { return UnsavedChoice::DontSave; };

    const Status stock = new_from_template(s, args.level, args.level);
    check(stock.ok() && has(stock, Severity::Info, "UI.NEW.STOCK_NAME") && s.session().map_name() == args.level,
          "new.stock_name.accepted");
    const Status unnamed = new_from_template(s, args.level, "");
    check(unnamed.ok() && has(unnamed, Severity::Info, "UI.NEW.MAP_NAME_DEFAULT") && s.session().is_open()
              && !s.session().map_name().empty() && refuse_map_name(s, s.session().map_name()).empty(),
          "new.empty_name.defaulted");

    prompts = kept;
    g_new_mutant.clear();
    s.controller.close();
    std::printf("new map selftest: %d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}

const SelftestRegistration kNewMapSelftest{"--selftest-ui6-new-map", run_new_map_selftest};

}  // namespace

void open_project_dialog(Shell& s) {
    const fs::path path = project_prompts().choose_file(false, {});
    if (!path.empty()) open_project(s, path);
}

static void save_as_now(Shell& s) {
    if (!s.session().is_open()) return;
    const std::string& named = s.session().map_name();
    const fs::path path = project_prompts().choose_file(true, (named.empty() ? default_map_name(s) : named) + ".emk2");
    if (path.empty() || !keep_older_original(s, path)) return;
    (void)keep_page_work(s);   // what can't go in stays unsaved on its page
    wait_for_autosave(s);   // a write still running would land after the save and read as unsaved work
    const fs::path untitled = untitled_project_path(s), previous = s.session().project_path();
    const Status status = s.controller.save_project(path);
    report(s, status, "Save " + echo::path_utf8(path.filename()));
    if (status.ok()) {
        if (!previous.empty() && !ui::undecided_autosave(previous)) remove_autosave_files(previous);   // its work is in the new map
        remove_autosave_files(untitled);
        remove_autosave_files(path);
        if (new_layout()) keep_map_picture(s);
        remember_project(s, path);
        log(s, LogLevel::Info, "Saved " + echo::path_utf8(path) + ".");
        if (ui::in_own_folder(path)) {
            ui::set_maps_home(path.parent_path().parent_path());
            save_settings(s);
            message(s, "Saved. Everything of this map is in its folder \"" + echo::path_utf8(path.parent_path().filename()) + "\".", "Show in folder",
                    [](Shell& shell) { show_in_explorer(shell.session().project_path(), true); });
        }
    }
}

void tick_store_carries(Shell& s) {
    for (const Diagnostic& d : ui::mated::take_store_carry_reports()) {
        log(s, LogLevel::Warning, d.message);
        if (s.close_after_carry && !g_mutant_exit_drops_carry_warning) s.exit_carry_warnings.push_back(d.message);
    }
}

bool settle_close_after_carry(Shell& s) {
    if (!s.close_after_carry) return false;
    const bool pending = ui::mated::store_carries_pending();
    tick_store_carries(s);   // after the check: a carry that had ended by then has filed its warning
    if (pending || !s.exit_carry_warnings.empty()) return true;
    s.close_after_carry = false;
    s.quit = true;
    return false;
}

void save_now(Shell& s) {
    if (!s.session().is_open()) return;
    const fs::path path = s.session().project_path();
    if (path.empty()) {
        save_as_now(s);
        return;
    }
    if (!keep_older_original(s, path)) return;
    (void)keep_page_work(s);
    wait_for_autosave(s);
    const Status status = s.controller.save_project(path);
    report(s, status, "Save " + echo::path_utf8(path.filename()));
    if (status.ok()) {
        remove_autosave_files(path);
        if (new_layout()) keep_map_picture(s);
        log(s, LogLevel::Info, "Saved " + echo::path_utf8(path) + ".");
    }
}

void save(Shell& s) { after_page_work(s, save_now); }
void save_as(Shell& s) { after_page_work(s, save_as_now); }

}  // namespace echo::shell
