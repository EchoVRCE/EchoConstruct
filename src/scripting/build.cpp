#include <echo/scripting/build.hpp>

#include <echo/foundation/app_data.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace echo::script {
namespace {

namespace fs = std::filesystem;

Diagnostic block(std::string code, std::string subject, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.subject = std::move(subject);
    d.message = std::move(message);
    return d;
}

std::string utf8(const fs::path& p) {
    const std::u8string s = p.u8string();
    return std::string(s.begin(), s.end());
}

std::wstring environment_variable(const wchar_t* name) {
    const DWORD n = GetEnvironmentVariableW(name, nullptr, 0);
    if (n == 0) return {};
    std::wstring v(n, L'\0');
    v.resize(GetEnvironmentVariableW(name, v.data(), n));
    return v;
}

std::string last_error_text() {
    const DWORD code = GetLastError();
    char* text = nullptr;
    FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                       FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, code, 0, reinterpret_cast<char*>(&text), 0, nullptr);
    std::string s = text ? text : "unknown error";
    LocalFree(text);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    return s + " (Windows error " + std::to_string(code) + ")";
}

// Quotes one argument the way CommandLineToArgvW and the MSVC runtime split it back apart.
void append_argument(std::wstring& cmd, const std::wstring& arg) {
    if (!cmd.empty()) cmd += L' ';
    if (!arg.empty() && arg.find_first_of(L" \t\"") == std::wstring::npos) {
        cmd += arg;
        return;
    }
    cmd += L'"';
    std::size_t backslashes = 0;
    for (const wchar_t c : arg) {
        if (c == L'\\') {
            ++backslashes;
            continue;
        }
        cmd.append(c == L'"' ? backslashes * 2 + 1 : backslashes, L'\\');
        backslashes = 0;
        cmd += c;
    }
    cmd.append(backslashes * 2, L'\\');
    cmd += L'"';
}

constexpr std::chrono::seconds kLookupTimeLimit{120};   // vswhere

std::atomic<u64> g_compiler_invocations{0};
thread_local const std::atomic<bool>* t_cancel = nullptr;
std::atomic<int>         g_awaited{0};   // living ScopedToolsAwaited
std::atomic<std::size_t> g_scripts_done{0}, g_scripts_total{0};

struct ProcessOutput {
    DWORD       exit_code{};
    std::string text;   // stdout and stderr, interleaved as the tool wrote them
    bool        timed_out{};   // still running at the deadline, so it was terminated
};

// Runs a tool to completion and captures everything it prints. `environment` is a CreateProcess
// environment block; null inherits ours.
std::optional<ProcessOutput> run_captured(const fs::path& exe, const std::vector<std::wstring>& args,
                                          const fs::path& cwd, const std::wstring* environment,
                                          std::chrono::seconds time_limit, std::string& why_not, DWORD priority = IDLE_PRIORITY_CLASS) {
    if (priority == IDLE_PRIORITY_CLASS && g_awaited > 0) priority = BELOW_NORMAL_PRIORITY_CLASS;
    SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    HANDLE read_end = nullptr;
    HANDLE write_end = nullptr;
    if (!CreatePipe(&read_end, &write_end, &inheritable, 1 << 16)) {
        why_not = "could not create a pipe: " + last_error_text();
        return std::nullopt;
    }
    SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);

    std::wstring cmd;
    append_argument(cmd, exe.wstring());
    for (const std::wstring& a : args) append_argument(cmd, a);

    // The child inherits the pipe and nothing else. Without the list it would also inherit any
    // pipe another editor thread has open for its own child, and our read would then wait for
    // that unrelated process to exit.
    SIZE_T list_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &list_size);
    std::vector<unsigned char> list_storage(list_size);
    const auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(list_storage.data());
    const bool listed =
        InitializeProcThreadAttributeList(attributes, 1, 0, &list_size) &&
        UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &write_end,
                                  sizeof(write_end), nullptr, nullptr);

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdOutput = write_end;
    si.StartupInfo.hStdError = write_end;
    si.lpAttributeList = attributes;
    PROCESS_INFORMATION pi{};
    const BOOL started =
        listed &&
        CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                       CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT | priority,
                       environment ? const_cast<wchar_t*>(environment->c_str()) : nullptr,
                       cwd.empty() ? nullptr : cwd.c_str(), &si.StartupInfo, &pi);
    const std::string start_error = started ? std::string() : last_error_text();
    if (listed) DeleteProcThreadAttributeList(attributes);
    // Our copy of the write end must close, or the read loop below never sees end-of-file.
    CloseHandle(write_end);
    if (!started) {
        CloseHandle(read_end);
        why_not = "could not start " + utf8(exe) + ": " + start_error;
        return std::nullopt;
    }

    // Polled against a deadline rather than read to end-of-file, so a hung tool cannot hang the
    // editor. The exit check comes before the peek: once the tool has exited, everything it wrote
    // is already in the pipe.
    ProcessOutput out;
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(std::chrono::milliseconds(time_limit).count());
    char buf[4096];
    for (;;) {
        const bool exited = WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0;
        DWORD available = 0;
        if (!PeekNamedPipe(read_end, nullptr, 0, nullptr, &available, nullptr)) break;   // all writers closed
        if (available > 0) {
            DWORD got = 0;
            if (!ReadFile(read_end, buf, std::min<DWORD>(available, sizeof(buf)), &got, nullptr)) break;
            out.text.append(buf, got);
            continue;
        }
        if (exited) break;
        if (priority == IDLE_PRIORITY_CLASS && g_awaited > 0) {   // begun ahead of time, and now an export waits for it
            priority = BELOW_NORMAL_PRIORITY_CLASS;
            SetPriorityClass(pi.hProcess, priority);
        }
        const ULONGLONG now = GetTickCount64();
        if (now >= deadline || tool_cancelled()) {
            out.timed_out = true;
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 5000);
            break;
        }
        WaitForSingleObject(pi.hProcess, static_cast<DWORD>(std::min<ULONGLONG>(deadline - now, 20)));
    }
    CloseHandle(read_end);
    GetExitCodeProcess(pi.hProcess, &out.exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return out;
}

// A compiler that ran out of time on a busy PC gets one more try.
std::optional<ProcessOutput> run_compiler(const fs::path& exe, const std::vector<std::wstring>& args, const fs::path& cwd,
                                          const std::wstring* environment, std::chrono::seconds time_limit, std::string& why_not) {
    std::optional<ProcessOutput> run = run_captured(exe, args, cwd, environment, time_limit, why_not);
    if (run && run->timed_out && !tool_cancelled()) run = run_captured(exe, args, cwd, environment, time_limit, why_not);
    return run;
}

// vswhere `-format text`: one "key: value" line per property, each instance starting at instanceId.
std::vector<VsInstance> parse_vswhere_text(std::string_view text) {
    std::vector<VsInstance> out;
    std::size_t start = 0;
    while (start < text.size()) {
        std::size_t end = text.find('\n', start);
        if (end == std::string_view::npos) end = text.size();
        std::string_view line = text.substr(start, end - start);
        start = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.remove_suffix(1);
        const std::size_t colon = line.find(": ");
        if (colon == std::string_view::npos) continue;
        const std::string_view key = line.substr(0, colon);
        const std::string_view value = line.substr(colon + 2);
        if (key == "instanceId") out.emplace_back();
        if (out.empty()) continue;
        if (key == "installationPath") out.back().path = fs::path(std::u8string(value.begin(), value.end()));
        if (key == "installationVersion") out.back().version = value;
        if (key == "productId") out.back().product = value;
    }
    std::erase_if(out, [](const VsInstance& vs) { return vs.path.empty(); });
    return out;
}

// "14.38.33130" -> 33130, for picking the newest build of the pinned version.
unsigned build_number(std::string_view dir_name, std::string_view version) {
    unsigned n = 0;
    const std::string_view rest = dir_name.substr(version.size() + 1);
    std::from_chars(rest.data(), rest.data() + rest.size(), n);
    return n;
}

fs::path default_windows_kits_root() {
    wchar_t     buffer[MAX_PATH];
    DWORD       bytes = sizeof buffer;
    const LONG  read = RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots", L"KitsRoot10",
                                    RRF_RT_REG_SZ | RRF_SUBKEY_WOW6432KEY, nullptr, buffer, &bytes);
    if (read == ERROR_SUCCESS && buffer[0] != L'\0') return fs::path(buffer);
    return fs::path(environment_variable(L"ProgramFiles(x86)")) / "Windows Kits" / "10";
}

// An installed Windows 10/11 SDK leaves its x64 kernel32 import library under Lib\<version>\um\x64.
bool windows_sdk_installed(const fs::path& kits_root) {
    std::error_code ec;
    for (const auto& version : fs::directory_iterator(kits_root / "Lib", ec)) {
        if (fs::is_regular_file(version.path() / "um" / "x64" / "kernel32.lib", ec)) return true;
    }
    return false;
}

// The only symbols the compiler emits calls to on its own that a /NODEFAULTLIB module has to
// supply. rep stosb/movsb are written through intrinsics, because a plain byte loop here would be
// recognised by the optimiser and compiled into a call to the very function it defines.
constexpr std::string_view kFreestandingRuntime = R"(// Written by the EditorMk2 script build.
extern "C" int _fltused = 0;
extern "C" void __stosb(unsigned char*, unsigned char, unsigned long long);
extern "C" void __movsb(unsigned char*, const unsigned char*, unsigned long long);
#pragma intrinsic(__stosb, __movsb)
extern "C" void* memset(void*, int, unsigned long long);
extern "C" void* memcpy(void*, const void*, unsigned long long);
#pragma function(memset, memcpy)
extern "C" void* memset(void* dst, int value, unsigned long long n) {
    __stosb(static_cast<unsigned char*>(dst), static_cast<unsigned char>(value), n);
    return dst;
}
extern "C" void* memcpy(void* dst, const void* src, unsigned long long n) {
    __movsb(static_cast<unsigned char*>(dst), static_cast<const unsigned char*>(src), n);
    return dst;
}
)";

// cl and link see only the toolset and the temp directory. INCLUDE and LIB from a developer prompt
// would let a build pass here that fails on a user's machine with Build Tools alone.
std::wstring toolset_environment(const MsvcToolset& t) {
    std::wstring env;
    const auto put = [&](const wchar_t* key, const std::wstring& value) {
        if (value.empty()) return;
        env += key;
        env += L'=';
        env += value;
        env += L'\0';
    };
    std::error_code ec;
    std::wstring temp = fs::temp_directory_path(ec).wstring();
    while (!temp.empty() && temp.back() == L'\\') temp.pop_back();
    // CreateProcess wants the block sorted, case-insensitively.
    put(L"PATH", t.bin.wstring());
    put(L"SystemRoot", environment_variable(L"SystemRoot"));
    put(L"TEMP", temp);
    put(L"TMP", temp);
    env += L'\0';
    return env;
}

std::string log_tail(const std::string& text, std::size_t max_lines) {
    std::size_t pos = text.size();
    for (std::size_t lines = 0; pos > 0 && lines <= max_lines;) {
        --pos;
        if (text[pos] == '\n') ++lines;
    }
    return pos == 0 ? text : "...\n" + text.substr(pos + 1);
}

constexpr std::string_view kTimedOutText = "Making this script into a game file ran out of time, so the editor stopped. Try again. If it keeps "
                                           "happening, look for antivirus scanning or a nearly full disk.";

std::string still_running_note(std::chrono::seconds limit) {
    return "was still running after " + std::to_string(limit.count()) + " seconds, so the editor stopped it";
}

bool write_file(const fs::path& p, std::string_view bytes) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(f);
}

// ── PE reading for pe_validate ──────────────────────────────────────────────────────────────────

struct PeView {
    std::span<const u8> bytes;

    template <class T>
    std::optional<T> read(std::size_t off) const {
        if (off > bytes.size() || bytes.size() - off < sizeof(T)) return std::nullopt;
        T v;
        std::memcpy(&v, bytes.data() + off, sizeof(T));
        return v;
    }
};

struct PeSectionRow {
    u32 rva{}, virtual_size{}, raw_offset{}, raw_size{}, characteristics{};
};

std::optional<std::size_t> rva_to_offset(const std::vector<PeSectionRow>& sections, u32 rva) {
    for (const PeSectionRow& s : sections) {
        const u32 span = std::max(s.virtual_size, s.raw_size);
        if (rva >= s.rva && rva - s.rva < span) {
            if (rva - s.rva >= s.raw_size) return std::nullopt;
            return static_cast<std::size_t>(s.raw_offset) + (rva - s.rva);
        }
    }
    return std::nullopt;
}

std::optional<std::string> c_string_at(const PeView& pe, std::size_t off) {
    std::string s;
    for (std::size_t i = off; i < pe.bytes.size(); ++i) {
        if (pe.bytes[i] == 0) return s;
        s += static_cast<char>(pe.bytes[i]);
    }
    return std::nullopt;
}

// /Zl keeps default-library names out of the objects and /GS- drops the security cookie; both
// would otherwise pull in the CRT. Stock modules ship a __chkstk that is a bare `ret` (567/567),
// so they never probe the stack; /Gs1000000 generates the same code without needing the stub.
// /Z7 puts debug info in the objects, so no mspdbsrv.
// Reproducible: /Brepro replaces the timestamps and the PDB GUID with content hashes, and
// /PDBALTPATH keeps the work directory's absolute path out of the debug directory, so one graph
// always builds one byte-identical DLL.
std::vector<std::wstring> compile_arguments(const std::wstring& stem) {
    return {L"/nologo", L"/c", L"/O2", L"/GS-", L"/Zl", L"/Gs1000000", L"/Z7", L"/std:c++20", L"/Brepro",
            stem + L".cpp", stem + L".rt.cpp"};
}

std::vector<std::wstring> link_arguments(const std::wstring& stem) {
    return {L"/nologo", L"/DLL", L"/NOENTRY", L"/NODEFAULTLIB", L"/MACHINE:X64", L"/DEBUG", L"/Brepro",
            L"/PDBALTPATH:" + stem + L".pdb",
            // No folding and no dead-code removal: every generated function keeps its own address and
            // PDB name, so a probe hooking one node body cannot also fire on an identical twin.
            L"/INCREMENTAL:NO", L"/OPT:NOREF", L"/OPT:NOICF", L"/NOIMPLIB", L"/NOEXP",
            L"/EXPORT:setup_bindings",
            L"/OUT:" + stem + L".dll", L"/PDB:" + stem + L".pdb",
            stem + L".obj", stem + L".rt.obj"};
}

}  // namespace

std::string script_toolchain_install_help() {
    return "Scripted maps are compiled into a small DLL, and that needs Microsoft's free C++ Build "
           "Tools with the MSVC v14.38 compiler. Only map authors need it. People who play your "
           "map do not, and maps without scripts build fine without it.\n\n"
           "Easiest: in EchoConstruct open Settings, Game, find \"Script tools\" and click \"Install "
           "for me...\". It asks before downloading anything.\n\n" +
           script_toolchain_manual_steps();
}

std::string script_toolchain_manual_steps() {
    const std::string component(kScriptToolsetComponent);
    return "To install it by hand (free from Microsoft, about 3-4 GB of disk space, needs "
           "administrator rights):\n\n"
           "If neither Visual Studio 2022 nor its Build Tools is installed:\n"
           "  1. Open PowerShell as administrator (Start menu, type PowerShell, right-click it, "
           "Run as administrator).\n"
           "  2. Run this command:\n"
           "     winget install --id Microsoft.VisualStudio.2022.BuildTools --exact --override "
           "\"--passive --wait --norestart --add " +
           component + " --add " + std::string(kWindowsSdkComponent) +
           "\"\n\n"
           "If Visual Studio 2022 or its Build Tools is already installed:\n"
           "  1. Open Visual Studio Installer from the Start menu.\n"
           "  2. If it offers Update (anything older than 17.8), click Update and wait for it.\n"
           "  3. Click Modify, open Individual components, search for 14.38, tick \"MSVC v143 - VS "
           "2022 C++ x64/x86 build tools (v14.38-17.8)\", then search for 22621 and tick \"Windows 11 SDK "
           "(10.0.22621.0)\", and click Modify.\n\n"
           "Afterwards click \"Check again\" in Settings > Game > Script tools, or restart EchoConstruct. "
           "Nothing else needs setting up.";
}

std::string script_dll_file_name(Symbol64 asset) {
    char name[32];
    std::snprintf(name, sizeof(name), "%016llx.dll", static_cast<unsigned long long>(asset));
    return name;
}

ScopedToolCancel::ScopedToolCancel(const std::atomic<bool>& cancel) : before_(std::exchange(t_cancel, &cancel)) {}
ScopedToolCancel::~ScopedToolCancel() { t_cancel = before_; }
ScopedToolsAwaited::ScopedToolsAwaited() { ++g_awaited; }
ScopedToolsAwaited::~ScopedToolsAwaited() {
    --g_awaited;
    begin_scripts(0);
}
void begin_scripts(std::size_t total) {
    g_scripts_done = 0;
    g_scripts_total = total;
}
void         script_built() { ++g_scripts_done; }
ScriptsBuilt scripts_built() { return {g_scripts_done, g_scripts_total}; }
bool tool_cancelled() noexcept { return t_cancel != nullptr && *t_cancel; }

bool script_ran_out_of_time(std::span<const Diagnostic> diagnostics) noexcept {
    return std::ranges::any_of(diagnostics, [](const Diagnostic& d) { return d.code == kScriptTimedOut || d.code == kScriptLocked; });
}

ToolchainReport detect_script_toolchain(const ToolsetQuery& q) {
    ToolchainReport report;
    std::string listing;
    if (q.vswhere_output) {
        listing = *q.vswhere_output;
    } else {
        fs::path vswhere = q.vswhere;
        if (vswhere.empty()) {
            vswhere = fs::path(environment_variable(L"ProgramFiles(x86)")) / "Microsoft Visual Studio" /
                      "Installer" / "vswhere.exe";
        }
        std::error_code ec;
        if (!fs::is_regular_file(vswhere, ec)) {
            report.state = ToolchainState::NoVisualStudio;
            return report;
        }
        std::string why;
        // A short lookup. At a compile's idle priority it gets no processor time while the PC is busy.
        const std::optional<ProcessOutput> run = run_captured(
            vswhere, {L"-products", L"*", L"-nologo", L"-format", L"text", L"-utf8"}, {}, nullptr, kLookupTimeLimit, why, NORMAL_PRIORITY_CLASS);
        if (!run) {
            report.problem = "vswhere could not be run: " + why;
            return report;
        }
        if (run->timed_out) {
            report.problem = "vswhere did not answer within " + std::to_string(kLookupTimeLimit.count()) +
                             " seconds and was stopped.";
            return report;
        }
        if (run->exit_code != 0) {
            report.problem = "vswhere failed with exit code " + std::to_string(run->exit_code) + ": " + run->text;
            return report;
        }
        listing = run->text;
    }

    report.instances = parse_vswhere_text(listing);
    const std::string prefix = q.version + ".";
    unsigned best_build = 0;
    bool any_compiler = false;
    fs::path toolset_instance;
    for (VsInstance& vs : report.instances) {
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(vs.path / "VC" / "Tools" / "MSVC", ec)) {
            if (!e.is_directory(ec)) continue;
            const std::string name = utf8(e.path().filename());
            MsvcToolset t{e.path() / "bin" / "Hostx64" / "x64", name};
            if (!fs::is_regular_file(t.cl(), ec) || !fs::is_regular_file(t.link(), ec)) continue;
            vs.msvc.push_back(name);
            any_compiler = true;
            if (name.rfind(prefix, 0) != 0) continue;
            const unsigned build = build_number(name, q.version);
            if (!report.toolset || build > best_build) {
                report.toolset = std::move(t);
                toolset_instance = vs.path;
                best_build = build;
            }
        }
        std::sort(vs.msvc.begin(), vs.msvc.end());
    }
    if (report.toolset && !windows_sdk_installed(q.windows_kits_root.value_or(default_windows_kits_root()))) {
        report.pinned_without_sdk = toolset_instance;
        report.toolset.reset();
        report.state = ToolchainState::NoWindowsSdk;
        return report;
    }
    report.state = report.toolset         ? ToolchainState::Ready
                   : report.instances.empty() ? ToolchainState::NoVisualStudio
                   : any_compiler         ? ToolchainState::WrongVersion
                                          : ToolchainState::NoCompiler;
    return report;
}

std::string toolchain_headline(const ToolchainReport& r, std::string_view version) {
    const std::string want = "MSVC " + std::string(version);
    switch (r.state) {
    case ToolchainState::Ready: return "Script tools ready (MSVC " + r.toolset->version + ").";
    case ToolchainState::WrongVersion: {
        std::string found;
        for (const VsInstance& vs : r.instances) {
            for (const std::string& v : vs.msvc) found += (found.empty() ? "" : ", ") + v;
        }
        return "Script tools not installed: this computer has MSVC " + found + ", but scripts need " + want + ".";
    }
    case ToolchainState::NoCompiler:
        return "Script tools not installed: Visual Studio is here, but without its C++ compiler.";
    case ToolchainState::NoVisualStudio:
        return "Script tools not installed: Microsoft's C++ Build Tools are not on this computer.";
    case ToolchainState::NoWindowsSdk:
        return "Script tools not ready: " + want + " is installed, but it also needs the Windows SDK.";
    case ToolchainState::CheckFailed: break;
    }
    return "Could not check for the script tools: " + r.problem;
}

std::string toolchain_details(const ToolchainReport& r, std::string_view version) {
    const std::string want = "MSVC " + std::string(version);
    std::string text;
    switch (r.state) {
    case ToolchainState::Ready: text = "Scripted maps can be built."; break;
    case ToolchainState::WrongVersion:
        text = "Scripts are built with exactly " + want +
               ", the compiler the editor's scripts were checked against the game's own. A newer compiler "
               "turns the same script into different machine code, so it is not used in its place. "
               + want + " installs next to the one you have; nothing is replaced.";
        break;
    case ToolchainState::NoCompiler:
        text = "Visual Studio is installed without the \"" + want + "\" C++ build tools component.";
        break;
    case ToolchainState::NoVisualStudio:
        text = "Neither Visual Studio 2022 nor its free Build Tools is installed, so there is no C++ compiler.";
        break;
    case ToolchainState::NoWindowsSdk:
        text = "Scripts are built with " + want + " and the Windows SDK. The SDK component (" + std::string(kWindowsSdkComponent) +
               ") is added to the Visual Studio at " + utf8(r.pinned_without_sdk) + "; the compiler you have stays as it is.";
        break;
    case ToolchainState::CheckFailed:
        text = "The Visual Studio locator (vswhere) did not answer, so the editor cannot tell whether " + want +
               " is installed.";
        break;
    }
    if (!r.instances.empty()) {
        text += "\n\nFound:";
        for (const VsInstance& vs : r.instances) {
            text += "\n  " + utf8(vs.path) + " (version " + vs.version + "): ";
            if (vs.msvc.empty()) {
                text += "no C++ compiler";
                continue;
            }
            text += "MSVC";
            for (std::size_t i = 0; i < vs.msvc.size(); ++i) text += (i ? ", " : " ") + vs.msvc[i];
        }
    }
    return text;
}

Result<MsvcToolset> find_script_toolset(const ToolsetQuery& q) {
    ToolchainReport report = detect_script_toolchain(q);
    if (report.toolset) return std::move(*report.toolset);
    Result<MsvcToolset> out;
    out.add(block("SCR.TOOLCHAIN.MISSING", "MSVC " + q.version,
                  "SCRIPTS CANNOT BE BUILT. " + toolchain_headline(report, q.version) + "\n\n" +
                      toolchain_details(report, q.version) + "\n\n" + script_toolchain_install_help()));
    return out;
}

Status pe_validate(std::span<const u8> image, std::string_view subject) {
    Status out;
    const std::string who(subject);
    const auto refuse = [&](const std::string& why) {
        out.add(block("SCR.BUILD.PE_INVALID", who,
                      "the script module is not one the game can load safely: " + why +
                          ". A script module must be a 64-bit DLL with no imports and exactly one "
                          "export, setup_bindings."));
    };
    const PeView pe{image};

    const auto mz = pe.read<u16>(0);
    const auto lfanew = pe.read<u32>(0x3C);
    if (!mz || *mz != 0x5A4D || !lfanew) {
        refuse("it has no DOS header");
        return out;
    }
    const std::size_t nt = *lfanew;
    const auto signature = pe.read<u32>(nt);
    const auto machine = pe.read<u16>(nt + 4);
    const auto section_count = pe.read<u16>(nt + 6);
    const auto optional_size = pe.read<u16>(nt + 20);
    const auto characteristics = pe.read<u16>(nt + 22);
    const auto magic = pe.read<u16>(nt + 24);
    if (!signature || *signature != 0x00004550 || !machine || !section_count || !optional_size ||
        !characteristics || !magic) {
        refuse("it has no PE header");
        return out;
    }
    if (*machine != 0x8664) refuse("it is not built for x64");
    if (*magic != 0x20B) refuse("it is not PE32+");
    if ((*characteristics & 0x2000) == 0) refuse("it is not a DLL");
    if (*magic != 0x20B) return out;

    // PE32+ optional header: NumberOfRvaAndSizes at +108, the data directories from +112.
    const std::size_t opt = nt + 24;
    const auto dir_count = pe.read<u32>(opt + 108);
    const auto directory = [&](u32 index) -> std::pair<u32, u32> {
        if (!dir_count || index >= *dir_count) return {0, 0};
        const auto rva = pe.read<u32>(opt + 112 + index * 8);
        const auto size = pe.read<u32>(opt + 112 + index * 8 + 4);
        return {rva.value_or(0), size.value_or(0)};
    };

    std::vector<PeSectionRow> sections;
    const std::size_t table = opt + *optional_size;
    for (u16 i = 0; i < *section_count; ++i) {
        const std::size_t row = table + i * 40u;
        const auto vsize = pe.read<u32>(row + 8), rva = pe.read<u32>(row + 12),
                   rsize = pe.read<u32>(row + 16), roff = pe.read<u32>(row + 20),
                   flags = pe.read<u32>(row + 36);
        if (!vsize || !rva || !rsize || !roff || !flags) {
            refuse("its section table is truncated");
            return out;
        }
        sections.push_back({*rva, *vsize, *roff, *rsize, *flags});
    }

    const auto [import_rva, import_size] = directory(1);
    if (import_rva != 0 || import_size != 0) {
        std::string names;
        // 20-byte descriptors; Name RVA at +12; an all-zero descriptor ends the list.
        for (std::optional<std::size_t> d = rva_to_offset(sections, import_rva); d; *d += 20) {
            const auto name_rva = pe.read<u32>(*d + 12);
            if (!name_rva || *name_rva == 0) break;
            const auto name_off = rva_to_offset(sections, *name_rva);
            const auto name = name_off ? c_string_at(pe, *name_off) : std::nullopt;
            names += (names.empty() ? "" : ", ") + name.value_or("<unreadable name>");
        }
        refuse("it imports from other DLLs (" + (names.empty() ? "unreadable table" : names) +
               "), so it was linked against the C runtime or Windows libraries");
    }
    const auto [delay_rva, delay_size] = directory(13);
    if (delay_rva != 0 || delay_size != 0) refuse("it has delay-load imports");

    const auto [export_rva, export_size] = directory(0);
    const std::optional<std::size_t> exp = export_rva ? rva_to_offset(sections, export_rva)
                                                      : std::nullopt;
    if (!exp) {
        refuse("it exports nothing, so the game cannot find setup_bindings");
        return out;
    }
    // IMAGE_EXPORT_DIRECTORY: NumberOfFunctions +20, NumberOfNames +24, AddressOfFunctions +28,
    // AddressOfNames +32.
    const auto functions = pe.read<u32>(*exp + 20), name_count = pe.read<u32>(*exp + 24),
               functions_rva = pe.read<u32>(*exp + 28), names_rva = pe.read<u32>(*exp + 32);
    if (!functions || !name_count || !functions_rva || !names_rva) {
        refuse("its export directory is truncated");
        return out;
    }
    std::vector<std::string> exported;
    const auto names_off = rva_to_offset(sections, *names_rva);
    for (u32 i = 0; names_off && i < *name_count && i < 4096; ++i) {
        const auto name_rva = pe.read<u32>(*names_off + i * 4u);
        const auto name_off = name_rva ? rva_to_offset(sections, *name_rva) : std::nullopt;
        exported.push_back(name_off ? c_string_at(pe, *name_off).value_or("<unreadable>")
                                    : "<unreadable>");
    }
    if (*functions != 1 || exported.size() != 1 || exported[0] != "setup_bindings") {
        std::string list;
        for (const std::string& e : exported) list += (list.empty() ? "" : ", ") + e;
        refuse("it exports " + std::to_string(*functions) + " function(s) (" +
               (list.empty() ? "no names" : list) + ") instead of only setup_bindings");
        return out;
    }
    const auto fn_off = rva_to_offset(sections, *functions_rva);
    const auto target = fn_off ? pe.read<u32>(*fn_off) : std::nullopt;
    if (!target || (*target >= export_rva && *target - export_rva < export_size)) {
        refuse("setup_bindings is forwarded to another DLL instead of being code in this one");
        return out;
    }
    bool in_code = false;
    for (const PeSectionRow& s : sections) {
        const bool executable = (s.characteristics & 0x20000000) != 0;
        if (executable && *target >= s.rva && *target - s.rva < s.virtual_size) in_code = true;
    }
    if (!in_code) refuse("setup_bindings does not point into an executable section");
    return out;
}

std::string script_build_recipe() {
    std::string recipe = "cl";
    const auto append = [&](const std::vector<std::wstring>& args) {
        for (const std::wstring& a : args) recipe += " " + utf8(a);
    };
    append(compile_arguments(L"<stem>"));
    recipe += "\nlink";
    append(link_arguments(L"<stem>"));
    recipe += "\nruntime\n";
    recipe += kFreestandingRuntime;
    return recipe;
}

std::wstring script_build_environment(const MsvcToolset& toolset) { return toolset_environment(toolset); }

u64 script_compiler_invocations() noexcept { return g_compiler_invocations.load(); }

Result<BuiltScriptModule> build_script_dll(const MsvcToolset& toolset, std::string_view cpp,
                                           const keys::MapScopedKey& asset,
                                           const fs::path& work_dir) {
    Result<BuiltScriptModule> out;
    const std::string file_name = script_dll_file_name(asset.hash);
    const std::string stem = file_name.substr(0, file_name.size() - 4);
    const std::string who = asset.name + " (" + file_name + ")";
    const auto refuse = [&](std::string code, std::string why) {
        out.add(block(std::move(code), who, std::move(why)));
        return out;
    };

    std::error_code ec;
    fs::create_directories(work_dir, ec);
    const fs::path source = work_dir / (stem + ".cpp");
    const fs::path runtime = work_dir / (stem + ".rt.cpp");
    BuiltScriptModule built{work_dir / file_name, work_dir / (stem + ".pdb")};
    fs::remove(built.dll, ec);
    fs::remove(built.pdb, ec);
    if (!write_file(source, cpp) || !write_file(runtime, kFreestandingRuntime)) {
        return refuse("SCR.BUILD.WORK_DIR", "could not write the generated source into " +
                                                utf8(work_dir) + ".");
    }

    const std::wstring env = toolset_environment(toolset);
    const std::wstring wstem(stem.begin(), stem.end());
    const std::vector<std::wstring> compile = compile_arguments(wstem);
    const std::vector<std::wstring> link = link_arguments(wstem);

    std::string log = "toolset: MSVC " + toolset.version + " at " + utf8(toolset.bin) + "\n";
    const auto step = [&](const fs::path& exe, const std::vector<std::wstring>& args,
                          const std::string& code, const std::string& verb) -> bool {
        std::string why;
        const std::optional<ProcessOutput> run = run_compiler(exe, args, work_dir, &env, kCompilerTimeLimit, why);
        const std::string timeout_note = still_running_note(kCompilerTimeLimit);
        log += "--- " + verb + "\n" + (run ? run->text : why) +
               (run && run->timed_out ? "\n" + utf8(exe.filename()) + " " + timeout_note : "") + "\n";
        write_file(work_dir / (stem + ".build.log"), log);
        if (run && run->timed_out) {
            refuse(std::string(kScriptTimedOut), std::string(kTimedOutText) + "\nThe script module did "
                         "not " + verb + ": " + utf8(exe.filename()) + " " + timeout_note + ". The log is " +
                             utf8(work_dir / (stem + ".build.log")) + ".");
            return false;
        }
        if (run && run->exit_code == 0) return true;
        refuse(code, "This script can't be turned into a game file. That's a fault in the editor, not in your map: "
                     "please report it.\nThe script module did not " + verb + ". The log is " +
                         utf8(work_dir / (stem + ".build.log")) + ". Output:\n" +
                         log_tail(run ? run->text : why, 40));
        return false;
    };
    g_compiler_invocations.fetch_add(1);
    if (!step(toolset.cl(), compile, "SCR.BUILD.COMPILE_FAILED", "compile")) return out;
    if (!step(toolset.link(), link, "SCR.BUILD.LINK_FAILED", "link")) return out;

    std::ifstream f(built.dll, std::ios::binary);
    const std::vector<u8> image((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    const Status valid = pe_validate(image, who);
    if (!valid.ok()) {
        for (const Diagnostic& d : valid.diagnostics()) out.add(d);
        return out;
    }
    return Result<BuiltScriptModule>(std::move(built));
}

// ── Android (Quest) target ──────────────────────────────────────────────────────────────────────

namespace {

// The emitted TU spells its two attributes the MSVC way. Mapped, not edited: the export becomes
// default visibility (everything else is hidden by -fvisibility=hidden) and noinline stays noinline.
// The argument of __declspec is macro-expanded before it is substituted, so dllexport is rewritten first.
constexpr std::string_view kNdkCompatHeader = R"(// Written by the EditorMk2 script build (Android target).
#pragma once
#define dllexport visibility("default")
#define __declspec(x) __attribute__((x))
)";

// No debug info and no build id, so the work directory's path and nothing time-dependent reach
// the image. libc++ is not linked: the TU uses none of it, and --no-undefined proves that.
std::vector<std::wstring> ndk_arguments(const NdkToolset& t, const std::wstring& stem) {
    return {L"--target=aarch64-linux-android" + std::to_wstring(t.api), L"-std=c++20", L"-O2", L"-fPIC",
            L"-fno-exceptions", L"-fno-rtti", L"-fvisibility=hidden", L"-include", stem + L".ndk.h",
            L"-shared", L"-nostdlib++", L"-Wl,--no-undefined", L"-Wl,-z,text", L"-Wl,--build-id=none",
            L"-Wl,-soname,lib" + stem + L".so", L"-o", L"lib" + stem + L".so", stem + L".cpp"};
}

// "27.2.12479018" -> {27, 2, 12479018}, so ndk/<version> folders sort newest first.
std::vector<unsigned> version_parts(const std::string& s) {
    std::vector<unsigned> parts;
    std::size_t i = 0;
    while (i < s.size()) {
        unsigned n = 0;
        const auto r = std::from_chars(s.data() + i, s.data() + s.size(), n);
        if (r.ec != std::errc()) break;
        parts.push_back(n);
        i = static_cast<std::size_t>(r.ptr - s.data()) + 1;
    }
    return parts;
}

std::string ndk_revision(const fs::path& root) {
    std::ifstream in(root / "source.properties");
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos || line.rfind("Pkg.Revision", 0) != 0) continue;
        std::string v = line.substr(eq + 1);
        v.erase(0, v.find_first_not_of(' '));
        return v;
    }
    return {};
}

fs::path ndk_clangxx(const fs::path& root) {
    return root / "toolchains" / "llvm" / "prebuilt" / "windows-x86_64" / "bin" / "clang++.exe";
}

bool holds_ndk(const fs::path& root) {
    std::error_code ec;
    return fs::is_regular_file(ndk_clangxx(root), ec);
}

std::wstring folded(const fs::path& p) {
    std::wstring s = p.lexically_normal().make_preferred().wstring();
    while (s.size() > 3 && s.back() == L'\\') s.pop_back();
    if (!s.empty()) CharLowerBuffW(s.data(), static_cast<DWORD>(s.size()));
    return s;
}

const wchar_t* const kChosenFolderFile = L"your-ndk-folder.txt";

}  // namespace

fs::path android_tools_home() {
    const std::wstring local = environment_variable(L"LOCALAPPDATA");
    return app_data_place("ndk", local.empty() ? fs::path() : fs::path(local) / "EchoConstruct" / "ndk");
}

bool android_tools_marked(const fs::path& folder) {
    const fs::path marker = folder / kAndroidToolsMarker;
    const DWORD attributes = GetFileAttributesW(marker.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) return false;
    std::ifstream in(marker);
    std::string   line;
    std::getline(in, line);
    return line.rfind(kAndroidToolsMarkerText, 0) == 0;
}

std::vector<fs::path> editor_owned_ndks(const fs::path& home) {
    std::vector<fs::path> found;
    if (home.empty()) return found;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(home, ec)) {
        if (e.is_directory(ec) && android_tools_marked(e.path()) && holds_ndk(e.path())) found.push_back(e.path());
    }
    std::sort(found.begin(), found.end(), [](const fs::path& a, const fs::path& b) {
        return version_parts(ndk_revision(a)) > version_parts(ndk_revision(b));
    });
    return found;
}

fs::path chosen_ndk_folder(const fs::path& home) {
    if (home.empty()) return {};
    std::ifstream in(home / kChosenFolderFile, std::ios::binary);
    std::string   line;
    std::getline(in, line);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    return fs::path(std::u8string(line.begin(), line.end()));
}

namespace {
Result<fs::path> refuse_ndk_folder(std::string why) {
    Result<fs::path> out;
    out.add(block("SCR.TOOLCHAIN.NDK_FOLDER", "Android NDK", std::move(why)));
    return out;
}
}  // namespace

Result<fs::path> ndk_folder_in(const fs::path& folder) {
    if (holds_ndk(folder)) return folder;
    std::error_code       ec;
    std::vector<fs::path> inside;
    for (const auto& e : fs::directory_iterator(folder, ec)) {
        if (e.is_directory(ec) && holds_ndk(e.path())) inside.push_back(e.path());
    }
    if (inside.size() == 1) return inside.front();
    return refuse_ndk_folder(utf8(folder) + " is not an Android NDK folder: it has no toolchains\\llvm\\prebuilt\\windows-x86_64\\bin\\"
                                         "clang++.exe. Choose the folder that holds source.properties (its name starts with "
                                         "android-ndk, or is a version number under Android\\Sdk\\ndk).");
}

Result<fs::path> usable_ndk_folder_in(const fs::path& folder) {
    Result<fs::path> found = ndk_folder_in(folder);
    if (!found.has_value() || environment_variable(L"ECHO_TOOLCHAIN_MUTANT") == L"ndk-save-skips-version") return found;
    if (const std::string why = ndk_unusable(found.value()); !why.empty()) {
        return refuse_ndk_folder("The Android NDK at " + utf8(found.value()) + " " + why + ", so scripts for Quest cannot be built "
                                 "with it and it was not kept. Choose an NDK r" + std::to_string(kMinNdkMajor) + " or newer "
                                 "(Android Studio's SDK Manager and Unity's Android Build Support both install one).");
    }
    return found;
}

Result<fs::path> save_chosen_ndk_folder(const fs::path& home, const fs::path& folder) {
    const auto refuse = refuse_ndk_folder;
    if (home.empty()) return refuse("Windows did not name this account's local app data folder, so the choice cannot be kept.");
    std::error_code ec;
    const fs::path file = home / kChosenFolderFile;
    if (folder.empty()) {
        fs::remove(file, ec);
        return fs::path();
    }
    Result<fs::path> found = usable_ndk_folder_in(folder);
    if (!found.has_value()) return found;
    const fs::path ndk = found.value();
    fs::create_directories(home, ec);
    const fs::path next = home / (std::wstring(kChosenFolderFile) + L".new");
    {
        std::ofstream out(next, std::ios::binary | std::ios::trunc);
        out << utf8(ndk) << "\n";
        if (!out) return refuse("Could not write " + utf8(next) + ", so the choice was not kept.");
    }
    if (!MoveFileExW(next.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        fs::remove(next, ec);
        return refuse("Could not write " + utf8(file) + ", so the choice was not kept.");
    }
    return ndk;
}

NdkSource ndk_source(const fs::path& root, const fs::path& home) {
    if (!home.empty() && folded(root.parent_path()) == folded(home) && android_tools_marked(root)) return NdkSource::EditorOwned;
    const fs::path chosen = chosen_ndk_folder(home);
    return !chosen.empty() && folded(chosen) == folded(root) ? NdkSource::Chosen : NdkSource::Computer;
}

namespace {

// Child folders, newest version name first ("2022.3.2f1" and "27.2.12479018" both sort by their numbers).
std::vector<fs::path> version_folders_in(const fs::path& parent) {
    std::vector<fs::path> found;
    std::error_code       ec;
    for (const auto& e : fs::directory_iterator(parent, ec)) {
        if (e.is_directory(ec)) found.push_back(e.path());
    }
    std::sort(found.begin(), found.end(), [](const fs::path& a, const fs::path& b) {
        return version_parts(utf8(a.filename())) > version_parts(utf8(b.filename()));
    });
    return found;
}

// Unity Hub keeps the folder it installs editors into as one JSON string: "D:\\Unity\\Hub\\Editor".
fs::path json_string_path(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const std::size_t open = text.find('"'), close = text.rfind('"');
    if (open == std::string::npos || close <= open) return {};
    std::string value;
    for (std::size_t i = open + 1; i < close; ++i) {
        if (text[i] != '\\' || i + 1 >= close) {
            value += text[i];
            continue;
        }
        const char escaped = text[++i];
        value += escaped == 'n' ? '\n' : escaped == 't' ? '\t' : escaped;
    }
    return fs::path(std::u8string(value.begin(), value.end()));
}

bool is_folder(const fs::path& p) {
    std::error_code ec;
    return fs::is_directory(p, ec);
}

}  // namespace

std::vector<NdkCandidate> computer_ndk_candidates() {
    std::vector<NdkCandidate> out;
    std::set<std::wstring>    seen;
    const auto add = [&](const fs::path& root, std::string found_by) {
        if (seen.insert(folded(root)).second) out.push_back({root, std::move(found_by)});
    };
    const bool read_android_variables = environment_variable(L"ECHO_TOOLCHAIN_MUTANT") != L"ndk-ignore-env";

    std::vector<NdkCandidate> sdks;
    if (read_android_variables) {
        for (const wchar_t* name : {L"ANDROID_NDK_HOME", L"ANDROID_NDK_ROOT", L"ANDROID_NDK"}) {
            if (const std::wstring v = environment_variable(name); !v.empty()) add(v, utf8(fs::path(name)));
        }
        for (const wchar_t* name : {L"ANDROID_HOME", L"ANDROID_SDK_ROOT"}) {
            if (const std::wstring v = environment_variable(name); !v.empty()) sdks.push_back({v, "the Android SDK in " + utf8(fs::path(name))});
        }
    }
    if (const std::wstring local = environment_variable(L"LOCALAPPDATA"); !local.empty())
        sdks.push_back({fs::path(local) / "Android" / "Sdk", "Android Studio's SDK"});
    for (const NdkCandidate& sdk : sdks) {
        for (const fs::path& version : version_folders_in(sdk.root / "ndk")) add(version, sdk.found_by);
        if (is_folder(sdk.root / "ndk-bundle")) add(sdk.root / "ndk-bundle", sdk.found_by);
    }

    const fs::path unity_ndk = fs::path("Editor") / "Data" / "PlaybackEngines" / "AndroidPlayer" / "NDK";
    std::vector<fs::path> program_files;
    for (const wchar_t* name : {L"ProgramW6432", L"ProgramFiles"}) {
        if (const std::wstring v = environment_variable(name); !v.empty()) program_files.emplace_back(v);
    }
    std::vector<fs::path> hub_editor_folders;
    if (const std::wstring roaming = environment_variable(L"APPDATA"); !roaming.empty()) {
        if (const fs::path chosen = json_string_path(fs::path(roaming) / "UnityHub" / "secondaryInstallPath.json"); !chosen.empty())
            hub_editor_folders.push_back(chosen);
    }
    for (const fs::path& pf : program_files) hub_editor_folders.push_back(pf / "Unity" / "Hub" / "Editor");
    for (const fs::path& editors : hub_editor_folders) {
        for (const fs::path& editor : version_folders_in(editors)) {
            if (is_folder(editor / unity_ndk)) add(editor / unity_ndk, "Unity " + utf8(editor.filename()));
        }
    }
    for (const fs::path& pf : program_files) {
        if (is_folder(pf / "Unity" / unity_ndk)) add(pf / "Unity" / unity_ndk, "Unity");
    }
    return out;
}

std::string ndk_unusable(const fs::path& root) {
    if (!is_folder(root)) return "points at no folder";
    if (!holds_ndk(root)) return "has no toolchains\\llvm\\prebuilt\\windows-x86_64\\bin\\clang++.exe";
    const std::string version = ndk_revision(root);
    const std::vector<unsigned> parts = version_parts(version);
    if (parts.empty()) return "names no version (no Pkg.Revision in its source.properties)";
    if (parts.front() < kMinNdkMajor) return "is NDK " + version + ", older than r" + std::to_string(kMinNdkMajor);
    return {};
}

Result<NdkToolset> find_ndk_toolset(const fs::path& root) {
    const auto toolset = [](const fs::path& r, std::string found_by) {
        return Result<NdkToolset>(NdkToolset{.root = r, .clangxx = ndk_clangxx(r), .version = ndk_revision(r), .found_by = std::move(found_by)});
    };
    const auto missing = [](std::string why) {
        Result<NdkToolset> out;
        out.add(block("SCR.TOOLCHAIN.NDK_MISSING", "Android NDK", std::move(why)));
        return out;
    };
    if (!root.empty()) {
        const std::string why = ndk_unusable(root);
        return why.empty() ? toolset(root, {}) : missing("the Android NDK folder handed to the script build " + why);
    }

    std::vector<std::string> unusable;
    const fs::path home = android_tools_home();
    const std::wstring mutant = environment_variable(L"ECHO_TOOLCHAIN_MUTANT");
    if (mutant == L"ndk-none") return missing("ECHO_TOOLCHAIN_MUTANT=ndk-none: this run finds no Android NDK");
    std::vector<NdkCandidate> settled;
    // The chosen folder beats the editor's own copy: it exists only through a deliberate pick, and "Forget my folder" undoes it.
    if (const fs::path chosen = chosen_ndk_folder(home); !chosen.empty()) settled.push_back({chosen, "the folder chosen in Settings"});
    if (mutant != L"ndk-skip-editor-owned") {
        const auto own_at = mutant == L"ndk-editor-copy-first" ? settled.begin() : settled.end();
        std::vector<NdkCandidate> own;
        for (const fs::path& copy : editor_owned_ndks(home)) own.push_back({copy, "EchoConstruct's own copy"});
        settled.insert(own_at, own.begin(), own.end());
    }
    for (const NdkCandidate& c : settled) {
        const std::string why = ndk_unusable(c.root);
        if (why.empty()) return toolset(c.root, c.found_by);
        unusable.push_back(c.found_by + " " + why);
    }

    const NdkCandidate*   best = nullptr;
    std::vector<unsigned> best_version;
    const std::vector<NdkCandidate> candidates = computer_ndk_candidates();
    for (const NdkCandidate& c : candidates) {
        if (const std::string why = ndk_unusable(c.root); !why.empty()) {
            unusable.push_back(c.found_by + " " + why);
            continue;
        }
        std::vector<unsigned> version = version_parts(ndk_revision(c.root));
        if (best == nullptr || version > best_version) {
            best = &c;
            best_version = std::move(version);
        }
    }
    if (best != nullptr) return toolset(best->root, best->found_by);

    std::string why = "no usable Android NDK was found. Looked at the folder chosen in Settings, EchoConstruct's own copy, "
                      "ANDROID_NDK_HOME, ANDROID_NDK_ROOT, ANDROID_NDK, the Android SDK's ndk folder (ANDROID_HOME, "
                      "ANDROID_SDK_ROOT, Android Studio's) and the NDK in Unity's Android Build Support.";
    if (!unusable.empty()) {
        why += " Not usable:";
        for (std::size_t i = 0; i < unusable.size(); ++i) why += (i ? "; " : " ") + unusable[i];
        why += ".";
    }
    return missing(std::move(why));
}

std::string script_so_file_name(Symbol64 asset) {
    char name[32];
    std::snprintf(name, sizeof(name), "lib%016llx.so", static_cast<unsigned long long>(asset));
    return name;
}

static Status check_module_elf(std::span<const u8> image, std::string_view subject, bool lone_export) {
    Status st;
    const std::string who(subject);
    const auto refuse = [&](const char* code, std::string why) {
        st.add(block(code, who, std::move(why)));
        return st;
    };
    const PeView v{image};   // a bounds-checked little-endian reader, nothing PE-specific
    if (image.size() < 64 || std::memcmp(image.data(), "\x7f" "ELF", 4) != 0) return refuse("SCR.BUILD.ELF_INVALID", "not an ELF image");
    if (image[4] != 2 || image[5] != 1) return refuse("SCR.BUILD.ELF_INVALID", "not ELF64 little-endian");
    if (*v.read<u16>(16) != 3) return refuse("SCR.BUILD.ELF_INVALID", "not a shared object (e_type " + std::to_string(*v.read<u16>(16)) + ")");
    if (*v.read<u16>(18) != 183) return refuse("SCR.BUILD.ELF_INVALID", "not AArch64 (e_machine " + std::to_string(*v.read<u16>(18)) + ")");

    struct Section { u32 type{}, link{}; u64 flags{}, addr{}, offset{}, size{}; };
    const u64 shoff = *v.read<u64>(0x28);
    const u16 shentsize = *v.read<u16>(0x3a), shnum = *v.read<u16>(0x3c);
    if (shentsize != 64 || shnum == 0) return refuse("SCR.BUILD.ELF_INVALID", "no section header table");
    std::vector<Section> sections;
    for (u16 i = 0; i < shnum; ++i) {
        const std::size_t o = static_cast<std::size_t>(shoff) + std::size_t{i} * 64;
        const auto type = v.read<u32>(o + 4), link = v.read<u32>(o + 40);
        const auto flags = v.read<u64>(o + 8), addr = v.read<u64>(o + 16), off = v.read<u64>(o + 24), size = v.read<u64>(o + 32);
        if (!type || !link || !flags || !addr || !off || !size) return refuse("SCR.BUILD.ELF_INVALID", "the section header table is truncated");
        sections.push_back({*type, *link, *flags, *addr, *off, *size});
    }
    const auto find = [&](u32 type) -> const Section* {
        for (const Section& s : sections) if (s.type == type) return &s;
        return nullptr;
    };
    const Section* dynsym = find(11);    // SHT_DYNSYM
    const Section* dynamic = find(6);    // SHT_DYNAMIC
    if (!dynsym || !dynamic || dynsym->link >= sections.size() || dynamic->link >= sections.size()) {
        return refuse("SCR.BUILD.ELF_INVALID", "no dynamic symbol table");
    }
    const Section& strtab = sections[dynsym->link];
    const auto name_at = [&](const Section& table, u64 off) {
        return off < table.size ? c_string_at(v, static_cast<std::size_t>(table.offset + off)).value_or("?") : std::string("?");
    };

    bool exported = false;
    std::string extra;
    for (u64 o = 24; o + 24 <= dynsym->size; o += 24) {   // entry 0 is the null symbol
        const std::size_t at = static_cast<std::size_t>(dynsym->offset + o);
        const auto name = v.read<u32>(at);
        const auto value = v.read<u64>(at + 8);
        const auto info = v.read<u8>(at + 4), other = v.read<u8>(at + 5);
        const auto shndx = v.read<u16>(at + 6);
        if (!name || !value || !info || !other || !shndx) return refuse("SCR.BUILD.ELF_INVALID", "the dynamic symbol table is truncated");
        const int bind = *info >> 4, kind = *info & 0xf;
        if (*shndx == 0 || (bind != 1 && bind != 2) || (*other & 3) != 0 || (kind != 1 && kind != 2)) continue;
        const std::string sym = name_at(strtab, *name);
        if (sym == "setup_bindings" && kind == 2) {
            exported = true;
            const bool in_code = *shndx < sections.size() && (sections[*shndx].flags & 0x4) != 0 &&   // SHF_EXECINSTR
                                 *value >= sections[*shndx].addr && *value - sections[*shndx].addr < sections[*shndx].size;
            if (!in_code) refuse("SCR.BUILD.ELF_EXPORTS", "setup_bindings does not point into an executable section");
            continue;
        }
        extra += (extra.empty() ? "" : ", ") + sym;
    }
    if (!exported) refuse("SCR.BUILD.ELF_EXPORTS", "the module does not export setup_bindings");
    if (lone_export && !extra.empty()) refuse("SCR.BUILD.ELF_EXPORTS", "the module exports more than setup_bindings: " + extra);

    const Section& dynstr = sections[dynamic->link];
    for (u64 o = 0; o + 16 <= dynamic->size; o += 16) {
        const auto tag = v.read<u64>(static_cast<std::size_t>(dynamic->offset + o));
        const auto val = v.read<u64>(static_cast<std::size_t>(dynamic->offset + o + 8));
        if (!tag || !val) return refuse("SCR.BUILD.ELF_INVALID", "the dynamic section is truncated");
        if (*tag == 0) break;                                          // DT_NULL
        if (*tag == 22 || (*tag == 30 && (*val & 0x4) != 0)) {         // DT_TEXTREL, DT_FLAGS & DF_TEXTREL
            refuse("SCR.BUILD.ELF_TEXTREL", "the module has text relocations");
        }
        if (*tag == 1) {                                               // DT_NEEDED
            const std::string lib = name_at(dynstr, *val);
            if (lib != "libc.so" && lib != "libm.so" && lib != "libdl.so") {
                refuse("SCR.BUILD.ELF_NEEDED", "the module needs " + lib + "; only libc.so, libm.so and libdl.so are allowed");
            }
        }
    }
    return st;
}

Status elf_validate(std::span<const u8> image, std::string_view subject) { return check_module_elf(image, subject, true); }

Status elf_loads(std::span<const u8> image, std::string_view subject) { return check_module_elf(image, subject, false); }

std::string script_so_build_recipe() {
    std::string recipe = "clang++";
    for (const std::wstring& a : ndk_arguments(NdkToolset{}, L"<stem>")) recipe += " " + utf8(a);
    recipe += "\nheader\n";
    recipe += kNdkCompatHeader;
    return recipe;
}

Result<BuiltScriptSo> build_script_so(const NdkToolset& toolset, std::string_view cpp,
                                      const keys::MapScopedKey& asset, const fs::path& work_dir) {
    Result<BuiltScriptSo> out;
    const std::string file_name = script_so_file_name(asset.hash);
    const std::string stem = file_name.substr(3, file_name.size() - 6);
    const std::string who = asset.name + " (" + file_name + ")";
    const auto refuse = [&](std::string code, std::string why) {
        out.add(block(std::move(code), who, std::move(why)));
        return out;
    };

    std::error_code ec;
    fs::create_directories(work_dir, ec);
    BuiltScriptSo built{work_dir / file_name};
    fs::remove(built.so, ec);
    if (!write_file(work_dir / (stem + ".cpp"), cpp) || !write_file(work_dir / (stem + ".ndk.h"), kNdkCompatHeader)) {
        return refuse("SCR.BUILD.WORK_DIR", "could not write the generated source into " + utf8(work_dir) + ".");
    }

    const std::wstring wstem(stem.begin(), stem.end());
    std::string why;
    const std::optional<ProcessOutput> run = run_compiler(toolset.clangxx, ndk_arguments(toolset, wstem), work_dir, nullptr, toolset.time_limit, why);
    const fs::path log_path = work_dir / (stem + ".build.log");
    write_file(log_path, "toolset: Android NDK " + toolset.version + " at " + utf8(toolset.root) +
                             "\n--- compile and link\n" + (run ? run->text : why) + "\n");
    if (run && run->timed_out) {
        return refuse(std::string(kScriptTimedOut), std::string(kTimedOutText) + "\nclang++ " + still_running_note(toolset.time_limit) + ".");
    }
    if (!run || run->exit_code != 0) {
        return refuse("SCR.BUILD.NDK_FAILED",
                      "the Android script module did not build. The log is " + utf8(log_path) + ". Output:\n" +
                          log_tail(run ? run->text : why, 40));
    }

    std::ifstream f(built.so, std::ios::binary);
    const std::vector<u8> image((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    const Status valid = elf_validate(image, who);
    if (!valid.ok()) {
        for (const Diagnostic& d : valid.diagnostics()) out.add(d);
        return out;
    }
    return Result<BuiltScriptSo>(std::move(built));
}

bool CodegenBackend::available(std::string& why_not) const {
    const Result<MsvcToolset> toolset = find_script_toolset(toolset_);
    if (!toolset.ok()) {
        why_not = toolset.diagnostics().front().message;
        return false;
    }
    why_not =
        "the codegen backend can generate a module's TYPE GLUE and its execution edge list, and "
        "neither is enough to run. What exists and is measured: `generate_cpp` emits the per-type "
        "<CLASS>::Bind for all 844 classes with a recovered schema, and MSVC compiles them into a "
        "module whose Bind bodies read back FACT-IDENTICAL to the shipped ones -- 3,961 of 3,961 "
        "(class, port, type code, typehash, declaration order) rows; and it emits `next_node` as a "
        "comparison tree that stage 2 lifts back exactly, 12 of 12 rows on a graph carrying negative "
        "node slots and pin hashes on both sides of bit 63, with three ablations caught. "
        "WHAT IS MISSING, precisely, because a module without it would LOAD, BIND, AND DO NOTHING -- "
        "the stub DELAY DLL this backend exists to stop: (1) the per-node `Execute` bodies, which "
        "index the engine's node buffer through `thread->nodebuffer` and `thread->nodestate` and so "
        "need the EXECUTION_THREAD frame offsets, which are not measured in this tree; (2) the "
        "`setup_bindings` export's slot layout -- the DLL fills 35 of 60 EXECUTION_BINDINGS slots "
        "and WHICH slot takes which pointer is not measured; (3) seven of the nine graph channels -- "
        "data edges, variable->port edges, node->variable writes, literal port bindings, derived "
        "bindings, expression roots and variables -- which `generate_cpp` REFUSES by name rather "
        "than dropping. Both (1) and (2) are measurable from the shipped DLLs and neither is "
        "blocked; until they are measured this backend produces nothing and the build blocks.";
    return false;
}

Result<Dll> CodegenBackend::emit(const ScriptGraph& g) const {
    Result<Dll> out;
    std::string why;
    available(why);
    out.add(block("SCR.BUILD.BACKEND_UNAVAILABLE", g.asset, why));
    return out;
}

Result<Dll> emit_script_dll(const GraphBackend& backend, const CoverageLedger& ledger,
                            const ScriptGraph& graph, std::string_view actor) {
    Result<Dll> out;
    const std::string where =
        "actor `" + std::string(actor) + "`, graph `" + graph.asset + "`, backend `" +
        std::string(backend.name()) + "`";

    // 1. missing-toolchain.
    std::string why_not;
    if (!backend.available(why_not)) {
        out.add(block("SCR.BUILD.BACKEND_UNAVAILABLE", std::string(actor),
                      where + ": the selected backend is unavailable, so the build BLOCKS. It does "
                              "not fall back to another backend and it does not emit an inert "
                              "module. " + why_not));
        return out;
    }

    // 2. the graph itself must be well formed before anything is emitted from it.
    const Status v = validate(graph);
    if (!v.ok()) {
        for (const Diagnostic& d : v.diagnostics()) out.add(d);
        return out;
    }

    // 3. unsupported-node. A node whose typehash and schema are not both LOCKED cannot be emitted:
    //    an unregistered typehash is fatal in-engine. The node is named, and so is its type, so the
    //    message says which catalogue row would unblock it.
    std::set<std::string> reported;
    for (const NodeInstance& n : graph.nodes) {
        if (n.type_class.empty()) {
            out.add(block("SCR.BUILD.UNSUPPORTED_NODE", std::string(actor),
                          where + ", node " + node_name(n.id) +
                              ": this node is an execution target with no body, so its type is not "
                              "known at all (OPEN-L1: 1,427 such targets across 188 of the 567 "
                              "shipped scripts). It is carried and flagged; it cannot be emitted."));
            continue;
        }
        if (!ledger.check_offerable(n.type_class).ok() && reported.insert(n.type_class).second) {
            out.add(block("SCR.BUILD.UNSUPPORTED_NODE", std::string(actor),
                          where + ", node " + node_name(n.id) + " of type `" + n.type_class +
                              "`: the type's typehash and schema are not both LOCKED in the "
                              "coverage ledger, and emitting an unregistered typehash is fatal "
                              "in-engine. SCR-Catalog owns the row; the graph is not dropped and "
                              "the build does not proceed."));
        }
    }
    if (!out.diagnostics().empty()) return out;

    // 4. failed-compile. The backend's own failure is propagated verbatim -- never swallowed, never
    //    replaced by a placeholder module.
    Result<Dll> dll = backend.emit(graph);
    if (!dll.ok()) {
        for (const Diagnostic& d : dll.diagnostics()) out.add(d);
        out.add(block("SCR.BUILD.EMIT_FAILED", std::string(actor),
                      where + ": the backend did not produce a module. The build BLOCKS."));
        return out;
    }
    return dll;
}

}  // namespace echo::script
