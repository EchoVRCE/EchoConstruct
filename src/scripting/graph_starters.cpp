#include <echo/scripting/graph_starters.hpp>
#include <echo/scripting/target_sets.hpp>
#include <echo/scripting/user_patterns.hpp>

#include <echo/codecs/flat_cr_rows.hpp>

#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <cfloat>
#include <bit>
#include <charconv>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>

namespace echo::script {
namespace {

constexpr std::string_view kSendEventGlobal = "SendEventGlobalNode";

Diagnostic blocking(std::string message) {
    return {Severity::Blocking, "SCR.STARTER.LOAD", std::move(message), {}, {}};
}

std::vector<std::string> split(const std::string& line, char sep) {
    std::vector<std::string> cells;
    std::stringstream ss(line);
    std::string cell;
    while (std::getline(ss, cell, sep)) cells.push_back(cell);
    return cells;
}

std::optional<double> parse_number(const std::string& s) {
    double v{};
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || end != s.data() + s.size()) return std::nullopt;
    return v;
}

detail::PatternMutant g_mutant = detail::PatternMutant::None;

std::optional<PinType> param_type(const std::string& s, bool pattern) {
    if (s == "int") return PinType::Int;
    if (s == "real") return PinType::Real;
    if (s == "actor" || s == "actors" || s == "flash_rows") return PinType::Actor;
    if (s == "choice" || s == "trigger") return PinType::Symbol;
    if (s == "bool") return PinType::Bool;
    if (s == "event") return PinType::Symbol;
    if (pattern && s == "team") return PinType::Int;
    if (pattern && s == "text") return PinType::FixedText;
    if (pattern && s == "screen") return PinType::Actor;
    if (pattern && s == "item") return PinType::Symbol;
    if (pattern && s == "player") return PinType::Int;
    if (pattern && s == "sound") return PinType::SoundSymbol;
    if (pattern && s == "gear") return PinType::Symbol;
    if (pattern && (s == "value" || s == "own_value" || s == "request")) return PinType::Symbol;
    return std::nullopt;
}

Literal number_literal(PinType type, double v);

}  // namespace

u64 sound_name_id(const std::string& name) noexcept {
    u32 h = 2166136261u;
    for (const char ch : name) {
        h *= 16777619u;
        h ^= static_cast<u32>(static_cast<unsigned char>(ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch));
    }
    return h;
}

namespace {
// A literal of `type` from its text: a number, or for a Symbol an event name or 0x<hash>.
std::optional<Literal> parse_value(PinType type, const std::string& text) {
    if (text.empty()) return std::nullopt;
    if (type == PinType::FixedText) return Literal{type, 0, text};
    if (type == PinType::Symbol) {
        if (text.starts_with("0x")) {
            u64 v{};
            const auto [end, ec] = std::from_chars(text.data() + 2, text.data() + text.size(), v, 16);
            if (ec != std::errc{} || end != text.data() + text.size()) return std::nullopt;
            return Literal{type, v, {}};
        }
        return Literal{type, static_cast<u64>(rad_hash(text)), {}};
    }
    if (type == PinType::SoundSymbol) {   // a name only: the sound picker and the agent both give one
        if (text.starts_with("0x")) return std::nullopt;
        return Literal{type, sound_name_id(text), {}};
    }
    if (type == PinType::Bool) return text == "0" || text == "1" ? std::optional<Literal>(Literal{type, text == "1" ? 1u : 0u, {}}) : std::nullopt;
    if (type != PinType::Int && type != PinType::Real) return std::nullopt;
    const std::optional<double> v = parse_number(text);
    if (!v || (type == PinType::Int && *v != static_cast<double>(static_cast<i64>(*v)))) return std::nullopt;
    return number_literal(type, *v);
}

std::string choice_labels(const StarterParam& p) {
    std::string out;
    for (const StarterChoice& c : p.choices) out += (out.empty() ? "" : ", ") + c.label;
    return out;
}

std::optional<u64> player_index(const std::string& s) {
    if (s == "local") return 0;
    if (s == "host") return 1;
    return std::nullopt;
}

std::optional<u64> team_index(const std::string& s) {
    if (s == "blue") return 0;
    if (s == "orange") return 1;
    return std::nullopt;
}

Literal number_literal(PinType type, double v) {
    if (type == PinType::Real) return {type, std::bit_cast<u32>(static_cast<float>(v)), {}};
    return {type, static_cast<u64>(static_cast<i64>(v)), {}};
}

double literal_number(const Literal& lit) {
    if (lit.type == PinType::Real) return std::bit_cast<float>(static_cast<u32>(lit.bits));
    return static_cast<double>(static_cast<i64>(lit.bits));
}

std::string number_text(double v) {
    std::ostringstream o;
    o << v;
    return o.str();
}

const CatalogPort* catalog_port(const NodeCatalog& cat, const AuthoredGraph& g, const StarterTarget& t) {
    const GraphNode* n = g.node(t.node);
    const NodeTypeInfo* info = n ? cat.find(n->type) : nullptr;
    if (info == nullptr) return nullptr;
    const auto it = std::ranges::find_if(info->ports, [&](const CatalogPort& p) { return p.name == t.port; });
    return it == info->ports.end() ? nullptr : &*it;
}

// set_literal refuses an unchanged value; a starter's default often already sits in its file.
Edit set_if_changed(AuthoredGraph g, const NodeCatalog& cat, const StarterTarget& t, const Literal& lit) {
    const GraphNode* n = g.node(t.node);
    if (n != nullptr) {
        const auto it = n->literals.find(t.port);
        if (it != n->literals.end() && it->second == lit) return {std::move(g), {}};
    }
    return set_literal(g, cat, t.node, t.port, lit);
}

}  // namespace

const Starter* StarterLibrary::find(std::string_view key) const noexcept {
    const auto it = std::ranges::find_if(starters, [&](const Starter& s) { return s.key == key; });
    return it == starters.end() ? nullptr : &*it;
}

const RoundEndRequest* StarterLibrary::request_for(std::string_view gametype) const noexcept {
    const auto it = std::ranges::find_if(round_end, [&](const RoundEndRequest& r) { return r.gametype == gametype; });
    return it == round_end.end() ? nullptr : &*it;
}

namespace {

bool is_entry(const GraphNode& n) { return n.type == kOnStartType || n.type == kOnEventType || n.type == kOnInitializeType; }

// A pattern graph carries only what insert_pattern knows how to renumber, numbers its nodes 1..n and starts a thread.
std::string pattern_graph_problem(const AuthoredGraph& g) {
    for (std::size_t i = 0; i < g.nodes.size(); ++i) {
        if (g.nodes[i].id != i + 1) return "its nodes are not numbered 1.." + std::to_string(g.nodes.size()) + " in order";
    }
    if (!g.functions.empty() || !g.plays.empty() || !g.raw_edges.empty() || !g.raw_functions.empty() || !g.raw_variables.empty() ||
        g.entry_order || !g.accessor_orders.empty() || !g.operator_orders.empty() || !g.entry_folds.empty() || !g.save_counters.empty() ||
        !g.node_traces.empty()) {
        return "it holds functions, timelines or lifted stock records, which a pattern cannot carry";
    }
    if (std::ranges::none_of(g.nodes, is_entry)) return "it has no On Start, On Initialize or On Event node to start its thread";
    return {};
}

// One manifest: starters.tsv (starter, param, round_end rows) or patterns.tsv (pattern, param rows).
std::optional<std::vector<Diagnostic>> read_manifest(const std::filesystem::path& folder, std::string_view file, const NodeCatalog& cat,
                                                     StarterLibrary& lib, bool patterns) {
    const std::filesystem::path manifest = folder / file;
    std::ifstream in(manifest);
    if (!in) return std::vector{blocking("The editor's list of starting scripts (" + echo::path_utf8(manifest.filename()) + ") is missing. Unpack the editor's zip again.")};
    std::vector<Starter>& into = patterns ? lib.patterns : lib.starters;
    std::string line;
    std::size_t line_no = 0;
    std::set<std::string> skipped;
    const auto bad = [&](const std::string& why) { return echo::path_utf8(manifest.filename()) + " line " + std::to_string(line_no) + ": " + why + "."; };
    const auto find_in = [&](const std::string& key) {
        const auto it = std::ranges::find_if(into, [&](const Starter& s) { return s.key == key; });
        return it == into.end() ? nullptr : &*it;
    };
    while (std::getline(in, line)) {
        ++line_no;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        const std::vector<std::string> f = split(line, '\t');
        if ((f[0] == "param" || f[0] == "part" || f[0] == "state") && f.size() > 1 && skipped.contains(f[1])) continue;
        const std::string problem = [&]() -> std::string {
            const bool starter_row = !patterns && f[0] == "starter" && f.size() == 6;
            const bool pattern_row = patterns && f[0] == "pattern" && f.size() == 7;
            if (starter_row || pattern_row) {
                if (find_in(f[1]) != nullptr) return bad(f[0] + " " + f[1] + " is listed twice");
                if (f[3] != "round_end" && f[3] != "object") return bad("a " + f[0] + " is round_end or object, not " + f[3]);
                std::ifstream graph_file(folder / f[2], std::ios::binary);
                if (!graph_file) return bad("its graph " + f[2] + " is missing");
                const std::string text((std::istreambuf_iterator<char>(graph_file)), std::istreambuf_iterator<char>());
                Result<AuthoredGraph> graph = parse_graph(text);
                if (!graph.has_value()) return bad(f[2] + ": " + graph.diagnostics().front().message);
                const std::size_t title = patterns ? 5 : 4;
                Starter s{f[1], f[title], f[title + 1], f[3] == "round_end", std::move(graph.value()), {}, {}};
                if (s.ends_round && std::ranges::none_of(s.graph.nodes, [](const GraphNode& n) { return n.type == kSendEventGlobal; })) {
                    return bad(s.key + " ends the round but has no Send Event Global node");
                }
                if (patterns) {
                    if (const std::string problem = pattern_graph_problem(s.graph); !problem.empty()) return bad(f[2] + ": " + problem);
                    if (f[4] != "*") s.gametypes = split(f[4], ',');
                }
                into.push_back(std::move(s));
            } else if (!patterns && f[0] == "part" && f.size() == 4) {
                Starter* owner = find_in(f[1]);
                if (owner == nullptr) return bad("part " + f[2] + " names " + f[1] + " before it is listed");
                if (std::ranges::any_of(owner->parts, [&](const StarterPart& p) { return p.role == f[2]; })) return bad("part " + f[2] + " is listed twice");
                std::ifstream graph_file(folder / f[3], std::ios::binary);
                if (!graph_file) return bad("its graph " + f[3] + " is missing");
                const std::string text((std::istreambuf_iterator<char>(graph_file)), std::istreambuf_iterator<char>());
                Result<AuthoredGraph> graph = parse_graph(text);
                if (!graph.has_value()) return bad(f[3] + ": " + graph.diagnostics().front().message);
                owner->parts.push_back({f[2], std::move(graph.value())});
            } else if (f[0] == "state" && f.size() == 3) {
                Starter* owner = find_in(f[1]);
                if (owner == nullptr) return bad("state names " + f[1] + " before it is listed");
                for (const std::string& step : split(f[2], ',')) {
                    const std::optional<double> id = parse_number(step);
                    if (!id || owner->graph.node(static_cast<u32>(*id)) == nullptr) return bad("state step " + step + " is not in " + owner->key + "'s graph");
                    owner->state_steps.push_back(static_cast<u32>(*id));
                }
            } else if (f[0] == "param" && (f.size() == 7 || f.size() == 8)) {
                Starter* owner = find_in(f[1]);
                if (owner == nullptr) return bad("parameter " + f[2] + " names " + f[1] + " before it is listed");
                const std::optional<PinType> type = param_type(f[3], patterns);
                if (!type) return bad("parameter " + f[2] + " has type " + f[3] + (patterns ? "; a parameter is int, real, actor, choice, bool, trigger, event, team, text, screen, item, player, value, sound or gear"
                                                                                           : "; a parameter is int, real, actor, actors, choice, bool, trigger or event"));
                StarterParam p{f[2], *type, std::nullopt, std::nullopt, {}, f[3] == "team", f[3] == "screen"};
                p.own_value = f[3] == "own_value";
                p.request   = f[3] == "request";
                p.item   = f[3] == "item";
                p.player = f[3] == "player";
                p.sound  = f[3] == "sound";
                p.trigger = f[3] == "trigger";
                p.actors = f[3] == "actors";
                p.rows   = f[3] == "flash_rows";
                const bool gear = f[3] == "gear";
                const bool choice = p.trigger || gear || f[3] == "choice" || f[3] == "bool";
                if ((p.screen || p.item || p.sound || p.actors || p.rows) && f[4] != "-") return bad("parameter " + f[2] + " is " + f[3] + " and has no default");
                if (gear) {
                    if (f.size() != 8 || !f[7].starts_with("slot=")) return bad("parameter " + f[2] + " is gear and needs slot=<weaponslot|abilityslot|grenadeslot>");
                    p.gear_slot = f[7].substr(5);
                    for (const std::string_view name : codecs::equipment_gear_names(p.gear_slot)) {
                        p.choices.push_back({std::string(name), Literal{PinType::Symbol, static_cast<u64>(rad_hash(name)), {}}, std::nullopt});
                    }
                    if (p.choices.empty()) return bad("parameter " + f[2] + " names slot " + p.gear_slot + "; mp_equipment's gear lists are weaponslot, abilityslot and grenadeslot");
                }
                if (choice) {
                    if (!gear && (f.size() != 8 || !f[7].starts_with("choices="))) return bad("parameter " + f[2] + " is " + f[3] + " and needs choices=<label>:<value>|...");
                    for (const std::string& option : gear ? std::vector<std::string>{} : split(f[7].substr(8), '|')) {
                        const std::size_t colon = option.rfind(':');
                        const std::string values = colon == std::string::npos ? std::string() : option.substr(colon + 1);
                        const std::size_t slash = values.find('/');
                        const std::optional<Literal> v = colon == std::string::npos ? std::nullopt : parse_value(p.type, values.substr(0, slash));
                        const std::optional<Literal> orange = slash == std::string::npos ? std::nullopt : parse_value(p.type, values.substr(slash + 1));
                        if (!v || colon == 0 || (slash != std::string::npos && !orange)) {
                            return bad("parameter " + f[2] + " choice " + option + " is not <label>:<value> or <label>:<blue value>/<orange value>");
                        }
                        p.choices.push_back({option.substr(0, colon), *v, orange});
                    }
                    if (f[4] != "-") {
                        const auto picked = std::ranges::find(p.choices, f[4], &StarterChoice::label);
                        if (picked == p.choices.end()) {
                            return bad("parameter " + f[2] + " has default " + f[4] +
                                       (gear ? ", which is not gear in mp_equipment's " + p.gear_slot + " list: " : std::string("; it is one of ")) + choice_labels(p));
                        }
                        p.fallback = picked->value;
                    }
                } else if (f[3] == "value") {
                    if (f.size() != 8 || !f[7].starts_with("class=") || f[7].size() == 6) return bad("parameter " + f[2] + " is value and needs class=<R15NetInt|R15NetReal>");
                    p.value_class = f[7].substr(6);
                } else if (f.size() == 8) {
                    if (p.type != PinType::Actor || p.screen || !f[7].starts_with("kind=") || f[7].size() == 5) {
                        return bad("parameter " + f[2] + " has attribute " + f[7] + "; only an actor parameter takes kind=<object kind>");
                    }
                    p.object_kind = f[7].substr(5);
                }
                if (f[4] != "-" && !choice) {
                    if (p.player) {
                        const std::optional<u64> who = player_index(f[4]);
                        if (!who) return bad("parameter " + f[2] + " has default " + f[4] + "; a player is local or host");
                        p.fallback = Literal{PinType::Int, *who, {}};
                    } else if (p.team) {
                        const std::optional<u64> team = team_index(f[4]);
                        if (!team) return bad("parameter " + f[2] + " has default " + f[4] + "; a team is blue or orange");
                        p.fallback = Literal{PinType::Int, *team, {}};
                    } else {
                        p.fallback = p.type == PinType::Actor ? std::nullopt : parse_value(p.type, f[4]);
                        if (!p.fallback) return bad("parameter " + f[2] + " has default " + f[4]);
                    }
                }
                if (f[5] != "-") {
                    p.minimum = parse_number(f[5]);
                    if (!p.minimum || (p.type != PinType::Int && p.type != PinType::Real) || p.team || p.player) {
                        return bad("parameter " + f[2] + " has minimum " + f[5]);
                    }
                }
                for (const std::string& target : split(f[6], ',')) {
                    if (p.team && f[6] == "-") break;
                    if (f[6] == "-" && !owner->parts.empty()) break;   // read by the multi-graph builder, not set on a node
                    const std::size_t colon = target.find(':');
                    const std::size_t equals = target.find('=');
                    const std::optional<double> node = parse_number(target.substr(0, colon));
                    if (colon == std::string::npos || !node || (equals != std::string::npos) != (p.team || p.player)) {
                        return bad("parameter " + f[2] + " target " + target + (p.player ? " is not <node>:<port>=<local node>/<host node>" : p.team ? " is not <node>:<port>=<blue>/<orange>" : " is not <node>:<port>"));
                    }
                    StarterTarget t{static_cast<u32>(*node), target.substr(colon + 1, equals == std::string::npos ? std::string::npos : equals - colon - 1), {}};
                    const CatalogPort* port = catalog_port(cat, owner->graph, t);
                    if (p.player) {
                        const std::vector<std::string> values = split(target.substr(equals + 1), '/');
                        for (const std::string& v : values) {
                            const std::optional<double> source = parse_number(v);
                            if (source && owner->graph.node(static_cast<u32>(*source)) != nullptr) {
                                t.team_values.push_back(Literal{PinType::Int, static_cast<u64>(*source), {}});
                            }
                        }
                        const bool wired = std::ranges::any_of(owner->graph.data, [&](const DataLink& d) { return d.to == t.node && d.in_port == t.port; });
                        if (values.size() != 2 || t.team_values.size() != 2 || !wired) {
                            return bad("parameter " + f[2] + " target " + target + " needs a wired data input and a local and a host node of the graph");
                        }
                    } else if (p.team) {
                        const std::vector<std::string> values = split(target.substr(equals + 1), '/');
                        for (const std::string& v : values) {
                            if (port == nullptr) break;
                            if (const std::optional<Literal> lit = parse_value(port->type, v)) t.team_values.push_back(*lit);
                        }
                        if (port == nullptr || values.size() != 2 || t.team_values.size() != 2) {
                            return bad("parameter " + f[2] + " target " + target + " needs an int or symbol input and a blue and an orange value");
                        }
                    } else if (p.screen) {
                        const GraphNode* screen = owner->graph.node(t.node);
                        const std::optional<ScreenNode> kind = screen ? screen_node_for_type(screen->type) : std::nullopt;
                        if (!kind || screen_node(*kind).actor_port != t.port) {
                            return bad("parameter " + f[2] + " target " + target + " is not a screen node's actor port in " + owner->key + "'s graph");
                        }
                    } else if (p.own_value) {
                        if (port == nullptr || port->type != PinType::Symbol || t.port != "name") {
                            return bad("parameter " + f[2] + " target " + target + " is not a name port in " + owner->key + "'s graph");
                        }
                    } else if (!p.value_class.empty()) {
                        const GraphNode* read = owner->graph.node(t.node);
                        if (read == nullptr || read->type != p.value_class || port == nullptr || port->type != PinType::Symbol) {
                            return bad("parameter " + f[2] + " target " + target + " is not the name port of a " + p.value_class + " node in " + owner->key + "'s graph");
                        }
                    } else if (p.trigger) {
                        const GraphNode* entry = owner->graph.node(t.node);
                        const NodeTypeInfo* on_event = cat.find(kOnEventType);
                        const bool event_port = on_event != nullptr && std::ranges::any_of(on_event->ports, [&](const CatalogPort& q) { return q.name == t.port && q.type == PinType::Symbol; });
                        if (entry == nullptr || entry->type != kOnStartType || !event_port) {
                            return bad("parameter " + f[2] + " target " + target + " is not an On Start node and an On Event symbol port in " + owner->key + "'s graph");
                        }
                    } else if (port == nullptr || (port->type != p.type && !(p.type == PinType::Actor && port->type == PinType::Symbol))) {
                        return bad("parameter " + f[2] + " target " + target + " is not a " + f[3] + " input of " + owner->key + "'s graph");
                    } else if (p.actors && (port->type != PinType::Actor ||
                                            std::ranges::count_if(owner->graph.links, [&](const ExecLink& l) { return l.to == t.node; }) == 0)) {
                        return bad("parameter " + f[2] + " target " + target + " is not the actor input of a node a thread runs into");
                    }
                    p.targets.push_back(std::move(t));
                }
                if (p.targets.empty() && !(f[6] == "-" && (p.team || !owner->parts.empty()))) return bad("parameter " + f[2] + " sets nothing");
                owner->params.push_back(std::move(p));
            } else if (!patterns && f[0] == "round_end" && f.size() == 4) {
                if (lib.request_for(f[1]) != nullptr) return bad("gametype " + f[1] + " is listed twice");
                RoundEndRequest r{f[1], f[2] == "-" ? "" : f[2], 0, f[3] == "-" ? "" : f[3]};
                if (r.name.empty() == r.none_reason.empty()) return bad("gametype " + f[1] + " needs a request or a reason it has none, not both");
                if (!r.name.empty()) r.hash = static_cast<u64>(rad_hash(r.name));
                lib.round_end.push_back(std::move(r));
            } else {
                return bad(patterns ? "the row is not pattern (7 cells) or param (7)" : "the row is not starter (6 cells), part (4), param (7) or round_end (4)");
            }
            return {};
        }();
        if (problem.empty()) continue;
        if (g_mutant == detail::PatternMutant::BadRowFailsList) return std::vector{blocking(problem)};
        lib.problems.push_back(problem);
        // a bad starter or param row drops that one starter; a repeated starter row leaves the first standing
        if (f.size() < 2 || (f[0] != "starter" && f[0] != "pattern" && f[0] != "param" && f[0] != "part")) continue;
        if ((f[0] == "starter" || f[0] == "pattern") && find_in(f[1]) != nullptr) continue;
        skipped.insert(f[1]);
        std::erase_if(into, [&](const Starter& s) { return s.key == f[1]; });
    }
    if (into.empty()) {
        std::vector<Diagnostic> failed;
        for (const std::string& p : lib.problems) failed.push_back(blocking(p));
        failed.push_back(blocking(echo::path_utf8(manifest.filename()) + " lists no " + (patterns ? "patterns." : "starters.")));
        return failed;
    }
    return std::nullopt;
}

StarterOffer offer_for(const StarterLibrary& lib, const Starter& s, std::string_view gametype) {
    if (!s.gametypes.empty() && std::ranges::find(s.gametypes, gametype) == s.gametypes.end()) {
        std::string list;
        for (const std::string& g : s.gametypes) list += (list.empty() ? "" : ", ") + g;
        const bool display = std::ranges::any_of(s.params, &StarterParam::screen);
        return {&s, false, s.title + " works on " + list +
                               (display ? " only: it shows a value only those rules publish." : " only: the requests it sends are heard by those rules alone.")};
    }
    if (!s.ends_round) return {&s, true, s.sentence};
    const RoundEndRequest* request = lib.request_for(gametype);
    if (request == nullptr) return {&s, false, "No round-end request is known for the " + std::string(gametype) + " gametype."};
    if (request->name.empty()) {
        return {&s, false, "The " + std::string(gametype) + " rules have no round-end request (" + request->none_reason +
                               "), so nothing would hear this graph end the round."};
    }
    return {&s, true, s.sentence};
}

// The team the starter's team param is given (or defaults to): 0 blue, 1 orange.
u64 team_of(const Starter& s, std::span<const StarterArg> args) {
    for (const StarterParam& p : s.params) {
        if (!p.team) continue;
        const auto given = std::ranges::find_if(args, [&](const StarterArg& a) { return a.name == p.name; });
        if (given != args.end()) return given->value.bits;
        return p.fallback ? p.fallback->bits : 0;
    }
    return 0;
}

bool unset_object(const Literal& lit) { return lit.bits == 0 || lit.bits == ~0ull; }

// The objects an actors argument names, unset ones dropped; a single object may come as the argument's value.
std::vector<Literal> given_objects(const StarterArg& a) {
    std::vector<Literal> objects = a.objects;
    if (objects.empty() && !unset_object(a.value)) objects.push_back(a.value);
    std::erase_if(objects, unset_object);
    return objects;
}

// Each target node takes the first object; for every further object a copy of it (its literals, reads and input wires) runs
// straight after it, so one step of the thread sets every object before the thread moves on.
Edit repeat_per_object(AuthoredGraph g, const NodeCatalog& cat, const Starter& s, const StarterParam& p, const StarterArg* given) {
    std::vector<Literal> objects = given ? given_objects(*given) : std::vector<Literal>{};
    if (objects.empty()) {
        return {std::nullopt, s.title + " needs at least one object in '" + p.name + "': with none, the graph would change nothing."};
    }
    if (objects.size() > kStarterObjectCap) objects.resize(kStarterObjectCap);
    for (const Literal& o : objects) {
        if (o.type != PinType::Actor) return {std::nullopt, s.title + "'s '" + p.name + "' takes objects, not " + std::string(pin_type_name(o.type)) + "."};
    }
    AuthoredGraph out = std::move(g);
    for (const StarterTarget& t : p.targets) {
        const UnitCopyId next_id = [](const AuthoredGraph& graph, std::size_t) { return graph.next_id(); };
        const UnitBind bind = [&](AuthoredGraph& graph, u32 node, std::size_t k) {
            Edit set = set_if_changed(std::move(graph), cat, k == 0 ? t : StarterTarget{node, t.port, {}}, objects[k]);
            if (!set.graph) return set.refusal.empty() ? std::string("the object could not be set") : set.refusal;
            graph = std::move(*set.graph);
            return std::string();
        };
        if (std::string why = repeat_unit(out, t.node, objects.size(), next_id, bind); !why.empty()) {
            return {std::nullopt, s.title + "'s '" + p.name + "': " + why};
        }
    }
    return {std::move(out), {}};
}

Edit instantiate(const StarterLibrary& lib, const NodeCatalog& cat, const Starter& s, std::string_view gametype,
                 std::span<const StarterArg> args) {
    for (const StarterArg& a : args) {
        if (std::ranges::none_of(s.params, [&](const StarterParam& p) { return p.name == a.name; })) {
            return {std::nullopt, s.title + " has no setting named '" + a.name + "'."};
        }
    }
    const StarterOffer offer = offer_for(lib, s, gametype);
    if (!offer.available) return {std::nullopt, offer.sentence};
    Edit out{s.graph, {}};
    const bool pattern = lib.find_pattern(s.key) == &s;
    if (s.ends_round) {
        const Literal request{PinType::Symbol, lib.request_for(gametype)->hash, {}};
        for (const GraphNode& n : s.graph.nodes) {
            if (n.type != kSendEventGlobal) continue;
            out = set_if_changed(std::move(*out.graph), cat, {n.id, "name", {}}, request);
            if (!out.graph) return out;
        }
    }
    for (const StarterParam& p : s.params) {
        const auto given = std::ranges::find_if(args, [&](const StarterArg& a) { return a.name == p.name; });
        if (p.screen) {
            if (given == args.end() || !given->screen) return {std::nullopt, s.title + " needs its '" + p.name + "' screen."};
            ScreenBinding binding = *given->screen;
            if (g_mutant == detail::PatternMutant::ScreenParamDropsElement) binding.element = {};
            for (const StarterTarget& t : p.targets) {
                const ScreenNode kind = *screen_node_for_type(out.graph->node(t.node)->type);
                out = apply_screen_binding(*out.graph, cat, t.node, kind, binding);
                if (!out.graph) return {std::nullopt, s.title + "'s '" + p.name + "': " + out.refusal};
            }
            continue;
        }
        if (p.rows) continue;   // instantiate_flash turns the ticked objects into set rows
        if (p.actors) {
            Edit expanded = repeat_per_object(std::move(*out.graph), cat, s, p, given == args.end() ? nullptr : &*given);
            if (!expanded.graph) return expanded;
            out = std::move(expanded);
            continue;
        }
        const bool unset_actor = given == args.end() || given->value.bits == 0 || given->value.bits == ~0ull;
        if (pattern && p.type == PinType::Actor && unset_actor && g_mutant != detail::PatternMutant::UnsetActorAccepted) {
            return {std::nullopt, s.title + " needs its '" + p.name + "' object: pick one the map places. Unset, the script would act on nothing."};
        }
        if (given == args.end() && !p.fallback && param_optional(s, p)) continue;
        if (given == args.end() && !p.fallback) return {std::nullopt, s.title + " needs its '" + p.name + "' setting."};
        const Literal value = given != args.end() ? given->value : *p.fallback;
        if (value.type != p.type) {
            return {std::nullopt, s.title + "'s '" + p.name + "' takes " + std::string(p.team ? "a team" : pin_type_name(p.type)) + ", not " +
                                      std::string(pin_type_name(value.type)) + "."};
        }
        if (p.team && value.bits > 1) return {std::nullopt, s.title + "'s '" + p.name + "' is blue (0) or orange (1)."};
        const bool any_gear = g_mutant == detail::PatternMutant::GearAnyValue && !p.gear_slot.empty();
        if (!any_gear && !p.choices.empty() && std::ranges::none_of(p.choices, [&](const StarterChoice& c) { return c.value.bits == value.bits; })) {
            return {std::nullopt, s.title + "'s '" + p.name + "' is one of " + choice_labels(p) +
                                      (p.gear_slot.empty() ? std::string(".") : ", the gear in mp_equipment's " + p.gear_slot + " list.")};
        }
        if (p.player && value.bits > 1) return {std::nullopt, s.title + "'s '" + p.name + "' is local (0) or host (1)."};
        if (!p.choices.empty() && !any_gear) {
            if (s.ends_round && value.bits == 0) continue;
            const StarterChoice& picked = *std::ranges::find_if(p.choices, [&](const StarterChoice& c) { return c.value.bits == value.bits; });
            if (picked.orange && team_of(s, args) == 1) {
                for (const StarterTarget& t : p.targets) {
                    out = set_if_changed(std::move(*out.graph), cat, t, *picked.orange);
                    if (!out.graph) return {std::nullopt, s.title + "'s '" + p.name + "': " + out.refusal};
                }
                continue;
            }
        }
        if (p.minimum && literal_number(value) < *p.minimum) {
            return {std::nullopt, s.title + "'s '" + p.name + "' is at least " + number_text(*p.minimum) +
                                      (s.ends_round ? ": a smaller value ends the round at once and stops the match." : ".")};
        }
        if (g_mutant == detail::PatternMutant::ParamNotApplied && given != args.end()) continue;
        if (p.trigger) {
            if (value.bits == 0) continue;
            for (const StarterTarget& t : p.targets) {
                for (GraphNode& n : out.graph->nodes) {
                    if (n.id != t.node) continue;
                    n.type = std::string(kOnEventType);
                    n.literals[t.port] = value;
                }
            }
            continue;
        }
        if (p.player) {
            for (const StarterTarget& t : p.targets) {
                for (DataLink& d : out.graph->data) {
                    if (d.to == t.node && d.in_port == t.port) d.from = static_cast<u32>(t.team_values[value.bits].bits);
                }
            }
            continue;
        }
        for (const StarterTarget& t : p.targets) {
            if (p.type == PinType::Actor && catalog_port(cat, *out.graph, t)->type == PinType::Symbol) {
                // a port that takes an object's level node id (EnablePlatformNode's actor): the Actor literal lowers to it
                Literal&    held = out.graph->node(t.node)->literals[t.port];
                std::string state = std::move(held.text);   // the name of an object's kept state
                held = value;
                held.text = std::move(state);
                continue;
            }
            out = set_if_changed(std::move(*out.graph), cat, t, p.team ? t.team_values[value.bits] : value);
            if (!out.graph) return {std::nullopt, s.title + "'s '" + p.name + "': " + out.refusal};
        }
    }
    return out;
}

std::string unique_variable(const AuthoredGraph& into, const AuthoredGraph& pattern, const std::string& name) {
    const auto taken = [&](const std::string& n) {
        const auto named = [&](const GraphVariable& v) { return v.name == n; };
        return std::ranges::any_of(into.variables, named) || std::ranges::any_of(pattern.variables, named);
    };
    if (std::ranges::none_of(into.variables, [&](const GraphVariable& v) { return v.name == name; })) return name;
    for (int k = 2;; ++k) {
        std::string candidate = name + "_" + std::to_string(k);
        if (!taken(candidate)) return candidate;
    }
}

}  // namespace

Result<StarterLibrary> load_starters(const std::filesystem::path& folder, const NodeCatalog& cat) {
    StarterLibrary lib;
    if (auto failed = read_manifest(folder, "starters.tsv", cat, lib, false)) return std::move(*failed);
    if (std::filesystem::exists(folder / "patterns.tsv")) {
        if (auto failed = read_manifest(folder, "patterns.tsv", cat, lib, true)) return std::move(*failed);
    }
    return lib;
}

std::vector<StarterOffer> starters_for(const StarterLibrary& lib, std::string_view gametype) {
    std::vector<StarterOffer> offers;
    for (const Starter& s : lib.starters) offers.push_back(offer_for(lib, s, gametype));
    return offers;
}

std::vector<StarterOffer> patterns_for(const StarterLibrary& lib, std::string_view gametype) {
    std::vector<StarterOffer> offers;
    for (const Starter& s : lib.patterns) offers.push_back(offer_for(lib, s, gametype));
    return offers;
}

std::vector<StarterWarning> starter_warnings(const Starter& s, std::span<const StarterArg> args) {
    std::vector<StarterWarning> out;
    for (const StarterParam& p : s.params) {
        if (!p.actors) continue;
        const auto given = std::ranges::find(args, p.name, &StarterArg::name);
        const std::size_t count = given == args.end() ? 0 : given_objects(*given).size();
        if (count <= kStarterObjectCap) continue;
        out.push_back({"SCR.STARTER.OBJECT_CAP", s.title + " takes at most " + std::to_string(kStarterObjectCap) + " objects in '" + p.name + "'; " +
                                                     std::to_string(count) + " were given, so the last " + std::to_string(count - kStarterObjectCap) +
                                                     " stay unchanged. Put them in a second " + s.title + " graph."});
    }
    return out;
}

bool param_hears_event(const Starter& s, const StarterParam& p) noexcept {
    if (p.type != PinType::Symbol || p.team || p.own_value || p.request || !p.choices.empty() || !p.value_class.empty()) return false;
    return std::ranges::none_of(p.targets, [&](const StarterTarget& t) {
        const GraphNode* n = s.graph.node(t.node);
        return n != nullptr && n->type == kSendEventGlobal;
    });
}

bool param_optional(const Starter& s, const StarterParam& p) noexcept {
    if (p.value_class.empty()) return false;
    return std::ranges::any_of(p.targets, [&](const StarterTarget& t) {
        return std::ranges::any_of(s.params, [&](const StarterParam& other) {
            return &other != &p && std::ranges::any_of(other.targets, [&](const StarterTarget& o) { return o.node == t.node && o.port == t.port; });
        });
    });
}

const Starter* StarterLibrary::find_pattern(std::string_view key) const noexcept {
    const auto it = std::ranges::find_if(patterns, [&](const Starter& s) { return s.key == key; });
    return it == patterns.end() ? nullptr : &*it;
}

namespace {

detail::FlashMutant g_flash_mutant = detail::FlashMutant::None;

constexpr std::string_view kSetVariable = "SetVariable";
constexpr std::string_view kDelayNode   = "DelayNode";
constexpr std::string_view kScreenTint  = "SetFullScreenTintNode";

std::optional<u32> exec_next(const AuthoredGraph& g, u32 node) {
    for (const ExecLink& l : g.links) {
        if (l.from == node) return l.to;
    }
    return std::nullopt;
}

// The node both listener chains run into: the first node of the repeated block.
std::optional<u32> join_node(const AuthoredGraph& g) {
    std::map<u32, int> incoming;
    for (const ExecLink& l : g.links) {
        if (++incoming[l.to] == 2) return l.to;
    }
    return std::nullopt;
}

std::vector<u32> chain_from(const AuthoredGraph& g, u32 first) {
    std::vector<u32> chain{first};
    while (const std::optional<u32> next = exec_next(g, chain.back())) {
        if (std::ranges::find(chain, *next) != chain.end()) break;
        chain.push_back(*next);
    }
    return chain;
}

// Removes a node from its exec chain: what ran into it runs into what came after it.
void drop_node(AuthoredGraph& g, u32 id) {
    const std::optional<u32> after = exec_next(g, id);
    std::erase_if(g.links, [&](const ExecLink& l) { return l.from == id || (l.to == id && !after); });
    for (ExecLink& l : g.links) {
        if (l.to == id) l.to = *after;
    }
    std::erase_if(g.nodes, [&](const GraphNode& n) { return n.id == id; });
    std::erase_if(g.reads, [&](const VariableRead& r) { return r.node == id; });
    std::vector<u32> sources;
    for (const DataLink& d : g.data) {
        if (d.to == id) sources.push_back(d.from);
    }
    std::erase_if(g.data, [&](const DataLink& d) { return d.from == id || d.to == id; });
    std::erase_if(g.accessor_orders, [&](const GraphAccessorOrder& o) { return o.node == id; });
    std::erase_if(g.operator_orders, [&](const GraphOperatorOrder& o) { return o.node == id; });
    for (TargetSet& s : g.target_sets) {
        std::erase(s.units, id);
        std::erase_if(s.bindings, [&](const TargetBinding& b) { return b.node == id; });
    }
    // an expression that fed only this node would be left computing nothing
    for (const u32 from : sources) {
        const bool feeds = std::ranges::any_of(g.data, [&](const DataLink& d) { return d.from == from; });
        const bool runs = std::ranges::any_of(g.links, [&](const ExecLink& l) { return l.from == from || l.to == from; });
        if (!feeds && !runs && g.node(from) != nullptr) drop_node(g, from);
    }
}

// The block [join .. trailing Delay] run `blinks` times in a row, then the last trailing Delay dropped. Copies keep
// their literals, reads and set membership, so each blink's ON and OFF expand per target like the first.
std::string repeat_block(AuthoredGraph& g, std::size_t blinks) {
    const std::optional<u32> join = join_node(g);
    if (!join) return "its graph has no node the two listener chains join on";
    const std::vector<u32> block = chain_from(g, *join);
    if (g.node(block.back())->type != kDelayNode) return "its repeated block does not end on a Delay";
    float width = 0;
    for (const u32 id : block) width = std::max(width, g.node(id)->x - g.node(block.front())->x);
    u32 previous_last = block.back();
    for (std::size_t k = 1; k < blinks; ++k) {
        std::map<u32, u32> copy;
        for (const u32 id : block) {
            GraphNode n = *g.node(id);
            n.id = g.next_id();
            n.x += static_cast<float>(k) * (width + 220.f);
            copy[id] = n.id;
            g.nodes.push_back(std::move(n));
        }
        const std::size_t reads = g.reads.size(), data = g.data.size(), links = g.links.size();
        for (std::size_t i = 0; i < reads; ++i) {
            if (copy.contains(g.reads[i].node)) g.reads.push_back({g.reads[i].variable, copy[g.reads[i].node], g.reads[i].port, g.reads[i].component});
        }
        for (std::size_t i = 0; i < data; ++i) {
            const DataLink d = g.data[i];
            if (copy.contains(d.to)) g.data.push_back({copy.contains(d.from) ? copy[d.from] : d.from, d.out_port, copy[d.to], d.in_port});
        }
        const std::size_t accessor_orders = g.accessor_orders.size(), operator_orders = g.operator_orders.size();
        for (std::size_t i = 0; i < accessor_orders; ++i) {
            if (copy.contains(g.accessor_orders[i].node)) g.accessor_orders.push_back({copy[g.accessor_orders[i].node], g.accessor_orders[i].ports});
        }
        for (std::size_t i = 0; i < operator_orders; ++i) {
            const GraphOperatorOrder o = g.operator_orders[i];
            if (copy.contains(o.node)) g.operator_orders.push_back({copy[o.node], o.port, o.body});
        }
        for (std::size_t i = 0; i < links; ++i) {
            const ExecLink l = g.links[i];
            if (copy.contains(l.from) && copy.contains(l.to) && l.from != block.back()) g.links.push_back({copy[l.from], l.exit, copy[l.to]});
        }
        g.links.push_back({previous_last, 0, copy[block.front()]});
        for (TargetSet& s : g.target_sets) {
            const std::size_t units = s.units.size(), bindings = s.bindings.size();
            for (std::size_t i = 0; i < units; ++i) {
                if (copy.contains(s.units[i])) s.units.push_back(copy[s.units[i]]);
            }
            for (std::size_t i = 0; i < bindings; ++i) {
                const TargetBinding b = s.bindings[i];
                if (copy.contains(b.node)) s.bindings.push_back({copy[b.node], b.port, b.field});
            }
        }
        previous_last = copy[block.back()];
    }
    drop_node(g, previous_last);
    return {};
}

using Colour = std::array<f32, 4>;

f32 literal_real(const GraphNode& n, const std::string& port) {
    const auto it = n.literals.find(port);
    return it == n.literals.end() ? 0.f : std::bit_cast<f32>(static_cast<u32>(it->second.bits));
}

Literal real_literal(f32 v) { return {PinType::Real, std::bit_cast<u32>(v), {}}; }

// Each listener chain (listener -> ... -> join) with its team: 0 when the listener hears the blue relay.
std::vector<std::pair<int, std::vector<u32>>> listener_chains(const AuthoredGraph& g, u64 blue_relay) {
    std::vector<std::pair<int, std::vector<u32>>> out;
    const std::optional<u32> join = join_node(g);
    if (!join) return out;
    for (const GraphNode& n : g.nodes) {
        if (n.type != kOnEventType || std::ranges::any_of(g.links, [&](const ExecLink& l) { return l.to == n.id; })) continue;
        std::vector<u32> chain = chain_from(g, n.id);
        const auto at = std::ranges::find(chain, *join);
        if (at == chain.end()) continue;
        chain.erase(at, chain.end());
        const auto event = n.literals.find("event");
        out.push_back({event != n.literals.end() && event->second.bits == blue_relay ? 0 : 1, std::move(chain)});
    }
    return out;
}

// The colour's weaker channels scaled by (1 - saturation): 1 leaves its strongest channel(s) alone, 0 the colour as is.
Colour saturated(const Colour& c, f32 saturation) {
    if (g_flash_mutant == detail::FlashMutant::LightUnsaturated) return c;
    const f32 strongest = std::max({c[0], c[1], c[2]});
    Colour out = c;
    for (int i = 0; i < 3; ++i) {
        if (c[i] < strongest) out[i] = c[i] * (1.f - saturation);
    }
    return out;
}

// flash_color = the team colour (the lasers keep stock's), flash_light = its rgb saturated x light_strength,
// flash_tint = lerp(white, rgb, tint_strength).
void set_colours(AuthoredGraph& g, u64 blue_relay, const std::array<Colour, 2>& team, f32 light_strength, f32 light_saturation,
                 f32 tint_strength) {
    for (const auto& [t, chain] : listener_chains(g, blue_relay)) {
        const Colour& c = team[g_flash_mutant == detail::FlashMutant::TeamSwap ? 1 - t : t];
        const Colour light = saturated(c, light_saturation);
        for (const u32 id : chain) {
            GraphNode& n = *g.node(id);
            if (n.type != kSetVariable) continue;
            Colour v = c;
            if (n.variable == "flash_light") v = {light[0] * light_strength, light[1] * light_strength, light[2] * light_strength, 1.f};
            if (n.variable == "flash_tint") {
                for (int i = 0; i < 3; ++i) v[i] = 1.f + (c[i] - 1.f) * tint_strength;
                v[3] = 1.f;
            }
            for (int i = 0; i < 4; ++i) n.literals[std::string("value.") + "xyzw"[i]] = real_literal(v[i]);
        }
    }
}

TargetSet* set_named(AuthoredGraph& g, std::string_view name) {
    const auto it = std::ranges::find(g.target_sets, name, &TargetSet::name);
    return it == g.target_sets.end() ? nullptr : &*it;
}

const StarterArg* arg_named(std::span<const StarterArg> args, std::string_view name) {
    const auto it = std::ranges::find(args, name, &StarterArg::name);
    return it == args.end() ? nullptr : &*it;
}

// A builder parameter's value: the argument, else the starter's default, as a number.
double option(const Starter& s, std::span<const StarterArg> args, std::string_view name) {
    if (const StarterArg* a = arg_named(args, name)) return literal_number(a->value);
    const auto p = std::ranges::find(s.params, name, &StarterParam::name);
    return p != s.params.end() && p->fallback ? literal_number(*p->fallback) : 0.0;
}

std::size_t parts_for(std::size_t nodes, std::size_t shard_max) {
    return std::max<std::size_t>(1, (nodes + shard_max - 1) / std::max<std::size_t>(1, shard_max));
}

std::string part_suffix(std::string_view role, std::size_t k, std::size_t parts) {
    return "_" + std::string(role) + "_" + std::to_string(k + 1) + "of" + std::to_string(parts);
}

}  // namespace

namespace detail {
void set_flash_mutant(FlashMutant m) noexcept { g_flash_mutant = m; }
}  // namespace detail

FlashMade instantiate_flash(const StarterLibrary& lib, const NodeCatalog& cat, std::string_view key, std::string_view gametype,
                            std::span<const StarterArg> args, std::size_t runtime_lights, const FlashRowsFn& rows_of, const ExpandRules& rules) {
    FlashMade made;
    const Starter* s = lib.find(key);
    if (s == nullptr) return made.refusal = "There is no starter '" + std::string(key) + "'.", made;
    const auto part = [&](std::string_view role) -> const StarterPart* {
        const auto it = std::ranges::find(s->parts, role, &StarterPart::role);
        return it == s->parts.end() ? nullptr : &*it;
    };
    if (part("lights") == nullptr || part("objects") == nullptr) return made.refusal = s->title + " lists no lights and objects parts.", made;

    const std::size_t blinks = g_flash_mutant == detail::FlashMutant::BlinksFixed3 ? 3 : static_cast<std::size_t>(option(*s, args, "blinks"));
    const f32  light_strength = static_cast<f32>(option(*s, args, "light_strength"));
    const f32  light_saturation = static_cast<f32>(option(*s, args, "light_saturation"));
    const f32  tint_strength  = static_cast<f32>(option(*s, args, "tint_strength"));
    const bool lights         = option(*s, args, "lights") != 0.0;
    const bool screen_tint    = option(*s, args, "screen_tint") != 0.0;
    if (blinks < 1 || blinks > 6) return made.refusal = s->title + "'s 'blinks' is 1 to 6.", made;
    if (light_strength < 1.f || light_strength > 12.f) return made.refusal = s->title + "'s 'light_strength' is 1 to 12.", made;
    if (light_saturation < 0.f || light_saturation > 1.f) return made.refusal = s->title + "'s 'light_saturation' is 0 to 1.", made;
    if (tint_strength < 0.f || tint_strength > 1.f) return made.refusal = s->title + "'s 'tint_strength' is 0 to 1.", made;

    std::vector<ObjectRow> lasers, objects;
    for (const StarterParam& p : s->params) {
        if (!p.rows) continue;
        const StarterArg* given = arg_named(args, p.name);
        if (given == nullptr || given->objects.empty()) continue;
        if (!rows_of) return made.refusal = s->title + " was given objects but no way to read their glow rows.", made;
        for (FlashTarget& t : rows_of(given->objects)) {
            if (g_flash_mutant == detail::FlashMutant::RowsAllSmpc) t.row.path = ModelPath::Model;
            (t.laser ? lasers : objects).push_back(std::move(t.row));
        }
    }
    // ruling §16: a path no node can change in game is never emitted; a stale tick is dropped and named, not refused
    std::map<ModelPath, std::size_t> left_out;
    if (g_flash_mutant != detail::FlashMutant::PropsKept) {
        for (std::vector<ObjectRow>* rows : {&lasers, &objects}) {
            std::erase_if(*rows, [&](const ObjectRow& r) { return rules.unsupported(r.path) != nullptr && ++left_out[r.path] != 0; });
        }
    }
    for (const auto& [path, count] : left_out) {
        made.warnings.push_back({"SCR.STARTER.PATH_UNSUPPORTED", std::to_string(count) + (count == 1 ? " ticked object is" : " ticked objects are") +
                                                                      " left out of " + s->title + ", because " + *rules.unsupported(path) + "."});
    }
    if (!lights && lasers.empty() && objects.empty() && !screen_tint) {
        return made.refusal = "SCR.STARTER.FLASH_NOTHING: Goal flash would change nothing: turn on the room lights, the screen tint, or tick an object.", made;
    }

    const StarterArg* blue = arg_named(args, "blue_relay");
    const u64 blue_relay = blue != nullptr ? blue->value.bits : 0;
    // a part takes each parameter at the core's targets that it also has
    const auto instantiate_part = [&](const AuthoredGraph& graph, std::string& refusal) -> std::optional<AuthoredGraph> {
        Starter shaped = *s;
        shaped.graph = graph;
        for (StarterParam& p : shaped.params) {
            std::erase_if(p.targets, [&](const StarterTarget& t) {
                const GraphNode* here = graph.node(t.node);
                const GraphNode* core = s->graph.node(t.node);
                return here == nullptr || core == nullptr || here->type != core->type;
            });
        }
        Edit e = instantiate(lib, cat, shaped, gametype, args);
        refusal = e.refusal;
        return std::move(e.graph);
    };

    std::string refusal;
    std::optional<AuthoredGraph> core = instantiate_part(s->graph, refusal);
    if (!core) return made.refusal = refusal, made;
    // the team colours are the template's flash_color literals, read on the instantiated core where the relays are set
    std::array<Colour, 2> team{};
    for (const auto& [t, chain] : listener_chains(*core, blue_relay)) {
        for (const u32 id : chain) {
            const GraphNode& n = *core->node(id);
            if (n.type == kSetVariable && n.variable == "flash_color") {
                team[t] = {literal_real(n, "value.x"), literal_real(n, "value.y"), literal_real(n, "value.z"), literal_real(n, "value.w")};
            }
        }
    }
    const auto finish = [&](AuthoredGraph g, std::string suffix) -> std::string {
        set_colours(g, blue_relay, team, light_strength, light_saturation, tint_strength);
        if (std::string why = repeat_block(g, blinks); !why.empty()) return s->title + ": " + why;
        const std::size_t nodes = projected_set_nodes(g, runtime_lights);
        made.graphs.push_back({std::move(suffix), std::move(g), nodes});
        return {};
    };

    std::vector<u32> tints;
    for (const GraphNode& n : core->nodes) {
        if (n.type == kScreenTint) tints.push_back(n.id);
    }
    for (const u32 id : tints) {
        if (!screen_tint) drop_node(*core, id);
        else if (g_flash_mutant == detail::FlashMutant::TintRestore1 &&
                 std::ranges::any_of(core->data, [&](const DataLink& d) { return d.to == id; })) {
            core->node(id)->literals["restore"] = {PinType::Bool, 1, {}};
        }
    }
    if (TargetSet* models = set_named(*core, "models")) {
        models->rows = lasers;
        // no laser ticked: the lasers' nodes would expand to nothing at export, and a check would judge an unset placeholder
        if (lasers.empty()) {
            const std::vector<u32> units = models->units;
            for (const u32 id : units) drop_node(*core, id);
            std::erase_if(core->target_sets, [](const TargetSet& s) { return s.name == "models"; });
        }
    }
    if (std::string why = finish(std::move(*core), ""); !why.empty()) return made.refusal = why, made;

    const auto light_part = [&](std::size_t k, std::size_t parts) -> std::optional<AuthoredGraph> {
        std::optional<AuthoredGraph> g = instantiate_part(part("lights")->graph, refusal);
        if (!g) return g;
        if (TargetSet* set = set_named(*g, "lights"); set != nullptr && parts > 1) set->shard = std::pair{static_cast<u16>(k), static_cast<u16>(parts)};
        if (k > 0 && g_flash_mutant == detail::FlashMutant::ShardOwnRelay) {
            for (GraphNode& n : g->nodes) {
                if (n.type == kOnEventType) n.literals["event"].bits ^= 0x5a5a;
            }
        }
        if (g_flash_mutant == detail::FlashMutant::ShardNoColourVar) {
            std::vector<u32> sets;
            for (const GraphNode& n : g->nodes) {
                if (n.type == kSetVariable) sets.push_back(n.id);
            }
            for (const u32 id : sets) drop_node(*g, id);
        }
        return g;
    };
    const auto objects_part = [&](std::size_t k, std::size_t parts) -> std::optional<AuthoredGraph> {
        std::optional<AuthoredGraph> g = instantiate_part(part("objects")->graph, refusal);
        if (!g) return g;
        for (TargetSet& set : g->target_sets) {
            for (const ObjectRow& r : objects) {
                if (r.path == set.path) set.rows.push_back(r);
            }
            if (parts > 1) set.shard = std::pair{static_cast<u16>(k), static_cast<u16>(parts)};
        }
        // an unsupported path's set goes with its unit nodes, so the graph holds no node that cannot compile
        std::vector<std::string> unsupported;
        for (const TargetSet& set : g->target_sets) {
            if (set.kind == TargetKind::Objects && set.rows.empty() && rules.unsupported(set.path) != nullptr) unsupported.push_back(set.name);
        }
        for (const std::string& name : unsupported) {
            const std::vector<u32> units = set_named(*g, name)->units;
            for (const u32 id : units) drop_node(*g, id);
            std::erase_if(g->target_sets, [&](const TargetSet& set) { return set.name == name; });
        }
        return g;
    };
    // §4.7: every part fits shard_max_nodes, its listeners, Delays and colour SetVars included. Part 0 takes
    // index % K == 0, so it is the largest; K grows from the rows-only estimate until it fits or each part holds one row.
    const auto parts_fitting = [&](const auto& make_part, std::size_t rows) {
        std::size_t parts = parts_for(rows * 2 * blinks, rules.shard_max_nodes);
        for (; parts < rows; ++parts) {
            std::optional<AuthoredGraph> g = make_part(std::size_t{0}, parts);
            if (!g) break;
            set_colours(*g, blue_relay, team, light_strength, light_saturation, tint_strength);
            if (!repeat_block(*g, blinks).empty() || projected_set_nodes(*g, runtime_lights) <= rules.shard_max_nodes) break;
        }
        return parts;
    };

    if (lights) {
        const std::size_t parts = parts_fitting(light_part, runtime_lights);
        for (std::size_t k = 0; k < parts; ++k) {
            std::optional<AuthoredGraph> g = light_part(k, parts);
            if (!g) return made.refusal = refusal, made;
            if (std::string why = finish(std::move(*g), part_suffix("lights", k, parts)); !why.empty()) return made.refusal = why, made;
        }
    }

    if (!objects.empty()) {
        const std::size_t parts = parts_fitting(objects_part, objects.size());
        for (std::size_t k = 0; k < parts; ++k) {
            std::optional<AuthoredGraph> g = objects_part(k, parts);
            if (!g) return made.refusal = refusal, made;
            if (std::string why = finish(std::move(*g), part_suffix("objects", k, parts)); !why.empty()) return made.refusal = why, made;
        }
    }

    std::size_t largest = 0, light_parts = 0;
    std::string over;
    for (const FlashGraph& f : made.graphs) {
        largest = std::max(largest, f.nodes);
        light_parts += f.suffix.starts_with("_lights");
        if (f.nodes > rules.max_nodes) over += (over.empty() ? "" : ", ") + std::string(f.suffix.empty() ? "core" : f.suffix.substr(1)) + " " + std::to_string(f.nodes);
    }
    if (!over.empty() && g_flash_mutant != detail::FlashMutant::CapOnlyAtExport) {
        made.graphs.clear();
        return made.refusal = "SCR.SET.TOO_LARGE: " + s->title + " would expand past " + std::to_string(rules.max_nodes) +
                              " nodes in one graph (" + over + "); tick fewer objects or lower the blinks.", made;
    }
    made.status = "Goal flash: " + std::to_string(made.graphs.size()) + " graphs; room lights in " + std::to_string(light_parts) +
                  " parts; largest " + std::to_string(largest) + " nodes of at most " + std::to_string(rules.max_nodes) + ".";
    return made;
}

Edit instantiate_starter(const StarterLibrary& lib, const NodeCatalog& cat, std::string_view key, std::string_view gametype,
                         std::span<const StarterArg> args) {
    const Starter* s = lib.find(key);
    if (s == nullptr) return {std::nullopt, "There is no starter graph named '" + std::string(key) + "'."};
    return instantiate(lib, cat, *s, gametype, args);
}

PatternInsert insert_pattern(const StarterLibrary& lib, const NodeCatalog& cat, const AuthoredGraph& into, std::string_view key,
                             std::string_view gametype, std::span<const StarterArg> args, float x, float y) {
    const Starter* p = lib.find_pattern(key);
    if (p == nullptr) return {{std::nullopt, "There is no pattern named '" + std::string(key) + "'."}, {}};
    if (into.entry_order || !into.raw_edges.empty() || !into.raw_functions.empty()) {
        return {{std::nullopt, "Patterns go into your own graphs; this one is an opened stock script."}, {}};
    }
    Edit made = instantiate(lib, cat, *p, gametype, args);
    if (!made.graph) return {std::move(made), {}};
    const AuthoredGraph& pg = *made.graph;
    if (pg.nodes.empty() && pg.comments.empty()) return {{std::nullopt, p->title + " has no nodes to insert."}, {}};
    const u32 base = g_mutant == detail::PatternMutant::InsertKeepsIds ? 0 : into.next_id() - 1;
    // The top-left node lands at the insert point and comments keep their place beside it; only a piece
    // of comments alone anchors on them.
    float left = FLT_MAX, top = FLT_MAX;
    for (const GraphNode& n : pg.nodes) left = std::min(left, n.x), top = std::min(top, n.y);
    if (pg.nodes.empty())
        for (const GraphComment& c : pg.comments) left = std::min(left, c.x), top = std::min(top, c.y);
    const float dx = x - left, dy = y - top;

    AuthoredGraph out = into;
    std::map<std::string, std::string> renamed;
    for (GraphVariable v : pg.variables) {
        const std::string name = unique_variable(into, pg, v.name);
        if (name != v.name) {
            renamed[v.name] = name;
            v.name = name;
            v.hash = 0;
        }
        out.variables.push_back(std::move(v));
    }
    // A graph file's functions come along; one whose name `into` already uses is renamed, as variables are.
    std::map<std::string, std::string> renamed_functions;
    const auto function_taken = [&](const std::string& n) {
        const auto named = [&](const GraphFunction& f) { return f.name == n; };
        return std::ranges::any_of(into.functions, named) || std::ranges::any_of(out.functions, named);
    };
    for (GraphFunction f : pg.functions) {
        std::string name = f.name;
        for (int k = 2; function_taken(name); ++k) name = f.name + "_" + std::to_string(k);
        if (name != f.name) {
            renamed_functions[f.name] = name;
            f.name = std::move(name);
            f.hash = 0;
        }
        f.entry += base;
        out.functions.push_back(std::move(f));
    }
    const auto variable_name = [&](const std::string& n) {
        if (const auto it = renamed.find(n); it != renamed.end()) return it->second;
        if (const auto it = renamed_functions.find(n); it != renamed_functions.end()) return it->second;
        return n;
    };
    PatternInsert result;
    for (GraphNode n : pg.nodes) {
        n.id += base;
        n.x += dx;
        n.y += dy;
        if (!n.variable.empty()) n.variable = variable_name(n.variable);
        result.nodes.push_back(n.id);
        out.nodes.push_back(std::move(n));
    }
    for (GraphComment c : pg.comments) {
        c.id += base;
        c.x += dx;
        c.y += dy;
        out.comments.push_back(std::move(c));
    }
    for (const ExecLink& l : pg.links) out.links.push_back({l.from + base, l.exit, l.to + base});
    for (const DataLink& d : pg.data) out.data.push_back({d.from + base, d.out_port, d.to + base, d.in_port});
    for (const VariableRead& r : pg.reads) out.reads.push_back({variable_name(r.variable), r.node + base, r.port, r.component});
    for (const PlayLink& l : pg.plays) out.plays.push_back({l.from + base, l.to + base, l.skip_on_fast_forward});
    for (const GraphEntryFold& f : pg.entry_folds) out.entry_folds.push_back({f.on_event + base, f.target + base});
    for (GraphAccessorOrder o : pg.accessor_orders) {
        o.node += base;
        out.accessor_orders.push_back(std::move(o));
    }
    for (GraphOperatorOrder o : pg.operator_orders) {
        o.node += base;
        out.operator_orders.push_back(std::move(o));
    }
    for (GraphReroute r : pg.reroutes) {
        r.id += base;
        r.from += base;
        r.to += base;
        r.x += dx;
        r.y += dy;
        out.reroutes.push_back(std::move(r));
    }
    result.edit = {std::move(out), {}};
    return result;
}

PatternInsert insert_graph(const NodeCatalog& cat, const AuthoredGraph& into, const AuthoredGraph& piece, float x, float y) {
    StarterLibrary one;
    Starter& s = one.patterns.emplace_back();
    s.key   = "graph file";
    s.title = "The graph file";
    s.graph = piece;
    if (g_mutant == detail::PatternMutant::DropUnavailable)
        std::erase_if(s.graph.nodes, [&](const GraphNode& n) { return cat.find(n.type) == nullptr; });
    if (g_mutant == detail::PatternMutant::RawInsert) {
        AuthoredGraph out = into;
        out.nodes.insert(out.nodes.end(), s.graph.nodes.begin(), s.graph.nodes.end());
        out.links.insert(out.links.end(), s.graph.links.begin(), s.graph.links.end());
        PatternInsert raw{{std::move(out), {}}, {}};
        for (const GraphNode& n : s.graph.nodes) raw.nodes.push_back(n.id);
        return raw;
    }
    return insert_pattern(one, cat, into, s.key, {}, {}, x, y);
}

void load_user_patterns(const std::filesystem::path& folder, StarterLibrary& lib) {
    std::erase_if(lib.patterns, [](const Starter& s) { return s.mine; });
    std::error_code ec;
    if (folder.empty() || !std::filesystem::is_directory(folder, ec) || g_mutant == detail::PatternMutant::LibrarySkipMine) return;
    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(folder, ec)) {
        if (entry.is_regular_file(ec) && entry.path().extension() == ".ecgraph") files.push_back(entry.path());
    }
    std::ranges::sort(files);
    const ObjectByName no_map = [](std::string_view) -> std::optional<u64> { return std::nullopt; };
    for (const std::filesystem::path& file : files) {
        const std::u8string stem8 = file.stem().u8string();
        const std::string   stem(stem8.begin(), stem8.end());
        std::ifstream in(file, std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (in.bad()) {
            lib.problems.push_back(stem + ".ecgraph: it could not be read.");
            continue;
        }
        Result<GraphFile> read = read_graph_file(text, no_map);
        if (!read.has_value()) {
            lib.problems.push_back(stem + ".ecgraph: " + (read.diagnostics().empty() ? std::string("it is not a graph file.") : read.diagnostics().front().message));
            continue;
        }
        Starter s;
        s.key   = "my:" + stem;
        s.title = stem;
        for (const Diagnostic& note : read.value().notes) {
            if (note.code == "SCR.GRAPHFILE.TITLE") s.title = note.message;
        }
        s.sentence  = "One of my patterns, kept on this PC.";
        s.graph     = std::move(read.value().graph);
        s.mine      = true;
        s.file_text = std::move(text);
        lib.patterns.push_back(std::move(s));
    }
}

namespace {

bool state_without_object(const AuthoredGraph& graph) {
    return std::ranges::any_of(graph.nodes, [](const GraphNode& n) { return keeps_state(n) && n.literals.at("name").bits == 0; });
}

PatternStatus status_of(const Starter& s, const AuthoredGraph& graph, const NodeCatalog& cat, const model::Document& doc,
                        const ProofLedger& ledger, const EventRegistry* events) {
    Result<GeneratedModule> gen = generate(graph, cat, doc, s.key, events);
    if (!gen.has_value()) {
        if (state_without_object(graph)) return {Proof::Unavailable, {}, "Pick an object first: " + s.title + " keeps the state of that object."};
        const std::string why = gen.diagnostics().empty() ? "it does not generate" : gen.diagnostics().front().message;
        return {Proof::Unavailable, {}, s.title + " does not compile: " + why};
    }
    ProofReport report = proof_report(gen.value(), ledger);
    if (g_mutant == detail::PatternMutant::StatusIgnoresGaps) report.gaps.clear(), report.tier = Proof::Proven;
    if (report.gaps.empty()) {
        return {Proof::Proven, {}, "Proven parts: every piece of code this pattern generates, placed as it is here, was proven equal to "
                                   "the game's own. What it does in your match is checked by playing it."};
    }
    std::set<u32> nodes;
    std::string listed;
    for (const ProofGap& gap : report.gaps) {
        if (!nodes.insert(gap.node).second) continue;
        const GraphNode* n = graph.node(gap.node);
        listed += (listed.empty() ? "" : "; ") + (n ? n->type : "node " + std::to_string(gap.node)) + ": " + gap.key + ", " + gap.why;
    }
    return {report.tier == Proof::Proven ? Proof::Unchecked : report.tier, std::move(report.gaps),
            std::to_string(nodes.size()) + " parts were not compared with the game's own scripts in this placement (" + listed +
                "). They export with a warning on Play and Export; play-test them."};
}

}  // namespace

PatternStatus pattern_status(const Starter& s, const NodeCatalog& cat, const ProofLedger& ledger) {
    // No object is picked in the Library, so a kept state is judged by a stand-in name.
    PatternStatus status = status_of(s, with_kept_state_names(s.graph), cat, model::Document{}, ledger, nullptr);
    if (state_without_object(s.graph)) status.sentence = "Pick an object first. " + status.sentence;
    return status;
}

PatternStatus placed_status(const Starter& s, const NodeCatalog& cat, const model::Document& doc, const ProofLedger& ledger,
                            const EventRegistry* events) {
    return status_of(s, s.graph, cat, doc, ledger, events);
}

PatternStatus inserted_status(const Starter& s, const AuthoredGraph& graph, std::span<const u32> nodes, const NodeCatalog& cat,
                              const model::Document& doc, const ProofLedger& ledger, const EventRegistry* events) {
    if (g_mutant == detail::PatternMutant::StatusFromTemplate) return pattern_status(s, cat, ledger);
    const std::set<u32> kept(nodes.begin(), nodes.end());
    const auto gone = [&](u32 id) { return !kept.contains(id); };
    AuthoredGraph placed = graph;
    std::erase_if(placed.nodes, [&](const GraphNode& n) { return gone(n.id); });
    std::erase_if(placed.links, [&](const ExecLink& l) { return gone(l.from) || gone(l.to); });
    std::erase_if(placed.plays, [&](const PlayLink& p) { return gone(p.from) || gone(p.to); });
    std::erase_if(placed.data, [&](const DataLink& d) { return gone(d.from) || gone(d.to); });
    std::erase_if(placed.reads, [&](const VariableRead& r) { return gone(r.node); });
    return status_of(s, placed, cat, doc, ledger, events);
}

namespace detail {
void          set_pattern_mutant(PatternMutant m) noexcept { g_mutant = m; }
PatternMutant pattern_mutant() noexcept { return g_mutant; }
}  // namespace detail

}  // namespace echo::script
