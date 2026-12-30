#include <echo/distribution/install_detect.hpp>
#include <echo/foundation/app_data.hpp>
#include <echo/foundation/data_overlay.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <cstring>
#include <cwctype>
#include <optional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>

#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>

#include <zstd.h>

#include <echo/foundation/app_data.hpp>
#include <echo/distribution/owned_dir.hpp>
#include <echo/distribution/play.hpp>

namespace echo::dist {
namespace {

namespace fs = std::filesystem;

Diagnostic refusal(std::string code, std::string message, std::string subject = {}) {
    return {Severity::Blocking, "SETUP." + std::move(code), std::move(message), std::move(subject), {}};
}

// Sizes read from the game's files are bounded before anything is allocated from them. The stock
// manifest payload is a few MB and its frames are far smaller than this.
constexpr u64 kMaxManifestPayload = 256ull << 20;
constexpr u64 kMaxFrameBytes = 256ull << 20;

struct TypeName {
    u64         hash;
    const char* name;
};
constexpr TypeName kTypeNames[] = {
#include "corpus_type_names.inc"
};
constexpr TypeName kResourceNames[] = {
#include "corpus_resource_names.inc"
};

const char* find_name(std::span<const TypeName> table, u64 hash) {
    const auto at = std::lower_bound(table.begin(), table.end(), hash, [](const TypeName& t, u64 h) { return t.hash < h; });
    return at != table.end() && at->hash == hash ? at->name : nullptr;
}

u32 read_u32(std::span<const u8> bytes, std::size_t at) {
    u32 value = 0;
    std::memcpy(&value, bytes.data() + at, sizeof value);
    return value;
}

u64 read_u64(std::span<const u8> bytes, std::size_t at) {
    u64 value = 0;
    std::memcpy(&value, bytes.data() + at, sizeof value);
    return value;
}

std::string hex16(u64 value) {
    char text[24];
    std::snprintf(text, sizeof text, "0x%016llX", static_cast<unsigned long long>(value));
    return text;
}

// Only the tables, read by their counts. `read_manifest_payload` also refuses anything it could not
// re-emit byte for byte, and installs written by other tools differ there: one on the dev PC carries
// {.., 1<<32, 32, count, count} descriptors, a 0x80000 block size and 69,935 rows.
Result<Manifest> read_manifest_tables(std::span<const u8> payload, const std::string& subject) {
    constexpr std::size_t kHeader = 192;
    constexpr std::size_t kStrides[3] = {32, 40, 16};
    constexpr std::size_t kDescriptors[3] = {8, 72, 136};
    const auto damaged = [&] {
        return std::vector{refusal("MANIFEST_DAMAGED", "the game's manifest file could not be read; repair the game in the Oculus app", subject)};
    };
    if (payload.size() < kHeader) return damaged();
    u64 counts[3] = {};
    // Descriptor: {u64, u64 total, u64, u64, u64, u64 capacity, u64 count}; total = capacity * stride, and
    // the tables are packed by count (a stock 2b47 manifest has capacity 32 and count 21 frames).
    for (std::size_t i = 0; i < 3; ++i) {
        const u64 capacity = read_u64(payload, kDescriptors[i] + 40);
        counts[i] = read_u64(payload, kDescriptors[i] + 48);
        if (capacity > payload.size() || counts[i] > capacity || read_u64(payload, kDescriptors[i] + 8) != capacity * kStrides[i]) return damaged();
    }
    const u64 resources_at = kHeader;
    const u64 frames_at = resources_at + counts[0] * kStrides[0] + counts[1] * kStrides[1];
    if (frames_at + counts[2] * kStrides[2] > payload.size()) return damaged();

    Manifest manifest;
    manifest.package_count = read_u32(payload, 0);
    manifest.block_size = read_u32(payload, 4);
    manifest.resources.resize(static_cast<std::size_t>(counts[0]));
    for (std::size_t i = 0; i < manifest.resources.size(); ++i) {
        const std::size_t at = static_cast<std::size_t>(resources_at) + i * kStrides[0];
        manifest.resources[i] = {read_u64(payload, at), read_u64(payload, at + 8), read_u32(payload, at + 16),
                                 read_u32(payload, at + 20), read_u32(payload, at + 24), read_u32(payload, at + 28)};
    }
    manifest.frames.resize(static_cast<std::size_t>(counts[2]));
    for (std::size_t i = 0; i < manifest.frames.size(); ++i) {
        const std::size_t at = static_cast<std::size_t>(frames_at) + i * kStrides[2];
        manifest.frames[i] = {read_u32(payload, at), read_u32(payload, at + 4), read_u32(payload, at + 8), read_u32(payload, at + 12)};
    }
    return manifest;
}

Result<Manifest> parse_manifest_file(std::span<const u8> bytes, const fs::path& file) {
    const std::string subject = echo::path_utf8(file);
    if (bytes.size() < 24) return std::vector{refusal("MANIFEST_SHORT", "the game's manifest file is too short to read", subject)};
    const u64 payload_size = read_u64(bytes, 8);
    const u64 stored_size = read_u64(bytes, 16);
    if (stored_size > bytes.size() - 24) {
        return std::vector{refusal("MANIFEST_SHORT", "the game's manifest file is cut short", subject)};
    }
    if (payload_size > kMaxManifestPayload) {
        return std::vector{refusal("MANIFEST_DAMAGED", "the game's manifest file declares an impossible size; repair the game in the Oculus app", subject)};
    }
    const std::span<const u8> stored = bytes.subspan(24, static_cast<std::size_t>(stored_size));
    std::vector<u8>           payload;
    if (std::memcmp(bytes.data(), "NONE", 4) == 0) {
        payload.assign(stored.begin(), stored.end());
    } else if (std::memcmp(bytes.data(), "ZSTD", 4) == 0) {
        const unsigned long long declared = ZSTD_getFrameContentSize(stored.data(), stored.size());
        if (declared != ZSTD_CONTENTSIZE_UNKNOWN && declared != payload_size) {
            return std::vector{refusal("MANIFEST_DAMAGED", "the game's manifest file does not decompress; repair the game in the Oculus app", subject)};
        }
        payload.resize(static_cast<std::size_t>(payload_size));
        const std::size_t got = ZSTD_decompress(payload.data(), payload.size(), stored.data(), stored.size());
        if (ZSTD_isError(got) || got != payload.size()) {
            return std::vector{refusal("MANIFEST_DAMAGED", "the game's manifest file does not decompress; repair the game in the Oculus app", subject)};
        }
    } else {
        return std::vector{refusal("MANIFEST_FORMAT", "the game's manifest file is in a format the editor does not read", subject)};
    }
    return read_manifest_tables(payload, subject);
}

// Rows the corpus holds: one per (type, resource). When a key repeats, the later row wins, as an
// appended patch row would.
std::vector<u32> unique_rows(const Manifest& manifest) {
    struct KeyHash {
        std::size_t operator()(const std::pair<u64, u64>& key) const noexcept {
            return static_cast<std::size_t>(key.first * 0x9E3779B97F4A7C15ull ^ key.second);
        }
    };
    std::unordered_map<std::pair<u64, u64>, u32, KeyHash> last;
    last.reserve(manifest.resources.size());
    for (u32 i = 0; i < manifest.resources.size(); ++i) {
        const ResourceIndexEntry& row = manifest.resources[i];
        last[{row.type_hash, row.resource_hash}] = i;
    }
    std::vector<u32> rows;
    rows.reserve(last.size());
    for (u32 i = 0; i < manifest.resources.size(); ++i) {
        const ResourceIndexEntry& row = manifest.resources[i];
        if (last[{row.type_hash, row.resource_hash}] == i) rows.push_back(i);
    }
    return rows;
}

// One line naming exactly the data a cache was built from.
std::string data_identity(const GameData& data) {
    std::vector<const DataManifest*> sorted;
    for (const DataManifest& m : data.manifests) sorted.push_back(&m);
    std::sort(sorted.begin(), sorted.end(), [](auto* a, auto* b) { return a->name < b->name; });
    std::string line = "echo-corpus v2";
    for (const DataManifest* m : sorted) {
        line += " " + m->name + ":" + std::to_string(m->file_size) + ":" + m->file_md5 + ":" + std::to_string(m->manifest.resources.size());
        for (std::size_t i = 0; i < m->part_sizes.size(); ++i) {
            line += ":" + std::to_string(m->part_sizes[i]) + "@" + std::to_string(m->part_write_times[i]);
        }
    }
    return line;
}

fs::path complete_marker(const fs::path& cache_dir) { return cache_dir / "complete.txt"; }
fs::path journal_file(const fs::path& cache_dir) { return cache_dir / "extract.journal"; }
fs::path lock_file(const fs::path& cache_dir) { return fs::path(cache_dir).concat(L".lock"); }

struct FileCloser {
    void operator()(std::FILE* file) const { std::fclose(file); }
};
using ReadOnlyFile = std::unique_ptr<std::FILE, FileCloser>;

// A missing or unreadable file reads as empty text: every caller treats that as "no cache here".
std::istringstream text_of(const fs::path& file) {
    const Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file);
    if (!bytes.has_value()) return std::istringstream{};
    return std::istringstream(std::string(bytes.value().begin(), bytes.value().end()));
}

std::string first_line(const fs::path& file) {
    std::istringstream in = text_of(file);
    std::string   line;
    std::getline(in, line);
    return line;
}

// The journal is the identity line, then one line per manifest (in data.manifests order) with a '1'
// for every finished frame.
std::vector<std::string> read_journal(const GameData& data, const fs::path& cache_dir) {
    std::vector<std::string> done;
    std::istringstream       in = text_of(journal_file(cache_dir));
    std::string              line;
    if (!std::getline(in, line) || line != data_identity(data)) return {};
    for (const DataManifest& m : data.manifests) {
        if (!std::getline(in, line) || line.size() != m.manifest.frames.size()) return {};
        done.push_back(line);
    }
    return done;
}

Status write_text(const fs::path& file, const std::string& text) {
    const fs::path staging = fs::path(file).concat(L".tmp");
    Status         wrote = fs_bytes::write_all_bytes(staging, std::span(reinterpret_cast<const u8*>(text.data()), text.size()));
    if (!wrote.ok()) return wrote;
    std::error_code ec;
    fs::rename(staging, file, ec);
    if (ec) wrote.add(refusal("CACHE_WRITE", "could not update " + echo::path_utf8(file) + ": " + ec.message(), echo::path_utf8(file)));
    return wrote;
}

std::optional<std::wstring> folded(const fs::path& path) {
    if (path.empty()) return std::nullopt;
    std::error_code ec;
    const fs::path  absolute = fs::absolute(path, ec);
    if (ec) return std::nullopt;
    std::wstring text = fs::weakly_canonical(absolute, ec).wstring();
    if (ec || text.empty()) return std::nullopt;
    for (wchar_t& c : text) c = static_cast<wchar_t>(std::towlower(c));
    while (!text.empty() && (text.back() == L'\\' || text.back() == L'/')) text.pop_back();
    return text;
}

// Unlike may_lie_within this fails open: a path that cannot be resolved is not inside.
bool lies_strictly_within(const fs::path& outer, const fs::path& inner) {
    const std::optional<std::wstring> a = folded(outer);
    const std::optional<std::wstring> b = folded(inner);
    return a && b && b->size() > a->size() && b->compare(0, a->size(), *a) == 0 && (*b)[a->size()] == L'\\';
}

// complete.txt: the identity line, then "<size> <path under the cache>" for every file the run wrote.
std::string complete_text(const std::string& identity, const std::map<std::string, u64>& files) {
    std::string text = identity + "\n";
    for (const auto& [file, size] : files) text += std::to_string(size) + " " + file + "\n";
    return text;
}

bool cache_files_intact(const fs::path& cache_dir) {
    std::istringstream in = text_of(complete_marker(cache_dir));
    std::string   line;
    if (!std::getline(in, line)) return false;

    // The directory walk reports sizes without opening each file.
    std::unordered_map<std::string, u64> on_disk;
    const std::size_t                    prefix = (cache_dir / "x").native().size() - 1;
    std::error_code                      ec;
    for (fs::recursive_directory_iterator it(cache_dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const std::u8string relative = fs::path(it->path().native().substr(prefix)).generic_u8string();
        on_disk[std::string(relative.begin(), relative.end())] = it->file_size(ec);
    }
    if (ec) return false;

    std::size_t records = 0;
    while (std::getline(in, line)) {
        const std::size_t space = line.find(' ');
        if (space == std::string::npos) return false;
        const auto found = on_disk.find(line.substr(space + 1));
        if (found == on_disk.end() || std::to_string(found->second) != line.substr(0, space)) return false;
        ++records;
    }
    return records > 0;
}

// Held while one process extracts into a cache; a second one is refused instead of colliding with it.
class CacheLock {
public:
    explicit CacheLock(fs::path file) : file_(std::move(file)) {
        error_ = _wsopen_s(&fd_, file_.c_str(), _O_CREAT | _O_RDWR | _O_BINARY, _SH_DENYRW, _S_IREAD | _S_IWRITE);
    }
    ~CacheLock() {
        if (fd_ < 0) return;
        _close(fd_);
        std::error_code ec;
        fs::remove(file_, ec);
    }
    CacheLock(const CacheLock&) = delete;
    CacheLock& operator=(const CacheLock&) = delete;
    bool    held() const { return fd_ >= 0; }
    errno_t error() const { return error_; }

private:
    fs::path file_;
    int      fd_{-1};
    errno_t  error_{};
};

u64 journaled_bytes(const GameData& data, const std::vector<std::string>& done) {
    if (done.empty()) return 0;
    u64 bytes = 0;
    for (std::size_t m = 0; m < data.manifests.size(); ++m) {
        const Manifest& manifest = data.manifests[m].manifest;
        for (u32 row : unique_rows(manifest)) {
            if (done[m][manifest.resources[row].frame_index] == '1') bytes += manifest.resources[row].size;
        }
    }
    return bytes;
}

}  // namespace

bool in_left_behind_app_data(const fs::path& path) {
    const fs::path root = app_data_root();
    if (root.empty()) return false;
    const fs::path old_root = root.parent_path() / echo::kOldAppDataFolderName;
    return !may_lie_within(root, old_root) && may_lie_within(old_root, path);
}

bool may_lie_within(const fs::path& outer, const fs::path& inner) {
    const std::optional<std::wstring> a = folded(outer);
    const std::optional<std::wstring> b = folded(inner);
    if (!a || !b) return true;
    return b->size() >= a->size() && b->compare(0, a->size(), *a) == 0 && (b->size() == a->size() || (*b)[a->size()] == L'\\');
}

// ── The installed build ─────────────────────────────────────────────────────────────────────────

GameBuild identify_game_build(const fs::path& install_root) {
    GameBuild                     build;
    const Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(game_exe(install_root));
    if (bytes.has_value()) build.exe_md5 = digest_hex(Digest::Md5, bytes.value());
    build.known = build.exe_md5 == kEchoVrMd5;
    return build;
}

// ── The packaged data ───────────────────────────────────────────────────────────────────────────

u64 GameData::extracted_bytes() const {
    u64 total = 0;
    for (const DataManifest& m : manifests) total += m.extracted_bytes;
    return total;
}

u64 GameData::package_bytes() const {
    u64 total = 0;
    for (const DataManifest& m : manifests) {
        for (u64 size : m.part_sizes) total += size;
    }
    return total;
}

std::size_t GameData::resource_count() const {
    std::size_t total = 0;
    for (const DataManifest& m : manifests) total += m.manifest.resources.size();
    return total;
}

Result<Manifest> read_manifest_file(const fs::path& file) {
    const Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file);
    if (!bytes.has_value()) return std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end());
    return parse_manifest_file(bytes.value(), file);
}

Result<Manifest> read_manifest_bytes(std::span<const u8> bytes, const fs::path& subject) {
    return parse_manifest_file(bytes, subject);
}

Result<GameData> read_game_data(const fs::path& install_root) {
    std::error_code ec;
    GameData        data;
    for (const fs::directory_entry& id : fs::directory_iterator(install_root / "_data", ec)) {
        const fs::path candidate = id.path() / "rad15" / "win10";
        if (fs::is_directory(candidate / "manifests", ec) && fs::is_directory(candidate / "packages", ec)) {
            data.dir = candidate;
            break;
        }
    }
    if (data.dir.empty()) {
        return std::vector{refusal("NO_GAME_DATA", "the game's data folder (_data\\...\\rad15\\win10) is missing; repair the game in the Oculus app",
                                   echo::path_utf8(install_root / "_data"))};
    }

    for (const fs::directory_entry& entry : fs::directory_iterator(data.dir / "manifests", ec)) {
        if (!entry.is_regular_file(ec)) continue;
        DataManifest                  m;
        const Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(entry.path());
        if (!bytes.has_value()) return std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end());
        Result<Manifest> parsed = parse_manifest_file(bytes.value(), entry.path());
        if (!parsed.has_value()) return std::vector<Diagnostic>(parsed.diagnostics().begin(), parsed.diagnostics().end());
        m.name = echo::path_utf8(entry.path().filename());
        m.file = entry.path();
        m.file_md5 = digest_hex(Digest::Md5, bytes.value());
        m.file_size = bytes.value().size();
        m.manifest = std::move(parsed.value());

        for (u32 part = 0; part < m.manifest.package_count; ++part) {
            const fs::path file = data.dir / "packages" / (m.name + "_" + std::to_string(part));
            const u64      size = fs::file_size(file, ec);
            if (ec) return std::vector{refusal("PACKAGE_MISSING", "a game data file is missing; repair the game in the Oculus app", echo::path_utf8(file))};
            m.part_sizes.push_back(size);
            m.part_write_times.push_back(static_cast<i64>(fs::last_write_time(file, ec).time_since_epoch().count()));
        }
        // Only frames a row points at are checked: the stock 2b47 manifest ends with an unused frame
        // whose offset is the end of its part and whose sizes are {2130918741, 0}.
        std::vector<bool> referenced(m.manifest.frames.size());
        for (const ResourceIndexEntry& row : m.manifest.resources) {
            if (row.frame_index >= m.manifest.frames.size() ||
                u64{row.offset} + row.size > m.manifest.frames[row.frame_index].decompressed_size) {
                return std::vector{refusal("MANIFEST_DAMAGED", "the game's manifest points outside its data; repair the game in the Oculus app",
                                           echo::path_utf8(m.file))};
            }
            referenced[row.frame_index] = true;
        }
        for (std::size_t i = 0; i < m.manifest.frames.size(); ++i) {
            const FrameEntry& frame = m.manifest.frames[i];
            if (referenced[i] && frame.decompressed_size > kMaxFrameBytes) {
                return std::vector{refusal("MANIFEST_DAMAGED", "the game's manifest declares an impossible block size; repair the game in the Oculus app",
                                           echo::path_utf8(m.file))};
            }
            if (referenced[i] && (frame.package_path_index >= m.part_sizes.size() ||
                                  u64{frame.cumulative_offset} + frame.compressed_size > m.part_sizes[frame.package_path_index])) {
                return std::vector{refusal("PACKAGE_DAMAGED", "a game data file is shorter than its manifest says; repair the game in the Oculus app",
                                           echo::path_utf8(m.file))};
            }
        }
        for (u32 row : unique_rows(m.manifest)) m.extracted_bytes += m.manifest.resources[row].size;
        data.manifests.push_back(std::move(m));
    }
    if (data.manifests.empty()) {
        return std::vector{refusal("NO_GAME_DATA", "the game's data folder holds no manifest; repair the game in the Oculus app",
                                   echo::path_utf8(data.dir / "manifests"))};
    }
    std::sort(data.manifests.begin(), data.manifests.end(),
              [](const DataManifest& a, const DataManifest& b) { return a.file_size > b.file_size; });
    return data;
}

std::string corpus_bucket_name(u64 type_hash) {
    const char* name = find_name(kTypeNames, type_hash);
    return name != nullptr ? std::string(name) : hex16(type_hash);
}

std::string corpus_file_name(u64 resource_hash) {
    const char* name = find_name(kResourceNames, resource_hash);
    return (name != nullptr ? std::string(name) : hex16(resource_hash)) + ".bin";
}

bool read_corpus_file(const std::filesystem::path& corpus, u64 type_hash, u64 resource_hash, std::vector<u8>& out) {
    const char* name = find_name(kResourceNames, resource_hash);
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(data_file(corpus, corpus_bucket_name(type_hash), name != nullptr ? name : "", resource_hash));
    if (!bytes.has_value()) return false;
    out = std::move(bytes.value());
    return true;
}

// ── The corpus cache ────────────────────────────────────────────────────────────────────────────

Result<fs::path> editor_data_root() {
    fs::path root = app_data_root();
    if (root.empty()) return std::vector{refusal("NO_LOCALAPPDATA", "LOCALAPPDATA is not set, so the editor has no folder for its settings and game data")};
    return root;
}

fs::path corpus_cache_root(const fs::path& editor_root, const fs::path& extract_root) {
    if (!extract_root.empty()) return extract_root;
    return editor_root.empty() ? fs::path() : editor_root / "corpus";
}

Result<fs::path> usable_cache_root(const fs::path& extract_root) {
    if (!extract_root.empty()) {
        if (is_owned_dir(extract_root)) return extract_root;
        return std::vector{refusal("CACHE_ROOT_FOREIGN",
                                   echo::path_utf8(extract_root) + " is not an extract folder the editor made (it has no " +
                                       echo::path_utf8(fs::path(kOwnerMarkerName)) +
                                       " file), so the editor will not put game data in it; choose the extract folder again in Settings",
                                   echo::path_utf8(extract_root))};
    }
    const Result<fs::path> editor_root = editor_data_root();
    if (!editor_root.has_value()) return std::vector<Diagnostic>(editor_root.diagnostics().begin(), editor_root.diagnostics().end());
    return editor_root.value() / "corpus";
}

Result<fs::path> extract_root_for(const fs::path& picked, const fs::path& install_root, const fs::path& editor_dir) {
    auto refuse = [&](const std::string& why) -> Result<fs::path> {
        return std::vector{refusal("EXTRACT_PLACE", echo::path_utf8(picked) + " " + why + "; choose another folder", echo::path_utf8(picked))};
    };
    std::error_code ec;
    if (picked.empty() || !picked.is_absolute()) return refuse("is not a full folder path");
    fs::path absolute = fs::absolute(picked, ec).lexically_normal();
    if (absolute.has_relative_path() && absolute.filename().empty()) absolute = absolute.parent_path();   // "D:\Games\"
    if (ec || !fs::is_directory(absolute, ec)) return refuse("is not a folder that exists");
    if (!absolute.has_relative_path()) return refuse("is the top of a drive; the editor keeps its game data in a folder of its own");
    if (!install_root.empty() && may_lie_within(install_root, absolute)) return refuse("is in the Echo VR folder, and the editor never writes into the game");
    if (!editor_dir.empty() && may_lie_within(editor_dir, absolute)) return refuse("is in the editor's own folder, which an update replaces");
    if (in_left_behind_app_data(absolute)) return refuse("is in the old EchoEditor folder, which the editor no longer writes to");
    const Result<fs::path> editor_root = editor_data_root();
    if (editor_root.has_value() && may_lie_within(editor_root.value() / "corpus", absolute)) {
        return refuse("is in the editor's default game data folder");
    }
    const bool reuse = absolute.filename() == kExtractFolderName && is_owned_dir(absolute);
    for (fs::path folder = reuse ? absolute.parent_path() : absolute;; folder = folder.parent_path()) {
        if (is_owned_dir(folder)) return refuse("is inside " + echo::path_utf8(folder) + ", a folder the editor manages and may delete");
        if (folder == folder.parent_path()) break;
    }
    return reuse ? absolute : absolute / kExtractFolderName;
}

fs::path corpus_cache_dir(const fs::path& cache_root, std::string_view exe_md5) {
    return cache_root / std::string(exe_md5.empty() ? "unknown" : exe_md5);
}

fs::path corpus_path(const fs::path& cache_dir, const GameData& data) {
    return data.manifests.empty() ? cache_dir : cache_dir / data.manifests.front().name;
}

CacheState corpus_cache_state(const GameData& data, const fs::path& cache_dir) {
    std::error_code ec;
    if (fs::exists(complete_marker(cache_dir), ec)) {
        return first_line(complete_marker(cache_dir)) == data_identity(data) && cache_files_intact(cache_dir) ? CacheState::Complete
                                                                                                          : CacheState::Stale;
    }
    if (fs::exists(journal_file(cache_dir), ec)) return read_journal(data, cache_dir).empty() ? CacheState::Stale : CacheState::Partial;
    if (fs::exists(cache_dir, ec) && !fs::is_empty(cache_dir, ec)) return CacheState::Stale;
    return CacheState::Missing;
}

Status check_corpus_ready(const fs::path& corpus, const fs::path& cache_root) {
    Status          status;
    std::error_code ec;
    const bool      in_cache = (!cache_root.empty() && may_lie_within(cache_root, corpus)) || is_owned_dir(corpus.parent_path());
    if (corpus.empty() || !fs::is_directory(corpus, ec)) {
        status.add(refusal("NO_CORPUS", "the editor has no game data yet", echo::path_utf8(corpus)));
    } else if (in_cache && !cache_files_intact(corpus.parent_path())) {
        status.add(refusal("CACHE_UNFINISHED",
                           "the copy of the game data in " + echo::path_utf8(corpus.parent_path()) +
                               " was not finished, or files were removed from it since; setup will copy it again",
                           echo::path_utf8(corpus)));
    }
    return status;
}

u64 bytes_still_needed(const GameData& data, const fs::path& cache_dir) {
    switch (corpus_cache_state(data, cache_dir)) {
    case CacheState::Complete: return 0;
    case CacheState::Partial: return data.extracted_bytes() - journaled_bytes(data, read_journal(data, cache_dir));
    default: return data.extracted_bytes();
    }
}

Status check_disk_space(u64 needed, std::optional<u64> free) {
    constexpr u64 kMargin = 512ull << 20;   // the drive should not end up full
    Status        status;
    if (free && needed + kMargin > *free) {
        char text[200];
        std::snprintf(text, sizeof text, "the game data needs %.1f GB free and the drive has %.1f GB; free some space and try again",
                      static_cast<double>(needed + kMargin) / 1e9, static_cast<double>(*free) / 1e9);
        status.add(refusal("DISK_SPACE", text));
    }
    return status;
}

ExtractResult extract_corpus(const GameData& data, const fs::path& install_root, const fs::path& cache_dir,
                             ExtractProgress& progress, const std::atomic<bool>& cancel, const ExtractOptions& options) {
    ExtractResult   result;
    std::error_code ec;
    if (may_lie_within(install_root, cache_dir) || may_lie_within(cache_dir, install_root)) {
        result.status.add(refusal("CACHE_IN_GAME", "the game data cache must be outside the game folder; the editor never writes into the game",
                                  echo::path_utf8(cache_dir)));
        return result;
    }
    // Only a folder under the cache root is ever filled or wiped: <app data>\corpus, or the marked extract
    // folder the editor made inside the folder the user chose. A corpus folder the user chose is never a cache.
    const Result<fs::path> cache_root = usable_cache_root(options.extract_root);
    if (!cache_root.has_value()) {
        result.status = Status(std::vector<Diagnostic>(cache_root.diagnostics().begin(), cache_root.diagnostics().end()));
        return result;
    }
    if (!lies_strictly_within(cache_root.value(), cache_dir)) {
        result.status.add(refusal("CACHE_OUTSIDE",
                                  "the game data cache must be a folder under " + echo::path_utf8(cache_root.value()) +
                                      "; the editor never writes into or clears " + echo::path_utf8(cache_dir),
                                  echo::path_utf8(cache_dir)));
        return result;
    }

    fs::create_directories(cache_dir.parent_path(), ec);
    const CacheLock lock(lock_file(cache_dir));
    if (!lock.held()) {
        const std::string lock_name = echo::path_utf8(lock_file(cache_dir));
        if (lock.error() == EACCES) {
            result.status.add(refusal("CACHE_BUSY",
                                      lock_name + " is held by another program, most likely another EchoConstruct copying the game data into " +
                                          echo::path_utf8(cache_dir) + "; wait for it to finish, or close it and try again",
                                      echo::path_utf8(cache_dir)));
        } else {
            result.status.add(refusal("CACHE_WRITE", "could not create " + lock_name + ": " + std::generic_category().message(lock.error()),
                                      echo::path_utf8(cache_dir)));
        }
        return result;
    }
    ec.clear();

    const CacheState state = corpus_cache_state(data, cache_dir);
    if (state == CacheState::Complete) {
        progress.bytes_total = progress.bytes_done = data.extracted_bytes();
        result.outcome = ExtractOutcome::Complete;
        return result;
    }
    if (state != CacheState::Missing && !is_owned_dir(cache_dir)) {
        result.status.add(refusal("CACHE_FOREIGN",
                                  echo::path_utf8(cache_dir) + " holds files but no " + echo::path_utf8(owner_marker(cache_dir).filename()) +
                                      " file, so the editor did not make it and will not write into it or clear it; move it aside or "
                                      "remove it yourself, then copy the game data again",
                                  echo::path_utf8(cache_dir)));
        return result;
    }
    if (state == CacheState::Stale) {
        // complete.txt goes first, so a wipe that stops partway never leaves a cache that looks complete.
        fs::remove(complete_marker(cache_dir), ec);
        result.status = ec ? Status({refusal("CACHE_WRITE", "could not remove " + echo::path_utf8(complete_marker(cache_dir)) + ": " + ec.message(),
                                             echo::path_utf8(cache_dir))})
                           : remove_owned_dir(cache_dir);
        if (!result.status.ok()) return result;
    }
    if (state != CacheState::Partial) {
        result.status = make_owned_dir(cache_dir);
        if (!result.status.ok()) return result;
    }

    std::vector<std::string> done = state == CacheState::Partial ? read_journal(data, cache_dir) : std::vector<std::string>{};
    if (done.empty()) {
        for (const DataManifest& m : data.manifests) done.emplace_back(m.manifest.frames.size(), '0');
    }
    const u64 already = journaled_bytes(data, done);
    result.status = check_disk_space(data.extracted_bytes() - already, free_bytes(fs::absolute(cache_dir, ec)));
    if (!result.status.ok()) return result;

    struct Task {
        u32              manifest{};
        u32              frame{};
        std::vector<u32> rows;
    };
    std::vector<Task>          tasks;
    std::map<std::string, u64> written_files;
    u32                        frames_total = 0;
    u32               frames_done = 0;
    for (u32 mi = 0; mi < data.manifests.size(); ++mi) {
        const DataManifest& m = data.manifests[mi];
        std::map<u32, std::vector<u32>> by_frame;
        std::set<u64>                   types;
        for (u32 row : unique_rows(m.manifest)) {
            const ResourceIndexEntry& r = m.manifest.resources[row];
            by_frame[r.frame_index].push_back(row);
            types.insert(r.type_hash);
            written_files[m.name + "/" + corpus_bucket_name(r.type_hash) + "/" + corpus_file_name(r.resource_hash)] = r.size;
        }
        for (u64 type : types) {
            if (!ec) fs::create_directories(cache_dir / m.name / corpus_bucket_name(type), ec);
        }
        for (auto& [frame, rows] : by_frame) {
            ++frames_total;
            if (done[mi][frame] == '1') {
                ++frames_done;
                continue;
            }
            tasks.push_back({mi, frame, std::move(rows)});
        }
    }
    if (ec) {
        result.status.add(refusal("CACHE_WRITE", "could not create the game data folder: " + ec.message(), echo::path_utf8(cache_dir)));
        return result;
    }
    // Read each package part front to back.
    std::sort(tasks.begin(), tasks.end(), [&](const Task& a, const Task& b) {
        const FrameEntry& fa = data.manifests[a.manifest].manifest.frames[a.frame];
        const FrameEntry& fb = data.manifests[b.manifest].manifest.frames[b.frame];
        return std::tie(a.manifest, fa.package_path_index, fa.cumulative_offset) < std::tie(b.manifest, fb.package_path_index, fb.cumulative_offset);
    });

    progress.bytes_total = data.extracted_bytes();
    progress.bytes_done = already;
    progress.frames_total = frames_total;
    progress.frames_done = frames_done;

    const std::string identity = data_identity(data);
    std::mutex        journal_mutex;
    auto              journal_text = [&] {
        std::string text = identity + "\n";
        for (const std::string& line : done) text += line + "\n";
        return text;
    };
    result.status = write_text(journal_file(cache_dir), journal_text());
    if (!result.status.ok()) return result;

    std::atomic<std::size_t> next{0};
    std::atomic<bool>        failed{false};
    std::vector<Diagnostic>  errors;
    auto                     last_journal = std::chrono::steady_clock::now();

    auto worker = [&] {
        ZSTD_DCtx* dctx = ZSTD_createDCtx();
        std::map<std::pair<u32, u32>, ReadOnlyFile>   parts;
        std::vector<u8>                               compressed;
        std::vector<u8>                               frame_bytes;
        auto fail = [&](Diagnostic d) {
            std::lock_guard lock(journal_mutex);
            errors.push_back(std::move(d));
            failed = true;
        };
        while (!cancel && !failed) {
            const std::size_t index = next++;
            if (index >= tasks.size()) break;
            const Task&         task = tasks[index];
            const DataManifest& m = data.manifests[task.manifest];
            const FrameEntry&   frame = m.manifest.frames[task.frame];
            if (frame.decompressed_size > kMaxFrameBytes || frame.compressed_size > kMaxFrameBytes) {
                fail(refusal("MANIFEST_DAMAGED", "the game's manifest declares an impossible block size; repair the game in the Oculus app", echo::path_utf8(m.file)));
                break;
            }

            ReadOnlyFile&  part = parts[{task.manifest, frame.package_path_index}];
            const fs::path part_file = data.dir / "packages" / (m.name + "_" + std::to_string(frame.package_path_index));
            if (!part) part.reset(::_wfsopen(part_file.c_str(), L"rb", _SH_DENYNO));
            compressed.resize(frame.compressed_size);
            if (!part || ::_fseeki64(part.get(), static_cast<std::int64_t>(frame.cumulative_offset), SEEK_SET) != 0
                || std::fread(compressed.data(), 1, compressed.size(), part.get()) != compressed.size()) {
                fail(refusal("PACKAGE_READ", "could not read the game data file " + echo::path_utf8(part_file), echo::path_utf8(part_file)));
                break;
            }
            frame_bytes.resize(frame.decompressed_size);
            const std::size_t got = ZSTD_decompressDCtx(dctx, frame_bytes.data(), frame_bytes.size(), compressed.data(), compressed.size());
            if (ZSTD_isError(got) || got != frame_bytes.size()) {
                fail(refusal("PACKAGE_DAMAGED", "a block of the game data does not decompress; repair the game in the Oculus app", echo::path_utf8(part_file)));
                break;
            }

            u64 written = 0;
            for (u32 row : task.rows) {
                const ResourceIndexEntry& r = m.manifest.resources[row];
                const fs::path file = cache_dir / m.name / corpus_bucket_name(r.type_hash) / corpus_file_name(r.resource_hash);
                const Status   wrote = fs_bytes::write_all_bytes(file, std::span<const u8>(frame_bytes).subspan(r.offset, r.size));
                if (!wrote.ok()) {
                    const std::string cause = wrote.diagnostics().empty() ? echo::path_utf8(file) : wrote.diagnostics().front().message;
                    fail(refusal("CACHE_WRITE", "could not write the game data cache: " + cause, echo::path_utf8(file)));
                    break;
                }
                written += r.size;
            }
            if (failed) break;

            progress.bytes_done += written;
            ++progress.frames_done;
            {
                std::lock_guard lock(journal_mutex);
                done[task.manifest][task.frame] = '1';
                const auto now = std::chrono::steady_clock::now();
                if (now - last_journal > std::chrono::milliseconds(500)) {
                    last_journal = now;
                    write_text(journal_file(cache_dir), journal_text());
                }
            }
            if (options.after_frame) options.after_frame();
        }
        ZSTD_freeDCtx(dctx);
    };

    const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
    const unsigned count = options.workers != 0 ? options.workers : std::min(cores, 8u);
    std::vector<std::thread> threads;
    for (unsigned i = 1; i < count; ++i) threads.emplace_back(worker);
    worker();
    for (std::thread& t : threads) t.join();

    const bool finished = !failed && progress.frames_done == frames_total;
    for (Diagnostic& d : errors) result.status.add(std::move(d));
    if (!finished) {
        write_text(journal_file(cache_dir), journal_text());
        result.outcome = failed ? ExtractOutcome::Failed : ExtractOutcome::Cancelled;
        return result;
    }
    const Status marked = write_text(complete_marker(cache_dir), complete_text(identity, written_files));
    for (const Diagnostic& d : marked.diagnostics()) result.status.add(d);
    if (!marked.ok()) {
        result.outcome = ExtractOutcome::Failed;
        return result;
    }
    fs::remove(journal_file(cache_dir), ec);
    result.outcome = ExtractOutcome::Complete;
    return result;
}

MoveResult move_corpus_cache(const fs::path& from, const fs::path& extract_root, ExtractProgress& progress, const std::atomic<bool>& cancel) {
    MoveResult      result;
    std::error_code ec;
    auto refuse = [&](std::string code, std::string message) {
        result.status.add(refusal(std::move(code), std::move(message), echo::path_utf8(from)));
        return result;
    };
    if (in_left_behind_app_data(from)) {
        return refuse("MOVE_LEFT_BEHIND", echo::path_utf8(from) + " is in the old EchoEditor folder; the settings still read the game data there, "
                                                                  "so it is not moved or removed");
    }
    if (!is_owned_dir(from) || !fs::is_regular_file(complete_marker(from), ec) || !cache_files_intact(from)) {
        return refuse("MOVE_SOURCE", echo::path_utf8(from) + " is not a finished copy of the game data made by the editor, so it is not moved; "
                                                             "copy the game data again from the game instead");
    }
    const Result<fs::path> cache_root = usable_cache_root(extract_root);
    if (!cache_root.has_value()) {
        result.status = Status(std::vector<Diagnostic>(cache_root.diagnostics().begin(), cache_root.diagnostics().end()));
        return result;
    }
    const fs::path to = cache_root.value() / from.filename();
    if (may_lie_within(from, to) || may_lie_within(to, from)) {
        return refuse("MOVE_PLACE", "the game data is already in " + echo::path_utf8(cache_root.value()));
    }

    fs::create_directories(cache_root.value(), ec);
    const CacheLock from_lock(lock_file(from));
    const CacheLock to_lock(lock_file(to));
    if (!from_lock.held() || !to_lock.held()) {
        return refuse("CACHE_BUSY", "another EchoConstruct is using the game data; close it and try again");
    }
    if (fs::exists(fs::symlink_status(to, ec))) {
        result.status = remove_owned_dir(to);   // an earlier move's leftover; a foreign folder is refused here
        if (!result.status.ok()) return result;
    }

    fs::rename(from, to, ec);
    if (!ec) {
        result.outcome = ExtractOutcome::Complete;
        result.cache_dir = to;
        result.old_removed = true;
        return result;
    }

    // Another drive, or files in use: copy, check, then remove the old copy.
    ec.clear();
    std::vector<std::pair<fs::path, u64>> files;
    u64                                   total = 0;
    for (fs::recursive_directory_iterator it(from, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const fs::path relative = it->path().lexically_relative(from);
        if (relative == kOwnerMarkerName || relative == complete_marker(from).filename()) continue;
        files.emplace_back(relative, it->file_size(ec));
        total += files.back().second;
    }
    if (ec) return refuse("CACHE_READ", "could not list " + echo::path_utf8(from) + ": " + ec.message());
    result.status = check_disk_space(total, free_bytes(to));
    if (!result.status.ok()) return result;
    result.status = make_owned_dir(to);
    if (!result.status.ok()) return result;

    progress.bytes_total = total;
    progress.bytes_done = 0;
    auto abandon = [&](ExtractOutcome outcome) {
        const Status removed = remove_owned_dir(to);
        for (const Diagnostic& d : removed.diagnostics()) result.status.add(d);
        result.outcome = outcome;
        return result;
    };
    for (const auto& [relative, size] : files) {
        if (cancel) return abandon(ExtractOutcome::Cancelled);
        fs::create_directories((to / relative).parent_path(), ec);
        if (!ec) fs::copy_file(from / relative, to / relative, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            result.status.add(refusal("CACHE_WRITE", "could not copy " + echo::path_utf8(from / relative) + ": " + ec.message(), echo::path_utf8(to)));
            return abandon(ExtractOutcome::Failed);
        }
        progress.bytes_done += size;
    }
    // complete.txt last: a copy that stops partway never looks finished.
    fs::copy_file(complete_marker(from), complete_marker(to), fs::copy_options::overwrite_existing, ec);
    if (ec || !cache_files_intact(to)) {
        result.status.add(refusal("CACHE_WRITE", "the copy in " + echo::path_utf8(to) + " did not check out" + (ec ? ": " + ec.message() : std::string()),
                                  echo::path_utf8(to)));
        return abandon(ExtractOutcome::Failed);
    }
    result.outcome = ExtractOutcome::Complete;
    result.cache_dir = to;
    const Status removed = remove_owned_dir(from);
    result.old_removed = removed.ok();
    for (const Diagnostic& d : removed.diagnostics()) result.status.add(d);
    return result;
}

}  // namespace echo::dist
