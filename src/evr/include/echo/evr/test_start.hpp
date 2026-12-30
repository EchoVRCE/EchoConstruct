#pragma once
// What EVR-Runtime needs so that Play can start the installed game offline on a map, and how all of it goes away again:
// our small plugin in plugins\local, and "dev": true in plugins\config.json, without which the runtime skips that folder.
//
// A note in our own data folder says what was changed, so a crash or a killed editor doesn't leave anything behind:
// end_left_over_test_starts puts it back when the editor starts next.

#include <filesystem>
#include <vector>

#include <echo/evr/evr_runtime.hpp>

namespace echo::evr {

inline constexpr std::wstring_view kTestStartDll = L"EchoConstructTestStart.dll";
inline constexpr std::wstring_view kTestStartLog = L"EchoConstructTestStart.log";   // the plugin writes it beside itself

// Refused while a game runs, without a complete EVR-Runtime, while nEVR is there, when plugins\local has a file of that name
// that isn't ours, and when the developer setting would switch on somebody else's plugins too. A refusal changes nothing.
Problem begin_test_start(const std::filesystem::path& bin, const std::filesystem::path& our_dll, const Seams&);

// Takes back exactly what begin_test_start did here; ok when there is nothing to take back. Refused with GameRunning while
// a game runs or another running editor began the test, with NotAGameFolder while the folder can't be reached, and when a
// file can't be changed: the note stays and a later call finishes the work.
Problem end_test_start(const std::filesystem::path& bin, const Seams&);

// For a note that can't be read any more, which would block every later test start here: takes our plugin out by its
// contents, and "dev" unless another plugin needs it, and sets the note aside. Does nothing when the note is fine.
Problem mend_test_start(const std::filesystem::path& bin, const std::filesystem::path& our_dll, const Seams&);

// The game folders whose test start was never ended, apart from those of another running editor.
std::vector<std::filesystem::path> left_over_test_starts(const Seams&);

// The same for every game folder with a note. The first problem, after trying them all.
Problem end_left_over_test_starts(const Seams&);

bool game_is_running(const Seams& = {});   // any Echo VR on this PC, whoever started it

std::filesystem::path test_start_log(const std::filesystem::path& bin);

}  // namespace echo::evr
