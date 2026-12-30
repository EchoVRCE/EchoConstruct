#pragma once

// "Why didn't this run?": what keeps a script graph, or one node of it, from running in the game, worked out from
// the graph and the level alone (no game, no trace). These are explanations and offers; nothing here refuses an edit.

#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/scripting/event_registry.hpp>
#include <echo/scripting/graph_commands.hpp>

namespace echo::script {

enum class WhyKind : u8 {
    NotAttached,        // no object of the level hosts the graph
    BuildProblem,       // an issue of the Check: the script does not build
    CheckWarning,       // a warning of the Check: it builds and runs, but not as drawn
    EventNeverSent,     // an On Event or Wait For Event whose event nothing sends
    Unreachable,        // a step no wire leads into
    BranchNeverTaken,   // a Branch whose condition is a fixed value
    VariableNeverSet,   // a condition reads a variable nothing in the script sets
    NothingStops,       // why_not_run's answer when it found nothing
};
std::string_view why_kind_name(WhyKind) noexcept;   // "not_attached", "event_never_sent", ...

enum class WhyFix : u8 { None, Attach, AddSendEvent, RemoveNode, AddSetVariable };

struct WhyLine {
    WhyKind     kind{};
    u32         node{};       // the node the line is about and where Go to lands; 0: the graph as a whole
    std::string port;         // the pin, when the line is about one
    std::string text;         // plain words, real names
    WhyFix      fix{};        // the one-click fix, when there is a mechanical one
    std::string fix_label;    // what its button says; empty without a fix
    u64         event{};      // AddSendEvent: the event to send
    std::string variable;     // AddSetVariable: the variable to set
    // True for a line that says something certainly never runs; false for a warning or a "may".
    bool        stops{};
    friend bool operator==(const WhyLine&, const WhyLine&) = default;
};

// What the analysis needs from outside the graph. The caller gathers it once per analysis.
struct WhyFacts {
    bool                 attached = true;   // an object of this level hosts the graph
    const EventRegistry* events = nullptr;  // who sends what; null: every event counts as sent
};

struct WhyFlow;   // the reachability the analysis worked out, kept for why_not_run

struct GraphFindings {
    std::vector<WhyLine>           lines;   // graph-wide lines (node 0) first, then by node
    std::shared_ptr<const WhyFlow> flow;

    std::span<const WhyLine> of(u32 node) const noexcept;
};

// Every finding of the graph. One pass over the graph and one Check (no code generation); run it when the graph or
// the level changed, never per frame.
GraphFindings graph_findings(const AuthoredGraph&, const NodeCatalog&, const model::Document&, const WhyFacts&);

// The answer for one node: every reason it never runs, each with where to go and the fix when there is one, or a
// single NothingStops line naming what starts it. A value node answers for the steps that read it.
std::vector<WhyLine> why_not_run(const GraphFindings&, u32 node);

// The findings of the level's graphs, analysed on first ask and again only after the graph, the store or the
// document changed. The Graph panel's badges and the agent's graph_finding entities read the same entries.
class FindingsCache {
public:
    struct Inputs {
        const GraphStore&      store;
        const model::Document& doc;
        u64                    doc_revision{};
        const NodeCatalog&     catalog;
        const EventRegistry*   events{};
        std::string_view       map;
    };
    struct Entry {
        std::shared_ptr<const AuthoredGraph> graph;   // held, so its address names this revision
        GraphFindings                        findings;
    };
    // Null when the store has no graph of that name.
    std::shared_ptr<const Entry> get(const Inputs&, std::string_view graph);
    int  builds() const noexcept { return builds_; }
    void clear();

private:
    struct Slot {
        std::string                  name;
        const void*                  store{};
        const model::Document*       doc{};
        u64                          store_revision{}, doc_revision{};
        std::shared_ptr<const Entry> entry;
    };
    std::mutex        mutex_;
    std::vector<Slot> slots_;
    int               builds_ = 0;
};
FindingsCache& findings_cache();

// Test faults in the analysis itself: "why-ignores-attach", "why-skips-false-branch", "why-events-all-sent",
// "why-all-reachable", "why-judges-stock-starts", "why-drops-issues", "why-variables-all-set",
// "why-cache-never-reuses", "why-agent-hides-findings". Empty: none.
void set_why_mutant(std::string_view);
bool why_mutant(std::string_view) noexcept;

}  // namespace echo::script
