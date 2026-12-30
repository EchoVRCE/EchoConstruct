#include <echo/foundation/primitives.hpp>
#include <echo/publish/credentials.hpp>

#include <windows.h>
#include <wincred.h>

#include <atomic>
#include <cctype>
#include <cstring>
#include <optional>

#include <echo/foundation/secret_ranges.hpp>

#include "publish_internal.hpp"

namespace echo::publish {
namespace {

void replace_all(std::string& text, std::string_view needle, std::string_view with) {
    if (needle.empty()) return;
    for (std::size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + with.size()))
        text.replace(at, needle.size(), with);
}

}  // namespace

Result<SecretString> SecretString::zeroed(std::size_t size) {
    SecretString secret;
    if (size == 0) return secret;
    secret.data_ = new char[size]();
    secret.size_ = size;
    secret.slot_ = secret_ranges::add(secret.data_, size);
    if (secret.slot_ < 0) {
        secret.release();
        return detail::fail<SecretString>("PUBLISH.SECRET_GUARD",
                                          "Too many secrets are held at once to keep them out of crash dumps; try again.");
    }
    return secret;
}

Result<SecretString> SecretString::copy_of(std::string_view text) {
    auto secret = zeroed(text.size());
    if (secret.ok() && !text.empty()) std::memcpy(secret.value().data_, text.data(), text.size());
    return secret;
}

SecretString::SecretString(SecretString&& other) noexcept
    : data_(std::exchange(other.data_, nullptr)), size_(std::exchange(other.size_, 0)), slot_(std::exchange(other.slot_, -1)) {}

SecretString& SecretString::operator=(SecretString&& other) noexcept {
    if (this != &other) {
        release();
        data_ = std::exchange(other.data_, nullptr);
        size_ = std::exchange(other.size_, 0);
        slot_ = std::exchange(other.slot_, -1);
    }
    return *this;
}

SecretString::~SecretString() { release(); }

void SecretString::release() noexcept {
    if (data_) {
        SecureZeroMemory(data_, size_);   // wiped before it leaves the registry (secret_ranges.hpp)
        secret_ranges::remove(slot_);
        delete[] data_;
    }
    data_ = nullptr;
    size_ = 0;
    slot_ = -1;
}

std::string masked_key_id(std::string_view key_id) {
    return "\xE2\x80\xA6" + std::string(key_id.substr(key_id.size() > 4 ? key_id.size() - 4 : key_id.size()));
}

std::string redact(std::string_view text, const S3Credentials& credentials) {
    std::string out(text);
    replace_all(out, credentials.secret.view(), "[secret]");
    replace_all(out, credentials.session_token.view(), "[secret]");
    replace_all(out, credentials.access_key_id, masked_key_id(credentials.access_key_id));
    return out;
}

// Environment first (both ECHO_CDN_* set), then the Windows Credential Manager. AWS_* is never read (D5).
namespace {

// The variable's value, read straight into a registered buffer and converted there; nullopt when unset or empty.
std::optional<SecretString> env_secret(const wchar_t* name) {
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed <= 1) return std::nullopt;
    auto wide = SecretString::zeroed(std::size_t(needed) * sizeof(wchar_t));
    if (!wide.ok()) return std::nullopt;
    auto* chars = reinterpret_cast<wchar_t*>(wide.value().bytes().data());
    const DWORD got = GetEnvironmentVariableW(name, chars, needed);
    if (got == 0 || got >= needed) return std::nullopt;
    const int n = WideCharToMultiByte(CP_UTF8, 0, chars, static_cast<int>(got), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::nullopt;
    auto utf8 = SecretString::zeroed(std::size_t(n));
    if (!utf8.ok()) return std::nullopt;
    WideCharToMultiByte(CP_UTF8, 0, chars, static_cast<int>(got), reinterpret_cast<char*>(utf8.value().bytes().data()), n, nullptr, nullptr);
    return std::move(utf8.value());
}

std::string endpoint_host(std::string_view endpoint) {
    std::string_view rest = endpoint;
    if (const std::size_t scheme = rest.find("://"); scheme != std::string_view::npos) rest.remove_prefix(scheme + 3);
    std::string host(rest.substr(0, rest.find_first_of("/?#")));
    for (char& c : host) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return host;
}

std::wstring widen(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string narrow(const wchar_t* s) {
    if (!s || !*s) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(n > 0 ? n - 1 : 0), '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n, nullptr, nullptr);
    return out;
}

bool environment_set() {
    return GetEnvironmentVariableW(L"ECHO_CDN_ACCESS_KEY_ID", nullptr, 0) > 1 &&
           GetEnvironmentVariableW(L"ECHO_CDN_SECRET_ACCESS_KEY", nullptr, 0) > 1;
}

}  // namespace

std::wstring credential_target(const S3Settings& settings) {
    return L"EchoConstruct/cdn-upload/" + widen(endpoint_host(settings.endpoint)) + L"/" + widen(settings.bucket);
}

Result<std::pair<S3Credentials, CredSource>> find_credentials(const S3Settings& settings) {
    using Out = std::pair<S3Credentials, CredSource>;
    if (environment_set()) {
        auto key_id = env_secret(L"ECHO_CDN_ACCESS_KEY_ID");
        auto secret = env_secret(L"ECHO_CDN_SECRET_ACCESS_KEY");
        if (key_id && secret) {
            S3Credentials credentials;
            credentials.access_key_id = std::string(key_id->view());
            credentials.secret = std::move(*secret);
            if (auto token = env_secret(L"ECHO_CDN_SESSION_TOKEN")) credentials.session_token = std::move(*token);
            return Out(std::move(credentials), CredSource::Environment);
        }
    }
    PCREDENTIALW stored = nullptr;
    if (CredReadW(credential_target(settings).c_str(), CRED_TYPE_GENERIC, 0, &stored)) {
        auto secret = SecretString::copy_of({reinterpret_cast<const char*>(stored->CredentialBlob), stored->CredentialBlobSize});
        S3Credentials credentials;
        credentials.access_key_id = narrow(stored->UserName);
        if (stored->CredentialBlob) SecureZeroMemory(stored->CredentialBlob, stored->CredentialBlobSize);
        CredFree(stored);
        if (!secret.ok()) return detail::carry<Out>(secret.diagnostics());
        credentials.secret = std::move(secret.value());
        if (!credentials.access_key_id.empty() && !credentials.secret.empty()) return Out(std::move(credentials), CredSource::CredentialManager);
    }
    return detail::fail<Out>("PUBLISH.REMOTE_NO_CREDENTIALS",
                             "Set the bucket's access key in Publish -> Set credentials (or the ECHO_CDN_* environment variables).");
}

CredSource credential_source(const S3Settings& settings) {
    if (environment_set()) return CredSource::Environment;
    PCREDENTIALW stored = nullptr;
    if (!CredReadW(credential_target(settings).c_str(), CRED_TYPE_GENERIC, 0, &stored)) return CredSource::None;
    if (stored->CredentialBlob) SecureZeroMemory(stored->CredentialBlob, stored->CredentialBlobSize);
    CredFree(stored);
    return CredSource::CredentialManager;
}

Status save_credentials(const S3Settings& settings, std::string_view key_id, std::string_view secret) {
    if (key_id.empty() || secret.empty())
        return detail::fail_status("PUBLISH.REMOTE_NO_CREDENTIALS", "Enter both the access key id and the secret.");
    if (secret.size() > CRED_MAX_CREDENTIAL_BLOB_SIZE)
        return detail::fail_status("PUBLISH.REMOTE_SETTINGS", "The secret is longer than Windows can store.");
    std::wstring target = credential_target(settings), user = widen(key_id);
    CREDENTIALW credential{};
    credential.Type = CRED_TYPE_GENERIC;
    credential.TargetName = target.data();
    credential.UserName = user.data();
    credential.CredentialBlob = reinterpret_cast<LPBYTE>(const_cast<char*>(secret.data()));
    credential.CredentialBlobSize = static_cast<DWORD>(secret.size());
    credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
    if (!CredWriteW(&credential, 0))
        return detail::fail_status("PUBLISH.REMOTE_CREDENTIALS", "Windows could not save the credentials (error " + std::to_string(GetLastError()) + ").");
    return {};
}

namespace {
std::atomic<bool> g_test_signing_namespace{false};
}

void use_test_signing_namespace(bool on) { g_test_signing_namespace.store(on); }

std::wstring test_signing_run_prefix() {
    static const std::wstring prefix = [] {
        FILETIME created{}, unused{};
        GetProcessTimes(GetCurrentProcess(), &created, &unused, &unused, &unused);
        const u64         start = u64{created.dwHighDateTime} << 32 | created.dwLowDateTime;
        std::array<u8, 8> start_bytes{};
        for (std::size_t i = 0; i < 8; ++i) start_bytes[i] = static_cast<u8>(start >> (56 - 8 * i));
        return L"EchoConstruct-test/run-" + std::to_wstring(GetCurrentProcessId()) + L"-" + widen(hex_of(start_bytes)) + L"/";
    }();
    return prefix;
}

std::wstring signing_key_target(const std::array<u8, 8>& key_id) {
    return (g_test_signing_namespace.load() ? test_signing_run_prefix() : std::wstring(L"EchoConstruct/")) + L"publish-signing/" + widen(hex_of(key_id));
}

Result<SecretString> read_secret_file(const std::filesystem::path& path, std::size_t cap) {
    const auto refused = [&] { return detail::fail<SecretString>("PUBLISH.KEY", "The key file is missing or cannot be read.", echo::path_utf8(path)); };
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return refused();
    struct Closer { HANDLE h; ~Closer() { CloseHandle(h); } } closer{file};
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 || static_cast<u64>(size.QuadPart) > cap) return refused();
    auto buffer = SecretString::zeroed(static_cast<std::size_t>(size.QuadPart));
    if (!buffer.ok()) return buffer;
    DWORD got = 0;
    if (!ReadFile(file, buffer.value().bytes().data(), static_cast<DWORD>(size.QuadPart), &got, nullptr) || got != size.QuadPart) return refused();
    return buffer;
}

Status save_signing_key(const std::array<u8, 8>& key_id, const SecretString& seed) {
    if (seed.size() != 32) return detail::fail_status("PUBLISH.KEY_FORMAT", "A signing seed is 32 bytes.");
    auto blob = SecretString::zeroed(8 + 32);
    if (!blob.ok()) return detail::carry_status(blob.diagnostics());
    u8* bytes = blob.value().bytes().data();
    std::memcpy(bytes, key_id.data(), 8);
    std::memcpy(bytes + 8, seed.view().data(), 32);
    std::wstring target = signing_key_target(key_id), user = L"publish-signing";
    CREDENTIALW credential{};
    credential.Type = CRED_TYPE_GENERIC;
    credential.TargetName = target.data();
    credential.UserName = user.data();
    credential.CredentialBlob = bytes;
    credential.CredentialBlobSize = 8 + 32;
    credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
    if (!CredWriteW(&credential, 0))
        return detail::fail_status("PUBLISH.SIGNING_KEY_STORE", "Windows could not save the signing key (error " + std::to_string(GetLastError()) + ").");
    return {};
}

Result<SecretString> load_signing_key(const std::array<u8, 8>& key_id) {
    PCREDENTIALW stored = nullptr;
    if (!CredReadW(signing_key_target(key_id).c_str(), CRED_TYPE_GENERIC, 0, &stored))
        return detail::fail<SecretString>("PUBLISH.SIGNING_KEY_MISSING", "Signing key " + hex_of(key_id) +
                                                                              " is not in this PC's Credential Manager; import it again.");
    const bool matches = stored->CredentialBlob && stored->CredentialBlobSize == 8 + 32 && std::memcmp(stored->CredentialBlob, key_id.data(), 8) == 0;
    auto seed = matches ? SecretString::copy_of({reinterpret_cast<const char*>(stored->CredentialBlob) + 8, 32})
                        : detail::fail<SecretString>("PUBLISH.SIGNING_KEY_MISSING", "The Credential Manager entry for signing key " +
                                                                                       hex_of(key_id) + " is not one the editor wrote; import the key again.");
    if (stored->CredentialBlob) SecureZeroMemory(stored->CredentialBlob, stored->CredentialBlobSize);
    CredFree(stored);
    return seed;
}

Status forget_signing_key(const std::array<u8, 8>& key_id) {
    if (!CredDeleteW(signing_key_target(key_id).c_str(), CRED_TYPE_GENERIC, 0) && GetLastError() != ERROR_NOT_FOUND)
        return detail::fail_status("PUBLISH.SIGNING_KEY_STORE", "Windows could not remove the signing key (error " + std::to_string(GetLastError()) + ").");
    return {};
}

Status forget_credentials(const S3Settings& settings) {
    if (!CredDeleteW(credential_target(settings).c_str(), CRED_TYPE_GENERIC, 0) && GetLastError() != ERROR_NOT_FOUND)
        return detail::fail_status("PUBLISH.REMOTE_CREDENTIALS", "Windows could not remove the credentials (error " + std::to_string(GetLastError()) + ").");
    return {};
}

}  // namespace echo::publish
