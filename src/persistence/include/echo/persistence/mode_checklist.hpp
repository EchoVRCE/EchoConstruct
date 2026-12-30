#pragma once
// FROMSCRATCH K7 (FROMSCRATCH_PLAN §10.6): the mode checklist the validator reads.
//
// data/modes/requirements.tsv (make_kits) says what a level of a stored mode must hold and which kit
// supplies it; each kit recipe's `root <role> <selector>` lines say how a role is recognised, so a
// role is counted the same way in a stock level and in a level built from scratch.
// data/modes/parent_spawns.tsv lists the spawn ids each parent level gives its children.

#include <echo/document-model/document.hpp>
#include <echo/document-model/kit.hpp>
#include <echo/persistence/kit_closure.hpp>
#include <echo/document-model/validate.hpp>
#include <echo_contracts.hpp>

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace echo::persist {

struct ModeRequirement {
    model::StoredMode mode{model::StoredMode::Unset};
    std::string       objective, id, kind, subject;
    u32               min{};
    Severity          severity{Severity::Blocking};
    std::string       sentence, kit;
};

struct RoleSelector {
    std::string kit, role, selector;   // selector: table:<type> | script-hosts:<asset> | script-targets:<host>:<asset> | actor:<nodeid>
};

struct ModeChecklist {
    std::vector<ModeRequirement>                            rows;
    std::vector<RoleSelector>                               roles;
    std::vector<std::string>                                kit_sources;     // the recipes' source levels
    std::map<std::string, std::vector<u32>, std::less<>>    parent_spawns;   // parent level -> spawn ids it provides
};

// `recipes` pairs a kit key with its recipe text. Refuses MODE.DATA.* with the file and line.
Result<ModeChecklist> parse_mode_checklist(std::string_view requirements_tsv,
                                           std::span<const std::pair<std::string, std::string>> recipes,
                                           std::string_view parent_spawns_tsv);
// <kits_dir>/recipes/*.tsv, <kits_dir>/../modes/requirements.tsv and parent_spawns.tsv.
Result<ModeChecklist> load_mode_checklist(const std::filesystem::path& kits_dir);

// A level's spawn point ids, sorted (the parent_spawns.tsv census).
std::vector<u32> spawn_ids(const model::Document&);
// The parent_spawns.tsv text: one line per (level, spawn_ids) row that has spawn points, by level name.
std::string parent_spawns_text(std::vector<std::pair<std::string, std::vector<u32>>> rows);

// What the validator counts beyond the Document's own tables, fed actor by actor (model::ModeCensus).
// `carried` are the level's carried CR rows (carried_source_rows); a row whose owner left the level is
// ignored. `map_settings_levels` are the levels whose "<name>_map_settings" file counts as combat evidence
// (every stock level a template or kit can have come from); the validated level's own name always counts.
// `checklist` must outlive the census.
std::unique_ptr<model::ModeCensus> mode_census(const ModeChecklist& checklist, std::span<const kits::CarriedSourceRow> carried,
                                               std::span<const std::string> map_settings_levels);
// Must-fail plant: the census keeps waived rows (ValidationContext::waived_rows).
void plant_ignore_waived_for_test(bool on);
// A role the checklist counts for a kit (a `role` row's subject, or the role whose selector a `script` row
// names), the largest minimum any row asks of it, and the actors of a level that fill it, picked by the
// recipe's selectors exactly as the validator counts them.
struct RoleCount {
    std::string             role;
    u32                     min{};
    std::unordered_set<u64> holders;
};
std::vector<RoleCount> counted_roles(const ModeChecklist&, std::string_view kit, const model::Document&,
                                     std::span<const kits::CarriedSourceRow> carried);
// The level's stored mode, else model::inferred_mode over its goals and balance lists.
model::StoredMode level_mode(const model::Document&, std::span<const std::string> map_settings_levels);

}  // namespace echo::persist
