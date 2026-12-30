#pragma once
#include <cstdio>
#include <set>
#include <string>
#include <string_view>
#include <echo/publish/publish.hpp>

struct yyjson_val;

namespace echo::publish::detail {

inline Diagnostic blocking(std::string code, std::string message, std::string subject = {}) {
    return Diagnostic{Severity::Blocking, std::move(code), std::move(message), std::move(subject), std::nullopt};
}
template <class T>
Result<T> fail(std::string code, std::string message, std::string subject = {}) {
    return Result<T>(std::vector<Diagnostic>{blocking(std::move(code), std::move(message), std::move(subject))});
}
inline Status fail_status(std::string code, std::string message, std::string subject = {}) {
    return Status(std::vector<Diagnostic>{blocking(std::move(code), std::move(message), std::move(subject))});
}
template <class T>
Result<T> carry(std::span<const Diagnostic> d) { return Result<T>(std::vector<Diagnostic>(d.begin(), d.end())); }
inline Status carry_status(std::span<const Diagnostic> d) { return Status(std::vector<Diagnostic>(d.begin(), d.end())); }

// One BCrypt SHA-256 object, reused across calls.
class Sha256Hasher {
public:
    Sha256Hasher();
    ~Sha256Hasher();
    Sha256Hasher(const Sha256Hasher&) = delete;
    Sha256Hasher& operator=(const Sha256Hasher&) = delete;
    void update(std::span<const u8>);
    Sha256 finish();   // resets for the next message
private:
    void* alg_ = nullptr;
    void* hash_ = nullptr;
};
Sha256 sha256_of(std::span<const u8>);

std::string base64_encode(std::span<const u8>);
std::vector<u8> base64_decode(std::string_view);   // empty on a bad character
std::optional<std::size_t> base64_decode_into(std::string_view, std::span<u8> out);   // nullopt on a bad character or a short out

enum class SigResult { Ok, Malformed, WrongKey, BadSignature };
// Verifies minisign ED text over body against one public key line; the key id is returned when the text parses.
SigResult verify_with(std::span<const u8> body, std::string_view sig_text, std::string_view public_key_line,
                      std::array<u8, 8>* key_id_out = nullptr);

// The signed object is the minisig text, a line "--", then the body.
bool split_signed_object(std::span<const u8> object, std::string* sig_text, std::vector<u8>* body);

// Re-checks package.json's derived[] and rekeyed[] against PC4's structure and caps, the platform's own stock list
// (`own`), and every byte they carry against `shipped`. Adds each rekeyed hash to script_hashes.
Status check_recipes(yyjson_val* root, std::span<const u8> recipe_member, bool has_recipe_member, const StockList& shipped,
                     const StockList& own, std::set<u64>& script_hashes);

std::string utc_stamp(std::chrono::system_clock::time_point);   // YYYY-MM-DDTHH:MM:SSZ
std::optional<std::chrono::system_clock::time_point> parse_utc_stamp(std::string_view);

// RAII FILE*, opened by wide path.
struct File {
    std::FILE* f = nullptr;
    File(const std::filesystem::path& p, const wchar_t* mode) { _wfopen_s(&f, p.c_str(), mode); }
    ~File() { if (f) std::fclose(f); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    explicit operator bool() const { return f != nullptr; }
};
bool read_range(const std::filesystem::path&, u64 offset, u64 size, std::vector<u8>* out);

}  // namespace echo::publish::detail
