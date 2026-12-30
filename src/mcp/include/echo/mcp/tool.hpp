#pragma once

// MCP_DESIGN 21.0, as amended by the design decision of 2026-10-30: the network thread never blocks.
// `ToolDef::call` runs on a worker of the server's dispatch pool, never on the network thread, so a call may wait
// (on the main-thread queue, on a capture) without delaying any other request or session.
// No editor and no platform includes here: this layer is shared with a future Quest build.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::mcp {

class Transport;

struct CallContext {
    std::string                                       session;
    std::string                                       client;
    u32                                               scopes{};
    const std::atomic<bool>*                          cancelled{};   // set by notifications/cancelled, revoke or stop
    std::function<void(double pct, std::string line)> progress;      // notifications/progress, when the client asked
};

struct ContentBlock {
    enum Kind : u8 { Text, Image, ResourceLink } kind{Text};
    std::string mime, data_or_uri;
};
struct ToolResult {
    bool                      is_error{};
    std::string               json;    // a JSON object: the structured result, also sent as the text block
    std::vector<ContentBlock> extra;   // image / resource_link
    bool                      retryable{};   // nothing was applied: a same-request_id retry runs the call again
};

enum Scope : u32 { Read = 1, Edit = 2, Jobs = 4, Files = 8, Play = 16 /* install opt-in; never sufficient alone */ };

struct ToolDef {
    std::string name, title, description;   // description includes 1-2 input examples
    std::string input_schema, output_schema;   // JSON Schema text; THIN envelopes (MCP_DESIGN 6)
    bool        read_only{}, destructive{}, idempotent{};
    u32         required_scopes{Read};
    enum class Task : u8 { Forbidden, Optional } task{Task::Forbidden};
    std::function<ToolResult(const CallContext&, std::string_view args_json)> call;   // on a dispatch worker
};

using ResourceProvider = std::function<std::optional<ContentBlock>(std::string_view uri)>;
using PromptProvider   = std::function<std::optional<std::string>(std::string_view name, std::string_view args_json)>;

// `{"code":..., "message":..., "fix":...}` with is_error set: the error shape of MCP_DESIGN 4.3.
ToolResult tool_error(std::string_view code, std::string_view message, std::string_view fix = {});
// A tool_error that applied nothing (busy, cancelled before it started, timed out in the queue): never cached.
ToolResult retryable_error(std::string_view code, std::string_view message, std::string_view fix = {});

// 256 random bits as 64 hex digits, from the OS generator: the bearer token for one enable (MCP_DESIGN 15.1).
std::string make_token();

class Server {
public:
    struct Options {
        u16         port{47615};            // 0 = any free port; a busy port falls back to a free one
        std::string token;                  // bearer token; start() refuses an empty one
        std::string instructions;
        // JSON arrays served as resources/list, resources/templates/list and prompts/list (MCP_DESIGN 14.3).
        std::string resources_json{"[]"}, resource_templates_json{"[]"}, prompts_json{"[]"};
        u32         max_sessions{2};
        u32         default_scopes{Read};   // scopes a new session gets
        u32         max_calls_in_flight{4};   // per session; one more answers E_BUSY at once
        u32         calls_per_second{20};     // per session
        // Network thread, whenever the server revokes a session (Disconnect agents, idle reap, eviction); must not block.
        std::function<void(const std::string& session)> on_session_end;
        std::string version{"0"};
        u32         tools_page_size{25};      // tools/list entries per page; 0 = one page
        // Test-only mutant: run tool calls on the network thread. mcp_core's must-fail turns it on to prove the
        // concurrency test can fail; nothing else may set it.
        bool mutant_inline_dispatch{};
        // Test-only mutants for mcp_core's must-fails, one per guarded property.
        bool mutant_skip_origin_check{};
        bool mutant_accept_empty_token{};
        bool mutant_cache_transient{};       // cache retryable errors as final results
        bool mutant_join_cancelled{};        // a retry joins a cancelled run and gets its cancellation
        bool mutant_no_session_eviction{};   // a full session table refuses instead of evicting an idle session
        bool mutant_no_progress{};           // drop every progress report
        bool mutant_ignore_cancel{};         // answer a cancel but leave the run's cancel flag unset
        bool mutant_task_sync{};             // ignore `task` and answer a task-augmented call synchronously
        bool mutant_ignore_cursor{};         // tools/list always sends the first page
        bool mutant_inproc_drop_session{};   // the in-process transport loses the Mcp-Session-Id
        bool mutant_no_connect_notice{};     // take_connected_clients never lists a new session
    };
    struct Stats {
        u16 port{};
        u32 sessions{};
        u32 calls_in_flight{};
    };

    static std::unique_ptr<Server> start(Options, std::vector<ToolDef>, ResourceProvider, PromptProvider, Status& why);
    ~Server();
    void stop();   // cancels every call, joins the threads; idempotent
    void revoke_all();
    void set_default_scopes(u32 scopes);   // for sessions created from now on
    void notify_progress(std::string_view session, std::string_view task, double pct, std::string_view line);
    // The clientInfo names of sessions opened since the last call (any thread; the editor's first-connect notice).
    std::vector<std::string> take_connected_clients();
    std::vector<std::string> session_clients() const;   // the clientInfo name of every open session; any thread
    std::string tools_list_payload() const;   // every tool, as one tools/list page would carry them (criterion 1)
    // The in-process client's transport (tests, the A7 eval runner): the same checks, sessions, request table and
    // progress stream as a socket client, without a socket. It must not outlive the server or race its stop().
    std::unique_ptr<Transport> in_process_transport();
    Stats       stats() const;

    struct Impl;

private:
    explicit Server(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> impl_;
};

}  // namespace echo::mcp
