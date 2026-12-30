#pragma once
// Ruling 2: the three insertion paths (New graph from starter, palette pattern insert, graph.add_pattern) build
// their edit here, so the server gate is part of the edit they commit. The family is the one the Blocking
// MODE.NET.UNGATED check and its "add server gate" fix read.
#include <echo/scripting/event_registry.hpp>
#include <echo/scripting/graph_starters.hpp>
#include <ui/controller.hpp>
#include <ui/evidence_gate.hpp>

#include <functional>
#include <optional>
#include <vector>

#include <span>
#include <string>
#include <string_view>

namespace echo::ui {
class EditorController;
}

namespace echo::ui::gamemode {

// The family whose requests the server gate covers: the mode the level plays (play_preset: the stored mode, else
// a stock copy's source, else the inferred one), never ModeSpec's family, which reads "social" on a level with no
// stored mode.
std::string request_family(const EditorController&);

// instantiate_starter with the gate over the whole new graph.
// A template evidence::template_gate does not offer is refused with its why, before anything is built.
script::Edit gated_starter(const script::StarterLibrary&, const script::NodeCatalog&, std::string_view starter, std::string_view family,
                           std::span<const script::StarterArg> args = {});

// insert_pattern with the gate over the inserted nodes; the gate's ids follow the pattern's in `nodes`.
script::PatternInsert gated_pattern(const script::StarterLibrary&, const script::NodeCatalog&, const script::AuthoredGraph& into,
                                    std::string_view pattern, std::string_view family, std::span<const script::StarterArg> args,
                                    float x, float y);

namespace detail {
enum class InsertMutant : u8 { None, StarterUngated, PatternUngated };
void set_insert_mutant(InsertMutant) noexcept;
}  // namespace detail

}  // namespace echo::ui::gamemode

namespace echo::ui {

// The events the mover starter listens to. Both 0: no graph, the rows only.
struct MoverEvents {
    u64 open_on{};
    u64 close_on{};      // 0 with open_on set: the starter's default (round restart)
    f32 auto_close{};    // seconds after the open; 0 = it stays open
    bool collision_off_while_open{};   // a door; a lift or platform stays solid
};
inline bool drives_mover(const MoverEvents& e) noexcept { return e.open_on != 0 || e.close_on != 0; }

// The Animated mover button and mover.make: make_mover, then, when an event is set, per object the mover starter as a
// new graph mover_<object> attached to the level host, all ONE undo step; a refusal anywhere leaves the level unchanged.
// The graph listens to the picked events directly (every headset hears them, as with the stock tube doors), with no
// server relay, and its door_open flag ignores a repeated open or close. `events` must know both picked events.
// `graphs` receives the new graphs' names.
// `turn` is make_mover's: degrees per axis on the open, and back on the close.
Status make_driven_mover(EditorController&, const script::EventRegistry& events, std::span<const ActorId>,
                         Vec3 offset, f32 duration, const MoverEvents&, std::string label, std::vector<std::string>* graphs = nullptr,
                         Vec3 turn = {});

// An entry node of a mover graph whose exec path reaches the EnablePlatform node that enables the object's open (or
// close) row without passing the other one: an OnEvent's event (a round event, a state entry such as main_loop_enter,
// a level's own), or another entry type with `event` 0. An auto close (open, Delay, close) is no close trigger.
struct MoverTrigger {
    u32              node{};
    u64              event{};
    bool             opens{};
    std::string_view type;   // the node's type, in MoverDriver::body
    std::size_t      listener{};   // which of an OnEvent's events (script::listener_literal's k)
};
// An attached graph with an EnablePlatform node that names the object: what actually runs its platform rows.
struct MoverDriver {
    std::string                                  graph;
    u64                                          asset{};   // its scriptasset (NavTarget::Kind::GraphNode)
    std::shared_ptr<const script::AuthoredGraph> body;
    std::vector<MoverTrigger>                    triggers;   // opens first, then by node id
    // Its open path turns the object's collision off (an EnableCollisionNode with enable 0 runs before the open
    // EnablePlatform) and a node with enable 1 turns it back on: what "Collision off while open" builds.
    bool collision_off_while_open{};
};
// Every driver of `actor`, by graph name. The Inspector's Animated mover card and the agent's `mover` kind read this.
std::vector<MoverDriver> mover_drivers(const model::Document&, const script::GraphStore&, std::string_view map, ActorId actor);
bool is_mover(const model::Actor&);   // it has a moving-platform row (CPlatformCR or CR15PlatformCR), stock or the editor's
// What the object's open row does, read back as make_mover's arguments: the slide (zero for a turn-only mover, whose
// path is kMoverTurnPath), the turn in degrees and the time. nullopt: no readable open row.
struct MoverShape {
    Vec3 start{}, end{};
    Vec3 offset{};
    Vec3 turn{};
    f32  duration{};
};
std::optional<MoverShape> mover_shape(const model::Actor&);
// Points listener `listener` of OnEvent node `node` of graph `graph` at `event`, one undo step; the graph is edited in
// place, never doubled.
Status retarget_mover_trigger(EditorController&, const script::EventRegistry& events, std::string_view graph, u32 node, u64 event,
                              std::string label, std::size_t listener = 0);
// The Open on / Close on picker's filter: `filter` anywhere in the event's label, ignoring case ("Round" finds
// nevt_round_restart), as the Inspector's other pickers match.
bool mover_event_matches(std::string_view label, std::string_view filter);
// Must-fail: the filter compares case, as before AUDITFIX.
inline bool g_mutant_mover_filter_cased = false;
// Must-fail: mover_drivers reads only the first event of an OnEvent, as before AUDITFIX.
inline bool g_mutant_mover_first_event_only = false;
// Must-fail: mover_drivers sees no graph, as before DOOR-EVENTS-UI (the card showed None for a driven door).
inline bool g_mutant_mover_drivers_none = false;
// Must-fail: mover_drivers never reads the collision toggles, so an existing door reads as solid while open.
inline bool g_mutant_mover_collision_unread = false;

// Set by the VAL.MOVER.UNDRIVEN fix (Drive with events...): the Inspector's Animated mover section of this object
// scrolls into view with its Open on picker focused, then clears it.
inline std::optional<ActorId> g_mover_drive_request;
// Must-fail: the mover graph is left out (the rows only), as before BSMOVER.
inline bool g_mutant_mover_rows_only = false;
inline bool g_mutant_mover_static_collision = false;   // every starter's open keeps the object's collision on, as before DOOR-COLLISION-3
inline bool g_mutant_mover_passable_default = false;   // mover.make without collision_off_while_open turns it on
// Must-fail: the mover graph listens to self-minted "<graph>_open"/"_close" relays that nothing sends, as before MOVER-EVENTS.
inline bool g_mutant_mover_listens_relay = false;
// Inspector selftest probes: Animated mover section draws, and a must-fail that allocates in it every frame.
inline u32  g_mover_section_draws = 0;
inline bool g_mutant_mover_section_allocates = false;
// Must-fail (MOVECARD-1): the Movement section claims no row, so the mover's raw Moving platform cards draw beside it.
inline bool g_mutant_movement_claims_nothing = false;
// Test fault: the Nth add_driver_graph call from now fails after its graph is stored, before the attach.
inline int  g_fault_add_driver_graph_call = 0;

}  // namespace echo::ui

namespace echo::ui::detail {
// One starter instance as a new graph mover_<object>[_n] attached to the level host: two commands, in the caller's BatchScope.
Result<std::string> add_driver_graph(EditorController&, const script::StarterLibrary&, const script::NodeCatalog&,
                                     std::string_view starter, const model::Actor& object,
                                     std::span<const script::StarterArg> args, std::string_view label);
// add_driver_graph's second half: `body` stored as the object's next mover graph and attached to the level host.
Result<std::string> store_driver_graph(EditorController&, const model::Actor& object, script::AuthoredGraph body, std::string_view label);
// `body` stored as `base` (or base_2, ...) and attached to the level host, else to `fallback_host`: two commands, in the
// caller's BatchScope.
Result<std::string> store_level_graph(EditorController&, std::string_view base, ActorId fallback_host, script::AuthoredGraph body,
                                      std::string_view label);
// The name add_driver_graph gives the object's next graph, past `taken` too (a dry run's plan).
std::string free_mover_graph_name(const script::GraphStore&, const model::Actor&, std::span<const std::string> taken);
}  // namespace echo::ui::detail
