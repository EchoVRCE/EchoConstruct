#pragma once

// The evidence channel. Both DLLs write ENG-Harness "capture v1" lines, because for the mount there
// is no other witness: AddManifestPackage appears in 0 of 322 real r14 logs (EH-7), so its return
// code exists only in the record the mounting DLL keeps. That record is therefore not debug output;
// it is the measurement, and it is written in the exact format tools/engine-harness parses.
//
//   ## ENG-Harness capture v1 -- raw evidence, no verdicts.
//   ## seq<TAB>t_ns<TAB>kind<TAB>subject<TAB>text<TAB>blob_hex
//   <seq><TAB><t_ns><TAB><kind><TAB><subject><TAB><text><TAB><hex>
//
// Tabs, newlines, carriage returns and backslashes in subject/text are escaped \t \n \r \\ and
// nothing else is transformed -- eng::Capture::parse rejects any other escape. loader_selftest
// round-trips this writer's output through that parser, so the compatibility is measured and not
// asserted.

#include <cstdint>
#include <string>
#include <string_view>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace echo::loader {

// eng::EventKind, by the names eng::event_kind_name emits. The parser refuses any other spelling,
// so these strings are a wire format: they are copied from the harness, never invented here.
enum class EventKind {
    Marker,
    ProbeInstall,
    ChainResolve,
    LogLine,
    MountAttempt,
    MountResult,
    ResourceResolve,
    HostDefect,
    RayCast,
};

const char* event_kind_name(EventKind) noexcept;

// Appends escaped `s` to `out`, exactly as eng::record.cpp escape_into does.
void escape_into(std::string& out, std::string_view s);

class Evidence {
public:
    ~Evidence();

    Evidence(const Evidence&)            = delete;
    Evidence& operator=(const Evidence&) = delete;
    Evidence() = default;

    // Creates <dir>/<stem>.<pid>.capture.tsv and writes the two header lines. Returns false and
    // leaves the object inert -- every later call is a silent no-op -- if the file cannot be made.
    bool open(const wchar_t* dir, const wchar_t* stem);
    bool is_open() const noexcept { return handle_ != INVALID_HANDLE_VALUE; }

    const std::wstring& path() const noexcept { return path_; }

    void append(EventKind, std::string_view subject, std::string_view text);
    void append_blob(EventKind, std::string_view subject, std::string_view text, const void* blob,
                     std::size_t blob_len);

    // Forces the OS to commit what has been written. WriteFile already survives a process crash, so
    // this is only for the events whose loss would cost a launch: the mount result, and install.
    void checkpoint();

private:
    void write_line(EventKind, std::string_view subject, std::string_view text, const void* blob,
                    std::size_t blob_len);

    HANDLE           handle_{INVALID_HANDLE_VALUE};
    CRITICAL_SECTION lock_{};
    bool             lock_ready_{false};
    std::uint64_t    next_seq_{0};
    std::int64_t     qpc_origin_{0};
    double           qpc_to_ns_{0.0};
    std::wstring     path_;
};

}  // namespace echo::loader
