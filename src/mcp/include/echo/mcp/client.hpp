#pragma once

// The client half of the agent server (MCP_DESIGN 4.1 C1/C2): the in-process client for tests and the A7 eval runner,
// the runtime file the editor writes for local discovery, and the stdio shim's proxy loop.
// Std only, like tool.hpp: the platform transport sits behind `Transport` (platform.hpp has the Windows one).

#include <atomic>
#include <filesystem>
#include <functional>
#include <istream>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

#include <echo_contracts.hpp>

#include <echo/mcp/json.hpp>

namespace echo::mcp {

struct TransportRequest {
    std::string method{"POST"};   // POST a message, GET the session's event stream, DELETE the session
    std::string body;
    std::string session_id;
    std::string protocol_version;
};

struct TransportReply {
    int         status{};      // 0: the server could not be reached
    std::string session_id;    // Mcp-Session-Id, when the server sent one
    std::string body;          // the response message, whether it came as JSON or as the stream's last event
    std::string error;         // why status is 0
    bool        delivered{};   // the whole request reached the server, so a status 0 call may have run
};

// One exchange with the server. `on_message` gets every server notification or request that arrives on the
// response's event stream before the response itself, on the calling thread. Implementations are safe to call from
// several threads at once.
class Transport {
public:
    virtual ~Transport() = default;
    virtual TransportReply send(const TransportRequest& request, const std::function<void(std::string_view message)>& on_message) = 0;
};

// After initialize, requests may be made from several threads at once (a cancel while a call runs).
class Client {
public:
    struct Response {
        int                 status{};
        std::optional<Json> message;   // the JSON-RPC response
        std::string         error;     // transport failure or an unreadable reply
        std::string         session_id;
        const Json& result() const;   // Null unless the message carries a result
        bool        ok() const { return message && message->find("result") != nullptr; }
    };
    using OnNotification = std::function<void(const Json& message)>;

    explicit Client(std::unique_ptr<Transport> transport);
    ~Client();

    bool initialize(std::string_view client_name, std::string* error = nullptr);
    Response request(std::string_view method, Json params, const OnNotification& on_notification = {});
    // A tools/call; with `on_progress` it asks for progress (a progressToken), which arrives on the event stream.
    Response call_tool(std::string_view name, Json arguments, const OnNotification& on_progress = {});
    int      notify(std::string_view method, Json params);   // the HTTP status
    // Follows nextCursor until the last page. Refuses a cursor that repeats, so a broken server cannot loop it.
    std::optional<std::vector<Json>> list_tools(std::string* error = nullptr);
    void close();   // ends the session (DELETE); idempotent

    const std::string& session_id() const { return session_; }
    std::int64_t       last_id() const { return next_id_.load() - 1; }

private:
    std::unique_ptr<Transport> transport_;
    std::string                session_, protocol_;
    std::atomic<std::int64_t>  next_id_{1};
};

// The per-user runtime file ({port, token, pid, version}) the editor writes while Settings > Agents is on.
struct RuntimeInfo {
    u16         port{};
    std::string token;
    u32         pid{};
    std::string version;
};
std::string                serialize_runtime_info(const RuntimeInfo& info);
std::optional<RuntimeInfo> parse_runtime_info(std::string_view text, std::string* error = nullptr);
// Deletes the runtime file only while it still names this editor: a second editor may have replaced it since.
bool remove_runtime_file_if_ours(const std::filesystem::path& file, u32 pid, std::string_view token, bool mutant_skip_owner_check = false);

struct ShimOptions {
    std::filesystem::path runtime_file;   // where the editor writes the runtime file
    std::function<std::unique_ptr<Transport>(u16 port, const std::string& token)> connect;
    std::function<bool(u32 pid)>                                                 process_alive;
    bool listen{true};   // open the session's event stream for server notifications (task status, progress)
    // Test-only mutants for mcp_core's must-fails.
    bool mutant_default_port{};    // ignore the port in the runtime file
    bool mutant_skip_pid_check{};  // trust a runtime file whose editor process is gone
    bool mutant_no_resume{};       // ask the client to reconnect instead of opening a new session itself
};

// Reads line-delimited JSON-RPC from `in`, forwards each message to the running editor and writes every reply and
// notification to `out` as one line. Requests run concurrently, so a cancel can overtake the call it cancels.
// Returns at end of input after ending the session.
int run_stdio_shim(std::istream& in, std::ostream& out, const ShimOptions& options);

constexpr std::string_view kNoEditorMessage = "Start EchoConstruct and turn on Settings > Agents.";

}  // namespace echo::mcp
