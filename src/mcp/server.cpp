#include <echo/mcp/client.hpp>
#include <echo/mcp/json.hpp>
#include <echo/mcp/tool.hpp>

#include "http_server.hpp"

#include <algorithm>
#include <charconv>
#include <condition_variable>
#include <deque>
#include <format>
#include <future>
#include <mutex>
#include <random>
#include <thread>
#include <unordered_map>

namespace echo::mcp {
namespace {

using Clock = std::chrono::steady_clock;

constexpr std::string_view kProtocol = "2025-11-25";
constexpr std::string_view kSupportedProtocols[] = {"2025-11-25", "2025-06-18", "2025-03-26"};
constexpr auto             kCacheLife    = std::chrono::minutes(10);
constexpr std::size_t      kCacheEntries = 64;
constexpr auto             kSessionIdle  = std::chrono::minutes(10);   // reaped when a new session needs the slot
constexpr auto             kTaskLife     = std::chrono::minutes(10);   // MCP_DESIGN 20: a result stays retrievable 10 min
constexpr std::size_t      kTasksPerSession = 64;
constexpr auto             kProgressInterval = std::chrono::milliseconds(20);   // a tool reporting faster is thinned
constexpr u64              kInProcessBit = 1ull << 63;   // connection ids of in-process calls; socket ids count from 1

// JSON-RPC 2.0 and MCP error codes.
constexpr int kParseError     = -32700;
constexpr int kInvalidRequest = -32600;
constexpr int kMethodNotFound = -32601;
constexpr int kInvalidParams  = -32602;
constexpr int kCancelled      = -32800;
constexpr int kServerError    = -32000;

std::string random_hex(std::size_t bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::random_device    rd;   // MSVC: backed by the OS cryptographic generator
    std::string           out;
    for (std::size_t i = 0; i < bytes; ++i) {
        const unsigned b = rd() & 0xFF;
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0xF]);
    }
    return out;
}

std::string now_iso() {
    return std::format("{:%FT%TZ}", std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now()));
}

bool same_secret(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    unsigned diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    return diff == 0;
}

bool is_loopback_host(std::string_view host) {
    return host == "127.0.0.1" || host == "localhost" || host == "[::1]";
}

// DNS-rebinding defence: the listener is IPv4 loopback, so only these two names can reach it legitimately.
bool host_allowed(std::string_view host_header, u16 port) {
    const std::string port_part = ":" + std::to_string(port);
    return host_header == "127.0.0.1" + port_part || host_header == "localhost" + port_part;
}

// Absent, "null", or a loopback origin on any port: browsers send an Origin, local MCP clients do not.
bool origin_allowed(std::string_view origin) {
    if (origin.empty() || origin == "null") return true;
    const std::size_t scheme = origin.find("://");
    if (scheme == std::string_view::npos) return false;
    const std::string_view s = origin.substr(0, scheme);
    if (s != "http" && s != "https") return false;
    std::string_view host = origin.substr(scheme + 3);
    if (host.starts_with("[::1]")) return host.size() == 5 || host[5] == ':';
    if (const std::size_t colon = host.find(':'); colon != std::string_view::npos) host = host.substr(0, colon);
    return is_loopback_host(host);
}

std::string rpc_result(const std::string& id_json, const std::string& result_json) {
    return R"({"jsonrpc":"2.0","id":)" + id_json + R"(,"result":)" + result_json + "}";
}

std::string rpc_error(const std::string& id_json, int code, std::string_view message) {
    std::string out = R"({"jsonrpc":"2.0","id":)" + id_json + R"(,"error":{"code":)" + std::to_string(code) + R"(,"message":)";
    append_json_string(out, message);
    return out + "}}";
}

std::string progress_message(const std::string& token, double pct, std::string_view line) {
    std::string out = R"({"jsonrpc":"2.0","method":"notifications/progress","params":{"progressToken":)" + token +
                      R"(,"progress":)" + Json(pct).dump() + R"(,"total":100)";
    if (!line.empty()) {
        out += R"(,"message":)";
        append_json_string(out, line);
    }
    return out + "}}";
}

HttpResponse json_reply(std::string body, int status = 200) {
    HttpResponse r;
    r.status = status;
    r.body   = std::move(body);
    return r;
}

std::string scope_names(u32 scopes) {
    static constexpr std::pair<u32, const char*> kNames[] = {{Read, "read"}, {Edit, "edit"}, {Jobs, "jobs"}, {Files, "files"}, {Play, "play"}};
    std::string out;
    for (const auto& [bit, name] : kNames) {
        if (!(scopes & bit)) continue;
        if (!out.empty()) out += ", ";
        out += name;
    }
    return out.empty() ? "none" : out;
}

std::string call_result_json(const ToolResult& r, bool replayed, std::string_view task_id = {}) {
    Json result = Json::object();
    Json content = Json::array();
    Json text = Json::object();
    text.set("type", "text");
    text.set("text", r.json);
    content.push(std::move(text));
    for (const ContentBlock& b : r.extra) {
        Json block = Json::object();
        if (b.kind == ContentBlock::Image) {
            block.set("type", "image");
            block.set("data", b.data_or_uri);
            block.set("mimeType", b.mime);
        } else if (b.kind == ContentBlock::ResourceLink) {
            block.set("type", "resource_link");
            block.set("uri", b.data_or_uri);
            block.set("name", b.data_or_uri);
            if (!b.mime.empty()) block.set("mimeType", b.mime);
        } else {
            block.set("type", "text");
            block.set("text", b.data_or_uri);
        }
        content.push(std::move(block));
    }
    result.set("content", std::move(content));
    if (std::optional<Json> structured = Json::parse(r.json); structured && structured->is_object())
        result.set("structuredContent", std::move(*structured));
    result.set("isError", r.is_error);
    if (replayed || !task_id.empty()) {
        Json meta = Json::object();
        if (replayed) meta.set("replayed", true);
        if (!task_id.empty()) meta.set("io.modelcontextprotocol/related-task", Json::object()).set("taskId", task_id);
        result.set("_meta", std::move(meta));
    }
    return result.dump();
}

struct Waiter {
    u64         connection{};
    std::string rpc_id;           // the JSON-RPC id as serialized JSON
    std::string progress_token;   // JSON text; empty when the client asked for no progress or reads no stream
    bool        streaming{};      // the response became an event stream (at the first progress report)
};

// One execution of a tool call. Several JSON-RPC requests can wait on it: retries that carry the same request_id,
// and tasks.
struct Run {
    std::string                        request_id;
    std::size_t                        args_hash{};
    std::shared_ptr<std::atomic<bool>> cancel = std::make_shared<std::atomic<bool>>(false);
    std::vector<Waiter>                waiters;
    bool                               done{};
    bool                               rerunnable{};   // cancelled before or while running: a retry runs it again
    ToolResult                         result;
    Clock::time_point                  finished;
    std::vector<Waiter>                held;         // retries that arrived after a cancel: answered at finish
    std::size_t                        tool_index{};
    std::string                        args_text;
    std::vector<std::string>           task_ids;
    std::atomic<i64>                   last_progress_ns{};   // worker side, for thinning
};

// A task-augmented tools/call (MCP 2025-11-25 tasks): the call answers at once with the task, and the result is
// fetched later with tasks/result, so it survives the client's connection.
struct Task {
    std::string          id, status{"working"}, message, progress_token, created_at, updated_at;
    std::shared_ptr<Run> run;
    std::chrono::milliseconds ttl{};
    Clock::time_point    ended{};
    std::vector<Waiter>  result_waiters;   // tasks/result requests made while it runs
    bool terminal() const { return status != "working"; }
};

struct Session {
    std::string                                           id, client;
    u32                                                   scopes{};
    std::unordered_map<std::string, std::shared_ptr<Run>> by_rpc;       // in-flight JSON-RPC id -> run
    std::unordered_map<std::string, std::shared_ptr<Run>> by_request;   // request_id -> running or finished run
    std::deque<std::string>                               finished_order;   // request_ids, oldest first
    std::unordered_map<std::string, std::unique_ptr<Task>> tasks;
    std::deque<std::string>                               task_order;   // oldest first
    u64                                                   listener{};   // the GET event stream's connection, 0 = none
    u32                                                   in_flight{};
    double                                                tokens{};
    Clock::time_point                                     refilled{Clock::now()};
    Clock::time_point                                     last_seen{Clock::now()};
};

// The rendezvous between an in-process caller's thread and the network thread.
struct InProcessCall {
    std::mutex                  m;
    std::condition_variable     cv;
    std::deque<std::string>     events;
    std::optional<HttpResponse> done;
    void event(std::string e) {
        {
            std::lock_guard lock(m);
            events.push_back(std::move(e));
        }
        cv.notify_one();
    }
    void finish(HttpResponse r) {
        {
            std::lock_guard lock(m);
            done = std::move(r);
        }
        cv.notify_one();
    }
};

bool in_process(u64 connection) { return (connection & kInProcessBit) != 0; }

}  // namespace

ToolResult retryable_error(std::string_view code, std::string_view message, std::string_view fix) {
    ToolResult r = tool_error(code, message, fix);
    r.retryable  = true;
    return r;
}

ToolResult tool_error(std::string_view code, std::string_view message, std::string_view fix) {
    Json j = Json::object();
    j.set("code", code);
    j.set("message", message);
    if (!fix.empty()) j.set("fix", fix);
    return {true, j.dump(), {}};
}

std::string make_token() {
    return random_hex(32);
}

struct Server::Impl {
    Options                          opt;
    std::vector<ToolDef>             tools;
    std::vector<std::optional<Json>> schemas;
    std::vector<std::string>         tool_entries;   // one serialized tools/list entry per tool
    ResourceProvider                 resources;
    PromptProvider                   prompts;
    std::string                      tools_payload;
    HttpServer                       http;
    std::atomic<bool>                running{};
    std::atomic<u32>                 default_scopes{Read};
    std::atomic<u32>                 stat_sessions{0}, stat_in_flight{0};
    std::mutex                       connected_mutex;
    std::vector<std::string>         connected;   // new sessions' client names, until the editor takes them
    std::vector<std::string>         session_clients;   // every open session's client name

    // Network thread only.
    std::unordered_map<std::string, std::unique_ptr<Session>>  sessions;
    std::unordered_map<u64, std::shared_ptr<InProcessCall>>    inproc;
    u64                                                        next_inproc{kInProcessBit | 1};

    std::mutex                        pool_mutex;
    std::condition_variable           pool_cv;
    std::deque<std::function<void()>> jobs;
    std::vector<std::thread>          workers;
    bool                              pool_stopping{};

    void worker_loop() {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock lock(pool_mutex);
                pool_cv.wait(lock, [&] { return pool_stopping || !jobs.empty(); });
                if (jobs.empty()) return;
                job = std::move(jobs.front());
                jobs.pop_front();
            }
            job();
        }
    }

    void dispatch(std::function<void()> job) {
        if (opt.mutant_inline_dispatch) return job();
        {
            std::lock_guard lock(pool_mutex);
            jobs.push_back(std::move(job));
        }
        pool_cv.notify_one();
    }

    void update_stats() {
        u32 in_flight = 0;
        for (const auto& [id, s] : sessions) in_flight += s->in_flight;
        stat_sessions.store(static_cast<u32>(sessions.size()));
        stat_in_flight.store(in_flight);
        const std::scoped_lock lock(connected_mutex);
        session_clients.clear();
        for (const auto& [id, s] : sessions) session_clients.push_back(s->client);
    }

    // Every reply leaves through these three, so socket and in-process callers are served by the same code.
    void respond(u64 connection, HttpResponse r) {
        if (!in_process(connection)) return http.respond(connection, std::move(r));
        const auto it = inproc.find(connection);
        if (it == inproc.end()) return;
        it->second->finish(std::move(r));
        inproc.erase(it);
    }

    void push_event(Waiter& w, const std::string& message) {
        if (in_process(w.connection)) {
            if (const auto it = inproc.find(w.connection); it != inproc.end()) it->second->event(message);
            return;
        }
        if (!w.streaming) {
            http.begin_stream(w.connection);
            w.streaming = true;
        }
        http.send_event(w.connection, message);
    }

    void answer(const Waiter& w, std::string body) {
        if (w.streaming) {
            http.send_event(w.connection, body);
            http.end_stream(w.connection);
            return;
        }
        respond(w.connection, json_reply(std::move(body)));
    }

    void answer_later(const Waiter& w, std::string body) {
        http.post([this, w, body = std::move(body)]() mutable { answer(w, std::move(body)); });
    }

    void notify_listener(Session& s, const std::string& message) {
        if (s.listener && http.alive(s.listener)) http.send_event(s.listener, message);
    }

    std::string tools_page(std::size_t offset, std::size_t page) const {
        const std::size_t end = page == 0 ? tool_entries.size() : std::min(tool_entries.size(), offset + page);
        std::string       out = R"({"tools":[)";
        for (std::size_t i = offset; i < end; ++i) {
            if (i > offset) out += ',';
            out += tool_entries[i];
        }
        out += ']';
        if (end < tool_entries.size()) out += R"(,"nextCursor":"t)" + std::to_string(end) + '"';
        return out + '}';
    }

    HttpResponse tools_list(const std::string& id_json, const Json& params) const {
        std::size_t offset = 0;
        if (const Json* cursor = params.find("cursor"); cursor && !opt.mutant_ignore_cursor) {
            const std::string& text  = cursor->as_string();
            std::size_t        value = 0;
            const char*        last  = text.data() + text.size();
            const bool         form  = text.size() > 1 && text[0] == 't';
            const auto [end, ec]     = form ? std::from_chars(text.data() + 1, last, value) : std::from_chars_result{last, std::errc::invalid_argument};
            if (ec != std::errc{} || end != last || value == 0 || value >= tool_entries.size())
                return json_reply(rpc_error(id_json, kInvalidParams, "Invalid cursor"));
            offset = value;
        }
        return json_reply(rpc_result(id_json, tools_page(offset, opt.tools_page_size)));
    }

    Task* find_task(Session& s, const std::string& id) {
        const auto it = s.tasks.find(id);
        return it == s.tasks.end() ? nullptr : it->second.get();
    }

    static std::string task_json(const Task& t) {
        Json j = Json::object();
        j.set("taskId", t.id);
        j.set("status", t.status);
        if (!t.message.empty()) j.set("statusMessage", t.message);
        j.set("createdAt", t.created_at);
        j.set("lastUpdatedAt", t.updated_at);
        j.set("ttl", static_cast<std::int64_t>(t.ttl.count()));
        j.set("pollInterval", 250);
        return j.dump();
    }

    static std::string task_status_message(const Task& t) {
        return R"({"jsonrpc":"2.0","method":"notifications/tasks/status","params":)" + task_json(t) + "}";
    }

    // Finished tasks expire after their ttl; past the per-session cap the oldest finished ones go first.
    void prune_tasks(Session& s) {
        const auto now = Clock::now();
        for (auto it = s.task_order.begin(); it != s.task_order.end();) {
            const auto t = s.tasks.find(*it);
            const bool drop = t == s.tasks.end() || (t->second->terminal() && t->second->run->done &&
                                                     (now - t->second->ended >= t->second->ttl || s.tasks.size() > kTasksPerSession));
            if (!drop) {
                ++it;
                continue;
            }
            if (t != s.tasks.end()) s.tasks.erase(t);
            it = s.task_order.erase(it);
        }
    }

    Task& new_task(Session& s, const std::shared_ptr<Run>& run, const Json& task_params, std::string progress_token) {
        prune_tasks(s);
        auto t            = std::make_unique<Task>();
        t->id             = random_hex(16);
        t->run            = run;
        t->progress_token = std::move(progress_token);
        const double asked = task_params["ttl"].as_number(0);
        t->ttl = asked > 0 ? std::clamp<std::chrono::milliseconds>(std::chrono::milliseconds(static_cast<i64>(asked)), std::chrono::seconds(1), kTaskLife)
                           : std::chrono::duration_cast<std::chrono::milliseconds>(kTaskLife);
        t->created_at = t->updated_at = now_iso();
        Task& task = *t;
        s.task_order.push_back(t->id);
        s.tasks.emplace(t->id, std::move(t));
        run->task_ids.push_back(task.id);
        if (run->done) settle_task(s, task);
        return task;
    }

    std::string task_result_json(const Task& t) const { return call_result_json(t.run->result, false, t.id); }

    void settle_task(Session& s, Task& t) {
        if (!t.terminal()) t.status = t.run->result.is_error ? "failed" : "completed";
        t.ended      = Clock::now();
        t.updated_at = now_iso();
        for (const Waiter& w : t.result_waiters) answer(w, rpc_result(w.rpc_id, task_result_json(t)));
        t.result_waiters.clear();
        notify_listener(s, task_status_message(t));
    }

    void progress_task(Session& s, Task& t, double pct, const std::string& line) {
        t.message    = std::to_string(static_cast<int>(pct)) + "%" + (line.empty() ? "" : " " + line);
        t.updated_at = now_iso();
        if (!t.progress_token.empty()) notify_listener(s, progress_message(t.progress_token, pct, line));
    }

    void deliver_progress(const std::string& session_id, const std::shared_ptr<Run>& run, double pct, const std::string& line) {
        if (run->done) return;
        const auto found = sessions.find(session_id);
        if (found == sessions.end()) return;
        Session& s = *found->second;
        for (Waiter& w : run->waiters)
            if (!w.progress_token.empty()) push_event(w, progress_message(w.progress_token, pct, line));
        for (const std::string& id : run->task_ids)
            if (Task* t = find_task(s, id); t && !t->terminal()) progress_task(s, *t, pct, line);
    }

    std::optional<HttpResponse> task_request(Session& s, u64 connection, const std::string& id_json, const std::string& method, const Json& params) {
        prune_tasks(s);
        if (method == "tasks/list") {
            std::string list = R"({"tasks":[)";
            for (std::size_t i = 0; i < s.task_order.size(); ++i) {
                if (i) list += ',';
                list += task_json(*s.tasks.at(s.task_order[i]));
            }
            return json_reply(rpc_result(id_json, list + "]}"));
        }
        if (method != "tasks/get" && method != "tasks/result" && method != "tasks/cancel")
            return json_reply(rpc_error(id_json, kMethodNotFound, "Method not found: " + method));
        Task* t = find_task(s, params["taskId"].as_string());
        if (!t) return json_reply(rpc_error(id_json, kInvalidParams, "Unknown or expired task"));
        if (method == "tasks/get") return json_reply(rpc_result(id_json, task_json(*t)));
        if (method == "tasks/result") {
            if (t->run->done) return json_reply(rpc_result(id_json, task_result_json(*t)));
            t->result_waiters.push_back({connection, id_json});
            return std::nullopt;
        }
        if (t->terminal()) return json_reply(rpc_error(id_json, kInvalidParams, "Task is already " + t->status));
        if (!opt.mutant_ignore_cancel) t->run->cancel->store(true);
        t->status     = "cancelled";
        t->ended      = Clock::now();
        t->updated_at = now_iso();
        notify_listener(s, task_status_message(*t));
        return json_reply(rpc_result(id_json, task_json(*t)));
    }

    void revoke(Session& s) {
        if (opt.on_session_end) opt.on_session_end(s.id);
        for (auto& [rpc_id, run] : s.by_rpc) {
            run->cancel->store(true);
            for (const Waiter& w : run->waiters) answer_later(w, rpc_error(w.rpc_id, kServerError, "Session revoked"));
            run->waiters.clear();
            for (const Waiter& w : run->held) answer_later(w, rpc_error(w.rpc_id, kServerError, "Session revoked"));
            run->held.clear();
        }
        s.by_rpc.clear();
        for (auto& [id, t] : s.tasks) {
            t->run->cancel->store(true);
            for (const Waiter& w : t->result_waiters) answer_later(w, rpc_error(w.rpc_id, kServerError, "Session revoked"));
            t->result_waiters.clear();
        }
        if (s.listener) http.end_stream(s.listener);
        s.listener = 0;
    }

    void revoke_all_now() {
        for (auto& [id, s] : sessions) revoke(*s);
        sessions.clear();
        update_stats();
    }

    void forget_finished(Session& s, const std::string& request_id) {
        std::erase(s.finished_order, request_id);
        s.by_request.erase(request_id);
    }

    void prune_cache(Session& s) {
        const auto now = Clock::now();
        while (!s.finished_order.empty()) {
            auto it = s.by_request.find(s.finished_order.front());
            const bool expired = it == s.by_request.end() || now - it->second->finished > kCacheLife;
            if (!expired && s.finished_order.size() <= kCacheEntries) break;
            if (it != s.by_request.end()) s.by_request.erase(it);
            s.finished_order.pop_front();
        }
    }

    void finish(const std::string& session_id, const std::shared_ptr<Run>& run, ToolResult result, bool rerunnable) {
        run->done       = true;
        run->rerunnable = rerunnable;
        run->result     = std::move(result);
        run->finished   = Clock::now();
        const auto found = sessions.find(session_id);
        if (found == sessions.end()) return;   // revoked: its waiters were answered then
        Session& s = *found->second;
        --s.in_flight;
        for (std::size_t i = 0; i < run->waiters.size(); ++i) {
            const Waiter& w = run->waiters[i];
            s.by_rpc.erase(w.rpc_id);
            answer(w, rpc_result(w.rpc_id, call_result_json(run->result, i > 0)));
        }
        run->waiters.clear();
        for (const std::string& task_id : run->task_ids)
            if (Task* t = find_task(s, task_id)) settle_task(s, *t);
        if (!run->request_id.empty()) {
            s.finished_order.push_back(run->request_id);
            prune_cache(s);
        }
        // Retries that came in after a cancel: a run that applied nothing runs again for them; a completed one is
        // replayed. Neither gets the cancellation meant for the request that was cancelled.
        if (!run->held.empty()) {
            std::vector<Waiter> held = std::move(run->held);
            run->held.clear();
            if (run->rerunnable) {
                if (!run->request_id.empty()) forget_finished(s, run->request_id);
                start_run(s, run->tool_index, run->args_text, run->request_id, run->args_hash, std::move(held));
            } else {
                for (const Waiter& w : held) {
                    s.by_rpc.erase(w.rpc_id);
                    answer(w, rpc_result(w.rpc_id, call_result_json(run->result, true)));
                }
            }
        }
        update_stats();
    }

    std::optional<HttpResponse> call_tool(Session& s, u64 connection, const std::string& id_json, const Json& params, bool can_stream) {
        const std::string& name = params["name"].as_string();
        std::size_t        index = tools.size();
        for (std::size_t i = 0; i < tools.size(); ++i)
            if (tools[i].name == name) index = i;
        if (index == tools.size()) return json_reply(rpc_error(id_json, kInvalidParams, "Unknown tool: " + name));
        const Json& raw_args = params["arguments"];
        if (!raw_args.is_null() && !raw_args.is_object())
            return json_reply(rpc_error(id_json, kInvalidParams, "arguments must be an object"));
        const Json     args = raw_args.is_null() ? Json::object() : schemas[index] ? decode_string_arguments(*schemas[index], raw_args) : raw_args;
        const ToolDef& tool = tools[index];
        const bool     as_task = params["task"].is_object() && !opt.mutant_task_sync;
        if (as_task && tool.task != ToolDef::Task::Optional)
            return json_reply(rpc_error(id_json, kMethodNotFound, tool.name + " does not support task execution"));

        auto reply = [&](const ToolResult& r) { return json_reply(rpc_result(id_json, call_result_json(r, false))); };
        if (const u32 missing = tool.required_scopes & ~s.scopes) {
            return reply(tool_error("E_PERMISSION", tool.name + " needs the " + scope_names(missing) + " scope; this session has " + scope_names(s.scopes),
                                    "Ask the user to grant the scope in Settings > Agents."));
        }
        if (schemas[index]) {
            if (std::optional<std::string> bad = validate_schema(*schemas[index], args))
                return reply(tool_error("E_SCHEMA", *bad, "Fix the argument at that path; ec_docs shows the signature."));
        }

        const auto now = Clock::now();
        s.tokens   = std::min<double>(opt.calls_per_second, s.tokens + std::chrono::duration<double>(now - s.refilled).count() * opt.calls_per_second);
        s.refilled = now;
        if (s.tokens < 1.0) return reply(tool_error("E_RATE_LIMITED", "More than " + std::to_string(opt.calls_per_second) + " calls per second", "Retry after 100 ms."));
        s.tokens -= 1.0;

        if (s.by_rpc.contains(id_json)) return json_reply(rpc_error(id_json, kInvalidRequest, "A request with this id is already in flight"));

        std::string token;
        if (const Json* t = params["_meta"].find("progressToken"); t && (t->is_string() || t->is_number())) token = t->dump();
        const Waiter waiter{connection, id_json, can_stream ? token : std::string()};
        auto task_reply = [&](const std::shared_ptr<Run>& run) {
            const Task& t = new_task(s, run, params["task"], token);
            return json_reply(rpc_result(id_json, R"({"task":)" + task_json(t) + "}"));
        };

        const std::string request_id = args["request_id"].as_string();
        const std::string args_text  = args.dump();
        const std::size_t args_hash  = std::hash<std::string>{}(args_text);
        if (!request_id.empty()) {
            prune_cache(s);
            if (auto it = s.by_request.find(request_id); it != s.by_request.end()) {
                const std::shared_ptr<Run> run = it->second;
                if (run->args_hash != args_hash)
                    return reply(tool_error("E_REQUEST_ID_REUSED", "request_id '" + request_id + "' was used with different arguments", "Use a new request_id for a new call."));
                if (!run->done) {
                    if (as_task) return task_reply(run);
                    if (run->cancel->load() && !opt.mutant_join_cancelled) run->held.push_back(waiter);
                    else run->waiters.push_back(waiter);
                    s.by_rpc[id_json] = run;
                    return std::nullopt;
                }
                if (!run->rerunnable) return as_task ? task_reply(run) : json_reply(rpc_result(id_json, call_result_json(run->result, true)));
                forget_finished(s, request_id);
            }
        }
        if (s.in_flight >= opt.max_calls_in_flight) {
            return reply(tool_error("E_BUSY", "This session already has " + std::to_string(opt.max_calls_in_flight) + " calls in flight",
                                    "Wait for one to finish (retry_after_ms 250)."));
        }

        if (as_task) return task_reply(start_run(s, index, args_text, request_id, args_hash, {}));
        start_run(s, index, args_text, request_id, args_hash, {waiter});
        return std::nullopt;
    }

    std::shared_ptr<Run> start_run(Session& s, std::size_t index, const std::string& args_text, const std::string& request_id, std::size_t args_hash,
                                   std::vector<Waiter> waiters) {
        auto run        = std::make_shared<Run>();
        run->request_id = request_id;
        run->args_hash  = args_hash;
        run->tool_index = index;
        run->args_text  = args_text;
        run->waiters    = std::move(waiters);
        for (const Waiter& w : run->waiters) s.by_rpc[w.rpc_id] = run;
        if (!request_id.empty()) s.by_request[request_id] = run;
        ++s.in_flight;
        update_stats();

        auto progress = [this, run, session_id = s.id](double pct, std::string line) {
            if (opt.mutant_no_progress) return;
            const i64 now  = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
            const i64 last = run->last_progress_ns.load();
            if (pct < 100 && last != 0 && now - last < std::chrono::nanoseconds(kProgressInterval).count()) return;
            run->last_progress_ns.store(now);
            http.post([this, run, session_id, pct, line = std::move(line)] { deliver_progress(session_id, run, pct, line); });
        };
        CallContext ctx{s.id, s.client, s.scopes, run->cancel.get(), std::move(progress)};
        dispatch([this, index, ctx = std::move(ctx), args_text, run, session_id = s.id] {
            ToolResult result;
            bool       ran = false;
            if (!run->cancel->load()) {
                ran = true;
                try {
                    result = tools[index].call(ctx, args_text);
                } catch (const std::exception& e) {
                    result = retryable_error("E_INTERNAL", e.what());
                }
            } else {
                result = retryable_error("E_CANCELLED", "Cancelled before it started");
            }
            // Only a result that applied something, or a final refusal, is cached for request_id retries.
            const bool rerunnable = opt.mutant_cache_transient ? !ran || (run->cancel->load() && result.is_error) : !ran || result.retryable;
            http.post([this, session_id, run, result = std::move(result), rerunnable]() mutable {
                finish(session_id, run, std::move(result), rerunnable);
            });
        });
        return run;
    }

    void cancel(Session& s, const Json& params) {
        const std::string id_json = params["requestId"].dump();
        const auto        it = s.by_rpc.find(id_json);
        if (it == s.by_rpc.end()) return;
        const std::shared_ptr<Run> run = it->second;
        if (!opt.mutant_ignore_cancel) run->cancel->store(true);
        std::erase_if(run->waiters, [&](const Waiter& w) {
            if (w.rpc_id != id_json) return false;
            answer_later(w, rpc_error(w.rpc_id, kCancelled, "Request cancelled"));
            return true;
        });
        std::erase_if(run->held, [&](const Waiter& w) {
            if (w.rpc_id != id_json) return false;
            answer_later(w, rpc_error(w.rpc_id, kCancelled, "Request cancelled"));
            return true;
        });
        s.by_rpc.erase(it);
    }

    // Frees slots held by clients that went away without a DELETE: sessions idle past kSessionIdle, then, if the table
    // is still full, the least recently used session with no call in flight.
    void reap_sessions() {
        const auto now = Clock::now();
        for (auto it = sessions.begin(); it != sessions.end();) {
            if (it->second->in_flight == 0 && now - it->second->last_seen >= kSessionIdle) {
                revoke(*it->second);
                it = sessions.erase(it);
            } else {
                ++it;
            }
        }
        if (sessions.size() < opt.max_sessions) return;
        auto oldest = sessions.end();
        for (auto it = sessions.begin(); it != sessions.end(); ++it) {
            if (it->second->in_flight == 0 && (oldest == sessions.end() || it->second->last_seen < oldest->second->last_seen)) oldest = it;
        }
        if (oldest != sessions.end()) {
            revoke(*oldest->second);
            sessions.erase(oldest);
        }
    }

    // Resource and prompt providers may read files, so they run on the pool too.
    void provide_async(u64 connection, const std::string& id_json, std::function<std::string()> produce) {
        dispatch([this, connection, id_json, produce = std::move(produce)] {
            std::string body = produce();
            http.post([this, connection, body = std::move(body)]() mutable { respond(connection, json_reply(std::move(body))); });
        });
    }

    std::optional<HttpResponse> initialize(const std::string& id_json, const Json& params) {
        if (sessions.size() >= opt.max_sessions && !opt.mutant_no_session_eviction) reap_sessions();
        if (sessions.size() >= opt.max_sessions)
            return json_reply(rpc_error(id_json, kServerError, "Too many agent sessions (" + std::to_string(opt.max_sessions) + "); close one first"), 503);
        auto s      = std::make_unique<Session>();
        s->id       = random_hex(16);
        s->client   = params["clientInfo"]["name"].as_string();
        s->scopes   = default_scopes.load();
        s->tokens   = opt.calls_per_second;
        std::string version(kProtocol);
        for (std::string_view v : kSupportedProtocols)
            if (params["protocolVersion"].as_string() == v) version = v;

        Json result = Json::object();
        result.set("protocolVersion", version);
        Json caps = Json::object();
        caps.set("tools", Json::object()).set("listChanged", false);
        if (resources) caps.set("resources", Json::object());
        if (prompts) caps.set("prompts", Json::object());
        Json tasks = Json::object();
        tasks.set("list", Json::object());
        tasks.set("cancel", Json::object());
        tasks.set("requests", Json::object()).set("tools", Json::object()).set("call", Json::object());
        caps.set("tasks", std::move(tasks));
        result.set("capabilities", std::move(caps));
        Json info = Json::object();
        info.set("name", "echoconstruct");
        info.set("title", "EchoConstruct");
        info.set("version", opt.version);
        result.set("serverInfo", std::move(info));
        if (!opt.instructions.empty()) result.set("instructions", opt.instructions);

        HttpResponse r = json_reply(rpc_result(id_json, result.dump()));
        r.headers.emplace_back("Mcp-Session-Id", s->id);
        if (!opt.mutant_no_connect_notice) {
            const std::scoped_lock lock(connected_mutex);
            connected.push_back(s->client);
        }
        sessions.emplace(s->id, std::move(s));
        update_stats();
        return r;
    }

    std::optional<HttpResponse> handle(u64 connection, HttpRequest& req) {
        if (req.target != "/mcp") return HttpResponse{404, {}, {}, {}};
        if (!host_allowed(req.header("host"), http.port()) || (!opt.mutant_skip_origin_check && !origin_allowed(req.header("origin")))) return HttpResponse{403, {}, {}, {}};
        const std::string_view auth = req.header("authorization");
        if (!auth.starts_with("Bearer ") || !same_secret(auth.substr(7), opt.token))
            return HttpResponse{401, {{"WWW-Authenticate", "Bearer"}}, {}, {}};
        if (const std::string_view v = req.header("mcp-protocol-version"); !v.empty()) {
            bool known = false;
            for (std::string_view p : kSupportedProtocols) known = known || v == p;
            if (!known) return json_reply(rpc_error("null", kInvalidRequest, "Unsupported MCP-Protocol-Version"), 400);
        }

        const std::string session_id(req.header("mcp-session-id"));
        const auto        session_it = sessions.find(session_id);
        Session*          session = session_it == sessions.end() ? nullptr : session_it->second.get();
        if (session) session->last_seen = Clock::now();
        const bool can_stream = in_process(connection) || req.header("accept").find("text/event-stream") != std::string_view::npos;

        if (req.method == "DELETE") {
            if (!session) return HttpResponse{404, {}, {}, {}};
            revoke(*session);
            sessions.erase(session_it);
            update_stats();
            return HttpResponse{200, {}, {}, {}};
        }
        if (req.method == "GET") {
            // The session's own event stream: task status and task progress arrive here.
            if (!session) return HttpResponse{session_id.empty() ? 400 : 404, {}, {}, {}};
            if (in_process(connection) || !can_stream) return HttpResponse{405, {{"Allow", "POST, DELETE"}}, {}, {}};
            if (session->listener) http.end_stream(session->listener);
            session->listener = connection;
            http.begin_stream(connection);
            return std::nullopt;
        }
        if (req.method != "POST") return HttpResponse{405, {{"Allow", "GET, POST, DELETE"}}, {}, {}};

        std::string           why;
        std::optional<Json>   message = Json::parse(req.body, &why);
        if (!message) return json_reply(rpc_error("null", kParseError, "Parse error: " + why), 400);
        if (!message->is_object() || (*message)["jsonrpc"].as_string() != "2.0")
            return json_reply(rpc_error("null", kInvalidRequest, "Expected one JSON-RPC 2.0 object (batches are not supported)"), 400);
        const Json&        msg    = *message;
        const std::string& method = msg["method"].as_string();
        const Json*        id     = msg.find("id");
        if (method.empty()) return HttpResponse{202, {}, {}, {}};   // a response from the client: nothing asks for one yet
        if (!id) {
            if (session && method == "notifications/cancelled") cancel(*session, msg["params"]);
            return HttpResponse{202, {}, {}, {}};
        }
        if (!id->is_string() && !id->is_number()) return json_reply(rpc_error("null", kInvalidRequest, "id must be a string or a number"), 400);
        const std::string id_json = id->dump();
        const Json&       params  = msg["params"];

        if (method == "initialize") return initialize(id_json, params);
        if (session_id.empty()) return json_reply(rpc_error(id_json, kInvalidRequest, "Missing Mcp-Session-Id; call initialize first"), 400);
        if (!session) return json_reply(rpc_error(id_json, kInvalidRequest, "Unknown or expired session; initialize again"), 404);

        if (method == "ping") return json_reply(rpc_result(id_json, "{}"));
        if (method == "tools/list") return tools_list(id_json, params);
        if (method == "tools/call") return call_tool(*session, connection, id_json, params, can_stream);
        if (method.starts_with("tasks/")) return task_request(*session, connection, id_json, method, params);
        if (method == "resources/list") return json_reply(rpc_result(id_json, R"({"resources":)" + opt.resources_json + "}"));
        if (method == "resources/templates/list")
            return json_reply(rpc_result(id_json, R"({"resourceTemplates":)" + opt.resource_templates_json + "}"));
        if (method == "prompts/list") return json_reply(rpc_result(id_json, R"({"prompts":)" + opt.prompts_json + "}"));
        if (method == "resources/read" && resources) {
            const std::string uri = params["uri"].as_string();
            provide_async(connection, id_json, [this, id_json, uri] {
                const std::optional<ContentBlock> block = resources(uri);
                if (!block) return rpc_error(id_json, -32002, "Resource not found: " + uri);
                Json item = Json::object();
                item.set("uri", uri);
                item.set("mimeType", block->mime);
                item.set(block->kind == ContentBlock::Text ? "text" : "blob", block->data_or_uri);
                Json contents = Json::array();
                contents.push(std::move(item));
                Json result = Json::object();
                result.set("contents", std::move(contents));
                return rpc_result(id_json, result.dump());
            });
            return std::nullopt;
        }
        if (method == "prompts/get" && prompts) {
            const std::string name = params["name"].as_string();
            const std::string args = params["arguments"].dump();
            provide_async(connection, id_json, [this, id_json, name, args] {
                const std::optional<std::string> text = prompts(name, args);
                if (!text) return rpc_error(id_json, kInvalidParams, "Unknown prompt: " + name);
                return rpc_result(id_json, *text);
            });
            return std::nullopt;
        }
        return json_reply(rpc_error(id_json, kMethodNotFound, "Method not found: " + method));
    }
};

namespace {

class InProcessTransport final : public Transport {
public:
    explicit InProcessTransport(Server::Impl& server) : m_(server) {}

    TransportReply send(const TransportRequest& rq, const std::function<void(std::string_view)>& on_message) override {
        TransportReply out;
        if (!m_.running.load()) {
            out.error = "the agent server is not running";
            return out;
        }
        HttpRequest req;
        req.method  = rq.method;
        req.target  = "/mcp";
        req.body    = rq.body;
        req.headers = {{"host", "127.0.0.1:" + std::to_string(m_.http.port())},
                       {"authorization", "Bearer " + m_.opt.token},
                       {"accept", "application/json, text/event-stream"}};
        if (!rq.session_id.empty() && !m_.opt.mutant_inproc_drop_session) req.headers.emplace_back("mcp-session-id", rq.session_id);
        if (!rq.protocol_version.empty()) req.headers.emplace_back("mcp-protocol-version", rq.protocol_version);

        auto call = std::make_shared<InProcessCall>();
        m_.http.post([&m = m_, call, req = std::move(req)]() mutable {
            const u64 id = m.next_inproc++;
            m.inproc.emplace(id, call);
            if (std::optional<HttpResponse> now = m.handle(id, req)) m.respond(id, std::move(*now));
        });
        std::unique_lock lock(call->m);
        for (;;) {
            call->cv.wait(lock, [&] { return !call->events.empty() || call->done.has_value(); });
            while (!call->events.empty()) {
                const std::string event = std::move(call->events.front());
                call->events.pop_front();
                lock.unlock();
                if (on_message) on_message(event);
                lock.lock();
            }
            if (call->done) break;
        }
        out.status = call->done->status;
        out.body   = std::move(call->done->body);
        for (const auto& [name, value] : call->done->headers)
            if (name == "Mcp-Session-Id") out.session_id = value;
        return out;
    }

private:
    Server::Impl& m_;
};

}  // namespace

Server::Server(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Server::~Server() { stop(); }

std::unique_ptr<Server> Server::start(Options options, std::vector<ToolDef> tools, ResourceProvider resources, PromptProvider prompts, Status& why) {
    auto refuse = [&](std::string code, std::string message) {
        why.add(Diagnostic{.severity = Severity::Blocking, .code = std::move(code), .message = std::move(message)});
        return std::unique_ptr<Server>();
    };
    if (options.token.empty() && !options.mutant_accept_empty_token) return refuse("MCP.TOKEN_EMPTY", "The agent server was not started: it has no access key. Restart EchoConstruct; copy details and report it if this happens again.");
    if (options.max_sessions == 0 || options.max_calls_in_flight == 0 || options.calls_per_second == 0)
        return refuse("MCP.LIMITS", "The agent server was not started: one of its session, call or rate limits is 0. Copy details and report it.");

    auto impl = std::make_unique<Impl>();
    for (std::size_t i = 0; i < tools.size(); ++i) {
        const ToolDef& t = tools[i];
        for (std::size_t j = 0; j < i; ++j)
            if (tools[j].name == t.name) return refuse("MCP.TOOL_DUPLICATE", "The agent server was not started: the editor offers the tool " + t.name + " twice. Copy details and report it.");
        Json entry = Json::object();
        entry.set("name", t.name);
        if (!t.title.empty()) entry.set("title", t.title);
        entry.set("description", t.description);
        std::string            bad;
        std::optional<Json>    input = Json::parse(t.input_schema.empty() ? R"({"type":"object"})" : t.input_schema, &bad);
        if (!input) return refuse("MCP.SCHEMA_INVALID", t.name + " input schema: " + bad);
        impl->schemas.push_back(input);
        entry.set("inputSchema", std::move(*input));
        if (!t.output_schema.empty()) {
            std::optional<Json> output = Json::parse(t.output_schema, &bad);
            if (!output) return refuse("MCP.SCHEMA_INVALID", t.name + " output schema: " + bad);
            entry.set("outputSchema", std::move(*output));
        }
        Json annotations = Json::object();
        annotations.set("readOnlyHint", t.read_only);
        annotations.set("destructiveHint", t.destructive);
        annotations.set("idempotentHint", t.idempotent);
        annotations.set("openWorldHint", false);
        entry.set("annotations", std::move(annotations));
        if (t.task == ToolDef::Task::Optional) entry.set("execution", Json::object()).set("taskSupport", "optional");
        impl->tool_entries.push_back(entry.dump());
    }
    impl->tools_payload = impl->tools_page(0, 0);
    impl->opt           = std::move(options);
    impl->tools         = std::move(tools);
    impl->resources     = std::move(resources);
    impl->prompts       = std::move(prompts);
    impl->default_scopes.store(impl->opt.default_scopes);

    // Enough workers that every session can fill its in-flight limit without waiting on another session's calls.
    const u32 worker_count = impl->opt.max_sessions * impl->opt.max_calls_in_flight;
    for (u32 i = 0; i < worker_count; ++i) impl->workers.emplace_back([p = impl.get()] { p->worker_loop(); });

    Impl*       p = impl.get();
    std::string error;
    if (!p->http.start(p->opt.port, [p](u64 connection, HttpRequest& req) { return p->handle(connection, req); }, error)) {
        Server cleanup(std::move(impl));
        return refuse("MCP.LISTEN", "The agent server could not start, usually because another program or another EchoConstruct already uses its port. Close that program, then turn agents on again. Details: " + error);
    }
    p->running = true;
    return std::unique_ptr<Server>(new Server(std::move(impl)));
}

void Server::stop() {
    if (!impl_) return;
    Impl& m = *impl_;
    if (m.running.exchange(false)) {
        // Cancel every call on the network thread, which never blocks, so this wait is short. Workers waiting on a
        // queue see the cancel flag and return.
        std::promise<void> cancelled;
        m.http.post([&] {
            m.revoke_all_now();
            cancelled.set_value();
        });
        cancelled.get_future().wait();
    }
    {
        std::lock_guard lock(m.pool_mutex);
        m.pool_stopping = true;
    }
    m.pool_cv.notify_all();
    for (std::thread& t : m.workers) t.join();
    m.workers.clear();
    m.http.stop();
    // The network thread has exited: answer in-process callers whose replies were still queued.
    for (auto& [id, call] : m.inproc) call->finish(HttpResponse{503, {}, {}, {}});
    m.inproc.clear();
}

void Server::revoke_all() {
    Impl& m = *impl_;
    if (m.running) m.http.post([&m] { m.revoke_all_now(); });
}

void Server::set_default_scopes(u32 scopes) { impl_->default_scopes.store(scopes); }

void Server::notify_progress(std::string_view session, std::string_view task, double pct, std::string_view line) {
    Impl& m = *impl_;
    if (!m.running) return;
    m.http.post([&m, session = std::string(session), task = std::string(task), pct, line = std::string(line)] {
        const auto found = m.sessions.find(session);
        if (found == m.sessions.end()) return;
        if (Task* t = m.find_task(*found->second, task); t && !t->terminal()) m.progress_task(*found->second, *t, pct, line);
    });
}

std::string Server::tools_list_payload() const { return impl_->tools_payload; }

std::unique_ptr<Transport> Server::in_process_transport() { return std::make_unique<InProcessTransport>(*impl_); }

std::vector<std::string> Server::take_connected_clients() {
    const std::scoped_lock lock(impl_->connected_mutex);
    return std::exchange(impl_->connected, {});
}

std::vector<std::string> Server::session_clients() const {
    const std::scoped_lock lock(impl_->connected_mutex);
    return impl_->session_clients;
}

Server::Stats Server::stats() const {
    return {impl_->http.port(), impl_->stat_sessions.load(), impl_->stat_in_flight.load()};
}

}  // namespace echo::mcp
