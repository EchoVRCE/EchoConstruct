#pragma once

// The one-time move of the user's small files from %LOCALAPPDATA%\EchoEditor (the editor's old name) to
// EchoConstruct: settings (*.ini, *.ini.bak, which also hold the recent files and the corpus path), Recovery
// autosaves and crash reports. They are copied into EchoConstruct\.migrating, checked byte for byte, then
// renamed into place; the marker is written last, and only then does app_data_root() switch (app_data.hpp).
// The corpus does not move: the copied settings keep its absolute path under EchoEditor. Caches rebuild.
// Nothing in EchoEditor is changed or removed; one README is added there once the move is done.
// A stray EchoConstruct is merged: a file of its own that a copied one would replace is kept beside it
// as <name>.before-migration. Any failure leaves EchoEditor in use, and the next start tries again.

#include <filesystem>
#include <string>
#include <vector>

namespace echo {

enum class AppDataMigrationOutcome { NotNeeded, AlreadyDone, Migrated, Failed };

struct AppDataMigration {
    AppDataMigrationOutcome            outcome = AppDataMigrationOutcome::NotNeeded;
    std::vector<std::filesystem::path> copied;      // relative to EchoEditor
    std::vector<std::filesystem::path> set_aside;   // relative to EchoConstruct
    std::string                        error;       // why it failed
    std::vector<std::string>           notes;       // problems after the switch that do not undo it
    double                             milliseconds = 0;
};

AppDataMigration migrate_app_data(const std::filesystem::path& local_app_data);

// migrate_app_data on %LOCALAPPDATA%; a move or a failure is appended to EchoConstruct\logs\app_data_migration.log.
// Called first thing in wWinMain, before anything resolves app_data_root().
AppDataMigration migrate_app_data_at_startup();

}  // namespace echo
