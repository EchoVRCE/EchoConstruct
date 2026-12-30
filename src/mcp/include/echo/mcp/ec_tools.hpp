#pragma once

#include <functional>
#include <span>
#include <future>
#include <string>
#include <string_view>
#include <vector>

#include <echo/mcp/main_queue.hpp>
#include <echo/mcp/tool.hpp>

namespace echo::mcp {
class GatedResult;
}
namespace echo::agent {
class Bridge;
enum class NameOn;
mcp::GatedResult gated(Bridge&, mcp::ToolResult, NameOn);
mcp::GatedResult gated_unnamed(mcp::ToolResult);
}  // namespace echo::agent

namespace echo::mcp {

// A hook's answer after the editor's id gate (FWR-93 d, FWR-98): only agent::gated and agent::gated_unnamed make one,
// so a slot filled with raw bytes does not compile.
class GatedResult {
public:
    ToolResult wire() && { return std::move(result_); }

private:
    explicit GatedResult(ToolResult result) : result_(std::move(result)) {}
    friend GatedResult agent::gated(agent::Bridge&, ToolResult, agent::NameOn);
    friend GatedResult agent::gated_unnamed(ToolResult);
    ToolResult result_;
};

// The render path (MCP_DESIGN 16.1): submit returns at once; the future becomes ready when the capture has been
// collected and encoded, frames later. A4 implements it over PreviewRenderer's capture tickets.
class CaptureQueue {
public:
    virtual ~CaptureQueue() = default;
    virtual std::future<ToolResult> submit(std::string_view args_json, const CallContext& ctx) = 0;
};

// The seven tools of MCP_DESIGN 6 behind their frozen envelopes. ec_status is complete; a tool whose service has not
// landed answers E_NOT_IMPLEMENTED. Every hook is optional, so the core runs (and is tested) without an editor.
struct EcToolHooks {
    MainQueue*                                  main{};            // where every main-thread hook below runs
    CaptureQueue*                               capture{};         // A4
    std::function<GatedResult()>                editor_status;     // main thread; a JSON object for ec_status.editor
    std::function<GatedResult(std::string_view)> edit;              // main thread; A3's batch engine
    // Dispatch worker; replaces `edit` when set: A3e's sliced apply answers across frames, so it cannot be a
    // main-thread call.
    std::function<GatedResult(const CallContext&, std::string_view)> edit_worker;
    std::function<GatedResult(std::string_view)> history;           // main thread; A3
    std::function<GatedResult(const CallContext&, std::string_view)> read;   // dispatch worker; A3's read envelope
    std::function<GatedResult(const CallContext&, std::string_view)> job;    // dispatch worker; after the scope checks
    std::function<GatedResult(const CallContext&, std::string_view)> docs;   // dispatch worker; A7's ec_docs
    std::string                                 docs_hash;         // ec_status reports it and compares skill_hash
    Server::Options                             limits;            // reported by ec_status
    std::string mutant_undeclared_param;   // test-only: the generated schemas leave this parameter out
};

// A top-level argument of ec_render or ec_job and its JSON schema. Those tools' schemas are generated from these
// tables and refuse anything else, so a parameter a handler reads must be listed here.
struct ToolParam {
    std::string_view name;
    std::string_view schema;
};
std::span<const ToolParam> tool_params(std::string_view tool);

std::vector<ToolDef> make_ec_tools(EcToolHooks hooks);

// The conventions line (MCP_DESIGN 11.1): ec_status and the server instructions both carry exactly this text.
std::string_view conventions();

}  // namespace echo::mcp
