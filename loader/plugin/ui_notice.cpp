#include "ui_notice.hpp"

#include <windows.h>

#include <intrin.h>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <utility>

#ifdef EMK2_MUTANT_STATIC_USER32
#pragma comment(lib, "user32.lib")
#endif

namespace echo::maploader {

namespace {

using FnMessageBoxW = int(WINAPI*)(HWND, LPCWSTR, LPCWSTR, UINT);

constexpr wchar_t kCaption[] = L"Echo VR custom maps";
constexpr UINT    kNoticeStyle = MB_OK | MB_ICONINFORMATION | MB_TOPMOST;
constexpr UINT    kBlockStyle = MB_OK | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND;

// x64 PEB::LoaderLock, the RTL_CRITICAL_SECTION every DllMain runs under.
constexpr std::size_t kPebLoaderLockOffset = 0x110;

SRWLOCK     g_lock = SRWLOCK_INIT;
NoticeQueue g_queue;             // g_lock
bool        g_helper_running = false;  // g_lock
LogSink     g_log;               // g_lock

class Exclusive {
public:
    Exclusive() noexcept { AcquireSRWLockExclusive(&g_lock); }
    ~Exclusive() { ReleaseSRWLockExclusive(&g_lock); }
    Exclusive(const Exclusive&) = delete;
    Exclusive& operator=(const Exclusive&) = delete;
};

void emit(const LogSink& log, const std::string& line) noexcept {
    if (!log) return;
    try {
        log(line);
    } catch (...) {
    }
}

std::wstring widen(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
    return out;
}

std::string hex16(std::uint64_t v) {
    char text[24];
    std::snprintf(text, sizeof text, "0x%016llX", static_cast<unsigned long long>(v));
    return text;
}

FnMessageBoxW resolve_message_box() noexcept {
#ifdef EMK2_MUTANT_STATIC_USER32
    return &MessageBoxW;
#else
    const HMODULE user32 = LoadLibraryW(L"user32.dll");
    return user32 ? reinterpret_cast<FnMessageBoxW>(GetProcAddress(user32, "MessageBoxW")) : nullptr;
#endif
}

// Empty means the queue is drained, and then the helper is marked stopped under the same lock, so a
// line queued after this point starts a new helper at the next flush.
std::vector<std::wstring> take_or_stop() noexcept {
    Exclusive lock;
    std::vector<std::wstring> lines;
    try {
        lines = g_queue.take();
    } catch (...) {
        lines.clear();
    }
    if (lines.empty()) g_helper_running = false;
    return lines;
}

DWORD WINAPI notice_thread(void*) {
    LogSink log;
    {
        Exclusive lock;
        try {
            log = g_log;
        } catch (...) {
        }
    }
    const FnMessageBoxW box = resolve_message_box();
    if (!box) emit(log, "loader.notice.ui unavailable: user32.dll or MessageBoxW could not be resolved; the lines are in this log only");
    for (std::vector<std::wstring> lines = take_or_stop(); !lines.empty(); lines = take_or_stop()) {
        try {
            emit(log, "loader.notice " + std::to_string(lines.size()) + " lines");
            if (box) box(nullptr, notice_box_text(lines).c_str(), kCaption, kNoticeStyle);
        } catch (...) {
        }
    }
    return 0;
}

DWORD WINAPI block_box_thread(void* param) {
    const std::unique_ptr<std::wstring> text(static_cast<std::wstring*>(param));
    const FnMessageBoxW box = resolve_message_box();
    if (!box) return 0;
    return box(nullptr, text->c_str(), kCaption, kBlockStyle) != 0 ? 1 : 0;
}

// The outcome word of loader.block.ui. The caller terminates the process next, so on a timeout the
// helper still owns its text and is never joined.
std::string show_block_box(const BlockInfo& info, std::uint32_t wait_cap_ms) {
    // A helper started here could not even begin running until this thread released the lock.
    if (loader_lock_held()) return "unavailable: block_and_exit ran under the loader lock";
    auto text = std::make_unique<std::wstring>(block_box_text(info));
    const HANDLE thread = CreateThread(nullptr, 0, block_box_thread, text.get(), 0, nullptr);
    if (!thread) {
        const DWORD error = GetLastError();
        return "unavailable: CreateThread failed, error " + std::to_string(error);
    }
    text.release();
    const DWORD waited = WaitForSingleObject(thread, wait_cap_ms);
    DWORD shown = 0;
    if (waited == WAIT_OBJECT_0) GetExitCodeThread(thread, &shown);
    CloseHandle(thread);
    if (waited == WAIT_FAILED) return "unavailable: the wait on the box thread failed";
    if (waited != WAIT_OBJECT_0) return "timeout after " + std::to_string(wait_cap_ms) + " ms";
    return shown == 1 ? "shown" : "unavailable: user32.dll or MessageBoxW could not be resolved";
}

bool ascii_iequal_unquoted(std::wstring_view token, std::wstring_view word) noexcept {
    std::size_t matched = 0;
    for (const wchar_t c : token) {
        if (c == L'"') continue;
        if (matched == word.size()) return false;
        const wchar_t lower = (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c;
        if (lower != word[matched++]) return false;
    }
    return matched == word.size();
}

}  // namespace

bool headless(std::wstring_view command_line) noexcept {
    std::size_t i = 0;
    while (i < command_line.size()) {
        while (i < command_line.size() && (command_line[i] == L' ' || command_line[i] == L'\t')) ++i;
        const std::size_t start = i;
        bool quoted = false;
        while (i < command_line.size() && (quoted || (command_line[i] != L' ' && command_line[i] != L'\t'))) {
            if (command_line[i] == L'"') quoted = !quoted;
            ++i;
        }
        const std::wstring_view token = command_line.substr(start, i - start);
        if (ascii_iequal_unquoted(token, L"-headless") || ascii_iequal_unquoted(token, L"-server")) return true;
    }
    return false;
}

bool headless() noexcept {
    return headless(GetCommandLineW());
}

bool loader_lock_held() noexcept {
    const auto* peb = reinterpret_cast<const std::uint8_t*>(__readgsqword(0x60));
    const auto* loader_lock = *reinterpret_cast<const RTL_CRITICAL_SECTION* const*>(peb + kPebLoaderLockOffset);
    return loader_lock != nullptr &&
           reinterpret_cast<DWORD_PTR>(loader_lock->OwningThread) == static_cast<DWORD_PTR>(GetCurrentThreadId());
}

bool NoticeQueue::push(std::wstring line) {
    if (std::find(lines_.begin(), lines_.end(), line) != lines_.end()) return false;
    lines_.push_back(std::move(line));
    return true;
}

std::vector<std::wstring> NoticeQueue::take() {
    std::vector<std::wstring> unshown(lines_.begin() + static_cast<std::ptrdiff_t>(shown_), lines_.end());
    shown_ = lines_.size();
    return unshown;
}

std::wstring notice_box_text(const std::vector<std::wstring>& lines) {
    std::wstring text;
    for (const std::wstring& line : lines) {
        if (!text.empty()) text += L"\n\n";
        text += line;
    }
    return text;
}

std::wstring block_box_text(const BlockInfo& info) {
    if (info.kind == BlockInfo::Kind::Refused) {
        return widen(info.refusal) + L"\n\nThe level can't load without this map, so Echo VR closes now.";
    }
    const std::wstring played = widen(info.played);
    if (info.kind == BlockInfo::Kind::Unknown) {
        return L"The custom map loader could not check whether files changed by '" + played +
               L"' are still loaded. Restart the game to continue.";
    }
    const std::wstring files = info.resident == 1 ? L" game file that is still loaded. "
                                                  : L" game files that are still loaded. ";
    const std::wstring restart = info.target_is_map ? L"Restart the game to play '" + widen(info.level_label) + L"'."
                                                    : L"Restart the game to play normal matches.";
    return L"This game session played the custom map '" + played + L"', which changed " +
           std::to_wstring(info.resident) + files + restart;
}

std::string block_log_line(const BlockInfo& info) {
    std::string line = "loader.block kind=";
    if (info.kind == BlockInfo::Kind::Refused) {
        line += "refused level=" + hex16(info.level) + ": " + info.refusal;
    } else {
        line += info.kind == BlockInfo::Kind::Unknown ? "unknown" : "conflict";
        line += " level=" + hex16(info.level) + " (" + info.level_label + ") played=" + info.played +
                " resident=" + std::to_string(info.resident) + " keys:";
        const std::size_t shown = std::min<std::size_t>(info.sample.size(), 5);
        for (std::size_t i = 0; i < shown; ++i) {
            line += ' ' + hex16(info.sample[i].first) + ':' + hex16(info.sample[i].second);
        }
        if (shown == 0) line += " none";
    }
    char exit_code[16];
    std::snprintf(exit_code, sizeof exit_code, "0x%X", static_cast<unsigned>(kBlockExitCode));
    line += " exit=";
    line += exit_code;
    return line;
}

void set_notice_log(LogSink log) {
    Exclusive lock;
    g_log = std::move(log);
}

void queue_notice(std::wstring line) {
    Exclusive lock;
    g_queue.push(std::move(line));
}

void flush_notices() noexcept {
    try {
        LogSink                   log;
        std::vector<std::wstring> headless_lines;
        const bool                no_ui = headless();
        {
            Exclusive lock;
            log = g_log;
            if (g_helper_running || !g_queue.pending()) return;
            if (loader_lock_held()) {
                emit(log, "loader.notice.deferred flush_notices ran under the loader lock; the lines wait for the next level fire");
                return;
            }
            if (no_ui) {
                headless_lines = g_queue.take();
            } else {
                g_helper_running = true;
            }
        }
        if (no_ui) {
            emit(log, "loader.notice " + std::to_string(headless_lines.size()) + " lines (headless: log only)");
            return;
        }
        const HANDLE thread = CreateThread(nullptr, 0, notice_thread, nullptr, 0, nullptr);
        if (thread) {
            CloseHandle(thread);
            return;
        }
        const DWORD error = GetLastError();
        {
            Exclusive lock;
            g_helper_running = false;
        }
        emit(log, "loader.notice.ui unavailable: CreateThread failed, error " + std::to_string(error) +
                      "; the lines stay queued for the next level fire");
    } catch (...) {
    }
}

void block_and_exit(const BlockInfo& info, const LogSink& log, std::uint32_t wait_cap_ms) {
    try {
        emit(log, block_log_line(info));
        if (!headless()) emit(log, "loader.block.ui " + show_block_box(info, wait_cap_ms));
    } catch (...) {
    }
    TerminateProcess(GetCurrentProcess(), kBlockExitCode);
    ExitProcess(kBlockExitCode);
}

}  // namespace echo::maploader
