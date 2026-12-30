#pragma once
// I1 drive scenarios (SCRIPTING_V2_PLAN): `tests/data/script_scenarios/<name>.scn`, read by
// `mod_load --drive <dll> <scn>` and `mod_load --drive-graph <catalog> <pins> <graph> <work> <scn>`.

#include <echo_contracts.hpp>

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <echo/scripting/codegen.hpp>

namespace echo::script { class ScriptGraph; }

using PortValues = std::vector<std::pair<std::string, std::string>>;   // port -> value text, file order

struct ScenarioEvent {
    double t{};
    echo::u64 name{};
    std::string text;
    echo::i64 from = -1;   // the sender's node id; -1 is no actor
};

// From `t` on, every expression node of `cls` whose Get-answered inputs equal each `in` pair reads `value`
// on `out_port`.
struct ScenarioValue {
    double t{};
    std::string cls;
    std::string out_port;
    std::string value;
    PortValues in;
};

// At `t`, the graph's string variable `name` is stored through the module's script_set_variable, as an
// external setter (another script calling a function such as SpecifyMapName) leaves it.
struct ScenarioSetVar {
    double t{};
    echo::u64 name{};
    std::string text;
};

struct ScenarioCheck {
    bool forbid{};
    double lo{}, hi{};
    std::string cls;
    PortValues ports;
    std::string line;
    int writes{-1};   // writes=N: exactly N matching entries in the window, not at least one
};

struct Scenario {
    std::string name;
    unsigned host_flags{};
    double seconds{};
    std::vector<ScenarioEvent> events;
    std::vector<ScenarioValue> values;
    std::vector<ScenarioSetVar> setvars;
    std::vector<ScenarioCheck> checks;
};

// One expression input as `Get` answers it: the name hash it is asked by and the value type it is asked as.
struct ExpressionInput {
    echo::u64 hash{};
    int valtype{-1};
};

// The catalogue facts the scenario host needs: class names by type hash and expression inputs by member.
struct ScenarioCatalog {
    std::map<echo::u64, std::string> class_of_hash;                          // upper case
    std::map<std::string, echo::u64> hash_of_class;                          // upper case
    std::map<std::string, std::map<std::string, ExpressionInput>> inputs;    // class -> member -> input
};

std::optional<Scenario> parse_scenario(const std::filesystem::path& file, std::string& why);
std::optional<ScenarioCatalog> load_scenario_catalog(const std::filesystem::path& catalog_dir, std::string& why);
std::string upper(std::string s);

// A literal as an engine value: `0x..` hex, decimal, real, true/false, or a symbol name (rad_hash).
std::optional<echo::u64> parse_symbol_or_number(const std::string& text);
