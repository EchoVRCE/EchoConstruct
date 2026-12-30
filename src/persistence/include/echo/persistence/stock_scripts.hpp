#pragma once
// A stock script is sealed compiled code (SCRIPTING_V1_REVIEW §3.2). What an author edits is whether
// its CScriptCR rows are on the level: off takes out every row that names the script, closes up the
// slots above each freed one and, should the table empty, withdraws it with its component-space
// declaration. The rows are kept on each owner's actor-table row (registry::kFieldParkedScript), so
// they are saved with the project, and on puts them back at their slots: off then on leaves the level
// exactly as it was.

#include <echo/persistence/project.hpp>

#include <vector>

namespace echo::persist {

struct ScriptRow {
    ActorId  actor{};
    Symbol64 instance{};
    u64      asset{};
    u32      slot{};    // on: its slot now; off: the slot it left
    bool     on{};
};

// Every CScriptCR row of the level, those on it in the order the assembler writes them, then those
// switched off, by owner in canonical order.
std::vector<ScriptRow> script_rows(const model::Document&);

// Switches every row naming `asset` off, or every kept row naming it back on, as ONE undo entry.
// Refuses, Blocking:
//   SCR.STOCK.NO_TABLE       this build does not know the CScriptCR table
//   SCR.STOCK.EMPTY          nothing to switch: no row on (off), no kept row (on)
//   SCR.STOCK.NO_ACTOR_ROW   an owner has no actor-table row to keep its rows on
//   SCR.STOCK.TABLE_GONE     on, after the level's CScriptCR table left it
//   SCR.STOCK.ROW_TAKEN      on, where another row now holds a kept row's name
//   SCR.STOCK.UNKEEPABLE     off, when a row cannot be written down to keep
Result<AuthoredCommand> author_set_stock_script(const model::Document&, u64 asset, bool on);

// I3: every row of `stock_asset` switches off (kept, as above) and its owner gets a row for the
// graph `graph_name` of `map` in the slot it left, as ONE undo entry. The new row carries the stock
// row's fields verbatim (its per-row variable tables bind by name hash, which the imported graph
// keeps) except its instance name and scriptasset. Refuses as author_set_stock_script does, plus
// SCR.IMPORT.TWO_ROWS (an owner running the script twice) and SCR.ATTACH.ALREADY.
Result<std::unique_ptr<model::Command>> author_edit_stock_as_graph(const model::Document&, u64 stock_asset,
                                                                   std::string_view map, std::string_view graph_name);

}  // namespace echo::persist
