#pragma once
// F9 G2 (F9_FULL_DESIGN 4.2, 5.2): gamemode presets. A preset is our own recipe (data/modes/gamemodes.tsv): a family,
// a base starter, parts, rule values and the objects it needs. Real values (requests, events, submodes) are never
// copied into the TSV as truth: every `cite event` is resolved against the user's event_roles.tsv, over ALL rows
// carrying that name or hash, and every `cite node` against the node catalogue. UI-free: the Gamemode page and the
// MCP layer call this.
#include <echo/document-model/mode_spec.hpp>
#include <echo/document-model/validate.hpp>
#include <echo/scripting/graph_starters.hpp>
#include <echo/scripting/proof_ledger.hpp>
#include <echo_contracts.hpp>
#include <ui/mode_templates.hpp>

#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace echo::ui {
class EditorController;
}

namespace echo::ui::gamemode {

struct PresetNeed { std::string kind; u32 min{}; std::string sentence; };   // kind: a requirements.tsv row id

struct PresetCite {
    std::string event;     // an event name or 0x<hash>
    std::string row_key;   // "<table>/<subject>" of an event_roles.tsv row, e.g. "request/arena"
    u64         hash{};
};

struct Preset {
    std::string key, family, submode, starter, title, sentence;   // submode and starter: "" for none; family * = any (an empty Custom preset)
    std::optional<model::mode::ModeKind>             kind;        // `kind` row: set explicitly, never derived (custom_empty)
    std::vector<std::pair<std::string, std::string>> rules;       // exact rules key -> JSON literal
    std::vector<model::mode::ModePart>               parts;       // ids 1..n
    std::vector<PresetNeed>                          needs;
    std::vector<std::string>                         notes;
    std::vector<PresetCite>                          event_cites;
    std::vector<std::string>                         node_cites;  // node types
    std::vector<model::mode::Waiver>                 waivers;     // `waive` rows (design N4)
    bool                                             button{};    // `button` row: its events are a button's presses, not zones
};

struct Presets {
    std::vector<Preset> rows;
    const Preset* find(std::string_view key) const noexcept;
};

// Refuses GM.PRESET.* (each names the line): unknown family/submode/starter/pattern; a pattern not offered on the
// family (patterns_for); a rule key not in the family's rules file; an event or request the starter or a part sends
// with no `cite event` row; a `cite event` no event_roles.tsv row carries under that row key; a `cite node` naming a
// type absent from the catalogue; a starter that ends the round on its own timer beside a round-length rule or
// clock_text (GM.PRESET.CLOCK: the stock clock and round length would disagree with the real round end); a malformed
// line; duplicate keys; a `waive` row (GM.PRESET.WAIVE, design N4) without its requirement id, its U<n> claim, its
// IG<n> check in the game, or on a preset of family *.
Result<Presets> load_presets(std::string_view tsv, const script::StarterLibrary&, const script::NodeCatalog&,
                             std::span<const std::string> submodes, std::string_view event_roles_tsv);

// data/modes/gamemodes.tsv loaded against the editor's starters, catalogue, combat submodes and event roles, once per
// process; nullptr (with `error`) when any of them is missing or the file is refused.
const Presets* mode_presets(std::string* error = nullptr);

// G7 intents (data/modes/intents.tsv): what the author wants to make, and per family the presets that make it or why
// none does.
struct IntentOffer {
    std::string family;
    std::string preset;   // "" when the family cannot make it
    std::string reason;   // why not, when preset is ""
};
struct Intent {
    std::string              key, title, sentence;
    std::vector<IntentOffer> offers;
};
struct Intents {
    std::vector<Intent> rows;
    const Intent* find(std::string_view key) const noexcept;
};

// Refuses GM.INTENT.LINE (bad columns, an offer before its intent, a '-' offer with no reason, a family not arena,
// combat or social), GM.INTENT.PRESET (an unknown preset; an empty preset offered outside the `custom` intent) and
// GM.INTENT.FAMILY (the preset is of another family).
Result<Intents> load_intents(std::string_view tsv, const Presets&);
// data/modes/intents.tsv beside gamemodes.tsv, loaded once against mode_presets(); nullptr (with `error`) when refused.
const Intents* mode_intents(std::string* error = nullptr);
// The first preset the intent offers on `family`; refuses GM.INTENT.UNKNOWN and E_INTENT_UNAVAILABLE with the reason.
Result<const Preset*> intent_preset(const Intents&, const Presets&, std::string_view intent, std::string_view family);

// Tier of what Build would generate: the worst pattern_status over the starter and every part's pattern, plus the
// server gate's two node types when the preset sends a family request; gaps concatenated, the sentence naming each
// gap's node type. A preset with no logic is Proven with a tuning-only sentence: nothing is generated.
script::PatternStatus preset_status(const Preset&, const script::StarterLibrary&, const script::NodeCatalog&,
                                    const script::ProofLedger&);

// What the level still lacks for the preset: each need whose requirements.tsv row has fewer than its minimum, then
// one entry per argument of `parts` (the mode's parts, picks included) left unset that has no default (a page pick:
// an event, a screen).
std::vector<std::string> preset_missing(const Preset&, std::span<const model::ModeRowResult> rows,
                                        std::span<const model::mode::ModePart> parts, const script::StarterLibrary&);

// `current` with the preset applied: its starter through mode_from_template (settings kept when the mode already rides
// it), its parts, its rule values, its submode, `preset` = key, the name kept or the preset's. The rule keys the
// previous preset set go back to stock first. rules_graph is kept, so a rebuild reuses the mode graph. Refuses
// GM.PRESET.UNKNOWN and GM.PRESET.FAMILY.
Result<ModeFromTemplate> mode_from_preset(const model::mode::ModeSpec& current, const model::rules::Edits& current_rules,
                                          const Presets&, const script::StarterLibrary&, std::string_view key);

// ONE undo step: mode_from_preset on the controller's mode, then G3's plan and Build in the same step. When a part
// still needs a pick (GM.BUILD.ARG) or the preset has no logic (GM.BUILD.EMPTY), the mode alone is set and Build
// waits for the picks; a mode graph built for the previous mode is detached in that step, so its logic stops.
// Any other plan refusal refuses the preset.
Status apply_preset(EditorController&, const Presets&, const script::StarterLibrary&, const script::NodeCatalog&,
                    std::string_view key, bool discard_edits = false, bool replace_own = false);

// The IG ids ticked after an in-game run (data/modes/ingame_checked.tsv beside gamemodes.tsv, the first
// column of each non-# line), read once per process; empty when the file is missing.
std::span<const std::string> ingame_checked();
namespace detail {
enum class PresetMutant : u8 { None, SkipCites, SkipNodeCite, TierIgnoresGate, KeepGraph, SkipClockCheck, NoFamilyGametype, NoFamilyCheck, UseDerivedKind,
                                AllowAnyRequest, AcceptAnyWaive };
void set_preset_mutant(PresetMutant) noexcept;
}  // namespace detail

}  // namespace echo::ui::gamemode
