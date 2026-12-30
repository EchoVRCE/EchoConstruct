#include "nevr_internal.hpp"

#include <windows.h>
#include <wininet.h>

#include <cstdlib>

#include <echo/foundation/primitives.hpp>

#pragma comment(lib, "wininet")

namespace echo::nevr {

namespace {

thread_local FetchProgress* t_progress = nullptr;

struct InetHandle {
    HINTERNET h = nullptr;
    explicit InetHandle(HINTERNET handle) : h(handle) {}
    ~InetHandle() { if (h) InternetCloseHandle(h); }
    InetHandle(const InetHandle&) = delete;
    InetHandle& operator=(const InetHandle&) = delete;
};

Result<HttpResponse> http_fail(std::string_view url, std::string why) {
    return fail<HttpResponse>("NEVR.HTTP", "Cannot download " + std::string(url) + ": " + why, std::string(url));
}

std::string query_header(HINTERNET request, DWORD which) {
    wchar_t buf[512];
    DWORD size = sizeof buf;
    if (!HttpQueryInfoW(request, which, buf, &size, nullptr)) return {};
    std::wstring_view w(buf, size / sizeof(wchar_t));
    std::string out;
    for (wchar_t c : w) {
        if (c < 0x20 || c > 0x7e) return {};
        out.push_back(static_cast<char>(c));
    }
    return out;
}

}  // namespace

ScopedFetchProgress::ScopedFetchProgress(FetchProgress& progress) : previous_(t_progress) { t_progress = &progress; }
ScopedFetchProgress::~ScopedFetchProgress() { t_progress = previous_; }

Result<HttpResponse> wininet_fetch(std::string_view url, std::uint64_t max_bytes, bool follow_redirects,
                                   std::string_view if_none_match) {
    char* no_network = nullptr;
    std::size_t len = 0;
    if (_dupenv_s(&no_network, &len, std::string(kNoNetworkEnvVar).c_str()) == 0 && no_network) {
        std::free(no_network);
        return http_fail(url, "network access is disabled for tests");
    }
    if (url.substr(0, 8) != "https://") return http_fail(url, "only https is allowed");

    InetHandle session(InternetOpenW(L"EchoConstruct", INTERNET_OPEN_TYPE_PRECONFIG, nullptr, nullptr, 0));
    if (!session.h) return http_fail(url, "WinInet is unavailable (" + std::to_string(GetLastError()) + ")");
    DWORD timeout_ms = 20000;
    InternetSetOptionW(session.h, INTERNET_OPTION_CONNECT_TIMEOUT, &timeout_ms, sizeof timeout_ms);
    InternetSetOptionW(session.h, INTERNET_OPTION_RECEIVE_TIMEOUT, &timeout_ms, sizeof timeout_ms);

    std::wstring headers = L"Accept: */*\r\n";
    if (url.find("api.github.com") != std::string_view::npos) {
        headers = L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n";
    }
    if (!if_none_match.empty()) headers += L"If-None-Match: " + utf16_from_utf8(if_none_match) + L"\r\n";
    DWORD flags = INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE | INTERNET_FLAG_NO_COOKIES | INTERNET_FLAG_NO_UI
                | INTERNET_FLAG_SECURE | INTERNET_FLAG_KEEP_CONNECTION;
    if (!follow_redirects) flags |= INTERNET_FLAG_NO_AUTO_REDIRECT;
    const std::wstring wide_url = utf16_from_utf8(url);
    InetHandle request(InternetOpenUrlW(session.h, wide_url.c_str(), headers.c_str(), static_cast<DWORD>(headers.size()), flags, 0));
    if (!request.h) return http_fail(url, "the request failed (WinInet " + std::to_string(GetLastError()) + ")");

    HttpResponse response;
    DWORD status = 0, status_size = sizeof status;
    if (!HttpQueryInfoW(request.h, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &status, &status_size, nullptr)) {
        return http_fail(url, "no HTTP status");
    }
    response.status = static_cast<int>(status);
    response.etag = query_header(request.h, HTTP_QUERY_ETAG);
    if (status != 200) return response;

    std::uint8_t chunk[64 * 1024];
    while (true) {
        if (t_progress && t_progress->cancel) return http_fail(url, "cancelled");
        DWORD read = 0;
        if (!InternetReadFile(request.h, chunk, sizeof chunk, &read)) {
            return http_fail(url, "the transfer broke off (WinInet " + std::to_string(GetLastError()) + ")");
        }
        if (read == 0) break;
        if (response.body.size() + read > max_bytes) return http_fail(url, "the server sent more than " + std::to_string(max_bytes) + " bytes");
        response.body.insert(response.body.end(), chunk, chunk + read);
        if (t_progress) t_progress->done = response.body.size();
    }
    return response;
}

}  // namespace echo::nevr
