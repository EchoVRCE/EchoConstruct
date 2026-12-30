#include <echo/quest/row_source.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <fstream>
#include <map>
#include <unordered_map>

#include <echo/distribution/kfclvl_format.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/quest/quest_shader_cache.hpp>

#include "row_source_extract.hpp"

namespace echo::quest {
namespace fs = std::filesystem;
namespace {

using Key = std::pair<u64, u64>;
struct KeyHash {
    std::size_t operator()(const Key& k) const noexcept { return static_cast<std::size_t>(k.first * 0x9E3779B97F4A7C15ull ^ k.second); }
};

std::vector<Diagnostic> missing(std::string message, const fs::path& subject) {
    return {Diagnostic{Severity::Blocking, "QUEST.CORPUS.MISSING", std::move(message), path_utf8(subject), std::nullopt}};
}

bool is_manifest_folder(std::string_view name) {
    return name.size() == 16 && std::all_of(name.begin(), name.end(), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; });
}

class ExtractRowSource final : public RowSource {
public:
    ExtractRowSource(platform::Platform p, std::unordered_map<Key, fs::path, KeyHash> files) : platform_(p), files_(std::move(files)) {
        for (const auto& [key, path] : files_) names_[key.first].push_back(key.second);
        for (auto& [type, names] : names_) std::sort(names.begin(), names.end());
    }
    platform::Platform platform() const noexcept override { return platform_; }
    bool has(u64 type, u64 name) const noexcept override { return files_.contains({type, name}); }
    Result<std::vector<u8>> read(u64 type, u64 name) const override {
        const auto it = files_.find({type, name});
        if (it == files_.end()) return missing("the extract has no such row", fs::path());
        std::ifstream in(it->second, std::ios::binary);
        std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (in.bad()) return missing("the extracted file cannot be read", it->second);
        return bytes;
    }
    std::vector<u64> names_of(u64 type) const override {
        const auto it = names_.find(type);
        return it == names_.end() ? std::vector<u64>{} : it->second;
    }

private:
    platform::Platform                          platform_;
    std::unordered_map<Key, fs::path, KeyHash>  files_;
    std::unordered_map<u64, std::vector<u64>>   names_;
};

class QuestRowSource final : public RowSource {
public:
    explicit QuestRowSource(std::shared_ptr<const QuestSource> source) : source_(std::move(source)) {}
    platform::Platform platform() const noexcept override { return platform::Platform::Android; }
    bool has(u64 type, u64 name) const noexcept override { return source_->has(AndroidKey{type, name}); }
    Result<std::vector<u8>> read(u64 type, u64 name) const override { return source_->read(AndroidKey{type, name}); }
    std::vector<u64> names_of(u64 type) const override {
        const std::span<const AndroidKey> keys = source_->keys();
        const auto first = std::lower_bound(keys.begin(), keys.end(), AndroidKey{type, 0});
        std::vector<u64> out;
        for (auto it = first; it != keys.end() && it->type == type; ++it) out.push_back(it->name);
        return out;
    }

private:
    std::shared_ptr<const QuestSource> source_;
};

}  // namespace

namespace detail {

u64 key_of_stem(std::string_view stem) {
    if (stem.starts_with("0x") || stem.starts_with("0X")) {
        u64                    value = 0;
        const std::string_view digits = stem.substr(2);
        const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), value, 16);
        if (ec == std::errc{} && end == digits.data() + digits.size()) return value;
    }
    return static_cast<u64>(rad_hash(stem));
}

void sort_manifests_main_first(std::vector<fs::path>& manifests) {
    const auto is_main = [](const fs::path& p) {
        const std::string name = path_utf8(p.filename());
        u64 value = 0;
        const auto [end, ec] = std::from_chars(name.data(), name.data() + name.size(), value, 16);
        return ec == std::errc{} && end == name.data() + name.size() && value == kfclvl::kStockManifestMain;
    };
    std::sort(manifests.begin(), manifests.end(), [&](const fs::path& a, const fs::path& b) {
        return is_main(a) != is_main(b) ? is_main(a) : a < b;
    });
}

Result<ExtractRows> open_extract_rows(const fs::path& extract, platform::Platform platform) {
    std::error_code ec;
    if (extract.empty() || !fs::is_directory(extract, ec)) return missing("the extract folder does not exist", extract);
    std::vector<fs::path> manifests;
    for (const fs::directory_entry& d : fs::directory_iterator(extract, ec)) {
        if (d.is_directory(ec) && is_manifest_folder(path_utf8(d.path().filename()))) manifests.push_back(d.path());
    }
    if (manifests.empty()) manifests.push_back(extract);
    sort_manifests_main_first(manifests);

    std::unordered_map<Key, fs::path, KeyHash> files;
    ExtractRows                                out;
    std::vector<std::array<u64, 4>>            records;
    for (const fs::path& manifest : manifests) {
        std::vector<fs::directory_entry> buckets(fs::directory_iterator(manifest, ec), fs::directory_iterator());
        std::sort(buckets.begin(), buckets.end());
        for (const fs::directory_entry& bucket : buckets) {
            if (!bucket.is_directory(ec)) continue;
            const u64 type = detail::key_of_stem(path_utf8(bucket.path().filename()));
            for (const fs::directory_entry& f : fs::directory_iterator(bucket.path(), ec)) {
                if (!f.is_regular_file(ec)) continue;
                const u64 name = detail::key_of_stem(path_utf8(f.path().stem()));
                const u64 size = f.file_size(ec);
                const u64 written = static_cast<u64>(f.last_write_time(ec).time_since_epoch().count());
                if (!files.try_emplace({type, name}, f.path()).second) continue;
                out.keys.push_back({type, name, static_cast<u32>(std::min<u64>(size, ~0u))});
                records.push_back({type, name, size, written});
            }
        }
    }
    if (files.empty()) return missing("the extract holds no files", extract);
    // Directory order is not sorted on every file system; the fingerprint must not depend on it.
    std::sort(records.begin(), records.end());
    const std::span<const u8> sorted(reinterpret_cast<const u8*>(records.data()), records.size() * 32);
    const std::array<std::span<const u8>, 1> parts{sorted};
    out.fingerprint = sha256_parts(parts);
    out.rows = std::make_unique<ExtractRowSource>(platform, std::move(files));
    return out;
}

}  // namespace detail

Result<std::unique_ptr<RowSource>> extract_row_source(const fs::path& extract, platform::Platform platform) {
    Result<detail::ExtractRows> opened = detail::open_extract_rows(extract, platform);
    if (!opened.has_value()) return std::vector<Diagnostic>(opened.diagnostics().begin(), opened.diagnostics().end());
    return std::move(opened.value().rows);
}

std::unique_ptr<RowSource> quest_row_source(std::shared_ptr<const QuestSource> source) {
    return std::make_unique<QuestRowSource>(std::move(source));
}

}  // namespace echo::quest
