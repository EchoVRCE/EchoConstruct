#include <ui/gamemode_checks.hpp>

#include <echo/foundation/id_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/scripting/published_values.hpp>
#include <echo/scripting/event_registry.hpp>
#include <ui/controller.hpp>
#include <ui/gamemode_display.hpp>
#include <ui/gamemode_screen.hpp>
#include <ui/names.hpp>
#include <ui/net_split.hpp>

#include <algorithm>
#include <bit>
#include <charconv>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace echo::ui::gamemode {

namespace md = model::mode;
using script::AuthoredGraph;
using script::GraphNode;
using script::PinType;
using script::Starter;
using script::StarterParam;

namespace {

detail::ChecksMutant g_mutant = detail::ChecksMutant::None;

void add(std::vector<Diagnostic>& out, Severity severity, std::string code, std::string message, std::string subject = {}) {
    out.push_back({severity, std::move(code), std::move(message), std::move(subject), {}});
}

const Starter* find_pattern(const script::StarterLibrary& lib, std::string_view key) {
    const auto it = std::ranges::find(lib.patterns, key, &Starter::key);
    return it == lib.patterns.end() ? nullptr : &*it;
}

const md::PartArg* find_arg(const md::ModePart& part, std::string_view name) {
    const auto it = std::ranges::find(part.args, name, &md::PartArg::name);
    return it == part.args.end() ? nullptr : &*it;
}

std::optional<double> parse_number(std::string_view text) {
    double v{};
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
    if (ec != std::errc{} || ptr != text.data() + text.size()) return std::nullopt;
    return v;
}

std::optional<u64> parse_hex(std::string_view text) {
    u64 v{};
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), v, 16);
    if (text.empty() || ec != std::errc{} || ptr != text.data() + text.size()) return std::nullopt;
    return v;
}

// An event literal as parts write it: a name, or 0x<hash>.
std::optional<u64> event_hash(std::string_view literal) {
    if (literal.starts_with("0x")) return parse_hex(literal.substr(2));
    if (literal.empty()) return std::nullopt;
    return static_cast<u64>(rad_hash(literal));
}

constexpr std::string_view kUnsentHead = ": nothing on this map or in the stock rules sends '";
constexpr std::string_view kUnsentTail = "', so the part never runs.";

bool is_event_param(const StarterParam& p) { return !p.team && p.type == PinType::Symbol; }

// Every event hash event_roles.tsv names (third column) and every Symbol literal of every stored graph.
std::unordered_set<u64> heard_events(const PartFacts& facts) {
    std::unordered_set<u64> heard;
    std::string_view tsv = facts.event_roles_tsv;
    while (!tsv.empty()) {
        const std::size_t end = std::min(tsv.find('\n'), tsv.size());
        std::string_view line = tsv.substr(0, end);
        tsv.remove_prefix(std::min(end + 1, tsv.size()));
        std::string_view event;
        for (int column = 0; column < 3 && !line.empty(); ++column) {
            const std::size_t tab = line.find('\t');
            event = line.substr(0, tab);
            line.remove_prefix(tab == std::string_view::npos ? line.size() : tab + 1);
        }
        if (event.starts_with("0x")) {
            if (const std::optional<u64> h = parse_hex(event.substr(2))) heard.insert(*h);
        }
    }
    const auto take = [&](const AuthoredGraph& g) {
        for (const GraphNode& n : g.nodes) {
            for (const auto& [port, lit] : n.literals) {
                if (lit.type == PinType::Symbol) heard.insert(lit.bits);
            }
        }
    };
    if (facts.events != nullptr) {
        for (const script::EventRef& e : facts.events->all()) {
            if (!e.sources.empty()) heard.insert(e.hash);
        }
    } else if (facts.graphs != nullptr) {
        for (const std::string& name : facts.graphs->names()) {
            if (const auto g = facts.graphs->get(name)) take(*g);
        }
    }
    return heard;
}

// An event, number or team literal's text; "" for a literal that holds keys, which none of those is.
std::string_view text_of(const foundation::KeyText& literal) {
    if (const auto text = literal.text_form()) return *text;
    return {};
}

// The literal as a person reads it: its keys by name, never hex.
std::string shown_literal(const foundation::KeyText& literal, const model::Document* doc) {
    static const NameTable no_names;
    const DisplayRefs refs = display_refs();
    return shown_key_text(literal, refs.names != nullptr ? *refs.names : no_names, doc);
}

// The object an actor literal names: "actor:<16 hex>" as text, or the one actor key of a literal built here.
std::optional<u64> literal_nodeid(const foundation::KeyText& literal) {
    if (const auto text = literal.text_form()) {
        return text->starts_with("actor:") && text->size() == 22 ? parse_hex(text->substr(6)) : std::nullopt;
    }
    const u64 nodeid = literal.key_value(0);
    if (literal.key_count() != 1 || literal.key_kind(0) != foundation::IdKind::Actor) return std::nullopt;
    if (literal != foundation::KeyText({}, foundation::HexKey(nodeid, foundation::kActor16), foundation::IdKind::Actor)) return std::nullopt;
    return nodeid;
}

bool actor_on_level(const model::Document& doc, const foundation::KeyText& literal) {
    const std::optional<u64> nodeid = literal_nodeid(literal);
    if (!nodeid) return false;
    AuthoredGraph one;
    one.nodes.push_back(GraphNode{.id = 1, .type = "Literal", .literals = {{"v", script::Literal{PinType::Actor, *nodeid, {}}}}});
    const script::Literal resolved = script::actor_refs_from_nodeids(std::move(one), doc).nodes.front().literals.at("v");
    return script::referenced_actor(doc, resolved) != nullptr;
}

// Writes the published team score (NW2): an R15NetSet* node, or a Set Variable of blue_score / red_score. A node that
// writes a value of the mode's own (Team counter) does not.
bool writes_score(const Starter& pattern) {
    const auto writes_own_value = [&](const GraphNode& n) {
        return std::ranges::any_of(pattern.params, [&](const StarterParam& p) {
            return p.own_value && std::ranges::any_of(p.targets, [&](const script::StarterTarget& t) { return t.node == n.id && t.port == "name"; });
        });
    };
    return std::ranges::any_of(pattern.graph.nodes, [&](const GraphNode& n) {
        return (n.type.starts_with("R15NetSet") && !writes_own_value(n)) ||
               (n.type == script::kSetVariableType && (n.variable == "blue_score" || n.variable == "red_score"));
    });
}

// Well-formed UTF-8 (Unicode table 3-7): the second byte's range rules out overlong forms, surrogates (ED A0..BF)
// and anything past U+10FFFF; C0, C1 and F5..FF never lead.
bool valid_utf8(std::string_view s) {
    const bool lax = g_mutant == detail::ChecksMutant::LaxUtf8;
    for (std::size_t i = 0; i < s.size();) {
        const auto b = static_cast<unsigned char>(s[i]);
        std::size_t   len = 0;
        unsigned char lo = 0x80, hi = 0xBF;
        if (b < 0x80) len = 1;
        else if (b >= 0xC2 && b <= 0xDF) len = 2;
        else if (b >= 0xE0 && b <= 0xEF) len = 3, lo = b == 0xE0 ? 0xA0 : 0x80, hi = b == 0xED ? 0x9F : 0xBF;
        else if (b >= 0xF0 && b <= 0xF4) len = 4, lo = b == 0xF0 ? 0x90 : 0x80, hi = b == 0xF4 ? 0x8F : 0xBF;
        if (lax) len = b < 0x80 ? 1 : (b >> 5) == 0x6 ? 2 : (b >> 4) == 0xE ? 3 : (b >> 3) == 0x1E ? 4 : 0, lo = 0x80, hi = 0xBF;
        if (len == 0 || i + len > s.size()) return false;
        for (std::size_t k = 1; k < len; ++k) {
            const auto c = static_cast<unsigned char>(s[i + k]);
            if (k == 1 ? (c < lo || c > hi) : (c & 0xC0) != 0x80) return false;
        }
        i += len;
    }
    return true;
}

// The event as its finding names it: never the 0x<hash> the page's picker stores.
std::string shown_event(const script::EventRegistry& events, const std::string& text, u64 hash) {
    if (!text.starts_with("0x")) return text;
    const script::EventRef* e = events.find(hash);
    return e != nullptr ? script::event_shown_name(*e) : foundation::id_name(hash, foundation::IdKind::Event);
}

std::string unsent_hint(const script::EventRegistry& events, const std::string& text) {
    const script::EventMatch match = script::event_by_name(events, text);
    std::string              names = match.event != nullptr && match.event->name != text ? "'" + match.event->name + "'" : "";
    for (const std::string& name : match.choices) names += (names.empty() ? "'" : " or '") + name + "'";
    return names.empty() ? " Pick an event a trigger volume or a button on this level sends."
                         : " Did you mean " + names + "? Pick it in Map settings > Game mode.";
}

void check_args(std::vector<Diagnostic>& out, const md::ModePart& part, const Starter& pattern, const PartFacts& facts,
                const std::unordered_set<u64>& heard) {
    const std::string subject = part_subject(part.id);
    const std::string who = "'" + pattern.title + "'";
    for (const StarterParam& p : pattern.params) {
        const md::PartArg* arg = find_arg(part, p.name);
        if (arg == nullptr || arg->literal.empty()) {
            if (p.fallback) continue;
            if (p.screen) {   // Build leaves the part out and makes the rest of the mode
                add(out, Severity::Warning, "MODE.PART.ARG",
                    who + " needs a screen for '" + p.name + "', and is left out of the map until then. Pick one in Map settings > Game mode.", subject);
            } else if (p.type == PinType::Actor) {
                add(out, Severity::Blocking, "MODE.PART.ACTOR", who + " needs an object for '" + p.name + "': pick one in Map settings > Game mode.", subject);
            } else {
                add(out, Severity::Blocking, "MODE.PART.ARG", who + " needs a value for '" + p.name + "': set it in Map settings > Game mode.", subject);
            }
            continue;
        }
        const std::string text(text_of(arg->literal));
        const auto bad = [&](std::string why) {
            add(out, Severity::Blocking, "MODE.PART.ARG", who + ": '" + p.name + "' " + why + ". Set it in Map settings > Game mode.", subject);
        };
        if (p.team) {
            if (text != "blue" && text != "orange") bad("is a team, blue or orange, not '" + text + "'");
            continue;
        }
        const bool display_refused = g_mutant == detail::ChecksMutant::DisplayArgsRefused;
        // G5's screen-binding contract decides, exactly as Build resolves the arg.
        if (p.screen && !display_refused) {
            if (facts.doc == nullptr) continue;
            if (const Result<script::ScreenBinding> screen = resolve_screen_arg(*facts.doc, arg->literal); !screen.has_value()) {
                add(out, Severity::Blocking, "MODE.PART.SCREEN",
                    who + ": '" + p.name + "': " + screen.diagnostics().front().message + " Pick the screen in Map settings > Game mode.", subject);
            }
            continue;
        }
        switch (p.type) {
            case PinType::Int:
            case PinType::Real: {
                const std::optional<double> v = parse_number(text);
                if (!v) bad("is a number, not '" + text + "'");
                else if (p.type == PinType::Int && *v != static_cast<double>(static_cast<i64>(*v))) bad("is a whole number, not '" + text + "'");
                else if (p.minimum && *v < *p.minimum) bad("is at least " + std::to_string(static_cast<i64>(*p.minimum)) + ", not " + text);
                break;
            }
            case PinType::Symbol: {
                const std::optional<u64> h = event_hash(text);
                if (!h) bad("is an event: pick one from the list");
                else if (!script::param_hears_event(pattern, p)) break;
                else if (!heard.contains(*h) && facts.events != nullptr) {
                    add(out, Severity::Warning, "MODE.PART.EVENT",
                        who + std::string(kUnsentHead) + shown_event(*facts.events, text, *h) + std::string(kUnsentTail) + unsent_hint(*facts.events, text),
                        subject);
                    out.back().subject_id = *h;
                    out.back().subject_kind = foundation::IdKind::Event;
                } else if (!heard.contains(*h)) {
                    add(out, Severity::Warning, "MODE.PART.EVENT",
                        who + ": nothing on this map or in the stock rules sends or hears '" + text +
                            "', so the part may never run. Check the event's spelling.",
                        subject);
                }
                break;
            }
            case PinType::Actor:
                if (facts.doc != nullptr && !actor_on_level(*facts.doc, arg->literal)) {
                    add(out, Severity::Blocking, "MODE.PART.ACTOR",
                        who + ": '" + p.name + "' names no object on this level (" + shown_literal(arg->literal, facts.doc) +
                            "). Pick one in Map settings > Game mode.",
                        subject);
                }
                break;
            case PinType::FixedText:
                if (display_refused) bad("has a kind parts cannot set yet");
                else if (!valid_utf8(text)) bad("is not valid UTF-8 text");
                break;
            case PinType::SoundSymbol:   // the sound list is asked when the name is set (sound_name_refusal)
                if (text.empty()) bad("is a sound name from the sound list, not empty");
                break;
            default: bad("has a kind parts cannot set yet"); break;
        }
    }
}

// Two score parts on one event and team score twice per event.
void check_duplicates(std::vector<Diagnostic>& out, const md::ModeSpec& spec, const script::StarterLibrary& lib) {
    std::vector<std::pair<std::string, const md::ModePart*>> seen;
    for (const md::ModePart& part : spec.parts) {
        const Starter* pattern = find_pattern(lib, part.pattern);
        if (pattern == nullptr) continue;
        const auto event = std::ranges::find_if(pattern->params, is_event_param);
        const auto team = std::ranges::find_if(pattern->params, &StarterParam::team);
        if (event == pattern->params.end() || team == pattern->params.end()) continue;
        const auto value = [&](const StarterParam& p) {
            const md::PartArg* a = find_arg(part, p.name);
            return a ? std::string(text_of(a->literal)) : (p.fallback ? std::to_string(p.fallback->bits) : std::string());
        };
        const std::string key = part.pattern + '\t' + value(*event) + '\t' + value(*team);
        const auto earlier = std::ranges::find(seen, key, &std::pair<std::string, const md::ModePart*>::first);
        if (earlier != seen.end()) {
            add(out, Severity::Warning, "MODE.PART.DUPLICATE",
                "'" + pattern->title + "' is in the mode twice for the same event and team, so each event scores twice. Remove one.",
                part_subject(part.id));
        } else {
            seen.emplace_back(key, &part);
        }
    }
}

void check_graph_state(std::vector<Diagnostic>& out, const md::ModeSpec& spec, GraphState state) {
    const bool logic = !spec.template_key.empty() || !spec.parts.empty();
    switch (state) {
        case GraphState::NotBuilt:
            if (logic) add(out, Severity::Blocking, "MODE.GRAPH.STALE", "The mode's rules aren't finished. Look at Game mode for what is still open.");
            break;
        case GraphState::Stale:
            add(out, Severity::Blocking, "MODE.GRAPH.STALE", "The mode's last change isn't in its rules yet. Look at Game mode for what is still open.");
            break;
        case GraphState::Edited:
            add(out, Severity::Warning, "MODE.GRAPH.EDITED",
                "You changed the mode's script by hand, so changes under Game mode no longer reach it.");
            break;
        case GraphState::Missing:
            add(out, Severity::Blocking, "MODE.GRAPH.MISSING", "The mode's script is gone from the map. Fix puts it back.");
            break;
        case GraphState::Legacy:
            add(out, Severity::Warning, "MODE.GRAPH.LEGACY",
                "The mode's rules come from an older editor and go wrong with more than one player. Fix brings them up to date.");
            break;
        case GraphState::Orphan:
            add(out, Severity::Warning, "MODE.GRAPH.ORPHAN", "The mode has no rules left, but the old ones still run. Fix removes them.");
            break;
        case GraphState::Current: break;
    }
}

bool calls_a_function(const AuthoredGraph& g) {
    return std::ranges::any_of(g.nodes, [](const GraphNode& n) { return n.type == script::kCallFunctionType; });
}

void check_gates(std::vector<Diagnostic>& out, const md::ModeSpec& spec, const PartFacts& facts) {
    const std::string_view family =
        facts.request_family.empty() ? std::string_view(spec.family) : facts.request_family;
    for (const HostGraph& h : facts.host_graphs) {
        if (h.graph == nullptr) continue;
        // Legacy already names this graph's ungated request: one finding per problem.
        if (h.mode_graph && facts.graph_state == GraphState::Legacy) continue;
        if (g_mutant == detail::ChecksMutant::CallCountsAsGate && calls_a_function(*h.graph)) continue;
        if (requests_gated(*h.graph, family, facts.event_roles_tsv)) continue;
        const bool build_fixes = h.mode_graph && facts.graph_state != GraphState::Edited;
        // Ruling 2: an ungated authority send runs on every machine in multiplayer, so it blocks Play and Export.
        add(out, Severity::Warning, "MODE.NET.UNGATED",
            "'" + h.name + "' " + (ungated_net_write(*h.graph, family, facts.event_roles_tsv) ? "writes a networked value" : "sends a round request") +
                " on every machine, asking the " + std::string(family) + " rules to act (end the round, score): in multiplayer each player's machine would send it. " +
                (build_fixes ? std::string("Build puts the server check in front.") : std::string("Fix adds the server check in front.")),
            (build_fixes ? "mode:" : "graph:") + h.name);
    }
}

const dist::Identity* public_identity(std::span<const dist::Identity> identities, std::string_view family) {
    const auto it = std::ranges::find_if(identities, [&](const dist::Identity& i) { return i.family == family && i.variant == "public"; });
    return it == identities.end() ? nullptr : &*it;
}

// The game's arena script lets nobody into a public match once about this much of the round is left.
constexpr f32 kNoJoiningBelow = 105.f;

void check_short_rounds(std::vector<Diagnostic>& out, const md::ModeSpec& spec) {
    const bool own_rules = spec.rules_graph != 0 || !spec.template_key.empty() || !spec.parts.empty();
    if (spec.family != "arena" || spec.server_rules.value_or(!own_rules)) return;
    if (!spec.gametypes.empty() && std::ranges::all_of(spec.gametypes, [](const std::string& g) { return g.ends_with("_private"); })) return;
    const auto it = spec.rules.find({model::rules::File::ArenaRules, "round_rules|round_time"});
    if (it == spec.rules.end() || std::strtof(it->second.c_str(), nullptr) >= kNoJoiningBelow) return;
    add(out, Severity::Info, "MODE.ROUNDS.NO_JOINING",
        "Rounds of a public match are shorter than 105 seconds. If the map's scripts run the match on a server, nobody can join once a round runs. "
        "Make the rounds longer, or let the server's own rules run the match in Game mode.");
}

// Exact compare, case included: the game's lists are exact, so 'social_2.0' is not 'Social_2.0'.
void check_gametypes(std::vector<Diagnostic>& out, const md::ModeSpec& spec, std::span<const dist::Identity> identities) {
    if (identities.empty()) return;
    const dist::Identity* stock = public_identity(identities, spec.family);
    for (auto it = spec.gametypes.begin(); it != spec.gametypes.end(); ++it) {
        if (std::find(spec.gametypes.begin(), it, *it) != it) continue;
        if (g_mutant == detail::ChecksMutant::AnyNameKnown || dist::classify_gametype(identities, *it) != dist::GametypeClass::Novel) continue;
        add(out, Severity::Warning, "MODE.GAMETYPE.NOVEL",
            "The game knows no kind of game '" + *it + "' (the name must match exactly, case included), so it runs the map as none of arena, "
                "combat or social, and whether a round starts is unchecked. Use " +
                (stock ? "'" + stock->gametype + "' (" + stock->label + ")" : std::string("a listed kind of game")) + " and keep '" + spec.name +
                "' as the mode's name.",
            "gametype:" + *it);
    }
}

// A stock writer exports under its own asset, so only a graph that is none of them races the stock rules.
void check_write_races(std::vector<Diagnostic>& out, const PartFacts& facts) {
    if (facts.published_values.empty()) return;
    std::unordered_map<u64, const script::PublishedValue*> by_hash;
    for (const script::PublishedValue& v : facts.published_values) by_hash.emplace(v.hash, &v);
    for (const HostGraph& h : facts.host_graphs) {
        if (h.graph == nullptr) continue;
        std::unordered_set<u64> raced;
        for (const GraphNode& n : h.graph->nodes) {
            if (!n.type.starts_with("R15NetSet")) continue;
            const auto name = n.literals.find(std::string("name"));
            if (name == n.literals.end()) continue;
            const auto value = by_hash.find(name->second.bits);
            if (value == by_hash.end() || raced.contains(value->first)) continue;
            const script::PublishedValue& pv = *value->second;
            if (g_mutant == detail::ChecksMutant::ExemptAll || std::ranges::find(pv.writers, h.asset) != pv.writers.end()) continue;
            raced.insert(value->first);
            add(out, Severity::Warning, "GM.VALUE.WRITE_RACE",
                "'" + h.name + "' (node " + std::to_string(n.id) + ") writes " + pv.label + " ('" + pv.net_name +
                    "'), which the stock rules also write: the last write wins, so screens can show either. Keep it if that is meant; "
                    "otherwise declare an own value under Own values and write that instead.",
                "graph:" + h.name);
        }
    }
}

std::string value_list(const Starter& s, const std::vector<md::PartArg>& args) {
    std::string out;
    for (const StarterParam& p : s.params) {
        const md::PartArg* a = nullptr;
        for (const md::PartArg& x : args) {
            if (x.name == p.name) a = &x;
        }
        std::string v = a ? shown_literal(a->literal, nullptr) : (p.fallback ? (p.type == PinType::Real ? std::to_string(std::bit_cast<float>(static_cast<u32>(p.fallback->bits)))
                                                                                 : std::to_string(static_cast<i64>(p.fallback->bits)))
                                                     : std::string("?"));
        if (p.team && !a && p.fallback) v = p.fallback->bits == 0 ? "blue" : "orange";
        out += (out.empty() ? "" : ", ") + p.name + " " + v;
    }
    return out;
}

}  // namespace

std::optional<u64> part_event_hash(const foundation::KeyText& literal) {
    if (const auto text = literal.text_form()) return event_hash(*text);
    // A hash built here is its one key, spelled 0x<16 hex> as a file holds it.
    const u64 hash = literal.key_value(0);
    if (literal.key_count() != 1 || literal != foundation::KeyText({}, foundation::HexKey(hash, foundation::k0xHex16), literal.key_kind(0))) {
        return std::nullopt;
    }
    return hash;
}

std::optional<std::string> unsent_event_of(const Diagnostic& d) {
    if (d.code != "MODE.PART.EVENT") return std::nullopt;
    const std::size_t head = d.message.find(kUnsentHead);
    const std::size_t tail = d.message.rfind(kUnsentTail);
    if (head == std::string::npos || tail == std::string::npos || tail < head + kUnsentHead.size()) return std::nullopt;
    return d.message.substr(head + kUnsentHead.size(), tail - head - kUnsentHead.size());
}

std::string part_subject(u32 part_id) { return "part:" + std::to_string(part_id); }

std::optional<u32> part_of_subject(std::string_view subject) {
    if (!subject.starts_with("part:")) return std::nullopt;
    u32 id{};
    const std::string_view digits = subject.substr(5);
    const auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), id);
    if (digits.empty() || ec != std::errc{} || ptr != digits.data() + digits.size()) return std::nullopt;
    return id;
}

std::vector<Diagnostic> part_issues(const md::ModeSpec& spec, const PartFacts& facts) {
    std::vector<Diagnostic> out;
    if (!facts.mode_load_error.empty() && g_mutant != detail::ChecksMutant::ModeFileSilent) {
        add(out, Severity::Blocking, "MODE.FILE.UNREADABLE",
            "The level's .mode file did not load (" + std::string(facts.mode_load_error) +
                "), so its custom mode is not shown and Save leaves the file as it is. Change the mode here to replace the file, or fix "
                "the file by hand and reopen the level.");
    }
    if (facts.library == nullptr) {
        if (!spec.parts.empty()) {
            add(out, Severity::Info, "MODE.PART.UNCHECKED", "The pattern library (data/templates/graphs) did not load, so the mode's parts are not checked.");
        }
    } else {
        const script::StarterLibrary& lib = *facts.library;
        const std::vector<script::StarterOffer> offers = script::patterns_for(lib, spec.family);
        const std::unordered_set<u64> heard = heard_events(facts);
        for (const md::ModePart& part : spec.parts) {
            const std::string subject = part_subject(part.id);
            const Starter* pattern = find_pattern(lib, part.pattern);
            if (pattern == nullptr) {
                add(out, Severity::Warning, "MODE.PART.UNKNOWN", "The part '" + part.pattern + "' is not in the pattern library, so it cannot be built or checked. Build removes it "
                    "(Undo brings it back), or Remove it now.", subject);
                continue;
            }
            const auto offer = std::ranges::find(offers, pattern, &script::StarterOffer::starter);
            if (g_mutant != detail::ChecksMutant::IgnoreFamily && (offer == offers.end() || !offer->available)) {
                add(out, Severity::Blocking, "MODE.PART.FAMILY",
                    "'" + pattern->title + "' does not run on " + spec.family + " maps" +
                        (offer != offers.end() && !offer->sentence.empty() ? ": " + offer->sentence : std::string(".")) + " Remove it.",
                    subject);
            }
            check_args(out, part, *pattern, facts, heard);
            if (writes_score(*pattern)) {
                add(out, Severity::Warning, "MODE.NET.WRITES",
                    "'" + pattern->title + "' writes the team score itself, and only the stock rules may (they send it to every player). "
                    "Remove it, and score with a part that asks the rules for points.",
                    subject);
            }
            if (spec.family == "social") {
                add(out, Severity::Warning, "MODE.SOCIAL.LOGIC", "'" + pattern->title + "' is not proven to run on social maps.", subject);
            }
        }
        check_duplicates(out, spec, lib);
        if (facts.doc != nullptr) {
            for (DisplayFinding& f : display_findings(*facts.doc, spec, lib)) {
                add(out, Severity::Warning, std::move(f.code), std::move(f.message), f.part_id != 0 ? part_subject(f.part_id) : std::string());
            }
        }
    }
    if (facts.graph_state) check_graph_state(out, spec, *facts.graph_state);
    check_gates(out, spec, facts);
    check_gametypes(out, spec, facts.identities);
    check_short_rounds(out, spec);
    check_write_races(out, facts);
    if (facts.doc != nullptr) {
        const std::string_view family = facts.request_family.empty() ? std::string_view(spec.family) : facts.request_family;
        for (net::NetFinding& f : net::graph_net_findings(facts.host_graphs, *facts.doc, family, facts.event_roles_tsv)) {
            add(out, net::finding_severity(f.code), std::move(f.code), std::move(f.message), "graph:" + f.graph);
        }
    }
    if (facts.project_events != nullptr && g_mutant != detail::ChecksMutant::UnnamedEventSilent) {
        for (const HostGraph& h : facts.host_graphs) {
            for (const script::UnnamedListen& u : script::unnamed_listened_events(*h.graph, facts.project_events)) {
                add(out, Severity::Warning, "SCR.EVENT.UNNAMED",
                    "Script graph '" + h.name + "' (node " + std::to_string(u.node) + ") listens to an event nothing in the game or this project has "
                        "a name for, so it would never run. Pick the event by name, or let a trigger volume or button on this map send it.",
                    "graph:" + h.name);
            }
        }
    }
    if (facts.spawns_per_team && spec.team_size > 0 && spec.family != "social") {
        const std::array<u32, 2>& have = *facts.spawns_per_team;
        if (have[0] < spec.team_size || have[1] < spec.team_size) {
            add(out, Severity::Warning, "MODE.SPAWNS.SHORT",
                "Teams of " + std::to_string(spec.team_size) + " need " + std::to_string(spec.team_size) +
                    " spawn points each; this map has " + std::to_string(have[0]) + " blue and " + std::to_string(have[1]) + " orange.");
        }
    }
    if (spec.family == "combat" && spec.kind == md::ModeKind::Custom && spec.template_key.empty()) {
        const bool ends_round = facts.library != nullptr && std::ranges::any_of(spec.parts, [&](const md::ModePart& p) {
            const Starter* s = find_pattern(*facts.library, p.pattern);
            return s != nullptr && s->ends_round;
        });
        if (!ends_round) {
            add(out, spec.rules.empty() ? Severity::Info : Severity::Warning, "MODE.WIN.NONE",
                spec.rules.empty() ? "No part ends the round: the stock combat clock decides when a round ends."
                                   : "No part ends the round and the stock rules are edited: check that a round can still end.");
        }
    }
    return out;
}

std::string win_sentence(const md::ModeSpec& spec, const model::rules::Edits& edits, const script::StarterLibrary& lib) {
    std::vector<std::string> rules;
    if (!spec.template_key.empty()) {
        const auto it = std::ranges::find(lib.starters, spec.template_key, &Starter::key);
        if (it != lib.starters.end()) {
            std::string values;
            for (const md::ModeSetting& s : spec.settings) {
                values += (values.empty() ? "" : ", ") + s.label + " " + (s.value_literal.empty() ? s.default_literal : s.value_literal);
            }
            rules.push_back(it->title + (values.empty() ? "" : " (" + values + ")") + ": " + it->sentence);
        }
    }
    for (const md::ModePart& part : spec.parts) {
        const Starter* pattern = find_pattern(lib, part.pattern);
        if (pattern == nullptr || !pattern->ends_round) continue;
        rules.push_back(pattern->title + " (" + value_list(*pattern, part.args) + "): " + pattern->sentence);
    }
    if (rules.empty()) {
        if (spec.family == "social") return "Nobody wins: social maps have no rounds.";
        return "The stock " + spec.family + " rules decide who wins" + (edits.empty() ? std::string(".") : std::string(", with your rule changes."));
    }
    if (rules.size() == 1) return rules.front();
    std::string out = "Whichever comes first ends the round:";
    for (const std::string& r : rules) out += " " + r;
    return out;
}

Status remove_part(EditorController& c, u32 part_id) {
    md::ModeSpec spec = c.session().mode_spec();
    auto it = std::ranges::find(spec.parts, part_id, &md::ModePart::id);
    if (it == spec.parts.end()) {
        return Status(std::vector{Diagnostic{Severity::Blocking, "MODE.PART.GONE", "That part is no longer in the mode.", part_subject(part_id), {}}});
    }
    if (g_mutant == detail::ChecksMutant::FixRemoveWrongPart) it = spec.parts.begin() == it && spec.parts.size() > 1 ? it + 1 : spec.parts.begin();
    spec.parts.erase(it);
    return c.set_mode(std::move(spec), std::nullopt, "Remove part");
}

const IdentityTable& identity_table() {
    static const IdentityTable table = [] {
        const std::filesystem::path path = EditorController::kits_directory().parent_path() / "modes" / "identities.tsv";
        std::ifstream               in(path, std::ios::binary);
        if (!in) return IdentityTable{{}, "The list of kinds of game is missing (" + echo::path_utf8(path) + "): only Custom is offered."};
        std::ostringstream text;
        text << in.rdbuf();
        Result<std::vector<dist::Identity>> parsed = dist::parse_identities(text.str());
        if (!parsed.ok()) return IdentityTable{{}, parsed.diagnostics().front().message};
        return IdentityTable{std::move(parsed.value()), {}};
    }();
    return table;
}

std::string own_gametype(const md::ModeSpec& spec, std::span<const dist::Identity> identities) {
    if (spec.gametypes.empty()) return {};
    const dist::Identity* known = dist::find_identity(identities, spec.gametypes.front());
    return known == nullptr || known->family == spec.family ? spec.gametypes.front() : std::string();
}

std::string played_gametype(const EditorController& c) {
    const md::ModeSpec mode = c.mode();
    std::string        chosen = c.session().gametype();
    if (chosen.empty() && mode.kind == md::ModeKind::Custom) chosen = own_gametype(mode, identity_table().rows);
    return dist::effective_gametype(c.play_preset().gametype, chosen);
}

std::string runs_as(const md::ModeSpec& spec, std::span<const dist::Identity> identities) {
    const dist::Identity* stock = public_identity(identities, spec.family);
    std::string gametype = own_gametype(spec, identities);
    if (gametype.empty() && stock) gametype = stock->gametype;
    if (gametype.empty()) return "the " + spec.family + " stock rules";
    if (const dist::Identity* known = dist::find_identity(identities, gametype)) return known->label + " ('" + gametype + "')";
    if (identities.empty()) return "'" + gametype + "'";
    return "'" + gametype + "', which is none of arena, combat or social";
}

namespace detail {
void         set_checks_mutant(ChecksMutant m) noexcept { g_mutant = m; }
ChecksMutant checks_mutant() noexcept { return g_mutant; }
}  // namespace detail

}  // namespace echo::ui::gamemode
