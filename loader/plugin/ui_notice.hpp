#pragma once

// In-game notices and the block exit (D2c section 8.6). user32 is never imported: MessageBoxW is resolved
// with LoadLibraryW + GetProcAddress on a helper thread, and no thread is ever created in DllMain.
// A headless process (-headless or -server on the command line) only logs.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <echo/distribution/kfclvl_format.hpp>

#include "level_session.hpp"
#include "log_sink.hpp"

namespace echo::maploader {

inline constexpr std::uint32_t kBlockExitCode = kfclvl::format2::kBlockExitCode;
inline constexpr std::uint32_t kBlockWaitCapMs = 60000;

bool headless() noexcept;

// Cold; start() may call it (it only appends). Sources: wrong-format files
// (kfclvl::format2::wrong_format_sentence), shadowed same-level files, a replacement whose adds did
// not mount.
void queue_notice(std::wstring line);

// At the first level fire: starts the helper once, which shows every queued line in one box. Nobody
// waits on it.
void flush_notices() noexcept;

// Before o_LevelLoad: log `loader.block kind=... exit=0xEC19` and flush it, show the box on a helper
// thread unless headless (wait at most wait_cap_ms; log loader.block.ui shown|timeout|unavailable),
// then TerminateProcess(GetCurrentProcess(), kBlockExitCode).
[[noreturn]] void block_and_exit(const BlockInfo& info, const LogSink& log, std::uint32_t wait_cap_ms = kBlockWaitCapMs);

// Where the notice bookkeeping lines go (loader.notice ...). Set once, before the first level fire.
void set_notice_log(LogSink log);

// The pure pieces behind the calls above.
bool headless(std::wstring_view command_line) noexcept;

// True on the thread that holds the process loader lock (inside any DllMain).
bool loader_lock_held() noexcept;

// Queue order; each distinct line is shown at most once per process.
class NoticeQueue {
public:
    bool push(std::wstring line);
    std::vector<std::wstring> take();
    bool pending() const noexcept { return shown_ < lines_.size(); }

private:
    std::vector<std::wstring> lines_;
    std::size_t               shown_ = 0;
};

std::wstring notice_box_text(const std::vector<std::wstring>& lines);
std::wstring block_box_text(const BlockInfo& info);
std::string  block_log_line(const BlockInfo& info);

}  // namespace echo::maploader
