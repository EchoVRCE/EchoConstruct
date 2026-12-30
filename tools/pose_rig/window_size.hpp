#pragma once
// One client size for every launch, so the stock and edited frames of a pose compare pixel for pixel.
// Under -windowed the game sizes its window from the display it opens on (L3: 5120x1440, then
// 1920x1080 after the display setup changed mid-batch, with identical command lines), and neither
// the game nor rlay.dll registers an argument for a window size (-fullscreen_res is fullscreen only).
// So echo_play and EchoPoseRig.dll place the window themselves. Win32; both include it.

#include <windows.h>
#pragma comment(lib, "user32.lib")

#include "capture_size.hpp"

namespace echo::pose_rig {

struct ClientSize {
    int  width = 0;
    int  height = 0;
    bool known() const { return width > 0 && height > 0; }
    bool is_capture_size() const { return width == kCaptureWidth && height == kCaptureHeight; }
};

inline ClientSize client_size(HWND window) {
    RECT rect{};
    if (window == nullptr || !GetClientRect(window, &rect)) return {};
    return {rect.right - rect.left, rect.bottom - rect.top};
}

// Asks for the capture client size, keeping the window's frame and top-left corner. The request is
// asynchronous, so a hung game thread cannot block the caller: poll client_size for the result.
inline bool request_capture_size(HWND window) {
    const ClientSize now = client_size(window);
    RECT             outer{};
    if (!now.known() || !GetWindowRect(window, &outer)) return false;
    const int width = outer.right - outer.left + kCaptureWidth - now.width;
    const int height = outer.bottom - outer.top + kCaptureHeight - now.height;
    return SetWindowPos(window, nullptr, 0, 0, width, height,
                        SWP_NOMOVE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS) != 0;
}

}  // namespace echo::pose_rig
