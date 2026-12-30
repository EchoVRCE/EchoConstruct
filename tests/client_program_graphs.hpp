#pragma once
// Creators' graphs for client_program_tests: every graph the repository ships or tests with, the starters and patterns as
// the editor makes them, and one small graph for each node of the palette in each way its inputs can be fed.
#include <echo/foundation/keys.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/graph_starters.hpp>

#include <algorithm>
#include <bit>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace creator {

namespace fs = std::filesystem;
namespace es = echo::script;
using echo::u32;
using echo::u64;
using es::VarKind;

struct Graph {
    std::string       name;
    es::AuthoredGraph graph;
    bool              must_compile;   // a graph that ships; the others may be refused by the generator itself
};

inline es::Literal some_actor() {
    es::Literal l{es::PinType::Actor, 0x5eed00000000d001ull, {}};
    l.external = true;
    return l;
}

inline es::Literal some_value(es::PinType type) {
    switch (type) {
        case es::PinType::Actor: return some_actor();
        case es::PinType::Real: return {type, std::bit_cast<u32>(1.5f), {}};
        case es::PinType::Int: return {type, 3, {}};
        case es::PinType::Bool: return {type, 1, {}};
        case es::PinType::Text: case es::PinType::FixedText: return {type, 0, "lamp \"2\" 50%"};
        case es::PinType::SoundSymbol: return {type, 0x1234, {}};
        default: return {type, static_cast<u64>(echo::rad_hash("lamp")), {}};
    }
}

// What a template leaves for its user to pick: the objects.
inline void pick_objects(es::AuthoredGraph& g, const es::NodeCatalog& catalog) {
    for (es::GraphNode& n : g.nodes) {
        for (auto& [port, literal] : n.literals)
            if (literal.type == es::PinType::Actor && !literal.game_none) literal = some_actor();
        const es::NodeTypeInfo* type = catalog.find(n.type);
        if (type == nullptr || n.raw || type->is_flow) continue;
        for (const es::CatalogPort& p : type->ports) {
            if (p.type != es::PinType::Actor || p.output || n.literals.contains(p.name)) continue;
            const bool read = std::ranges::any_of(g.reads, [&](const es::VariableRead& r) { return r.node == n.id && r.port == p.name; });
            const bool wired = std::ranges::any_of(g.data, [&](const es::DataLink& d) { return d.to == n.id && d.in_port == p.name; });
            if (!read && !wired) n.literals[p.name] = some_actor();
        }
    }
}

inline void add_files(const fs::path& folder, const es::NodeCatalog& catalog, bool ships, std::vector<Graph>& out) {
    if (!fs::exists(folder)) return;
    for (const auto& e : fs::recursive_directory_iterator(folder)) {
        const auto extension = e.path().extension();
        if (extension != ".graph" && extension != ".ecgraph") continue;
        std::ifstream in(e.path(), std::ios::binary);
        auto graph = es::parse_graph(std::string(std::istreambuf_iterator<char>(in), {}));
        if (!graph.has_value()) {
            std::printf("note  %s is no graph: %s\n", e.path().string().c_str(), graph.diagnostics().front().message.c_str());
            continue;
        }
        pick_objects(graph.value(), catalog);
        out.push_back({folder.filename().string() + "/" + e.path().stem().string(), std::move(graph.value()), ships});
    }
}

// ---------------------------------------------------------------------- starters and patterns

inline const u64 kKnownEvent = static_cast<u64>(echo::rad_hash("nevt_increment_score_blue"));

inline es::StarterArg argument(const es::Starter& s, const es::StarterParam& p, std::size_t round) {
    es::StarterArg arg{p.name, some_value(p.type), {}, {}};
    if (!p.choices.empty()) arg.value = p.choices[round % p.choices.size()].value;
    else if (p.team || p.player) arg.value = {es::PinType::Int, round % 2, {}};
    else if (p.fallback && round == 0) arg.value = *p.fallback;
    else if (p.minimum && p.type == es::PinType::Real) arg.value.bits = std::bit_cast<u32>(static_cast<float>(*p.minimum + 1));
    else if (p.minimum) arg.value.bits = static_cast<u64>(*p.minimum) + 1;
    if (es::param_hears_event(s, p)) arg.value.bits = kKnownEvent;
    if (p.actors) arg.objects = {some_actor(), some_actor()};
    return arg;
}

inline void add_starters(const fs::path& src, const es::NodeCatalog& catalog, std::vector<Graph>& out, int& failures) {
    const auto library = es::load_starters(src / "data" / "templates" / "graphs", catalog);
    if (!library.has_value()) {
        std::printf("FAIL  the starters don't load\n"), ++failures;
        return;
    }
    const auto add = [&](const es::Starter& s, bool pattern) {
        std::size_t rounds = 2;
        for (const es::StarterParam& p : s.params) rounds = std::max(rounds, p.choices.size());
        for (std::size_t round = 0; round < rounds; ++round) {
            es::AuthoredGraph graph = s.graph;
            const std::string gametype = s.gametypes.empty() ? "arena" : s.gametypes[round % s.gametypes.size()];
            const bool needs_level = std::ranges::any_of(s.params, [](const es::StarterParam& p) { return p.screen || p.rows; });
            if (!needs_level) {   // the others: their graph as the file has it
                std::vector<es::StarterArg> args;
                for (const es::StarterParam& p : s.params) args.push_back(argument(s, p, round));
                es::Edit made = pattern ? es::insert_pattern(library.value(), catalog, {}, s.key, gametype, args, 0, 0).edit
                                        : es::instantiate_starter(library.value(), catalog, s.key, gametype, args);
                if (!made.graph) {
                    std::printf("%s  starter %s, round %zu: %s\n", round == 0 ? "FAIL" : "note", s.key.c_str(), round, made.refusal.c_str());
                    if (round == 0) ++failures;
                    continue;
                }
                graph = std::move(*made.graph);
            } else {
                for (const es::StarterParam& p : s.params)
                    for (const es::StarterTarget& t : p.targets)
                        for (es::GraphNode& n : graph.nodes)
                            if (n.id == t.node && es::param_hears_event(s, p)) n.literals[t.port] = {es::PinType::Symbol, kKnownEvent, {}};
            }
            pick_objects(graph, catalog);
            graph.target_sets.clear();
            out.push_back({"starter/" + s.key + "." + std::to_string(round), std::move(graph), true});
        }
    };
    for (const es::Starter& s : library.value().starters) add(s, false);
    for (const es::Starter& s : library.value().patterns) add(s, true);
}

// ---------------------------------------------------------------------- every node

inline std::optional<VarKind> variable_kind(es::PinType type) {
    switch (type) {
        case es::PinType::Int: return VarKind::Int;
        case es::PinType::Real: return VarKind::Real;
        case es::PinType::Symbol: return VarKind::Symbol;
        case es::PinType::SoundSymbol: return VarKind::SoundSymbol;
        case es::PinType::Bool: return VarKind::Flag;
        case es::PinType::Text: case es::PinType::FixedText: return VarKind::String;
        case es::PinType::Actor: return VarKind::Actor;
        case es::PinType::Vector: return VarKind::Real3;
        case es::PinType::Real2: return VarKind::Real2;
    }
    return std::nullopt;
}

// Edits that the editor refuses change nothing, as in the editor.
struct Sketch {
    const es::NodeCatalog& catalog;
    es::AuthoredGraph      g;

    bool take(es::Edit edit) {
        if (!edit.graph) return false;
        g = std::move(*edit.graph);
        return true;
    }
    u32 node(std::string_view type) { return take(es::add_node(g, catalog, type, 0, 0)) ? g.nodes.back().id : 0; }
    std::string variable(VarKind kind) {
        const std::string name = "v" + std::to_string(static_cast<int>(kind));
        take(es::add_variable(g, name, kind));
        return name;
    }
    bool set(u32 id, const std::string& port, es::Literal value) { return take(es::set_literal(g, catalog, id, port, std::move(value))); }
};

enum class Feed { Literal, Variable, Operator, GameValue };

// Nodes that make a value of a type: an operator the script works out itself, and a value the game is asked for.
struct Makers {
    std::vector<std::pair<const es::NodeTypeInfo*, std::string>> operators, game;
};

inline Makers makers(const es::NodeCatalog& catalog, es::PinType type) {
    Makers m;
    for (const es::NodeTypeInfo& e : catalog.entries()) {
        const bool operation = e.role == es::NodeRole::Operator;
        if (!es::placeable(e) || !e.unsupported.empty() || (!operation && !e.is_expression)) continue;
        const auto out = std::ranges::find_if(e.ports, [&](const es::CatalogPort& p) { return p.output && p.type == type; });
        if (out != e.ports.end()) (operation ? m.operators : m.game).push_back({&e, out->name});
    }
    return m;
}

inline void feed_inputs(Sketch& s, u32 id, Feed feed, const std::vector<Makers>& all, std::size_t round, int depth = 0) {
    for (const es::CatalogPort& p : es::node_ports(s.g, s.catalog, id)) {
        if (p.output) continue;
        if (feed == Feed::Variable) {
            if (const auto kind = variable_kind(p.type); kind && s.take(es::connect_variable(s.g, s.catalog, s.variable(*kind), id, p.name))) continue;
        } else if (feed != Feed::Literal && depth < 2) {
            const Makers& of_type = all[static_cast<std::size_t>(p.type)];
            const auto& from = feed == Feed::Operator ? of_type.operators : of_type.game;
            if (!from.empty()) {
                const auto& [maker, out] = from[round % from.size()];
                const es::AuthoredGraph before = s.g;
                const u32 made = s.node(maker->name);
                if (made != 0 && s.take(es::connect_data(s.g, s.catalog, made, out, id, p.name))) {
                    feed_inputs(s, made, depth == 0 ? feed : Feed::Literal, all, round + 1, depth + 1);
                    continue;
                }
                s.g = before;
            }
        }
        const es::GraphNode* n = s.g.node(id);
        if (feed == Feed::Literal || p.type == es::PinType::Actor || !n->literals.contains(p.name)) s.set(id, p.name, some_value(p.type));
    }
}

// The values a node gives, each stored in a variable by a step after `last`.
inline void store_outputs(Sketch& s, u32 id, u32 last) {
    for (const es::CatalogPort& p : es::node_ports(s.g, s.catalog, id)) {
        const auto kind = p.output ? variable_kind(p.type) : std::nullopt;
        if (!kind) continue;
        const es::AuthoredGraph before = s.g;
        const std::string name = s.variable(*kind);
        const u32 store = s.node(es::kSetVariableType);
        if (store != 0 && s.take(es::set_node_variable(s.g, s.catalog, store, name)) && s.take(es::connect_data(s.g, s.catalog, id, p.name, store, "value")) &&
            s.take(es::connect_exec(s.g, s.catalog, last, 0, store)))
            last = store;
        else s.g = before;
    }
}

inline void add_every_node(const es::NodeCatalog& catalog, std::vector<Graph>& out) {
    std::vector<Makers> all;
    for (int type = 0; type <= static_cast<int>(es::PinType::Real2); ++type) all.push_back(makers(catalog, static_cast<es::PinType>(type)));
    constexpr std::pair<Feed, std::string_view> feeds[] = {{Feed::Literal, "literal"}, {Feed::Variable, "variable"}, {Feed::Operator, "operator"}, {Feed::GameValue, "game"}};
    std::size_t round = 0;
    for (const es::NodeTypeInfo& e : catalog.entries()) {
        ++round;
        if (!es::placeable(e) || !e.unsupported.empty()) continue;
        for (const auto& [feed, name] : feeds) {
            Sketch s{catalog, {}};
            u32 last = e.is_flow ? 0 : s.node(es::kOnStartType);
            const u32 id = s.node(e.name);
            if (id == 0) continue;
            if (e.is_flow || s.take(es::connect_exec(s.g, catalog, last, 0, id))) last = id;   // a value stands in no thread
            if (e.name == es::kSetVariableType || e.name == es::kGetVariableType) s.take(es::set_node_variable(s.g, catalog, id, s.variable(VarKind::Real)));
            feed_inputs(s, id, feed, all, round);
            for (const es::CatalogExit& x : e.exits) {
                const u32 next = s.node(es::kSendEventType);
                s.set(next, "event", {es::PinType::Symbol, 0x1000 + x.ordinal, {}});
                if (!s.take(es::connect_exec(s.g, catalog, id, x.ordinal, next))) s.take(es::remove_nodes(s.g, std::vector{next}));
                else if (x.ordinal == 0) last = next;
            }
            store_outputs(s, id, last);
            out.push_back({"node/" + e.name + "." + std::string(name), std::move(s.g), false});
        }
    }
}

inline std::vector<Graph> graphs(const fs::path& src, const es::NodeCatalog& catalog, const fs::path& more, int& failures) {
    std::vector<Graph> out;
    add_files(src / "data" / "scripts" / "imported", catalog, false, out);
    add_files(src / "data" / "templates" / "graphs", catalog, false, out);
    add_files(src / "tests" / "data" / "script_scenarios", catalog, false, out);
    add_files(src / "tests" / "data" / "client_graphs", catalog, true, out);
    add_files(src / "tests" / "script_drive", catalog, false, out);
    add_files(src / "tests" / "server_modes", catalog, false, out);
    if (!more.empty()) add_files(more, catalog, true, out);
    add_starters(src, catalog, out, failures);
    add_every_node(catalog, out);
    return out;
}

}  // namespace creator
