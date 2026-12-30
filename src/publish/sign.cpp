#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <cstring>
#include <ctime>
#include <bit>
#include <memory>
#include <new>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/nevr/nevr_trust.hpp>
#include <echo/publish/credentials.hpp>
#include "monocypher-ed25519.h"
#include "monocypher.h"
#include "publish_internal.hpp"

namespace echo::publish {
using namespace detail;

namespace {

constexpr char kSeedMagic[8] = {'E', 'C', 'S', 'E', 'E', 'D', '0', '1'};
constexpr std::size_t kSeedFileBytes = 8 + 8 + 32;

struct KeyPair { u8 secret[64]; u8 public_key[32]; };

KeyPair derive(const SigningKey& key) {
    KeyPair kp{};
    u8 seed[32];
    std::memcpy(seed, key.seed.data(), sizeof seed);   // crypto_ed25519_key_pair wipes the seed it is given
    crypto_ed25519_key_pair(kp.secret, kp.public_key, seed);
    return kp;
}

// minisign's key files (minisign.c, libsodium-based): base64 of sig_alg "Ed", kdf_alg ("Sc" or two zero bytes), chk_alg
// "B2", salt (32), opslimit and memlimit (8 each, little-endian), then keynum (8), sk (64: seed then public key) and the
// BLAKE2b-256 checksum of sig_alg‖keynum‖sk (32); the last 104 bytes are what the scrypt stream is XORed over.
constexpr std::size_t kMinisignSecretBytes = 158, kMinisignPublicBytes = 42;
constexpr std::size_t kSaltAt = 6, kOpsAt = 38, kMemAt = 46, kKeynumSkAt = 54, kKeynumSkBytes = 104;
constexpr std::size_t kKeyFileCap = 4096;
constexpr u64 kScryptMaxBytes = u64(1) << 30;
// minisign writes every key with libsodium's "sensitive" limits; anything costlier is refused before it is derived.
constexpr u64 kMaxOpsLimit = u64(1) << 25, kMaxMemLimit = u64(1) << 30;
constexpr std::string_view kNotAKey =
    "This is not a signing key. Import takes an ec_publish seed file, a minisign secret key or a minisign public key.";

std::string_view trimmed(std::string_view s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == ' ' || s.back() == '\n')) s.remove_suffix(1);
    while (!s.empty() && (s.front() == ' ' || s.front() == '\r' || s.front() == '\n')) s.remove_prefix(1);
    return s;
}

// A plain minisign secret key's seed passes through the decoded line, so it is decoded into registered memory (audit F3).
struct Payload {
    SecretString buffer;
    std::size_t  size = 0;
    const u8* data() const { return reinterpret_cast<const u8*>(buffer.view().data()); }
};

// The decoded line after "untrusted comment:", or the whole text when it is one bare base64 line (a pasted RW... key).
// size 0 when there is no such line.
Payload minisign_payload(std::span<const u8> bytes) {
    Payload out;
    if (bytes.empty() || bytes.size() > kKeyFileCap) return out;
    const std::string_view text = trimmed({reinterpret_cast<const char*>(bytes.data()), bytes.size()});
    const auto newline = text.find('\n');
    const std::string_view first = trimmed(text.substr(0, newline));
    const std::string_view rest = newline == std::string_view::npos ? std::string_view() : text.substr(newline + 1);
    std::string_view encoded;
    if (!first.starts_with("untrusted comment:")) {
        if (!rest.empty()) return out;
        encoded = first;
    } else {
        encoded = trimmed(rest.substr(0, rest.find('\n')));
    }
    auto buffer = SecretString::zeroed(encoded.size() * 3 / 4 + 3);
    if (!buffer.ok()) return out;
    out.buffer = std::move(buffer.value());
    out.size = base64_decode_into(encoded, out.buffer.bytes()).value_or(0);
    return out;
}

u64 load_le64(const u8* p) {
    u64 v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | p[i];
    return v;
}

struct ScryptParams { u64 n = 0; u32 r = 0, p = 0; };

// libsodium's pickparams (crypto_pwhash_scryptsalsa208sha256), the rule minisign's opslimit/memlimit go through.
std::optional<ScryptParams> pick_params(u64 opslimit, u64 memlimit) {
    if (opslimit > kMaxOpsLimit || memlimit > kMaxMemLimit) return std::nullopt;
    opslimit = std::max<u64>(opslimit, 32768);
    ScryptParams s;
    s.r = 8;
    const bool ops_bound = opslimit < memlimit / 32;
    const u64 max_n = ops_bound ? opslimit / (u64(s.r) * 4) : memlimit / (u64(s.r) * 128);
    u32 n_log2 = 1;
    while (n_log2 < 63 && (u64(1) << n_log2) <= max_n / 2) ++n_log2;
    s.n = u64(1) << n_log2;
    s.p = ops_bound ? 1 : static_cast<u32>(std::min<u64>((opslimit / 4) / s.n, 0x3fffffff)) / s.r;
    if (s.p == 0) return std::nullopt;
    return s;
}

void salsa20_8(u32 b[16]) {
    u32 x[16];
    std::memcpy(x, b, sizeof x);
    const auto quarter = [&](int a, int b1, int c, int d) {
        x[b1] ^= std::rotl(x[a] + x[d], 7);
        x[c] ^= std::rotl(x[b1] + x[a], 9);
        x[d] ^= std::rotl(x[c] + x[b1], 13);
        x[a] ^= std::rotl(x[d] + x[c], 18);
    };
    for (int round = 0; round < 8; round += 2) {
        quarter(0, 4, 8, 12);
        quarter(5, 9, 13, 1);
        quarter(10, 14, 2, 6);
        quarter(15, 3, 7, 11);
        quarter(0, 1, 2, 3);
        quarter(5, 6, 7, 4);
        quarter(10, 11, 8, 9);
        quarter(15, 12, 13, 14);
    }
    for (int i = 0; i < 16; ++i) b[i] += x[i];
}

// RFC 7914 §4: b holds 2r 64-byte blocks; y is scratch of the same size.
void block_mix(u32* b, u32* y, u32 r) {
    u32 x[16];
    std::memcpy(x, b + (2 * r - 1) * 16, sizeof x);
    for (u32 i = 0; i < 2 * r; ++i) {
        for (int k = 0; k < 16; ++k) x[k] ^= b[i * 16 + k];
        salsa20_8(x);
        std::memcpy(y + i * 16, x, sizeof x);
    }
    for (u32 i = 0; i < r; ++i) {
        std::memcpy(b + i * 16, y + 2 * i * 16, 64);
        std::memcpy(b + (r + i) * 16, y + (2 * i + 1) * 16, 64);
    }
}

void ro_mix(u32* b, u64 n, u32 r, u32* v, u32* y) {
    const std::size_t words = std::size_t(32) * r;
    for (u64 i = 0; i < n; ++i) {
        std::memcpy(v + i * words, b, words * 4);
        block_mix(b, y, r);
    }
    for (u64 i = 0; i < n; ++i) {
        const u64 j = b[(2 * r - 1) * 16] & (n - 1);   // n <= 2^23 under the 1 GiB cap, so the low word is enough
        for (std::size_t k = 0; k < words; ++k) b[k] ^= v[j * words + k];
        block_mix(b, y, r);
    }
}

bool pbkdf2_sha256(std::span<const u8> password, std::span<const u8> salt, std::span<u8> out) {
    static u8 empty = 0;   // BCrypt wants a pointer even for a zero-length password or salt
    return BCryptDeriveKeyPBKDF2(BCRYPT_HMAC_SHA256_ALG_HANDLE, password.empty() ? &empty : const_cast<u8*>(password.data()),
                                 static_cast<ULONG>(password.size()), salt.empty() ? &empty : const_cast<u8*>(salt.data()),
                                 static_cast<ULONG>(salt.size()), 1, out.data(), static_cast<ULONG>(out.size()), 0) == 0;
}

}  // namespace

std::string hex_of(std::span<const u8> bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out(bytes.size() * 2, '0');
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        out[2 * i] = digits[bytes[i] >> 4];
        out[2 * i + 1] = digits[bytes[i] & 15];
    }
    return out;
}

namespace detail {

Sha256Hasher::Sha256Hasher() {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_HASH_REUSABLE_FLAG) == 0
        && BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, BCRYPT_HASH_REUSABLE_FLAG) == 0) {
        alg_ = alg;
        hash_ = hash;
    } else if (alg) {
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    if (!hash_) std::abort();   // SHA-256 is part of every supported Windows; without it nothing here is sound
}
Sha256Hasher::~Sha256Hasher() {
    if (hash_) BCryptDestroyHash(static_cast<BCRYPT_HASH_HANDLE>(hash_));
    if (alg_) BCryptCloseAlgorithmProvider(static_cast<BCRYPT_ALG_HANDLE>(alg_), 0);
}
void Sha256Hasher::update(std::span<const u8> bytes) {
    // BCryptHashData takes a ULONG length.
    constexpr std::size_t kStep = 1u << 30;
    for (std::size_t at = 0; at < bytes.size(); at += kStep) {
        const auto n = static_cast<ULONG>(std::min(kStep, bytes.size() - at));
        BCryptHashData(static_cast<BCRYPT_HASH_HANDLE>(hash_), const_cast<PUCHAR>(bytes.data() + at), n, 0);
    }
}
Sha256 Sha256Hasher::finish() {
    Sha256 out{};
    BCryptFinishHash(static_cast<BCRYPT_HASH_HANDLE>(hash_), out.data(), static_cast<ULONG>(out.size()), 0);
    return out;
}
Sha256 sha256_of(std::span<const u8> bytes) {
    Sha256Hasher h;
    h.update(bytes);
    return h.finish();
}

std::string base64_encode(std::span<const u8> in) {
    static constexpr char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    std::size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        const u32 v = (u32(in[i]) << 16) | (u32(in[i + 1]) << 8) | in[i + 2];
        for (int s = 18; s >= 0; s -= 6) out += table[(v >> s) & 63];
    }
    if (i < in.size()) {
        const u32 v = (u32(in[i]) << 16) | (i + 1 < in.size() ? u32(in[i + 1]) << 8 : 0);
        out += table[(v >> 18) & 63];
        out += table[(v >> 12) & 63];
        out += i + 1 < in.size() ? table[(v >> 6) & 63] : '=';
        out += '=';
    }
    return out;
}

std::optional<std::size_t> base64_decode_into(std::string_view in, std::span<u8> out) {
    while (!in.empty() && (in.back() == '\r' || in.back() == ' ')) in.remove_suffix(1);
    std::size_t size = 0;
    u32 acc = 0;
    int bits = 0;
    for (const char c : in) {
        int v;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+') v = 62;
        else if (c == '/') v = 63;
        else if (c == '=') break;
        else return std::nullopt;
        acc = (acc << 6) | static_cast<u32>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (size == out.size()) return std::nullopt;
            out[size++] = static_cast<u8>(acc >> bits);
        }
    }
    return size;
}

std::vector<u8> base64_decode(std::string_view in) {
    std::vector<u8> out(in.size() * 3 / 4 + 3);
    const std::optional<std::size_t> size = base64_decode_into(in, out);
    if (!size) return {};
    out.resize(*size);
    return out;
}

SigResult verify_with(std::span<const u8> body, std::string_view sig_text, std::string_view public_key_line,
                      std::array<u8, 8>* key_id_out) {
    const auto pin = nevr::parse_minisign_public_key("publisher", public_key_line);
    if (!pin.ok()) return SigResult::Malformed;
    const std::string sig(sig_text);
    if (key_id_out) {
        const auto first = sig.find('\n');
        const auto second = first == std::string::npos ? std::string::npos : sig.find('\n', first + 1);
        if (second == std::string::npos) return SigResult::Malformed;
        const auto blob = base64_decode(std::string_view(sig).substr(first + 1, second - first - 1));
        if (blob.size() != 74) return SigResult::Malformed;
        std::memcpy(key_id_out->data(), blob.data() + 2, 8);
    }
    const std::vector<std::string> none;
    const auto r = nevr::verify_minisign(body, sig, std::span(&pin.value(), 1), none);
    switch (r) {
        case nevr::SigCheck::Ok: return SigResult::Ok;
        case nevr::SigCheck::UnknownKey: return SigResult::WrongKey;
        case nevr::SigCheck::BadSignature:
        case nevr::SigCheck::BadTrustedComment: return SigResult::BadSignature;
        default: return SigResult::Malformed;
    }
}

bool split_signed_object(std::span<const u8> object, std::string* sig_text, std::vector<u8>* body) {
    const std::string_view text(reinterpret_cast<const char*>(object.data()), object.size());
    const auto sep = text.find("\n--\n");
    if (sep == std::string_view::npos) return false;
    sig_text->assign(text.substr(0, sep + 1));
    body->assign(object.begin() + static_cast<std::ptrdiff_t>(sep + 4), object.end());
    return true;
}

std::string utc_stamp(std::chrono::system_clock::time_point t) {
    const std::time_t secs = std::chrono::system_clock::to_time_t(t);
    std::tm tm{};
    gmtime_s(&tm, &secs);
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

std::optional<std::chrono::system_clock::time_point> parse_utc_stamp(std::string_view s) {
    int y, mo, d, h, mi, se;
    char z = 0;
    const std::string str(s);
    if (s.size() != 20 || std::sscanf(str.c_str(), "%4d-%2d-%2dT%2d:%2d:%2d%c", &y, &mo, &d, &h, &mi, &se, &z) != 7
        || z != 'Z') {
        return std::nullopt;
    }
    std::tm tm{};
    tm.tm_year = y - 1900;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min = mi;
    tm.tm_sec = se;
    const std::time_t secs = _mkgmtime(&tm);
    if (secs == -1) return std::nullopt;
    return std::chrono::system_clock::from_time_t(secs);
}

bool read_range(const std::filesystem::path& path, u64 offset, u64 size, std::vector<u8>* out) {
    File file(path, L"rb");
    if (!file || _fseeki64(file.f, static_cast<long long>(offset), SEEK_SET) != 0) return false;
    out->resize(size);
    return size == 0 || std::fread(out->data(), 1, size, file.f) == size;
}

}  // namespace detail

Status write_new_key(const std::filesystem::path& out) {
    u8 bytes[kSeedFileBytes];
    std::memcpy(bytes, kSeedMagic, 8);
    if (BCryptGenRandom(nullptr, bytes + 8, 40, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        return fail_status("PUBLISH.KEYGEN", "The system random generator failed; no key was written.");
    }
    File file(out, L"wbx");
    if (!file) {
        return fail_status("PUBLISH.KEYGEN", "The key file exists or cannot be created; an existing key is never overwritten.",
                           echo::path_utf8(out));
    }
    const bool written = std::fwrite(bytes, 1, sizeof bytes, file.f) == sizeof bytes;
    crypto_wipe(bytes, sizeof bytes);
    if (!written) return fail_status("PUBLISH.KEYGEN", "The key file could not be written.", echo::path_utf8(out));
    return {};
}

Result<SigningKey> load_key(const std::filesystem::path& path) {
    std::vector<u8> bytes;
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size != kSeedFileBytes || !read_range(path, 0, size, &bytes) || std::memcmp(bytes.data(), kSeedMagic, 8) != 0) {
        return fail<SigningKey>("PUBLISH.KEY", "The signing key file is missing or is not an ec_publish seed file (keygen makes one).",
                                echo::path_utf8(path));
    }
    SigningKey key;
    std::memcpy(key.key_id.data(), bytes.data() + 8, 8);
    std::memcpy(key.seed.data(), bytes.data() + 16, 32);
    crypto_wipe(bytes.data(), bytes.size());
    return key;
}

std::string public_key_line(const SigningKey& key) {
    KeyPair kp = derive(key);
    std::vector<u8> blob = {'E', 'd'};
    blob.insert(blob.end(), key.key_id.begin(), key.key_id.end());
    blob.insert(blob.end(), kp.public_key, kp.public_key + 32);
    crypto_wipe(kp.secret, sizeof kp.secret);
    return base64_encode(blob);
}

std::string sign_minisign(const SigningKey& key, std::span<const u8> msg, std::string_view trusted_comment) {
    KeyPair kp = derive(key);
    u8 digest[64];
    crypto_blake2b(digest, sizeof digest, msg.data(), msg.size());
    std::vector<u8> blob = {'E', 'D'};
    blob.insert(blob.end(), key.key_id.begin(), key.key_id.end());
    u8 signature[64];
    crypto_ed25519_sign(signature, kp.secret, digest, sizeof digest);
    blob.insert(blob.end(), signature, signature + 64);
    std::vector<u8> global_msg(signature, signature + 64);
    global_msg.insert(global_msg.end(), trusted_comment.begin(), trusted_comment.end());
    u8 global[64];
    crypto_ed25519_sign(global, kp.secret, global_msg.data(), global_msg.size());
    crypto_wipe(kp.secret, sizeof kp.secret);
    std::string out = "untrusted comment: signature from ec_publish\n";
    out += base64_encode(blob) + "\n";
    out += "trusted comment: " + std::string(trusted_comment) + "\n";
    out += base64_encode(std::span<const u8>(global, 64)) + "\n";
    return out;
}

KeyForm detect_key_form(std::span<const u8> file_bytes) {
    if (file_bytes.size() == kSeedFileBytes && std::memcmp(file_bytes.data(), kSeedMagic, 8) == 0) return KeyForm::EcSeed;
    const Payload payload = minisign_payload(file_bytes);
    const u8* const blob = payload.data();
    KeyForm form = KeyForm::Unknown;
    if (payload.size == kMinisignSecretBytes && blob[0] == 'E' && blob[1] == 'd' && blob[4] == 'B' && blob[5] == '2') {
        if (blob[2] == 0 && blob[3] == 0) form = KeyForm::MinisignSecretPlain;
        else if (blob[2] == 'S' && blob[3] == 'c') form = KeyForm::MinisignSecretEncrypted;
    } else if (payload.size == kMinisignPublicBytes && blob[0] == 'E' && blob[1] == 'd') {
        form = KeyForm::MinisignPublic;
    }
    return form;
}

Result<SigningKey> signing_key_from_seed(const std::array<u8, 8>& key_id, const SecretString& seed) {
    if (seed.size() != 32) return fail<SigningKey>("PUBLISH.KEY_FORMAT", "A signing seed is 32 bytes.");
    SigningKey key;
    key.key_id = key_id;
    std::memcpy(key.seed.data(), seed.view().data(), 32);
    return key;
}

SigningKey ephemeral_signing_key() {
    u8 bytes[40];
    if (BCryptGenRandom(nullptr, bytes, sizeof bytes, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) std::abort();   // as SHA-256 above
    SigningKey key;
    std::memcpy(key.key_id.data(), bytes, 8);
    std::memcpy(key.seed.data(), bytes + 8, 32);
    crypto_wipe(bytes, sizeof bytes);
    return key;
}

Status scrypt(std::span<const u8> password, std::span<const u8> salt, u64 n, u32 r, u32 p, std::span<u8> out) {
    if (n < 2 || (n & (n - 1)) != 0 || r == 0 || p == 0 || out.empty() || out.size() > 0xffffffffu)
        return fail_status("PUBLISH.KEY_FORMAT", "scrypt needs N a power of two above 1, r and p of at least 1, and an output.");
    const u64 block = u64(128) * r;
    if (n > kScryptMaxBytes / block || p > kScryptMaxBytes / block)
        return fail_status("PUBLISH.KEY_MEMORY", "This key's password settings need more than 1 GiB; re-save it with minisign's defaults.");
    const std::size_t block_words = std::size_t(block / 4);
    std::unique_ptr<u32[]> b(new (std::nothrow) u32[block_words * p]);
    std::unique_ptr<u32[]> v(new (std::nothrow) u32[block_words * n]);
    std::unique_ptr<u32[]> y(new (std::nothrow) u32[block_words]);
    if (!b || !v || !y) return fail_status("PUBLISH.KEY_MEMORY", "Windows could not give the memory this key's password settings need.");
    const std::span<u8> b_bytes(reinterpret_cast<u8*>(b.get()), std::size_t(block) * p);
    Status result;
    if (!pbkdf2_sha256(password, salt, b_bytes)) {
        result = fail_status("PUBLISH.KEY_FORMAT", "Windows could not run PBKDF2-SHA256.");
    } else {
        for (u32 i = 0; i < p; ++i) ro_mix(b.get() + std::size_t(i) * block_words, n, r, v.get(), y.get());
        if (!pbkdf2_sha256(password, b_bytes, out)) result = fail_status("PUBLISH.KEY_FORMAT", "Windows could not run PBKDF2-SHA256.");
    }
    SecureZeroMemory(b.get(), b_bytes.size());
    SecureZeroMemory(v.get(), std::size_t(block) * n);
    SecureZeroMemory(y.get(), std::size_t(block));
    return result;
}

Result<ImportedKey> import_key_bytes(std::span<const u8> file_bytes, const SecretString* password) {
    const KeyForm form = detect_key_form(file_bytes);
    if (form == KeyForm::Unknown) return fail<ImportedKey>("PUBLISH.KEY_FORMAT", std::string(kNotAKey));
    ImportedKey out;
    if (form == KeyForm::EcSeed) {
        std::memcpy(out.key_id.data(), file_bytes.data() + 8, 8);
        auto seed = SecretString::copy_of({reinterpret_cast<const char*>(file_bytes.data()) + 16, 32});
        if (!seed.ok()) return carry<ImportedKey>(seed.diagnostics());
        out.seed = std::move(seed.value());
    } else {
        const Payload payload = minisign_payload(file_bytes);
        const u8* const blob = payload.data();
        if (form == KeyForm::MinisignPublic) {
            std::memcpy(out.key_id.data(), blob + 2, 8);
            out.public_line = base64_encode({blob, payload.size});
            if (!nevr::parse_minisign_public_key("import", out.public_line).ok())
                return fail<ImportedKey>("PUBLISH.KEY_FORMAT", std::string(kNotAKey));
            return out;
        }
        auto keynum_sk = SecretString::zeroed(kKeynumSkBytes);
        auto checked = SecretString::zeroed(2 + 8 + 64);
        if (!keynum_sk.ok()) return carry<ImportedKey>(keynum_sk.diagnostics());
        if (!checked.ok()) return carry<ImportedKey>(checked.diagnostics());
        u8* ks = keynum_sk.value().bytes().data();
        std::memcpy(ks, blob + kKeynumSkAt, kKeynumSkBytes);
        const bool encrypted = form == KeyForm::MinisignSecretEncrypted;
        if (encrypted) {
            if (!password || password->empty())
                return fail<ImportedKey>("PUBLISH.KEY_PASSWORD", "This minisign key has a password; type it to import the key.");
            const auto params = pick_params(load_le64(blob + kOpsAt), load_le64(blob + kMemAt));
            if (!params)
                return fail<ImportedKey>("PUBLISH.KEY_MEMORY", "This key's password settings ask for more memory or time than minisign's own "
                                                               "default; re-save it with minisign and import it again.");
            auto stream = SecretString::zeroed(kKeynumSkBytes);
            if (!stream.ok()) return carry<ImportedKey>(stream.diagnostics());
            const std::string_view typed = password->view();
            const auto st = scrypt({reinterpret_cast<const u8*>(typed.data()), typed.size()}, {blob + kSaltAt, 32}, params->n,
                                   params->r, params->p, stream.value().bytes());
            if (!st.ok()) return carry<ImportedKey>(st.diagnostics());
            for (std::size_t i = 0; i < kKeynumSkBytes; ++i) ks[i] ^= stream.value().bytes()[i];
        }
        u8* message = checked.value().bytes().data();
        message[0] = 'E';
        message[1] = 'd';
        std::memcpy(message + 2, ks, 8 + 64);
        u8 checksum[32];
        crypto_blake2b(checksum, sizeof checksum, message, 2 + 8 + 64);
        if (!perf::mutant("minisign-skip-checksum") && crypto_verify32(checksum, ks + 72) != 0) {
            if (encrypted) return fail<ImportedKey>("PUBLISH.KEY_PASSWORD", "The password is wrong; nothing was imported.");
            return fail<ImportedKey>("PUBLISH.KEY_CHECKSUM", "The key file is damaged (its checksum does not match); nothing was imported.");
        }
        std::memcpy(out.key_id.data(), ks, 8);
        auto seed = SecretString::copy_of({reinterpret_cast<const char*>(ks) + 8, 32});
        if (!seed.ok()) return carry<ImportedKey>(seed.diagnostics());
        out.seed = std::move(seed.value());
        SigningKey key;
        std::memcpy(key.seed.data(), ks + 8, 32);
        KeyPair kp = derive(key);
        crypto_wipe(kp.secret, sizeof kp.secret);
        crypto_wipe(key.seed.data(), key.seed.size());
        if (crypto_verify32(kp.public_key, ks + 8 + 32) != 0)
            return fail<ImportedKey>("PUBLISH.KEY_CHECKSUM", "The key file is damaged (its public half does not match); nothing was imported.");
    }
    auto key = signing_key_from_seed(out.key_id, *out.seed);
    if (!key.ok()) return carry<ImportedKey>(key.diagnostics());
    out.public_line = public_key_line(key.value());
    static constexpr u8 kProbe[] = {'e', 'c', 'h', 'o', ' ', 'k', 'e', 'y', ' ', 'i', 'm', 'p', 'o', 'r', 't'};
    const std::string sig = sign_minisign(key.value(), kProbe, "import self-test");
    crypto_wipe(key.value().seed.data(), key.value().seed.size());
    if (verify_with(kProbe, sig, out.public_line) != SigResult::Ok)
        return fail<ImportedKey>("PUBLISH.KEY_CHECKSUM", "The key could not sign and verify a test message; nothing was imported.");
    return out;
}

}  // namespace echo::publish
