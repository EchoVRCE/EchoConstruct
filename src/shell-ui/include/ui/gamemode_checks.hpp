#pragma once
// F9 G4 (F9_FULL_DESIGN 4.5): the gamemode's checks. part_issues feeds EditorController::mode_checks(), so the
// Validation panel, the Play/Export gate and MCP validate read one list. The dominance check itself is G3's
// requests_gated (ruling condition 1); these checks only consume it. UI-free.
#include <echo/document-model/game_rules.hpp>
#include <echo/distribution/identities.hpp>
#include <echo/document-model/mode_spec.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/graph_starters.hpp>
#include <echo/scripting/published_values.hpp>
#include <echo_contracts.hpp>
#include <ui/gamemode_build.hpp>

#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::ui {
class EditorController;
}

namespace echo::ui::gamemode {

// A graph attached on the level, as the dominance check reads it.
struct HostGraph {
    std::string                  name;
    const script::AuthoredGraph* graph{};
    bool                         mode_graph{};   // the graph rules_graph names
    u64                          asset{};        // the script asset it exports as: a stock writer keeps its own
};

struct PartFacts {
    const script::StarterLibrary* library{};   // null: MODE.PART.* not checked, one Info says why
    const script::GraphStore*     graphs{};    // events heard in any stored graph
    std::optional<std::array<u32, 2>> spawns_per_team;   // blue, orange; nullopt: MODE.SPAWNS.SHORT not checked
    std::string_view              event_roles_tsv;
    std::string_view              mode_load_error;       // why the level's .mode file did not load; empty: it did
    std::string_view              request_family;        // request_family(): what insertion gates; empty: the spec's
    // Computed by the caller, which holds the controller G3's graph_state needs.
    std::optional<GraphState>     graph_state;           // nullopt: MODE.GRAPH.* not checked
    std::span<const HostGraph>    host_graphs;
    const model::Document*        doc{};                 // actor args resolve against it; null: they are not resolved
    // Set: an event arg must be sent by something (a trigger volume, a button, a script, the stock rules), else
    // MODE.PART.EVENT says the part never runs. Null: any graph that names the event counts.
    const script::EventRegistry*  events{};
    // Set: every OnEvent of a host graph must listen to an event the engine can name (a shipped name or one
    // the project keeps), else SCR.EVENT.UNNAMED warns. Null: not checked.
    const script::EventRegistry*  project_events{};
    // The gametypes the game knows (identities.tsv); empty: MODE.GAMETYPE.NOVEL not checked.
    std::span<const dist::Identity>        identities;
    // A host graph that R15NetSet*s one of these, and is none of its writers, gets GM.VALUE.WRITE_RACE (Warning).
    std::span<const script::PublishedValue> published_values;
};

// Findings about a part carry subject "part:<id>"; MODE.NET.UNGATED carries "mode:<graph>" when Build fixes it
// and "graph:<graph>" when it does not. preflight maps the codes to their PreflightFix.
std::vector<Diagnostic> part_issues(const model::mode::ModeSpec&, const PartFacts&);
std::string             part_subject(u32 part_id);
std::optional<u32>      part_of_subject(std::string_view subject);
// A part's event argument as its checks hash it: 0x<hash>, else the hash of the literal text.
std::optional<u64>         part_event_hash(const foundation::KeyText& literal);
// The event literal a MODE.PART.EVENT finding says nothing sends; nullopt for any other finding.
std::optional<std::string> unsent_event_of(const Diagnostic&);

// What wins, in one plain sentence: the starter's and every round-ending part's rule with its values, or the
// stock rules of the family.
std::string win_sentence(const model::mode::ModeSpec&, const model::rules::Edits&, const script::StarterLibrary&);

// data/modes/identities.tsv beside the exe, loaded once; `error` says why it is empty.
struct IdentityTable {
    std::vector<dist::Identity> rows;
    std::string                 error;
};
const IdentityTable& identity_table();
// What the game runs the mode's Play gametype as: "Arena - Private", or the novel sentence; the family's public
// identity when the mode lists none.
std::string runs_as(const model::mode::ModeSpec&, std::span<const dist::Identity>);
// The gametype the mode itself names. Empty: none, or one of another family that a change of the map's family left behind.
std::string own_gametype(const model::mode::ModeSpec&, std::span<const dist::Identity>);
// What Play starts and an export lists first: the map's own gametype, else that of a mode of the maker's own, else the family's.
std::string played_gametype(const EditorController&);

// The remove_part fix: the part leaves the spec as one undo step. The mode graph goes Stale until rebuilt.
Status remove_part(EditorController&, u32 part_id);

namespace detail {
enum class ChecksMutant : u8 { None, GateFamilyFromSpec, LaxUtf8, ModeFileSilent, IgnoreFamily, CallCountsAsGate, FixBuildNoop, FixUnbuildNoop, FixRemoveWrongPart, DisplayArgsRefused,
                               FixGateNoop, UnnamedEventSilent, ModeChecksUncached, AnyNameKnown, ExemptAll };
void         set_checks_mutant(ChecksMutant) noexcept;
ChecksMutant checks_mutant() noexcept;
}  // namespace detail

}  // namespace echo::ui::gamemode
