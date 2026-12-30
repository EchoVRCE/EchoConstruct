// The start page: open something on the left, make a new map on the right, and the first run.
#include "maps_window.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>
#include <lucide_icons.h>

#include <echo/foundation/primitives.hpp>
#include <ui/generated_content.hpp>
#include <ui/new_map_choices.hpp>
#include <ui/quest_library.hpp>
#include <ui/share_info.hpp>
#include <ui/shell_layout.hpp>
#include <ui/user_templates.hpp>

#include "commands.hpp"
#include "file_editor_api.hpp"
#include "kit_imgui.hpp"
#include "map_pictures.hpp"
#include "panels.hpp"
#include "play_export.hpp"
#include "ready_lines.hpp"
#include "screens_page.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "wait_time.hpp"

namespace echo::shell {
namespace {

namespace fs = std::filesystem;

constexpr float kLeastTwoColumns = 760;   // narrower than this, New map goes under Open
constexpr float kLeastFormWidth = 430;
constexpr float kMostFormWidth = 620;
constexpr int   kOwnMapRows = 2;   // until "Show all"

struct MapsWindow {
    bool                making{};   // Create was pressed: the map is made once its line has been on screen
    std::string         making_from;   // the start that was picked then; another pick takes Create back
    int                 frames_shown{};
    int                 drawn_frame{};
    bool                all_own_maps{};
    fs::path            quest_restored;
    std::vector<OwnMap> own_maps;
    double              own_maps_read_at{-1.0};
};
MapsWindow g_maps;

// Runs to and fro while `share` is below 0.
void draw_progress_line(ImVec2 at, float width, float share) {
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const float h = px(3), swing = 0.5f - 0.5f * std::cos(static_cast<float>(ImGui::GetTime()) * 2.f);
    const float from = share < 0 ? swing * 0.7f : 0.f, to = share < 0 ? from + 0.3f : std::min(share, 1.f);
    draw->AddRectFilled(at, ImVec2(at.x + width, at.y + h), tok::border, h * 0.5f);
    draw->AddRectFilled(ImVec2(at.x + width * from, at.y), ImVec2(at.x + width * to, at.y + h), tok::accent, h * 0.5f);
}

bool draw_card_frame(const char* id, ImVec2 at, ImVec2 size, const PictureCard& card) {
    if (card.shares_corner) ImGui::SetNextItemAllowOverlap();
    const bool   clicked = ImGui::InvisibleButton(id, size);
    const bool   hovered = ImGui::IsItemHovered() && card.enabled;
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    const ImVec2 end{at.x + size.x, at.y + size.y};
    draw->AddRectFilled(at, end, ImGui::GetColorU32(hovered ? ImGuiCol_FrameBgHovered : ImGuiCol_FrameBg), px(6));
    if (card.chosen) draw->AddRect(at, end, tok::accent, px(6), 0, px(2));
    else if (hovered || ImGui::IsItemFocused()) draw->AddRect(at, end, tok::text_faint, px(6));
    return clicked;
}

std::string saved_when(fs::file_time_type written) {
    const auto at = std::chrono::time_point_cast<std::chrono::system_clock::duration>(std::chrono::clock_cast<std::chrono::system_clock>(written));
    const std::time_t saved = std::chrono::system_clock::to_time_t(at), now = std::time(nullptr);
    const std::time_t yesterday = now - 24 * 60 * 60;
    std::tm           t{}, today{}, before{};
    if (localtime_s(&t, &saved) != 0 || localtime_s(&today, &now) != 0 || localtime_s(&before, &yesterday) != 0) return {};
    const auto same_day = [&](const std::tm& d) { return d.tm_year == t.tm_year && d.tm_yday == t.tm_yday; };
    const char* form = same_day(today) ? "Today, %H:%M" : same_day(before) ? "Yesterday, %H:%M" : t.tm_year == today.tm_year ? "%d %B" : "%d %B %Y";
    char        text[64]{};
    return {text, std::strftime(text, sizeof text, form, &t)};
}

const char* kind_icon(std::string_view kind) {
    if (kind == "Arena") return ICON_LC_GOAL;
    if (kind == "Combat") return ICON_LC_CROSSHAIR;
    if (kind == "Lobby") return ICON_LC_USERS;
    if (kind == "Tutorial") return ICON_LC_GRADUATION_CAP;
    return ICON_LC_MAP;
}

void open_map_file(Shell& s, const fs::path& file) {
    close_window(s);
    open_project(s, file);
}

// The small button in a card's corner. Draw it after everything that asks about the card as the last item.
bool draw_corner_button(const PictureGrid& grid, ImVec2 card, const char* tip) {
    const float side = px(24);
    ImGui::SameLine();
    ImGui::SetCursorScreenPos(ImVec2(card.x + grid.size.x - side - px(4), card.y + px(4)));
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const bool   clicked = ImGui::InvisibleButton("##corner", ImVec2(side, side));
    const bool   hovered = ImGui::IsItemHovered();
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(at, ImVec2(at.x + side, at.y + side), hovered ? tok::accent : tok::bg_panel, px(4));
    const ImVec2 icon = ImGui::CalcTextSize(ICON_LC_COPY_PLUS);
    draw->AddText(ImVec2(at.x + (side - icon.x) * 0.5f, at.y + (side - icon.y) * 0.5f), hovered ? tok::bg_base : tok::text_dim, ICON_LC_COPY_PLUS);
    item_tooltip(tip);
    ImGui::SameLine();
    ImGui::SetCursorScreenPos(ImVec2(card.x + grid.size.x, card.y));
    ImGui::Dummy(ImVec2(0, grid.size.y));   // the row goes on as if the card were the last item
    return clicked;
}

void clear_recent(Shell& s) {
    s.settings.recent.clear();
    save_settings(s);
    g_maps.own_maps_read_at = -1.0;
}

void draw_own_maps(Shell& s) {
    const std::vector<OwnMap>& maps = own_maps(s);
    kit::SubHeading("Your maps");
    if (maps.empty()) return kit::TextDisabled(kit::format("%s", ui_text("maps_window.no_recent")));
    std::optional<fs::path> chosen, forgotten, copied;
    PictureGrid             grid = begin_picture_grid(px(140));
    const std::size_t       few = static_cast<std::size_t>(grid.columns) * kOwnMapRows;
    const std::size_t       shown = g_maps.all_own_maps ? maps.size() : std::min(maps.size(), few);
    for (std::size_t i = 0; i < shown; ++i) {
        const OwnMap& map = maps[i];
        ImGui::PushID(static_cast<int>(i));
        const bool   clicked = draw_picture_card(grid, {.picture = map.file, .icon = ICON_LC_MAP, .title = map.name, .below = map.saved, .enabled = map.present, .shares_corner = true});
        const ImVec2 at = ImGui::GetItemRectMin();
        if (clicked && map.present) chosen = map.file;
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) kit::SetTooltip(kit::format("%s", echo::path_utf8(map.file).c_str()));
        if (ImGui::BeginPopupContextItem("##own_map")) {
            if (map.present && kit::MenuItem(kit::label("Make a copy"))) copied = map.file;
            if (map.present && kit::MenuItem(kit::label("Show in folder"))) show_in_explorer(map.file, true);
            if (!map.present && kit::MenuItem(kit::label("Take off this list"))) forgotten = map.file;
            ImGui::EndPopup();
        }
        if (map.present && draw_corner_button(grid, at, "newmap.copy_map")) copied = map.file;
        ImGui::PopID();
    }
    end_picture_grid();
    if (maps.size() > few) {
        const std::string label = g_maps.all_own_maps ? std::string("Show fewer") : "Show all " + std::to_string(maps.size());
        if (kit::Button(ui::shown_text(label + "###all_maps"), kit::Kind::Tertiary, kit::Size::Sm)) g_maps.all_own_maps = !g_maps.all_own_maps;
        ImGui::SameLine();
    }
    if (!s.settings.recent.empty() && kit::Button("Clear recent", kit::Kind::Tertiary, kit::Size::Sm, "maps_window.clear_recent")) clear_recent(s);
    else if (s.settings.recent.empty()) ImGui::NewLine();
    if (copied) start_new_map_from(s, "own:" + echo::path_utf8(*copied));
    if (forgotten) {
        std::erase(s.settings.recent, *forgotten);
        save_settings(s);
        g_maps.own_maps_read_at = -1.0;
    }
    if (chosen) open_map_file(s, *chosen);
}

void restore_quest_folder(Shell& s) {
    ui::QuestLibrary& library = s.controller.quest_library();
    if (library.source() || s.settings.quest_packages.empty() || g_maps.quest_restored == s.settings.quest_packages) return;
    g_maps.quest_restored = s.settings.quest_packages;
    for (const Diagnostic& d : library.set_source(s.settings.quest_packages, s.settings.corpus).diagnostics()) log(s, log_level(d), d.message);
}

void pick_quest_level(Shell& s) {
    restore_quest_folder(s);
    ui::QuestLibrary& library = s.controller.quest_library();
    ChooseSpec        list;
    list.title = "Open a Quest level";
    list.empty = ui_text("maps_window.no_quest");
    list.browse = "Choose the Quest folder...";
    std::vector<std::string> names;
    for (const ui::QuestLevel& level : library.levels()) {
        if (!level.unavailable_reason.empty()) continue;
        list.rows.push_back({names.size(), level.quest_name, {}, ICON_LC_HEADSET});
        names.push_back(level.quest_name);
    }
    if (names.empty()) list.rows.push_back({0, "Get the files from my headset...", {}, ICON_LC_HEADSET});
    list.on_pick = [names = std::move(names)](Shell& shell, u64 key) {
        if (names.empty()) return open_headset_window(shell);
        close_window(shell);
        open_quest_level(shell, names[static_cast<std::size_t>(key)]);
    };
    list.on_browse = [](Shell& shell) {
        if (choose_quest_files(shell)) pick_quest_level(shell);
    };
    choose(s, std::move(list));
}

void draw_other_things_to_open(Shell& s) {
    if (kit::Button(ICON_LC_FOLDER_OPEN "  A map file...", kit::Kind::Secondary, kit::Size::Md, "maps_window.open_file")) {
        if (const fs::path file = project_prompts().choose_file(false, {}); !file.empty()) open_map_file(s, file);
    }
    kit::SameLineIfFits(kit::ButtonWidth(ICON_LC_HEADSET "  A Quest level..."));
    if (kit::Button(ICON_LC_HEADSET "  A Quest level...", kit::Kind::Secondary, kit::Size::Md, "maps_window.open_quest")) pick_quest_level(s);
    if (!s.session().is_open()) return;
    kit::SameLineIfFits(kit::ButtonWidth(ICON_LC_MONITOR "  A game menu screen..."));
    if (kit::Button(ICON_LC_MONITOR "  A game menu screen...", kit::Kind::Secondary, kit::Size::Md, "maps_window.menu_screen")) choose_menu_screen(s);
    kit::SameLineIfFits(kit::ButtonWidth(ICON_LC_FILE_CODE "  A game file..."));
    if (kit::Button(ICON_LC_FILE_CODE "  A game file...", kit::Kind::Secondary, kit::Size::Md, "maps_window.game_file")) {
        close_window(s);
        open_game_files(s);
    }
}

void draw_game_levels(Shell& s) {
    kit::SubHeading("Levels of the game");
    const std::vector<GameLevelCard> levels = game_level_cards(s);
    if (levels.empty()) return kit::TextWrapped(kit::format("%s", ui_text("maps_window.no_levels")));
    std::string chosen, copied;
    PictureGrid grid = begin_picture_grid(px(116));
    for (const GameLevelCard& level : levels) {
        ImGui::PushID(level.stem.c_str());
        const bool   clicked = draw_picture_card(grid, {.picture = level_picture_path(level.name), .icon = level.icon, .title = level.title, .below = level.below,
                                                        .enabled = level.can_open, .shares_corner = true});
        const ImVec2 at = ImGui::GetItemRectMin();
        if (clicked && level.can_open) chosen = level.stem;
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) kit::SetTooltip(ui::shown_text(level.tip));
        if (level.can_open && draw_corner_button(grid, at, "maps_window.copy_level")) copied = level.stem;
        ImGui::PopID();
    }
    end_picture_grid();
    if (!copied.empty()) start_new_map_from(s, "level:" + copied);
    if (chosen.empty()) return;
    close_window(s);
    open_level(s, chosen);
}

void draw_open_side(Shell& s) {
    draw_own_maps(s);
    ImGui::Spacing();
    draw_other_things_to_open(s);
    ImGui::Spacing();
    draw_game_levels(s);
    ImGui::Spacing();
    kit::SubHeading("Learn");
    draw_learn_links();
    ImGui::Spacing();
    draw_setup_card(s);
}

void draw_new_side(Shell& s) {
    kit::PageHeading("New map");
    draw_new_map_form(s);
}

// The blank and ready-made starts are made from the game's files after the first copy. A Create pressed before then waits.
bool waits_for_starting_maps() {
    if (!g_maps.making || !new_map_needs_templates()) return false;
    const ui::GeneratedContentStatus starts = ui::generated_content_status();
    if (starts.state == ui::GeneratedState::Failed) {
        g_maps.making = false;
        refuse_new_map(starts.message);
    }
    return starts.state == ui::GeneratedState::Working;
}

// Stands where Create map was, so the rest of the page can be used meanwhile.
void draw_waiting() {
    const float button_w = kit::ButtonWidth("Don't wait", kit::Kind::Secondary);
    const float left = ImGui::GetCursorPosX(), right = left + ImGui::GetContentRegionAvail().x, text_w = right - left - button_w - px(16);
    ImGui::BeginGroup();
    ImGui::PushTextWrapPos(left + text_w);
    kit::TextUnformatted("Your map opens by itself in a few minutes. Before the first one, the editor prepares itself once.");
    ImGui::PopTextWrapPos();
    draw_progress_line(ImGui::GetCursorScreenPos(), text_w, ui::generated_content_status().share);
    ImGui::Dummy(ImVec2(text_w, px(4)));
    ImGui::EndGroup();
    ImGui::SameLine();
    ImGui::SetCursorPosX(right - button_w);
    if (kit::Button("Don't wait", kit::Kind::Secondary)) g_maps.making = false;
}

void make_map(Shell& s) {
    g_maps.making = false;
    const Status made = make_chosen_map(s);
    const auto   has = [&](std::string_view code) { return std::ranges::any_of(made.diagnostics(), [&](const Diagnostic& d) { return d.code == code; }); };
    if (has("UI.NEW.CANCELLED") || !new_map_error().empty()) return;
    std::string note;
    for (const Diagnostic& d : made.diagnostics()) {
        if (d.code == "UI.NEW.BACKDROP") note = " " + d.message;
    }
    close_window(s);
    if (has("TEMPLATE.STARTER_STEP_SKIPPED") || has("TEMPLATE.STARTER_STEPS"))
        return error_message(s, s.session().map_name() + " is open, but a part of its starting map is missing. Check map names it.", "Check map", [](Shell& sh) { open_window(sh, "check_map"); });
    message(s, s.session().map_name() + " is ready. Drag something in from the Library below." + note);
}

bool shows_the_page(Shell& s) { return !game_copy_running() && !s.settings.corpus.empty(); }

void draw_maps(Shell& s) {
    if (!draw_game_setup(s)) return;
    // Closing the window while it waits drops the map it was going to make.
    const int frame = ImGui::GetFrameCount();
    if (std::exchange(g_maps.drawn_frame, frame) < frame - 5) {
        g_maps.making = false;
        g_maps.own_maps_read_at = -1.0;
        keep_level_picture(s);
    }
    if (g_maps.making && new_map_start() != g_maps.making_from) g_maps.making = false;
    if (g_maps.making && !waits_for_starting_maps() && g_maps.making) {
        // One frame shows the line, then the work holds the window.
        kit::TextWrapped("Making your map. It opens by itself in a moment; the window doesn't answer until then.");
        if (g_maps.frames_shown++ > 0) make_map(s);
        return;
    }
    const ImVec2 room = ImGui::GetContentRegionAvail();
    if (room.x < px(kLeastTwoColumns)) {
        draw_new_side(s);
        ImGui::Spacing();
        kit::PageHeading("Open");
        return draw_open_side(s);
    }
    const float gap = px(20), form = std::clamp(room.x * 0.42f, px(kLeastFormWidth), px(kMostFormWidth));
    ImGui::BeginChild("##open", ImVec2(room.x - form - gap, room.y));
    kit::ReserveScrollbar();
    kit::PageHeading("Open");
    draw_open_side(s);
    ImGui::EndChild();
    if (!window_is_open("maps")) return;   // a card opened something, and the picks below belong to the next page
    ImGui::SameLine(0.f, gap);
    const ImVec2 line = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddLine(ImVec2(line.x - gap * 0.5f, line.y), ImVec2(line.x - gap * 0.5f, line.y + room.y), tok::border);
    ImGui::BeginChild("##new", ImVec2(form, room.y));
    kit::ReserveScrollbar();
    draw_new_side(s);
    ImGui::EndChild();
}

void draw_footer(Shell& s) {
    if (!shows_the_page(s)) return;
    if (g_maps.making) {
        if (waits_for_starting_maps()) draw_waiting();
        return;
    }
    const float button_w = kit::ButtonWidth(ICON_LC_FILE_PLUS "  Create map", kit::Kind::Primary);
    const float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
    if (!new_map_error().empty()) {
        ImGui::PushTextWrapPos(right - button_w - px(16));
        ImGui::AlignTextToFramePadding();
        ImGui::PushStyleColor(ImGuiCol_Text, tok::error);
        kit::TextUnformatted(ui::shown_text(new_map_error()));
        ImGui::PopStyleColor();
        ImGui::PopTextWrapPos();
        ImGui::SameLine();
    }
    ImGui::SetCursorPosX(std::max(right - button_w, ImGui::GetCursorPosX()));
    if (!draw_create_map_button(s)) return;
    g_maps.making = true;
    g_maps.making_from = new_map_start();
    g_maps.frames_shown = 0;
}

// All of the editor while there is no map to look at, a window over the map after that.
ImVec2 window_size(const Shell& s) { return s.controller.session().is_open() ? ImVec2(1040, 780) : ImVec2(8000, 8000); }

const WindowRegistration kMapsWindow({.id = "maps", .title = "Maps", .size = {1040, 780}, .body = draw_maps, .footer = draw_footer, .size_now = window_size});

}  // namespace

PictureGrid begin_picture_grid(float least_card_width, bool second_line) {
    const float gap = px(10), room = ImGui::GetContentRegionAvail().x;
    PictureGrid grid;
    grid.second_line = second_line;
    grid.columns = std::max(1, static_cast<int>((room + gap) / (least_card_width + gap)));
    grid.size.x = (room - gap * static_cast<float>(grid.columns - 1)) / static_cast<float>(grid.columns);
    grid.size.y = grid.size.x * 9.f / 16.f + (second_line ? 2.f : 1.f) * ImGui::GetTextLineHeight() + px(second_line ? 16.f : 12.f);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {gap, gap});
    return grid;
}

void end_picture_grid() { ImGui::PopStyleVar(); }

bool draw_picture_card(PictureGrid& grid, const PictureCard& card) {
    if (grid.placed++ % grid.columns != 0) ImGui::SameLine();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const bool   clicked = draw_card_frame("##card", at, grid.size, card);
    if (!ImGui::IsItemVisible()) return clicked;   // its picture would push one that is in view out of the atlas
    const float picture_h = grid.size.x * 9.f / 16.f, line = ImGui::GetTextLineHeight(), right = at.x + grid.size.x - px(6);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw_map_picture(draw, card.picture, card.icon, {at.x + px(2), at.y + px(2)}, {grid.size.x - px(4), picture_h - px(2)});
    if (card.prepared) {
        const float foot = at.y + picture_h, strip = ImGui::GetTextLineHeight() + px(9);
        draw->AddRectFilled({at.x + px(2), foot - strip}, {at.x + grid.size.x - px(2), foot}, tok::bg_base);
        draw_card_line({at.x + px(8), foot - strip + px(2)}, right, tok::text_2, "Being prepared");
        draw_progress_line({at.x + px(8), foot - px(5)}, grid.size.x - px(16), *card.prepared);
    }
    draw_card_line({at.x + px(8), at.y + picture_h + px(5)}, right, card.enabled ? tok::text : tok::text_disabled, card.title);
    if (grid.second_line) draw_card_line({at.x + px(8), at.y + picture_h + px(7) + line}, right, tok::text_dim, card.below);
    return clicked;
}

void draw_card_line(ImVec2 at, float right, ImU32 colour, const std::string& text) {
    const ui::UserText shown = ui::shown_text(text);
    ImGui::PushStyleColor(ImGuiCol_Text, colour);
    ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), at, ImVec2(right, at.y + ImGui::GetTextLineHeight() + px(2)), right, right, shown.c_str(), nullptr,
                              nullptr);
    ImGui::PopStyleColor();
}

const std::vector<OwnMap>& own_maps(const Shell& s) {
    const double now = ImGui::GetTime();
    if (g_maps.own_maps_read_at >= 0.0 && now - g_maps.own_maps_read_at < 2.0) return g_maps.own_maps;
    std::vector<OwnMap> maps;
    const auto          add = [&](const fs::path& file) {
        if (std::ranges::any_of(maps, [&](const OwnMap& m) { return m.file == file; })) return;
        std::error_code          gone;
        const fs::file_time_type written = fs::last_write_time(file, gone);
        maps.push_back({file, echo::path_utf8(file.stem()), gone ? "The file is gone" : saved_when(written), gone ? fs::file_time_type::min() : written, !gone});
    };
    for (const fs::path& file : s.settings.recent) add(file);
    std::error_code ec;
    for (const fs::path& place : ui::maps_folders()) {
        for (const fs::directory_entry& folder : fs::directory_iterator(place, ec)) {
            std::error_code unreadable;
            if (ui::is_map_file(folder.path())) add(folder.path());
            else if (const fs::path file = folder.path() / folder.path().filename().concat(L".emk2"); fs::is_regular_file(file, unreadable)) add(file);
        }
    }
    std::ranges::stable_sort(maps, std::ranges::greater{}, &OwnMap::written);
    g_maps.own_maps = std::move(maps);
    g_maps.own_maps_read_at = now;
    return g_maps.own_maps;
}

std::vector<GameLevelCard> game_level_cards(const Shell& s) {
    const std::vector<ui::LevelMenuRow> rows = ui::level_menu_rows(s.levels);
    std::vector<GameLevelCard>          cards;
    for (const std::string_view kind : {"Arena", "Combat", "Lobby", "Tutorial", "Menu", ""}) {
        for (const ui::LevelMenuRow& row : rows) {
            if (level_kind(row.label) != kind) continue;
            const bool  can_open = row.unavailable.empty();
            std::string tip = can_open ? row.label : row.label + "\n" + std::string(row.unavailable);
            if (kind == "Lobby") tip += std::string("\n") + ui::kLobbyOnlyForYou;
            cards.push_back({row.stem, row.label, kind.empty() ? row.label : level_display_name(row.label),
                             can_open ? std::string(kind.empty() ? "No known name" : kind) : "Can't be opened", std::move(tip), kind_icon(kind), can_open});
        }
    }
    return cards;
}

}  // namespace echo::shell
