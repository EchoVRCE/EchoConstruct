#include "evr_internal.hpp"

#include <windows.h>
#include <wininet.h>

#include <charconv>

#pragma comment(lib, "wininet")

namespace echo::evr::detail {

namespace {

struct InetHandle {
    HINTERNET h = nullptr;
    explicit InetHandle(HINTERNET handle) : h(handle) {}
    ~InetHandle() { if (h) InternetCloseHandle(h); }
    InetHandle(const InetHandle&) = delete;
    InetHandle& operator=(const InetHandle&) = delete;
};

// GitHub's storage addresses carry a signed query of about 1 KB.
std::string header_text(HINTERNET request, DWORD which) {
    std::vector<wchar_t> buffer(8192);
    DWORD bytes = static_cast<DWORD>(buffer.size() * sizeof(wchar_t));
    if (!HttpQueryInfoW(request, which, buffer.data(), &bytes, nullptr)) return {};
    std::string out;
    for (std::size_t i = 0; i < bytes / sizeof(wchar_t); ++i) {
        if (buffer[i] <= 0x20 || buffer[i] > 0x7e) return {};
        out.push_back(static_cast<char>(buffer[i]));
    }
    return out;
}

HttpReply failed(Reason reason, std::string_view url, const char* step) {
    HttpReply reply;
    reply.problem = problem(reason, std::string(url), std::string(step) + ", WinInet " + std::to_string(GetLastError()));
    return reply;
}

}  // namespace

HttpReply wininet_get(std::string_view url, std::uint64_t max_bytes, Progress& progress) {
    if (GetEnvironmentVariableA(kNoNetworkVariable.data(), nullptr, 0) != 0) return failed(Reason::Offline, url, "off for tests");

    const InetHandle session(InternetOpenW(L"EchoConstruct", INTERNET_OPEN_TYPE_PRECONFIG, nullptr, nullptr, 0));
    if (!session.h) return failed(Reason::Offline, url, "open");
    DWORD timeout_ms = 20000;
    InternetSetOptionW(session.h, INTERNET_OPTION_CONNECT_TIMEOUT, &timeout_ms, sizeof timeout_ms);
    InternetSetOptionW(session.h, INTERNET_OPTION_RECEIVE_TIMEOUT, &timeout_ms, sizeof timeout_ms);

    constexpr DWORD kFlags = INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE | INTERNET_FLAG_NO_COOKIES | INTERNET_FLAG_NO_UI
                           | INTERNET_FLAG_SECURE | INTERNET_FLAG_NO_AUTO_REDIRECT;
    const InetHandle request(InternetOpenUrlW(session.h, utf16_from_utf8(url).c_str(), nullptr, 0, kFlags, 0));
    if (!request.h) return failed(Reason::Offline, url, "request");

    HttpReply reply;
    DWORD status = 0, status_size = sizeof status;
    if (!HttpQueryInfoW(request.h, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &status, &status_size, nullptr)) {
        return failed(Reason::Offline, url, "status");
    }
    reply.status = static_cast<int>(status);
    if (status >= 300 && status < 400) reply.location = header_text(request.h, HTTP_QUERY_LOCATION);
    if (status != 200) return reply;

    const std::string length = header_text(request.h, HTTP_QUERY_CONTENT_LENGTH);
    std::uint64_t announced = 0;
    if (std::from_chars(length.data(), length.data() + length.size(), announced).ec == std::errc{}) {
        if (announced > max_bytes) return failed(Reason::TooLarge, url, "announced size");
        reply.announced = announced;
    }

    // Enough for 50 KB/s; a server that only drips bytes does not hold the page forever.
    const ULONGLONG deadline = GetTickCount64() + 30'000 + max_bytes / 50;
    const std::uint64_t before = progress.done;
    std::vector<std::uint8_t> chunk(64 * 1024);
    for (;;) {
        if (progress.cancel) return failed(Reason::Cancelled, url, "cancelled");
        if (GetTickCount64() > deadline) return failed(Reason::CutOff, url, "too slow");
        DWORD read = 0;
        if (!InternetReadFile(request.h, chunk.data(), static_cast<DWORD>(chunk.size()), &read)) return failed(Reason::CutOff, url, "read");
        if (read == 0) return reply;
        if (reply.body.size() + read > max_bytes) return failed(Reason::TooLarge, url, "read");
        reply.body.insert(reply.body.end(), chunk.begin(), chunk.begin() + read);
        progress.done = before + reply.body.size();
    }
}

}  // namespace echo::evr::detail
