// PREFABS A1-A4 (PREFABS_DESIGN_v2 §9): the prefab library. A1 the shipped prefabs.tsv and every loader rule by
// fixture text, A2 a fixture prefab seen with no code change, A3 the value parsers, A4 door_stock pinned to mover.
// CPU only. Usage: prefab_library_tests <scratch> [--mutant sink-unchecked]
#include <echo/scripting/event_registry.hpp>
#include <echo/scripting/graph_starters.hpp>
#include <ui/prefabs.hpp>
#include <ui/script_export.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "scratch_guard.hpp"

namespace fs = std::filesystem;
using namespace echo;

namespace {

int            g_failures = 0;
const fs::path g_source   = ECHO_SOURCE_DIR;

bool check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++g_failures;
    return ok;
}

std::string read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::string problems_text(const ui::PrefabLibrary& lib) {
    std::string out;
    for (const std::string& p : lib.problems) out += "\n      " + p;
    return out;
}

constexpr const char* kRowsGraph = "prefab\tx\tX\tA fixture.\n"
                                   "step\tx\tmover_rows\n"
                                   "step\tx\tgraph\tdoor_stock\n"
                                   "arg\tx\toffset\tvec3\t0 3 0\trows.offset\n"
                                   "arg\tx\tduration\treal\t2\trows.duration\tmin=0.1\n";

// `text` drops prefab x into problems with a reason containing `why`.
void refused(const script::StarterLibrary& starters, const std::string& id, const std::string& text, const std::string& why) {
    const Result<ui::PrefabLibrary> lib = ui::parse_prefabs(text, starters);
    const bool dropped = lib.has_value() && lib.value().find("x") == nullptr &&
                         std::ranges::any_of(lib.value().problems, [&](const std::string& p) { return p.find(why) != std::string::npos; });
    check(dropped, id + ": refused, the problem says \"" + why + "\"" + (lib.has_value() ? problems_text(lib.value()) : std::string()));
}

void accepted(const script::StarterLibrary& starters, const std::string& id, const std::string& text) {
    const Result<ui::PrefabLibrary> lib = ui::parse_prefabs(text, starters);
    check(lib.has_value() && lib.value().find("x") != nullptr && lib.value().problems.empty(),
          id + ": loads with no problem" + (lib.has_value() ? problems_text(lib.value()) : std::string()));
}

void shipped_library(const script::StarterLibrary& starters) {
    const Result<ui::PrefabLibrary> loaded = ui::load_prefabs(g_source / "data" / "templates" / "prefabs" / "prefabs.tsv", starters);
    if (!check(loaded.has_value(), "prefab.shipped: data/templates/prefabs/prefabs.tsv reads")) return;
    const ui::PrefabLibrary& lib = loaded.value();
    check(lib.problems.empty(), "prefab.shipped: 0 problems against the shipped starters" + problems_text(lib));
    check(lib.prefabs.size() == 6 && lib.find("door_timed") != nullptr && lib.find("door_timed")->starter == "door_timed",
          "prefab.shipped: slide, rotate, door, door_timed, platform and movable (" + std::to_string(lib.prefabs.size()) + ")");
    using K = ui::PrefabStepKind;
    for (const char* key : {"slide", "rotate", "door", "platform"}) {
        const ui::Prefab* p = lib.find(key);
        const bool form = p != nullptr && p->steps == std::vector<K>{K::MoverRows, K::Graph} && p->starter == "door_stock" && p->args.size() == 7;
        check(form, std::string("prefab.shipped: ") + key + " is mover_rows then graph door_stock with 7 args");
        if (p == nullptr) continue;
        const auto collision = std::ranges::find(p->args, std::string_view("collision_off_while_open"), &ui::PrefabArg::name);
        const bool door = std::string_view(key) == "door";
        const bool turns = std::ranges::any_of(p->args, [](const ui::PrefabArg& a) { return a.sink == ui::PrefabSink::RowsTurn; });
        const bool slides = std::ranges::any_of(p->args, [](const ui::PrefabArg& a) { return a.sink == ui::PrefabSink::RowsOffset; });
        check(std::string_view(key) == "rotate" ? turns && !slides : slides && !turns,
              std::string("prefab.shipped: ") + key + (std::string_view(key) == "rotate" ? " turns (rows.turn) in place" : " slides (rows.offset)"));
        check(collision != p->args.end() && collision->type == ui::PrefabArgType::Bool && collision->fallback == (door ? "on" : "off"),
              std::string("prefab.shipped: ") + key + "'s collision off while open defaults " + (door ? "on" : "off"));
    }
    const ui::Prefab* movable = lib.find("movable");
    check(movable != nullptr && movable->steps == std::vector<K>{K::Movable} && movable->starter.empty() && movable->args.empty(),
          "prefab.shipped: movable is the movable step alone");
    check(lib.find("nothing") == nullptr, "prefab.shipped: find of an unknown key is null");
}

void loader_rules(const script::StarterLibrary& starters) {
    const std::string base = kRowsGraph;
    accepted(starters, "prefab.loader.base", base);
    std::string crlf;
    for (const char ch : base) crlf += ch == '\n' ? std::string("\r\n") : std::string(1, ch);
    accepted(starters, "prefab.loader.crlf", "# a comment\r\n\r\n" + crlf);
    accepted(starters, "prefab.loader.movable", "prefab\tx\tX\tA fixture.\nstep\tx\tmovable\n");
    accepted(starters, "prefab.loader.turn_only", "prefab\tx\tX\tA fixture.\nstep\tx\tmover_rows\narg\tx\tturn\tvec3\t0 90 0\trows.turn\n"
                                                  "arg\tx\tduration\treal\t1\trows.duration\n");
    accepted(starters, "prefab.loader.rows_only", "prefab\tx\tX\tA fixture.\nstep\tx\tmover_rows\narg\tx\toffset\tvec3\t1,0,0\trows.offset\n"
                                                  "arg\tx\tduration\treal\t1\trows.duration\n");

    const Result<ui::PrefabLibrary> empty = ui::parse_prefabs("", starters);
    check(empty.has_value() && empty.value().prefabs.empty() && empty.value().problems.size() == 1, "prefab.loader.empty: no prefab, one problem");

    const Result<ui::PrefabLibrary> twice = ui::parse_prefabs(base + "prefab\tx\tX again\tAnother.\nprefab\ty\tY\tKept.\nstep\ty\tmovable\n", starters);
    check(twice.has_value() && twice.value().find("x") == nullptr && twice.value().find("y") != nullptr,
          "prefab.loader.duplicate: a key listed twice drops both, the others load");
    refused(starters, "prefab.loader.duplicate", base + "prefab\tx\tX again\tAnother.\n", "listed twice");

    refused(starters, "prefab.loader.no_default", base + "arg\tx\topen_on\tevent\t-\tgraph.open_on\n", "has no default");
    refused(starters, "prefab.loader.vec3_two", "prefab\tx\tX\tA fixture.\nstep\tx\tmover_rows\narg\tx\toffset\tvec3\t0 3\trows.offset\n"
                                                "arg\tx\tduration\treal\t2\trows.duration\n", "is not three numbers");
    refused(starters, "prefab.loader.bool_on_real", base + "arg\tx\tc\tbool\ton\tgraph.auto_close\n", "is not a bool parameter");
    refused(starters, "prefab.loader.event_on_bool", base + "arg\tx\tc\tevent\tnevt_round_start\tgraph.collision_off_while_open\n", "is not an event parameter");
    refused(starters, "prefab.loader.rows_without_step", "prefab\tx\tX\tA fixture.\nstep\tx\tmovable\narg\tx\toffset\tvec3\t0 3 0\trows.offset\n",
            "has no mover_rows step");
    refused(starters, "prefab.loader.graph_first", "prefab\tx\tX\tA fixture.\nstep\tx\tgraph\tdoor_stock\nstep\tx\tmover_rows\n"
                                                   "arg\tx\toffset\tvec3\t0 3 0\trows.offset\narg\tx\tduration\treal\t2\trows.duration\n",
            "has steps other than");
    refused(starters, "prefab.loader.movable_and_rows", "prefab\tx\tX\tA fixture.\nstep\tx\tmovable\nstep\tx\tmover_rows\n"
                                                        "arg\tx\toffset\tvec3\t0 3 0\trows.offset\narg\tx\tduration\treal\t2\trows.duration\n",
            "has steps other than");
    refused(starters, "prefab.loader.unknown_starter", "prefab\tx\tX\tA fixture.\nstep\tx\tmover_rows\nstep\tx\tgraph\tno_such_starter\n"
                                                       "arg\tx\toffset\tvec3\t0 3 0\trows.offset\narg\tx\tduration\treal\t2\trows.duration\n",
            "which is not in starters.tsv");
    refused(starters, "prefab.loader.object_arg", base + "arg\tx\tobject\treal\t1\tgraph.object\n", "binds the starter's object");
    refused(starters, "prefab.loader.tab_in_sentence", "prefab\tx\tX\tA fixture\twith a tab.\nstep\tx\tmovable\n", "a tab inside the sentence");
    refused(starters, "prefab.loader.below_min", "prefab\tx\tX\tA fixture.\nstep\tx\tmover_rows\narg\tx\toffset\tvec3\t0 3 0\trows.offset\n"
                                                 "arg\tx\tduration\treal\t0\trows.duration\tmin=0.1\n", "is below its min");
    refused(starters, "prefab.loader.same_name", base + "arg\tx\toffset\treal\t1\tgraph.auto_close\n", "two args named offset");
    refused(starters, "prefab.loader.same_sink", base + "arg\tx\ta1\treal\t1\tgraph.auto_close\narg\tx\ta2\treal\t2\tgraph.auto_close\n",
            "binds one sink with two args");
    refused(starters, "prefab.loader.no_duration", "prefab\tx\tX\tA fixture.\nstep\tx\tmover_rows\narg\tx\toffset\tvec3\t0 3 0\trows.offset\n",
            "each once");
    refused(starters, "prefab.loader.turn_real", "prefab\tx\tX\tA fixture.\nstep\tx\tmover_rows\narg\tx\tturn\treal\t90\trows.turn\n"
                                                "arg\tx\tduration\treal\t1\trows.duration\n", "sinks rows.turn and is not a vec3");
    refused(starters, "prefab.loader.bad_type", base + "arg\tx\tc\tint\t1\tgraph.auto_close\n", "a type is real, vec3, event or bool");
    refused(starters, "prefab.loader.bad_option", base + "arg\tx\tc\treal\t1\tgraph.auto_close\tcolour=red\n", "is not min, label or tip");
    refused(starters, "prefab.loader.hex_zero", base + "arg\tx\tc\tevent\t0x0\tgraph.open_on\n", "is no event name or 0x<hash>");
    refused(starters, "prefab.loader.no_title", "prefab\tx\t\tA fixture.\nstep\tx\tmovable\n", "has no title or sentence");

    const Result<ui::PrefabLibrary> orphan = ui::parse_prefabs("step\tz\tmovable\n" + base, starters);
    check(orphan.has_value() && orphan.value().find("x") != nullptr && orphan.value().problems.size() == 1,
          "prefab.loader.orphan: a step before its prefab row is one problem, the rest loads");

    // The must-fail's fixture (FAIL prefab.loader.sink): a graph sink naming no parameter of the starter.
    refused(starters, "prefab.loader.sink", base + "arg\tx\tc\treal\t1\tgraph.no_such_param\n", "does not have");

    script::StarterLibrary no_on_off = starters;
    for (script::Starter& s : no_on_off.starters) {
        if (s.key != "door_stock") continue;
        for (script::StarterParam& p : s.params) {
            if (p.name != "collision_off_while_open") continue;
            for (script::StarterChoice& c : p.choices) c.label = c.label == "on" ? "yes" : "no";
        }
    }
    refused(no_on_off, "prefab.loader.bool_choices", base + "arg\tx\tc\tbool\ton\tgraph.collision_off_while_open\n", "without choices labelled on and off");

    script::StarterLibrary required = starters;
    for (script::Starter& s : required.starters) {
        if (s.key != "door_stock") continue;
        for (script::StarterParam& p : s.params) {
            if (p.name == "auto_close") p.fallback.reset();
        }
    }
    refused(required, "prefab.loader.unbound", base, "leaves door_stock's auto_close unbound");
    accepted(required, "prefab.loader.bound", base + "arg\tx\tauto_close\treal\t0\tgraph.auto_close\n");
}

void fixture_file(const script::StarterLibrary& starters, const fs::path& scratch) {
    const fs::path file = scratch / "prefabs.tsv";
    {
        std::ofstream out(file, std::ios::binary);
        out << read_file(g_source / "data" / "templates" / "prefabs" / "prefabs.tsv");
        out << "prefab\tfixture_lift\tFixture lift\tA lift the test adds.\r\nstep\tfixture_lift\tmover_rows\r\nstep\tfixture_lift\tgraph\tdoor_stock\r\n"
               "arg\tfixture_lift\toffset\tvec3\t0 5 0\trows.offset\r\narg\tfixture_lift\tduration\treal\t4\trows.duration\r\n";
    }
    const Result<ui::PrefabLibrary> shipped = ui::load_prefabs(g_source / "data" / "templates" / "prefabs" / "prefabs.tsv", starters);
    const Result<ui::PrefabLibrary> lib = ui::load_prefabs(file, starters);
    const bool seen = shipped.has_value() && lib.has_value() && lib.value().find("fixture_lift") != nullptr &&
                      lib.value().prefabs.size() == shipped.value().prefabs.size() + 1 &&
                      lib.value().prefabs.back().key == "fixture_lift" && lib.value().problems.empty();
    check(seen, "prefab.fixture: a prefab added to the file is found and listed with no code change" + (lib.has_value() ? problems_text(lib.value()) : std::string()));
    const Result<ui::PrefabLibrary> missing = ui::load_prefabs(scratch / "absent.tsv", starters);
    check(!missing.has_value() && missing.diagnostics().front().code == "UI.PREFAB.UNAVAILABLE", "prefab.fixture: a missing file is UI.PREFAB.UNAVAILABLE");
}

std::string code_of(const Result<ui::PrefabValue>& r) { return r.has_value() ? std::string("ok") : r.diagnostics().front().code; }

void value_parsers(const script::EventRegistry& events) {
    const u64  start = static_cast<u64>(rad_hash("nevt_round_start"));
    const bool known = events.find(start) != nullptr;
    check(known, "prefab.values: the level's registry knows nevt_round_start");
    check(ui::parse_event_arg("nevt_round_start", events) == start, "prefab.values: an event by name");
    char hex[24];
    std::snprintf(hex, sizeof hex, "0x%llx", static_cast<unsigned long long>(start));
    check(ui::parse_event_arg(hex, events) == start, "prefab.values: an event by 0x<hash>");
    check(!ui::parse_event_arg("0x0", events) && !ui::parse_event_arg("0x", events) && !ui::parse_event_arg("0x12345678901234567", events),
          "prefab.values: 0, an empty and a 17-digit hash are no event");
    check(!ui::parse_event_arg("no_such_event_anywhere", events) && !ui::parse_event_arg("", events), "prefab.values: junk is no event");
    for (const script::EventRef& e : events.all()) {
        if (e.name.empty()) continue;
        check(ui::parse_event_arg(e.name, events) == e.hash, "prefab.values: a registry event by its exact name (" + e.name + ")");
        break;
    }

    ui::PrefabArg offset{"offset", "Offset", "", "", "0 3 0", ui::PrefabArgType::Vec3, ui::PrefabSink::RowsOffset, std::nullopt};
    ui::PrefabArg duration{"duration", "Duration", "", "", "2", ui::PrefabArgType::Real, ui::PrefabSink::RowsDuration, 0.1};
    ui::PrefabArg open_on{"open_on", "Open on", "", "open_on", "nevt_round_start", ui::PrefabArgType::Event, ui::PrefabSink::GraphParam, std::nullopt};
    ui::PrefabArg passable{"c", "C", "", "collision_off_while_open", "on", ui::PrefabArgType::Bool, ui::PrefabSink::GraphParam, std::nullopt};

    const Result<ui::PrefabValue> spaced = ui::parse_prefab_value(offset, "1 2 3", events);
    const Result<ui::PrefabValue> commas = ui::parse_prefab_value(offset, "1,2,-3.5", events);
    const auto vec = [](const Result<ui::PrefabValue>& r) { return r.has_value() ? std::get_if<Vec3>(&r.value().v) : nullptr; };
    check(vec(spaced) && vec(spaced)->y == 2.0f && vec(commas) && vec(commas)->z == -3.5f && spaced.value().name == "offset",
          "prefab.values: vec3 as \"x y z\" and \"x,y,z\"");
    check(code_of(ui::parse_prefab_value(offset, "a b c", events)) == "UI.PREFAB.ARGS" && code_of(ui::parse_prefab_value(offset, "1 2", events)) == "UI.PREFAB.ARGS" &&
              code_of(ui::parse_prefab_value(offset, "1 2 3 4", events)) == "UI.PREFAB.ARGS",
          "prefab.values: vec3 \"a b c\", two and four numbers are refused");
    check(code_of(ui::parse_prefab_value(offset, "0 0 0", events)) == "UI.PREFAB.ARGS", "prefab.values: a zero offset is refused");
    check(code_of(ui::parse_prefab_value(duration, "0.05", events)) == "UI.PREFAB.ARGS" && code_of(ui::parse_prefab_value(duration, "nan", events)) == "UI.PREFAB.ARGS" &&
              code_of(ui::parse_prefab_value(duration, "inf", events)) == "UI.PREFAB.ARGS" && code_of(ui::parse_prefab_value(duration, "4", events)) == "ok",
          "prefab.values: a real below its min, nan and inf are refused, 4 is taken");
    for (const char* spelling : {"on", "true", "On", "off", "false"}) {
        const Result<ui::PrefabValue> v = ui::parse_prefab_value(passable, spelling, events);
        const bool* b = v.has_value() ? std::get_if<bool>(&v.value().v) : nullptr;
        const bool want = std::strcmp(spelling, "off") != 0 && std::strcmp(spelling, "false") != 0;
        check(b != nullptr && *b == want, std::string("prefab.values: bool ") + spelling);
    }
    check(code_of(ui::parse_prefab_value(passable, "yes", events)) == "UI.PREFAB.ARGS", "prefab.values: bool yes is refused");
    const Result<ui::PrefabValue> by_name = ui::parse_prefab_value(open_on, "nevt_round_start", events);
    check(by_name.has_value() && std::get<u64>(by_name.value().v) == start, "prefab.values: an event arg by name");
    check(code_of(ui::parse_prefab_value(open_on, "no_such_event_anywhere", events)) == "UI.PREFAB.EVENT_UNKNOWN", "prefab.values: an unknown name is EVENT_UNKNOWN");
    check(code_of(ui::parse_prefab_value(open_on, "0x1234", events)) == "UI.PREFAB.EVENT_UNKNOWN", "prefab.values: an unknown hash is EVENT_UNKNOWN");
    check(code_of(ui::parse_prefab_value(open_on, "0x0", events)) == "UI.PREFAB.ARGS", "prefab.values: 0x0 is ARGS");
}

script::Literal literal(script::PinType type, u64 bits) {
    script::Literal lit;
    lit.type = type;
    lit.bits = bits;
    return lit;
}

void door_stock_pin(const script::StarterLibrary& starters, const script::NodeCatalog& catalog) {
    const u64 reset = static_cast<u64>(rad_hash("nevt_round_reset"));
    std::vector<script::StarterArg> args{{"object", literal(script::PinType::Actor, 5)},
                                         {"open_on", literal(script::PinType::Symbol, static_cast<u64>(rad_hash("nevt_round_start")))},
                                         {"close_on", literal(script::PinType::Symbol, static_cast<u64>(rad_hash("nevt_round_restart")))},
                                         {"auto_close", literal(script::PinType::Real, 0)},
                                         {"collision_off_while_open", literal(script::PinType::Bool, 0)}};
    const script::Edit mover = script::instantiate_starter(starters, catalog, "mover", "arena", args);
    args.push_back({"also_close_on", literal(script::PinType::Symbol, reset)});
    const script::Edit door = script::instantiate_starter(starters, catalog, "door_stock", "arena", args);
    if (!check(mover.graph && door.graph, "prefab.pin: mover and door_stock instantiate (" + mover.refusal + door.refusal + ")")) return;

    script::AuthoredGraph trimmed = *door.graph;
    const auto listener = std::ranges::find(trimmed.nodes, 22u, &script::GraphNode::id);
    const bool close_listener = listener != trimmed.nodes.end() && listener->type == "OnEvent" && listener->literals.contains("event") &&
                                listener->literals.at("event").bits == reset;
    check(close_listener, "prefab.pin: node 22 is an OnEvent carrying also_close_on");
    const std::size_t links_in = trimmed.links.size();
    std::erase_if(trimmed.nodes, [](const script::GraphNode& n) { return n.id == 22; });
    std::erase_if(trimmed.links, [](const script::ExecLink& l) { return l.from == 22 || l.to == 22; });
    const bool one_link = links_in == trimmed.links.size() + 1 &&
                          std::ranges::any_of(door.graph->links, [](const script::ExecLink& l) { return l.from == 22 && l.exit == 0 && l.to == 11; });
    check(one_link, "prefab.pin: node 22's one link is 22 0 11");
    const script::AuthoredGraph& m = *mover.graph;
    check(trimmed.nodes == m.nodes, "prefab.pin: door_stock minus node 22 has mover's nodes (ids, types, places, literals)");
    check(trimmed.links == m.links, "prefab.pin: and mover's exec links");
    check(trimmed.data == m.data, "prefab.pin: and mover's data links");
    const bool vars = trimmed.variables.size() == m.variables.size() &&
                      std::ranges::equal(trimmed.variables, m.variables, [](const script::GraphVariable& a, const script::GraphVariable& b) {
                          return a.name == b.name && a.kind == b.kind && a.hash == b.hash && a.initial == b.initial;
                      });
    check(vars, "prefab.pin: and mover's variables");
}

}  // namespace

int main(int argc, char** argv) {
    constexpr const char* kUsage = "usage: prefab_library_tests <scratch> [--mutant sink-unchecked]";
    if (argc < 2) {
        std::fprintf(stderr, "%s\n", kUsage);
        return 2;
    }
    const fs::path scratch = fs::absolute(argv[1]);
    for (int i = 2; i + 1 < argc; i += 2) {
        if (std::string_view(argv[i]) != "--mutant") continue;
        if (std::string_view(argv[i + 1]) == "sink-unchecked") ui::g_mutant_prefab_sink_unchecked = true;
        else {
            std::fprintf(stderr, "unknown mutant %s\n%s\n", argv[i + 1], kUsage);
            return 2;
        }
    }
    // ui::script_catalog() walks up from the working directory.
    fs::current_path(g_source);
    if (!echo::test::claim_scratch(scratch, {g_source})) return 2;

    std::string why;
    const script::NodeCatalog* catalog = ui::script_catalog(&why);
    if (!check(catalog != nullptr, "the script node catalogue loads " + why)) return 1;
    const Result<script::StarterLibrary> starters = script::load_starters(g_source / "data" / "templates" / "graphs", *catalog);
    if (!check(starters.has_value() && starters.value().find("door_stock") != nullptr, "starters.tsv loads with door_stock")) return 1;
    for (const std::string& p : starters.value().problems) check(p.find("door_stock") == std::string::npos, "starter problem: " + p);

    shipped_library(starters.value());
    loader_rules(starters.value());
    fixture_file(starters.value(), scratch);

    const Result<script::EventTables> tables = script::load_event_tables(g_source / "data");
    if (check(tables.has_value(), "the event tables load")) {
        script::EventRegistry events;
        events.rebuild(model::Document{}, nullptr, "mpl_arena_a", tables.value());
        value_parsers(events);
    }
    door_stock_pin(starters.value(), *catalog);

    std::printf("%s: %d failure(s)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
