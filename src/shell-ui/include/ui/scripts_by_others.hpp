#pragma once
// Scripts in the open map that somebody else wrote, and changes somebody else made to the game's own scripts. They run in
// the player's game, so nothing is built, played or exported until the user allowed them once. What counts as somebody
// else's: echo/foundation/outside_name.hpp.
#include <map>
#include <span>
#include <string>

#include <echo/persistence/project.hpp>

namespace echo::script { class GraphStore; }

namespace echo::ui {

class EditorSession;

// The sha256 this computer knows a script by; empty when it cannot be made, which no list holds.
std::string script_id(const persist::ScriptGraphText&);
// The same for each game script the map changes, by its asset: covers every changed value and step.
std::map<u64, std::string> game_script_ids(const model::Document&);

// Saved by this editor from now on known as the user's own. Marked ones are left out.
void note_own_scripts(const script::GraphStore&, std::span<const persist::ScriptGraphText>);
void note_own_game_scripts(const script::GraphStore&, const model::Document&);

// Marks the changed game scripts this computer has no record of.
void mark_game_scripts_by_others(script::GraphStore&, const model::Document&);
// `graph` was made from the changed game script `asset`: it is somebody else's when those changes are.
void mark_own_copy(script::GraphStore&, u64 asset, const std::string& graph);

// Of the scripts the editor holds as steps: cheap enough for every frame. The others below also read the compiled scripts
// an opened .kfclvl brought along, and compare them with the game's on this computer each time.
bool scripts_wait_for_the_user(const EditorSession&);
// "This map has 3 scripts by somebody else. ..."; empty when none wait.
std::string scripts_by_others_text(const EditorSession&);
// What opening says about them, empty when there is nothing.
std::string opened_scripts_text(const EditorSession&);
// Refuses Play and Export for whoever cannot ask the user, such as the assistant.
Status refuse_scripts_by_others(const EditorSession&);
// The user said yes: for the scripts as they came and as they are now, on this computer.
void allow_scripts_by_others(const EditorSession&);

}  // namespace echo::ui
