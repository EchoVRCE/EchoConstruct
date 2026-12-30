#pragma once
// OS change notifications for the files models were imported from (WAVE6 W6-IMPORT, DP-05). One worker thread
// holds one ReadDirectoryChangesW per distinct folder; events for names nobody watches are dropped there, and a file
// that keeps changing is reported once it has been quiet for the debounce. Nothing polls.
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <vector>

#include <echo/foundation/primitives.hpp>

namespace echo::importers {

struct WatchedFile {
    u64                   id{};   // the caller's name for the file's owner; two owners may share one file
    std::filesystem::path file;
};

struct FileChange {
    std::filesystem::path file;
    std::vector<u64>      ids;    // every owner of the file, in watch() order
    bool                  gone{}; // removed or renamed away, and not back by the end of the debounce
};

class SourceWatcher {
public:
    explicit SourceWatcher(std::chrono::milliseconds debounce = std::chrono::milliseconds(500));
    ~SourceWatcher();
    SourceWatcher(const SourceWatcher&) = delete;
    SourceWatcher& operator=(const SourceWatcher&) = delete;

    // Replaces the watched set, O(files). A folder that leaves the set closes its handle; a new one opens one.
    // Events still pending for a file that left are dropped.
    void watch(std::vector<WatchedFile> files);
    // True when a change or an unwatchable folder is waiting: one atomic load.
    bool pending() const noexcept;
    std::vector<FileChange>            take_changes();       // O(changes)
    std::vector<std::filesystem::path> take_unwatchable();   // folders whose notifications could not be armed
    // The folders with an open handle once the worker has applied every watch() so far (it waits for that).
    std::vector<std::filesystem::path> armed_folders();
    // Files the watcher has stat'ed: 0 by construction (the poll mutant counts its stats here).
    u64 file_stats() const noexcept;

    struct State;

private:
    std::unique_ptr<State> state_;
};

// When the watched set may have changed: the caller's key (session, document, edits) moved, or it was told so.
// Comparing two keys is O(1); the first call is always due.
class RearmGate {
public:
    bool due(const std::array<u64, 3>& key, bool noted) noexcept;

private:
    std::array<u64, 3> last_{};
    bool               armed_once_{};
};

}  // namespace echo::importers
