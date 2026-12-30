#pragma once
#include <array>

#include <imgui_internal.h>

#include <echo/foundation/primitives.hpp>

#include "ui_kit.hpp"
#include "ui_mode.hpp"

namespace echo::shell {

// What the new frame's chrome drew last frame, for --selftest-ui-frame.
struct FrameProbe {
    enum Part : u8 { TopBar = 1, ModeToolbar = 2, StatusBar = 4, DrawerStrip = 8, Home = 16 };
    u8                               parts{};            // the Part bits drawn this frame
    int                              tools_drawn{};      // mode toolbar tools drawn in the bar itself
    int                              tools_cut{};        // of those, the ones whose label did not show in full
    bool                             job_item_strip{};   // the top bar drew the job strip (a job was running)
    std::array<ImRect, kUiModeCount> mode_tabs{};        // screen rects of the top bar's mode tabs
    ImRect                           log_tab{};          // the drawer strip's Log tab
    int                              problems_badge{};   // the count the drawer's Problems tab showed
    bool                             no_badge_mutant{};  // --frame-mutant no-badge: the Problems tab shows no count
    bool                             icons_only_mutant{};   // --frame-mutant icons-only: tools drop their labels
};
FrameProbe& frame_probe();

// A labelled mode-toolbar tool: every toolbar draws its tools through here so the probe sees whether each label showed.
bool ModeToolButton(const char* label, const char* icon, const char* tip_key, kit::Tool kind = kit::Tool::Plain,
                    const char* disabled_reason = nullptr);

}  // namespace echo::shell
