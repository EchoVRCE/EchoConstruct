#pragma once
#include <array>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <echo/publish/remote.hpp>

// The bucket credential (CDN_UPLOAD_DESIGN §4.4, §5.3). Never on disk in plain text anywhere we write.
namespace echo::publish {

// Heap buffer allocated once at its final size, registered with echo::secret_ranges for its whole life; move-only;
// SecureZeroMemory + unregister on destroy. Construction fails (PUBLISH.SECRET_GUARD) if the registry is full.
class SecretString {
public:
    SecretString() = default;
    static Result<SecretString> copy_of(std::string_view text);
    static Result<SecretString> zeroed(std::size_t size);   // for buffers filled in place (the HMAC chain)
    SecretString(SecretString&&) noexcept;
    SecretString& operator=(SecretString&&) noexcept;
    SecretString(const SecretString&) = delete;
    SecretString& operator=(const SecretString&) = delete;
    ~SecretString();

    std::string_view view() const noexcept { return {data_, size_}; }
    std::span<u8>    bytes() noexcept { return {reinterpret_cast<u8*>(data_), size_}; }
    std::size_t      size() const noexcept { return size_; }
    bool             empty() const noexcept { return size_ == 0; }

private:
    void release() noexcept;
    char*       data_ = nullptr;
    std::size_t size_ = 0;
    int         slot_ = -1;
};

struct S3Credentials { std::string access_key_id; SecretString secret, session_token; };
enum class CredSource : u8 { None, Environment, CredentialManager };
std::wstring credential_target(const S3Settings&);
Result<std::pair<S3Credentials, CredSource>> find_credentials(const S3Settings&);   // REMOTE_NO_CREDENTIALS
CredSource credential_source(const S3Settings&);     // never returns the secret
std::string masked_key_id(std::string_view);         // "…WXYZ"
Status save_credentials(const S3Settings&, std::string_view key_id, std::string_view secret);
Status forget_credentials(const S3Settings&);
std::string redact(std::string_view text, const S3Credentials&);

// Rev 3a (R3.9.4): a key the user imports, converted from any KeyForm. Messages name the accepted forms or the rule,
// never file content. PUBLISH.KEY_FORMAT | KEY_PASSWORD | KEY_CHECKSUM | KEY_MEMORY. Implemented in sign.cpp.
struct ImportedKey { std::array<u8, 8> key_id{}; std::string public_line; std::optional<SecretString> seed; };   // no seed for MinisignPublic
Result<ImportedKey> import_key_bytes(std::span<const u8> file_bytes, const SecretString* password);
// A key file's bytes, read straight into a registered buffer (audit F3): no stream or CRT buffer ever holds them. Refused
// (PUBLISH.KEY) when the file is missing, unreadable or larger than `cap`.
Result<SecretString> read_secret_file(const std::filesystem::path& path, std::size_t cap);

// Rev 3a (R3.9.1): the signing seed's only home, Credential Manager target EchoConstruct/publish-signing/<16 hex>,
// holding the 8-byte key id and the 32-byte seed. load_signing_key returns the seed (PUBLISH.SIGNING_KEY_MISSING).
std::wstring signing_key_target(const std::array<u8, 8>& key_id);
Status save_signing_key(const std::array<u8, 8>& key_id, const SecretString& seed);
Result<SecretString> load_signing_key(const std::array<u8, 8>& key_id);
Status forget_signing_key(const std::array<u8, 8>& key_id);
// Tests only (audit F6): true moves the targets above under EchoConstruct-test/, so no test reads or writes a real key.
void use_test_signing_namespace(bool on);
// The test namespace's prefix for this process: EchoConstruct-test/run-<pid>-<process start, 16 hex>/. Each run's
// keys are its own, and a later run can tell a dead run's leftovers from a live run's keys.
std::wstring test_signing_run_prefix();

}  // namespace echo::publish
