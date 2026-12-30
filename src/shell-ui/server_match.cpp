// What a game server may know of a match that the map's scripts run, read from those scripts: which shared variables they write,
// which events they wait for, and which of their values come from the map's own settings.
#include <algorithm>
#include <bit>
#include <cmath>
#include <format>
#include <map>
#include <optional>
#include <set>

#include <echo/foundation/id_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/mcp/json.hpp>
#include <ui/server_map_source.hpp>

namespace echo::ui {
namespace {

namespace sm = dist::server_map;
using mcp::Json;

u64 hash_of(std::string_view name) { return static_cast<u64>(rad_hash(name)); }

bool has(std::string_view json, std::string_view before, u64 hash) { return json.find(std::format("{}\"{:016x}\"", before, hash)) != std::string_view::npos; }
bool has(std::string_view json, u64 hash) { return has(json, "", hash); }

constexpr std::string_view kWaiting[] = {"pre_match_enter", "pre_match_wait_for_ready_enter", "pre_match_wait_for_ready_update"};
constexpr std::string_view kPlaying = "main_loop_update";
constexpr std::string_view kBetween[] = {
    "round_start", "pre_launch_enter", "pre_launch_update", "main_loop_enter", "point_score_enter", "point_score_update", "post_score_replay_enter",
    "post_score_replay_update", "team_room_wait_enter", "team_room_wait_update", "transition_to_launch_enter", "transition_to_launch_update",
    "post_round_wait_enter", "post_round_wait_update", "pre_sudden_death_enter", "pre_sudden_death_update", "post_sudden_death_enter",
    "post_sudden_death_update", "sudden_death_new_round_enter", "sudden_death_new_round_update"};
// A private match, and combat, go on to another round from the first two.
constexpr std::string_view kEnding[] = {
    "round_over_enter", "round_over_update", "post_match_celebration_enter", "post_match_celebration_update",
    "post_match_celebration_personal_stats_enter", "post_match_celebration_personal_stats_update", "waiting_to_return_to_lobby"};
constexpr std::size_t kRoundEnds = 2;

bool is_private(const sm::Mode& mode) {
    return std::ranges::any_of(mode.gametypes, [](const std::string& g) { return g.find("_private") != std::string::npos; });
}

// The rules as the game's own scripts keep them. Whatever a maker built otherwise isn't there, and nothing is guessed for it.
class Rules {
public:
    Rules(const sm::ServerMap& map, std::span<const ServerScriptOnObject> scripts) : map_(map) {
        const u64 state = hash_of("game_state");
        for (const ServerScriptOnObject& s : scripts) {
            if (s.half == nullptr || !seen_.insert(s.half).second) continue;
            for (const script::SharedVar& v : s.half->shared) {
                if (v.instanced || !v.written) continue;
                written_.insert(v.name);
                if (v.name == state) state_scripts_.push_back(s.half->json);
            }
            all_.push_back(s.half->json);
        }
    }

    sm::Match match(const sm::Mode& mode) const {
        const bool priv = is_private(mode);
        sm::Match  m;
        m.gametypes = mode.gametypes;
        const sm::Teams score{hash_of("blue_score"), hash_of("red_score")}, goals{hash_of("nevt_increment_score_blue"), hash_of("nevt_increment_score_red")};
        const bool      counts_goals = written(score.blue) && written(score.orange) && heard(goals.blue) && heard(goals.orange);
        if (says(kPlaying)) m.plays = {state_is({kPlaying})};
        if (is_bool("net_self_goaling")) m.own_goals = {{hash_of("net_self_goaling"), "is_not", "[false]"}};
        if (counts_goals) {
            m.score = score;
            m.goal_for = goals;
            m.state = written_or_none("game_state");
            m.clock = written_or_none("game_timer");
            m.rounds_played = written_or_none("net_total_round_count");
            const sm::Teams rounds{hash_of("blue_round_score"), hash_of("red_round_score")};
            if (written(rounds.blue) && written(rounds.orange)) m.rounds = rounds;
        }
        const std::vector<std::string_view> ending = said(std::span(kEnding).subspan(counts_goals && !priv ? 0 : kRoundEnds));
        if (!ending.empty()) m.over = {state_is(ending)};
        if (!counts_goals) {
            const sm::Teams won{hash_of("nevt_cbt_game_win_blue"), hash_of("nevt_cbt_game_win_orange")};
            if (says(won.blue) && says(won.orange)) m.won_by = won;
            m.over_event = says_or_none("nevt_game_over");
            m.restart_event = says_or_none("nevt_game_restart");
            return m;
        }
        // The scripts reach these states after every round, also before overtime.
        if (!priv && !ending.empty()) m.over.push_back({score.blue, "unlike", std::format("\"{:016x}\"", score.orange)});
        const std::vector<std::string_view> waiting = said(kWaiting);
        if (waiting.empty()) return m;
        m.waits = {state_is(waiting, true)};
        if (priv && says(kWaiting[2])) m.rules_screen = {state_is({kWaiting[2]})};
        if (map_.disc && says(kPlaying)) {
            std::vector<std::string_view> locked = said(kBetween);
            std::ranges::copy(said(kEnding), std::back_inserter(locked));
            if (!priv) std::ranges::copy(waiting, std::back_inserter(locked));
            m.locks.push_back({"disc", {state_is(locked, !priv)}, m.plays});
            for (const sm::Loose& l : map_.loose)
                if (scores(l)) m.locks.push_back({l.id, m.locks.front().when, m.plays});
        }
        return m;
    }

private:
    bool scores(const sm::Loose& l) const {
        return l.disc && std::ranges::any_of(map_.goals, [&](const sm::Goal& g) { return g.any_disc || std::ranges::find(g.scored_by, l.target) != g.scored_by.end(); });
    }
    bool written(u64 key) const { return written_.contains(key); }
    u64  written_or_none(std::string_view name) const { return written(hash_of(name)) ? hash_of(name) : 0; }
    bool says(u64 hash) const { return std::ranges::any_of(state_scripts_, [&](std::string_view json) { return has(json, hash); }); }
    bool says(std::string_view name) const { return says(hash_of(name)); }
    u64  says_or_none(std::string_view name) const { return says(name) ? hash_of(name) : 0; }
    bool heard(u64 event) const { return std::ranges::any_of(all_, [&](std::string_view json) { return has(json, "\"event\":", event); }); }

    std::vector<std::string_view> said(std::span<const std::string_view> names) const {
        std::vector<std::string_view> out;
        std::ranges::copy_if(names, std::back_inserter(out), [&](std::string_view name) { return says(name); });
        return out;
    }

    bool is_bool(std::string_view name) const {
        return std::ranges::any_of(map_.streams, [key = hash_of(name)](const std::vector<sm::Var>& stream) {
            return std::ranges::any_of(stream, [&](const sm::Var& v) { return v.target.empty() && v.key == key && v.type == sm::VarType::Bool; });
        });
    }

    // `unset`: also before a script has set the state for the first time.
    static sm::MatchTest state_is(std::span<const std::string_view> states, bool unset = false) {
        std::string list = unset ? std::format("[\"{:016x}\"", 0) : "[";
        for (const std::string_view name : states) list += std::format("{}\"{:016x}\"", list.size() > 1 ? "," : "", hash_of(name));
        return {hash_of("game_state"), "is", list + "]"};
    }
    static sm::MatchTest state_is(std::initializer_list<std::string_view> states) { return state_is(std::span(states.begin(), states.size())); }

    const sm::ServerMap&                    map_;
    std::set<const script::ServerProgram*>  seen_;
    std::vector<std::string_view>           all_, state_scripts_;
    std::set<u64>                           written_;
};

// The settings a map changed, by the hashes a script asks with: of the document, and of a path such as round_rules|round_time.
using Settings = std::map<std::pair<u64, u64>, Json>;

void collect(u64 document, const std::string& path, const Json& value, Settings& out) {
    if (!value.is_object()) {
        out.emplace(std::pair{document, hash_of(path)}, value);
        return;
    }
    for (std::size_t i = 0; i < value.size(); ++i) collect(document, path.empty() ? value.keys()[i] : path + "|" + value.keys()[i], value.items()[i], out);
}

// Works out what a program gives a shared variable, where that is one of the map's settings.
class FromSettings {
public:
    FromSettings(const Json& program, const Settings& settings, bool priv) : program_(program), settings_(settings), private_(priv) {
        for (const Json& step : program_["steps"].items())
            if (step["do"].as_string() == "SetVariable" && step["var"].is_number()) writes_.emplace(static_cast<int>(step["var"].as_number()), &step["in"]["value"]);
    }

    // Variable and value. One that gets different settings has none here.
    std::map<u64, std::optional<double>> starts() const {
        std::map<u64, std::optional<double>> out;
        for (const Json& step : program_["steps"].items()) {
            const std::string& kind = step["do"].as_string();
            if (kind != "R15NetSetInt" && kind != "R15NetSetReal" && kind != "R15NetSetFlag") continue;
            const Json& in = step["in"];
            if (in["instanced"]["b"].as_bool() || in["localvars"]["b"].as_bool() || !in["name"]["s"].is_string()) continue;
            const std::optional<Value> value = eval(in["value"], 0);
            if (!value || !value->setting) continue;
            const auto [it, fresh] = out.emplace(std::stoull(in["name"]["s"].as_string(), nullptr, 16), value->number);
            if (!fresh && it->second != value->number) it->second.reset();
        }
        return out;
    }

private:
    struct Value {
        std::optional<double> number;   // none: a setting the map left as it is
        u64                   symbol{};
        bool                  setting{}, by_kind{};   // it comes from one; which one depends on whether the match is private
    };

    std::optional<Value> eval(const Json& v, int depth) const {
        if (depth > 32) return std::nullopt;
        if (v.is_object()) {
            if (const Json* at = v.find("x")) return eval(program_["values"][static_cast<std::size_t>(at->as_number())], depth + 1);
            if (const Json* flag = v.find("b")) return Value{flag->as_bool() ? 1.0 : 0.0};
            if (const Json* text = v.find("s")) return Value{std::nullopt, std::stoull(text->as_string(), nullptr, 16)};
            for (const char* kind : {"i", "r"})
                if (const Json* number = v.find(kind)) return Value{number->as_number()};
            return std::nullopt;
        }
        if (!v.is_array() || v.size() < 2) return std::nullopt;
        const std::string& form = v.items().front().as_string();
        if (form == "var") return of_variable(static_cast<int>(v[1].as_number()), depth);
        const std::string& name = v[1].as_string();
        if (form == "ask" && v.size() == 4) {
            if (name == "R15NetGameExpression" && v[2].as_string() == "matchisprivate") return Value{private_ ? 1.0 : 0.0, 0, false, true};
            return name == "R15NetBalanceQueryExpression" ? asked(v[3], depth) : std::nullopt;
        }
        return form == "op" && v.size() == 3 ? worked_out(name, v[2], depth) : std::nullopt;
    }

    std::optional<Value> asked(const Json& in, int depth) const {
        const std::optional<Value> document = eval(in["filename"], depth + 1), path = eval(in["key"], depth + 1);
        if (!document || !path || document->symbol == 0 || path->symbol == 0) return std::nullopt;
        Value      out{std::nullopt, 0, true, path->by_kind};
        const auto it = settings_.find({document->symbol, path->symbol});
        if (it != settings_.end()) out.number = it->second.is_bool() ? (it->second.as_bool() ? 1.0 : 0.0) : it->second.as_number();
        return out;
    }

    std::optional<Value> worked_out(const std::string& name, const Json& in, int depth) const {
        if (name == "IntegerToNumber" || name == "BoolToInteger" || name == "NumberToInteger") {
            std::optional<Value> v = eval(in["value"], depth + 1);
            if (v && v->number && name == "NumberToInteger") v->number = std::trunc(*v->number);
            return v;
        }
        if (name == "EqualInteger" || name == "NotEqualInteger") {
            const std::optional<Value> a = eval(in["a"], depth + 1), b = eval(in["b"], depth + 1);
            if (!a || !b || !a->number || !b->number) return std::nullopt;
            return Value{(*a->number == *b->number) == (name == "EqualInteger") ? 1.0 : 0.0, 0, a->setting || b->setting, a->by_kind || b->by_kind};
        }
        if (!name.starts_with("Select")) return std::nullopt;
        const std::optional<Value> condition = eval(in["condition"], depth + 1);
        if (!condition || !condition->number) return std::nullopt;
        std::optional<Value> chosen = eval(in[*condition->number != 0 ? "if true" : "if false"], depth + 1);
        if (chosen) chosen->by_kind |= condition->by_kind;
        return chosen;
    }

    // A script may use one variable for several settings, the arena's for the round and for overtime. The one that differs
    // between public and private matches is the match's own.
    std::optional<Value> of_variable(int variable, int depth) const {
        std::vector<Value> found;
        const auto [from, to] = writes_.equal_range(variable);
        for (auto it = from; it != to; ++it)
            if (std::optional<Value> v = eval(*it->second, depth + 8); v && v->setting) found.push_back(*v);
        if (std::ranges::any_of(found, &Value::by_kind)) std::erase_if(found, [](const Value& v) { return !v.by_kind; });
        const bool same = std::ranges::all_of(found, [&](const Value& v) { return v.number == found.front().number; });
        return found.empty() || !same ? std::nullopt : std::optional(found.front());
    }

    const Json&                         program_;
    const Settings&                     settings_;
    std::multimap<int, const Json*>     writes_;
    bool                                private_;
};

u64 raw_of(sm::VarType type, double value, u64 before) {
    constexpr u64 kLow = 0xFFFFFFFFull;
    switch (type) {
        case sm::VarType::Int: return (before & ~kLow) | static_cast<u32>(static_cast<i32>(value));
        case sm::VarType::Real: return (before & ~kLow) | std::bit_cast<u32>(static_cast<f32>(value));
        case sm::VarType::Bool: return (before & ~0xFFull) | (value != 0 ? 1 : 0);
        default: return before;
    }
}
}  // namespace

void fill_matches(ServerMapSource& source, std::span<const ServerScriptOnObject> scripts) {
    const Rules rules(source.map, scripts);
    for (const sm::Mode& mode : source.map.modes)
        if (mode.flow == "scripts") source.map.matches.push_back(rules.match(mode));
}

bool can_end_a_match(std::string_view program) {
    const Json        read = Json::parse(program).value_or(Json());
    const std::string to_lobby = std::format("{:016x}", hash_of("nevt_return_to_lobby"));
    return std::ranges::any_of(read["steps"].items(), [&](const Json& step) {
        const std::string& kind = step["do"].as_string();
        const Json&        event = step["in"]["name"];
        return kind == "R15NetReturnToLobbyNode" || (kind.find("SendEvent") != std::string::npos && (event.find("x") != nullptr || event["s"].as_string() == to_lobby));
    });
}

void start_as_the_settings_say(ServerMapSource& source, std::span<const sm::BalanceDoc> settings) {
    Settings changed;
    for (const sm::BalanceDoc& doc : settings)
        if (const std::optional<Json> json = Json::parse(doc.json)) collect(hash_of(doc.name), {}, *json, changed);
    if (changed.empty()) return;

    std::vector<Json> asking;
    for (const sm::Program& p : source.map.programs)
        if (p.json.find("\"R15NetBalanceQueryExpression\"") != std::string::npos)
            if (std::optional<Json> json = Json::parse(p.json)) asking.push_back(std::move(*json));
    for (sm::Mode& mode : source.map.modes) {
        std::map<u64, std::optional<double>> starts;
        for (const Json& program : asking)
            for (const auto& [key, value] : FromSettings(program, changed, is_private(mode)).starts())
                if (const auto [it, fresh] = starts.emplace(key, value); !fresh && it->second != value) it->second.reset();
        for (const std::vector<sm::Var>& stream : source.map.streams)
            for (const sm::Var& v : stream) {
                const auto it = v.target.empty() ? starts.find(v.key) : starts.end();
                if (it == starts.end() || !it->second) continue;
                const auto own = std::ranges::find(mode.start, v.key, &std::pair<u64, u64>::first);
                if (own != mode.start.end()) own->second = raw_of(v.type, *it->second, own->second);
                else mode.start.emplace_back(v.key, raw_of(v.type, *it->second, v.raw));
            }
    }
}

}  // namespace echo::ui
