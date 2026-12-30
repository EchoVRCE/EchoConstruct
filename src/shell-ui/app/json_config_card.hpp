#pragma once
// The JSON settings card's file picker: W5-CARDS calls it from the card body (core_editors.cpp json_config_body).
#include <span>

#include <echo_contracts.hpp>

namespace echo::shell {
struct Shell;
// A combo of ui::json_config_options for `actors`; picking one runs ui::set_json_config (one undo step for all).
// Files the game does not load for this map are listed disabled, with the reason as their tooltip.
void draw_json_config_picker(Shell&, std::span<const ActorId>);
// Points ui::editor_kit::g_json_config_picker (W5-CARDS' hook: card bodies never see the Shell) at the picker.
// Called once at start-up, so the card has it in both layouts.
void install_json_config_picker(Shell&);
}  // namespace echo::shell
