#pragma once
// What a stock screen button does (SCREENUI S1-b). A stock script reacts to a button through a listener
// on one of the element's StateControl states (button_clicked, button_press, button_hover, button_idle),
// gated by a delegate node's `shouldexecute` accessor that compares UIBehaviorElementNameExpression's
// output with the element's name. That name is a 64-bit constant inside the accessor, so a button's
// branches are found by name, and a copy of the script answers another element once the immediates
// naming the donor are rewritten.
#include <echo/document-model/document.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/scripting/flow_facts.hpp>
#include <echo/scripting/lift_facts.hpp>
#include <echo/scripting/script_module.hpp>

#include <filesystem>
#include <functional>
#include <unordered_map>
#include <span>
#include <string_view>
#include <vector>

namespace echo::script {

inline constexpr u64 kButtonIdle    = 0x3a9c078ecfc8d37full;
inline constexpr u64 kButtonHover   = 0x4eca5fac2dd19916ull;
inline constexpr u64 kButtonPress   = 0x4eca5fb430c28f17ull;
inline constexpr u64 kButtonClicked = 0xa705828a98126216ull;

// "pressed", "clicked", "hovered", "idle", or empty for a state that is not a button state.
std::string_view button_state_name(u64 state) noexcept;

struct ButtonBranch {
    u64 asset{};
    u64 listener{};   // the node the state change starts
    u64 gate{};       // the delegate node whose shouldexecute names the element
    u64 state{};
};

// The element names `gate`'s shouldexecute accessor compares against: every imm64 its body loads.
std::vector<u64> gate_element_names(const ScriptModule&, u64 gate);

// Every listener of `flow` on a button state whose gate names `element`, in listener order.
std::vector<ButtonBranch> button_branches(const ScriptModule&, const FlowFacts& flow, u64 element);

// The branches of every stock script in `assets` that answer `element`. A script whose DLL holds the
// name in no immediate is skipped without a lift; one the corpus lacks is skipped too.
Result<std::vector<ButtonBranch>> stock_button_branches(const std::filesystem::path& corpus,
                                                        std::span<const u64> assets, u64 element);

// A copy of `dll` whose every immediate naming `from` names `to`, so the copy's branches answer the
// element `to` exactly as the stock ones answer `from`. Refuses SCR.BUTTON.NO_NAME (no immediate names
// `from`) and SCR.BUTTON.UNPLACED (`from` also sits outside an immediate, where it cannot be rewritten).
Result<std::vector<u8>> retarget_button_element(std::vector<u8> dll, u64 from, u64 to);

// The name a muted gate compares against: no element of any stock canvas has it.
inline constexpr u64 kMutedButton = 0x6d75746564627574ull;   // "tubdetum"

// The names a copy's unheard events are renamed to: no event of any stock script has one. Each event gets its own,
// because a step's exits are told apart by the names of the events they stand for.
std::string muted_event_name(std::size_t index);
// The spelling of a muted event's hash; null for any other event.
const char* find_muted_event(u64 event);

struct RemovedEvent {
    u64         event{};
    std::string effect;   // what its ungated listener runs (ungated_listener_effect)
};

struct ButtonScriptCopy {
    std::vector<u8>           dll;
    std::size_t               muted{};          // gate immediates renamed kMutedButton
    std::vector<u64>          ungated_events;   // events of listeners no gate holds back that the copy still runs
    std::vector<RemovedEvent> removed_events;   // events the copy stops hearing, renamed muted_event_name
};

// The script a button copied onto a screen ships ("Same as donor"): the module's DLL with every immediate naming
// `from` renamed `to` (retarget_button_element), and every other name a shouldexecute gate compares against renamed
// kMutedButton inside that gate's accessor, so the copy answers the new element only. A name outside the gates (an
// EnableUIBehavior port naming another element) stays, so the copied branches act on what the donor's act on.
// Refuses as retarget_button_element does.
// A listener no gate holds back runs in the donor and in the copy alike. It stays in the copy when
// ungated_listener_effect finds nothing two instances would show twice; otherwise the copy stops hearing its event
// (every immediate of it renamed muted_event_name), so the effect runs once, from the donor. Refuses
// SCR.BUTTON.UNGATED_EFFECT when a button branch hears that event too or its name sits outside an instruction, and
// SCR.BUTTON.UNGATED_UNREAD when next_node cannot be lifted.
Result<ButtonScriptCopy> button_script_copy(const ScriptModule&, u64 from, u64 to);

// Empty when every node the listener starting at `start` reaches only reads or writes the script's own variables
// or sets a UI state to a fixed value (ShowUI, EnableUIBehavior, RefreshTextAnchor, a tooltip clear); otherwise
// what it runs that is not, such as a sound, an event send, a function call or a node the lift cannot read.
std::string ungated_listener_effect(const FlowNodes&, std::span<const LiftedExitEntry> exits, u64 start);

// The module's DLL with `element` renamed kMutedButton in every shouldexecute gate comparing against it, so no state
// of that button (idle, hover, press, click) runs anything. Refuses SCR.BUTTON.NO_NAME when no gate names it.
Result<std::vector<u8>> mute_button(const ScriptModule&, u64 element);

struct ShippedScript;

// One script a copied button ships beside the level's own.
struct ButtonCopyScript {
    u64              element{};        // the copy
    u64              donor{};          // the element it copies
    u64              source_asset{};   // the donor's script, as the level's rows name it
    u64              asset{};          // map_scoped(map, "button/<element hex>/<source hex>")
    std::vector<u8>  dll;
    std::vector<u64> ungated_events;
    u64              donor_canvas{};    // the stock canvas whose screens the source script's rows bind
    std::vector<u64> screen_canvases;   // the canvases the answered element is on; their screens run the copy
};

// Every script the document's button copies ship ("Same as donor"): for each canvas add with `button` set, each
// script of the level answering the donor's element, as button_script_copy. When the export already patches that
// script (`shipped`, by source asset), the copy's renames go onto the patched bytes so both reach the copy. A donor
// no script answers ships nothing. An added button's own panel action and Make unique are applied here, to its copy
// (apply_button_actions skips added elements). Refuses SCR.BUTTON.DONOR (the donor canvas is not in the corpus),
// SCR.BUTTON.REPLACE, and as copies with a Redirect or button_script_copy do.
Result<std::vector<ButtonCopyScript>> button_copy_scripts(const model::Document&, const std::filesystem::path& corpus,
                                                          std::string_view map_name, std::span<const ShippedScript> shipped);

// What each button panel action (a kButtonActionPath canvas edit) ships. Redirect: a copy of the button's scripts
// answering it alone, with the chosen name renamed. Replace: a copy of the other element's scripts answering this
// button; that element's own scripts keep answering it. All three, Disable included, mute the button in its own
// scripts, which ship patched: in place when `shipped` carries them, else appended under map_scoped(map,
// "muted/<source>"). Returns the copies, which add_button_copy_rows runs. Refuses CANVAS.ACTION.RECORD,
// SCR.BUTTON.REDIRECT (the renamed name is not held only in instructions), SCR.BUTTON.REPLACE (no script answers the
// other element) and as button_script_copy does.
Result<std::vector<ButtonCopyScript>> apply_button_actions(const model::Document&, const std::filesystem::path& corpus,
                                                           std::string_view map_name, std::vector<ShippedScript>& shipped);

// The events the script's R15UIPage2ElementSendEvent nodes send, ascending: what a Redirect can point away from.
std::vector<u64> button_sent_events(const ScriptModule&);

// For every CScriptCR row running a copy's source (by the asset the row names now: `renamed` maps a source the
// export re-pointed to its shipped asset), a row running the copy: the same fields, its own instance name and the
// next free slot. A row binding a screen of the donor canvas (as its host or in its actordata) is bound instead to
// each screen of the copy's canvases that it does not bind already: hosted there when the donor screen hosted it,
// and with the donor screens it names re-pointed. `screens_showing(canvas)` is the nodeids of the actors showing
// that canvas or a copy of it. A row binding no donor screen gets its copy beside it unchanged. Returns the rows added.
std::size_t add_button_copy_rows(model::Document&, std::span<const ButtonCopyScript>, const std::unordered_map<u64, u64>& renamed,
                                 const std::function<std::vector<u64>(u64 canvas)>& screens_showing);

}  // namespace echo::script
