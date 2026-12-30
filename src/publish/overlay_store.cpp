#include <echo/publish/upload.hpp>

#include <algorithm>
#include <map>
#include <mutex>

#include "publish_internal.hpp"

// The Publish dry run's store: reads fall through to the folder, writes stay in memory. A piece or thumbnail
// (application/octet-stream under blobs/) keeps only its size and hash, so a dry run of a large package costs no RAM.
namespace echo::publish {
using namespace detail;

namespace {

struct Written {
    std::vector<u8> bytes;
    bool size_only = false;
    u64 size = 0;
    std::string etag;
};

class OverlayStore final : public BlobStore {
public:
    explicit OverlayStore(BlobStore& base) : base_(base) {}

    Result<bool> exists(std::string_view key) override {
        {
            std::lock_guard lock(mutex_);
            if (written_.count(std::string(key))) return true;
        }
        return base_.exists(key);
    }

    Result<std::optional<StoredObject>> get(std::string_view key) override {
        {
            std::lock_guard lock(mutex_);
            if (const auto it = written_.find(std::string(key)); it != written_.end()) {
                if (it->second.size_only)
                    return fail<std::optional<StoredObject>>("PUBLISH.DRY_RUN", "The dry run kept only the size of this piece.",
                                                             std::string(key));
                return std::optional<StoredObject>(StoredObject{it->second.bytes, it->second.etag});
            }
        }
        return base_.get(key);
    }

    Status put(std::string_view key, std::span<const u8> bytes, std::string_view content_type,
               std::optional<std::string> if_match) override {
        std::lock_guard lock(mutex_);
        if (if_match) {
            std::optional<std::string> current;
            if (const auto it = written_.find(std::string(key)); it != written_.end()) {
                current = it->second.etag;
            } else {
                const auto object = base_.get(key);
                if (!object.ok()) return carry_status(object.diagnostics());
                if (object.value()) current = object.value()->etag;
            }
            const bool holds = if_match->empty() ? !current.has_value() : current == *if_match;
            if (!holds) return fail_status("PUBLISH.PRECONDITION", "The object changed since it was read.", std::string(key));
        }
        Written w;
        w.size = bytes.size();
        w.etag = hex_of(sha256_of(bytes));
        w.size_only = key.starts_with("blobs/") && content_type == "application/octet-stream";
        if (!w.size_only) w.bytes.assign(bytes.begin(), bytes.end());
        written_[std::string(key)] = std::move(w);
        return {};
    }

    Result<std::vector<std::string>> guild_ids() override {
        auto ids = base_.guild_ids();
        if (!ids.ok()) return ids;
        std::lock_guard lock(mutex_);
        for (const auto& [key, w] : written_) {
            constexpr std::string_view kPrefix = "guilds/", kSuffix = "/manifest";
            const std::string_view k = key;
            if (k.size() <= kPrefix.size() + kSuffix.size() || !k.starts_with(kPrefix) || !k.ends_with(kSuffix)) continue;
            std::string id(k.substr(kPrefix.size(), k.size() - kPrefix.size() - kSuffix.size()));
            if (std::find(ids.value().begin(), ids.value().end(), id) == ids.value().end()) ids.value().push_back(std::move(id));
        }
        std::sort(ids.value().begin(), ids.value().end());
        return ids;
    }

private:
    BlobStore& base_;
    std::mutex mutex_;
    std::map<std::string, Written, std::less<>> written_;
};

}  // namespace

std::unique_ptr<BlobStore> overlay_store(BlobStore& base) { return std::make_unique<OverlayStore>(base); }

}  // namespace echo::publish
