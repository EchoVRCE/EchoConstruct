// ImGui's four test-engine externs (imgui_internal.h, IMGUI_ENABLE_TEST_ENGINE), forwarded through this table.
// Every entry defaults to a no-op; ImGui only calls them while ImGuiContext::TestEngineHookItems is set.
// Built only with ECHO_UI_TEST_HOOKS=ON, which is what defines IMGUI_ENABLE_TEST_ENGINE.
#pragma once

#include <cstdarg>

#include <imgui.h>

struct ImGuiContext;
struct ImGuiLastItemData;
struct ImRect;

struct ImGuiTestHookTable {
    void (*item_add)(ImGuiContext* ctx, ImGuiID id, const ImRect& bb, const ImGuiLastItemData* item_data);
    void (*item_info)(ImGuiContext* ctx, ImGuiID id, const char* label, int flags);
    void (*log)(ImGuiContext* ctx, const char* fmt, va_list args);
    const char* (*find_item_debug_label)(ImGuiContext* ctx, ImGuiID id);
};

// Installs `table` (nullptr entries keep the no-op); nullptr restores every no-op.
void ImGuiTestHooks_Install(const ImGuiTestHookTable* table);
