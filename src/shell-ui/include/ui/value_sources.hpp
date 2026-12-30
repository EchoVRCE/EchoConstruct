#pragma once
// Value sources for screens (FW design 2.4): every value a screen part may show, published or the mode's own, with
// the one offered rule, the part each one is shown by, and the own-value edits. FW-SCREENS3 and FW-PARTS build on it.
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <echo/document-model/mode_spec.hpp>
#include <echo/foundation/key_text.hpp>
#include <echo/scripting/published_values.hpp>
#include <echo_contracts.hpp>

namespace echo::ui { class EditorController; }

namespace echo::ui::values {

enum class Origin : u8 { Published, Own };
enum class Format : u8 { Int, MinSec, Seconds, Flag };

// The ONE offered test for a published row in the ui layer: evidence::offered of its evidence cell. gamemode_build.cpp,
// screens_page.cpp, ops_mode.cpp and value_sources call only this.
bool offered(const script::PublishedValue&) noexcept;

struct ValueSource {
    std::string key;          // "blue_score" | "own:<name>"
    std::string label;
    Origin      origin{};
    Format      format{};
    std::string node_class;   // "R15NetInt" | "R15NetReal"
    u64         hash{};
    bool        offered{};    // Published: values::offered(*row); Own: declared
    std::string why;          // when not offered
    const script::PublishedValue* row{};   // Published: the loaded row (valid while the values table is loaded); Own: null
    std::string_view note{};  // evidence::kNotTestedNote, or empty
};

// Every published row whose families contain spec.family (offered or not, L4), then every declared own value.
std::vector<ValueSource> value_sources(const model::mode::ModeSpec&);   // <= 0.1 ms; callers cache per mode revision
// The open level's sources, from c.mode(): the stored spec's family is the "social" default, not the family the level plays.
std::vector<ValueSource> value_sources(const EditorController& c);
// The bridge FW-SCREENS3 calls: add_value_part(c, src.row, own_name, own_class, screen) with the Own fields filled
// from `src`; refused GM.VALUE.NOT_OFFERED when !src.offered.
Status show_value_on_screen(EditorController&, const ValueSource& src, const foundation::KeyText& screen);
Status declare_own_value(EditorController&, std::string name, std::string node_class);   // GM.OWN.NAME, GM.OWN.DUPLICATE
Status remove_own_value(EditorController&, std::string_view name);                        // GM.OWN.IN_USE names the users

// Additions to the 2.4 contract, so every consumer follows one rule:
// The pattern a source is shown by: value_seconds for Seconds, value_clock for a real (m:ss), else value_text.
std::string_view value_pattern(const ValueSource&) noexcept;
std::string_view value_pattern(Format, std::string_view node_class) noexcept;
Format           format_of(std::string_view format_cell) noexcept;   // published_values.tsv's format column
// The format a value part writes (published_values' format column), from its pattern and its value param's class:
// value_seconds "seconds", value_clock "mmss", any other "int". GM.PART.VALUE_CAP measures this.
std::string_view part_format(std::string_view pattern, std::string_view node_class) noexcept;
// The parts that name own value `name` (read it by own:<name>, or write it by an own_value param), as
// "'<pattern title>' (part <id>)", in part order.
std::vector<std::string> own_value_users(const model::mode::ModeSpec&, std::string_view name);
// "Whole number" for R15NetInt, "Decimal" for R15NetReal: the GUI's and the docs' names for an own value's class.
std::string_view own_kind_title(std::string_view node_class) noexcept;

namespace detail {
// Must-fail mutants of fw_values_tests (6.3).
enum class ValuesMutant : u8 { None, SecondsAsMinSec, RemoveInUse };
void set_values_mutant(ValuesMutant) noexcept;

// Where the Screens page last drew "Show live value...", its rows and the element tree, for --selftest-fw-values's clicks.
struct LiveValueProbe {
    struct Row {
        std::string key, why;
        bool        offered{};
        float       x{}, y{};
    };
    std::map<std::string, std::pair<float, float>> elements;   // element name -> its row in the element tree
    float            open_x{}, open_y{};
    std::vector<Row> rows;
};
LiveValueProbe& live_value_probe();
}  // namespace detail

}  // namespace echo::ui::values
