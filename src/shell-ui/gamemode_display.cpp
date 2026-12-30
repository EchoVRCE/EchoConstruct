#include <ui/gamemode_display.hpp>

#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/scripting/screen_nodes.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/gamemode_screen.hpp>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <map>
#include <optional>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace echo::ui::gamemode {

namespace md = model::mode;
using script::AuthoredGraph;
using script::Starter;

namespace {

detail::DisplayMutant g_mutant = detail::DisplayMutant::None;

// A name or number literal's text; "" for a literal that holds keys, which no name or number is.
std::string_view text_of(const foundation::KeyText& literal) {
    if (const auto text = literal.text_form()) return *text;
    return {};
}

constexpr std::string_view kClockPattern = "clock_text";
constexpr std::string_view kScorePattern = "score_text";
constexpr std::string_view kValuePattern = "value_text";
constexpr std::string_view kWinPattern = "win_message";

// Matches resolve_screen_arg's reading: a name, or 0x<16 hex> for a name only its hash is known by.
u64 name_hash(std::string_view name) {
    if (name.starts_with("0x") && name.size() == 18) {
        u64 v{};
        const auto [ptr, ec] = std::from_chars(name.data() + 2, name.data() + name.size(), v, 16);
        if (ec == std::errc{} && ptr == name.data() + name.size()) return v;
    }
    return static_cast<u64>(rad_hash(name));
}

class ExecGraph {
public:
    explicit ExecGraph(const AuthoredGraph& g) : graph_(g) {
        for (const script::ExecLink& l : g.links) next_[l.from].push_back(l.to);
    }

    // Every node an exec path of one or more links from `from` arrives at.
    std::vector<u32> reachable(u32 from) const {
        std::vector<u32> seen, todo{from};
        while (!todo.empty()) {
            const u32 at = todo.back();
            todo.pop_back();
            const auto it = next_.find(at);
            if (it == next_.end()) continue;
            for (const u32 to : it->second) {
                if (std::ranges::find(seen, to) != seen.end()) continue;
                seen.push_back(to);
                todo.push_back(to);
            }
        }
        return seen;
    }

    bool on_cycle(u32 node) const {
        const std::vector<u32> after = reachable(node);
        return std::ranges::find(after, node) != after.end();
    }

    // On an exec cycle that waits on a DelayNode: a timed rewrite. A button's poll loop waits on WaitUntil instead,
    // so it writes once per press.
    bool on_timed_cycle(u32 node) const {
        const std::vector<u32> after = reachable(node);
        if (std::ranges::find(after, node) == after.end()) return false;
        if (g_mutant == detail::DisplayMutant::AnyCycle) return true;
        return std::ranges::any_of(after, [&](u32 id) {
            if (!has_type(id, "DelayNode")) return false;
            const std::vector<u32> back = reachable(id);
            return std::ranges::find(back, node) != back.end();
        });
    }

    bool has_type(u32 node, std::string_view type) const {
        const script::GraphNode* n = graph_.node(node);
        return n != nullptr && n->type == type;
    }

private:
    const AuthoredGraph&                        graph_;
    std::unordered_map<u32, std::vector<u32>>   next_;
};

bool has_round_timer(const AuthoredGraph& g) {
    const ExecGraph exec(g);
    const bool reads_time = std::ranges::find(g.nodes, "GameTime", &script::GraphNode::type) != g.nodes.end();
    for (const script::GraphNode& n : g.nodes) {
        if (n.type != "DelayNode") continue;
        if (exec.on_cycle(n.id) && !reads_time) continue;   // a poll loop's wait, not a timer
        const std::vector<u32> after = exec.reachable(n.id);
        if (std::ranges::any_of(after, [&](u32 id) { return exec.has_type(id, "SendEventGlobalNode"); })) return true;
    }
    return false;
}

struct ScreenParamFacts {
    std::string_view name;
    bool             periodic{};
};

struct PatternFacts {
    std::vector<ScreenParamFacts> text_params;
    bool                          timed_round_end{};
};

PatternFacts pattern_facts(const Starter& pattern) {
    PatternFacts facts;
    const ExecGraph exec(pattern.graph);
    for (const script::StarterParam& p : pattern.params) {
        if (!p.screen) continue;
        bool text = false, periodic = false;
        for (const script::StarterTarget& t : p.targets) {
            const script::GraphNode* n = pattern.graph.node(t.node);
            const std::optional<script::ScreenNode> kind = n ? script::screen_node_for_type(n->type) : std::nullopt;
            if (!kind) continue;
            if (!script::writes_screen_text(*kind) && g_mutant != detail::DisplayMutant::AnyScreenParam) continue;
            text = true;
            periodic = periodic || exec.on_timed_cycle(t.node);
        }
        if (text) facts.text_params.push_back({p.name, periodic});
    }
    facts.timed_round_end = pattern.ends_round && has_round_timer(pattern.graph);
    return facts;
}

const md::PartArg* find_arg(const md::ModePart& part, std::string_view name) {
    const auto it = std::ranges::find(part.args, name, &md::PartArg::name);
    return it == part.args.end() ? nullptr : &*it;
}

struct BoundText {
    std::tuple<ActorId, u64, u64> where;   // actor, component hash, element hash
    std::string                   element;
    const md::ModePart*           part{};
    const Starter*                pattern{};
    std::string_view              param;
    bool                          periodic{};
};

std::string part_name(const BoundText& b) {
    return "'" + b.pattern->title + "' (part " + std::to_string(b.part->id) + ")";
}

}  // namespace

std::vector<DisplayFinding> display_findings(const model::Document& doc, const md::ModeSpec& spec) {
    const script::StarterLibrary* library = mode_starter_library();
    return library != nullptr ? display_findings(doc, spec, *library) : std::vector<DisplayFinding>{};
}

std::vector<DisplayFinding> display_findings(const model::Document& doc, const md::ModeSpec& spec, const script::StarterLibrary& lib) {
    std::map<std::string_view, PatternFacts> facts_by_key;
    const auto facts_of = [&](const Starter& pattern) -> const PatternFacts& {
        auto it = facts_by_key.find(pattern.key);
        if (it == facts_by_key.end()) it = facts_by_key.emplace(pattern.key, pattern_facts(pattern)).first;
        return it->second;
    };

    std::vector<DisplayFinding> out;
    std::vector<BoundText> bound;
    std::vector<std::pair<const md::ModePart*, const Starter*>> timed_ends;
    bool has_clock = false;
    for (const md::ModePart& part : spec.parts) {
        const Starter* pattern = lib.find_pattern(part.pattern);
        if (pattern == nullptr) continue;
        has_clock = has_clock || part.pattern == kClockPattern;
        const PatternFacts& facts = facts_of(*pattern);
        if (facts.timed_round_end && g_mutant != detail::DisplayMutant::ClockStartersOnly) timed_ends.emplace_back(&part, pattern);
        for (const ScreenParamFacts& param : facts.text_params) {
            const md::PartArg* arg = find_arg(part, param.name);
            if (arg == nullptr) continue;
            const Result<script::ScreenBinding> binding = resolve_screen_arg(doc, arg->literal);
            if (!binding.has_value()) continue;
            const script::ScreenBinding& b = binding.value();
            const u64 element = g_mutant == detail::DisplayMutant::IgnoreElement ? 0 : b.element.symbol;
            const std::string shown = b.element.name.empty() ? foundation::id_name(b.element.symbol, foundation::IdKind::Element) : b.element.name;
            bound.push_back({{b.actor, b.component.symbol, element}, shown, &part, pattern, param.name, param.periodic});
        }
    }

    std::ranges::stable_sort(bound, {}, &BoundText::where);
    for (std::size_t first = 0; first < bound.size();) {
        std::size_t end = first + 1;
        while (end < bound.size() && bound[end].where == bound[first].where) ++end;
        for (std::size_t i = first; i < end; ++i) {
            for (std::size_t j = i + 1; j < end; ++j) {
                const BoundText& a = bound[i];
                const BoundText& b = bound[j];
                if (!a.periodic && !b.periodic) continue;
                out.push_back({"GM.DISPLAY.SAME_ELEMENT",
                               part_name(a) + " and " + part_name(b) + " both write the screen element '" + b.element +
                                   "', and one rewrites it four times a second, so the other never shows. Give each part its own text element.",
                               b.part->id, std::string(b.param)});
            }
        }
        first = end;
    }

    // an own value is written by a declared own value (the mode's own graph) or by a team_counter part
    std::unordered_set<u64> own_written;
    for (const md::OwnValue& own : spec.own_values) own_written.insert(script::own_value_hash(own.name, std::nullopt));
    for (const md::ModePart& part : spec.parts) {
        const md::PartArg* name = part.pattern == "team_counter" ? find_arg(part, "value_name") : nullptr;
        if (name == nullptr || !script::valid_own_name(text_of(name->literal))) continue;
        const md::PartArg* team = find_arg(part, "team");
        const bool orange = team != nullptr && team->literal == "orange";
        own_written.insert(script::own_value_hash(text_of(name->literal), orange ? script::Team::Orange : script::Team::Blue));
    }
    for (const md::ModePart& part : spec.parts) {
        const Starter* pattern = lib.find_pattern(part.pattern);
        if (pattern == nullptr) continue;
        const auto team_param = std::ranges::find_if(pattern->params, &script::StarterParam::team);
        std::optional<script::Team> team;   // a part with a team reads that team's half of the value
        if (team_param != pattern->params.end()) {
            const md::PartArg* given = find_arg(part, team_param->name);
            team = given != nullptr && given->literal == "orange" ? script::Team::Orange : script::Team::Blue;
        }
        for (const script::StarterParam& p : pattern->params) {
            const md::PartArg* arg = p.value_class.empty() ? nullptr : find_arg(part, p.name);
            if (arg == nullptr || !arg->literal.starts_with("own:")) continue;
            const std::string name(text_of(arg->literal).substr(4));
            if (!script::valid_own_name(name) || own_written.contains(script::own_value_hash(name, team))) continue;
            out.push_back({"GM.PART.VALUE_OWN_UNWRITTEN",
                           "'" + pattern->title + "' (part " + std::to_string(part.id) + ") reads '" + name +
                               "', but nothing in this mode writes it, so it stays 0. Add a part that writes it, or declare it under Own values.",
                           part.id, p.name});
        }
    }

    if (has_clock) {
        const auto warn = [&](const std::string& title, u32 part_id) {
            out.push_back({"GM.DISPLAY.CLOCK_TWO_ENDS",
                           "The screen clock counts its own time, and the round ends on the round time in Map settings, so the two can "
                           "disagree. Remove '" + title + "' and set the round time in Map settings > Game mode.",
                           part_id, {}});
        };
        if (const Starter* starter = spec.template_key.empty() ? nullptr : lib.find(spec.template_key);
            starter != nullptr && starter->ends_round && has_round_timer(starter->graph)) {
            warn(starter->title, 0);
        }
        for (const auto& [part, pattern] : timed_ends) warn(pattern->title, part->id);
    }
    return out;
}

std::vector<ScoreboardSlot> scoreboard_plan(const md::ModeSpec& spec, float canvas_w, float canvas_h) {
    struct Row { const md::ModePart* part; std::string label, placeholder; u32 rgba; };
    std::vector<Row> rows;
    std::vector<const md::ModePart*> wins;
    const auto is_orange = [](const md::ModePart& part) {
        const md::PartArg* team = find_arg(part, "team");
        return team != nullptr && team->literal == "orange";
    };
    for (const md::ModePart& part : spec.parts) {
        if (part.pattern == kScorePattern) {
            const bool orange = is_orange(part);
            rows.push_back({&part, orange ? "Orange" : "Blue", "0", orange ? kOrangeRgba : kBlueRgba});
        } else if (part.pattern == kValuePattern) {
            const md::PartArg*     value = find_arg(part, "value");
            const std::string_view name = value != nullptr ? text_of(value->literal) : std::string_view{};
            const bool             orange = name.ends_with("_orange");
            if (!orange && !name.ends_with("_blue")) continue;
            rows.push_back({&part, orange ? "Orange" : "Blue", "0", orange ? kOrangeRgba : kBlueRgba});
        } else if (part.pattern == kWinPattern) {
            wins.push_back(&part);
        } else if (part.pattern == kClockPattern) {
            rows.push_back({&part, "Time", "0:00", 0xffffffffu});
        }
    }
    if ((rows.empty() && wins.empty()) || !(canvas_w > 0) || !(canvas_h > 0)) return {};

    const bool stacked = canvas_w < 2 * kScoreboardMinColumn;
    const float column_w = stacked ? canvas_w : canvas_w / 2;
    const std::size_t lines = (stacked ? 2 * rows.size() : rows.size()) + (wins.empty() ? 0 : 1);
    const float row_h = canvas_h / static_cast<float>(lines);
    std::vector<ScoreboardSlot> plan;
    plan.reserve(2 * rows.size() + wins.size());
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const Row& r = rows[i];
        const std::string stem = "emk2_sb_" + std::to_string(r.part->id);
        const float label_y = row_h * static_cast<float>(stacked ? 2 * i : i);
        const float value_x = stacked ? 0 : column_w;
        const float value_y = stacked ? label_y + row_h : label_y;
        plan.push_back({stem + "_l", r.label, false, r.part->id, {}, 0, label_y, column_w, row_h, r.rgba, r.label});
        plan.push_back({stem + "_v", r.placeholder, true, r.part->id, "screen", value_x, value_y, column_w, row_h, r.rgba, "00:00"});
    }
    const float win_w = wins.empty() ? 0 : canvas_w / static_cast<float>(wins.size());
    for (std::size_t i = 0; i < wins.size(); ++i) {
        const md::PartArg* message = find_arg(*wins[i], "text");
        plan.push_back({"emk2_sb_" + std::to_string(wins[i]->id) + "_v", "", true, wins[i]->id, "screen", win_w * static_cast<float>(i),
                        canvas_h - row_h, win_w, row_h, is_orange(*wins[i]) ? kOrangeRgba : kBlueRgba,
                        std::string(message != nullptr ? text_of(message->literal) : std::string_view("ORANGE WINS"))});
    }
    return plan;
}

foundation::KeyText full_screen_literal(const model::Actor& actor, u64 component, const script::ScreenKey& element) {
    const foundation::HexKey actor_key(static_cast<u64>(actor.nodeid), foundation::kActor16);
    foundation::KeyText literal;
    if (perf::mutant("f6c-swap-bar")) literal.text("|");
    literal.key(actor_key, foundation::IdKind::Actor);
    if (!perf::mutant("f6c-swap-bar")) literal.text("|");
    literal.key(foundation::HexKey(component, foundation::k0xHex16), foundation::IdKind::Object).text("|");
    if (element.name.empty()) literal.key(foundation::HexKey(element.symbol, foundation::k0xHex16), foundation::IdKind::Element);
    else literal.text(element.name);
    return literal;
}

namespace detail {
void set_display_mutant(DisplayMutant m) noexcept { g_mutant = m; }
}  // namespace detail

}  // namespace echo::ui::gamemode
