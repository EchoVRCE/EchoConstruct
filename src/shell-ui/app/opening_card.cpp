#include "opening_card.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

#include <windows.h>
#include <windowsx.h>

#include <echo/foundation/id_name.hpp>
#include <ui/app_jobs.hpp>

#include "panels.hpp"
#include "stage_timer.hpp"
#include "theme.hpp"
#include "wait_time.hpp"

namespace echo::shell {
namespace {

using Clock = std::chrono::steady_clock;

constexpr const wchar_t* kCardClass = L"EchoOpeningCard";
constexpr auto           kShowAfter = std::chrono::milliseconds(50);   // a small map of one's own opens without a flash
constexpr DWORD          kTickMs = 16;

OpeningWindow     g_window{};
DWORD             g_main_thread = 0;
bool              g_waiting = false;
bool              g_close_asked = false;

// What is opening: written by the editor's thread, read by the card's.
struct Opening {
    std::string       name;   // empty: a map nobody named
    std::string       title;  // instead of "Opening <name>..."
    Clock::time_point since = Clock::now();
    double            seconds() const { return std::chrono::duration<double>(Clock::now() - since).count(); }
    std::string       key() const { return name.empty() ? std::string() : "open " + name; }
};
std::mutex   g_opening_mutex;
Opening      g_opening;
std::jthread g_card_thread;

// Written by both threads: the editor's says whether this wait can be cancelled, the button asks for it.
std::atomic<bool> g_can_cancel{false};
std::atomic<bool> g_cancel_asked{false};

// The card's thread only.
HWND              g_card = nullptr;
HFONT             g_font = nullptr;
Clock::time_point g_shown_at;

HWND main_window() { return static_cast<HWND>(g_window.hwnd); }

std::wstring wide(const std::string& text) {
    const int    size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}

Opening what_opens() {
    const std::lock_guard lock(g_opening_mutex);
    return g_opening;
}

// ImU32 and COLORREF both keep red in the lowest byte.
COLORREF colour(ImU32 c) { return c & 0x00FFFFFF; }

void fill(HDC dc, const RECT& r, ImU32 c) {
    SetDCBrushColor(dc, colour(c));
    FillRect(dc, &r, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
}

RECT cancel_button(const RECT& card) {
    const int pad = static_cast<int>(px(20)), width = static_cast<int>(px(76)), half = static_cast<int>(px(15));
    const int middle = (card.top + card.bottom) / 2;
    return {card.right - pad - width, middle - half, card.right - pad, middle + half};
}

void draw_card(HDC dc, const RECT& r, POINT mouse) {
    fill(dc, r, tok::border);
    RECT inside = r;
    InflateRect(&inside, -1, -1);
    fill(dc, inside, tok::bg_raised);

    const int     pad = static_cast<int>(px(20));
    const HGDIOBJ previous = SelectObject(dc, g_font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, colour(tok::text));
    LONG right = r.right - pad;
    if (g_can_cancel) {
        RECT button = cancel_button(r);
        right = button.left - pad;
        fill(dc, button, tok::border_open);
        InflateRect(&button, -1, -1);
        fill(dc, button, PtInRect(&button, mouse) ? tok::bg_active : tok::bg_raised);
        DrawTextW(dc, L"Cancel", -1, &button, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_NOPREFIX);
    }
    const RECT track{r.left + pad, r.bottom - pad - static_cast<int>(px(3)), right, r.bottom - pad};
    RECT       text{r.left + pad, r.top + pad / 2, right, track.top - pad / 4};
    const Opening      opening = what_opens();
    const WaitShown    wait = wait_shown({.key = opening.key(), .seconds = opening.seconds()});
    const std::wstring title = wide(!opening.title.empty() ? opening.title
                                                           : "Opening " + (opening.name.empty() ? std::string("the map") : opening.name) + "...");
    const std::wstring words = wide(wait.words);
    if (!words.empty()) {
        RECT time = text;
        SetTextColor(dc, colour(tok::text_dim));
        DrawTextW(dc, words.c_str(), -1, &time, DT_SINGLELINE | DT_VCENTER | DT_RIGHT | DT_NOPREFIX);
        SIZE room{};
        GetTextExtentPoint32W(dc, words.c_str(), static_cast<int>(words.size()), &room);
        text.right -= room.cx + pad / 2;
        SetTextColor(dc, colour(tok::text));
    }
    DrawTextW(dc, title.c_str(), -1, &text, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(dc, previous);

    fill(dc, track, tok::bg_base);
    if (wait.progress >= 0.f) {
        fill(dc, {track.left, track.top, track.left + static_cast<int>(wait.progress * static_cast<float>(track.right - track.left)), track.bottom}, tok::accent);
        return;
    }
    // How long it takes is unknown, so the bar only shows that the editor is at work.
    constexpr float kSweepSeconds = 1.2f;
    const float     seconds = std::chrono::duration<float>(Clock::now() - g_shown_at).count();
    const float     at = seconds / kSweepSeconds - static_cast<float>(static_cast<int>(seconds / kSweepSeconds));
    const int       width = track.right - track.left;
    const int       bar = width / 4;
    const int       left = track.left - bar + static_cast<int>(at * static_cast<float>(width + bar));
    fill(dc, {std::max<LONG>(left, track.left), track.top, std::min<LONG>(left + bar, track.right), track.bottom}, tok::accent);
}

void paint_card(HWND hwnd) {
    PAINTSTRUCT ps;
    const HDC   dc = BeginPaint(hwnd, &ps);
    RECT        client;
    GetClientRect(hwnd, &client);
    const HDC     memory = CreateCompatibleDC(dc);
    const HBITMAP bitmap = CreateCompatibleBitmap(dc, client.right, client.bottom);
    const HGDIOBJ previous = SelectObject(memory, bitmap);
    POINT         mouse{};
    GetCursorPos(&mouse);
    ScreenToClient(hwnd, &mouse);
    draw_card(memory, client, mouse);
    BitBlt(dc, 0, 0, client.right, client.bottom, memory, 0, 0, SRCCOPY);
    SelectObject(memory, previous);
    DeleteObject(bitmap);
    DeleteDC(memory);
    EndPaint(hwnd, &ps);
}

LRESULT CALLBACK card_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == WM_PAINT) {
        paint_card(hwnd);
        return 0;
    }
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (msg == WM_LBUTTONUP && g_can_cancel) {
        RECT client;
        GetClientRect(hwnd, &client);
        const RECT button = cancel_button(client);
        if (PtInRect(&button, {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)})) g_cancel_asked = true;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

// Over the middle of the editor's window, wherever that is now.
void place_card() {
    RECT client;
    GetClientRect(main_window(), &client);
    POINT centre{(client.right - client.left) / 2, (client.bottom - client.top) / 2};
    ClientToScreen(main_window(), &centre);
    const int  width = static_cast<int>(px(360));
    const int  height = static_cast<int>(px(84));
    const RECT want{centre.x - width / 2, centre.y - height / 2, centre.x - width / 2 + width, centre.y - height / 2 + height};
    RECT       now;
    if (g_card != nullptr && GetWindowRect(g_card, &now) && EqualRect(&now, &want)) return;
    if (g_card != nullptr) {
        SetWindowPos(g_card, nullptr, want.left, want.top, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
        return;
    }
    static const ATOM registered = [] {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof wc;
        wc.lpfnWndProc = card_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_APPSTARTING);
        wc.lpszClassName = kCardClass;
        return RegisterClassExW(&wc);
    }();
    if (registered == 0) return;
    g_font = CreateFontW(-static_cast<int>(px(15)), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                         CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    g_shown_at = Clock::now();
    g_card = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, kCardClass, L"", WS_POPUP, want.left, want.top, width, height,
                             main_window(), nullptr, GetModuleHandleW(nullptr), nullptr);
    if (g_card != nullptr) ShowWindow(g_card, SW_SHOWNOACTIVATE);
}

// A press or key now was meant for the map that is going away. Releases still pass, or a button would stay held.
bool is_press(const MSG& msg) {
    switch (msg.message) {
        case WM_SYSKEYDOWN: return msg.wParam != VK_F4;   // Alt+F4 closes the window
        case WM_KEYDOWN:
        case WM_CHAR:
        case WM_SYSCHAR:
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN:
        case WM_MBUTTONDBLCLK:
        case WM_XBUTTONDOWN:
        case WM_XBUTTONDBLCLK:
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL: return true;
        default: return false;
    }
}

// Its own thread: the editor's builds the opened map for seconds and answers nothing meanwhile.
void run_card(std::stop_token stop) {
    while (!stop.stop_requested()) {
        MsgWaitForMultipleObjects(0, nullptr, FALSE, kTickMs, QS_ALLINPUT);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        if (IsIconic(main_window())) continue;
        place_card();
        if (g_card != nullptr) InvalidateRect(g_card, nullptr, FALSE);
    }
    if (g_card != nullptr) DestroyWindow(std::exchange(g_card, nullptr));
    if (g_font != nullptr) DeleteObject(std::exchange(g_font, nullptr));
}

// Until `done`, or until `cancel` was asked for and says true: then false. WM_QUIT is handed back, so the main loop sees it.
bool answer_messages_until(HANDLE done, const std::function<bool()>& cancel) {
    const Clock::time_point started = Clock::now();
    std::optional<int>      quit;
    bool                    cancelled = false;
    g_cancel_asked = false;
    g_can_cancel = static_cast<bool>(cancel);
    // Asked on its own: while a message waits, MsgWaitForMultipleObjects reports that and never the event.
    while (WaitForSingleObject(done, 0) != WAIT_OBJECT_0) {
        MsgWaitForMultipleObjects(1, &done, FALSE, kTickMs, QS_ALLINPUT);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) quit = static_cast<int>(msg.wParam);
            else if (!is_press(msg)) DispatchMessageW(&msg);
            else if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) g_cancel_asked = true;
        }
        if (g_can_cancel && g_cancel_asked) {
            g_can_cancel = false;
            cancelled = cancel();
            if (cancelled) break;
        }
        if (!g_card_thread.joinable() && Clock::now() - started >= kShowAfter) g_card_thread = std::jthread(run_card);
    }
    g_can_cancel = false;
    if (quit) PostQuitMessage(*quit);
    return !cancelled;
}

}  // namespace

void set_opening_window(OpeningWindow window) {
    g_window = std::move(window);
    g_main_thread = GetCurrentThreadId();
}

void set_opening_name(std::string name) {
    const std::lock_guard lock(g_opening_mutex);
    g_opening = {.name = std::move(name)};
}

void set_opening_title(std::string title) {
    const std::lock_guard lock(g_opening_mutex);
    g_opening = {.title = std::move(title)};
}

bool run_behind_opening_card(std::function<void()> work, const std::function<bool()>& cancel) {
    StageTimer   t{"open: behind the card"};
    const bool   here = g_waiting || GetCurrentThreadId() != g_main_thread || !IsWindowVisible(main_window());
    const HANDLE event = here ? nullptr : CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (event == nullptr) {
        work();
        return true;
    }
    // Shared with the worker, which may outlive a cancelled wait.
    const std::shared_ptr<void> done(event, CloseHandle);
    const auto                  task = std::make_shared<std::packaged_task<void()>>(std::move(work));
    std::future<void>           job = task->get_future();
    ui::app_detach([task, done, names = foundation::ScopedIdNamer::current()] {
        const foundation::ScopedIdNamer scope(names);
        (*task)();
        SetEvent(done.get());
    });
    g_waiting = true;
    const bool ended = answer_messages_until(event, cancel);
    g_waiting = false;
    if (g_window.finished) g_window.finished(std::exchange(g_close_asked, false));
    if (ended) job.get();
    return ended;
}

bool map_is_opening() { return g_waiting; }
void note_close_while_opening() { g_close_asked = true; }

void hide_opening_card() {
    if (g_card_thread.joinable()) {
        g_card_thread.request_stop();
        // The card belongs to the editor's window: closing it may send that window a message, which this thread answers.
        HANDLE ended = g_card_thread.native_handle();
        while (MsgWaitForMultipleObjects(1, &ended, FALSE, INFINITE, QS_SENDMESSAGE) != WAIT_OBJECT_0) {
            MSG msg;
            PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
        }
        g_card_thread.join();
    }
    const std::lock_guard lock(g_opening_mutex);
    if (g_opening.name.empty() && g_opening.title.empty()) return;
    if (!g_opening.name.empty()) note_wait(g_opening.key(), g_opening.seconds());
    g_opening = {};
}

}  // namespace echo::shell
