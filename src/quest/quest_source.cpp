#include <echo/quest/quest_source.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <process.h>
#include <unordered_map>

#include <miniz.h>
#include <zstd.h>

#include <echo/distribution/engine_mount.hpp>
#include <echo/foundation/app_data.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/quest/combat_layer.hpp>
#include <echo/quest/platform_corpus.hpp>

namespace echo::quest {

namespace fs = std::filesystem;

namespace {

Diagnostic source_refusal(std::string_view code, std::string message, std::string subject) {
    return {Severity::Blocking, "QUEST.SRC." + std::string(code), std::move(message), std::move(subject), {}};
}

template <class T>
Result<T> refused(std::string_view code, std::string message, std::string subject) {
    return Result<T>(std::vector<Diagnostic>{source_refusal(code, std::move(message), std::move(subject))});
}

template <class T, class U>
Result<T> forward(const Result<U>& failed) {
    return Result<T>(std::vector<Diagnostic>(failed.diagnostics().begin(), failed.diagnostics().end()));
}

bool parse_hex16(std::string_view s, u64& out) {
    if (s.size() != 16) return false;
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return std::from_chars(s.data(), s.data() + s.size(), out, 16).ec == std::errc{};
}

bool parse_decimal(std::string_view s, u32& out) {
    if (s.empty() || s.size() > 9) return false;
    return std::from_chars(s.data(), s.data() + s.size(), out).ptr == s.data() + s.size();
}

std::string hex16(u64 v) {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

class FileRange final : public ByteSource {
public:
    FileRange(fs::path path, u64 offset, u64 size) : path_(std::move(path)), offset_(offset), size_(size) {}
    u64 size() const noexcept override { return size_; }
    Result<std::size_t> read_at(u64 offset, std::span<u8> out) const override {
        if (offset > size_) return refused<std::size_t>("DAMAGED", "a read starts past the end of its range", path_utf8(path_));
        const std::size_t n = static_cast<std::size_t>(std::min<u64>(out.size(), size_ - offset));
        std::lock_guard lock(mutex_);
        if (!file_.is_open()) file_.open(path_, std::ios::binary);
        file_.clear();
        file_.seekg(static_cast<std::streamoff>(offset_ + offset));
        if (!file_.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(n))) {
            return refused<std::size_t>("DAMAGED", "the file could not be read", path_utf8(path_));
        }
        return n;
    }

private:
    fs::path              path_;
    u64                   offset_, size_;
    mutable std::mutex    mutex_;
    mutable std::ifstream file_;
};

Result<std::vector<u8>> read_whole(const ByteSource& source, u64 cap, const std::string& subject) {
    if (source.size() > cap) return refused<std::vector<u8>>("LIMIT", "the file is larger than the cap of " + std::to_string(cap) + " bytes", subject);
    std::vector<u8> bytes(static_cast<std::size_t>(source.size()));
    Result<std::size_t> got = source.read_at(0, bytes);
    if (!got.has_value()) return forward<std::vector<u8>>(got);
    if (got.value() != bytes.size()) return refused<std::vector<u8>>("DAMAGED", "the file is shorter than its size", subject);
    return bytes;
}

// The import's own temp folder; removed with everything in it when the source closes or the open fails.
struct TempDir {
    fs::path path;
    ~TempDir() {
        std::error_code ec;
        if (!path.empty()) fs::remove_all(path, ec);
    }
};

Result<std::shared_ptr<TempDir>> make_temp_dir(const fs::path& cache_root) {
    static std::atomic<u32> counter{0};
    std::error_code ec;
    fs::create_directories(cache_root, ec);
    for (int attempt = 0; attempt < 64; ++attempt) {
        auto dir = std::make_shared<TempDir>();
        const fs::path candidate = cache_root / ("src_" + std::to_string(::_getpid()) + "_" + std::to_string(counter++));
        if (fs::create_directory(candidate, ec)) {
            dir->path = candidate;
            return dir;
        }
    }
    return refused<std::shared_ptr<TempDir>>("LIMIT", "no temp folder could be made in the app cache", path_utf8(cache_root));
}

struct InflateBudget {
    std::mutex mutex;
    u64        total{};
};

// A deflated zip entry, inflated once into the import's temp folder on first read, under the §9.4 caps.
class InflatedEntry final : public ByteSource {
public:
    InflatedEntry(std::shared_ptr<mz_zip_archive> zip, std::shared_ptr<std::mutex> zip_mutex, u32 index, u64 declared, u64 stored,
                  std::shared_ptr<TempDir> temp, std::shared_ptr<InflateBudget> budget, SourceLimits limits, std::string name)
        : zip_(std::move(zip)), zip_mutex_(std::move(zip_mutex)), index_(index), declared_(declared), stored_(stored), temp_(std::move(temp)),
          budget_(std::move(budget)), limits_(limits), name_(std::move(name)) {}

    u64 size() const noexcept override { return declared_; }

    Result<std::size_t> read_at(u64 offset, std::span<u8> out) const override {
        std::lock_guard lock(mutex_);
        if (!inflated_) {
            Status s = inflate();
            if (!s.ok()) return Result<std::size_t>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
        }
        return inflated_->read_at(offset, out);
    }

private:
    Status inflate() const {
        const fs::path file = temp_->path / ("entry_" + std::to_string(index_) + ".bin");
        {
            std::lock_guard budget_lock(budget_->mutex);
            if (budget_->total + declared_ > limits_.max_total_bytes) {
                return Status({source_refusal("LIMIT", "inflating this entry would pass the import's cap of " + std::to_string(limits_.max_total_bytes) + " bytes", name_)});
            }
            budget_->total += declared_;
        }
        std::lock_guard zip_lock(*zip_mutex_);
        mz_zip_reader_extract_iter_state* it = mz_zip_reader_extract_iter_new(zip_.get(), index_, 0);
        if (!it) return Status({source_refusal("DAMAGED", "the entry's compressed data cannot be read", name_)});
        std::ofstream sink(file, std::ios::binary);
        std::vector<u8> chunk(1 << 20);
        const u64 ratio_cap = std::max<u64>(stored_, 1) * limits_.max_ratio;
        u64 written = 0;
        bool over = false;
        for (;;) {
            const std::size_t n = mz_zip_reader_extract_iter_read(it, chunk.data(), chunk.size());
            if (n == 0) break;
            written += n;
            if (written > declared_ || written > ratio_cap || written > limits_.max_entry_bytes) {
                over = true;
                break;
            }
            sink.write(reinterpret_cast<const char*>(chunk.data()), static_cast<std::streamsize>(n));
        }
        const bool clean = mz_zip_reader_extract_iter_free(it) != 0;
        sink.close();
        if (over) return Status({source_refusal("LIMIT", "the entry inflates past its declared size or the ratio cap", name_)});
        if (!clean || written != declared_ || !sink) {
            return Status({source_refusal("DAMAGED", "the entry inflates to " + std::to_string(written) + " bytes, not its declared " + std::to_string(declared_), name_)});
        }
        inflated_ = std::make_unique<FileRange>(file, 0, declared_);
        return {};
    }

    std::shared_ptr<mz_zip_archive>       zip_;
    std::shared_ptr<std::mutex>           zip_mutex_;
    u32                                   index_;
    u64                                   declared_, stored_;
    std::shared_ptr<TempDir>              temp_;
    std::shared_ptr<InflateBudget>        budget_;
    SourceLimits                          limits_;
    std::string                           name_;
    mutable std::mutex                    mutex_;
    mutable std::unique_ptr<FileRange>    inflated_;
};

bool is_device_name(std::string_view component) {
    std::string base(component.substr(0, component.find('.')));
    for (char& c : base) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (base == "CON" || base == "PRN" || base == "AUX" || base == "NUL") return true;
    return base.size() == 4 && (base.starts_with("COM") || base.starts_with("LPT")) && base[3] >= '1' && base[3] <= '9';
}

struct TreeFile {
    bool manifest{};
    u64  hash{};
    u32  part{};
};

// Where a zip entry sits in the expected tree: the prefix before "rad15/android/" and the file it names.
struct TreeName {
    std::string prefix;
    TreeFile    file;
};

std::optional<TreeName> tree_name(std::string_view name) {
    constexpr std::string_view kRoot = "rad15/android/";
    const std::size_t at = name.rfind(kRoot);
    if (at == std::string_view::npos || (at != 0 && name[at - 1] != '/')) return std::nullopt;
    const std::string_view rest = name.substr(at + kRoot.size());
    TreeName out{std::string(name.substr(0, at)), {}};
    if (rest.starts_with("manifests/")) {
        out.file.manifest = true;
        if (!parse_hex16(rest.substr(10), out.file.hash)) return std::nullopt;
        return out;
    }
    if (rest.starts_with("packages/")) {
        const std::string_view file = rest.substr(9);
        if (file.size() < 18 || file[16] != '_' || !parse_hex16(file.substr(0, 16), out.file.hash) || !parse_decimal(file.substr(17), out.file.part)) {
            return std::nullopt;
        }
        return out;
    }
    return std::nullopt;
}

struct ManifestState {
    u64                                      hash{};
    dist::Manifest                           manifest;
    std::vector<std::shared_ptr<ByteSource>> parts;
};

struct RowLoc {
    u32 manifest{}, row{};
};

struct AndroidKeyHash {
    std::size_t operator()(const AndroidKey& k) const noexcept { return std::hash<u64>{}(k.type * 0x9e3779b97f4a7c15ull ^ k.name); }
};

// The package files of one tree, by name: manifests by hash, parts by (hash, part).
struct TreeFiles {
    std::map<u64, std::shared_ptr<ByteSource>>                     manifests;
    std::map<std::pair<u64, u32>, std::shared_ptr<ByteSource>>     parts;
};

}  // namespace

std::optional<std::string> safe_entry_name(std::string_view raw) {
    if (raw.empty() || raw.front() == '/') return std::nullopt;
    for (unsigned char c : raw) {
        if (c < 0x20 || c == 0x7f || c == '\\' || c == ':') return std::nullopt;
    }
    std::string_view rest = raw;
    if (rest.back() == '/') rest.remove_suffix(1);
    std::size_t start = 0;
    while (start <= rest.size()) {
        const std::size_t end = std::min(rest.find('/', start), rest.size());
        const std::string_view component = rest.substr(start, end - start);
        if (component.empty() || component == "." || component == ".." || component.back() == '.' || component.back() == ' '
            || is_device_name(component)) {
            return std::nullopt;
        }
        start = end + 1;
    }
    return std::string(raw);
}

Result<std::shared_ptr<ByteSource>> open_file_bytes(const fs::path& path, const SourceLimits& limits) {
    std::error_code ec;
    const u64 size = fs::file_size(path, ec);
    if (ec) return refused<std::shared_ptr<ByteSource>>("NOT_FOUND", "the file cannot be opened", path_utf8(path));
    if (size > limits.max_entry_bytes) {
        return refused<std::shared_ptr<ByteSource>>("LIMIT", "the file is larger than the cap of " + std::to_string(limits.max_entry_bytes) + " bytes", path_utf8(path));
    }
    return std::shared_ptr<ByteSource>(std::make_shared<FileRange>(path, 0, size));
}

struct QuestSource::State {
    QuestSourceInfo                                        info;
    SourceLimits                                           limits;
    std::vector<ManifestState>                             manifests;
    std::unordered_map<AndroidKey, RowLoc, AndroidKeyHash> index;
    std::vector<AndroidKey>                                keys;
    std::shared_ptr<TempDir>                               temp;
    std::shared_ptr<mz_zip_archive>                        zip;

    struct OwnParts {
        u32 manifest{}, first{};
    };
    std::optional<OwnParts> own;   // an overlay's: our pack's parts, `first` and up in that manifest

    u32 part_of(const RowLoc& at) const {
        const dist::Manifest& m = manifests[at.manifest].manifest;
        return m.frames[m.resources[at.row].frame_index].package_path_index;
    }
    bool is_ours(const RowLoc& at) const { return own && at.manifest == own->manifest && part_of(at) >= own->first; }

    struct CachedFrame {
        u32                                     manifest{}, frame{};
        std::shared_ptr<const std::vector<u8>>  bytes;
    };
    mutable std::mutex               cache_mutex;
    mutable std::vector<CachedFrame> cache;   // most recent last; 8 frames
    mutable std::atomic<u64>         frames_decompressed{0};

    Result<std::shared_ptr<const std::vector<u8>>> frame(u32 manifest_index, u32 frame_index) const;
};

Result<std::shared_ptr<const std::vector<u8>>> QuestSource::State::frame(u32 manifest_index, u32 frame_index) const {
    using Frame = std::shared_ptr<const std::vector<u8>>;
    {
        std::lock_guard lock(cache_mutex);
        for (auto it = cache.begin(); it != cache.end(); ++it) {
            if (it->manifest == manifest_index && it->frame == frame_index) {
                CachedFrame hit = *it;
                cache.erase(it);
                cache.push_back(hit);
                return hit.bytes;
            }
        }
    }
    const ManifestState&    m = manifests[manifest_index];
    const dist::FrameEntry& f = m.manifest.frames[frame_index];
    const std::string       subject = hex16(m.hash) + " frame " + std::to_string(frame_index);
    if (f.decompressed_size > limits.max_row_bytes) return refused<Frame>("LIMIT", "the frame is larger than the row cap", subject);
    if (u64{f.decompressed_size} > u64{std::max<u32>(f.compressed_size, 1)} * limits.max_ratio) {
        return refused<Frame>("LIMIT", "the frame inflates past the ratio cap of " + std::to_string(limits.max_ratio), subject);
    }
    std::vector<u8> compressed(f.compressed_size);
    Result<std::size_t> got = m.parts[f.package_path_index]->read_at(f.cumulative_offset, compressed);
    if (!got.has_value()) return forward<Frame>(got);
    if (got.value() != compressed.size()) return refused<Frame>("DAMAGED", "the frame runs past the end of its package part", subject);
    const unsigned long long content = ZSTD_getFrameContentSize(compressed.data(), compressed.size());
    if (content == ZSTD_CONTENTSIZE_ERROR || (content != ZSTD_CONTENTSIZE_UNKNOWN && content != f.decompressed_size)) {
        return refused<Frame>("DAMAGED", "the frame's header disagrees with the manifest's size", subject);
    }
    auto bytes = std::make_shared<std::vector<u8>>(f.decompressed_size);
    const std::size_t n = ZSTD_decompress(bytes->data(), bytes->size(), compressed.data(), compressed.size());
    if (ZSTD_isError(n) || n != bytes->size()) return refused<Frame>("DAMAGED", "the frame does not decompress to its declared size", subject);
    ++frames_decompressed;
    std::lock_guard lock(cache_mutex);
    cache.push_back({manifest_index, frame_index, bytes});
    if (cache.size() > 8) cache.erase(cache.begin());
    return Frame(bytes);
}

namespace {

// Parts below `first_part` are the game's, which a pack's manifest counts but the pack doesn't ship: they stay null.
Result<ManifestState> load_manifest(u64 hash, const ByteSource& file, const TreeFiles& tree, const SourceLimits& limits, u32 first_part = 0) {
    const std::string subject = "manifests/" + hex16(hash);
    constexpr u64 kMaxManifestFileBytes = 64ull << 20;   // the stock main manifest is 0.8 MB
    Result<std::vector<u8>> bytes = read_whole(file, std::min(limits.max_entry_bytes, kMaxManifestFileBytes), subject);
    if (!bytes.has_value()) return forward<ManifestState>(bytes);
    Result<ManifestFile> unwrapped = unwrap_manifest_file(bytes.value());
    if (!unwrapped.has_value()) return refused<ManifestState>("DAMAGED", "the manifest is not a valid manifest file", subject);
    Result<dist::ManifestPayload> payload = dist::read_manifest_payload(unwrapped.value().payload, Platform::Android);
    if (!payload.has_value()) return refused<ManifestState>("DAMAGED", "the manifest's tables do not read as an Android manifest", subject);

    ManifestState m;
    m.hash = hash;
    m.manifest = std::move(payload.value().manifest);
    if (m.manifest.resources.size() > limits.max_entries) {
        return refused<ManifestState>("LIMIT", "the manifest lists more rows than the cap of " + std::to_string(limits.max_entries), subject);
    }
    m.parts.resize(std::min(first_part, m.manifest.package_count));
    for (u32 part = first_part; part < m.manifest.package_count; ++part) {
        const auto it = tree.parts.find({hash, part});
        if (it == tree.parts.end()) return refused<ManifestState>("DAMAGED", "the manifest names package part " + std::to_string(part) + ", which is missing", subject);
        m.parts.push_back(it->second);
    }
    std::vector<bool> referenced(m.manifest.frames.size());
    for (std::size_t i = 0; i < m.manifest.resources.size(); ++i) {
        const dist::ResourceIndexEntry& row = m.manifest.resources[i];
        if (row.frame_index >= m.manifest.frames.size() || u64{row.offset} + row.size > m.manifest.frames[row.frame_index].decompressed_size) {
            return refused<ManifestState>("DAMAGED", "row " + std::to_string(i) + " points outside its frame", subject);
        }
        referenced[row.frame_index] = true;
    }
    for (std::size_t i = 0; i < m.manifest.frames.size(); ++i) {
        const dist::FrameEntry& f = m.manifest.frames[i];
        if (!referenced[i] || f.package_path_index < first_part) continue;
        if (f.package_path_index >= m.parts.size() || u64{f.cumulative_offset} + f.compressed_size > m.parts[f.package_path_index]->size()) {
            return refused<ManifestState>("DAMAGED", "frame " + std::to_string(i) + " lies outside its package part", subject);
        }
        if (f.decompressed_size > limits.max_row_bytes) {
            return refused<ManifestState>("LIMIT", "frame " + std::to_string(i) + " is larger than the row cap of " + std::to_string(limits.max_row_bytes), subject);
        }
    }
    return m;
}

Result<TreeFiles> folder_tree(const fs::path& android, const SourceLimits& limits) {
    TreeFiles tree;
    std::error_code ec;
    for (const char* folder : {"manifests", "packages"}) {
        const bool manifests = folder[0] == 'm';
        for (const fs::directory_entry& entry : fs::directory_iterator(android / folder, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            const std::optional<TreeName> name = tree_name("rad15/android/" + std::string(folder) + "/" + path_utf8(entry.path().filename()));
            if (!name || name->file.manifest != manifests) continue;
            Result<std::shared_ptr<ByteSource>> bytes = open_file_bytes(entry.path(), limits);
            if (!bytes.has_value()) return forward<TreeFiles>(bytes);
            if (manifests) tree.manifests.emplace(name->file.hash, bytes.value());
            else tree.parts.emplace(std::pair{name->file.hash, name->file.part}, bytes.value());
        }
    }
    return tree;
}

bool is_symlink_entry(const mz_zip_archive_file_stat& st) {
    constexpr u32 kTypeMask = 0170000, kSymlink = 0120000;
    return (st.m_version_made_by >> 8) == 3 && ((st.m_external_attr >> 16) & kTypeMask) == kSymlink;
}

// Every entry name is validated; only names in the expected tree are ever opened.
Result<TreeFiles> archive_tree(const fs::path& path, const SourceLimits& limits, QuestSource::State& state) {
    const std::string subject = path_utf8(path);
    struct ZipHandle {
        mz_zip_archive zip{};
        FileRange      file;
        bool           open{};
        ZipHandle(const fs::path& p, u64 size) : file(p, 0, size) {}
        ~ZipHandle() {
            if (open) mz_zip_reader_end(&zip);
        }
    };
    std::error_code ec;
    const u64 archive_size = fs::file_size(path, ec);
    if (ec) return refused<TreeFiles>("NOT_FOUND", "the archive cannot be opened", subject);
    auto handle = std::make_shared<ZipHandle>(path, archive_size);
    handle->zip.m_pIO_opaque = &handle->file;
    handle->zip.m_pRead = [](void* opaque, mz_uint64 offset, void* buf, size_t n) -> size_t {
        const Result<std::size_t> got = static_cast<const FileRange*>(opaque)->read_at(offset, std::span<u8>(static_cast<u8*>(buf), n));
        return got.has_value() ? got.value() : 0;
    };
    handle->open = mz_zip_reader_init(&handle->zip, archive_size, MZ_ZIP_FLAG_DO_NOT_SORT_CENTRAL_DIRECTORY) != 0;
    if (!handle->open) return refused<TreeFiles>("DAMAGED", "the archive's directory cannot be read", subject);
    const std::shared_ptr<mz_zip_archive> zip(handle, &handle->zip);
    const mz_uint count = mz_zip_reader_get_num_files(zip.get());
    if (count > limits.max_entries) return refused<TreeFiles>("LIMIT", "the archive holds more entries than the cap of " + std::to_string(limits.max_entries), subject);

    auto zip_mutex = std::make_shared<std::mutex>();
    auto budget = std::make_shared<InflateBudget>();
    std::map<std::string, TreeFiles> trees;
    std::vector<char> name_buf(4096);
    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat st{};
        if (!mz_zip_reader_file_stat(zip.get(), i, &st)) return refused<TreeFiles>("DAMAGED", "entry " + std::to_string(i) + " cannot be read", subject);
        const mz_uint len = mz_zip_reader_get_filename(zip.get(), i, name_buf.data(), static_cast<mz_uint>(name_buf.size()));
        const std::string_view raw(name_buf.data(), len ? len - 1 : 0);
        const std::optional<std::string> name = safe_entry_name(raw);
        if (!name || is_symlink_entry(st) || st.m_is_encrypted) {
            return refused<TreeFiles>("UNSAFE_ENTRY", "the archive holds an entry that is unsafe to read (" + std::to_string(i) + ")", subject);
        }
        if (st.m_is_directory) continue;
        const std::optional<TreeName> where = tree_name(*name);
        if (!where) continue;
        if (st.m_uncomp_size > limits.max_entry_bytes) {
            return refused<TreeFiles>("LIMIT", *name + " declares " + std::to_string(st.m_uncomp_size) + " bytes, more than the entry cap", subject);
        }
        std::shared_ptr<ByteSource> bytes;
        if (st.m_method == 0) {
            std::array<u8, 30> local{};
            FileRange whole(path, 0, archive_size);
            Result<std::size_t> got = whole.read_at(st.m_local_header_ofs, local);
            if (!got.has_value() || got.value() != local.size() || std::memcmp(local.data(), "PK\x03\x04", 4) != 0 || st.m_comp_size != st.m_uncomp_size) {
                return refused<TreeFiles>("DAMAGED", *name + " has a broken local header", subject);
            }
            const u64 data = st.m_local_header_ofs + 30 + (local[26] | local[27] << 8) + (local[28] | local[29] << 8);
            if (data + st.m_comp_size > archive_size) return refused<TreeFiles>("DAMAGED", *name + " runs past the end of the archive", subject);
            bytes = std::make_shared<FileRange>(path, data, st.m_comp_size);
        } else if (st.m_method == MZ_DEFLATED) {
            if (st.m_uncomp_size > std::max<u64>(st.m_comp_size, 1) * limits.max_ratio) {
                return refused<TreeFiles>("LIMIT", *name + " declares an inflate ratio above " + std::to_string(limits.max_ratio), subject);
            }
            bytes = std::make_shared<InflatedEntry>(zip, zip_mutex, i, st.m_uncomp_size, st.m_comp_size, state.temp, budget, limits, *name);
        } else {
            return refused<TreeFiles>("DAMAGED", *name + " uses a compression method other than store or deflate", subject);
        }
        TreeFiles& tree = trees[where->prefix];
        if (where->file.manifest) tree.manifests.emplace(where->file.hash, bytes);
        else tree.parts.emplace(std::pair{where->file.hash, where->file.part}, bytes);
    }
    std::vector<std::string> candidates;
    for (const auto& [prefix, tree] : trees) {
        if (!tree.manifests.empty()) candidates.push_back(prefix + "rad15/android");
    }
    if (candidates.empty()) {
        return refused<TreeFiles>("NO_ANDROID_DATA",
                                  "the archive holds no rad15/android/manifests folder; an APK holds the game program, not its levels: point at the OBB or the rad15\\android folder",
                                  subject);
    }
    if (candidates.size() > 1) {
        std::string list;
        for (const std::string& c : candidates) list += (list.empty() ? "" : ", ") + c;
        return refused<TreeFiles>("AMBIGUOUS", "the archive holds more than one Quest data folder: " + list, subject);
    }
    state.zip = zip;
    for (auto& [prefix, tree] : trees) {
        if (!tree.manifests.empty()) return std::move(tree);
    }
    return TreeFiles{};
}

std::optional<fs::path> android_dir_of(const fs::path& path) {
    std::error_code ec;
    for (const fs::path& candidate : {path, path / "android", path / "rad15" / "android", path / "data" / "rad15" / "android"}) {
        if (fs::is_directory(candidate / "manifests", ec)) return candidate;
    }
    return std::nullopt;
}

// The package files under `path` (a folder or an archive), recording the kind and any temp folder in `state`.
Result<TreeFiles> open_tree(const fs::path& path, const SourceLimits& limits, const fs::path& cache_dir, QuestSource::State& state) {
    const std::string subject = path_utf8(path);
    std::error_code ec;
    if (!fs::exists(path, ec)) return refused<TreeFiles>("NOT_FOUND", "the Quest game data path does not exist", subject);
    state.limits = limits;
    state.info.path = path;
    Result<TreeFiles> tree;
    if (fs::is_regular_file(path, ec)) {
        state.info.kind = QuestSourceKind::Archive;
        Result<std::shared_ptr<TempDir>> temp = make_temp_dir(cache_dir.empty() ? app_data_root() / "cache" / "quest_source" : cache_dir);
        if (!temp.has_value()) return forward<TreeFiles>(temp);
        state.temp = temp.value();
        tree = archive_tree(path, limits, state);
    } else {
        state.info.kind = QuestSourceKind::Packages;
        const std::optional<fs::path> android = android_dir_of(path);
        if (!android) {
            return refused<TreeFiles>("NO_ANDROID_DATA", "the folder holds no rad15\\android\\manifests folder; point at the rad15\\android folder or an OBB", subject);
        }
        tree = folder_tree(*android, limits);
    }
    if (!tree.has_value()) return tree;
    if (tree.value().manifests.empty()) return refused<TreeFiles>("NO_ANDROID_DATA", "the Quest data folder holds no manifest", subject);
    return tree;
}

Result<std::vector<u8>> state_row(const QuestSource::State& state, u32 manifest_index, u32 row_index) {
    const dist::ResourceIndexEntry& row = state.manifests[manifest_index].manifest.resources[row_index];
    if (row.size > state.limits.max_row_bytes) return refused<std::vector<u8>>("LIMIT", "the row is larger than the row cap", hex16(row.resource_hash));
    Result<std::shared_ptr<const std::vector<u8>>> frame = state.frame(manifest_index, row.frame_index);
    if (!frame.has_value()) return forward<std::vector<u8>>(frame);
    const std::vector<u8>& bytes = *frame.value();
    return std::vector<u8>(bytes.begin() + row.offset, bytes.begin() + row.offset + row.size);
}

// Loads every manifest of `tree` into `state` and indexes the rows. A key two manifests hold must have equal bytes.
Status load_and_index(const TreeFiles& tree, QuestSource::State& state, const std::string& subject) {
    const SourceLimits& limits = state.limits;
    std::size_t total_rows = 0;
    for (const auto& [hash, file] : tree.manifests) {
        Result<ManifestState> m = load_manifest(hash, *file, tree, limits);
        if (!m.has_value()) return Status(std::vector<Diagnostic>(m.diagnostics().begin(), m.diagnostics().end()));
        total_rows += m.value().manifest.resources.size();
        if (total_rows > limits.max_entries) {
            return Status({source_refusal("LIMIT", "the manifests list more rows than the cap of " + std::to_string(limits.max_entries), subject)});
        }
        state.info.manifests.push_back(hex16(hash));
        state.manifests.push_back(std::move(m.value()));
    }

    state.index.reserve(total_rows);
    std::vector<std::pair<RowLoc, RowLoc>> repeated;
    for (u32 mi = 0; mi < state.manifests.size(); ++mi) {
        const std::vector<dist::ResourceIndexEntry>& rows = state.manifests[mi].manifest.resources;
        for (u32 ri = 0; ri < rows.size(); ++ri) {
            const AndroidKey key{rows[ri].type_hash, rows[ri].resource_hash};
            const auto [it, inserted] = state.index.emplace(key, RowLoc{mi, ri});
            if (inserted) state.keys.push_back(key);
            else repeated.emplace_back(it->second, RowLoc{mi, ri});
        }
    }
    for (const auto& [first, second] : repeated) {
        Result<std::vector<u8>> a = state_row(state, first.manifest, first.row);
        Result<std::vector<u8>> b = state_row(state, second.manifest, second.row);
        if (!a.has_value()) return Status(std::vector<Diagnostic>(a.diagnostics().begin(), a.diagnostics().end()));
        if (!b.has_value()) return Status(std::vector<Diagnostic>(b.diagnostics().begin(), b.diagnostics().end()));
        if (a.value() != b.value()) {
            const dist::ResourceIndexEntry& row = state.manifests[first.manifest].manifest.resources[first.row];
            return Status({source_refusal("AMBIGUOUS", "two manifests hold this key with different bytes: " + hex16(row.type_hash) + "/" + hex16(row.resource_hash), subject)});
        }
    }
    std::sort(state.keys.begin(), state.keys.end());
    state.info.rows = state.keys.size();
    state.frames_decompressed = 0;
    std::lock_guard lock(state.cache_mutex);
    state.cache.clear();
    return {};
}

class MemoryBytes final : public ByteSource {
public:
    explicit MemoryBytes(std::vector<u8> bytes) : bytes_(std::move(bytes)) {}
    u64 size() const noexcept override { return bytes_.size(); }
    Result<std::size_t> read_at(u64 offset, std::span<u8> out) const override {
        if (offset > bytes_.size()) return refused<std::size_t>("DAMAGED", "a read starts past the end of the manifest", "manifest");
        const std::size_t n = static_cast<std::size_t>(std::min<u64>(out.size(), bytes_.size() - offset));
        std::memcpy(out.data(), bytes_.data() + offset, n);
        return n;
    }

private:
    std::vector<u8> bytes_;
};

}  // namespace

Result<QuestSource> QuestSource::open(const fs::path& path, const SourceLimits& limits, const fs::path& cache_dir) {
    auto state = std::make_shared<State>();
    Result<TreeFiles> tree = open_tree(path, limits, cache_dir, *state);
    if (!tree.has_value()) return forward<QuestSource>(tree);
    Status loaded = load_and_index(tree.value(), *state, path_utf8(path));
    if (!loaded.ok()) return Result<QuestSource>(std::vector<Diagnostic>(loaded.diagnostics().begin(), loaded.diagnostics().end()));
    return QuestSource(state);
}

// The pack replaces one stock manifest (the one its manifests folder names). Part indices below that manifest's stock
// part count open from `stock_data`, the rest from the pack; nothing is linked, copied or written, on any drive.
Result<QuestSource> open_overlay_source(const fs::path& stock_data, std::span<const u8> our_manifest, const fs::path& our_parts,
                                        const SourceLimits& limits) {
    const std::string subject = path_utf8(our_parts);
    auto state = std::make_shared<QuestSource::State>();
    Result<TreeFiles> stock = open_tree(stock_data, limits, {}, *state);
    if (!stock.has_value()) return forward<QuestSource>(stock);

    std::error_code ec;
    const std::optional<fs::path> ours = android_dir_of(our_parts);
    if (!ours) return refused<QuestSource>("NOT_FOUND", "the pack holds no data\\rad15\\android\\manifests folder", subject);
    std::vector<u64> named;
    for (const fs::directory_entry& entry : fs::directory_iterator(*ours / "manifests", ec)) {
        u64 hash = 0;
        if (entry.is_regular_file(ec) && parse_hex16(path_utf8(entry.path().filename()), hash)) named.push_back(hash);
    }
    if (named.size() != 1) {
        return refused<QuestSource>("AMBIGUOUS", "the pack must name exactly one stock manifest; it names " + std::to_string(named.size()), subject);
    }
    const u64  replaced = named.front();
    const auto stock_file = stock.value().manifests.find(replaced);
    if (stock_file == stock.value().manifests.end()) {
        return refused<QuestSource>("NOT_FOUND", "the pack replaces manifest " + hex16(replaced) + ", which the Quest data does not hold; export again from this Quest data",
                                    subject);
    }
    if (state->info.kind == QuestSourceKind::Packages) {
        const fs::path stock_packages = *android_dir_of(stock_data) / "packages";
        for (const fs::directory_entry& entry : fs::directory_iterator(stock_packages, ec)) {
            if (entry.path().extension() == ".echoconstruct") {
                return refused<QuestSource>("DAMAGED", "the Quest data folder holds an installed EchoConstruct pack (" + path_utf8(entry.path().filename()) +
                                                           "); point at clean stock data", path_utf8(stock_data));
            }
        }
    }
    Result<ManifestState> stock_manifest = load_manifest(replaced, *stock_file->second, stock.value(), limits);
    if (!stock_manifest.has_value()) return forward<QuestSource>(stock_manifest);
    const u32 stock_parts = stock_manifest.value().manifest.package_count;

    TreeFiles merged = stock.value();
    merged.manifests[replaced] = std::make_shared<MemoryBytes>(std::vector<u8>(our_manifest.begin(), our_manifest.end()));
    for (const fs::directory_entry& entry : fs::directory_iterator(*ours / "packages", ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const std::optional<TreeName> name = tree_name("rad15/android/packages/" + path_utf8(entry.path().filename()));
        if (!name || name->file.manifest || name->file.hash != replaced || name->file.part < stock_parts) continue;
        Result<std::shared_ptr<ByteSource>> bytes = open_file_bytes(entry.path(), limits);
        if (!bytes.has_value()) return forward<QuestSource>(bytes);
        merged.parts[{replaced, name->file.part}] = bytes.value();
    }
    Status loaded = load_and_index(merged, *state, subject);
    if (!loaded.ok()) return Result<QuestSource>(std::vector<Diagnostic>(loaded.diagnostics().begin(), loaded.diagnostics().end()));
    const auto live = std::ranges::find(state->manifests, replaced, &ManifestState::hash);
    state->own = QuestSource::State::OwnParts{static_cast<u32>(live - state->manifests.begin()), stock_parts};
    return QuestSource(state);
}

// A manifest names only parts below its own part count, so the stock copy never reaches the pack's added parts.
Result<QuestSource> open_stock_under_pack(const fs::path& installed_data, u64 replaced, std::span<const u8> stock_manifest, const SourceLimits& limits) {
    const std::string subject = path_utf8(installed_data);
    auto state = std::make_shared<QuestSource::State>();
    Result<TreeFiles> tree = open_tree(installed_data, limits, {}, *state);
    if (!tree.has_value()) return forward<QuestSource>(tree);
    TreeFiles files = std::move(tree.value());
    const auto live = files.manifests.find(replaced);
    if (live == files.manifests.end()) {
        return refused<QuestSource>("NOT_FOUND", "the stock manifest copy is for manifest " + hex16(replaced) + ", which the Quest data does not hold", subject);
    }
    live->second = std::make_shared<MemoryBytes>(std::vector<u8>(stock_manifest.begin(), stock_manifest.end()));
    Status loaded = load_and_index(files, *state, subject);
    if (!loaded.ok()) return Result<QuestSource>(std::vector<Diagnostic>(loaded.diagnostics().begin(), loaded.diagnostics().end()));
    return QuestSource(state);
}

Result<QuestSource> lay_combat_over(QuestSource game, const CombatLayer& combat) {
    QuestSource::State&           state = *game.state_;
    const std::string             subject = path_utf8(combat.folder);
    const std::optional<fs::path> android = android_dir_of(combat.folder);
    if (!android) return refused<QuestSource>("NOT_FOUND", "the combat pack holds no data\\rad15\\android\\manifests folder", subject);
    Result<TreeFiles> tree = folder_tree(*android, state.limits);
    if (!tree.has_value()) return forward<QuestSource>(tree);
    if (tree.value().manifests.empty()) return refused<QuestSource>("DAMAGED", "the combat pack holds no manifest", subject);
    for (const auto& [hash, file] : tree.value().manifests) {
        const auto first = tree.value().parts.lower_bound({hash, 0});
        if (first == tree.value().parts.end() || first->first.first != hash) {
            return refused<QuestSource>("DAMAGED", "the combat pack holds no package of its manifest " + hex16(hash), subject);
        }
        const u32             first_part = first->first.second;
        Result<ManifestState> laid = load_manifest(hash, *file, tree.value(), state.limits, first_part);
        if (!laid.has_value()) return forward<QuestSource>(laid);
        const u32 manifest = static_cast<u32>(state.manifests.size());
        state.manifests.push_back(std::move(laid.value()));
        const std::vector<dist::ResourceIndexEntry>& rows = state.manifests.back().manifest.resources;
        for (u32 row = 0; row < rows.size(); ++row) {
            const RowLoc at{manifest, row};
            if (state.part_of(at) < first_part) continue;
            const AndroidKey key{rows[row].type_hash, rows[row].resource_hash};
            const auto [known, added] = state.index.try_emplace(key, at);
            if (added) state.keys.push_back(key);
            else if (!state.is_ours(known->second)) known->second = at;
        }
    }
    std::ranges::sort(state.keys);
    state.info.rows = state.keys.size();
    return game;
}

std::optional<u32> QuestSource::size(AndroidKey key) const noexcept {
    const auto it = state_->index.find(key);
    if (it == state_->index.end()) return std::nullopt;
    return state_->manifests[it->second.manifest].manifest.resources[it->second.row].size;
}

Result<std::vector<u8>> QuestSource::read_row(u32 manifest_index, u32 row_index) const { return state_row(*state_, manifest_index, row_index); }

const QuestSourceInfo& QuestSource::info() const noexcept { return state_->info; }

bool QuestSource::has(AndroidKey key) const noexcept { return state_->index.contains(key); }

Result<std::vector<u8>> QuestSource::read(AndroidKey key) const {
    const auto it = state_->index.find(key);
    if (it == state_->index.end()) return refused<std::vector<u8>>("NOT_FOUND", "the Quest data has no such row", hex16(key.type) + "/" + hex16(key.name));
    return read_row(it->second.manifest, it->second.row);
}

std::span<const AndroidKey> QuestSource::keys() const noexcept { return state_->keys; }

u64 QuestSource::frames_decompressed() const noexcept { return state_->frames_decompressed; }

}  // namespace echo::quest
