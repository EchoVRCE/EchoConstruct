#pragma once
// Journaled level settings (FROMSCRATCH_PLAN §4.1; LS0 builds them; FS_SEAMS1.md §3).
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <echo/persistence/project.hpp>
#include <echo_contracts.hpp>

namespace echo::persist {

// The level's settings as the shell shows them (FS_SEAMS1.md §3).
// - map_name is the EXPORT name (Session::map_name today: Export's rename and re-key; empty = the
//   default). It is model::Document::export_name, set only by author_set_map_name. It is NOT identity
//   and NEVER goes through set_level_name, which would re-mint identity.self mid-history (audit R4).
// - parent_level is identity: it travels through set_parent_token and ProjectSettings.
// - everything else is model::LevelFacts on the Document.
// A template key or stock sha (the plan's `preset`) is display data the shell keeps beside the project:
// it is not here and not undoable.
struct LevelSettings {
    std::string       map_name;       // empty: ProjectSettings::level_name
    std::string       parent_level;   // empty: a root gamespace
    model::LevelFacts facts;
};
// The export name as ONE journaled edit (its own kind, registered by journal_level.cpp; LS0 builds it).
// "" restores the default. Never touches identity.
Result<AuthoredCommand> author_set_map_name(std::string next, std::string previous, std::string label);
// The facts as ONE journaled edit (kind registered by journal_level.cpp). K3/K5/K9 call this inside their
// compounds to set the mode, the parent's facts or append a KitInstance.
Result<AuthoredCommand> author_set_level_facts(const model::LevelFacts& next, const model::LevelFacts& previous,
                                               std::string label);
// Export name, parent and facts as ONE compound edit: author_set_map_name (if changed) + the
// set_parent_token step (if changed) + author_set_level_facts. The Session's set_map_name /
// set_rules_preset / set_parent_level / set_engine_limits become wrappers over it (LS0).
Result<AuthoredCommand> author_set_level_settings(const LevelSettings& next, const LevelSettings& previous,
                                                  std::string label);
// "arena" | "combat" | "social" | "" (Unset): the rules-preset spelling the shell already uses.
std::string_view level_mode_token(model::StoredMode) noexcept;
// The first schema whose snapshot holds the level facts and the export name; an older project keeps
// them in sidecars beside it, which the shell folds in once at open.
inline constexpr SchemaVersion kFirstSchemaWithLevelFacts{3, 1};
bool level_facts_saved(const std::filesystem::path& project);
// The inverse; nullopt for a token that names no mode.
std::optional<model::StoredMode> level_mode_of(std::string_view token) noexcept;
// The parent level (empty optional: a root gamespace) that journal entries leave behind when applied, or
// when undone; nullopt when they hold no parent step. ProjectSettings::parent_level_name is derived from
// the applied commands through this, never written beside them.
std::optional<std::optional<std::string>> parent_level_after(std::span<const JournaledCommand> entries, bool undone);

}  // namespace echo::persist
