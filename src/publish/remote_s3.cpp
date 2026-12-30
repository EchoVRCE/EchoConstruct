#include <echo/publish/remote.hpp>

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <cstdlib>
#include <ctime>
#include <mutex>
#include <random>

#include <echo/foundation/work_counters.hpp>
#include <echo/publish/credentials.hpp>
#include <echo/publish/sigv4.hpp>

#include "publish_internal.hpp"

// The S3 client (CDN_UPLOAD_DESIGN §4.5, §4.7, §5.1): WinHTTP + SigV4, path-style or virtual-hosted, redirects never
// followed, every in-flight handle registered so abort_in_flight can unblock a worker stuck on a dead socket.
namespace echo::publish {
namespace {

constexpr std::string_view kEmptySha256 = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
constexpr std::size_t      kChunk = 1 << 20;
constexpr u64              kErrorBodyCap = 64 * 1024;
constexpr u64              kListBodyCap = 8 * 1024 * 1024;
constexpr int              kAttempts = 4;

struct Endpoint {
    bool        https = true;
    std::string host;   // lowercase; an IPv6 literal keeps its brackets
    u16         port = 443;
    bool        explicit_port = false;
};

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::wstring widen(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

template <class S>
void wipe(S& s) noexcept {
    SecureZeroMemory(s.data(), s.capacity() * sizeof(typename S::value_type));
}

template <class F>
struct OnExit {
    F f;
    ~OnExit() { f(); }
};

bool loopback(std::string_view host) { return host == "127.0.0.1" || host == "localhost" || host == "[::1]"; }

std::optional<Endpoint> parse_endpoint(std::string_view url, std::string& why) {
    Endpoint ep;
    const std::string scheme_lower = lower(url.substr(0, std::min<std::size_t>(url.size(), 8)));
    if (scheme_lower.starts_with("https://")) url.remove_prefix(8);
    else if (scheme_lower.starts_with("http://")) { url.remove_prefix(7); ep.https = false; ep.port = 80; }
    else { why = "The endpoint must start with https://."; return std::nullopt; }
    const std::size_t end = url.find_first_of("/?#");
    std::string_view  authority = url.substr(0, end), rest = end == std::string_view::npos ? std::string_view{} : url.substr(end);
    if (!rest.empty() && rest != "/") { why = "The endpoint must be just https://host (no path, query or fragment)."; return std::nullopt; }
    if (authority.find('@') != std::string_view::npos) {
        why = "The endpoint must not carry a name or password (nothing before an @).";
        return std::nullopt;
    }
    std::string_view host = authority, port;
    if (authority.starts_with('[')) {
        const std::size_t close = authority.find(']');
        if (close == std::string_view::npos) { why = "The endpoint's IPv6 address has no closing ]."; return std::nullopt; }
        host = authority.substr(0, close + 1);
        if (close + 1 < authority.size()) {
            if (authority[close + 1] != ':') { why = "The endpoint's host is malformed."; return std::nullopt; }
            port = authority.substr(close + 2);
        }
    } else if (const std::size_t colon = authority.rfind(':'); colon != std::string_view::npos) {
        host = authority.substr(0, colon);
        port = authority.substr(colon + 1);
    }
    ep.host = lower(host);
    const bool host_ok = !ep.host.empty() && (ep.host.front() == '[' ||
        std::all_of(ep.host.begin(), ep.host.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-'; }));
    if (!host_ok) { why = "The endpoint's host name is not valid."; return std::nullopt; }
    if (authority.find(':') != std::string_view::npos && (authority.front() != '[' || !port.empty())) {
        unsigned value = 0;
        if (port.empty() || port.size() > 5 || !std::all_of(port.begin(), port.end(), [](char c) { return c >= '0' && c <= '9'; }) ||
            (value = static_cast<unsigned>(std::stoul(std::string(port)))) == 0 || value > 65535) {
            why = "The endpoint's port must be a number from 1 to 65535.";
            return std::nullopt;
        }
        ep.port = static_cast<u16>(value);
        ep.explicit_port = true;
    }
    if (!ep.https && !loopback(ep.host)) {
        why = "Plain http:// is allowed only for this computer (127.0.0.1, localhost); use https://.";
        return std::nullopt;
    }
    return ep;
}

// One prefix segment or the channel: [a-z0-9_-]+ joined by single inner dots (Rev 2, m1).
bool valid_segment(std::string_view s) {
    if (s.empty()) return false;
    std::size_t part = 0;
    for (char c : s) {
        if (c == '.') {
            if (part == 0) return false;
            part = 0;
        } else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-') {
            ++part;
        } else {
            return false;
        }
    }
    return part > 0;
}

std::string normalized_prefix(std::string_view prefix) {
    std::string out(prefix);
    if (!out.empty() && out.back() != '/') out += '/';
    return out;
}

bool valid_prefix(std::string_view prefix) {
    const std::string p = normalized_prefix(prefix);
    for (std::size_t at = 0; at < p.size();) {
        const std::size_t slash = p.find('/', at);
        if (!valid_segment(std::string_view(p).substr(at, slash - at))) return false;
        at = slash + 1;
    }
    return true;
}

bool valid_bucket(std::string_view b) {
    if (b.size() < 3 || b.size() > 63 || !std::isalnum(static_cast<unsigned char>(b.front())) ||
        !std::isalnum(static_cast<unsigned char>(b.back())))
        return false;
    for (std::size_t i = 0; i < b.size(); ++i) {
        const char c = b[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-')) return false;
        if (i > 0 && c == '.' && (b[i - 1] == '.' || b[i - 1] == '-')) return false;
        if (i > 0 && c == '-' && b[i - 1] == '.') return false;
    }
    return true;
}

Status settings_error(std::string message) { return detail::fail_status("PUBLISH.REMOTE_SETTINGS", std::move(message)); }

std::string amz_date(std::chrono::seconds offset) {
    const std::time_t t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now() + offset);
    std::tm           utc{};
    gmtime_s(&utc, &t);
    char text[20];
    std::strftime(text, sizeof text, "%Y%m%dT%H%M%SZ", &utc);
    return text;
}

std::string xml_unescape(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') { out += s[i]; continue; }
        const std::size_t semi = s.find(';', i);
        if (semi == std::string_view::npos) { out += s[i]; continue; }
        const std::string_view entity = s.substr(i + 1, semi - i - 1);
        if (entity == "quot") out += '"';
        else if (entity == "amp") out += '&';
        else if (entity == "lt") out += '<';
        else if (entity == "gt") out += '>';
        else if (entity == "apos") out += '\'';
        else if (entity.starts_with('#')) {
            const bool  hex = entity.size() > 1 && (entity[1] == 'x' || entity[1] == 'X');
            const auto  digits = entity.substr(hex ? 2 : 1);
            unsigned long code = 0;
            if (digits.empty() || !std::all_of(digits.begin(), digits.end(), [&](char c) { return hex ? std::isxdigit(static_cast<unsigned char>(c)) != 0 : (c >= '0' && c <= '9'); })) {
                out += s[i];
                continue;
            }
            code = std::stoul(std::string(digits), nullptr, hex ? 16 : 10);
            if (code < 0x80) out += static_cast<char>(code);
            else if (code < 0x800) { out += static_cast<char>(0xC0 | (code >> 6)); out += static_cast<char>(0x80 | (code & 0x3F)); }
            else if (code < 0x10000) { out += static_cast<char>(0xE0 | (code >> 12)); out += static_cast<char>(0x80 | ((code >> 6) & 0x3F)); out += static_cast<char>(0x80 | (code & 0x3F)); }
            else { out += static_cast<char>(0xF0 | (code >> 18)); out += static_cast<char>(0x80 | ((code >> 12) & 0x3F)); out += static_cast<char>(0x80 | ((code >> 6) & 0x3F)); out += static_cast<char>(0x80 | (code & 0x3F)); }
        } else {
            out += s[i];
            continue;
        }
        i = semi;
    }
    return out;
}

// The text of the first <tag>...</tag> at or after `from`, raw (still escaped).
std::optional<std::string_view> xml_field(std::string_view xml, std::string_view tag, std::size_t from = 0) {
    const std::string open = "<" + std::string(tag) + ">", close = "</" + std::string(tag) + ">";
    const std::size_t a = xml.find(open, from);
    if (a == std::string_view::npos) return std::nullopt;
    const std::size_t b = xml.find(close, a + open.size());
    if (b == std::string_view::npos) return std::nullopt;
    return xml.substr(a + open.size(), b - a - open.size());
}

std::string unquoted(std::string etag) {
    if (etag.size() >= 2 && etag.front() == '"' && etag.back() == '"') etag = etag.substr(1, etag.size() - 2);
    return etag;
}

bool contains_ci(std::string_view text, std::string_view needle) { return lower(text).find(lower(needle)) != std::string::npos; }

enum class Failure : u8 { None, Network, Tls, Cancelled, LocalFile, Guard };

struct Response {
    DWORD                status = 0;
    std::string          etag, location, region, sse, sse_customer;
    u64                  content_length = 0;
    std::vector<u8>      body;
    bool                 too_big = false;
    std::string          code, message, argument;   // from an S3 error body (never StringToSign/CanonicalRequest)
};

struct Exchange {
    Failure  failure = Failure::None;
    DWORD    win_error = 0;
    Response response;
};

struct Request {
    std::string                                      method, object_key;   // object_key "" = the bucket itself
    std::vector<std::pair<std::string, std::string>> query, headers;       // raw; every header here is signed
    const Body*                                      body = nullptr;
    const Transfer*                                  transfer = nullptr;
    u64                                              cap = kErrorBodyCap;
};

class S3Remote final : public RemoteStore {
public:
    S3Remote(S3Settings settings, std::string channel, S3Credentials credentials, S3Hooks hooks, Endpoint endpoint)
        : settings_(std::move(settings)), credentials_(std::move(credentials)), hooks_(std::move(hooks)), endpoint_(std::move(endpoint)) {
        key_root_ = settings_.prefix + channel + "/";
        const bool auto_virtual = endpoint_.host.ends_with(".amazonaws.com") && settings_.bucket.find('.') == std::string::npos;
        virtual_host_ = settings_.addressing == S3Settings::Addressing::Virtual ||
                        (settings_.addressing == S3Settings::Addressing::Auto && auto_virtual);
        host_header_ = (virtual_host_ ? settings_.bucket + "." : std::string()) + endpoint_.host +
                       (endpoint_.explicit_port ? ":" + std::to_string(endpoint_.port) : std::string());
        std::string connect_host = hooks_.connect_to ? hooks_.connect_to->first : endpoint_.host;
        connect_port_ = hooks_.connect_to ? hooks_.connect_to->second : endpoint_.port;
        secure_ = !hooks_.connect_to && endpoint_.https;
        const bool direct = loopback(connect_host);
        if (connect_host.starts_with('[') && connect_host.ends_with(']')) connect_host = connect_host.substr(1, connect_host.size() - 2);
        connect_host_ = widen(connect_host);
        std::size_t offline = 0;   // set for a test copy: only this computer is reached
        if (!direct && getenv_s(&offline, nullptr, 0, "ECHO_NEVR_NO_NETWORK") == 0 && offline != 0) return;
        session_ = WinHttpOpen(L"EchoConstruct-cdn-upload/1", direct ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                               WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!session_ && !direct)
            session_ = WinHttpOpen(L"EchoConstruct-cdn-upload/1", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                                   WINHTTP_NO_PROXY_BYPASS, 0);
        if (session_) {
            WinHttpSetTimeouts(session_, 10000, 10000, 60000, 60000);
            // A signed request is never re-sent to another host (D11): 3xx comes back to us as REMOTE_REGION.
            if (!perf::mutant("upload-follow-redirects")) {
                DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
                WinHttpSetOption(session_, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof policy);
            }
        }
    }

    ~S3Remote() override {
        if (session_) WinHttpCloseHandle(session_);
    }

    bool ready() const { return session_ != nullptr; }

    std::string describe() const override {
        return "S3 bucket " + settings_.bucket + " at " + settings_.endpoint + " (prefix " + key_root_ + ")";
    }

    Result<std::optional<RemoteHead>> head(std::string_view key) override {
        Request req{"HEAD", key_root_ + std::string(key)};
        Exchange x = exchange(req);
        if (x.failure == Failure::None && x.response.status / 100 == 2)
            return std::optional<RemoteHead>(RemoteHead{x.response.content_length, unquoted(x.response.etag)});
        if (x.failure == Failure::None && x.response.status == 404) return std::optional<RemoteHead>();
        return error<std::optional<RemoteHead>>(x, key, Op::Read);
    }

    Result<std::optional<StoredObject>> get(std::string_view key, u64 cap) override {
        Request req{"GET", key_root_ + std::string(key)};
        req.cap = cap;
        Exchange x = exchange(req);
        if (x.failure == Failure::None && x.response.status / 100 == 2) {
            if (x.response.too_big)
                return fail<std::optional<StoredObject>>("PUBLISH.REMOTE_NETWORK", "The host sent more than " + std::to_string(cap) +
                                                             " bytes for " + std::string(key) + "; it isn't answering like S3.", key);
            return std::optional<StoredObject>(StoredObject{std::move(x.response.body), unquoted(x.response.etag)});
        }
        if (x.failure == Failure::None && x.response.status == 404 && x.response.code != "NoSuchBucket")
            return std::optional<StoredObject>();
        return error<std::optional<StoredObject>>(x, key, Op::Read);
    }

    Result<RemoteListing> list(std::string_view prefix, const std::optional<std::string>& after) override {
        Request req{"GET", ""};
        req.query = {{"list-type", "2"}, {"prefix", key_root_ + std::string(prefix)}, {"max-keys", "1000"}};
        if (after) req.query.emplace_back("continuation-token", *after);
        req.cap = kListBodyCap;
        Exchange x = exchange(req);
        if (x.failure != Failure::None || x.response.status / 100 != 2) return error<RemoteListing>(x, prefix, Op::List);
        if (x.response.too_big)
            return fail<RemoteListing>("PUBLISH.REMOTE_NETWORK", "The bucket listing was larger than expected; the host isn't answering like S3.", prefix);
        const std::string_view xml(reinterpret_cast<const char*>(x.response.body.data()), x.response.body.size());
        if (xml.find("<ListBucketResult") == std::string_view::npos)
            return fail<RemoteListing>("PUBLISH.REMOTE_NETWORK", "The host answered the bucket listing with something that isn't S3.", prefix);
        const bool unescape = !perf::mutant("list-no-unescape");
        RemoteListing listing;
        for (std::size_t at = xml.find("<Contents>"); at != std::string_view::npos; at = xml.find("<Contents>", at + 1)) {
            const std::size_t end = xml.find("</Contents>", at);
            if (end == std::string_view::npos) break;
            const std::string_view block = xml.substr(at, end - at);
            const auto key = xml_field(block, "Key");
            const auto size = xml_field(block, "Size");
            if (!key || !size) continue;
            std::string full = xml_unescape(*key);
            if (!full.starts_with(key_root_)) continue;
            ListedObject object;
            object.key = full.substr(key_root_.size());
            object.size = std::strtoull(std::string(*size).c_str(), nullptr, 10);
            if (const auto etag = xml_field(block, "ETag")) object.etag = unescape ? unquoted(xml_unescape(*etag)) : std::string(*etag);
            listing.objects.push_back(std::move(object));
        }
        const auto truncated = xml_field(xml, "IsTruncated");
        if (truncated && *truncated == "true") {
            const auto next = xml_field(xml, "NextContinuationToken");
            if (!next) return fail<RemoteListing>("PUBLISH.REMOTE_NETWORK", "The bucket listing was cut short without a continuation token.", prefix);
            listing.next = xml_unescape(*next);
        }
        return listing;
    }

    void abort_in_flight() noexcept override {
        if (perf::mutant("upload-no-abort")) return;
        std::lock_guard lock(mutex_);
        aborted_ = true;
        for (InFlight* f : in_flight_) close_locked(*f);
        wake_.notify_all();
    }

protected:
    Result<PutOutcome> do_put(std::string_view key, const Body& body, std::string_view content_type, std::string_view cache_control,
                              const PutCondition& condition, const Transfer& transfer) override {
        Request req{"PUT", key_root_ + std::string(key)};
        req.body = &body;
        req.transfer = &transfer;
        req.headers.emplace_back("content-type", std::string(content_type));
        if (!cache_control.empty()) req.headers.emplace_back("cache-control", std::string(cache_control));
        req.headers.emplace_back("content-md5", detail::base64_encode(body.md5));
        if (body.checksum_sha256) req.headers.emplace_back("x-amz-checksum-sha256", detail::base64_encode(*body.checksum_sha256));
        if (condition.kind == PutCondition::Kind::IfAbsent) req.headers.emplace_back("if-none-match", "*");
        if (condition.kind == PutCondition::Kind::IfMatch) req.headers.emplace_back("if-match", "\"" + condition.etag + "\"");

        Exchange x = exchange(req);
        PutOutcome out;
        if (x.failure != Failure::None) return error<PutOutcome>(x, key, Op::Write);
        const Response& r = x.response;
        if (r.status / 100 == 2) {
            out.stored = true;
            out.etag = unquoted(r.etag);
            out.server_side_encrypted = r.sse.starts_with("aws:kms") || !r.sse_customer.empty();
            return out;
        }
        if (r.status == 412 || (r.status == 409 && (r.code == "ConditionalRequestConflict" || r.code == "OperationAborted"))) {
            out.precondition_failed = true;
            return out;
        }
        if (r.code == "BadDigest" || r.code == "InvalidDigest" || r.code == "XAmzContentSHA256Mismatch") {
            out.checksum_rejected = true;
            return out;
        }
        const bool unsupported_shape = (r.status == 400 || r.status == 501) &&
                                       (r.code == "InvalidArgument" || r.code == "NotImplemented" || r.code == "InvalidRequest");
        const std::string named = r.argument + " " + r.message;
        if (unsupported_shape && body.checksum_sha256 && contains_ci(named, "x-amz-checksum")) {
            out.checksum_unsupported = true;
            return out;
        }
        if (unsupported_shape && condition.kind != PutCondition::Kind::None && contains_ci(named, "if-")) {
            out.condition_unsupported = true;
            return out;
        }
        // An undocumented digest refusal still reads as one, so the probe never mistakes it for "not validated".
        if (r.status == 400) {
            const std::string said = r.code + " " + r.message;
            for (std::string_view word : {"digest", "checksum", "md5", "sha256"})
                if (contains_ci(said, word)) {
                    out.checksum_rejected = true;
                    return out;
                }
        }
        return error<PutOutcome>(x, key, Op::Write);
    }

private:
    enum class Op : u8 { Read, List, Write };

    struct InFlight {
        HINTERNET connect = nullptr, request = nullptr;
        bool      closed = false;
    };

    void close_locked(InFlight& f) noexcept {
        if (f.closed) return;
        f.closed = true;
        if (f.request) WinHttpCloseHandle(f.request);
        if (f.connect) WinHttpCloseHandle(f.connect);
    }

    template <class T>
    Result<T> fail(std::string code, std::string message, std::string_view subject = {}) const {
        return detail::fail<T>(std::move(code), redacted(std::move(message)), redacted(std::string(subject)));
    }

    std::string redacted(std::string text) const {
        if (perf::mutant("upload-no-redact")) return text;
        return redact(text, credentials_);
    }

    bool cancelled(const Request& req) {
        std::lock_guard lock(mutex_);
        return aborted_ || (req.transfer && req.transfer->cancel && req.transfer->cancel->load());
    }

    // Retries 5xx, 408, 429 and network failures (§4.5): 4 attempts, 0.5/1/2 s apart with jitter, cut short by a cancel.
    Exchange exchange(const Request& req) {
        thread_local std::minstd_rand jitter(std::random_device{}());
        Exchange x;
        for (int attempt = 1;; ++attempt) {
            x = send_once(req);
            const DWORD s = x.response.status;
            const bool retry = x.failure == Failure::Network || (x.failure == Failure::None && (s >= 500 || s == 408 || s == 429));
            if (!retry || attempt == kAttempts) return x;
            const auto base = std::chrono::milliseconds(500 << (attempt - 1));
            const auto wait = base * 3 / 4 + std::chrono::milliseconds(jitter() % (static_cast<unsigned>(base.count()) / 2 + 1));
            const auto until = std::chrono::steady_clock::now() + wait;
            std::unique_lock lock(mutex_);
            while (std::chrono::steady_clock::now() < until && !aborted_ && !(req.transfer && req.transfer->cancel && req.transfer->cancel->load()))
                wake_.wait_for(lock, std::chrono::milliseconds(50));
            if (aborted_ || (req.transfer && req.transfer->cancel && req.transfer->cancel->load())) {
                x = Exchange{Failure::Cancelled, ERROR_WINHTTP_OPERATION_CANCELLED, {}};
                return x;
            }
        }
    }

    Exchange send_once(const Request& req) {
        Exchange x;
        const Body* body = req.body;
        const std::string payload_hash = body ? body->sha256_hex : std::string(kEmptySha256);
        std::string uri = virtual_host_ ? "/" : "/" + settings_.bucket;
        if (!req.object_key.empty()) uri += (virtual_host_ ? "" : "/") + sigv4_uri_encode(req.object_key, true);

        SigV4Input in;
        in.method = req.method;
        in.host = host_header_;
        in.canonical_uri = uri;
        in.query = req.query;
        in.headers = req.headers;
        in.payload_sha256_hex = payload_hash;
        in.amz_date = amz_date(hooks_.clock_offset);
        in.region = settings_.region;
        in.headers.emplace_back("x-amz-date", in.amz_date);
        in.headers.emplace_back("x-amz-content-sha256", payload_hash);
        // The session token is a secret like the key: every plain copy of it (the signed header value, the canonical
        // request, both header blocks) is wiped as soon as WinHTTP has the request, and on every early return.
        std::string header_block;
        std::wstring headers_w;
        const bool keep_token = perf::mutant("token-not-wiped");
        const auto wipe_headers = [&] {
            if (keep_token) return;
            for (auto& header : in.headers) wipe(header.second);
            wipe(header_block);
            wipe(headers_w);
        };
        const OnExit<decltype(wipe_headers)> wipe_on_exit{wipe_headers};
        if (!credentials_.session_token.empty()) in.headers.emplace_back("x-amz-security-token", std::string(credentials_.session_token.view()));
        SigV4Output signed_request = sigv4_sign(in, credentials_.access_key_id, credentials_.secret.view());
        if (!keep_token) wipe(signed_request.canonical_request);
        if (signed_request.authorization.empty()) return {Failure::Guard, 0, {}};

        std::string target = uri, query;
        {
            std::vector<std::pair<std::string, std::string>> q;
            for (const auto& [k, v] : req.query) q.emplace_back(sigv4_uri_encode(k, false), sigv4_uri_encode(v, false));
            std::sort(q.begin(), q.end());
            for (const auto& [k, v] : q) query += (query.empty() ? "?" : "&") + k + "=" + v;
        }
        target += query;
        std::size_t block_size = signed_request.authorization.size() + 17 + host_header_.size() + 8;
        for (const auto& [name, value] : in.headers) block_size += name.size() + value.size() + 4;
        header_block.reserve(block_size);   // one allocation, so no stale copy of the token is left behind
        header_block.append("Authorization: ").append(signed_request.authorization).append("\r\n");
        if (hooks_.connect_to) header_block.append("Host: ").append(host_header_).append("\r\n");
        for (const auto& [name, value] : in.headers) header_block.append(name).append(": ").append(value).append("\r\n");

        u64 total = 0;
        HANDLE file = INVALID_HANDLE_VALUE;
        if (body) {
            if (!body->file.empty()) {
                file = CreateFileW(body->file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                   FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
                LARGE_INTEGER size{};
                if (file == INVALID_HANDLE_VALUE || !GetFileSizeEx(file, &size) || u64(size.QuadPart) < body->offset) {
                    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
                    return {Failure::LocalFile, GetLastError(), {}};
                }
                total = body->size ? body->size : u64(size.QuadPart) - body->offset;
                LARGE_INTEGER seek{};
                seek.QuadPart = static_cast<LONGLONG>(body->offset);
                if (u64(size.QuadPart) - body->offset < total || !SetFilePointerEx(file, seek, nullptr, FILE_BEGIN)) {
                    CloseHandle(file);
                    return {Failure::LocalFile, 0, {}};
                }
            } else {
                total = body->bytes.size();
            }
        }
        struct FileCloser { HANDLE h; ~FileCloser() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); } } file_closer{file};

        InFlight flight;
        flight.connect = WinHttpConnect(session_, connect_host_.c_str(), connect_port_, 0);
        if (flight.connect)
            flight.request = WinHttpOpenRequest(flight.connect, widen(req.method).c_str(), widen(target).c_str(), nullptr, WINHTTP_NO_REFERER,
                                                WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                (secure_ ? WINHTTP_FLAG_SECURE : 0) | WINHTTP_FLAG_ESCAPE_DISABLE | WINHTTP_FLAG_ESCAPE_DISABLE_QUERY);
        if (!flight.request) {
            const DWORD e = GetLastError();
            if (flight.connect) WinHttpCloseHandle(flight.connect);
            return {Failure::Network, e, {}};
        }
        {
            std::lock_guard lock(mutex_);
            if (aborted_) {
                close_locked(flight);
                return {Failure::Cancelled, ERROR_WINHTTP_OPERATION_CANCELLED, {}};
            }
            in_flight_.push_back(&flight);
        }
        const auto finish = [&](Failure failure, DWORD error) {
            std::lock_guard lock(mutex_);
            close_locked(flight);
            in_flight_.erase(std::remove(in_flight_.begin(), in_flight_.end(), &flight), in_flight_.end());
            if (failure != Failure::None && failure != Failure::LocalFile && (aborted_ || error == ERROR_WINHTTP_OPERATION_CANCELLED))
                failure = Failure::Cancelled;
            x.failure = failure;
            x.win_error = error;
            return x;
        };
        const auto net = [&] {
            const DWORD e = GetLastError();
            const bool tls = e == ERROR_WINHTTP_SECURE_FAILURE || e == ERROR_WINHTTP_SECURE_CERT_DATE_INVALID ||
                             e == ERROR_WINHTTP_SECURE_CERT_CN_INVALID || e == ERROR_WINHTTP_SECURE_INVALID_CA ||
                             e == ERROR_WINHTTP_SECURE_CERT_REV_FAILED || e == ERROR_WINHTTP_SECURE_CHANNEL_ERROR ||
                             e == ERROR_WINHTTP_SECURE_INVALID_CERT || e == ERROR_WINHTTP_SECURE_CERT_REVOKED;
            return finish(tls ? Failure::Tls : Failure::Network, e);
        };

        DWORD features = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
        WinHttpSetOption(flight.request, WINHTTP_OPTION_DISABLE_FEATURE, &features, sizeof features);
        headers_w = widen(header_block);
        const BOOL request_sent = WinHttpSendRequest(flight.request, headers_w.c_str(), static_cast<DWORD>(headers_w.size()),
                                                     WINHTTP_NO_REQUEST_DATA, 0, static_cast<DWORD>(total), 0);
        const DWORD send_error = GetLastError();
        wipe_headers();   // WinHTTP holds its own copy now; ours must not live through a long body send
        if (!request_sent) {
            SetLastError(send_error);
            return net();
        }

        u64 sent_here = 0;
        const auto undo_progress = [&] {
            if (req.transfer && req.transfer->sent) req.transfer->sent->fetch_sub(sent_here);
        };
        if (body && total > 0) {
            std::vector<u8> chunk(file != INVALID_HANDLE_VALUE ? std::min<u64>(total, kChunk) : 0);
            for (u64 done = 0; done < total;) {
                if (cancelled(req)) {
                    undo_progress();
                    return finish(Failure::Cancelled, ERROR_WINHTTP_OPERATION_CANCELLED);
                }
                const DWORD want = static_cast<DWORD>(std::min<u64>(total - done, kChunk));
                const u8*   data = nullptr;
                if (file != INVALID_HANDLE_VALUE) {
                    DWORD got = 0;
                    if (!ReadFile(file, chunk.data(), want, &got, nullptr) || got != want) {
                        undo_progress();
                        return finish(Failure::LocalFile, GetLastError());
                    }
                    data = chunk.data();
                } else {
                    data = body->bytes.data() + done;
                }
                DWORD wrote = 0;
                if (!WinHttpWriteData(flight.request, data, want, &wrote) || wrote != want) {
                    undo_progress();
                    return net();
                }
                done += want;
                sent_here += want;
                if (req.transfer && req.transfer->sent) req.transfer->sent->fetch_add(want);
            }
        }
        if (!WinHttpReceiveResponse(flight.request, nullptr)) {
            undo_progress();
            return net();
        }

        Response& r = x.response;
        DWORD size = sizeof r.status;
        WinHttpQueryHeaders(flight.request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &r.status,
                            &size, WINHTTP_NO_HEADER_INDEX);
        r.etag = header(flight.request, WINHTTP_QUERY_ETAG);
        r.location = header(flight.request, WINHTTP_QUERY_LOCATION);
        r.region = header(flight.request, WINHTTP_QUERY_CUSTOM, L"x-amz-bucket-region");
        r.sse = header(flight.request, WINHTTP_QUERY_CUSTOM, L"x-amz-server-side-encryption");
        r.sse_customer = header(flight.request, WINHTTP_QUERY_CUSTOM, L"x-amz-server-side-encryption-customer-algorithm");
        r.content_length = std::strtoull(header(flight.request, WINHTTP_QUERY_CONTENT_LENGTH).c_str(), nullptr, 10);

        const bool ok_status = r.status / 100 == 2;
        if (req.method != "HEAD") {
            const u64 cap = ok_status ? req.cap : kErrorBodyCap;
            for (;;) {
                DWORD available = 0;
                if (!WinHttpQueryDataAvailable(flight.request, &available)) {
                    if (r.status / 100 == 2) { undo_progress(); return net(); }
                    break;   // an error body cut short still has its status
                }
                if (available == 0) break;
                if (r.body.size() + available > cap) {
                    r.too_big = true;
                    break;
                }
                const std::size_t at = r.body.size();
                r.body.resize(at + available);
                DWORD got = 0;
                if (!WinHttpReadData(flight.request, r.body.data() + at, available, &got)) {
                    r.body.resize(at);
                    if (ok_status) { undo_progress(); return net(); }
                    break;
                }
                r.body.resize(at + got);
            }
        }
        if (!ok_status && !r.body.empty()) {
            const std::string_view xml(reinterpret_cast<const char*>(r.body.data()), r.body.size());
            if (const auto code = xml_field(xml, "Code")) r.code = xml_unescape(*code);
            if (const auto message = xml_field(xml, "Message")) r.message = xml_unescape(*message);
            if (const auto argument = xml_field(xml, "ArgumentName")) r.argument = xml_unescape(*argument);
            else if (const auto hdr = xml_field(xml, "Header")) r.argument = xml_unescape(*hdr);
            if (r.region.empty())
                if (const auto region = xml_field(xml, "Region")) r.region = xml_unescape(*region);
            if (r.location.empty())
                if (const auto endpoint = xml_field(xml, "Endpoint")) r.location = xml_unescape(*endpoint);
            r.body.clear();   // the rest (StringToSign, CanonicalRequest) is never kept
        }
        return finish(Failure::None, 0);
    }

    static std::string header(HINTERNET request, DWORD query, const wchar_t* name = WINHTTP_HEADER_NAME_BY_INDEX) {
        wchar_t buffer[512];
        DWORD   size = sizeof buffer;
        if (!WinHttpQueryHeaders(request, query, name, buffer, &size, WINHTTP_NO_HEADER_INDEX)) return {};
        const int n = WideCharToMultiByte(CP_UTF8, 0, buffer, static_cast<int>(size / sizeof(wchar_t)), nullptr, 0, nullptr, nullptr);
        std::string out(static_cast<std::size_t>(n), '\0');
        WideCharToMultiByte(CP_UTF8, 0, buffer, static_cast<int>(size / sizeof(wchar_t)), out.data(), n, nullptr, nullptr);
        return out;
    }

    std::string host_of(const std::string& location) const {
        std::string_view l = location;
        if (const std::size_t scheme = l.find("://"); scheme != std::string_view::npos) l.remove_prefix(scheme + 3);
        return std::string(l.substr(0, l.find('/')));
    }

    // The plain-language error map (§4.7). On a 403 for a read, a one-key List tells AWS's "403 for a missing key without
    // ListBucket" apart from a real denial (M1).
    template <class T>
    Result<T> error(const Exchange& x, std::string_view key, Op op) {
        const std::string host = endpoint_.host;
        switch (x.failure) {
        case Failure::Cancelled:
            return fail<T>("PUBLISH.REMOTE_CANCELLED", "Stopped. Pieces already sent stay; players still see the previous version.", key);
        case Failure::Tls:
            return fail<T>("PUBLISH.REMOTE_TLS", "The connection to " + host + " isn't secure (certificate error " +
                                                     std::to_string(x.win_error) + "). It is never bypassed.", key);
        case Failure::Network:
            return fail<T>("PUBLISH.REMOTE_NETWORK", "Can't reach " + host + " (network error " + std::to_string(x.win_error) + ").", key);
        case Failure::LocalFile:
            return fail<T>("PUBLISH.REMOTE_LOCAL_BAD", "The folder's copy of " + std::string(key) +
                                                           " is missing or changed size while uploading; publish again.", key);
        case Failure::Guard:
            return fail<T>("PUBLISH.SECRET_GUARD", "Too many secrets are held at once to keep them out of crash dumps; try again.", key);
        case Failure::None: break;
        }
        const Response& r = x.response;
        const std::string said = r.code.empty() ? "HTTP " + std::to_string(r.status) : r.code;
        if (r.status == 301 || r.status == 302 || r.status == 307 || r.status == 308 || r.code == "PermanentRedirect" ||
            r.code == "AuthorizationHeaderMalformed" || (op != Op::Write && r.status == 400 && !r.region.empty() && r.code.empty())) {
            const std::string where = !r.region.empty() ? "region " + r.region : !r.location.empty() ? "host " + host_of(r.location) : "";
            return fail<T>("PUBLISH.REMOTE_REGION", "The region or endpoint doesn't match bucket " + settings_.bucket +
                                                        (where.empty() ? std::string(".") : " (it says " + where + ")."), key);
        }
        if (r.code == "InvalidAccessKeyId" || r.code == "SignatureDoesNotMatch")
            return fail<T>("PUBLISH.REMOTE_AUTH", "The bucket refused the access key or secret. Check both, and the region (" + said + ").", key);
        if (r.code == "RequestTimeTooSkewed")
            return fail<T>("PUBLISH.REMOTE_CLOCK", "Your PC clock is more than 15 minutes off; fix the time and retry.", key);
        if (r.code == "NoSuchBucket")
            return fail<T>("PUBLISH.REMOTE_NO_BUCKET", "No bucket " + settings_.bucket + " at " + settings_.endpoint + ".", key);
        if (r.status == 409 && r.code == "ObjectLockedByBucketPolicy")
            return fail<T>("PUBLISH.REMOTE_LOCKED", "This bucket has a lock rule that stops the manifest being replaced; remove it for " +
                                                        key_root_ + "v1/maps/.", key);
        if (r.status == 403) {
            if (op == Op::List) return no_list<T>(key);
            if (op == Op::Read && !list_allowed(key)) return no_list<T>(key);
            return fail<T>("PUBLISH.REMOTE_DENIED", "This key may not " + std::string(op == Op::Write ? "write to" : "read") +
                                                        " bucket " + settings_.bucket + " (" + said + ").", key);
        }
        if (r.status >= 500 || r.status == 429 || r.status == 408)
            return fail<T>("PUBLISH.REMOTE_BUSY", "The host kept failing (" + said + "). Nothing changed for players; try again.", key);
        return fail<T>("PUBLISH.REMOTE_NETWORK", "The host answered with something that isn't S3 (" + said + ", HTTP " +
                                                     std::to_string(r.status) + ").", key);
    }

    template <class T>
    Result<T> no_list(std::string_view key) {
        return fail<T>("PUBLISH.REMOTE_NO_LIST", "This key can't list bucket " + settings_.bucket +
                                                     ". Give it list (read) permission as well as write.", key);
    }

    bool list_allowed(std::string_view key) {
        Request req{"GET", ""};
        req.query = {{"list-type", "2"}, {"prefix", key_root_ + std::string(key)}, {"max-keys", "1"}};
        const Exchange x = send_once(req);
        return !(x.failure == Failure::None && x.response.status == 403);
    }

    S3Settings    settings_;
    S3Credentials credentials_;
    S3Hooks       hooks_;
    Endpoint      endpoint_;
    std::string   key_root_, host_header_;
    std::wstring  connect_host_;
    u16           connect_port_ = 443;
    bool          secure_ = true, virtual_host_ = false;
    HINTERNET     session_ = nullptr;

    std::mutex              mutex_;
    std::condition_variable wake_;
    std::vector<InFlight*>  in_flight_;
    bool                    aborted_ = false;
};

}  // namespace

Status validate(const S3Settings& s) {
    std::string why;
    if (!parse_endpoint(s.endpoint, why)) return settings_error(why);
    if (s.region.empty() || s.region.size() > 32 ||
        !std::all_of(s.region.begin(), s.region.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; }))
        return settings_error("The region must be a name like us-east-1 or auto.");
    if (!valid_bucket(s.bucket))
        return settings_error("The bucket name must be 3-63 lowercase letters, digits, dots or dashes, starting and ending with a letter or digit.");
    if (!valid_prefix(s.prefix))
        return settings_error("The prefix must be folder names of lowercase letters, digits, _ and -, joined by / (dots only inside a name).");
    return {};
}

Result<std::unique_ptr<RemoteStore>> s3_remote(const S3Settings& settings, std::string_view channel, S3Credentials credentials,
                                               const S3Hooks& hooks) {
    using Out = std::unique_ptr<RemoteStore>;
    if (Status valid = validate(settings); !valid.ok()) return detail::carry<Out>(valid.diagnostics());
    if (!valid_segment(channel)) return detail::fail<Out>("PUBLISH.REMOTE_SETTINGS", "The channel name can't be used in a bucket key.", std::string(channel));
    if (credentials.access_key_id.empty() || credentials.secret.empty())
        return detail::fail<Out>("PUBLISH.REMOTE_NO_CREDENTIALS",
                                 "Set the bucket's access key in Publish -> Set credentials (or the ECHO_CDN_* environment variables).");
    std::string why;
    Endpoint    endpoint = *parse_endpoint(settings.endpoint, why);
    S3Settings  normalized = settings;
    normalized.prefix = normalized_prefix(settings.prefix);
    auto store = std::make_unique<S3Remote>(std::move(normalized), std::string(channel), std::move(credentials), hooks, std::move(endpoint));
    if (!store->ready())
        return detail::fail<Out>("PUBLISH.REMOTE_NETWORK", "Windows could not start an HTTP session (WinHTTP error " +
                                                               std::to_string(GetLastError()) + ").");
    return Out(std::move(store));
}

}  // namespace echo::publish
