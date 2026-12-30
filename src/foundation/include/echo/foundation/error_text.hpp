#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// The SDK's own spelling and guard, so this header needs no <windows.h> and agrees with it either way round.
#ifndef _HRESULT_DEFINED
#define _HRESULT_DEFINED
typedef long HRESULT;
#endif

namespace echo::foundation {

// An HRESULT in words, for display (FWR-82, FWR-83): the named text of a D3D12, DXGI or WIC code, else the system's
// own message in the user's language, else "Unknown error". A success code, or a code whose system text is the
// success text, also reads "Unknown error", so the words never contradict a failure (FWR-86). It never holds the
// number. Sentence case with no trailing full stop; failure_text and with_cause put it inside a sentence. A Win32
// error code goes in as HRESULT_FROM_WIN32(code). Safe from any thread.
std::string error_text(HRESULT hr);

// "<kind> failed: <cause>", or "<kind> failed" when the code has no words (a success code where a failure happened,
// or a code with no message). The code is noted under `kind`.
std::string failure_text(std::string_view kind, HRESULT hr);

// `sentence` + ": <cause>", or `sentence` alone when the code has no words. The code is noted under `context`.
std::string with_cause(std::string_view sentence, std::string_view context, HRESULT hr);

// The cause alone, for a sentence the caller ends: "an unknown error" when the code has no words. The code is noted.
std::string cause_text(std::string_view context, HRESULT hr);

// The number behind a failure the user read in words, kept as "<context>: error code 0x887A0005". Never a label: the
// shell drains these lines into its log, its log file and so "Copy diagnostics" (FWR-82, FWR-86). The last
// kErrorCodesKept are kept. Safe from any thread.
inline constexpr std::size_t kErrorCodesKept = 256;
void note_error_code(std::string_view context, HRESULT hr);
// The lines noted after `cursor` (start it at 0) that are still kept, oldest first; `cursor` moves past them.
std::vector<std::string> error_codes_after(std::uint64_t& cursor);

// A log line as the in-app Log panel shows it: every code note_error_code wrote reads as its cause instead, so the
// panel, which is user text, holds words only, while the log file and "Copy diagnostics" keep the number (FWR-86).
std::string worded_error_codes(std::string_view line);

}  // namespace echo::foundation
