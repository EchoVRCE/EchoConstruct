#pragma once

// G3b: the per-map game rules, as edits over the stock balance files the rules scripts read.
//
// The scripts read every number through R15NetBalanceQueryExpression by a '|' key path
// ("capture_point|points_to_win") out of a CJsonResource JSON body. A map's rules are therefore the
// stock body with some values replaced: an edit is (file, path) -> the JSON literal written in place
// of the stock one. Everything else in the body, unknown keys and their order included, is kept
// byte for byte, so a map with no edits carries the stock body unchanged.

#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::model::rules {

// MapSettings: "<level>_map_settings", the combat round, score and respawn timers of one map.
// ArenaRules: "mp_arena_rules", shared by every arena level and found by that fixed name.
enum class File : u8 { MapSettings, ArenaRules };
inline constexpr std::string_view kArenaRulesName = "mp_arena_rules";

std::string_view        file_key(File) noexcept;   // "map_settings" / "arena_rules"
std::optional<File>     file_from_key(std::string_view) noexcept;

enum class Kind : u8 { Int, Real, Bool };

struct Field {
    File             file{};
    std::string_view path;       // '|' path; "spawn_timers|*" matches every key under spawn_timers
    std::string_view group;
    std::string_view label;
    std::string_view tooltip;
    Kind             kind{};
    double           min{};
    double           max{};
    double           untimed{};  // a value allowed outside [min, max] that means "no limit"; 0 = none
};

std::span<const Field> fields() noexcept;
const Field*           field_for(File, std::string_view path) noexcept;

namespace detail {
// Must-fail plant: field_for no longer knows `path`, as a table that lost a field a stock mode sets.
void plant_forgotten_field_for_test(std::string path);
}  // namespace detail

// A readable label for a spawn_timers key such as "orb_b_obj_1_attacker_time".
std::string spawn_timer_label(std::string_view key);

enum class ScalarKind : u8 { Number, Bool, String, Null };
struct Scalar {
    std::string path;
    std::size_t offset{};
    std::size_t length{};
    ScalarKind  kind{};
};
// Every scalar a JSON body holds under an object key path; values inside arrays are not listed.
// Refuses a body that is not one well-formed JSON value.
Result<std::vector<Scalar>> scan_json(std::string_view body);

using EditKey = std::pair<File, std::string>;
using Edits = std::map<EditKey, std::string>;   // (file, path) -> JSON literal

// The body with each edit of `file` written over its stock literal. Refuses an edit whose path the
// body does not hold as a number or a boolean.
Result<std::string> apply_edits(std::string_view stock_body, File, const Edits&);
bool                has_edits(const Edits&, File);

struct Value {
    const Field* field{};
    std::string  path;
    std::string  literal;
    double       number{};
};
// The fields of the table the body holds, in body order.
Result<std::vector<Value>> known_values(File, std::string_view body);

std::optional<double> parse_literal(std::string_view literal);
// The literal for `value`, in the stock literal's style: "75.0" stays a real, "12" an integer.
std::string format_literal(const Field&, double value, std::string_view stock_literal);

// Blocking diagnostics for one value out of its field's range (RULES.RANGE); empty when it fits.
std::vector<Diagnostic> check_value(const Field&, std::string_view path, double value);
// Every range check plus the cross-field rules (RULES.MERCY_ORDER, RULES.MERCY_ZONE,
// RULES.PAYLOAD_SPEED_ORDER) over an effective body.
std::vector<Diagnostic> validate(File, std::string_view body);

// The sidecar form: one "<file key>|<path>\t<literal>" per line. Lines that do not parse or name a
// field the table does not know are skipped.
std::string encode_edits(const Edits&);
Edits       decode_edits(std::string_view text);

}  // namespace echo::model::rules
