#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include "http_server.hpp"

#include <algorithm>
#include <charconv>
#include <mutex>
#include <thread>

namespace echo::mcp {
namespace {

constexpr std::size_t kMaxHeadBytes   = 16 * 1024;
constexpr std::size_t kMaxConnections = 32;
constexpr std::size_t kMaxDrainBytes  = 4u << 20;
constexpr std::size_t kMaxStreamBacklog = 8u << 20;   // an event stream whose reader stopped reading is cut off

const char* reason(int status) {
    switch (status) {
    case 200: return "OK";
    case 202: return "Accepted";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 411: return "Length Required";
    case 413: return "Payload Too Large";
    case 431: return "Request Header Fields Too Large";
    case 503: return "Service Unavailable";
    default: return "Error";
    }
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

void set_nonblocking(SOCKET s) {
    u_long on = 1;
    ioctlsocket(s, FIONBIO, &on);
}

struct Connection {
    u64         id{};
    SOCKET      sock{INVALID_SOCKET};
    std::string in, out;
    std::size_t out_sent{};
    bool        awaiting{};      // a request is being served; no further request is parsed until it is answered
    bool        close_after{};   // close once `out` is written
    bool        streaming{};     // answering with an event stream: the head is out, the chunks follow
    bool        draining{};      // response sent and send side shut; discarding input until the peer closes
    std::size_t drained{};
    bool        dead{};
};

}  // namespace

std::string_view HttpRequest::header(std::string_view lower_name) const {
    for (const auto& [name, value] : headers)
        if (name == lower_name) return value;
    return {};
}

struct HttpServer::Impl {
    SOCKET                             listener{INVALID_SOCKET};
    SOCKET                             wake{INVALID_SOCKET};
    sockaddr_in                        wake_addr{};
    u16                                bound_port{};
    bool                               wsa_started{};
    Handler                            handler;
    std::thread                        thread;
    std::atomic<bool>                  stopping{false};
    std::mutex                         posted_mutex;
    std::vector<std::function<void()>> posted;
    std::vector<std::unique_ptr<Connection>> connections;
    u64                                next_id{1};

    Connection* find(u64 id) {
        for (auto& c : connections)
            if (c->id == id && !c->dead) return c.get();
        return nullptr;
    }

    void close(Connection& c) {
        if (c.sock != INVALID_SOCKET) closesocket(c.sock);
        c.sock = INVALID_SOCKET;
        c.dead = true;
    }

    void flush(Connection& c) {
        while (c.out_sent < c.out.size()) {
            const int chunk = static_cast<int>(std::min<std::size_t>(c.out.size() - c.out_sent, 1 << 20));
            const int sent  = send(c.sock, c.out.data() + c.out_sent, chunk, 0);
            if (sent == SOCKET_ERROR) {
                if (WSAGetLastError() != WSAEWOULDBLOCK) close(c);
                return;
            }
            c.out_sent += static_cast<std::size_t>(sent);
        }
        c.out.clear();
        c.out_sent = 0;
        if (c.close_after && !c.draining && !c.streaming) {
            // Closing with unread request bytes (a refused 1 MB body) sends a reset that can destroy the response
            // before the client reads it, so shut the send side and drain until the peer closes.
            shutdown(c.sock, SD_SEND);
            c.draining = true;
            c.in.clear();
        }
    }

    void write(Connection& c, const HttpResponse& r) {
        std::string& o = c.out;
        o += "HTTP/1.1 " + std::to_string(r.status) + " " + reason(r.status) + "\r\n";
        if (!r.body.empty()) o += "Content-Type: " + r.content_type + "\r\n";
        o += "Content-Length: " + std::to_string(r.body.size()) + "\r\n";
        for (const auto& [name, value] : r.headers) o += name + ": " + value + "\r\n";
        if (c.close_after) o += "Connection: close\r\n";
        o += "\r\n";
        o += r.body;
        c.awaiting = false;
        flush(c);
    }

    void begin_stream(Connection& c) {
        std::string& o = c.out;
        o += "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nTransfer-Encoding: chunked\r\n";
        if (c.close_after) o += "Connection: close\r\n";
        o += "\r\n";
        c.streaming = true;
        flush(c);
    }

    void send_chunk(Connection& c, std::string_view data) {
        char size[17];
        const auto [end, ec] = std::to_chars(size, size + sizeof size, data.size(), 16);
        c.out.append(size, end);
        c.out += "\r\n";
        c.out += data;
        c.out += "\r\n";
        if (c.out.size() - c.out_sent > kMaxStreamBacklog) return close(c);
        flush(c);
    }

    void refuse(Connection& c, int status) {
        c.close_after = true;
        write(c, HttpResponse{status, {}, {}, {}});
    }

    // Serves every complete request in `in`, one at a time.
    void parse(Connection& c) {
        while (!c.dead && !c.awaiting && !c.close_after) {
            const std::size_t head_end = c.in.find("\r\n\r\n");
            if (head_end == std::string::npos) {
                if (c.in.size() > kMaxHeadBytes) refuse(c, 431);
                return;
            }
            HttpRequest      req;
            std::string_view head(c.in.data(), head_end);
            std::size_t      line_end = head.find("\r\n");
            const std::string_view request_line = head.substr(0, line_end);
            const std::size_t sp1 = request_line.find(' ');
            const std::size_t sp2 = request_line.rfind(' ');
            if (sp1 == std::string_view::npos || sp2 == sp1) return refuse(c, 400);
            req.method = std::string(request_line.substr(0, sp1));
            req.target = std::string(request_line.substr(sp1 + 1, sp2 - sp1 - 1));
            const bool http10 = request_line.substr(sp2 + 1) == "HTTP/1.0";
            while (line_end != std::string_view::npos && line_end < head.size()) {
                const std::size_t start = line_end + 2;
                line_end = head.find("\r\n", start);
                const std::string_view line = head.substr(start, line_end == std::string_view::npos ? std::string_view::npos : line_end - start);
                const std::size_t colon = line.find(':');
                if (colon == std::string_view::npos) return refuse(c, 400);
                req.headers.emplace_back(lower(trim(line.substr(0, colon))), std::string(trim(line.substr(colon + 1))));
            }
            if (!req.header("transfer-encoding").empty()) return refuse(c, 411);
            std::size_t            length = 0;
            const std::string_view length_text = req.header("content-length");
            if (!length_text.empty()) {
                const auto [end, ec] = std::from_chars(length_text.data(), length_text.data() + length_text.size(), length);
                if (ec != std::errc{} || end != length_text.data() + length_text.size()) return refuse(c, 400);
            }
            if (length > kMaxRequestBytes) return refuse(c, 413);
            const std::size_t body_start = head_end + 4;
            if (c.in.size() < body_start + length) return;
            req.body = c.in.substr(body_start, length);
            c.in.erase(0, body_start + length);
            c.close_after = http10 || lower(req.header("connection")) == "close";
            c.awaiting = true;
            if (std::optional<HttpResponse> now = handler(c.id, req)) write(c, *now);
        }
    }

    void read(Connection& c) {
        char buf[64 * 1024];
        if (c.draining) {
            for (;;) {
                const int got = recv(c.sock, buf, sizeof buf, 0);
                if (got == 0 || (got == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK)) return close(c);
                if (got == SOCKET_ERROR) return;
                c.drained += static_cast<std::size_t>(got);
                if (c.drained > kMaxDrainBytes) return close(c);
            }
        }
        for (;;) {
            const int got = recv(c.sock, buf, sizeof buf, 0);
            if (got == 0) return close(c);
            if (got == SOCKET_ERROR) {
                if (WSAGetLastError() != WSAEWOULDBLOCK) close(c);
                break;
            }
            c.in.append(buf, static_cast<std::size_t>(got));
            if (c.in.size() > kMaxRequestBytes + kMaxHeadBytes) break;
        }
        parse(c);
        // A peer streaming past the limit while its request is served is cut off rather than buffered.
        if (!c.dead && c.in.size() > kMaxRequestBytes + kMaxHeadBytes) close(c);
    }

    void accept_all() {
        for (;;) {
            const SOCKET s = accept(listener, nullptr, nullptr);
            if (s == INVALID_SOCKET) return;
            if (connections.size() >= kMaxConnections) {
                closesocket(s);
                continue;
            }
            set_nonblocking(s);
            BOOL nodelay = TRUE;
            setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof nodelay);
            auto c  = std::make_unique<Connection>();
            c->id   = next_id++;
            c->sock = s;
            connections.push_back(std::move(c));
        }
    }

    void run_posted() {
        char drain[64];
        while (recv(wake, drain, sizeof drain, 0) > 0) {}
        std::vector<std::function<void()>> tasks;
        {
            std::lock_guard lock(posted_mutex);
            tasks.swap(posted);
        }
        for (auto& task : tasks) task();
    }

    void loop() {
        std::vector<WSAPOLLFD> fds;
        while (!stopping.load()) {
            fds.clear();
            fds.push_back({listener, POLLRDNORM, 0});
            fds.push_back({wake, POLLRDNORM, 0});
            for (auto& c : connections) {
                SHORT events = 0;
                if (!c->awaiting || c->streaming) events |= POLLRDNORM;   // a stream's reader may hang up
                if (!c->out.empty()) events |= POLLWRNORM;
                fds.push_back({c->sock, events, 0});
            }
            // No timeout: an idle server sleeps here until a client or a finished call wakes it.
            if (WSAPoll(fds.data(), static_cast<ULONG>(fds.size()), -1) == SOCKET_ERROR) break;
            if (fds[1].revents) run_posted();
            if (fds[0].revents & POLLRDNORM) accept_all();
            for (std::size_t i = 2; i < fds.size(); ++i) {
                Connection& c = *connections[i - 2];
                if (c.dead) continue;
                const SHORT re = fds[i].revents;
                if (re & (POLLRDNORM | POLLHUP)) read(c);
                if (!c.dead && (re & POLLWRNORM)) flush(c);
                if (!c.dead && (re & (POLLERR | POLLNVAL))) close(c);
            }
            // Requests that arrived while an earlier one was being served; parsed here, never from respond(),
            // so a handler is never re-entered from inside another response.
            for (auto& c : connections)
                if (!c->dead && !c->awaiting && !c->in.empty()) parse(*c);
            std::erase_if(connections, [](const auto& c) { return c->dead; });
        }
    }
};

HttpServer::HttpServer() : impl_(std::make_unique<Impl>()) {}
HttpServer::~HttpServer() { stop(); }

u16 HttpServer::port() const { return impl_->bound_port; }

bool HttpServer::start(u16 port, Handler handler, std::string& error) {
    Impl& m = *impl_;
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        error = "Winsock did not start";
        return false;
    }
    m.wsa_started = true;
    m.handler     = std::move(handler);

    auto fail = [&](const char* what) {
        error = std::string(what) + " (WSA error " + std::to_string(WSAGetLastError()) + ")";
        stop();
        return false;
    };
    m.listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (m.listener == INVALID_SOCKET) return fail("could not create the listening socket");
    BOOL exclusive = TRUE;   // no other process can bind the same port and read the token-bearing requests
    setsockopt(m.listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof exclusive);
    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = htons(port);
    if (bind(m.listener, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) == SOCKET_ERROR) {
        if (port == 0) return fail("could not bind 127.0.0.1");
        addr.sin_port = 0;
        if (bind(m.listener, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) == SOCKET_ERROR)
            return fail("could not bind 127.0.0.1");
    }
    if (listen(m.listener, SOMAXCONN) == SOCKET_ERROR) return fail("could not listen");
    int len = sizeof addr;
    getsockname(m.listener, reinterpret_cast<sockaddr*>(&addr), &len);
    m.bound_port = ntohs(addr.sin_port);
    set_nonblocking(m.listener);

    m.wake = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (m.wake == INVALID_SOCKET) return fail("could not create the wake socket");
    m.wake_addr.sin_family      = AF_INET;
    m.wake_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(m.wake, reinterpret_cast<const sockaddr*>(&m.wake_addr), sizeof m.wake_addr) == SOCKET_ERROR)
        return fail("could not bind the wake socket");
    len = sizeof m.wake_addr;
    getsockname(m.wake, reinterpret_cast<sockaddr*>(&m.wake_addr), &len);
    set_nonblocking(m.wake);

    m.thread = std::thread([&m] { m.loop(); });
    return true;
}

void HttpServer::post(std::function<void()> task) {
    Impl& m = *impl_;
    {
        std::lock_guard lock(m.posted_mutex);
        m.posted.push_back(std::move(task));
    }
    if (m.wake != INVALID_SOCKET)
        sendto(m.wake, "w", 1, 0, reinterpret_cast<const sockaddr*>(&m.wake_addr), sizeof m.wake_addr);
}

void HttpServer::respond(u64 connection, HttpResponse response) {
    Connection* c = impl_->find(connection);
    if (!c || !c->awaiting) return;
    impl_->write(*c, response);
}

void HttpServer::begin_stream(u64 connection) {
    Connection* c = impl_->find(connection);
    if (c && c->awaiting && !c->streaming) impl_->begin_stream(*c);
}

void HttpServer::send_event(u64 connection, std::string_view message) {
    Connection* c = impl_->find(connection);
    if (!c || !c->streaming) return;
    std::string event = "event: message\ndata: ";
    event += message;
    event += "\n\n";
    impl_->send_chunk(*c, event);
}

void HttpServer::end_stream(u64 connection) {
    Connection* c = impl_->find(connection);
    if (!c || !c->streaming) return;
    c->streaming = false;
    c->awaiting  = false;
    impl_->send_chunk(*c, {});
}

bool HttpServer::alive(u64 connection) { return impl_->find(connection) != nullptr; }

void HttpServer::stop() {
    Impl& m = *impl_;
    if (m.thread.joinable()) {
        m.stopping.store(true);
        post([] {});
        m.thread.join();
    }
    for (auto& c : m.connections) m.close(*c);
    m.connections.clear();
    if (m.listener != INVALID_SOCKET) closesocket(m.listener);
    if (m.wake != INVALID_SOCKET) closesocket(m.wake);
    m.listener = m.wake = INVALID_SOCKET;
    {
        std::lock_guard lock(m.posted_mutex);
        m.posted.clear();
    }
    if (m.wsa_started) WSACleanup();
    m.wsa_started = false;
}

}  // namespace echo::mcp
