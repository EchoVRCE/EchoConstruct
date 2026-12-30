#include "ui_mode.hpp"

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <vector>

#include "panels.hpp"
#include <ui/inspect_widgets.hpp>

namespace echo::shell {
namespace {

constexpr std::array<const char*, kUiModeCount> kModeNames{"build", "light", "script", "screens", "gamemode", "publish"};

bool g_new_frame = false;
bool g_new_layout = false;
// The panels open just after the current mode was entered; a panel open now and not then, the user opened.
std::vector<std::string> g_open_at_entry;
bool                     g_entry_known = false;

std::array<ModeToolbar, kUiModeCount>& toolbars() {
    static std::array<ModeToolbar, kUiModeCount> registered{};
    return registered;
}

std::vector<ModeChangeHook>& change_hooks() {
    static std::vector<ModeChangeHook> registered;
    return registered;
}

std::size_t index(UiMode mode) { return static_cast<std::size_t>(mode); }

std::vector<std::string> open_panel_ids() {
    std::vector<std::string> ids;
    for (const PanelSpec* panel : registered_panels()) {
        if (panel->alias_of == nullptr && panel_is_open(panel->id)) ids.emplace_back(panel->id);
    }
    return ids;
}

bool listed(const std::vector<std::string>& ids, std::string_view id) { return std::ranges::find(ids, id) != ids.end(); }

std::string joined(const std::vector<std::string>& ids) {
    std::string out;
    for (const std::string& id : ids) {
        if (!out.empty()) out += ',';
        out += id;
    }
    return out;
}

void open_saved_set(std::string_view saved) {
    while (!saved.empty()) {
        const std::size_t comma = std::min(saved.find(','), saved.size());
        if (comma > 0) set_panel_open(saved.substr(0, comma), true);
        saved.remove_prefix(std::min(comma + 1, saved.size()));
    }
}

}  // namespace

const char* ui_mode_name(UiMode mode) { return kModeNames[index(mode)]; }

UiMode ui_mode(const Shell& s) { return s.settings.ui_mode; }

bool new_frame() { return g_new_frame; }

void set_new_frame(bool on) { g_new_frame = on; }

bool new_layout() { return g_new_layout; }

void set_new_layout(bool on) {
    g_new_layout = on;
    ui::inspect::set_shared_fields(on);
}

ModeToolbarRegistration::ModeToolbarRegistration(UiMode mode, ModeToolbar draw) { toolbars()[index(mode)] = draw; }

ModeToolbar mode_toolbar(UiMode mode) { return toolbars()[index(mode)]; }

ModeChangeRegistration::ModeChangeRegistration(ModeChangeHook hook) { change_hooks().push_back(hook); }

void set_ui_mode(Shell& s, UiMode next) {
    const UiMode   previous = s.settings.ui_mode;
    const ModeMask incoming = mode_bit(next);
    const std::vector<std::string> open_now = open_panel_ids();
    if (!g_entry_known) g_open_at_entry = open_now;
    if (new_frame()) {
        s.settings.mode_open[index(s.settings.ui_mode)] = joined(open_now);
        for (const PanelSpec* panel : registered_panels()) {
            if ((panel->modes & incoming) != 0 || panel->alias_of != nullptr) continue;
            const bool user_opened = listed(open_now, panel->id) && !listed(g_open_at_entry, panel->id);
            if (!user_opened) set_panel_open(panel->id, false);
        }
        const std::string& saved = s.settings.mode_open[index(next)];
        if (!saved.empty()) {
            open_saved_set(saved);
        } else {
            for (const PanelSpec* panel : registered_panels()) {
                if ((panel->modes & incoming) != 0 && !panel->starts_closed && panel->alias_of == nullptr) set_panel_open(panel->id, true);
            }
        }
    } else {
        // Classic keeps every panel where the user put it: only the panels that belong to some modes open.
        for (const PanelSpec* panel : registered_panels()) {
            if (panel->modes != kAllModes && (panel->modes & incoming) != 0 && panel->alias_of == nullptr) set_panel_open(panel->id, true);
        }
    }
    for (const PanelSpec* panel : registered_panels()) {
        if ((panel->focus_in & incoming) != 0) show_panel(panel->id);
    }
    s.settings.ui_mode = next;
    g_open_at_entry = open_panel_ids();
    g_entry_known = true;
    for (const ModeChangeHook hook : change_hooks()) hook(s, previous, next);
}

}  // namespace echo::shell
