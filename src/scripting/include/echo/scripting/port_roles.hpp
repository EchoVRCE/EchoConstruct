#pragma once
// GOALFLASH-V3 §4.6: literal ports that name a level light, read from data/scripts/port_roles.tsv. The literal stays
// the Symbol stock writes (the light's engine id, or ~0 for this level); only the editor's view of it changes.
#include <optional>
#include <string_view>
#include <vector>

#include <echo/document-model/document.hpp>
#include <echo/scripting/graph_commands.hpp>

namespace echo::script {

enum class PortRole : u8 { LevelLight, ThisLevel };

inline constexpr u64 kThisLevelBits = ~u64{0};

std::optional<PortRole> port_role(std::string_view node_class, std::string_view port);

// Refuses, by name, a missing or unreadable table and any row whose class or port the catalogue does not have.
std::vector<Diagnostic> check_port_roles(const NodeCatalog&);

// The Symbol literal a level_light port stores for this light: its engine id (the same bytes stock carries).
Literal light_literal(const model::Document&, const model::SceneLight&);
Literal this_level_literal();

const model::SceneLight*              light_by_engine_id(const model::Document&, u64 engine_id);
std::vector<const model::SceneLight*> lights_named(const model::Document&, std::string_view name);

}  // namespace echo::script
