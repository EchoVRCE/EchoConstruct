#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <sddl.h>

#include <echo/mcp/frame_wait.hpp>
#include <echo/mcp/platform.hpp>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <vector>

namespace echo::mcp {
namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

// Splits a text/event-stream into events and routes each data payload: notifications and server requests to
// `on_message`, the response to `body`.
class EventReader {
public:
    EventReader(const std::function<void(std::string_view)>& on_message, std::string& body) : on_message_(on_message), body_(body) {}

    void feed(std::string_view bytes) {
        for (char c : bytes)
            if (c != '\r') pending_.push_back(c);
        for (std::size_t end; (end = pending_.find("\n\n")) != std::string::npos;) {
            dispatch(std::string_view(pending_).substr(0, end));
            pending_.erase(0, end + 2);
        }
    }

private:
    void dispatch(std::string_view event) {
        std::string data;
        while (!event.empty()) {
            const std::size_t eol  = event.find('\n');
            std::string_view  line = event.substr(0, eol);
            event = eol == std::string_view::npos ? std::string_view() : event.substr(eol + 1);
            if (!line.starts_with("data:")) continue;
            line.remove_prefix(5);
            if (line.starts_with(' ')) line.remove_prefix(1);
            if (!data.empty()) data.push_back('\n');
            data += line;
        }
        if (data.empty()) return;
        const std::optional<Json> message = Json::parse(data);
        if (message && message->find("method")) {
            if (on_message_) on_message_(data);
        } else {
            body_ = std::move(data);
        }
    }

    const std::function<void(std::string_view)>& on_message_;
    std::string&                                 body_;
    std::string                                  pending_;
};

class HttpTransport final : public Transport {
public:
    HttpTransport(u16 port, std::string token) : port_(port), token_(std::move(token)) {
        WSADATA wsa{};
        started_ = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    }
    ~HttpTransport() override {
        if (started_) WSACleanup();
    }

    TransportReply send(const TransportRequest& rq, const std::function<void(std::string_view)>& on_message) override {
        TransportReply out;
        const SOCKET   s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) {
            out.error = "no socket (WSA error " + std::to_string(WSAGetLastError()) + ")";
            return out;
        }
        sockaddr_in addr{};
        addr.sin_family      = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port        = htons(port_);
        if (connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) == SOCKET_ERROR) {
            out.error = "nothing listens on the editor's port (WSA error " + std::to_string(WSAGetLastError()) + ")";
            closesocket(s);
            return out;
        }
        exchange(s, rq, on_message, out);
        closesocket(s);
        return out;
    }

private:
    void exchange(SOCKET s, const TransportRequest& rq, const std::function<void(std::string_view)>& on_message, TransportReply& out) const {
        std::string req = rq.method + " /mcp HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port_) + "\r\nAuthorization: Bearer " + token_ +
                          "\r\nAccept: application/json, text/event-stream\r\nConnection: close\r\n";
        if (!rq.session_id.empty()) req += "Mcp-Session-Id: " + rq.session_id + "\r\n";
        if (!rq.protocol_version.empty()) req += "MCP-Protocol-Version: " + rq.protocol_version + "\r\n";
        if (!rq.body.empty()) req += "Content-Type: application/json\r\n";
        req += "Content-Length: " + std::to_string(rq.body.size()) + "\r\n\r\n" + rq.body;
        for (std::size_t sent = 0; sent < req.size();) {
            const int n = ::send(s, req.data() + sent, static_cast<int>(std::min<std::size_t>(req.size() - sent, 1 << 20)), 0);
            if (n == SOCKET_ERROR) {
                out.error = "the editor closed the connection";
                return;
            }
            sent += static_cast<std::size_t>(n);
        }
        out.delivered = true;

        std::string in;
        auto more = [&] {
            char      buf[16 * 1024];
            const int got = recv(s, buf, sizeof buf, 0);
            if (got <= 0) return false;
            in.append(buf, static_cast<std::size_t>(got));
            return true;
        };
        std::size_t head_end;
        while ((head_end = in.find("\r\n\r\n")) == std::string::npos)
            if (!more()) {
                out.error = "the editor closed the connection before answering";
                return;
            }
        const std::string raw_head = in.substr(0, head_end);
        const std::string head     = lower(raw_head);
        in.erase(0, head_end + 4);
        const std::size_t sp = head.find(' ');
        int               status = 0;
        if (sp != std::string::npos) std::from_chars(head.data() + sp + 1, head.data() + head.size(), status);
        if (status == 0) {
            out.error = "an unreadable HTTP reply";
            return;
        }
        auto header = [&](std::string_view name) -> std::string {
            const std::string key = "\r\n" + std::string(name) + ":";
            const std::size_t at  = head.find(key);
            if (at == std::string::npos) return {};
            const std::size_t start = head.find_first_not_of(' ', at + key.size());
            return raw_head.substr(start, head.find("\r\n", start) - start);
        };
        out.status         = status;
        out.session_id     = header("mcp-session-id");
        const bool stream  = lower(header("content-type")).starts_with("text/event-stream");
        const bool chunked = lower(header("transfer-encoding")) == "chunked";
        std::string body;
        EventReader events(on_message, out.body);

        if (chunked) {
            std::size_t pos = 0;
            for (;;) {
                std::size_t eol;
                while ((eol = in.find("\r\n", pos)) == std::string::npos)
                    if (!more()) return;
                std::size_t size = 0;
                std::from_chars(in.data() + pos, in.data() + eol, size, 16);
                if (size == 0) break;
                while (in.size() < eol + 2 + size + 2)
                    if (!more()) return;
                const std::string_view data(in.data() + eol + 2, size);
                if (stream) events.feed(data);
                else body.append(data);
                pos = eol + 2 + size + 2;
                if (pos > (1u << 16)) {
                    in.erase(0, pos);
                    pos = 0;
                }
            }
        } else {
            std::size_t length = std::string::npos;
            if (const std::string text = header("content-length"); !text.empty()) std::from_chars(text.data(), text.data() + text.size(), length);
            while (in.size() < length && more()) {}
            body = in.substr(0, length);
            if (stream) events.feed(body);
        }
        if (!stream) out.body = std::move(body);
    }

    u16         port_;
    std::string token_;
    bool        started_{};
};

}  // namespace

std::unique_ptr<Transport> make_http_transport(u16 port, std::string token) { return std::make_unique<HttpTransport>(port, std::move(token)); }

bool write_private_file(const std::filesystem::path& path, std::string_view bytes, std::string& error) {
    auto fail = [&](const char* what) {
        error = std::string(what) + " (error " + std::to_string(GetLastError()) + ")";
        return false;
    };
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return fail("could not read the process token");
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<BYTE> user(size);
    const BOOL        got_user = GetTokenInformation(token, TokenUser, user.data(), size, &size);
    CloseHandle(token);
    LPWSTR sid = nullptr;
    if (!got_user || !ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid, &sid)) return fail("could not read the user's SID");
    // Protected DACL with one entry: full access for this user, nothing inherited from the folder.
    const std::wstring   sddl = L"D:P(A;;FA;;;" + std::wstring(sid) + L")";
    LocalFree(sid);
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr)) return fail("could not build the file ACL");
    SECURITY_ATTRIBUTES attributes{sizeof attributes, descriptor, FALSE};

    std::filesystem::path temp = path;
    temp += L".tmp";
    DeleteFileW(temp.c_str());   // CREATE_NEW applies the ACL; an existing file would keep its own
    const HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, &attributes, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    LocalFree(descriptor);
    if (file == INVALID_HANDLE_VALUE) return fail("could not create the runtime file");
    DWORD      written = 0;
    const BOOL wrote   = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) && written == bytes.size();
    CloseHandle(file);
    if (!wrote || !MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        const bool ok = fail("could not write the runtime file");
        DeleteFileW(temp.c_str());
        return ok;
    }
    return true;
}

bool process_alive(u32 pid) {
    const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    // Access denied means the process exists under another account or elevation; the token check decides then.
    if (!process) return GetLastError() == ERROR_ACCESS_DENIED;
    DWORD      code  = 0;
    const bool alive = GetExitCodeProcess(process, &code) && code == STILL_ACTIVE;
    CloseHandle(process);
    return alive;
}

u32 current_process_id() { return GetCurrentProcessId(); }

namespace {
std::atomic<std::uint64_t> g_frames_begun{0};

DWORD wait_ms(std::chrono::steady_clock::duration remaining) {
    // Rounded up, so a wait never ends just short of `until` and spins on a 0 ms timeout.
    const auto ms = std::chrono::ceil<std::chrono::milliseconds>(remaining).count();
    return static_cast<DWORD>(std::min<long long>(ms, INFINITE - 1));
}
}  // namespace

FrameWait wait_frame_running_items(void* frame, void* work, std::chrono::steady_clock::time_point until,
                                   const std::function<bool()>& run_one, FrameWaitOptions options) {
    FrameWait out;
    HANDLE    handles[2];
    DWORD     count = 0;
    if (frame) handles[count++] = frame;   // index 0 wins a tie, so the frame always comes first
    const DWORD work_index = count;
    if (work && options.run_items) handles[count++] = work;
    for (;;) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= until) {
            if (!frame) g_frames_begun.fetch_add(1, std::memory_order_relaxed);
            return out;
        }
        DWORD r = WAIT_TIMEOUT;
        if (count == 0) SleepEx(wait_ms(until - now), TRUE);
        else r = WaitForMultipleObjectsEx(count, handles, FALSE, wait_ms(until - now), TRUE);
        if (frame && r == WAIT_OBJECT_0) {
            out.frame_ready = true;
            g_frames_begun.fetch_add(1, std::memory_order_relaxed);
            return out;
        }
        if (r == WAIT_OBJECT_0 + work_index && work_index < count) {
            for (;;) {
                if (frame && options.check_frame && WaitForSingleObject(frame, 0) == WAIT_OBJECT_0) {
                    out.frame_ready = true;
                    g_frames_begun.fetch_add(1, std::memory_order_relaxed);
                    return out;
                }
                if (std::chrono::steady_clock::now() >= until || !run_one()) break;
                ++out.items_run;
            }
            continue;
        }
        if (r != WAIT_TIMEOUT && r != WAIT_IO_COMPLETION) return out;   // a closed handle: the caller waits as before
    }
}

std::uint64_t frames_begun() noexcept { return g_frames_begun.load(std::memory_order_relaxed); }

}  // namespace echo::mcp
