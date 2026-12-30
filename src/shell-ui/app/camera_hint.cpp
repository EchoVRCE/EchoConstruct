#include <imgui_internal.h>

#include "panels.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "ui_mode.hpp"
#include "viewport_hooks.hpp"

namespace echo::shell {

// The new frame's camera controls hint: one dim chip centred on the bottom edge of the viewport image (the "+ Add"
// button owns the bottom left and the toasts the bottom right). The classic frame keeps its own bottom-left hint.
void draw_camera_hint(Shell&, ImRect vp) {
    if (!new_frame()) return;
    const char* hint = ui_text("viewport.controls_hint");
    kit::PushFont(kit::Font::Status);
    const ImVec2 text = ImGui::CalcTextSize(hint);
    const ImVec2 pad(px(8), px(4));
    const ImVec2 lo(vp.GetCenter().x - text.x * 0.5f - pad.x, vp.Max.y - text.y - pad.y * 2.f - px(10));
    const ImVec2 hi(lo.x + text.x + pad.x * 2.f, lo.y + text.y + pad.y * 2.f);
    if (lo.x > vp.Min.x && lo.y > vp.Min.y) {
        ImDrawList* draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(lo, hi, (tok::bg_base & 0x00FFFFFF) | 0xC0000000, px(kit::size::r_chip));
        kit::AddText(draw, ImVec2(lo.x + pad.x, lo.y + pad.y), tok::text_dim, kit::text(hint));
    }
    kit::PopFont();
}

}  // namespace echo::shell
