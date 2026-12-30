#include <echo/foundation/app_data.hpp>
#include "bake_watch.hpp"

#include <echo/renderer/bake.hpp>

#include "../internal/d3d12_util.hpp"

#include <echo/foundation/gpu_error_log.hpp>
#include <echo/foundation/gpu_guard.hpp>

#include <wrl/client.h>

#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#pragma comment(lib, "shell32.lib")

namespace echo::render::bake {

namespace {

using Clock = std::chrono::steady_clock;

struct PassTotals { u64 count{}; double max_ms{}, sum_ms{}; };

struct Watch {
    std::mutex mutex;
    HANDLE file = INVALID_HANDLE_VALUE;
    std::wstring path;   // this process's current or last log
    unsigned logs_opened = 0;
    // Once a second, a flushed "in flight" line: after a hard reset DRED is gone, this line is not.
    std::thread heartbeat;
    std::condition_variable beat;
    bool beating = false;
    Clock::time_point pass_started = Clock::now();

    ~Watch() {
        {
            std::lock_guard lock(mutex);
            beating = false;
        }
        beat.notify_all();
        if (heartbeat.joinable()) heartbeat.join();
    }
    FILE* slices = nullptr;   // ECHO_BAKE_SLICE_CSV: every submission, for the budget tests
    std::string pass = "idle";
    PassTotals pass_totals;
    SubmissionStats totals;
    Clock::time_point opened = Clock::now();
    long long fault_at = 0;
    BakeFault fault = BakeFault::None;
    u64 submissions = 0;
};

std::string env(const char* name) {
    char value[512];
    const DWORD n = GetEnvironmentVariableA(name, value, sizeof value);
    return n > 0 && n < sizeof value ? std::string(value, n) : std::string();
}

Watch& watch() {
    static Watch w;
    return w;
}

void write_line(Watch& w, const char* text) {
    if (w.file == INVALID_HANDLE_VALUE) return;
    char line[1200];
    const double seconds = std::chrono::duration<double>(Clock::now() - w.opened).count();
    const int n = std::snprintf(line, sizeof line, "%9.3f  %s\r\n", seconds, text);
    DWORD written = 0;
    if (n <= 0) return;
    WriteFile(w.file, line, static_cast<DWORD>(std::min<int>(n, static_cast<int>(sizeof line) - 1)), &written, nullptr);
    // Every line reaches the disk at once: after a hard reset the log is the only witness left.
    FlushFileBuffers(w.file);
}

void close_pass(Watch& w) {
    if (w.pass_totals.count == 0) return;
    char text[400];
    std::snprintf(text, sizeof text, "pass end: %s, %llu submissions, max %.2f ms, mean %.2f ms", w.pass.c_str(),
                  static_cast<unsigned long long>(w.pass_totals.count), w.pass_totals.max_ms,
                  w.pass_totals.sum_ms / static_cast<double>(w.pass_totals.count));
    write_line(w, text);
    if (w.slices) std::fflush(w.slices);
    w.pass_totals = {};
}

void parse_fault(Watch& w) {
    w.fault = BakeFault::None;
    w.fault_at = 0;
    const std::string spec = env("ECHO_BAKE_FAULT");
    if (spec.rfind("hang:", 0) == 0) w.fault = BakeFault::Hang, w.fault_at = std::atoll(spec.c_str() + 5);
    else if (spec.rfind("removed:", 0) == 0) w.fault = BakeFault::Removed, w.fault_at = std::atoll(spec.c_str() + 8);
    if (w.fault_at <= 0) w.fault = BakeFault::None;
}

// The adapter bake_device() picks (the first hardware one), as PCI vendor-device ids: "10de-2b85".
std::wstring adapter_tag() {
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return L"nodevice";
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapters1(i, adapter.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) continue;
        wchar_t tag[32];
        swprintf_s(tag, L"%04x-%04x", desc.VendorId, desc.DeviceId);
        return tag;
    }
    return L"nodevice";
}

constexpr std::size_t kKeptLogs = 20;

// Leaves room for one more log; a log another process still has open is not removed.
void prune_logs(const std::filesystem::path& dir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    std::vector<std::pair<fs::file_time_type, fs::path>> logs;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path& file = it->path();
        if (file.extension() == L".log" && file.filename().wstring().rfind(L"gpu-", 0) == 0) {
            logs.emplace_back(it->last_write_time(ec), file);
        }
    }
    if (logs.size() < kKeptLogs) return;
    std::sort(logs.begin(), logs.end());
    for (std::size_t i = 0; i + kKeptLogs <= logs.size(); ++i) fs::remove(logs[i].second, ec);
}

void stop_heartbeat(Watch& w) {
    {
        std::lock_guard lock(w.mutex);
        w.beating = false;
    }
    w.beat.notify_all();
    if (w.heartbeat.joinable()) w.heartbeat.join();
}

// Called with w.mutex held.
void start_heartbeat(Watch& w) {
    w.beating = true;
    w.heartbeat = std::thread([&w] {
        std::unique_lock lock(w.mutex);
        while (!w.beat.wait_for(lock, std::chrono::seconds(1), [&w] { return !w.beating; })) {
            const auto pass_ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - w.pass_started).count();
            const std::string line =
                "in flight: " + echo::gpusafe::in_flight_text() + "; pass " + w.pass + " " + std::to_string(pass_ms) + " ms";
            write_line(w, line.c_str());
        }
    });
}

// <app data>, or ECHO_BAKE_LOG_ROOT: gpu_guard_tests keeps its children's logs out of the user's.
std::filesystem::path log_root() {
    wchar_t     over[MAX_PATH];
    const DWORD n = GetEnvironmentVariableW(L"ECHO_BAKE_LOG_ROOT", over, MAX_PATH);
    if (n > 0 && n < MAX_PATH) return std::filesystem::path(std::wstring(over, n));
    return ::echo::app_data_root();
}

}  // namespace

void bake_log_open() {
    Watch& w = watch();
    stop_heartbeat(w);
    std::lock_guard lock(w.mutex);
    if (w.file != INVALID_HANDLE_VALUE) CloseHandle(w.file);
    if (w.slices) std::fclose(w.slices), w.slices = nullptr;
    w.file = INVALID_HANDLE_VALUE;
    if (const std::filesystem::path root = log_root(); !root.empty()) {
        const std::filesystem::path dir = root / L"logs";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        prune_logs(dir);
        SYSTEMTIME now;
        GetLocalTime(&now);
        wchar_t name[128];
        swprintf_s(name, L"gpu-%lu-%ls-%04u%02u%02u-%02u%02u%02u-%u.log", GetCurrentProcessId(), adapter_tag().c_str(),
                   now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, ++w.logs_opened);
        w.path = (dir / name).wstring();
        // One file per process and bake: a second baking process neither fails to open it nor truncates it.
        w.file = CreateFileW(w.path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    }
    if (const std::string csv = env("ECHO_BAKE_SLICE_CSV"); !csv.empty()) {
        if (fopen_s(&w.slices, csv.c_str(), "w") == 0) std::fprintf(w.slices, "pass,gpu_ms\n");
    }
    w.opened = Clock::now();
    w.pass = "idle";
    w.pass_totals = {};
    w.totals = {};
    w.submissions = 0;
    parse_fault(w);
    write_line(w, "bake started");
    start_heartbeat(w);
}

void bake_log(const char* format, ...) {
    char text[1024];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof text, format, args);
    va_end(args);
    Watch& w = watch();
    std::lock_guard lock(w.mutex);
    write_line(w, text);
}

// Every bounded GPU wait that gives up lands in the bake log as well as on stderr.
[[maybe_unused]] static const bool g_waits_report_to_bake_log = [] {
    echo::gpusafe::wait_report_sink() = [](const char* line) { bake_log("%s", line); };
    return true;
}();

void bake_log_close() {
    Watch& w = watch();
    stop_heartbeat(w);
    std::lock_guard lock(w.mutex);
    close_pass(w);
    char text[200];
    std::snprintf(text, sizeof text, "bake ended: %llu submissions, max %.2f ms, %llu over the cap, %llu over %.0f ms",
                  static_cast<unsigned long long>(w.totals.count), w.totals.max_ms,
                  static_cast<unsigned long long>(w.totals.over_cap),
                  static_cast<unsigned long long>(w.totals.over_ceiling), kSliceCeilingMs);
    write_line(w, text);
    if (w.file != INVALID_HANDLE_VALUE) {
        CloseHandle(w.file);
        w.file = INVALID_HANDLE_VALUE;
        // <app data>\bake.log stays a copy of the latest finished bake's log, for the guide.
        const std::filesystem::path copy = std::filesystem::path(w.path).parent_path().parent_path() / L"bake.log";
        CopyFileW(w.path.c_str(), copy.c_str(), FALSE);
    }
    if (w.slices) std::fclose(w.slices), w.slices = nullptr;
}

void set_bake_pass(const std::string& name) {
    Watch& w = watch();
    std::lock_guard lock(w.mutex);
    close_pass(w);
    w.pass = name;
    w.pass_started = Clock::now();
    write_line(w, ("pass: " + name + ", mode " + bake_mode_text(current_bake_mode())).c_str());
}

const std::string& bake_pass() { return watch().pass; }

namespace {
BakeShare g_share;
}

void set_bake_share(BakeShare share) { g_share = share; }
BakeShare bake_share() { return g_share; }

void record_submission(double gpu_ms, BakeMode planned) {
    Watch& w = watch();
    std::lock_guard lock(w.mutex);
    ++w.totals.count;
    w.totals.max_ms = std::max(w.totals.max_ms, gpu_ms);
    if (gpu_ms > budget_for(planned).cap_ms) ++w.totals.over_cap;
    if (gpu_ms > kSliceCeilingMs) ++w.totals.over_ceiling;
    ++w.pass_totals.count;
    w.pass_totals.max_ms = std::max(w.pass_totals.max_ms, gpu_ms);
    w.pass_totals.sum_ms += gpu_ms;
    if (w.slices) std::fprintf(w.slices, "%s,%.4f\n", w.pass.c_str(), gpu_ms);
}

SubmissionStats submission_stats() {
    Watch& w = watch();
    std::lock_guard lock(w.mutex);
    return w.totals;
}

bool unbounded_tiles_mutant() {
    static const bool on = env("ECHO_BAKE_MUTANT") == "unbounded_tiles";
    return on;
}

BakeMode current_bake_mode() {
    thread_local BakeMode mode = BakeMode::Background;
    thread_local Clock::time_point checked{};
    if (Clock::now() - checked < std::chrono::milliseconds(250)) return mode;
    checked = Clock::now();
    if (echo::gpusafe::MachineLock::instance().degraded()) return mode = BakeMode::Background;
    const std::string forced = env("ECHO_BAKE_MODE");
    if (forced == "fast") return mode = BakeMode::Fast;
    if (forced == "background") return mode = BakeMode::Background;
    DWORD owner = 0;
    if (HWND foreground = GetForegroundWindow()) GetWindowThreadProcessId(foreground, &owner);
    QUERY_USER_NOTIFICATION_STATE state{};
    const bool busy = SUCCEEDED(SHQueryUserNotificationState(&state))
                      && (state == QUNS_RUNNING_D3D_FULL_SCREEN || state == QUNS_BUSY || state == QUNS_PRESENTATION_MODE);
    return mode = owner == GetCurrentProcessId() && !busy ? BakeMode::Fast : BakeMode::Background;
}

const char* bake_mode_text(BakeMode mode) {
    return mode == BakeMode::Fast ? "Fast (editor focused)" : "Background (low priority)";
}

BakeFault take_submission_fault() {
    echo::gpusafe::note_submit("bake pass");
    Watch& w = watch();
    std::lock_guard lock(w.mutex);
    ++w.submissions;
    return w.fault != BakeFault::None && w.submissions == static_cast<u64>(w.fault_at) ? w.fault : BakeFault::None;
}

std::string gpu_failure_message(ID3D12Device* device, const char* what) {
    const HRESULT reason = device ? device->GetDeviceRemovedReason() : E_FAIL;
    if (device) echo::gpusafe::note_device_lost(reason, what);
    std::string message = "The graphics driver stopped responding during the bake; nothing was changed. Details: "
                          + bake_pass() + ", " + what
                          + (reason == S_OK ? std::string(".") : ": " + dx::hr_words(what, reason) + ".");
    bake_log("GPU failure: %s", message.c_str());
    log_bake_dred(device);
    return message;
}

}  // namespace echo::render::bake

namespace echo::render {

void log_bake_dred(ID3D12Device* device) {
    dx::Com<ID3D12DeviceRemovedExtendedData> dred;
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT crumbs{};
    if (device && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(dred.put())))
        && SUCCEEDED(dred->GetAutoBreadcrumbsOutput(&crumbs))) {
        u32 lists = 0, unfinished = 0;
        for (const D3D12_AUTO_BREADCRUMB_NODE* node = crumbs.pHeadAutoBreadcrumbNode; node; node = node->pNext) {
            ++lists;
            const UINT done = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0;
            if (done >= node->BreadcrumbCount) continue;
            ++unfinished;
            const char* next_op = node->pCommandHistory ? gpusafe::detail::breadcrumb_op_name(node->pCommandHistory[done]) : "?";
            bake::bake_log("DRED: list %s on queue %s stopped at op %u of %u (next op %s)",
                     node->pCommandListDebugNameA ? node->pCommandListDebugNameA : "?",
                     node->pCommandQueueDebugNameA ? node->pCommandQueueDebugNameA : "?", done,
                     node->BreadcrumbCount, next_op);
        }
        bake::bake_log("DRED: %u command lists recorded, %u unfinished", lists, unfinished);
    } else {
        bake::bake_log("DRED: no breadcrumbs (the device was not removed, or DRED is off)");
    }
}

void open_bake_log() { bake::bake_log_open(); }
void log_bake_line(const std::string& line) { bake::bake_log("%s", line.c_str()); }
void close_bake_log() { bake::bake_log_close(); }

std::wstring bake_log_file() {
    bake::Watch& w = bake::watch();
    std::lock_guard lock(w.mutex);
    return w.path;
}

const char* bake_mode_status(u32 mode) {
    return mode == 0 ? "" : bake::bake_mode_text(static_cast<bake::BakeMode>(mode));
}

void enable_bake_dred() {
    echo::gpusafe::enable_dred();
}

}  // namespace echo::render
