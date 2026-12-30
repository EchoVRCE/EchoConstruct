#include "json_config_card.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include <imgui.h>

#include <ui/json_config_choice.hpp>

#include "editors/editor_kit.hpp"
#include "shell.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {

namespace {

// The options are rebuilt only when the document or the objects change, never in a steady frame.
struct Picker {
    bool                               built = false;
    std::size_t                        publishes = 0;
    std::vector<ActorId>               actors;
    std::vector<ui::JsonConfigOption>  options;
    std::string                        preview;
    std::string                        copy_unavailable;   // empty: Make my copy can run
};
Picker g_picker;
Shell* g_picker_shell = nullptr;

void picker_hook(std::span<const ActorId> actors) {
    if (g_picker_shell != nullptr) draw_json_config_picker(*g_picker_shell, actors);
}

void rebuild(Shell& s, std::span<const ActorId> actors) {
    Picker& p = g_picker;
    p.built = true;
    p.publishes = s.controller.counters().publishes;
    p.actors.assign(actors.begin(), actors.end());
    p.options = ui::json_config_options(s.controller, actors);
    p.copy_unavailable = ui::json_copy_unavailable(p.options);
    const auto current = std::ranges::count_if(p.options, &ui::JsonConfigOption::current);
    if (current > 1) p.preview = "Several files";
    else if (current == 1) p.preview = std::ranges::find_if(p.options, &ui::JsonConfigOption::current)->label;
    else p.preview = p.options.empty() ? "No settings files found" : "Choose a settings file";
}

}  // namespace

void draw_json_config_picker(Shell& s, std::span<const ActorId> actors) {
    Picker& p = g_picker;
    if (!p.built || p.publishes != s.controller.counters().publishes || !std::ranges::equal(p.actors, actors)) rebuild(s, actors);

    ImGui::SetNextItemWidth(-FLT_MIN);
    if (!kit::BeginCombo(kit::label("##json_settings_file"), kit::opt_text(p.preview.c_str()))) return;
    std::optional<u64> picked;
    bool               copy = false;
    for (std::size_t i = 0; i < p.options.size(); ++i) {
        const ui::JsonConfigOption& option = p.options[i];
        ImGui::PushID(static_cast<int>(i));
        if (kit::Selectable(kit::label(option.label.c_str()), option.current, kit::enabled_unless(ui::shown_text(option.unavailable)))) picked = option.resource;
        kit::SetItemTooltip([&] { return kit::format("%s", option.from.c_str()); });
        ImGui::PopID();
    }
    ImGui::Separator();
    const bool copyable = p.copy_unavailable.empty();
    if (kit::Selectable(kit::label("Make my copy..."), false, kit::enabled_unless(ui::shown_text(p.copy_unavailable)))) copy = true;
    kit::SetItemTooltip([&] { return kit::format("%s", copyable ? "Copy this settings file into the map under its own name, to edit it. The game's file stays as it ships."
                                         : p.copy_unavailable.c_str()); });
    ImGui::EndCombo();

    if (copy) {
        // The copy's notice says what was made and how it ships, so it is shown, not only logged on failure.
        const Status status = ui::make_json_config_copy(s.controller, actors);
        for (const Diagnostic& d : status.diagnostics()) {
            log(s, d.severity == Severity::Blocking ? LogLevel::Error : d.severity == Severity::Warning ? LogLevel::Warning : LogLevel::Info, d.message);
        }
        return;
    }
    if (!picked) return;
    const Status status = ui::set_json_config(s.controller, actors, *picked);
    for (const Diagnostic& d : status.diagnostics()) {
        if (d.severity != Severity::Info) log(s, d.severity == Severity::Warning ? LogLevel::Warning : LogLevel::Error, d.message);
    }
}

void install_json_config_picker(Shell& s) {
    g_picker_shell = &s;
    ui::editor_kit::g_json_config_picker = &picker_hook;
}

}  // namespace echo::shell
