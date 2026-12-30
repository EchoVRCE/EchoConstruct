#include <windows.h>
#include <algorithm>
#include <echo/publish/publish.hpp>
#include "publish_internal.hpp"

namespace echo::publish {
using namespace detail;

namespace {

bool valid_key(std::string_view key) {
    if (key.empty() || key.front() == '/' || key.back() == '/' || key.find("..") != std::string_view::npos) return false;
    for (const char c : key) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '/' || c == '-';
        if (!ok) return false;
    }
    return true;
}

// Holds an exclusive handle on <root>/.lock so a compare and its rename are one step across processes.
class DirLock {
public:
    explicit DirLock(const std::filesystem::path& root) {
        const auto path = root / ".lock";
        for (int attempt = 0; attempt < 200 && handle_ == INVALID_HANDLE_VALUE; ++attempt) {
            handle_ = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (handle_ == INVALID_HANDLE_VALUE) Sleep(25);
        }
    }
    ~DirLock() { if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_); }
    DirLock(const DirLock&) = delete;
    DirLock& operator=(const DirLock&) = delete;
    bool held() const { return handle_ != INVALID_HANDLE_VALUE; }
private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};

class DirStore final : public BlobStore {
public:
    explicit DirStore(std::filesystem::path root) : root_(std::move(root)) {}

    Result<bool> exists(std::string_view key) override {
        if (!valid_key(key)) return bad_key<bool>(key);
        std::error_code ec;
        return std::filesystem::is_regular_file(path_of(key), ec);
    }

    Result<std::optional<StoredObject>> get(std::string_view key) override {
        if (!valid_key(key)) return bad_key<std::optional<StoredObject>>(key);
        const auto path = path_of(key);
        std::error_code ec;
        if (!std::filesystem::is_regular_file(path, ec)) return std::optional<StoredObject>{};
        StoredObject object;
        const auto size = std::filesystem::file_size(path, ec);
        if (ec || !read_range(path, 0, size, &object.bytes)) {
            return fail<std::optional<StoredObject>>("PUBLISH.STORE_READ", "A stored object could not be read.", std::string(key));
        }
        object.etag = hex_of(sha256_of(object.bytes));
        return std::optional<StoredObject>(std::move(object));
    }

    Status put(std::string_view key, std::span<const u8> bytes, std::string_view, std::optional<std::string> if_match) override {
        if (!valid_key(key)) return carry_status(bad_key<bool>(key).diagnostics());
        const auto path = path_of(key);
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        auto tmp = path;
        tmp += L".tmp" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(GetCurrentThreadId());
        {
            File out(tmp, L"wb");
            if (!out || (!bytes.empty() && std::fwrite(bytes.data(), 1, bytes.size(), out.f) != bytes.size())) {
                return fail_status("PUBLISH.STORE_WRITE", "An object could not be written to the directory store.", std::string(key));
            }
        }
        DirLock lock(root_);
        if (!lock.held()) {
            std::filesystem::remove(tmp, ec);
            return fail_status("PUBLISH.STORE_WRITE", "The directory store's lock is held by another writer.", std::string(key));
        }
        if (if_match) {
            const auto current = get(key);
            if (!current.ok()) {
                std::filesystem::remove(tmp, ec);
                return carry_status(current.diagnostics());
            }
            const bool matches = if_match->empty() ? !current.value().has_value()
                                                   : current.value().has_value() && current.value()->etag == *if_match;
            if (!matches) {
                std::filesystem::remove(tmp, ec);
                return fail_status("PUBLISH.PRECONDITION", "The object changed since it was read (If-Match).", std::string(key));
            }
        }
        if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            std::filesystem::remove(tmp, ec);
            return fail_status("PUBLISH.STORE_WRITE", "An object could not be renamed into place.", std::string(key));
        }
        return {};
    }

    Result<std::vector<std::string>> guild_ids() override {
        std::vector<std::string> ids;
        std::error_code ec;
        std::filesystem::directory_iterator it(root_ / "guilds", ec);
        if (ec) {
            if (ec == std::errc::no_such_file_or_directory) return ids;
            return fail<std::vector<std::string>>("PUBLISH.STORE_READ", "The bucket's guilds folder could not be listed.", "guilds");
        }
        for (; it != std::filesystem::directory_iterator(); it.increment(ec)) {
            std::error_code entry_ec;
            const bool has_manifest = std::filesystem::is_regular_file(it->path() / "manifest", entry_ec);
            if (entry_ec) return fail<std::vector<std::string>>("PUBLISH.STORE_READ", "A guild's folder could not be read.", "guilds");
            if (!has_manifest) continue;
            const std::u8string name = it->path().filename().u8string();
            const std::string text(name.begin(), name.end());
            ids.push_back(normalize_guild_id(text).value_or(text));   // the folder is case-insensitive, nevr's ids are lower case
        }
        if (ec) return fail<std::vector<std::string>>("PUBLISH.STORE_READ", "The bucket's guilds folder could not be listed.", "guilds");
        std::sort(ids.begin(), ids.end());
        return ids;
    }

private:
    std::filesystem::path path_of(std::string_view key) const { return root_ / std::filesystem::path(std::string(key)); }
    template <class T>
    static Result<T> bad_key(std::string_view key) {
        return fail<T>("PUBLISH.STORE_KEY", "A store key is outside [a-z0-9_./-] or climbs out of the root.", std::string(key));
    }
    std::filesystem::path root_;
};

}  // namespace

std::unique_ptr<BlobStore> dir_store(const std::filesystem::path& root) { return std::make_unique<DirStore>(root); }

}  // namespace echo::publish
