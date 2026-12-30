#include <echo/publish/sigv4.hpp>

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <initializer_list>

#include <echo/publish/credentials.hpp>
#include <span>

#include "publish_internal.hpp"

// Every buffer that holds key material is a SecretString (registered with secret_ranges, wiped on release), including
// BCrypt's hash object, so a crash dump taken mid-signature holds none of it (CDN_UPLOAD_DESIGN §4.4, M6).
namespace echo::publish {
namespace {

struct Sha256Algorithm {
    BCRYPT_ALG_HANDLE handle = nullptr;
    ULONG             object_size = 0;
    Sha256Algorithm() {
        if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&handle, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) {
            handle = nullptr;
            return;
        }
        ULONG got = 0;
        if (!BCRYPT_SUCCESS(BCryptGetProperty(handle, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&object_size),
                                              sizeof object_size, &got, 0)))
            object_size = 0;
    }
};

const Sha256Algorithm& sha256_algorithm() {
    static const Sha256Algorithm algorithm;
    return algorithm;
}

constexpr std::size_t kBlock = 64;

// One registered buffer per signing thread, allocated once and reused: a dump taken mid-signature finds every byte of key
// material inside a range that was registered before the dump began (a buffer allocated per signature could be
// registered after the dump read the registry). Laid out as: hash object | pad | inner | long-key hash | a | b.
struct SigningScratch {
    SecretString buffer;
    std::size_t  object_size = 0;
    std::span<u8> object() { return buffer.bytes().subspan(0, object_size); }
    std::span<u8> pad() { return buffer.bytes().subspan(object_size, kBlock); }
    std::span<u8> inner() { return buffer.bytes().subspan(object_size + kBlock, 32); }
    std::span<u8> key_hash() { return buffer.bytes().subspan(object_size + kBlock + 32, 32); }
    std::span<u8> a() { return buffer.bytes().subspan(object_size + kBlock + 64, 32); }
    std::span<u8> b() { return buffer.bytes().subspan(object_size + kBlock + 96, 32); }
    void wipe() { SecureZeroMemory(buffer.bytes().data(), buffer.size()); }
};

SigningScratch* signing_scratch() {
    thread_local SigningScratch scratch;
    if (scratch.buffer.empty()) {
        const std::size_t object_size = sha256_algorithm().object_size;
        if (object_size == 0) return nullptr;
        auto buffer = SecretString::zeroed(object_size + kBlock + 128);
        if (!buffer.ok()) return nullptr;
        scratch.buffer = std::move(buffer.value());
        scratch.object_size = object_size;
    }
    return &scratch;
}

bool sha256_parts(std::span<u8> object, std::initializer_list<std::span<const u8>> parts, std::span<u8> out) {
    const Sha256Algorithm& algorithm = sha256_algorithm();
    BCRYPT_HASH_HANDLE     hash = nullptr;
    if (!algorithm.handle ||
        !BCRYPT_SUCCESS(BCryptCreateHash(algorithm.handle, &hash, object.data(), static_cast<ULONG>(object.size()), nullptr, 0, 0)))
        return false;
    bool ok = true;
    for (std::span<const u8> part : parts)
        ok = ok && BCRYPT_SUCCESS(BCryptHashData(hash, const_cast<PUCHAR>(part.data()), static_cast<ULONG>(part.size()), 0));
    ok = ok && BCRYPT_SUCCESS(BCryptFinishHash(hash, out.data(), static_cast<ULONG>(out.size()), 0));
    BCryptDestroyHash(hash);
    SecureZeroMemory(object.data(), object.size());
    return ok;
}

// HMAC-SHA256 (RFC 2104) with the key given as prefix || key, so "AWS4" + secret is never assembled. The raw key never
// reaches BCrypt, whose own stack copies we could not wipe; only key^ipad and key^opad do.
bool hmac(std::span<const u8> prefix, std::span<const u8> key, std::string_view message, std::span<u8> out, SigningScratch& s) {
    if (out.size() != 32) return false;
    if (prefix.size() + key.size() > kBlock) {
        if (!sha256_parts(s.object(), {prefix, key}, s.key_hash())) return false;
        prefix = {};
        key = s.key_hash();
    }
    const auto key_byte = [&](std::size_t i) -> u8 {
        if (i < prefix.size()) return prefix[i];
        i -= prefix.size();
        return i < key.size() ? key[i] : u8(0);
    };
    const std::span<u8>       pad = s.pad(), inner = s.inner();
    const std::span<const u8> text(reinterpret_cast<const u8*>(message.data()), message.size());
    for (std::size_t i = 0; i < kBlock; ++i) pad[i] = static_cast<u8>(key_byte(i) ^ 0x36);
    bool ok = sha256_parts(s.object(), {pad, text}, inner);
    for (std::size_t i = 0; i < kBlock; ++i) pad[i] = static_cast<u8>(key_byte(i) ^ 0x5c);
    ok = ok && sha256_parts(s.object(), {pad, inner}, out);
    return ok;
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// Trimmed, with runs of spaces collapsed to one (SigV4 canonical header values).
std::string canonical_value(std::string_view v) {
    std::string out;
    out.reserve(v.size());   // never reallocated: a header value may be the session token, wiped later
    bool        space = false;
    for (char c : v) {
        if (c == ' ' || c == '\t') {
            space = !out.empty();
            continue;
        }
        if (space) out += ' ';
        space = false;
        out += c;
    }
    return out;
}

}  // namespace

std::string sigv4_uri_encode(std::string_view text, bool keep_slash) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(text.size());
    for (unsigned char c : text) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || (keep_slash && c == '/')) {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += kHex[c >> 4];
            out += kHex[c & 15];
        }
    }
    return out;
}

SigV4Output sigv4_sign(const SigV4Input& in, std::string_view access_key_id, std::string_view secret) {
    std::vector<std::pair<std::string, std::string>> headers;
    headers.reserve(in.headers.size() + 3);
    for (const auto& [name, value] : in.headers) headers.emplace_back(lower(canonical_value(name)), canonical_value(value));
    const auto add_unless_present = [&](std::string name, std::string_view value) {
        if (std::none_of(headers.begin(), headers.end(), [&](const auto& h) { return h.first == name; }))
            headers.emplace_back(std::move(name), canonical_value(value));
    };
    add_unless_present("host", in.host);
    add_unless_present("x-amz-date", in.amz_date);
    add_unless_present("x-amz-content-sha256", in.payload_sha256_hex);
    std::stable_sort(headers.begin(), headers.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

    // Header values can hold the session token, so these buffers are sized once (no stale copy left by a
    // reallocation) and wiped before returning; the caller wipes out.canonical_request.
    std::string canonical_headers, signed_headers;
    std::size_t canonical_size = 0;
    for (const auto& [name, value] : headers) canonical_size += name.size() + value.size() + 2;
    canonical_headers.reserve(canonical_size);
    for (std::size_t i = 0; i < headers.size(); ++i) {
        if (i > 0 && headers[i].first == headers[i - 1].first) {
            canonical_headers.back() = ',';   // a repeated header: values joined by commas on one line
            canonical_headers.append(headers[i].second).append(1, '\n');
            continue;
        }
        canonical_headers.append(headers[i].first).append(1, ':').append(headers[i].second).append(1, '\n');
        if (!signed_headers.empty()) signed_headers += ';';
        signed_headers += headers[i].first;
    }

    std::vector<std::pair<std::string, std::string>> query;
    query.reserve(in.query.size());
    for (const auto& [k, v] : in.query) query.emplace_back(sigv4_uri_encode(k, false), sigv4_uri_encode(v, false));
    std::sort(query.begin(), query.end());
    std::string canonical_query;
    for (const auto& [k, v] : query) {
        if (!canonical_query.empty()) canonical_query += '&';
        canonical_query += k + '=' + v;
    }

    SigV4Output out;
    const std::string_view uri = in.canonical_uri.empty() ? std::string_view("/") : std::string_view(in.canonical_uri);
    out.canonical_request.reserve(in.method.size() + uri.size() + canonical_query.size() + canonical_headers.size() +
                                  signed_headers.size() + in.payload_sha256_hex.size() + 5);
    out.canonical_request.append(in.method).append(1, '\n').append(uri).append(1, '\n').append(canonical_query).append(1, '\n')
        .append(canonical_headers).append(1, '\n').append(signed_headers).append(1, '\n').append(in.payload_sha256_hex);
    SecureZeroMemory(canonical_headers.data(), canonical_headers.capacity());
    for (auto& header : headers) SecureZeroMemory(header.second.data(), header.second.capacity());
    const std::string date = in.amz_date.substr(0, 8);
    const std::string scope = date + '/' + in.region + '/' + in.service + "/aws4_request";
    const std::string request_hash =
        hex_of(detail::sha256_of({reinterpret_cast<const u8*>(out.canonical_request.data()), out.canonical_request.size()}));
    out.string_to_sign = "AWS4-HMAC-SHA256\n" + in.amz_date + '\n' + scope + '\n' + request_hash;

    SigningScratch* scratch = signing_scratch();
    if (!scratch) return out;   // no signature: the caller reports SECRET_GUARD

    // kDate -> a, kRegion -> b, kService -> a, kSigning -> b; the whole scratch is wiped after the signature.
    static constexpr u8 kAws4[] = {'A', 'W', 'S', '4'};
    SigningScratch&     z = *scratch;
    std::array<u8, 32>  signature{};
    const bool ok = hmac(kAws4, {reinterpret_cast<const u8*>(secret.data()), secret.size()}, date, z.a(), z) &&
                    hmac({}, z.a(), in.region, z.b(), z) && hmac({}, z.b(), in.service, z.a(), z) &&
                    hmac({}, z.a(), "aws4_request", z.b(), z) && hmac({}, z.b(), out.string_to_sign, signature, z);
    z.wipe();
    if (!ok) return out;
    out.signature_hex = hex_of(signature);
    out.authorization = "AWS4-HMAC-SHA256 Credential=" + std::string(access_key_id) + '/' + scope +
                        ", SignedHeaders=" + signed_headers + ", Signature=" + out.signature_hex;
    return out;
}

}  // namespace echo::publish
