#include "echo_evidence.hpp"

#include <cstdio>

namespace echo::loader {
namespace {

void append_u64(std::string& out, std::uint64_t v) {
    char buf[24];
    std::size_t n = 0;
    do { buf[n++] = static_cast<char>('0' + (v % 10)); v /= 10; } while (v != 0);
    while (n != 0) out += buf[--n];
}

constexpr char kHex[] = "0123456789abcdef";

}  // namespace

const char* event_kind_name(EventKind k) noexcept {
    switch (k) {
        case EventKind::Marker:          return "marker";
        case EventKind::ProbeInstall:    return "probe-install";
        case EventKind::ChainResolve:    return "chain-resolve";
        case EventKind::LogLine:         return "log-line";
        case EventKind::MountAttempt:    return "mount-attempt";
        case EventKind::MountResult:     return "mount-result";
        case EventKind::ResourceResolve: return "resource-resolve";
        case EventKind::HostDefect:      return "host-defect";
        case EventKind::RayCast:         return "raycast";
    }
    return "unknown";
}

void escape_into(std::string& out, std::string_view s) {
    for (char c : s) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '\t': out += "\\t";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            default:   out += c;      break;
        }
    }
}

Evidence::~Evidence() {
    if (handle_ != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(handle_);
        CloseHandle(handle_);
        handle_ = INVALID_HANDLE_VALUE;
    }
    if (lock_ready_) {
        DeleteCriticalSection(&lock_);
        lock_ready_ = false;
    }
}

bool Evidence::open(const wchar_t* dir, const wchar_t* stem) {
    if (dir == nullptr || dir[0] == L'\0' || stem == nullptr || stem[0] == L'\0') return false;

    // A directory that cannot be made is a directory the evidence would be silently discarded into.
    CreateDirectoryW(dir, nullptr);

    wchar_t name[MAX_PATH];
    const int n = _snwprintf_s(name, MAX_PATH, _TRUNCATE, L"%s\\%s.%lu.capture.tsv", dir, stem,
                               GetCurrentProcessId());
    if (n < 0) return false;

    handle_ = CreateFileW(name, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                          FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle_ == INVALID_HANDLE_VALUE) return false;
    path_.assign(name);

    InitializeCriticalSection(&lock_);
    lock_ready_ = true;

    LARGE_INTEGER freq{}, origin{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&origin);
    qpc_origin_ = origin.QuadPart;
    qpc_to_ns_  = freq.QuadPart > 0 ? 1e9 / static_cast<double>(freq.QuadPart) : 0.0;

    // Byte for byte what eng::Capture::serialise emits, so the harness's own parser reads this file.
    static constexpr char kHeader[] =
        "## ENG-Harness capture v1 -- raw evidence, no verdicts.\n"
        "## seq\tt_ns\tkind\tsubject\ttext\tblob_hex\n";
    DWORD written = 0;
    WriteFile(handle_, kHeader, static_cast<DWORD>(sizeof(kHeader) - 1), &written, nullptr);

    // t_ns is monotonic from this instant, which is meaningless on its own. Anchor it to UTC so an
    // event can be lined up against the engine's own log and against the RenderDoc capture.
    SYSTEMTIME utc{};
    GetSystemTime(&utc);
    char anchor[192];
    _snprintf_s(anchor, sizeof anchor, _TRUNCATE,
                "t_ns=0 is %04u-%02u-%02uT%02u:%02u:%02u.%03uZ qpc_hz=%lld pid=%lu",
                utc.wYear, utc.wMonth, utc.wDay, utc.wHour, utc.wMinute, utc.wSecond,
                utc.wMilliseconds, static_cast<long long>(freq.QuadPart), GetCurrentProcessId());
    append(EventKind::Marker, "loader.clock", anchor);
    return true;
}

void Evidence::append(EventKind kind, std::string_view subject, std::string_view text) {
    write_line(kind, subject, text, nullptr, 0);
}

void Evidence::append_blob(EventKind kind, std::string_view subject, std::string_view text,
                           const void* blob, std::size_t blob_len) {
    write_line(kind, subject, text, blob, blob_len);
}

void Evidence::write_line(EventKind kind, std::string_view subject, std::string_view text,
                          const void* blob, std::size_t blob_len) {
    if (handle_ == INVALID_HANDLE_VALUE) return;

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const auto t_ns = static_cast<std::uint64_t>(
        static_cast<double>(now.QuadPart - qpc_origin_) * qpc_to_ns_);

    std::string line;
    line.reserve(subject.size() + text.size() + blob_len * 2 + 64);

    EnterCriticalSection(&lock_);
    append_u64(line, next_seq_++);
    line += '\t';
    append_u64(line, t_ns);
    line += '\t';
    line += event_kind_name(kind);
    line += '\t';
    escape_into(line, subject);
    line += '\t';
    escape_into(line, text);
    line += '\t';
    const auto* bytes = static_cast<const unsigned char*>(blob);
    for (std::size_t i = 0; i < blob_len; ++i) {
        line += kHex[bytes[i] >> 4];
        line += kHex[bytes[i] & 0x0F];
    }
    line += '\n';

    DWORD written = 0;
    WriteFile(handle_, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
    LeaveCriticalSection(&lock_);
}

void Evidence::checkpoint() {
    if (handle_ == INVALID_HANDLE_VALUE) return;
    EnterCriticalSection(&lock_);
    FlushFileBuffers(handle_);
    LeaveCriticalSection(&lock_);
}

}  // namespace echo::loader
