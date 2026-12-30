#include <ui/reimport_job.hpp>
#include <ui/app_jobs.hpp>

#include <echo/foundation/id_name.hpp>
#include <ui/game_names.hpp>
#include <ui/id_name_snapshot.hpp>
#include <ui/session.hpp>

#include <chrono>

namespace echo::ui {

namespace {
bool g_drops_keep_lods = false;
}  // namespace

void set_reimport_drops_keep_lods_mutant(bool on) noexcept { g_drops_keep_lods = on; }

std::map<u64, LastReimport>& last_reimports() {
    static std::map<u64, LastReimport> by_source;
    return by_source;
}

const LastReimport* last_reimport(u64 import_source) {
    const auto& by_source = last_reimports();
    const auto it = by_source.find(import_source);
    return it == by_source.end() ? nullptr : &it->second;
}

ReimportJob::ReimportJob(const EditorSession& session, const ImportSource& source, bool forced)
    : name_(source.name), origin_(source.origin), generation_(session.generation()) {
    importers::ModelImportOptions options;
    options.file = origin_.file;
    options.scale = origin_.scale;
    options.up = origin_.up;
    options.separate_objects = origin_.separate_objects;
    options.keep_lods = origin_.keep_lods && !g_drops_keep_lods;
    options.defer_lightmap_uv = true;
    const u64 imported_hash = origin_.stamp.hash;
    load_ = ui::app_async([options, imported_hash, forced, doc_names = ui::snapshot_id_names(session.document(), session.names()), game_names = ui::game_name_source(session.names_shared())] {
        const foundation::ScopedIdNamer namer(doc_names, game_names);
        Loaded loaded;
        loaded.stamp = stamp_source(options.file);
        if (!forced && loaded.stamp && loaded.stamp->hash == imported_hash) return loaded;
        loaded.result = importers::import_model(options);
        return loaded;
    });
}

bool ReimportJob::settled() const {
    return !load_.valid() || load_.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

ReimportJob::Step ReimportJob::poll(EditorController& c) {
    if (c.session().generation() != generation_) {
        pending_.discard();
        if (load_.valid() && settled()) load_ = {};
        return Step::Stale;
    }
    if (load_.valid()) {
        if (!settled()) return Step::Reading;
        Loaded loaded = load_.get();
        if (loaded.result) foundation::fill_names(*loaded.result);
        if (!loaded.stamp) return Step::Unreadable;
        origin_.stamp = *loaded.stamp;
        if (!loaded.result) {
            c.restamp_import_source(name_, origin_.stamp);
            return Step::Unchanged;
        }
        if (!loaded.result->has_value()) {
            const std::span<const Diagnostic> diagnostics = loaded.result->diagnostics();
            status_ = Status(std::vector<Diagnostic>(diagnostics.begin(), diagnostics.end()));
            return Step::Failed;
        }
        // The load's Warnings (a missing texture's stand-in) belong in the reimport's report.
        const std::span<const Diagnostic> notes = loaded.result->diagnostics();
        load_notes_.assign(notes.begin(), notes.end());
        pending_.hold(std::move(loaded.result->value()), generation_);
        return Step::Unwrapping;
    }
    if (pending_.state() != PendingImport::State::Ready) return Step::Unwrapping;
    // A sliced agent batch holds the level (MCP_DESIGN 8.3 item 6): applying now would join its undo step.
    if (c.edit_locked() && !mutant_ignore_edit_lock) return Step::Unwrapping;
    if (!pending_.finish()) {
        status_.add({Severity::Blocking, "UI.REIMPORT.UNWRAP", "The lightmap unwrap of " + name_ + " was cancelled; re-import it again.", name_, {}});
        return Step::Failed;
    }
    status_ = c.reimport_model(name_, *pending_.model(), origin_);
    for (Diagnostic& note : load_notes_) status_.add(std::move(note));
    load_notes_.clear();
    if (status_.ok()) {
        const importers::ImportedModel& model = *pending_.model();
        last_reimports()[import_source_id(name_)] = {name_, model.materials, model.part_submesh_materials, status_};
    }
    pending_.discard();
    return status_.ok() ? Step::Applied : Step::Failed;
}

}  // namespace echo::ui
