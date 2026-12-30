#include "own_clipboard.hpp"

#include <optional>
#include <string>
#include <utility>

#include <windows.h>

#include <ui/controller.hpp>

#include "ui_kit.hpp"

namespace echo::shell {
namespace {

std::string g_text;
u64         g_sequence = 0;

std::wstring desktop_name(HDESK desktop) {
    wchar_t name[256]{};
    return GetUserObjectInformationW(desktop, UOI_NAME, name, sizeof name, nullptr) ? name : L"";
}

}  // namespace

bool on_hidden_desktop() {
    std::wstring shown = L"Default";   // the input desktop can't be opened while the PC is locked
    if (const HDESK input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS)) {
        shown = desktop_name(input);
        CloseDesktop(input);
    }
    return desktop_name(GetThreadDesktop(GetCurrentThreadId())) != shown;
}

void use_own_clipboard() {
    ui::set_clipboard_transport({[](const ClipboardData& payload) {
                                     if (ImGui::GetCurrentContext() != nullptr) kit::SetClipboard(payload);
                                 },
                                 [] { return g_text.empty() ? std::nullopt : std::optional(g_text); },
                                 [] { return g_sequence; }});
    if (ImGui::GetCurrentContext() == nullptr) return;
    ImGuiPlatformIO& platform = ImGui::GetPlatformIO();
    platform.Platform_GetClipboardTextFn = [](ImGuiContext*) { return g_text.c_str(); };
    platform.Platform_SetClipboardTextFn = [](ImGuiContext*, const char* text) {
        g_text = text;
        ++g_sequence;
    };
}

}  // namespace echo::shell
