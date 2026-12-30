#include "imgui_guard.hpp"

#include <algorithm>
#include <cstdio>
#include <unordered_map>
#include <utility>

#include <imgui.h>
#include <imgui_internal.h>
#ifdef IMGUI_ENABLE_TEST_ENGINE
#include <imgui_test_hooks.h>
#endif

#include "shell.hpp"

namespace echo::shell::imgui_guard {
namespace {

std::vector<std::string> g_faults;

const char* window_name(const ImGuiWindow* window) { return window != nullptr ? window->Name : "no window"; }

bool add_fault(std::string fault) {
    if (std::ranges::find(g_faults, fault) != g_faults.end()) return false;
    g_faults.push_back(std::move(fault));
    return true;
}

void on_imgui_error(ImGuiContext* ctx, void* shell, const char* message) {
    std::string fault = std::string("ImGui error in ") + window_name(ctx->CurrentWindow) + ": " + message;
    if (add_fault(fault)) log(*static_cast<Shell*>(shell), LogLevel::Info, std::move(fault));
}

#ifdef IMGUI_ENABLE_TEST_ENGINE
std::unordered_map<ImGuiID, ImRect> g_items;   // this frame's visible items
int                                 g_items_frame = -1;
ImGuiID                             g_shared_id = 0;   // the repeat ItemAdd just saw; ItemInfo then gives its label
const ImGuiWindow*                  g_shared_in = nullptr;

struct Placed {
    const ImGuiWindow* window{};
    ImGuiID            id{};
    ImRect             bb;     // what shows of it
    float              cut{};  // how far it runs out of the panel's right edge
    std::string        label;
};
std::vector<Placed> g_placed;   // this frame's
std::string         g_where;

// One inside the other is one control: a box and its clear button, a row and its icons.
bool collide(const ImRect& a, const ImRect& b) {
    if (a.Contains(b) || b.Contains(a)) return false;
    return std::min(a.Max.x, b.Max.x) - std::max(a.Min.x, b.Min.x) > 1.f && std::min(a.Max.y, b.Max.y) - std::max(a.Min.y, b.Min.y) > 1.f;
}

void judge_places() {
    for (std::size_t i = 0; i < g_placed.size(); ++i) {
        const Placed& a = g_placed[i];
        if (a.cut > 1.f) add_fault(g_where + ": " + a.label + " is cut off by " + std::to_string(static_cast<int>(a.cut)) + " px in " + window_name(a.window));
        for (std::size_t j = i + 1; j < g_placed.size(); ++j) {
            const Placed& b = g_placed[j];
            if (a.window == b.window && a.id != b.id && collide(a.bb, b.bb)) add_fault(g_where + ": " + b.label + " covers " + a.label + " in " + window_name(a.window));
        }
    }
    g_placed.clear();
}

void note_place(const ImGuiWindow* window, ImGuiID id, const ImRect& bb, ImGuiItemFlags flags) {
    if (g_where.empty() || (flags & ImGuiItemFlags_AllowOverlap) != 0) return;
    if (window->RootWindow->Hidden) return;   // a popup's first frame only measures it
    if (window->IDStack.back() == ImHashStr("#RESIZE", 0, window->ID)) return;   // ImGui's invisible edges and corners reach out of the window
    ImRect shows = bb;
    shows.ClipWithFull(window->ClipRect);
    if (shows.GetHeight() < 1.f) return;   // scrolled away
    // Only a panel with a bar to scroll sideways may hold something wider than itself.
    const float cut = window->ScrollbarX ? 0.f : bb.Max.x - window->OuterRectClipped.Max.x;
    if (shows.GetWidth() < 1.f && cut <= 1.f) return;
    g_placed.push_back({window, id, shows, cut, "an item with no label"});
}

void report_shared(const char* label) {
    if (g_shared_id == 0) return;
    g_shared_id = 0;
    add_fault(std::string("two items share the id of ") + label + " in " + window_name(g_shared_in));
}

void on_item_add(ImGuiContext* ctx, ImGuiID id, const ImRect& bb, const ImGuiLastItemData* item) {
    report_shared("an item with no label");
    if (g_items_frame != ctx->FrameCount) {
        g_items_frame = ctx->FrameCount;
        g_items.clear();
        judge_places();
    }
    // Without item data it is a window, or a second report of an item already added.
    if (item == nullptr || (item->ItemFlags & ImGuiItemFlags_AllowDuplicateId) != 0) return;
    if (ctx->CurrentWindow == nullptr || !bb.Overlaps(ctx->CurrentWindow->ClipRect)) return;
    note_place(ctx->CurrentWindow, id, bb, item->ItemFlags);
    const auto [seen, first] = g_items.try_emplace(id, bb);
    if (!first && (seen->second.Min.x != bb.Min.x || seen->second.Min.y != bb.Min.y)) {
        g_shared_id = id;
        g_shared_in = ctx->CurrentWindow;
    }
}

void on_item_info(ImGuiContext*, ImGuiID id, const char* label, int) {
    if (id == g_shared_id) report_shared(label);
    if (!g_placed.empty() && g_placed.back().id == id && label != nullptr) g_placed.back().label = label;
}
#endif

}  // namespace

void install(Shell& s) {
    ImGuiContext& g = *ImGui::GetCurrentContext();
    g.ErrorCallback = on_imgui_error;
    g.ErrorCallbackUserData = &s;
    g.IO.ConfigErrorRecoveryEnableTooltip = false;
    g.IO.ConfigDebugHighlightIdConflicts = false;
}

void note_hovered_conflict() {
    static ImGuiID last = 0;
    ImGuiContext&  g = *ImGui::GetCurrentContext();
    if (g.HoveredIdPreviousFrameItemCount < 2 || g.HoveredIdPreviousFrame == last) return;
    last = g.HoveredIdPreviousFrame;
    char message[64];
    std::snprintf(message, sizeof message, "%d items under the mouse share one id", g.HoveredIdPreviousFrameItemCount);
    std::string fault = std::string(message) + " in " + window_name(g.HoveredWindow);
    if (add_fault(fault)) log(*static_cast<Shell*>(g.ErrorCallbackUserData), LogLevel::Info, std::move(fault));
}

#ifdef IMGUI_ENABLE_TEST_ENGINE
void watch_ids(bool on) {
    static constexpr ImGuiTestHookTable kWatch{on_item_add, on_item_info, nullptr, nullptr};
    if (!on) report_shared("an item with no label");
    ImGuiTestHooks_Install(on ? &kWatch : nullptr);
    ImGui::GetCurrentContext()->TestEngineHookItems = on;
}
bool can_watch_ids() { return true; }
void watch_places(std::string where) {
    judge_places();
    g_where = std::move(where);
}
#else
void watch_ids(bool) {}
bool can_watch_ids() { return false; }
void watch_places(std::string) {}
#endif

const std::vector<std::string>& faults() { return g_faults; }

}  // namespace echo::shell::imgui_guard
