#pragma once
// One of the game's own scripts turned into the user's own graph, with the small edits made to it so far: changed
// values (Document::script_const_edits) and skipped, cut or redirected steps (Document::stock_graph_edits).
#include <echo/persistence/project.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/stock_edits.hpp>

#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace echo::ui {

// The reader named it itself, as the game names it nowhere: "flag_6bbc061e", "actor_unnamed id #138".
bool is_made_up_name(std::string_view name);
// Each value a game script remembers, in words, by its name in the graph. One without a name is "number 2": the second
// number it keeps.
std::map<std::string, std::string, std::less<>> lifted_variable_words(u64 asset, const script::AuthoredGraph&);

// Makes the edits of the stock script on `g`, the graph lifted from it, with the effect apply_stock_edits gives them.
// Returns "" when every edit is in, else what couldn't be taken along, in the user's words; `g` is then half edited.
std::string carry_small_edits(script::AuthoredGraph& g, const script::NodeCatalog&, std::span<const model::ScriptConstEdit> values,
                              std::span<const script::StockEdit> steps);

// open_stock_graph_text with the script's small edits in the graph instead of on the stock script: one undo step.
// Refuses SCR.OWN_COPY.EDIT when an edit can't be taken along; nothing is changed then.
Result<persist::AuthoredCommand> own_copy_of_stock_script(const model::Document&, std::shared_ptr<script::GraphStore>, u64 asset,
                                                          std::string_view map, std::string_view graph, std::string_view lifted);

}  // namespace echo::ui
