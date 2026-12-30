#pragma once

// EV1 pickers and the event cross-reference panel over the editor's one EventRegistry (SCRIPTING_V3 §9).
// The host rebuilds editor_event_registry() when the document, the graphs or the map name change.

#include <functional>
#include <vector>

#include <echo/scripting/event_registry.hpp>
#include <ui/inspect.hpp>

namespace echo::ui {

class EditorSession;

script::EventRegistry& editor_event_registry();

// The plain name every picker shows (symbol_choices.hpp): an event with no known name never reads as its hash.
const std::string& event_label(const script::EventRef&);

// FieldSpec hooks for Widget::Event: `source` (filter = EventSourceKind bit mask) and `mint` ("New event...").
void event_symbols(const inspect::Scope&, u32 filter, std::vector<inspect::SymbolItem>& out);
// Mints "<map>/<name>" and adds it to the bound session's project; 0 with `refusal` set when either refuses.
u64  mint_event(const inspect::Scope&, std::string_view name, std::string& refusal);
// mint_event's work on an explicit session and registry (the agent's event.mint): "<event_mint_map>/<name>", kept
// in the session's project.
u64  mint_project_event(EditorSession&, script::EventRegistry&, std::string_view name, std::string& refusal);
// The map every project event is minted under (New event, the inspector, the agent, Goal flash's relays): the name
// the level exports as. The registry's own map is the Document's map name, empty until one is set.
std::string event_mint_map(const EditorSession&, const script::EventRegistry&);
// `base`, else base_2, base_3, ...: the first name mint_event would accept on the current map.
std::string free_event_name(std::string_view base);
// The session whose project keeps every event mint_event mints. The host binds it once at startup; with none
// bound, mint_event refuses.
void bind_event_mints(EditorSession*);
// For must-fail mutants only. DropFromProject: a mint succeeds but never reaches the project (the event is lost
// on save). FixedDefault: free_event_name returns its base even when taken. RegistryMap: event_mint_map returns the
// registry's map (the empty one a fresh stock level refuses).
enum class EventMintMutant { None, DropFromProject, FixedDefault, RegistryMap };
void set_event_mint_mutant(EventMintMutant);

struct EventXrefState {
    char             search[128]{};
    u64              selected{};
    std::vector<u32> rows;   // the registry rows the search keeps, refilled each frame without allocating
};
void draw_event_xref(const script::EventRegistry&, EventXrefState&, const std::function<void(const inspect::NavTarget&)>& go_to);

}  // namespace echo::ui
