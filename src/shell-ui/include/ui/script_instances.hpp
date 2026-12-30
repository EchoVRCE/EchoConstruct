#pragma once
// Script instances on their host actors (SCRIPTING_V3 §5.2): each CScriptCR row read as a card of named,
// typed parameters, and the edits a card makes, each ONE undo entry through write_nested and
// author_replace_component. Lives in shell-ui because it needs both persistence (the writers) and the S2
// schema in scripting, and layers.txt gives neither of those modules the other.

#include <echo/persistence/project.hpp>
#include <echo/scripting/script_schema.hpp>

#include <array>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace echo::script {

// The twelve per-row variable tables of a CScriptCR record, in record order.
enum class ScriptTable : u8 {
    Real, Real2, Real3, Real4, Int, Symbol, SoundSymbol, Flag, String, Actor, Connection, AssetElement,
};
inline constexpr std::size_t kScriptTableCount = 12;
std::string_view script_table_name(ScriptTable) noexcept;   // "realdata", ...

struct ActorRefValue     { u64 actor_name{}; u32 actor_type{}; friend bool operator==(const ActorRefValue&, const ActorRefValue&) = default; };
struct ConnectionValue   { u64 node_name{};  u32 node_type{};  friend bool operator==(const ConnectionValue&, const ConnectionValue&) = default; };
struct AssetElementValue { u64 asset_lo{}, asset_hi{}, element_name{}, element_type{};
                           friend bool operator==(const AssetElementValue&, const AssetElementValue&) = default; };

using ScriptParamValue = std::variant<f32, std::array<f32, 2>, std::array<f32, 3>, std::array<f32, 4>, i64, u64 /*symbol*/,
                                      bool, std::string /*<=63 ASCII*/, ActorRefValue, ConnectionValue, AssetElementValue>;

struct ScriptParam {
    ScriptTable      table{};
    u64              id{};
    u64              name{};
    std::string      label;    // schema debug name, else display_name, else "unnamed <kind> #n" (shown_symbol)
    ParamUsage       usage{ParamUsage::Plain};
    ScriptParamValue value;
    enum class Source : u8 { Row, SchemaDefault } source{Source::Row};   // SchemaDefault: id and name are the row a change would store
    ParamUnit        unit{ParamUnit::None};
    u64              variable{};     // the script variable's name hash; 0 when it is not known
    std::optional<ScriptParamValue> script_value;   // what the script uses where no row is stored; none: not known
    bool             unused{};    // a stored row no variable of the script answers to, so the game skips it
    bool             written{};   // the script changes it while it runs
    bool             authorable{true};
    std::string      why_not;
};

// The stored row a set or revert writes. Stock rows all carry name ~0 and differ only by id, so a row is
// found by its table, id and name together, never by name alone.
struct ParamKey {
    ScriptTable table{};
    u64         id{};
    u64         name{};
    friend bool operator==(const ParamKey&, const ParamKey&) = default;
};
struct StoredValue {
    ParamKey         key;
    ScriptParamValue value;
    friend bool operator==(const StoredValue&, const StoredValue&) = default;
};
// A script component's rows as they are stored, without names, for a caller off the UI thread; and the script it runs.
std::vector<StoredValue> stored_values(const model::ComponentInstance&);
u64                      script_asset_of(const model::ComponentInstance&);

inline ParamKey key_of(const ScriptParam& p) noexcept { return {p.table, p.id, p.name}; }

struct ScriptInstanceView {
    ActorId  host{};
    Symbol64 instance{};
    u64      asset{};
    u32      slot{};
    bool     starts_enabled{};   // !(component_flags & 1)
    u32      flags_raw{};
    u16      numpooled{};
    std::vector<ScriptParam> params;   // rows first (table order, then row order), then the script's other variables
};

// Live CScriptCR rows only; a switched-off script's kept rows are not cards.
std::vector<ScriptInstanceView> script_instances(const model::Document&, ActorId host);
std::vector<u64> script_assets_on(const model::Document&, ActorId host);   // the assets script_instances shows, without reading their values
std::vector<ScriptInstanceView> script_instances_of(const model::Document&, u64 asset);
// The distinct assets of the live script rows, first seen in canonical order.
std::vector<u64> script_assets_in(const model::Document&);
// Script rows per host, for the Hierarchy badge.
std::size_t script_count_on(const model::Document&, ActorId host);
std::size_t script_count_on(const model::Actor& host);

// A live script row without its settings: cheap enough for every title.
struct HostedScript {
    ActorId  host{};
    Symbol64 instance{};
    u64      asset{};
};
std::vector<HostedScript>   scripts_on(const model::Document&, ActorId host);   // canonical order
std::optional<HostedScript> first_script_of(const model::Document&, u64 asset);

// Each refuses Blocking with SCR.PARAM.* naming the instance and parameter:
//   SCR.PARAM.NO_INSTANCE  the actor has no live script row of that name
//   SCR.PARAM.NO_ROW       set/remove: the instance has no row with the key's table, id and name
//   SCR.PARAM.ROW_EXISTS   add: the row is already there
//   SCR.PARAM.NOT_AUTHORABLE rotation, asset-element, a string over 63 ASCII characters, or a value of another kind
//   SCR.PARAM.NO_SCHEMA    add: how the script stores this value is not known
//   SCR.PARAM.AMBIGUOUS    set/remove: two rows share the key's table, id and name; nothing is written
Result<persist::AuthoredCommand> author_set_param(const model::Document&, ActorId, Symbol64 instance, const ParamKey&,
                                                           const ScriptParamValue&);
// Stores a value the object leaves to the script (Source::SchemaDefault), under that param's key.
Result<persist::AuthoredCommand> author_add_param(const model::Document&, ActorId, Symbol64 instance, const ParamKey&,
                                                           const ScriptParamValue&);
// The variable by its name's hash, stored with the script's own value.
Result<persist::AuthoredCommand> author_add_param(const model::Document&, ActorId, Symbol64 instance, u64 name_hash);
Result<persist::AuthoredCommand> author_remove_param(const model::Document&, ActorId, Symbol64 instance, const ParamKey&);

// Must-fail plant: author_set_param writes into row 0 of the NEXT table instead of the parameter's row.
void plant_wrong_table_writer_for_test(bool on);
// Must-fail plant: author_set_param finds the row by name alone, in the first table the value fits.
void plant_name_only_row_for_test(bool on);
// Must-fail plant: a refusal names an unnamed row by its raw hex label instead of its card place and script.
void plant_hex_subject_for_test(bool on);

}  // namespace echo::script
