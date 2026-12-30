// QUEST-PLAN-AUDIT Q3-1: an object only a script reaches is listed, by graph literal, by module constant and by name;
// a script that picks its object while the game runs makes every object reachable.
#include <echo/assembler/script_reach.hpp>
#include <echo/assembler/script_stage.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/scripting/graph_commands.hpp>

#include <cstdio>
#include <cstring>
#include <string_view>

using namespace echo;

namespace {

int g_fail = 0;

void check(bool ok, const char* what) {
    g_fail += !ok;
    std::printf("  %s %s\n", ok ? "PASS" : "FAIL", what);
}

u64 nodeid_of(std::string_view name) { return static_cast<u64>(rad_hash(name)); }

void add_actor(model::Document& doc, u32 id, std::string_view name, std::optional<u32> parent = {}) {
    model::Actor a;
    a.id = static_cast<ActorId>(id);
    a.name = name;
    a.nodeid = static_cast<ActorNameHash>(nodeid_of(name));
    if (parent) a.parent = static_cast<ActorId>(*parent);
    doc.actors.push_back(std::move(a));
}

ScriptReach reach_of(const model::Document& doc, script::AuthoredGraph graph) {
    script::GraphStore store;
    store.set("round", std::make_shared<const script::AuthoredGraph>(std::move(graph)));
    ScriptReachInput in;
    in.document = &doc;
    in.graphs = &store;
    return script_reach(in);
}

}  // namespace

int main(int, char**) {
    model::Document doc;
    add_actor(doc, 1, "panel");
    add_actor(doc, 2, "trim", 1);
    add_actor(doc, 3, "wall");
    add_actor(doc, 4, "pillar");

    script::GraphNode disable;
    disable.id = 1;
    disable.type = "EnableActorNode";
    disable.literals["actor"].type = script::PinType::Actor;
    disable.literals["actor"].bits = 1;
    script::AuthoredGraph graph;
    graph.nodes.push_back(disable);
    const ScriptReach named = reach_of(doc, graph);
    check(named.any_actor.empty(), "a graph naming its object is bounded");
    check(named.reaches(nodeid_of("panel")), "an object only a Disable node uses is reached");
    check(named.reaches(nodeid_of("trim")), "its child is reached");
    check(!named.reaches(nodeid_of("wall")), "an object no script names is not");

    graph.nodes[0].literals.clear();
    script::GraphNode picker;
    picker.id = 2;
    picker.type = "R15ObjectNobodyKnowsExpression";
    graph.nodes.push_back(picker);
    graph.data.push_back({2, "result", 1, "actor"});
    check(reach_of(doc, graph).reaches(nodeid_of("wall")), "an object picked while the game runs could be any object");

    std::vector<u8> module(5, 0xCC);
    module.resize(5 + sizeof(u64));
    const u64 wall = nodeid_of("wall");
    std::memcpy(module.data() + 5, &wall, sizeof wall);
    module.push_back(0);
    for (const char c : std::string_view("pillar")) module.push_back(static_cast<u8>(c));
    const std::span<const u8> files[] = {module};
    ScriptReachInput in;
    in.document = &doc;
    in.files = files;
    const ScriptReach scanned = script_reach(in);
    check(scanned.actors.size() == 2 && scanned.reaches(wall) && scanned.reaches(nodeid_of("pillar")),
          "a module names an object by id at any offset, or by name");

    // What Duplicate writes on the copy.
    model::FieldValue source;
    source.kind = registry::ValueKind::U64;
    source.v = wall;
    model::ComponentInstance row;
    row.fields.emplace_back(codecs::copied_from_field(), source);
    add_actor(doc, 5, "wall copy");
    doc.actors.back().components = {row};
    in.files = {};
    check(!script_reach(in).reaches(wall), "the note on a copy does not tie up its original");
    doc.actors.back().components[0].fields.emplace_back(static_cast<FieldId>(1), source);
    check(script_reach(in).reaches(wall), "any other value that names the original still does");

    std::printf("script_reach_tests: %d failed\n", g_fail);
    return g_fail == 0 ? 0 : 1;
}
