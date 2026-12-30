#include <echo/mcp/client.hpp>
#include <echo/mcp/tool.hpp>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <future>
#include <iterator>
#include <mutex>
#include <thread>

namespace echo::mcp {
namespace {

constexpr int kServerError = -32000;
constexpr int kParseError  = -32700;

std::string rpc_error_text(const std::string& id_json, int code, std::string_view message) {
    std::string out = R"({"jsonrpc":"2.0","id":)" + id_json + R"(,"error":{"code":)" + std::to_string(code) + R"(,"message":)";
    append_json_string(out, message);
    return out + "}}";
}

}  // namespace

const Json& Client::Response::result() const {
    static const Json null;
    return message ? (*message)["result"] : null;
}

Client::Client(std::unique_ptr<Transport> transport) : transport_(std::move(transport)) {}

Client::~Client() { close(); }

Client::Response Client::request(std::string_view method, Json params, const OnNotification& on_notification) {
    Json msg = Json::object();
    msg.set("jsonrpc", "2.0");
    msg.set("id", static_cast<std::int64_t>(next_id_++));
    msg.set("method", method);
    if (!params.is_null()) msg.set("params", std::move(params));

    const TransportReply reply = transport_->send({"POST", msg.dump(), session_, protocol_}, [&](std::string_view text) {
        if (!on_notification) return;
        if (std::optional<Json> note = Json::parse(text)) on_notification(*note);
    });
    Response out;
    out.status     = reply.status;
    out.session_id = reply.session_id;
    if (reply.status == 0) {
        out.error = reply.error;
        return out;
    }
    if (reply.body.empty()) {
        out.error = "HTTP " + std::to_string(reply.status) + " without a body";
        return out;
    }
    std::string why;
    out.message = Json::parse(reply.body, &why);
    if (!out.message) out.error = "unreadable reply: " + why;
    return out;
}

bool Client::initialize(std::string_view client_name, std::string* error) {
    Json params = Json::object();
    params.set("protocolVersion", "2025-11-25");
    params.set("capabilities", Json::object());
    Json info = Json::object();
    info.set("name", client_name);
    info.set("version", "1");
    params.set("clientInfo", std::move(info));
    session_.clear();
    protocol_.clear();
    const Response r = request("initialize", std::move(params));
    session_         = r.session_id;
    if (!r.ok() || session_.empty()) {
        if (error) *error = !r.error.empty() ? r.error : r.message ? r.message->dump() : "no session id";
        return false;
    }
    protocol_ = r.result()["protocolVersion"].as_string();
    notify("notifications/initialized", Json());
    return true;
}

Client::Response Client::call_tool(std::string_view name, Json arguments, const OnNotification& on_progress) {
    Json params = Json::object();
    params.set("name", name);
    params.set("arguments", arguments.is_null() ? Json::object() : std::move(arguments));
    if (on_progress) params.set("_meta", Json::object()).set("progressToken", "p" + std::to_string(next_id_.load()));
    return request("tools/call", std::move(params), on_progress);
}

int Client::notify(std::string_view method, Json params) {
    Json msg = Json::object();
    msg.set("jsonrpc", "2.0");
    msg.set("method", method);
    if (!params.is_null()) msg.set("params", std::move(params));
    return transport_->send({"POST", msg.dump(), session_, protocol_}, {}).status;
}

std::optional<std::vector<Json>> Client::list_tools(std::string* error) {
    std::vector<Json>        tools;
    std::vector<std::string> seen;
    std::string              cursor;
    for (;;) {
        Json params = Json::object();
        if (!cursor.empty()) params.set("cursor", cursor);
        const Response r = request("tools/list", std::move(params));
        if (!r.ok()) {
            if (error) *error = !r.error.empty() ? r.error : r.message->dump();
            return std::nullopt;
        }
        for (const Json& t : r.result()["tools"].items()) tools.push_back(t);
        const Json* next = r.result().find("nextCursor");
        if (!next || next->as_string().empty()) return tools;
        cursor = next->as_string();
        if (std::find(seen.begin(), seen.end(), cursor) != seen.end()) {
            if (error) *error = "the server repeated the cursor " + cursor;
            return std::nullopt;
        }
        seen.push_back(cursor);
    }
}

void Client::close() {
    if (session_.empty()) return;
    transport_->send({"DELETE", {}, session_, protocol_}, {});
    session_.clear();
}

std::string serialize_runtime_info(const RuntimeInfo& info) {
    Json j = Json::object();
    j.set("port", static_cast<unsigned>(info.port));
    j.set("token", info.token);
    j.set("pid", static_cast<unsigned>(info.pid));
    j.set("version", info.version);
    return j.dump();
}

std::optional<RuntimeInfo> parse_runtime_info(std::string_view text, std::string* error) {
    auto fail = [&](std::string why) {
        if (error) *error = std::move(why);
        return std::optional<RuntimeInfo>();
    };
    std::string               why;
    const std::optional<Json> j = Json::parse(text, &why);
    if (!j || !j->is_object()) return fail(why.empty() ? "not a JSON object" : why);
    const double port = (*j)["port"].as_number(-1);
    const double pid  = (*j)["pid"].as_number(-1);
    if (port < 1 || port > 65535 || port != std::floor(port)) return fail("no valid port");
    if (pid < 1 || pid > 4294967295.0 || pid != std::floor(pid)) return fail("no valid pid");
    const std::string& token = (*j)["token"].as_string();
    if (token.empty()) return fail("no token");
    return RuntimeInfo{static_cast<u16>(port), token, static_cast<u32>(pid), (*j)["version"].as_string()};
}

bool remove_runtime_file_if_ours(const std::filesystem::path& file, u32 pid, std::string_view token, bool mutant_skip_owner_check) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return false;
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    const std::optional<RuntimeInfo> info = parse_runtime_info(text);
    if (!mutant_skip_owner_check && (!info || info->pid != pid || info->token != token)) return false;
    std::error_code ignored;
    return std::filesystem::remove(file, ignored);
}

namespace {

class Shim {
public:
    Shim(std::ostream& out, const ShimOptions& options) : out_(out), opt_(options) {}

    void write(std::string_view line) {
        std::lock_guard lock(out_mutex_);
        out_ << line << '\n';
        out_.flush();
    }

    void handle(const std::string& line) {
        std::string               why;
        const std::optional<Json> msg = Json::parse(line, &why);
        if (!msg || !msg->is_object()) return write(rpc_error_text("null", kParseError, "Parse error: " + why));
        const Json*        id         = msg->find("id");
        const std::string& method     = (*msg)["method"].as_string();
        const bool         is_request = id != nullptr && !method.empty();
        const std::string  id_json    = id ? id->dump() : "null";
        auto refuse = [&](std::string_view text) {
            if (is_request) write(rpc_error_text(id_json, kServerError, text));
        };
        const bool initializing = method == "initialize";

        std::shared_ptr<Transport> transport;
        TransportRequest           rq{"POST", line, {}, {}};
        {
            std::lock_guard lock(state_mutex_);
            if (initializing || !transport_) {
                end_session();
                transport_ = discover(why);
            }
            transport     = transport_;
            rq.session_id = session_;
            rq.protocol_version = protocol_;
        }
        if (!transport) return refuse(why);

        auto forward = [&](Transport& t) { return t.send(rq, [&](std::string_view m) { write(m); }); };
        TransportReply reply = forward(*transport);
        if (!initializing && !opt_.mutant_no_resume && (reply.status == 401 || reply.status == 404 || (reply.status == 0 && !init_line_.empty()))) {
            // The editor restarted its server (a new token, maybe a new port) or no longer knows this session: open a
            // new one the way the client opened the first, so the client never has to reconnect.
            const bool may_have_run = reply.status == 0 && reply.delivered;
            std::shared_ptr<Transport> fresh = resume(rq.session_id, why);
            if (!fresh) return refuse(why);
            if (may_have_run)
                return refuse("EchoConstruct stopped answering during this call (it may have restarted). The session is restored; check whether the call ran before repeating it.");
            {
                std::lock_guard lock(state_mutex_);
                rq.session_id       = session_;
                rq.protocol_version = protocol_;
            }
            transport = fresh;
            reply     = forward(*fresh);
        } else if (reply.status == 401 || reply.status == 0) {
            // The editor may have turned the server off and on (a new token, maybe a new port): read the file again.
            std::shared_ptr<Transport> fresh;
            {
                std::lock_guard lock(state_mutex_);
                transport_ = fresh = discover(why);
                if (!initializing) session_.clear();
            }
            if (!fresh) return refuse(why);
            if (!initializing)
                return refuse(reply.status == 0 ? std::string(kNoEditorMessage) : "EchoConstruct restarted its agent server; reconnect the MCP client.");
            reply = forward(*fresh);
            if (reply.status == 401) return refuse("EchoConstruct refused the token in its runtime file. Turn Settings > Agents off and on, then reconnect.");
            if (reply.status == 0) return refuse(std::string(kNoEditorMessage) + " (" + reply.error + ")");
            transport = fresh;
        }
        if (initializing && !reply.session_id.empty()) {
            std::lock_guard lock(state_mutex_);
            session_   = reply.session_id;
            init_line_ = line;
            if (const std::optional<Json> r = Json::parse(reply.body)) protocol_ = (*r)["result"]["protocolVersion"].as_string();
            listen(transport);
        }
        if (!reply.body.empty()) write(reply.body);
        else if (is_request) refuse("EchoConstruct answered HTTP " + std::to_string(reply.status));
    }

    void finish() {
        {
            std::lock_guard lock(state_mutex_);
            end_session();
        }
        for (std::thread& t : listeners_) t.join();
    }

private:
    // state_mutex_ held.
    void listen(const std::shared_ptr<Transport>& transport) {
        if (!opt_.listen) return;
        listeners_.emplace_back([this, transport, session = session_, protocol = protocol_] {
            transport->send({"GET", {}, session, protocol}, [this](std::string_view m) { write(m); });
        });
    }

    // Replays the client's initialize on whatever server the runtime file names now. Calls that failed on the same
    // old session share the first one's new session.
    std::shared_ptr<Transport> resume(const std::string& failed_session, std::string& why) {
        std::lock_guard lock(state_mutex_);
        if (transport_ && !session_.empty() && session_ != failed_session) return transport_;
        session_.clear();
        protocol_.clear();
        transport_ = discover(why);
        if (!transport_) return nullptr;
        const TransportReply      init = transport_->send({"POST", init_line_, {}, {}}, {});
        const std::optional<Json> r    = Json::parse(init.body);
        if (init.status / 100 != 2 || init.session_id.empty() || !r || !(*r)["result"].is_object()) {
            why = init.status == 401 ? "EchoConstruct refused the token in its runtime file. Turn Settings > Agents off and on, then reconnect."
                                     : std::string(kNoEditorMessage);
            transport_.reset();
            return nullptr;
        }
        session_  = init.session_id;
        protocol_ = (*r)["result"]["protocolVersion"].as_string();
        transport_->send({"POST", R"({"jsonrpc":"2.0","method":"notifications/initialized"})", session_, protocol_}, {});
        listen(transport_);
        return transport_;
    }

    // state_mutex_ held. Deleting the session also ends its event stream, so its listener thread returns.
    void end_session() {
        if (transport_ && !session_.empty()) transport_->send({"DELETE", {}, session_, protocol_}, {});
        session_.clear();
        protocol_.clear();
    }

    std::shared_ptr<Transport> discover(std::string& why) {
        std::ifstream file(opt_.runtime_file, std::ios::binary);
        if (!file) {
            why = std::string(kNoEditorMessage) + " (EchoConstruct has not written its runtime file.)";
            return nullptr;
        }
        const std::string                text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        std::string                      bad;
        const std::optional<RuntimeInfo> info = parse_runtime_info(text, &bad);
        if (!info) {
            why = std::string(kNoEditorMessage) + " (The runtime file is unreadable: " + bad + ".)";
            return nullptr;
        }
        if (!opt_.mutant_skip_pid_check && opt_.process_alive && !opt_.process_alive(info->pid)) {
            why = std::string(kNoEditorMessage) + " (The runtime file is stale: the editor that wrote it is gone.)";
            return nullptr;
        }
        const u16 port = opt_.mutant_default_port ? Server::Options{}.port : info->port;
        return std::shared_ptr<Transport>(opt_.connect(port, info->token));
    }

    std::ostream&              out_;
    const ShimOptions&         opt_;
    std::mutex                 out_mutex_;
    std::mutex                 state_mutex_;
    std::shared_ptr<Transport> transport_;
    std::string                session_, protocol_;
    std::string                init_line_;   // the client's initialize, replayed to open a new session
    std::vector<std::thread>   listeners_;
};

}  // namespace

int run_stdio_shim(std::istream& in, std::ostream& out, const ShimOptions& options) {
    Shim                           shim(out, options);
    std::vector<std::future<void>> running;
    std::string                    line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find_first_not_of(" \t") == std::string::npos) continue;
        std::erase_if(running, [](const std::future<void>& f) { return f.wait_for(std::chrono::seconds(0)) == std::future_status::ready; });
        // initialize and notifications go in order; requests run concurrently so a cancel can overtake its call.
        const bool in_order = line.find(R"("initialize")") != std::string::npos || line.find(R"("id")") == std::string::npos;
        if (in_order) shim.handle(line);
        else running.push_back(std::async(std::launch::async, [&shim, line] { shim.handle(line); }));
    }
    for (std::future<void>& f : running) f.wait();
    shim.finish();
    return 0;
}

}  // namespace echo::mcp
