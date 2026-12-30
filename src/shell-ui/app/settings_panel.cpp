#include <windows.h>
#include <shobjidl.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <optional>
#include <string_view>

#include <imgui_internal.h>

#include "agent/agent_docs.hpp"
#include "agent_server.hpp"
#include "commands.hpp"
#include "keymap_user.hpp"
#include "panels.hpp"
#include "level_sections.hpp"
#include "play_panel.hpp"
#include "prefs_hooks.hpp"
#include "prefs_search.hpp"
#include "shortcuts_sheet.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "ui_mode.hpp"

#include <ui/layout_preference.hpp>
#include <ui/play_job.hpp>
#include <ui/play_preference.hpp>
#include <ui/quest_library.hpp>
#include <ui/view_fov.hpp>
#include <ui/publish_cdn.hpp>
#include <ui/shell_layout.hpp>

namespace echo::shell {
namespace fs = std::filesystem;
namespace {

std::string utf8(const fs::path& path) {
    const std::u8string text = path.u8string();
    return {text.begin(), text.end()};
}

}  // namespace

fs::path pick_folder(const fs::path& start) {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    fs::path      chosen;
    IFileOpenDialog* dialog = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
        DWORD options = 0;
        dialog->GetOptions(&options);
        dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        IShellItem* folder = nullptr;
        if (!start.empty() && SUCCEEDED(SHCreateItemFromParsingName(start.c_str(), nullptr, IID_PPV_ARGS(&folder)))) {
            dialog->SetFolder(folder);
            folder->Release();
        }
        IShellItem* result = nullptr;
        if (SUCCEEDED(dialog->Show(GetActiveWindow())) && SUCCEEDED(dialog->GetResult(&result))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(result->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                chosen = path;
                CoTaskMemFree(path);
            }
            result->Release();
        }
        dialog->Release();
    }
    if (SUCCEEDED(com)) CoUninitialize();
    return chosen;
}

namespace {

// One folder setting: a text field (empty = the automatic value, shown as the hint), Browse, and
// a reset to automatic. Returns true when the setting changed.
bool folder_row(const char* id, const char* label, const char* key, fs::path& value, const fs::path& automatic) {
    bool changed = false;
    ImGui::PushID(id);
    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted(kit::text(label));
    ImGui::SameLine(px(120));

    std::string       text = utf8(value);
    const std::string hint = automatic.empty() ? std::string("Not found") : "Automatic: " + utf8(automatic);
    const float buttons_w = px(96) + px(104) + ImGui::GetStyle().ItemSpacing.x * 2.f;
    ImGui::SetNextItemWidth(std::max(px(160), ImGui::GetContentRegionAvail().x - buttons_w));
    if (text_field(kit::label("##path"), text, kit::opt_text(hint.c_str()))) {
        value = fs::path(std::u8string(text.begin(), text.end()));
        changed = true;
    }
    item_tooltip(key);
    ImGui::SameLine();
    if (kit::Button(ICON_LC_FOLDER_OPEN "  Browse")) {
        if (fs::path picked = pick_folder(value.empty() ? automatic : value); !picked.empty()) {
            value = std::move(picked);
            changed = true;
        }
    }
    item_tooltip("settings.browse");
    ImGui::SameLine();
    kit::BeginDisabled(value.empty(), "why.settings.automatic");
    if (kit::Button(ICON_LC_REFRESH_CW "  Automatic")) {
        value.clear();
        changed = true;
    }
    kit::EndDisabled();
    item_tooltip("settings.automatic");
    ImGui::PopID();
    return changed;
}

std::optional<PrefSection> g_jump;
PrefSection                g_selected = PrefSection::Game;
std::array<char, 96>       g_query{};
PrefMatches                g_matches = match_prefs({});
std::array<std::optional<PrefSection>, kPrefRowCount> g_drawn_in{};

bool searching() { return g_query[0] != '\0'; }

void search_changed() {
    g_matches = match_prefs(g_query.data());
    if (g_matches.sections.test(static_cast<std::size_t>(g_selected))) return;
    for (std::size_t i = 0; i < kPrefSectionCount; ++i) {
        if (!g_matches.sections.test(i)) continue;
        g_selected = static_cast<PrefSection>(i);
        return;
    }
}

void section_anchor(PrefSection section) {
    if (g_jump != section) return;
    ImGui::SetScrollHereY(0.f);
    g_jump.reset();
}

void draw_layout_setting(Shell& s) {
    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted("Layout");
    ImGui::SameLine(px(120));
    if (kit::RadioButton("Classic", s.settings.ui_frame == UiFrame::Classic)) set_ui_frame_setting(s, UiFrame::Classic);
    item_tooltip("settings.layout_classic");
    ImGui::SameLine();
    if (kit::RadioButton("New", s.settings.ui_frame == UiFrame::New)) set_ui_frame_setting(s, UiFrame::New);
    item_tooltip("settings.layout_new");
    if (ui_frame_restart_pending(s)) {
        kit::BeginBanner(kit::Tone::Info, ui::shown_text(ui_text(s.settings.ui_frame == UiFrame::New ? "settings.layout_restart_new" : "settings.layout_restart_classic")));
        kit::EndBanner();
    }
}

// The menu's File > Open Quest Level > Choose the Quest data folder, as a row: the library keeps the folder and
// poll_quest_library saves it.
void draw_quest_folder_setting(Shell& s) {
    ui::QuestLibrary& library = s.controller.quest_library();
    const fs::path    folder = library.packages().empty() ? s.settings.quest_packages : library.packages();
    ImGui::PushID("quest");
    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted("Quest data folder");
    ImGui::SameLine(px(120));
    if (kit::Button(ICON_LC_FOLDER_OPEN "  Browse")) {
        if (const fs::path chosen = pick_folder(folder); !chosen.empty()) {
            for (const Diagnostic& d : library.set_source(chosen, s.settings.corpus).diagnostics())
                log(s, d.severity == Severity::Blocking ? LogLevel::Error : LogLevel::Warning, "Quest data: " + d.message);
        }
    }
    item_tooltip("settings.quest");
    ImGui::SameLine();
    kit::TextWrapped(kit::format("%s", folder.empty() ? ui_text("settings.quest_none") : utf8(folder).c_str()));
    ImGui::PopID();
}

void draw_game_folder_row() {
    PlaySettings&      settings = play_settings();
    static std::string game_folder_error;
    const fs::path     automatic_game = settings.game.empty() ? game_folder() : fs::path{};
    fs::path           entered_game = settings.game;
    if (folder_row("game", "Echo VR folder", "settings.game", entered_game, automatic_game)) {
        const Result<fs::path> accepted = ui::accept_game_folder_setting(entered_game);
        game_folder_error = accepted.has_value() ? std::string() : accepted.diagnostics().front().message;
        if (accepted.has_value()) {
            settings.game = accepted.value();
            if (settings.game.empty()) detected_game_folder();
            refresh_install_checks();
            save_play_settings();
        }
    }
    if (!game_folder_error.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, tok::warn);
        kit::TextWrapped(kit::format("%s", game_folder_error.c_str()));
        ImGui::PopStyleColor();
    }
}

void draw_author_row() {
    PlaySettings& settings = play_settings();
    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted("Author");
    ImGui::SameLine(px(120));
    std::array<char, 128> author{};
    std::snprintf(author.data(), author.size(), "%s", settings.author.c_str());
    ImGui::SetNextItemWidth(px(240));
    kit::InputText(kit::label("##author"), author.data(), author.size());
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        settings.author = author.data();
        save_play_settings();
    }
    item_tooltip("settings.author");
}

void draw_export_skill_row() {
    static std::string skill_status;
    if (kit::Button(ICON_LC_FOLDER "  Export skill...")) {
        if (const fs::path picked = pick_folder({}); !picked.empty()) {
            const fs::path folder = agent::skill_folder_in(picked);
            const std::optional<std::string> error = agent::docs().export_skill(folder, ECHO_VERSION);
            skill_status = error ? "Export failed: " + *error : "Wrote the agent skill to " + utf8(folder);
        }
    }
    kit::SetItemTooltip([&] { return kit::format("Writes SKILL.md and the agent docs for clients that load skills (for example %%USERPROFILE%%\\.claude\\skills)."); });
    if (!skill_status.empty()) kit::TextWrapped(kit::format("%s", skill_status.c_str()));
}

void draw_field_of_view_row(Shell& s) {
    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted("Field of view");
    ImGui::SameLine(px(120));
    f32 fov = ui::viewport_fov_deg();
    ImGui::SetNextItemWidth(px(240));
    if (kit::SliderFloat(kit::label("##fov"), &fov, ui::kViewFovMinDeg, ui::kViewFovMaxDeg, "%.0f deg")) ui::set_viewport_fov_deg(fov);
    if (ImGui::IsItemDeactivatedAfterEdit()) save_settings(s);
    item_tooltip("settings.fov");
}

void draw_panels_row(Shell& s) {
    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted("Panels");
    ImGui::SameLine(px(120));
    if (kit::RadioButton("Simple", s.settings.layout == PanelLayout::Simple)) set_panel_layout(s, PanelLayout::Simple);
    item_tooltip("menu.view.layout_simple");
    ImGui::SameLine();
    if (kit::RadioButton("Full", s.settings.layout == PanelLayout::Full)) set_panel_layout(s, PanelLayout::Full);
    item_tooltip("menu.view.layout_full");
}

void draw_advanced_everywhere_row(Shell& s) {
    bool& everywhere = s.settings.show_advanced_everywhere;
    if (switch_field(kit::label("Always show the advanced fields"), everywhere, everywhere)) {
        kit::set_show_advanced_everywhere(s.settings.show_advanced_everywhere);
        save_settings(s);
    }
    item_tooltip("settings.advanced_everywhere");
}

void draw_autosave_row(Shell& s) {
    if (kit::Checkbox(kit::label("Autosave unsaved changes"), &s.settings.autosave)) save_settings(s);
    kit::SetItemTooltip("Writes your unsaved work to a recovery file beside the project (never over it), so a crash loses at most a few minutes.");
    kit::BeginDisabled(!s.settings.autosave, "why.settings.autosave_off");
    int minutes = static_cast<int>(std::max(s.settings.autosave_seconds / 60, 1u));
    ImGui::SetNextItemWidth(px(160));
    if (kit::SliderInt(kit::label("##autosave_minutes"), &minutes, 1, static_cast<int>(kMaxAutosaveSeconds / 60), "every %d min",
                         ImGuiSliderFlags_AlwaysClamp)) {
        s.settings.autosave_seconds = static_cast<u32>(minutes) * 60;
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) save_settings(s);
    kit::SetItemTooltip("How long after your first unsaved change the autosave runs. Many edits in a row autosave sooner.");
    kit::EndDisabled();
}

// The colours change at once; the style and text size from the next frame (theme.cpp).
void change_interface(const InterfacePrefs& prefs, bool save = true) {
    set_interface_prefs(prefs, save);
    set_theme_options(prefs.theme);
}

void draw_text_size_row() {
    InterfacePrefs prefs = interface_prefs();
    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted("Text size");
    ImGui::SameLine(px(120));
    for (const u16 percent : kTextPercents) {
        char label[16];
        std::snprintf(label, sizeof label, "%u%%", static_cast<unsigned>(percent));
        if (kit::RadioButton(ui::shown_text(label), prefs.theme.text_percent == percent) && prefs.theme.text_percent != percent) {
            prefs.theme.text_percent = percent;
            change_interface(prefs);
        }
        item_tooltip("settings.text_size");
        ImGui::SameLine();
    }
    ImGui::NewLine();
}

void draw_colour_blind_row() {
    InterfacePrefs prefs = interface_prefs();
    bool           on = prefs.theme.palette == Palette::ColourBlind;
    if (kit::Checkbox(kit::label("Colour-blind safe colours"), &on)) {
        prefs.theme.palette = on ? Palette::ColourBlind : Palette::Standard;
        change_interface(prefs);
    }
    item_tooltip("settings.colour_blind");
}

void draw_high_contrast_row() {
    InterfacePrefs prefs = interface_prefs();
    if (kit::Checkbox(kit::label("High contrast"), &prefs.theme.high_contrast)) change_interface(prefs);
    item_tooltip("settings.high_contrast");
}

bool speed_slider(const char* label, float& speed) {
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + px(120));
    ImGui::SetNextItemWidth(px(240));
    return kit::SliderFloat(kit::gated_label(label), &speed, kMinMouseSpeed, kMaxMouseSpeed, "%.2fx", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_Logarithmic);
}

// A slider saves when it is let go; while it moves, the camera already uses the value.
void draw_mouse_row() {
    InterfacePrefs prefs = interface_prefs();
    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted("Mouse");
    ImGui::SameLine(px(120));
    if (kit::Checkbox(kit::label("Invert Y"), &prefs.mouse.invert_y)) change_interface(prefs);
    item_tooltip("settings.mouse_invert_y");
    if (speed_slider("Orbit speed", prefs.mouse.orbit_speed)) change_interface(prefs, false);
    if (ImGui::IsItemDeactivatedAfterEdit()) change_interface(prefs);
    item_tooltip("settings.mouse_orbit_speed");
    if (speed_slider("Fly speed", prefs.mouse.fly_speed)) change_interface(prefs, false);
    if (ImGui::IsItemDeactivatedAfterEdit()) change_interface(prefs);
    item_tooltip("settings.mouse_fly_speed");
}

std::optional<Command> g_capturing;
int                    g_capture_frames = 0;
std::string            g_key_message;
bool                   g_key_message_ok = false;

void key_message(std::string text, bool ok) {
    g_key_message = std::move(text);
    g_key_message_ok = ok;
}

// The first key pressed this frame, with the modifiers held; none while only modifiers are down.
std::optional<ImGuiKeyChord> pressed_chord() {
    for (int key = ImGuiKey_NamedKey_BEGIN; key < ImGuiKey_Keyboard_END; ++key) {
        const ImGuiKey k = static_cast<ImGuiKey>(key);
        if (ImGui::IsLRModKey(k) || !ImGui::IsKeyPressed(k, false)) continue;
        return ImGui::GetIO().KeyMods | key;
    }
    return std::nullopt;
}

// An active text field while the key is captured: handle_shortcuts stands aside for text input, so the chord the
// user presses is bound rather than run.
void draw_key_capture(const CommandInfo& info) {
    static char sink[4] = {};
    sink[0] = '\0';
    if (g_capture_frames++ == 0) ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(-1);
    kit::InputTextWithHint(kit::label("##capture"), kit::opt_text(ui_text("settings.keys_press")), sink, sizeof sink);
    // Focus lands a frame or two after the request; after that, a field that lost it was clicked away from.
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || (g_capture_frames > 3 && !ImGui::IsItemActive())) {
        g_capturing.reset();
        return;
    }
    const std::optional<ImGuiKeyChord> chord = pressed_chord();
    if (!chord) return;
    g_capturing.reset();
    const KeyBindResult bound = bind_key(command_table(), info.id, *chord);
    key_message(bound.ok ? std::string(info.label) + " now runs on " + chord_text(*chord) + "." : bound.refusal, bound.ok);
}

void draw_key_row(const CommandInfo& info) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::AlignTextToFramePadding();
    kit::Text(kit::format("%s  %s", info.icon, info.label));
    ImGui::TableNextColumn();
    const ImGuiKeyChord key = effective_chord(info.id, info.chord);
    const ImGuiKeyChord second = effective_second_chord(info.id, info.chord2);
    if (g_capturing == info.id) {
        draw_key_capture(info);
    } else {
        std::string text = key == 0 ? std::string() : chord_text(key);
        if (second != 0) text += (text.empty() ? "" : ", ") + chord_text(second);
        if (key == 0 && info.id == Command::Exit && !key_is_user_bound(info.id)) text = "Alt+F4 (Windows)";
        ImGui::AlignTextToFramePadding();
        ImGui::PushStyleColor(ImGuiCol_Text, key_is_user_bound(info.id) ? tok::accent : text.empty() ? tok::text_faint : tok::text);
        kit::TextUnformatted(kit::gated_text(text.empty() ? "None" : text.c_str()));
        ImGui::PopStyleColor();
    }
    ImGui::TableNextColumn();
    if (kit::Button("Rebind", kit::Kind::Secondary, kit::Size::Sm)) {
        g_capturing = info.id;
        g_capture_frames = 0;
        g_key_message.clear();
    }
    item_tooltip("settings.keys_rebind");
    if (key != 0 || second != 0) {
        ImGui::SameLine();
        if (kit::Button("Clear", kit::Kind::Tertiary, kit::Size::Sm)) {
            unbind_key(info.id);
            key_message(std::string(info.label) + " has no key now.", true);
        }
        item_tooltip("settings.keys_clear");
    }
    if (key_is_user_bound(info.id)) {
        ImGui::SameLine();
        if (kit::Button("Reset", kit::Kind::Tertiary, kit::Size::Sm)) {
            reset_key(info.id);
            key_message(std::string(info.label) + " is back to its stock key.", true);
        }
        item_tooltip("settings.keys_reset");
    }
}

std::array<char, 64> g_key_query{};

bool key_row_shown(const CommandInfo& info, std::string_view query) {
    const auto same = [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); };
    const auto has = [&](std::string_view text) { return !std::ranges::search(text, query, same).empty(); };
    return query.empty() || has(info.label) || has(chord_text(effective_chord(info.id, info.chord)));
}

void draw_keys_row() {
    resolve_key_bindings(command_table());
    kit::TextWrapped(kit::format("%s", ui_text("settings.keys_intro")));
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - kit::ButtonWidth(ICON_LC_REFRESH_CW "  Reset all") - ImGui::GetStyle().ItemSpacing.x);
    (void)kit::SearchField("##key_search", g_key_query.data(), g_key_query.size(), "Find a command or a key");
    ImGui::SameLine();
    if (kit::Button(ICON_LC_REFRESH_CW "  Reset all")) {
        reset_all_keys();
        g_capturing.reset();
        key_message("Every shortcut is back to its stock key.", true);
    }
    item_tooltip("settings.keys_reset_all");
    if (!g_key_message.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, g_key_message_ok ? tok::ok : tok::warn);
        kit::TextWrapped(kit::format("%s", g_key_message.c_str()));
        ImGui::PopStyleColor();
    }
    const std::string_view query = g_key_query.data();
    bool                   any = false;
    for (std::size_t group = 0; group < shortcut_groups().size(); ++group) {
        const auto in_group = [&](const CommandInfo& info) { return shortcut_group_of(info.text_key) == group && key_row_shown(info, query); };
        if (std::ranges::none_of(command_table(), in_group)) continue;
        any = true;
        kit::SubHeading(ui::shown_text(shortcut_groups()[group].name));
        ImGui::PushID(static_cast<int>(group));
        if (ImGui::BeginTable("##keys", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp)) {
            kit::TableSetupColumn(kit::label("Command"), ImGuiTableColumnFlags_WidthStretch);
            kit::TableSetupColumn(kit::label("Key"), ImGuiTableColumnFlags_WidthFixed, px(170));
            kit::TableSetupColumn(kit::label("##actions"), ImGuiTableColumnFlags_WidthFixed, px(190));
            for (const CommandInfo& info : command_table()) {
                if (!in_group(info)) continue;
                ImGui::PushID(static_cast<int>(info.id));
                draw_key_row(info);
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        ImGui::PopID();
    }
    if (!any) kit::TextDisabled("No command or key has that name.");
}

void draw_row(Shell& s, PrefRow row) {
    switch (row) {
        case PrefRow::GameFolder: draw_game_folder_row(); break;
        case PrefRow::MapsFolder: {
            ImGui::AlignTextToFramePadding();
            kit::TextUnformatted("Maps folder");
            ImGui::SameLine(px(120));
            const fs::path maps = default_maps_folder();
            kit::TextWrapped(kit::format("%s", maps.empty() ? "none until the editor knows your Echo VR folder: the maps go into its bin\\win10\\plugins\\echomaps\\maps" : utf8(maps).c_str()));
            item_tooltip("settings.maps");
            break;
        }
        case PrefRow::ExtractFolder:
            if (!new_layout()) kit::SubHeading("Extracted game files");   // the Settings window has its own
            draw_extract_folder_setting(s);
            break;
        case PrefRow::QuestFolder: draw_quest_folder_setting(s); break;
        case PrefRow::Author: draw_author_row(); break;
        case PrefRow::LaunchArgs: draw_launch_args_setting(s); break;
        case PrefRow::BakeBeforePlay: draw_bake_before_play(); break;
        case PrefRow::FullRebake: draw_full_rebake_on_export(); break;
        case PrefRow::Compiler: draw_toolchain_section(); break;
        case PrefRow::CompilerSetup:
            if (kit::Button(ICON_LC_LIST_CHECKS "  Open the setup page")) open_first_run_at_toolchain();
            break;
        case PrefRow::AgentServer: draw_agent_server_setting(s); break;
        case PrefRow::ExportSkill: draw_export_skill_row(); break;
        case PrefRow::FieldOfView: draw_field_of_view_row(s); break;
        case PrefRow::Layout: draw_layout_setting(s); break;
        case PrefRow::Panels: draw_panels_row(s); break;
        case PrefRow::AdvancedEverywhere:
            draw_advanced_everywhere_row(s);
            break;
        case PrefRow::Autosave: draw_autosave_row(s); break;
        case PrefRow::UnbakedMovables: draw_unbaked_movables_setting(); break;
        case PrefRow::SkipVersionCheck: draw_game_version_check_setting(); break;
        case PrefRow::TextSize: draw_text_size_row(); break;
        case PrefRow::ColourBlind: draw_colour_blind_row(); break;
        case PrefRow::HighContrast: draw_high_contrast_row(); break;
        case PrefRow::Mouse: draw_mouse_row(); break;
        case PrefRow::Keys: draw_keys_row(); break;
    }
}

// The section's rows in table order; while a search runs, the rows it found get an accent outline.
void draw_section(Shell& s, PrefSection section) {
    section_anchor(section);
    if (section == PrefSection::Experimental) {
        ImGui::PushStyleColor(ImGuiCol_Text, tok::warn);
        kit::TextWrapped(kit::format("%s", ui_text("settings.experimental")));
        ImGui::PopStyleColor();
    }
    for (const PrefRowInfo& info : pref_rows()) {
        if (drawn_section(info.row) != section) continue;
        const std::size_t index = static_cast<std::size_t>(info.row);
        ImGui::PushID(static_cast<int>(index));
        ImGui::BeginGroup();
        draw_row(s, info.row);
        ImGui::EndGroup();
        ImGui::PopID();
        if (searching() && g_matches.rows.test(index)) {
            const ImVec2 pad(px(4), px(2));
            ImGui::GetWindowDrawList()->AddRect(ImGui::GetItemRectMin() - pad, ImGui::GetItemRectMax() + pad, tok::accent, px(4), 0, px(1.5f));
        }
        g_drawn_in[index] = section;
    }
}

void draw_search(const char* id) {
    ImGui::SetNextItemWidth(-1);
    if (kit::SearchField(ui::shown_text(id), g_query.data(), g_query.size(), ui::shown_text(ui_text("settings.search")))) search_changed();
}

// Classic: the docked Preferences panel, every section one after the other.
void draw_settings(Shell& s) {
    g_drawn_in.fill(std::nullopt);
    draw_search("##settings_search");
    if (g_matches.sections.none()) {
        kit::EmptyState(ICON_LC_SEARCH, ui::shown_text(ui_text("settings.search_none")), nullptr);
        return;
    }
    for (std::size_t i = 0; i < kPrefSectionCount; ++i) {
        if (!g_matches.sections.test(i)) continue;
        ImGui::Spacing();
        kit::PushFont(kit::Font::Title);
        kit::TextUnformatted(kit::text(pref_section_title(static_cast<PrefSection>(i))));
        kit::PopFont();
        draw_section(s, static_cast<PrefSection>(i));
    }
}

// The new frame's Preferences window: first shown at 1020 x 720 (the work area permitting), then where the user left it.
void size_on_first_use() {
    static bool checked = false;
    if (checked) return;
    checked = true;
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (ImGui::FindWindowSettingsByID(window->ID) != nullptr) return;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const ImVec2 size(std::min(px(1020), vp->WorkSize.x * 0.95f), std::min(px(720), vp->WorkSize.y * 0.95f));
    ImGui::SetWindowSize(size, ImGuiCond_Always);
    ImGui::SetWindowPos(ImVec2(vp->GetCenter().x - size.x * 0.5f, vp->GetCenter().y - size.y * 0.5f), ImGuiCond_Always);
}

void draw_preferences_window(Shell& s) {
    size_on_first_use();
    g_drawn_in.fill(std::nullopt);
    ImGui::BeginChild("##prefs_nav", ImVec2(px(220), 0.f), ImGuiChildFlags_None);
    draw_search("##prefs_search");
    ImGui::Spacing();
    for (std::size_t i = 0; i < kPrefSectionCount; ++i) {
        if (!g_matches.sections.test(i)) continue;
        const PrefSection section = static_cast<PrefSection>(i);
        const char*       title = pref_section_title(section);
        if (kit::NavItem(ui::shown_text(title), section == g_selected)) {
            g_selected = section;
            g_jump = section;
        }
    }
    ImGui::EndChild();
    ImGui::SameLine(0.f, px(16));
    ImGui::BeginChild("##prefs_body", ImVec2(0.f, 0.f), ImGuiChildFlags_None);
    if (g_matches.sections.none()) {
        kit::EmptyState(ICON_LC_SEARCH, ui::shown_text(ui_text("settings.search_none")), nullptr);
    } else {
        kit::PageHeading(ui::shown_text(pref_section_title(g_selected)));
        draw_section(s, g_selected);
    }
    ImGui::EndChild();
}

const PanelRegistration kSettingsPanel{{
    .id = "Settings",
    .title = "Preferences",
    .icon = ICON_LC_SETTINGS,
    .slot = DockSlot::RightLower,
    .order = 4,
    .body = draw_settings,
    .alias_of = "Preferences",
}};

const PanelRegistration kPreferencesPanel{{
    .id = "Preferences",
    .title = "Preferences",
    .icon = ICON_LC_SETTINGS,
    .slot = DockSlot::Floating,
    .order = 4,
    .body = draw_preferences_window,
    .starts_closed = true,
    .frames = kNewFrame,
}};

void apply_play_pref_requests() {
    const ui::PlayPrefRequest asked = ui::take_play_pref_requests();
    PlaySettings&             settings = play_settings();
    if (asked.mask != 0) {
        const auto take = [&](ui::PlayPref pref, bool& value) {
            if ((asked.mask & ui::play_pref_bit(pref)) != 0) value = (asked.values & ui::play_pref_bit(pref)) != 0;
        };
        take(ui::PlayPref::BakeBeforePlay, settings.bake_before_play);
        take(ui::PlayPref::FullRebakeOnExport, settings.full_rebake_on_export);
        take(ui::PlayPref::AllowUnbakedMovables, settings.allow_unbaked_movables);
        take(ui::PlayPref::CheckGameVersion, settings.check_game_version);
        save_play_settings();
    }
    const auto bit = [](ui::PlayPref pref, bool on) { return on ? ui::play_pref_bit(pref) : u8{0}; };
    ui::publish_play_prefs(static_cast<u8>(bit(ui::PlayPref::BakeBeforePlay, settings.bake_before_play)
                                           | bit(ui::PlayPref::FullRebakeOnExport, settings.full_rebake_on_export)
                                           | bit(ui::PlayPref::AllowUnbakedMovables, settings.allow_unbaked_movables)
                                           | bit(ui::PlayPref::CheckGameVersion, settings.check_game_version)));
}

}  // namespace

static const char* settings_page(PrefSection section) {
    switch (section) {
        case PrefSection::Agents: return "assistant";
        case PrefSection::Camera: return "camera";
        case PrefSection::Interface: return "look";
        case PrefSection::Keys: return "keys";
        case PrefSection::Experimental: return "advanced";
        case PrefSection::Game:
        case PrefSection::PlayExport:
        case PrefSection::Bake:
        case PrefSection::Compiler: break;
    }
    return "game";
}

void open_preferences(Shell& s, PrefSection section) {
    if (new_layout()) return open_window(s, "settings", settings_page(section));
    g_query[0] = '\0';
    g_matches = match_prefs({});
    g_selected = g_mutant_prefs_ignore_section ? PrefSection::PlayExport : section;
    g_jump = g_selected;
    show_panel("Settings");
}

void open_level_settings(Shell& s) { open_level_name(s); }

void draw_preference_row(Shell& s, PrefRow row) {
    ImGui::PushID(static_cast<int>(row));
    draw_row(s, row);
    ImGui::PopID();
}

bool ui_frame_restart_pending(const Shell& s) { return (s.settings.ui_frame == UiFrame::New) != new_frame(); }

void set_ui_frame_setting(Shell& s, UiFrame frame) {
    if (s.settings.ui_frame == frame) return;
    s.settings.ui_frame = frame;
    if (!g_mutant_layout_unsaved) save_settings(s);
    if (!ui_frame_restart_pending(s)) log(s, LogLevel::Info, "Layout: back to the one this session uses.");
    else log(s, LogLevel::Info, frame == UiFrame::New ? "The new layout starts the next time EchoConstruct opens."
                                                      : "The classic layout returns the next time EchoConstruct opens.");
}

void follow_preferences(Shell& s) {
    ui::publish_layout({.new_layout = s.settings.ui_frame == UiFrame::New, .new_layout_running = new_frame()});
    kit::set_show_advanced_everywhere(s.settings.show_advanced_everywhere);
    apply_play_pref_requests();
    resolve_key_bindings(command_table());
    apply_pending_theme();
    if (const std::string notice = take_interface_prefs_notice(); !notice.empty()) log(s, LogLevel::Info, notice);
}

}  // namespace echo::shell
