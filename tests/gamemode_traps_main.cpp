// Mistakes a first gamemode makes, caught before the game: a short event name, and a script step left empty.
//   gamemode_traps_tests   (needs no game files)
#include <echo/codecs/emitters.hpp>
#include <echo/scripting/event_registry.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/gamemode_display.hpp>
#include <ui/gamemode_parts.hpp>
#include <ui/gamemode_ready.hpp>
#include <ui/graph_check.hpp>
#include <ui/handle_math.hpp>
#include <ui/screen_edits.hpp>
#include <ui/script_export.hpp>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

using namespace echo;

namespace {

int g_failed = 0;

void check(bool ok, const std::string& what) {
    if (!ok) ++g_failed;
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
}

void short_event_names() {
    script::EventRegistry events;
    for (const char* full : {"map_a/zone_in", "map_a/goal", "map_b/goal"}) events.restore(full, static_cast<u64>(rad_hash(full)));
    const script::EventMatch one = script::event_by_name(events, "zone_in");
    const script::EventMatch two = script::event_by_name(events, "goal");
    check(one.event != nullptr && one.event->name == "map_a/zone_in" && one.choices.empty(), "a short name one event has finds it");
    check(two.event == nullptr && two.choices == std::vector<std::string>{"map_a/goal", "map_b/goal"}, "a short name two events have names both");
}

// On Start -> Set Text, its text the number a new "R15 Net Int" step reads: only the value's name is left to pick.
void empty_step() {
    const script::NodeCatalog* catalog = ui::script_catalog();
    if (catalog == nullptr) return check(false, "the script steps load");
    script::AuthoredGraph graph;
    for (const char* type : {"OnStart", "SetText2Node", "R15NetInt", "inttostring"}) {
        script::Edit added = script::add_node(graph, *catalog, type, 0, 0);
        if (!added.graph) return check(false, std::string("place ") + type);
        graph = std::move(*added.graph);
    }
    graph.links.push_back({1, 0, 2});
    graph.data.push_back({3, "value_out", 4, "value_in"});
    graph.data.push_back({4, "value_out", 2, "text"});
    const model::Document doc;
    const std::string     missing = ui::attached_but_incomplete(graph, *catalog, doc);
    check(missing.find("needs a value for 'name'") != std::string::npos && missing.find("Check map lists") == std::string::npos,
          "attaching a script says which one input is still empty: " + missing);
    graph.nodes[2].literals["name"] = script::Literal{script::PinType::Symbol, static_cast<u64>(rad_hash("blue_score")), {}};
    check(ui::attached_but_incomplete(graph, *catalog, doc).empty(), "with the name picked there is nothing to say");
}

f32 text_width(u32 size, std::string_view text) { return 0.6f * static_cast<f32>(size) * static_cast<f32>(text.size()); }

// Choosing a ready-made mode leaves no text without a place on its screen, and a lobby hears why it can't have a match.
void ready_modes() {
    namespace gm = ui::gamemode;
    std::string why;
    const gm::Presets*            presets = gm::mode_presets(&why);
    const script::StarterLibrary* lib = gm::mode_starter_library(&why);
    if (presets == nullptr || lib == nullptr) return check(false, "the ready-made modes load " + why);
    for (const gm::Preset& p : presets->rows) {
        model::mode::ModeSpec spec;
        spec.parts = p.parts;
        const std::vector<gm::ScoreboardSlot> slots = gm::scoreboard_plan(spec, 1024, 512);
        std::string homeless;
        for (const model::mode::ModePart& part : p.parts) {
            const script::Starter* pattern = lib->find_pattern(part.pattern);
            if (pattern == nullptr) continue;
            for (const script::StarterParam& param : pattern->params) {
                const bool placed = std::ranges::any_of(slots, [&](const auto& s) { return s.value && s.part_id == part.id && s.arg == param.name; });
                if (param.screen && !param.fallback && !placed) homeless += " " + part.pattern;
            }
        }
        check(homeless.empty(), p.key + ": every text it shows has a place on its screen" + homeless);
        check(gm::ready_refusal(p, "social").empty() == (p.family == "*"), p.key + ": a lobby hears why it can't be played there");
        std::string cut;
        for (const gm::ScoreboardSlot& s : slots) {
            if (text_width(ui::screen_edits::box_text_size(s.w, s.h, s.widest), s.widest) > s.w * 0.91f) cut += " " + s.widest;
        }
        check(cut.empty(), p.key + ": every text fits its box with room at the edge" + cut);
    }
}

// The board and the signs of Zone points: read from the side the players are on, their words whole on a 1024 x 512 board.
void mode_screens() {
    for (const Vec3 reader : {Vec3{0, 0, 1}, Vec3{0, 0, -1}, Vec3{-1, 0, 0}, Vec3{0.6f, 0, 0.8f}}) {
        const Vec3 readable = ui::inspect::rotate(ui::screen_edits::screen_facing({5, 1, 2}, reader).rot, {0, 0, 1});
        check(readable.x * reader.x + readable.z * reader.z > 0.999f, "a screen shows its readable side to who it is turned to");
    }
    for (const std::string_view sign : {"BLUE ZONE", "ORANGE ZONE"}) {
        const f32 width = text_width(ui::screen_edits::box_text_size(1024, 512, sign), sign);
        check(width > 700 && width < 930, std::string(sign) + " fills its sign and is not cut off");
    }
}

// A reopened map gives its objects new ids: the mode's script is the same script, until somebody edits it.
void reopened_mode_script() {
    namespace gm = ui::gamemode;
    model::Actor screen;
    screen.id = ActorId{7};
    screen.nodeid = static_cast<ActorNameHash>(0x75d1bdfe5b35b1e1ull);
    model::Document built, reopened;
    built.actors.push_back(screen);
    screen.id = ActorId{4711};
    reopened.actors.push_back(screen);

    script::GraphNode text;
    text.id = 1;
    text.type = "SetText2Node";
    text.literals["actorname"] = script::Literal{script::PinType::Actor, 7, {}};
    script::AuthoredGraph graph;
    graph.nodes.push_back(text);
    const Result<script::AuthoredGraph> saved = script::parse_graph(script::serialize(script::actor_refs_to_nodeids(graph, built)));
    if (!saved.has_value()) return check(false, "the script is saved and read");
    script::AuthoredGraph again = script::actor_refs_from_nodeids(saved.value(), reopened);
    check(gm::graph_body_hash(again, reopened) == gm::graph_body_hash(graph, built), "a reopened mode's script is not taken for edited");
    again.nodes.front().literals["text"] = script::Literal{script::PinType::Text, 0, "MINE"};
    check(gm::graph_body_hash(again, reopened) != gm::graph_body_hash(graph, built), "a change by hand after reopening is still seen");
}

// The listener for a land zone runs on the game's global level, so its event must leave the map's own level.
void land_zones_reach_other_levels() {
    const std::optional<FieldId> flags_id = codecs::record_field_id(codecs::system_of_type("CEventCRWin10"), "component_flags");
    for (const ui::LandZone zone : ui::kLandZones) {
        const Result<model::ComponentInstance> row = ui::land_zone_component(zone);
        const bool stock_flags = row.has_value() && flags_id && std::ranges::any_of(row.value().fields, [&](const auto& f) {
            const u32* bits = std::get_if<u32>(&f.second.v);
            return f.first == *flags_id && bits != nullptr && *bits == 0x90;
        });
        check(stock_flags, std::string(ui::land_zone_object_name(zone)) + " has the flags of the game's own land zones");
    }
}

}  // namespace

int main(int, char**) {
    land_zones_reach_other_levels();
    short_event_names();
    empty_step();
    ready_modes();
    mode_screens();
    reopened_mode_script();
    std::printf("%s\n", g_failed == 0 ? "ALL PASS" : "FAILED");
    return g_failed == 0 ? 0 : 1;
}
