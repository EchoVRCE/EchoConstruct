#pragma once
// Mode templates (F9a, GAMEMODE_DESIGN ruling): a custom mode that rides its family's stock gametype and adds
// one of SC8's round-ending starter graphs (data/templates/graphs/starters.tsv: "First to N", "Round timer").
// The stock rules script keeps the clock and the score; the starter only sends the family's round-end request.
// The template's values are mode settings that are set into the starter graph's nodes when it is built,
// not graph variables. ImGui-free: the Rules panel's Mode template card and the MCP gamemode tool call this.
#include <echo/document-model/mode_spec.hpp>
#include <echo/scripting/graph_starters.hpp>
#include <echo_contracts.hpp>

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::ui {

class EditorController;

struct ModeTemplate {
    const script::Starter* starter{};
    bool                   available{};
    std::string            sentence;   // the starter's own sentence, or why this family cannot use it
};

// Every starter that ends the round and whose values are all numbers with defaults, in starters.tsv order.
std::vector<ModeTemplate> mode_templates(const script::StarterLibrary&, std::string_view family);

struct ModeFromTemplate {
    model::mode::ModeSpec spec;
    model::rules::Edits   rules;
};
// `current` (its family resolved) with the template applied: Custom, the template's key, one setting per
// starter value (kept when `current` already rides this template), the name kept or the template's. Arena has
// no match-win request, so on arena the round the starter ends must be the only one: round_count and
// round_count_private are pinned to 1 in the rule edits. Refuses GM.TEMPLATE.UNKNOWN and GM.TEMPLATE.FAMILY.
Result<ModeFromTemplate> mode_from_template(const model::mode::ModeSpec& current, const model::rules::Edits& current_rules,
                                            const script::StarterLibrary&, std::string_view key);

// The starter values a template mode's graph is built with, from its settings. Values that do not parse are
// left out, so instantiate_starter uses the starter's default.
std::vector<script::StarterArg> template_args(const model::mode::ModeSpec&, const script::Starter&);

// mode_from_template on the controller's mode, as one undo step.
Status apply_mode_template(EditorController&, const script::StarterLibrary&, std::string_view key);

}  // namespace echo::ui
