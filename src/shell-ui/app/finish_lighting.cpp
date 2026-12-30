// The Finish lighting button, the state it shows, and its part of the Lighting window. The work itself is bake_ui.cpp's.
#include <algorithm>
#include <cmath>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <imgui.h>
#include <imgui_internal.h>

#include "bake_ui.hpp"
#include "commands.hpp"
#include "kit_imgui.hpp"
#include "light_sections.hpp"
#include "lighting_hooks.hpp"
#include "lucide_icons.h"
#include "panels.hpp"
#include "play_panel.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "user_intent.hpp"
#include <ui/bake_eta.hpp>
#include <ui/ready_rules.hpp>
#include <ui/bake_job.hpp>
#include <ui/light_defaults.hpp>
#include <ui/probe_fit.hpp>
#include <ui/shell_layout.hpp>
#include <ui/ux6_parts.hpp>

namespace echo::shell {
namespace {

constexpr const char* kTitle = "Finish lighting";

enum class WhatToDo : int { Changed, Whole, Selected, New };
WhatToDo g_what = WhatToDo::Changed;
bool     g_rough = false;   // the next run only

// A press that came before the lighting could start; it starts by itself. Holds the open map's session().generation().
std::optional<u64> g_waiting;

// The lighting code still says "bake" in its reasons, which the user never sees elsewhere.
std::string in_user_words(std::string text) {
    static constexpr std::pair<std::string_view, std::string_view> kWords[] = {
        {"Bake Lighting", "Finish lighting"},   {"The bake", "The lighting work"}, {"the bake", "the lighting work"},
        {"A bake", "The lighting work"},        {"a bake", "the lighting work"},   {"bake the whole level", "finish the whole map"},
        {"re-baked", "redone"},                 {"baking", "lighting"},            {"Baking", "Lighting"},
        {"baked", "finished"},                  {"bakes", "works out"},            {"Bake", "Finish lighting"},
        {"bake", "finish the lighting"},
    };
    for (const auto& [from, to] : kWords) {
        for (std::size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) text.replace(at, from.size(), to);
    }
    return text;
}

std::string about(double seconds) {
    if (seconds < 55) return "about " + std::to_string(std::max(5L, std::lround(seconds / 5) * 5)) + " seconds";
    const long minutes = std::max(1L, std::lround(seconds / 60));
    return "about " + std::to_string(minutes) + (minutes == 1 ? " minute" : " minutes");
}

std::string time_left(long long seconds) {
    if (seconds < 0) return "The first time takes a while";
    if (seconds == 0) return "Almost done";
    std::string text = about(static_cast<double>(seconds)) + " left";
    text.front() = 'A';
    return text;
}

ui::LightingChanges changes_of(const bakes::StaleSummary& stale) {
    return {stale.changed_instances, stale.lights_changed, stale.materials_changed, stale.layers_changed};
}

enum class Job : u8 { None, Lighting, Solve, ReflectionPoints, Waiting };

Job running_job(Shell& s) {
    if (s.bake && s.bake->status().badge == ui::LightingBadge::Baking && !showing_found_lighting(s)) return Job::Lighting;
    if (lighting_solve_running()) return Job::Solve;
    if (probe_fit_running()) return Job::ReflectionPoints;
    return g_waiting ? Job::Waiting : Job::None;
}

bool stopping(Shell& s) { return running_job(s) == Job::Lighting && s.bake->status().stopping; }

constexpr std::string_view kWaitsForCard = "Waiting for the GPU";

bool waits_for_card(Shell& s) { return running_job(s) == Job::Lighting && s.bake->status().text.starts_with(kWaitsForCard); }

// The job's "Waiting for the GPU: your other editor window is using it..." in the words of this window.
std::string card_wait_text(std::string_view status) {
    status.remove_prefix(kWaitsForCard.size());
    while (status.ends_with('.')) status.remove_suffix(1);
    return "Waiting for the graphics card" + std::string(status);
}

LightingState running_state(Shell& s, Job job, long long left) {
    LightingState state{.step = LightingStep::Running, .title = "Finishing the lighting"};
    if (stopping(s)) {
        state.title = "Stopping";
        state.detail = g_waiting ? "Then it starts again" : "The map keeps the lighting it had";
    } else if (job == Job::Waiting) {
        state.detail = bake_prewarm_pending(s) ? "Checking what changed first" : "Waiting for the stopped run to end";
    } else if (job == Job::Lighting) {
        state.detail = waits_for_card(s) ? card_wait_text(s.bake->status().text) : time_left(left);
        state.progress = bake_done_so_far();
    } else if (job == Job::Solve) {
        state.title = "Working out the light";
        state.detail = "From the original level. This is slow";
        state.progress = lighting_fit_fraction().value_or(0.f);
    } else {
        state.title = "Placing reflection points";
        state.detail = g_waiting ? "Then the lighting starts" : "You can keep building";
    }
    return state;
}

// The map has the lighting of a quick look. Not when that look found nothing to light: then there is nothing to finish.
bool only_quick_look(Shell& s) {
    return bakes::effective_quality(s.bake->bound()) < bakes::BakeQuality::Final && s.bake->status().text != ui::kNothingToBakeText;
}

LightingState resting_state(Shell& s) {
    using Badge = ui::LightingBadge;
    if (!s.session().is_open()) return {LightingStep::NotDone, kTitle, "Open a map first"};
    if (!bake_offered(s)) return {LightingStep::Failed, kTitle, "This editor can't work out lighting"};
    const ui::BakeStatus& status = s.bake->status();
    if (status.badge == Badge::Failed || status.badge == Badge::NoDxr) return {LightingStep::Failed, kTitle, "Stopped: " + in_user_words(status.text)};
    if (bake_prewarm_pending(s)) return {LightingStep::Checking, kTitle, "Checking what changed..."};

    const bool nothing_yet = (status.custom_map || status.blank_map || status.stale.never_baked) && s.bake->bound().lighting == nullptr;
    if (nothing_yet && (status.badge == Badge::Stale || status.badge == Badge::Stock)) return {LightingStep::NotDone, kTitle, play_settings().bake_before_play ? "Not done yet. Play does it too" : "Not done yet"};
    const bool finished = status.badge != Badge::Stale && status.badge != Badge::ReflectionsStale;
    if (finished && only_quick_look(s))
        return {LightingStep::Changed, kTitle, play_settings().bake_before_play ? "This was the quick look. Play and Export finish it in full quality."
                                                                                : "This was the quick look. Click to finish it in full quality."};
    if (finished && ui::overbright_blank_sun(s.controller.document())) return {LightingStep::Done, "Lighting is too bright", "It came out white. Click to fix", 0.f, true};
    if (finished && status.keeps_game_light) return {LightingStep::Done, "Lighting finished", ui::kKeepsGameLightText};
    if (finished) return {LightingStep::Done, "Lighting finished", "You don't have to do anything here now."};
    if (!status.can_bake) return {LightingStep::Failed, kTitle, "This map keeps the original level's lighting"};
    if (status.badge == Badge::ReflectionsStale) return {LightingStep::Changed, kTitle, "The reflections changed since last time"};
    return {LightingStep::Changed, kTitle, ui::lighting_changes_text(changes_of(status.stale))};
}

// Everything lighting_state is made from: its words are rebuilt only when one of these moves.
struct Inputs {
    Job               job{};
    ui::LightingBadge badge{};
    bool              open{}, offered{}, pending{}, can_bake{}, nothing_bound{}, never{}, too_bright{}, quick_look{}, keeps_game_light{}, by_itself{}, stopping{}, waits_for_card{}, waiting{};
    ui::LightingChanges changes{};
    long long         left{};
    std::string       text;   // of a failure, or who has the graphics card
    bool              operator==(const Inputs&) const = default;
};

Inputs inputs_of(Shell& s, Job job) {
    Inputs now{.job = job, .open = s.session().is_open(), .offered = bake_offered(s), .by_itself = play_settings().bake_before_play,
               .stopping = stopping(s), .waits_for_card = waits_for_card(s), .waiting = g_waiting.has_value()};
    if (!s.bake) return now;
    const ui::BakeStatus& status = s.bake->status();
    now.badge = status.badge;
    now.pending = bake_prewarm_pending(s);
    now.can_bake = status.can_bake;
    now.nothing_bound = s.bake->bound().lighting == nullptr;
    now.never = status.custom_map || status.blank_map || status.stale.never_baked;
    now.changes = changes_of(status.stale);
    now.quick_look = only_quick_look(s);
    now.keeps_game_light = status.keeps_game_light;
    now.too_bright = !now.nothing_bound && ui::overbright_blank_sun(s.controller.document()) != nullptr;
    if (job == Job::Lighting) now.left = ui::time_left_shown(bake_seconds_left());
    if (now.waits_for_card || status.badge == ui::LightingBadge::Failed || status.badge == ui::LightingBadge::NoDxr) now.text = status.text;
    return now;
}

void open_options(Shell& s) { open_tool(s, "lighting"); }

void use_new_brightness(Shell& s) {
    const model::SceneLight*                sun = ui::overbright_blank_sun(s.controller.document());
    const std::optional<ui::OpenAirLight> light = ui::open_air_light(s.controller.document());
    if (sun == nullptr || !light) return;
    model::LightFields fields = model::read_fields(*sun);
    fields.colour_linear = light->sun_colour_linear;
    fields.intensity = light->sun_intensity;
    s.controller.end_light_edit();
    if (const Status set = s.controller.set_light_fields(sun->id, fields); !set.ok()) return message(s, set.diagnostics().front().message);
    if (const Status started = run_bake_scope(s, BakeScope::Whole); !started.ok()) message(s, in_user_words(started.diagnostics().front().message));
}

void stop(Shell& s) {
    g_waiting.reset();
    switch (running_job(s)) {
        case Job::Lighting: cancel_bake(s); break;
        case Job::Solve: cancel_lighting_fit(); break;
        case Job::ReflectionPoints: cancel_probe_fit(); break;
        case Job::Waiting:
        case Job::None: break;
    }
}

// The original lighting could not be read, so the map was never compared with it.
bool check_failed(Shell& s) { return s.bake && !s.bake->status().checked && s.bake->status().badge == ui::LightingBadge::Failed; }

// The lighting can't start this moment, but it can as soon as something that ends by itself is over.
bool can_start_soon(Shell& s) {
    return stopping(s) || (s.bake && s.bake->still_ending()) || probe_fit_running() || (bake_prewarm_pending(s) && !check_failed(s));
}

// What "Only what changed" really has to run: a rough version or changed reflections leave no single object out of date,
// a changed light or material reaches every object, and on a blank map a changed object shades its neighbours (ship_scope).
BakeScope scope_for(Shell& s, WhatToDo what) {
    if (what == WhatToDo::Selected) return BakeScope::Selected;
    if (what == WhatToDo::New) return BakeScope::New;
    if (what == WhatToDo::Whole) return BakeScope::Whole;
    const ui::BakeStatus& status = s.bake->status();
    const bool            some_objects = !status.blank_map && status.badge == ui::LightingBadge::Stale && !status.stale.hatch.empty() && !status.stale.settings_changed;
    return some_objects && bake_scope_blocked(s, BakeScope::OutOfDate) == nullptr ? BakeScope::OutOfDate : BakeScope::Whole;
}

// ---- The button

void draw_line(ImFont* font, ImVec2 at, float right, ImU32 colour, const std::string& text) {
    const ui::UserText shown = ui::shown_text(text);
    ImGui::PushFont(font);
    ImGui::PushStyleColor(ImGuiCol_Text, colour);
    ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(), at, ImVec2(right, at.y + font->FontSize), right, right, shown.c_str(), nullptr, nullptr);
    ImGui::PopStyleColor();
    ImGui::PopFont();
}

void draw_icon(ImVec2 centre, float size, ImU32 colour, const char* icon) {
    ImFont*      font = ImGui::GetFont();
    const ImVec2 room = font->CalcTextSizeA(size, FLT_MAX, 0.f, icon);
    ImGui::GetWindowDrawList()->AddText(font, size, ImVec2(centre.x - room.x * 0.5f, centre.y - room.y * 0.5f), colour, icon);
}

void draw_finish_lighting(Shell& s) {
    const LightingState& state = lighting_state(s);
    const bool           running = state.step == LightingStep::Running;
    const bool           wanted = state.needs_user;
    const bool           quiet = state.step == LightingStep::Done && !wanted;
    const ImVec2         at = ImGui::GetCursorScreenPos();
    const ImVec2         size(ImGui::GetContentRegionAvail().x, std::min(ImGui::GetContentRegionAvail().y, px(48)));
    const float          side_w = px(running ? 55.f : 44.f);
    const float          main_w = std::max(size.x - side_w, px(40));
    const ImVec2         end(at.x + main_w + side_w, at.y + size.y);
    ImDrawList*          draw = ImGui::GetWindowDrawList();
    if (!quiet) draw->AddRectFilled(at, end, wanted ? tok::bg_selected : tok::bg_raised, px(6));

    ImGui::PushID("finish_lighting");
    const bool pressed = ImGui::InvisibleButton("##main", ImVec2(main_w, size.y));
    const bool hovered = ImGui::IsItemHovered();
    if (hovered) draw->AddRectFilled(at, ImVec2(at.x + main_w, end.y), tok::bg_active, px(6), ImDrawFlags_RoundCornersLeft);
    ImGui::RenderNavCursor(ImGui::GetCurrentContext()->LastItemData.Rect, ImGui::GetItemID());
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) kit::SetTooltip(kit::format("%s\n\n%s", state.detail.c_str(), ui_text("ux3.finish_lighting")));

    const ImU32 icon = quiet ? tok::text_dim : state.step == LightingStep::Failed || state.step == LightingStep::Done ? tok::warn : tok::text;
    draw_icon(ImVec2(at.x + px(20), at.y + size.y * 0.5f), px(quiet ? 14.f : 18.f), icon, quiet ? ICON_LC_CHECK : ICON_LC_LIGHTBULB);
    const float text_x = at.x + px(43);
    const float text_end = at.x + main_w - px(10);
    if (quiet) {
        draw_line(fonts().status, ImVec2(text_x, at.y + (size.y - fonts().status->FontSize) * 0.5f), text_end, tok::text_dim, state.title);
    } else {
        draw_line(fonts().title, ImVec2(text_x, at.y + px(running ? 5.f : 7.f)), text_end, tok::text, state.title);
        draw_line(fonts().status, ImVec2(text_x, at.y + px(running ? 23.f : 26.f)), text_end, state.step == LightingStep::Failed ? tok::warn : tok::text_2,
                  state.detail);
    }
    if (running) {
        const float y = end.y - px(6);
        draw->AddRectFilled(ImVec2(text_x, y), ImVec2(text_end, y + px(3)), tok::bg_active, px(2));
        draw->AddRectFilled(ImVec2(text_x, y), ImVec2(text_x + (text_end - text_x) * std::clamp(state.progress, 0.f, 1.f), y + px(3)), tok::accent, px(2));
    }

    ImGui::SetCursorScreenPos(ImVec2(at.x + main_w, at.y));
    const bool side_pressed = ImGui::InvisibleButton("##side", ImVec2(side_w, size.y));
    const bool side_hovered = ImGui::IsItemHovered();
    if (side_hovered) draw->AddRectFilled(ImVec2(at.x + main_w, at.y), end, tok::bg_active, px(6), ImDrawFlags_RoundCornersRight);
    ImGui::RenderNavCursor(ImGui::GetCurrentContext()->LastItemData.Rect, ImGui::GetItemID());
    item_tooltip(running ? "ux3.stop_lighting" : "ux3.lighting_options");
    const ImVec2 side_centre(at.x + main_w + side_w * 0.5f, at.y + size.y * 0.5f);
    if (running) {
        const ImVec2 room = ImGui::CalcTextSize("Stop");
        kit::AddText(draw, ImVec2(side_centre.x - room.x * 0.5f, side_centre.y - room.y * 0.5f), stopping(s) ? tok::text_dim : tok::text, "Stop");
    } else {
        draw_icon(side_centre, px(15), side_hovered ? tok::text : tok::text_2, ICON_LC_SETTINGS);
    }
    draw->AddLine(ImVec2(at.x + main_w, at.y), ImVec2(at.x + main_w, end.y), tok::border_open);
    draw->AddRect(at, end, wanted ? tok::selected_ring : tok::border_open, px(6));
    ImGui::PopID();

    // Last: either may change the state that was just drawn.
    if (pressed) running ? open_options(s) : finish_lighting(s);
    if (side_pressed) running ? stop(s) : open_options(s);
}

// ---- The Lighting window

constexpr bakes::FinalLevel kLevels[] = {bakes::FinalLevel::Draft, bakes::FinalLevel::Normal, bakes::FinalLevel::High, bakes::FinalLevel::Ultra};
constexpr const char*       kQualities[] = {"Rough", "Quick", "Normal", "High", "Best"};

std::optional<int> shown_quality(const bakes::FinalQualitySetting& q) {
    if (g_rough) return 0;
    const auto at = std::ranges::find(kLevels, q.level);
    if (at == std::end(kLevels)) return std::nullopt;
    return static_cast<int>(at - std::begin(kLevels)) + 1;
}

void draw_note(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, tok::text_2);
    kit::TextWrapped(kit::format("%s", text));
    ImGui::PopStyleColor();
}

// One row of choices that are all in view, or a dropdown where the window is too narrow. `shown` empty marks none.
bool segments(const char* label, std::span<const ui::UserText> choices, std::optional<int> shown, int& now) {
    constexpr float kLabel = 126;
    float           wide = px(kLabel) + px(4);
    for (const ui::UserText& choice : choices) wide += kit::SegmentWidth(choice);
    if (wide > ImGui::GetContentRegionAvail().x) return choice_field(kit::label(label), choices, shown, now) && shown != now;

    bool changed = false;
    ImGui::PushID(label);
    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted(kit::text(label));
    ImGui::SameLine(px(kLabel));
    if (kit::BeginSegmented("##choices", kit::Size::Md)) {
        for (int i = 0; i < static_cast<int>(choices.size()); ++i) {
            if (kit::SegmentButton(choices[static_cast<std::size_t>(i)], shown == i) && shown != i) now = i, changed = true;
        }
        kit::EndSegmented();
    }
    ImGui::PopID();
    return changed;
}

void draw_what_and_quality(Shell& s) {
    static const ui::UserText kWhat[] = {"Only what changed", "Whole map", "Only what I selected", "Only new objects"};
    static const ui::UserText kQuality[] = {"Rough", "Quick", "Normal", "High", "Best"};

    // A rough run lights the whole map, whatever is chosen above it.
    int now = 0;
    kit::BeginDisabled(g_rough, "ux3.rough_is_whole");
    if (segments("What to do", kWhat, g_rough ? static_cast<int>(WhatToDo::Whole) : static_cast<int>(g_what), now)) g_what = static_cast<WhatToDo>(now);
    kit::EndDisabled();
    if (!g_rough && (g_what == WhatToDo::Selected || g_what == WhatToDo::New)) {
        const char* why_not = bake_scope_blocked(s, scope_for(s, g_what));
        draw_note(why_not != nullptr ? in_user_words(why_not).c_str() : "Everything else keeps the light it has.");
    }

    bakes::FinalQualitySetting q = s.session().bake_quality();
    const std::optional<int>   quality = shown_quality(q);
    if (segments("Quality", kQuality, quality, now)) {
        g_rough = now == 0;
        if (now > 0) {
            q.level = kLevels[now - 1];
            s.session().set_bake_quality(q);
        }
    }
    if (!quality) return draw_note("This map uses its own quality settings, further down.");
    const std::optional<bakes::FinalLevel> level = g_rough ? std::nullopt : std::optional(q.level);
    const BakeScope                        scope = g_rough || !s.bake ? BakeScope::Whole : scope_for(s, g_what);
    const std::optional<double>            takes = bake_seconds_expected(s, scope, level);
    const std::string                      name = kQualities[*quality];
    if (takes) draw_note((name + " takes " + about(*takes) + " on this PC.").c_str());
    else if (g_rough) draw_note("A quick look in the editor, for this one time. Finish the lighting again before you share the map.");
    else if (q.level == bakes::FinalLevel::Draft) draw_note("The fastest and grainiest. Good for checking a layout.");
    else draw_note("How long it takes on this PC shows here after the first time.");
}

void keep_original_reflections(Shell& s) {
    const Status removed = s.controller.remove_reflection_probes();
    for (const Diagnostic& d : removed.diagnostics()) log(s, LogLevel::Error, d.message);
    if (!removed.ok()) message(s, "The reflections could not be changed.", "Show the log", [](Shell& sh) { open_tool(sh, "log"); });
}

void draw_own_quality(Shell& s) {
    bakes::FinalQualitySetting q = s.session().bake_quality();
    bool                       changed = false;
    bool                       own = q.level == bakes::FinalLevel::Custom;
    if (switch_field(kit::label("Use my own quality settings"), own, own)) {
        q.level = own ? bakes::FinalLevel::Custom : bakes::FinalLevel::Normal;
        if (own) g_rough = false;
        changed = true;
    }
    if (q.level == bakes::FinalLevel::Custom) {
        NumberEdit edit;
        const auto samples = static_cast<double>(q.texel_samples);
        if (number_field(kit::label("Light samples"), samples, {.min = bakes::kCustomSamplesMin, .max = bakes::kCustomSamplesMax, .decimals = 0}, edit)) {
            q.texel_samples = static_cast<u32>(std::lround(edit.on(samples)));
            changed = true;
        }
        item_tooltip("ux3.samples");
        static const ui::UserText kBounces[] = {"Level's own", "1", "2", "3", "4"};
        int                       bounces = 0;
        if (choice_field(kit::label("Light bounces"), kBounces, static_cast<int>(q.bounces), bounces)) {
            q.bounces = static_cast<u32>(bounces);
            changed = true;
        }
        item_tooltip("ux3.bounces");
        if (slider_field(kit::label("Smoothing"), q.filter_strength, {.min = 0, .max = bakes::kFilterStrengthMax}, edit)) {
            q.filter_strength = static_cast<f32>(edit.on(q.filter_strength));
            changed = true;
        }
        item_tooltip("ux3.smoothing");
        if (slider_field(kit::label("Shadow detail"), q.new_chart_scale, {.min = bakes::kNewChartScaleMin, .max = bakes::kNewChartScaleMax, .unit = "x"}, edit)) {
            q.new_chart_scale = static_cast<f32>(edit.on(q.new_chart_scale));
            changed = true;
        }
        item_tooltip("ux3.new_mesh_detail");
        if (q.bounces != 0) draw_note("Another number of bounces changes how bright the map is.");
    }
    if (switch_field(kit::label("Light beams light up walls"), q.volume_lights, q.volume_lights)) changed = true;
    item_tooltip("ux3.volume_lights");
    if (changed) s.session().set_bake_quality(q);
}

// Slow, and only some original levels need it: the reason stands on the grey button elsewhere.
void draw_solve(Shell& s) {
    const std::string blocked = in_user_words(solve_lighting_blocked_reason(s));
    if (UserIntent intent = kit::ActionButton("Work out the original lighting (hours)", ui::shown_text(blocked.empty() ? nullptr : blocked.c_str()))) {
        if (const std::string why = run_solve_lighting_command(s, intent); !why.empty()) message(s, in_user_words(why));
    }
    if (blocked.empty()) item_tooltip("ux3.solve");
}

// What the lighting does now, with the one button that fits it.
void draw_progress(Shell& s) {
    const LightingState state = lighting_state(s);
    if (state.title != "Finish lighting") {   // that is what the button below says
        kit::PushFont(kit::Font::Title);
        kit::TextWrapped(kit::format("%s", state.title.c_str()));
        kit::PopFont();
    }
    ImGui::PushStyleColor(ImGuiCol_Text, state.step == LightingStep::Failed ? tok::warn : tok::text_2);
    kit::TextWrapped(kit::format("%s", state.detail.c_str()));
    ImGui::PopStyleColor();
    if (state.step != LightingStep::Running) {
        if (kit::Button("Finish lighting", kit::Kind::Primary)) finish_lighting(s);
        return;
    }
    if (waits_for_card(s)) draw_note("It starts by itself as soon as the card is free. You can keep building.");
    kit::ProgressBar(std::clamp(state.progress, 0.f, 1.f), ImVec2(-FLT_MIN, px(6)), "");
    if (kit::Button("Cancel", kit::Kind::Secondary, kit::Size::Md, "ux3.stop_lighting", ui::shown_text(stopping(s) ? "It is stopping already." : nullptr))) stop(s);
}

void run_finish(Shell& s, u64) { finish_lighting(s); }
void run_options(Shell& s, u64) { open_options(s); }

void search_rows(Shell&, std::vector<SearchRow>& rows) {
    rows.push_back({ICON_LC_LIGHTBULB, "Finish lighting", "Button bar", run_finish});
    rows.push_back({ICON_LC_SETTINGS, "Lighting options", "Window > Lighting", run_options});
}

const PartRegistration   kPart(Part::FinishLighting, draw_finish_lighting);
const SearchSource       kSearch(search_rows);

}  // namespace

void draw_lighting_work(Shell& s) {
    if (!s.session().is_open()) return draw_note("Open a map first.");
    draw_progress(s);
    ImGui::Spacing();
    draw_what_and_quality(s);
    bool by_itself = play_settings().bake_before_play;
    if (switch_field(kit::label("Finish the lighting by itself before Play and Export"), by_itself, by_itself)) {
        play_settings().bake_before_play = by_itself;
        save_play_settings();
    }
    bool everything = play_settings().full_rebake_on_export;
    if (switch_field(kit::label("Redo all the lighting on every Export"), everything, everything)) {
        play_settings().full_rebake_on_export = everything;
        save_play_settings();
    }
    draw_own_quality(s);
    draw_solve(s);

    kit::SubHeading("Show on the map");
    bool unfinished = stale_hatch_shown();
    if (switch_field(kit::label("Where lighting is unfinished"), unfinished, unfinished)) set_stale_hatch_shown(unfinished);
    item_tooltip("view.options.unfinished");
    bool finished_only = !baked_only_preview_shown();
    if (switch_field(kit::label("Finished lights only"), finished_only, finished_only)) set_baked_only_preview_shown(s, !finished_only);
    item_tooltip("view.options.finished_only");
    if (s.bake && !s.bake->status().stale.hatch.empty() && kit::Button("Select what changed", kit::Kind::Secondary, kit::Size::Sm, "ux3.select_changed")) select_bake_needed(s);
}

void draw_lighting_reflections(Shell& s) {
    if (!s.session().is_open()) return;
    static const ui::UserText kChoices[] = {"Match my layout", "Keep the original level's"};
    const bool                own = ui::bakes_own_reflections(s.session().document());
    kit::BeginDisabled(probe_fit_running(), "ux3.points_running");
    int now = 0;
    if (segments("Reflections", kChoices, own ? 0 : 1, now)) {
        if (now == 0) fit_reflection_probes(s);
        else keep_original_reflections(s);
    }
    if (kit::Button("Place reflection points for me", kit::Kind::Secondary, kit::Size::Md, "ux3.place_points")) fit_reflection_probes(s);
    kit::EndDisabled();
}

const LightingState& lighting_state(Shell& s) {
    static std::optional<Inputs> made_from;
    static LightingState         state;
    const Job                    job = running_job(s);
    if (Inputs now = inputs_of(s, job); made_from != now) {
        state = job == Job::None ? resting_state(s) : running_state(s, job, now.left);
        if (now.open && (state.step == LightingStep::NotDone || state.step == LightingStep::Changed)) state.needs_user = true;
        made_from = std::move(now);
    }
    if (job == Job::Lighting) state.progress = bake_done_so_far();
    if (job == Job::Solve) state.progress = lighting_fit_fraction().value_or(0.f);
    return state;
}

bool offer_new_brightness(Shell& s) {
    if (ui::overbright_blank_sun(s.controller.document()) == nullptr) return false;
    message(s, "This map comes out white: its sun is from an older version.", "Use the new brightness", use_new_brightness);
    return true;
}

void finish_lighting(Shell& s) {
    if (can_start_soon(s)) {
        g_waiting = s.session().generation();
        return;
    }
    const LightingState& state = lighting_state(s);
    if (state.step == LightingStep::Running) {
        return message(s, running_job(s) == Job::Solve ? "The original level's light is still being worked out. Finish the lighting after that."
                                                       : "The lighting is already being finished.");
    }
    if (check_failed(s)) return message(s, in_user_words(s.bake->status().text));
    if (const char* why = bake_unavailable_text(s)) return message(s, in_user_words(why));
    if (g_rough) {
        if (const Status started = request_bake(s, bakes::BakeQuality::Preview); !started.ok()) return message(s, in_user_words(started.diagnostics().front().message));
        g_rough = false;
        return;
    }
    if (state.step == LightingStep::Done && g_what == WhatToDo::Changed && offer_new_brightness(s)) return;
    if (state.step == LightingStep::Done && g_what == WhatToDo::Changed)
        return message(s, "The lighting is finished: nothing changed since last time.", "Lighting options", open_options);
    const BakeScope scope = scope_for(s, g_what);
    if (const char* why = bake_scope_blocked(s, scope)) {
        const bool nothing_selected = s.controller.selection().empty() && s.controller.selection().backdrop().empty();
        return message(s, scope == BakeScope::Selected && nothing_selected ? "Select the objects to light first, or choose another What to do." : in_user_words(why),
                       "Lighting options", open_options);
    }
    if (const Status started = run_bake_scope(s, scope); !started.ok()) return message(s, in_user_words(started.diagnostics().front().message));
    if (g_what != WhatToDo::Whole) g_what = WhatToDo::Changed;   // kept, a later press would light only that part
}

void quick_look_at_lighting(Shell& s) {
    open_options(s);
    if (running_job(s) != Job::None) return message(s, "The lighting is already being worked on. Wait until that has ended.");
    if (const Status started = request_bake(s, bakes::BakeQuality::Preview); !started.ok()) message(s, in_user_words(started.diagnostics().front().message));
}

void start_waiting_lighting(Shell& s) {
    if (!g_waiting) return;
    if (g_waiting != s.session().generation()) return g_waiting.reset();   // another map is open now
    if (can_start_soon(s)) return;
    g_waiting.reset();
    finish_lighting(s);
}

bool forget_waiting_lighting() { return std::exchange(g_waiting, std::nullopt).has_value(); }

}  // namespace echo::shell
