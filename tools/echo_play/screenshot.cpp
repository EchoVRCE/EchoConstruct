#include "batch.hpp"

#include <fstream>
#include <vector>

#include <windows.h>
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")

#include "../pose_rig/window_size.hpp"

namespace echo_play {
namespace {

struct WindowSearch {
    DWORD pid = 0;
    HWND  best = nullptr;
    long  best_area = 0;
};

BOOL CALLBACK consider_window(HWND hwnd, LPARAM param) {
    auto& search = *reinterpret_cast<WindowSearch*>(param);
    DWORD owner = 0;
    GetWindowThreadProcessId(hwnd, &owner);
    RECT rect{};
    if (owner != search.pid || !IsWindowVisible(hwnd) || !GetClientRect(hwnd, &rect)) return TRUE;
    const long area = (rect.right - rect.left) * (rect.bottom - rect.top);
    if (area > search.best_area) {
        search.best = hwnd;
        search.best_area = area;
    }
    return TRUE;
}

HWND game_window(unsigned long pid) {
    WindowSearch search{pid};
    EnumWindows(consider_window, reinterpret_cast<LPARAM>(&search));
    return search.best;
}

}  // namespace

WindowSize capture_size() { return {echo::pose_rig::kCaptureWidth, echo::pose_rig::kCaptureHeight}; }

std::string size_text(WindowSize size) { return std::to_string(size.width) + "x" + std::to_string(size.height); }

WindowSize hold_capture_size(unsigned long pid, bool& requested) {
    const HWND                            window = game_window(pid);
    const echo::pose_rig::ClientSize size = echo::pose_rig::client_size(window);
    requested = size.known() && !size.is_capture_size() && echo::pose_rig::request_capture_size(window);
    return {size.width, size.height};
}

bool capture_window(unsigned long pid, const std::filesystem::path& bmp, WindowSize& captured) {
    captured = {};
    const HWND window = game_window(pid);
    if (window == nullptr) return false;

    RECT rect{};
    GetClientRect(window, &rect);
    const int width = rect.right - rect.left;
    const int height = rect.bottom - rect.top;
    captured = {width, height};

    HDC     window_dc = GetDC(window);
    HDC     memory_dc = CreateCompatibleDC(window_dc);
    HBITMAP bitmap = CreateCompatibleBitmap(window_dc, width, height);
    HGDIOBJ previous = SelectObject(memory_dc, bitmap);
    // PW_RENDERFULLCONTENT is what gets a D3D swapchain's pixels rather than black.
    const bool printed = PrintWindow(window, memory_dc, PW_CLIENTONLY | PW_RENDERFULLCONTENT) != 0;
    SelectObject(memory_dc, previous);

    BITMAPINFOHEADER header{};
    header.biSize = sizeof header;
    header.biWidth = width;
    header.biHeight = height;   // bottom-up, as BMP stores it
    header.biPlanes = 1;
    header.biBitCount = 24;
    header.biCompression = BI_RGB;
    const int                  stride = (width * 3 + 3) & ~3;
    std::vector<unsigned char> pixels(static_cast<std::size_t>(stride) * height);
    const bool read = printed && GetDIBits(memory_dc, bitmap, 0, static_cast<UINT>(height), pixels.data(),
                                           reinterpret_cast<BITMAPINFO*>(&header), DIB_RGB_COLORS) == height;
    DeleteObject(bitmap);
    DeleteDC(memory_dc);
    ReleaseDC(window, window_dc);
    if (!read) return false;

    BITMAPFILEHEADER file{};
    file.bfType = 0x4D42;
    file.bfOffBits = sizeof file + sizeof header;
    file.bfSize = file.bfOffBits + static_cast<DWORD>(pixels.size());
    std::ofstream out(bmp, std::ios::binary);
    out.write(reinterpret_cast<const char*>(&file), sizeof file);
    out.write(reinterpret_cast<const char*>(&header), sizeof header);
    out.write(reinterpret_cast<const char*>(pixels.data()), static_cast<std::streamsize>(pixels.size()));
    return static_cast<bool>(out);
}

}  // namespace echo_play
