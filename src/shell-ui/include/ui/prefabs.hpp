#pragma once
// PREFABS (PREFABS_DESIGN_v2 §6, frozen contract): per-object recipes from data/templates/prefabs/prefabs.tsv that
// make an object the user placed or imported a door, a platform or a movable object. Kits stay mode-level bundles.
#include <echo/scripting/event_registry.hpp>
#include <echo/scripting/graph_starters.hpp>
#include <ui/door_opening.hpp>

#include <filesystem>
#include <iosfwd>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace echo::ui {
class EditorController;

enum class PrefabStepKind : u8 { Movable, MoverRows, Graph };
enum class PrefabArgType  : u8 { Real, Vec3, Event, Bool };
enum class PrefabSink     : u8 { RowsOffset, RowsDuration, GraphParam, RowsTurn /*degrees per axis, make_mover's turn*/ };
struct PrefabArg {
    std::string name, label, tip, starter_param /*GraphParam only*/, fallback /*default text, never empty*/;
    PrefabArgType type{}; PrefabSink sink{}; std::optional<double> minimum;
    std::optional<u64> fallback_event;   // an Event default held as its hash (`fallback` is then empty); only the file and agent spell it
};
struct Prefab {
    std::string key, title, sentence, starter /*empty: no graph step*/;
    std::vector<PrefabStepKind> steps; std::vector<PrefabArg> args;
};
struct PrefabLibrary {
    std::vector<Prefab> prefabs; std::vector<std::string> problems;
    const Prefab* find(std::string_view key) const noexcept;
};
Result<PrefabLibrary> parse_prefabs(std::string_view text, const script::StarterLibrary&);
Result<PrefabLibrary> load_prefabs(const std::filesystem::path&, const script::StarterLibrary&);
const PrefabLibrary*  prefab_library(std::string* why);

// Saved prefabs: a project's sit beside its file (<project>.prefabs.tsv), the user's in %APPDATA%\EchoConstruct\prefabs
// (ECHO_PREFAB_LIBRARY overrides), both in prefabs.tsv's form. Empty when there is no such place (an unsaved project).
enum class PrefabScope : u8 { Project, User };
std::filesystem::path prefab_file(const EditorController&, PrefabScope);
// The built-in prefabs, then the user's saved ones, then the project's; a saved key the list already holds is dropped
// with a problem. Rebuilt when the project or a saved file changes; null when the built-in list did not load.
const PrefabLibrary* prefabs_for(const EditorController&, std::string* why);
// The object as a prefab named `title`: the steps of the library prefab it was made with, every arg's default the
// object's own value (its open offset and time, its driver graph's events and switches).
Result<Prefab> prefab_from_object(EditorController&, const PrefabLibrary&, ActorId, std::string_view title);
// Appends the prefab to its scope's file; a key already there is refused (UI.PREFAB.EXISTS) unless `replace`.
Result<std::filesystem::path> save_prefab(const EditorController&, const Prefab&, PrefabScope, bool replace);
void write_prefab_rows(std::ostream&, const Prefab&);

struct PrefabValue { std::string name; std::variant<double, Vec3, u64 /*event, never 0*/, bool> v; };
std::optional<u64>          parse_event_arg(std::string_view, const script::EventRegistry&);
Result<PrefabValue>         parse_prefab_value(const PrefabArg&, std::string_view text, const script::EventRegistry&);

enum class PrefabRefusal : u8 { None, NoLevel, Gone, NotAModel, NotMovable, Parented, BakedStatic, StockPlatform,
                                AlreadyDriven, NoHost };
PrefabRefusal    prefab_target_check(EditorController&, const script::EventRegistry&, const Prefab&, ActorId);
std::string_view prefab_refusal_code(PrefabRefusal) noexcept;
std::string      prefab_refusal_text(EditorController&, const Prefab&, ActorId, PrefabRefusal);

struct PrefabPlanRow { ActorId object; Vec3 offset; f32 duration{}; std::vector<PrefabValue> graph_args; std::string graph; Vec3 turn{}; };
// `notices`: the Infos the steps raised (a parented part moved to the top first, UI.MOVER.PARENTED), for the toast.
struct PrefabApplied { std::vector<ActorId> objects; std::vector<std::string> graphs; std::vector<PrefabPlanRow> plan; std::vector<Diagnostic> notices; };
// ONE undo step; any refusal leaves document, graph store and history unchanged; dry_run writes nothing.
Result<PrefabApplied> apply_prefab(EditorController&, const script::EventRegistry&, const Prefab&, std::span<const ActorId>,
                                   std::span<const PrefabValue> given, bool dry_run, std::string label);

// Add > Sliding door: a gate standing on `at` with a door in it that slides up into the gate as `opening` says: 10
// seconds after the round start if nothing else is asked. ONE undo step. Answers {gate, door}.
Result<std::vector<ActorId>> add_sliding_door(EditorController&, const script::EventRegistry&, const Trs& at,
                                              const DoorOpening& = {.opens = DoorOpens::RoundStart});

inline bool g_mutant_prefab_sink_unchecked  = false;  // A: loader skips the graph.<p> param/type check
inline bool g_mutant_prefab_second_driver   = false;  // B: target check skips AlreadyDriven
inline bool g_mutant_prefab_rows_default    = false;  // B: rows args ignore the object's own rows
inline bool g_mutant_prefab_menu_allocates  = false;  // C: make_into_rows rebuilds every frame
inline bool g_mutant_prefab_saved_defaults  = false;  // D: a saved prefab keeps the library's defaults, not the object's values
inline bool g_mutant_prefab_card_everywhere = false;  // C: the Animated mover section's applies returns true (S1 must-fail)
}  // namespace echo::ui
