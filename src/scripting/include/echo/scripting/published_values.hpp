#pragma once
// Published values (GM-P3, design §5.3 and §7): the networked values a screen part may show, read from
// data/modes/published_values.tsv, and the one naming rule for a mode's own values (N1).
#include <echo/scripting/graph_commands.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace echo::script {

// value <key> <net name> <hash> <class> <families> <format int|mmss|seconds|flag> <writer asset(s)> <evidence V|R|A> <label>
struct PublishedValue {
    std::string              key, net_name;
    u64                      hash{};
    std::string              node_class;   // "R15NetInt" | "R15NetReal" | ...
    std::vector<std::string> families;
    std::string              format;
    std::vector<u64>         writers;
    char                     evidence{};
    std::string              label;
};

// Refuses GM.VALUES.* per line: bad columns, unknown class (absent from `catalog`), evidence A offered, a writer not
// equivalent in `census_tsv`. Rows with evidence R are returned but `offered()` is false. A refused line drops only
// itself: the result keeps the other rows and carries one Blocking diagnostic per refused line.
Result<std::vector<PublishedValue>> load_published_values(std::string_view tsv, const NodeCatalog&, std::string_view census_tsv);
bool offered(const PublishedValue&) noexcept;   // evidence == 'V'
const PublishedValue* find_value(const std::vector<PublishedValue>&, std::string_view key) noexcept;

// N1: the ONLY own-value name rule. Hashes exactly "<name>" or "<name>_blue" / "<name>_orange" (no "own:").
enum class Team : u8 { Blue, Orange };
u64  own_value_hash(std::string_view name, std::optional<Team>);
bool valid_own_name(std::string_view) noexcept;   // [a-z][a-z0-9_]{0,39}

// The widest text a value's format writes: int 11 ("-2147483648"), mmss 6 ("999:59"; a negative clock shows 0:00),
// seconds 11, flag 1; 0 for an unknown format. A part refuses GM.PART.VALUE_CAP when this is over the element's cap.
u32 format_width(std::string_view format) noexcept;

enum class OwnMutant : u8 { None, OwnHashPrefix };
void set_own_mutant_for_test(OwnMutant) noexcept;

enum class ValuesMutant : u8 { None, OfferEvidenceA };
void set_values_mutant_for_test(ValuesMutant) noexcept;

}  // namespace echo::script
