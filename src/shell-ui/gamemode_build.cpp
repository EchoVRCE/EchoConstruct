#include <ui/gamemode_build.hpp>
#include <echo/foundation/id_name.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/gamemode_view.hpp>
#include <ui/v02_copy.hpp>
#include <echo/persistence/feature_origins.hpp>
#include <ui/value_sources.hpp>

#include <echo/assembler/script_stage.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/distribution/play.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/level_settings.hpp>
#include <echo/persistence/project.hpp>
#include <ui/controller.hpp>
#include <ui/gamemode_checks.hpp>
#include <ui/gamemode_presets.hpp>
#include <ui/gamemode_screen.hpp>
#include <ui/gated_insert.hpp>
#include <ui/mode_templates.hpp>
#include <ui/script_export.hpp>
#include <ui/session.hpp>
#include <ui/stock_scripts.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <bit>
#include <charconv>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace echo::ui::gamemode {

namespace fs = std::filesystem;
namespace md = model::mode;
using script::AuthoredGraph;
using script::GraphNode;

namespace {

detail::BuildMutant g_mutant = detail::BuildMutant::None;
bool g_events_unchecked = false;
bool g_dangling_refuses = false;
std::string         g_codegen_salt;

constexpr std::string_view kBranch = "Branch";
constexpr std::string_view kServerExpression = "R15NetGameExpression";
constexpr std::string_view kSendGlobal = "SendEventGlobalNode";
constexpr u32              kPlayExit = ~0u;

// patterns.tsv no longer has the part's pattern, so it can be neither built nor checked: Build drops it.
bool dangling(const md::ModePart& part, const script::StarterLibrary& library) { return library.find_pattern(part.pattern) == nullptr; }

Diagnostic blocking(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    return d;
}

Status refuse(std::string code, std::string message) { return Status(std::vector{blocking(std::move(code), std::move(message))}); }

u64 fnv1a(std::string_view bytes, u64 h = 0xcbf29ce484222325ull) {
    for (const char ch : bytes) h = (h ^ static_cast<u8>(ch)) * 0x100000001b3ull;
    return h;
}

bool client_request(std::string_view family, u64 hash) {
    if (g_mutant == detail::BuildMutant::ClientRequestsOff) return false;
    if (g_mutant == detail::BuildMutant::ClientRequestsAll) return true;
    return std::ranges::any_of(kClientRequests, [&](const ClientRequest& r) { return r.family == family && r.hash == hash; });
}

// A family with no request rows (social) reads every family's: a request name sent there still asks some rules to
// act on every machine, so the gate and the check fail safe. A client request is skipped per its own row's family,
// so the fallback skips it too.
std::unordered_set<u64> request_hashes(std::string_view tsv, std::string_view family, bool any_family = false) {
    std::unordered_set<u64> out;
    bool family_rows = false;
    std::size_t at = 0;
    while (at < tsv.size()) {
        std::size_t end = tsv.find('\n', at);
        if (end == std::string_view::npos) end = tsv.size();
        std::string_view line = tsv.substr(at, end - at);
        at = end + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        std::vector<std::string_view> cols;
        for (std::size_t c = 0; cols.size() < 3;) {
            const std::size_t tab = line.find('\t', c);
            cols.push_back(line.substr(c, tab == std::string_view::npos ? std::string_view::npos : tab - c));
            if (tab == std::string_view::npos) break;
            c = tab + 1;
        }
        if (cols.size() < 3 || cols[0] != "request" || (cols[1] != family && !any_family) || !cols[2].starts_with("0x")) continue;
        u64 hash{};
        const auto [ptr, ec] = std::from_chars(cols[2].data() + 2, cols[2].data() + cols[2].size(), hash, 16);
        if (ec != std::errc{} || ptr != cols[2].data() + cols[2].size()) continue;
        family_rows = true;
        if (!client_request(cols[1], hash)) out.insert(hash);
    }
    if (!family_rows && !any_family && g_mutant != detail::BuildMutant::NoRequestFallback) return request_hashes(tsv, family, true);
    return out;
}

constexpr auto& kSendPorts = script::kEventSendPorts;

// The sends that may carry a family request: a request name literal, or a name wired in. No catalogue node is a
// constant, so a wired name cannot be proven safe and counts as a request.
std::unordered_set<u32> request_sends(const AuthoredGraph& g, const std::unordered_set<u64>& requests) {
    std::unordered_set<u32> out;
    if (requests.empty()) return out;
    const bool global_only = g_mutant == detail::BuildMutant::GlobalSendsOnly;
    std::set<std::pair<u32, std::string_view>> wired_ports;
    for (const script::DataLink& d : g.data) wired_ports.emplace(d.to, d.in_port);
    for (const script::VariableRead& r : g.reads) wired_ports.emplace(r.node, r.port);
    for (const GraphNode& n : g.nodes) {
        const auto send = std::ranges::find(kSendPorts, std::string_view(n.type), &std::pair<std::string_view, std::string_view>::first);
        if (send == std::end(kSendPorts) || (global_only && n.type != kSendGlobal)) continue;
        const std::string_view port = send->second;
        const bool wired = wired_ports.contains({n.id, port});
        const auto name = n.literals.find(std::string(port));
        if ((wired && !global_only) || (name != n.literals.end() && requests.contains(name->second.bits))) out.insert(n.id);
    }
    return out;
}

bool authority_net_write(std::string_view type) {
    if (g_mutant == detail::BuildMutant::AuthorityRequestsOnly) return false;
    if (g_mutant == detail::BuildMutant::AuthorityNetsetPrefix) return type.starts_with("R15NetSet");
    return std::ranges::find(kAuthorityNetWrites, type) != kAuthorityNetWrites.end();
}

std::unordered_set<u32> authority_set(const AuthoredGraph& g, std::string_view family, std::string_view event_roles_tsv) {
    std::unordered_set<u32> out = request_sends(g, request_hashes(event_roles_tsv, family));
    for (const GraphNode& n : g.nodes) {
        if (authority_net_write(n.type)) out.insert(n.id);
    }
    return out;
}

constexpr std::string_view kTextWriters[] = {"SetText2Node",        "SetLocalizedTextNode",         "SetTextDateNode",
                                             "SetTextTimeNode",     "SetTextFontSizeNode",          "AppendTextNode",
                                             "Debug2DTextNode",     "Debug3DTextNode",              "R15NetDocumentSetTextNode",
                                             "R15NetSetNewsTextUINode", "R15NetSetServiceStatusTextUINode", "R15SetScannerTextUINode",
                                             "R15DialoguePOISetTextNode"};

}  // namespace

bool is_display_node(const GraphNode& n) {
    return script::screen_node_for_type(n.type).has_value() || std::ranges::find(kTextWriters, std::string_view(n.type)) != std::end(kTextWriters) ||
           n.type.starts_with("R15UI");
}

namespace {

std::unordered_map<u32, u32> server_exits(const AuthoredGraph&, const std::unordered_map<u32, const GraphNode*>&);

using ExecIndex = std::unordered_map<u32, std::vector<std::pair<u32, u32>>>;   // from -> (exit, to)

ExecIndex exec_index(const AuthoredGraph& g) {
    ExecIndex out;
    for (const script::ExecLink& l : g.links) out[l.from].push_back({l.exit, l.to});
    for (const script::PlayLink& p : g.plays) out[p.from].push_back({kPlayExit, p.to});
    return out;
}

template <class SkipEdge>
std::unordered_set<u32> reach(const ExecIndex& index, std::vector<u32> frontier, SkipEdge skip) {
    std::unordered_set<u32> seen(frontier.begin(), frontier.end());
    while (!frontier.empty()) {
        const u32 at = frontier.back();
        frontier.pop_back();
        const auto out = index.find(at);
        if (out == index.end()) continue;
        for (const auto& [exit, to] : out->second) {
            if (!skip(at, exit) && seen.insert(to).second) frontier.push_back(to);
        }
    }
    return seen;
}

struct AuthorityExit {
    u32                     entry{};
    u32                     exit{};
    std::unordered_set<u32> reached;
};

// Every OnStart / OnEvent exit from which an authority send is exec-reachable, in node order. `ungated_only`
// walks past no server test, so an exit already gated is left out. `entries`, when given, limits the entries.
std::vector<AuthorityExit> authority_exits(const AuthoredGraph& g, const std::unordered_set<u32>& sends, bool ungated_only = false,
                                           std::span<const u32> entries = {}) {
    std::vector<AuthorityExit> out;
    if (sends.empty()) return out;
    const ExecIndex index = exec_index(g);
    std::unordered_map<u32, const GraphNode*> by_id;
    for (const GraphNode& n : g.nodes) by_id.emplace(n.id, &n);
    std::unordered_map<u32, u32> gates;
    if (ungated_only) gates = server_exits(g, by_id);
    const auto server_edge = [&](u32 from, u32 exit) {
        const auto gate = gates.find(from);
        return gate != gates.end() && gate->second == exit;
    };
    for (const GraphNode& entry : g.nodes) {
        if (entry.type != script::kOnStartType && entry.type != script::kOnEventType) continue;
        if (!entries.empty() && std::ranges::find(entries, entry.id) == entries.end()) continue;
        const auto out_links = index.find(entry.id);
        if (out_links == index.end()) continue;
        std::map<u32, std::vector<u32>> by_exit;
        for (const auto& [exit, to] : out_links->second) by_exit[exit].push_back(to);
        for (auto& [exit, starts] : by_exit) {
            std::unordered_set<u32> reached = reach(index, starts, server_edge);
            if (std::ranges::any_of(reached, [&](u32 id) { return sends.contains(id); })) out.push_back({entry.id, exit, std::move(reached)});
        }
    }
    return out;
}

// The first display node (lowest id) one of `exits` reaches before any server exit: the gate on it would hide it.
std::optional<MixedChain> first_mixed(const AuthoredGraph& g, std::span<const AuthorityExit> exits) {
    for (const AuthorityExit& a : exits) {
        std::optional<u32> display;
        for (const u32 id : a.reached) {
            const GraphNode* n = g.node(id);
            if (n != nullptr && is_display_node(*n) && (!display || id < *display)) display = id;
        }
        if (display) return MixedChain{a.entry, *display};
    }
    return std::nullopt;
}

std::vector<GateSite> gate_exits(AuthoredGraph& g, std::span<const AuthorityExit> exits) {
    std::vector<GateSite> sites;
    for (const AuthorityExit& a : exits) {
        const GraphNode* entry = g.node(a.entry);
        float successor_x = entry->x + 400.0f;
        for (const script::ExecLink& l : g.links) {
            if (l.from == a.entry && l.exit == a.exit) {
                if (const GraphNode* to = g.node(l.to)) successor_x = std::min(successor_x, to->x);
            }
        }
        const float y = entry->y;
        GateSite site{a.entry, 0, 0};
        site.expr = g.next_id();
        g.nodes.push_back(GraphNode{.id = site.expr, .type = std::string(kServerExpression), .x = successor_x - 300.0f, .y = y + 160.0f});
        site.branch = g.next_id();
        g.nodes.push_back(GraphNode{.id = site.branch, .type = std::string(kBranch), .x = successor_x - 160.0f, .y = y});
        const u32 continue_exit = g_mutant == detail::BuildMutant::GateWrongExit ? 1 : 0;
        for (script::ExecLink& l : g.links) {
            if (l.from == a.entry && l.exit == a.exit) l = {site.branch, continue_exit, l.to};
        }
        g.links.push_back({a.entry, a.exit, site.branch});
        g.data.push_back({site.expr, "isserver", site.branch, "condition"});
        sites.push_back(site);
    }
    return sites;
}

std::optional<double> parse_number(std::string_view text) {
    double v{};
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
    if (ec != std::errc{} || ptr != text.data() + text.size()) return std::nullopt;
    return v;
}

// A name, number or choice literal's text; "" for a literal that holds keys, which none of those is.
std::string_view text_of(const foundation::KeyText& literal) {
    if (const auto text = literal.text_form()) return *text;
    return {};
}

// An actor parameter's literal for the object with this nodeid, refused when it is not on the level.
Result<script::Literal> actor_part_literal(const script::StarterParam& p, u64 nodeid, const model::Document& doc) {
    AuthoredGraph one;
    one.nodes.push_back(GraphNode{.id = 1, .type = "Literal", .literals = {{"v", script::Literal{p.type, nodeid, {}}}}});
    script::Literal lit = script::actor_refs_from_nodeids(std::move(one), doc).nodes.front().literals.at("v");
    if (script::referenced_actor(doc, lit) == nullptr) {
        return Result<script::Literal>(std::vector{blocking("GM.BUILD.ARG", "'" + p.name + "' names no object on this level (" +
                                                                                foundation::id_name(nodeid, foundation::IdKind::Actor) + ")")});
    }
    return lit;
}

// A part's text literal as the pattern parameter takes it; a screen parameter goes through resolve_screen_arg instead.
Result<script::Literal> part_text_literal(const script::StarterParam& p, const std::string& text, const model::Document& doc) {
    const auto bad = [&](std::string why) {
        return Result<script::Literal>(std::vector{blocking("GM.BUILD.ARG", "'" + p.name + "' " + why)});
    };
    if (p.team) {
        if (text == "blue") return script::Literal{script::PinType::Int, 0, {}};
        if (text == "orange") return script::Literal{script::PinType::Int, 1, {}};
        return bad("is a team: blue or orange, not '" + text + "'");
    }
    switch (p.type) {
    case script::PinType::Int:
    case script::PinType::Real: {
        const std::optional<double> v = parse_number(text);
        if (!v) return bad("is a number, not '" + text + "'");
        if (p.type == script::PinType::Real) return script::Literal{p.type, std::bit_cast<u32>(static_cast<float>(*v)), {}};
        if (*v != static_cast<double>(static_cast<i64>(*v))) return bad("is a whole number, not '" + text + "'");
        return script::Literal{p.type, static_cast<u64>(static_cast<i64>(*v)), {}};
    }
    case script::PinType::Symbol: {
        if (!text.starts_with("0x")) return script::Literal{p.type, static_cast<u64>(rad_hash(text)), {}};
        u64 v{};
        const auto [ptr, ec] = std::from_chars(text.data() + 2, text.data() + text.size(), v, 16);
        if (ec != std::errc{} || ptr != text.data() + text.size()) return bad("is an event: pick one from the list");
        return script::Literal{p.type, v, {}};
    }
    case script::PinType::Actor: {
        u64 nodeid{};
        const std::string_view hex = std::string_view(text).substr(std::min<std::size_t>(text.size(), 6));
        const auto [ptr, ec] = std::from_chars(hex.data(), hex.data() + hex.size(), nodeid, 16);
        if (!text.starts_with("actor:") || hex.size() != 16 || ec != std::errc{} || ptr != hex.data() + hex.size()) {
            return bad("names an object as actor:<16 hex digits>, not '" + text + "'");
        }
        return actor_part_literal(p, nodeid, doc);
    }
    case script::PinType::FixedText:
        return script::Literal{p.type, 0, text, text.empty()};
    case script::PinType::SoundSymbol:   // the name was checked against the sound list when it was set
        if (text.empty()) return bad("is a sound name from the sound list, not empty");
        return script::Literal{p.type, script::sound_name_id(text), {}};
    default:
        return bad("has a kind parts cannot set yet");
    }
}

// A part's literal as the pattern parameter takes it. A literal built in this session holds keys only when it names
// an object (actor:<nodeid>); one read back from a file is text.
Result<script::Literal> part_literal(const script::StarterParam& p, const foundation::KeyText& literal, const model::Document& doc) {
    if (const auto text = literal.text_form()) return part_text_literal(p, std::string(*text), doc);
    const u64 nodeid = literal.key_value(0);
    const bool actor_only = literal.key_count() == 1 && literal.key_kind(0) == foundation::IdKind::Actor &&
                            literal == foundation::KeyText({}, foundation::HexKey(nodeid, foundation::kActor16), foundation::IdKind::Actor);
    if (p.type != script::PinType::Actor || p.team || !actor_only) {
        return Result<script::Literal>(std::vector{blocking("GM.BUILD.ARG", "'" + p.name + "' is set to an object, which it does not take")});
    }
    return actor_part_literal(p, nodeid, doc);
}

// A value table key's per-team member: when the key is one of the pair the pattern's team param writes on the same
// port (blue_score/red_score), the part's team picks the member (N1 composition).
u64 team_member(const script::Starter& pattern, const script::StarterParam& p, u64 hash, std::optional<script::Team> team) {
    if (!team) return hash;
    for (const script::StarterParam& q : pattern.params) {
        if (!q.team) continue;
        for (const script::StarterTarget& t : q.targets) {
            const bool same_port = std::ranges::any_of(p.targets, [&](const script::StarterTarget& v) { return v.node == t.node && v.port == t.port; });
            if (!same_port || t.team_values.size() != 2) continue;
            if (hash == t.team_values[0].bits || hash == t.team_values[1].bits) return t.team_values[*team == script::Team::Orange ? 1 : 0].bits;
        }
    }
    return hash;
}

// A value param's literal: an offered published_values.tsv key on the mode's family, or own:<name> (design N1), the
// per-team member picked by the part's team.
Result<script::Literal> value_literal(const script::Starter& pattern, const script::StarterParam& p, const std::string& text, const md::ModeSpec& spec,
                                      std::optional<script::Team> team) {
    const auto refuse = [](std::string code, std::string message) { return Result<script::Literal>(std::vector{blocking(std::move(code), std::move(message))}); };
    const std::string shows = p.value_class == "R15NetReal" ? "a clock (a real value)" : "a whole number (an int value)";
    if (text.starts_with("own:")) {
        const std::string name = text.substr(4);
        if (!script::valid_own_name(name)) {
            return refuse("GM.PART.VALUE_UNKNOWN", "'" + text + "' is not an own value: own:<name>, the name 1 to 40 lower-case letters, digits or _, starting with a letter.");
        }
        const auto declared = std::ranges::find(spec.own_values, name, &md::OwnValue::name);
        if (declared != spec.own_values.end() && declared->node_class != p.value_class) {
            return refuse("GM.PART.VALUE_CLASS", "own:" + name + " is declared " + declared->node_class + ", and this part shows " + shows + ".");
        }
        return script::Literal{script::PinType::Symbol, script::own_value_hash(name, team), {}};
    }
    const script::PublishedValue* v = script::find_value(published_values_table(), text);
    if (v == nullptr || !values::offered(*v)) {
        return refuse("GM.PART.VALUE_UNKNOWN", "No offered value '" + text + "': give a key ec_read gamemode lists under `values`, or own:<name>.");
    }
    if (v->node_class != p.value_class) {
        return refuse("GM.PART.VALUE_CLASS", "'" + v->label + "' is read by " + v->node_class + ", and this part shows " + shows + ".");
    }
    if (std::ranges::find(v->families, spec.family) == v->families.end()) {
        return refuse("GM.PART.VALUE_FAMILY", "'" + v->label + "' is not published on " + spec.family + " maps.");
    }
    return script::Literal{script::PinType::Symbol, team_member(pattern, p, v->hash, team), {}};
}

std::optional<ActorId> mode_host(const EditorController& c) {
    if (const std::optional<ActorId> pinned = c.session().level_script_host()) return pinned;
    return script::level_script_owner(c.session().document());
}

std::optional<u64> asset_of(std::string_view map, std::string_view graph) {
    const Result<keys::MapScopedKey> key = script::script_asset_key(map, graph);
    if (!key.has_value()) return std::nullopt;
    return static_cast<u64>(key.value().hash);
}

bool attached_on(const EditorController& c, const script::GraphStore& store, ActorId host, u64 asset) {
    const std::vector<script::Attached> rows = script::attached_scripts(c.session().document(), store, c.session().export_map_name());
    return std::ranges::any_of(rows, [&](const script::Attached& a) { return a.actor == host && a.asset == asset; });
}

std::string fresh_name(const script::GraphStore& store, const std::string& base) {
    if (store.get(base) == nullptr) return base;
    for (int k = 2;; ++k) {
        std::string name = base + "_" + std::to_string(k);
        if (store.get(name) == nullptr) return name;
    }
}

// The first-slice graph as Build wrote it: the starter with the values stamped in template_built.
std::optional<u64> legacy_body_hash(const md::ModeSpec& spec, const script::StarterLibrary& library) {
    const script::Starter* starter = library.find(spec.template_key);
    const script::NodeCatalog* catalog = script_catalog();
    if (starter == nullptr || catalog == nullptr) return std::nullopt;
    md::ModeSpec at_build = spec;
    // The settings pairs come first and are always text: a stamp built here is read up to its first key.
    std::string_view stamp;
    if (const auto text = spec.template_built.text_form()) {
        stamp = *text;
    } else {
        bool first = true;
        spec.template_built.for_each_part([&](const foundation::KeyText::Part& part) {
            if (first) stamp = part.text;
            first = false;
        });
    }
    while (!stamp.empty()) {
        const std::size_t semi = stamp.find(';');
        const std::string_view pair = stamp.substr(0, semi);
        stamp = semi == std::string_view::npos ? std::string_view() : stamp.substr(semi + 1);
        const std::size_t eq = pair.find('=');
        if (eq == std::string_view::npos) continue;
        for (md::ModeSetting& s : at_build.settings) {
            if (s.key == pair.substr(0, eq)) s.value_literal = std::string(pair.substr(eq + 1));
        }
    }
    script::Edit made = script::instantiate_starter(library, *catalog, spec.template_key, spec.family, template_args(at_build, *starter));
    if (!made.graph) return std::nullopt;
    return graph_body_hash(*made.graph);
}

Status submit(EditorController& c, std::vector<persist::AuthoredCommand> parts, md::ModeSpec next, const std::string& label,
              std::optional<model::rules::Edits> rules = std::nullopt) {
    if (parts.empty()) return c.set_mode(std::move(next), std::move(rules), label);
    Result<persist::AuthoredCommand> compound = persist::author_compound(std::move(parts), label);
    if (!compound.has_value()) return Status(std::vector<Diagnostic>(compound.diagnostics().begin(), compound.diagnostics().end()));
    if (g_mutant == detail::BuildMutant::TwoUndoSteps) {
        if (Status s = c.submit_command(std::move(compound.value()), label); !s.ok()) return s;
        return c.set_mode(std::move(next), std::move(rules), label);
    }
    return c.submit_with_mode(std::move(compound.value()), std::move(next), label, std::move(rules));
}

}  // namespace

std::vector<u64> end_requests(std::string_view tsv, std::string_view family) {
    std::vector<u64> out;
    std::size_t at = 0;
    while (at < tsv.size()) {
        std::size_t end = tsv.find('\n', at);
        if (end == std::string_view::npos) end = tsv.size();
        std::string_view line = tsv.substr(at, end - at);
        at = end + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        std::vector<std::string_view> cols;
        for (std::size_t c = 0;;) {
            const std::size_t tab = line.find('\t', c);
            cols.push_back(line.substr(c, tab == std::string_view::npos ? std::string_view::npos : tab - c));
            if (tab == std::string_view::npos) break;
            c = tab + 1;
        }
        if (cols.size() < 6 || cols[0] != "request" || cols[1] != family || !cols[2].starts_with("0x") || !cols[5].starts_with("round_end")) continue;
        u64 hash{};
        const auto [ptr, ec] = std::from_chars(cols[2].data() + 2, cols[2].data() + cols[2].size(), hash, 16);
        if (ec == std::errc{} && ptr == cols[2].data() + cols[2].size()) out.push_back(hash);
    }
    return out;
}

u64 graph_body_hash(const AuthoredGraph& graph) {
    if (g_mutant == detail::BuildMutant::HashGeneratedCpp) {
        if (const script::NodeCatalog* catalog = script_catalog()) {
            const Result<script::GeneratedModule> gen = script::generate(graph, *catalog, model::Document{}, "mode");
            if (gen.has_value()) return fnv1a(g_codegen_salt, fnv1a(gen.value().cpp));
        }
    }
    AuthoredGraph body = graph;
    for (GraphNode& n : body.nodes) n.x = n.y = 0.0f;
    body.comments.clear();
    return fnv1a(script::serialize(body));
}

u64 graph_body_hash(const AuthoredGraph& graph, const model::Document& doc) { return graph_body_hash(script::actor_refs_to_nodeids(graph, doc)); }

std::string_view event_roles_text() {
    static const std::string text = [] {
        const std::optional<fs::path> dir = find_stock_script_data();
        if (!dir) return std::string();
        std::ifstream in(*dir / "event_roles.tsv", std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }();
    return text;
}

const script::StarterLibrary* mode_starter_library(std::string* error) {
    static std::string why;
    static const std::optional<script::StarterLibrary> library = []() -> std::optional<script::StarterLibrary> {
        const script::NodeCatalog* catalog = script_catalog(&why);
        if (catalog == nullptr) return std::nullopt;
        wchar_t exe[MAX_PATH]{};
        fs::path folder;
        if (GetModuleFileNameW(nullptr, exe, MAX_PATH) != 0) folder = fs::path(exe).parent_path() / "templates" / "graphs";
        if (!fs::exists(folder / "starters.tsv")) {
            if (const auto data = find_stock_script_data()) folder = data->parent_path() / "templates" / "graphs";
        }
        Result<script::StarterLibrary> loaded = script::load_starters(folder, *catalog);
        if (!loaded.has_value()) {
            why = loaded.diagnostics().front().message;
            return std::nullopt;
        }
        return std::move(loaded.value());
    }();
    if (error != nullptr) *error = why;
    return library ? &*library : nullptr;
}

const std::vector<script::PublishedValue>& published_values_table() {
    static const std::vector<script::PublishedValue> table = [] {
        std::string why;
        const script::NodeCatalog* catalog = script_catalog(&why);
        const std::optional<fs::path> scripts = find_stock_script_data();
        if (catalog == nullptr || !scripts) return std::vector<script::PublishedValue>{};
        const auto read = [](const fs::path& p) {
            std::ifstream in(p, std::ios::binary);
            return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        };
        Result<std::vector<script::PublishedValue>> loaded = script::load_published_values(
            read(EditorController::kits_directory().parent_path() / "modes" / "published_values.tsv"), *catalog,
            read(*scripts / "lift_census.tsv"));
        return loaded.has_value() ? std::move(loaded.value()) : std::vector<script::PublishedValue>{};
    }();
    return table;
}

void read_mode_tables() {
    (void)mode_starter_library();
    (void)published_values_table();
    (void)identity_table();
    (void)combat_submode_keys();
    (void)ingame_checked();
}

std::optional<Diagnostic> build_refusal(const md::ModeSpec& spec) {
    if (spec.template_key.empty() && spec.parts.empty()) {
        return blocking("GM.BUILD.EMPTY", "The mode has no rule and no part, so there is nothing to play. Choose a mode in Map settings > Game mode.");
    }
    if (spec.family == "social") {
        return blocking("GM.BUILD.SOCIAL", "Social maps take tuning and objects only: no rule logic is proven to run on social.");
    }
    return std::nullopt;
}

Result<BuildPlan> plan_mode_graph(const md::ModeSpec& spec, const model::Document& doc, const script::StarterLibrary& library,
                                  const script::NodeCatalog& catalog) {
    return plan_mode_graph(spec, doc, library, catalog, event_roles_text());
}

Result<BuildPlan> plan_mode_graph(const md::ModeSpec& spec, const model::Document& doc, const script::StarterLibrary& library,
                                  const script::NodeCatalog& catalog, std::string_view event_roles_tsv) {
    using R = Result<BuildPlan>;
    if (std::optional<Diagnostic> refused = build_refusal(spec)) return R(std::vector{std::move(*refused)});
    if (catalog.find(kBranch) == nullptr || catalog.find(kServerExpression) == nullptr || event_roles_tsv.empty()) {
        return R(std::vector{blocking("GM.BUILD.CATALOG", "The node catalogue or event_roles.tsv lacks the server check, so this mode's rules can't be made. Install the editor again.")});
    }
    BuildPlan plan;
    plan.graph_name = (spec.name.empty() ? std::string("mode") : spec.name) + "_mode";
    if (!spec.template_key.empty()) {
        const script::Starter* starter = library.find(spec.template_key);
        if (starter == nullptr) return R(std::vector{blocking("GM.BUILD.STARTER", "No starter '" + spec.template_key + "' in starters.tsv.")});
        script::Edit made = script::instantiate_starter(library, catalog, spec.template_key, spec.family, template_args(spec, *starter));
        if (!made.graph) return R(std::vector{blocking("GM.BUILD.STARTER", made.refusal)});
        plan.graph = std::move(*made.graph);
    }
    const u32 first_part_node = plan.graph.next_id();
    std::map<u32, std::string> part_of;   // first node id of each part -> its label
    std::vector<std::string>   dropped;   // parts whose pattern is gone: build_steps removes them from the spec
    for (std::size_t k = 0; k < spec.parts.size(); ++k) {
        const md::ModePart& part = spec.parts[k];
        const std::string label = "part " + std::to_string(part.id) + " (" + part.pattern + ")";
        const script::Starter* pattern = library.find_pattern(part.pattern);
        if (pattern == nullptr) {
            if (g_dangling_refuses) return R(std::vector{blocking("GM.BUILD.UNKNOWN", "The " + label + " names no pattern in patterns.tsv.")});
            dropped.push_back(label);
            continue;
        }
        // A screen is the author's pick on the page (a preset cannot name one), so a part still waiting for it is left
        // out and the rest of the mode builds; the page lists the pick, and the next Build adds the part.
        const auto screen_unpicked = [&](const script::StarterParam& p) {
            if (!p.screen || p.fallback || script::param_optional(*pattern, p)) return false;
            const auto given = std::ranges::find(part.args, p.name, &md::PartArg::name);
            return given == part.args.end() || given->literal.empty();
        };
        if (g_mutant != detail::BuildMutant::UnpickedScreenRefuses && std::ranges::any_of(pattern->params, screen_unpicked)) {
            plan.waiting.push_back(label);
            continue;
        }
        std::vector<script::StarterArg> args;
        std::optional<u32> text_cap;   // the narrowest bound text element
        const script::StarterParam* value_param = nullptr;
        std::optional<script::Team> team;   // composes own and table value names and team request pairs (N1, N2)
        if (const auto tp = std::ranges::find_if(pattern->params, &script::StarterParam::team); tp != pattern->params.end()) {
            const auto given = std::ranges::find(part.args, tp->name, &md::PartArg::name);
            const bool orange = given != part.args.end() && !given->literal.empty() ? given->literal == "orange" : tp->fallback && tp->fallback->bits == 1;
            team = orange ? script::Team::Orange : script::Team::Blue;
        }
        for (const script::StarterParam& p : pattern->params) {
            const auto given = std::ranges::find(part.args, p.name, &md::PartArg::name);
            if (given == part.args.end() || given->literal.empty()) {
                if (!p.fallback && !script::param_optional(*pattern, p)) return R(std::vector{blocking("GM.BUILD.ARG", "The " + label + " needs '" + p.name + "' set.")});
                continue;
            }
            const std::string given_text(text_of(given->literal));
            if (p.own_value) {
                const auto declared = std::ranges::find(spec.own_values, given_text, &md::OwnValue::name);
                if (!script::valid_own_name(given_text)) {
                    return R(std::vector{blocking("GM.PART.VALUE_UNKNOWN", "The " + label + ": '" + given_text +
                                                                               "' is not an own value name: 1 to 40 lower-case letters, digits or _, starting with a letter.")});
                }
                if (declared != spec.own_values.end() && declared->node_class != "R15NetInt") {
                    return R(std::vector{blocking("GM.PART.VALUE_CLASS", "The " + label + ": own:" + given_text + " is declared " + declared->node_class +
                                                                             ", and this part counts a whole number (an int value).")});
                }
                args.push_back({p.name, script::Literal{script::PinType::Symbol, script::own_value_hash(given_text, team), {}}});
                continue;
            }
            if (!p.choices.empty() && !p.trigger) {
                const auto picked = std::ranges::find(p.choices, given_text, &script::StarterChoice::label);
                if (picked == p.choices.end()) {
                    std::string labels;
                    for (const script::StarterChoice& c : p.choices) labels += (labels.empty() ? "" : ", ") + c.label;
                    return R(std::vector{blocking("GM.BUILD.ARG", "The " + label + ": '" + p.name + "' is one of " + labels + ", not '" + given_text + "'.")});
                }
                const u64 member = picked->orange && team == script::Team::Orange ? picked->orange->bits : picked->value.bits;
                const std::vector<u64> ends = end_requests(event_roles_tsv, spec.family);
                if (pattern->ends_round && member != 0 && std::ranges::find(ends, member) == ends.end()) {
                    return R(std::vector{blocking("GM.BUILD.ARG", "The " + label + ": '" + picked->label + "' is not an end or win request of the " + spec.family +
                                                                      " rules; pick round_end, or send other requests with request_on_event.")});
                }
                args.push_back({p.name, picked->value});
                continue;
            }
            if (p.screen) {
                Result<script::ScreenBinding> screen = resolve_screen_arg(doc, given->literal);
                if (!screen.has_value()) return R(std::vector{blocking("GM.BUILD.ARG", "The " + label + ": " + screen.diagnostics().front().message)});
                if (const std::optional<u32> cap = screen_text_cap(doc, screen.value()); cap && (!text_cap || *cap < *text_cap)) text_cap = cap;
                args.push_back({p.name, {}, std::move(screen.value())});
                continue;
            }
            if (!p.value_class.empty()) {
                Result<script::Literal> value = value_literal(*pattern, p, given_text, spec, team);
                if (!value.has_value()) {
                    const Diagnostic& d = value.diagnostics().front();
                    return R(std::vector{blocking(d.code, "The " + label + ": " + d.message)});
                }
                value_param = &p;
                args.push_back({p.name, std::move(value.value())});
                continue;
            }
            Result<script::Literal> lit = part_literal(p, given->literal, doc);
            if (!lit.has_value()) return R(std::vector{blocking("GM.BUILD.ARG", "The " + label + ": " + lit.diagnostics().front().message)});
            if (p.request && !request_hashes(event_roles_tsv, spec.family).contains(lit.value().bits)) {
                return R(std::vector{blocking("GM.BUILD.ARG", "The " + label + ": '" + given_text + "' is not a request the " + spec.family +
                                                                  " rules hear (event_roles.tsv request rows).")});
            }
            args.push_back({p.name, std::move(lit.value())});
        }
        if (value_param != nullptr && text_cap && g_mutant != detail::BuildMutant::SkipValueCap) {
            // What the pattern writes, whatever the row's own format: value_clock m:ss, value_seconds seconds.
            const std::string_view written = values::part_format(part.pattern, value_param->value_class);
            const bool clock = written == "mmss";
            const u32 width = script::format_width(written);
            if (width > *text_cap) {
                return R(std::vector{blocking("GM.PART.VALUE_CAP", "The " + label + " can write " + std::to_string(width) + " characters (" +
                                                                       (clock ? "a clock" : written == "seconds" ? "a number of seconds" : "a whole number") + "), and its text element holds " +
                                                                       std::to_string(*text_cap) + ". Bind a text element with room for " +
                                                                       std::to_string(width) + ".")});
            }
        }
        if (value_param != nullptr && g_mutant == detail::BuildMutant::DropValuePart) continue;
        const u32 first = plan.graph.next_id();
        script::PatternInsert inserted = script::insert_pattern(library, catalog, plan.graph, part.pattern, spec.family, args, 0.0f,
                                                                700.0f * static_cast<float>(k + 1));
        if (!inserted.edit.graph) return R(std::vector{blocking("GM.BUILD.PATTERN", "The " + label + ": " + inserted.edit.refusal)});
        plan.graph = std::move(*inserted.edit.graph);
        part_of[first] = label;
    }
    if (spec.template_key.empty() && plan.waiting.size() + dropped.size() == spec.parts.size()) {
        if (plan.waiting.empty()) {
            std::string names;
            for (const std::string& label : dropped) names += (names.empty() ? "" : ", ") + label;
            return R(std::vector{blocking("GM.BUILD.UNKNOWN", "No part of the mode is in the pattern library (" + names +
                                                                  "), so there is nothing to build. Remove them, or add a part.")});
        }
        return R(std::vector{blocking("GM.BUILD.EMPTY", "Every part waits for its screen: select the screen, then add the part again.")});
    }
    if (const std::optional<MixedChain> mixed = mixed_chain(plan.graph, spec.family, event_roles_tsv)) {
        const auto owner = part_of.upper_bound(mixed->entry);
        const std::string who = mixed->entry < first_part_node || owner == part_of.begin() ? "the starter" : "the " + std::prev(owner)->second;
        return R(std::vector{blocking("GM.BUILD.MIXED", "In " + who + ", one chain both asks the rules for a result and shows " +
                                                             plan.graph.node(mixed->display)->type +
                                                             ": the server check would hide the display on every other machine. "
                                                             "Keep requests and displays in separate parts.")});
    }
    std::vector<AuthorityExit> exits = authority_exits(plan.graph, authority_set(plan.graph, spec.family, event_roles_tsv), true);
    if (g_mutant == detail::BuildMutant::SkipStarterGate) std::erase_if(exits, [&](const AuthorityExit& a) { return a.entry < first_part_node; });
    if (g_mutant != detail::BuildMutant::SkipServerGate) plan.gates = gate_exits(plan.graph, exits);
    // The gate covers OnStart / OnEvent chains only; a request hanging off any other root would ship ungated.
    const bool gate_mutated = g_mutant == detail::BuildMutant::SkipServerGate || g_mutant == detail::BuildMutant::SkipStarterGate ||
                              g_mutant == detail::BuildMutant::GateWrongExit || g_mutant == detail::BuildMutant::BuildSkipsRecheck;
    if (!gate_mutated && !requests_gated(plan.graph, spec.family, event_roles_tsv)) {
        return R(std::vector{blocking("GM.BUILD.UNGATED", "A request in the mode graph does not start at an On Start or On Event, so the "
                                                          "server check cannot be put in front of it.")});
    }
    plan.body_hash = graph_body_hash(plan.graph, doc);
    md::ModeSpec kept = spec;
    std::erase_if(kept.parts, [&](const md::ModePart& p) { return dangling(p, library); });
    plan.values = md::mode_values(kept);
    return plan;
}

std::optional<MixedChain> mixed_chain(const AuthoredGraph& g, std::string_view family, std::string_view event_roles_tsv) {
    if (g_mutant == detail::BuildMutant::MixedChainAllowed) return std::nullopt;
    return first_mixed(g, authority_exits(g, authority_set(g, family, event_roles_tsv)));
}

std::vector<GateSite> server_gate(AuthoredGraph& g, std::string_view family, std::string_view event_roles_tsv, const script::NodeCatalog&,
                                  std::span<const u32> entries) {
    return gate_exits(g, authority_exits(g, authority_set(g, family, event_roles_tsv), true, entries));
}

std::vector<u32> gate_inserted_sends(script::Edit& edit, const script::NodeCatalog& catalog, std::string_view family,
                                     std::span<const u32> inserted, std::string_view event_roles_tsv) {
    if (!edit.graph || g_mutant == detail::BuildMutant::InsertSkipsGate) return {};
    if (event_roles_tsv.empty()) event_roles_tsv = event_roles_text();
    std::vector<u32> ids;
    for (const GateSite& site : server_gate(*edit.graph, family, event_roles_tsv, catalog, inserted)) {
        ids.push_back(site.expr);
        ids.push_back(site.branch);
    }
    return ids;
}

Status gate_graph(EditorController& c, script::GraphStore& store, const script::NodeCatalog& catalog, const std::string& name) {
    const std::shared_ptr<const AuthoredGraph> before = store.get(name);
    if (before == nullptr) return refuse("GM.GATE.NO_GRAPH", "There is no graph '" + name + "' to put the server check in.");
    const std::string family = request_family(c);
    if (const std::optional<MixedChain> mixed = first_mixed(*before, authority_exits(*before, authority_set(*before, family, event_roles_text()), true))) {
        const GraphNode* display = before->node(mixed->display);
        return refuse("GM.GATE.MIXED", "'" + name + "' writes the screen (" + display->type + ") on the same thread as a server-only action, "
                                       "so the server check would hide it on every other headset. Split this thread: put the screen "
                                       "writes on their own OnStart.");
    }
    AuthoredGraph after = *before;
    const std::vector<GateSite> sites = server_gate(after, family, event_roles_text(), catalog);
    if (!requests_gated(after, family, event_roles_text())) {
        return refuse("GM.GATE.UNREACHED", "'" + name + "' sends a request that does not start at an On Start or On Event, so the server "
                                           "check cannot be added for you: put it behind a Branch on R15NetGameExpression.isserver (exit True).");
    }
    if (sites.empty()) return {};
    const std::string label = "Add server gate to " + name;
    persist::AuthoredCommand authored{
        std::make_unique<script::GraphEditCommand>(c.session().graphs(), name, before, std::make_shared<const AuthoredGraph>(std::move(after)), label),
        persist::JournaledCommand{std::string(kGraphEditKind), {}}};
    return c.submit_command(std::move(authored), label);
}

namespace {

// Each stock server test, mapped to the exit it runs on the server. The shipped scripts wire every form:
// Branch on isserver (08317e89); R15NetIsServerNode and R15NetIsDedicatedNode, exit 0 (08317e89 ends and resets the
// match there; the ambient scripts 1348b672 and 793ea474 play client sounds on exit 1); Branch on
// EqualInteger(BoolToInteger(isserver), 0) (08317e89, 71aa8b79 run client work on its exit 0, so exit 1 is the server's).
std::unordered_map<u32, u32> server_exits(const AuthoredGraph& g, const std::unordered_map<u32, const GraphNode*>& by_id) {
    std::unordered_map<u32, std::vector<const script::DataLink*>> inputs;
    for (const script::DataLink& d : g.data) inputs[d.to].push_back(&d);
    const auto input = [&](u32 to, std::string_view port) -> const script::DataLink* {
        const auto in = inputs.find(to);
        if (in == inputs.end()) return nullptr;
        const auto d = std::ranges::find(in->second, port, &script::DataLink::in_port);
        return d == in->second.end() ? nullptr : *d;
    };
    const auto from_type = [&](const script::DataLink* d, std::string_view type, std::string_view port) {
        if (d == nullptr || d->out_port != port) return false;
        const auto n = by_id.find(d->from);
        return n != by_id.end() && n->second->type == type;
    };
    // isserver == k through BoolToInteger -> EqualInteger: the value the server test must have for exit 0.
    const auto compared_server = [&](const script::DataLink* condition) -> std::optional<bool> {
        if (!from_type(condition, "EqualInteger", "result")) return std::nullopt;
        const GraphNode& equal = *by_id.at(condition->from);
        for (const auto [fed, other] : {std::pair{"a", "b"}, std::pair{"b", "a"}}) {
            const script::DataLink* to_int = input(equal.id, fed);
            if (!from_type(to_int, "BoolToInteger", "result") || !from_type(input(to_int->from, "value"), kServerExpression, "isserver")) continue;
            const auto k = equal.literals.find(other);
            if (input(equal.id, other) != nullptr || k == equal.literals.end() || k->second.type != script::PinType::Int || k->second.bits > 1) {
                return std::nullopt;
            }
            return k->second.bits == 1;
        }
        return std::nullopt;
    };
    std::unordered_map<u32, u32> exits;
    for (const GraphNode& n : g.nodes) {
        if (n.type == "R15NetIsServerNode" || n.type == "R15NetIsDedicatedNode") {
            exits.emplace(n.id, 0);
        } else if (n.type == kBranch) {
            const script::DataLink* condition = input(n.id, "condition");
            if (from_type(condition, kServerExpression, "isserver")) {
                exits.emplace(n.id, 0);
            } else if (const std::optional<bool> server_when_true = compared_server(condition)) {
                exits.emplace(n.id, *server_when_true ? 0 : 1);
            }
        }
    }
    return exits;
}

}  // namespace

std::unordered_map<u32, u32> server_exit_map(const AuthoredGraph& g) {
    std::unordered_map<u32, const GraphNode*> by_id;
    for (const GraphNode& n : g.nodes) by_id.emplace(n.id, &n);
    return server_exits(g, by_id);
}

std::vector<u32> authority_sends(const AuthoredGraph& g, std::string_view family, std::string_view event_roles_tsv) {
    const std::unordered_set<u32> sends = authority_set(g, family, event_roles_tsv);
    std::vector<u32> out(sends.begin(), sends.end());
    std::ranges::sort(out);
    return out;
}

bool requests_gated(const AuthoredGraph& g, std::string_view family, std::string_view event_roles_tsv) {
    return ungated_authority_sends(g, family, event_roles_tsv).empty();
}

bool ungated_net_write(const AuthoredGraph& g, std::string_view family, std::string_view event_roles_tsv) {
    return std::ranges::any_of(ungated_authority_sends(g, family, event_roles_tsv), [&](u32 id) { return authority_net_write(g.node(id)->type); });
}

std::vector<u32> ungated_authority_sends(const AuthoredGraph& g, std::string_view family, std::string_view event_roles_tsv) {
    const std::unordered_set<u32> sends = authority_set(g, family, event_roles_tsv);
    if (sends.empty()) return {};
    std::unordered_map<u32, const GraphNode*> by_id;
    for (const GraphNode& n : g.nodes) by_id.emplace(n.id, &n);
    const std::unordered_map<u32, u32> gates = server_exits(g, by_id);
    std::unordered_set<u32> targets;
    for (const script::ExecLink& l : g.links) targets.insert(l.to);
    for (const script::PlayLink& p : g.plays) targets.insert(p.to);
    std::vector<u32> roots;
    for (const GraphNode& n : g.nodes) {
        if (!targets.contains(n.id)) roots.push_back(n.id);
    }
    const std::unordered_set<u32> ungated = reach(exec_index(g), std::move(roots), [&](u32 from, u32 exit) {
        const auto gate = gates.find(from);
        return gate != gates.end() && (gate->second == exit || g_mutant == detail::BuildMutant::GateBothServerExits);
    });
    std::vector<u32> out;
    for (const u32 id : ungated) {
        if (sends.contains(id)) out.push_back(id);
    }
    std::ranges::sort(out);
    return out;
}

std::optional<std::string> mode_graph_name(const md::ModeSpec& spec, const script::GraphStore& store, std::string_view map) {
    if (spec.rules_graph == 0) return std::nullopt;
    for (const std::string& name : store.names()) {
        if (asset_of(map, name) == spec.rules_graph) return name;
    }
    return std::nullopt;
}

std::string_view graph_state_name(GraphState s) noexcept {
    switch (s) {
    case GraphState::NotBuilt: return "not_built";
    case GraphState::Current: return "current";
    case GraphState::Stale: return "stale";
    case GraphState::Edited: return "edited";
    case GraphState::Missing: return "missing";
    case GraphState::Legacy: return "legacy";
    case GraphState::Orphan: return "orphan";
    }
    return "unknown";
}

namespace {
// The one object `built` was built with that is no longer on the map; nullopt for none or several.
std::optional<u64> removed_object(const foundation::KeyText& built, const model::Document& doc) {
    constexpr std::string_view kActor = "actor:";
    std::set<u64> removed;
    const auto look_up = [&](u64 nodeid) {
        if (model::find_actor_by_nodeid(doc, static_cast<ActorNameHash>(nodeid)) == nullptr) removed.insert(nodeid);
    };
    built.for_each_part([&](const foundation::KeyText::Part& part) {
        if (part.is_key && part.kind == foundation::IdKind::Actor) look_up(part.value);
        for (std::size_t at = part.text.find(kActor); at != std::string_view::npos; at = part.text.find(kActor, at + 1)) {
            if (const std::optional<u64> nodeid = foundation::parse_hex(part.text.substr(at + kActor.size(), 16))) look_up(*nodeid);
        }
    });
    return removed.size() == 1 ? std::optional(*removed.begin()) : std::nullopt;
}

// Build's one edited-graph test: the body Build recorded, else, for a graph built before Build recorded one, the body
// `built` builds now. Without the library nothing proves the graph is Build's, so it reads as edited.
bool edited_after_build(const md::ModeSpec& built, const AuthoredGraph& graph, const model::Document& doc, const script::StarterLibrary* library) {
    if (built.built_body_hash == 0) return library == nullptr || legacy_body_hash(built, *library) != graph_body_hash(graph, doc);
    AuthoredGraph saved = script::actor_refs_to_nodeids(graph, doc);
    if (graph_body_hash(saved) == built.built_body_hash) return false;
    // Deleting the mode's screen is no change to its script, though the script no longer finds it.
    const std::optional<u64> removed = removed_object(built.template_built, doc);
    if (!removed) return true;
    for (GraphNode& n : saved.nodes) {
        for (auto& [port, literal] : n.literals) {
            if (literal.type == script::PinType::Actor && literal.bits == script::kMissingActor && !literal.game_none) literal.bits = *removed;
        }
    }
    return graph_body_hash(saved) != built.built_body_hash;
}
}  // namespace

GraphState graph_state(const md::ModeSpec& spec, const script::GraphStore* store, const script::StarterLibrary& library,
                       const EditorController& c) {
    const std::optional<ActorId> host = mode_host(c);
    const bool attached = store != nullptr && host && spec.rules_graph != 0 && attached_on(c, *store, *host, spec.rules_graph);
    if (spec.template_key.empty() && spec.parts.empty()) {
        return !spec.template_built.empty() && attached ? GraphState::Orphan : GraphState::NotBuilt;
    }
    if (spec.template_built.empty() || spec.rules_graph == 0) return GraphState::NotBuilt;
    const std::optional<std::string> name = store ? mode_graph_name(spec, *store, c.session().export_map_name()) : std::nullopt;
    const std::shared_ptr<const AuthoredGraph> graph = name ? store->get(*name) : nullptr;
    if (graph == nullptr || !attached) return GraphState::Missing;
    if (edited_after_build(spec, *graph, c.document(), &library)) return GraphState::Edited;
    if (spec.built_body_hash == 0) return GraphState::Legacy;
    return md::mode_values(spec) == spec.template_built ? GraphState::Current : GraphState::Stale;
}

std::optional<std::string> build_mode_for_export(EditorController& c, script::GraphStore& store, const script::StarterLibrary& library,
                                                 const script::NodeCatalog& catalog) {
    if (g_mutant == detail::BuildMutant::ExportSkipsBuild) return std::nullopt;
    const md::ModeSpec& spec = c.mode();
    const bool logic = !spec.template_key.empty() || !spec.parts.empty();
    std::string_view why;
    switch (graph_state(spec, &store, library, c)) {
        case GraphState::NotBuilt: why = logic ? "it was new" : ""; break;
        case GraphState::Stale:    why = "the mode changed"; break;
        case GraphState::Missing:  why = "its rules were missing from the map"; break;
        case GraphState::Legacy:   why = "its rules came from an older editor"; break;
        case GraphState::Current:
        case GraphState::Edited:   // a rebuild would discard the user's hand edits
        case GraphState::Orphan: break;
    }
    if (why.empty()) return std::nullopt;
    const Result<BuildPlan> plan = plan_mode_graph(spec, c.document(), library, catalog);
    if (!plan.has_value() || !build_mode_graph(c, store, plan.value(), false).ok()) return std::nullopt;
    return "Updated the mode's rules: " + std::string(why) + ".";
}

namespace {

// Every ModeGraph record on `graph`.
std::vector<model::FeatureOrigin> mode_graph_records(const model::Document& doc, std::string_view graph) {
    std::vector<model::FeatureOrigin> out;
    for (const model::FeatureOrigin& r : doc.feature_origins) {
        if (r.subject == model::FeatureOrigin::Subject::ModeGraph && r.graph == graph) out.push_back(r);
    }
    return out;
}

// The recorded parts' own titles, quoted and joined, such as 'Level music', 'Sound on an event', for the Unbuild texts.
std::string record_titles(std::span<const model::FeatureOrigin> records) {
    constexpr std::string_view kPart = "part.";
    const script::StarterLibrary* library = mode_starter_library();
    std::string out;
    for (const model::FeatureOrigin& r : records) {
        const script::Starter* pattern = library && r.gate.starts_with(kPart) ? library->find_pattern(r.gate.substr(kPart.size())) : nullptr;
        out += (out.empty() ? "" : "', '") + (pattern ? pattern->title : evidence::gate_title(r.gate));
    }
    return out;
}

// rev 6, K2: the records Build writes for the rules graph `graph` it builds from `next`: one ModeGraph record per gate
// mode_uses finds, and the removal of every other ModeGraph record on the graph. nullopt when nothing changes (J1).
std::optional<persist::AuthoredCommand> build_records_step(const model::Document& doc, const md::ModeSpec& next, const std::string& graph,
                                                           const std::string& label) {
    std::vector<model::FeatureOrigin> added;
    for (const evidence::GateUse& use : evidence::mode_uses(next)) {
        if (std::ranges::any_of(added, [&](const model::FeatureOrigin& r) { return r.gate == use.gate; })) continue;
        added.push_back({model::FeatureOrigin::Subject::ModeGraph, persist::mode_graph_origin_key(graph), use.gate, graph, 0, 0, false});
    }
    std::vector<model::FeatureOrigin> removed;
    for (model::FeatureOrigin& r : mode_graph_records(doc, graph)) {
        if (std::ranges::none_of(added, [&](const model::FeatureOrigin& a) { return a.gate == r.gate; })) removed.push_back(std::move(r));
    }
    return persist::author_set_feature_origins(doc, added, removed, label);
}

std::string_view kept_reason(GraphState state) {
    switch (state) {
        case GraphState::Edited:  return "with your edits";
        case GraphState::Stale:   return "because the part's settings changed afterwards";
        case GraphState::Missing: return "because it was detached from the mode by hand";
        default:                  return "because its part was removed";
    }
}

Status build_steps(EditorController& c, script::GraphStore& store, const BuildPlan& plan, bool discard_edits, bool replace_own,
                   std::optional<md::ModeSpec> replaced, std::optional<model::rules::Edits> rules, const std::string& label) {
    EditorSession& session = c.session();
    if (!session.is_open() || session.graphs().get() != &store) return refuse("GM.BUILD.NO_LEVEL", "Open a map before you choose a mode.");
    const md::ModeSpec spec = c.mode();
    const std::string map = session.export_map_name();
    const model::Document& doc = session.document();
    const std::optional<ActorId> host = mode_host(c);
    if (!host) {
        const std::string why = script::attach_unavailable(doc);
        return refuse("GM.BUILD.NO_HOST", !why.empty() ? why
                                                       : "This map has no game-mode object (a networked object with no position) for the mode's "
                                                         "rules to run on. Maps made from a stock level or a map "
                                                         "template have one.");
    }
    // Build always stamps both, so a Rules graph with neither was chosen on the Rules panel: the user's own.
    const bool own_graph = spec.rules_graph != 0 && spec.template_built.empty() && spec.built_body_hash == 0 &&
                           g_mutant != detail::BuildMutant::OverwriteOwn;
    if (own_graph && !replace_own) {
        const std::optional<std::string> named = mode_graph_name(spec, store, map);
        const std::string own = named ? *named : foundation::id_name(spec.rules_graph, foundation::IdKind::Graph);
        return refuse("GM.BUILD.OWN_GRAPH", "The Rules script '" + own + "' is your own script, chosen under Rules. The mode "
                                            "would add its own beside it; '" + own + "' stays on the map and keeps running.");
    }

    std::string target;
    const bool by_identity = g_mutant != detail::BuildMutant::NameIdentity;
    if (own_graph) {
        target = fresh_name(store, plan.graph_name);
    } else if (const std::optional<std::string> named = mode_graph_name(spec, store, map); named && by_identity) {
        target = *named;
    } else if (const std::string card = spec.name + "_" + spec.template_key;
               by_identity && spec.rules_graph == 0 && !spec.template_key.empty() && store.get(card) != nullptr) {
        target = card;
    } else {
        target = fresh_name(store, plan.graph_name);
    }
    const std::shared_ptr<const AuthoredGraph> before = store.get(target);
    if (before != nullptr && !discard_edits) {
        if (edited_after_build(spec, *before, doc, mode_starter_library())) {
            return refuse("MODE.GRAPH.EDITED", "You changed the mode's script '" + target + "' yourself. Replace your changes with the mode's rules, "
                                               "or keep the script as your own.");
        }
    }
    const std::optional<u64> asset = asset_of(map, target);
    if (!asset) {
        return refuse("GM.BUILD.NAME", "The mode's script would be called '" + target + "', and that cannot name a script on the map '" + map +
                                           "'. Give the mode a name of letters, digits and _ in Map settings > Game mode.");
    }

    std::vector<persist::AuthoredCommand> parts;
    auto after = std::make_shared<const AuthoredGraph>(plan.graph);
    if (before == nullptr || *before != *after) {
        parts.push_back({std::make_unique<script::GraphEditCommand>(session.graphs(), target, before, std::move(after), label),
                         persist::JournaledCommand{std::string(kGraphEditKind), {}}});
    }
    if (!attached_on(c, store, *host, *asset)) {
        auto made = script::ScriptAttachCommand::make(doc, *host, script::ScriptAttachCommand::Direction::Attach, map, target);
        if (!made.has_value()) return Status(std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end()));
        parts.push_back({std::move(made.value()), persist::JournaledCommand{"script.attach", {}}});
    }
    md::ModeSpec next = replaced ? std::move(*replaced) : session.mode_spec();
    std::vector<Diagnostic> dropped;
    if (const script::StarterLibrary* library = mode_starter_library()) {
        std::erase_if(next.parts, [&](const md::ModePart& p) {
            if (!dangling(p, *library)) return false;
            dropped.push_back({Severity::Info, "MODE.PART.DANGLING.DROPPED",
                               "Took the part '" + p.pattern + "' out of the mode: this editor doesn't know it. Undo brings it back.",
                               part_subject(p.id), {}});
            return true;
        });
    }
    next.kind = md::ModeKind::Custom;
    next.rules_graph = *asset;
    next.template_built = plan.values;
    next.built_body_hash = plan.body_hash;
    if (detail::parts_mutant() != detail::PartsMutant::BuildNoRecords) {
        if (std::optional<persist::AuthoredCommand> records = build_records_step(doc, next, target, label)) parts.push_back(std::move(*records));
    }
    Status built = submit(c, std::move(parts), std::move(next), label, std::move(rules));
    if (built.ok()) {
        for (Diagnostic& d : dropped) built.add(std::move(d));
    }
    return built;
}

}  // namespace

Status build_mode_graph(EditorController& c, script::GraphStore& store, const BuildPlan& plan, bool discard_edits, bool replace_own) {
    return build_steps(c, store, plan, discard_edits, replace_own, std::nullopt, std::nullopt, "Update the mode's rules");
}

Status build_mode_graph(EditorController& c, script::GraphStore& store, const BuildPlan& plan, bool discard_edits, md::ModeSpec next,
                        model::rules::Edits rules, std::string label, bool replace_own) {
    return build_steps(c, store, plan, discard_edits, replace_own, std::move(next), std::move(rules), label);
}

namespace {

Status unbuild_steps(EditorController& c, script::GraphStore& store, bool delete_graph, std::optional<md::ModeSpec> replaced,
                     std::optional<model::rules::Edits> rules, const std::string& label) {
    EditorSession& session = c.session();
    if (!session.is_open() || session.graphs().get() != &store) return refuse("GM.BUILD.NO_LEVEL", "Open a map before you remove a mode.");
    const md::ModeSpec spec = c.mode();
    if (spec.rules_graph == 0 && spec.template_built.empty()) return refuse("GM.BUILD.NOT_BUILT", "This map has no mode to remove.");
    const std::string map = session.export_map_name();
    const model::Document& doc = session.document();
    std::vector<persist::AuthoredCommand> parts;
    std::vector<Diagnostic> notes;
    const std::optional<std::string> name = mode_graph_name(spec, store, map);
    if (name) {
        for (const script::Attached& row : script::attached_scripts(doc, store, map)) {
            if (row.asset != spec.rules_graph) continue;
            auto made = script::ScriptAttachCommand::make(doc, row.actor, script::ScriptAttachCommand::Direction::Detach, map, *name);
            if (!made.has_value()) return Status(std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end()));
            parts.push_back({std::move(made.value()), persist::JournaledCommand{"script.attach", {}}});
        }
        const script::StarterLibrary* library = mode_starter_library();
        const GraphState state = library ? graph_state(spec, &store, *library, c) : GraphState::Edited;
        // rev 7, L2: a graph holding a not-yet-checked part goes with the Unbuild when its body is exactly Build's.
        const std::vector<model::FeatureOrigin> recorded =
            store.get(*name) != nullptr ? mode_graph_records(doc, *name) : std::vector<model::FeatureOrigin>{};
        const bool builds_body = state == GraphState::Current || state == GraphState::Legacy;
        const bool take_recorded = !recorded.empty() && detail::parts_mutant() != detail::PartsMutant::UnbuildKeepsRecorded;
        if ((delete_graph || take_recorded) && builds_body) {
            parts.push_back({std::make_unique<script::GraphEditCommand>(session.graphs(), *name, store.get(*name), nullptr, label),
                             persist::JournaledCommand{std::string(kGraphEditKind), {}}});
            if (!recorded.empty()) {
                if (std::optional<persist::AuthoredCommand> removal = persist::author_set_feature_origins(doc, {}, recorded, label)) {
                    parts.push_back(std::move(*removal));
                }
                notes.push_back({Severity::Info, "GM.UNBUILD.GATED_DELETED",
                                 "The mode's script '" + *name + "' was deleted, because it held logic from '" + record_titles(recorded) +
                                     "', which is not tested in game yet. Undo brings it back.",
                                 *name, {}});
            }
        } else if (!recorded.empty() && detail::parts_mutant() != detail::PartsMutant::KeptSilent) {
            notes.push_back({Severity::Info, "GM.UNBUILD.GATED_KEPT",
                             "The mode's script '" + *name + "' stays on the Script page " + std::string(kept_reason(state)) +
                                 ". It still holds logic from '" + record_titles(recorded) + "', so this map cannot be saved as a 0.2 "
                                 "copy until you delete it.",
                             *name, {}});
        }
    }
    md::ModeSpec next = replaced ? std::move(*replaced) : session.mode_spec();
    next.rules_graph = 0;
    next.template_built = {};
    next.built_body_hash = 0;
    Status done = submit(c, std::move(parts), std::move(next), label, std::move(rules));
    if (done.ok()) {
        for (Diagnostic& d : notes) done.add(std::move(d));
    }
    return done;
}

}  // namespace

Status unbuild_mode_graph(EditorController& c, script::GraphStore& store, bool delete_graph) {
    return unbuild_steps(c, store, delete_graph, std::nullopt, std::nullopt, "Remove the mode's rules");
}

Status unbuild_mode_graph(EditorController& c, script::GraphStore& store, bool delete_graph, md::ModeSpec next, model::rules::Edits rules,
                          std::string label) {
    return unbuild_steps(c, store, delete_graph, std::move(next), std::move(rules), label);
}

namespace {

// rev 6, K2 and 2.5: a ModeSpec part whose part.<key> gate is not Verified is a use; `parts` holds its indices.
void scan_gated_parts(const md::ModeSpec& spec, std::vector<evidence::GateUse>& out) {
    const script::StarterLibrary* library = mode_starter_library();
    for (u32 i = 0; i < spec.parts.size(); ++i) {
        const md::ModePart& part = spec.parts[i];
        if (const evidence::TemplateGate tested = evidence::template_gate(true, part.pattern); tested.offered && tested.note.empty()) continue;
        const std::string gate = "part." + part.pattern;
        auto use = std::ranges::find(out, gate, &evidence::GateUse::gate);
        if (use == out.end()) {
            const evidence::Feature* feature = evidence::feature(gate);
            const script::Starter* pattern = library ? library->find_pattern(part.pattern) : nullptr;
            out.push_back({gate, pattern ? pattern->title : evidence::gate_title(gate),
                           feature ? feature->evidence : evidence::Evidence::Assumed, {}, {}});
            use = std::prev(out.end());
        }
        use->parts.push_back(i);
    }
}
const evidence::ModeGateScannerRegistration kGatedPartsScanner{"fw_parts", scan_gated_parts};

// 2.7 step 3 (rev 7): the copy's mode graph rebuilt without its left-out parts, refused when Build's own edited-graph
// test (the one build_steps applies unless discard_edits) says the user edited it after Build.
Result<ModeCopy> rebuild_mode_copy(const md::ModeSpec& without, const model::Document& copy_doc, const script::GraphStore& store,
                                   std::span<const std::string> graphs) {
    using R = Result<ModeCopy>;
    const auto fail = [](std::string why) { return R(std::vector{blocking("UI.V02COPY.REBUILD", std::move(why))}); };
    const script::StarterLibrary* library = mode_starter_library();
    const script::NodeCatalog* catalog = script_catalog();
    if (library == nullptr || catalog == nullptr) return fail("The mode's rules can't be made without the left-out parts: the editor's own mode files did not load.");
    ModeCopy out;
    for (const std::string& name : graphs) {
        const std::shared_ptr<const AuthoredGraph> held = store.get(name);
        if (held == nullptr) return fail("The mode's script '" + name + "' is not on the Script page, so it can't be made without the left-out parts.");
        // `without` is not the spec Build built from, so only Build's recorded body can tell an edit apart.
        if (without.built_body_hash == 0) {
            return fail("The mode's script '" + name + "' came from an older editor, so changes of yours in it can't be told apart. "
                        "Choose the mode again, then save the copy.");
        }
        const bool edited = edited_after_build(without, *held, copy_doc, library);
        if (edited && detail::parts_mutant() != detail::PartsMutant::RebuilderIgnoresEdits) {
            return fail("You changed the mode's script '" + name + "' yourself, so it can't be made without the left-out "
                        "parts. Choose the mode again, or delete the script in Library > Scripts, then save the copy.");
        }
        const Result<BuildPlan> plan = plan_mode_graph(without, copy_doc, *library, *catalog);
        if (!plan.has_value()) {
            const std::string why = plan.diagnostics().empty() ? std::string("the planner refused it") : plan.diagnostics().front().message;
            return fail("The mode's script '" + name + "' can't be made without the left-out parts: " + why);
        }
        out.rebuilt.push_back({name, script::serialize(script::actor_refs_to_nodeids(plan.value().graph, copy_doc))});
        out.rebuilt_body_hashes.push_back(plan.value().body_hash);
    }
    return R(std::move(out));
}
const ModeCopyRebuilderRegistration kModeCopyRebuilder{rebuild_mode_copy};

}  // namespace

namespace {

// The edits that retarget every graph attached under `from` to its key on `to`; `next` gets the moved rules graph.
Status map_rename_parts(EditorController& c, std::span<const script::Attached> rows, const std::string& to, const std::string& label,
                        std::vector<persist::AuthoredCommand>& parts, md::ModeSpec& next) {
    const model::Document& doc = c.session().document();
    const auto refuse = [](std::string why, std::string subject) {
        return Status(std::vector{Diagnostic{Severity::Blocking, "GM.RENAME.NAME", std::move(why), std::move(subject), {}}});
    };
    const Result<CsNameHash> system = script::script_component_system();
    if (!system.has_value()) return Status(std::vector<Diagnostic>(system.diagnostics().begin(), system.diagnostics().end()));
    const std::optional<FieldId> asset_field = codecs::record_field_id(system.value(), "scriptasset");
    if (!asset_field) return refuse("The script component table has no 'scriptasset' field.", {});
    for (const script::Attached& row : rows) {
        if (!row.graph) continue;
        const std::optional<u64> moved = asset_of(to, *row.graph);
        if (!moved) return refuse("'" + *row.graph + "' cannot name a script on the map '" + to + "'.", *row.graph);
        // Only the asset key names the map, so the row is retargeted in place. A detach and an attach
        // planned against one document refused the attach: the row being detached was still there.
        const model::Actor* owner = model::find_actor(doc, row.actor);
        const model::ComponentInstance* component = owner ? model::find_component(*owner, system.value(), row.instance) : nullptr;
        const model::FieldValue* held = nullptr;
        if (component != nullptr) {
            for (const auto& [id, value] : component->fields) {
                if (id == *asset_field) held = &value;
            }
        }
        if (held == nullptr) return refuse("'" + *row.graph + "' lost its script row before the move.", *row.graph);
        model::FieldValue retargeted = *held;
        retargeted.v = *moved;
        Result<persist::AuthoredCommand> set = persist::author_set_field(owner->id, owner->nodeid, system.value(), row.instance, *asset_field,
                                                                         std::move(retargeted), *held, label);
        if (!set.has_value()) return Status(std::vector<Diagnostic>(set.diagnostics().begin(), set.diagnostics().end()));
        parts.push_back(std::move(set.value()));
        if (g_mutant == detail::BuildMutant::RenameAttachesTwice) {
            const auto other = std::ranges::find_if(doc.actors, [&](const model::Actor& a) { return a.id != row.actor; });
            if (other != doc.actors.end()) {
                auto made = script::ScriptAttachCommand::make(doc, other->id, script::ScriptAttachCommand::Direction::Attach, to, *row.graph);
                if (made.has_value()) parts.push_back({std::move(made.value()), persist::JournaledCommand{"script.attach", {}}});
            }
        }
        if (next.rules_graph == row.asset) next.rules_graph = *moved;
    }
    return {};
}

}  // namespace

Status follow_map_rename(EditorController& c, const script::GraphStore& store, const std::string& from, const std::string& to) {
    if (from == to || g_mutant == detail::BuildMutant::MapRenameKeepsKeys) return {};
    std::vector<persist::AuthoredCommand> parts;
    md::ModeSpec next = c.session().mode_spec();
    const std::string label = "Move scripts to " + to;
    if (Status planned = map_rename_parts(c, script::attached_scripts(c.document(), store, from), to, label, parts, next); !planned.ok()) return planned;
    if (parts.empty()) return {};
    return submit(c, std::move(parts), std::move(next), label);
}

namespace {

Status adopt_unnamed_map_keys(EditorController& c) {
    const EditorSession& session = c.session();
    if (session.graphs() == nullptr || !session.map_name().empty() || session.project_path().empty()) return {};
    const std::string    to = session.export_map_name();
    const std::u8string  stem8 = session.project_path().stem().u8string();
    const std::string    stem(stem8.begin(), stem8.end());
    const std::string    level = session.settings().level_name;
    const auto           stock = [&session](std::string_view name) { return session.is_stock_name(name); };
    for (const std::string& from : {level, dist::derived_map_name(stem, level, stock), dist::derived_map_name({}, level, stock)}) {
        if (Status moved = follow_map_rename(c, *c.session().graphs(), from, to); !moved.ok()) return moved;
    }
    return {};
}

Status link_scripts_of_another_name(EditorController& c) {
    const script::GraphStore* store = c.session().graphs().get();
    if (store == nullptr || shared_stock_script_catalog() == nullptr) return {};
    const std::string             to = c.session().export_map_name();
    std::vector<script::Attached> rows;
    std::set<std::string>         linked;
    std::vector<Diagnostic>       said;
    for (ScriptOfAnotherName& lost : scripts_of_another_name(c.document(), *store, to, is_game_script)) {
        if (lost.graphs.size() == 1) {
            linked.insert(graph_display_name(lost.graphs.front()));
            lost.row.graph = std::move(lost.graphs.front());
            rows.push_back(std::move(lost.row));
            continue;
        }
        std::string either;
        for (const std::string& name : lost.graphs) either += (either.empty() ? "" : " or ") + graph_display_name(name);
        said.push_back({Severity::Warning, "UI.OPEN.SCRIPT_CHOICE",
                        "An object of this map runs a script from when the map had another name, and it can be " + either +
                            ". Which one does it run? Select the object, remove its script and attach the right one.",
                        std::to_string(static_cast<u32>(lost.row.actor)), {}});
    }
    if (!rows.empty()) {
        std::vector<persist::AuthoredCommand> parts;
        md::ModeSpec                          next = c.session().mode_spec();
        const std::string                     label = "Link scripts to " + to;
        if (Status planned = map_rename_parts(c, rows, to, label, parts, next); !planned.ok()) return planned;
        if (Status done = submit(c, std::move(parts), std::move(next), label); !done.ok()) return done;
        std::string names;
        for (const std::string& name : linked) names += (names.empty() ? "" : ", ") + name;
        said.push_back({Severity::Info, "UI.OPEN.SCRIPTS_LINKED",
                        "Scripts of this map were left behind under a name it had before, so they did not run in the game. They are linked again: " +
                            names + ". Save the map to keep this, then export it again.",
                        to, {}});
    }
    return Status(std::move(said));
}

}  // namespace

Status adopt_play_panel_map_keys(EditorController& c) {
    if (Status moved = adopt_unnamed_map_keys(c); !moved.ok()) return moved;
    return link_scripts_of_another_name(c);
}

void restamp_unedited_mode(EditorController& c) {
    const md::ModeSpec                              spec = c.mode();
    const std::shared_ptr<const script::GraphStore> store = c.session().graphs();
    if (store == nullptr || spec.built_body_hash == 0 || md::mode_values(spec) != spec.template_built) return;
    const script::StarterLibrary* library = mode_starter_library();
    const script::NodeCatalog*    catalog = script_catalog();
    if (library == nullptr || catalog == nullptr || graph_state(spec, store.get(), *library, c) != GraphState::Edited) return;
    const Result<BuildPlan>                    plan = plan_mode_graph(spec, c.document(), *library, *catalog);
    const std::optional<std::string>           name = mode_graph_name(spec, *store, c.session().export_map_name());
    const std::shared_ptr<const AuthoredGraph> graph = name ? store->get(*name) : nullptr;
    if (!plan.has_value() || graph == nullptr || graph_body_hash(*graph, c.document()) != plan.value().body_hash) return;
    c.session().restamp_mode(plan.value().body_hash);
}

Status rename_map(EditorController& c, const std::string& name) {
    const std::string label = "Map name";
    const std::string from = c.session().export_map_name();
    const script::GraphStore* store = c.session().graphs().get();
    std::vector<persist::AuthoredCommand> parts;
    md::ModeSpec next = c.session().mode_spec();
    if (store != nullptr && !name.empty() && name != from && g_mutant != detail::BuildMutant::MapRenameKeepsKeys) {
        if (Status planned = map_rename_parts(c, script::attached_scripts(c.document(), *store, from), name, label, parts, next); !planned.ok()) return planned;
    }
    if (parts.empty()) {
        c.session().set_map_name(name);
        return {};
    }
    const persist::LevelSettings now = c.session().level_settings();
    persist::LevelSettings renamed = now;
    renamed.map_name = name;
    Result<persist::AuthoredCommand> settings = persist::author_set_level_settings(renamed, now, label);
    if (!settings.has_value()) return Status(std::vector<Diagnostic>(settings.diagnostics().begin(), settings.diagnostics().end()));
    parts.insert(parts.begin(), std::move(settings.value()));
    return submit(c, std::move(parts), std::move(next), label);
}

Result<NamedEvent> name_event(EditorController& c, std::string_view text) {
    const auto refuse = [](std::string why) { return Result<NamedEvent>(std::vector{Diagnostic{Severity::Blocking, "MODE.EVENT.NAME", std::move(why), {}, {}}}); };
    if (text.starts_with("0x")) {
        u64 hash{};
        const auto [ptr, ec] = std::from_chars(text.data() + 2, text.data() + text.size(), hash, 16);
        if (text.size() == 2 || ec != std::errc{} || ptr != text.data() + text.size()) return refuse("'" + std::string(text) + "' is not 0x<hex hash>");
        return NamedEvent{hash, std::string(text)};
    }
    const std::string     map = c.session().export_map_name();
    script::EventRegistry events = mode_events(c.document(), c.session().graphs().get(), map);
    for (const script::EventRegistry* known : std::array<const script::EventRegistry*, 2>{&events, &c.session().project_events()}) {
        for (const script::EventRef& e : known->all()) {
            if (e.name == text) return NamedEvent{e.hash, e.name};
        }
    }
    std::string_view local = text;
    if (const std::size_t slash = text.find('/'); slash != std::string_view::npos) {
        if (text.substr(0, slash) != map) {
            return refuse("'" + std::string(text) + "' is no event this map or the stock rules know; a new event is named on this map, as " + map + "/<name>");
        }
        local = text.substr(slash + 1);
    }
    // A bare name is this map's "<map>/<name>", as event.mint names it: an event the project already keeps takes it
    // by that name instead of a second mint (which refuses it as a clash with itself once the level raises it).
    if (const Result<keys::MapScopedKey> key = keys::map_scoped(map, local); key.has_value() && g_mutant != detail::BuildMutant::BareEventMintsAgain) {
        const u64 scoped = static_cast<u64>(key.value().hash);
        if (const script::EventRef* kept = c.session().project_events().find(scoped); kept != nullptr && kept->name == key.value().name) {
            return NamedEvent{scoped, kept->name};
        }
    }
    const u64 hash = events.mint(map, local);
    if (hash == 0) return refuse(events.last_refusal());
    const std::string full = events.find(hash)->name;
    if (!c.session().add_project_event(full, hash)) return refuse("the project cannot keep \"" + full + "\": " + c.session().project_events().last_refusal());
    return NamedEvent{hash, full};
}

script::EventRegistry mode_events(const model::Document& doc, const script::GraphStore* graphs, std::string_view map,
                                  const script::EventRegistry* project) {
    static const script::EventTables tables = [] {
        const std::optional<fs::path> dir = find_stock_script_data();
        if (!dir) return script::EventTables{};
        Result<script::EventTables> loaded = script::load_event_tables(dir->parent_path());
        return loaded.has_value() ? std::move(loaded.value()) : script::EventTables{};
    }();
    script::EventRegistry registry;
    registry.rebuild(doc, graphs, map, tables);
    for (const auto& [hash, name] : script::project_event_names(project)) registry.restore(name, hash);
    return registry;
}

script::PatternStatus mode_graph_status(const AuthoredGraph& graph, const script::NodeCatalog& catalog, const model::Document& doc,
                                        const script::ProofLedger& ledger, const script::EventRegistry* events) {
    script::Starter wrapped;
    wrapped.key = "mode_graph";
    wrapped.title = "The mode's script";
    wrapped.graph = graph;
    if (g_mutant == detail::BuildMutant::StatusWithoutDocument) return script::pattern_status(wrapped, catalog, ledger);
    return script::placed_status(wrapped, catalog, doc, ledger, events);
}

ModeReportLine mode_report_line(const EditorController& c, const fs::path& package) {
    const md::ModeSpec spec = c.mode();
    const std::shared_ptr<script::GraphStore>& store = c.session().graphs();
    const script::StarterLibrary* library = mode_starter_library();
    const GraphState state = library ? graph_state(spec, store.get(), *library, c) : GraphState::Missing;
    std::string tier = "none";
    const std::optional<std::string> name = store ? mode_graph_name(spec, *store, c.session().export_map_name()) : std::nullopt;
    const std::shared_ptr<const AuthoredGraph> graph = name ? store->get(*name) : nullptr;
    if (const script::NodeCatalog* catalog = script_catalog(); graph && catalog) {
        tier = std::string(script::proof_name(mode_graph_status(*graph, *catalog, c.document(), script_proof_ledger(), &c.session().project_events()).tier));
    }
    ModeReportLine line;
    if (std::ifstream in(package, std::ios::binary); in) {
        u64 hash = 0xcbf29ce484222325ull;
        std::vector<char> chunk(1 << 20);
        while (in.read(chunk.data(), static_cast<std::streamsize>(chunk.size())) || in.gcount() > 0) {
            hash = fnv1a(std::string_view(chunk.data(), static_cast<std::size_t>(in.gcount())), hash);
        }
        line.package_digest = foundation::HexKey(hash);
    }
    line.text = "mode: " + (spec.name.empty() ? std::string("-") : spec.name) + " preset=" + (spec.preset.empty() ? std::string("-") : spec.preset) +
                " parts=" + std::to_string(spec.parts.size()) + " graph=" + std::string(graph_state_name(state)) + " tier=" + tier +
                ". Not checked on a server with several players.";
    return line;
}

namespace detail {
void set_build_mutant(BuildMutant m) noexcept { g_mutant = m; }
void plant_dangling_refuses_for_test(bool on) noexcept { g_dangling_refuses = on; }
void set_codegen_salt_for_test(std::string salt) { g_codegen_salt = std::move(salt); }
void set_events_unchecked_for_test(bool on) noexcept { g_events_unchecked = on; }
bool events_unchecked_for_test() noexcept { return g_events_unchecked; }
}  // namespace detail

}  // namespace echo::ui::gamemode
