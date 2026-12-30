#pragma once
// The one wording table for findings (data/ui/finding_text.tsv), read by the GUI and the MCP alike: it is applied
// to the findings themselves, so every surface that shows a finding shows the same words.
//
// Row: key<TAB>title<TAB>goto<TAB>flags. A key is an exact code or a family prefix ending in '.'; "-" in title or
// goto means none. An exact row's title and flags are the code's; a code with no exact row takes the longest
// family row that has a title or the "internal" flag. For go_to the longest matching key with a goto entry wins,
// so an exact row with an empty goto inherits its family's. The flags column holds space-separated tokens: at most
// one flag and at most one `doc=<page>#<heading slug>` (WAVE6 4.2 S0). The "neutral", "shipped_data" and "reopen"
// flags go on exact codes only and are read by ui/status_tone.hpp. `doc=` may sit on an exact or a family row; like
// goto, the longest matching key with one wins. tools/check_finding_text.py fails a doc= heading that
// docs/creator/<page>.md does not have.
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <ui/preflight.hpp>

namespace echo::ui {

// display_symbol against the open document's name table (display_refs()), for code that shows an id without the
// NameTable in hand: a name or "unnamed <kind> #n", never hex. `doc` overrides the open document. Main thread only,
// like display_refs().
std::string shown_symbol(u64 hash, const model::Document* doc = nullptr);

// "unnamed actor #3" is a handle for tools, and a map maker can't look it up: the text with plain words in its place.
std::string without_missing_names(std::string text);

struct FindingText {
    std::string_view title;      // empty: keep the producer's message
    std::string_view go_to;      // one of finding_go_to_targets(); empty = none
    bool             internal{};  // the editor failed, not the user's map
    bool             note{};      // nobody can fix it: one plain sentence under Good to know, never a problem
    bool             log_only{};  // of no use to the map's maker: kept out of every list
    bool             neutral{};       // a done, cancelled or nothing-to-do result: not an error
    bool             shipped_data{};  // the stock game's data, not the user's map
    bool             reopen{};        // the finding offers [Reopen map]
    std::string      doc;             // the guide anchor for "Learn more" (shell::guide_open_anchor); empty = none
};

// Replaces the loaded table. A malformed row (an unknown goto or flag, an exact-only flag on a family row, a
// duplicate key) refuses the whole file: `error` names the line and the table is left empty.
bool load_finding_text(const std::filesystem::path&, std::string& error);
void clear_finding_text();
FindingText finding_text(std::string_view code);   // unloaded or unknown -> {}

// The mode family: MODE. VAL.MODE. VAL.SPAWN. VAL.GOAL. VAL.DISC. VAL.COMBAT. RULES. Its findings go to the Gamemode
// page when the table names no other place.
bool is_mode_family(std::string_view code);

std::span<const std::string_view> finding_go_to_targets();

// Per finding: go_to from the table (else Gamemode for the mode family); an acknowledge finding is never retitled;
// a titled exact code takes the title as its message and keeps the producer's message as details[0]. Idempotent.
void apply_finding_text(std::vector<PreflightFinding>&);
// Puts the user's name for the finding's objects where its title says "{object}": "Wall 3 and 2 more".
void name_objects(PreflightFinding&, const model::Document&);
// The same over a runtime issue (the export and bake jobs' reports, which never pass through ui::preflight).
void apply_finding_text(Issue&);
// A text surface's (the MCP's) form of a runtime issue, through the same table: "CODE: <title or producer sentence>",
// then each detail line, so a retitled issue still carries its producer's words.
std::string finding_line(const Issue&);

namespace detail {
// F17 P-B's must-fail arm (preflight_tests --mutant retitle-acknowledge): acknowledge findings are retitled too.
inline bool g_retitle_acknowledge = false;
// ERRFIX-1's must-fail arm (preflight_tests --mutant family-titles-off): family rows title nothing.
inline bool g_family_titles_off = false;
// The table's must-fail arm (preflight_tests --mutant accept-malformed-row): a malformed row is skipped, not refused.
inline bool g_accept_malformed_rows = false;
}  // namespace detail

// ECMAScript patterns, matched case-sensitively: engine words no user-facing title may contain.
std::span<const std::string_view> banned_user_words();
bool has_banned_user_word(std::string_view text);
// Those, and the words a problem in Check map may not use: component, actor, stock, bank, symbol, graph...
// Only the editor's own words count: `given_names`, the longest first, are what the maker or the game called things.
bool has_banned_problem_word(std::string_view text, std::span<const std::string> given_names = {});

}  // namespace echo::ui
