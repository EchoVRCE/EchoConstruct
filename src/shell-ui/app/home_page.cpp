#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <lucide_icons.h>
#include <echo/nevr/nevr_flow.hpp>
#include <echo/scripting/build.hpp>
#include <ui/generated_content.hpp>
#include <ui/map_templates.hpp>
#include <ui/new_map_choices.hpp>
#include <ui/user_templates.hpp>
#include <windows.h>

#include "commands.hpp"
#include "dock_layout.hpp"
#include "getting_started.hpp"
#include "guide_panel.hpp"
#include "map_pictures.hpp"
#include "maps_window.hpp"
#include "panels.hpp"
#include "play_panel.hpp"
#include "prefs_hooks.hpp"
#include "ready_lines.hpp"
#include "selftest_registry.hpp"
#include "theme.hpp"
#include "ui_frame_probe.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "ui_mode.hpp"
#include "viewport_hooks.hpp"
#include "viewport_tools.hpp"

namespace echo::shell {
namespace fs = std::filesystem;
namespace {

constexpr std::size_t kRecentShown = 8;   // as many as the settings file keeps

bool g_import_pending = false;

// What a Home start opens once its new map is open.
AfterNewMap g_after_new_map = AfterNewMap::Nothing;

struct DocLink {
    const char* label;
    const char* section;   // the User Guide heading it opens at
};
constexpr std::array kDocLinks{
    DocLink{"Make a map", "Make a map"},          DocLink{"Place things", "Place, edit and select"},
    DocLink{"Game modes", "Rules and modes"},     DocLink{"Scripts", "Scripts and graphs"},
    DocLink{"Lighting", "Lighting and bake"},     DocLink{"Play and export", "Play and Export"},
};

// --- Game setup ---------------------------------------------------------------------------------------------------

enum class SetupState : u8 { Ready, Missing, Checking, Optional };
enum class SetupFix : u8 { None, GamePreferences, FirstRun, Nevr, Compiler, QuestData };

struct SetupFacts {
    bool                                  game_folder{};
    bool                                  extracted{};
    bool                                  levels{};
    std::vector<ui::PartCheck>            parts;      // install_checks()
    std::optional<script::ToolchainState> compiler;   // nullopt: the check is still running
    std::string                           compiler_text;
    bool                                  quest_data{};
};

struct SetupRow {
    std::string name;
    SetupState  state{};
    std::string detail;
    SetupFix    fix{};
};

std::vector<SetupRow> setup_rows(const SetupFacts& f) {
    const auto ready_or = [](bool ok) { return ok ? SetupState::Ready : SetupState::Missing; };
    std::vector<SetupRow> rows;
    rows.push_back({"Echo VR folder", ready_or(f.game_folder),
                    f.game_folder ? "" : "Not set: choose the folder Echo VR is installed in.", SetupFix::GamePreferences});
    rows.push_back({"Extracted game files", ready_or(f.extracted),
                    f.extracted ? "" : "The editor reads the game's levels from a copy it makes once; Setup makes it.", SetupFix::FirstRun});
    rows.push_back({"Game levels", ready_or(f.levels), f.levels ? "" : "No game levels were found yet; Setup finds them.", SetupFix::FirstRun});
    SetupRow runtime{"EVR-Runtime (runs your maps in the game)", SetupState::Missing, "Choose the Echo VR folder first.", SetupFix::Nevr};
    for (const ui::PartCheck& part : f.parts) {
        if (part.part == ui::InstallPart::Game) continue;   // the Echo VR folder row
        runtime.state = ready_or(part.ok);
        runtime.detail = part.problem;
    }
    rows.push_back(std::move(runtime));
    SetupRow compiler{"Script compiler", SetupState::Checking, "Checking...", SetupFix::Compiler};
    if (f.compiler) {
        compiler.state = *f.compiler == script::ToolchainState::Ready ? SetupState::Ready : SetupState::Optional;
        compiler.detail = compiler.state == SetupState::Ready ? "" : "Optional: only for scripts on Quest.";
    }
    rows.push_back(std::move(compiler));
    rows.push_back({"Quest data", f.quest_data ? SetupState::Ready : SetupState::Optional,
                    f.quest_data ? "" : "Optional: only for opening Quest levels and checking Quest exports.", SetupFix::QuestData});
    return rows;
}

SetupFacts read_setup(const Shell& s) {
    SetupFacts f;
    f.game_folder = !game_folder().empty();
    std::error_code missing;
    f.extracted = !s.settings.corpus.empty() && fs::exists(s.settings.corpus, missing);
    f.levels = !s.levels.empty();
    f.parts = install_checks();
    if (const script::ToolchainReport* report = toolchain_report()) {
        f.compiler = report->state;
        f.compiler_text = script::toolchain_headline(*report);
    }
    f.quest_data = !s.settings.quest_packages.empty();
    return f;
}

// Read at most once a second: install_checks, the toolchain and nevr are cached, but the rows are strings.
const std::vector<SetupRow>& current_setup_rows(const Shell& s) {
    static std::vector<SetupRow> rows;
    static double                read_at = -1.0;
    const double                 now = ImGui::GetTime();
    if (read_at < 0.0 || now - read_at >= 1.0) {
        rows = setup_rows(read_setup(s));
        read_at = now;
    }
    return rows;
}

bool setup_ready(const std::vector<SetupRow>& rows) {
    return std::all_of(rows.begin(), rows.end(), [](const SetupRow& r) { return r.state == SetupState::Ready || r.state == SetupState::Optional; });
}

// On the new frame's Home docked panels are not drawn, so a panel Home opens floats over it.
void show_from_home(std::string_view panel) {
    if (new_frame()) show_panel_floating(panel);
    else show_panel(panel);
}

void preferences_from_home(Shell& s, PrefSection section) {
    open_preferences(s, section);
    if (new_frame()) show_panel_floating("Settings");
}

void run_setup_fix(Shell& s, SetupFix fix) {
    switch (fix) {
        case SetupFix::None: return;
        case SetupFix::GamePreferences: preferences_from_home(s, PrefSection::Game); return;
        case SetupFix::QuestData: preferences_from_home(s, PrefSection::Game); return;
        case SetupFix::FirstRun: run_command(s, Command::Setup); return;
        case SetupFix::Nevr: preferences_from_home(s, PrefSection::Game); return;
        case SetupFix::Compiler:
            if (new_layout()) offer_script_tools(s);
            else open_first_run_at_toolchain();
            return;
    }
}

}  // namespace

void draw_setup_card(Shell& s) {
    const std::vector<SetupRow>& rows = current_setup_rows(s);
    const bool                   ready = setup_ready(rows);
    kit::CardOpts opts;
    opts.icon = ICON_LC_GAMEPAD_2;
    opts.status = ready ? kit::Tone::Ok : kit::Tone::Warn;
    opts.status_text = ready ? ui::UserText("Ready") : ui::UserText("Needs a look");
    opts.default_open = !ready;
    SetupFix fix = SetupFix::None;
    if (kit::BeginCard("home.setup", "Game setup", opts)) {
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const SetupRow& row = rows[i];
            ImGui::PushID(static_cast<int>(i));
            const bool  ok = row.state == SetupState::Ready;
            const ImU32 colour = ok ? tok::ok : row.state == SetupState::Missing ? tok::warn : tok::text_disabled;
            ImGui::PushStyleColor(ImGuiCol_Text, colour);
            kit::TextUnformatted(kit::text(ok ? ICON_LC_CIRCLE_CHECK : row.state == SetupState::Checking ? ICON_LC_LOADER : ICON_LC_CIRCLE_ALERT));
            ImGui::PopStyleColor();
            ImGui::SameLine();
            kit::TextUnformatted(kit::text(row.name.c_str()));
            if (!ok && row.state != SetupState::Checking && row.fix != SetupFix::None) {
                ImGui::SameLine();
                if (kit::Button("Fix", kit::Kind::Secondary, kit::Size::Sm, "home.setup_fix")) fix = row.fix;
            }
            if (!row.detail.empty()) kit::TextDisabled(kit::format("%s", row.detail.c_str()));
            ImGui::PopID();
        }
    }
    kit::EndCard();
    run_setup_fix(s, fix);
}

namespace {

void draw_picture(const fs::path& project, float size) {
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(size, size));
    draw_map_picture(ImGui::GetWindowDrawList(), project, ICON_LC_MAP, at, ImVec2(size, size));
}

std::optional<std::size_t> first_present_recent(const Shell& s) {
    for (std::size_t i = 0; i < s.settings.recent.size() && i < kRecentShown; ++i) {
        std::error_code missing;
        if (fs::exists(s.settings.recent[i], missing)) return i;
    }
    return std::nullopt;
}

// --- Page parts -----------------------------------------------------------------------------------------------------

std::optional<std::size_t> draw_continue(const Shell& s, std::optional<std::size_t> latest) {
    if (!latest) return std::nullopt;
    const fs::path&   project = s.settings.recent[*latest];
    const std::string title = echo::path_utf8(project.stem());
    kit::SubHeading("Continue where you left off");
    draw_picture(project, px(96));
    ImGui::SameLine();
    ImGui::BeginGroup();
    kit::TextUnformatted(kit::text(title.c_str()));
    kit::TextDisabled(kit::format("%s", echo::path_utf8(project.parent_path()).c_str()));
    const bool pressed = kit::Button(ICON_LC_HISTORY "  Continue", kit::Kind::Primary, kit::Size::Md, "home.continue");
    ImGui::EndGroup();
    return pressed ? latest : std::nullopt;
}

// Returns the index of the recent project clicked, if any; opening it reorders the list, so it runs after the loop.
std::optional<std::size_t> draw_recent(Shell& s, float width) {
    kit::SubHeading("Recent");
    if (s.settings.recent.empty()) {
        kit::TextDisabled(kit::format("%s", ui_text("home.recent_empty")));
        return std::nullopt;
    }
    std::optional<std::size_t> chosen;
    const float                picture = px(40);
    for (std::size_t i = 0; i < s.settings.recent.size() && i < kRecentShown; ++i) {
        const fs::path&   recent = s.settings.recent[i];
        std::error_code   missing;
        const bool        present = fs::exists(recent, missing);
        const std::string name = echo::path_utf8(recent.stem());
        ImGui::PushID(static_cast<int>(i));
        draw_picture(recent, picture);
        ImGui::SameLine();
        kit::BeginDisabled(!present, "why.home.level_missing");
        if (kit::Selectable(kit::label(name.c_str()), false, ImGuiSelectableFlags_None, ImVec2(width - picture - ImGui::GetStyle().ItemSpacing.x, picture)))
            chosen = i;
        kit::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
            kit::SetTooltip(kit::format("%s%s", echo::path_utf8(recent).c_str(), present ? "" : "\n(the file is gone)"));
        ImGui::PopID();
    }
    if (kit::Button(ICON_LC_ERASER "  Clear recent", kit::Kind::Tertiary, kit::Size::Sm, "home.clear_recent")) run_home_action(s, HomeAction::ClearRecent);
    return chosen;
}

void draw_start_buttons(Shell& s, const char* no_levels) {
    if (kit::Button(ICON_LC_FILE_PLUS "  New map...", kit::Kind::Primary, kit::Size::Md, "menu.file.new_template", ui::shown_text(no_levels)))
        ImGui::OpenPopup("##new_map_start");
    if (ImGui::BeginPopup("##new_map_start")) {
        if (kit::MenuItem(kit::label("Blank level"))) run_home_action(s, HomeAction::NewMapBlank);
        kit::SetItemTooltip([&] { return kit::format("%s", ui_text("home.new_blank")); });
        if (kit::MenuItem(kit::label("Copy of a game level"))) run_home_action(s, HomeAction::NewMapCopyLevel);
        kit::SetItemTooltip([&] { return kit::format("%s", ui_text("newmap.copy")); });
        if (kit::MenuItem(kit::label("Copy another map"))) run_home_action(s, HomeAction::NewMapCopyMap);
        kit::SetItemTooltip([&] { return kit::format("%s", ui_text("newmap.copy_map")); });
        ImGui::EndPopup();
    }
    ImGui::SameLine();
    if (kit::Button(ICON_LC_FOLDER_OPEN "  Open project...", kit::Kind::Secondary, kit::Size::Md, "menu.file.open_project"))
        run_home_action(s, HomeAction::OpenProject);
    ImGui::SameLine();
    if (kit::Button(ICON_LC_IMPORT "  Import a model...", kit::Kind::Secondary, kit::Size::Md, "home.import", ui::shown_text(no_levels)))
        run_home_action(s, HomeAction::ImportModel);
    if (g_import_pending) {
        kit::TextDisabled(kit::format("%s", ui_text("home.import_pending")));
        ImGui::SameLine();
        if (kit::Button("Don't import", kit::Kind::Tertiary, kit::Size::Sm)) run_home_action(s, HomeAction::CancelImport);
    }
}

// Home's starters and My templates, read when Home opens, after a save and when a template rebuild ends.
struct TemplateRows {
    int                           drawn_frame{-2};
    ui::GeneratedState            generated{};
    std::vector<ui::MapTemplate>  starters;
    std::vector<ui::UserTemplate> mine;
    std::optional<std::size_t>    starter, user;   // what the name popup creates from
    std::array<char, 96>          name{};
};
TemplateRows g_rows;

void read_template_rows() {
    g_rows.starters.clear();
    if (const fs::path dir = ui::available_templates_dir(); !dir.empty()) {
        for (Result<ui::MapTemplate>& t : ui::read_starter_templates(dir)) {
            if (t.has_value()) g_rows.starters.push_back(std::move(t.value()));
            else ui::report_template_stale();
        }
    }
    g_rows.mine = ui::user_templates();
}

bool is_stock_name(const Shell& s, std::string_view name) {
    return std::any_of(s.levels.begin(), s.levels.end(), [&](const ui::StockLevelEntry& l) { return l.stem == name; });
}

void log_status(Shell& s, const Status& status) {
    for (const Diagnostic& d : status.diagnostics())
        log(s, d.severity == Severity::Info ? LogLevel::Info : LogLevel::Warning, d.message);
}

void open_name_popup(std::string_view suggested) {
    g_rows.name.fill('\0');
    suggested.copy(g_rows.name.data(), std::min(suggested.size(), g_rows.name.size() - 1));
    ImGui::OpenPopup("##template_name");
}

void create_from_rows(Shell& s) {
    Status healed;
    const std::string name = ui::heal_new_map_name(g_rows.name.data(), healed);
    if (!healed.ok()) {
        log_status(s, healed);
        return;
    }
    if (!resolve_unsaved(s)) return;
    if (g_rows.starter && *g_rows.starter < g_rows.starters.size()) {
        const ui::MapTemplate& t = g_rows.starters[*g_rows.starter];
        log_status(s, make_new_map(s, [&] {
            Status made = ui::create_from_template(s.controller, s.settings.corpus, t, name, t.parent);
            if (!made.ok() || !ui::unlimited_clock_round(s.controller)) return made;
            for (const Diagnostic& d : ui::limit_clock_round(s.controller).diagnostics()) made.add(d);
            ui::start_new_map_history(s.controller);
            return made;
        }));
    } else if (g_rows.user && *g_rows.user < g_rows.mine.size()) {
        const Result<fs::path> copy = ui::new_from_template(g_rows.mine[*g_rows.user], name);
        if (!copy.has_value()) {
            for (const Diagnostic& d : copy.diagnostics()) log(s, LogLevel::Warning, d.message);
            return;
        }
        open_project(s, copy.value());
        if (s.session().project_path() == copy.value()) log_status(s, ui::begin_map_from_template(s.controller, name));
    }
    if (s.session().is_open()) log_status(s, healed);
    if (s.session().is_open() && is_stock_name(s, name)) {
        log(s, LogLevel::Info, "This map will replace " + name + " when you export or play it. Export asks first and offers Save as a copy.");
    }
}

void draw_template_rows(Shell& s, const char* no_levels) {
    const ui::GeneratedContentStatus generated = ui::generated_content_status();
    const int frame = ImGui::GetFrameCount();
    if (frame != g_rows.drawn_frame + 1 || (generated.state != g_rows.generated && generated.state == ui::GeneratedState::Ready)) read_template_rows();
    g_rows.drawn_frame = frame;
    g_rows.generated = generated.state;
    const bool  rebuilding = generated.state == ui::GeneratedState::Working;
    const char* starter_off = no_levels ? ui_text("home.templates.setup") : rebuilding ? ui_text("home.templates.rebuilding") : nullptr;

    if (!g_rows.starters.empty()) kit::SubHeading("Starters");
    for (std::size_t i = 0; i < g_rows.starters.size(); ++i) {
        const ui::MapTemplate& t = g_rows.starters[i];
        if (i > 0) kit::SameLineIfFits(kit::ButtonWidth(t.title.c_str(), kit::Kind::Secondary, kit::Size::Sm));
        ImGui::PushID(static_cast<int>(i));
        if (kit::Button(ui::shown_text(t.title.c_str()), kit::Kind::Secondary, kit::Size::Sm, "home.starter", ui::shown_text(starter_off))) {
            g_rows.starter = i;
            g_rows.user.reset();
            open_name_popup(t.key);
        }
        kit::SetItemTooltip([&] { return kit::format("%s", ui::template_choice_text(t).c_str()); });
        ImGui::PopID();
    }
    if (rebuilding) {
        kit::TextDisabled(kit::format("%s", ui_text("home.templates.rebuilding")));
    } else if (no_levels && !g_rows.mine.empty()) {
        if (kit::Button("Set up the game folder", kit::Kind::Tertiary, kit::Size::Sm, "home.setup")) run_home_action(s, HomeAction::SetUp);
    }

    if (!g_rows.mine.empty()) kit::SubHeading("My templates");
    for (std::size_t i = 0; i < g_rows.mine.size(); ++i) {
        const ui::UserTemplate& t = g_rows.mine[i];
        if (i > 0) kit::SameLineIfFits(kit::ButtonWidth(t.name.c_str(), kit::Kind::Secondary, kit::Size::Sm));
        ImGui::PushID(static_cast<int>(1000 + i));
        if (kit::Button(ui::shown_text(t.name.c_str()), kit::Kind::Secondary, kit::Size::Sm, "home.my_template", ui::shown_text(starter_off))) {
            g_rows.user = i;
            g_rows.starter.reset();
            open_name_popup(t.level_name.empty() ? t.name : t.level_name);
        }
        if (!t.level_name.empty()) kit::SetItemTooltip([&] { return kit::format("New from template: a copy of %s.", t.level_name.c_str()); });
        ImGui::PopID();
    }
    if (s.session().is_open()) {
        if (kit::Button("Save this map as a template", kit::Kind::Tertiary, kit::Size::Sm, "home.save_template")) {
            g_rows.name.fill('\0');
            const std::string& map = s.session().map_name();
            map.copy(g_rows.name.data(), std::min(map.size(), g_rows.name.size() - 1));
            ImGui::OpenPopup("##save_template");
        }
    }

    if (ImGui::BeginPopup("##template_name")) {
        kit::TextUnformatted("Map name");
        kit::InputText(kit::label("##map_name"), g_rows.name.data(), g_rows.name.size());
        if (kit::Button("Create map", kit::Kind::Primary, kit::Size::Sm)) {
            create_from_rows(s);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    if (ImGui::BeginPopup("##save_template")) {
        kit::TextUnformatted("Template name");
        kit::InputText(kit::label("##template_name_field"), g_rows.name.data(), g_rows.name.size());
        if (kit::Button("Save template", kit::Kind::Primary, kit::Size::Sm)) {
            log_status(s, ui::save_as_template(s.controller, g_rows.name.data()));
            g_rows.mine = ui::user_templates();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

// Templates (the wizard's blank kinds) and samples (game levels to copy); each opens the new-map window there.
void draw_templates(Shell& s, const char* no_levels) {
    kit::SubHeading("Start from a template");
    bool first = true;
    for (const ui::BlankKind& kind : ui::blank_kinds()) {
        const std::string kind_label(kind.label);
        if (!first) kit::SameLineIfFits(kit::ButtonWidth(kind_label.c_str(), kit::Kind::Secondary, kit::Size::Sm));
        first = false;
        if (kit::Button(ui::shown_text(kind_label.c_str()), kit::Kind::Secondary, kit::Size::Sm, "home.template", ui::shown_text(no_levels)))
            open_new_map_wizard(s, NewMapStart::Blank, kind.open_floor);
    }
    draw_template_rows(s, no_levels);
    first = true;
    for (const LevelTemplate& sample : level_templates()) {
        const bool present = std::any_of(s.levels.begin(), s.levels.end(), [&](const ui::StockLevelEntry& l) { return l.stem == sample.stem; });
        if (!present) continue;
        if (first) kit::SubHeading("Or copy a game level");
        else kit::SameLineIfFits(kit::ButtonWidth(sample.title, kit::Kind::Secondary, kit::Size::Sm));
        first = false;
        if (kit::Button(ui::shown_text(sample.title), kit::Kind::Secondary, kit::Size::Sm)) open_new_map_wizard(s, NewMapStart::GameLevelCopy, sample.stem);
        kit::SetItemTooltip([&] { return kit::format("%s", sample.description); });
    }
    ImGui::Spacing();
    if (kit::Button(ICON_LC_TROPHY "  Make a game mode", kit::Kind::Secondary, kit::Size::Sm, "home.game_mode", ui::shown_text(no_levels)))
        run_home_action(s, HomeAction::StartGameMode);
    ImGui::SameLine();
    if (kit::Button(ICON_LC_BOXES "  Place kits", kit::Kind::Secondary, kit::Size::Sm, "home.kits", ui::shown_text(no_levels)))
        run_home_action(s, HomeAction::StartWithKits);
}

void open_doc(std::string_view section) {
    show_guide_section(section);
    if (new_frame()) show_panel_floating("Guide");
}

}  // namespace

void draw_learn_links() {
    for (std::size_t i = 0; i < kDocLinks.size(); ++i) {
        const DocLink& link = kDocLinks[i];
        if (i > 0) kit::SameLineIfFits(kit::ButtonWidth(link.label, kit::Kind::Tertiary, kit::Size::Sm));
        if (kit::Button(ui::shown_text(link.label), kit::Kind::Tertiary, kit::Size::Sm)) open_doc(link.section);
    }
}

namespace {

void draw_learn(Shell& s, bool first_time) {
    if (first_time) {
        kit::BeginBanner(kit::Tone::Info, ui::shown_text(ui_text("home.welcome")));
        if (kit::Button("Show me how", kit::Kind::Primary, kit::Size::Sm, "home.show_me")) open_doc("Make a map");
        kit::EndBanner();
    }
    kit::SubHeading("Learn");
    draw_learn_links();
    ImGui::Spacing();
    if (kit::Button(ICON_LC_LIST_CHECKS "  Getting started", kit::Kind::Tertiary, kit::Size::Md, "start.panel.tip"))
        run_home_action(s, HomeAction::GettingStarted);
    ImGui::SameLine();
    if (kit::Button(ICON_LC_SETTINGS "  Preferences", kit::Kind::Tertiary, kit::Size::Md, "home.preferences"))
        run_home_action(s, HomeAction::Preferences);
    kit::TextDisabled(kit::format("%s", ui_text("home.density")));
    const bool guided = s.settings.layout == PanelLayout::Simple;
    kit::BeginSegmented("##home_density");
    if (kit::SegmentButton("Guided", guided) && !guided) set_panel_layout(s, PanelLayout::Simple);
    if (kit::SegmentButton("Standard", !guided) && guided) set_panel_layout(s, PanelLayout::Full);
    kit::EndSegmented();
}

void start_new_map_then(Shell& s, AfterNewMap after) {
    g_after_new_map = after;
    open_new_map_wizard(s, NewMapStart::Blank);
}

}  // namespace

void run_home_action(Shell& s, HomeAction action, std::size_t recent) {
    switch (action) {
        case HomeAction::NewMap: run_command(s, Command::NewFromTemplate); break;
        case HomeAction::OpenProject: run_command(s, g_mutant_home_swaps_open ? Command::NewFromTemplate : Command::OpenProject); break;
        case HomeAction::ImportModel:
            if (s.session().is_open()) {
                open_import_dialog(s);
                break;
            }
            g_import_pending = true;
            run_command(s, Command::NewFromTemplate);
            break;
        case HomeAction::CancelImport: g_import_pending = false; break;
        case HomeAction::OpenRecent:
            if (recent < s.settings.recent.size()) {
                const fs::path chosen = s.settings.recent[recent];
                open_project(s, chosen);
            }
            break;
        case HomeAction::ClearRecent:
            s.settings.recent.clear();
            save_settings(s);
            break;
        case HomeAction::GettingStarted: show_from_home("GettingStarted"); break;
        case HomeAction::Preferences: preferences_from_home(s, PrefSection::Game); break;
        case HomeAction::SetUp: run_command(s, Command::Setup); break;
        case HomeAction::NewMapBlank: open_new_map_wizard(s, NewMapStart::Blank); break;
        case HomeAction::NewMapCopyLevel: open_new_map_wizard(s, NewMapStart::GameLevelCopy); break;
        case HomeAction::NewMapCopyMap: open_new_map_wizard(s, NewMapStart::MapCopy); break;
        case HomeAction::Continue:
            if (const std::optional<std::size_t> latest = first_present_recent(s)) run_home_action(s, HomeAction::OpenRecent, *latest);
            break;
        case HomeAction::StartGameMode: start_new_map_then(s, AfterNewMap::GamePage); break;
        case HomeAction::StartWithKits: start_new_map_then(s, AfterNewMap::Kits); break;
    }
}

void go_on_with(AfterNewMap after) {
    g_import_pending = after == AfterNewMap::Import;
    g_after_new_map = g_import_pending ? AfterNewMap::Nothing : after;
}

void follow_home(Shell& s) {
    if (!s.session().is_open()) {
        if (g_after_new_map != AfterNewMap::Nothing && !new_map_window_open()) g_after_new_map = AfterNewMap::Nothing;
        return;
    }
    if (const AfterNewMap after = std::exchange(g_after_new_map, AfterNewMap::Nothing); after != AfterNewMap::Nothing) {
        if (new_frame()) set_ui_mode(s, after == AfterNewMap::GamePage ? UiMode::Gamemode : UiMode::Build);
        // Kits are under Mine in the new layout's Library, where the old Assets panel leads.
        show_panel(after == AfterNewMap::GamePage ? "Gamemode" : new_layout() ? "Assets" : "Content");
    }
    if (!g_import_pending) return;
    g_import_pending = false;
    open_import_dialog(s);
}

void draw_home(Shell& s) {
    if (g_mutant_home_chrome_shown && new_frame()) draw_drawer_strip(s);
    const ImGuiStyle& style = ImGui::GetStyle();
    const float       width = std::min(ImGui::GetContentRegionAvail().x - style.WindowPadding.x * 2.f, px(640));
    const float       left = std::max((ImGui::GetWindowWidth() - width) * 0.5f, style.WindowPadding.x);
    ImGui::SetCursorPos(ImVec2(left, std::max(ImGui::GetCursorPosY(), ImGui::GetWindowHeight() * 0.08f)));
    ImGui::BeginGroup();
    ImGui::PushTextWrapPos(left + width);

    kit::PageHeading("Start a map");
    kit::TextWrapped(kit::format("%s", ui_text("viewport.empty")));
    if (s.levels.empty()) {
        kit::BeginBanner(kit::Tone::Warn, ui::shown_text(ui_text("home.no_game_data")));
        if (kit::Button("Set up the game folder", kit::Kind::Primary, kit::Size::Sm, "home.setup")) run_home_action(s, HomeAction::SetUp);
        kit::EndBanner();
    }

    const std::optional<std::size_t> latest = first_present_recent(s);
    std::optional<std::size_t>       open_recent = draw_continue(s, latest);

    ImGui::Spacing();
    const char* no_levels = s.levels.empty() ? ui_text("home.no_game_data") : nullptr;
    draw_start_buttons(s, no_levels);
    ImGui::Spacing();
    draw_templates(s, no_levels);

    ImGui::Spacing();
    if (const std::optional<std::size_t> clicked = draw_recent(s, width)) open_recent = clicked;

    ImGui::Spacing();
    draw_setup_card(s);

    ImGui::Spacing();
    ImGui::Separator();
    draw_learn(s, s.settings.recent.empty());

    ImGui::PopTextWrapPos();
    ImGui::EndGroup();
    if (open_recent) run_home_action(s, HomeAction::OpenRecent, *open_recent);
}

// --- --selftest-home (new frame) -----------------------------------------------------------------------------------
// Home draws no mode toolbar, status bar or drawer (--home-mutant chrome-shown); with no game data the Setup card's
// Echo VR row is not set and its Fix opens Preferences at the game folder; New map's three starts open the window at
// their page; every Learn link opens a User Guide section; Make a game mode lands on the Game page once the map
// opens; Getting started's steps enter their workspace (--home-mutant panel-only).
namespace {

}  // namespace
}  // namespace echo::shell
