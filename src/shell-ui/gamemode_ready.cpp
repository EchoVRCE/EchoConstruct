#include <ui/gamemode_ready.hpp>

#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/ui_canvas_add.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/document-model/ui_canvas_edits.hpp>
#include <echo/persistence/canvas_edits.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <ui/controller.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/gamemode_display.hpp>
#include <ui/gamemode_screen.hpp>
#include <ui/gamemode_view.hpp>
#include <ui/handle_math.hpp>
#include <ui/preflight.hpp>
#include <ui/screen_edits.hpp>
#include <ui/screen_kinds.hpp>
#include <ui/script_export.hpp>
#include <ui/volume_kinds.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <numbers>
#include <utility>
#include <vector>

namespace echo::ui::gamemode {

namespace {

namespace md = model::mode;
namespace gp = model::gameplay;
namespace se = screen_edits;

constexpr Vec3 kZoneHalf{2.f, 2.f, 2.f};
constexpr f32  kZoneDistance = 10.f;   // from the middle
constexpr f32  kSignBehind = 1.f;      // from the zone's far side
constexpr f32  kBoardAside = 9.f, kBoardUp = 3.f;

// The first text of a screen this file made: how the next choice finds it again.
constexpr std::string_view kBoardMark = "ready_board", kSignMark = "ready_sign";

struct TeamZone {
    std::string_view event, exit_event, label, sign;
    u32              rgba;
};
constexpr std::array kTeamZones{TeamZone{"blue_zone_in", "blue_zone_out", "Blue zone", "BLUE ZONE", kBlueRgba},
                                TeamZone{"orange_zone_in", "orange_zone_out", "Orange zone", "ORANGE ZONE", kOrangeRgba}};

Diagnostic refusal(std::string code, std::string message) { return {Severity::Blocking, std::move(code), std::move(message), {}, {}}; }
Diagnostic info(std::string message) { return {Severity::Info, "GM.READY.LEFT_OUT", std::move(message), {}, {}}; }
Status     refuse(std::string code, std::string message) { return Status(std::vector{refusal(std::move(code), std::move(message))}); }

Vec3 plus(Vec3 a, Vec3 b, f32 times = 1.f) { return {a.x + b.x * times, a.y + b.y * times, a.z + b.z * times}; }

// Where a match happens: its middle, and the level direction from blue's side to orange's.
struct Field {
    Vec3 middle{};
    Vec3 to_orange{0.f, 0.f, 1.f};
};

Field field_of(const model::Document& doc) {
    const gp::Gameplay play = gp::read_gameplay(doc);
    std::array<Vec3, 2> sum{};
    std::array<f32, 2>  count{};
    const auto add = [&](std::optional<gp::Team> team, ActorId id) {
        const model::Actor* actor = model::find_actor(doc, id);
        if (actor == nullptr || (team != gp::Team::Blue && team != gp::Team::Orange)) return;
        const std::size_t side = team == gp::Team::Orange;
        sum[side] = plus(sum[side], actor->transform.pos);
        ++count[side];
    };
    for (const gp::Goal& g : play.goals) add(g.team, g.actor);
    if (count[0] == 0 || count[1] == 0) {
        sum = {};
        count = {};
        for (const gp::Spawn& s : play.spawns) add(s.team, s.actor);
    }
    Field field;
    if (count[0] == 0 || count[1] == 0) return field;
    const Vec3 blue = plus({}, sum[0], 1.f / count[0]), orange = plus({}, sum[1], 1.f / count[1]);
    field.middle = {(blue.x + orange.x) / 2, (blue.y + orange.y) / 2, (blue.z + orange.z) / 2};
    const f32 dx = orange.x - blue.x, dz = orange.z - blue.z, length = std::hypot(dx, dz);
    if (length > 1.f) field.to_orange = {dx / length, 0.f, dz / length};
    return field;
}

// The offered size nearest to twice as wide as high. The default is the widest there is: a strip nobody can read from afar.
std::string board_shape() {
    const se::ScreenShape* best = nullptr;
    const auto off = [](const se::ScreenShape& s) { return std::abs(std::log2(static_cast<f32>(s.px_w) / static_cast<f32>(s.px_h)) - 1.f); };
    for (const se::ScreenShape& s : se::shapes())
        if (s.px_w != 0 && s.px_h != 0 && se::shape_offered(s) && (best == nullptr || off(s) < off(*best))) best = &s;
    return best == nullptr ? std::string() : best->key;
}

// Whether an earlier choice put its board at `right` with the back to the players, as editors up to 24 December 2026 did.
// A board the user moved or turned is his.
bool shows_its_back(const Trs& board, const Trs& right) {
    constexpr f32 kPlaced = 3.f;   // a board's own origin can sit at any of its corners
    const Vec3 now = inspect::rotate(board.rot, {0.f, 0.f, 1.f}), wanted = inspect::rotate(right.rot, {0.f, 0.f, 1.f});
    const Vec3 off = plus(board.pos, right.pos, -1.f);
    return now.x * wanted.x + now.y * wanted.y + now.z * wanted.z < -0.999f && std::hypot(off.x, off.y, off.z) < kPlaced;
}

// A text in the middle of its box, sized for the longest thing it will say.
se::ElementSpec text_in(std::array<f32, 4> box, std::string name, std::string text, std::string_view widest, u32 colour) {
    return {.kind = se::ElementKind::Text, .rect = box, .name = std::move(name), .text = std::move(text),
            .text_size = se::box_text_size(box[2] - box[0], box[3] - box[1], widest), .colour = colour};
}

std::optional<ActorId> added_actor(const model::Document& doc, std::span<const ActorId> before) {
    for (const model::Actor& a : doc.actors)
        if (!std::ranges::binary_search(before, a.id)) return a.id;
    return std::nullopt;
}
std::vector<ActorId> actor_ids(const model::Document& doc) {
    std::vector<ActorId> ids;
    ids.reserve(doc.actors.size());
    for (const model::Actor& a : doc.actors) ids.push_back(a.id);
    std::ranges::sort(ids);
    return ids;
}

std::optional<ActorId> zone_sending(const model::Document& doc, u64 event) {
    static const CsNameHash             system = codecs::system_of_type("CEventCRWin10");
    static const std::optional<FieldId> enter = codecs::record_field_id(system, "enterevent");
    if (!enter) return std::nullopt;
    for (const model::Actor& a : doc.actors) {
        for (const model::ComponentInstance& c : a.components) {
            if (c.system != system) continue;
            const auto field = std::ranges::find_if(c.fields, [&](const auto& f) { return f.first == *enter; });
            const Symbol64* sent = field == c.fields.end() ? nullptr : std::get_if<Symbol64>(&field->second.v);
            if (sent != nullptr && static_cast<u64>(*sent) == event) return a.id;
        }
    }
    return std::nullopt;
}

bool has_mark(const model::Document& doc, const model::Actor& actor, std::string_view mark) {
    const u64 shown = is_screen_actor(actor) ? persist::actor_shown_canvas(actor) : 0;
    return shown != 0 && model::find_canvas_edit(doc, shown, static_cast<u64>(rad_hash(mark)), codecs::kCanvasAddPath) != nullptr;
}

// What earlier choices placed on this map.
struct Earlier {
    std::array<std::optional<ActorId>, 2> zones;
    std::vector<ActorId>                  screens;
    std::optional<Trs>                    board;   // where its board stands
};
Earlier earlier_of(const EditorController& c) {
    Earlier out;
    const model::Document& doc = c.document();
    const std::string      map = c.session().export_map_name();
    for (std::size_t team = 0; team < kTeamZones.size(); ++team) {
        const auto key = keys::map_scoped(map, kTeamZones[team].event);
        if (key.has_value()) out.zones[team] = zone_sending(doc, static_cast<u64>(key.value().hash));
    }
    for (const model::Actor& a : doc.actors) {
        const bool board = has_mark(doc, a, kBoardMark);
        if (!board && !has_mark(doc, a, kSignMark)) continue;
        if (board) out.board = a.transform;
        out.screens.push_back(a.id);
    }
    return out;
}

const script::StarterParam* open_param(const script::StarterLibrary& lib, const md::ModePart& part, bool screen) {
    const script::Starter* pattern = lib.find_pattern(part.pattern);
    if (pattern == nullptr) return nullptr;
    for (const script::StarterParam& p : pattern->params) {
        if (screen ? !p.screen : !script::param_hears_event(*pattern, p)) continue;
        if (!p.fallback && std::ranges::find(part.args, p.name, &md::PartArg::name) == part.args.end()) return &p;
    }
    return nullptr;
}

void set_arg(md::ModePart& part, std::string_view name, foundation::KeyText literal) {
    const auto at = std::ranges::lower_bound(part.args, name, std::less<>{}, &md::PartArg::name);
    if (at != part.args.end() && at->name == name) at->literal = std::move(literal);
    else part.args.insert(at, {std::string(name), std::move(literal)});
}

std::size_t team_of(const md::ModePart& part) {
    const auto team = std::ranges::find(part.args, "team", &md::PartArg::name);
    return team != part.args.end() && team->literal == "orange";
}

// The one button a press mode can listen to: the selected one, else the only one on the map. An arena's launch tubes
// have ten buttons of their own, so there it has to be the selected one.
Result<u64> button_event(const EditorController& c, const script::GraphStore* store) {
    const script::EventRegistry events = mode_events(c.document(), store, c.session().export_map_name(), &c.session().project_events());
    std::vector<ActorId> buttons;
    u64                  event = 0;
    std::optional<u64> selected;
    for (const script::EventRef& e : events.all()) {
        for (const script::EventSource& s : e.sources) {
            if (s.kind != script::EventSourceKind::StockButton) continue;
            if (std::ranges::find(buttons, s.actor) == buttons.end()) buttons.push_back(s.actor);
            event = e.hash;
            if (std::ranges::find(c.selection().actors(), s.actor) != c.selection().actors().end()) selected = e.hash;
        }
    }
    if (selected) return *selected;
    if (buttons.size() == 1) return event;
    return std::vector{refusal("GM.READY.BUTTON", "Select the button that gives the points, then choose the mode again. The Library adds one: Button.")};
}

struct Placer {
    EditorController&    c;
    Field                field;
    std::string          label;
    std::vector<ActorId> placed;
    std::vector<std::pair<ActorId, std::string>> names;

    Result<ActorId> zone(const TeamZone& team, Vec3 at) {
        const Result<NamedEvent> enter = name_event(c, team.event), exit = name_event(c, team.exit_event);
        if (!enter.has_value()) return failed(enter);
        if (!exit.has_value()) return failed(exit);
        const volumes::VolumeKind* trigger = volumes::volume_kind("trigger");
        if (trigger == nullptr) return std::vector{refusal("GM.READY.ZONE", "The editor's list of zones is missing, so no zone can be placed.")};
        volumes::VolumeKind sized = *trigger;
        sized.half_size = kZoneHalf;
        Result<model::ComponentInstance> row = volumes::scratch_component(sized);
        if (!row.has_value()) return failed(row);
        for (const auto& [leaf, event] : {std::pair{"enterevent", enter.value().hash}, std::pair{"exitevent", exit.value().hash}}) {
            const std::optional<FieldId> id = codecs::record_field_id(row.value().system, leaf);
            const auto held = std::ranges::find_if(row.value().fields, [&](const auto& f) { return id && f.first == *id; });
            if (held == row.value().fields.end()) return std::vector{refusal("GM.READY.ZONE", "This build can't give a zone its events.")};
            held->second.v = Symbol64{event};
        }
        const std::vector<ActorId> before = actor_ids(c.document());
        Trs pose;
        pose.pos = at;
        if (Status done = c.add_event_volume(pose, std::move(row), team.event, label); !done.ok()) return failed(done);
        const std::optional<ActorId> made = added_actor(c.document(), before);
        if (!made) return std::vector{refusal("GM.READY.ZONE", "The zone was not added.")};
        note(*made, std::string(team.label));
        return *made;
    }

    // As fill_screen; a screen that can't be made leaves nothing behind.
    Result<ActorId> screen(const Trs& at, se::ScreenAt place, const std::string& name, const std::function<std::vector<se::ElementSpec>(f32 w, f32 h)>& texts) {
        const std::vector<ActorId> before = actor_ids(c.document());
        Result<ActorId> made = fill_screen(at, place, name, texts);
        if (made.ok()) return made;
        std::vector<ActorId> stray = actor_ids(c.document());
        std::erase_if(stray, [&](ActorId id) { return std::ranges::binary_search(before, id); });
        if (Status gone = c.delete_actors(stray); !gone.ok()) return failed(gone);
        return made;
    }

    // A blank screen holding `texts`, whose first name is its mark. The texts sit in the middle of their boxes.
    Result<ActorId> fill_screen(const Trs& at, se::ScreenAt place, const std::string& name, const std::function<std::vector<se::ElementSpec>(f32 w, f32 h)>& texts) {
        se::NewScreen wanted = se::add_menu_screen(at);
        wanted.shape = board_shape();
        wanted.place = place;
        const Result<ActorId> made = se::new_screen(c, wanted);
        if (!made.ok()) return made;
        const std::optional<ScreenCanvas> row = row_of(made.value());
        if (!row || !row->view) return std::vector{refusal("GM.READY.SCREEN", "The new screen's page could not be read.")};
        const std::vector<se::ElementSpec> specs = texts(static_cast<f32>(row->view->doc.px_w), static_cast<f32>(row->view->doc.px_h));
        if (const Result<se::Added> added = se::add(c, made.value(), row->row, specs, label); !added.ok()) return failed(added);
        for (const se::ElementSpec& spec : specs) {
            const u64 element = static_cast<u64>(rad_hash(spec.name));
            const std::optional<ScreenCanvas> now = row_of(made.value());
            if (!now || !now->view) break;
            const auto text = std::ranges::find(now->view->doc.elements, element, &codecs::CanvasElement::name_sym);
            std::optional<se::TextStyle> style = text == now->view->doc.elements.end() ? std::nullopt : se::text_style(now->view->doc, *text);
            if (!style) continue;
            style->align_x = style->align_y = 0.5f;
            if (Status styled = se::set_text_style(c, made.value(), now->row, element, *style); !styled.ok()) return failed(styled);
        }
        note(made.value(), name);
        return made;
    }

    std::optional<ScreenCanvas> row_of(ActorId id) const {
        const model::Actor* actor = model::find_actor(c.document(), id);
        return actor == nullptr ? std::nullopt : screen_canvas_row(c.document(), *actor);
    }

    void note(ActorId id, std::string name) {
        placed.push_back(id);
        names.emplace_back(id, std::move(name));
    }

    template <class R> static std::vector<Diagnostic> failed(const R& r) { return {r.diagnostics().begin(), r.diagnostics().end()}; }
};

// Every part that waits for an event hears its team's zone (or the button), and a new zone gets a sign.
Status connect_events(Placer& place, const Preset& preset, const script::GraphStore* store, const script::StarterLibrary& lib,
                      const Earlier& earlier, std::vector<md::ModePart>& parts, Status& notes) {
    std::array<std::optional<std::string>, 2> team_event;
    std::optional<std::string>                button;
    for (md::ModePart& part : parts) {
        const script::StarterParam* waits = open_param(lib, part, false);
        if (waits == nullptr) continue;
        if (preset.button) {
            if (!button) {
                const Result<u64> found = button_event(place.c, store);
                if (!found.has_value()) return Status(Placer::failed(found));
                button = foundation::key_spelling(foundation::HexKey(found.value(), foundation::k0xHex16));
            }
            set_arg(part, waits->name, *button);
            continue;
        }
        const std::size_t team = team_of(part);
        if (!team_event[team]) {
            const TeamZone& zone = kTeamZones[team];
            // As with goals, a team scores on the other team's side.
            const Vec3 out = plus({}, place.field.to_orange, team == 0 ? 1.f : -1.f);
            Vec3       at = plus(place.field.middle, out, kZoneDistance);
            if (earlier.zones[team]) {
                place.placed.push_back(*earlier.zones[team]);
                at = model::find_actor(place.c.document(), *earlier.zones[team])->transform.pos;
            } else if (const Result<ActorId> made = place.zone(zone, at); !made.has_value()) {
                return Status(Placer::failed(made));
            }
            const Trs stands = se::screen_facing(plus(at, out, kZoneHalf.z + kSignBehind), plus({}, out, -1.f));
            const Result<ActorId> sign = place.screen(stands, se::ScreenAt::Middle, std::string(zone.label) + " sign", [&](f32 w, f32 h) {
                return std::vector{text_in({0, 0, w, h}, std::string(kSignMark), std::string(zone.sign), zone.sign, zone.rgba)};
            });
            if (!sign.ok()) notes.add(info(std::string(zone.label) + " has no sign: " + sign.diagnostics().front().message));
            const Result<NamedEvent> event = name_event(place.c, zone.event);
            if (!event.has_value()) return Status(Placer::failed(event));
            team_event[team] = event.value().name;
        }
        set_arg(part, waits->name, *team_event[team]);
    }
    return {};
}

// One screen for everything the mode shows: its title, then the rows of scoreboard_plan.
Status connect_screen(Placer& place, const Preset& preset, const Earlier& earlier, md::ModeSpec& spec) {
    const Vec3 aside{-place.field.to_orange.z, 0.f, place.field.to_orange.x};
    const Trs  right = se::screen_facing(plus(plus(place.field.middle, aside, kBoardAside), {0.f, kBoardUp, 0.f}), plus({}, aside, -1.f));
    const bool stays = earlier.board && !shows_its_back(*earlier.board, right);
    std::vector<ScoreboardSlot> slots;
    const Result<ActorId> made = place.screen(stays ? *earlier.board : right, stays ? se::ScreenAt::Object : se::ScreenAt::Middle, "Scoreboard", [&](f32 w, f32 h) {
        const f32 title = h / 6;
        std::vector<se::ElementSpec> texts{text_in({0, 0, w, title}, std::string(kBoardMark), preset.title, preset.title, 0xffffffffu)};
        slots = scoreboard_plan(spec, w, h - title);
        for (const ScoreboardSlot& s : slots) texts.push_back(text_in({s.x, s.y + title, s.x + s.w, s.y + s.h + title}, s.element, s.label, s.widest, s.rgba));
        return texts;
    });
    if (!made.ok()) return Status(Placer::failed(made));
    const model::Actor*               actor = model::find_actor(place.c.document(), made.value());
    const std::optional<ScreenCanvas> row = place.row_of(made.value());
    if (actor == nullptr || !row) return refuse("GM.READY.SCREEN", "The new screen's page could not be read.");
    for (const ScoreboardSlot& s : slots) {
        const auto part = std::ranges::find(spec.parts, s.part_id, &md::ModePart::id);
        if (s.value && part != spec.parts.end()) set_arg(*part, s.arg, full_screen_literal(*actor, row->component.symbol, script::ScreenKey(s.element)));
    }
    return {};
}

// A ready mode plays by the game's own match; only the tubes and the Loadout podium are a matter of taste.
bool needed_by_match(const PreflightFinding& f) {
    return f.code == "VAL.DISC.MISSING" || (f.code.starts_with("VAL.MODE.") && f.code != "VAL.MODE.ARENA.TUBES" && f.code != "VAL.MODE.COMBAT.LOADOUT");
}

// The kits the map still lacks for this mode: a capture point, a payload cart, a goal somebody deleted. The combat
// checklist offers an objective to every map without one; only a mode played around one wants it.
Status bring_missing(EditorController& c, const script::GraphStore* store, Vec3 middle) {
    constexpr int kRounds = 4;   // one kit can fill several gaps, and a filled gap can show the next
    for (int round = 0; round < kRounds; ++round) {
        const std::vector<PreflightFinding> found = ui::preflight(c, store, PreflightIntent::Export, c.session().export_map_name(), {}, {});
        const auto missing = std::ranges::find_if(found, [&](const PreflightFinding& f) {
            if (f.fix == PreflightFix::RestoreKit) return f.severity == Severity::Blocking || needed_by_match(f) || (!c.mode().combat_mode.empty() && f.code.starts_with("VAL.COMBAT."));
            return f.code.starts_with("MODE.REQ.");
        });
        if (missing == found.end()) return {};
        // The objective comes first: the match's own kit brings the rules of a capture point where a map has none yet, and no
        // other objective can join those. An objective's kit is named after it: combat_payload, combat_capture_point.
        const std::string objective = c.mode().combat_mode;
        const bool        lacks_it = !objective.empty() && std::ranges::any_of(found, [](const PreflightFinding& f) {
            return f.code.starts_with("MODE.REQ.") || f.code == "VAL.COMBAT.NO_OBJECTIVE";
        });
        const Status added = missing->fix == PreflightFix::RestoreKit && !lacks_it ? apply_fix(c, *missing, middle)
                                                                                   : c.restore_from_kit("combat_" + objective, middle);
        if (!added.ok() && lacks_it && std::ranges::any_of(added.diagnostics(), [](const Diagnostic& d) { return d.code == "KIT.HOST_CLASH"; }))
            return refuse("GM.READY.OTHER_OBJECTIVE", "This map already has the rules of another kind of combat match, and the two can't share a map. Make a new map for \"" +
                                                          md::submode_label(objective) + "\", or keep this map's own kind.");
        if (!added.ok()) return added;
    }
    return {};
}

}  // namespace

std::string ready_refusal(const Preset& p, std::string_view map_family) {
    if (p.family == "*" || p.family == map_family) return {};
    if (map_family == "social") return "A lobby has no match: no teams, no score and no clock. Start from an arena or combat map for this.";
    return p.title + " needs " + (p.family == "arena" ? "an arena map." : "a combat map.");
}

bool ready_mode_screen_loaded(EditorController& c) { return se::new_screen_ready(c, board_shape()); }

Status use_ready_mode(EditorController& c, script::GraphStore* store, std::string_view key, const ReadyOptions& options) {
    std::string                   why;
    const Presets*                presets = mode_presets(&why);
    const script::StarterLibrary* lib = mode_starter_library(&why);
    const script::NodeCatalog*    catalog = script_catalog(&why);
    if (presets == nullptr || lib == nullptr || catalog == nullptr) return refuse("GM.PAGE.LIBRARY", why);
    if (store == nullptr) return refuse("GM.PAGE.NO_LEVEL", "Open a map first.");
    const Preset* preset = presets->find(key);
    if (preset == nullptr) return refuse("GM.PRESET.UNKNOWN", "'" + std::string(key) + "' is not a ready-made mode.");
    if (std::string no = ready_refusal(*preset, c.mode().family); !no.empty()) return refuse("GM.PRESET.FAMILY", std::move(no));
    const auto open = [&](bool screen) { return std::ranges::any_of(preset->parts, [&](const md::ModePart& p) { return open_param(*lib, p, screen) != nullptr; }); };
    const bool shows = open(true), waits = open(false);
    if ((shows || waits) && !ready_mode_screen_loaded(c)) return refuse("E_BUSY", "The screen for this mode is still loading. Try again in a second.");

    const std::string label = "Use " + preset->title;
    BatchScope        step(c, label, false);
    Status            notes;
    const Earlier     earlier = earlier_of(c);
    Status done = apply_preset(c, *presets, *lib, *catalog, key, options.discard_edits, options.replace_own);
    if (!done.ok()) return done;
    if (Status gone = c.delete_actors(earlier.screens); !gone.ok()) return gone;

    Placer place{c, field_of(c.document()), label, {}, {}};
    if (options.middle) place.field.middle = *options.middle;
    md::ModeSpec spec = c.session().mode_spec();
    if (Status heard = connect_events(place, *preset, store, *lib, earlier, spec.parts, notes); !heard.ok()) return heard;
    std::vector<ActorId> unused;
    for (const std::optional<ActorId>& zone : earlier.zones)
        if (zone && std::ranges::find(place.placed, *zone) == place.placed.end()) unused.push_back(*zone);
    if (Status gone = c.delete_actors(unused); !gone.ok()) return gone;
    if (shows) {
        const Status shown = connect_screen(place, *preset, earlier, spec);
        if (!shown.ok()) {
            notes.add(info("There is no screen for the score: " + shown.diagnostics().front().message));
            std::erase_if(spec.parts, [&](const md::ModePart& p) { return open_param(*lib, p, true) != nullptr; });
        }
    }
    if (shows || waits) {
        if (Status set = c.set_mode(std::move(spec), std::nullopt, label); !set.ok()) return set;
        if (Status built = build_mode(c, store, false); !built.ok()) return built;
    }
    if (Status brought = bring_missing(c, store, place.field.middle); !brought.ok()) return brought;
    if (!place.names.empty()) {
        if (Status named = c.rename_actors(place.names, label); !named.ok()) return named;
    }
    if (!place.placed.empty()) c.select(place.placed, SelectMode::Replace);
    step.keep_selection();
    step.commit();
    return notes;
}

Status change_mode(EditorController& c, script::GraphStore* store, const std::string& label, const std::function<Status()>& change) {
    BatchScope step(c, label, false);
    Status     done = change();
    if (!done.ok()) return done;
    if (const script::StarterLibrary* lib = mode_starter_library(); lib != nullptr && store != nullptr) {
        switch (graph_state(c.mode(), store, *lib, c)) {
        case GraphState::NotBuilt:
        case GraphState::Stale:
        case GraphState::Missing:
        case GraphState::Legacy: {
            if (c.mode().template_key.empty() && c.mode().parts.empty()) break;
            const Status built = build_mode(c, store, false);
            if (!built.ok() && built.diagnostics().front().code != "GM.BUILD.ARG") done.add(info(built.diagnostics().front().message));
            break;
        }
        case GraphState::Orphan:
            if (const Status gone = unbuild_mode(c, store); !gone.ok()) return gone;
            break;
        case GraphState::Current:
        case GraphState::Edited: break;
        }
    }
    step.keep_selection();
    step.commit();
    return done;
}

std::optional<int> points_to_win(const md::ModeSpec& spec) {
    const script::StarterLibrary* lib = mode_starter_library();
    if (lib == nullptr) return std::nullopt;
    for (const md::ModePart& part : spec.parts) {
        const script::Starter* pattern = lib->find_pattern(part.pattern);
        if (pattern == nullptr || !pattern->ends_round) continue;
        const auto param = std::ranges::find(pattern->params, "points", &script::StarterParam::name);
        if (param == pattern->params.end()) continue;
        const auto given = std::ranges::find(part.args, "points", &md::PartArg::name);
        if (given != part.args.end())
            if (const auto text = given->literal.text_form()) return std::atoi(std::string(*text).c_str());
        if (param->fallback) return static_cast<int>(param->fallback->bits);
    }
    return std::nullopt;
}

Status set_points_to_win(EditorController& c, script::GraphStore* store, int points) {
    const script::StarterLibrary* lib = mode_starter_library();
    if (lib == nullptr || store == nullptr) return refuse("GM.PAGE.NO_LEVEL", "Open a map first.");
    md::ModeSpec spec = c.session().mode_spec();
    for (md::ModePart& part : spec.parts) {
        const script::Starter* pattern = lib->find_pattern(part.pattern);
        if (pattern != nullptr && std::ranges::find(pattern->params, "points", &script::StarterParam::name) != pattern->params.end())
            set_arg(part, "points", std::to_string(std::max(points, 1)));
    }
    return change_mode(c, store, "Points to win", [&] { return c.set_mode(std::move(spec), std::nullopt, "Points to win"); });
}

}  // namespace echo::ui::gamemode
