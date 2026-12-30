#pragma once
// Finding producers by registration (FW design 2.0 item 2): a packet adds Problems findings from its own file. With
// nothing registered validate() runs exactly as before: no index is built and no producer runs.
#include <chrono>
#include <memory>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <echo_contracts.hpp>
#include <ui/preflight.hpp>

namespace echo::script { class GraphStore; class EventRegistry; }

namespace echo::ui {

class EditorController;

// The session facts a producer may read. Built by producer_context() only, so the Problems cache, the agent and the
// Inspector see the same facts and give the same answers.
struct ProducerContext {
    const script::GraphStore*     graphs{};    // the session's graphs; null: no authored graphs
    const script::EventRegistry*  events{};    // current for the document (level_events)
    std::filesystem::path         install_root;   // as the export job would use it; empty: no game folder
    std::filesystem::path         extract_root;   // Settings::extract_root resolved (empty field: <app data>\corpus)
    std::filesystem::path         corpus;         // the open session's corpus, the one the export reads
};

// Built-in findings by actor, built once per validate() run when any producer is registered: O(F log F).
class ActorFindingIndex {
public:
    explicit ActorFindingIndex(std::span<const PreflightFinding> existing);
    std::span<const u32> of(ActorId) const;   // indices into ProducerInput::existing; empty span when none
private:
    std::vector<std::pair<ActorId, u32>> rows_;   // sorted by actor, then index
    std::vector<u32>                     indices_;   // rows_' second column, so of() returns a contiguous span
};

// A producer with much to do stops near `until`, keeps where it is in `kept` and sets `more`: it is called again with
// the same input. One that ignores this answers whole.
struct ProducerPieces {
    std::chrono::steady_clock::time_point until;
    std::shared_ptr<void>                 kept;
    bool                                  more{};
};

struct ProducerInput {
    const model::Document&            doc;
    PreflightIntent                   intent;
    const PreflightSources&           sources;
    const ProducerContext&            context;
    std::span<const PreflightFinding> existing;    // every built-in finding of this run, before producers
    const ActorFindingIndex&          by_actor;
    ProducerPieces*                   pieces{};    // null: the whole answer at once
};
using FindingProducer = void (*)(const ProducerInput&, std::vector<PreflightFinding>& add);
// What the producer's output depends on beyond the document revision, graphs revision and census already in the
// cache key. Null: nothing extra.
using ProducerInputsGeneration = u64 (*)(const ProducerContext&);
struct FindingProducerRegistration {
    FindingProducerRegistration(std::string_view id, FindingProducer, ProducerInputsGeneration = nullptr);
};
std::vector<std::string> finding_producer_errors();       // duplicate id
u64 producers_generation(const ProducerContext&);          // combines every registration's value; O(registrations)

// The one builder. The app installs the source once at start (app/producer_context.cpp); before that, and in test
// exes that never install one, it returns an empty context.
using ProducerContextSource = ProducerContext (*)(const EditorController&);
void set_producer_context_source(ProducerContextSource);
ProducerContext producer_context(const EditorController&);

namespace detail {
bool any_finding_producer() noexcept;
std::vector<std::string> finding_producer_ids();   // in registration order
// Runs every registered producer in registration order; each sees only `existing`. Appends to `out`.
void run_finding_producers(const model::Document&, PreflightIntent, const PreflightSources&, const ProducerContext&,
                           std::span<const PreflightFinding> existing, std::vector<PreflightFinding>& out);
// The same a few milliseconds at a time, with the same `input` each time. True once the last producer has answered.
struct ProducerPlace {
    std::size_t    row{};
    ProducerPieces pieces;
};
bool step_finding_producers(ProducerInput input, ProducerPlace&, std::vector<PreflightFinding>& out);
// Must-fail seam-cache-ignores-generation: producers_generation answers 0.
inline bool g_mutant_generation_ignored = false;
// Must-fail seam-events-stale-after-graph-edit: level_events keys on publishes only, as before G1.
inline bool g_mutant_events_key_ignores_graphs = false;
}  // namespace detail

}  // namespace echo::ui
