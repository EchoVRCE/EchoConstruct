#pragma once

#include <string_view>
#include <vector>

#include <ui/game_rules.hpp>

namespace echo::ui {

// The stock file the level lists for `file` (ui::stock_rules), read again only when the balance list changes.
const StockRulesFile* level_rules_file(const EditorController&, model::rules::File);

// The level's rule rows for `file` (ui::rule_rows), read again only when the balance list or the rule edits change;
// null when the level does not load the file or its body cannot be read.
const std::vector<RuleRow>* level_rule_rows(const EditorController&, model::rules::File);
// clock_decides_round, worked out again only after an edit.
bool clock_decides(const EditorController&);

// One rule's label, value and back-to-stock button: the Rules panel and the Gamemode page's Match flow draw the same
// row. `concrete_path` is a body path, so a "spawn_timers|*" field draws one of its keys. True when the row committed
// an edit: the next level_rule_rows call rebuilds the rows, so a caller iterating them must stop. `private_too` sets
// the value private matches use to the same number.
bool rules_field_row(EditorController&, const model::rules::Field&, std::string_view concrete_path, bool private_too = false);

}  // namespace echo::ui
