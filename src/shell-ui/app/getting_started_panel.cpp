// Getting started: the order of work as a checklist computed from the editor's own state.
#include "getting_started.hpp"
#include "object_templates.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <echo/document-model/mode_spec.hpp>
#include <ui/duplicate_asset.hpp>
#include <ui/audio_parts.hpp>
#include <ui/gated_insert.hpp>
#include <ui/finding_text.hpp>
#include <ui/preflight.hpp>
#include <ui/screen_kinds.hpp>
#include <ui/cosmetic_display.hpp>
#include <ui/place_tools.hpp>
#include <ui/tube_assembly.hpp>
#include <ui/volume_kinds.hpp>

#include "add_catalog.hpp"
#include "commands.hpp"
#include "guide_panel.hpp"
#include "material_surface.hpp"
#include "new_layout.hpp"
#include "panels.hpp"
#include "editors/editor_kit.hpp"
#include "play_panel.hpp"
#include "ui_mode.hpp"
#include "validation_panel.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {

GettingStartedMutant g_getting_started_mutant = GettingStartedMutant::None;

namespace {

constexpr std::array<std::string_view, static_cast<std::size_t>(StartStep::Count)> kStepKeys{
    "start.game_data", "start.open_map", "start.save_project", "start.place_something", "start.game_mode",
    "start.lighting",  "start.fix_problems", "start.play", "start.export", "start.make_move", "start.add_sound",
    "start.add_script", "start.finish_setup", "start.add_screen", "start.add_volume", "start.add_file",
    "start.add_cosmetic", "start.add_sound_point", "start.add_material", "start.add_model", "start.add_tubes",
    "start.add_mode_part"};

constexpr std::array<std::string_view, static_cast<std::size_t>(StartStep::Count)> kStepGuideSections{
    "Install and first run", "Make a map", "Make a map", "Place, edit and select", "Rules and modes",
    "Lighting", "Play and Export", "Play and Export", "Play and Export", "Place, edit and select",
    "Place, edit and select", "Scripts and graphs", "Place, edit and select", "Place, edit and select",
    "Place, edit and select", "Scripts and graphs", "Place, edit and select", "Place, edit and select",
    "Place, edit and select", "Place, edit and select", "Place, edit and select", "Rules and modes"};

struct MapMark {
    u64         generation{~u64{0}};
    std::size_t groups_at_open{};
    bool        opened_saved_project{};   // reopening drops the history, so the saved work itself counts as placed
    LevelParts  parts_at_open;
};
MapMark g_mark;

bool placed_something(Shell& s) {
    note_map_seen(s);
    return g_mark.opened_saved_project || s.session().history_group_count() > g_mark.groups_at_open;
}

const std::vector<ui::PreflightFinding>& export_findings(Shell& s) {
    // The Validation panel's own key, so the two share the revision cache instead of rebuilding each other's.
    return preflight_findings(s, ui::PreflightIntent::Export, s.session().export_map_name(), false);
}

bool offers_safe_fix(const ui::PreflightFinding& f) { return f.severity != Severity::Info && ui::fix_is_safe(f.fix); }

std::string count_text(std::size_t n, const char* one, const char* many) {
    return std::to_string(n) + " " + (n == 1 ? one : many);
}

bool lighting_current(ui::LightingBadge badge) {
    switch (badge) {
    case ui::LightingBadge::Stale:
    case ui::LightingBadge::ReflectionsStale:
    case ui::LightingBadge::PreviewQuality:
    case ui::LightingBadge::Failed:
    case ui::LightingBadge::Baking: return false;
    default: return true;
    }
}

StartRow job_row(Shell& s, StartStep step, ui::JobKind kind, const char* name) {
    const JobTally tally = job_tally(s, kind);
    StartRow row{.step = step, .done = tally.finished > 0, .button = name};
    if (tally.last_failed) row.detail = std::string("Last ") + name + " stopped. Press " + name + " to try again.";
    return row;
}

}  // namespace

std::string_view start_step_key(StartStep step) { return kStepKeys[static_cast<std::size_t>(step)]; }

bool mode_chosen(Shell& s) {
    return !s.session().rules_preset().empty() || s.session().mode_spec().kind != model::mode::ModeKind::Stock;
}

void note_map_seen(Shell& s) {
    ui::EditorSession& session = s.session();
    if (!session.is_open() || session.generation() == g_mark.generation) return;
    (void)ui::stock_index_ready(session.corpus());   // starts reading: Customize, Duplicate asset and the checks ask it inside a frame
    const std::size_t groups = session.history_group_count();
    g_mark = {session.generation(), groups, !session.project_path().empty(), level_parts(s)};
}

namespace {

// File edits, mode parts and imports change without a document edit, and the tubes appear when their kit read ends,
// so these are read live; each is a size() of state its owner caches.
LevelParts with_live_counts(Shell& s, LevelParts parts) {
    const ui::EditorSession& session = s.session();
    parts.files      = session.file_edits().size();
    parts.mode_parts = session.mode_spec().parts.size();
    parts.models     = s.controller.import_sources().size();
    parts.tubes      = ui::tubes::tube_assembly(s.controller).tubes.size();
    return parts;
}

}  // namespace

LevelParts level_parts(Shell& s) {
    const ui::EditorSession& session = s.session();
    // One walk per edit, not per frame: the checklist draws every frame it is visible.
    struct Cached {
        u64         generation{~u64{0}};
        std::size_t groups{};
        u64         graphs_revision{};
        LevelParts  parts;
    };
    static Cached cached;
    const script::GraphStore* graphs = session.graphs().get();
    const u64                 graphs_revision = graphs ? graphs->revision() : 0;
    if (cached.generation == session.generation() && cached.groups == session.history_group_count() && cached.graphs_revision == graphs_revision)
        return with_live_counts(s, cached.parts);
    const CsNameHash ambient = ui::audio_system(ui::AudioKind::AmbientSound);
    const CsNameHash point = ui::audio_system(ui::AudioKind::SoundPoint);
    // A volume placed by its kind carries a feature record; the Add menu's plain Trigger volume is its stock event row.
    const Result<model::ComponentInstance> trigger = ui::trigger_volume_component();
    const std::optional<CsNameHash>        event_volume = trigger.has_value() ? std::optional(trigger.value().system) : std::nullopt;
    const model::Document&                 doc = session.document();
    LevelParts       parts;
    for (const model::Actor& a : session.document().actors) {
        parts.movers += ui::is_mover(a);
        parts.sounds += std::ranges::any_of(a.components, [&](const model::ComponentInstance& c) { return c.system == ambient || c.system == point; });
        parts.screens += ui::is_screen_actor(a);
        parts.volumes += ui::volumes::volume_kind_of(doc, a).has_value()
                         || std::ranges::any_of(a.components, [&](const model::ComponentInstance& c) { return event_volume == c.system; });
        parts.cosmetics += !ui::slot_edits_of(a).empty() || !ui::customization_edits_of(a).empty();
        parts.sound_points += std::ranges::any_of(a.components, [&](const model::ComponentInstance& c) { return c.system == point; });
    }
    parts.graphs    = graphs ? graphs->names().size() : 0;
    parts.materials = ui::project_material_count(s.controller);
    cached = {session.generation(), session.history_group_count(), graphs_revision, parts};
    return with_live_counts(s, parts);
}

// Where the new layout does an old panel's job.
constexpr std::array<std::pair<std::string_view, std::string_view>, 9> kPlaces{{
    {"Content", "Library"},
    {"Assets", "Library > Mine"},
    {"ProjectMaterials", "Library > Materials"},
    {"stock_scripts", "Library > Scripts"},
    {"screens", "Library > Screens"},
    {"Inspector", "Details"},
    {"Gamemode", "Map settings > Game mode"},
    {"Cosmetics", "Map settings > Players"},
    {"FileEditor", "Game files"},
}};

std::string_view panel_title(std::string_view id) {
    if (new_layout()) {
        const auto place = std::ranges::find(kPlaces, id, &std::pair<std::string_view, std::string_view>::first);
        if (place != kPlaces.end()) return place->second;
    }
    for (const PanelSpec* panel : registered_panels())
        if (id == panel->id) return panel->title != nullptr ? panel->title : panel->id;
    return id;
}

namespace {

const bool kPanelTitleHook = (::echo::ui::editor_kit::g_panel_title = &panel_title, true);

struct StepTarget {
    std::string_view panel;   // a panel id, as show_panel takes it
};

StepTarget step_target(StartStep step) {
    switch (step) {
    case StartStep::PlaceSomething: return {.panel = "Content"};
    case StartStep::MakeMove:
    case StartStep::FinishSetup: return {.panel = "Inspector"};
    case StartStep::GameMode:
    case StartStep::AddModePart: return {.panel = "Gamemode"};
    case StartStep::AddFile: return {.panel = "FileEditor"};
    case StartStep::AddCosmetic: return {.panel = "Cosmetics"};
    case StartStep::AddMaterial: return {.panel = "ProjectMaterials"};
    case StartStep::AddModel: return {.panel = "Assets"};
    case StartStep::AddScript: return {.panel = "stock_scripts"};
    case StartStep::AddScreen: return {.panel = "screens"};
    default: return {};
    }
}

// `text` with {panel} filled from the step's target.
std::string step_text(std::string text, StartStep step) {
    constexpr std::string_view kField = "{panel}";
    const std::string_view     title = panel_title(step_target(step).panel);
    for (std::size_t at = text.find(kField); at != std::string::npos; at = text.find(kField, at + title.size()))
        text.replace(at, kField.size(), title);
    return text;
}

std::string target_button(StartStep step) {
    return "Open " + std::string(panel_title(step_target(step).panel));
}

}  // namespace

std::string start_step_text(std::string_view key, StartStep step) { return step_text(std::string(ui_text(key)), step); }

std::vector<StartRow> getting_started_rows(Shell& s) {
    std::vector<StartRow> rows;
    rows.reserve(static_cast<std::size_t>(StartStep::Count));
    const bool has_data = !needs_first_run(s);
    const bool open = s.session().is_open();
    rows.push_back({.step = StartStep::GameData, .done = has_data, .button = "Run setup"});
    rows.push_back({.step = StartStep::OpenMap, .done = open, .button = "New map..."});
    if (!open) {
        for (StartStep step : {StartStep::SaveProject, StartStep::PlaceSomething, StartStep::MakeMove, StartStep::AddSound,
                               StartStep::AddScript, StartStep::AddScreen, StartStep::AddVolume, StartStep::AddFile,
                               StartStep::AddCosmetic, StartStep::AddSoundPoint, StartStep::AddMaterial, StartStep::AddModel,
                               StartStep::AddTubes, StartStep::AddModePart, StartStep::FinishSetup, StartStep::GameMode, StartStep::Lighting, StartStep::FixProblems, StartStep::Play,
                               StartStep::Export}) {
            rows.push_back({.step = step, .optional = step == StartStep::Lighting || step == StartStep::MakeMove
                                                      || step == StartStep::AddSound || step == StartStep::AddScript
                                                      || step >= StartStep::AddScreen});
        }
    } else {
        rows.push_back({.step = StartStep::SaveProject, .done = !s.session().project_path().empty(), .button = "Save as..."});
        rows.push_back({.step = StartStep::PlaceSomething, .done = placed_something(s), .detail = step_text(ui_text("start.place_hint"), StartStep::PlaceSomething),
                        .button = target_button(StartStep::PlaceSomething)});
        note_map_seen(s);
        const LevelParts now = level_parts(s);
        // A stock arena's tubes are read after the map opens: until the first edit they are the level's own.
        if (s.session().history_group_count() == g_mark.groups_at_open) g_mark.parts_at_open.tubes = std::max(g_mark.parts_at_open.tubes, now.tubes);
        StartRow move{.step = StartStep::MakeMove, .done = now.movers > g_mark.parts_at_open.movers, .optional = true,
                   .button = target_button(StartStep::MakeMove)};
        move.detail = ui_text(s.controller.selection().empty() ? "start.make_move.select" : "start.make_move.card");
        rows.push_back(std::move(move));
        rows.push_back({.step = StartStep::AddSound, .done = now.sounds > g_mark.parts_at_open.sounds, .optional = true, .button = "Add a sound..."});
        rows.push_back({.step = StartStep::AddScript, .done = now.graphs > g_mark.parts_at_open.graphs, .optional = true,
                        .detail = step_text(ui_text("start.add_script.hint"), StartStep::AddScript), .button = target_button(StartStep::AddScript)});
        rows.push_back({.step = StartStep::AddScreen, .done = now.screens > g_mark.parts_at_open.screens, .optional = true,
                        .button = "Add a screen"});
        rows.push_back({.step = StartStep::AddVolume, .done = now.volumes > g_mark.parts_at_open.volumes, .optional = true,
                        .button = "Add a trigger zone"});
        rows.push_back({.step = StartStep::AddFile, .done = now.files > g_mark.parts_at_open.files, .optional = true,
                        .button = target_button(StartStep::AddFile)});
        rows.push_back({.step = StartStep::AddCosmetic, .done = now.cosmetics > g_mark.parts_at_open.cosmetics, .optional = true,
                        .button = target_button(StartStep::AddCosmetic)});
        rows.push_back({.step = StartStep::AddSoundPoint, .done = now.sound_points > g_mark.parts_at_open.sound_points, .optional = true,
                        .button = "Add a sound point"});
        rows.push_back({.step = StartStep::AddMaterial, .done = now.materials > g_mark.parts_at_open.materials, .optional = true,
                        .button = target_button(StartStep::AddMaterial)});
        rows.push_back({.step = StartStep::AddModel, .done = now.models > g_mark.parts_at_open.models, .optional = true,
                        .button = target_button(StartStep::AddModel)});
        rows.push_back({.step = StartStep::AddTubes, .done = now.tubes > g_mark.parts_at_open.tubes, .optional = true,
                        .button = "Add launch tubes"});
        rows.push_back({.step = StartStep::AddModePart, .done = now.mode_parts > g_mark.parts_at_open.mode_parts, .optional = true,
                        .button = target_button(StartStep::AddModePart)});
        const std::size_t left = objects_left_to_set_up(s);
        rows.push_back({.step = StartStep::FinishSetup, .done = left == 0,
                        .detail = left == 0 ? std::string() : count_text(left, "object left", "objects left"),
                        .button = "Show the next one"});

        const std::vector<ui::PreflightFinding>& findings = export_findings(s);
        std::size_t blocking = 0, mode_blocking = 0, to_confirm = 0;
        bool        safe_fix = false;
        for (const ui::PreflightFinding& f : findings) {
            if (ui::blocks(f)) {
                ++blocking;
                mode_blocking += ui::is_mode_family(f.code);
            }
            to_confirm += f.acknowledge;
            safe_fix = safe_fix || offers_safe_fix(f);
        }

        const bool chosen = g_getting_started_mutant == GettingStartedMutant::ModeStepNoPositiveFact || mode_chosen(s);
        StartRow mode{.step = StartStep::GameMode, .done = chosen && mode_blocking == 0, .button = target_button(StartStep::GameMode)};
        if (!chosen) mode.detail = start_step_text("start.game_mode.none", StartStep::GameMode);
        else if (mode_blocking > 0) mode.detail = count_text(mode_blocking, "gamemode problem stops Export", "gamemode problems stop Export");
        else mode.detail = "Mode: " + std::string(rules_preset(s).label);
        rows.push_back(std::move(mode));

        StartRow light{.step = StartStep::Lighting, .optional = true, .button = "Finish lighting"};
        if (!s.bake) {
            light.done = true;
            light.detail = ui_text("start.lighting.none");
        } else {
            const ui::LightingBadge badge = s.bake->status().badge;
            light.done = lighting_current(badge);
            if (badge == ui::LightingBadge::NoDxr) light.detail = ui_text("start.lighting.no_dxr");
        }
        rows.push_back(std::move(light));

        StartRow fix{.step = StartStep::FixProblems, .button = safe_fix ? "Fix all safe" : "Show problems"};
        const bool known = preflight_answered(s, ui::PreflightIntent::Export, s.session().export_map_name());
        fix.done = (known && blocking == 0) || g_getting_started_mutant == GettingStartedMutant::FixStepIgnoresFindings;
        if (blocking > 0) fix.detail = count_text(blocking, "problem stops Export", "problems stop Export");
        else if (to_confirm > 0) fix.detail = count_text(to_confirm, "warning to confirm before Export", "warnings to confirm before Export");
        rows.push_back(std::move(fix));

        rows.push_back(job_row(s, StartStep::Play, ui::JobKind::Play, "Play"));
        rows.push_back(job_row(s, StartStep::Export, ui::JobKind::Export, "Export"));
    }

    for (StartRow& row : rows) {
        row.reachable = row.step == StartStep::GameData || (has_data && (row.step == StartStep::OpenMap || open));
        if (row.reachable) continue;
        row.detail = ui_text(has_data ? "start.needs_map" : "start.needs_setup");
    }
    return rows;
}

namespace {

// The new frame's workspace for a step: the step enters it, then its panel opens there.
std::optional<UiMode> step_mode(StartStep step) {
    switch (step) {
    case StartStep::PlaceSomething: return UiMode::Build;
    case StartStep::GameMode:
    case StartStep::AddModePart: return UiMode::Gamemode;
    case StartStep::Lighting: return UiMode::Light;
    case StartStep::FixProblems:
    case StartStep::Play:
    case StartStep::Export: return UiMode::Publish;
    default: return std::nullopt;
    }
}

}  // namespace

void run_start_action(Shell& s, StartStep step) {
    if (new_frame() && g_getting_started_mutant != GettingStartedMutant::PanelOnly) {
        if (const std::optional<UiMode> mode = step_mode(step)) set_ui_mode(s, *mode);
    }
    switch (step) {
    case StartStep::GameData: open_first_run(); return;
    case StartStep::OpenMap: run_command(s, Command::NewFromTemplate); return;
    case StartStep::SaveProject: run_command(s, Command::SaveAs); return;
    case StartStep::PlaceSomething: show_panel(step_target(step).panel); return;
    case StartStep::GameMode: show_panel(step_target(step).panel); return;
    case StartStep::Lighting: run_command(s, Command::BakeLighting); return;
    case StartStep::FixProblems: {
        std::vector<ui::PreflightFinding> safe;
        for (const ui::PreflightFinding& f : export_findings(s)) {
            if (offers_safe_fix(f)) safe.push_back(f);
        }
        if (safe.empty()) {
            show_panel(new_frame() ? "Checks" : "Issues");
            return;
        }
        apply_safe_fixes(s, std::move(safe));
        return;
    }
    case StartStep::Play: run_command(s, Command::Play); return;
    case StartStep::Export: run_command(s, Command::Export); return;
    case StartStep::MakeMove: show_panel(step_target(step).panel); return;
    case StartStep::AddSound: run_add(s, AddItem::AmbientSound); return;
    case StartStep::AddScript: show_panel(step_target(step).panel); return;
    case StartStep::AddScreen: run_add(s, AddItem::NewScreen); return;
    case StartStep::AddVolume: run_add(s, AddItem::TriggerVolume); return;
    case StartStep::AddFile: show_panel(step_target(step).panel); return;
    case StartStep::AddCosmetic: show_panel(step_target(step).panel); return;
    case StartStep::AddSoundPoint: run_add(s, AddItem::SoundPoint); return;
    case StartStep::AddMaterial: show_panel(step_target(step).panel); return;
    case StartStep::AddModel: show_panel(step_target(step).panel); return;
    case StartStep::AddTubes: run_add(s, AddItem::LaunchTubes); return;
    case StartStep::AddModePart: show_panel(step_target(step).panel); return;
    case StartStep::FinishSetup:
        if (const std::optional<ActorId> next = next_object_to_set_up(s)) s.controller.select(std::span<const ActorId>(&*next, 1), ui::SelectMode::Replace);
        show_panel(step_target(step).panel);
        return;
    case StartStep::Count: return;
    }
}

namespace {

bool step_enabled(Shell& s, StartStep step) {
    switch (step) {
    case StartStep::OpenMap: return command_enabled(s, Command::NewFromTemplate);
    case StartStep::SaveProject: return command_enabled(s, Command::SaveAs);
    case StartStep::Lighting: return command_enabled(s, Command::BakeLighting);
    case StartStep::Play: return command_enabled(s, Command::Play);
    case StartStep::Export: return command_enabled(s, Command::Export);
    default: return true;
    }
}

void draw_row(Shell& s, const StartRow& row) {
    const std::string key(start_step_key(row.step));
    ImGui::PushID(static_cast<int>(row.step));
    ImGui::BeginGroup();
    ImGui::PushStyleColor(ImGuiCol_Text, row.done ? tok::ok : tok::text_disabled);
    kit::TextUnformatted(kit::text(row.done ? ICON_LC_CIRCLE_CHECK : ICON_LC_CIRCLE));
    ImGui::PopStyleColor();
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Text, row.reachable ? tok::text : tok::text_disabled);
    kit::TextUnformatted(kit::text(ui_text(key)));
    if (row.optional) {
        ImGui::SameLine();
        kit::TextDisabled("(optional)");
    }
    ImGui::PopStyleColor();
    ImGui::SameLine();
    if (kit::Button(ICON_LC_BOOK_OPEN, kit::Kind::Secondary, kit::Size::Sm)) show_guide_section(start_step_guide_section(row.step));
    item_tooltip("guide.step_link");
    if (!row.detail.empty()) {
        ImGui::Indent(px(24));
        ImGui::PushStyleColor(ImGuiCol_Text, tok::text_dim);
        kit::TextWrapped(kit::format("%s", row.detail.c_str()));
        ImGui::PopStyleColor();
        ImGui::Unindent(px(24));
    }
    ImGui::EndGroup();

    if (row.reachable && !row.done && !row.button.empty()) {
        ImGui::Indent(px(24));
        kit::BeginDisabled(!step_enabled(s, row.step), "why.setup.step_waiting");
        if (kit::Button(ui::shown_text(row.button.c_str()))) run_start_action(s, row.step);
        kit::EndDisabled();
        item_tooltip(key + ".tip", [&row](std::string_view text) { return step_text(std::string(text), row.step); });
        if (row.step == StartStep::OpenMap) {
            ImGui::SameLine();
            kit::BeginDisabled(!command_enabled(s, Command::OpenProject), "why.setup.cannot_open");
            if (kit::Button("Open project...")) run_command(s, Command::OpenProject);
            kit::EndDisabled();
            item_tooltip("menu.file.open_project");
        }
        ImGui::Unindent(px(24));
    }
    ImGui::Spacing();
    ImGui::PopID();
}

void draw_getting_started(Shell& s) {
    const std::vector<StartRow> rows = getting_started_rows(s);
    std::size_t required = 0, done = 0;
    for (const StartRow& row : rows) {
        if (row.optional) continue;
        ++required;
        done += row.done;
    }
    kit::TextWrapped(kit::format("%s", ui_text("start.intro")));
    const std::string progress = std::to_string(done) + " of " + std::to_string(required) + " done";
    kit::ProgressBar(required == 0 ? 0.f : static_cast<float>(done) / static_cast<float>(required), ImVec2(-1.f, 0.f),
                       kit::opt_text(progress.c_str()));
    ImGui::Separator();
    if (rows.empty()) kit::EmptyState(ICON_LC_LIST_CHECKS, "No steps to show", nullptr);
    for (const StartRow& row : rows) draw_row(s, row);
}

const PanelRegistration kGettingStartedPanel{{
    .id = "GettingStarted",
    .title = "Getting started",
    .icon = ICON_LC_LIST_CHECKS,
    .slot = DockSlot::Right,
    .order = 1,   // beside the Inspector, which keeps the Right column's front tab
    .body = draw_getting_started,
}};

}  // namespace

void draw_getting_started_page(Shell& s) { draw_getting_started(s); }

std::string_view start_step_guide_section(StartStep step) { return kStepGuideSections[static_cast<std::size_t>(step)]; }

}  // namespace echo::shell
