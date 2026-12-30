// W6-OBJECTS: echo_editor's registrations. The Windows clipboard carries Copy's objects to another editor (LY-15).
#include <cstring>
#include <optional>
#include <string>

#include <ui/controller.hpp>

#include "ui_kit.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace echo::ui {
namespace {

std::string narrow(const wchar_t* wide) {
    const int length = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (length <= 1) return {};
    std::string text(static_cast<std::size_t>(length - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, text.data(), length, nullptr, nullptr);
    return text;
}

// kit::SetClipboard puts the payload on the Windows clipboard (ImGui's Win32 clipboard, CF_UNICODETEXT). A run with
// no ImGui context (a self-test) has no window to copy from, so nothing is written.
void write_windows_clipboard(const shell::ClipboardData& payload) {
    if (ImGui::GetCurrentContext() == nullptr) return;
    shell::kit::SetClipboard(payload);
}

std::optional<std::string> read_windows_clipboard() {
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT) || !OpenClipboard(nullptr)) return std::nullopt;
    std::optional<std::string> text;
    if (HANDLE data = GetClipboardData(CF_UNICODETEXT)) {
        if (const auto* wide = static_cast<const wchar_t*>(GlobalLock(data))) {
            text = narrow(wide);
            GlobalUnlock(data);
        }
    }
    CloseClipboard();
    return text;
}

const bool kWindowsClipboard = [] {
    set_clipboard_transport({write_windows_clipboard, read_windows_clipboard, [] { return static_cast<u64>(GetClipboardSequenceNumber()); }});
    return true;
}();

}  // namespace
}  // namespace echo::ui
