#include "gamemode_page.hpp"
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <ui/audio_parts.hpp>
#include <ui/stock_scripts.hpp>

#include "alloc_counter.hpp"
#include "editors/canvas_editor.hpp"
#include <ui/game_hub_steps.hpp>
#include "panels.hpp"
#include "play_panel.hpp"
#include "rules_field_row.hpp"
#include "rules_sections.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "ui_mode.hpp"

#include <echo/scripting/proof_ledger.hpp>
#include <echo/document-model/mode_spec.hpp>
#include <ui/controller.hpp>
#include <ui/game_rules.hpp>
#include <ui/gamemode_checks.hpp>
#include <ui/gamemode_display.hpp>
#include <ui/gamemode_presets.hpp>
#include <ui/gamemode_ready.hpp>
#include <ui/gamemode_view.hpp>
#include <ui/gated_insert.hpp>
#include <ui/mp_checklist.hpp>
#include <ui/net_split.hpp>
#include <ui/screen_edits.hpp>
#include <ui/screen_kinds.hpp>
#include <ui/script_export.hpp>
#include <ui/shell_layout.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace echo::shell {

void draw_own_values(Shell&);   // own_values_ui.cpp: Match flow & UI > Own values (FW 2.4)

namespace {

namespace gm = ui::gamemode;

std::string g_flash;

// A Build or a preset refused with MODE.GRAPH.EDITED (offered again with the edits discarded) or GM.BUILD.OWN_GRAPH
// (offered again beside the own graph), only while nothing has changed since: another edit, an undo or another level
// withdraws the offer.
struct DiscardOffer {
    std::string                 preset;   // "" for Build
    const ui::EditorController* controller{};
    std::size_t                 publishes{}, side_edits{};
    u64                         store_revision{};
    std::string                 map;
    bool                        own_graph{};
};
std::optional<DiscardOffer> g_discard;

DiscardOffer discard_key(Shell& s, std::string preset) {
    const script::GraphStore* store = s.session().graphs().get();
    return {std::move(preset), &s.controller, s.controller.counters().publishes, s.controller.counters().side_edits,
            store ? store->revision() : 0, s.session().export_map_name()};
}

void offer_discard(Shell& s, const Status& done, std::string preset) {
    const auto refused = [&](std::string_view code) {
        return !done.ok() && std::ranges::any_of(done.diagnostics(), [&](const Diagnostic& d) { return d.code == code; });
    };
    const bool own_graph = refused("GM.BUILD.OWN_GRAPH");
    if (own_graph || refused("MODE.GRAPH.EDITED")) {
        g_discard = discard_key(s, std::move(preset));
        g_discard->own_graph = own_graph;
    } else {
        g_discard.reset();
    }
}

const DiscardOffer* discard_offered(Shell& s) {
    if (!g_discard) return nullptr;
    const DiscardOffer now = discard_key(s, g_discard->preset);
    if (now.controller != g_discard->controller || now.publishes != g_discard->publishes || now.side_edits != g_discard->side_edits ||
        now.store_revision != g_discard->store_revision || now.map != g_discard->map) {
        g_discard.reset();
    }
    return g_discard ? &*g_discard : nullptr;
}

// An Info a gesture adds (Unbuild's GM.UNBUILD.GATED_*) replaces the fixed success text: it is what changed.
void report(const Status& done, const char* success) {
    if (!done.ok()) {
        g_flash = done.diagnostics().front().message;
        return;
    }
    const auto info = std::ranges::find_if(done.diagnostics(), [](const Diagnostic& d) { return d.severity == Severity::Info; });
    g_flash = info != done.diagnostics().end() ? info->message : std::string(success);
}

// Every change to the mode on this page goes through here, so its script always follows.
void change(Shell& s, const std::string& label, const std::function<Status()>& edit, const char* success = "") {
    report(gm::change_mode(s.controller, s.session().graphs().get(), label, edit), success);
}

void set_arg(Shell& s, const gm::PartView& part, const gm::PartArgView& arg, const foundation::KeyText& literal) {
    std::string name = arg.name;
    std::ranges::replace(name, '_', ' ');
    change(s, "Set " + name, [&] { return gm::set_part_arg(s.controller, part.id, arg.name, literal); });
}

// A name, number, event or sound literal's text; "" for a literal that holds keys, which none of those is.
std::string_view text_of(const foundation::KeyText& literal) {
    if (const auto text = literal.text_form()) return *text;
    return {};
}

// A literal as a person reads it: its keys by name, never hex.
std::string shown_literal(Shell& s, const foundation::KeyText& literal) {
    return ui::shown_key_text(literal, s.controller.session().names(), &s.controller.document());
}

const gm::GamemodeView& view(Shell& s) { return gm::gamemode_view(s.controller, s.session().graphs().get()); }

// kit::TextDisabled for a sentence that may be longer than the panel is wide.
void dim_text(const ui::UserText& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    kit::TextWrapped(text);
    ImGui::PopStyleColor();
}

void hover(std::string_view text) {
    if (!text.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        kit::SetTooltip(kit::format("%.*s", static_cast<int>(text.size()), text.data()));
    }
}

// Only what can't be used gets a mark; whether a part was compared with the game's scripts isn't shown.
void badge(const script::PatternStatus& status, bool with_sentence) {
    if (status.tier == script::Proof::Proven || status.tier == script::Proof::Unchecked) return ImGui::Dummy({0, ImGui::GetTextLineHeight()});
    const std::string_view tier = script::proof_name(status.tier);
    ImGui::PushStyleColor(ImGuiCol_Text, tok::warn);
    kit::Text(kit::format("[%.*s]", static_cast<int>(tier.size()), tier.data()));
    ImGui::PopStyleColor();
    if (with_sentence && !status.sentence.empty()) {
        kit::TextWrapped(kit::format("%s", status.sentence.c_str()));
    } else {
        hover(status.sentence);
    }
}

const gm::ModeOffer* current_offer(const gm::GamemodeView& v) {
    for (const gm::ModeOffer& o : v.offers) {
        if (o.key == v.current_offer) return &o;
    }
    return nullptr;
}

void draw_complete_line(const gm::GamemodeView& v) {
    if (v.complete()) {
        ImGui::PushStyleColor(ImGuiCol_Text, tok::ok);
        kit::TextUnformatted(ICON_LC_CHECK "  Complete");
    } else {
        ImGui::PushStyleColor(ImGuiCol_Text, tok::error);
        kit::Text(kit::format("%zu to fix", v.to_fix));
    }
    ImGui::PopStyleColor();
}

// The gametype Play starts: a listed identity of the family, or a typed name (a novel one is kept with its warning).
void draw_gametype(Shell& s, const gm::GamemodeView& v) {
    const std::string current = v.mode.gametypes.empty() ? std::string() : v.mode.gametypes.front();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.5f);
    if (kit::BeginCombo(kit::label("##gamemode_gametype_pick"), kit::opt_text(current.empty() ? "Family default" : current.c_str()))) {
        for (const dist::Identity& i : gm::identity_table().rows) {
            if (i.family != v.mode.family) continue;
            if (kit::Selectable(kit::label(i.label.c_str()), i.gametype == current)) report(gm::set_mode_gametype(s.controller, i.gametype), "");
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    std::string typed = current;
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (text_field(kit::label("##gamemode_gametype"), typed, "or type a game type") && !typed.empty()) report(gm::set_mode_gametype(s.controller, typed), "");
    kit::TextWrapped(kit::format("The game runs it as %s.", v.runs_as.c_str()));
}

// G7: one card per intent; each offered preset of the map's family applies in one undo step, and a family that
// cannot make the intent shows why. "Decide later" leaves the mode as it is.
void draw_start_picker(Shell& s, const gm::GamemodeView& v) {
    std::string why;
    const gm::Intents* intents = gm::mode_intents(&why);
    const gm::Presets* presets = gm::mode_presets();
    if (intents == nullptr || presets == nullptr) {
        dim_text(kit::format("The mode intents are not loaded (%s).", why.c_str()));
        return;
    }
    for (const gm::Intent& intent : intents->rows) {
        ImGui::PushID(intent.key.c_str());
        kit::TextUnformatted(kit::text(intent.title.c_str()));
        hover(intent.sentence);
        ImGui::Indent();
        bool any = false;
        for (const gm::IntentOffer& o : intent.offers) {
            if (o.family != v.mode.family) continue;
            any = true;
            if (o.preset.empty()) {
                kit::TextDisabled(kit::format("Not on %s maps", o.family.c_str()));
                hover(o.reason);
                continue;
            }
            const gm::Preset* p = presets->find(o.preset);
            ImGui::PushID(o.preset.c_str());
            if (kit::Button(ui::shown_text(p->title.c_str()), kit::Kind::Secondary, kit::Size::Sm)) {
                choose_ready_mode(s, o.preset);
            }
            hover(p->sentence);
            ImGui::SameLine();
            ImGui::PopID();
        }
        if (!any) dim_text(kit::format("Not offered on %s maps", v.mode.family.c_str()));
        else ImGui::NewLine();
        ImGui::Unindent();
        ImGui::PopID();
    }
    dim_text("Decide later: keep the mode as it is and pick below.");
}

void draw_offer_picker(Shell& s, const gm::GamemodeView& v) {
    if (!v.unavailable.empty()) dim_text(kit::format("%s", v.unavailable.c_str()));
    draw_start_picker(s, v);
    const gm::ModeOffer* picked = current_offer(v);
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (kit::BeginCombo(kit::label("##gamemode_offer"), kit::opt_text(picked ? picked->title.c_str() : "Pick a starting point..."))) {
        for (const gm::ModeOffer& o : v.offers) {
            ImGui::PushID(o.key.c_str());
            kit::BeginDisabled(!o.available, "why.mode.offer_unavailable");
            if (kit::Selectable(kit::label(o.title.c_str()), picked == &o) && o.available) {
                choose_ready_mode(s, o.key);
            }
            kit::EndDisabled();
            hover(o.available ? o.sentence : o.why_not);
            ImGui::SameLine();
            badge(o.status, false);
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    if (picked != nullptr) {
        kit::TextWrapped(kit::format("%s", picked->sentence.c_str()));
        badge(picked->status, true);
        for (const std::string& note : picked->notes) kit::BulletText(kit::format("%s", note.c_str()));
    } else if (!v.presets) {
        dim_text("Starting points are the round-ending templates until the preset list is installed.");
    }
}

// The level's game mode, variant and launch (the classic Level page's rows), then the mode's own name and gametype.
void draw_basics(Shell& s, const gm::GamemodeView& v) {
    draw_mode(s, px(96));
    std::string name = v.mode.name;
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (text_field(kit::label("##gamemode_name"), name, "Mode name")) {
        if (const Status renamed = gm::rename_mode(s.controller, name); !renamed.ok()) report(renamed, "");
        s.controller.seal_mode_step();
    }
    const std::string_view kind = model::mode::kind_label(v.mode.kind);
    kit::Text(kit::format("Family: %s   %.*s", v.mode.family.c_str(), static_cast<int>(kind.size()), kind.data()));
    if (v.mode.family == "combat") kit::Text(kit::format("Sub-mode: %s", v.mode.combat_mode.empty() ? "the map's own" : v.mode.combat_mode.c_str()));
    draw_gametype(s, v);
    if (!v.win.empty()) kit::TextWrapped(kit::format("Who wins: %s", v.win.c_str()));
}

// An event the level sends, picked from the events trigger volumes, buttons and scripts send.
void draw_event_arg(Shell& s, const gm::GamemodeView& v, const gm::PartView& part, const gm::PartArgView& arg) {
    const auto chosen = std::ranges::find_if(v.events, [&](const gm::EventChoice& e) { return e.persisted_literal() == arg.literal; });
    const std::optional<u64> stored = foundation::parse_hex(text_of(arg.literal), foundation::k0xHex16);
    const std::string shown = chosen != v.events.end() ? chosen->label
                              : arg.literal.empty()    ? std::string("none")
                              : stored                 ? foundation::id_name(*stored, foundation::IdKind::Event)
                                                       : shown_literal(s, arg.literal);
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (kit::BeginCombo(kit::label("##event"), kit::opt_text(shown.c_str()))) {
        if (v.events.empty()) kit::TextDisabled("Nothing on this level sends an event yet.");
        for (const gm::EventChoice& e : v.events) {
            if (kit::Selectable(kit::label(e.label.c_str()), chosen != v.events.end() && &e == &*chosen)) set_arg(s, part, arg, e.persisted_literal());
        }
        ImGui::EndCombo();
    }
    if (v.events.empty()) {
        kit::TextWrapped("Add a trigger zone or a button from Library > Gameplay and give it an event, then pick that event here.");
    }
    if (!arg.note.empty()) kit::TextWrapped(kit::format("%s.", arg.note.c_str()));
}

// A sound arg is picked by its real name from the game's sound list, the catalogue the inspector's sound picker reads.
// The list is searched again only when the query or the catalogue changes.
void draw_sound_arg(Shell& s, const gm::PartView& part, const gm::PartArgView& arg) {
    ImGui::SetNextItemWidth(-FLT_MIN);
    const ImGuiID combo = ImGui::GetID("##sound");
    // Drawn every frame: a sound literal is never keyed, so its name is copied to the stack, not the heap.
    std::array<char, 128> sound{};
    if (arg.literal.keyed()) {
        std::snprintf(sound.data(), sound.size(), "%s", shown_literal(s, arg.literal).c_str());
    } else {
        const std::string_view name = text_of(arg.literal);
        std::snprintf(sound.data(), sound.size(), "%.*s", static_cast<int>(name.size()), name.data());
    }
    if (!kit::BeginCombo(kit::label("##sound"), kit::opt_text(arg.literal.empty() ? "none" : sound.data()))) return;
    // One combo is open at a time; the search belongs to it and starts empty on every other row.
    static ImGuiID                                      searched_for = 0;
    static std::array<char, 64>                         query{};
    static std::string                                  searched;
    static std::shared_ptr<const ui::SoundEventCatalog> searched_in;
    static std::vector<const ui::SoundEvent*>           hits;
    if (searched_for != combo) {
        searched_for = combo;
        query = {};
        searched.clear();
        searched_in = nullptr;
        hits.clear();
    }
    const std::shared_ptr<const ui::SoundEventCatalog>  catalog = ui::sound_events();
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    kit::InputTextWithHint(kit::label("##sound_search"), "Search sounds", query.data(), query.size());
    if (searched_in != catalog || searched != query.data()) {
        searched_in = catalog;
        searched = query.data();
        hits.clear();
        catalog->search(searched, hits);
        std::erase_if(hits, [](const ui::SoundEvent* e) { return e->name.empty(); });
    }
    if (catalog->empty()) {
        const std::string why = ui::sound_events_unavailable();
        kit::TextDisabled(kit::format("%s", why.empty() ? "Your game's sound banks list no sound events." : why.c_str()));
    }
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(hits.size()));
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const ui::SoundEvent& e = *hits[static_cast<std::size_t>(i)];
            ImGui::PushID(i);
            if (kit::Selectable(kit::label(e.name.c_str()), e.name == arg.literal)) set_arg(s, part, arg, e.name);
            if (e.stock_ambient_tables > 0) hover("Stock levels play this as an ambient sound.");
            ImGui::PopID();
        }
    }
    ImGui::EndCombo();
}

// Which element of the picked screen the arg writes (or, for a button arg, reads): a text element, or a button.
void draw_screen_element(Shell& s, const gm::PartView& part, const gm::PartArgView& arg) {
    if (arg.choices.empty()) {
        dim_text(kit::format(arg.button ? "This screen has no buttons. Add one on the Screen page." : "This screen has no text yet; Make scoreboard adds it."));
        return;
    }
    const auto chosen = std::ranges::find(arg.choices, arg.literal, &gm::ScreenChoice::literal);
    const std::string shown = gm::screen_element_shown(arg);
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (kit::BeginCombo(kit::label("##element"), kit::opt_text(shown.c_str()))) {
        for (const gm::ScreenChoice& choice : arg.choices) {
            if (kit::Selectable(kit::label(choice.label.c_str()), chosen != arg.choices.end() && &choice == &*chosen)) {
                set_arg(s, part, arg, choice.literal);
            }
        }
        ImGui::EndCombo();
    }
    hover(arg.button ? "The button a press is read from." : "The text element this part writes.");
}

// An actor or screen arg is picked from the selection, an event from the level's events; other args are typed,
// committed when the field is left.
void draw_arg(Shell& s, const gm::GamemodeView& v, const gm::PartView& part, const gm::PartArgView& arg) {
    ImGui::PushID(arg.name.c_str());
    std::string label = arg.name;
    std::ranges::replace(label, '_', ' ');
    kit::Text(kit::format("%s%s", label.c_str(), arg.required && arg.literal.empty() ? " (pick)" : ""));
    ImGui::SameLine(px(120));
    if (arg.kind == "actor" || arg.kind == "screen") {
        kit::TextUnformatted(kit::text(gm::literal_actor_label(s.controller.document(), arg.literal).c_str()));
        ImGui::SameLine();
        const std::optional<ActorId> selected = s.controller.selection().primary();
        const model::Actor* actor = selected ? model::find_actor(s.controller.document(), *selected) : nullptr;
        const bool screen = arg.kind == "screen";
        const bool fits = actor != nullptr && (!screen || ui::is_screen_actor(*actor));
        kit::BeginDisabled(!fits, "why.mode.pick_does_not_fit");
        if (kit::Button("Use selected", kit::Kind::Secondary, kit::Size::Sm)) {
            const foundation::KeyText literal = screen ? gm::screen_pick(s.controller.document(), *actor, arg.button) : gm::actor_literal(*actor);
            set_arg(s, part, arg, literal);
        }
        kit::EndDisabled();
        hover(screen ? "Select a screen object in the viewport, then press this." : "Select the object in the viewport, then press this.");
        if (screen && !arg.literal.empty()) draw_screen_element(s, part, arg);
    } else if (arg.kind == "event") {
        draw_event_arg(s, v, part, arg);
    } else if (arg.sound) {
        draw_sound_arg(s, part, arg);
    } else if (arg.kind == "choice" || arg.kind == "value") {
        const auto chosen = std::ranges::find(arg.choices, arg.literal, &gm::ScreenChoice::literal);
        const std::string unset = arg.kind == "value" && !arg.required ? "the team's score" : arg.fallback;
        const std::string shown = arg.literal.empty() ? unset : chosen != arg.choices.end() ? chosen->label : shown_literal(s, arg.literal);
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (kit::BeginCombo(kit::label("##choice"), kit::opt_text(shown.c_str()))) {
            for (const gm::ScreenChoice& choice : arg.choices) {
                if (kit::Selectable(kit::label(choice.label.c_str()), arg.literal.empty() ? choice.literal == arg.fallback : choice.literal == arg.literal)) set_arg(s, part, arg, choice.literal);
            }
            ImGui::EndCombo();
        }
    } else {
        std::string text(text_of(arg.literal));
        const char* hint = arg.fallback.empty() ? arg.kind.c_str() : arg.fallback.c_str();
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (text_field(kit::label("##arg"), text, kit::opt_text(hint))) set_arg(s, part, arg, text);
        if (!arg.fallback.empty() && ImGui::IsItemHovered()) kit::SetTooltip(kit::format("Empty uses %s", arg.fallback.c_str()));
    }
    ImGui::PopID();
}

// The arg a display writes to; "" for a part that shows nothing or reads a button.
std::string_view screen_arg(std::string_view pattern) {
    const script::StarterLibrary* library = gm::mode_starter_library();
    const script::Starter*        starter = library != nullptr ? library->find_pattern(pattern) : nullptr;
    if (starter == nullptr) return {};
    const auto param = std::ranges::find_if(starter->params, [](const script::StarterParam& p) { return p.screen && !p.fallback; });
    return param == starter->params.end() ? std::string_view() : std::string_view(param->name);
}

void draw_parts(Shell& s, const gm::GamemodeView& v, bool display) {
    for (const gm::PartView& part : v.parts) {
        if (part.display != display) continue;
        ImGui::PushID(static_cast<int>(part.id));
        kit::TextUnformatted(kit::text(part.title.c_str()));
        hover(part.sentence);
        if (part.known) {
            ImGui::SameLine();
            badge(part.status, false);
        }
        ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorStartPos().x - px(60));
        if (kit::Button("Remove", kit::Kind::Secondary, kit::Size::Sm)) change(s, "Remove " + part.title, [&] { return gm::remove_part(s.controller, part.id); });
        ImGui::Indent();
        for (const gm::PartArgView& arg : part.args) draw_arg(s, v, part, arg);
        ImGui::Unindent();
        ImGui::PopID();
    }
    const std::optional<ActorId> selected = s.controller.selection().primary();
    const model::Actor*          screen = selected ? model::find_actor(s.controller.document(), *selected) : nullptr;
    if (screen != nullptr && !ui::is_screen_actor(*screen)) screen = nullptr;
    const char* add_label = display ? "Add a display..." : "Add a rule...";
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (kit::BeginCombo(kit::label(display ? "##add_display" : "##add_rule"), kit::opt_text(add_label))) {
        for (const gm::PatternChoice& p : v.addable) {
            if (p.display != display) continue;
            const std::string_view needs_screen = screen_arg(p.key);
            const bool             lacks_screen = !needs_screen.empty() && screen == nullptr;
            const char*            why = p.offered ? "Select the screen it should show on first." : p.why.c_str();
            if (kit::Selectable(kit::label(p.title.c_str()), false, kit::EnabledIf{p.offered && !lacks_screen, nullptr, ui::shown_text(why)})) {
                change(s, "Add " + p.title, [&] {
                    std::vector<model::mode::PartArg> args;
                    if (screen != nullptr && !needs_screen.empty()) args.push_back({std::string(needs_screen), gm::screen_pick(s.controller.document(), *screen, false)});
                    return gm::add_part(s.controller, p.key, std::move(args));
                });
            }
            if (p.offered) hover(p.sentence);
            if (p.offered && !p.note.empty()) {
                ImGui::Indent();
                dim_text(kit::format("%s", p.note.data()));
                ImGui::Unindent();
            }
        }
        ImGui::EndCombo();
    }
}

// A Rules from pick that would drop rule edits, offered again with them dropped until the next edit or level.
struct LostEditsOffer {
    std::string                 source;
    std::string                 message;
    const ui::EditorController* controller{};
    std::size_t                 publishes{}, side_edits{};
};
std::optional<LostEditsOffer> g_lost_edits;

void pick_rules_source(Shell& s, const std::string& level, bool drop_lost) {
    g_lost_edits.reset();
    const Status done = ui::set_rules_source(s.controller, level, drop_lost);
    if (!done.ok() && !drop_lost && std::ranges::any_of(done.diagnostics(), [](const Diagnostic& d) { return d.code == "MODE.RULES_SOURCE.EDIT_LOST"; })) {
        const auto& counters = s.controller.counters();
        g_lost_edits = LostEditsOffer{level, done.diagnostics().front().message, &s.controller, counters.publishes, counters.side_edits};
        return;
    }
    report(done, ("Rules now come from " + level + ".").c_str());
}

// True when a pick was made: the level's rules cache is re-read on its next use, so `listed` must not be used after.
bool draw_rules_source(Shell& s, const ui::StockRulesFile& listed) {
    const std::vector<ui::RulesSource>& sources = ui::rules_sources(s.session().corpus());
    const auto current = std::ranges::find(sources, listed.hash, &ui::RulesSource::hash);
    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted("Rules from");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    const ui::RulesSource* picked = nullptr;
    if (kit::BeginCombo(kit::label("##rules_from"), kit::opt_text(current != sources.end() ? current->level.c_str() : listed.name.c_str()))) {
        for (const ui::RulesSource& source : sources) {
            if (kit::Selectable(kit::label(source.level.c_str()), current != sources.end() && &source == &*current) && source.hash != listed.hash) picked = &source;
        }
        ImGui::EndCombo();
    }
    if (picked != nullptr) {
        pick_rules_source(s, picked->level, false);
        return true;
    }
    hover("The level whose round, score and respawn values this map starts from. Its file ships under this map's own name.");
    const auto& counters = s.controller.counters();
    if (g_lost_edits && (g_lost_edits->controller != &s.controller || g_lost_edits->publishes != counters.publishes ||
                         g_lost_edits->side_edits != counters.side_edits)) {
        g_lost_edits.reset();
    }
    if (g_lost_edits) {
        kit::TextWrapped(kit::format("%s", g_lost_edits->message.c_str()));
        if (kit::Button("Drop those edits and switch", kit::Kind::Secondary, kit::Size::Sm)) {
            pick_rules_source(s, std::string(g_lost_edits->source), true);
            return true;
        }
    }
    return false;
}

// The round and match flow: where the rules come from, the teams, one sentence, and every rule by group.
// The rules people change most. Map settings shows them first, so the full list below them leaves them out.
constexpr std::string_view kMainRules[] = {"round_rules|round_count", "round_rules|rounds_played", "round_rules|round_time",
                                           "round_rules|enable_sudden_death", "mercy_win_point_spread",
                                           "capture_point|points_to_win", "round_timers|start", "round_timers|overtime"};
bool is_main_rule(const ui::RuleRow& row) { return std::ranges::find(kMainRules, row.path) != std::end(kMainRules); }

void draw_match_flow(Shell& s, const gm::GamemodeView& v, bool with_main_rules = true) {
    const std::optional<model::rules::File> file = v.mode.family == "combat" ? std::optional(model::rules::File::MapSettings)
                                                 : v.mode.family == "arena"  ? std::optional(model::rules::File::ArenaRules)
                                                                             : std::nullopt;
    if (!file) return;
    kit::Text(kit::format("Teams: %u (Blue, Orange), up to %u players each", model::mode::kTeamCount, model::mode::kMaxPlayers / model::mode::kTeamCount));
    const ui::StockRulesFile* listed = ui::level_rules_file(s.controller, *file);
    if (listed == nullptr) {
        dim_text(kit::format("This level loads no rules file for %s, so the rules scripts use their defaults.", v.mode.family.c_str()));
        return;
    }
    if (*file == model::rules::File::MapSettings && draw_rules_source(s, *listed)) return;
    const std::vector<ui::RuleRow>* rows = ui::level_rule_rows(s.controller, *file);
    if (rows == nullptr) {
        dim_text(kit::format("%s's rules could not be read.", listed->name.c_str()));
        return;
    }
    if (const std::string flow = ui::flow_sentence(*file, *rows, clock_decides(s.controller)); with_main_rules && !flow.empty()) kit::TextWrapped(kit::format("%s", flow.c_str()));
    std::string_view group;
    bool             open = false;
    for (const ui::RuleRow& row : *rows) {
        const bool own_tie = v.mode.kind == model::mode::ModeKind::Custom && row.path == "round_rules|enable_sudden_death";
        if (!with_main_rules && is_main_rule(row) && !own_tie) continue;
        if (row.field->group != group) {
            if (open) ImGui::TreePop();
            group = row.field->group;
            open = kit::TreeNode(kit::label(std::string(group).c_str()));
        }
        // An edit rebuilds `rows` on the next lookup; the rest are drawn next frame.
        if (open && ui::rules_field_row(s.controller, *row.field, row.path)) break;
    }
    if (open) ImGui::TreePop();
}

void draw_base_rule(const gm::GamemodeView& v) {
    if (v.base.empty()) return;
    kit::Text(kit::format("Base rule: %s", v.base.c_str()));
    for (const std::string& setting : v.base_settings) kit::BulletText(kit::format("%s", setting.c_str()));
    // The new frame's Level page has no mode or rules; this card draws them right below.
    if (!v.base_settings.empty() && kit::Button("Change in Mode settings", kit::Kind::Secondary, kit::Size::Sm)) {
        if (new_frame()) focus_game_step(game_hub::ScoreTime);
        else show_panel("LevelRules");
    }
}

// The rule parts the mode adds, and the picks they still need.
void draw_rule_parts(Shell& s, const gm::GamemodeView& v) {
    draw_parts(s, v, false);
    if (!v.picks.empty()) {
        kit::TextUnformatted("Still to pick:");
        for (const std::string& pick : v.picks) kit::BulletText(kit::format("%s", pick.c_str()));
    }
}

// One click: the score and clock texts laid out on the selected screen, with every score and clock part pointed at them.
void draw_make_scoreboard(Shell& s, const gm::GamemodeView& v) {
    const std::optional<ActorId> selected = s.controller.selection().primary();
    const model::Actor* actor = selected ? model::find_actor(s.controller.document(), *selected) : nullptr;
    const bool has_parts = !gm::scoreboard_plan(v.mode, 1.0f, 1.0f).empty();
    const bool screen = actor != nullptr && ui::is_screen_actor(*actor);
    kit::BeginDisabled(!has_parts || !screen, "why.mode.scoreboard_needs");
    if (kit::Button("Make scoreboard on selected screen")) {
        Result<gm::ScoreboardMade> made = gm::ScoreboardMade{};
        change(s, "Make scoreboard", [&] {
            made = gm::make_scoreboard(s.controller, *selected, ui::inspect::canvas::text_donor, ui::inspect::canvas::stock_canvas_bytes);
            return made.has_value() ? Status{} : Status(std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end()));
        });
        if (!made.has_value()) {
            g_flash = made.diagnostics().empty() ? std::string("Make scoreboard did nothing.") : made.diagnostics().front().message;
        } else if (made.value().added == 0) {
            g_flash = "The scoreboard is already on this screen; its parts point at it again.";
        } else {
            g_flash = "Added " + std::to_string(made.value().added) + " texts and pointed the score and clock parts at them. Undo takes it all back.";
            if (made.value().stacked) g_flash += " The page is narrow, so each label sits above its value.";
        }
    }
    kit::EndDisabled();
    hover(!has_parts ? "Add a team score or round clock display first."
          : !screen  ? "Select a screen object in the viewport first."
                     : "Adds a label and a value text per score and clock part to the selected screen, in the team colours, and points the "
                       "parts at them. One undo step.");
}

// One click: the selected screens become a menu's pages, in the order they were selected.
void draw_menu_button(Shell& s) {
    const std::span<const ActorId> picked = s.controller.selection().actors();
    const bool screens = picked.size() >= 2 && std::ranges::all_of(picked, [&](ActorId id) {
        const model::Actor* actor = model::find_actor(s.controller.document(), id);
        return actor != nullptr && ui::is_screen_actor(*actor);
    });
    ImGui::SameLine();
    kit::BeginDisabled(!screens, "why.mode.menu_needs");
    if (kit::Button("Make menu from selected screens")) {
        const std::vector<ActorId> pages(picked.begin(), picked.end());
        Result<gm::MenuMade> made = gm::MenuMade{};
        change(s, "Make menu", [&] {
            made = gm::make_menu(s.controller, pages);
            return made.has_value() ? Status{} : Status(std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end()));
        });
        if (!made.has_value()) {
            g_flash = made.diagnostics().empty() ? std::string("Make menu did nothing.") : made.diagnostics().front().message;
        } else if (made.value().added == 0) {
            g_flash = "The menu's buttons are already there; its parts link the pages again.";
        } else {
            g_flash = "Linked " + std::to_string(pages.size()) + " pages with " + std::to_string(made.value().parts.size()) +
                      " Next and Back buttons. Undo takes it all back.";
        }
    }
    kit::EndDisabled();
    hover(screens ? "Each selected screen becomes a page, in the order you selected them: Next and Back buttons are added and linked. One undo step."
                  : "Select two or more screens in the viewport, in page order (Ctrl+click).");
}

void draw_display(Shell& s, const gm::GamemodeView& v) {
    kit::TextWrapped("Show the published score or clock, or a message, on a screen object. Stock screens keep their stock scripts "
                       "(they read the stock score; not checked in game).");
    draw_parts(s, v, true);
    draw_make_scoreboard(s, v);
    draw_menu_button(s);
    if (kit::Button("Open Library > Screens", kit::Kind::Secondary, kit::Size::Sm)) show_panel("screens");
}

// The findings whose step is `step`, each with its Fix when it has one.
void draw_step_issues(Shell& s, const gm::GamemodeView& v, game_hub::Step step) {
    for (std::size_t i = 0; i < v.issues.size(); ++i) {
        const ui::PreflightFinding& f = v.issues[i];
        if (game_hub::step_of(f.code) != step) continue;
        ImGui::PushID(static_cast<int>(i));
        ImGui::PushStyleColor(ImGuiCol_Text, f.severity == Severity::Blocking ? tok::error : f.severity == Severity::Warning ? tok::warn : tok::text_dim);
        kit::TextWrapped(kit::format("%s", f.message.c_str()));
        ImGui::PopStyleColor();
        hover(f.hint);
        if (f.fix != ui::PreflightFix::None) {
            ImGui::SameLine();
            if (kit::Button("Fix", kit::Kind::Secondary, kit::Size::Sm)) {
                const ui::PreflightFinding copy = f;   // the fix's edit rebuilds the view this row lives in
                change(s, "Fix a problem", [&] { return gm::fix_issue(s.controller, copy); }, "Fixed.");
            }
        }
        ImGui::PopID();
    }
}

// What a refused Build or kind can still do: replace the user's edits, or keep them.
void draw_discard_offer(Shell& s) {
    const DiscardOffer* offer = discard_offered(s);
    if (offer == nullptr) return;
    script::GraphStore* store = s.session().graphs().get();
    const std::string   preset = offer->preset;
    if (offer->own_graph) {
        if (kit::Button("Use the mode beside my script")) {
            g_discard.reset();
            const char* done = "Your own script keeps running on the map too.";
            if (preset.empty()) report(gm::build_mode(s.controller, store, false, true), done);
            else choose_ready_mode(s, preset, false, true);
        }
        hover("Your own script is not changed and still runs on the map.");
        ImGui::SameLine();
        if (kit::Button("Keep my script only")) g_discard.reset();
        return;
    }
    if (kit::Button(ui::shown_text(preset.empty() ? "Replace my edits" : "Choose the mode and replace my edits"))) {
        g_discard.reset();
        if (preset.empty()) report(gm::build_mode(s.controller, store, true), "The script follows the settings again.");
        else choose_ready_mode(s, preset, true);
    }
    ImGui::SameLine();
    if (kit::Button("Keep my edits")) g_discard.reset();
}

void draw_logic(Shell& s, const gm::GamemodeView& v) {
    script::GraphStore* store = s.session().graphs().get();
    if (v.graph == gm::GraphState::Edited) {
        kit::TextWrapped("You changed this mode's script by hand, so changes made here no longer reach it.");
        if (kit::Button("Replace my changes")) report(gm::build_mode(s.controller, store, true), "The script follows the settings again.");
    }
    draw_discard_offer(s);
    if (v.mode.rules_graph != 0) {
        if (kit::Button("Open the script")) show_panel("graph");
        ImGui::SameLine();
        if (kit::Button("Remove mode logic")) report(gm::unbuild_mode(s.controller, store), "The mode's script no longer runs; it stays in the list of scripts.");
    }
    if (v.mode.kind != model::mode::ModeKind::Stock) {
        if (kit::Button("Reset to Stock")) report(gm::reset_to_stock(s.controller, store), "The stock mode runs again; Undo brings this mode back.");
        hover("Drops the preset, the parts, the rule changes and the mode script's attachment as one undo step.");
    }
    if (!v.graphs.empty()) {
        kit::TextUnformatted("Scripts on this map:");
        for (const gm::LevelGraph& g : v.graphs) {
            kit::BulletText(kit::format("%s%s", g.label.c_str(), g.mode_graph ? " (mode script)" : ""));
            ImGui::SameLine();
            badge(g.status, false);
        }
        dim_text("A script that sends requests without the server check is listed under To check, with its Fix.");
    }
    dim_text("Not checked in game yet, offline Play included, nor on a server with several players.");
}

// F14 P14-1: one row per thread of every graph on the level. Split once per graph store revision, not per frame.
void draw_who_runs_where(Shell& s, const gm::GamemodeView& v) {
    struct Row { std::string graph; ui::net::ThreadSplit split; };
    struct Cache {
        const script::GraphStore* store{};
        u64                       revision{};
        std::string               map, family;
        std::vector<std::string>  graphs;
        std::vector<Row>          rows;
    };
    static Cache cache;
    const script::GraphStore* store = s.session().graphs().get();
    if (store == nullptr || v.graphs.empty()) return;
    std::vector<std::string> names;
    for (const gm::LevelGraph& g : v.graphs) names.push_back(g.name);
    const std::string family = gm::request_family(s.controller);
    if (cache.store != store || cache.revision != store->revision() || cache.map != s.session().export_map_name() || cache.family != family ||
        cache.graphs != names) {
        cache = {store, store->revision(), s.session().export_map_name(), family, names, {}};
        for (const std::string& name : names) {
            const std::shared_ptr<const script::AuthoredGraph> g = store->get(name);
            if (!g) continue;
            for (ui::net::ThreadSplit& t : ui::net::thread_split(*g, family, gm::event_roles_text())) cache.rows.push_back({name, std::move(t)});
        }
    }
    kit::SubHeading("Who runs where");
    if (cache.rows.empty()) {
        dim_text("No script on this map starts anything.");
        return;
    }
    if (ImGui::BeginTable("who_runs_where", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        kit::TableSetupColumn(kit::label("Script"));
        kit::TableSetupColumn(kit::label("Starts at"));
        kit::TableSetupColumn(kit::label("Host only"));
        kit::TableSetupColumn(kit::label("Every headset"));
        ImGui::TableHeadersRow();
        for (const Row& r : cache.rows) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            const std::optional<u64> stock = ui::stock_graph_asset(r.graph);
            kit::TextUnformatted(kit::text((stock ? ui::script_level_title(s.controller, *stock) : r.graph).c_str()));
            ImGui::TableNextColumn();
            kit::TextWrapped(kit::format("%s", r.split.entry_title.c_str()));
            ImGui::TableNextColumn();
            kit::TextWrapped(kit::format("%s", ui::net::effect_names(r.split.host_effects).c_str()));
            ImGui::TableNextColumn();
            kit::TextWrapped(kit::format("%s", ui::net::effect_names(r.split.every_effects).c_str()));
            const auto unknown = std::ranges::count_if(r.split.moves, [](const ui::net::MoveUse& m) { return !m.literal; });
            if (unknown > 0) dim_text(kit::format("%d move(s): target unknown, not checked", static_cast<int>(unknown)));
        }
        ImGui::EndTable();
    }
    dim_text("Host only runs behind the server check. Every headset runs on each player's machine.");
}

// F14 P14-3: built on click only. The findings are the page's own; the threads are split again for the sheet.
std::string write_two_player_sheet(Shell& s, const gm::GamemodeView& v) {
    std::vector<ui::net::ThreadSplit> threads;
    if (const script::GraphStore* store = s.session().graphs().get()) {
        const std::string family = gm::request_family(s.controller);
        for (const gm::LevelGraph& g : v.graphs) {
            const std::shared_ptr<const script::AuthoredGraph> graph = store->get(g.name);
            if (!graph) continue;
            for (ui::net::ThreadSplit& t : ui::net::thread_split(*graph, family, gm::event_roles_text())) threads.push_back(std::move(t));
        }
    }
    std::vector<ui::net::NetFinding> findings;
    for (const ui::PreflightFinding& f : v.issues) {
        if (ui::net::is_net_finding(f.code)) findings.push_back({f.code, f.message, f.graph, 0});
    }
    const std::optional<foundation::HexKey> digest = s.controller.last_package_digest();
    const std::string map = s.session().export_map_name();
    const auto write_sheet = [&](std::ostream& out) { ui::net::mp_checklist(out, s.controller.mode(), threads, findings, digest, map); };
    kit::SetClipboard(ClipboardData::written(write_sheet));
    const std::filesystem::path dir = play_settings().export_dir;
    if (dir.empty()) return "Copied the two-player test sheet. Choose a folder in Export to also save it as a file.";
    const std::filesystem::path file = dir / path_from_utf8(map + "_two_player_test.txt");
    std::ofstream out(file, std::ios::binary);
    write_sheet(out);
    out.close();
    return out ? "Saved " + path_utf8(file) + " and copied it." : "Could not write " + path_utf8(file) + "; the sheet is on the clipboard.";
}

void draw_two_player_sheet(Shell& s, const gm::GamemodeView& v) {
    const bool clicked = kit::Button("Save two-player test sheet");
    dim_text("What to check on two headsets: who should see what, what only the host sends, and what a mismatch looks like.");
    if (clicked) g_flash = write_two_player_sheet(s, v);
}

GameHubProbe g_hub_probe;
int          g_focus = -1;    // the step card held open by a jump, until the next jump
int          g_scroll = -1;   // the step card the page scrolls to on its next frame

struct HubKey {
    std::size_t view_builds{~std::size_t{0}};
    u64         content{~0ull}, document{};
    std::size_t side_edits{};
    bool operator==(const HubKey&) const = default;
};

// Rebuilt only when the view rebuilt or the level was edited, never per frame: the spawns are read from the level.
const game_hub::HubStatus& hub(Shell& s, const gm::GamemodeView& v) {
    static HubKey              built;
    static game_hub::HubStatus status;
    const HubKey now{gm::detail::view_rebuilds(), s.controller.content_revision(), s.controller.document_generation(), s.controller.counters().side_edits};
    if (now != built) {
        status = game_hub::hub_status(v, gameplay_pieces(s));
        built = now;
    }
    return status;
}

// The first step with something to fix, else the first one not done; -1 when every step is done.
int next_step(const game_hub::HubStatus& h) {
    for (std::size_t i = 0; i < game_hub::kStepCount; ++i) {
        if (h.steps[i].to_fix > 0) return static_cast<int>(i);
    }
    for (std::size_t i = 0; i < game_hub::kStepCount; ++i) {
        if (!h.steps[i].done) return static_cast<int>(i);
    }
    return -1;
}

void draw_hub_header(const gm::GamemodeView& v, const game_hub::HubStatus& h) {
    const std::uint64_t    before = alloc_count_peek();
    const std::string_view kind = model::mode::kind_label(v.mode.kind);
    const std::string&     name = v.mode.name.empty() ? v.mode.family : v.mode.name;
    char line[192];
    std::snprintf(line, sizeof line, "%s \xc2\xb7 %.*s \xc2\xb7 %u to fix \xc2\xb7 %u of %u steps done", name.c_str(), static_cast<int>(kind.size()),
                  kind.data(), h.to_fix_total, h.done_count, static_cast<unsigned>(game_hub::kStepCount));
    kit::PushFont(kit::Font::Heading);
    kit::TextWrapped(kit::format("%s", line));
    kit::PopFont();
    const int next = next_step(h);
    if (next >= 0 && kit::Button("Next to fix", kit::Kind::Secondary, kit::Size::Sm)) focus_game_step(static_cast<std::size_t>(next));
    g_hub_probe.shown_to_fix = h.to_fix_total;
    g_hub_probe.shown_done = h.done_count;
    g_hub_probe.header_allocs += alloc_count_peek() - before;
    ++g_hub_probe.header_draws;
}

// The step's card options; `chip` holds its status text while the card header draws.
kit::CardOpts step_opts(const game_hub::HubStatus& h, game_hub::Step step, char (&chip)[32]) {
    const game_hub::StepStatus& st = h.steps[step];
    kit::CardOpts o;
    o.step = static_cast<int>(step) + 1;
    o.default_open = !st.done;
    o.collapsible = g_focus != static_cast<int>(step);
    if (st.done) {
        o.status = kit::Tone::Ok;
        std::snprintf(chip, sizeof chip, "Done");
    } else if (st.to_fix > 0) {
        o.status = kit::Tone::Error;
        std::snprintf(chip, sizeof chip, "%u to fix", st.to_fix);
    } else {
        o.status = kit::Tone::Warn;
        std::snprintf(chip, sizeof chip, "To do");
    }
    o.status_text = ui::shown_text(chip);
    if (g_scroll == static_cast<int>(step)) {
        ImGui::SetScrollHereY(0.0f);
        g_scroll = -1;
    }
    return o;
}

// Shared with Details > Map settings > Game mode, below.
void draw_team_size(Shell&);
void draw_server_rules(Shell&);
void draw_note(Shell&);

}  // namespace

void draw_gamemode_page(Shell& s) {
    if (!s.session().is_open()) {
        empty_hint(ICON_LC_TROPHY, "Open a level to make a game mode for it.");
        return;
    }
    namespace hs = game_hub;
    const gm::GamemodeView&  v = view(s);
    const hs::HubStatus&     h = hub(s, v);
    char                     chip[32];
    draw_hub_header(v, h);

    if (kit::BeginCard("game.step1", "What do you want to make?", step_opts(h, hs::Pick, chip))) {
        draw_step_issues(s, v, hs::Pick);
        draw_offer_picker(s, v);
    }
    kit::EndCard();
    if (kit::BeginCard("game.step2", "Basics", step_opts(h, hs::Basics, chip))) {
        draw_step_issues(s, v, hs::Basics);
        draw_basics(s, v);
    }
    kit::EndCard();
    if (kit::BeginCard("game.step3", "Teams & spawns", step_opts(h, hs::TeamsSpawns, chip))) {
        draw_step_issues(s, v, hs::TeamsSpawns);
        draw_spawns(s, gameplay_pieces(s));
        draw_bodies(s);
    }
    kit::EndCard();
    if (kit::BeginCard("game.step4", "Goals & objectives", step_opts(h, hs::Goals, chip))) {
        draw_step_issues(s, v, hs::Goals);
        draw_pieces(s, gameplay_pieces(s), rules_preset(s).mode);
        draw_rule_parts(s, v);
    }
    kit::EndCard();
    if (kit::BeginCard("game.step5", "Score & time", step_opts(h, hs::ScoreTime, chip))) {
        draw_step_issues(s, v, hs::ScoreTime);
        draw_base_rule(v);
        const model::mode::ModeKind kind = draw_mode_kind(s, px(96), false);
        if (kind != model::mode::ModeKind::Custom) {
            kit::BeginDisabled(kind == model::mode::ModeKind::Stock, "why.mode.stock_rules");
            draw_rules(s, rules_preset(s).mode);
            kit::EndDisabled();
            if (kind == model::mode::ModeKind::Stock) dim_text("Stock values. Choose Modified above to change them for this map.");
        }
    }
    kit::EndCard();
    if (kit::BeginCard("game.step6", "Match flow & UI", step_opts(h, hs::FlowUi, chip))) {
        draw_step_issues(s, v, hs::FlowUi);
        draw_match_flow(s, v);
        draw_display(s, v);
        draw_own_values(s);
    }
    kit::EndCard();
    if (kit::BeginCard("game.step7", "Logic", step_opts(h, hs::Logic, chip))) {
        draw_step_issues(s, v, hs::Logic);
        draw_logic(s, v);
    }
    kit::EndCard();
    if (kit::BeginCard("game.step8", "To check", step_opts(h, hs::ToCheck, chip))) {
        if (v.issues.empty()) dim_text("Nothing to fix.");
        else if (h.steps[hs::ToCheck].to_fix == 0) dim_text("Nothing else to fix: each step above lists its own findings.");
        draw_step_issues(s, v, hs::ToCheck);
    }
    kit::EndCard();

    if (kit::AdvancedFooter("game.advanced", -1)) {
        draw_team_size(s);
        draw_server_rules(s);
        draw_who_runs_where(s, view(s));   // read again: the rows above may have edited the map
        draw_two_player_sheet(s, view(s));
    }
    draw_note(s);
}

namespace {

// ---- Map settings > Game mode

// One rule the mode's own script runs with.
void set_mode_setting(Shell& s, std::size_t index, std::string literal) {
    model::mode::ModeSpec next = s.session().mode_spec();
    next.settings[index].value_literal = std::move(literal);
    const std::string label = "Change " + next.settings[index].label;
    change(s, label, [&] { return s.controller.set_mode(std::move(next), std::nullopt, label); });
}

void draw_mode_values(Shell& s) {
    using model::rules::Kind;
    const std::vector<model::mode::ModeSetting>& settings = s.session().mode_spec().settings;
    for (std::size_t i = 0; i < settings.size(); ++i) {
        const model::mode::ModeSetting& setting = settings[i];
        const std::string&              literal = setting.value_literal.empty() ? setting.default_literal : setting.value_literal;
        std::optional<std::string>      changed;
        ImGui::PushID(static_cast<int>(i));
        if (setting.kind == Kind::Bool) {
            bool on = literal == "true";
            if (switch_field(kit::label(setting.label.c_str()), on, on)) changed = on ? "true" : "false";
        } else {
            const double shown = std::strtod(literal.c_str(), nullptr);
            NumberSpec   spec{.decimals = setting.kind == Kind::Int ? 0 : 2};
            if (setting.min < setting.max) spec.min = setting.min, spec.max = setting.max;
            else if (setting.kind == Kind::Int && setting.min > 0) spec.min = setting.min, spec.max = 999;   // the lead that is "off"
            NumberEdit edit;
            if (number_field(kit::label(setting.label.c_str()), shown, spec, edit)) {
                char text[40];
                std::snprintf(text, sizeof text, setting.kind == Kind::Int ? "%.0f" : "%.9g", edit.on(shown));
                changed = text;
            }
        }
        ImGui::PopID();
        if (!changed) continue;
        set_mode_setting(s, i, *changed);
        return;   // the edit replaced `settings`
    }
}

// What else can end the match of a mode with rules of its own. Its round count stays with the mode: another one would
// play on after a win.
bool ends_own_match(const ui::RuleRow& row) {
    return row.path == "round_rules|round_time" || row.path == "round_timers|start" || row.path == "mercy_win_point_spread";
}

void draw_points_to_win(Shell& s) {
    const std::optional<int> points = gm::points_to_win(s.session().mode_spec());
    if (!points) return;
    NumberEdit edit;
    if (number_field(kit::label("Points to win"), *points, {.min = 1, .max = 999, .decimals = 0}, edit))
        report(gm::set_points_to_win(s.controller, s.session().graphs().get(), static_cast<int>(edit.on(*points))), "");
}

void draw_team_size(Shell& s) {
    if (view(s).mode.family == "social") return;
    constexpr u32 kMost = model::mode::kMaxPlayers / model::mode::kTeamCount;
    const u32     now = s.session().mode_spec().team_size;
    std::string   typed = now == 0 ? std::string() : std::to_string(now);
    const bool    changed = text_field(kit::label("Players in a team"), typed, "The game's own");
    item_tooltip("game.team_size");
    if (!changed) return;
    u32         size = 0;
    const char* end = typed.data() + typed.size();
    const auto  read = std::from_chars(typed.data(), end, size);
    if (!typed.empty() && (read.ec != std::errc() || read.ptr != end || size == 0 || size > kMost))
        return refuse_field("Type a number from 1 to " + std::to_string(kMost) + ", or leave it empty.");
    model::mode::ModeSpec next = s.session().mode_spec();
    next.team_size = size;
    change(s, "Change Players in a team", [&] { return s.controller.set_mode(std::move(next), std::nullopt, "Change Players in a team"); });
}

void draw_main_rules(Shell& s, const gm::GamemodeView& v) {
    const bool own_rules = v.mode.kind == model::mode::ModeKind::Custom;
    if (own_rules) draw_mode_values(s);
    // A mode that ends the round on a clock of its own shows that one only.
    if (own_rules && std::ranges::any_of(v.mode.settings, [](const model::mode::ModeSetting& m) { return m.kind == model::rules::Kind::Real; })) return;
    if (own_rules) draw_points_to_win(s);
    if (v.mode.family == "social") return dim_text("A social map has no score and no clock.");
    const model::rules::File        file = v.mode.family == "combat" ? model::rules::File::MapSettings : model::rules::File::ArenaRules;
    const std::vector<ui::RuleRow>* rows = ui::level_rule_rows(s.controller, file);
    if (rows == nullptr) return dim_text("This map uses the game's own score and time.");
    for (const ui::RuleRow& row : *rows) {
        if ((own_rules ? ends_own_match(row) : is_main_rule(row)) && ui::rules_field_row(s.controller, *row.field, row.path, true)) break;   // the edit replaced `rows`
    }
}

void choose_other_kind(Shell& s, const gm::GamemodeView& v) {
    ChooseSpec               spec{.title = "Pick a kind of game", .empty = "This kind of map has no ready-made rules."};
    std::vector<std::string> keys;
    for (const gm::ModeOffer& o : v.offers) {
        if (!o.available) continue;
        spec.rows.push_back({keys.size(), o.title, o.sentence, ICON_LC_TROPHY});
        keys.push_back(o.key);
    }
    spec.on_pick = [keys = std::move(keys)](Shell& shell, u64 key) { choose_ready_mode(shell, keys[static_cast<std::size_t>(key)]); };
    choose(s, std::move(spec));
}

// The ready-made kinds this map can play, two in a row, the current one marked.
void draw_kinds(Shell& s, const gm::GamemodeView& v) {
    struct KindTile { std::string key, title, sentence, why_not; };
    static std::string           made_for = "?";
    static std::vector<KindTile> tiles;
    if (made_for != v.mode.family) {
        made_for = v.mode.family;
        tiles = {{"", "The game's own", "The rules of the original game, unchanged.", ""}};
        const gm::Intents* intents = gm::mode_intents();
        const gm::Presets* presets = gm::mode_presets();
        if (intents != nullptr && presets != nullptr) {
            for (const gm::Intent& intent : intents->rows) {
                for (const gm::IntentOffer& o : intent.offers) {
                    if (o.family != made_for || o.preset.empty()) continue;
                    if (const gm::Preset* p = presets->find(o.preset)) tiles.push_back({o.preset, p->title, p->sentence, ""});
                }
            }
            // The kinds only another sort of map can play, greyed at the end with the reason.
            for (const gm::Preset& p : presets->rows) {
                std::string no = gm::ready_refusal(p, made_for);
                if (!no.empty() && std::ranges::find(tiles, p.title, &KindTile::title) == tiles.end()) tiles.push_back({p.key, p.title, p.sentence, std::move(no)});
            }
        }
    }
    const std::string current = v.mode.kind == model::mode::ModeKind::Custom ? v.current_offer : std::string();
    std::optional<std::string> picked;
    for (std::size_t i = 0; i < tiles.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        if (i % 2 == 1) kit::SameLineIfFits(kit::ButtonWidth(tiles[i].title.c_str()));
        const bool own = v.mode.kind == model::mode::ModeKind::Custom || !tiles[i].key.empty();
        const bool on = tiles[i].key == current && (own == (v.mode.kind == model::mode::ModeKind::Custom));
        kit::BeginDisabled(!tiles[i].why_not.empty(), "why.mode.offer_unavailable");
        if (kit::Button(ui::shown_text(tiles[i].title.c_str()), on ? kit::Kind::Primary : kit::Kind::Secondary) && !on) picked = tiles[i].key;
        kit::EndDisabled();
        hover(tiles[i].why_not.empty() ? tiles[i].sentence : tiles[i].why_not);
        ImGui::PopID();
    }
    if (kit::Button("More kinds...", kit::Kind::Tertiary, kit::Size::Sm)) choose_other_kind(s, v);
    if (!picked) return;
    if (picked->empty()) report(gm::reset_to_stock(s.controller, s.session().graphs().get()), "");
    else choose_ready_mode(s, *picked);
}

const PanelRegistration kGamemodePage{{
    .id = "Gamemode",
    .title = "Game",
    .icon = ICON_LC_TROPHY,
    .slot = DockSlot::Right,
    .order = 2,
    .body = draw_gamemode_page,
}};

// The choice that waits for the game's screens to be read.
struct WaitingMode {
    std::string key;
    u64         generation{};
    bool        discard_edits{}, replace_own{};
    double      since{ImGui::GetTime()};
    bool        said{};   // that it takes long
};
std::optional<WaitingMode> g_waiting_mode;
constexpr double           kLongWait = 15;   // seconds

void stop_waiting(Shell&) {
    if (!g_waiting_mode) return;
    g_waiting_mode.reset();
    g_flash = "Cancelled. The game mode stays as it was.";
}

// What the last choice on the page did, or what it still waits for.
void draw_note(Shell& s) {
    if (!g_flash.empty()) kit::TextWrapped(kit::format("%s", g_flash.c_str()));
    if (g_waiting_mode && g_waiting_mode->said && kit::Button("Cancel", kit::Kind::Secondary, kit::Size::Sm)) stop_waiting(s);
}

// An undo or another map takes away what the note speaks of.
void drop_old_note(Shell& s) {
    static std::size_t steps = 0;
    static u64         map = 0;
    const std::size_t  steps_now = s.session().history_size();
    const u64          map_now = s.session().generation();
    const bool         undone = steps_now < std::exchange(steps, steps_now);
    const bool         other_map = map_now != std::exchange(map, map_now);
    if ((undone || other_map) && !g_waiting_mode) {
        drop_message(g_flash);
        g_flash.clear();
    }
}

void draw_server_rules(Shell& s) {
    static constexpr ui::UserText kRunBy[] = {"Automatic", "The map's scripts", "The server's own"};
    const std::optional<bool>     chosen = s.session().mode_spec().server_rules;
    const int                     before = !chosen ? 0 : *chosen ? 2 : 1;
    int                           now = before;
    if (choice_field(kit::label("Match rules on a server"), kRunBy, before, now)) {
        model::mode::ModeSpec next = s.session().mode_spec();
        next.server_rules.reset();
        if (now != 0) next.server_rules = now == 2;
        change(s, "Match rules on a server", [&] { return s.controller.set_mode(std::move(next), std::nullopt, "Match rules on a server"); });
    }
    dim_text("Automatic: your map's scripts run the match when they replace the game's rules, when there are several discs, and in payload. Otherwise the server's rules run it, with your values.");
    dim_text("By the server's own rules, nobody can take the disc before the launch of a public match. By your scripts, players can take it until a script locks it.");
    dim_text("Counts for the file for game servers. Export again after a change.");
}

}  // namespace

void poll_ready_mode(Shell& s) {
    drop_old_note(s);
    if (!g_waiting_mode) return;
    if (!s.session().is_open() || s.session().generation() != g_waiting_mode->generation) return g_waiting_mode.reset();
    if (!gm::ready_mode_screen_loaded(s.controller)) {
        if (g_waiting_mode->said || ImGui::GetTime() - g_waiting_mode->since < kLongWait) return;
        g_waiting_mode->said = true;
        g_flash = "The screen for this game mode is still loading. The mode is set up by itself as soon as it's there.";
        return message(s, g_flash, "Cancel", stop_waiting);
    }
    const WaitingMode mode = *std::exchange(g_waiting_mode, std::nullopt);
    const Status done = gm::use_ready_mode(s.controller, s.session().graphs().get(), mode.key,
                                           {.discard_edits = mode.discard_edits, .replace_own = mode.replace_own});
    offer_discard(s, done, mode.key);
    report(done, "Ready to play. Move what was placed where you want it.");
    // What was placed is picked now, so Details shows that and not this page.
    if (done.ok() && !s.controller.selection().actors().empty()) message(s, g_flash);
    log(s, done.ok() ? LogLevel::Info : LogLevel::Warning, g_flash);
}

void choose_ready_mode(Shell& s, std::string key, bool discard_edits, bool replace_own) {
    if (!s.session().is_open()) return;
    g_waiting_mode = WaitingMode{std::move(key), s.session().generation(), discard_edits, replace_own};
    g_flash = "Setting the mode up...";
    poll_ready_mode(s);
}

void draw_game_mode_section(Shell& s) {
    if (!s.session().is_open()) return dim_text("Open a map first.");
    draw_kinds(s, view(s));
    draw_discard_offer(s);
    draw_note(s);
    draw_main_rules(s, view(s));
    draw_team_size(s);
    const gm::GamemodeView& v = view(s);   // read again: the rows above may have edited the map
    for (const game_hub::Step step : {game_hub::Pick, game_hub::Basics, game_hub::ScoreTime, game_hub::FlowUi, game_hub::Logic, game_hub::ToCheck}) draw_step_issues(s, v, step);
    if (kit::TreeNode(kit::label("All score and time rules"))) {
        draw_match_flow(s, view(s), false);
        ImGui::TreePop();
    }
    if (kit::TreeNode(kit::label("Messages and extra logic"))) {
        draw_rule_parts(s, view(s));
        draw_display(s, view(s));
        draw_own_values(s);
        draw_logic(s, view(s));
        draw_who_runs_where(s, view(s));
        ImGui::TreePop();
    }
    if (kit::TreeNode(kit::label("Name and kind of map"))) {
        // An own mode names what the game runs it as, unless the map itself does: that one counts.
        const bool by_mode = view(s).mode.kind == model::mode::ModeKind::Custom && s.session().gametype().empty();
        draw_mode(s, px(96), !by_mode);
        if (by_mode) draw_gametype(s, view(s));
        draw_mode_kind(s, px(96), false);
        ImGui::TreePop();
    }
    if (kit::TreeNode(kit::label("Advanced"))) {
        draw_server_rules(s);
        ImGui::TreePop();
    }
}

std::string game_mode_answer(Shell& s) {
    if (!s.session().is_open()) return {};
    const model::mode::ModeSpec mode = s.controller.mode();   // not the page's view: the cost line asks every frame
    if (mode.kind != model::mode::ModeKind::Custom) {
        const std::string name(rules_preset(s).label);
        return mode.kind == model::mode::ModeKind::Stock ? name : name + ", changed";
    }
    for (const model::mode::ModeSetting& setting : mode.settings) {
        if (setting.key == "target_score") return "First to " + (setting.value_literal.empty() ? setting.default_literal : setting.value_literal);
    }
    if (const gm::ModeOffer* offer = gm::started_from(s.controller, mode)) {
        const std::optional<int> points = gm::points_to_win(mode);
        return points ? offer->title + ", first to " + std::to_string(*points) : offer->title;
    }
    const bool named_by_editor = mode.name == "custom_" + mode.family || mode.name == "custom_mode";
    return named_by_editor ? std::string("Your own rules") : mode.name;
}

void draw_team_findings(Shell& s) {
    draw_step_issues(s, view(s), game_hub::TeamsSpawns);
    draw_step_issues(s, view(s), game_hub::Goals);
}

void focus_game_step(std::size_t step) {
    g_focus = static_cast<int>(std::min(step, game_hub::kStepCount - 1));
    g_scroll = g_focus;
    show_panel("Gamemode");
}

void save_two_player_sheet(Shell& s) {
    g_flash = write_two_player_sheet(s, view(s));
    log(s, LogLevel::Info, g_flash);
}

void draw_gamemode_summary(Shell& s) {
    kit::SubHeading("Gamemode");
    const gm::GamemodeView& v = view(s);
    const gm::ModeOffer* picked = current_offer(v);
    if (picked != nullptr) kit::Text(kit::format("Started from: %s", picked->title.c_str()));
    if (!v.parts.empty()) kit::Text(kit::format("%zu part(s)", v.parts.size()));
    if (!v.win.empty()) kit::TextWrapped(kit::format("Who wins: %s", v.win.c_str()));
    draw_complete_line(v);
    if (kit::Button(ICON_LC_TROPHY "  Open the Gamemode page")) show_panel("Gamemode");
}

}  // namespace echo::shell
