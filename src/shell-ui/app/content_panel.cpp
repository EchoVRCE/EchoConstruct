#include <array>
#include <echo/foundation/id_name.hpp>
#include <echo/persistence/minted_name.hpp>
#include <algorithm>
#include <atomic>
#include <stdexcept>
#include <chrono>
#include <cctype>
#include <cstring>
#include <deque>
#include <fstream>
#include <future>
#include <mutex>
#include <optional>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <numbers>
#include <unordered_set>

#include <imgui_internal.h>

#include <echo/codecs/block_compress.hpp>
#include <echo/codecs/ui_canvas_add.hpp>
#include <echo/persistence/canvas_edits.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/importers/resource_catalog.hpp>
#include <echo/foundation/gpu_guard.hpp>
#include <echo/renderer/bake.hpp>
#include <echo/renderer/live_scene.hpp>
#include <ui/app_jobs.hpp>
#include <ui/content_preview.hpp>
#include <ui/decal_place.hpp>
#include <ui/gated_insert.hpp>
#include <ui/generated_content.hpp>
#include <ui/kit_catalog.hpp>
#include <ui/particle_parts.hpp>
#include <ui/mesh_source.hpp>
#include <ui/object_names.hpp>
#include <ui/prop_favourites.hpp>
#include <ui/prop_shelf.hpp>
#include <ui/quest_library.hpp>
#include <ui/finding_text.hpp>
#include <ui/map_builder.hpp>
#include <ui/inspect_setup.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/foundation/work_counters.hpp>

#include "add_catalog.hpp"
#include "commands.hpp"
#include "frame_hooks.hpp"
#include "light_overlay.hpp"
#include "library_panel.hpp"
#include <ui/shell_layout.hpp>
#include <ui/game_names.hpp>
#include <ui/id_name_snapshot.hpp>
#include "page_work.hpp"
#include "panels.hpp"
#include "placement_vary.hpp"
#include "prefab_ui.hpp"
#include "add_popup.hpp"
#include "screens_page.hpp"
#include "selftest_registry.hpp"
#include "shell.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "ui_test_hooks.hpp"
#include "vertex_snap.hpp"
#include "viewport_tools.hpp"

#include <windows.h>

namespace echo::shell {
namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

constexpr const char* kPayload = "EMK2_CONTENT";
constexpr const char* kKitPayload = "EMK2_KIT";
constexpr const char* kLightPayload = "EMK2_LIGHT";
constexpr const char* kEffectPayload = "EMK2_EFFECT";
// Bump when the picture changes (camera, framing, renderer defaults): old stores are then never read. The build is not
// in the key: a new editor would draw every picture again, some minutes of the graphics card for the same pictures.
constexpr const char* kPreviewVersion = "prop-5";
constexpr std::size_t kStoresKept = 4;   // so two game folders opened in turn do not redraw each other's

f32 ms_since(Clock::time_point t) { return std::chrono::duration<f32, std::milli>(Clock::now() - t).count(); }

// The preview store: a header, then one record per prop appended as it is drawn, so a store cut short
// by a crash keeps every whole record. A later record for the same key wins.
struct StoreHeader {
    char magic[8];
    u32  edge;
    u32  record_bytes;
};
struct RecordHead {
    u64 key;
    u64 has_picture;   // 0: the prop has nothing to frame; the blocks are zero
};
constexpr std::array<char, 8> kStoreMagic{'E', 'M', 'K', '2', 'P', 'R', 'V', '1'};
constexpr std::size_t         kRecordBytes = sizeof(RecordHead) + kPreviewBytes;

bool valid_header(const StoreHeader& header) {
    return std::equal(kStoreMagic.begin(), kStoreMagic.end(), header.magic) && header.edge == kPreviewEdge
           && header.record_bytes == kRecordBytes;
}

// Where the pictures of this Content data are kept: a change to how they are drawn, or to any file of
// the corpus the pictures are drawn from (meshes, textures, materials, levels), names another store.
// Listing the corpus costs a few hundred ms, so the preview thread does it.
fs::path preview_store_file(const fs::path& corpus, const fs::path& store_dir) {
    u64        h = 1469598103934665603ull;
    const auto mix = [&h](const void* data, std::size_t bytes) {
        for (std::size_t i = 0; i < bytes; ++i) h = (h ^ static_cast<const u8*>(data)[i]) * 1099511628211ull;
        h = (h ^ 0xFF) * 1099511628211ull;
    };
    const auto mix_text = [&mix](std::string_view text) { mix(text.data(), text.size()); };
    mix_text(kPreviewVersion);
    mix_text(ui::thumbnail_lighting_name(ui::kContentPreviewLighting));
    const std::u8string root = corpus.generic_u8string();
    mix(root.data(), root.size());
    std::error_code       ec;
    std::vector<fs::path> dirs;
    for (const fs::directory_entry& e : fs::directory_iterator(corpus, ec)) {
        if (e.is_directory(ec)) dirs.push_back(e.path());
    }
    std::sort(dirs.begin(), dirs.end());
    struct Row {
        std::wstring name;
        u64          size;
        i64          time;
    };
    std::vector<Row> rows;
    for (const fs::path& dir : dirs) {
        rows.clear();
        for (const fs::directory_entry& f : fs::directory_iterator(dir, ec)) {
            std::error_code stat_ec;
            const u64       size = f.is_regular_file(stat_ec) ? static_cast<u64>(f.file_size(stat_ec)) : 0;
            rows.push_back({f.path().filename().native(), size, static_cast<i64>(f.last_write_time(stat_ec).time_since_epoch().count())});
        }
        std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.name < b.name; });
        const std::wstring dir_name = dir.filename().native();
        mix(dir_name.data(), dir_name.size() * sizeof(wchar_t));
        for (const Row& r : rows) {
            mix(r.name.data(), r.name.size() * sizeof(wchar_t));
            mix(&r.size, sizeof r.size);
            mix(&r.time, sizeof r.time);
        }
    }
    char name[40];
    std::snprintf(name, sizeof name, "%016llx.previews", static_cast<unsigned long long>(h));
    return store_dir / name;
}

// Set before any store is opened; the preview thread only reads it.
ContentMutant store_mutant{};

// Held while a store is read, trimmed or appended to, so editors sharing an exe dir never interleave or
// cut each other's records. Windows drops it if the holder dies.
class StoreLock {
public:
    explicit StoreLock(const fs::path& file)
        : handle_(CreateFileW(file.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)) {
        OVERLAPPED whole{};
        locked_ = handle_ != INVALID_HANDLE_VALUE && store_mutant != ContentMutant::StoreUnlocked && LockFileEx(handle_, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &whole) != 0;
    }
    ~StoreLock() {
        OVERLAPPED whole{};
        if (locked_) UnlockFileEx(handle_, 0, 1, 0, &whole);
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
    }
    StoreLock(const StoreLock&) = delete;
    StoreLock& operator=(const StoreLock&) = delete;

private:
    HANDLE handle_;
    bool   locked_{};
};

// One store file. Every read and write holds the lock and checks the file as it is now: another editor
// may have appended to it, or a build pruning its stores deleted it.
class PreviewStore {
public:
    PreviewStore() = default;
    explicit PreviewStore(fs::path file) : file_(std::move(file)), lock_file_(file_.parent_path() / "previews.lock") {
        std::error_code ec;
        fs::create_directories(file_.parent_path(), ec);
    }

    // The whole file, and each key's offset of its blocks (0: no picture). An unreadable store is
    // started afresh.
    std::vector<u8> read(std::unordered_map<u64, std::size_t>& record_of) {
        const StoreLock lock(lock_file_);
        std::vector<u8> bytes;
        {
            std::ifstream in(file_, std::ios::binary | std::ios::ate);
            if (in) {
                bytes.resize(static_cast<std::size_t>(in.tellg()));
                in.seekg(0);
                if (!in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) bytes.clear();
            }
        }
        StoreHeader header{};
        if (bytes.size() >= sizeof header) std::memcpy(&header, bytes.data(), sizeof header);
        if (bytes.size() < sizeof header || !valid_header(header)) {
            write_fresh();
            return {};
        }
        const std::size_t records = (bytes.size() - sizeof header) / kRecordBytes;
        for (std::size_t r = 0; r < records; ++r) {
            const std::size_t at = sizeof header + r * kRecordBytes;
            RecordHead        head;
            std::memcpy(&head, bytes.data() + at, sizeof head);
            record_of[head.key] = head.has_picture != 0 ? at + sizeof head : 0;
        }
        trim_to_whole_records(bytes.size());
        return bytes;
    }

    void append(u64 key, const std::vector<u8>& bc1) {
        std::vector<char> record(kRecordBytes, 0);
        const RecordHead  head{key, bc1.empty() ? 0u : 1u};
        std::memcpy(record.data(), &head, sizeof head);
        std::copy(bc1.begin(), bc1.end(), record.begin() + sizeof head);
        const StoreLock      lock(lock_file_);
        std::error_code      ec;
        const std::uintmax_t size = fs::file_size(file_, ec);
        StoreHeader          header{};
        if (!ec && size >= sizeof header) {
            std::ifstream in(file_, std::ios::binary);
            in.read(reinterpret_cast<char*>(&header), sizeof header);
        }
        if (ec || size < sizeof header || !valid_header(header)) write_fresh();
        else trim_to_whole_records(size);
        std::ofstream out(file_, std::ios::binary | std::ios::app);
        out.write(record.data(), static_cast<std::streamsize>(record.size()));
    }

    void prune_others() {
        const StoreLock lock(lock_file_);
        std::error_code                                      ec;
        std::vector<std::pair<fs::file_time_type, fs::path>> others;
        for (const fs::directory_entry& e : fs::directory_iterator(file_.parent_path(), ec)) {
            if (e.path().extension() == file_.extension() && e.path() != file_) others.emplace_back(e.last_write_time(ec), e.path());
        }
        if (others.size() < kStoresKept) return;
        std::sort(others.begin(), others.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        for (std::size_t i = kStoresKept - 1; i < others.size(); ++i) fs::remove(others[i].second, ec);
    }

private:
    void write_fresh() {
        std::ofstream out(file_, std::ios::binary | std::ios::trunc);
        StoreHeader   fresh{};
        std::copy(kStoreMagic.begin(), kStoreMagic.end(), fresh.magic);
        fresh.edge = kPreviewEdge;
        fresh.record_bytes = kRecordBytes;
        out.write(reinterpret_cast<const char*>(&fresh), sizeof fresh);
    }

    // A record cut short by an editor that died is dropped, so the next one lands on a record boundary.
    void trim_to_whole_records(std::uintmax_t size) {
        const std::uintmax_t whole = sizeof(StoreHeader) + (size - sizeof(StoreHeader)) / kRecordBytes * kRecordBytes;
        std::error_code      ec;
        if (whole != size) fs::resize_file(file_, whole, ec);
    }

    fs::path file_;
    fs::path lock_file_;
};

// Every prop's picture, made once per editor build and Content data and kept in one store file: the
// store is read whole first, then the props it lacks are drawn a level at a time, on a device and
// thread of their own, and appended to it. Slots the UI says are on screen are drawn first.
class PreviewMaker {
public:
    struct Job {
        u32              slot{};
        std::string      level;
        std::vector<u64> actors;   // one prop, or every member of a kit drawn together
        u64              key{};
    };
    struct Done {
        u32             slot{};
        std::vector<u8> bc1;   // kPreviewBytes, or empty: no picture
        bool            from_store{};
    };

    ~PreviewMaker() { stop(); }

    void start(fs::path corpus, std::vector<Job> jobs, fs::path store_dir = cache_dir() / "content-previews") {
        stop();
        corpus_ = std::move(corpus);
        store_dir_ = std::move(store_dir);
        jobs_ = std::move(jobs);
        quit_ = false;
        working_ = true;
        stored_ = -1;
        drawn_ = 0;
        drawing_ms_ = 0.f;
        todo_.clear();
        finished_.clear();
        todo_of_.clear();
        hurry_.clear();
        next_ = 0;
        thread_ = std::thread([this] { run(); });
    }

    void stop() {
        quit_ = true;
        if (thread_.joinable()) thread_.join();
        std::lock_guard lock(mutex_);
        done_.clear();
        working_ = false;
    }

    // The thread ends at its next step; opening a level is one step and can take many seconds.
    void ask_to_stop() { quit_ = true; }
    bool stopped() {
        std::lock_guard lock(mutex_);
        return !working_;
    }

    // Each frame: pictures are drawn only while tiles show them, and not until the user's hands have been still a moment.
    void pace(bool tiles_shown, bool hands_busy) noexcept {
        tiles_shown_ = tiles_shown;
        if (hands_busy) quiet_from_ = (Clock::now() + kHandsStill).time_since_epoch().count();
    }

    // Slots on screen that still lack a picture; replaces the previous list.
    void hurry(std::vector<u32> slots) {
        std::lock_guard lock(mutex_);
        hurry_ = std::move(slots);
    }

    std::vector<Done> take(std::size_t most) {
        std::lock_guard   lock(mutex_);
        const std::size_t n = std::min(most, done_.size());
        std::vector<Done> out(std::make_move_iterator(done_.begin()), std::make_move_iterator(done_.begin() + static_cast<std::ptrdiff_t>(n)));
        done_.erase(done_.begin(), done_.begin() + static_cast<std::ptrdiff_t>(n));
        return out;
    }

    bool idle() {
        std::lock_guard lock(mutex_);
        return !working_ && done_.empty();
    }
    // Pictures the store already had, or -1 before it was read.
    int  stored() const noexcept { return stored_; }
    // Props being drawn because the store lacked them, and how many are done.
    std::size_t to_draw() {
        std::lock_guard lock(mutex_);
        return todo_.size();
    }
    std::size_t drawn() const noexcept { return drawn_; }
    f32         drawing_ms() const noexcept { return drawing_ms_; }
    // Held back by a bake or probe capture in this process, or by another process's GPU job.
    bool        paused() const noexcept { return paused_; }
    bool        waiting() const noexcept { return waiting_; }

private:
    static constexpr std::chrono::milliseconds kHandsStill{400}, kLongestRest{100};

    void run() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);   // thumbnails yield to the UI thread
        store_ = PreviewStore(preview_store_file(corpus_, store_dir_));
        read_store();
        if (to_draw() != 0 && !quit_) draw_missing();
        std::lock_guard lock(mutex_);
        working_ = false;
    }

    void read_store() {
        std::unordered_map<u64, std::size_t> record_of;
        const std::vector<u8>                bytes = store_.read(record_of);
        store_.prune_others();

        std::deque<Done>         found;
        std::vector<std::size_t> todo;
        for (std::size_t i = 0; i < jobs_.size(); ++i) {
            const auto it = record_of.find(jobs_[i].key);
            if (it == record_of.end()) {
                todo.push_back(i);
                continue;
            }
            Done done{jobs_[i].slot, {}, true};
            if (it->second != 0) done.bc1.assign(bytes.begin() + static_cast<std::ptrdiff_t>(it->second),
                                                  bytes.begin() + static_cast<std::ptrdiff_t>(it->second + kPreviewBytes));
            found.push_back(std::move(done));
        }
        // A level at a time: opening one costs far more than drawing a prop.
        std::stable_sort(todo.begin(), todo.end(), [this](std::size_t a, std::size_t b) { return jobs_[a].level < jobs_[b].level; });
        std::unordered_map<u32, std::size_t> todo_of;
        for (std::size_t t = 0; t < todo.size(); ++t) todo_of[jobs_[todo[t]].slot] = t;
        std::lock_guard lock(mutex_);
        todo_ = std::move(todo);
        todo_of_ = std::move(todo_of);
        finished_.assign(todo_.size(), false);
        stored_ = static_cast<int>(found.size());
        for (Done& d : found) done_.push_back(std::move(d));
    }

    // The next todo_ index to draw: an on-screen slot of the open level, then any on-screen slot, then
    // the next in level order. None when all are drawn.
    std::optional<std::size_t> pick(const std::string& open_level) {
        std::lock_guard            lock(mutex_);
        std::optional<std::size_t> other_level;
        for (const u32 slot : hurry_) {
            const auto it = todo_of_.find(slot);
            if (it == todo_of_.end() || finished_[it->second]) continue;
            if (jobs_[todo_[it->second]].level == open_level) return it->second;
            if (!other_level) other_level = it->second;
        }
        if (other_level) return other_level;
        while (next_ < todo_.size() && finished_[next_]) ++next_;
        if (next_ < todo_.size()) return next_;
        return std::nullopt;
    }

    void draw_missing() {
        const Clock::time_point started = Clock::now();
        Result<render::PreviewPtr> created =
            render::PreviewRenderer::create({.clear_colour = ui::kContentPreviewBackground});
        render::PreviewPtr renderer = created.ok() ? std::move(created.value()) : nullptr;
        if (renderer) renderer->set_shading_cancel(&quit_);   // stop() does not wait out a cold compile
        std::string                             level;
        std::unique_ptr<importers::LoadedLevel> donor;
        std::unique_ptr<ui::ViewportAssets>     assets;
        while (!quit_) {
            if (gpusafe::exclusive_jobs() > 0) {
                if (!paused_.exchange(true)) render::log_bake_line("content-preview paused: a bake or probe capture is running");
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                continue;
            }
            paused_ = false;
            if (!tiles_shown_ || Clock::now().time_since_epoch().count() < quiet_from_) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
            const std::optional<std::size_t> t = pick(level);
            if (!t) break;
            const Clock::time_point began = Clock::now();
            const Job& job = jobs_[todo_[*t]];
            Done       done{job.slot, {}, false};
            if (renderer) {
                if (job.level != level) {
                    assets.reset();
                    Result<std::unique_ptr<importers::LoadedLevel>> loaded = importers::import_level_document(corpus_, job.level);
                    donor = loaded.has_value() ? std::move(loaded.value()) : nullptr;
                    if (donor) assets = std::make_unique<ui::ViewportAssets>(corpus_, job.level);
                    level = job.level;
                }
                // Empty: the prop has nothing to frame. None: the draw failed (level unreadable, device
                // busy or lost), so nothing is stored and the next pre-render tries it again.
                std::optional<std::vector<u8>> rgba;
                if (donor) {
                    const gpusafe::HeavyGpuJob gpu_job("content-preview", gpusafe::GpuJobKind::Yielding, &quit_,
                                                       [this] { waiting_ = true; });
                    waiting_ = false;
                    if (gpu_job.yielded()) continue;   // a bake or probe capture began: the loop's top pauses
                    if (!gpu_job.held()) break;
                    rgba = ui::prop_picture(*renderer, *donor, *assets, job.actors, kPreviewEdge);
                }
                if (rgba && !rgba->empty()) {
                    done.bc1 = codecs::compress_bc1(*rgba, kPreviewEdge, kPreviewEdge);
                    if (done.bc1.size() != kPreviewBytes) {
                        done.bc1.clear();
                        rgba.reset();
                    }
                }
                // After stop() the render may have drawn stand-ins: nothing is kept from it.
                if (quit_) break;
                if (rgba || store_mutant == ContentMutant::StoreFailedDraws) store_.append(job.key, done.bc1);
            }
            {
                std::lock_guard lock(mutex_);
                finished_[*t] = true;
                done_.push_back(std::move(done));
                ++drawn_;
                drawing_ms_ = ms_since(started);
            }
            // The map view has the card for as long as the picture did.
            std::this_thread::sleep_for(std::min<Clock::duration>(Clock::now() - began, kLongestRest));
        }
    }

    fs::path                                corpus_;
    fs::path                                store_dir_;
    PreviewStore                            store_;      // opened by the preview thread
    std::vector<Job>                        jobs_;
    std::thread                             thread_;
    std::mutex                              mutex_;
    std::deque<Done>                        done_;
    std::vector<std::size_t>                todo_;       // jobs_ indices the store lacks, by level; fixed once read
    std::vector<bool>                       finished_;   // per todo_ entry
    std::unordered_map<u32, std::size_t>    todo_of_;    // slot -> todo_ index
    std::vector<u32>                        hurry_;
    std::size_t                             next_{};
    std::atomic<bool>                       paused_{}, waiting_{}, tiles_shown_{};
    std::atomic<Clock::rep>                 quiet_from_{};
    std::atomic<bool>                       quit_{};     // also the worker renderer's shading cancel
    std::atomic<int>                        stored_{-1};
    std::atomic<std::size_t>                drawn_{};
    std::atomic<f32>                        drawing_ms_{};
    bool                                    working_{};
};

u64 preview_key(const importers::PaletteEntry& e) {
    char ids[48];
    std::snprintf(ids, sizeof ids, "|%016llx|%016llx", static_cast<unsigned long long>(e.actor), static_cast<unsigned long long>(e.model));
    return static_cast<u64>(rad_hash(e.level + ids));
}

enum class Picture : u8 { Pending, Shown, None };

using Scope = ui::LevelScope;

// The Effects tab's rows and labels, rebuilt only when the catalog or the search changes.
struct EffectRows {
    std::shared_ptr<const importers::EffectCatalog> catalog;
    std::string                                     search;
    std::vector<const importers::StockEffect*>      shown;
    std::vector<std::string>                        labels;
};

// A kit asked for before the shelf finished reading: placed the frame it is ready.
struct QueuedKit {
    std::string key;
    Vec3        point;
    std::string level;
};

// A placed prop whose level is still being read. The map shows a box for it; the map's data holds nothing of it yet.
struct QueuedProp {
    ui::PropKey key;
    std::string level;
    std::string label;
    Trs         pose;
    std::string varied;
    u64         map{};          // the session's generation
    std::size_t undo_depth{};   // when it was placed: Undo takes back newer edits first
};
struct ReadProp {
    std::shared_ptr<const importers::LoadedLevel> level;
    persist::ActorTemplate                        tmpl;
};
struct PropRead {
    ui::PropKey                   key;
    std::string                   level;
    std::filesystem::path         corpus;
    std::future<Result<ReadProp>> running;
    std::optional<ui::PropKey>    failed;   // the last read's, until whoever waits for it has been told
};
// A paste of objects whose level is not read yet: done again when it is.
struct QueuedPaste {
    u64         map{};
    std::size_t undo_depth{};
};

// The Props grid's shelf: every prop the filters pass, or only the starred or recently placed ones.
enum class Shelf : u8 { All, Favourites, Recent };

struct Content {
    importers::Palette                           palette;
    // Before `building`: members die in reverse order, so the future's destructor waits for the task
    // before the palette it fills is freed (a short session used to exit mid-build and crash).
    std::unique_ptr<importers::Palette>          next;       // filled by the build task
    std::unique_ptr<importers::Palette>          last;       // the list of the last scan, filled by the build task
    std::atomic<bool>                            last_read{};   // `last` is ready to take
    std::size_t                                  lists_taken{};
    std::future<Result<importers::Palette::BuildStats>> building;
    std::filesystem::path                        indexed_corpus;
    std::vector<std::string>                     indexed_levels;
    // XLEVEL: the All-levels catalog, built after the palette on its own task and handed to the controller.
    struct CatalogBuilt {
        Result<std::shared_ptr<const importers::ResourceCatalog>> catalog;
        importers::ResourceCatalog::BuildStats                    stats;
    };
    std::future<CatalogBuilt>                    catalog_building;
    std::string                                  status;
    std::atomic<std::size_t>                     levels_read{};
    std::atomic<bool>                            closing{};
    std::atomic<bool>                            reindexing{};
    std::vector<std::string>                     categories;
    std::vector<u32>                             shown;
    char                                         search[96]{};
    int                                          category{-1};
    Scope                                        scope{Scope::All};
    bool                                         filter_dirty{true};
    std::string                                  filtered_level;
    std::vector<std::string>                     pending_places;
    std::vector<std::pair<std::string, u64>>     pending_entries;   // {level, model or physics nodeid}
    std::vector<QueuedKit>                       queued_kits;
    std::deque<QueuedProp>                       queued_props;   // placed in this order
    std::optional<QueuedPaste>                   queued_paste;
    PropRead                                     prop_read;
    EffectRows                                   effect_rows;

    std::future<ui::KitShelf>                    kits_loading;
    std::string                                  kits_waiting;   // the generated-content status shown while kits are unavailable
    ui::KitShelf                                 kit_shelf;
    std::filesystem::path                        kits_corpus;
    bool                                         kits_ready{};
    bool                                         kits_held{};   // --selftest-add: the read is not committed while held
    bool                                         show_kits{};
    bool                                         show_effects{};
    bool                                         show_prefabs{};   // classic frame only: the Library draws its own Prefabs tab
    std::vector<u32>                             kits_shown;
    PreviewMaker                                 kit_previews;
    std::vector<Picture>                         kit_picture;   // per shelf entry; its slot is kit_slot_base + index
    u32                                          kit_slot_base{};
    std::optional<ui::KitOffer>                  kit_offer;

    PreviewMaker                                 previews;
    std::vector<u32>                             picture_of;  // per palette entry: the first entry of its model, whose picture it shows
    std::vector<Picture>                         picture;     // per palette entry, set for those in picture_of; its preview slot is its index
    u32                                          pictures_wanted{};
    std::vector<u32>                             hurried;     // the on-screen slots last passed to hurry()
    std::vector<u32>                             waiting;     // this frame's on-screen slots still without a picture
    u32                                          previews_finished{};
    u32                                          store_uploaded{};
    Clock::time_point                            previews_started;
    f32                                          store_load_ms{};
    bool                                         store_loaded{};
    int                                          stats_frame{-1};   // the ImGui frame `stats` describes
    u64                                          frame{};
    int                                          shown_frame{-1};   // the ImGui frame tiles were last drawn in

    Shelf                                        shelf{Shelf::All};
    std::unordered_map<ui::PropKey, u32, ui::PropKeyHash> entry_of_key;   // palette entry by prop key; built once per palette
    std::vector<bool>                            favourite;       // per palette entry, from the lists at lists_revision
    u64                                          lists_revision{~u64{0}};

    ContentFrameStats                            stats;
    std::optional<f32>                           scroll_to;
    ContentMutant                                mutant{};
};

Content& content() {
    static Content c;
    return c;
}

// The scan runs again only when the game's files or the editor changed; its result is kept.
const char* props_waiting() {
    const Content& c = content();
    if (!c.building.valid() || !c.reindexing) return c.status.c_str();
    static char text[96];
    std::snprintf(text, sizeof text, "%s: %zu of %zu maps read. This is done once.",
                  c.palette.entries().empty() ? "Finding the game's props" : "Looking for more props", c.levels_read.load(), c.indexed_levels.size());
    return text;
}

bool contains_folded(std::string_view text, std::string_view needle) {
    if (needle.empty()) return true;
    const auto it = std::search(text.begin(), text.end(), needle.begin(), needle.end(),
                                [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); });
    return it != text.end();
}

void start_index(Shell& s) {
    Content& c = content();
    std::vector<std::string> levels;
    for (const ui::StockLevelEntry& e : s.levels) {
        if (!e.name.empty()) levels.push_back(e.name);
    }
    c.indexed_corpus = s.settings.corpus;
    c.indexed_levels = levels;
    c.status = "Loading the game's props...";
    c.levels_read = 0;
    c.reindexing = false;
    c.next = std::make_unique<importers::Palette>();
    c.last = std::make_unique<importers::Palette>();
    c.last_read = false;
    c.building = ui::app_async([palette = c.next.get(), last = c.last.get(), last_read = &c.last_read, reindexing = &c.reindexing,
                                read = &c.levels_read, closing = &c.closing, corpus = s.settings.corpus, levels = std::move(levels)] {
        const foundation::ScopedIdNamer namer = foundation::ScopedIdNamer::none();   // the cache-key compare only (K)
        const std::filesystem::path         file = cache_dir() / "echo_editor_content.tsv";
        return palette->build(corpus, levels, file, [&](std::size_t done) {
            if (*closing) throw std::runtime_error("the editor closed while it read the levels");   // nobody asks for the result any more
            if (done == 0 && last->read_last(corpus, file)) *last_read = true;
            *read = done;
            *reindexing = true;
        });
    });
}

void start_previews(Shell& s) {
    Content&    c = content();
    const auto& entries = c.palette.entries();
    c.picture.assign(entries.size(), Picture::Pending);
    c.picture_of.resize(entries.size());
    c.pictures_wanted = 0;
    c.hurried.clear();
    c.previews_finished = c.store_uploaded = 0;
    c.store_loaded = false;
    c.store_load_ms = 0.f;
    c.previews_started = Clock::now();
    c.previews.stop();
    if (entries.empty()) return;
    if (!reserve_preview_slots(static_cast<u32>(entries.size()))) {
        std::fill(c.picture.begin(), c.picture.end(), Picture::None);
        log(s, LogLevel::Warning, "Content: no room on the GPU for the props' previews; tiles show icons.");
        return;
    }
    std::vector<PreviewMaker::Job> jobs;
    jobs.reserve(entries.size());
    std::unordered_map<u64, u32> first_of;   // by model
    for (u32 i = 0; i < entries.size(); ++i) {
        c.picture_of[i] = entries[i].model != 0 ? first_of.emplace(entries[i].model, i).first->second : i;
        if (c.picture_of[i] == i) jobs.push_back({i, entries[i].level, {entries[i].actor}, preview_key(entries[i])});
    }
    c.pictures_wanted = static_cast<u32>(jobs.size());
    c.previews.start(s.settings.corpus, std::move(jobs));
}

// Kit pictures take the slots after the props' and keep a store of their own.
void start_kit_previews(Shell& s) {
    Content& c = content();
    c.kit_previews.stop();
    const auto& kits = c.kit_shelf.entries;
    c.kit_picture.assign(kits.size(), Picture::Pending);
    c.kit_slot_base = static_cast<u32>(c.palette.entries().size());
    if (kits.empty()) return;
    if (!reserve_preview_slots(c.kit_slot_base + static_cast<u32>(kits.size()))) {
        std::fill(c.kit_picture.begin(), c.kit_picture.end(), Picture::None);
        log(s, LogLevel::Warning, "Content: no room on the GPU for the kits' pictures; kit tiles show an icon.");
        return;
    }
    std::vector<PreviewMaker::Job> jobs;
    jobs.reserve(kits.size());
    for (u32 i = 0; i < kits.size(); ++i) jobs.push_back({c.kit_slot_base + i, kits[i].kit.source, kits[i].preview_actors, kits[i].preview_key});
    c.kit_previews.start(s.settings.corpus, std::move(jobs), cache_dir() / "kit-previews");
}

void start_kit_shelf(Shell& s) {
    Content& c = content();
    if (s.settings.corpus.empty()) {
        if (c.kits_loading.valid() || (c.kits_ready && c.kits_corpus.empty())) return;
        c.kits_corpus.clear();
        c.kit_shelf = {};
        c.kit_shelf.problems.push_back("Groups are made from the game's own levels. " + std::string(ui_text("console.no_corpus")));
        c.kits_ready = true;
        c.filter_dirty = true;
        return;
    }
    if (c.kits_loading.valid()) return;
    if (ui::available_kits_dir().empty()) {
        const ui::GeneratedContentStatus status = ui::generated_content_status();
        if (c.kits_waiting != status.message) {
            c.kits_waiting = status.message;
            c.kits_corpus.clear();
            c.kit_shelf = {};
            c.kit_shelf.problems.push_back(status.message);
            c.kits_ready = true;
            c.filter_dirty = true;
        }
        return;
    }
    if (!c.kits_waiting.empty()) {
        c.kits_waiting.clear();
        c.kits_corpus.clear();
    }
    if (c.kits_corpus == s.settings.corpus) return;
    c.kits_corpus = s.settings.corpus;
    c.kits_ready = false;
    c.kits_loading = ui::app_async([dir = ui::EditorController::kits_directory(), corpus = s.settings.corpus, closing = &c.closing] {
        return ui::load_kit_shelf(dir, corpus, closing);
    });
}

void finish_kit_shelf(Shell& s) {
    Content& c = content();
    if (c.kits_held || !c.kits_loading.valid() || c.kits_loading.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    c.kit_shelf = c.kits_loading.get();
    c.kits_ready = true;
    c.filter_dirty = true;
    for (const std::string& problem : c.kit_shelf.problems) log(s, LogLevel::Warning, "Kits: " + problem);
    for (const std::string& note : ui::generated_content_status().notes) log(s, LogLevel::Warning, note);
    char line[120];
    std::snprintf(line, sizeof line, "Content: %zu kits (read once for this corpus in %.0f ms)", c.kit_shelf.entries.size(), c.kit_shelf.load_ms);
    log(s, LogLevel::Info, line);
    if (!c.building.valid()) start_kit_previews(s);
}

void receive_kit_previews() {
    Content& c = content();
    if (c.kit_picture.empty()) return;
    std::vector<PreviewMaker::Done> done = c.kit_previews.take(kPreviewUploadBatch);
    std::vector<PreviewUpload>      uploads;
    for (const PreviewMaker::Done& d : done) {
        if (!d.bc1.empty()) uploads.push_back({d.slot, d.bc1.data()});
    }
    const bool uploaded = upload_previews(uploads);
    for (const PreviewMaker::Done& d : done) {
        const u32 index = d.slot - c.kit_slot_base;
        if (index < c.kit_picture.size()) c.kit_picture[index] = !d.bc1.empty() && uploaded ? Picture::Shown : Picture::None;
    }
}

void take_list(Shell& s, importers::Palette&& list) {
    Content& c = content();
    c.palette = std::move(list);
    ++c.lists_taken;
    c.entry_of_key.clear();
    c.lists_revision = ~u64{0};
    c.palette.relabel([&s](u64 hash) { return std::string(s.session().names().lookup(hash)); });
    c.categories.clear();
    for (const importers::PaletteEntry& e : c.palette.entries()) {
        if (std::find(c.categories.begin(), c.categories.end(), e.category) == c.categories.end()) c.categories.push_back(e.category);
    }
    std::sort(c.categories.begin(), c.categories.end());
    start_previews(s);
    if (c.kits_ready) start_kit_previews(s);
    c.filter_dirty = true;
}

void finish_index(Shell& s) {
    Content& c = content();
    if (!c.building.valid()) return;
    if (c.building.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        if (!c.last_read.exchange(false) || !c.palette.entries().empty()) return;
        take_list(s, std::move(*c.last));
        c.status.clear();
        return;
    }
    Result<importers::Palette::BuildStats> built = c.building.get();
    take_list(s, std::move(*c.next));
    c.next.reset();
    c.last.reset();
    start_kit_shelf(s);
    if (!c.catalog_building.valid()) {
        c.catalog_building = ui::app_async([corpus = c.indexed_corpus, levels = c.indexed_levels] {
            Content::CatalogBuilt built{Result<std::shared_ptr<const importers::ResourceCatalog>>(std::shared_ptr<const importers::ResourceCatalog>{}), {}};
            Result<std::shared_ptr<const importers::CorpusResources>> resources = importers::CorpusResources::shared(corpus);
            if (!resources.has_value()) {
                built.catalog = Result<std::shared_ptr<const importers::ResourceCatalog>>(
                    std::vector<Diagnostic>(resources.diagnostics().begin(), resources.diagnostics().end()));
                return built;
            }
            built.catalog = importers::ResourceCatalog::build(*resources.value(), levels, cache_dir() / "echo_editor_resources.bin", &built.stats);
            return built;
        });
    }
    char line[160];
    if (built.has_value()) {
        std::snprintf(line, sizeof line, "%zu props from %zu levels (%s, %.1f s)", c.palette.entries().size(),
                      built.value().levels, built.value().from_cache ? "cached" : "indexed", built.value().ms / 1000.0);
        log(s, LogLevel::Info, std::string("Content: ") + line);
        c.status.clear();
    } else {
        c.status = "The Content index could not be built.";
    }
    for (const Diagnostic& d : built.diagnostics()) log(s, LogLevel::Warning, "Content: " + d.message + " (" + persistence::shown_actor_name(d.subject) + ")");
}

void finish_catalog(Shell& s) {
    Content& c = content();
    if (!c.catalog_building.valid() || c.catalog_building.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    Content::CatalogBuilt built = c.catalog_building.get();
    for (const Diagnostic& d : built.catalog.diagnostics()) log(s, LogLevel::Warning, "All-levels lists: " + d.message + " (" + persistence::shown_actor_name(d.subject) + ")");
    if (!built.catalog.has_value() || built.catalog.value() == nullptr) return;
    s.controller.set_resource_catalog(built.catalog.value());
    char line[160];
    std::snprintf(line, sizeof line, "All-levels lists: %zu materials, %zu models from %zu levels (%s, %.1f s)", built.catalog.value()->materials().size(),
                  built.catalog.value()->models().size(), built.stats.levels, built.stats.from_cache ? "cached" : "indexed", built.stats.ms / 1000.0);
    log(s, LogLevel::Info, line);
}

ui::PropKey entry_key(const importers::PaletteEntry& e) { return {e.level, e.actor, e.model}; }

// The favourite flags and, once per palette, the key index: a tile reads a flag, never a key.
void sync_lists(Shell& s) {
    Content&                  c = content();
    const auto&               entries = c.palette.entries();
    const ui::PropFavourites& lists = ui::library_lists(s.session().project_path());
    if (c.lists_revision == ui::library_lists_revision() && c.favourite.size() == entries.size()) return;
    if (c.entry_of_key.empty() && !entries.empty()) {
        c.entry_of_key.reserve(entries.size());
        for (u32 i = 0; i < entries.size(); ++i) c.entry_of_key.emplace(entry_key(entries[i]), i);
    }
    c.favourite.assign(entries.size(), false);
    for (const ui::LibraryPick& pick : lists.favourites()) {
        if (const auto it = c.entry_of_key.find(pick.key); it != c.entry_of_key.end()) c.favourite[it->second] = true;
    }
    c.lists_revision = ui::library_lists_revision();
    c.filter_dirty = true;
}

void refilter(Shell& s) {
    Content& c = content();
    sync_lists(s);
    const std::string& open = s.session().settings().level_name;
    if (!c.filter_dirty && c.filtered_level == open) return;
    c.filter_dirty = false;
    c.filtered_level = open;
    c.shown.clear();
    c.kits_shown.clear();
    for (u32 i = 0; i < c.kit_shelf.entries.size(); ++i) {
        const ui::KitShelfEntry& k = c.kit_shelf.entries[i];
        if (!ui::in_level_scope(k.kit.source, open, c.scope)) continue;
        if (contains_folded(k.card.title, c.search) || contains_folded(k.card.line, c.search) || contains_folded(k.card.mode, c.search)) {
            c.kits_shown.push_back(i);
        }
    }
    const auto& entries = c.palette.entries();
    if (c.shelf != Shelf::All) {
        // A starred or recent prop the game data no longer lists is skipped, not deleted: a partial data read
        // must not cost the user their stars.
        const ui::PropFavourites& lists = ui::library_lists(s.session().project_path());
        for (const ui::LibraryPick& pick : c.shelf == Shelf::Favourites ? lists.favourites() : lists.recent()) {
            const auto it = c.entry_of_key.find(pick.key);
            if (it == c.entry_of_key.end()) continue;
            const importers::PaletteEntry& e = entries[it->second];
            if (contains_folded(e.label, c.search) || contains_folded(e.level, c.search)) c.shown.push_back(it->second);
        }
        return;   // in the list's own order: starred order, or most recent first
    }
    for (u32 i = 0; i < entries.size(); ++i) {
        const importers::PaletteEntry& e = entries[i];
        if (!ui::in_level_scope(e.level, open, c.scope)) continue;
        if (c.category >= 0 && e.category != c.categories[static_cast<std::size_t>(c.category)]) continue;
        if (!contains_folded(e.label, c.search) && !contains_folded(e.level, c.search)) continue;
        c.shown.push_back(i);
    }
    // The open level's own props first, then by name.
    std::stable_sort(c.shown.begin(), c.shown.end(), [&](u32 a, u32 b) {
        const bool ha = entries[a].level == open, hb = entries[b].level == open;
        if (ha != hb) return ha;
        return entries[a].label < entries[b].label;
    });
}

// At most one staging batch a frame: a whole store reaches the GPU in a few frames, and a frame never
// waits on more than one upload.
void receive_previews() {
    Content& c = content();
    if (c.picture.empty()) return;
    std::vector<PreviewMaker::Done> done = c.previews.take(kPreviewUploadBatch);
    std::vector<PreviewUpload> uploads;
    for (const PreviewMaker::Done& d : done) {
        if (!d.bc1.empty() && c.mutant != ContentMutant::NoStore) uploads.push_back({d.slot, d.bc1.data()});
    }
    const bool uploaded = upload_previews(uploads);
    for (const PreviewMaker::Done& d : done) {
        ++c.previews_finished;
        if (c.mutant == ContentMutant::NoStore) continue;
        c.picture[d.slot] = !d.bc1.empty() && uploaded ? Picture::Shown : Picture::None;
        c.store_uploaded += d.from_store;
    }
    if (!c.store_loaded && c.mutant != ContentMutant::NoStore && c.previews.stored() >= 0 && c.store_uploaded == static_cast<u32>(c.previews.stored())) {
        c.store_loaded = true;
        c.store_load_ms = ms_since(c.previews_started);
    }
}

// One undo step. Its level must be held, or this waits for the read.
bool add_prop(Shell& s, u32 entry, const Trs& pose, const std::string& varied) {
    Content& c = content();
    const Status status = s.controller.add_from_palette(static_cast<ui::PaletteEntryId>(entry), pose);
    for (const Diagnostic& d : status.diagnostics()) {
        log(s, log_level(d), d.message);
    }
    if (!status.ok()) return false;
    const importers::PaletteEntry& e = c.palette.entries()[entry];
    ui::note_prop_used(s.session().project_path(), entry_key(e), e.label);
    log(s, LogLevel::Info, "Placed " + e.label + " from " + e.level + (varied.empty() ? "" : ". " + varied));
    return true;
}

// The Placement options' turn, size and surface alignment go into the one create step.
bool place_entry(Shell& s, u32 entry, const AddPlace& place) {
    Content& c = content();
    if (entry >= c.palette.entries().size() || !place.at) return false;
    const importers::PaletteEntry& e = c.palette.entries()[entry];
    Trs pose = e.pose;
    pose.pos = *place.at;
    const PlacementVariation variation = next_variation(s, place);
    pose = apply_variation(pose, variation);
    const std::string varied = variation_info(variation, placement_vary_seed());
    // Placed at the end of this frame at the earliest: Details, Scene and the icons then follow in the next one, not in the same.
    c.queued_props.push_back({entry_key(e), e.level, e.label, pose, varied, s.session().generation(), s.session().commands().undo_depth()});
    return true;
}

// The entry's level, unless the palette holds it, and the entry's template from it.
void start_prop_read(Shell& s, const importers::PaletteEntry& entry) {
    Content& c = content();
    c.prop_read.key = entry_key(entry);
    c.prop_read.level = entry.level;
    c.prop_read.corpus = c.palette.corpus();
    c.prop_read.running = ui::app_async([corpus = c.palette.corpus(), entry, level = c.palette.held_level(entry.level),
                                         doc_names = ui::snapshot_id_names(s.session().document(), s.session().names()),
                                         game_names = ui::game_name_source(s.session().names_shared())]() mutable -> Result<ReadProp> {
        const auto failed = [](const auto& from) {
            return Result<ReadProp>(std::vector<Diagnostic>(from.diagnostics().begin(), from.diagnostics().end()));
        };
        const foundation::ScopedIdNamer namer(doc_names, game_names);
        if (level == nullptr) {
            Result<std::unique_ptr<importers::LoadedLevel>> read = importers::import_level_document(corpus, entry.level);
            if (!read.has_value()) return failed(read);
            level = std::move(read.value());
        }
        Result<persist::ActorTemplate> tmpl = importers::template_from_entry(level->doc, entry);
        if (!tmpl.has_value()) return failed(tmpl);
        return Result<ReadProp>(ReadProp{std::move(level), std::move(tmpl.value())});
    });
}

void take_prop_read(Shell& s) {
    Content&  c = content();
    PropRead& read = c.prop_read;
    if (!read.running.valid() || read.running.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    Result<ReadProp> done = read.running.get();
    if (read.corpus != c.palette.corpus()) return;   // the game folder changed meanwhile
    if (!done.has_value()) {
        for (const Diagnostic& d : done.diagnostics()) log(s, LogLevel::Error, d.message);
        read.failed = read.key;
        return;
    }
    c.palette.hold_level(read.level, std::move(done.value().level));
    if (const auto entry = c.entry_of_key.find(read.key); entry != c.entry_of_key.end()) c.palette.hold_template(entry->second, std::move(done.value().tmpl));
}

// Empty when the entry's level is held. Otherwise a worker reads it, and this says so until it is there.
std::vector<Diagnostic> why_not_held(Shell& s, std::size_t entry) {
    Content& c = content();
    if (entry >= c.palette.entries().size()) return {};   // the palette refuses it
    const importers::PaletteEntry& e = c.palette.entries()[entry];
    if (c.palette.holds_template(entry) || c.palette.held_level(e.level) != nullptr) return {};
    if (c.prop_read.failed == entry_key(e)) {
        c.prop_read.failed.reset();
        return {{Severity::Blocking, "CB.STOCK.UNREADABLE", e.label + " could not be read from " + e.level + ". Place it once more to read it again.", e.level, {}}};
    }
    if (!c.prop_read.running.valid()) start_prop_read(s, e);
    return {{Severity::Blocking, "CB.STOCK.INDEXING", e.label + " is still being read from " + e.level + ". Try again in a moment.", e.level, {}}};
}

// One step for the first queued prop: starts its read or places it.
void advance_queued_props(Shell& s) {
    Content& c = content();
    if (c.queued_props.empty()) return;
    const QueuedProp& first = c.queued_props.front();
    if (first.map != s.session().generation()) {
        c.queued_props.pop_front();
        return;
    }
    const auto entry = c.entry_of_key.find(first.key);   // the list may have been read again since
    if (entry == c.entry_of_key.end()) {
        message(s, first.label + " was not placed: the Library no longer lists it.");
        c.queued_props.pop_front();
        return;
    }
    if (!c.palette.holds_template(entry->second)) {
        if (c.prop_read.failed == first.key) {
            c.prop_read.failed.reset();
            message(s, first.label + " was not placed: it could not be read from " + first.level + ".", "Show the log", [](Shell& sh) { open_tool(sh, "log"); });
            c.queued_props.pop_front();
        } else if (!c.prop_read.running.valid()) {
            start_prop_read(s, c.palette.entries()[entry->second]);
        }
        return;
    }
    const QueuedProp prop = std::move(c.queued_props.front());
    c.queued_props.pop_front();
    if (!add_prop(s, entry->second, prop.pose, prop.varied)) {
        message(s, prop.label + " could not be placed.", "Show the log", [](Shell& sh) { open_tool(sh, "log"); });
        return;
    }
    for (QueuedProp& waiting : c.queued_props) ++waiting.undo_depth;   // still newer than this one, so Undo takes them back first
}

bool props_queued(Shell& s) {
    const std::deque<QueuedProp>& queued = content().queued_props;
    return std::ranges::any_of(queued, [&](const QueuedProp& prop) { return prop.map == s.session().generation(); });
}
bool paste_queued(Shell& s) { return content().queued_paste && content().queued_paste->map == s.session().generation(); }

void advance_queued_paste(Shell& s) {
    Content& c = content();
    if (!c.queued_paste || c.prop_read.running.valid()) return;
    const bool here = paste_queued(s);
    c.queued_paste.reset();
    if (here) run_command(s, Command::Paste);   // queues itself again when it needs another level
}
// Save, Export, Play, Finish lighting and closing the map wait for a prop that is still being read, with the window alive.
const PageWorkRegistration kQueuedProps{{.waiting = [](Shell& s) { return props_queued(s) || paste_queued(s); }}};

// Surface snap: the first surface under the pixel, else the ground plane, else 10 m out.
Vec3 surface_under(const Shell& s, f32 x, f32 y) {
    const ViewportView& v = s.viewport;
    const render::Ray   ray = render::ray_through_pixel(v.camera, x, y, v.texture_width, v.texture_height);
    if (const std::optional<render::PickHit> hit = s.renderer->pick(ray)) return hit->point;
    if (ray.dir.y < -1e-4f) {
        const f32 t = -ray.origin.y / ray.dir.y;
        return {ray.origin.x + ray.dir.x * t, 0.f, ray.origin.z + ray.dir.z * t};
    }
    const f32 len = std::sqrt(ray.dir.x * ray.dir.x + ray.dir.y * ray.dir.y + ray.dir.z * ray.dir.z);
    const f32 k = len > 0.f ? 10.f / len : 0.f;
    return {ray.origin.x + ray.dir.x * k, ray.origin.y + ray.dir.y * k, ray.origin.z + ray.dir.z * k};
}

// A prop drop's point and, under Align to surface, the surface normal there (none on the ground plane or in the air).
AddPlace drop_place(const Shell& s, f32 x, f32 y) {
    AddPlace place{surface_under(s, x, y)};
    if (placement_vary_state().align_to_surface) {
        if (const std::optional<ui::SurfaceHit> hit = viewport_hit_at(s, ImVec2(x, y))) place.normal = hit->normal;
    }
    return place;
}

std::string kit_title(const std::string& key) {
    const auto& kits = content().kit_shelf.entries;
    const auto  it = std::find_if(kits.begin(), kits.end(), [&](const ui::KitShelfEntry& k) { return k.kit.key == key; });
    return it == kits.end() ? key : it->card.title;
}

// The attempt's kits land as one undo entry; a refusal leaves its offer on the strip.
void report_kit_attempt(Shell& s, const ui::KitAttempt& attempt, const ui::KitAttemptResult& result) {
    Content& c = content();
    for (const Diagnostic& d : result.status.diagnostics()) {
        const bool part_unknown = d.code == "KIT.FRAME_UNKNOWN";
        log(s, part_unknown ? LogLevel::Info : log_level(d), d.message);
        if (part_unknown) error_message(s, "This piece was not placed: it holds a part the editor can't move to another place yet. Ask its maker to share it without that part; the log names it.",
                                        "Show the log", [](Shell& sh) { open_tool(sh, "log"); });
    }
    c.kit_offer = result.offer;
    if (!result.status.ok()) return;
    std::string titles;
    for (const std::string& key : attempt.kits) titles += (titles.empty() ? "" : " and ") + kit_title(key);
    log(s, LogLevel::Info, "Placed the " + titles + (attempt.kits.size() > 1 ? " kits" : " kit") + ". Its "
                               + std::to_string(s.controller.selection().size())
                               + " placed objects are selected: move them together with the gizmo.");
}

// After placing: a capture point or payload brings the combat rules and weapons with it, over a thousand objects, and
// none of it is known to work on an arena map.
void warn_of_objective(Shell& s, std::span<const std::string> kits) {
    for (const ui::KitShelfEntry& entry : content().kit_shelf.entries) {
        if (std::ranges::find(kits, entry.kit.key) == kits.end()) continue;
        const std::string why = ui::objective_warning(s.controller, entry.kit);
        if (why.empty()) continue;
        log(s, LogLevel::Warning, why);
        toast(s, LogLevel::Warning, why);
        return;
    }
}

void run_kit_attempt(Shell& s, const ui::KitAttempt& attempt) {
    const ui::KitAttemptResult result = ui::place_kit_attempt(s.controller, attempt, content().kit_shelf.entries);
    report_kit_attempt(s, attempt, result);
    if (result.status.ok()) warn_of_objective(s, attempt.kits);
}

void place_kit_at(Shell& s, u32 index, Vec3 point) {
    Content& c = content();
    if (index >= c.kit_shelf.entries.size()) return;
    ui::KitAttempt attempt;
    attempt.kits = {c.kit_shelf.entries[index].kit.key};
    attempt.point = point;
    run_kit_attempt(s, attempt);
}

void run_pending_places(Shell& s) {
    Content& c = content();
    if ((c.pending_places.empty() && c.pending_entries.empty()) || !s.session().is_open() || !s.renderer) return;
    if (c.building.valid() && c.palette.entries().empty()) return;
    if (s.viewport.texture_width == 0) return;
    const auto& entries = c.palette.entries();
    const auto place = [&](const std::string& level, u64 id, const std::string& asked) {
        const auto it = std::find_if(entries.begin(), entries.end(),
                                     [&](const importers::PaletteEntry& e) { return e.level == level && (e.physics() ? e.actor : e.model) == id; });
        if (it == entries.end()) {
            log(s, LogLevel::Error, "--place " + asked + ": no such Content entry");
            return;
        }
        const f32 x = static_cast<f32>(s.viewport.texture_width) * 0.5f, y = static_cast<f32>(s.viewport.texture_height) * 0.5f;
        place_entry(s, static_cast<u32>(it - entries.begin()), drop_place(s, x, y));
    };
    for (const auto& [level, id] : c.pending_entries) place(level, id, level + ": " + foundation::id_name(id, foundation::IdKind::Model));
    c.pending_entries.clear();
    std::vector<std::string> later;
    for (const std::string& spec : c.pending_places) {
        if (const std::optional<std::string_view> key = ui::kit_place_key(spec)) {
            start_kit_shelf(s);
            if (!c.kits_ready) {
                later.push_back(spec);
                continue;
            }
            const auto kit = std::find_if(c.kit_shelf.entries.begin(), c.kit_shelf.entries.end(),
                                          [&](const ui::KitShelfEntry& k) { return k.kit.key == *key; });
            if (kit == c.kit_shelf.entries.end()) {
                log(s, LogLevel::Error, "--place " + spec + ": "
                                            + (c.kit_shelf.problems.empty() ? std::string("there is no kit with that name") : c.kit_shelf.problems.front()));
                continue;
            }
            place_kit_at(s, static_cast<u32>(kit - c.kit_shelf.entries.begin()),
                         surface_under(s, static_cast<f32>(s.viewport.texture_width) * 0.5f, static_cast<f32>(s.viewport.texture_height) * 0.5f));
            continue;
        }
        // "<level>/<model hex>", or "<level>/<actor nodeid hex>" for a physics object
        const std::size_t cut = spec.find('/');
        const std::string level = spec.substr(0, cut);
        const u64 model = cut == std::string::npos ? 0 : std::strtoull(spec.c_str() + cut + 1, nullptr, 16);
        place(level, model, spec);
    }
    c.pending_places = std::move(later);
}

// A name in at most two lines of `width`, the second cut with an ellipsis: a plain drawing, so the
// wheel over it scrolls the grid. The tile's tooltip has the whole name.
void draw_name(ImDrawList* draw, ImVec2 at, f32 width, std::string_view name) {
    ImFont*     font = ImGui::GetFont();
    const f32   size = ImGui::GetFontSize();
    const f32   line = ImGui::GetTextLineHeight();
    const char* text = name.data();
    const char* end = text + name.size();
    const char* wrap = font->CalcWordWrapPositionA(size / font->FontSize, text, end, width);
    kit::AddText(draw, font, size, at, ImGui::GetColorU32(ImGuiCol_Text), kit::gated_text(text, wrap));
    while (wrap < end && *wrap == ' ') ++wrap;
    if (wrap == end) return;
    const ImVec2 second(at.x, at.y + line);
    ImGui::RenderTextEllipsis(draw, second, ImVec2(at.x + width, second.y + line), at.x + width, at.x + width, wrap, end, nullptr);
}

// Whether the Quest data has the prop's level, so a Quest export can carry it; null when no Quest data is set.
const char* quest_fact(Shell& s, std::string_view level) {
    const ui::QuestLibrary& quest = s.controller.quest_library();
    if (quest.source() == nullptr) return nullptr;
    for (const ui::QuestLevel& q : quest.levels()) {
        if (q.pc_twin == level || q.pc_parent == level) return "Quest: its level is in the Quest data too.";
    }
    return "Quest: its level is not in the Quest data, so a Quest export may not have this prop. Export lists what it changes.";
}

std::string tile_click_key(u32 entry) { return "content.prop." + std::to_string(entry); }

void draw_tile(Shell& s, u32 entry, f32 edge, f32 height) {
    Content&                       c = content();
    const importers::PaletteEntry& e = c.palette.entries()[entry];
    const bool                     scrolling_names = c.mutant == ContentMutant::ScrollingNames;
    ImGui::PushID(static_cast<int>(entry));
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const bool   pressed = ImGui::InvisibleButton("tile", ImVec2(edge, scrolling_names ? edge : height));
    if (click_rect_recording()) record_click_rect(tile_click_key(entry));
    const bool   hovered = ImGui::IsItemHovered();
    const bool   starred = entry < c.favourite.size() && c.favourite[entry];
    const ImVec2 star_min(at.x + edge - px(22), at.y + px(2));
    const ImVec2 star_max(at.x + edge - px(2), at.y + px(22));
    const bool   on_star = hovered && ImGui::IsMouseHoveringRect(star_min, star_max);
    if (pressed && on_star) ui::set_favourite(s.session().project_path(), entry_key(e), e.label, !starred);
    if (on_star) {
        kit::SetItemTooltip([&] { return kit::format("%s", ui_text(starred ? "content.unstar" : "content.star")); });
    } else if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
        std::string tip = e.physics() ? e.label + "\nA physics object from " + e.level + ": it moves, bounces and is shared with every player"
                                      : e.label + "\nFrom " + e.level + ", placed " + std::to_string(e.placed) + " times there";
        if (const char* quest = quest_fact(s, e.level)) tip += std::string("\n") + quest;
        tip += "\nDrag into the viewport to place it; double-click to place it where you are looking.";
        kit::SetTooltip(kit::format("%s", tip.c_str()));
    }
    if (ImGui::BeginDragDropSource()) {
        ImGui::SetDragDropPayload(kPayload, &entry, sizeof entry);
        kit::Text(kit::format("%s  %s", e.physics() ? ICON_LC_ATOM : ICON_LC_BOX, e.label.c_str()));
        ImGui::EndDragDropSource();
    }
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(at, ImVec2(at.x + edge, at.y + edge), hovered ? tok::bg_hover : tok::bg_raised, px(4));
    ++c.stats.tiles_drawn;
    const u32 pictured = c.picture_of[entry];
    if (c.picture[pictured] == Picture::Shown) {
        const PreviewTile picture = preview_tile(pictured);
        const f32         inset = px(3);
        draw->AddImageRounded(picture.texture, ImVec2(at.x + inset, at.y + inset), ImVec2(at.x + edge - inset, at.y + edge - inset),
                              picture.uv0, picture.uv1, IM_COL32_WHITE, px(3));
    } else {
        ++(c.picture[pictured] == Picture::Pending ? c.stats.placeholders_drawn : c.stats.no_picture_drawn);
        const char*  glyph = e.physics() ? ICON_LC_ATOM : ICON_LC_BOX;
        const ImVec2 icon = ImGui::CalcTextSize(glyph);
        kit::AddText(draw, ImVec2(at.x + (edge - icon.x) * 0.5f, at.y + (edge - icon.y) * 0.5f), tok::text_disabled, kit::text(glyph));
    }
    if (e.level != s.session().settings().level_name) {
        kit::AddText(draw, ImVec2(at.x + px(5), at.y + px(3)), tok::info, kit::text(ICON_LC_GLOBE));
    }
    if (starred || hovered) {
        const ImVec2 glyph = ImGui::CalcTextSize(ICON_LC_STAR);
        kit::AddText(draw, ImVec2(star_max.x - glyph.x - px(2), star_min.y + px(1)),
                      starred ? tok::warn : on_star ? tok::text : tok::text_disabled, kit::text(ICON_LC_STAR));
    }
    const ImVec2 name(at.x, at.y + edge + ImGui::GetStyle().ItemSpacing.y);
    const ImRect name_rect(name, ImVec2(name.x + edge, name.y + ImGui::GetTextLineHeight()));
    if (e.label.size() > c.stats.longest_label.size() && ImGui::GetCurrentWindow()->ClipRect.Contains(name_rect)) {
        c.stats.longest_label = e.label;
        c.stats.longest_label_at = ImVec2(name.x + edge * 0.5f, name.y + ImGui::GetTextLineHeight() * 0.5f);
    }
    if (scrolling_names) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + edge);
        kit::TextUnformatted(kit::text(e.label.c_str()));
        ImGui::PopTextWrapPos();
    } else {
        draw_name(draw, name, edge, e.label);
    }
    // pressed comes on the release; ImGui counts a double-click on the press, frames before it.
    if (hovered && !on_star && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && s.renderer && s.viewport.texture_width != 0) {
        place_entry(s, entry, drop_place(s, static_cast<f32>(s.viewport.texture_width) * 0.5f,
                                         static_cast<f32>(s.viewport.texture_height) * 0.5f));
    }
    ImGui::PopID();
}

// One line of a kit card, cut with an ellipsis: drawn, not a widget, so the wheel scrolls the list.
void draw_line(ImDrawList* draw, ImVec2 at, f32 width, const std::string& text, ImU32 colour) {
    ImGui::PushStyleColor(ImGuiCol_Text, colour);
    const f32 line = ImGui::GetTextLineHeight();
    ImGui::RenderTextEllipsis(draw, at, ImVec2(at.x + width, at.y + line), at.x + width, at.x + width, text.c_str(), text.c_str() + text.size(), nullptr);
    ImGui::PopStyleColor();
}

void place_kit_in_view(Shell& s, u32 index) {
    if (!s.renderer || s.viewport.texture_width == 0) return;
    place_kit_at(s, index, surface_under(s, static_cast<f32>(s.viewport.texture_width) * 0.5f, static_cast<f32>(s.viewport.texture_height) * 0.5f));
}

void draw_kit_offer(Shell& s) {
    Content& c = content();
    if (!c.kit_offer) return;
    const ui::KitOffer& offer = *c.kit_offer;   // a placing button replaces it, so each returns after placing
    ImGui::PushStyleColor(ImGuiCol_Text, tok::warn);
    kit::TextWrapped(kit::format("%s", offer.sentence.c_str()));
    ImGui::PopStyleColor();
    if (offer.show_me) {
        if (kit::Button("Show me")) {
            if (const model::Actor* a = model::find_actor_by_nodeid(s.controller.document(), static_cast<ActorNameHash>(*offer.show_me))) {
                const ActorId one[] = {a->id};
                s.controller.select(one, ui::SelectMode::Replace);
            }
        }
        ImGui::SameLine();
    }
    if (offer.missing_only) {
        if (kit::Button("Add only what is missing")) {
            run_kit_attempt(s, ui::missing_only_attempt(offer));
            return;
        }
        ImGui::SameLine();
    }
    if (!offer.add_first.empty()) {
        char label[160];
        std::snprintf(label, sizeof label, "Add %s too", offer.add_first_title.c_str());
        if (kit::Button(ui::shown_text(label))) {
            run_kit_attempt(s, ui::add_first_attempt(offer));
            return;
        }
        ImGui::SameLine();
    }
    if (kit::Button("Dismiss")) c.kit_offer.reset();
}

void draw_kit_card(Shell& s, u32 index, f32 edge, f32 width) {
    Content&                 c = content();
    const ui::KitShelfEntry& k = c.kit_shelf.entries[index];
    ImGui::PushID(static_cast<int>(index));
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("kit", ImVec2(width, edge));
    const bool   hovered = ImGui::IsItemHovered();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) {
        kit::SetTooltip(kit::format("%s kit, from %s\n%s\nDrag it into the viewport to place it; double-click to place it where you are looking.",
                          k.card.title.c_str(), k.kit.source.c_str(), k.card.line.c_str()));
    }
    if (ImGui::BeginDragDropSource()) {
        ImGui::SetDragDropPayload(kKitPayload, &index, sizeof index);
        kit::Text(kit::format("%s  %s kit", ICON_LC_BLOCKS, k.card.title.c_str()));
        ImGui::EndDragDropSource();
    }
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(at, ImVec2(at.x + width, at.y + edge), hovered ? tok::bg_hover : tok::bg_raised, px(4));
    const Picture picture = index < c.kit_picture.size() ? c.kit_picture[index] : Picture::Pending;
    if (picture == Picture::Shown) {
        const PreviewTile tile = preview_tile(c.kit_slot_base + index);
        const f32         inset = px(3);
        draw->AddImageRounded(tile.texture, ImVec2(at.x + inset, at.y + inset), ImVec2(at.x + edge - inset, at.y + edge - inset), tile.uv0, tile.uv1,
                              IM_COL32_WHITE, px(3));
    } else {
        // Never a stand-in picture: an icon and what is happening.
        const char*  glyph = picture == Picture::Pending ? ICON_LC_BLOCKS : ICON_LC_IMAGE_OFF;
        const ImVec2 icon = ImGui::CalcTextSize(glyph);
        kit::AddText(draw, ImVec2(at.x + (edge - icon.x) * 0.5f, at.y + edge * 0.3f), tok::text_disabled, kit::text(glyph));
        draw_name(draw, ImVec2(at.x + px(6), at.y + edge * 0.3f + icon.y + px(4)), edge - px(12),
                  picture == Picture::Pending ? "Picture being made" : "Nothing visible to picture");
    }
    const f32 pad = px(8), line = ImGui::GetTextLineHeight();
    const f32 text_x = at.x + edge + pad, text_w = std::max(0.f, width - edge - pad * 2);
    f32       y = at.y + px(4);
    const ImVec2 title = ImGui::CalcTextSize(k.card.title.c_str());
    draw_line(draw, ImVec2(text_x, y), text_w, k.card.title, tok::text);
    const ImVec2 chip_size = ImGui::CalcTextSize(k.card.mode.c_str());
    const ImVec2 chip(text_x + std::min(title.x, text_w) + pad, y);
    if (chip.x + chip_size.x + px(8) <= text_x + text_w) {
        draw->AddRectFilled(chip, ImVec2(chip.x + chip_size.x + px(8), chip.y + line), tok::bg_active, px(6));
        kit::AddText(draw, ImVec2(chip.x + px(4), chip.y), tok::accent, kit::text(k.card.mode.c_str()));
    }
    y += line;
    draw_line(draw, ImVec2(text_x, y), text_w, k.card.line, tok::text_dim);
    y += line;
    draw_line(draw, ImVec2(text_x, y), text_w, k.card.count, tok::text_dim);
    y += line;
    for (const auto& [text, colour] : {std::pair{&k.card.needs, tok::warn}, std::pair{&k.card.parent_line, tok::info}, std::pair{&k.problem, tok::error}}) {
        if (text->empty()) continue;
        draw_line(draw, ImVec2(text_x, y), text_w, *text, colour);
        y += line;
    }
    if (hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) place_kit_in_view(s, index);
    ImGui::PopID();
}

void draw_kits(Shell& s) {
    Content& c = content();
    draw_kit_offer(s);
    if (!c.kits_ready) {
        empty_hint(ICON_LC_BLOCKS, "Reading the kits...");
        return;
    }
    if (c.kit_shelf.entries.empty()) {
        empty_hint(ICON_LC_BLOCKS, c.kit_shelf.problems.empty() ? "There are no kits." : c.kit_shelf.problems.front().c_str());
        return;
    }
    ImGui::PushStyleColor(ImGuiCol_Text, tok::warn);
    for (const std::string& problem : c.kit_shelf.problems) kit::TextWrapped(kit::format("%s", problem.c_str()));
    ImGui::PopStyleColor();
    if (c.kits_shown.empty() && c.search[0] == '\0') {
        empty_hint(ICON_LC_BLOCKS, c.scope == Scope::ThisLevel ? "No kit comes from this level. Choose All levels to see every level's kits."
                                                               : "Every kit comes from this level. Choose All levels to see them.");
        return;
    }
    const f32 edge = std::max(px(96), ImGui::GetTextLineHeight() * 6 + px(8));
    ImGui::BeginChild("##kits");
    const f32 width = ImGui::GetContentRegionAvail().x;
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(c.kits_shown.size()), edge + ImGui::GetStyle().ItemSpacing.y);
    while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) draw_kit_card(s, c.kits_shown[static_cast<std::size_t>(row)], edge, width);
    }
    ImGui::EndChild();
}

struct LightTile {
    LightKind   kind;
    const char* label;
    const char* tooltip;
};
constexpr LightTile kLightTiles[] = {
    {LightKind::Point, ICON_LC_LIGHTBULB "  Point light",
     "A light that shines every way from one spot, like a bulb. Click to add it in front of the camera, or drag it "
     "into the view; it lands 2 m above the surface you drop it on."},
    {LightKind::Spot, ICON_LC_FLASHLIGHT "  Spot light",
     "A light that shines a cone, like a lamp over a door. It lands 2 m above the surface and points at it; turn it "
     "with the gizmo."},
    {LightKind::Directional, ICON_LC_SUN "  Sun",
     "Light from far away that falls the same way everywhere. It is placed over the middle of the level, 50 degrees "
     "down."},
};

struct PendingSun {
    bool asked{};
    Vec3 at{};
};
PendingSun g_pending_sun;

Quat about_x(f32 degrees) {
    const f32 half = degrees * 0.5f * 3.14159265f / 180.f;
    return {std::sin(half), 0.f, 0.f, std::cos(half)};
}

// §7.1: a point or spot 2 m above the surface (a spot aimed straight down at it); the sun over the level's centre.
Trs light_pose_at(const Shell& s, LightKind kind, Vec3 surface) {
    Trs pose;
    if (kind == LightKind::Directional) {
        const auto& actors = s.controller.document().actors;
        Vec3 lo = surface, hi = surface;
        if (!actors.empty()) lo = hi = actors.front().transform.pos;
        for (const model::Actor& actor : actors) {
            const Vec3& p = actor.transform.pos;
            lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
            hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
        }
        pose.pos = {(lo.x + hi.x) * 0.5f, hi.y + 5.f, (lo.z + hi.z) * 0.5f};
        pose.rot = about_x(50.f);
        return pose;
    }
    pose.pos = {surface.x, surface.y + 2.f, surface.z};
    if (kind == LightKind::Spot) pose.rot = about_x(90.f);
    return pose;
}

void add_light_at(Shell& s, LightKind kind, Vec3 surface) {
    const Result<LightId> added = s.controller.add_light(kind, model::LightUse::Both, light_pose_at(s, kind, surface));
    for (const Diagnostic& d : added.diagnostics()) {
        if (d.severity != Severity::Info) log(s, log_level(d), d.message);
    }
    if (!added.has_value()) return;
    for (const model::SceneLight& light : s.session().document().lights) {
        if (light.id != added.value()) continue;
        log(s, LogLevel::Info, "Added " + light.name + ". Move it with the gizmo; set its colour and brightness in Details.");
    }
}

// A second sun asks first (§7.1): the level keeps one sun, so the new light is a plain directional.
void request_light(Shell& s, LightKind kind, Vec3 surface) {
    if (kind == LightKind::Directional && level_has_sun(s)) {
        g_pending_sun = {true, surface};
        return;
    }
    add_light_at(s, kind, surface);
}

Vec3 view_centre_surface(const Shell& s) {
    const ViewportView& v = s.viewport;
    if (v.texture_width == 0 || v.texture_height == 0 || !s.renderer) return {};
    return surface_under(s, v.texture_width * 0.5f, v.texture_height * 0.5f);
}

void add_effect_at(Shell& s, u64 effect, Vec3 surface) {
    Trs at;
    at.pos = surface;
    const Status added = s.controller.add_particle_effect(effect, at, std::nullopt);
    for (const Diagnostic& d : added.diagnostics()) {
        if (d.severity != Severity::Info) log(s, log_level(d), d.message);
    }
    if (added.ok()) log(s, LogLevel::Info, "Added a particle effect. Move it with the gizmo; tint it in Details.");
}

bool label_matches(std::string_view label, std::string_view search) {
    if (search.empty()) return true;
    const auto lower = [](char ch) { return static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch); };
    return std::ranges::search(label, search, [&](char a, char b) { return lower(a) == lower(b); }).begin() != label.end();
}

// Every stock effect, global-only ones too: drag one into the view, or double-click to place it at the view's centre.
void draw_effects(Shell& s, std::string_view search) {
    const std::shared_ptr<const importers::EffectCatalog> catalog = ui::effect_catalog();
    if (catalog == nullptr || catalog->all().empty()) {
        kit::TextDisabled(kit::format("%s", ui::effect_catalog_unavailable().c_str()));
        return;
    }
    EffectRows& rows = content().effect_rows;
    if (rows.catalog != catalog || rows.search != search) {
        rows.catalog = catalog;
        rows.search.assign(search);
        rows.shown.clear();
        rows.labels.clear();
        for (const importers::StockEffect& e : catalog->all()) {
            if (!label_matches(e.label, search)) continue;
            rows.shown.push_back(&e);
            rows.labels.push_back(ICON_LC_SPARKLES "  " + e.label);
        }
    }
    ImGui::SameLine();
    kit::TextDisabled(kit::format("%zu effects", rows.shown.size()));
    ImGui::BeginChild("##effects");
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(rows.shown.size()));
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const importers::StockEffect& e = *rows.shown[static_cast<std::size_t>(i)];
            const std::string&            row = rows.labels[static_cast<std::size_t>(i)];
            ImGui::PushID(i);
            if (kit::Selectable(kit::label(row.c_str()), false, ImGuiSelectableFlags_AllowDoubleClick) && ImGui::IsMouseDoubleClicked(0)) {
                add_effect_at(s, e.name, view_centre_surface(s));
            }
            if (ImGui::IsItemHovered()) {
                if (e.placed == 0) kit::SetTooltip("Not placed in any stock level; drag it into the view to place it.");
                else kit::SetTooltip(kit::format("Placed %u times in %zu stock level(s); drag it into the view to place it.", e.placed, e.levels.size()));
            }
            if (ImGui::BeginDragDropSource()) {
                ImGui::SetDragDropPayload(kEffectPayload, &e.name, sizeof e.name);
                kit::TextUnformatted(kit::text(row.c_str()));
                ImGui::EndDragDropSource();
            }
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
}

void draw_screen_strip(Shell& s) {
    ImGui::AlignTextToFramePadding();
    kit::TextColored(to_vec4(tok::text_dim), "Screens");
    ImGui::SameLine();
    if (kit::Button("New screen")) {
        screens_page_new_screen(s);
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal | ImGuiHoveredFlags_AllowWhenDisabled)) {
        kit::SetTooltip("A blank in-world screen of a shape you pick, placed in the middle of the view.\n"
                          "Double-click it to add text, boxes and pictures.");
    }

    static bool visible_at_start = true;
    const model::Actor* screen = nullptr;
    if (s.session().is_open() && s.controller.selection().actors().size() == 1) {
        const model::Actor* a = model::find_actor(s.session().document(), *s.controller.selection().actors().begin());
        if (a != nullptr && persist::actor_shown_canvas(*a) != 0 && codecs::actor_takes_button_presses(*a)) screen = a;
    }
    ImGui::SameLine();
    if (screen == nullptr) kit::BeginDisabled(true, "why.content.no_screen");
    if (kit::Button("Another of this screen")) {
        Trs at = screen->transform;
        at.pos = view_centre_surface(s);
        const Status status = s.controller.copy_screen(screen->id, at, visible_at_start);
        for (const Diagnostic& d : status.diagnostics()) {
            log(s, log_level(d), d.message);
        }
    }
    if (screen == nullptr) kit::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal | ImGuiHoveredFlags_AllowWhenDisabled)) {
        kit::SetTooltip("Copies the selected pressable screen, with its buttons and scripts, into the middle of the view.\n"
                          "The copy has names of its own, so editing it leaves the original alone.");
    }
    ImGui::SameLine();
    kit::Checkbox(kit::label("Visible at level start"), &visible_at_start);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        kit::SetTooltip("The copy starts switched on even where the original starts hidden.\n"
                          "A script the copy runs can still hide it later.");
    }
}

void draw_light_strip(Shell& s) {
    ImGui::AlignTextToFramePadding();
    kit::TextColored(to_vec4(tok::text_dim), "Lights");
    for (const LightTile& tile : kLightTiles) {
        ImGui::SameLine();
        if (kit::Button(ui::shown_text(tile.label))) request_light(s, tile.kind, view_centre_surface(s));
        const ImVec2 centre((ImGui::GetItemRectMin().x + ImGui::GetItemRectMax().x) * 0.5f,
                            (ImGui::GetItemRectMin().y + ImGui::GetItemRectMax().y) * 0.5f);
        if (tile.kind == LightKind::Point) light_click_targets().add_point = centre;
        if (tile.kind == LightKind::Spot) light_click_targets().add_spot = centre;
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) kit::SetTooltip(kit::format("%s", tile.tooltip));
        if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_None)) {
            const u8 kind = static_cast<u8>(tile.kind);
            ImGui::SetDragDropPayload(kLightPayload, &kind, sizeof kind);
            kit::Text(kit::format("%s: release in the view to place it", tile.label));
            ImGui::EndDragDropSource();
        }
    }
    if (g_pending_sun.asked) {
        ImGui::OpenPopup("Add a sun?");
        g_pending_sun.asked = false;
    }
    ECHO_TEST_OPEN("Add a sun?");
    if (kit::BeginPopupModal(kit::label("Add a sun?"), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        kit::TextUnformatted("This map already has a sun. Add a plain directional light instead?");
        if (kit::Button("Add directional light")) {
            add_light_at(s, LightKind::Directional, g_pending_sun.at);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (kit::Button("Cancel")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    ImGui::Separator();
}

// `tab` set: a Library tab body, which shows only that kind and leaves the strips to Add › Content strips.
void draw_content_tab(Shell& s, std::optional<LibraryTab> tab) {
    Content& c = content();
    ++c.frame;
    c.shown_frame = ImGui::GetFrameCount();
    const auto started = std::chrono::steady_clock::now();
    c.stats.tiles_drawn = c.stats.placeholders_drawn = c.stats.no_picture_drawn = 0;
    c.stats.longest_label.clear();
    draw_import_status(s);
    if (!tab && s.session().is_open()) {
        draw_light_strip(s);
        draw_screen_strip(s);
    }
    if (tab) {
        const bool kits = *tab == LibraryTab::Kits, effects = *tab == LibraryTab::Effects;
        if (kits != c.show_kits || effects != c.show_effects) {
            c.show_kits = kits;
            c.show_effects = effects;
            c.filter_dirty = true;
        }
        c.show_prefabs = false;
    }
    if (!s.session().is_open() || s.settings.corpus.empty()) {
        empty_hint(ICON_LC_PACKAGE, ui_text("content.empty"));
        return;
    }
    if (!c.building.valid() && c.indexed_corpus != s.settings.corpus) start_index(s);
    finish_index(s);
    finish_catalog(s);
    receive_previews();
    finish_kit_shelf(s);
    receive_kit_previews();
    run_pending_places(s);
    if (!c.status.empty()) {
        empty_hint(ICON_LC_PACKAGE, props_waiting());
        return;
    }

    ImGui::SetNextItemWidth(px(220));
    if (kit::InputTextWithHint(kit::label("##search"), ICON_LC_SEARCH "  Search props", c.search, sizeof c.search)) c.filter_dirty = true;
    item_tooltip("content.search");
    if (!tab || *tab == LibraryTab::Props) {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(px(150));
        const char* category = c.show_prefabs ? "Prefabs" : c.show_effects ? "Effects" : c.show_kits ? "Kits" : c.category < 0 ? "All kinds" : c.categories[static_cast<std::size_t>(c.category)].c_str();
        if (kit::BeginCombo(kit::label("##category"), kit::opt_text(category))) {
            if (!tab) {
                if (kit::Selectable(kit::label("Kits"), c.show_kits)) c.show_kits = true, c.show_effects = false, c.show_prefabs = false, c.filter_dirty = true;
                if (kit::Selectable(kit::label("Prefabs"), c.show_prefabs)) c.show_prefabs = true, c.show_kits = false, c.show_effects = false;
                if (kit::Selectable(kit::label("Effects"), c.show_effects)) c.show_effects = true, c.show_kits = false, c.show_prefabs = false;
            }
            const bool props = !c.show_kits && !c.show_effects && !c.show_prefabs;
            if (kit::Selectable(kit::label("All kinds"), props && c.category < 0)) {
                c.show_kits = false, c.show_effects = false, c.show_prefabs = false, c.category = -1, c.filter_dirty = true;
            }
            for (int i = 0; i < static_cast<int>(c.categories.size()); ++i) {
                if (kit::Selectable(kit::label(c.categories[static_cast<std::size_t>(i)].c_str()), props && c.category == i)) {
                    c.show_kits = false, c.show_effects = false, c.show_prefabs = false, c.category = i, c.filter_dirty = true;
                }
            }
            ImGui::EndCombo();
        }
        item_tooltip("content.category");
    }
    if (!tab && c.show_prefabs) {
        draw_prefab_tab(s);
        return;
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(px(150));
    static const ui::UserText kScopes[] = {"All levels", "This level", "Other levels"};
    int scope = static_cast<int>(c.scope);
    if (kit::Combo(kit::label("##scope"), &scope, kScopes)) c.scope = static_cast<Scope>(scope), c.filter_dirty = true;
    item_tooltip("content.scope");
    refilter(s);
    if (c.show_effects) {
        draw_effects(s, c.search);
        return;
    }
    if (c.show_kits) {
        ImGui::SameLine();
        kit::TextDisabled(kit::format("%zu kits", c.kits_shown.size()));
        draw_kits(s);
        return;
    }
    ImGui::SameLine();
    kit::BeginSegmented("##shelf");
    const auto pick_shelf = [&c](bool pressed, Shelf shelf) {
        if (pressed && c.shelf != shelf) c.shelf = shelf, c.filter_dirty = true;
    };
    pick_shelf(kit::SegmentButton("All", c.shelf == Shelf::All), Shelf::All);
    pick_shelf(kit::SegmentButton("Favourites", c.shelf == Shelf::Favourites), Shelf::Favourites);
    pick_shelf(kit::SegmentButton("Recent", c.shelf == Shelf::Recent), Shelf::Recent);
    kit::EndSegmented();
    item_tooltip("content.shelf");
    ImGui::SameLine();
    kit::TextDisabled(kit::format("%zu props", c.shown.size()));
    if (c.shown.empty() && c.shelf != Shelf::All) {
        empty_hint(ICON_LC_STAR, ui_text(c.shelf == Shelf::Favourites ? "content.no_favourites" : "content.no_recent"));
        return;
    }
    if (const std::size_t to_draw = c.previews.to_draw();
        to_draw != 0 && c.previews.drawn() < to_draw && !s.hide_progress_counters) {
        ImGui::SameLine();
        if (c.previews.waiting()) kit::TextDisabled("Waiting for another GPU job...");
        else if (c.previews.paused()) kit::TextDisabled("Previews paused while the lighting is finished");
        else kit::TextDisabled(kit::format("Preparing previews %u/%zu", c.previews_finished, std::size_t{c.pictures_wanted}));
    }

    const f32 edge = px(96);
    const f32 cell = edge + ImGui::GetStyle().ItemSpacing.x;
    const int columns = std::max(1, static_cast<int>((ImGui::GetContentRegionAvail().x + ImGui::GetStyle().ItemSpacing.x) / cell));
    const int rows = (static_cast<int>(c.shown.size()) + columns - 1) / columns;
    const f32 height = edge + ImGui::GetTextLineHeightWithSpacing() * 2;
    if (c.scroll_to) ImGui::SetNextWindowScroll(ImVec2(-1.f, *c.scroll_to));
    c.scroll_to.reset();
    ImGui::BeginChild("##grid");
    ImGuiListClipper clipper;
    clipper.Begin(rows, height + ImGui::GetStyle().ItemSpacing.y);
    std::vector<u32>& waiting = c.waiting;
    waiting.clear();
    while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            for (int col = 0; col < columns; ++col) {
                const std::size_t i = static_cast<std::size_t>(row * columns + col);
                if (i >= c.shown.size()) break;
                if (col != 0) ImGui::SameLine();
                if (const u32 pictured = c.picture_of[c.shown[i]]; c.picture[pictured] == Picture::Pending) waiting.push_back(pictured);
                if (c.mutant == ContentMutant::ScrollingNames) {
                    ImGui::BeginChild(ImGui::GetID(static_cast<int>(i)), ImVec2(edge, height), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar);
                    draw_tile(s, c.shown[i], edge, height);
                    ImGui::EndChild();
                } else {
                    draw_tile(s, c.shown[i], edge, height);
                }
            }
        }
    }
    c.stats.entries = c.shown.size();
    c.stats.scroll_y = ImGui::GetScrollY();
    c.stats.scroll_max = ImGui::GetScrollMaxY();
    c.stats.page_height = ImGui::GetWindowHeight();
    ImGui::EndChild();
    if (waiting != c.hurried) {
        c.hurried = waiting;
        c.previews.hurry(waiting);
    }
    c.stats.previews_ready = c.previews_finished;
    c.stats.previews_total = c.pictures_wanted;
    c.stats.prerender_ms = c.previews.drawn() != 0 ? c.previews.drawing_ms() : 0.f;
    c.stats.store_load_ms = c.store_load_ms;
    c.stats.store_bytes = preview_store_bytes();
    c.stats_frame = ImGui::GetFrameCount();
    c.stats.content_ms = std::chrono::duration<f32, std::milli>(std::chrono::steady_clock::now() - started).count();
}

void draw_content(Shell& s) { draw_content_tab(s, std::nullopt); }

const PanelRegistration kContentPanel{{
    .id = "Content",
    .title = "Content",
    .icon = ICON_LC_LAYOUT_GRID,
    .slot = DockSlot::Bottom,
    .order = 0,
    .body = draw_content,
    .alias_of = "Library",
    .alias_tab = static_cast<int>(LibraryTab::Props),
}};

}  // namespace

void draw_content_body(Shell& s, LibraryTab tab) { draw_content_tab(s, tab); }
void draw_content_light_strip(Shell& s) { draw_light_strip(s); }
void draw_content_screen_strip(Shell& s) { draw_screen_strip(s); }

void set_content_tab(LibraryTab tab) {
    Content& c = content();
    c.show_kits = tab == LibraryTab::Kits;
    c.show_effects = tab == LibraryTab::Effects;
    c.show_prefabs = tab == LibraryTab::Prefabs;
    c.filter_dirty = true;
}

void hold_kit_shelf(bool held) {
    Content& c = content();
    c.kits_held = held;
    if (held && !c.kits_loading.valid()) {
        c.kits_corpus.clear();
        c.kits_ready = false;
    }
}

namespace {
bool g_drop_early_kits    = false;
bool g_skip_kit_placement = false;

const kits::Kit* shelf_kit(const Content& c, std::string_view key) {
    const auto kit = std::find_if(c.kit_shelf.entries.begin(), c.kit_shelf.entries.end(), [&](const ui::KitShelfEntry& k) { return k.kit.key == key; });
    return kit == c.kit_shelf.entries.end() ? nullptr : &kit->kit;
}

// A stock kit's key spells its actor in hex: a person reads the kit's title, or else the stock actor's name.
std::string shown_kit_name(const Content& c, std::string_view key) {
    const std::optional<persistence::KitKey> parsed = persistence::parse_kit_key(key);
    return parsed ? persistence::kit_shown_name(*parsed, shelf_kit(c, key)) : std::string("unnamed");
}

void show_kit_pieces(Shell& s, const std::string& key) {
    const kits::Kit* kit = shelf_kit(content(), key);
    if (kit == nullptr || !s.session().is_open()) return;
    std::unordered_set<u64> members;
    for (const kits::Member& m : kit->members) members.insert(m.nodeid);
    std::vector<ActorId> pieces;
    for (const model::Actor& a : s.controller.document().actors) {
        if (members.contains(static_cast<u64>(a.nodeid))) pieces.push_back(a.id);
    }
    if (pieces.empty()) return;
    s.controller.select(pieces, ui::SelectMode::Replace);
    run_command(s, Command::FrameSelection);
}

void say_kit_is_here(Shell& s, std::string_view key) {
    toast(s, LogLevel::Info,
          key == "arena_tubes" ? "All ten launch tubes are already in this map. To add one more, choose One launch tube."
                               : shown_kit_name(content(), key) + " is already in this map, so nothing was added.",
          {"Show", [shown = std::string(key)](Shell& shell) { show_kit_pieces(shell, shown); }});
}

// Said over the map, where the person has just clicked.
void say_kit_refused(Shell& s, std::string_view key, const Status& refused) {
    const auto why = std::ranges::find(refused.diagnostics(), Severity::Blocking, &Diagnostic::severity);
    if (why == refused.diagnostics().end()) return;
    if (why->code != "KIT.NOTHING_TO_ADD") return toast(s, LogLevel::Warning, why->message);
    say_kit_is_here(s, key);
}

bool place_shelf_kit(Shell& s, std::string_view key, Vec3 point) {
    if (g_skip_kit_placement) return false;
    Content& c = content();
    if (shelf_kit(c, key) == nullptr) {
        log(s, LogLevel::Error, c.kit_shelf.problems.empty() ? "There is no " + shown_kit_name(c, key) + " kit." : c.kit_shelf.problems.front());
        return false;
    }
    ui::KitAttempt attempt;
    attempt.kits = {std::string(key)};
    attempt.point = point;
    // One launch tube launches along +Z: turned to the nearest quarter, it launches away from the person placing it.
    constexpr f32 kQuarter = std::numbers::pi_v<f32> / 2;
    const Vec3    ahead = s.viewport.camera.forward();
    attempt.yaw = std::round(std::atan2(ahead.x, ahead.z) / kQuarter) * kQuarter;
    ui::KitAttemptResult result = ui::place_kit_attempt(s.controller, attempt, c.kit_shelf.entries);
    // Asked for by name, not dragged off the shelf: a level that already has some of the kit's pieces keeps
    // its own and gets the rest, as the shelf's "Add only what is missing" would.
    if (result.offer && result.offer->missing_only) {
        attempt = ui::missing_only_attempt(*result.offer);
        result = ui::place_kit_attempt(s.controller, attempt, c.kit_shelf.entries);
    }
    report_kit_attempt(s, attempt, result);
    if (result.status.ok()) warn_of_objective(s, attempt.kits);
    else say_kit_refused(s, key, result.status);
    return result.status.ok();
}
}  // namespace

// The shelf finishes only when polled; the Content panel polls it while drawn, tick_content every frame.
bool place_kit_by_key(Shell& s, std::string_view key, Vec3 point) {
    Content& c = content();
    start_kit_shelf(s);
    finish_kit_shelf(s);
    if (c.kits_ready) return place_shelf_kit(s, key, point);
    if (g_drop_early_kits) return false;
    c.queued_kits.push_back({std::string(key), point, s.session().settings().level_name});
    log(s, LogLevel::Info, "The kits are still loading: the " + std::string(key) + " kit is placed as soon as they are ready.");
    message(s, "The editor is still reading the game's sets. This one is placed as soon as that is done; you can go on working.");
    return true;
}

void tick_content(Shell& s) {
    Content& c = content();
    const ImGuiIO& io = ImGui::GetIO();
    const bool     shown = c.shown_frame >= ImGui::GetFrameCount() - 1;
    const bool     hands_busy = ImGui::IsAnyMouseDown() || io.MouseWheel != 0.f || !io.InputQueueCharacters.empty();
    c.previews.pace(shown, hands_busy);
    c.kit_previews.pace(shown, hands_busy);
    ui::follow_library_project(s.session().project_path(), s.session().generation());
    take_prop_read(s);
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {   // never in the middle of a drag
        advance_queued_props(s);
        advance_queued_paste(s);
    }
    if (c.queued_kits.empty()) return;
    if (!s.session().is_open()) {
        c.queued_kits.clear();
        return;
    }
    start_kit_shelf(s);
    finish_kit_shelf(s);
    if (!c.kits_ready) return;
    const std::vector<QueuedKit> queued = std::move(c.queued_kits);
    c.queued_kits.clear();
    for (const QueuedKit& q : queued) {
        if (q.level == s.session().settings().level_name) (void)place_shelf_kit(s, q.key, q.point);
        else log(s, LogLevel::Info, "The " + shown_kit_name(c, q.key) + " kit was not placed: another level was opened while the kits loaded.");
    }
}

bool queue_paste(Shell& s) {
    if (!content_index_ready(s)) return false;
    content().queued_paste = QueuedPaste{s.session().generation(), s.session().commands().undo_depth()};
    return true;
}

bool prop_is_last_edit(Shell& s) {
    const Content&    c = content();
    const std::size_t depth = s.session().commands().undo_depth();
    return (paste_queued(s) && depth <= c.queued_paste->undo_depth) || (props_queued(s) && depth <= c.queued_props.back().undo_depth);
}

bool cancel_placing_prop(Shell& s) {
    if (!prop_is_last_edit(s)) return false;
    Content& c = content();
    if (paste_queued(s)) c.queued_paste.reset();
    else c.queued_props.pop_back();
    return true;
}

void draw_props_being_read(Shell& s, ImVec2 image_origin) {
    constexpr f32 kHalf = 0.5f;   // metres; the object's own size is known once its level is read
    for (const QueuedProp& prop : content().queued_props) {
        if (prop.map != s.session().generation()) continue;
        std::array<std::optional<std::array<f32, 2>>, 8> pixels;
        for (std::size_t i = 0; i < 8; ++i) {
            const Vec3 corner{prop.pose.pos.x + (i & 1 ? kHalf : -kHalf), prop.pose.pos.y + (i & 2 ? 2 * kHalf : 0.f), prop.pose.pos.z + (i & 4 ? kHalf : -kHalf)};
            pixels[i] = ui::project_to_pixel(s.viewport.camera, corner, s.viewport.texture_width, s.viewport.texture_height);
        }
        for (std::size_t a = 0; a < 8; ++a) {
            for (const std::size_t bit : {1u, 2u, 4u}) {
                const std::size_t b = a | bit;
                if (b == a || !pixels[a] || !pixels[b]) continue;
                ImGui::GetWindowDrawList()->AddLine(ImVec2(image_origin.x + (*pixels[a])[0], image_origin.y + (*pixels[a])[1]),
                                                    ImVec2(image_origin.x + (*pixels[b])[0], image_origin.y + (*pixels[b])[1]), tok::accent, px(2));
            }
        }
    }
}

// On a marker, which has no surface of its own, the normal faces the camera.
std::optional<ui::SurfaceHit> viewport_hit_at(const Shell& s, ImVec2 pixel) {
    if (!s.renderer) return std::nullopt;
    const ViewportView&                  v = s.viewport;
    const std::optional<render::PickHit> hit = s.renderer->pick(render::ray_through_pixel(v.camera, pixel.x, pixel.y, v.texture_width, v.texture_height));
    if (!hit) return std::nullopt;
    if (hit->tri) return ui::SurfaceHit{hit->point, ui::surface_normal(*hit->tri, v.camera.eye)};
    const Vec3 to_eye{v.camera.eye.x - hit->point.x, v.camera.eye.y - hit->point.y, v.camera.eye.z - hit->point.z};
    const f32  length = std::sqrt(to_eye.x * to_eye.x + to_eye.y * to_eye.y + to_eye.z * to_eye.z);
    return ui::SurfaceHit{hit->point, length > 0.f ? Vec3{to_eye.x / length, to_eye.y / length, to_eye.z / length} : Vec3{0.f, 1.f, 0.f}};
}

Vec3 viewport_surface_at(const Shell& s, ImVec2 pixel) { return s.renderer ? surface_under(s, pixel.x, pixel.y) : Vec3{}; }

Vec3 viewport_centre_surface(const Shell& s) { return view_centre_surface(s); }

bool level_has_sun(const Shell& s) {
    const auto& lights = s.controller.document().lights;
    return std::any_of(lights.begin(), lights.end(), [](const model::SceneLight& l) { return model::read_fields(l).sun; });
}

void add_light_on_surface(Shell& s, LightKind kind, Vec3 surface) { add_light_at(s, kind, surface); }
Vec3 viewport_surface_under(const Shell& s, f32 x, f32 y) { return surface_under(s, x, y); }

Result<persist::AuthoredCommand> author_content_add(Shell& s, const model::Document& doc, ui::PaletteEntryId id,
                                                    const Trs& at) {
    importers::Palette& palette = content().palette;
    const auto          entry = static_cast<std::size_t>(id);
    const Result<persist::ActorTemplate> tmpl = palette.template_of(entry);
    if (!tmpl.has_value()) return Result<persist::AuthoredCommand>(std::vector<Diagnostic>(tmpl.diagnostics().begin(), tmpl.diagnostics().end()));
    return persist::author_add(doc, tmpl.value(), at, s.session().settings().level_name, "Add " + ui::plain_object_name(palette.entries()[entry].label));
}

// The first thing add_from_palette asks for, so the level is checked here, before anything reads it.
Result<std::vector<importers::PaletteChild>> content_children(Shell& s, ui::PaletteEntryId id, const Trs& at) {
    if (std::vector<Diagnostic> why = why_not_held(s, static_cast<std::size_t>(id)); !why.empty()) {
        return Result<std::vector<importers::PaletteChild>>(std::move(why));
    }
    return content().palette.children_of(static_cast<std::size_t>(id), at);
}

Result<persist::ActorTemplate> content_template(ui::PaletteEntryId id) {
    return content().palette.template_of(static_cast<std::size_t>(id));
}

Result<persist::ActorTemplate> content_grab_donor(const model::Actor& actor) { return content().palette.grab_donor(actor); }

// Only the panel's draw used to take a finished build, so with Content closed a paste never saw an entry.
bool content_index_ready(Shell& s) {
    start_content_index(s);
    finish_index(s);
    const Content& c = content();
    return !c.building.valid() && !s.settings.corpus.empty() && c.indexed_corpus == s.settings.corpus;
}

Result<persist::ActorTemplate> content_stock_template(Shell& s, const std::string& level, u64 model) {
    if (!content_index_ready(s)) {
        return Result<persist::ActorTemplate>(std::vector<Diagnostic>{
            {Severity::Blocking, "CB.STOCK.INDEXING",
             s.settings.corpus.empty() ? ui_text("console.no_corpus")
                                       : "The Library is still reading the game's levels. Paste again in a moment.",
             level, {}}});
    }
    std::optional<std::size_t> entry = content().palette.entry_for(level, model);
    if (entry && content().mutant == ContentMutant::NoInstanceEntries && content().palette.entries()[*entry].instance) entry.reset();
    if (!entry) {
        return Result<persist::ActorTemplate>(std::vector<Diagnostic>{
            {Severity::Blocking, "CB.STOCK.NO_ENTRY", "The Library lists no object of " + level + " drawing that model.", level, {}}});
    }
    if (std::vector<Diagnostic> why = why_not_held(s, *entry); !why.empty()) return Result<persist::ActorTemplate>(std::move(why));
    return content().palette.template_of(*entry);
}

Result<std::optional<std::string>> content_stock_level(Shell& s, u64 model) {
    if (!content_index_ready(s)) {
        return Result<std::optional<std::string>>(std::vector<Diagnostic>{
            {Severity::Blocking, "CB.STOCK.INDEXING",
             s.settings.corpus.empty() ? ui_text("console.no_corpus")
                                       : "The Library is still reading the game's levels. Change the model again in a moment.",
             {}, {}}});
    }
    importers::Palette&              palette = content().palette;
    const std::optional<std::size_t> entry = palette.entry_drawing(model);
    return Result<std::optional<std::string>>(entry ? std::optional<std::string>(palette.entries()[*entry].level) : std::nullopt);
}

std::optional<persist::StockTableState> content_stock_table(Shell& s, std::string_view type_name) {
    if (!content_index_ready(s)) return std::nullopt;
    return content().palette.stock_table_state(type_name);
}

Result<persist::SourceLevel> content_source(ui::PaletteEntryId id) {
    return content().palette.source_level(static_cast<std::size_t>(id));
}

void accept_content_drop(Shell& s, ImVec2 image_origin) {
    if (!ImGui::BeginDragDropTarget()) return;
    // A kit shows its ghost, the box its placed objects will fill, until the drop.
    if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(kKitPayload, ImGuiDragDropFlags_AcceptBeforeDelivery | ImGuiDragDropFlags_AcceptNoDrawDefaultRect);
        payload && payload->DataSize == sizeof(u32)) {
        u32 index;
        std::memcpy(&index, payload->Data, sizeof index);
        Content& c = content();
        if (index < c.kit_shelf.entries.size()) {
            const ui::KitShelfEntry& kit = c.kit_shelf.entries[index];
            const ImVec2 mouse = ImGui::GetIO().MousePos;
            const Vec3   point = surface_under(s, mouse.x - image_origin.x, mouse.y - image_origin.y);
            if (payload->IsDelivery()) {
                place_kit_at(s, index, point);
            } else if (kit.has_footprint) {
                const Trs                 dropped = ui::kit_drop_pose(kit, point);
                const ui::KitLanding      landing = ui::kit_landing(kit.kit, s.controller.document(), dropped);
                const std::array<Vec3, 8> corners = ui::kit_ghost(kit, s.controller.document(), dropped);
                std::array<std::optional<std::array<f32, 2>>, 8> pixels;
                for (std::size_t i = 0; i < 8; ++i) pixels[i] = ui::project_to_pixel(s.viewport.camera, corners[i], s.viewport.texture_width, s.viewport.texture_height);
                ImDrawList* draw = ImGui::GetWindowDrawList();
                for (std::size_t a = 0; a < 8; ++a) {
                    for (const std::size_t bit : {1u, 2u, 4u}) {
                        const std::size_t b = a | bit;
                        if (b == a || !pixels[a] || !pixels[b]) continue;
                        draw->AddLine(ImVec2(image_origin.x + (*pixels[a])[0], image_origin.y + (*pixels[a])[1]),
                                      ImVec2(image_origin.x + (*pixels[b])[0], image_origin.y + (*pixels[b])[1]), tok::accent, px(2));
                    }
                }
                if (landing.follows.empty()) {
                    kit::SetTooltip(kit::format("%s kit: release to place it here", kit.card.title.c_str()));
                } else {
                    kit::SetTooltip(kit::format("%s kit: it lands with the %s kit already in this level, shown by the box", kit.card.title.c_str(),
                                      kit_title(landing.follows).c_str()));
                }
            }
        }
    }
    if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(kEffectPayload); payload && payload->DataSize == sizeof(u64)) {
        u64 effect;
        std::memcpy(&effect, payload->Data, sizeof effect);
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        add_effect_at(s, effect, surface_under(s, mouse.x - image_origin.x, mouse.y - image_origin.y));
    }
    if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(kLightPayload); payload && payload->DataSize == sizeof(u8)) {
        const LightKind kind = static_cast<LightKind>(*static_cast<const u8*>(payload->Data));
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        request_light(s, kind, surface_under(s, mouse.x - image_origin.x, mouse.y - image_origin.y));
    }
    if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload(kPayload); payload && payload->DataSize == sizeof(u32)) {
        u32 entry;
        std::memcpy(&entry, payload->Data, sizeof entry);
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        place_entry(s, entry, drop_place(s, mouse.x - image_origin.x, mouse.y - image_origin.y));
    }
    ImGui::EndDragDropTarget();
}

std::string content_index_problem() { return content().status; }

void stock_tiles_begin(Shell& s) {
    Content& c = content();
    ++c.frame;
    c.shown_frame = ImGui::GetFrameCount();
    c.waiting.clear();
    if (!s.session().is_open() || s.settings.corpus.empty()) return;
    if (!c.building.valid() && c.indexed_corpus != s.settings.corpus) start_index(s);
    start_kit_shelf(s);
    finish_index(s);
    finish_catalog(s);
    receive_previews();
    finish_kit_shelf(s);
    receive_kit_previews();
    run_pending_places(s);
}

void stock_tiles_end() {
    Content& c = content();
    if (c.waiting == c.hurried) return;
    c.hurried = c.waiting;
    c.previews.hurry(c.waiting);
    c.kit_previews.hurry(c.waiting);
}

const char* stock_tiles_waiting() {
    Content& c = content();
    if (const char* why = props_waiting(); why[0] != '\0') return why;
    const std::size_t wanted = c.previews.to_draw(), drawn = c.previews.drawn();
    if (drawn >= wanted) return "";
    if (c.previews.waiting()) return "The pictures wait until the graphics card is free.";
    if (c.previews.paused()) return "The pictures wait until the lighting is finished.";
    static char text[96];
    std::snprintf(text, sizeof text, "Making the pictures: %zu of %zu. This is done once.", drawn, wanted);
    return text;
}

namespace {

// What no name is known for says what it is and where it is from.
std::string nameless(const importers::PaletteEntry& e) {
    using Class = model::physics::GrabClass;
    if (e.grab_class == Class::Disc || e.label == "disc") return "Disc";
    const char* kind = !e.physics() ? "Unnamed prop" : e.grab_class == Class::Ball ? "Ball" : "Loose object";
    return std::string(kind) + " (" + level_display_name(e.level) + ")";
}

std::vector<PropListing> make_prop_listings(Shell& s) {
    const Content&     c = content();
    const auto&        entries = c.palette.entries();
    const std::string& open = s.session().settings().level_name;
    // Copied from the open level where it has the prop, else from where it is placed most.
    std::unordered_map<u64, u32> from;
    std::vector<u32>             chosen;
    for (u32 i = 0; i < entries.size(); ++i) {
        const importers::PaletteEntry& e = entries[i];
        const u64 same = e.model != 0 ? e.model : e.label == "disc" ? u64{1} : e.actor;
        const auto [at, fresh] = from.emplace(same, static_cast<u32>(chosen.size()));
        if (fresh) {
            chosen.push_back(i);
            continue;
        }
        const importers::PaletteEntry& other = entries[chosen[at->second]];
        const auto better = [&open](const importers::PaletteEntry& p) { return std::tuple(p.level == open, !p.instance, p.placed); };
        if (better(e) > better(other)) chosen[at->second] = i;
    }

    std::vector<PropListing> listed;
    std::vector<std::string> engine;
    std::vector<std::size_t> named;
    for (const u32 i : chosen) {
        PropListing prop{i, {}, std::string(s.session().names().lookup(entries[i].actor))};
        if (prop.engine.empty() && entries[i].model != 0) prop.engine = s.session().names().lookup(entries[i].model);
        if (prop.engine.empty()) {
            prop.name = nameless(entries[i]);
        } else {
            named.push_back(listed.size());
            engine.push_back(prop.engine);
        }
        listed.push_back(std::move(prop));
    }
    std::vector<std::string> names = ui::distinct_prop_names(engine);
    for (std::size_t n = 0; n < named.size(); ++n) listed[named[n]].name = std::move(names[n]);
    std::unordered_map<std::string, u32> used;
    for (PropListing& prop : listed) {
        prop.group = ui::prop_group(prop.name, prop.engine);
        if (const u32 n = ++used[prop.name]; n > 1) prop.name += " " + std::to_string(n);
    }
    // Arena's own pieces lead each group: they are made to be flown around, the other levels' to be stood in. A frame is
    // only the glowing edge of another piece.
    const auto is_frame = [](const PropListing& prop) { return prop.name.find("frame") != std::string::npos; };
    const auto of_arena = [](const PropListing& prop) { return prop.engine.starts_with("mpl_arena_"); };
    std::ranges::sort(listed, [&](const PropListing& a, const PropListing& b) {
        if (a.group != b.group) return a.group < b.group;
        if (is_frame(a) != is_frame(b)) return is_frame(b);
        if (of_arena(a) != of_arena(b)) return of_arena(a);
        return ui::natural_less(a.name, b.name);
    });
    return listed;
}

}  // namespace

const std::vector<PropListing>& prop_listings(Shell& s) {
    static std::vector<PropListing>     listed;
    static std::pair<std::size_t, u64>  made_for{};
    const std::pair<std::size_t, u64>   now{content().status.empty() ? content().lists_taken : 0, s.session().generation()};
    if (now != made_for) {
        made_for = now;
        listed = now.first != 0 ? make_prop_listings(s) : std::vector<PropListing>{};
        ui::PropTitles titles;
        for (const PropListing& prop : listed)
            if (!prop.engine.empty()) titles.emplace(prop.engine, prop.name);
        if (!titles.empty() && ui::publish_prop_titles(std::move(titles))) s.rename_rows = true;
    }
    return listed;
}
u64 prop_model(std::size_t entry) {
    const importers::PaletteEntry& e = content().palette.entries()[entry];
    return e.model != 0 ? e.model : e.actor;
}
std::string_view prop_level(std::size_t entry) { return content().palette.entries()[entry].level; }
std::string_view set_tile_level(std::size_t i) { return content().kit_shelf.entries[i].kit.source; }
std::size_t prop_lists_taken() { return content().status.empty() ? content().lists_taken : 0; }

// A star is on the prop, whichever level it was starred from.
std::unordered_set<u64> starred_models(Shell& s) {
    sync_lists(s);
    std::unordered_set<u64> starred;
    for (std::size_t i = 0; i < content().favourite.size(); ++i) {
        if (content().favourite[i]) starred.insert(prop_model(i));
    }
    return starred;
}
std::vector<std::size_t> recent_props(Shell& s) {
    sync_lists(s);
    std::vector<std::size_t> recent;
    for (const ui::LibraryPick& pick : ui::library_lists(s.session().project_path()).recent()) {
        if (const auto entry = content().entry_of_key.find(pick.key); entry != content().entry_of_key.end()) recent.push_back(entry->second);
    }
    return recent;
}
void star_prop(Shell& s, std::size_t entry, bool on) {
    const auto& entries = content().palette.entries();
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const bool starred = i < content().favourite.size() && content().favourite[i];
        if (on ? i == entry : starred && prop_model(i) == prop_model(entry))
            ui::set_favourite(s.session().project_path(), entry_key(entries[i]), entries[i].label, on);
    }
}
TilePicture prop_tile_picture(std::size_t i) {
    Content& c = content();
    if (i >= c.picture_of.size()) return {};
    const u32 pictured = c.picture_of[i];
    if (c.picture[pictured] == Picture::Pending) c.waiting.push_back(pictured);
    if (c.picture[pictured] != Picture::Shown) return {};
    const PreviewTile tile = preview_tile(pictured);
    return {tile.texture, tile.uv0, tile.uv1};
}

std::size_t set_tile_count() { return content().kits_ready ? content().kit_shelf.entries.size() : 0; }
StockTile   set_tile(std::size_t i) {
    const ui::KitShelfEntry& k = content().kit_shelf.entries[i];
    return {k.card.title, k.card.line, k.kit.key, k.kit.objective};
}
TilePicture set_tile_picture(std::size_t i) {
    Content& c = content();
    if (i >= c.kit_picture.size()) return {};
    if (c.kit_picture[i] == Picture::Pending) c.waiting.push_back(c.kit_slot_base + static_cast<u32>(i));
    if (c.kit_picture[i] != Picture::Shown) return {};
    const PreviewTile tile = preview_tile(c.kit_slot_base + static_cast<u32>(i));
    return {tile.texture, tile.uv0, tile.uv1};
}

void reread_sets() {
    hold_kit_shelf(true);
    hold_kit_shelf(false);
}

bool place_prop_tile(Shell& s, std::size_t i, ImVec2 viewport_pixel) {
    return s.renderer != nullptr && place_entry(s, static_cast<u32>(i), drop_place(s, viewport_pixel.x, viewport_pixel.y));
}

bool place_set_tile(Shell& s, std::size_t i, Vec3 point) {
    Content& c = content();
    place_kit_at(s, static_cast<u32>(i), point);
    if (!c.kit_offer) return i < c.kit_shelf.entries.size();
    const ui::KitOffer offer = *std::exchange(c.kit_offer, std::nullopt);
    if (offer.missing_only && ui::nothing_is_missing(s.controller, offer.refused.kits)) {
        say_kit_is_here(s, c.kit_shelf.entries[i].kit.key);
        return false;
    }
    if (!offer.missing_only && offer.add_first.empty()) {
        message(s, offer.sentence);
        return false;
    }
    AskSpec question;
    question.title = c.kit_shelf.entries[i].card.title;
    question.text = offer.sentence;
    question.yes = offer.missing_only ? "Add only what is missing" : "Add " + offer.add_first_title + " too";
    question.on_yes = [offer](Shell& shell, const std::string&) {
        run_kit_attempt(shell, offer.missing_only ? ui::missing_only_attempt(offer) : ui::add_first_attempt(offer));
    };
    ask(s, std::move(question));
    return false;
}

void place_effect_tile(Shell& s, u64 effect, Vec3 point) { add_effect_at(s, effect, point); }

void start_content_index(Shell& s) {
    Content& c = content();
    if (!c.building.valid() && !s.settings.corpus.empty() && c.indexed_corpus != s.settings.corpus) start_index(s);
}

bool content_settled() {
    Content& c = content();
    // Pictures still to come hold a shot only while the grid is on screen waiting for them.
    const bool waiting_on_screen = c.stats_frame == ImGui::GetFrameCount() && c.stats.placeholders_drawn != 0;
    return !c.building.valid() && c.queued_props.empty() && (!waiting_on_screen || c.previews.idle());
}

const std::vector<importers::PaletteEntry>& content_entries() { return content().palette.entries(); }

void queue_content_place(std::string spec) { content().pending_places.push_back(std::move(spec)); }

// --selftest-guidewalk places a palette entry by its level and id; no text spec is built or split.
void queue_content_place(std::string level, u64 id) { content().pending_entries.emplace_back(std::move(level), id); }

void shutdown_content() {
    content().closing = true;
    content().previews.ask_to_stop();
    content().kit_previews.ask_to_stop();
}

bool content_stopped() { return content().previews.stopped() && content().kit_previews.stopped(); }

// --selftest-fw-port-b (FW 3.13, 6.3): the ported heals as the editor shows them. Every ported code reads in the
// Problems panel as a titled sentence with no hash or engine word, and the Static model card's Change model heals
// UI.MODEL.NO_PLACED_ROW: a prop changed to a model no other prop draws any more gets a row of its own
// (UI.MODEL.OWN_ROW) in one undo step, and Undo puts its old model back. --fw-port-b-mutant raw-codes leaves the
// findings untitled; no-placed-row turns the heal off, so the swap is refused; single-click clicks a Content tile once,
// so nothing is placed; --content-mutant no-instance-entries makes the paste refuse an instance prop the agent places;
// hex-names plants ids in the export's material sentences.
namespace {

}  // namespace

}  // namespace echo::shell
