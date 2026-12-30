#include <echo/foundation/app_data.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/primitives.hpp>
#include <ui/bake_job.hpp>

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <list>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <tuple>
#include <type_traits>
#include <unordered_map>

#include <ui/session.hpp>

#ifdef _WIN32
#include <process.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#define ECHO_GETPID _getpid
#else
#include <cerrno>
#include <signal.h>
#include <unistd.h>
#define ECHO_GETPID getpid
#endif

namespace echo::ui {
namespace {

// A store's folder is "<entry>.tmp-<pid>-<n>" (see store). A name this cannot parse has no writer.
bool tmp_writer_alive(const std::string& name) {
    const std::size_t at = name.find(".tmp-");
    if (at == std::string::npos) return false;
    const char* first = name.data() + at + 5;
    unsigned long pid = 0;
    const auto [end, error] = std::from_chars(first, name.data() + name.size(), pid);
    if (error != std::errc{} || end == first) return false;
#ifdef _WIN32
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (process == nullptr) return GetLastError() == ERROR_ACCESS_DENIED;   // exists, but not ours to open
    const bool alive = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    CloseHandle(process);
    return alive;
#else
    return kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM;
#endif
}

namespace fs = std::filesystem;

// Win32 file calls fail past MAX_PATH (260) unless the path is extended-length, and a project kept deep in a
// folder tree would bake and then keep nothing: the entry's tmp folder alone adds ~100 characters to the project path.
fs::path extended_length(const fs::path& path) {
#ifdef _WIN32
    std::error_code ec;
    const fs::path absolute = fs::absolute(path, ec);
    if (ec) return path;
    const std::wstring text = absolute.lexically_normal().make_preferred().native();
    if (text.starts_with(LR"(\\?\)")) return absolute;
    if (text.starts_with(LR"(\\)")) return fs::path(LR"(\\?\UNC\)" + text.substr(2));
    return fs::path(LR"(\\?\)" + text);
#else
    return path;
#endif
}

constexpr u32 kMagic = 0x314B4245;   // "EBK1"
constexpr u32 kFormat = 5;   // 2: LightingArtifacts::fit_error_ev; 3: the chart plan carries each set's GI k; 4: baker_version; 5: baker_build
constexpr u32 kFormatBeforeBakerVersion = 3;
constexpr u32 kFormatBeforeBakerBuild = 4;
constexpr const char* kArtifactsFile = "artifacts.bin";
constexpr const char* kManifestFile = "manifest.tsv";
constexpr const char* kLightmapsFile = "lightmaps.bin";

enum class Part : u8 { Lighting = 0, Probes = 1 };

foundation::HexKey sha_key(const model::Sha256& key, foundation::HexSpec spec = foundation::kBytes) {
    return *foundation::HexKey::bytes(key, spec);
}

fs::path entry_name(Part part, const model::Sha256& key) {
    return fs::path{} / sha_key(key, part == Part::Lighting ? foundation::kBakeL : foundation::kBakeP);
}

u64 checksum(const u8* data, std::size_t size) {
    u64 h = 0xCBF29CE484222325ull ^ size;
    std::size_t i = 0;
    for (; i + 8 <= size; i += 8) {
        u64 w;
        std::memcpy(&w, data + i, 8);
        h = (h ^ w) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 29;
    }
    for (; i < size; ++i) h = (h ^ data[i]) * 0x100000001B3ull;
    return h;
}

class Writer {
public:
    template <class T>
    void put(T v) {
        static_assert(std::is_arithmetic_v<T> || std::is_enum_v<T>);
        const std::size_t at = out.size();
        out.resize(at + sizeof(T));
        std::memcpy(out.data() + at, &v, sizeof(T));
    }
    void put(const std::string& s) { raw(s.data(), s.size()); }
    template <class T>
    void put(const std::vector<T>& v) {
        static_assert(std::is_arithmetic_v<T>);
        raw(v.data(), v.size() * sizeof(T));
    }
    void put(const model::Sha256& key) { out.insert(out.end(), key.begin(), key.end()); }
    std::vector<u8> out;

private:
    void raw(const void* data, std::size_t bytes) {
        put(static_cast<u64>(bytes));
        const auto* p = static_cast<const u8*>(data);
        out.insert(out.end(), p, p + bytes);
    }
};

class Reader {
public:
    Reader(const u8* data, std::size_t size) : data_(data), size_(size) {}
    template <class T>
    void get(T& v) {
        static_assert(std::is_arithmetic_v<T> || std::is_enum_v<T>);
        if (!take(sizeof(T))) return;
        std::memcpy(&v, data_ + pos_ - sizeof(T), sizeof(T));
    }
    void get(std::string& s) {
        const std::size_t n = length(1);
        if (!take(n)) return;
        s.assign(reinterpret_cast<const char*>(data_ + pos_ - n), n);
    }
    template <class T>
    void get(std::vector<T>& v) {
        static_assert(std::is_arithmetic_v<T>);
        const std::size_t n = length(sizeof(T));
        if (!take(n)) return;
        v.resize(n / sizeof(T));
        if (n) std::memcpy(v.data(), data_ + pos_ - n, n);
    }
    void get(model::Sha256& key) {
        if (!take(key.size())) return;
        std::memcpy(key.data(), data_ + pos_ - key.size(), key.size());
    }
    // An element count for a vector of structs, bounded by what is left so a corrupt count cannot
    // ask for gigabytes.
    std::size_t count(std::size_t min_element_bytes) {
        u64 n = 0;
        get(n);
        if (!ok_ || n > (size_ - pos_) / min_element_bytes) {
            ok_ = false;
            return 0;
        }
        return static_cast<std::size_t>(n);
    }
    bool ok() const noexcept { return ok_; }
    bool at_end() const noexcept { return pos_ == size_; }

private:
    std::size_t length(std::size_t element) {
        u64 n = 0;
        get(n);
        if (!ok_ || n > size_ - pos_ || n % element != 0) {
            ok_ = false;
            return 0;
        }
        return static_cast<std::size_t>(n);
    }
    bool take(std::size_t n) {
        if (!ok_ || n > size_ - pos_) {
            ok_ = false;
            return false;
        }
        pos_ += n;
        return true;
    }
    const u8* data_;
    std::size_t size_;
    std::size_t pos_{0};
    bool ok_{true};
};

void write(Writer& w, const Diagnostic& d) {
    w.put(d.severity);
    w.put(d.code);
    w.put(d.message);
    w.put(d.subject);
    w.put(static_cast<u8>(d.spec_id.has_value()));
    if (d.spec_id) w.put(*d.spec_id);
}
void read(Reader& r, Diagnostic& d) {
    r.get(d.severity);
    r.get(d.code);
    r.get(d.message);
    r.get(d.subject);
    u8 has_spec = 0;
    r.get(has_spec);
    if (has_spec) r.get(d.spec_id.emplace());
}

void write(Writer& w, const bakes::BakeReport& rep) {
    w.put(static_cast<u64>(rep.stages.size()));
    for (const bakes::StageTiming& s : rep.stages) {
        w.put(s.stage);
        w.put(s.ms);
    }
    w.put(rep.rays);
    w.put(rep.rays_per_second);
    w.put(rep.sample_batch);
    w.put(rep.texels_in_chart);
    w.put(rep.texels_inside_geometry);
    w.put(rep.dead_probes_filled);
    w.put(rep.standins_in_capture);
    w.put(rep.values_clamped);
    w.put(rep.working_set_increment_peak);
    w.put(rep.vram_peak);
    w.put(rep.adapter);
    w.put(rep.driver);
    w.put(static_cast<u64>(rep.warnings.size()));
    for (const Diagnostic& d : rep.warnings) write(w, d);
}
void read(Reader& r, bakes::BakeReport& rep) {
    rep.stages.resize(r.count(16));
    for (bakes::StageTiming& s : rep.stages) {
        r.get(s.stage);
        r.get(s.ms);
    }
    r.get(rep.rays);
    r.get(rep.rays_per_second);
    r.get(rep.sample_batch);
    r.get(rep.texels_in_chart);
    r.get(rep.texels_inside_geometry);
    r.get(rep.dead_probes_filled);
    r.get(rep.standins_in_capture);
    r.get(rep.values_clamped);
    r.get(rep.working_set_increment_peak);
    r.get(rep.vram_peak);
    r.get(rep.adapter);
    r.get(rep.driver);
    rep.warnings.resize(r.count(8));
    for (Diagnostic& d : rep.warnings) read(r, d);
}

void write(Writer& w, const std::vector<bakes::ArtifactFile>& files) {
    w.put(static_cast<u64>(files.size()));
    for (const bakes::ArtifactFile& f : files) {
        w.put(f.role);
        w.put(f.type);
        w.put(f.name);
        w.put(f.type_name);
        w.put(f.bytes);
    }
}
void read(Reader& r, std::vector<bakes::ArtifactFile>& files) {
    files.resize(r.count(8));
    for (bakes::ArtifactFile& f : files) {
        r.get(f.role);
        r.get(f.type);
        r.get(f.name);
        r.get(f.type_name);
        r.get(f.bytes);
    }
}

void write(Writer& w, const std::vector<bakes::MeshSpan>& spans) {
    w.put(static_cast<u64>(spans.size()));
    for (const bakes::MeshSpan& s : spans) {
        w.put(s.bake_id);
        w.put(s.first);
        w.put(s.count);
    }
}
void read(Reader& r, std::vector<bakes::MeshSpan>& spans) {
    spans.resize(r.count(16));
    for (bakes::MeshSpan& s : spans) {
        r.get(s.bake_id);
        r.get(s.first);
        r.get(s.count);
    }
}

void write(Writer& w, const bakes::ChartPlan& plan) {
    w.put(plan.set_count);
    w.put(plan.set_slices);
    w.put(plan.level_slices);
    w.put(static_cast<u64>(plan.instances.size()));
    for (const bakes::InstanceChart& c : plan.instances) {
        w.put(c.actor);
        w.put(c.set);
        w.put(c.first_span);
        w.put(c.span_count);
        w.put(static_cast<u8>(c.new_chart));
    }
    write(w, plan.spans);
    write(w, plan.meshes_rows);
    w.put(plan.pool);
    w.put(static_cast<u64>(plan.new_islands.size()));
    for (const bakes::IslandRect& i : plan.new_islands) {
        w.put(i.actor);
        w.put(i.ref);
        w.put(i.island);
        w.put(i.set);
        w.put(i.x);
        w.put(i.y);
        w.put(i.w);
        w.put(i.h);
    }
    w.put(plan.unlit_new);
    w.put(static_cast<u8>(plan.identity));
}
void read(Reader& r, bakes::ChartPlan& plan) {
    r.get(plan.set_count);
    r.get(plan.set_slices);
    r.get(plan.level_slices);
    plan.instances.resize(r.count(15));
    for (bakes::InstanceChart& c : plan.instances) {
        u8 new_chart = 0;
        r.get(c.actor);
        r.get(c.set);
        r.get(c.first_span);
        r.get(c.span_count);
        r.get(new_chart);
        c.new_chart = new_chart != 0;
    }
    read(r, plan.spans);
    read(r, plan.meshes_rows);
    r.get(plan.pool);
    plan.new_islands.resize(r.count(22));
    for (bakes::IslandRect& i : plan.new_islands) {
        r.get(i.actor);
        r.get(i.ref);
        r.get(i.island);
        r.get(i.set);
        r.get(i.x);
        r.get(i.y);
        r.get(i.w);
        r.get(i.h);
    }
    r.get(plan.unlit_new);
    u8 identity = 0;
    r.get(identity);
    plan.identity = identity != 0;
}

void write(Writer& w, const std::vector<bakes::ResourceRef>& refs) {
    w.put(static_cast<u64>(refs.size()));
    for (const bakes::ResourceRef& ref : refs) {
        w.put(ref.type);
        w.put(ref.name);
    }
}
void read(Reader& r, std::vector<bakes::ResourceRef>& refs) {
    refs.resize(r.count(16));
    for (bakes::ResourceRef& ref : refs) {
        r.get(ref.type);
        r.get(ref.name);
    }
}

void write_body(Writer& w, const bakes::LightingArtifacts& a) {
    w.put(a.key);
    w.put(a.quality);
    w.put(a.calibration);
    w.put(a.fit_error_ev);
    write(w, a.charts);
    write(w, a.files);
    w.put(a.irradiance_block);
    write(w, a.load_list_add);
    write(w, a.load_list_drop);
    write(w, a.report);
}
void read_body(Reader& r, bakes::LightingArtifacts& a) {
    r.get(a.key);
    r.get(a.quality);
    r.get(a.calibration);
    r.get(a.fit_error_ev);
    read(r, a.charts);
    read(r, a.files);
    r.get(a.irradiance_block);
    read(r, a.load_list_add);
    read(r, a.load_list_drop);
    read(r, a.report);
}
void write_body(Writer& w, const bakes::ProbeArtifacts& a) {
    w.put(a.key);
    w.put(a.captured_over);
    w.put(a.quality);
    write(w, a.files);
    write(w, a.report);
}
void read_body(Reader& r, bakes::ProbeArtifacts& a) {
    r.get(a.key);
    r.get(a.captured_over);
    r.get(a.quality);
    read(r, a.files);
    read(r, a.report);
}

template <class A>
std::vector<u8> serialise(Part part, const A& artifacts) {
    Writer w;
    w.put(kMagic);
    w.put(kFormat);
    w.put(part);
    w.put(artifacts.baker_version);
    w.put(artifacts.baker_build);
    write_body(w, artifacts);
    w.put(checksum(w.out.data(), w.out.size()));
    return std::move(w.out);
}

template <class A>
std::shared_ptr<const A> deserialise(Part part, const std::vector<u8>& bytes) {
    if (bytes.size() < 17) return nullptr;
    const std::size_t body = bytes.size() - 8;
    u64 stored = 0;
    std::memcpy(&stored, bytes.data() + body, 8);
    if (stored != checksum(bytes.data(), body)) return nullptr;
    Reader r(bytes.data(), body);
    u32 magic = 0, format = 0;
    Part got{};
    r.get(magic);
    r.get(format);
    r.get(got);
    if (!r.ok() || magic != kMagic || (format != kFormat && format != kFormatBeforeBakerBuild && format != kFormatBeforeBakerVersion) || got != part) return nullptr;
    auto artifacts = std::make_shared<A>();
    // An older entry does not say which baker wrote it, so it reads as stale rather than current.
    artifacts->baker_version = 0;
    artifacts->baker_build = 0;
    if (format >= kFormatBeforeBakerBuild) r.get(artifacts->baker_version);
    if (format == kFormat) r.get(artifacts->baker_build);
    read_body(r, *artifacts);
    if (!r.ok() || !r.at_end()) return nullptr;
    return artifacts;
}

const char* quality_name(bakes::BakeQuality q) { return q == bakes::BakeQuality::Final ? "Final" : "Preview"; }

void manifest_common(std::ostream& m, Part part, const model::Sha256& key, bakes::BakeQuality quality) {
    m << "format\t" << kFormat << "\npart\t" << (part == Part::Lighting ? "lighting" : "probes") << "\n";
    m << "key\t" << sha_key(key) << "\nquality\t" << quality_name(quality) << "\n";
}

void manifest_files(std::ostream& m, const std::vector<bakes::ArtifactFile>& files,
                    const bakes::BakeReport& report, std::size_t bytes) {
    m << "bytes\t" << bytes << "\nadapter\t" << report.adapter << "\ndriver\t" << report.driver << "\n";
    for (const bakes::ArtifactFile& f : files) {
        m << "file\t" << static_cast<u32>(f.role) << "\t" << foundation::HexKey(static_cast<u64>(f.type)) << "\t"
          << foundation::HexKey(static_cast<u64>(f.name)) << "\t" << f.type_name << "\t" << f.bytes.size() << "\n";
    }
}

void write_manifest(std::ostream& m, const bakes::LightingArtifacts& a, std::size_t bytes) {
    manifest_common(m, Part::Lighting, a.key, a.quality);
    m << "calibration\t" << static_cast<u32>(a.calibration) << "\n";
    manifest_files(m, a.files, a.report, bytes);
}

void write_manifest(std::ostream& m, const bakes::ProbeArtifacts& a, std::size_t bytes) {
    manifest_common(m, Part::Probes, a.key, a.quality);
    m << "captured_over\t" << sha_key(a.captured_over) << "\n";
    manifest_files(m, a.files, a.report, bytes);
}

template <class A>
bool write_manifest_file(const fs::path& path, const A& artifacts, std::size_t bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    write_manifest(out, artifacts, bytes);
    out.close();
    return !out.fail();
}

bool write_file(const fs::path& path, const void* data, std::size_t size) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    out.close();
    return static_cast<bool>(out);
}

bool read_file(const fs::path& path, std::vector<u8>& out) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return false;
    const std::streamoff size = in.tellg();
    if (size < 0) return false;
    out.resize(static_cast<std::size_t>(size));
    in.seekg(0);
    in.read(reinterpret_cast<char*>(out.data()), size);
    return static_cast<bool>(in);
}

Diagnostic cache_error(std::string message, const fs::path& where) {
    std::string shown = echo::path_utf8(where);
    if (shown.starts_with(R"(\\?\UNC\)")) shown.replace(0, 8, R"(\\)");
    else if (shown.starts_with(R"(\\?\)")) shown.erase(0, 4);
    return {Severity::Blocking, "BAKE.CACHE.WRITE", std::move(message), std::move(shown), {}};
}

}  // namespace

struct BakeCache::State {
    struct Entry {
        Part part{};
        bakes::BakeQuality quality{};
        u64 bytes{};
        u64 stamp{};   // last store or hit; newest wins retention
    };
    struct Loaded {
        fs::path name;
        std::shared_ptr<const void> artifacts;
        u64 bytes{};
    };

    BakeCacheLimits limits;
    mutable std::mutex mutex;
    std::map<fs::path, Entry> disk;
    u64 disk_total{};
    u64 next_stamp{1};
    mutable std::list<Loaded> memory;   // front = most recently used
    mutable std::map<fs::path, std::list<Loaded>::iterator> memory_index;
    mutable u64 memory_total{};
    u64 tmp_sequence{};
    std::unordered_map<u64, std::pair<std::optional<model::Sha256>, std::optional<model::Sha256>>> baked_from;

    void remember(const fs::path& name, std::shared_ptr<const void> artifacts, u64 bytes) const {
        if (auto it = memory_index.find(name); it != memory_index.end()) {
            memory.splice(memory.begin(), memory, it->second);
            return;
        }
        memory.push_front({name, std::move(artifacts), bytes});
        memory_index[name] = memory.begin();
        memory_total += bytes;
        while (memory_total > limits.memory_bytes && memory.size() > 1) {
            memory_total -= memory.back().bytes;
            memory_index.erase(memory.back().name);
            memory.pop_back();
        }
    }

    void forget(const fs::path& root, fs::path name) {   // by value: callers pass map keys it erases
        if (auto it = disk.find(name); it != disk.end()) {
            disk_total -= it->second.bytes;
            disk.erase(it);
        }
        if (auto it = memory_index.find(name); it != memory_index.end()) {
            memory_total -= it->second->bytes;
            memory.erase(it->second);
            memory_index.erase(it);
        }
        std::error_code ec;
        fs::remove_all(root / name, ec);
    }

    void enforce_retention(const fs::path& root, const fs::path& keep) {
        const Entry& kept = disk.at(keep);
        std::vector<std::pair<u64, fs::path>> same;
        for (const auto& [name, e] : disk) {
            if (e.part == kept.part && e.quality == kept.quality) same.emplace_back(e.stamp, name);
        }
        std::sort(same.begin(), same.end(), std::greater<>());
        for (std::size_t i = limits.newest_per_quality; i < same.size(); ++i) {
            if (same[i].second != keep) forget(root, same[i].second);
        }
        while (disk_total > limits.disk_bytes && disk.size() > 1) {
            auto oldest = disk.end();
            for (auto it = disk.begin(); it != disk.end(); ++it) {
                if (it->first != keep && (oldest == disk.end() || it->second.stamp < oldest->second.stamp)) oldest = it;
            }
            if (oldest == disk.end()) break;
            forget(root, oldest->first);
        }
    }
};

BakeCache::BakeCache(std::filesystem::path root) : BakeCache(std::move(root), BakeCacheLimits{}) {}

BakeCache::BakeCache(std::filesystem::path root, BakeCacheLimits limits)
    : root_(extended_length(root)), state_(std::make_unique<State>()) {
    state_->limits = limits;
    std::error_code ec;
    if (!fs::is_directory(root_, ec)) return;
    load_baked_from();
    // Entries are only ever renamed into place complete, so a ".tmp" folder is a store in flight or
    // one a crash or kill interrupted. Only the latter is removed: another editor over the same root
    // (the shared cache of unsaved projects) may be writing one right now.
    std::vector<std::pair<fs::file_time_type, fs::path>> found;
    for (const fs::directory_entry& d : fs::directory_iterator(root_, ec)) {
        const std::string name = echo::path_utf8(d.path().filename());
        if (name.find(".tmp") != std::string::npos) {
            if (!tmp_writer_alive(name)) fs::remove_all(d.path(), ec);
            continue;
        }
        if (name.size() != 66 || (name[0] != 'L' && name[0] != 'P') || name[1] != '-') continue;
        std::ifstream manifest(d.path() / kManifestFile);
        std::string key, value;
        State::Entry entry{name[0] == 'L' ? Part::Lighting : Part::Probes};
        bool have_quality = false, have_bytes = false;
        std::string line;
        while (std::getline(manifest, line)) {
            const std::size_t tab = line.find('\t');
            if (tab == std::string::npos) continue;
            key = line.substr(0, tab);
            value = line.substr(tab + 1);
            if (key == "quality") {
                have_quality = value == "Final" || value == "Preview";
                entry.quality = value == "Final" ? bakes::BakeQuality::Final : bakes::BakeQuality::Preview;
            } else if (key == "bytes") {
                entry.bytes = std::strtoull(value.c_str(), nullptr, 10);
                have_bytes = true;
            }
        }
        const fs::file_time_type written = fs::last_write_time(d.path() / kArtifactsFile, ec);
        if (!have_quality || !have_bytes || ec) {
            fs::remove_all(d.path(), ec);
            continue;
        }
        state_->disk[d.path().filename()] = entry;
        state_->disk_total += entry.bytes;
        found.emplace_back(written, d.path().filename());
    }
    std::sort(found.begin(), found.end());
    for (const auto& [time, name] : found) state_->disk[name].stamp = state_->next_stamp++;
}

BakeCache::~BakeCache() = default;

template <class A>
static std::shared_ptr<const A> find_in(const fs::path& root, auto& s, Part part, const model::Sha256& key) {
    const fs::path name = entry_name(part, key);
    std::lock_guard lock(s.mutex);
    if (auto it = s.memory_index.find(name); it != s.memory_index.end()) {
        s.memory.splice(s.memory.begin(), s.memory, it->second);
        return std::static_pointer_cast<const A>(it->second->artifacts);
    }
    auto entry = s.disk.find(name);
    if (entry == s.disk.end()) return nullptr;
    std::vector<u8> bytes;
    std::shared_ptr<const A> artifacts;
    if (read_file(root / name / kArtifactsFile, bytes)) artifacts = deserialise<A>(part, bytes);
    if (!artifacts || artifacts->key != key) {
        s.forget(root, name);
        return nullptr;
    }
    entry->second.stamp = s.next_stamp++;
    std::error_code ec;
    fs::last_write_time(root / name / kArtifactsFile, fs::file_time_type::clock::now(), ec);
    s.remember(name, artifacts, bytes.size());
    return artifacts;
}

template <class A>
static Status store_in(const fs::path& root, auto& s, Part part, const A& artifacts) {
    const fs::path name = entry_name(part, artifacts.key);
    const std::vector<u8> bytes = serialise(part, artifacts);

    std::lock_guard lock(s.mutex);
    std::error_code ec;
    if (auto it = s.disk.find(name); it != s.disk.end()) {
        it->second.stamp = s.next_stamp++;
        fs::last_write_time(root / name / kArtifactsFile, fs::file_time_type::clock::now(), ec);
        return Status{};
    }
    fs::create_directories(root, ec);
    fs::path tmp = root / name;
    tmp += ".tmp-" + std::to_string(ECHO_GETPID()) + "-" + std::to_string(s.tmp_sequence++);
    fs::remove_all(tmp, ec);
    if (!fs::create_directories(tmp, ec)) {
        return Status({cache_error("The bake cache folder could not be created, so this bake is not kept for next time. "
                                   "Check that the drive has space and the folder is writable.", tmp)});
    }
    if (!write_file(tmp / kArtifactsFile, bytes.data(), bytes.size())
        || !write_manifest_file(tmp / kManifestFile, artifacts, bytes.size())) {
        fs::remove_all(tmp, ec);
        return Status({cache_error("The bake could not be written to the cache, so it is not kept for next time. "
                                   "Check that the drive has space.", tmp)});
    }
    fs::rename(tmp, root / name, ec);
    if (ec) {
        const std::string reason = ec.message();
        fs::remove_all(tmp, ec);
        return Status({cache_error("The bake could not be moved into the cache, so it is not kept for next time. ("
                                       + reason + ")",
                                   root / name)});
    }
    s.disk[name] = {part, artifacts.quality, bytes.size(), s.next_stamp++};
    s.disk_total += bytes.size();
    s.enforce_retention(root, name);
    return Status{};
}

std::shared_ptr<const bakes::LightingArtifacts> BakeCache::find_lighting(const model::Sha256& key) const {
    return find_in<bakes::LightingArtifacts>(root_, *state_, Part::Lighting, key);
}
std::shared_ptr<const bakes::ProbeArtifacts> BakeCache::find_probes(const model::Sha256& key) const {
    return find_in<bakes::ProbeArtifacts>(root_, *state_, Part::Probes, key);
}
Status BakeCache::store(const bakes::LightingArtifacts& artifacts) {
    return store_in(root_, *state_, Part::Lighting, artifacts);
}
Status BakeCache::store(const bakes::ProbeArtifacts& artifacts) {
    return store_in(root_, *state_, Part::Probes, artifacts);
}

Status BakeCache::store_lightmaps(const bakes::LightmapBase& lightmaps) {
    const fs::path folder = root_ / entry_name(Part::Lighting, lightmaps.raw.key);
    {
        std::lock_guard lock(state_->mutex);
        if (!state_->disk.contains(entry_name(Part::Lighting, lightmaps.raw.key))) return Status{};
    }
    const std::vector<u8> bytes = bakes::serialise_lightmap_base(lightmaps);
    u64 sequence{};
    {
        std::lock_guard lock(state_->mutex);
        sequence = state_->tmp_sequence++;
    }
    const fs::path tmp = folder / (std::string(kLightmapsFile) + ".tmp-" + std::to_string(ECHO_GETPID()) + "-"
                                   + std::to_string(sequence));
    std::error_code ec;
    if (!write_file(tmp, bytes.data(), bytes.size())) {
        fs::remove(tmp, ec);
        return Status({cache_error("The bake's lightmaps could not be kept in the cache, so the next selective rebake "
                                   "lights every surface again. Check that the drive has space.", tmp)});
    }
    fs::rename(tmp, folder / kLightmapsFile, ec);
    if (ec) {
        const std::string reason = ec.message();
        fs::remove(tmp, ec);
        return Status({cache_error("The bake's lightmaps could not be moved into the cache. (" + reason + ")", folder)});
    }
    return Status{};
}

std::shared_ptr<const bakes::LightmapBase> BakeCache::find_lightmaps(const model::Sha256& key) const {
    std::vector<u8> bytes;
    if (!read_file(root_ / entry_name(Part::Lighting, key) / kLightmapsFile, bytes)) return nullptr;
    std::optional<bakes::LightmapBase> base = bakes::deserialise_lightmap_base(bytes);
    if (!base || base->raw.key != key) return nullptr;
    return std::make_shared<const bakes::LightmapBase>(std::move(*base));
}

u64 BakeCache::disk_bytes() const {
    std::lock_guard lock(state_->mutex);
    return state_->disk_total;
}
u64 BakeCache::memory_bytes() const {
    std::lock_guard lock(state_->mutex);
    return state_->memory_total;
}

std::filesystem::path bake_cache_root(const EditorSession& session) {
    if (!session.project_path().empty()) {
        fs::path root = session.project_path();
        root += ".bake";
        return root;
    }
    return user_bake_cache_dir();
}

fs::path user_bake_cache_dir() {
    fs::path root = echo::app_data_root();
    if (root.empty()) {
        std::error_code ec;
        root = echo::resolve_app_data_root(fs::temp_directory_path(ec));
    }
    return root / "bake-cache";
}

constexpr const char* kBakedFromFile = "baked_from.tsv";

std::optional<model::Sha256> parse_key(std::string_view text) {
    model::Sha256 key{};
    if (text.size() != 2 * key.size()) return std::nullopt;
    for (std::size_t i = 0; i < key.size(); ++i) {
        const auto [end, ec] = std::from_chars(text.data() + 2 * i, text.data() + 2 * i + 2, key[i], 16);
        if (ec != std::errc{} || end != text.data() + 2 * i + 2) return std::nullopt;
    }
    return key;
}

void BakeCache::load_baked_from() {
    std::ifstream in(root_ / kBakedFromFile);
    std::string line;
    while (std::getline(in, line)) {
        const std::size_t a = line.find('\t'), b = a == std::string::npos ? a : line.find('\t', a + 1);
        if (b == std::string::npos) continue;
        u64 digest{};
        if (std::from_chars(line.data(), line.data() + a, digest, 16).ec != std::errc{}) continue;
        state_->baked_from[digest] = {parse_key(std::string_view(line).substr(a + 1, b - a - 1)), parse_key(std::string_view(line).substr(b + 1))};
    }
}

void BakeCache::note_baked_from(u64 digest, const bakes::BakeState& state) {
    if (!state.lighting && !state.probes) return;
    std::optional<model::Sha256> lighting, probes;
    if (state.lighting) lighting = state.lighting->key;
    if (state.probes) probes = state.probes->key;
    std::lock_guard lock(state_->mutex);
    auto& known = state_->baked_from[digest];
    if (known == std::pair{lighting, probes}) return;
    known = {lighting, probes};
    std::error_code ec;
    fs::create_directories(root_, ec);
    std::ofstream out(root_ / kBakedFromFile, std::ios::app);
    out << foundation::HexKey(digest) << '\t';
    if (lighting) out << sha_key(*lighting);
    else out << '-';
    out << '\t';
    if (probes) out << sha_key(*probes);
    else out << '-';
    out << '\n';
}

bakes::BakeState BakeCache::find_baked_from(u64 digest) const {
    std::optional<model::Sha256> lighting, probes;
    {
        std::lock_guard lock(state_->mutex);
        const auto it = state_->baked_from.find(digest);
        if (it == state_->baked_from.end()) return {};
        std::tie(lighting, probes) = it->second;
    }
    bakes::BakeState state;
    if (lighting) state.lighting = find_lighting(*lighting);
    if (probes) state.probes = find_probes(*probes);
    return state;
}

}  // namespace echo::ui
