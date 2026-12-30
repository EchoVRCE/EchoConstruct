#include <echo/importers/source_watcher.hpp>

#include <algorithm>
#include <condition_variable>
#include <map>
#include <mutex>
#include <string>
#include <thread>

#include <echo/foundation/work_counters.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace echo::importers {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {

std::wstring folded(std::wstring text) {
    if (!text.empty()) CharUpperBuffW(text.data(), static_cast<DWORD>(text.size()));
    return text;
}

fs::path folder_of(const fs::path& file) {
    std::error_code ec;
    fs::path absolute = fs::absolute(file, ec);
    if (ec) absolute = file;
    return absolute.lexically_normal().parent_path();
}

}  // namespace

struct Folder {
    SourceWatcher::State* owner{};
    fs::path              path;
    HANDLE                dir{INVALID_HANDLE_VALUE};
    OVERLAPPED            ov{};
    bool                  closing{};
    struct Entry { fs::path file; std::vector<u64> ids; };
    std::map<std::wstring, Entry> names;   // by folded file name
    alignas(DWORD) BYTE buffer[64 * 1024]; // a network share refuses a larger one
};

struct SourceWatcher::State {
    std::chrono::milliseconds debounce;

    std::mutex                         lock;
    std::condition_variable            applied_cv;
    std::vector<WatchedFile>           next_set;
    bool                               next_set_fresh{};   // two watch() calls before the worker runs leave one set
    u64                                requested{}, applied{};
    std::vector<FileChange>            changes;
    std::vector<fs::path>              unwatchable;
    std::vector<fs::path>              armed;
    std::atomic<bool>                  has_pending{false};
    std::atomic<u64>                   stats{0};
    bool                               stopping{};

    // Worker-thread only.
    std::map<std::wstring, std::unique_ptr<Folder>> folders;   // by folded folder path
    std::vector<std::unique_ptr<Folder>>            closing;   // cancelled, waiting for their completion
    struct Pending { FileChange change; Clock::time_point due; };
    std::map<std::wstring, Pending> pending;                  // by folded file path

    std::thread worker;

    void publish(FileChange change) {
        {
            std::lock_guard guard(lock);
            changes.push_back(std::move(change));
        }
        has_pending.store(true, std::memory_order_release);
    }

    void refuse_folder(const fs::path& folder) {
        {
            std::lock_guard guard(lock);
            unwatchable.push_back(folder);
        }
        has_pending.store(true, std::memory_order_release);
    }

    void note(const Folder::Entry& entry, bool gone) {
        FileChange change{entry.file, entry.ids, gone};
        if (perf::mutant("watch6_no_debounce")) {
            publish(std::move(change));
            return;
        }
        // Every event restarts the wait: an exporter writes a file in several steps.
        pending[folded(entry.file.wstring())] = {std::move(change), Clock::now() + debounce};
    }

    void flush_due() {
        const Clock::time_point now = Clock::now();
        for (auto it = pending.begin(); it != pending.end();) {
            if (it->second.due > now) {
                ++it;
                continue;
            }
            publish(std::move(it->second.change));
            it = pending.erase(it);
        }
    }

    DWORD wait_ms() const {
        if (stopping) return 50;
        DWORD wait = INFINITE;
        if (!pending.empty()) {
            Clock::time_point first = pending.begin()->second.due;
            for (const auto& [key, p] : pending) first = std::min(first, p.due);
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(first - Clock::now()).count();
            wait = left <= 0 ? 0 : static_cast<DWORD>(left) + 1;
        }
        if (perf::mutant("watch6_poll")) wait = std::min<DWORD>(wait, 100);
        return wait;
    }

    void poll_stats() {
        std::error_code ec;
        for (const auto& [key, folder] : folders) {
            for (const auto& [name, entry] : folder->names) {
                (void)fs::last_write_time(entry.file, ec);
                stats.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    bool issue(Folder& f);
    void begin_close(std::unique_ptr<Folder> f);
    void apply();
    void snapshot_armed();
    void run();
};

namespace {

VOID CALLBACK on_done(DWORD error, DWORD bytes, LPOVERLAPPED ov) {
    auto* f = static_cast<Folder*>(ov->hEvent);
    SourceWatcher::State& s = *f->owner;
    if (f->closing) {
        CloseHandle(f->dir);
        std::erase_if(s.closing, [f](const std::unique_ptr<Folder>& c) { return c.get() == f; });
        return;
    }
    const auto self = s.folders.find(folded(f->path.wstring()));
    if (error != ERROR_SUCCESS && error != ERROR_NOTIFY_ENUM_DIR) {
        s.refuse_folder(f->path);
        CloseHandle(f->dir);
        if (self != s.folders.end()) s.folders.erase(self);
        s.snapshot_armed();
        return;
    }
    if (error == ERROR_NOTIFY_ENUM_DIR || bytes == 0) {
        // The OS dropped events (its buffer overflowed): any watched file here may have changed.
        for (const auto& [name, entry] : f->names) s.note(entry, false);
    } else {
        for (DWORD at = 0;;) {
            const auto* record = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(f->buffer + at);
            const std::wstring name(record->FileName, record->FileNameLength / sizeof(WCHAR));
            if (const auto hit = f->names.find(folded(name)); hit != f->names.end()) {
                const bool gone = record->Action == FILE_ACTION_REMOVED || record->Action == FILE_ACTION_RENAMED_OLD_NAME;
                s.note(hit->second, gone);
            }
            if (record->NextEntryOffset == 0) break;
            at += record->NextEntryOffset;
        }
    }
    if (!s.issue(*f)) {
        s.refuse_folder(f->path);
        CloseHandle(f->dir);
        if (self != s.folders.end()) s.folders.erase(self);
        s.snapshot_armed();
    }
}

VOID CALLBACK apply_apc(ULONG_PTR state) { reinterpret_cast<SourceWatcher::State*>(state)->apply(); }

VOID CALLBACK stop_apc(ULONG_PTR state) {
    auto& s = *reinterpret_cast<SourceWatcher::State*>(state);
    while (!s.folders.empty()) {
        s.begin_close(std::move(s.folders.begin()->second));
        s.folders.erase(s.folders.begin());
    }
    s.pending.clear();
}

}  // namespace

bool SourceWatcher::State::issue(Folder& f) {
    f.ov = OVERLAPPED{};
    f.ov.hEvent = &f;   // unused by the call when it has a completion routine
    return ReadDirectoryChangesW(f.dir, f.buffer, sizeof f.buffer, FALSE,
                                 FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE,
                                 nullptr, &f.ov, on_done) != FALSE;
}

void SourceWatcher::State::begin_close(std::unique_ptr<Folder> f) {
    f->closing = true;
    if (CancelIoEx(f->dir, &f->ov) || GetLastError() != ERROR_NOT_FOUND) {
        closing.push_back(std::move(f));   // its completion arrives as ERROR_OPERATION_ABORTED and closes it
    } else {
        CloseHandle(f->dir);
    }
}

void SourceWatcher::State::snapshot_armed() {
    std::vector<fs::path> now;
    now.reserve(folders.size());
    for (const auto& [key, f] : folders) now.push_back(f->path);
    std::lock_guard guard(lock);
    armed = std::move(now);
}

void SourceWatcher::State::apply() {
    std::vector<WatchedFile> files;
    u64 generation = 0;
    {
        std::lock_guard guard(lock);
        if (!next_set_fresh) return;   // an earlier APC already applied the latest set
        next_set_fresh = false;
        files = std::move(next_set);
        next_set.clear();
        generation = requested;
    }
    std::map<std::wstring, std::pair<fs::path, std::map<std::wstring, Folder::Entry>>> wanted;
    std::map<std::wstring, bool> watched_files;
    for (WatchedFile& w : files) {
        const fs::path folder = folder_of(w.file);
        const fs::path file = folder / w.file.filename();
        auto& [path, names] = wanted[folded(folder.wstring())];
        path = folder;
        Folder::Entry& entry = names[folded(file.filename().wstring())];
        entry.file = file;
        entry.ids.push_back(w.id);
        watched_files[folded(file.wstring())] = true;
    }
    std::erase_if(pending, [&](const auto& p) { return !watched_files.contains(p.first); });
    for (auto it = folders.begin(); it != folders.end();) {
        if (wanted.contains(it->first)) {
            ++it;
            continue;
        }
        begin_close(std::move(it->second));
        it = folders.erase(it);
    }
    for (auto& [key, want] : wanted) {
        if (const auto open = folders.find(key); open != folders.end()) {
            open->second->names = std::move(want.second);
            continue;
        }
        auto f = std::make_unique<Folder>();
        f->owner = this;
        f->path = want.first;
        f->names = std::move(want.second);
        f->dir = CreateFileW(f->path.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
        if (f->dir == INVALID_HANDLE_VALUE) {
            // A folder that is gone holds no file to watch; the Assets panel already lists its models as Missing.
            std::error_code ec;
            if (fs::is_directory(f->path, ec)) refuse_folder(f->path);
            continue;
        }
        if (!issue(*f)) {
            refuse_folder(f->path);
            CloseHandle(f->dir);
            continue;
        }
        folders.emplace(key, std::move(f));
    }
    snapshot_armed();
    {
        std::lock_guard guard(lock);
        applied = generation;
    }
    applied_cv.notify_all();
}

void SourceWatcher::State::run() {
    for (;;) {
        SleepEx(wait_ms(), TRUE);
        flush_due();
        if (perf::mutant("watch6_poll")) poll_stats();
        bool stop = false;
        {
            std::lock_guard guard(lock);
            stop = stopping;
        }
        if (stop && folders.empty() && closing.empty()) return;
    }
}

SourceWatcher::SourceWatcher(std::chrono::milliseconds debounce) : state_(std::make_unique<State>()) {
    state_->debounce = debounce;
    state_->worker = std::thread([s = state_.get()] { s->run(); });
}

SourceWatcher::~SourceWatcher() {
    {
        std::lock_guard guard(state_->lock);
        state_->stopping = true;
    }
    QueueUserAPC(stop_apc, state_->worker.native_handle(), reinterpret_cast<ULONG_PTR>(state_.get()));
    state_->worker.join();
}

void SourceWatcher::watch(std::vector<WatchedFile> files) {
    {
        std::lock_guard guard(state_->lock);
        state_->next_set = std::move(files);
        state_->next_set_fresh = true;
        ++state_->requested;
    }
    QueueUserAPC(apply_apc, state_->worker.native_handle(), reinterpret_cast<ULONG_PTR>(state_.get()));
}

bool SourceWatcher::pending() const noexcept { return state_->has_pending.load(std::memory_order_acquire); }

std::vector<FileChange> SourceWatcher::take_changes() {
    std::lock_guard guard(state_->lock);
    std::vector<FileChange> out = std::move(state_->changes);
    state_->changes.clear();
    if (state_->unwatchable.empty()) state_->has_pending.store(false, std::memory_order_release);
    return out;
}

std::vector<fs::path> SourceWatcher::take_unwatchable() {
    std::lock_guard guard(state_->lock);
    std::vector<fs::path> out = std::move(state_->unwatchable);
    state_->unwatchable.clear();
    if (state_->changes.empty()) state_->has_pending.store(false, std::memory_order_release);
    return out;
}

std::vector<fs::path> SourceWatcher::armed_folders() {
    std::unique_lock guard(state_->lock);
    state_->applied_cv.wait_for(guard, std::chrono::seconds(5), [&] { return state_->applied == state_->requested; });
    return state_->armed;
}

u64 SourceWatcher::file_stats() const noexcept { return state_->stats.load(std::memory_order_relaxed); }

bool RearmGate::due(const std::array<u64, 3>& key, bool noted) noexcept {
    if (armed_once_ && perf::mutant("watch6_no_rearm")) return false;
    const bool due = !armed_once_ || noted || key != last_;
    armed_once_ = true;
    last_ = key;
    return due;
}

}  // namespace echo::importers
