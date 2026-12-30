#include <charconv>
#include <ui/quest_library.hpp>
#include "bake_ui.hpp"
#include <ui/map_file_open.hpp>
#include <ui/stale_lighting_view.hpp>

#include <algorithm>
#include <chrono>
#include <tuple>
#include <cstdio>
#include <optional>
#include <string>
#include <unordered_map>

#include "../material_sidecar.hpp"
#include "commands.hpp"
#include "debug_view.hpp"
#include "frame_hooks.hpp"
#include "ui_mode.hpp"
#include "panels.hpp"
#include "play_panel.hpp"
#include "theme.hpp"
#include "ui_test_hooks.hpp"
#include "page_work.hpp"
#include "viewport_tools.hpp"

#include <echo/bakes/bake_inputs.hpp>
#include <echo/bakes/chart_plan.hpp>
#include <echo/codecs/collision_model.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/importers/mesh/interchange.hpp>
#include <ui/level_layers.hpp>
#include <ui/lighting_job.hpp>
#include <ui/fix_registry.hpp>
#include <ui/preflight.hpp>
#include <ui/unbaked_imports.hpp>
#include <ui/probe_fit.hpp>
#include <ui/bake_eta.hpp>
#include <ui/shell_layout.hpp>

#include "job_strip.hpp"
#include "lighting_hooks.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "user_intent.hpp"
#include "agent/content.hpp"

namespace echo::shell {
namespace fs = std::filesystem;
namespace {
Shell* g_bake_shell = nullptr;   // the window tick_bake last ran for: the registered bake fixes reach it here
bool   g_refuse_after_click = false;

struct BakeUi {
    std::optional<fs::path> cache_project;   // the project path the bake cache's folder was chosen for
    bool                 pinned{};   // a selftest's controller, kept whatever the project path says
    std::vector<ActorId> pushed_hatch;
    std::vector<ActorId> pushed_probe_lit;
    std::vector<ActorId> movables, pushed_movables;   // imports that move
    u64                  movables_document = ~0ull, movables_edits = ~0ull;
    std::vector<ActorId> pushed_fallback;
    bool                 working_light{};
    std::optional<bool>  saved_show_hatch;   // what the settings file holds; set on the first tick
    u64                  pushed_revision{~0ull};
    bool                 was_baking{};
    bool                 cancel_asked{};
    std::unique_ptr<ui::LightingJob>              lighting_fit;
    std::vector<std::unique_ptr<ui::LightingJob>> lighting_draining;   // dropped by a switch; kept until they stop
    agent::LightingFitOutcome                     lighting_outcome;
    std::optional<std::pair<std::string, ui::LightingMiss>> notice_logged;   // the request whose notice the log has
    std::vector<Diagnostic> probe_coverage;   // from the last Bake, Export or probe fit
    u64                     coverage_generation{~0ull};   // document generation probe_coverage was checked on
    u64                     probe_generation{};           // document generation probe_job started on
    std::unique_ptr<ui::ProbeJob>              probe_job;
    std::vector<std::unique_ptr<ui::ProbeJob>> probe_draining;   // replaced or cancelled; kept until they stop
    u64                                        probe_fit_revision{};
    u32                                        probe_checks{};
    ProbeClickTargets                          targets;
    ui::BakeClock                              clock;
    ui::StageTimes                             times;   // the project's bake times, read when a bake starts
    fs::path                                   times_file;
    bool                                       times_read{};
    std::size_t                                refusals{};
};

BakeUi& state() {
    static BakeUi ui;
    return ui;
}

// Beside a saved project; an unsaved map keeps its bakes with the editor's per-user files, which a
// selftest has moved to its scratch folder.
fs::path cache_root(Shell& s) {
    if (!s.session().project_path().empty()) return ui::bake_cache_root(s.session());
    const fs::path user = user_settings_file("bake-cache");
    return user.empty() ? ui::bake_cache_root(s.session()) : user;
}

ImU32 tone_colour(BadgeTone tone) {
    switch (tone) {
        case BadgeTone::Grey:     return tok::text_dim;
        case BadgeTone::BlueGrey: return tok::info;
        case BadgeTone::Amber:    return tok::warn;
        case BadgeTone::Red:      return tok::error;
    }
    return tok::text_dim;
}

void report_bake_end(Shell& s, const ui::BakeStatus& status) {
    if (status.badge == ui::LightingBadge::Failed || status.badge == ui::LightingBadge::NoDxr) {
        log(s, LogLevel::Error, status.text);
        if (new_layout() && !only_for_the_log(s, status.text)) error_message(s, status.text, "Show the log", [](Shell& sh) { open_tool(sh, "log"); });
    } else if (state().cancel_asked) {
        log(s, LogLevel::Info, "Stopped. The map keeps the lighting it had.");
    } else if (!offer_new_brightness(s)) {
        log(s, LogLevel::Info, "Lighting finished.");
        ending_note(s, "lighting", {.text = "The lighting of " + level_title(s) + " is finished."
                                            + (status.keeps_game_light ? std::string(" ") + ui::kKeepsGameLightText : std::string())});
    }
}

void finish_bake_clock(Shell& s, const ui::BakeStatus& status, ui::BakeClock::Clock::time_point now) {
    BakeUi&    ui = state();
    const bool completed = status.badge != ui::LightingBadge::Failed && status.badge != ui::LightingBadge::NoDxr && !ui.cancel_asked;
    if (!ui.clock.finish(completed, now, ui.times) || ui.times_file.empty()) return;
    std::string why;
    if (!ui::save_stage_times(ui.times_file, ui.times, &why))
        log(s, LogLevel::Warning, "The time this took could not be saved for the next estimate: " + why);
}

// The viewport lights an unbaked import as the export ships it: a movable, by probes and sun. One that moves is a movable.
void push_probe_lit(Shell& s, const ui::BakeStatus& status) {
    BakeUi&                     ui = state();
    const ui::EditorController& c = s.controller;
    if (ui.movables_document != c.document_generation() || ui.movables_edits != c.edit_revision()) {
        ui.movables_document = c.document_generation();
        ui.movables_edits    = c.edit_revision();
        ui.movables.clear();
        for (const model::Actor& a : c.document().actors)
            if (ui::imported_movable_model(c.document(), a)) ui.movables.push_back(a.id);
    }
    if (status.unbaked_imports == ui.pushed_probe_lit && ui.movables == ui.pushed_movables) return;
    std::vector<ActorId> lit = status.unbaked_imports;
    lit.insert(lit.end(), ui.movables.begin(), ui.movables.end());
    s.renderer->set_probe_lit(lit, importers::mesh::kMovableLightMaskBitFlags);
    ui.pushed_probe_lit = status.unbaked_imports;
    ui.pushed_movables  = ui.movables;
    redraw_viewport(s);
}

// A map of the user's own that was never finished: nothing in it is out of date yet, so it takes no hatch.
bool never_finished(Shell& s, const ui::BakeStatus& status) { return (status.custom_map || status.blank_map) && !s.bake->has_bound_lighting(); }

bool hatch_drawn(Shell& s, const ui::BakeStatus& status) { return echo::ui::stale_lighting_shown() && !never_finished(s, status); }

// With the hatch off, the out-of-date objects show their last bake, or probe light when they have none.
void push_unbaked_fallback(Shell& s, const ui::BakeStatus& status) {
    static const std::vector<ActorId> kNone;
    BakeUi&                            ui = state();
    const std::vector<ActorId>&        want = hatch_drawn(s, status) ? kNone : status.stale.hatch;
    if (want == ui.pushed_fallback) return;
    s.renderer->set_unbaked_fallback(want);
    ui.pushed_fallback = want;
    redraw_viewport(s);
}

// A map of the user's own is black until its lighting is finished once, so the new layout lights it evenly till then.
void push_working_light(Shell& s, const ui::BakeStatus& status) {
    if (!new_layout()) return;
    const bool lit = never_finished(s, status) && !in_game_view(s) && debug_view() == DebugView::Off;
    s.renderer->set_thumbnail_lighting(lit ? render::ThumbnailLighting::WorkLight : render::ThumbnailLighting::Off);
    if (std::exchange(state().working_light, lit) != lit) redraw_viewport(s);
}

void save_hatch_setting(Shell& s) {
    BakeUi& ui = state();
    if (ui.saved_show_hatch == echo::ui::stale_lighting_shown()) return;
    if (ui.saved_show_hatch.has_value()) save_settings(s);
    ui.saved_show_hatch = echo::ui::stale_lighting_shown();
}

void push_hatch(Shell& s, const ui::BakeStatus& status) {
    static const std::vector<ActorId> kNoHatch;
    BakeUi&                            ui = state();
    const std::vector<ActorId>&        want = hatch_drawn(s, status) ? status.stale.hatch : kNoHatch;
    if (want == ui.pushed_hatch && s.doc_revision == ui.pushed_revision) return;
    s.renderer->set_stale_hatch(want);
    ui.pushed_hatch = want;
    ui.pushed_revision = s.doc_revision;
    redraw_viewport(s);
}

// A light or material edit changes no object: the moving objects are then lit as before it everywhere.
std::string volumes_original_text(u32 changed_objects) {
    const std::string lead = "Players and moving objects keep the original level's light; ";
    if (changed_objects == 0) return lead + "they are lit as before the change";
    return lead + "near the " + std::to_string(changed_objects) + (changed_objects == 1 ? " object" : " objects")
           + " you changed they are lit as before the change";
}

}  // namespace

std::string lighting_notice(const ui::EditorSession& session) {
    const std::optional<ui::LightingRequest>& request = session.lighting_request();
    // Where the game's light stays, no estimate stands in for it.
    if (!request || ui::keeps_game_light(session.lighting_source(), session.document())) return {};
    // A saved row's request names what changed since it was solved; a lookup miss says why nothing shipped fits.
    const bool saved_row = session.derived_lighting().has_value() && request->miss != ui::LightingMiss::CannotCalibrate;
    std::string text = "Approximate lighting on " + level_display_name(request->level) + ": " +
                       (saved_row ? request->why : ui::lighting_miss_text(request->miss, request->refusal));
    if (request->miss == ui::LightingMiss::LawMissing) return text + ". The level's original lighting can't be read, so the result is approximate";
    text += saved_row ? ". The lighting this map was saved with is out of date, so the result is approximate"
                      : ". A general estimate is used instead of this level's original lighting, so the result is approximate";
    if (ui::is_map_file_stage(session.quest_stage())) return text + ". Open the map's project (.emk2) instead, if you have it";
    if (request->miss != ui::LightingMiss::CannotCalibrate) text += ". Lighting options > Work out the original lighting does it on this PC";
    return text;
}

std::vector<BadgeRow> badge_rows(const ui::BakeStatus& status, bakes::BakeParts parts, const bakes::BakeState& bound,
                                 const std::string& notice) {
    std::vector<BadgeRow> rows;
    if (status.badge == ui::LightingBadge::Failed && !status.failure_code.empty()) {
        rows.push_back({BadgeTone::Red, status.text, false, Severity::Blocking, status.failure_code});
    } else if (status.badge == ui::LightingBadge::Failed || status.badge == ui::LightingBadge::NoDxr) {
        rows.push_back({BadgeTone::Red, status.text, false});
    } else if (status.badge == ui::LightingBadge::Baking) {
        rows.push_back({BadgeTone::BlueGrey, "Finishing - " + status.text, false});
    }
    // Until the controller has compared the map with its bake, nothing can be called current or stale.
    if (!status.checked) {
        if (rows.empty()) rows.push_back({BadgeTone::Grey, status.text, false});
        return rows;
    }

    const bakes::StaleSummary& stale = status.stale;
    const bool clickable = status.badge != ui::LightingBadge::Baking && status.badge != ui::LightingBadge::NoDxr;
    const bool uncalibrated = bound.lighting && bound.lighting->calibration == bakes::CalibrationStatus::Uncalibrated;
    const bool approximate = bound.lighting && bound.lighting->calibration == bakes::CalibrationStatus::Approximate;
    const std::string approximate_text = approximate ? ui::approximate_lighting_text(bound.lighting->fit_error_ev) : std::string();
    const bool lighting_preview = bound.lighting && bound.lighting->quality < bakes::BakeQuality::Final;

    if (!status.unsupported.empty()) {
        rows.push_back({BadgeTone::Amber, ui::unsupported_level_text(status.unsupported), false, Severity::Warning,
                        "BAKE.KEEPS_ORIGINAL"});
    } else if (stale.lighting_stale) {
        rows.push_back({BadgeTone::Amber, ui::stale_status(stale, parts, bound, {}, status.custom_map).text, parts.lighting && clickable});
    } else if (!bound.lighting) {
        rows.push_back({BadgeTone::Grey, status.custom_map ? ui::kNotBakedText : ui::kStockLightingText, false});
    } else if (status.keeps_game_light) {
        rows.push_back({BadgeTone::Grey, ui::kKeepsGameLightText, false});
    } else if (uncalibrated && !status.custom_map && notice.empty()) {
        rows.push_back({BadgeTone::Grey, "Lighting uncalibrated for this level", false});
    } else if (approximate) {
        rows.push_back({BadgeTone::Grey, approximate_text, false});
    } else if (lighting_preview) {
        rows.push_back({BadgeTone::BlueGrey, ui::kQuickPreviewText, parts.lighting && clickable});
    } else if (status.custom_map) {
        rows.push_back({BadgeTone::Grey, ui::kCustomMapLightingText, false, std::nullopt, {}, "viewport.custom_map_lighting"});
    }

    // Reflections are captured over the lighting, so they go out of date with it. With the lighting
    // part on and the reflection part off, a geometry or look edit keeps the original reflections.
    const bool reflections_kept = parts.lighting && !parts.probes
                                  && (stale.probes_stale || stale.lighting_stale || (bound.lighting && !bound.probes));
    if (status.keeps_game_light && !parts.probes) {
        rows.push_back({BadgeTone::Grey, "Stock reflections", false});
    } else if (reflections_kept) {
        rows.push_back({BadgeTone::Amber, ui::kReflectionsOriginalText, false, Severity::Warning, "BAKE.REFLECTIONS_ORIGINAL"});
    } else if (stale.probes_stale || stale.lighting_stale) {
        if (!parts.probes) {
            rows.push_back({BadgeTone::Amber,
                            "Reflections can't be redone yet - this export uses the original level's reflections",
                            false});
        } else if (stale.lighting_stale && !parts.lighting) {
            rows.push_back({BadgeTone::Amber,
                            "Reflections can't be redone until the lighting can - this export uses the original "
                            "level's reflections",
                            false});
        } else {
            rows.push_back({BadgeTone::Amber, "Reflections out of date - Finish lighting", clickable});
        }
    } else if (!bound.probes) {
        rows.push_back({BadgeTone::Grey, "Stock reflections", false});
    } else if (bound.probes->quality < bakes::BakeQuality::Final) {
        rows.push_back({BadgeTone::BlueGrey, "Rough reflections - Play and Export make the full version", false});
    }

    // Players, the disc and moving props take their light from the volumes the lighting bake writes.
    // With the volume part off, a lighting bake keeps the stock volumes: an edited level's moving objects
    // stay lit as before the edit, and baking again cannot change that.
    const bool volumes_bakeable = parts.lighting && parts.volumes;
    const std::string kept_stock = "Light on players and moving objects can't be redone yet - "
                                   "this export keeps the original level's lighting on them";
    const bool baked_volumes = bound.lighting && !bound.lighting->irradiance_block.empty();
    // D1: with the lighting part on and the volume part off, an edited map keeps the stock volumes.
    // G-V2: a bake whose volumes the plausibility gate refused ships the stock ones too.
    const bool volumes_refused = volumes_bakeable && bound.lighting && !baked_volumes && !stale.lighting_stale;
    const bool volumes_kept = (parts.lighting && !parts.volumes && (stale.lighting_stale || (bound.lighting && !baked_volumes)))
                              || volumes_refused;
    // A blank map's export ships sky-only volumes then (map_builder), never the ones of the world it removed.
    if (status.keeps_game_light) {
        rows.push_back({BadgeTone::Grey, "Players and moving objects: stock lighting", false});
    } else if (volumes_kept && status.blank_map) {
        rows.push_back({BadgeTone::Amber, ui::blank_sky_volumes_text(bound.lighting != nullptr), false, Severity::Warning,
                        "BAKE.VOLUMES_SKY"});
    } else if (volumes_kept) {
        rows.push_back({BadgeTone::Amber,
                        volumes_original_text(status.changed_from_stock)
                            + (volumes_refused ? " (the new light looked wrong)" : ""),
                        false, Severity::Warning, "BAKE.VOLUMES_ORIGINAL"});
    } else if (volumes_bakeable && status.blank_map && baked_volumes && !stale.lighting_stale) {
        rows.push_back({BadgeTone::Grey,
                        "Approximate lighting for moving objects (players and props on this blank map)",
                        false, Severity::Info, "BAKE.VOLUMES_APPROXIMATE"});
    } else if (stale.lighting_stale) {
        rows.push_back({BadgeTone::Amber,
                        (volumes_bakeable ? std::string("Light on players and moving objects out of date - Finish lighting") : kept_stock),
                        volumes_bakeable && clickable});
    } else if (bound.lighting && bound.lighting->irradiance_block.empty()) {
        rows.push_back({BadgeTone::Amber, kept_stock, false});
    } else if (!bound.lighting) {
        rows.push_back({BadgeTone::Grey, "Players and moving objects: stock lighting", false});
    } else if (uncalibrated && !status.custom_map && notice.empty()) {
        rows.push_back({BadgeTone::Grey, "Players and moving objects: lighting uncalibrated for this level",
                        false});
    } else if (approximate) {
        rows.push_back({BadgeTone::Grey, "Players and moving objects: " + approximate_text, false});
    } else if (lighting_preview) {
        rows.push_back({BadgeTone::BlueGrey,
                        "Players and moving objects: rough lighting - Export makes the full version",
                        false});
    }
    // After the chain, so a stale bake's row cannot hide it.
    if (!notice.empty()) rows.push_back({BadgeTone::Amber, notice, false, Severity::Info, "BAKE.LIGHTING.NOT_SOLVED"});
    return rows;
}

namespace {

const char* origin_text(SolveOrigin origin) {
    switch (origin) {
        case SolveOrigin::Menu:       return "the menu";
        case SolveOrigin::LightPanel: return "the Lighting panel";
        case SolveOrigin::Shortcut:   return "a shortcut";
        case SolveOrigin::Palette:    return "the command palette";
        case SolveOrigin::Agent:      return "an agent";
    }
    return "an unknown place";
}

bool bake_busy(Shell& s) { return s.bake && s.bake->status().badge == ui::LightingBadge::Baking; }

void settle_lighting_fit(Shell& s, ui::LightingJob::Step step) {
    using Step = ui::LightingJob::Step;
    using State = agent::LightingFitOutcome::State;
    BakeUi& ui = state();
    ui::EditorSession& session = s.session();
    agent::LightingFitOutcome& outcome = ui.lighting_outcome;
    const std::string level = level_display_name(ui.lighting_fit->level());
    if (step == Step::Applied) {
        outcome.state = State::Applied;
        outcome.message = "Lighting solved for " + level;
        if (session.derived_lighting()) {
            const bakes::LightAssignment& row = session.derived_lighting()->assignment;
            outcome.message += ": " + (row.status == bakes::CalibrationStatus::Calibrated ? std::string("calibrated")
                                                                                         : ui::approximate_lighting_text(row.fit_error_ev));
        }
        outcome.message += ". Finish the lighting to see it.";
        log(s, LogLevel::Success, outcome.message);
        return;
    }
    if (step == Step::Stale) {
        outcome.state = State::Cancelled;
        outcome.message = "Solving lighting for " + level + " stopped: another level or project was opened before it finished.";
        log(s, LogLevel::Info, outcome.message);
        return;
    }
    const std::span<const Diagnostic> diagnostics = ui.lighting_fit->status().diagnostics();
    for (const Diagnostic& d : diagnostics) log(s, LogLevel::Warning, d.message);
    const bool declined = session.lighting_request() && session.lighting_request()->miss == ui::LightingMiss::CannotCalibrate;
    outcome.state = step == Step::Cancelled ? State::Cancelled : declined ? State::Declined : State::Failed;
    outcome.message = !diagnostics.empty() ? diagnostics.front().message
                      : step == Step::Cancelled ? "Solving lighting for " + level + " was stopped."
                                                : "Solving lighting for " + level + " failed.";
}

}  // namespace

void tick_lighting_fit(Shell& s) {
    BakeUi& ui = state();
    std::erase_if(ui.lighting_draining, [](const std::unique_ptr<ui::LightingJob>& job) { return job->settled(); });
    ui::EditorSession& session = s.session();
    if (ui.lighting_fit) {
        const ui::LightingJob::Step step = ui.lighting_fit->poll(session);
        if (step == ui::LightingJob::Step::Fitting) return;
        settle_lighting_fit(s, step);
        if (!ui.lighting_fit->settled()) ui.lighting_draining.push_back(std::move(ui.lighting_fit));
        ui.lighting_fit.reset();
    }
    // One Warning line per open level and reason; compared in place, so an idle frame builds no text.
    const std::optional<ui::LightingRequest>& request = session.lighting_request();
    if (!request) {
        ui.notice_logged.reset();
        return;
    }
    if (ui.notice_logged && ui.notice_logged->first == request->level && ui.notice_logged->second == request->miss) return;
    ui.notice_logged.emplace(request->level, request->miss);
    if (const std::string notice = lighting_notice(session); !notice.empty()) log(s, LogLevel::Warning, notice + ".");
}

std::string run_solve_lighting_command(Shell& s, const UserIntent& intent) {
    if (std::string r = intent_refusal(intent); !r.empty()) return r;
    ui::EditorSession& session = s.session();
    if (std::string blocked = solve_lighting_blocked_reason(s); !blocked.empty()) return blocked;
    BakeUi& ui = state();
    ui.lighting_fit = std::make_unique<ui::LightingJob>(session, ui::ExplicitSolve(), level_display_name(session.lighting_request()->level));
    ui.lighting_outcome.state = agent::LightingFitOutcome::State::Running;
    ui.lighting_outcome.message.clear();
    ++ui.lighting_outcome.serial;
    log(s, LogLevel::Info,
        "Solving lighting for " + level_display_name(session.lighting_request()->level) + " (slow) - started from " +
            origin_text(intent.origin()) + ". It keeps the graphics card busy and can take hours; you can stop it at any time.");
    return {};
}

void start_probe_job(Shell& s, ui::ProbeJob::Kind kind) {
    BakeUi& ui = state();
    if (ui.probe_job) {
        ui.probe_job->cancel();
        ui.probe_draining.push_back(std::move(ui.probe_job));
    }
    ui.probe_fit_revision = s.doc_revision;
    ui.probe_generation = s.controller.document_generation();
    ui.probe_job = std::make_unique<ui::ProbeJob>(kind, ui::snapshot_for_export(s.session()));
}

void apply_fit(Shell& s, Result<bakes::ProbeSet> fitted) {
    if (!fitted.ok()) {
        for (const Diagnostic& d : fitted.diagnostics()) log(s, LogLevel::Error, d.message);
        return;
    }
    if (s.doc_revision != state().probe_fit_revision) {
        log(s, LogLevel::Warning, "The layout changed while reflection points were being placed, so none were placed. Try again.");
        return;
    }
    const std::size_t probes = fitted.value().probes.size();
    const Status applied = s.controller.set_reflection_probes(fitted.value());
    for (const Diagnostic& d : applied.diagnostics()) log(s, LogLevel::Error, d.message);
    if (!applied.ok()) return;
    log(s, LogLevel::Success, "Placed " + std::to_string(probes) + " reflection point" + (probes == 1 ? "" : "s")
                                  + " to fit this layout. Finish the lighting to use them; Undo brings the previous points back.");
    refresh_probe_coverage(s);
}

void tick_probe_job(Shell& s) {
    BakeUi& ui = state();
    std::erase_if(ui.probe_draining, [](const std::unique_ptr<ui::ProbeJob>& job) { return job->settled(); });
    if (!ui.probe_job || !ui.probe_job->settled()) return;
    std::unique_ptr<ui::ProbeJob> job = std::move(ui.probe_job);
    if (job->cancelled()) {
        log(s, LogLevel::Info, job->kind() == ui::ProbeJob::Kind::Fit ? "Stopped. The reflection points are unchanged."
                                                                      : "The check of the reflection points was stopped.");
        return;
    }
    if (job->kind() == ui::ProbeJob::Kind::Fit) {
        Result<bakes::ProbeSet> fitted = job->take_fit();
        foundation::fill_names(fitted);
        apply_fit(s, std::move(fitted));
        return;
    }
    Result<ui::ProbeCoverage> coverage = job->take_coverage();
    foundation::fill_names(coverage);
    if (coverage.has_value()) foundation::fill_names(coverage.value().warnings);
    ++ui.probe_checks;
    if (!coverage.ok()) {
        for (const Diagnostic& d : coverage.diagnostics()) log(s, LogLevel::Warning, "Reflection points: " + d.message);
        return;
    }
    set_probe_coverage(s, std::move(coverage.value().warnings), ui.probe_generation);
}

void tick_bake(Shell& s) {
    g_bake_shell = &s;
    tick_lighting_fit(s);
    tick_probe_job(s);
    if (!s.renderer) return;
    BakeUi& ui = state();
    if (!ui.pinned) {
        const fs::path& project = s.session().project_path();
        const bool      baking = s.bake && (s.bake->status().badge == ui::LightingBadge::Baking || s.bake->still_ending());
        // A Save As right after opening waits until the old project's lighting is found, or there is nothing to carry.
        const bool      finding = s.bake && s.bake->finding_lighting();
        if (!s.bake || (ui.cache_project != project && !baking && !finding)) {
            auto cache = std::make_shared<ui::BakeCache>(cache_root(s));
            if (s.bake) {
                const Status carried = s.bake->carry_bound_to(*cache);
                if (!carried.ok()) log(s, LogLevel::Warning, "The finished lighting could not be saved with the map: " + carried.diagnostics().front().message);
            }
            ui.cache_project = project;
            s.bake = std::make_unique<ui::BakeController>(s.session(), *s.renderer, std::move(cache));
        }
    }
    s.bake->tick();
    if (const std::shared_ptr<const bakes::ProbeSet> fitted = s.bake->take_fitted_probes()) {
        const Status placed = ui::place_fitted_probes(s.controller, *fitted);
        for (const Diagnostic& d : placed.diagnostics()) {
            log(s, d.severity == Severity::Blocking ? LogLevel::Error : d.severity == Severity::Warning ? LogLevel::Warning : LogLevel::Info,
                d.message);
        }
    }
    const ui::BakeStatus& status = s.bake->status();
    s.controller.set_bake_delta(s.bake->verdict());
    const bool            baking = status.badge == ui::LightingBadge::Baking && !showing_found_lighting(s);
    const auto            now = ui::BakeClock::Clock::now();
    if (baking) {
        if (!ui.clock.running()) ui.clock.start({}, now);
        ui.clock.observe(ui::bake_stage_of(status), status.progress.value_or(0.f), now);
    }
    if (ui.was_baking && !baking) {
        report_bake_end(s, status);
        finish_bake_clock(s, status, now);
    }
    ui.was_baking = baking;
    push_hatch(s, status);
    push_probe_lit(s, status);
    push_unbaked_fallback(s, status);
    push_working_light(s, status);
    save_hatch_setting(s);
    sync_baked_only_preview(s);
    start_waiting_lighting(s);
}

std::vector<ui::Issue> bake_issues(const std::vector<BadgeRow>& rows) {
    std::vector<ui::Issue> issues;
    for (const BadgeRow& row : rows) {
        if (row.issue) issues.push_back({*row.issue, row.code, row.text + ".", {}});
    }
    return issues;
}

std::span<const ActorId> unbaked_imports(Shell& s) {
    if (!s.bake || !s.session().is_open()) return {};
    return s.bake->status().unbaked_imports;
}

std::vector<ui::Issue> bake_issues(Shell& s) {
    if (!s.bake || !s.session().is_open()) return {};
    std::vector<ui::Issue> issues = bake_issues(badge_rows(s.bake->status(), s.bake->parts(), s.bake->bound(), lighting_notice(s.session())));
    if (std::optional<Diagnostic> refusal = s.bake->parts_refusal()) {
        issues.insert(issues.begin(), {refusal->severity, refusal->code, refusal->message + ".", {}});
    }
    if (state().coverage_generation == s.controller.document_generation()) {
        for (const Diagnostic& d : state().probe_coverage) issues.push_back({d.severity, d.code, d.message, {}});
    }
    if (const bakes::BakeState bound = s.bake->bound(); bound.lighting) {
        // A bake finding names its actor by node id: subject_id, else the way the baker wrote it, 0x and hex digits.
        const auto subject_nodeid = [](const Diagnostic& d) -> std::optional<u64> {
            if (d.subject_id != 0) return d.subject_id;
            const std::string_view subject = d.subject;
            if (!subject.starts_with("0x")) return std::nullopt;
            u64         v = 0;
            const char* end = subject.data() + subject.size();
            const auto [ptr, ec] = std::from_chars(subject.data() + 2, end, v, 16);
            return ec == std::errc{} && ptr == end ? std::optional<u64>(v) : std::nullopt;
        };
        std::unordered_map<u64, const model::Actor*> by_nodeid;
        for (const model::Actor& a : s.session().document().actors) by_nodeid.emplace(static_cast<u64>(a.nodeid), &a);
        for (const Diagnostic& d : bound.lighting->report.warnings) {
            if (d.code != bakes::kUnbakedInGameCode) continue;
            const std::optional<u64> nodeid = subject_nodeid(d);
            const auto               actor = nodeid ? by_nodeid.find(*nodeid) : by_nodeid.end();
            if (actor == by_nodeid.end()) continue;
            issues.push_back({d.severity, d.code, actor->second->name + " won't show finished lighting in the game because " + d.message + ".", actor->second->id});
        }
    }
    const model::Document&            doc = s.session().document();
    const std::shared_ptr<const bakes::LightingArtifacts> lighting = s.bake->bound().lighting;
    if (const std::vector<ActorId> movers = ui::unlit_movers(doc, lighting.get()); !movers.empty()) {
        std::erase_if(issues, [](const ui::Issue& issue) { return issue.code == "BAKE.VOLUMES_SKY"; });
        issues.push_back({Severity::Warning, "BAKE.MOVERS_DARK", ui::unlit_movers_text(doc, movers), movers.front()});
    }
    return issues;
}

namespace {

// The whole lighting: finishing only what changed would start nothing, as no fixed object did.
Status finish_for_movers(ui::EditorController& c, const ui::PreflightFinding&) {
    const auto refused = [](const char* why) { return Status({{Severity::Blocking, "BAKE.MOVERS_DARK", why, {}, {}}}); };
    if (g_bake_shell == nullptr || &g_bake_shell->controller != &c || !g_bake_shell->bake) return refused("Open a map first to finish its lighting.");
    if (!g_bake_shell->bake->parts().volumes) return refused("This PC can't make the light for moving objects in this map.");
    return run_bake_scope(*g_bake_shell, BakeScope::Whole);
}

const ui::FixHandlerRegistration kFinishForMovers{ui::PreflightFix::FinishForMovers, finish_for_movers};
const ui::KnownFixRegistration   kMoversDark{"BAKE.MOVERS_DARK", ui::PreflightFix::FinishForMovers, "Finish lighting"};

}  // namespace

void set_probe_coverage(Shell&, std::vector<Diagnostic> warnings, u64 document_generation) {
    state().probe_coverage = std::move(warnings);
    state().coverage_generation = document_generation;
}

// A running fit is left alone: it checks coverage itself once it lands.
void refresh_probe_coverage(Shell& s) {
    if (!s.session().is_open() || probe_fit_running()) return;
    state().probe_coverage.clear();
    start_probe_job(s, ui::ProbeJob::Kind::Coverage);
}

void fit_reflection_probes(Shell& s) {
    if (!s.session().is_open() || probe_fit_running()) return;
    start_probe_job(s, ui::ProbeJob::Kind::Fit);
    log(s, LogLevel::Info, "Placing reflection points for this layout in the background.");
}

Status fit_reflection_probes_fix(ui::EditorController& c) {
    if (g_bake_shell == nullptr || &g_bake_shell->controller != &c || !g_bake_shell->session().is_open()) {
        return Status({{Severity::Blocking, "BAKE.FIX.NO_EDITOR", "Open a map first to place reflection points.",
                        {}, {}}});
    }
    fit_reflection_probes(*g_bake_shell);
    return Status{};
}

bool probe_fit_running() { return state().probe_job && state().probe_job->kind() == ui::ProbeJob::Kind::Fit; }

bool probe_job_running() { return state().probe_job != nullptr; }

namespace {
bool g_keep_jobs_at_exit = false;
}

void shutdown_bake_ui() {
    g_bake_shell = nullptr;
    BakeUi& ui = state();
    if (ui.probe_job) ui.probe_job->cancel();
    for (const auto& job : ui.probe_draining) job->cancel();
    if (ui.lighting_fit) ui.lighting_fit->cancel();
    for (const auto& job : ui.lighting_draining) job->cancel();
    if (g_keep_jobs_at_exit) return;
    // Each job's future blocks until its worker returns. Left to the static BakeUi, a worker outlives
    // the shell and reads freed level sources (0xC0000005 at exit after a cancelled bake).
    ui.probe_job.reset();
    ui.probe_draining.clear();
    ui.lighting_fit.reset();
    ui.lighting_draining.clear();
}

bool bake_ui_jobs_alive() {
    const BakeUi& ui = state();
    return ui.probe_job || !ui.probe_draining.empty() || ui.lighting_fit || !ui.lighting_draining.empty();
}

ProbeClickTargets& probe_click_targets() { return state().targets; }

std::string bake_blocked_reason(bool offered, bool open, bool prewarming, bool job_busy, std::optional<f32> fit_fraction,
                                const ui::BakeStatus& status) {
    if (!offered || !open) return "No part of this level's lighting can be finished.";
    if (fit_fraction) {
        return "Fitting lighting to this level - " + std::to_string(static_cast<int>(*fit_fraction * 100.f)) + " %";
    }
    if (prewarming || !status.checked) return "Reading the level's original lighting.";
    if (job_busy) return "A Play or Export is running.";
    if (status.badge == ui::LightingBadge::Baking) return "The lighting is being finished now.";
    if (status.badge == ui::LightingBadge::NoDxr) return status.text;
    return {};
}

std::optional<f32> lighting_fit_fraction() {
    const ui::LightingJob* fit = state().lighting_fit.get();
    return fit ? std::optional<f32>(fit->fraction()) : std::nullopt;
}

bool lighting_fit_running() { return state().lighting_fit != nullptr; }

bool bake_offered(Shell& s) { return s.bake && (s.bake->parts().lighting || s.bake->parts().probes); }

// The controller reads as baking while it shows a finished lighting: a run that just ended was baking the frame before.
bool showing_found_lighting(Shell& s) {
    if (!s.bake || state().was_baking) return false;
    const ui::BakeStatus& status = s.bake->status();
    return status.badge == ui::LightingBadge::Baking && !status.stage && status.progress == 1.f;
}

bool bake_prewarm_pending(Shell& s) {
    return bake_offered(s) && s.session().is_open() && (s.bake->prewarming() || !s.bake->status().checked || showing_found_lighting(s));
}

bool bake_available(Shell& s) { return bake_unavailable_reason(s).empty(); }

std::string bake_unavailable_reason(Shell& s) {
    if (!s.bake) return "Finishing the lighting is not available in this copy of the editor.";
    // The controller refuses while layers load; a restarted editor opens its recovered work that way.
    if (const std::optional<Diagnostic> loading = ui::layers_loading(s.session().layer_load_in_flight(), "The bake")) return loading->message;
    return bake_blocked_reason(bake_offered(s), s.session().is_open(), s.bake->prewarming(), play_job_busy(),
                               lighting_fit_fraction(), s.bake->status());
}

namespace {
struct LevelChoice {
    bakes::FinalLevel level;
    const char*       label;
    const char*       plain;
    const char*       arena_time;   // a Final bake of mpl_arena_a on this machine's RTX card (BAKEQUALITY)
};
constexpr LevelChoice kLevelChoices[] = {
    {bakes::FinalLevel::Draft, "Draft", "Fastest. Grainy light; for checking a layout.", "about 10 s"},
    {bakes::FinalLevel::Normal, "Normal", "The standard quality.", "about 25 s"},
    {bakes::FinalLevel::High, "High", "4x the light samples: smoother, slower.", "about 1 min"},
    {bakes::FinalLevel::Ultra, "Ultra", "16x the light samples: smoothest, slowest.", "about 4 min"},
    {bakes::FinalLevel::Custom, "Custom", "Your own settings, below.", nullptr},
};

const char* level_label(bakes::FinalLevel level) {
    for (const LevelChoice& c : kLevelChoices)
        if (c.level == level) return c.label;
    return "Normal";
}

void draw_bake_quality(Shell& s) {
    kit::TextDisabled("Quality (saved with the map)");
    bakes::FinalQualitySetting q = s.session().bake_quality();
    bool changed = false;
    const LevelChoice* chosen = &kLevelChoices[1];
    if (kit::BeginSegmented("##bake_level")) {
        for (const LevelChoice& c : kLevelChoices) {
            if (kit::SegmentButton(ui::shown_text(c.label), q.level == c.level)) q.level = c.level, changed = true;
            if (q.level == c.level) chosen = &c;
        }
        kit::EndSegmented();
    }
    if (chosen->arena_time) kit::TextDisabled(kit::format("%s  (arena: %s)", chosen->plain, chosen->arena_time));
    else kit::TextDisabled(kit::format("%s", chosen->plain));
    changed |= kit::Checkbox(kit::label("Soft light blocks light surfaces too"), &q.volume_lights);
    kit::SetItemTooltip("Soft light blocks also light the surfaces around them. Off: the game's own levels have no "
                          "volume light, and the shafts still show at runtime.");
    if (q.level == bakes::FinalLevel::Custom) {
        ImGui::Indent();
        ImGui::SetNextItemWidth(px(200));
        changed |= kit::SliderScalar(kit::label("Light samples per texel"), ImGuiDataType_U32, &q.texel_samples, &bakes::kCustomSamplesMin,
                                       &bakes::kCustomSamplesMax, "%u", ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
        kit::SetItemTooltip("More samples: less grain, takes longer. Normal is 1024.");
        constexpr u32 kNoBounces = 0, kMaxBounces = 4;
        ImGui::SetNextItemWidth(px(200));
        changed |= kit::SliderScalar(kit::label("Light bounces"), ImGuiDataType_U32, &q.bounces, &kNoBounces, &kMaxBounces,
                                       kit::opt_text(q.bounces == 0 ? "level default" : "%u"), ImGuiSliderFlags_AlwaysClamp);
        kit::SetItemTooltip("How many times light bounces off surfaces. The level default is 3.");
        if (q.bounces != 0) kit::TextColored(to_vec4(tok::warn), "Changes brightness: the level's lighting was tuned at its default.");
        ImGui::SetNextItemWidth(px(200));
        changed |= kit::SliderFloat(kit::label("Smoothing"), &q.filter_strength, 0.f, bakes::kFilterStrengthMax, kit::opt_text(q.filter_strength == 0.f ? "off" : "%.2f"),
                                      ImGuiSliderFlags_AlwaysClamp);
        kit::SetItemTooltip("How much grain is smoothed away. Higher is smoother but softens small light shapes. Normal is 1.");
        ImGui::SetNextItemWidth(px(200));
        changed |= kit::SliderFloat(kit::label("Shadow detail on new models"), &q.new_chart_scale, bakes::kNewChartScaleMin, bakes::kNewChartScaleMax, "%.2fx",
                                      ImGuiSliderFlags_AlwaysClamp);
        kit::SetItemTooltip("How fine the shadows are on models you added. The level's own walls and floors keep the game's detail.");
        ImGui::Unindent();
    }
    if (changed) s.session().set_bake_quality(q);
}

// A bake that takes the GPU or the editor down must not take the edits with it: the recovery copy holds them.
struct ScopeChoice {
    BakeScope         scope;
    bakes::RebakeMode mode;
    const char*       what;
    const char*       times_key;
};
constexpr ScopeChoice kScopeChoices[] = {
    {BakeScope::OutOfDate, bakes::RebakeMode::OutOfDate, "out-of-date objects only", "out_of_date"},
    {BakeScope::Selected, bakes::RebakeMode::Selected, "selected objects only", "selected"},
    {BakeScope::New, bakes::RebakeMode::NewOnly, "new objects only", "new"},
};

BakeScope g_bake_scope = BakeScope::Whole;

void autosave_before_bake(Shell& s) {
    if (s.session().is_open() && has_unsaved_edits(s)) autosave_now(s);
}

void read_bake_times(Shell& s) {
    BakeUi&        ui = state();
    const fs::path file = ui::bake_times_path(s.session().project_path());
    if (ui.times_read && file == ui.times_file) return;
    ui.times = ui::load_stage_times(file);
    ui.times_file = file;
    ui.times_read = true;
}

void start_bake_clock(Shell& s, std::string_view scope, bakes::BakeQuality quality) {
    BakeUi& ui = state();
    read_bake_times(s);
    const std::string level =
        quality == bakes::BakeQuality::Final ? std::string("Final ") + level_label(s.session().bake_quality().level) : std::string("Preview");
    ui.clock.start(ui::bake_times_key(scope, level), ui::BakeClock::Clock::now());
}

std::string_view rebake_times_key(bakes::RebakeMode mode) {
    for (const ScopeChoice& c : kScopeChoices)
        if (c.mode == mode) return c.times_key;
    return "whole";
}

// nothing_new_reason, rebuilt only when one of its inputs moves: the Bake controls ask every frame.
const char* nothing_new_text(const bakes::StaleSummary& stale) {
    static std::string                                       reason;
    static std::optional<std::tuple<u32, std::size_t, bool>> inputs;
    const std::tuple<u32, std::size_t, bool>                 now{stale.added_instances, stale.hatch.size(), stale.settings_changed};
    if (inputs != now) {
        inputs = now;
        reason = ui::nothing_new_reason(stale);
    }
    return reason.empty() ? nullptr : reason.c_str();
}
}  // namespace

std::optional<bakes::BakeQuality> g_last_requested_bake;

std::optional<bakes::BakeQuality> last_requested_bake() { return g_last_requested_bake; }

std::optional<ui::BakeRequest> g_last_bake_request;

Status request_bake(Shell& s, bakes::BakeQuality quality) {
    if (!s.bake || !bake_available(s)) {
        ++state().refusals;
        return Status({{Severity::Blocking, "BAKE.REFUSED", bake_unavailable_reason(s), {}, {}}});
    }
    if (page_work_running(s)) {
        after_page_work(s, [quality](Shell& shell) { (void)request_bake(shell, quality); });
        return {};
    }
    const ui::BakeRequest request{quality, ui::BakeReason::Manual};
    const Status requested = s.bake->request(request);
    for (const Diagnostic& d : requested.diagnostics()) log(s, LogLevel::Error, d.message);
    if (!requested.ok()) return requested;
    g_last_requested_bake = quality;
    g_last_bake_request = request;
    start_bake_clock(s, "whole", quality);
    autosave_before_bake(s);
    refresh_probe_coverage(s);
    state().cancel_asked = false;
    state().was_baking = true;
    log(s, LogLevel::Info,
        (quality == bakes::BakeQuality::Final ? std::string("Finishing the lighting, ") + level_label(s.session().bake_quality().level) + " quality"
                                              : std::string("A quick look, only here; Play and Export finish the lighting at full quality"))
            + ", " + ui::bake_law_label(s.session().document()));
    return {};
}

// The selective rebakes merge into the bound bake, or with none bound into the game's original bake.
Status request_rebake(Shell& s, bakes::RebakeMode mode, const char* what) {
    Status status;
    const auto refuse = [&s, &status](std::string code, std::string message) {
        ++state().refusals;
        log(s, LogLevel::Warning, message);
        status.add(Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}});
        return status;
    };
    if (!s.bake || !bake_available(s)) return refuse("E_UNAVAILABLE", bake_unavailable_reason(s));
    const bool over_original = s.bake->bound().lighting == nullptr;
    if (over_original && codecs::stock_world_removed(s.session().document()))
        return refuse("E_UNAVAILABLE", "This map has no original lighting to keep: finish the lighting of the whole map once first.");
    if (mode == bakes::RebakeMode::Selected && s.controller.selection().empty() && s.controller.selection().backdrop().empty())
        return refuse("E_ARGS", "Select the objects to re-light first.");
    if (mode == bakes::RebakeMode::NewOnly && s.bake->status().checked) {
        std::string nothing_new = ui::nothing_new_reason(s.bake->status().stale);
        if (!nothing_new.empty()) return refuse("E_NOTHING_NEW", std::move(nothing_new));
    }
    ui::BakeRequest request{bakes::BakeQuality::Final, ui::BakeReason::Manual};
    request.scope.mode = mode;
    if (mode == bakes::RebakeMode::OutOfDate) request.scope.states = s.bake->status().surfaces;
    if (mode == bakes::RebakeMode::Selected) {
        for (const ActorId id : s.controller.selection().actors())
            if (const model::Actor* a = model::find_actor(s.session().document(), id)) request.scope.selected.push_back(static_cast<u64>(a->nodeid));
        for (const ui::BackdropPick& pick : s.controller.selection().backdrop())
            request.scope.selected.push_back(bakes::backdrop_nodeid(pick.piece.mesh_row));
    }
    const Status requested = s.bake->request(request);
    for (const Diagnostic& d : requested.diagnostics()) log(s, LogLevel::Error, d.message);
    if (!requested.ok()) return requested;
    g_last_bake_request = std::move(request);
    start_bake_clock(s, rebake_times_key(mode), bakes::BakeQuality::Final);
    autosave_before_bake(s);
    refresh_probe_coverage(s);
    state().cancel_asked = false;
    state().was_baking = true;
    log(s, LogLevel::Info, std::string("Finishing the lighting, ") + what + "; objects set to Keep original lighting keep their lighting");
    return status;
}

const char* bake_unavailable_text(Shell& s) {
    // Rebuilt only when an input of bake_unavailable_reason changes, so steady frames allocate nothing.
    static u64         inputs = ~0ull;
    static std::string reason;
    const ui::BakeStatus*    status = s.bake ? &s.bake->status() : nullptr;
    const std::optional<f32> fit = lighting_fit_fraction();
    const u64 now = u64(s.bake != nullptr) | u64(s.session().is_open()) << 1 | u64(s.bake && s.bake->prewarming()) << 2
                    | u64(play_job_busy()) << 3 | u64(status && status->checked) << 4 | u64(fit.has_value()) << 5
                    | u64(s.session().layer_load_in_flight().has_value()) << 6 | u64(bake_offered(s)) << 7
                    | u64(status ? static_cast<u32>(status->badge) : 0u) << 8 | u64(fit ? static_cast<u32>(*fit * 100.f) : 0u) << 16;
    if (now != inputs) {
        inputs = now;
        reason = bake_unavailable_reason(s);
    }
    return reason.empty() ? nullptr : reason.c_str();
}

BakeScope bake_scope() { return g_bake_scope; }

void set_bake_scope(BakeScope scope) { g_bake_scope = scope; }

const char* bake_scope_blocked(Shell& s, BakeScope scope) {
    if (scope == BakeScope::Whole || !s.bake || !s.session().is_open() || g_refuse_after_click) return nullptr;
    // The toolbar asks every frame; stock_world_removed walks the document, so it is asked once per edit.
    static u64  checked_generation = ~0ull;
    static bool no_original = false;
    const bool  over_original = s.bake->bound().lighting == nullptr;
    if (checked_generation != s.session().generation()) {
        checked_generation = s.session().generation();
        no_original = codecs::stock_world_removed(s.session().document());
    }
    if (over_original && no_original) return "This map has no original lighting to keep: finish the lighting of the whole map once first.";
    if (scope == BakeScope::Selected && s.controller.selection().empty() && s.controller.selection().backdrop().empty())
        return "Select the objects to re-light first.";
    if (scope == BakeScope::New && s.bake->status().checked) return nothing_new_text(s.bake->status().stale);
    return nullptr;
}

const char* bake_blocked_text(Shell& s, BakeScope scope) {
    if (const char* unavailable = bake_unavailable_text(s)) return unavailable;
    return bake_scope_blocked(s, scope);
}

Status run_bake_scope(Shell& s, BakeScope scope) {
    for (const ScopeChoice& c : kScopeChoices)
        if (c.scope == scope) return request_rebake(s, c.mode, c.what);
    return request_bake(s, bakes::BakeQuality::Final);
}

void draw_bake_quality_settings(Shell& s) { draw_bake_quality(s); }

std::optional<double> bake_seconds_left() {
    BakeUi& ui = state();
    if (!ui.clock.running()) return std::nullopt;
    const auto now = ui::BakeClock::Clock::now();
    if (const std::optional<double> known = ui.clock.seconds_left(ui.times, now)) return known;
    const f32 done = ui.clock.done_so_far(ui.times, now);
    if (done < 0.15f) return std::nullopt;
    return ui.clock.seconds_running(now) * (1.0 - done) / done;   // the first one: as fast as it went so far
}

f32 bake_done_so_far() {
    BakeUi& ui = state();
    return ui.clock.done_so_far(ui.times, ui::BakeClock::Clock::now());
}

std::optional<double> bake_seconds_expected(Shell& s, BakeScope scope, std::optional<bakes::FinalLevel> level) {
    // A running bake's times belong to its clock: a project saved under a new name must not swap them midway.
    if (!state().clock.running()) read_bake_times(s);
    const char* scope_key = "whole";
    for (const ScopeChoice& c : kScopeChoices)
        if (c.scope == scope) scope_key = c.times_key;
    const std::string quality = level ? std::string("Final ") + level_label(*level) : std::string("Preview");
    const auto        took = state().times.by_key.find(ui::bake_times_key(scope_key, quality));
    if (took == state().times.by_key.end()) return std::nullopt;
    double seconds = 0;
    for (const double stage : took->second) seconds += stage;
    return seconds;
}

namespace {

bool g_fake_probe_fit = false;
bool g_fake_lighting_fit = false;

// The running bake's line and its time left, rebuilt only when either moves.
const char* bake_progress_text(const ui::BakeStatus& status) {
    static std::string text;
    static std::string shown_status;
    static long long   shown_left = -2;
    const BakeUi&      ui = state();
    const long long    left = ui::time_left_shown(ui.clock.seconds_left(ui.times, ui::BakeClock::Clock::now()));
    if (left != shown_left || status.text != shown_status) {
        shown_left = left;
        shown_status = status.text;
        text = status.text + " - " + ui::time_left_text(left < 0 ? std::nullopt : std::optional<double>(static_cast<double>(left)));
    }
    return text.c_str();
}

// One running job's progress bar; its labelled Cancel follows on the same line. Each Cancel is a literal call so
// its parity row names it.
void job_progress(JobStripStyle style, float fraction, const char* text, const char* progress_key) {
    kit::ProgressBar(fraction, ImVec2(px(style == JobStripStyle::TopBar ? 160.f : 220.f), 0.f), kit::opt_text(text));
    item_tooltip(progress_key);
    ImGui::SameLine();
}

// The popover stacks the rows; the toolbar and the top bar keep them on one line.
bool job_cancelled(JobStripStyle style, bool pressed) {
    if (style != JobStripStyle::Popover) ImGui::SameLine();
    return pressed;
}

}  // namespace

bool cancel_bake(Shell& s) {
    const bool waited = forget_waiting_lighting();
    if (!bake_busy(s)) return waited;
    if (!s.bake->cancel()) {
        message(s, "Too late to stop: the lighting is finished and shows in a moment.");
        return false;
    }
    state().cancel_asked = true;
    return true;
}

bool cancel_probe_fit() {
    if (g_fake_probe_fit) {
        g_fake_probe_fit = false;
        return true;
    }
    if (!probe_fit_running()) return false;
    state().probe_job->cancel();
    return true;
}

bool cancel_probe_check() {
    if (!probe_job_running() || probe_fit_running()) return false;
    state().probe_job->cancel();
    return true;
}

bool cancel_lighting_fit() {
    if (g_fake_lighting_fit) {
        g_fake_lighting_fit = false;
        return true;
    }
    if (!state().lighting_fit) return false;
    state().lighting_fit->cancel();
    return true;
}

bool lighting_solve_running() { return state().lighting_fit != nullptr || g_fake_lighting_fit; }

bool lighting_solve_stopping() { return !state().lighting_draining.empty(); }

std::string solve_lighting_blocked_reason(Shell& s) {
    std::string blocked = ui::solve_lighting_blocked(s.session(), lighting_solve_running(), bake_busy(s));
    // Two fits never share the GPU: a job a switch dropped runs on until its next GPU bake sees the cancel.
    if (blocked.empty() && lighting_solve_stopping())
        return "Still stopping the last run. Try again in a moment.";
    return blocked;
}

std::string solve_lighting_tooltip(Shell& s) {
    const std::optional<ui::LightingRequest>& request = s.session().lighting_request();
    return "Uses this PC's graphics card to work out " + level_display_name(request ? request->level : s.session().lighting_source()) +
           "'s lighting. Takes minutes on a fast card and can take hours on most. Stock levels do not need it: their solved "
           "lighting ships with EchoConstruct.";
}

agent::LightingFitOutcome lighting_fit_outcome() { return state().lighting_outcome; }

bool any_job_running(Shell& s) {
    return state().lighting_fit != nullptr || state().probe_job != nullptr || g_fake_probe_fit || g_fake_lighting_fit
           || (s.bake != nullptr && s.bake->status().badge == ui::LightingBadge::Baking) || ui::mated::store_carry_progress().has_value();
}

void draw_close_after_carry(Shell& s) {
    if (!settle_close_after_carry(s)) return;
    constexpr const char* kTitle = "Closing EchoConstruct";
    if (!ImGui::IsPopupOpen(kTitle)) ImGui::OpenPopup(kTitle);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ECHO_TEST_OPEN(kTitle);
    if (!kit::BeginPopupModal(kit::label(kTitle), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
    if (!ui::mated::store_carries_pending()) {   // the carry ended with a warning: shown here, as the log closes with the editor
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 34.f);
        for (const std::string& warning : s.exit_carry_warnings) kit::TextUnformatted(kit::text(warning.c_str()));
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
        if (kit::Button("Quit", kit::Kind::Primary)) {
            s.quit = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (kit::Button("Keep editing")) {
            s.close_after_carry = false;
            s.exit_carry_warnings.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
        return;
    }
    const std::optional<ui::mated::StoreCarryProgress> carry = ui::mated::store_carry_progress();
    std::string project = "the project", folder;
    if (carry) {
        project = echo::path_utf8(carry->to.filename());
        project.resize(project.size() - std::string_view(".materials.d").size());
        folder = " to " + echo::path_utf8(carry->to.parent_path());
    }
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 34.f);
    kit::TextUnformatted(kit::text(("EchoConstruct closes once the material store of " + project + " has been copied" + folder + ".").c_str()));
    if (carry) {
        const std::string files = std::to_string(carry->done) + " of " + std::to_string(carry->total) + " files";
        kit::ProgressBar(carry->total ? float(carry->done) / float(carry->total) : 0.f, ImVec2(-1.f, 0.f), kit::opt_text(files.c_str()));
    }
    kit::TextUnformatted(kit::text(("If you quit now, the copy finishes the next time you open " + project + ".").c_str()));
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    if (kit::Button("Quit now")) {
        s.quit = true;
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (kit::Button("Keep editing")) {
        s.close_after_carry = false;
        s.exit_carry_warnings.clear();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

void draw_job_strip(Shell& s, JobStripStyle style) {
    if (const std::optional<ui::QuestLibrary::EncodeProgress> encoding = s.controller.quest_library().encode_progress()) {
        char text[96];
        std::snprintf(text, sizeof text, "Compressing Quest textures %u of %u", encoding->textures_done, encoding->textures_total);
        const float fraction = encoding->textures_total ? float(encoding->textures_done) / float(encoding->textures_total) : 0.f;
        job_progress(style, fraction, text, "toolbar.quest_texture_progress");
    }
    if (const std::optional<ui::mated::StoreCarryProgress> carry = ui::mated::store_carry_progress()) {
        const std::string text = "Copying the material store to " + echo::path_utf8(carry->to.parent_path()) + ": " + std::to_string(carry->done)
                                 + " of " + std::to_string(carry->total) + " files";
        job_progress(style, carry->total ? float(carry->done) / float(carry->total) : 0.f, text.c_str(), "toolbar.store_carry_progress");
    }
    if (ui::LightingJob* fit = state().lighting_fit.get()) {
        const std::string text = "Solving lighting for " + level_display_name(fit->level()) + " (slow)";
        job_progress(style, fit->fraction(), text.c_str(), "toolbar.lighting_fit_progress");
        if (job_cancelled(style, kit::ToolButton("Stop solving lighting", ICON_LC_CIRCLE_X, "toolbar.lighting_fit_cancel"))) run_command(s, Command::StopLightingSolve);
    } else if (g_fake_lighting_fit) {
        job_progress(style, 0.5f, "Solving lighting for the fixture (slow)", "toolbar.lighting_fit_progress");
        if (job_cancelled(style, kit::ToolButton("Stop solving lighting", ICON_LC_CIRCLE_X, "toolbar.lighting_fit_cancel"))) run_command(s, Command::StopLightingSolve);
    }
    state().targets.probe_cancel.reset();
    if (ui::ProbeJob* job = state().probe_job.get()) {
        const bool fit = job->kind() == ui::ProbeJob::Kind::Fit;
        job_progress(style, job->fraction(), fit ? "Placing reflection points" : "Checking reflection points",
                     fit ? "toolbar.probe_fit_progress" : "toolbar.probe_check_progress");
        const bool pressed = fit ? kit::ToolButton("Cancel probe fit", ICON_LC_CIRCLE_X, "toolbar.probe_job_cancel")
                                 : kit::ToolButton("Cancel probe check", ICON_LC_CIRCLE_X, "toolbar.probe_job_cancel");
        if (job_cancelled(style, pressed)) {
            if (fit) cancel_probe_fit();
            else cancel_probe_check();
        }
        state().targets.probe_cancel = ClickRect{ImGui::GetItemRectMin(), ImGui::GetItemRectMax()};
    } else if (g_fake_probe_fit) {
        job_progress(style, 0.5f, "Placing reflection points", "toolbar.probe_fit_progress");
        if (job_cancelled(style, kit::ToolButton("Cancel probe fit", ICON_LC_CIRCLE_X, "toolbar.probe_job_cancel"))) cancel_probe_fit();
        state().targets.probe_cancel = ClickRect{ImGui::GetItemRectMin(), ImGui::GetItemRectMax()};
    }
    if (!s.bake) return;
    const ui::BakeStatus& status = s.bake->status();
    if (status.badge == ui::LightingBadge::Baking) {
        job_progress(style, status.progress.value_or(0.f), bake_progress_text(status), "toolbar.bake_progress");
        if (job_cancelled(style, kit::ToolButton("Cancel bake", ICON_LC_CIRCLE_X, "toolbar.bake_cancel"))) cancel_bake(s);
    }
}

void draw_bake_button(Shell& s) {
    if (!bake_offered(s)) return;   // no part can bake in this build: the badge rows say so, no dead button
    toolbar_divider();
    draw_job_strip(s, JobStripStyle::Toolbar);
    const ui::BakeStatus& status = s.bake->status();
    if (status.badge == ui::LightingBadge::Baking) return;
    const bool enabled = bake_available(s);
    if (toolbar_button(ICON_LC_SUN, "Finish lighting", "toolbar.bake", ButtonKind::Plain, enabled)) {
        request_bake(s, bakes::BakeQuality::Final);
    }
    if (!enabled && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (const char* why = bake_unavailable_text(s)) kit::SetTooltip(kit::format("%s", why));
    }
    // The chevron stays live while a bake cannot start: the menu also holds the quality, the probe fit and the
    // reflections choice, and only its bake rows wait.
    ImGui::SameLine(0.f, px(1));
    if (kit::IconButton("Lighting options", ICON_LC_CHEVRON_DOWN, "toolbar.bake_quality")) ImGui::OpenPopup("##bake_quality_menu");
    state().targets.bake_chevron = ClickRect{ImGui::GetItemRectMin(), ImGui::GetItemRectMax()};
    ECHO_TEST_OPEN("##bake_quality_menu");
    if (ImGui::BeginPopup("##bake_quality_menu")) {
        // A bake row that waits says why, in place of its own tooltip.
        const char* why_not = enabled ? nullptr : bake_unavailable_text(s);
        const bool  waits = why_not != nullptr;
        if (kit::MenuItem(kit::label("Finish lighting"), "Ctrl+Shift+B", false, kit::EnabledIf{enabled, nullptr, ui::shown_text(why_not)})) request_bake(s, bakes::BakeQuality::Final);
        state().targets.popup_bake = ClickRect{ImGui::GetItemRectMin(), ImGui::GetItemRectMax()};
        if (!waits) item_tooltip("menu.file.bake");
        if (kit::MenuItem(kit::label("Quick look at the lighting"), nullptr, false, kit::EnabledIf{enabled, nullptr, ui::shown_text(why_not)})) request_bake(s, bakes::BakeQuality::Preview);
        if (!waits) item_tooltip("menu.file.bake_preview");
        ImGui::Separator();
        const bool over_original = s.bake->bound().lighting == nullptr;
        const bool merge = !over_original || !codecs::stock_world_removed(s.session().document());
        const char* merge_off = "This map has no original lighting to keep: finish the lighting of the whole map once first.";
        const char* kept = over_original ? "the game's original lighting" : "the last finished lighting";
        if (kit::MenuItem(kit::label("Only objects that changed"), nullptr, false, kit::EnabledIf{enabled && merge, nullptr, ui::shown_text(!enabled ? why_not : merge_off)})) run_bake_scope(s, BakeScope::OutOfDate);
        state().targets.popup_out_of_date = ClickRect{ImGui::GetItemRectMin(), ImGui::GetItemRectMax()};
        if (!waits && ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
            kit::SetTooltip(kit::format(merge ? "Re-lights only the objects hatched yellow (lighting not finished), and keeps %s for the rest." : "%s", merge ? kept : merge_off));
        const bool any_selected = !s.controller.selection().empty() || !s.controller.selection().backdrop().empty();
        if (kit::MenuItem(kit::label("Only the selected objects"), nullptr, false, kit::EnabledIf{enabled && merge && any_selected, nullptr,
                                        ui::shown_text(!enabled ? why_not : !merge ? merge_off : "Select the objects to re-light first.")})) run_bake_scope(s, BakeScope::Selected);
        state().targets.popup_selected = ClickRect{ImGui::GetItemRectMin(), ImGui::GetItemRectMax()};
        if (!waits && ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
            kit::SetTooltip(kit::format(!merge || !any_selected ? "%s" : "Re-lights only the selected objects, and keeps %s for the rest.",
                              !merge ? merge_off : any_selected ? kept : "Select the objects to re-light first."));
        const char* new_blocked = bake_scope_blocked(s, BakeScope::New);
        if (kit::MenuItem(kit::label("Only new objects"), nullptr, false, kit::EnabledIf{enabled && new_blocked == nullptr, nullptr, ui::shown_text(!enabled ? why_not : new_blocked)})) run_bake_scope(s, BakeScope::New);
        state().targets.popup_new = ClickRect{ImGui::GetItemRectMin(), ImGui::GetItemRectMax()};
        if (!waits && ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled)) {
            if (new_blocked != nullptr) kit::SetTooltip(kit::format("%s", new_blocked));
            else kit::SetTooltip(kit::format("Lights only the objects that have no lighting yet (added since the last finished lighting); a moved "
                                   "object is out of date, not new. Everything else keeps %s.", kept));
        }
        ImGui::Separator();
        draw_bake_quality(s);
        ImGui::Separator();
        if (kit::MenuItem(kit::label("Fit reflection points to layout"), nullptr, false, kit::EnabledIf{!probe_fit_running(), "why.menu.probe_fit_running"})) fit_reflection_probes(s);
        state().targets.popup_fit = ClickRect{ImGui::GetItemRectMin(), ImGui::GetItemRectMax()};
        item_tooltip("menu.file.fit_probes");
        const bool own_reflections = s.session().is_open() && ui::bakes_own_reflections(s.session().document());
        if (kit::MenuItem(kit::label("Reflections for my layout"), nullptr, own_reflections,
                            kit::EnabledIf{s.session().is_open() && !probe_fit_running(), "why.menu.probe_fit_or_map"})) {
            if (own_reflections) {
                const Status removed = s.controller.remove_reflection_probes();
                for (const Diagnostic& d : removed.diagnostics()) log(s, LogLevel::Error, d.message);
                if (removed.ok()) log(s, LogLevel::Info, "Reflections use the original level's again.");
            } else {
                fit_reflection_probes(s);
            }
        }
        item_tooltip("lighting.bake_reflections");
        if (kit::MenuItem(kit::label(ICON_LC_TRIANGLE_ALERT "  Show out-of-date lighting"), nullptr, stale_hatch_shown())) toggle_stale_hatch();
        item_tooltip("menu.view.stale_lighting");
        ImGui::Separator();
        draw_bake_before_play();
        draw_full_rebake_on_export();
        ImGui::EndPopup();
    }
}

void draw_bake_badges(Shell& s, ImVec2 at, float max_width) {
    if (!s.bake) return;
    const std::vector<BadgeRow> rows = badge_rows(s.bake->status(), s.bake->parts(), s.bake->bound(), lighting_notice(s.session()));
    ImFont*      font = fonts().status;
    const float  font_size = font->FontSize;
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    const ImVec2 pad(px(8), px(4));
    const float  bar = px(3);
    const float  wrap = std::max(max_width - bar - pad.x * 2.f, px(160));
    if (rows.empty()) {
        ImGui::SetCursorScreenPos(at);
        ImGui::BeginChild("##bake_badges_current", ImVec2(max_width, ImGui::GetTextLineHeightWithSpacing() + pad.y * 2.f), ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
        kit::EmptyState(nullptr, nullptr, "Lighting is up to date.");
        ImGui::EndChild();
        return;
    }
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const BadgeRow& row = rows[i];
        const ImVec2    text = font->CalcTextSizeA(font_size, FLT_MAX, wrap, row.text.c_str());
        const ImVec2    hi(at.x + bar + text.x + pad.x * 2.f, at.y + text.y + pad.y * 2.f);
        bool            hovered = false;
        if (row.bake_click) {
            ImGui::SetCursorScreenPos(at);
            ImGui::PushID(static_cast<int>(i));
            if (ImGui::InvisibleButton("##bake_row", ImVec2(hi.x - at.x, hi.y - at.y))) {
                request_bake(s, bakes::BakeQuality::Final);
            }
            hovered = ImGui::IsItemHovered();
            ImGui::PopID();
            item_tooltip("viewport.bake_row");
        } else if (!row.tooltip.empty()) {
            ImGui::SetCursorScreenPos(at);
            ImGui::Dummy(ImVec2(hi.x - at.x, hi.y - at.y));
            item_tooltip(row.tooltip);
        }
        const ImU32 fill = ((hovered ? tok::bg_hover : tok::bg_base) & 0x00FFFFFF) | (hovered ? 0xE8000000 : 0xC8000000);
        draw->AddRectFilled(at, hi, fill, px(4));
        draw->AddRectFilled(at, ImVec2(at.x + bar, hi.y), tone_colour(row.tone), px(4), ImDrawFlags_RoundCornersLeft);
        kit::AddText(draw, font, font_size, ImVec2(at.x + bar + pad.x, at.y + pad.y), tok::text, kit::text(row.text.c_str(), nullptr), wrap);
        at.y = hi.y + px(4);
    }
}

bool stale_hatch_shown() { return ui::stale_lighting_shown(); }

void toggle_stale_hatch() { ui::set_stale_lighting_shown(!ui::stale_lighting_shown()); }

void set_stale_hatch_shown(bool shown) { ui::set_stale_lighting_shown(shown); }

void draw_bake_needed_status_item(Shell& s) {
    if (!s.bake) return;
    const std::vector<ActorId>& stale = s.bake->status().stale.hatch;
    if (stale.empty()) return;
    ImGui::SameLine();
    kit::TextColored(to_vec4(tok::warn), kit::format("%s %zu %s need their lighting finished", ICON_LC_TRIANGLE_ALERT, stale.size(), stale.size() == 1 ? "object" : "objects"));
    state().targets.status_bake_needed = ClickRect{ImGui::GetItemRectMin(), ImGui::GetItemRectMax()};
    if (ImGui::IsItemHovered()) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        kit::SetTooltip(kit::format("%s", ui_text("status.bake_needed")));
    }
    if (ImGui::IsItemClicked()) select_bake_needed(s);
}

void select_bake_needed(Shell& s) {
    if (!s.bake) return;
    const std::vector<ActorId>& stale = s.bake->status().stale.hatch;
    if (stale.empty()) return;
    s.controller.select(stale, ui::SelectMode::Replace);
    if (light_mutant() != LightMutant::ChipNoFrame) frame_selection(s);
}

void use_bake_controller(Shell& s, std::unique_ptr<ui::BakeController> controller) {
    BakeUi& ui = state();
    ui.pinned = controller != nullptr;
    s.bake = std::move(controller);
    ui.cache_project.reset();
    ui.was_baking = false;
    ui.pushed_revision = ~0ull;
}

}  // namespace echo::shell

namespace echo::ui {

// The one enablement rule of Solve lighting (slow): the menu, the Lighting panel, the palette and the agent all ask
// it. Nothing a Stop does makes it non-empty once the job has settled.
std::string solve_lighting_blocked(const EditorSession& session, bool job_running, bool bake_running) {
    if (!session.is_open()) return "Open a level first";
    if (job_running) return "A lighting solve is already running - Stop solving lighting stops it";
    if (bake_running) return "Wait until the lighting is finished";
    const std::optional<LightingRequest>& request = session.lighting_request();
    const std::string level = shell::level_display_name(request ? request->level : session.lighting_source());
    if (!request) {
        if (session.derived_lighting()) return level + "'s lighting is already solved";
        return level + " has no original lighting on this PC to work from";
    }
    if (request->miss == LightingMiss::CannotCalibrate) return level + "'s original lighting can't be used for this (" + request->refusal + ")";
    if (request->miss == LightingMiss::LawMissing)
        return "The lighting law table data\\bake_calibration.tsv is missing or does not read (" + request->refusal + "); reinstall EchoConstruct";
    return {};
}

}  // namespace echo::ui
