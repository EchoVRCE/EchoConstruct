#pragma once
// The kit and theme names the component editor bodies draw through (UI_DESIGN P2c).
#include <cstdarg>
#include <cstdio>
#include <functional>
#include <span>
#include <string>
#include <string_view>

#include <echo/foundation/primitives.hpp>
#include <ui/inspect.hpp>
#include <imgui.h>

#include "../theme.hpp"
#include "../ui_kit.hpp"
#include "../kit_imgui.hpp"

namespace echo::ui::editor_kit {

namespace kit = ::echo::shell::kit;
namespace tok = ::echo::shell::tok;
using ::echo::shell::to_vec4;

inline void banner(kit::Tone tone, const ui::UserText& text) {
    kit::BeginBanner(tone, text);
    kit::EndBanner();
}

template <class... Args>
void bannerf(kit::Tone tone, const ui::UserText& fmt, Args... args) {
    char text[512];
    std::snprintf(text, sizeof text, fmt.c_str(), args...);
    banner(tone, ui::shown_text(text));
}

// The JSON settings card's file picker. draw_json_config_picker needs the Shell, which card bodies never see, so
// json_config_card.cpp installs it at start. Unset: the card shows the file's name only.
inline void (*g_json_config_picker)(std::span<const ActorId>) = nullptr;

// A registered panel's title. The registry lives in the app's dock layout, which card bodies never link, so
// getting_started_panel.cpp installs the lookup. Unset: the id, as shell::panel_title gives an unregistered panel.
inline std::string_view (*g_panel_title)(std::string_view id) = nullptr;
inline UserText panel_title(UserText id) { return g_panel_title != nullptr ? shown_text(g_panel_title(id)) : id; }

}  // namespace echo::ui::editor_kit

namespace echo::ui::inspect {

// The name a new keyed entry takes: `wanted`, else wanted_2, wanted_3 ... while `taken` says that name's hash is used.
std::string next_free_name(std::string_view wanted, const std::function<bool(u64)>& taken);

// A setting the editability triage or the design names that the component's stored record does not hold. The card
// shows it disabled with the reason, so it is never silently missing.
struct AbsentField { std::string_view label, reason, shown = "set by the game"; };

inline void draw_absent_fields(std::span<const AbsentField> fields) {
    if (fields.empty()) {
        ::echo::shell::kit::EmptyState(nullptr, nullptr, "The game sets none of this card's settings on its own.");
        return;
    }
    for (const AbsentField& f : fields) {
        ::echo::shell::kit::BeginDisabled(true, "why.card.set_by_game");
        ::echo::shell::kit::LabelText(::echo::shell::kit::label(std::string(f.label).c_str()), ::echo::shell::kit::format("%.*s", static_cast<int>(f.shown.size()), f.shown.data()));
        ::echo::shell::kit::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ::echo::shell::kit::SetTooltip(::echo::shell::kit::format("%.*s", static_cast<int>(f.reason.size()), f.reason.data()));
    }
}

}  // namespace echo::ui::inspect
