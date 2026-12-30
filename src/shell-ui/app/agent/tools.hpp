#pragma once
// A3's tool bodies behind A2's envelopes: ec_edit (the batch engine), ec_read, ec_history, ec_job's install
// approval and the editor part of ec_status.

#include <functional>
#include <span>
#include <string>
#include <string_view>

#include <echo/mcp/ec_tools.hpp>

#include "bridge.hpp"

namespace echo::agent {

mcp::ToolResult run_edit(Bridge&, std::string_view args_json);                            // main thread, unsplit

// One ec_edit call that can run across frames (MCP_DESIGN 8.7). Main thread. start() parses the call, refuses it
// or opens its BatchScope; step() runs ops until none is left, one failed, or the budget is spent (a slice ends
// after the op that crosses it, and an op the cost model calls heavy runs alone in its slice); finish() checks
// the guard, then commits or rolls back. Destroying a started run rolls it back.
class EditRun {
public:
    explicit EditRun(Bridge&);
    EditRun(const EditRun&)            = delete;
    EditRun& operator=(const EditRun&) = delete;
    ~EditRun();

    std::optional<mcp::ToolResult> start(std::string_view args_json);   // set: the call is answered, nothing open
    bool            step(double budget_ms);                              // true once no op is left to run
    mcp::ToolResult finish();
    mcp::ToolResult cancel();                                            // rolls back; the reply says so

    // A sliced run stages its post-state at the end of each slice, so its commit is a pointer swap, and its
    // rollback unwinds across frames: cancel() and a failing finish() leave unwinding() set until unwind()
    // has reverted every command.
    void               set_sliced() noexcept;
    bool               unwinding() const noexcept;
    bool               unwind(double budget_ms);   // true once the scope is closed
    std::span<const Bridge::SliceCost> slices() const noexcept;

    double             estimate_ms() const;
    bool               dry_run() const;
    std::size_t        done() const;
    std::size_t        total() const;
    const std::string& label() const;

private:
    struct State;
    std::unique_ptr<State> s_;
};
mcp::ToolResult run_history(Bridge&, std::string_view args_json);                         // main thread
mcp::ToolResult run_read(Bridge&, const mcp::CallContext&, std::string_view args_json);   // any worker
mcp::ToolResult run_job(Bridge&, const mcp::CallContext&, std::string_view args_json);    // any worker
std::string     editor_status(Bridge&);                                                    // main thread

// Where gated() names a result's ids: against the open document on this (the main) thread, on the main thread from a
// worker, or without a document (ids read as "unnamed ... #n").
enum class NameOn { Here, Main, Nowhere };

// A tool result as it goes on the wire: only gated() and gated_unnamed() make one, after with_id_names wrote its text
// (FWR-93 d, FWR-96), and every mcp slot takes one (FWR-98), so a hook that skipped the gate does not compile.
using GatedResult = mcp::GatedResult;
GatedResult gated(Bridge&, mcp::ToolResult result, NameOn where);
// The same gate with no document: ids read as "unnamed ... #n".
GatedResult gated_unnamed(mcp::ToolResult result);
// Text the mcp layer takes as a string (instructions, resource pages, prompts), through the same gate.
std::string gated_text(Bridge&, std::string_view text, NameOn where);
// What a worker sends when the main thread did not name the result `made` in time: the busy error, which holds no id,
// so nothing is named off the main thread (FWR-85).
mcp::ToolResult unanswered_reply(std::string_view made);

using GatedHook = std::function<GatedResult(const mcp::CallContext&, std::string_view)>;

// Fills the A3 hooks of `hooks` (edit, history, read, job, editor_status); `main` must already be set.
void install_agent_hooks(mcp::EcToolHooks& hooks, Bridge&);
// ec_docs (A7), typed like every other hook.
void install_docs_hook(mcp::EcToolHooks& hooks, GatedHook docs);

// Must-fail switches for agent_batch_tests.
inline bool g_mutant_dry_run_commits = false;   // a dry run keeps its changes
inline bool g_mutant_job_waits       = false;   // an install request waits for the click
inline bool g_mutant_failed_slice_commits = false;   // a failing op ends a sliced batch but keeps what ran
inline bool g_mutant_rollback_in_one_frame = false;  // a sliced batch's rollback reverts everything in one frame

}  // namespace echo::agent
