// Map settings: the seven closed sections Details shows while nothing is selected. General is written here; the others
// are put together from the section files that own their rules.
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <commdlg.h>

#include <imgui.h>

#include <echo/distribution/identities.hpp>
#include <echo/document-model/mode_spec.hpp>
#include <ui/audio_parts.hpp>
#include <ui/cosmetic_display.hpp>
#include <ui/gamemode_checks.hpp>
#include <ui/gamemode_ready.hpp>
#include <ui/gamemode_view.hpp>
#include <ui/publish_info.hpp>
#include <ui/shell_layout.hpp>

#include "commands.hpp"
#include "gamemode_page.hpp"
#include "level_rules_shared.hpp"
#include "level_sections.hpp"
#include "maps_window.hpp"
#include "light_sections.hpp"
#include "panels.hpp"
#include "play_export.hpp"
#include "play_panel.hpp"
#include "publish_meta.hpp"
#include "rules_field_row.hpp"
#include "rules_sections.hpp"
#include "sound_zones_card.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {

void draw_outfits(Shell&);            // cosmetics_panel.cpp
void draw_cosmetics_panel(Shell&);    // cosmetics_panel.cpp

namespace {

namespace fs = std::filesystem;
namespace gm = ui::gamemode;
namespace gp = model::gameplay;

constexpr float kLabel = 96;

std::string why_not(const Status& status) {
    return status.diagnostics().empty() ? kNoReason : status.diagnostics().front().message;
}

void say_if_refused(Shell& s, const Status& status) {
    if (!status.ok()) message(s, why_not(status));
}

void note(const char* text) { level_rules::dim_text(text); }

// ---- General

struct MapInfo {
    fs::path        project;   // empty: the map was never saved
    u64             generation{~u64{0}};
    ui::PublishInfo info;
    bool            has_picture{};
    std::string     problem;
};

MapInfo& map_info(Shell& s) {
    static MapInfo map;
    const fs::path project = s.session().project_path();
    if (map.project == project && map.generation == ui::publish_generation()) return map;
    map = {.project = project, .generation = ui::publish_generation()};
    if (project.empty()) return map;
    Result<ui::PublishInfo> read = ui::read_publish_info(project);
    if (read.has_value()) map.info = std::move(read.value());
    else map.problem = read.diagnostics().empty() ? "The map's info could not be read." : read.diagnostics().front().message;
    map.has_picture = !project_thumbnail_path(project).empty();
    return map;
}

fs::path choose_picture_file() {
    wchar_t       file[MAX_PATH] = L"";
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = GetActiveWindow();
    ofn.lpstrFilter = L"PNG picture (*.png)\0*.png\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    return GetOpenFileNameW(&ofn) ? fs::path(file) : fs::path{};
}

void report_picture(Shell& s, const Status& set) { message(s, set.ok() ? "The map's picture is set." : why_not(set)); }

void draw_name_field(Shell& s, MapInfo& map) {
    const std::string before = s.session().map_name();
    std::string       name = before;
    // The game's own level has no name of the user's yet: what it is stands in the empty field.
    const bool        stock = s.session().is_stock_name(name);
    const std::string hint = stock ? level_display_name(name) : "Name your map";
    if (stock) name.clear();
    if (!text_field(kit::label("Name"), name, kit::opt_text(hint.c_str()))) return;
    if (stock && name.empty()) return;
    if (const std::string why = rename_level(s, name); !why.empty()) return refuse_field(why);
    // The title follows the name until somebody types another one.
    const bool follows = map.info.title.empty() || map.info.title == before;
    if (map.project.empty() || !map.problem.empty() || !follows || map.info.title == name) return;
    map.info.title = name;
    say_if_refused(s, ui::write_publish_info(map.project, map.info));
}

void draw_map_info(Shell& s, MapInfo& map) {
    if (map.project.empty()) return note("Save the map first. Then you can set its title, who made it, its version, description and picture here.");
    if (!map.problem.empty()) return note(map.problem.c_str());
    ui::PublishInfo   next = map.info;
    const std::string name = s.session().is_stock_name(s.session().map_name()) ? level_display_name(s.session().map_name()) : s.session().map_name();
    bool              changed = text_field(kit::label("Title"), next.title, kit::opt_text(name.c_str()));
    item_tooltip("publish.title");
    if (text_field(kit::label("Made by"), next.author, kit::opt_text(play_settings().author.c_str()))) {
        changed = true;
        play_settings().author = next.author;   // the next new map starts with it
        save_play_settings();
    }
    changed |= text_field(kit::label("Version"), next.version, "1");
    changed |= switch_field(kit::label("Next version on each Export"), next.auto_bump, next.auto_bump);
    changed |= text_field(kit::label("Description"), next.description, "What players read about the map", 4);
    std::string tags = ui::join_tags(next.tags);
    if (text_field(kit::label("Tags"), tags, "arena, small, night")) {
        next.tags = ui::parse_tags(tags);
        changed = true;
    }
    if (changed) {
        map.info = std::move(next);
        say_if_refused(s, ui::write_publish_info(map.project, map.info));
    }

    level_rules::row_label("Picture", px(kLabel));
    if (kit::Button("Use this view", kit::Kind::Secondary, kit::Size::Sm, "publish.use_view")) report_picture(s, capture_view_thumbnail(s));
    ImGui::SameLine();
    if (kit::Button("Choose a file...", kit::Kind::Secondary, kit::Size::Sm, "publish.choose_picture")) {
        if (const fs::path picked = choose_picture_file(); !picked.empty()) report_picture(s, ui::set_thumbnail_from_file(map.project, picked));
    }
    for (const ui::PublishNote& problem : ui::publish_notes(map.info, map.has_picture)) {
        if (problem.blocking) note(problem.text.c_str());
    }
}

void draw_general(Shell& s) {
    if (!s.session().is_open()) return note("Open a map first.");
    MapInfo& map = map_info(s);
    draw_name_field(s, map);
    draw_map_info(s, map);
}

std::string general_answer(Shell& s) {
    if (!s.session().is_open()) return {};
    return level_title(s);
}

// ---- Teams

void draw_teams(Shell& s) {
    if (!s.session().is_open()) return note("Open a map first.");
    draw_team_findings(s);
    draw_spawns(s, gameplay_pieces(s));
    draw_pieces(s, gameplay_pieces(s), rules_preset(s).mode);
}

std::string teams_answer(Shell& s) {
    if (!s.session().is_open()) return {};
    const gp::Gameplay& pieces = gameplay_pieces(s);
    const std::size_t   blue = pieces.count(gp::Team::Blue);
    const std::size_t   orange = pieces.count(gp::Team::Orange);
    if (blue + orange > 0) return std::to_string(blue) + " blue, " + std::to_string(orange) + " orange spawns";
    // The game's combat levels keep one pool of spawns that both teams use, in the slots arena gives to spectators.
    const bool        combat = rules_preset(s).mode == gp::Mode::Combat;
    const std::size_t shared = combat ? pieces.count(gp::Team::Spectator) : 0;
    const std::size_t spawns = shared + pieces.count(gp::Team::Social) + pieces.count(gp::SpawnKind::Primary) + pieces.count(gp::SpawnKind::Other);
    if (spawns == 0) return "No spawns yet";
    return std::to_string(spawns) + (spawns == 1 ? " spawn" : " spawns") + (combat ? " for both teams" : "");
}

// ---- Backdrop, sky and fog

void draw_sky(Shell& s) {
    if (!s.session().is_open()) return note("Open a map first.");
    draw_backdrop(s);
    kit::SubHeading("Sky light");
    draw_environment_light_body(s, px(kLabel));
    kit::SubHeading("Fog");
    draw_fog_body(s, px(kLabel));
    kit::SubHeading("Glow and contrast");
    draw_post_process_body(s, px(kLabel));
}

std::string sky_answer(Shell& s) {
    if (!s.session().is_open()) return {};
    const model::Document& doc = s.controller.document();
    const bool             light = s.session().environment_light().intensity > 0;
    const bool             backdrop = !doc.backdrop_source.level.empty() || !doc.hidden_backdrop.empty();
    if (map_has_no_backdrop(s)) return light ? "Own light, no backdrop" : "No backdrop";
    if (light && backdrop) return "Own light and backdrop";
    return light ? "Own sky light" : backdrop ? "Own backdrop" : "Standard sky light";
}

// ---- Sound

constexpr std::string_view kMusic = "level_music";

const model::mode::ModePart* music_part(Shell& s) {
    const std::vector<model::mode::ModePart>& parts = s.session().mode_spec().parts;
    const auto                                at = std::ranges::find(parts, kMusic, &model::mode::ModePart::pattern);
    return at == parts.end() ? nullptr : &*at;
}

std::string music_name(Shell& s) {
    const model::mode::ModePart* part = music_part(s);
    if (part == nullptr) return {};
    const auto sound = std::ranges::find(part->args, "sound", &model::mode::PartArg::name);
    if (sound == part->args.end()) return {};
    const auto name = sound->literal.text_form();
    return name ? std::string(*name) : std::string();
}

void set_music(Shell& s, const std::string& sound) {
    const model::mode::ModePart* part = music_part(s);
    say_if_refused(s, gm::change_mode(s.controller, s.session().graphs().get(), "Set the music", [&] {
        return part == nullptr ? gm::add_part(s.controller, kMusic, {{"sound", sound}}) : gm::set_part_arg(s.controller, part->id, "sound", sound);
    }));
}

void choose_music(Shell& s) {
    const std::shared_ptr<const ui::SoundEventCatalog> catalog = ui::sound_events();
    std::vector<const ui::SoundEvent*>                 found;
    catalog->search("", found);
    ChooseSpec               spec{.title = "Pick the level's music"};
    std::vector<std::string> names;
    for (const ui::SoundEvent* e : found) {
        if (e->name.empty()) continue;
        spec.rows.push_back({names.size(), e->name, e->bank, ICON_LC_VOLUME_2});
        names.push_back(e->name);
    }
    if (names.empty()) spec.empty = ui::sound_events_unavailable();
    if (spec.empty.empty()) spec.empty = "Your game lists no sounds.";
    spec.on_pick = [names = std::move(names)](Shell& shell, u64 key) { set_music(shell, names[static_cast<std::size_t>(key)]); };
    choose(s, std::move(spec));
}

void draw_sound(Shell& s) {
    if (!s.session().is_open()) return note("Open a map first.");
    const std::string name = music_name(s);
    level_rules::row_label("Music", px(kLabel));
    if (kit::Button(ui::shown_text(name.empty() ? "Pick a sound..." : name.c_str()), kit::Kind::Secondary, kit::Size::Sm, "ux3.music")) choose_music(s);
    if (const model::mode::ModePart* part = music_part(s)) {
        ImGui::SameLine();
        if (kit::Button("Remove##music", kit::Kind::Tertiary, kit::Size::Sm)) {
            say_if_refused(s, gm::change_mode(s.controller, s.session().graphs().get(), "Remove the music", [&] { return gm::remove_part(s.controller, part->id); }));
        }
        note("It has not been tried in the game yet.");
    }
    draw_echo_areas(s);
    draw_inherited(s);
}

std::string sound_answer(Shell& s) {
    if (!s.session().is_open()) return {};
    const std::string name = music_name(s);
    return name.empty() ? "No own music" : name;
}

// ---- Players

void draw_players(Shell& s) {
    if (!s.session().is_open()) return note("Open a map first.");
    draw_bodies(s);
    kit::SubHeading("Outfits");
    draw_outfits(s);
}

std::string players_answer(Shell& s) {
    if (!s.session().is_open()) return {};
    static std::optional<ui::ContentStamp> made_from;
    static std::string                     answer;
    const ui::ContentStamp                 now = s.controller.content_stamp();
    if (made_from == now) return answer;
    made_from = now;
    const std::size_t own = ui::reward_copies(s.controller.document()).size();
    answer = own == 0 ? "No own outfits" : std::to_string(own) + (own == 1 ? " own outfit" : " own outfits");
    return answer;
}

// ---- Advanced

void draw_advanced(Shell& s) {
    if (!s.session().is_open()) return note("Open a map first.");
    draw_parent(s, px(kLabel));
    draw_host(s, level_rules::rules_ui(), px(kLabel));
    draw_engine_limits(s, px(130));
}

std::string advanced_answer(Shell& s) {
    if (!s.session().is_open()) return {};
    return s.session().settings().host_level_name ? "Loads inside another level" : "Its own level";
}

// ---- Registration

constexpr MapSection kSections[] = {
    {"general", "General", 0, general_answer, draw_general},
    {"game_mode", "Game mode", 1, game_mode_answer, draw_game_mode_section},
    {"teams", "Teams", 2, teams_answer, draw_teams},
    {"sky", "Backdrop, sky and fog", 3, sky_answer, draw_sky},
    {"sound", "Sound", 4, sound_answer, draw_sound},
    {"players", "Players", 5, players_answer, draw_players},
    {"advanced", "Advanced", 6, advanced_answer, draw_advanced},
};
static_assert(std::size(kSections) == kMaxMapSections);

// The settings people look for by name, each with the section that holds it.
struct Setting {
    const char* name;
    std::size_t section;
};
constexpr Setting kSettings[] = {
    {"Map name", 0}, {"Made by", 0}, {"Version", 0}, {"Description", 0}, {"Tags", 0}, {"Map picture", 0},
    {"Score", 1}, {"Time limit", 1}, {"Overtime", 1}, {"Messages and extra logic", 1},
    {"Spawn points", 2}, {"Goals and disc", 2},
    {"Sky light", 3}, {"Fog", 3}, {"Glow", 3}, {"Contrast", 3}, {"Backdrop", 3},
    {"Music", 4}, {"Echo areas", 4}, {"Sounds from the original level", 4},
    {"Player bodies", 5}, {"Outfits", 5},
    {"Built on", 6}, {"Loads inside", 6}, {"Memory limits", 6},
};

void open_section(Shell& s, u64 section) { open_map_section(s, kSections[section].id); }

void search_rows(Shell&, std::vector<SearchRow>& rows) {
    for (std::size_t i = 0; i < std::size(kSections); ++i) rows.push_back({ICON_LC_MAP, kSections[i].title, "Map settings", open_section, i});
    for (const Setting& setting : kSettings)
        rows.push_back({ICON_LC_MAP, setting.name, std::string("Map settings > ") + kSections[setting.section].title, open_section, setting.section});
}

// ---- The Map settings window: the sections on the left, one at full width on the right

void draw_section_body(Shell& s, std::string_view id, void (*short_body)(Shell&)) {
    if (!s.session().is_open()) return note("Open a map first.");
    if (id == "game_mode") return draw_gamemode_page(s);
    if (id == "players") {
        draw_bodies(s);
        kit::SubHeading("Outfits");
        ImGui::BeginChild("##outfits", ImVec2(0, std::max(ImGui::GetContentRegionAvail().y, px(420))));
        draw_cosmetics_panel(s);
        ImGui::EndChild();
        return;
    }
    short_body(s);
    if (id == "general") {
        if (kit::Button("Copy start command", kit::Kind::Secondary, kit::Size::Sm, "level_rules.copy_launch")) {
            copy_start_command(s);
            message(s, "Copied. It starts the game in this map.");
        }
    }
    // The game's own view always shows it.
    if (id == "sky" && !in_game_view(s)) {
        bool shown = backdrop_shown(s);
        if (switch_field(kit::label("Show the backdrop in the editor"), shown, shown)) set_backdrop_shown(s, shown);
    }
}

void draw_settings_window(Shell& s) {
    const auto        asked = std::ranges::find_if(kSections, [](const MapSection& m) { return window_page() == m.id; });
    const MapSection& section = asked != std::end(kSections) ? *asked : kSections[0];
    if (ImGui::GetContentRegionAvail().x >= px(520)) {
        ImGui::BeginChild("##sections", ImVec2(px(170), 0));
        for (const MapSection& m : kSections) {
            if (kit::NavItem(kit::text(m.title), &m == &section)) set_window_page(m.id);
        }
        ImGui::EndChild();
        ImGui::SameLine(0.f, px(14));
    } else {
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (kit::BeginCombo(kit::label("##section"), kit::opt_text(section.title))) {
            for (const MapSection& m : kSections) {
                if (kit::Selectable(kit::label(m.title), &m == &section)) set_window_page(m.id);
            }
            ImGui::EndCombo();
        }
    }
    // Its own child per section, so each keeps its scroll place.
    ImGui::BeginChild(section.id, ImVec2(0, 0));
    kit::ReserveScrollbar();
    kit::PageHeading(kit::text(section.title));
    if (const std::string answer = section.summary(s); !answer.empty()) note(answer.c_str());
    draw_section_body(s, section.id, section.body);
    ImGui::EndChild();
}

const ToolWindowRegistration kSettingsWindow{{
    .id = "map_settings",
    .title = "Map settings",
    .icon = ICON_LC_MAP,
    .group = kToolsMap,
    .order = 0,
    .size = {860, 640},
    .least = {340, 260},
    .body = draw_settings_window,
}};

struct RegisterSections {
    RegisterSections() {
        for (const MapSection& section : kSections) MapSectionRegistration{section};
    }
};
const RegisterSections kRegister;
const SearchSource     kSearch(search_rows);

}  // namespace
}  // namespace echo::shell
