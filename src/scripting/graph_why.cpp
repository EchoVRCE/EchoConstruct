#include <echo/scripting/graph_why.hpp>

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace echo::script {

namespace {

std::string g_mutant;
bool mutant(std::string_view name) noexcept { return g_mutant == name; }

enum : u8 { kHard = 1, kSoft = 2 };   // how sure a dead exit or a stuck wait is: a set value, or a variable nothing sets
enum : u8 { kNoEntry = 0, kLiveEntry = 1, kDeadEntry = 2 };

struct Edge {
    u32 node{};   // index of the other end
    u8  dead{};   // 0, kHard or kSoft
};

struct FixedCondition {
    u8          how{};        // 0: not fixed
    bool        value{};      // what the node always sees, `negate` applied
    std::string variable;     // kSoft: the variable nothing sets
};

struct EventUse {
    u64         hash{};
    std::string name;   // quoted, or words when the editor has no name for it
};

}  // namespace

struct WhyFlow {
    std::vector<u32>                    ids;
    std::unordered_map<u32, u32>        at;         // node id -> index
    std::vector<std::string>            title;
    std::vector<NodeRole>               role;
    std::vector<u8>                     value;      // a node read by wires, not run by flow
    std::vector<u8>                     entry;      // kNoEntry, kLiveEntry, kDeadEntry
    std::vector<u8>                     stuck;      // a wait flow never gets past: 0, kHard or kSoft
    std::vector<std::vector<Edge>>      out, in;
    std::vector<std::vector<u32>>       readers;    // value node -> the nodes its wires feed
    std::vector<FixedCondition>         fixed;
    std::vector<std::vector<EventUse>>  unsent;     // per On Event / Wait For Event
    std::vector<u8>                     reach_any, reach_past_branches, reach_live, reach_sure;
    std::vector<WhyLine>                graph_lines;   // NotAttached and BuildProblem lines, as why_not_run repeats them
};

namespace {

std::string in_quotes(std::string_view s) { return "'" + std::string(s) + "'"; }

std::string event_words(const EventRegistry* events, u64 hash) {
    const EventRef* e = events != nullptr ? events->find(hash) : nullptr;
    if (e == nullptr || e->name.empty()) return "an event the editor has no name for";
    std::string_view name = e->name;
    if (const std::size_t slash = name.rfind('/'); e->map_scoped && slash != std::string_view::npos) name.remove_prefix(slash + 1);
    return in_quotes(name);
}

bool event_sent(const EventRegistry* events, u64 hash) {
    if (events == nullptr || mutant("why-events-all-sent")) return true;
    const EventRef* e = events->find(hash);
    return e != nullptr && event_has_sender(*e);
}

bool listens(NodeRole r) { return r == NodeRole::OnEvent || r == NodeRole::WaitEvent; }

std::string node_title(const AuthoredGraph& g, const NodeTypeInfo* e, const GraphNode& n, const EventRegistry* events) {
    if (n.raw) return n.raw->node.type_class.empty() ? "Stock step" : "Stock step " + n.raw->node.type_class;
    std::string title = e != nullptr ? e->friendly : palette_label(n.type);
    if (e == nullptr) return title;
    if (listens(e->role) || e->role == NodeRole::SendEvent) {
        const auto ev = n.literals.find("event");
        if (ev != n.literals.end() && ev->second.bits != 0) title += " " + event_words(events, ev->second.bits);
    } else if (e->role == NodeRole::FunctionEntry) {
        const auto f = std::ranges::find(g.functions, n.id, &GraphFunction::entry);
        if (f != g.functions.end()) title += " " + in_quotes(f->name);
    } else if (!n.variable.empty()) {
        title += " " + in_quotes(n.variable);
    }
    return title;
}

bool wired(const AuthoredGraph& g, u32 node, std::string_view port) {
    return std::ranges::any_of(g.data, [&](const DataLink& l) { return l.to == node && l.in_port == port; });
}

// The variable a pin reads directly: dragged onto it, or wired from a Get Variable.
std::string variable_on(const AuthoredGraph& g, const NodeCatalog& c, u32 node, std::string_view port) {
    for (const VariableRead& r : g.reads) {
        if (r.node == node && r.port == port && r.component.empty()) return r.variable;
    }
    for (const DataLink& l : g.data) {
        if (l.to != node || l.in_port != port) continue;
        const GraphNode*    from = g.node(l.from);
        const NodeTypeInfo* e    = from != nullptr && !from->raw ? c.find(from->type) : nullptr;
        return e != nullptr && e->role == NodeRole::GetVariable ? from->variable : std::string{};
    }
    return {};
}

struct VariableWrites {
    std::unordered_set<std::string_view> set;   // by a Set Variable of this graph
    bool                                 unknown{};   // stock steps the editor cannot read write variables too
};

VariableWrites variable_writes(const AuthoredGraph& g, const NodeCatalog& c) {
    VariableWrites w;
    w.unknown = !g.raw_variables.empty();
    for (const GraphNode& n : g.nodes) {
        if (n.raw) {
            w.unknown = w.unknown || !n.raw->var_writes.empty();
            continue;
        }
        const NodeTypeInfo* e = c.find(n.type);
        if (e != nullptr && e->role == NodeRole::SetVariable) w.set.insert(n.variable);
    }
    return w;
}

FixedCondition fixed_condition(const AuthoredGraph& g, const NodeCatalog& c, const GraphNode& n, const VariableWrites& writes) {
    if (mutant("why-skips-false-branch") || n.literals.contains("condition.fparam") || wired(g, n.id, "negate")) return {};
    const auto negate  = n.literals.find("negate");
    const bool negated = negate != n.literals.end() && negate->second.bits != 0;
    if (const std::string variable = variable_on(g, c, n.id, "condition"); !variable.empty()) {
        const auto v = std::ranges::find(g.variables, variable, &GraphVariable::name);
        if (mutant("why-variables-all-set") || writes.unknown || writes.set.contains(variable) || v == g.variables.end() || v->id_key ||
            !pin_type_accepts(PinType::Bool, v->kind)) {
            return {};
        }
        return {kSoft, (v->initial.value_or(0) != 0) != negated, variable};
    }
    const auto set = n.literals.find("condition");
    if (wired(g, n.id, "condition") || set == n.literals.end()) return {};
    return {kHard, (set->second.bits != 0) != negated, {}};
}

std::vector<u8> reach(const WhyFlow& f, bool live_entries_only, u8 dead_level, u8 stuck_level) {
    std::vector<u8>  seen(f.ids.size());
    std::vector<u32> todo;
    for (u32 i = 0; i < f.ids.size(); ++i) {
        if (f.entry[i] == kLiveEntry || (f.entry[i] == kDeadEntry && !live_entries_only)) {
            seen[i] = 1;
            todo.push_back(i);
        }
    }
    while (!todo.empty()) {
        const u32 i = todo.back();
        todo.pop_back();
        if (f.stuck[i] != 0 && f.stuck[i] <= stuck_level) continue;
        for (const Edge& e : f.out[i]) {
            if ((e.dead != 0 && e.dead <= dead_level) || seen[e.node]) continue;
            seen[e.node] = 1;
            todo.push_back(e.node);
        }
    }
    return seen;
}

// Every node flow can pass through on its way to `to`, `to` included.
std::vector<u32> upstream(const WhyFlow& f, u32 to, u8 dead_level) {
    std::vector<u8>  seen(f.ids.size());
    std::vector<u32> order{to};
    seen[to] = 1;
    for (std::size_t k = 0; k < order.size(); ++k) {
        for (const Edge& e : f.in[order[k]]) {
            if ((e.dead != 0 && e.dead <= dead_level) || seen[e.node]) continue;
            seen[e.node] = 1;
            order.push_back(e.node);
        }
    }
    return order;
}

const char* branch_side(bool taken) { return taken ? "True" : "False"; }

std::string fixed_reason(const WhyFlow& f, u32 i) {
    const FixedCondition& fc = f.fixed[i];
    if (fc.how == kHard) {
        return "its 'condition' is set to a fixed value and nothing is wired into it";
    }
    return "it reads " + in_quotes(fc.variable) + ", which nothing in this script sets, so it keeps its starting value unless the object "
           "the script is on gives it another";
}

WhyLine unreachable_line(const WhyFlow& f, const AuthoredGraph& g, u32 i) {
    const GraphNode& n = *g.node(f.ids[i]);
    WhyLine line{.kind = WhyKind::Unreachable, .node = n.id, .stops = true};
    if (f.role[i] == NodeRole::FunctionEntry && !n.raw) {
        line.text = "Nothing calls " + f.title[i] + ", so its steps never run. Add a Call Function for it.";
    } else if (n.clip) {
        line.text = "No Play Timeline plays " + in_quotes(f.title[i]) + ", so it never runs. Link it from a Play Timeline, or remove it.";
        line.fix = WhyFix::RemoveNode;
    } else if (f.in[i].empty()) {
        line.text = "No wire leads into " + in_quotes(f.title[i]) + ", so it never runs. Wire a step's exit into it, or remove it.";
        line.fix = WhyFix::RemoveNode;
    } else {
        line.text = in_quotes(f.title[i]) + " is in a loop that nothing leads into, so it never runs. Wire a step's exit into the loop.";
    }
    if (line.fix == WhyFix::RemoveNode) line.fix_label = "Remove";
    return line;
}

std::vector<WhyLine> event_lines(const WhyFlow& f, u32 i) {
    std::vector<WhyLine> out;
    for (const EventUse& ev : f.unsent[i]) {
        WhyLine line{.kind = WhyKind::EventNeverSent, .node = f.ids[i], .port = "event", .fix = WhyFix::AddSendEvent,
                     .fix_label = "Add Send Event", .event = ev.hash, .stops = true};
        if (f.role[i] == NodeRole::OnEvent) {
            line.text = "Nothing ever sends " + ev.name + " to this script: no script sends it, no trigger or button of the level raises it, "
                        "and it is not an event the game sends. Add a Send Event, or pick an event the game sends.";
        } else {
            line.text = in_quotes(f.title[i]) + " waits for " + ev.name + ", which nothing ever sends, so the script never gets past it. "
                        "Add a Send Event, or pick an event the game sends.";
        }
        out.push_back(std::move(line));
    }
    return out;
}

// The finding on a Branch or Wait Until whose condition never changes; nothing when that costs no step its run.
std::optional<WhyLine> fixed_line(const WhyFlow& f, u32 i) {
    const FixedCondition& fc = f.fixed[i];
    if (fc.how == 0) return std::nullopt;
    WhyLine line{.kind = fc.how == kHard ? WhyKind::BranchNeverTaken : WhyKind::VariableNeverSet, .node = f.ids[i], .port = "condition",
                 .stops = fc.how == kHard};
    if (fc.how == kSoft) {
        line.fix       = WhyFix::AddSetVariable;
        line.fix_label = "Add Set Variable";
        line.variable  = fc.variable;
    }
    const char* fate = fc.how == kHard ? " never run from here. " : " run only if something outside this script changes it. ";
    const char* cure = fc.how == kHard ? "Wire a value or a variable into 'condition'." : "Set the variable somewhere in this script.";
    if (f.role[i] == NodeRole::WaitUntil) {
        if (fc.value) return std::nullopt;
        line.text = in_quotes(f.title[i]) + " waits for a condition that stays false: " + fixed_reason(f, i) + ". The steps after it" + fate + cure;
        return line;
    }
    const bool dead_exit_wired = std::ranges::any_of(f.out[i], [&](const Edge& e) { return e.dead == fc.how; });
    if (!dead_exit_wired) return std::nullopt;
    line.text = in_quotes(f.title[i]) + " always leaves by " + branch_side(fc.value) + ": " + fixed_reason(f, i) + ". The steps on " +
                branch_side(!fc.value) + fate + cure;
    return line;
}

std::shared_ptr<WhyFlow> build_flow(const AuthoredGraph& g, const NodeCatalog& c, const WhyFacts& facts) {
    auto flow = std::make_shared<WhyFlow>();
    WhyFlow& f = *flow;
    const std::size_t count = g.nodes.size();
    f.ids.reserve(count);
    f.at.reserve(count);
    std::vector<const NodeTypeInfo*>  type(count);
    std::unordered_map<u64, u32>      by_lowered;
    const bool has_raw = !g.raw_edges.empty() || std::ranges::any_of(g.nodes, [](const GraphNode& n) { return n.raw.has_value(); });
    // A script opened from the game's own starts threads at nodes no wire shows (its entry table, variable
    // listeners), so in one an unwired node may still run and is not called unreachable.
    bool hidden_starts = mutant("why-all-reachable") || (g.entry_order.has_value() && !mutant("why-judges-stock-starts"));
    for (u32 i = 0; i < count; ++i) {
        const GraphNode& n = g.nodes[i];
        f.ids.push_back(n.id);
        f.at.emplace(n.id, i);
        type[i] = n.raw ? nullptr : c.find(n.type);
        if (has_raw) by_lowered.emplace(lowered_id(n).raw, i);
        hidden_starts = hidden_starts || n.listener.has_value();
    }
    f.title.resize(count);
    f.role.assign(count, NodeRole::Bind);
    f.value.assign(count, 0);
    f.entry.assign(count, kNoEntry);
    f.stuck.assign(count, 0);
    f.out.resize(count);
    f.in.resize(count);
    f.readers.resize(count);
    f.fixed.resize(count);
    f.unsent.resize(count);

    const VariableWrites writes = variable_writes(g, c);
    for (u32 i = 0; i < count; ++i) {
        const GraphNode&    n = g.nodes[i];
        const NodeTypeInfo* e = type[i];
        f.title[i] = node_title(g, e, n, facts.events);
        if (e == nullptr) continue;
        f.role[i]  = e->role;
        f.value[i] = e->is_expression || e->role == NodeRole::Operator || e->role == NodeRole::GetVariable;
        if (e->role == NodeRole::Branch || e->role == NodeRole::WaitUntil) f.fixed[i] = fixed_condition(g, c, n, writes);
        if (e->role == NodeRole::WaitUntil && f.fixed[i].how != 0 && !f.fixed[i].value) f.stuck[i] = f.fixed[i].how;
        if (listens(e->role)) {
            const std::size_t events = e->role == NodeRole::OnEvent ? event_count(n) : 1;
            std::size_t picked = 0;
            for (std::size_t k = 0; k < events; ++k) {
                const auto ev = n.literals.find(listener_literal("event", k));
                if (ev == n.literals.end() || ev->second.bits == 0) continue;
                ++picked;
                if (!event_sent(facts.events, ev->second.bits)) f.unsent[i].push_back({ev->second.bits, event_words(facts.events, ev->second.bits)});
            }
            const bool none_sent = picked == 0 || f.unsent[i].size() == picked;
            if (e->role == NodeRole::WaitEvent && none_sent) f.stuck[i] = kHard;
            if (e->role == NodeRole::OnEvent) f.entry[i] = none_sent ? kDeadEntry : kLiveEntry;
        } else if (e->is_flow) {
            f.entry[i] = kLiveEntry;
        } else if (e->role == NodeRole::FunctionEntry) {
            const auto fn = std::ranges::find(g.functions, n.id, &GraphFunction::entry);
            if (fn == g.functions.end() || fn->concurrency > 0 || !fn->aliases.empty()) f.entry[i] = kLiveEntry;   // other scripts may call it
        }
    }

    const auto link = [&](u32 from, u32 to, u8 dead) {
        f.out[from].push_back({to, dead});
        f.in[to].push_back({from, dead});
    };
    const auto index = [&](u32 id) -> std::optional<u32> {
        const auto it = f.at.find(id);
        return it == f.at.end() ? std::nullopt : std::optional<u32>{it->second};
    };
    for (const ExecLink& l : g.links) {
        const std::optional<u32> from = index(l.from), to = index(l.to);
        if (!from || !to) continue;
        const FixedCondition& fc = f.fixed[*from];
        // Exit 0 is a Branch's True, exit 1 its False.
        const bool never = f.role[*from] == NodeRole::Branch && fc.how != 0 && l.exit <= 1 && (l.exit == 0) != fc.value;
        link(*from, *to, never ? fc.how : u8{0});
    }
    for (const PlayLink& p : g.plays) {
        if (const std::optional<u32> from = index(p.from), to = index(p.to); from && to) link(*from, *to, 0);
    }
    for (const GraphEntryFold& fold : g.entry_folds) {
        if (const std::optional<u32> from = index(fold.on_event), to = index(fold.target); from && to) link(*from, *to, 0);
    }
    const auto raw_link = [&](const ExecutionEdge& t) {
        const auto from = by_lowered.find(t.from.raw), to = by_lowered.find(t.to.raw);
        if (from != by_lowered.end() && to != by_lowered.end()) link(from->second, to->second, 0);
    };
    for (const RawEdge& r : g.raw_edges) raw_link(r.t);
    for (u32 i = 0; i < count; ++i) {
        const GraphNode& n = g.nodes[i];
        if (n.raw) {
            for (const ExecutionEdge& t : n.raw->exits) raw_link(t);
        } else if (f.role[i] == NodeRole::CallFunction && type[i] != nullptr) {
            const auto fn = std::ranges::find(g.functions, n.variable, &GraphFunction::name);
            if (const std::optional<u32> entry = fn != g.functions.end() ? index(fn->entry) : std::nullopt) link(i, *entry, 0);
        }
    }
    for (const DataLink& d : g.data) {
        if (const std::optional<u32> from = index(d.from), to = index(d.to); from && to) f.readers[*from].push_back(*to);
    }
    // A step the editor cannot read (a stock step it shows raw, a type it does not know) may be started in ways no
    // wire shows: with nothing leading into it, it counts as a start rather than as unreachable.
    for (u32 i = 0; i < count; ++i) {
        const bool opaque = type[i] == nullptr;
        if (f.entry[i] == kNoEntry && !f.value[i] && f.in[i].empty() && (opaque || hidden_starts)) f.entry[i] = kLiveEntry;
    }
    f.reach_any           = reach(f, false, 0, 0);
    f.reach_past_branches = reach(f, false, kHard, 0);
    f.reach_live          = reach(f, true, kHard, kHard);
    f.reach_sure          = reach(f, true, kSoft, kSoft);
    return flow;
}

void sort_lines(std::vector<WhyLine>& lines) {
    std::ranges::stable_sort(lines, {}, &WhyLine::node);
}

std::string joined_titles(const WhyFlow& f, const std::vector<u32>& nodes) {
    std::string out;
    for (std::size_t k = 0; k < nodes.size() && k < 3; ++k) out += (k ? "; " : "") + f.title[nodes[k]];
    if (nodes.size() > 3) out += "; and " + std::to_string(nodes.size() - 3) + " more";
    return out;
}

}  // namespace

std::string_view why_kind_name(WhyKind k) noexcept {
    switch (k) {
        case WhyKind::NotAttached:      return "not_attached";
        case WhyKind::BuildProblem:     return "build_problem";
        case WhyKind::CheckWarning:     return "check_warning";
        case WhyKind::EventNeverSent:   return "event_never_sent";
        case WhyKind::Unreachable:      return "unreachable";
        case WhyKind::BranchNeverTaken: return "branch_never_taken";
        case WhyKind::VariableNeverSet: return "variable_never_set";
        case WhyKind::NothingStops:     return "nothing_stops";
    }
    return "";
}

void set_why_mutant(std::string_view name) { g_mutant = name; }
bool why_mutant(std::string_view name) noexcept { return mutant(name); }

std::span<const WhyLine> GraphFindings::of(u32 node) const noexcept {
    const auto [first, last] = std::ranges::equal_range(lines, node, {}, &WhyLine::node);
    return {first, last};
}

GraphFindings graph_findings(const AuthoredGraph& g, const NodeCatalog& c, const model::Document& doc, const WhyFacts& facts) {
    GraphFindings out;
    const std::shared_ptr<WhyFlow> flow = build_flow(g, c, facts);
    WhyFlow& f = *flow;

    if (!facts.attached && !mutant("why-ignores-attach")) {
        f.graph_lines.push_back({.kind = WhyKind::NotAttached, .text = "This script is not on any object of the level, so the game never loads "
                                 "it. Attach it to an object; the level itself is the usual choice.",
                                 .fix = WhyFix::Attach, .fix_label = "Attach to the level", .stops = true});
        out.lines.push_back(f.graph_lines.back());
    }
    if (!mutant("why-drops-issues")) {
        for (const GraphRefusal& r : unsupported_constructs(g, c, doc)) {
            out.lines.push_back({.kind = WhyKind::BuildProblem, .node = g.node(r.node) != nullptr ? r.node : 0, .text = r.message, .stops = true});
            WhyLine whole = out.lines.back();
            whole.text = "The script does not build until this is fixed, so none of it runs: " + r.message;
            f.graph_lines.push_back(std::move(whole));
        }
        for (const GraphRefusal& r : graph_warnings(g, &c)) {
            out.lines.push_back({.kind = WhyKind::CheckWarning, .node = g.node(r.node) != nullptr ? r.node : 0, .text = r.message});
        }
    }
    std::vector<u8> explained(f.ids.size());
    const auto unreachable = [&](u32 i) {
        out.lines.push_back(unreachable_line(f, g, i));
        std::vector<u32> todo{i};
        explained[i] = 1;
        while (!todo.empty()) {
            const u32 at = todo.back();
            todo.pop_back();
            for (const Edge& e : f.out[at]) {
                if (explained[e.node]) continue;
                explained[e.node] = 1;
                todo.push_back(e.node);
            }
        }
    };
    // Each island of unrun steps is named once, at the step a wire should lead into: first the ones nothing leads
    // into, then one step of every loop that is left.
    const auto unrun_step = [&](u32 i) { return !f.value[i] && !f.reach_any[i] && f.role[i] != NodeRole::End; };
    for (u32 i = 0; i < f.ids.size(); ++i) {
        if (unrun_step(i) && f.in[i].empty()) unreachable(i);
    }
    for (u32 i = 0; i < f.ids.size(); ++i) {
        if (unrun_step(i) && !explained[i]) unreachable(i);
    }
    for (u32 i = 0; i < f.ids.size(); ++i) {
        for (WhyLine& line : event_lines(f, i)) out.lines.push_back(std::move(line));
        if (std::optional<WhyLine> line = fixed_line(f, i)) out.lines.push_back(std::move(*line));
    }
    sort_lines(out.lines);
    out.flow = flow;
    return out;
}

std::vector<WhyLine> why_not_run(const GraphFindings& findings, u32 node) {
    if (!findings.flow) return {};
    const WhyFlow& f = *findings.flow;
    const auto found = f.at.find(node);
    if (found == f.at.end()) return {};
    const u32 asked = found->second;

    // A value node runs when a step that reads it runs.
    std::vector<u32> steps;
    if (f.value[asked]) {
        std::vector<u8>  seen(f.ids.size());
        std::vector<u32> todo{asked};
        seen[asked] = 1;
        while (!todo.empty()) {
            const u32 at = todo.back();
            todo.pop_back();
            for (const u32 reader : f.readers[at]) {
                if (seen[reader]) continue;
                seen[reader] = 1;
                if (f.value[reader]) todo.push_back(reader);
                else steps.push_back(reader);
            }
        }
        if (steps.empty()) {
            return {{.kind = WhyKind::Unreachable, .node = node,
                     .text = "Nothing reads the value of " + in_quotes(f.title[asked]) + ", so it is never worked out. Wire it into a step's "
                             "input, or remove it.",
                     .fix = WhyFix::RemoveNode, .fix_label = "Remove", .stops = true}};
        }
        std::ranges::sort(steps);
    } else {
        steps.push_back(asked);
    }
    const auto best = [&](const std::vector<u8>& reached) {
        const auto it = std::ranges::find_if(steps, [&](u32 s) { return reached[s] != 0; });
        return it == steps.end() ? std::optional<u32>{} : std::optional<u32>{*it};
    };

    std::vector<WhyLine> lines = f.graph_lines;
    const std::string    name  = in_quotes(f.title[asked]);
    const std::optional<u32> sure = best(f.reach_sure);
    const u32 step = sure.value_or(best(f.reach_live).value_or(best(f.reach_past_branches).value_or(best(f.reach_any).value_or(steps.front()))));
    const std::string via = step == asked ? name : name + " is read by " + in_quotes(f.title[step]) + ", which";

    if (!f.reach_any[step]) {
        bool any = false;
        for (const u32 i : upstream(f, step, 0)) {
            if (!f.in[i].empty()) continue;
            any = true;
            if (i == step && step == asked) {
                for (const WhyLine& l : findings.of(node)) {
                    if (l.kind == WhyKind::Unreachable) lines.push_back(l);
                }
            } else if (f.role[i] == NodeRole::FunctionEntry) {
                lines.push_back({.kind = WhyKind::Unreachable, .node = f.ids[i],
                                 .text = via + " is a step of " + f.title[i] + ", and nothing calls that function.", .stops = true});
            } else {
                lines.push_back({.kind = WhyKind::Unreachable, .node = f.ids[i],
                                 .text = via + " only runs after " + in_quotes(f.title[i]) + ", and no wire leads into " + in_quotes(f.title[i]) + ".",
                                 .stops = true});
            }
        }
        if (!any) {
            lines.push_back({.kind = WhyKind::Unreachable, .node = f.ids[step],
                             .text = via + " is in a loop that nothing leads into, so it never runs. Wire a step's exit into the loop.", .stops = true});
        }
    } else if (!f.reach_past_branches[step] || (f.reach_live[step] && !sure)) {
        // Cut off by a Branch that always leaves the other way: for sure (a set condition) or as far as this script
        // goes (a variable nothing sets).
        const u8 level = !f.reach_past_branches[step] ? kHard : kSoft;
        std::vector<u8> leads(f.ids.size());
        for (const u32 i : upstream(f, step, 0)) leads[i] = 1;
        const std::vector<u8>& before = level == kHard ? f.reach_past_branches : f.reach_live;
        for (u32 i = 0; i < f.ids.size(); ++i) {
            if (!before[i] || f.fixed[i].how != level) continue;
            if (f.stuck[i] == level && leads[i] && i != step) {
                lines.push_back({.kind = level == kHard ? WhyKind::BranchNeverTaken : WhyKind::VariableNeverSet, .node = f.ids[i], .port = "condition",
                                 .text = via + " comes after " + in_quotes(f.title[i]) + ", which waits for a condition that stays false: " +
                                         fixed_reason(f, i) + ".",
                                 .stops = level == kHard});
                continue;
            }
            const bool cuts = std::ranges::any_of(f.out[i], [&](const Edge& e) { return e.dead == level && leads[e.node]; });
            if (!cuts) continue;
            WhyLine line{.kind = level == kHard ? WhyKind::BranchNeverTaken : WhyKind::VariableNeverSet, .node = f.ids[i], .port = "condition",
                         .text = via + " is on the " + branch_side(!f.fixed[i].value) + " side of " + in_quotes(f.title[i]) + ", which always leaves by " +
                                 branch_side(f.fixed[i].value) + ": " + fixed_reason(f, i) + ".",
                         .stops = level == kHard};
            if (level == kSoft) {
                line.fix       = WhyFix::AddSetVariable;
                line.fix_label = "Add Set Variable";
                line.variable  = f.fixed[i].variable;
            }
            lines.push_back(std::move(line));
        }
    } else if (!f.reach_live[step]) {
        for (const u32 i : upstream(f, step, kHard)) {
            if (f.entry[i] == kDeadEntry && f.unsent[i].empty()) {
                lines.push_back({.kind = WhyKind::EventNeverSent, .node = f.ids[i], .port = "event",
                                 .text = via + " runs after " + in_quotes(f.title[i]) + ", which has no event picked.", .stops = true});
            }
            if (f.entry[i] != kDeadEntry && !(f.stuck[i] == kHard && listens(f.role[i]) && i != step)) continue;
            for (WhyLine line : event_lines(f, i)) {
                if (i != asked) {
                    line.text = via + (f.entry[i] == kDeadEntry ? " runs after " : " comes after ") + in_quotes(f.title[i]) + ", and nothing ever sends " +
                                std::ranges::find(f.unsent[i], line.event, &EventUse::hash)->name + ".";
                }
                lines.push_back(std::move(line));
            }
        }
        for (const u32 i : upstream(f, step, kHard)) {
            if (f.stuck[i] != kHard || listens(f.role[i]) || i == step) continue;
            lines.push_back({.kind = WhyKind::BranchNeverTaken, .node = f.ids[i], .port = "condition",
                             .text = via + " comes after " + in_quotes(f.title[i]) + ", which waits for a condition that stays false: " +
                                     fixed_reason(f, i) + ".",
                             .stops = true});
        }
    }
    if (!lines.empty()) return lines;

    std::vector<u32> starts;
    for (const u32 i : upstream(f, step, kSoft)) {
        if (f.entry[i] == kLiveEntry && i != asked) starts.push_back(i);
    }
    std::ranges::sort(starts);
    std::string text = "Nothing stops " + name + " from running.";
    if (!starts.empty()) text += " It runs after: " + joined_titles(f, starts) + ".";
    return {{.kind = WhyKind::NothingStops, .node = node, .text = std::move(text)}};
}

std::shared_ptr<const FindingsCache::Entry> FindingsCache::get(const Inputs& in, std::string_view graph) {
    std::shared_ptr<const AuthoredGraph> now = in.store.get(graph);
    const std::scoped_lock lock(mutex_);
    auto slot = std::ranges::find(slots_, graph, &Slot::name);
    if (!now) {
        if (slot != slots_.end()) slots_.erase(slot);
        return nullptr;
    }
    if (slot == slots_.end()) slot = slots_.insert(slots_.end(), Slot{.name = std::string(graph)});
    const bool fresh = slot->entry && slot->entry->graph == now && slot->store == &in.store && slot->doc == &in.doc &&
                       slot->store_revision == in.store.revision() && slot->doc_revision == in.doc_revision;
    if (fresh && !mutant("why-cache-never-reuses")) return slot->entry;

    WhyFacts facts{.attached = false, .events = in.events};
    for (const Attached& a : attached_scripts(in.doc, in.store, in.map)) facts.attached = facts.attached || a.graph == graph;
    auto entry = std::make_shared<Entry>();
    entry->findings = graph_findings(*now, in.catalog, in.doc, facts);
    entry->graph    = std::move(now);
    ++builds_;
    slot->store          = &in.store;
    slot->doc            = &in.doc;
    slot->store_revision = in.store.revision();
    slot->doc_revision   = in.doc_revision;
    slot->entry          = std::move(entry);
    return slot->entry;
}

void FindingsCache::clear() {
    const std::scoped_lock lock(mutex_);
    slots_.clear();
}

FindingsCache& findings_cache() {
    static FindingsCache cache;
    return cache;
}

}  // namespace echo::script
