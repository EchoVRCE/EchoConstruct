#include "zone_actions_card.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <imgui.h>

#include <ui/audio_parts.hpp>
#include <ui/box_select.hpp>
#include <ui/controller.hpp>
#include <ui/gamemode_screen.hpp>
#include <ui/object_names.hpp>
#include <ui/session.hpp>
#include <ui/shell_layout.hpp>
#include <ui/transform_gesture.hpp>
#include <ui/zone_actions.hpp>

#include "commands.hpp"
#include "frame_hooks.hpp"
#include "graph_page.hpp"
#include "panels.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "viewport_tool_hooks.hpp"

namespace echo::shell {
namespace {

namespace zones = ui::zones;
using zones::Action;
using zones::Does;
using zones::When;
using zones::Wired;

constexpr std::size_t kMessageLength = 64;
constexpr f32         kFeetAboveFloor = 1.f;   // a player's middle, so they don't arrive inside the floor

// Where a choice goes: a new one, or in place of `old`.
struct Slot {
    ActorId              zone{};
    When                 when{};
    std::optional<Wired> old;
};

struct Offer {
    Does        does;
    bool        orange;
    const char* icon;
    const char* name;
    const char* where;
};
constexpr Offer kOffers[] = {
    {Does::Show, false, ICON_LC_EYE, "Show an object", "it stays hidden until then"},
    {Does::Hide, false, ICON_LC_EYE_OFF, "Hide an object", ""},
    {Does::OpenDoor, false, ICON_LC_DOOR_OPEN, "Open a door", "any object slides up, and back down afterwards"},
    {Does::PlaySound, false, ICON_LC_VOLUME_2, "Play a sound", ""},
    {Does::Message, false, ICON_LC_MESSAGE_SQUARE, "Show a message", "on a screen in your map"},
    {Does::Point, false, ICON_LC_TROPHY, "Give blue a point", "counts in the Zone points mode"},
    {Does::Point, true, ICON_LC_TROPHY, "Give orange a point", "counts in the Zone points mode"},
    {Does::Teleport, false, ICON_LC_MAP_PIN, "Teleport the player", "you click the spot"},
    {Does::OwnScript, false, ICON_LC_WORKFLOW, "Start my own script", "opens it with the first step in place"},
};
const Offer& offer_of(const Action& action) {
    return *std::ranges::find_if(kOffers, [&](const Offer& o) { return o.does == action.does && o.orange == action.orange; });
}

template <class Answer>
void say_why(Shell& s, const Answer& answer) {
    const auto found = answer.diagnostics();
    message(s, found.empty() ? "That did not work." : found.front().message);
}

f32 height_of(const Shell& s, ActorId object) {
    const std::optional<Aabb> box = s.renderer ? ui::actor_bounds(s.renderer->live_scene(), object) : std::nullopt;
    return box ? std::max(box->hi.y - box->lo.y, 0.5f) : 3.f;
}

void put(Shell& s, const Slot& slot, const Action& action) {
    const f32                 lift = action.object ? height_of(s, *action.object) : 0.f;
    const Result<std::string> made = slot.old ? zones::change_action(s.controller, slot.zone, slot.when, *slot.old, action, lift)
                                              : zones::add_action(s.controller, slot.zone, slot.when, action, lift);
    if (!made.has_value()) return say_why(s, made);
    s.controller.select(std::span<const ActorId>(&slot.zone, 1), ui::SelectMode::Replace);
    if (action.does == Does::OwnScript) open_script_page(s, made.value());
}

// ---- Picking what it works on

// The user's own objects first: their names start with the map's.
std::vector<ChooseRow> object_rows(Shell& s, const Slot& slot, Does does) {
    struct Named {
        bool        own;
        std::string name;
        ActorId     id;
    };
    std::vector<Named> named;
    const std::string  prefix = s.session().export_map_name() + "/";
    for (const model::Actor& actor : s.controller.document().actors) {
        if (actor.id == slot.zone) continue;
        const bool fits = does == Does::Message ? !ui::gamemode::screen_text_elements(s.controller.document(), actor).empty()
                                                : zones::object_refusal(s.controller, actor.id, does).ok();
        if (fits) named.push_back({actor.name.starts_with(prefix), ui::shown_object_name(actor), actor.id});
    }
    std::ranges::sort(named, [](const Named& a, const Named& b) { return a.own != b.own ? a.own : ui::natural_less(a.name, b.name); });
    std::vector<ChooseRow> rows;
    for (Named& n : named) rows.push_back({static_cast<u32>(n.id), std::move(n.name), n.own ? "yours" : "", does == Does::Message ? ICON_LC_MONITOR : ICON_LC_BOX});
    return rows;
}

void choose_object(Shell& s, const Slot& slot, Does does) {
    ChooseSpec spec{.title = does == Does::Show ? "Which object appears?" : does == Does::Hide ? "Which object disappears?" : does == Does::OpenDoor ? "Which object is the door?" : "On which screen?"};
    spec.empty = does == Does::Message ? "Your map has no screen with text. Drag one in from the Library, under Screens."
                                       : "Your map has no object for this yet. Drag one in from the Library.";
    spec.rows = object_rows(s, slot, does);
    spec.on_pick = [slot, does](Shell& shell, u64 key) {
        Action action{.does = does, .object = static_cast<ActorId>(static_cast<u32>(key))};
        if (does == Does::Message) {
            const model::Actor* screen = model::find_actor(shell.controller.document(), *action.object);
            if (screen == nullptr) return;
            const auto texts = ui::gamemode::screen_text_elements(shell.controller.document(), *screen);
            if (texts.empty()) return;
            action.component = texts.front().component;
            action.element = texts.front().element;
            action.text = slot.old && !slot.old->action.text.empty() ? slot.old->action.text : "Hello!";
        }
        put(shell, slot, action);
    };
    choose(s, std::move(spec));
}

void choose_sound(Shell& s, const Slot& slot) {
    const std::shared_ptr<const ui::SoundEventCatalog> catalog = ui::sound_events();
    std::vector<const ui::SoundEvent*>                 found;
    catalog->search("", found);
    ChooseSpec spec{.title = "Which sound?"};
    if (found.empty()) spec.empty = ui::sound_events_unavailable();
    for (const ui::SoundEvent* e : found) spec.rows.push_back({e->id, e->label.empty() ? e->name : e->label, e->bank, ICON_LC_VOLUME_2});
    spec.on_pick = [slot](Shell& shell, u64 key) { put(shell, slot, {.does = Does::PlaySound, .sound = static_cast<u32>(key)}); };
    choose(s, std::move(spec));
}

std::optional<Slot> g_teleport;   // set while the user picks where players land

void start(Shell& s, const Slot& slot, const Offer& offer) {
    switch (offer.does) {
    case Does::Show:
    case Does::Hide:
    case Does::OpenDoor:
    case Does::Message: return choose_object(s, slot, offer.does);
    case Does::PlaySound: return choose_sound(s, slot);
    case Does::Teleport: g_teleport = slot; return;
    case Does::Point:
    case Does::OwnScript: return put(s, slot, {.does = offer.does, .orange = offer.orange});
    }
}

void choose_action(Shell& s, const Slot& slot) {
    ChooseSpec spec{.title = slot.when == When::Enter ? "When a player enters" : "When a player leaves"};
    for (const Offer& offer : kOffers) spec.rows.push_back({static_cast<u64>(&offer - kOffers), offer.name, offer.where, offer.icon});
    spec.on_pick = [slot](Shell& shell, u64 key) { start(shell, slot, kOffers[key]); };
    choose(s, std::move(spec));
}

bool picking_spot(const Shell&) { return g_teleport.has_value(); }

void pick_spot(Shell& s, ImVec2 origin, ImVec2 image, bool, bool clicked) {
    if (ImGui::IsKeyPressed(ImGuiKey_Escape) || model::find_actor(s.controller.document(), g_teleport->zone) == nullptr) {
        g_teleport.reset();
        return;
    }
    kit::AddText(ImGui::GetForegroundDrawList(), ImVec2(origin.x + 12.f, origin.y + 12.f), tok::text, "Click where the player comes out. Esc cancels.");
    if (!clicked || image.x <= 0.f || image.y <= 0.f) return;
    const ImVec2 mouse = ImGui::GetMousePos();
    const ImVec2 pixel((mouse.x - origin.x) * static_cast<f32>(s.viewport.texture_width) / image.x,
                       (mouse.y - origin.y) * static_cast<f32>(s.viewport.texture_height) / image.y);
    const std::optional<ui::SurfaceHit> hit = viewport_hit_at(s, pixel);
    if (!hit) return message(s, "That is the sky. Click a floor or a wall.");
    const Slot slot = *std::exchange(g_teleport, std::nullopt);
    put(s, slot, {.does = Does::Teleport, .to = {hit->point.x, hit->point.y + kFeetAboveFloor, hit->point.z}});
}

const ViewportToolRegistration kPickSpot{ViewportTool{"zone_teleport", &picking_spot, &pick_spot}};

// ---- The rows

std::string sentence(Shell& s, const Wired& wired) {
    const Action& a = wired.action;
    const auto    object = [&] {
        const model::Actor* actor = a.object ? model::find_actor(s.controller.document(), *a.object) : nullptr;
        return actor != nullptr ? ui::shown_object_name(*actor) : std::string();
    };
    switch (a.does) {
    case Does::Show: return "Show " + object();
    case Does::Hide: return "Hide " + object();
    case Does::OpenDoor: return "Open " + object();
    case Does::PlaySound: return "Play " + ui::sound_event_name(*ui::sound_events(), a.sound);
    case Does::Message: return "Message on " + object();
    case Does::Point: return a.orange ? "Give orange a point" : "Give blue a point";
    case Does::Teleport: {
        char text[64];
        std::snprintf(text, sizeof text, "Teleport the player to %.0f, %.0f, %.0f", a.to.x, a.to.y, a.to.z);
        return text;
    }
    case Does::OwnScript: return "Start the script " + wired.graph;
    }
    return {};
}

bool lost_its_object(const Action& a) {
    return !a.object && (a.does == Does::Show || a.does == Does::Hide || a.does == Does::OpenDoor || a.does == Does::Message);
}

// Written when the box is left, so typing is one undo step.
void draw_message_text(Shell& s, const Slot& slot, const Action& action) {
    static std::array<char, kMessageLength> typed{};
    static ImGuiID                          editing = 0;
    const ImGuiID                           id = ImGui::GetID("##text");
    std::array<char, kMessageLength>        shown{};
    std::snprintf(shown.data(), shown.size(), "%s", action.text.c_str());
    std::array<char, kMessageLength>& held = editing == id ? typed : shown;
    ImGui::SetNextItemWidth(-1.f);
    kit::InputText(kit::label("##text"),held.data(), held.size());
    if (ImGui::IsItemActivated()) {
        editing = id;
        typed = held;
    }
    if (!ImGui::IsItemDeactivated()) return;
    const bool changed = ImGui::IsItemDeactivatedAfterEdit() && action.text != held.data();
    Action     next = action;
    next.text = held.data();
    editing = 0;
    if (changed) put(s, slot, next);
}

// True when a click changed the map, which ends this frame's list.
bool draw_row(Shell& s, const Slot& slot, const Wired& wired) {
    const Offer&      offer = offer_of(wired.action);
    const std::string text = std::string(offer.icon) + "  " + sentence(s, wired);
    const bool        lost = lost_its_object(wired.action);
    const Slot        here{slot.zone, slot.when, wired};
    if (lost) {
        kit::BeginBanner(kit::Tone::Warn, "The object this used was deleted. Pick another one, or remove this.");
        kit::EndBanner();
    } else {
        kit::TextWrapped(ui::shown_text(text.c_str()));
    }
    if (wired.action.does == Does::Message && !lost) draw_message_text(s, here, wired.action);
    if (wired.action.does == Does::OwnScript) {
        if (kit::Button("Open", kit::Kind::Secondary, kit::Size::Sm)) {
            open_script_page(s, wired.graph);
            return true;
        }
    } else if (wired.action.does != Does::Point) {
        if (kit::Button("Change", kit::Kind::Secondary, kit::Size::Sm)) {
            start(s, here, offer);
            return true;
        }
    }
    if (wired.action.does != Does::Point) ImGui::SameLine();
    if (!kit::Button("Remove", kit::Kind::Tertiary, kit::Size::Sm)) return false;
    if (const Status removed = zones::remove_action(s.controller, slot.zone, slot.when, wired); !removed.ok()) say_why(s, removed);
    return true;
}

struct Shown {
    ActorId            zone{};
    u64                generation{~u64{0}}, revision{};
    std::vector<Wired> rows[2];
};

const Shown& rows_of(Shell& s, ActorId zone) {
    static Shown               shown;
    const ui::EditorController& c = s.controller;
    if (shown.zone != zone || shown.generation != c.document_generation() || shown.revision != c.edit_revision()) {
        shown = {zone, c.document_generation(), c.edit_revision(), {zones::wired_actions(c, zone, When::Enter), zones::wired_actions(c, zone, When::Leave)}};
    }
    return shown;
}

}  // namespace

void draw_zone_actions(Shell& s, const model::Actor& zone, bool locked) {
    const ActorId id = zone.id;
    const Shown   shown = rows_of(s, id);   // a copy: a click below changes the map and the list with it
    kit::BeginDisabled(locked, "why.object.locked");
    for (const When when : {When::Enter, When::Leave}) {
        const Slot slot{id, when, std::nullopt};
        ImGui::PushID(static_cast<int>(when));
        kit::SubHeading(when == When::Enter ? "When a player enters" : "When a player leaves");
        const std::vector<Wired>& rows = shown.rows[static_cast<std::size_t>(when)];
        bool                      changed = false;
        for (std::size_t i = 0; i < rows.size() && !changed; ++i) {
            ImGui::PushID(static_cast<int>(i));
            changed = draw_row(s, slot, rows[i]);
            ImGui::PopID();
        }
        if (!changed && kit::Button(ui::shown_text(rows.empty() ? ICON_LC_PLUS "  Pick what happens" : ICON_LC_PLUS "  Add another"), kit::Kind::Secondary, kit::Size::Sm))
            choose_action(s, slot);
        ImGui::PopID();
        if (changed) break;
    }
    kit::EndDisabled();
}

}  // namespace echo::shell
