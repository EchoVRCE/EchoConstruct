// W7-HEAL's one-click fixes for script checks (fix_registry.hpp). Create-variable and insert-wait change the graph by
// script::heal_all, as one undo step, and say what they did; pick-object opens the node that lacks one; attach puts
// the graph on the selected object. A graph that carries one of the game's own scripts is opened, never changed.
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <echo/persistence/minted_name.hpp>
#include <echo/document-model/document.hpp>
#include <echo/scripting/graph_heals.hpp>
#include <ui/controller.hpp>
#include <ui/fix_registry.hpp>
#include <ui/graph_check.hpp>
#include <ui/script_export.hpp>
#include <ui/session.hpp>
#include <ui/object_names.hpp>

#include "agent/script_graphs.hpp"
#include "graph_panel.hpp"

namespace echo::shell {
namespace {

constexpr const char* kHealCode = "PRE.FIX.SCRIPT_HEAL";

Status refused(std::string message, const ui::PreflightFinding& f) {
    return Status(std::vector{Diagnostic{Severity::Blocking, kHealCode, std::move(message), f.code, {}}});
}

Status told(std::vector<std::string> sentences, const ui::PreflightFinding& f) {
    std::vector<Diagnostic> out;
    for (std::string& s : sentences) out.push_back(Diagnostic{Severity::Info, kHealCode, std::move(s), f.code, {}});
    return Status(std::move(out));
}

// The graphs a finding is about: the one it names, or every stored graph when it names none (a failed job's
// refusal reaches the Issues list without its graph).
std::vector<std::string> graphs_of(const script::GraphStore& store, const ui::PreflightFinding& f) {
    if (f.graph.empty()) return store.names();
    return store.get(f.graph) ? std::vector{f.graph} : std::vector<std::string>{};
}

std::string quoted_node(const script::AuthoredGraph& g, const script::NodeCatalog& c, u32 id) {
    const script::GraphNode*    n = g.node(id);
    const script::NodeTypeInfo* e = n != nullptr ? c.find(n->type) : nullptr;
    return e != nullptr && !e->friendly.empty() ? "'" + e->friendly + "'" : std::string("the node");
}

struct Found {
    std::string graph;
    u32         node{};
};
std::optional<Found> first_refusal(ui::EditorController& c, const script::NodeCatalog& catalog, const std::vector<std::string>& graphs,
                                   std::initializer_list<std::string_view> codes) {
    const script::GraphStore& store = *c.session().graphs();
    for (const std::string& name : graphs) {
        const std::shared_ptr<const script::AuthoredGraph> g = store.get(name);
        if (g == nullptr) continue;
        for (const script::GraphRefusal& r : script::unsupported_constructs(*g, catalog, c.document())) {
            if (std::ranges::find(codes, std::string_view(r.code)) != codes.end()) return Found{name, r.node};
        }
    }
    return std::nullopt;
}

Status submit_graph(ui::EditorController& c, const std::string& name, std::shared_ptr<const script::AuthoredGraph> before,
                    script::AuthoredGraph after, const std::string& label) {
    persist::AuthoredCommand authored{
        std::make_unique<script::GraphEditCommand>(c.session().graphs(), name, std::move(before),
                                                   std::make_shared<const script::AuthoredGraph>(std::move(after)), label),
        persist::JournaledCommand{std::string(ui::kGraphEditKind), {}}};
    return c.submit_command(std::move(authored), label);
}

Status heal_fix(ui::EditorController& c, const ui::PreflightFinding& f, std::string_view code, const std::string& label,
                std::string_view by_hand) {
    std::string                                why;
    const script::NodeCatalog*                 catalog = ui::script_catalog(&why);
    const std::shared_ptr<script::GraphStore>& store = c.session().graphs();
    if (catalog == nullptr || store == nullptr) return refused("The editor cannot change the script here: " + (why.empty() ? "no level is open." : why), f);

    struct Change {
        std::string                                  name;
        std::shared_ptr<const script::AuthoredGraph> before;
        script::HealedGraph                          healed;
    };
    std::vector<Change>  changes;
    std::optional<Found> from_the_game, left;
    for (const std::string& name : graphs_of(*store, f)) {
        const std::optional<Found> found = first_refusal(c, *catalog, {name}, {code});
        if (!found) continue;
        std::shared_ptr<const script::AuthoredGraph> before = store->get(name);
        std::optional<script::HealedGraph>           healed = script::heal_all(*before, *catalog, c.document(), code);
        if (healed) {
            changes.push_back({name, std::move(before), std::move(*healed)});
        } else if (script::carries_stock_script(*before)) {
            if (!from_the_game) from_the_game = found;
        } else if (!left) {
            left = found;
        }
    }
    if (changes.empty()) {
        if (from_the_game) {
            graph_panel_focus(from_the_game->graph, from_the_game->node);
            return refused("'" + from_the_game->graph + "' came from one of the game's own scripts, and the editor does not change those on "
                           "its own. It is open on the Script page at the step to change: " + std::string(by_hand), f);
        }
        if (left) {
            graph_panel_focus(left->graph, left->node);
            return refused("The editor could not fix '" + left->graph + "' on its own. It is open on the Script page at the step to change: " +
                           std::string(by_hand), f);
        }
        return told({"No script needs this fix any more."}, f);
    }

    const bool                      step_by_step = script::heal_mutant() == "heal-two-undo";
    std::size_t                     commands = 0;
    for (const Change& ch : changes) commands += step_by_step ? ch.healed.steps.size() : 1;
    std::optional<ui::BatchScope>   batch;
    if (commands > 1 && !step_by_step) batch.emplace(c, label, false);
    std::vector<std::string> did;
    for (Change& ch : changes) {
        if (step_by_step) {
            std::shared_ptr<const script::AuthoredGraph> at = ch.before;
            for (script::AuthoredGraph& step : ch.healed.steps) {
                if (Status s = submit_graph(c, ch.name, at, step, label); !s.ok()) return s;
                at = store->get(ch.name);
            }
        } else if (Status s = submit_graph(c, ch.name, ch.before, std::move(ch.healed.graph), label); !s.ok()) {
            if (batch) batch->rollback();
            return s;
        }
        for (std::string& sentence : ch.healed.did) did.push_back("In '" + ch.name + "': " + std::move(sentence));
    }
    if (batch) batch->commit();
    did.back() += " Undo takes it back.";
    return told(std::move(did), f);
}

Status create_variable_fix(ui::EditorController& c, const ui::PreflightFinding& f) {
    return heal_fix(c, f, "SCR.GRAPH.UNKNOWN_VARIABLE", "Create missing script variables",
                    "add the variable in the Variables list, or point the input at a variable that exists.");
}

Status insert_wait_fix(ui::EditorController& c, const ui::PreflightFinding& f) {
    return heal_fix(c, f, "SCR.GRAPH.EXEC_LOOP_NO_WAIT", "Put a wait in script loops", "put a Delay or a Wait A Frame in the loop.");
}

Status pick_actor_fix(ui::EditorController& c, const ui::PreflightFinding& f) {
    std::string                                why;
    const script::NodeCatalog*                 catalog = ui::script_catalog(&why);
    const std::shared_ptr<script::GraphStore>& store = c.session().graphs();
    if (catalog == nullptr || store == nullptr) return refused("The script cannot be opened here: " + (why.empty() ? "no level is open." : why), f);
    std::optional<Found> at;
    if (!f.graph.empty() && f.node != 0 && store->get(f.graph)) at = Found{f.graph, f.node};
    if (!at) at = first_refusal(c, *catalog, graphs_of(*store, f), {"SCR.GRAPH.NO_ACTOR", "SCR.GRAPH.ACTOR_MISSING"});
    if (!at && !f.graph.empty() && store->get(f.graph)) at = Found{f.graph, 0};
    if (!at) return told({"No script is missing its object any more."}, f);
    graph_panel_focus(at->graph, at->node);
    const std::string where = at->node != 0 ? " at " + quoted_node(*store->get(at->graph), *catalog, at->node) : std::string();
    return told({"Opened '" + at->graph + "'" + where + ". Select the object in the level, then press 'Use selected' on the step's object input."}, f);
}

Status attach_graph_fix(ui::EditorController& c, const ui::PreflightFinding& f) {
    const std::shared_ptr<script::GraphStore>&         store = c.session().graphs();
    const std::shared_ptr<const script::AuthoredGraph> graph = store && !f.graph.empty() ? store->get(f.graph) : nullptr;
    if (graph == nullptr) return refused("This problem names no script to attach.", f);
    const model::Document& doc = c.document();
    std::optional<ActorId> host = c.selection().primary();
    const bool             selected = host.has_value();
    if (!host) host = c.session().level_script_host();
    if (!host) return refused(script::attach_unavailable(doc), f);
    const std::string map = agent::script_map_name(c);
    if (map.empty()) return refused("The map has no name yet, and a script is attached under its map's name. Name the map, then attach.", f);
    auto made = script::ScriptAttachCommand::make(doc, *host, script::ScriptAttachCommand::Direction::Attach, map, f.graph,
                                                  graph->instance);
    if (!made.has_value()) return Status(std::vector<Diagnostic>(made.diagnostics().begin(), made.diagnostics().end()));
    persist::AuthoredCommand authored{std::move(made.value()), persist::JournaledCommand{"script.attach", {}}};
    if (Status s = c.submit_command(std::move(authored), "Attach script"); !s.ok()) return s;
    if (const script::NodeCatalog* catalog = ui::script_catalog()) {
        if (std::string missing = ui::attached_but_incomplete(*graph, *catalog, c.document()); !missing.empty()) return told({std::move(missing)}, f);
    }
    const model::Actor* actor = model::find_actor(c.document(), *host);
    const std::string   name = actor != nullptr && !actor->name.empty() ? "'" + ui::shown_object_name(*actor) + "'" : std::string();
    if (selected) return told({"Attached '" + f.graph + "' to " + (name.empty() ? "the selected object" : name) + ". Undo takes it back."}, f);
    return told({"Nothing was selected, so '" + f.graph + "' is attached to " + (name.empty() ? "" : name + ", ") +
                 "the object that runs this level's scripts. Undo takes it back."}, f);
}

const ui::FixHandlerRegistration kCreateVariable{ui::PreflightFix::ScriptCreateVariable, create_variable_fix, ui::FixSafety::Safe};
// Changes when the loop's steps run, so it waits for its own click instead of joining "Fix all safe".
const ui::FixHandlerRegistration kInsertWait{ui::PreflightFix::ScriptInsertWait, insert_wait_fix};
const ui::FixHandlerRegistration kPickActor{ui::PreflightFix::ScriptPickActor, pick_actor_fix};
const ui::FixHandlerRegistration kAttachGraph{ui::PreflightFix::ScriptAttachGraph, attach_graph_fix};

const ui::KnownFixRegistration kUnknownVariable{"SCR.GRAPH.UNKNOWN_VARIABLE", ui::PreflightFix::ScriptCreateVariable, "Create the variable"};
const ui::KnownFixRegistration kLoopNoWait{"SCR.GRAPH.EXEC_LOOP_NO_WAIT", ui::PreflightFix::ScriptInsertWait, "Put a wait in the loop"};
const ui::KnownFixRegistration kNoActor{"SCR.GRAPH.NO_ACTOR", ui::PreflightFix::ScriptPickActor, "Pick the object"};
const ui::KnownFixRegistration kActorMissing{"SCR.GRAPH.ACTOR_MISSING", ui::PreflightFix::ScriptPickActor, "Pick the object"};
const ui::KnownFixRegistration kOnNoObject{"SCR.GRAPH.ON_NO_OBJECT", ui::PreflightFix::ScriptAttachGraph, "Attach it"};
const ui::KnownFixRegistration kMissingActor{"SCR.GRAPH.MISSING_ACTOR", ui::PreflightFix::ScriptPickActor, "Pick the object"};

}  // namespace
}  // namespace echo::shell
