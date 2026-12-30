#pragma once

#include <string>
#include <string_view>

namespace echo::ui {

class EditorController;

// Agent keys (MCP_DESIGN 8.5) live in the agent layer above this one. It installs these hooks so a save, autosave, open
// and crash recovery carry the keys in `<project>.agentkeys.json`. Without them the sidecar is left untouched.
struct AgentKeysSidecar {
    std::string (*text)(const EditorController&) = nullptr;               // empty: no live keys
    void (*restore)(EditorController&, std::string_view text) = nullptr;  // after the document is replaced
};
void install_agent_keys_sidecar(AgentKeysSidecar);

}  // namespace echo::ui
