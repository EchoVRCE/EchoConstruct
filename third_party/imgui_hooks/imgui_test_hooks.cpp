#include "imgui_test_hooks.h"

#include <imgui_internal.h>

namespace {

void no_item_add(ImGuiContext*, ImGuiID, const ImRect&, const ImGuiLastItemData*) {}
void no_item_info(ImGuiContext*, ImGuiID, const char*, int) {}
void no_log(ImGuiContext*, const char*, va_list) {}
const char* no_label(ImGuiContext*, ImGuiID) { return nullptr; }

constexpr ImGuiTestHookTable kNoHooks{no_item_add, no_item_info, no_log, no_label};
ImGuiTestHookTable g_hooks = kNoHooks;

}  // namespace

void ImGuiTestHooks_Install(const ImGuiTestHookTable* table) {
    g_hooks = kNoHooks;
    if (table == nullptr) return;
    if (table->item_add != nullptr) g_hooks.item_add = table->item_add;
    if (table->item_info != nullptr) g_hooks.item_info = table->item_info;
    if (table->log != nullptr) g_hooks.log = table->log;
    if (table->find_item_debug_label != nullptr) g_hooks.find_item_debug_label = table->find_item_debug_label;
}

void ImGuiTestEngineHook_ItemAdd(ImGuiContext* ctx, ImGuiID id, const ImRect& bb, const ImGuiLastItemData* item_data) {
    g_hooks.item_add(ctx, id, bb, item_data);
}

void ImGuiTestEngineHook_ItemInfo(ImGuiContext* ctx, ImGuiID id, const char* label, ImGuiItemStatusFlags flags) {
    g_hooks.item_info(ctx, id, label, flags);
}

void ImGuiTestEngineHook_Log(ImGuiContext* ctx, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    g_hooks.log(ctx, fmt, args);
    va_end(args);
}

const char* ImGuiTestEngine_FindItemDebugLabel(ImGuiContext* ctx, ImGuiID id) {
    return g_hooks.find_item_debug_label(ctx, id);
}
