#include <ui/source_watch.hpp>

#include <algorithm>
#include <memory>

#include <echo/importers/source_watcher.hpp>
#include <ui/controller.hpp>

namespace echo::ui {

namespace {

struct Armed {
    std::unique_ptr<importers::SourceWatcher> watcher;   // made on the first arm, so a test exe pays nothing
    std::vector<importers::WatchedFile>       files;     // as last handed to the watcher
};

Armed& armed() {
    static Armed a;
    return a;
}

}  // namespace

SourceWatchKey source_watch_key(const EditorController& c) noexcept {
    return {c.session().generation(), c.document_generation(), c.edit_revision()};
}

void watch_import_sources(const EditorController& c) {
    std::vector<importers::WatchedFile> files;
    files.reserve(c.import_sources().size());
    for (const ImportSource& s : c.import_sources())
        if (!s.origin.file.empty()) files.push_back({import_source_id(s.name), s.origin.file});
    Armed& a = armed();
    const bool same = files.size() == a.files.size()
                      && std::equal(files.begin(), files.end(), a.files.begin(), [](const auto& x, const auto& y) {
                             return x.id == y.id && x.file == y.file;
                         });
    if (same) return;
    if (!a.watcher) {
        if (files.empty()) return;
        a.watcher = std::make_unique<importers::SourceWatcher>();
    }
    a.files = files;
    a.watcher->watch(std::move(files));
}

// One SourceChange per owner of a changed file. A folder whose changes cannot be watched (a network share that
// refuses notifications) comes as import_source 0 with the folder as `file`; import_source_id is never 0.
std::vector<SourceChange> take_source_changes() {
    Armed& a = armed();
    if (!a.watcher || !a.watcher->pending()) return {};
    std::vector<SourceChange> out;
    for (const importers::FileChange& change : a.watcher->take_changes()) {
        for (const u64 id : change.ids) out.push_back({id, change.file});
    }
    for (std::filesystem::path& folder : a.watcher->take_unwatchable()) out.push_back({0, std::move(folder)});
    return out;
}

}  // namespace echo::ui
