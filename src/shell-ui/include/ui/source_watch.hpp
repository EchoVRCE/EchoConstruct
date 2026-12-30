#pragma once
// OS change notifications for the files the map's models were imported from (WAVE6 4.2 S0; W6-IMPORT implements
// the watcher). The re-arm key is defined here and is real; the watcher is a stub until W6-IMPORT.
#include <filesystem>
#include <vector>

#include <echo/foundation/primitives.hpp>

namespace echo::ui {

class EditorController;

struct SourceChange { u64 import_source{}; std::filesystem::path file; };

// When the set of ImportSource files may have changed (N5). There is no import-source revision, and the records
// live in controller.cpp, so the key is read from what already bumps: a level closing or opening (the session's
// generation), the document being replaced (open, recover), and every published edit, undo and redo (imports and
// reimports publish their meshes). Comparing two keys is O(1).
struct SourceWatchKey {
    u64 session{};    // EditorSession::generation()
    u64 document{};   // EditorController::document_generation()
    u64 edits{};      // EditorController::edit_revision()
    friend bool operator==(const SourceWatchKey&, const SourceWatchKey&) = default;
};
SourceWatchKey source_watch_key(const EditorController&) noexcept;

// (Re)arms OS change notifications (ReadDirectoryChangesW on a worker, one handle per distinct folder) for every
// ImportSource's file. Called only by tick_source_watch, never per frame by anyone else.
void watch_import_sources(const EditorController&);
std::vector<SourceChange> take_source_changes();      // O(changes). Stub: empty.

}  // namespace echo::ui
