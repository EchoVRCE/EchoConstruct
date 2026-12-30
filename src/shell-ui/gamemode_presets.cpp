#include <ui/gamemode_presets.hpp>
#include <ui/map_templates.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/document-model/gameplay.hpp>
#include <ui/controller.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/script_export.hpp>
#include <ui/session.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <unordered_set>

namespace echo::ui::gamemode {
namespace md = model::mode;
namespace rules = model::rules;

namespace {

detail::PresetMutant g_mutant = detail::PresetMutant::None;

constexpr std::string_view kSendGlobal = "SendEventGlobalNode";
constexpr std::string_view kGateTypes[] = {"Branch", "R15NetGameExpression"};

Diagnostic blocking(std::string code, std::string message) {
    return Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}};
}

std::vector<std::string_view> split(std::string_view s, char sep) {
    std::vector<std::string_view> out;
    for (std::size_t at = 0;;) {
        const std::size_t next = s.find(sep, at);
        out.push_back(s.substr(at, next == std::string_view::npos ? std::string_view::npos : next - at));
        if (next == std::string_view::npos) return out;
        at = next + 1;
    }
}

std::vector<std::string_view> lines_of(std::string_view text) {
    std::vector<std::string_view> out;
    for (std::string_view line : split(text, '\n')) {
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        out.push_back(line);
    }
    return out;
}

// An event literal's text; "" for a literal that holds keys, which no event literal does.
std::string_view text_of(const foundation::KeyText& literal) {
    if (const auto text = literal.text_form()) return *text;
    return {};
}

std::optional<u64> event_hash(std::string_view text) {
    if (text.empty()) return std::nullopt;
    if (!text.starts_with("0x")) return static_cast<u64>(rad_hash(text));
    u64 v{};
    const auto [ptr, ec] = std::from_chars(text.data() + 2, text.data() + text.size(), v, 16);
    if (ec != std::errc{} || ptr != text.data() + text.size() || text.size() == 2) return std::nullopt;
    return v;
}

struct RoleRow { std::string table, subject, name; u64 hash{}; };

std::vector<RoleRow> role_rows(std::string_view tsv) {
    std::vector<RoleRow> out;
    for (std::string_view line : lines_of(tsv)) {
        if (line.empty() || line.front() == '#') continue;
        const std::vector<std::string_view> cols = split(line, '\t');
        if (cols.size() < 4) continue;
        const std::optional<u64> hash = cols[2].starts_with("0x") ? event_hash(cols[2]) : std::nullopt;
        if (!hash) continue;   // the header row
        out.push_back({std::string(cols[0]), std::string(cols[1]), std::string(cols[3]), *hash});
    }
    return out;
}

std::optional<rules::File> rules_file(std::string_view family) {
    if (family == "arena") return rules::File::ArenaRules;
    if (family == "combat") return rules::File::MapSettings;
    return std::nullopt;
}

const md::PartArg* arg_named(const md::ModePart& part, std::string_view name) {
    const auto it = std::ranges::find(part.args, name, &md::PartArg::name);
    return it == part.args.end() || it->literal.empty() ? nullptr : &*it;
}

// The pieces Build would assemble: the starter (no args: a preset's starter runs on its defaults) and each part.
struct Piece { const script::Starter* graph{}; const md::ModePart* part{}; std::string label; };

std::vector<Piece> pieces_of(const Preset& p, const script::StarterLibrary& lib) {
    std::vector<Piece> out;
    if (!p.starter.empty()) out.push_back({lib.find(p.starter), nullptr, "the starter " + p.starter});
    for (const md::ModePart& part : p.parts) out.push_back({lib.find_pattern(part.pattern), &part, "the part " + part.pattern});
    return out;
}

// Every event the piece sends (each Send Event Global name, from its graph, a parameter targeting the send's `name`, or
// the family's round-end request for a round-ending piece) and every event argument the preset sets. Arguments left
// unset with no default are page picks: unknown here, so not listed.
std::vector<u64> events_of(const Piece& piece, const script::StarterLibrary& lib, std::string_view family) {
    std::set<u64> out;
    const script::Starter& s = *piece.graph;
    const auto given = [&](const script::StarterParam& param) { return piece.part ? arg_named(*piece.part, param.name) : nullptr; };
    for (const script::GraphNode& node : s.graph.nodes) {
        if (node.type != kSendGlobal) continue;
        bool targeted = false;
        for (const script::StarterParam& param : s.params) {
            for (const script::StarterTarget& t : param.targets) {
                if (t.node != node.id || t.port != "name") continue;
                targeted = true;
                const md::PartArg* arg = given(param);
                if (param.team) {
                    const std::size_t team = arg ? (arg->literal == "orange" ? 1 : 0) : static_cast<std::size_t>(param.fallback ? param.fallback->bits : 0);
                    if (team < t.team_values.size()) out.insert(t.team_values[team].bits);
                } else if (arg) {
                    if (const std::optional<u64> h = event_hash(text_of(arg->literal))) out.insert(*h);
                } else if (param.fallback && param.fallback->bits == 0 && s.ends_round) {   // 0 keeps the family's request
                    if (const script::RoundEndRequest* r = lib.request_for(family); r != nullptr && r->hash != 0) out.insert(r->hash);
                } else if (param.fallback) {
                    out.insert(param.fallback->bits);
                }
            }
        }
        if (targeted) continue;
        if (s.ends_round) {
            if (const script::RoundEndRequest* r = lib.request_for(family); r != nullptr && r->hash != 0) out.insert(r->hash);
            continue;
        }
        if (const auto lit = node.literals.find("name"); lit != node.literals.end() && lit->second.bits != 0) out.insert(lit->second.bits);
    }
    for (const script::StarterParam& param : s.params) {
        const bool names_value = param.own_value || !param.value_class.empty();
        if (param.type != script::PinType::Symbol || param.team || names_value) continue;
        if (const md::PartArg* arg = given(param)) {
            if (const std::optional<u64> h = event_hash(text_of(arg->literal))) out.insert(*h);
        }
    }
    return {out.begin(), out.end()};
}

std::string event_label(u64 hash, std::span<const RoleRow> roles) {
    const auto row = std::ranges::find(roles, hash, &RoleRow::hash);
    return row == roles.end() ? foundation::id_name(hash, foundation::IdKind::Event) : row->name;
}

std::optional<std::string> rule_problem(const rules::Field& field, std::string_view literal) {
    if (field.kind == rules::Kind::Bool) {
        if (literal == "true" || literal == "false") return std::nullopt;
        return "is true or false";
    }
    const std::optional<double> v = rules::parse_literal(literal);
    if (!v || !std::isfinite(*v)) return "is a number";
    if (field.kind == rules::Kind::Int && *v != std::floor(*v)) return "is a whole number";
    const bool untimed = field.untimed != 0.0 && *v == field.untimed;
    if (!untimed && field.min != field.max && (*v < field.min || *v > field.max)) {
        return "is between " + std::to_string(field.min) + " and " + std::to_string(field.max);
    }
    return std::nullopt;
}

std::optional<std::string> arg_problem(const script::StarterParam& param, std::string_view literal) {
    if (param.screen || param.type == script::PinType::Actor) return "names an object: leave it unset, it is the page's pick";
    if (param.team) return literal == "blue" || literal == "orange" ? std::nullopt : std::optional<std::string>("is blue or orange");
    if (param.type == script::PinType::Symbol) return event_hash(literal) ? std::nullopt : std::optional<std::string>("is an event name or 0x<hash>");
    if (param.type == script::PinType::Int || param.type == script::PinType::Real) {
        const std::optional<double> v = rules::parse_literal(literal);
        if (!v || !std::isfinite(*v)) return "is a number";
        if (param.minimum && *v < *param.minimum) return "is at least " + std::to_string(*param.minimum);
    }
    return std::nullopt;
}

int rank(script::Proof p) {
    switch (p) {
    case script::Proof::Proven: return 0;
    case script::Proof::EngineRead: return 1;
    case script::Proof::Unchecked: return 2;
    case script::Proof::Unavailable: return 3;
    }
    return 3;
}

bool sends_request(const Piece& piece, const script::StarterLibrary& lib, std::string_view family, std::span<const RoleRow> roles) {
    for (const u64 h : events_of(piece, lib, family)) {
        if (std::ranges::any_of(roles, [&](const RoleRow& r) { return r.hash == h && r.table == "request" && r.subject == family; })) return true;
    }
    return false;
}

void check_preset(const Preset& p, const script::StarterLibrary& lib, const script::NodeCatalog& cat, std::span<const std::string> submodes,
                  std::span<const RoleRow> roles, std::vector<Diagnostic>& out) {
    const std::string at = "Preset '" + p.key + "': ";
    const std::optional<rules::File> file = rules_file(p.family);
    if (!file) {
        out.push_back(blocking("GM.PRESET.FAMILY", at + "the family is arena or combat, not '" + p.family + "'."));
        return;
    }
    if (!p.submode.empty() && (p.family != "combat" || std::ranges::find(submodes, p.submode) == submodes.end())) {
        out.push_back(blocking("GM.PRESET.SUBMODE", at + "'" + p.submode + "' is not a combat sub-mode of combat_submodes.tsv."));
    }
    if (!p.starter.empty()) {
        const std::vector<script::StarterOffer> offers = script::starters_for(lib, p.family);
        const auto offer = std::ranges::find_if(offers, [&](const script::StarterOffer& o) { return o.starter && o.starter->key == p.starter; });
        if (offer == offers.end() || !offer->available) {
            out.push_back(blocking("GM.PRESET.STARTER", at + "the starter '" + p.starter + "' is not in starters.tsv or not offered on " + p.family + "."));
        }
    }
    // The stock rules end the round at their round length and the stock clock counts that down; a starter ending the
    // round on its own timer would contradict both.
    const script::Starter* base = p.starter.empty() ? nullptr : lib.find(p.starter);
    const bool own_timer = base != nullptr && base->ends_round &&
                           std::ranges::any_of(base->params, [](const script::StarterParam& q) { return q.type == script::PinType::Real; });
    if (own_timer && g_mutant != detail::PresetMutant::SkipClockCheck) {
        for (const auto& [key, literal] : p.rules) {
            if (key != "round_rules|round_time" && key != "round_timers|start") continue;
            out.push_back(blocking("GM.PRESET.CLOCK", at + "the starter " + p.starter + " ends the round on its own timer, so " + key + " " +
                                                          literal + " never applies."));
        }
        for (const md::ModePart& part : p.parts) {
            if (part.pattern != "clock_text") continue;
            out.push_back(blocking("GM.PRESET.CLOCK", at + "clock_text shows the stock round clock, but the starter " + p.starter +
                                                          " ends the round on its own timer, so the clock would be wrong."));
        }
    }
    const std::vector<script::StarterOffer> offered = script::patterns_for(lib, p.family);
    for (const md::ModePart& part : p.parts) {
        const auto offer = std::ranges::find_if(offered, [&](const script::StarterOffer& o) { return o.starter && o.starter->key == part.pattern; });
        if (lib.find_pattern(part.pattern) == nullptr) {
            out.push_back(blocking("GM.PRESET.PATTERN", at + "'" + part.pattern + "' is not in patterns.tsv."));
            continue;
        }
        if (offer == offered.end() || !offer->available) {
            out.push_back(blocking("GM.PRESET.PATTERN", at + "the pattern '" + part.pattern + "' is not offered on " + p.family + "."));
            continue;
        }
        const script::Starter& pattern = *offer->starter;
        for (const md::PartArg& arg : part.args) {
            const auto param = std::ranges::find(pattern.params, arg.name, &script::StarterParam::name);
            if (param == pattern.params.end()) {
                out.push_back(blocking("GM.PRESET.ARG", at + part.pattern + " has no parameter '" + arg.name + "'."));
            } else if (const auto text = arg.literal.text_form()) {
                if (const std::optional<std::string> why = arg_problem(*param, *text)) {
                    out.push_back(blocking("GM.PRESET.ARG", at + part.pattern + "." + arg.name + " " + *why + ", not '" + std::string(*text) + "'."));
                }
            } else {
                out.push_back(blocking("GM.PRESET.ARG", at + part.pattern + "." + arg.name + " names an object, which a preset cannot hold."));
            }
        }
    }
    for (const auto& [key, literal] : p.rules) {
        const rules::Field* field = key.find('*') == std::string::npos ? rules::field_for(*file, key) : nullptr;
        if (field == nullptr) {
            out.push_back(blocking("GM.PRESET.RULE", at + "'" + key + "' is not a rules key of " + std::string(rules::file_key(*file)) + "."));
        } else if (const std::optional<std::string> why = rule_problem(*field, literal)) {
            out.push_back(blocking("GM.PRESET.RULE", at + key + " " + *why + ", not '" + literal + "'."));
        }
    }

    for (const PresetCite& cite : p.event_cites) {
        if (cite.hash == 0) {
            out.push_back(blocking("GM.PRESET.CITE", at + "'" + cite.event + "' is not an event name or 0x<hash>."));
            continue;
        }
        // Condition 3: a name can sit in several rows (a request and a sole listener); search every one of them.
        std::string carried;
        bool found = false;
        for (const RoleRow& r : roles) {
            if (r.hash != cite.hash) continue;
            found = found || r.table + "/" + r.subject == cite.row_key;
            carried += (carried.empty() ? "" : ", ") + r.table + "/" + r.subject;
        }
        if (!found) {
            out.push_back(blocking("GM.PRESET.CITE", at + "the cite of " + cite.event + " names the row " + cite.row_key + ", but event_roles.tsv " +
                                                         (carried.empty() ? std::string("has no row for it") : "carries it only as " + carried) + "."));
        }
    }
    if (g_mutant != detail::PresetMutant::SkipNodeCite) {
        for (const std::string& type : p.node_cites) {
            if (cat.find(type) == nullptr) out.push_back(blocking("GM.PRESET.NODE", at + "the cited node type '" + type + "' is not in the node catalogue."));
        }
    }
    if (g_mutant != detail::PresetMutant::SkipCites) {
        for (const Piece& piece : pieces_of(p, lib)) {
            if (piece.graph == nullptr) continue;
            for (const u64 h : events_of(piece, lib, p.family)) {
                if (std::ranges::find(p.event_cites, h, &PresetCite::hash) != p.event_cites.end()) continue;
                out.push_back(blocking("GM.PRESET.UNCITED", at + piece.label + " sends or listens for " + event_label(h, roles) +
                                                                ", and no `cite event` row names it."));
            }
        }
    }
}

}  // namespace

// A preset for every family carries nothing but its Custom kind: no starter, part, rule, need or submode.
void check_any_family(const Preset& p, std::vector<Diagnostic>& out) {
    const bool empty = p.starter.empty() && p.submode.empty() && p.parts.empty() && p.rules.empty() && p.needs.empty();
    if (!empty || p.kind != md::ModeKind::Custom) {
        out.push_back(blocking("GM.PRESET.FAMILY", "Preset '" + p.key + "': a preset for every family (*) is an empty Custom preset (kind custom; no starter, part, rule or need)."));
    }
}

// N2: a round_end pattern's choice may name only its families' end and win requests (0x0 keeps the round-end
// request), so a part that claims to end the round always does; other requests go through request_on_event.
void check_end_choices(const script::StarterLibrary& lib, std::string_view roles_tsv, std::vector<Diagnostic>& out) {
    if (g_mutant == detail::PresetMutant::AllowAnyRequest) return;
    for (const script::Starter& s : lib.patterns) {
        if (!s.ends_round) continue;
        const std::vector<std::string> families = s.gametypes.empty() ? std::vector<std::string>{"arena", "combat", "social"} : s.gametypes;
        std::unordered_set<u64> allowed;
        for (const std::string& f : families) {
            for (u64 h : end_requests(roles_tsv, f)) allowed.insert(h);
        }
        for (const script::StarterParam& p : s.params) {
            for (const script::StarterChoice& c : p.choices) {
                for (const std::optional<script::Literal>& member : {std::optional(c.value), c.orange}) {
                    if (!member || member->bits == 0 || allowed.contains(member->bits)) continue;
                    out.push_back(blocking("GM.PATTERN.END_CHOICE", "patterns.tsv: " + s.key + "." + p.name + " choice " + c.label + " sends " + foundation::id_name(member->bits, foundation::IdKind::Event) +
                                                                        ", which is no end or win request of its families; a round_end pattern's choices end the round, so send other requests with request_on_event."));
                }
            }
        }
    }
}

const Preset* Presets::find(std::string_view key) const noexcept {
    const auto it = std::ranges::find(rows, key, &Preset::key);
    return it == rows.end() ? nullptr : &*it;
}

Result<Presets> load_presets(std::string_view tsv, const script::StarterLibrary& lib, const script::NodeCatalog& cat,
                             std::span<const std::string> submodes, std::string_view event_roles_tsv) {
    std::vector<Diagnostic> problems;
    Presets presets;
    const auto none_if_dash = [](std::string_view s) { return s == "-" ? std::string() : std::string(s); };
    std::size_t number = 0;
    for (std::string_view line : lines_of(tsv)) {
        ++number;
        if (line.empty() || line.front() == '#') continue;
        const std::vector<std::string_view> c = split(line, '\t');
        const std::string where = "gamemodes.tsv line " + std::to_string(number) + ": ";
        const auto bad = [&](std::string why) { problems.push_back(blocking("GM.PRESET.LINE", where + why)); };
        static const std::map<std::string_view, std::size_t> widths = {{"mode", 7}, {"rule", 4}, {"part", 4}, {"need", 5}, {"cite", 5}, {"note", 3}, {"kind", 3}, {"waive", 5}, {"button", 2}};
        const auto width = widths.find(c[0]);
        if (width == widths.end()) {
            bad("'" + std::string(c[0]) + "' is not mode, rule, part, need, cite, note, kind, waive or button.");
            continue;
        }
        if (c.size() != width->second) {
            bad(std::string(c[0]) + " rows have " + std::to_string(width->second) + " columns, this one " + std::to_string(c.size()) + ".");
            continue;
        }
        if (c[0] == "mode") {
            if (presets.find(c[1]) != nullptr) {
                problems.push_back(blocking("GM.PRESET.DUPLICATE", where + "the preset '" + std::string(c[1]) + "' is defined twice."));
                continue;
            }
            Preset p;
            p.key = c[1];
            p.family = c[2];
            p.submode = none_if_dash(c[3]);
            p.starter = none_if_dash(c[4]);
            p.title = c[5];
            p.sentence = c[6];
            presets.rows.push_back(std::move(p));
            continue;
        }
        const auto owner = std::ranges::find(presets.rows, c[1], &Preset::key);
        if (owner == presets.rows.end()) {
            bad("'" + std::string(c[1]) + "' has no mode row above it.");
            continue;
        }
        Preset& p = *owner;
        if (c[0] == "button") {
            p.button = true;
        } else if (c[0] == "kind") {
            if (c[2] == "custom") p.kind = md::ModeKind::Custom;
            else if (c[2] == "modified") p.kind = md::ModeKind::Modified;
            else if (c[2] == "stock") p.kind = md::ModeKind::Stock;
            else bad("a kind is stock, modified or custom, not '" + std::string(c[2]) + "'.");
        } else if (c[0] == "rule") {
            p.rules.emplace_back(c[2], c[3]);
        } else if (c[0] == "part") {
            md::ModePart part{static_cast<u32>(p.parts.size() + 1), std::string(c[2]), {}};
            if (c[3] != "-") {
                for (std::string_view pair : split(c[3], ';')) {
                    const std::size_t eq = pair.find('=');
                    if (eq == std::string_view::npos || eq == 0) {
                        bad("part args are name=value;..., not '" + std::string(pair) + "'.");
                        continue;
                    }
                    part.args.push_back({std::string(pair.substr(0, eq)), std::string(pair.substr(eq + 1))});
                }
            }
            std::ranges::sort(part.args, {}, &md::PartArg::name);
            if (std::ranges::adjacent_find(part.args, {}, &md::PartArg::name) != part.args.end()) bad("a part names one argument twice.");
            p.parts.push_back(std::move(part));
        } else if (c[0] == "need") {
            u32 min{};
            const auto [ptr, ec] = std::from_chars(c[3].data(), c[3].data() + c[3].size(), min);
            if (ec != std::errc{} || ptr != c[3].data() + c[3].size() || min == 0) {
                bad("a need's minimum is a whole number of at least 1, not '" + std::string(c[3]) + "'.");
                continue;
            }
            p.needs.push_back({std::string(c[2]), min, std::string(c[4])});
        } else if (c[0] == "cite") {
            if (c[2] == "event") {
                p.event_cites.push_back({std::string(c[3]), std::string(c[4]), event_hash(c[3]).value_or(0)});
            } else if (c[2] == "node") {
                p.node_cites.emplace_back(c[3]);
            } else {
                bad("a cite is of an event or a node, not '" + std::string(c[2]) + "'.");
            }
        } else if (c[0] == "waive") {
            md::Waiver w{std::string(c[2]), p.family, std::string(c[3]), std::string(c[4])};
            if (!md::waiver_complete(w) && g_mutant != detail::PresetMutant::AcceptAnyWaive) {
                problems.push_back(blocking("GM.PRESET.WAIVE", where + "a waive names the requirement id, the U<n> claim that settled it and the "
                                                                       "IG<n> check in the game it still owes, on a preset of one family."));
                continue;
            }
            p.waivers.push_back(std::move(w));
        } else {
            p.notes.emplace_back(c[2]);
        }
    }
    const std::vector<RoleRow> roles = role_rows(event_roles_tsv);
    if (roles.empty()) problems.push_back(blocking("GM.PRESET.ROLES", "event_roles.tsv is empty or unreadable, so no preset's events can be checked."));
    for (const Preset& p : presets.rows) {
        if (p.family == "*") check_any_family(p, problems);
        else check_preset(p, lib, cat, submodes, roles, problems);
    }
    check_end_choices(lib, event_roles_tsv, problems);
    if (!problems.empty()) return Result<Presets>(std::move(problems));
    return Result<Presets>(std::move(presets));
}

const Presets* mode_presets(std::string* error) {
    static std::string why;
    static const std::optional<Presets> loaded = []() -> std::optional<Presets> {
        const script::NodeCatalog* catalog = script_catalog(&why);
        const script::StarterLibrary* library = catalog ? mode_starter_library(&why) : nullptr;
        if (library == nullptr) return std::nullopt;
        const auto read = [](const std::filesystem::path& path) {
            std::ifstream in(path, std::ios::binary);
            std::ostringstream text;
            text << in.rdbuf();
            return text.str();
        };
        const std::filesystem::path modes = EditorController::kits_directory().parent_path() / "modes";
        const std::string tsv = read(modes / "gamemodes.tsv");
        if (tsv.empty()) {
            why = "cannot read " + echo::path_utf8(modes / "gamemodes.tsv");
            return std::nullopt;
        }
        Result<std::vector<std::string>> submodes = md::parse_submode_keys(read(modes / "combat_submodes.tsv"));
        if (!submodes.has_value()) {
            why = submodes.diagnostics().front().message;
            return std::nullopt;
        }
        Result<Presets> presets = load_presets(tsv, *library, *catalog, submodes.value(), event_roles_text());
        if (!presets.has_value()) {
            why = presets.diagnostics().front().message;
            return std::nullopt;
        }
        return std::move(presets.value());
    }();
    if (!loaded && error != nullptr) *error = why;
    return loaded ? &*loaded : nullptr;
}

const Intent* Intents::find(std::string_view key) const noexcept {
    const auto it = std::ranges::find(rows, key, &Intent::key);
    return it == rows.end() ? nullptr : &*it;
}

Result<Intents> load_intents(std::string_view tsv, const Presets& presets) {
    std::vector<Diagnostic> problems;
    Intents intents;
    std::size_t number = 0;
    for (std::string_view line : lines_of(tsv)) {
        ++number;
        if (line.empty() || line.front() == '#') continue;
        const std::vector<std::string_view> c = split(line, '\t');
        const std::string where = "intents.tsv line " + std::to_string(number) + ": ";
        const auto refuse = [&](std::string code, std::string why) { problems.push_back(blocking(std::move(code), where + why)); };
        if (c[0] == "intent" && c.size() == 4) {
            if (intents.find(c[1]) != nullptr) {
                refuse("GM.INTENT.LINE", "the intent '" + std::string(c[1]) + "' is listed twice.");
                continue;
            }
            intents.rows.push_back({std::string(c[1]), std::string(c[2]), std::string(c[3]), {}});
            continue;
        }
        if (c[0] != "offer" || c.size() != 5) {
            refuse("GM.INTENT.LINE", "a row is intent (4 columns) or offer (5), not this one.");
            continue;
        }
        const auto owner = std::ranges::find(intents.rows, c[1], &Intent::key);
        if (owner == intents.rows.end()) {
            refuse("GM.INTENT.LINE", "the offer names '" + std::string(c[1]) + "' before its intent row.");
            continue;
        }
        if (c[2] != "arena" && c[2] != "combat" && c[2] != "social") {
            refuse("GM.INTENT.LINE", "the family is arena, combat or social, not '" + std::string(c[2]) + "'.");
            continue;
        }
        if (c[3] == "-") {
            if (c[4].empty() || c[4] == "-") refuse("GM.INTENT.LINE", "an offer of no preset ('-') says why in its reason column.");
            else owner->offers.push_back({std::string(c[2]), {}, std::string(c[4])});
            continue;
        }
        const Preset* p = presets.find(c[3]);
        if (p == nullptr) {
            refuse("GM.INTENT.PRESET", "'" + std::string(c[3]) + "' is not a preset of gamemodes.tsv.");
            continue;
        }
        if (p->family != "*" && p->family != c[2] && g_mutant != detail::PresetMutant::NoFamilyCheck) {
            refuse("GM.INTENT.FAMILY", p->title + " is a " + p->family + " preset, offered on " + std::string(c[2]) + ".");
            continue;
        }
        const bool empty = p->starter.empty() && p->parts.empty() && p->rules.empty();
        if (empty && c[1] != "custom") {
            refuse("GM.INTENT.PRESET", p->title + " has no starter, part or rule, so only the custom intent offers it.");
            continue;
        }
        owner->offers.push_back({std::string(c[2]), p->key, {}});
    }
    if (!problems.empty()) return Result<Intents>(std::move(problems));
    return Result<Intents>(std::move(intents));
}

std::span<const std::string> ingame_checked() {
    static const std::vector<std::string> ids = [] {
        std::vector<std::string> out;
        std::ifstream in(EditorController::kits_directory().parent_path() / "modes" / "ingame_checked.tsv", std::ios::binary);
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            std::string id = line.substr(0, line.find('\t'));
            if (!id.empty() && id.front() != '#') out.push_back(std::move(id));
        }
        return out;
    }();
    return ids;
}

const Intents* mode_intents(std::string* error) {
    static std::string why;
    static const std::optional<Intents> loaded = []() -> std::optional<Intents> {
        const Presets* presets = mode_presets(&why);
        if (presets == nullptr) return std::nullopt;
        const std::filesystem::path path = EditorController::kits_directory().parent_path() / "modes" / "intents.tsv";
        std::ifstream in(path, std::ios::binary);
        const std::string tsv((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (tsv.empty()) {
            why = "cannot read " + echo::path_utf8(path);
            return std::nullopt;
        }
        Result<Intents> intents = load_intents(tsv, *presets);
        if (!intents.has_value()) {
            why = intents.diagnostics().front().message;
            return std::nullopt;
        }
        return std::move(intents.value());
    }();
    if (!loaded && error != nullptr) *error = why;
    return loaded ? &*loaded : nullptr;
}

Result<const Preset*> intent_preset(const Intents& intents, const Presets& presets, std::string_view key, std::string_view family) {
    const Intent* intent = intents.find(key);
    if (intent == nullptr) return Result<const Preset*>(std::vector{blocking("GM.INTENT.UNKNOWN", "'" + std::string(key) + "' is not an intent of intents.tsv.")});
    std::string reason;
    for (const IntentOffer& o : intent->offers) {
        if (o.family != family) continue;
        if (!o.preset.empty()) return Result<const Preset*>(presets.find(o.preset));
        reason = o.reason;
    }
    if (reason.empty()) reason = "no preset makes it on " + std::string(family) + " maps";
    return Result<const Preset*>(std::vector{blocking("E_INTENT_UNAVAILABLE", intent->title + " on " + std::string(family) + ": " + reason)});
}

script::PatternStatus preset_status(const Preset& p, const script::StarterLibrary& lib, const script::NodeCatalog& cat,
                                    const script::ProofLedger& ledger) {
    const std::vector<Piece> pieces = pieces_of(p, lib);
    if (pieces.empty()) {
        return {script::Proof::Proven, {}, "Tuning only: this preset sets rule values and builds no graph, so no generated code needs proof."};
    }
    const std::vector<RoleRow> roles = role_rows(event_roles_text());
    script::Proof worst = script::Proof::Proven;
    std::vector<script::ProofGap> gaps;
    std::string listed;
    bool gated = false;
    for (const Piece& piece : pieces) {
        if (piece.graph == nullptr) return {script::Proof::Unavailable, {}, p.title + ": " + piece.label + " is not in the starter library."};
        const script::PatternStatus s = script::pattern_status(*piece.graph, cat, ledger);
        if (rank(s.tier) > rank(worst)) worst = s.tier;
        gaps.insert(gaps.end(), s.gaps.begin(), s.gaps.end());
        if (s.tier != script::Proof::Proven) listed += (listed.empty() ? "" : " ") + piece.graph->title + ": " + s.sentence;
        gated = gated || piece.graph->ends_round || sends_request(piece, lib, p.family, roles);
    }
    if (gated && g_mutant != detail::PresetMutant::TierIgnoresGate) {
        std::string unproven;
        for (const std::string_view type : kGateTypes) {
            const script::NodeTypeInfo* info = cat.find(type);
            const script::Proof proof = info ? script::node_type_proof(*info, ledger) : script::Proof::Unavailable;
            if (proof == script::Proof::Proven) continue;
            const script::Proof as_tier = proof == script::Proof::Unavailable ? proof : script::Proof::Unchecked;
            if (rank(as_tier) > rank(worst)) worst = as_tier;
            gaps.push_back({0, std::string(type), info ? "no_proof" : "unavailable"});
            unproven += (unproven.empty() ? "" : ", ") + std::string(type);
        }
        if (!unproven.empty()) {
            listed += (listed.empty() ? "" : " ") + std::string("The server check Build adds before every request (") + unproven +
                      ") was not compared with the game's own scripts in this placement.";
        }
    }
    if (worst == script::Proof::Proven) {
        return {worst, {}, "Proven parts: every piece of code this preset generates, the server check included, was proven equal to the game's own. "
                           "What it does in your match is checked by playing it."};
    }
    return {worst, std::move(gaps), std::move(listed)};
}

std::vector<std::string> preset_missing(const Preset& p, std::span<const model::ModeRowResult> rows, std::span<const md::ModePart> parts,
                                        const script::StarterLibrary& lib) {
    std::vector<std::string> out;
    for (const PresetNeed& need : p.needs) {
        u32 have = 0;
        for (const model::ModeRowResult& r : rows) {
            if (r.id == need.kind) have = std::max(have, r.have);
        }
        if (have < need.min) out.push_back(need.sentence + " (" + std::to_string(have) + " of " + std::to_string(need.min) + ")");
    }
    for (const md::ModePart& part : parts) {
        const script::Starter* pattern = lib.find_pattern(part.pattern);
        if (pattern == nullptr) continue;
        for (const script::StarterParam& param : pattern->params) {
            if (!param.fallback && arg_named(part, param.name) == nullptr) {
                out.push_back("Pick the " + param.name + " of part " + std::to_string(part.id) + " (" + pattern->title + ").");
            }
        }
    }
    return out;
}

Result<ModeFromTemplate> mode_from_preset(const md::ModeSpec& current, const rules::Edits& current_rules, const Presets& presets,
                                          const script::StarterLibrary& lib, std::string_view key) {
    const Preset* p = presets.find(key);
    if (p == nullptr) return Result<ModeFromTemplate>(std::vector{blocking("GM.PRESET.UNKNOWN", "'" + std::string(key) + "' is not a gamemode preset.")});
    if (p->family != "*" && p->family != current.family) {
        return Result<ModeFromTemplate>(std::vector{blocking("GM.PRESET.FAMILY", p->title + " is a " + p->family + " preset; this map is " + current.family + ".")});
    }
    md::ModeSpec start = current;
    if (start.name.empty()) start.name = p->key;
    rules::Edits kept_rules = current_rules;
    if (const Preset* previous = presets.find(current.preset); previous != nullptr && previous != p && !previous->rules.empty()) {
        const rules::File previous_file = *rules_file(previous->family);
        for (const auto& [path, literal] : previous->rules) kept_rules.erase({previous_file, path});
    }
    ModeFromTemplate made{start, kept_rules};
    take_back_editor_limit(start, kept_rules, {});   // another kind of game may end on score
    if (!p->starter.empty()) {
        Result<ModeFromTemplate> templated = mode_from_template(start, kept_rules, lib, p->starter);
        if (!templated.has_value()) return templated;
        made = std::move(templated.value());
    } else {
        made.spec.template_key.clear();
        made.spec.settings.clear();
    }
    md::ModeSpec& spec = made.spec;
    spec.preset = p->key;
    spec.parts = p->parts;
    spec.waived = p->waivers;
    // A blank level stores no gametype; the preset's family names the one its map and Play list first.
    if (spec.gametypes.empty() && g_mutant != detail::PresetMutant::NoFamilyGametype) {
        if (const std::optional<model::gameplay::Mode> mode = model::gameplay::mode_from_key(p->family == "*" ? current.family : p->family)) {
            spec.gametypes.emplace_back(model::gameplay::preset_of(*mode).gametype);
        }
    }
    spec.next_part_id = static_cast<u32>(p->parts.size() + 1);
    if (p->family == "combat") spec.combat_mode = p->submode;
    if (!p->rules.empty()) {
        const rules::File file = *rules_file(p->family);
        for (const auto& [path, literal] : p->rules) made.rules[{file, path}] = literal;
    }
    if (p->kind && g_mutant != detail::PresetMutant::UseDerivedKind) {
        spec.kind = *p->kind;
    } else if (!spec.template_key.empty() || !spec.parts.empty()) {
        spec.kind = md::ModeKind::Custom;
    } else {
        spec.kind = made.rules.empty() ? md::ModeKind::Stock : md::ModeKind::Modified;
    }
    return Result<ModeFromTemplate>(std::move(made));
}

Status apply_preset(EditorController& c, const Presets& presets, const script::StarterLibrary& lib, const script::NodeCatalog& cat,
                    std::string_view key, bool discard_edits, bool replace_own) {
    Result<ModeFromTemplate> made = mode_from_preset(c.mode(), c.session().rule_edits(), presets, lib, key);
    if (!made.has_value()) return Status(std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end()));
    // The stored spec keeps its own family and rules copy, as apply_mode_template keeps them.
    const md::ModeSpec& stored = c.session().mode_spec();
    md::ModeSpec next = made.value().spec;
    next.family = stored.family;
    next.rules = stored.rules;
    const std::string label = "Use preset " + presets.find(key)->title;
    Result<BuildPlan> plan = plan_mode_graph(made.value().spec, c.document(), lib, cat, event_roles_text());
    std::shared_ptr<script::GraphStore> store = c.session().graphs();
    if (!plan.has_value()) {
        const bool waits = std::ranges::all_of(plan.diagnostics(), [](const Diagnostic& d) {
            return d.severity != Severity::Blocking || d.code == "GM.BUILD.ARG" || d.code == "GM.BUILD.EMPTY";
        });
        if (!waits) return Status(std::vector<Diagnostic>(plan.diagnostics().begin(), plan.diagnostics().end()));
        const bool built = stored.rules_graph != 0 || !stored.template_built.empty();
        if (built && store != nullptr && g_mutant != detail::PresetMutant::KeepGraph) {
            return unbuild_mode_graph(c, *store, true, std::move(next), std::move(made.value().rules), label);
        }
        return c.set_mode(std::move(next), std::move(made.value().rules), label);
    }
    if (store == nullptr) return Status(std::vector{blocking("GM.BUILD.NO_LEVEL", "Open a level before applying a preset.")});
    return build_mode_graph(c, *store, plan.value(), discard_edits, std::move(next), std::move(made.value().rules), label, replace_own);
}

namespace detail {
void set_preset_mutant(PresetMutant m) noexcept { g_mutant = m; }
}  // namespace detail

}  // namespace echo::ui::gamemode
