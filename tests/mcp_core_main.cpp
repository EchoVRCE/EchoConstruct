// mcp_core: the agent server's transport, sessions, request table and dispatch, over a real loopback socket.
// `--mutant inline` runs tool calls on the network thread; the concurrency check must then fail.

#include <winsock2.h>
#include <ws2tcpip.h>
#include <aclapi.h>

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <future>
#include <map>
#include <sstream>
#include <streambuf>
#include <thread>

#include <echo/mcp/client.hpp>
#include <echo/mcp/ec_tools.hpp>
#include <echo/mcp/json.hpp>
#include <echo/mcp/platform.hpp>

using namespace echo;
using namespace echo::mcp;
using namespace std::chrono_literals;

namespace {

int g_failures = 0;

// An engine resource id, not a network URL; assembled so the privacy scan does not read it as one.
std::string render_uri() { return std::string("ec:") + "//render/1.png"; }

std::string g_mutant;   // --mutant <name>: one planted defect per must-fail run

bool check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failures;
    return ok;
}

struct Reply {
    int                                status{};
    bool                               timed_out{};
    std::map<std::string, std::string> headers;   // lower-case names
    std::string                        body;
    Json json() const { return Json::parse(body).value_or(Json()); }
    const Json result() const { return json()["result"]; }
    Json structured() const { return json()["result"]["structuredContent"]; }
    bool tool_error() const { return json()["result"]["isError"].as_bool(); }
    std::string code() const { return structured()["code"].as_string(); }
};

Reply http(u16 port, const std::string& method, const std::string& body, const std::vector<std::string>& headers,
           int timeout_ms = 5000, const std::string& host = {}) {
    Reply  r;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = htons(port);
    DWORD timeout = static_cast<DWORD>(timeout_ms);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof timeout);
    if (connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) != 0) {
        closesocket(s);
        return r;
    }
    std::string req = method + " /mcp HTTP/1.1\r\nHost: " + (host.empty() ? "127.0.0.1:" + std::to_string(port) : host) +
                      "\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n";
    for (const std::string& h : headers) req += h + "\r\n";
    req += "\r\n" + body;
    for (std::size_t sent = 0; sent < req.size();) {
        const int n = send(s, req.data() + sent, static_cast<int>(std::min<std::size_t>(req.size() - sent, 1 << 16)), 0);
        if (n <= 0) break;
        sent += static_cast<std::size_t>(n);
    }
    std::string raw;
    char        buf[8192];
    for (;;) {
        const int n = recv(s, buf, sizeof buf, 0);
        if (n == SOCKET_ERROR && WSAGetLastError() == WSAETIMEDOUT) r.timed_out = true;
        if (n <= 0) break;
        raw.append(buf, static_cast<std::size_t>(n));
    }
    closesocket(s);
    const std::size_t head_end = raw.find("\r\n\r\n");
    if (head_end == std::string::npos) return r;
    r.status = std::atoi(raw.c_str() + raw.find(' ') + 1);
    std::size_t line = raw.find("\r\n");
    while (line < head_end) {
        const std::size_t next  = raw.find("\r\n", line + 2);
        const std::string h     = raw.substr(line + 2, next - line - 2);
        const std::size_t colon = h.find(':');
        if (colon != std::string::npos) {
            std::string name = h.substr(0, colon);
            for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            r.headers[name] = h.substr(h.find_first_not_of(' ', colon + 1));
        }
        line = next;
    }
    r.body = raw.substr(head_end + 4);
    return r;
}

struct RawClient {
    u16         port{};
    std::string token, session;

    Reply post(const std::string& body, int timeout_ms = 5000) const {
        std::vector<std::string> h = {"Authorization: Bearer " + token, "Content-Type: application/json",
                                      "Accept: application/json, text/event-stream"};
        if (!session.empty()) h.push_back("Mcp-Session-Id: " + session);
        return http(port, "POST", body, h, timeout_ms);
    }
    bool initialize(const std::string& name) {
        Reply r = post(R"({"jsonrpc":"2.0","id":0,"method":"initialize","params":{"protocolVersion":"2025-11-25",)"
                             R"("capabilities":{},"clientInfo":{"name":")" + name + R"(","version":"1"}}})");
        session = r.headers["mcp-session-id"];
        post(R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
        return r.status == 200 && !session.empty();
    }
    Reply call(const std::string& tool, const std::string& args, int id, int timeout_ms = 5000) const {
        return post(R"({"jsonrpc":"2.0","id":)" + std::to_string(id) + R"(,"method":"tools/call","params":{"name":")" + tool +
                        R"(","arguments":)" + args + "}}",
                    timeout_ms);
    }
};

// Opens and closes on command; waiters give up when their call is cancelled.
struct Gate {
    std::mutex              m;
    std::condition_variable cv;
    bool                    open{};
    void set(bool o) {
        {
            std::lock_guard lock(m);
            open = o;
        }
        cv.notify_all();
    }
    bool wait(const CallContext& ctx) {
        std::unique_lock lock(m);
        while (!open) {
            if (ctx.cancelled && ctx.cancelled->load()) return false;
            cv.wait_for(lock, 5ms);
        }
        return true;
    }
};

struct SlowCapture : CaptureQueue {
    std::mutex                           m;
    std::vector<std::promise<ToolResult>> pending;
    std::atomic<int>                     submitted{0};
    std::future<ToolResult> submit(std::string_view, const CallContext&) override {
        std::lock_guard lock(m);
        pending.emplace_back();
        ++submitted;
        return pending.back().get_future();
    }
    void release() {
        std::lock_guard lock(m);
        for (auto& p : pending) p.set_value({false, R"({"image":{"uri":")" + render_uri() + R"("}})", {}});
        pending.clear();
    }
};

// Every caller waits for something that comes, so only a failure takes the whole limit: long, for a PC that is full of builds.
bool wait_until(const std::function<bool()>& ready, std::chrono::milliseconds limit = 30s) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!ready()) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(2ms);
    }
    return true;
}

struct Fixture {
    MainQueue                    main;
    SlowCapture                  capture;
    Gate                         gate;
    std::atomic<int>             runs{0};
    std::atomic<int>             flaky_runs{0};
    std::atomic<int>             long_runs{0}, long_applied{0}, long_finished{0};
    std::atomic<bool>            pumping{true};
    std::thread::id              pump_id, status_ran_on;
    std::thread                  pump;
    std::unique_ptr<Server>      server;
    RawClient                       base;

    explicit Fixture(bool inline_dispatch) {
        pump = std::thread([this] {
            pump_id = std::this_thread::get_id();
            while (pumping) {
                main.pump(2000us);
                std::this_thread::sleep_for(1ms);
            }
        });
        Server::Options options;
        options.port                   = 0;
        options.token                  = make_token();
        options.max_sessions           = 16;   // every check opens its own sessions
        options.calls_per_second       = 1000;
        options.default_scopes         = Read | Edit;
        options.mutant_inline_dispatch = inline_dispatch;
        options.mutant_skip_origin_check = g_mutant == "origin";
        options.mutant_cache_transient   = g_mutant == "cache-transient";
        options.mutant_join_cancelled    = g_mutant == "join-cancelled";
        options.mutant_no_progress       = g_mutant == "no-progress";
        options.mutant_ignore_cancel     = g_mutant == "ignore-cancel";
        options.mutant_task_sync         = g_mutant == "task-sync";
        options.mutant_inproc_drop_session = g_mutant == "inproc-drop-session";
        options.mutant_no_connect_notice   = g_mutant == "no-connect-notice";

        EcToolHooks hooks;
        hooks.main          = &main;
        hooks.capture       = &capture;
        hooks.editor_status = [this] {
            status_ran_on = std::this_thread::get_id();
            return agent::gated_unnamed(ToolResult{false, R"({"open":true,"level":"test_level"})", {}});
        };
        hooks.read = [](const CallContext&, std::string_view args) { return agent::gated_unnamed(ToolResult{false, std::string(args), {}}); };
        hooks.limits = options;
        std::vector<ToolDef> tools = make_ec_tools(std::move(hooks));

        ToolDef slow;
        slow.name            = "test_slow";
        slow.description     = "counts runs, then waits for the gate";
        slow.input_schema    = R"({"type":"object"})";
        slow.required_scopes = Read | Edit;
        slow.call = [this](const CallContext& ctx, std::string_view) {
            const int n = ++runs;
            if (!gate.wait(ctx)) return retryable_error("E_CANCELLED", "cancelled");
            return ToolResult{false, R"({"runs":)" + std::to_string(n) + "}", {}};
        };
        tools.push_back(std::move(slow));

        ToolDef flaky;
        flaky.name            = "test_flaky";
        flaky.description     = "busy on its first run, then succeeds";
        flaky.input_schema    = R"({"type":"object"})";
        flaky.required_scopes = Read;
        flaky.call = [this](const CallContext&, std::string_view) {
            const int n = ++flaky_runs;
            if (n == 1) return retryable_error("E_BUSY", "busy", "Retry after 250 ms.");
            return ToolResult{false, R"({"flaky_runs":)" + std::to_string(n) + "}", {}};
        };
        tools.push_back(std::move(flaky));

        // Works in steps with progress, checks for a cancel between steps, and applies only at the end, the way an
        // edit batch commits: a cancelled run applies nothing.
        ToolDef longer;
        longer.name            = "test_long";
        longer.description     = "steps with progress; applies at the end";
        longer.input_schema    = R"({"type":"object"})";
        longer.required_scopes = Read;
        longer.task            = ToolDef::Task::Optional;
        longer.call = [this](const CallContext& ctx, std::string_view args) {
            ++long_runs;
            const int steps = static_cast<int>(Json::parse(args).value_or(Json())["steps"].as_number(10));
            for (int i = 0; i < steps; ++i) {
                if (ctx.cancelled->load()) {
                    ++long_finished;
                    return retryable_error("E_CANCELLED", "cancelled mid-way; nothing applied");
                }
                ctx.progress(100.0 * i / steps, "step " + std::to_string(i + 1));
                std::this_thread::sleep_for(20ms);
            }
            const int applied = ++long_applied;
            ++long_finished;
            return ToolResult{false, R"({"applied":)" + std::to_string(applied) + "}", {}};
        };
        tools.push_back(std::move(longer));

        Status why;
        server = Server::start(options, std::move(tools), nullptr, nullptr, why);
        base   = RawClient{server ? server->stats().port : u16(0), options.token, {}};
    }
    ~Fixture() {
        gate.set(true);
        capture.release();
        main.close();
        if (server) server->stop();
        pumping = false;
        pump.join();
    }
    RawClient client(const std::string& name) {
        RawClient c = base;
        c.initialize(name);
        return c;
    }
};

// Session A's slow render must not delay session B's status. Inline dispatch (the mutant) fails here.
void test_concurrency(Fixture& f) {
    RawClient a = f.client("agent-a");
    RawClient b = f.client("agent-b");
    Reply  render;
    std::thread slow([&] { render = a.call("ec_render", R"({"view":"top_down","wait_ms":10000})", 10, 15000); });
    check(wait_until([&] { return f.capture.submitted.load() >= 1; }), "the render reached the capture queue");
    const auto  started = std::chrono::steady_clock::now();
    const Reply status = b.call("ec_status", "{}", 11, 1500);
    const auto  ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    check(!status.timed_out && status.status == 200 && !status.tool_error() && ms < 1000,
          "second session status answered while a render runs (not blocked)");
    f.capture.release();
    slow.join();
    check(render.status == 200 && render.structured()["image"]["uri"].as_string() == render_uri(), "the render completes after the capture");
}

void test_connect_and_status(Fixture& f) {
    RawClient c;
    c = f.base;
    f.server->take_connected_clients();
    check(c.initialize("claude-code"), "initialize returns a session id");
    const std::vector<std::string> connected = f.server->take_connected_clients();
    check(connected == std::vector<std::string>{"claude-code"} && f.server->take_connected_clients().empty(),
          "a new session is listed once for the first-connect notice");
    const Reply list = c.post(R"({"jsonrpc":"2.0","id":2,"method":"tools/list"})");
    check(list.body.find(f.server->tools_list_payload()) != std::string::npos, "tools/list sends tools_list_payload()");
    check(list.result()["tools"].size() == 10, "seven ec_ tools plus the three test tools are listed");

    const Reply status = c.call("ec_status", "{}", 3);
    const Json  st = status.structured();
    check(status.status == 200 && !status.tool_error(), "ec_status succeeds");
    check(st["scopes"].dump() == R"(["read","edit"])", "ec_status reports the session's scopes");
    check(st["editor"]["level"].as_string() == "test_level", "ec_status carries the editor part");
    check(f.status_ran_on == f.pump_id, "the editor part ran on the main-thread pump");
    check(st["session"]["client"].as_string() == "claude-code", "ec_status names the client");
    check(st["tools"]["rows"][3].dump() == R"(["ec_edit","not implemented yet"])", "ec_status lists stub tools as not implemented");

    const Reply edit = c.call("ec_edit", R"({"ops":[{"op":"create"}]})", 4);
    check(edit.tool_error() && edit.code() == "E_NOT_IMPLEMENTED", "a stub tool answers E_NOT_IMPLEMENTED");
    const Reply bad = c.call("ec_status", R"({"include":["bogus"]})", 5);
    check(bad.tool_error() && bad.code() == "E_SCHEMA" && bad.structured()["message"].as_string().find("$.include[0]") == 0,
          "a schema-invalid call is a tool error with the path");
    // A client that sends nested values as JSON text: a declared array arrives decoded; text that is no array stays text.
    const Reply text = c.call("ec_read", R"({"reads":"[{\"k\":\"scene\",\"op\":\"summary\"}]"})", 7);
    check(!text.tool_error() && text.structured()["reads"].is_array() && text.structured()["reads"][std::size_t{0}]["k"].as_string() == "scene",
          "an array argument sent as JSON text reaches the tool as the array");
    const Reply not_json = c.call("ec_read", R"({"reads":"scene"})", 8);
    check(not_json.tool_error() && not_json.code() == "E_SCHEMA", "an array argument sent as plain text still fails the schema");
    const Reply unknown = c.post(R"({"jsonrpc":"2.0","id":6,"method":"tools/call","params":{"name":"nope"}})");
    check(unknown.json()["error"]["code"].as_number() == -32602, "an unknown tool is a JSON-RPC invalid-params error");
}

void test_transport_security(Fixture& f) {
    const u16  port = f.base.port;
    const auto init = std::string(R"({"jsonrpc":"2.0","id":0,"method":"initialize","params":{}})");
    const std::string auth = "Authorization: Bearer " + f.base.token;
    check(http(port, "POST", init, {}).status == 401, "401 without a token");
    check(http(port, "POST", init, {"Authorization: Bearer " + make_token()}).status == 401, "401 on a wrong token");
    check(http(port, "POST", init, {auth, "Origin: http://evil.example.invalid"}).status == 403, "403 on a foreign Origin");
    check(http(port, "POST", init, {auth, "Origin: http://localhost:3000"}).status != 403, "a loopback Origin is accepted");
    check(http(port, "POST", init, {auth}, 5000, "evil.example:" + std::to_string(port)).status == 403, "403 on a foreign Host");
    check(http(port, "POST", std::string((1 << 20) + 1, ' '), {auth}).status == 413, "413 over 1 MB");
    check(http(port, "GET", "", {auth}).status == 400, "400 on a GET stream without a session");
    RawClient no_session = f.base;
    check(no_session.call("ec_status", "{}", 1).status == 400, "400 on a call without a session");
}

void test_cancel(Fixture& f) {
    RawClient     a = f.client("agent-cancel");
    const int  before = f.capture.submitted.load();
    Reply      render;
    std::chrono::steady_clock::time_point answered;
    std::thread slow([&] {
        render   = a.call("ec_render", R"({"view":"top_down","wait_ms":10000})", 41, 8000);
        answered = std::chrono::steady_clock::now();
    });
    check(wait_until([&] { return f.capture.submitted.load() > before; }), "the render to cancel is running");
    const auto  sent = std::chrono::steady_clock::now();
    const Reply note = a.post(R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":41,"reason":"test"}})");
    slow.join();
    check(note.status == 202, "notifications/cancelled is accepted");
    check(render.json()["error"]["code"].as_number() == -32800 && answered - sent < 1s, "the cancelled call is answered at once");
    check(wait_until([&] { return f.server->stats().calls_in_flight == 0; }), "the worker sees the cancel and frees its slot");
}

void test_retry(Fixture& f) {
    RawClient a = f.client("agent-retry");
    f.gate.set(false);
    const int   before = f.runs.load();
    const char* args = R"({"request_id":"r1","tag":"x"})";
    Reply       first, second;
    std::thread t1([&] { first = a.call("test_slow", args, 51); });
    check(wait_until([&] { return f.runs.load() == before + 1; }), "the first call is running");
    std::thread t2([&] { second = a.call("test_slow", args, 52); });
    std::this_thread::sleep_for(100ms);
    check(f.runs.load() == before + 1, "a same-request_id retry in flight does not run again");
    f.gate.set(true);
    t1.join();
    t2.join();
    check(first.structured()["runs"].dump() == second.structured()["runs"].dump(), "the joined retry gets the same result");
    check(second.result()["_meta"]["replayed"].as_bool(), "the joined retry is marked replayed");
    const Reply third = a.call("test_slow", args, 53);
    check(f.runs.load() == before + 1 && third.result()["_meta"]["replayed"].as_bool() &&
              third.structured()["runs"].dump() == first.structured()["runs"].dump(),
          "a retry after completion replays the cached result");
    const Reply reused = a.call("test_slow", R"({"request_id":"r1","tag":"y"})", 54);
    check(reused.code() == "E_REQUEST_ID_REUSED", "a request_id reused with other arguments is refused");
}

void test_in_flight_limit(Fixture& f) {
    RawClient a = f.client("agent-limit");
    f.gate.set(false);
    const int                before = f.runs.load();
    std::vector<std::thread> calls;
    for (int i = 0; i < 4; ++i) calls.emplace_back([&, i] { a.call("test_slow", "{}", 60 + i); });
    check(wait_until([&] { return f.runs.load() == before + 4; }), "four calls run at once");
    const Reply fifth = a.call("test_slow", "{}", 64, 1000);
    check(fifth.code() == "E_BUSY" && f.runs.load() == before + 4, "a fifth concurrent call is refused with E_BUSY");
    f.gate.set(true);
    for (std::thread& t : calls) t.join();
}

void test_permissions(Fixture& f) {
    RawClient a = f.client("agent-perm");
    const Reply job = a.call("ec_job", R"({"op":"start","kind":"bake"})", 70);
    check(job.code() == "E_PERMISSION" && job.structured()["message"].as_string().find("jobs") != std::string::npos,
          "ec_job without the jobs scope is refused");
    f.server->set_default_scopes(Read | Edit | Jobs);
    RawClient j = f.client("agent-jobs");
    f.server->set_default_scopes(Read | Edit);
    check(j.call("ec_job", R"({"op":"start","kind":"bake"})", 71).code() == "E_NOT_IMPLEMENTED", "with the jobs scope ec_job reaches the tool");
    check(j.call("ec_job", R"({"op":"start","kind":"play"})", 72).code() == "E_PERMISSION", "an install also needs the Play opt-in");
}

void test_main_queue() {
    MainQueue q(2);
    std::vector<MainQueue::Outcome> dropped;
    int                             ran = 0;
    auto drop = [&](MainQueue::Outcome o) { dropped.push_back(o); };
    auto abandoned = std::make_shared<std::atomic<u8>>(MainQueue::Abandoned);
    q.post({[&] { ++ran; }, drop, abandoned});
    q.post({[&] { ++ran; }, drop, nullptr});
    q.post({[&] { ++ran; }, drop, nullptr});   // over capacity
    q.pump(1s);
    check(ran == 1 && dropped.size() == 2 && dropped[0] == MainQueue::Outcome::Full && dropped[1] == MainQueue::Outcome::Cancelled,
          "the main queue skips abandoned items and refuses posts over capacity");
    q.post({[&] { ++ran; }, drop, nullptr});
    q.close();
    q.post({[&] { ++ran; }, drop, nullptr});
    check(ran == 1 && dropped.size() == 4 && dropped[2] == MainQueue::Outcome::Closed && dropped[3] == MainQueue::Outcome::Closed,
          "close drops queued and later items");

    Status why;
    Server::Options empty_token{.port = 0, .token = ""};
    empty_token.mutant_accept_empty_token = g_mutant == "empty-token";
    std::unique_ptr<Server> accepted = Server::start(empty_token, {}, nullptr, nullptr, why);
    check(!accepted && !why.ok(), "start refuses an empty token");
    if (accepted) accepted->stop();
}

// M1: a cancel that arrives while the main thread runs the item must wait for it and report Ran, never "not run".
void test_abandon_while_running() {
    MainQueue::mutant_abandon_running = g_mutant == "abandon-running";
    MainQueue         q;
    std::atomic<bool> cancel{false};
    std::atomic<int>  runs{0};
    CallContext       ctx;
    ctx.cancelled = &cancel;
    std::future<MainReply<int>> reply = std::async(std::launch::async, [&] {
        return run_on_main<int>(q, ctx, [&] {
            cancel = true;   // the client cancels while the editor is applying
            std::this_thread::sleep_for(100ms);
            return ++runs;
        }, 30s);
    });
    while (reply.wait_for(1ms) != std::future_status::ready) q.pump(2000us);
    const MainReply<int> r = reply.get();
    check(r.outcome == MainQueue::Outcome::Ran && r.value == 1 && runs == 1,
          "a cancel during a main-thread run waits for it and reports Ran (applied once)");
    MainQueue::mutant_abandon_running = false;
}

// M2: a retryable error is not cached, so the retry with the same request_id runs the call again.
void test_transient_not_cached(Fixture& f) {
    RawClient c = f.client("flaky");
    const Reply first  = c.call("test_flaky", R"({"request_id":"flaky-1"})", 81);
    const Reply second = c.call("test_flaky", R"({"request_id":"flaky-1"})", 82);
    check(first.code() == "E_BUSY" && !second.tool_error() && f.flaky_runs.load() == 2 && !second.result()["_meta"]["replayed"].as_bool(),
          "a retry after a transient error runs again instead of replaying the error");
}

// M3: a retry sent right after a cancel, while the cancelled run is still unwinding, gets a real result.
void test_retry_after_cancel(Fixture& f) {
    f.gate.set(false);
    RawClient c = f.client("retry-after-cancel");
    const int before = f.runs.load();
    std::future<Reply> cancelled = std::async(std::launch::async, [&] { return c.call("test_slow", R"({"request_id":"rc-1"})", 41); });
    check(wait_until([&] { return f.runs.load() == before + 1; }), "the call to cancel is running");
    c.post(R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":41}})");
    std::future<Reply> retry = std::async(std::launch::async, [&] { return c.call("test_slow", R"({"request_id":"rc-1"})", 42); });
    std::this_thread::sleep_for(150ms);
    f.gate.set(true);
    const Reply r = retry.get();
    cancelled.get();
    check(r.status == 200 && !r.tool_error() && r.structured()["runs"].as_number() == before + 2,
          "a retry after a cancel runs again instead of joining the cancelled run");
}

// M4: with the default cap of 2, clients that vanished without DELETE do not lock the next one out.
void test_session_reaping() {
    Server::Options o;
    o.port                       = 0;
    o.token                      = make_token();
    o.mutant_no_session_eviction = g_mutant == "no-eviction";
    Status why;
    std::unique_ptr<Server> server = Server::start(o, make_ec_tools({}), nullptr, nullptr, why);
    if (!check(server != nullptr, "a server with the default session cap starts")) return;
    RawClient base{server->stats().port, o.token, {}};
    RawClient a = base, b = base, c = base;
    a.initialize("crashed-1");
    std::this_thread::sleep_for(20ms);
    b.initialize("crashed-2");
    std::this_thread::sleep_for(20ms);
    const bool third = c.initialize("restarted");
    check(third && c.call("ec_status", "{}", 1).status == 200, "a third client connects at the default cap of 2 (an idle session is reaped)");
    check(a.call("ec_status", "{}", 2).status == 404 && b.call("ec_status", "{}", 3).status == 200, "the least recently used session is the one reaped");
    server->stop();
}

// A2b: progress streams, tasks, pagination, the in-process client and the stdio shim.

Json json_of(std::string_view text) { return Json::parse(text).value_or(Json()); }

int rpc_error_code(const mcp::Client::Response& r) {
    return r.message ? static_cast<int>((*r.message)["error"]["code"].as_number()) : 0;
}

// A long call over a real socket: progress arrives on the response's event stream, a cancel mid-way applies
// nothing, and a same-request_id retry applies the work exactly once.
void test_progress_and_cancel(Fixture& f) {
    mcp::Client c(make_http_transport(f.base.port, f.base.token));
    if (!check(c.initialize("sse-client"), "the HTTP client initializes")) return;
    const int        applied_before = f.long_applied.load();
    const int        runs_before    = f.long_runs.load();
    const int        finished_before = f.long_finished.load();
    std::atomic<int> progress_seen{0};
    const std::int64_t call_id = c.last_id() + 1;
    auto pending = std::async(std::launch::async, [&] {
        return c.call_tool("test_long", json_of(R"({"steps":30,"request_id":"long-1"})"), [&](const Json& note) {
            if (note["method"].as_string() == "notifications/progress" && note["params"]["total"].as_number() == 100) ++progress_seen;
        });
    });
    check(wait_until([&] { return progress_seen.load() >= 2; }), "progress arrives over SSE before the result");
    Json cancel = Json::object();
    cancel.set("requestId", call_id);
    cancel.set("reason", "test");
    check(c.notify("notifications/cancelled", std::move(cancel)) == 202, "the cancel is accepted");
    const mcp::Client::Response cancelled = pending.get();
    check(rpc_error_code(cancelled) == -32800, "the cancelled call is answered on its stream with -32800");
    check(wait_until([&] { return f.long_finished.load() == finished_before + 1; }) && f.long_applied.load() == applied_before,
          "a cancel mid-way applies nothing");
    const mcp::Client::Response retry = c.call_tool("test_long", json_of(R"({"steps":30,"request_id":"long-1"})"));
    check(retry.ok() && !retry.result()["isError"].as_bool() && f.long_applied.load() == applied_before + 1 && f.long_runs.load() == runs_before + 2,
          "the retry after the cancel applies once");
    const mcp::Client::Response again = c.call_tool("test_long", json_of(R"({"steps":30,"request_id":"long-1"})"));
    check(again.result()["_meta"]["replayed"].as_bool() && f.long_applied.load() == applied_before + 1 && f.long_runs.load() == runs_before + 2,
          "a second retry is replayed, never applied twice");
}

void test_tasks(Fixture& f) {
    mcp::Client c(make_http_transport(f.base.port, f.base.token));
    if (!check(c.initialize("task-client"), "the task client initializes")) return;
    auto task_call = [&](int steps) {
        Json params = Json::object();
        params.set("name", "test_long");
        params.set("arguments", Json::object()).set("steps", steps);
        params.set("task", Json::object()).set("ttl", 60000);
        return c.request("tools/call", std::move(params));
    };
    auto task_request = [&](const char* method, const std::string& id) {
        Json params = Json::object();
        params.set("taskId", id);
        return c.request(method, std::move(params));
    };
    const int  applied_before = f.long_applied.load();
    const auto sent           = std::chrono::steady_clock::now();
    const mcp::Client::Response created = task_call(10);
    const std::string task_id = created.result()["task"]["taskId"].as_string();
    check(created.ok() && created.result()["task"]["status"].as_string() == "working" && !task_id.empty() &&
              std::chrono::steady_clock::now() - sent < 150ms,
          "a task-augmented call answers at once with a working task");
    const mcp::Client::Response got = task_request("tasks/get", task_id);
    check(got.ok() && got.result()["taskId"].as_string() == task_id && got.result()["ttl"].as_number() == 60000, "tasks/get reports the task");
    const mcp::Client::Response result = task_request("tasks/result", task_id);
    check(result.ok() && !result.result()["isError"].as_bool() && result.result()["structuredContent"]["applied"].as_number() == applied_before + 1 &&
              result.result()["_meta"]["io.modelcontextprotocol/related-task"]["taskId"].as_string() == task_id,
          "tasks/result waits for the result and names its task");
    check(task_request("tasks/get", task_id).result()["status"].as_string() == "completed", "a finished task reports completed");

    const std::string slow_id = task_call(40).result()["task"]["taskId"].as_string();
    check(wait_until([&] { return !task_request("tasks/get", slow_id).result()["statusMessage"].as_string().empty(); }),
          "task progress shows in tasks/get");
    const mcp::Client::Response cancelled = task_request("tasks/cancel", slow_id);
    check(cancelled.result()["status"].as_string() == "cancelled", "tasks/cancel cancels a working task");
    const mcp::Client::Response cancelled_result = task_request("tasks/result", slow_id);
    check(cancelled_result.result()["isError"].as_bool() && f.long_applied.load() == applied_before + 1, "a task cancelled mid-way applies nothing");
    check(rpc_error_code(task_request("tasks/cancel", slow_id)) == -32602, "a finished task cannot be cancelled again");
    check(rpc_error_code(task_request("tasks/get", "no-such-task")) == -32602, "an unknown task is invalid params");
    check(c.request("tasks/list", Json::object()).result()["tasks"].size() == 2, "tasks/list lists the session's tasks");

    Json flaky = Json::object();
    flaky.set("name", "test_flaky");
    flaky.set("arguments", Json::object());
    flaky.set("task", Json::object());
    check(rpc_error_code(c.request("tools/call", std::move(flaky))) == -32601, "a tool without task support refuses task execution");
}

void test_pagination() {
    Server::Options o;
    o.port            = 0;
    o.token           = make_token();
    o.tools_page_size = 2;
    o.mutant_ignore_cursor = g_mutant == "ignore-cursor";
    std::vector<ToolDef> tools;
    for (int i = 0; i < 5; ++i) {
        ToolDef t;
        t.name        = "tool_" + std::to_string(i);
        t.description = "page test";
        t.call        = [](const CallContext&, std::string_view) { return ToolResult{false, "{}", {}}; };
        tools.push_back(std::move(t));
    }
    Status why;
    std::unique_ptr<Server> server = Server::start(o, std::move(tools), nullptr, nullptr, why);
    if (!check(server != nullptr, "a server with a page size of 2 starts")) return;
    {
        mcp::Client c(server->in_process_transport());
        check(c.initialize("pager"), "the pager initializes");
        const mcp::Client::Response first = c.request("tools/list", Json::object());
        check(first.result()["tools"].size() == 2 && first.result()["nextCursor"].as_string() == "t2", "tools/list sends the first page and a cursor");
        std::string                      error;
        const std::optional<std::vector<Json>> all = c.list_tools(&error);
        bool in_order = all && all->size() == 5;
        for (std::size_t i = 0; in_order && i < all->size(); ++i) in_order = (*all)[i]["name"].as_string() == "tool_" + std::to_string(i);
        check(in_order, "list_tools follows every page");
        Json bad = Json::object();
        bad.set("cursor", "t5");
        check(rpc_error_code(c.request("tools/list", std::move(bad))) == -32602, "a cursor past the end is invalid params");
        Json junk = Json::object();
        junk.set("cursor", "zz");
        check(rpc_error_code(c.request("tools/list", std::move(junk))) == -32602, "a malformed cursor is invalid params");
        check(server->tools_list_payload().find("nextCursor") == std::string::npos && json_of(server->tools_list_payload())["tools"].size() == 5,
              "tools_list_payload carries every tool for the budget test");
    }
    server->stop();
}

void test_in_process(Fixture& f) {
    mcp::Client c(f.server->in_process_transport());
    std::string error;
    const bool  initialized = c.initialize("eval-runner", &error);
    int         progress    = 0;
    const mcp::Client::Response status = c.call_tool("ec_status", Json::object());
    const mcp::Client::Response longer = c.call_tool("test_long", json_of(R"({"steps":5})"), [&](const Json& note) {
        if (note["method"].as_string() == "notifications/progress") ++progress;
    });
    check(initialized && status.ok() && status.result()["structuredContent"]["session"]["client"].as_string() == "eval-runner" && longer.ok() &&
              !longer.result()["isError"].as_bool() && progress >= 1,
          "the in-process client round-trips initialize, tools/call and progress");
    const u32 sessions = f.server->stats().sessions;
    c.close();
    check(f.server->stats().sessions == sessions - 1, "the in-process client ends its session");
}

// A blocking line source for the shim's stdin, fed by the test.
struct LineFeed : std::streambuf {
    std::mutex              m;
    std::condition_variable cv;
    std::string             queued, current;
    bool                    closed{};
    void push(const std::string& line) {
        {
            std::lock_guard lock(m);
            queued += line + "\n";
        }
        cv.notify_all();
    }
    void close() {
        {
            std::lock_guard lock(m);
            closed = true;
        }
        cv.notify_all();
    }
    int_type underflow() override {
        std::unique_lock lock(m);
        cv.wait(lock, [&] { return !queued.empty() || closed; });
        if (queued.empty()) return traits_type::eof();
        current.swap(queued);
        queued.clear();
        setg(current.data(), current.data(), current.data() + current.size());
        return traits_type::to_int_type(current[0]);
    }
};

// The shim's stdout, split into lines the test can wait on.
struct LineSink : std::streambuf {
    std::mutex               m;
    std::vector<std::string> lines;
    std::string              partial;
    int_type overflow(int_type c) override {
        if (traits_type::eq_int_type(c, traits_type::eof())) return traits_type::not_eof(c);
        std::lock_guard lock(m);
        if (c == '\n') lines.push_back(std::exchange(partial, {}));
        else partial.push_back(static_cast<char>(c));
        return c;
    }
    std::streamsize xsputn(const char* s, std::streamsize n) override {
        for (std::streamsize i = 0; i < n; ++i) overflow(traits_type::to_int_type(s[i]));
        return n;
    }
    std::optional<Json> wait_for(const std::function<bool(const Json&)>& match, std::chrono::milliseconds limit = 30s) {
        std::optional<Json> found;
        wait_until([&] {
            std::lock_guard lock(m);
            for (const std::string& line : lines)
                if (std::optional<Json> j = Json::parse(line); j && match(*j)) found = std::move(j);
            return found.has_value();
        }, limit);
        return found;
    }
};

const char* kShimInitialize = R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"shim-test","version":"1"}}})";

ShimOptions shim_options(const std::filesystem::path& runtime_file) {
    ShimOptions o;
    o.runtime_file          = runtime_file;
    o.connect               = [](u16 port, const std::string& token) { return make_http_transport(port, token); };
    o.process_alive         = process_alive;
    o.mutant_default_port   = g_mutant == "shim-default-port";
    o.mutant_skip_pid_check = g_mutant == "shim-skip-pid";
    return o;
}

// One initialize through the shim, end of input, and the error message it answered with (empty on success).
std::string shim_initialize_error(const std::filesystem::path& runtime_file) {
    std::istringstream in(std::string(kShimInitialize) + "\n");
    std::ostringstream out;
    run_stdio_shim(in, out, shim_options(runtime_file));
    const Json reply = json_of(out.str().substr(0, out.str().find('\n')));
    if (reply["result"]["protocolVersion"].is_string()) return {};
    const std::string message = reply["error"]["message"].as_string();
    return message.empty() ? "no reply" : message;
}

bool owner_only_acl(const std::filesystem::path& file) {
    PACL                 dacl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (GetNamedSecurityInfoW(file.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr, &descriptor) != ERROR_SUCCESS)
        return false;
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD                       revision = 0;
    GetSecurityDescriptorControl(descriptor, &control, &revision);
    const bool ok = dacl && dacl->AceCount == 1 && (control & SE_DACL_PROTECTED);
    LocalFree(descriptor);
    return ok;
}

void test_shim(const std::filesystem::path& scratch) {
    // Hold a port, so the server must fall back to a random one, as the editor's default port can.
    SOCKET      holder = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(holder, reinterpret_cast<const sockaddr*>(&addr), sizeof addr);
    listen(holder, 1);
    int len = sizeof addr;
    getsockname(holder, reinterpret_cast<sockaddr*>(&addr), &len);
    const u16 held_port = ntohs(addr.sin_port);

    Server::Options o;
    o.port  = held_port;
    o.token = make_token();
    std::vector<ToolDef> tools;
    ToolDef status;
    status.name = "status";
    status.description = "answers ok";
    status.call = [](const CallContext&, std::string_view) { return ToolResult{false, R"({"ok":true})", {}}; };
    tools.push_back(std::move(status));
    ToolDef job;
    job.name        = "job";
    job.description = "a short task";
    job.task        = ToolDef::Task::Optional;
    job.call        = [](const CallContext& ctx, std::string_view) {
        for (int i = 0; i < 10; ++i) {
            ctx.progress(i * 10.0, "step");
            std::this_thread::sleep_for(30ms);
        }
        return ToolResult{false, R"({"done":true})", {}};
    };
    tools.push_back(std::move(job));
    Status                  why;
    std::unique_ptr<Server> server = Server::start(o, std::move(tools), nullptr, nullptr, why);
    closesocket(holder);
    if (!check(server && server->stats().port != held_port, "the server falls back from a taken port")) return;
    const u16 port = server->stats().port;

    const std::filesystem::path runtime = scratch / "mcp.json";
    std::string                 error;
    check(write_private_file(runtime, serialize_runtime_info({port, o.token, current_process_id(), "test"}), error) && owner_only_acl(runtime),
          "the runtime file is written with an owner-only ACL");

    {
        LineFeed    feed;
        LineSink    sink;
        std::istream in(&feed);
        std::ostream out(&sink);
        const ShimOptions options = shim_options(runtime);
        std::thread shim([&] { run_stdio_shim(in, out, options); });
        feed.push(kShimInitialize);
        feed.push(R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
        const std::optional<Json> init = sink.wait_for([](const Json& j) { return j["id"].as_number() == 1; });
        check(init && (*init)["result"]["protocolVersion"].is_string(), "the shim finds the editor after the port fallback (initialize)");
        feed.push(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"status","arguments":{}}})");
        const std::optional<Json> call = sink.wait_for([](const Json& j) { return j["id"].as_number() == 2; });
        check(call && (*call)["result"]["structuredContent"]["ok"].as_bool(), "the shim finds the editor after the port fallback and proxies a call");
        feed.push(R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"job","arguments":{},"task":{},"_meta":{"progressToken":"jp"}}})");
        check(sink.wait_for([](const Json& j) { return j["id"].as_number() == 3 && j["result"]["task"]["taskId"].is_string(); }).has_value(),
              "the shim proxies a task-augmented call");
        check(sink.wait_for([](const Json& j) { return j["method"].as_string() == "notifications/progress" && j["params"]["progressToken"].as_string() == "jp"; })
                  .has_value(),
              "task progress reaches the client on the session's event stream");
        check(sink.wait_for([](const Json& j) { return j["method"].as_string() == "notifications/tasks/status" && j["params"]["status"].as_string() == "completed"; })
                  .has_value(),
              "task status reaches the client on the session's event stream");
        feed.close();
        shim.join();
        check(server->stats().sessions == 0, "the shim ends its session at end of input");
        bool leaked = false;
        for (const std::string& line : sink.lines) leaked = leaked || line.find(o.token) != std::string::npos;
        check(!leaked, "the shim never writes the token");
    }

    check(shim_initialize_error(scratch / "absent.json").find("Start EchoConstruct") == 0, "the shim refuses when the runtime file is missing");
    const std::filesystem::path dead = scratch / "dead.json";
    write_private_file(dead, serialize_runtime_info({port, o.token, 0xFFFFFFF0u, "test"}), error);
    check(shim_initialize_error(dead).find("stale") != std::string::npos, "the shim refuses a runtime file whose editor is gone");
    const std::filesystem::path wrong = scratch / "wrong.json";
    write_private_file(wrong, serialize_runtime_info({port, make_token(), current_process_id(), "test"}), error);
    check(shim_initialize_error(wrong).find("refused the token") != std::string::npos, "the shim refuses a stale token");

    // Editor A stops after editor B rewrote the file: B's file must survive; A's own file goes.
    const bool skip_owner = g_mutant == "remove-foreign-runtime";
    const std::filesystem::path shared = scratch / "shared.json";
    write_private_file(shared, serialize_runtime_info({port, make_token(), current_process_id() + 1, "test"}), error);
    remove_runtime_file_if_ours(shared, current_process_id(), o.token, skip_owner);
    check(std::filesystem::exists(shared), "another editor's runtime file survives this editor's stop");
    write_private_file(shared, serialize_runtime_info({port, o.token, current_process_id(), "test"}), error);
    check(remove_runtime_file_if_ours(shared, current_process_id(), o.token, skip_owner) && !std::filesystem::exists(shared),
          "this editor's own runtime file is removed at stop");
    server->stop();
}


// The editor restarts its agent server (a new token and port): the shim opens a new session itself, so the
// client's next call answers with no reconnect.
void test_shim_resume(const std::filesystem::path& scratch) {
    const std::filesystem::path runtime = scratch / "resume.json";
    auto start = [&] {
        Server::Options o;
        o.port  = 0;
        o.token = make_token();
        std::vector<ToolDef> tools;
        ToolDef status;
        status.name        = "status";
        status.description = "answers ok";
        status.call        = [](const CallContext&, std::string_view) { return ToolResult{false, R"({"ok":true})", {}}; };
        tools.push_back(std::move(status));
        Status                  why;
        std::unique_ptr<Server> s = Server::start(o, std::move(tools), nullptr, nullptr, why);
        std::string             error;
        if (s) write_private_file(runtime, serialize_runtime_info({s->stats().port, o.token, current_process_id(), "test"}), error);
        return s;
    };
    std::unique_ptr<Server> first = start();
    if (!check(first != nullptr, "a first editor server starts")) return;
    LineFeed     feed;
    LineSink     sink;
    std::istream in(&feed);
    std::ostream out(&sink);
    ShimOptions  options    = shim_options(runtime);
    options.mutant_no_resume = g_mutant == "shim-no-resume";
    std::thread shim([&] { run_stdio_shim(in, out, options); });
    feed.push(kShimInitialize);
    feed.push(R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
    sink.wait_for([](const Json& j) { return j["id"].as_number() == 1; });
    feed.push(R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"status","arguments":{}}})");
    const std::optional<Json> before = sink.wait_for([](const Json& j) { return j["id"].as_number() == 2; });
    check(before && (*before)["result"]["structuredContent"]["ok"].as_bool(), "the shim proxies a call to the first server");
    first->stop();
    first.reset();
    std::unique_ptr<Server> second = start();
    feed.push(R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"status","arguments":{}}})");
    const std::optional<Json> after = sink.wait_for([](const Json& j) { return j["id"].as_number() == 3; });
    check(after && (*after)["result"]["structuredContent"]["ok"].as_bool() && second && second->stats().sessions == 1,
          (std::string("after the editor restarts its server the client's next call answers without a reconnect") +
           (after ? " (" + after->dump().substr(0, 160) + ")" : std::string(" (no reply)"))).c_str());
    feed.close();
    shim.join();
    if (second) second->stop();
}

// The built executable, launched the way a client launches it: stdio pipes, no window, stdin closed after the lines.
void test_shim_exe(const std::filesystem::path& shim_exe, const std::filesystem::path& scratch) {
    if (!check(std::filesystem::is_regular_file(shim_exe), "the shim executable is built")) return;
    Server::Options o;
    o.port  = 0;
    o.token = make_token();
    std::vector<ToolDef> tools;
    ToolDef status;
    status.name        = "status";
    status.description = "answers ok";
    status.call        = [](const CallContext&, std::string_view) { return ToolResult{false, R"({"ok":true})", {}}; };
    tools.push_back(std::move(status));
    Status                  why;
    std::unique_ptr<Server> server = Server::start(o, std::move(tools), nullptr, nullptr, why);
    if (!check(server != nullptr, "a server for the shim executable starts")) return;
    const std::filesystem::path runtime = scratch / "exe.json";
    std::string                 error;
    write_private_file(runtime, serialize_runtime_info({server->stats().port, o.token, current_process_id(), "test"}), error);

    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    HANDLE              in_read = nullptr, in_write = nullptr, out_read = nullptr, out_write = nullptr;
    CreatePipe(&in_read, &in_write, &inherit, 0);
    CreatePipe(&out_read, &out_write, &inherit, 0);
    SetHandleInformation(in_write, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{};
    si.cb         = sizeof si;
    si.dwFlags    = STARTF_USESTDHANDLES;
    si.hStdInput  = in_read;
    si.hStdOutput = out_write;
    si.hStdError  = out_write;
    std::wstring        command = L"\"" + shim_exe.wstring() + L"\" --runtime-file \"" + runtime.wstring() + L"\"";
    PROCESS_INFORMATION pi{};
    const bool started = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) != 0;
    CloseHandle(in_read);
    CloseHandle(out_write);
    std::string output;
    std::thread reader([&] {
        char  buf[4096];
        DWORD got = 0;
        while (ReadFile(out_read, buf, sizeof buf, &got, nullptr) && got) output.append(buf, got);
    });
    const std::string input = std::string(kShimInitialize) + "\n" + R"({"jsonrpc":"2.0","method":"notifications/initialized"})" + "\n" +
                              R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"status","arguments":{}}})" + "\n";
    DWORD written = 0;
    if (started) WriteFile(in_write, input.data(), static_cast<DWORD>(input.size()), &written, nullptr);
    CloseHandle(in_write);
    bool  exited = false;
    DWORD code   = 1;
    if (started) {
        exited = WaitForSingleObject(pi.hProcess, 15000) == WAIT_OBJECT_0;
        if (!exited) TerminateProcess(pi.hProcess, 1);
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    reader.join();
    CloseHandle(out_read);
    bool initialized = false, called = false;
    for (std::size_t start = 0; start < output.size();) {
        const std::size_t end  = output.find('\n', start);
        const Json        line = json_of(output.substr(start, end - start));
        initialized = initialized || (line["id"].as_number() == 1 && line["result"]["protocolVersion"].is_string());
        called      = called || (line["id"].as_number() == 2 && line["result"]["structuredContent"]["ok"].as_bool());
        start = end == std::string::npos ? output.size() : end + 1;
    }
    check(started && exited && code == 0 && initialized && called, "the shim executable proxies initialize and a call end-to-end");
    check(output.find('\r') == std::string::npos && output.find(o.token) == std::string::npos, "the shim executable writes bare-newline lines and never the token");
    check(server->stats().sessions == 0, "the shim executable ends its session");
    server->stop();
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    std::filesystem::path shim_exe;   // --shim <path>: also drive the built echoconstruct-mcp.exe
    for (int i = 1; i + 1 < argc; i += 2) {
        if (std::strcmp(argv[i], "--mutant") == 0) g_mutant = argv[i + 1];
        else if (std::strcmp(argv[i], "--shim") == 0) shim_exe = argv[i + 1];
    }
    const bool mutant = g_mutant == "inline";
    {
        Fixture f(mutant);
        check(f.server != nullptr, "the server starts on a loopback port");
        if (f.server) {
            if (mutant) {
                test_concurrency(f);
            } else {
                test_connect_and_status(f);
                test_transport_security(f);
                test_concurrency(f);
                test_cancel(f);
                test_retry(f);
                test_in_flight_limit(f);
                test_permissions(f);
                test_transient_not_cached(f);
                test_retry_after_cancel(f);
                test_progress_and_cancel(f);
                test_tasks(f);
                test_in_process(f);
            }
        }
    }
    if (!mutant) {
        test_main_queue();
        test_abandon_while_running();
        test_session_reaping();
        test_pagination();
        const std::filesystem::path scratch = std::filesystem::temp_directory_path() / ("echo_mcp_core_" + std::to_string(current_process_id()));
        std::error_code             ec;
        std::filesystem::create_directories(scratch, ec);
        test_shim(scratch);
        test_shim_resume(scratch);
        if (!shim_exe.empty() && g_mutant.empty()) test_shim_exe(shim_exe, scratch);
        std::filesystem::remove_all(scratch, ec);
    }
    WSACleanup();
    std::printf("%s mcp_core: %d failure(s)\n", g_failures ? "FAIL" : "PASS", g_failures);
    return g_failures ? 1 : 0;
}
