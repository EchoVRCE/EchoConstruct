#pragma once
#include <span>
#include <string>
#include <vector>

#include <echo/distribution/identities.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/document-model/mode_spec.hpp>
#include <ui/game_rules.hpp>

#include "shell.hpp"

namespace echo::shell {

namespace level_rules {
struct RulesUi;
}

// rules_sections.cpp: the Level & Rules panel's game mode and rules sections.
void draw_mode(Shell&, float label_w, bool with_variant = true);
void draw_custom_gametype(Shell&, level_rules::RulesUi&, std::span<const dist::Identity> known, float label_w);
void draw_variant(Shell&, const model::gameplay::Preset& active, const std::string& gametype, float label_w);
void draw_spawns(Shell&, const model::gameplay::Gameplay& pieces);
void draw_pieces(Shell&, const model::gameplay::Gameplay& pieces, model::gameplay::Mode mode);
void draw_rules_file(Shell&, const ui::StockRulesFile& stock);
void draw_rules(Shell&, model::gameplay::Mode mode);
void draw_bodies(Shell&);
void draw_mode_issues(const std::vector<Diagnostic>& issues);
void draw_mode_settings(model::mode::ModeSpec& spec);
void draw_rules_graph_picker(Shell&, model::mode::ModeSpec& spec, bool on_level);
model::mode::ModeKind draw_mode_kind(Shell&, float label_w, bool with_summary = true);

}  // namespace echo::shell
