#pragma once
// SCRIPTING_V3 §7.2 (M2): a map's game mode. Stock plays a stock identity as is; Modified is a stock
// identity with rules overrides (the G3b balance edits, shipped as alias rows); Custom is a named mode
// with its own settings, which become parameters on the authored rules graph's instance.
// Stored in the project beside the level as mode.json (write_mode / load_mode).

#include <echo/document-model/game_rules.hpp>
#include <echo/document-model/validate.hpp>
#include <echo/foundation/key_text.hpp>
#include <echo_contracts.hpp>

#include <iosfwd>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::model::mode {

enum class ModeKind : u8 { Stock, Modified, Custom };
std::string_view kind_key(ModeKind) noexcept;     // "stock" / "modified" / "custom"
std::string_view kind_label(ModeKind) noexcept;   // "Stock" / "Modified stock mode" / "Custom mode"

struct ModeSetting {
    std::string key;             // [A-Za-z0-9_]{1,63}: the exposed variable name on the rules graph
    std::string label;           // what the Mode settings table shows
    rules::Kind kind{rules::Kind::Real};
    std::string default_literal;
    std::string value_literal;   // this map's value; empty = the default
    double      min{}, max{};    // min == max: unbounded

    friend bool operator==(const ModeSetting&, const ModeSetting&) = default;
};

struct PartArg {
    std::string name;      // the pattern's param name
    foundation::KeyText literal;   // number; event name or 0x<hash>; "blue"/"orange";
                           // actor "actor:<nodeid 16 hex>"; screen "actor:<nodeid>[|<component>|<element>]"
    friend bool operator==(const PartArg&, const PartArg&) = default;
};

struct ModePart {
    u32                  id{};        // stable within the spec, never reused
    std::string          pattern;     // a patterns.tsv key
    std::vector<PartArg> args;        // sorted by name; absent = the pattern's default
    friend bool operator==(const ModePart&, const ModePart&) = default;
};

// A value the mode's own graph writes, bound on a screen as own:<name> (GM-P3). The name follows
// script::valid_own_name and is hashed only by script::own_value_hash.
struct OwnValue {
    std::string name;
    std::string node_class;   // "R15NetInt" | "R15NetReal"
    friend bool operator==(const OwnValue&, const OwnValue&) = default;
};

// A requirements.tsv row a preset waives on static evidence (design N4): the checklist skips it only while the mode's
// family is `family`, and MODE.WAIVED.UNCHECKED stands until `ingame` is listed in data/modes/ingame_checked.tsv.
struct Waiver {
    std::string requirement, family;
    std::string evidence;   // the U<n> claim that settled it statically
    std::string ingame;     // the IG<n> check in the running game owed for it
    friend bool operator==(const Waiver&, const Waiver&) = default;
};
// A requirement id, one family (not *), a U<n> claim and an IG<n> check: no waiver ships without its check.
bool waiver_complete(const Waiver&) noexcept;

struct ModeSpec {
    std::string              name;                     // "capture_the_disc"; Stock needs none
    ModeKind                 kind{ModeKind::Stock};
    std::string              family{"social"};         // "arena" | "combat" | "social": what the engine classifies
    std::vector<std::string> gametypes;                // manifest list; [0] = the Play default; may hold one novel name
    rules::Edits             rules;                    // Modified: the balance-file overrides
    std::vector<ModeSetting> settings;                 // Custom: the author's settings
    u64                      rules_graph{};            // Custom: the asset of the rules graph the settings feed
    std::string              combat_mode;              // a combat_submodes.tsv key; "" = the map's own (kits)
    std::string              requirements_profile;     // "" = derived: "arena" | "combat[:<submode>]" | "social"; "none" = no checks
    std::string              template_key;             // ui/mode_templates.hpp: a round-ending starter; its settings go into that graph's nodes
    foundation::KeyText      template_built;           // mode_values() when its graph was last built; "" = never built here
    std::string              preset;                   // the gamemodes.tsv key it started from; display only
    std::vector<ModePart>    parts;                    // inserted in this order
    u32                      next_part_id{1};
    u32                      team_size{};              // 0 = not stated; checked only, never exported
    u64                      built_body_hash{};        // graph_body_hash() of the mode graph as Build wrote it; 0 = never / first slice
    std::vector<OwnValue>    own_values;               // declared own values, in the order added
    std::vector<Waiver>      waived;                   // the preset's waivers
    std::optional<bool>      server_rules;             // on a game server: its built-in rules (true) or the map's scripts; empty: not chosen

    friend bool operator==(const ModeSpec&, const ModeSpec&) = default;
};

// A match's player slots, both teams together (the 16 MODE.TEAM_SIZE has always stated). Whether spectators take
// slots from it is not settled (U19), so the teams read reports that as unknown.
inline constexpr u32 kMaxPlayers = 16;
inline constexpr u32 kTeamCount = 2;

// The tier the spec amounts to: Custom with a template, a part or a rules graph; Modified with rule edits.
ModeKind derived_kind(const ModeSpec&) noexcept;

// Refuses MODE.JSON.* (not the format below, unknown kind or family, a malformed setting) and MODE.JSON.PART
// (a part id that is 0, repeated or not below next_part_id, an empty pattern, arg names unsorted or repeated).
// write_mode writes format 1 unless a field after template_built differs from its default, then format 2.
Result<ModeSpec> load_mode(std::string_view json);
void             write_mode(std::ostream& out, const ModeSpec&);

// A project saved before modes: its preset family and gametype, Modified when it carried rule edits.
ModeSpec mode_from_preset(std::string_view family, std::string_view gametype, const rules::Edits& edits);

std::string effective_profile(const ModeSpec&);
StoredMode  stored_mode_of(std::string_view family) noexcept;

// The sub-mode keys of data/modes/combat_submodes.tsv, in file order. Refuses MODE.DATA.SUBMODES when
// the header lacks `submode` or `evidence`; a row without evidence is not offered (no invented rows).
Result<std::vector<std::string>> parse_submode_keys(std::string_view tsv);
std::string submode_label(std::string_view key);   // "capture_point" -> "Capture point"

// The model's own consistency: MODE.NAME, MODE.GAMETYPE, MODE.SETTING.*, MODE.RULES.*, MODE.SUBMODE.*,
// MODE.PART.ID and MODE.TEAM_SIZE.
std::vector<Diagnostic> validate_mode(const ModeSpec&, std::span<const std::string> submodes);

// What the level holds that the mode checks read.
struct ModeFacts {
    bool                             has_rules_graph{};   // a live instance of ModeSpec::rules_graph
    std::span<const ModeRowResult>   rows;                // requirements.tsv rows counted against the level
    std::span<const std::string>     submodes;
    std::span<const std::string>     ingame_checked;      // the IG ids of data/modes/ingame_checked.tsv
};
// validate_mode plus MODE.NO_RULES_GRAPH (Custom without its graph: Blocking when it has settings, which would
// reach no graph, else a Warning, as the stock rules still run) and MODE.REQ.<row id> for each requirement of the chosen combat sub-mode the level
// lacks. Family-wide rows are the validator's (VAL.MODE.*), so they are not repeated here.
// MODE.WAIVED.UNCHECKED (Warning) for each waiver of the mode's family whose IG id ingame_checked lacks.
std::vector<Diagnostic> mode_issues(const ModeSpec&, const ModeFacts&);
// The requirement rows the checklist skips: each waiver's, while the mode's family is the waiver's.
std::vector<std::string> waived_rows(const ModeSpec&);
// The template's values as its graph's nodes take them ("key=literal;..."), stamped into template_built on Build.
// A rules graph whose stamp differs plays the old values: MODE.TEMPLATE.STALE.
std::string template_values(const ModeSpec&);
// template_values() followed by every part with its args; equal to template_values() when there are no parts.
foundation::KeyText mode_values(const ModeSpec&);

struct SettingParam {
    std::string key;
    u64         name_hash{};   // rad_hash(key): the graph's exposed-variable name
    rules::Kind kind{};
    foundation::KeyText literal;   // value, else default
};
struct ModeExport {
    std::vector<std::string>  gametypes;    // manifest order
    rules::Edits              rule_edits;   // the alias rows' overrides; empty for Stock and Custom
    std::vector<SettingParam> params;       // Custom: one per setting, on the rules graph instance
    std::string               submode;      // manifest "submode"; "" = the map's own
    std::string               template_key;    // the mode template; "" = none
    std::vector<SettingParam> template_args;   // its values, set into the template graph's nodes rather than its variables
};
// Refuses on any Blocking validate_mode diagnostic. `family_gametype` is the family's public gametype,
// used when the spec lists none.
Result<ModeExport> export_mode(const ModeSpec&, std::span<const std::string> submodes, std::string_view family_gametype);
// ModeExport::params without validation: what the Rules panel writes onto the rules graph instance.
std::vector<SettingParam> setting_params(const ModeSpec&);

// Must-fail plant: export_mode emits only the first custom setting.
void plant_drop_settings_for_test(bool on);

// Must-fail plant: write_mode leaves out the mode template.
void plant_drop_template_for_test(bool on);

// Must-fail plant: MODE.NO_RULES_GRAPH blocks even with no settings.
void plant_no_rules_graph_always_blocking_for_test(bool on);
// Must-fail plant: write_mode leaves out the parts.
void plant_drop_parts_for_test(bool on);
// Must-fail plant: write_mode leaves out the own values.
void plant_drop_own_values_for_test(bool on);
// Must-fail plant: MODE.TEAM_SIZE checks one team against the match's player slots.
void plant_one_team_cap_for_test(bool on);
// Must-fail plant: write_mode leaves out the waivers.
void plant_drop_waived_for_test(bool on);
// Must-fail plant: mode_issues reads every waiver as checked in game.
void plant_treat_all_checked_for_test(bool on);
// Plants the old save that wrote each non-ASCII byte as '?'; the UTF-8 round-trip check must then FAIL.
void plant_ascii_text_for_test(bool on);

}  // namespace echo::model::mode
