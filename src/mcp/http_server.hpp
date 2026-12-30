#pragma once

// The loopback HTTP/1.1 transport. The only file pair in src/mcp that touches a platform API; the protocol layer
// sees connections as numbers and requests as strings.

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::mcp {

struct HttpRequest {
    std::string                                      method, target;
    std::vector<std::pair<std::string, std::string>> headers;   // names lower-cased
    std::string                                      body;
    std::string_view header(std::string_view lower_name) const;
};

struct HttpResponse {
    int                                              status{200};
    std::vector<std::pair<std::string, std::string>> headers;
    std::string                                      body;
    std::string                                      content_type{"application/json"};
};

constexpr std::size_t kMaxRequestBytes = 1u << 20;

class HttpServer {
public:
    // Runs on the network thread. nullopt = the response comes later through respond().
    using Handler = std::function<std::optional<HttpResponse>(u64 connection, HttpRequest&)>;

    HttpServer();
    ~HttpServer();
    // Binds 127.0.0.1:port (falling back to a free port when it is taken) and starts the network thread.
    bool start(u16 port, Handler handler, std::string& error);
    void stop();   // idempotent; joins the network thread
    u16  port() const;

    // Any thread: runs `task` on the network thread soon. Never blocks on network I/O.
    void post(std::function<void()> task);
    // Network thread only. A connection that has closed meanwhile is ignored: ids are never reused.
    void respond(u64 connection, HttpResponse response);
    // Network thread only: answers the pending request with a chunked text/event-stream instead. Each event is one
    // JSON-RPC message; end_stream() finishes the response and the connection serves its next request.
    void begin_stream(u64 connection);
    void send_event(u64 connection, std::string_view message);
    void end_stream(u64 connection);
    bool alive(u64 connection);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace echo::mcp
