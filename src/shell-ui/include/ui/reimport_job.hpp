#pragma once
// A model re-import off the UI thread: the file load, then its lightmap unwrap. It applies only to
// the session generation it was started under; once the level or project changes it is dropped,
// whatever stage it had reached.
#include <future>
#include <map>
#include <optional>
#include <vector>
#include <string>

#include <echo/importers/model_import.hpp>
#include <ui/controller.hpp>
#include <ui/pending_import.hpp>
#include <ui/project_assets.hpp>
#include <ui/session.hpp>

namespace echo::ui {

// What the last applied re-import of a record read, kept for its summary (show_import_summary, C-I2): the file's
// materials and which submeshes use them, and the placement's notes. Replaced by the next one; UI thread only.
struct LastReimport {
    std::string                            name;
    std::vector<importers::ImportedMaterial> materials;
    std::vector<std::vector<int>>          part_submesh_materials;
    Status                                 placed;
};
const LastReimport* last_reimport(u64 import_source);   // by import_source_id; null before one applied
std::map<u64, LastReimport>& last_reimports();

class ReimportJob {
public:
    enum class Step {
        Reading,      // the file is loading
        Unwrapping,   // loaded; its lightmap unwrap runs
        Stale,        // the session changed since the job started; nothing was applied
        Unreadable,   // the file could not be read
        Unchanged,    // the content is what was imported: only the source's stamp was updated
        Failed,       // the load failed or the controller refused it: status() says why
        Applied,
    };

    // `forced`: re-import even when the file's content is what was imported.
    ReimportJob(const EditorSession& session, const ImportSource& source, bool forced);

    // Never blocks. Every step but Reading and Unwrapping is final: drop the job.
    Step poll(EditorController& c);
    // True once the load thread has returned, so dropping the job does not wait on it.
    bool settled() const;
    // Must-fail switch for project_assets_tests: a finished re-import applies while an agent batch holds the level.
    static inline bool mutant_ignore_edit_lock = false;

    const std::string&   name() const { return name_; }
    const ImportOrigin&  origin() const { return origin_; }
    const Status&        status() const& { return status_; }
    Status               status() const&& { return status_; }
    const PendingImport& pending() const { return pending_; }

private:
    struct Loaded {
        std::optional<Result<importers::ImportedModel>> result;   // empty: the content is as last imported
        std::optional<SourceStamp>                      stamp;
    };

    std::string         name_;
    ImportOrigin        origin_;
    u64                 generation_{};
    std::future<Loaded> load_;
    PendingImport       pending_;
    Status              status_;
    std::vector<Diagnostic> load_notes_;
};

}  // namespace echo::ui
