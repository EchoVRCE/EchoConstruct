#pragma once
// The level facts a kit insertion writes (FROMSCRATCH_PLAN §10.5, §10.8; FS_SEAMS1.md §11).
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <echo/document-model/kit.hpp>
#include <echo/persistence/level_settings.hpp>
#include <echo/persistence/project.hpp>
#include <echo_contracts.hpp>

namespace echo::persist {

// What the insertion already settled before its level facts are written.
struct KitFactsRequest {
    // The mode the level has after the insertion: the kit's own when the entry matrix gives the level the
    // kit's mode, else the level's stored or inferred mode, written down so later pieces cannot flip it.
    model::StoredMode  settled_mode{model::StoredMode::Unset};
    model::KitInstance instance;          // appended to LevelFacts::kits
    std::string_view   current_parent;    // ProjectSettings::parent_level_name; "" = a root gamespace
    std::string_view   map_name;          // the level's name, the export name while Document::export_name is empty
};

struct KitFacts {
    AuthoredCommand         cmd;      // ONE compound step: export name, parent, facts (author_set_level_settings)
    LevelSettings           next;     // the settings the level holds once cmd is applied
    std::vector<Diagnostic> notes;    // Info/Warning lines for the insertion's report
};

// The kit's level facts as one step of the insertion compound, so one undo restores mode, parent, export
// name, kit list and the members (balance owners included) together. Every fact comes from the kit's data
// and the level's stored facts, never from a level name:
// - mode: request.settled_mode; the KitInstance is appended.
// - parent: Kit::parent, applied when the level takes the kit's mode (Kit::mode != Any and settled_mode is
//   the kit's mode); the level keeps its parent otherwise.
// - rules source: Kit::rules_source names the level whose "<rules_source>_map_settings" one of the kit's
//   balance owners lists. That owner travels as a member, and the export ships the listed file under the
//   map's own "<map>_map_settings", re-listed and registered (ui::export_rules), so the list is the fact.
// - name: a kit with required_level_name needs exactly that name. A payload kit doesn't: the map file's sub-mode
//   (ui::combat_submode) makes the game play payload under any name.
// Refusals: KIT.FACTS.PARENT_STALE (current_parent is not the level's parent token), KIT.FACTS.RULES_SOURCE,
// KIT.FACTS.GAMETYPE (the kit's data contradicts itself or the engine).
Result<KitFacts> kit_level_facts_step(const model::Document& target, const kits::Kit&, const KitFactsRequest&,
                                      std::string label);

}  // namespace echo::persist
