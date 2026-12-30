#pragma once
// Guards for heavy GPU work (DIAG_GPU_HANG2 sections 4 and 5): a machine-wide mutex so two heavy GPU
// jobs never overlap on this PC, a per-process count of bakes and probe captures that the Content
// pre-render pauses for, a fence wait that gives up on a stalled or lost device, and DRED.
// Header-only: every module links statically, so each process has one copy of the state below.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <echo/foundation/app_data.hpp>
#include <windows.h>
#include <d3d12.h>

#include <atomic>
#include <chrono>
#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <tlhelp32.h>

namespace echo::gpusafe {

// What the process is doing now, for a watcher that must tell slow work from a hang: a named phase (a string literal)
// with a step count, the pipeline compiler's counts across every device, and the completed value of the preview
// renderer's direct-queue fence as it last read it (with two renderers alive, either one's).
struct Progress {
    std::atomic<const char*> phase{"starting"};
    std::atomic<unsigned>    step{0};
    std::atomic<unsigned>    steps{0};
    std::atomic<UINT64>      pso_submitted{0};
    std::atomic<UINT64>      pso_finished{0};
    std::atomic<unsigned>    pso_compiling{0};
    std::atomic<UINT64>      fence_completed{0};
    std::atomic<UINT64>      submits{0};
    std::atomic<const char*> dispatch{""};   // the latest submission's name (a string literal)
    std::atomic<unsigned>    cpu_running{0};   // CpuStepScopes open now
    std::atomic<UINT64>      work_done{0};     // CPU steps and compressed surfaces finished
};

inline Progress& progress() {
    static Progress p;   // trivially destructible: a detached compile worker may still update it during exit
    return p;
}

inline void set_phase(const char* phase, unsigned step = 0, unsigned steps = 0) {
    Progress& p = progress();
    p.step = step;
    p.steps = steps;
    p.phase = phase;
}

// Every GPU submission a watcher should see: the bake's stage watch counts it as progress, the heartbeat names it.
inline void note_submit(const char* what) {
    Progress& p = progress();
    p.dispatch = what;
    ++p.submits;
}

// A step that runs on the processor alone: while one is open, silence cannot be the graphics card's fault, however slow
// the PC. Never open one around a wait for the GPU, its lock or the driver: a dead card would go unnoticed.
class CpuStepScope {
public:
    CpuStepScope() { ++progress().cpu_running; }
    ~CpuStepScope() {
        ++progress().work_done;
        --progress().cpu_running;
    }
    CpuStepScope(const CpuStepScope&) = delete;
    CpuStepScope& operator=(const CpuStepScope&) = delete;
};

template <class Step>
auto cpu_step(Step&& step) {
    const CpuStepScope scope;
    return step();
}

// "capture face 1/6, fence 812, last submit frame cube-face": the step in progress, for the heartbeat.
inline std::string progress_text() {
    const Progress& p = progress();
    std::string text = p.phase.load();
    if (const unsigned steps = p.steps.load()) text += " " + std::to_string(p.step.load()) + "/" + std::to_string(steps);
    text += ", fence " + std::to_string(p.fence_completed.load());
    if (const char* dispatch = p.dispatch.load(); *dispatch) text += ", last submit " + std::string(dispatch);
    return text;
}

// Names a phase for its scope, then restores the one it found.
class PhaseScope {
public:
    explicit PhaseScope(const char* phase) : phase_(progress().phase), step_(progress().step), steps_(progress().steps) {
        set_phase(phase);
    }
    ~PhaseScope() { set_phase(phase_, step_, steps_); }
    PhaseScope(const PhaseScope&) = delete;
    PhaseScope& operator=(const PhaseScope&) = delete;

private:
    const char* phase_;
    unsigned    step_;
    unsigned    steps_;
};

inline constexpr const wchar_t* kMachineMutexName = L"Global\\EchoEditorMk2.GPU";

// A live process's creation time (FILETIME, 100 ns); 0 when it is gone or cannot be opened.
inline unsigned long long process_created(DWORD pid) {
    const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    if (!process) return 0;
    FILETIME at{}, exited, kernel, user;
    const bool ok = GetProcessTimes(process, &at, &exited, &kernel, &user) && WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    CloseHandle(process);
    return ok ? (static_cast<unsigned long long>(at.dwHighDateTime) << 32) | at.dwLowDateTime : 0;
}

// False when either process is gone.
inline bool started_before(DWORD older, DWORD younger) {
    const unsigned long long a = process_created(older), b = process_created(younger);
    return a != 0 && b != 0 && a < b;
}

inline std::atomic<bool>& interactive_process() {
    static std::atomic<bool> interactive{false};
    return interactive;
}

// The interactive editor guards each heavy job instead of holding the mutex for its whole session, and goes
// ahead of every test, selftest and bench process that asks for the lock after it.
inline void mark_interactive_process() { interactive_process() = true; }

// run_tests holds the machine mutex around a GPU run and sets ECHO_GPU_LOCK_HELD to its own pid for the
// process tree. It counts only while that pid is a live ancestor through live parents: a grandchild
// orphaned by a killed child keeps the variable but not the chain, so it takes the mutex itself.
inline bool lock_held_by_parent() {
    wchar_t text[16];
    const DWORD n = GetEnvironmentVariableW(L"ECHO_GPU_LOCK_HELD", text, 16);
    if (n == 0 || n >= 16) return false;
    wchar_t*            end = nullptr;
    const unsigned long holder = std::wcstoul(text, &end, 10);
    if (holder == 0 || *end != L'\0') return false;
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return false;
    std::unordered_map<DWORD, DWORD> parent_of;
    PROCESSENTRY32W entry{sizeof entry};
    for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry)) {
        parent_of[entry.th32ProcessID] = entry.th32ParentProcessID;
    }
    CloseHandle(snapshot);
    DWORD child = GetCurrentProcessId();
    for (int depth = 0; depth < 64; ++depth) {
        const auto it = parent_of.find(child);
        if (it == parent_of.end()) return false;
        const DWORD parent = it->second;
        // A dead parent's pid can belong to a younger process now; a real parent started first.
        if (!started_before(parent, child)) return false;
        if (parent == holder) return true;
        child = parent;
    }
    return false;
}

inline std::wstring machine_mutex_name() {
    wchar_t name[256];
    const DWORD n = GetEnvironmentVariableW(L"ECHO_GPU_MUTEX_NAME", name, 256);   // gpu_guard_tests only
    return n > 0 && n < 256 ? std::wstring(name, n) : std::wstring(kMachineMutexName);
}

// The fallback when the mutex cannot be made or waited on: a file held open with no sharing.
inline std::wstring lock_file_path(const std::wstring& mutex_name) {
    wchar_t dir[MAX_PATH];
    DWORD   n = 0;
    std::wstring path = ::echo::app_data_root().wstring();
    if (path.empty() || (!CreateDirectoryW(path.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)) {
        n = GetTempPathW(MAX_PATH, dir);
        path.assign(dir, n > 0 && n < MAX_PATH ? n - 1 : 0);
    }
    std::wstring file = mutex_name;
    for (wchar_t& c : file) {
        if (c == L'\\' || c == L'/' || c == L':') c = L'_';
    }
    return path + L"\\" + file + L".lock";
}

// An interactive editor's claim while it waits for the lock: a named event that lives exactly as long as a
// waiting editor keeps its handle open, so a crashed editor leaves no claim behind. Test, selftest and bench
// processes (tools\gpu_lock.ps1 too) ask for the lock only while no claim exists.
inline std::wstring interactive_claim_name(const std::wstring& mutex_name) { return mutex_name + L".Interactive"; }

inline bool interactive_claim_exists(const std::wstring& mutex_name) {
    const HANDLE claim = OpenEventW(SYNCHRONIZE, FALSE, interactive_claim_name(mutex_name).c_str());
    if (claim) {
        CloseHandle(claim);
        return true;
    }
    return GetLastError() == ERROR_ACCESS_DENIED;   // an elevated editor's claim exists all the same
}

// Who holds the lock, for the waiting message. Each holder writes "<pid> <creation time> <role> <purpose>" beside
// the lock file; the lock itself is the mutex and the file handle, so a record never grants anything. A record
// counts only while its pid is alive with that creation time: one left by a holder that died, or whose pid a
// newer process reuses, is stale and the next reader deletes it.
struct LockHolder {
    DWORD       pid = 0;
    bool        editor = false;   // an interactive editor; otherwise a test run, selftest or bench
    std::string purpose;
};

inline std::wstring holder_record_prefix(const std::wstring& mutex_name) { return lock_file_path(mutex_name) + L".holder."; }

// tools\gpu_lock.ps1 writes .NET's StartTime, which can round; a reused pid starts far later than a second.
inline constexpr unsigned long long kHolderStartSlack = 10'000'000;

inline std::string process_exe_name() {
    wchar_t     path[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    DWORD       start = n;
    while (start > 0 && path[start - 1] != L'\\') --start;
    std::string name;
    for (DWORD i = start; i < n && path[i] != L'.'; ++i) name += path[i] < 128 && path[i] > L' ' ? static_cast<char>(path[i]) : '_';
    return name;
}

inline void write_holder_record(const std::wstring& mutex_name, bool editor, const std::string& purpose) {
    const DWORD       pid = GetCurrentProcessId();
    const std::string line = std::to_string(pid) + ' ' + std::to_string(process_created(pid)) + (editor ? " editor " : " test ") + purpose + '\n';
    const HANDLE file = CreateFileW((holder_record_prefix(mutex_name) + std::to_wstring(pid)).c_str(), GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(file, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
    CloseHandle(file);
}

inline void remove_holder_record(const std::wstring& mutex_name) {
    DeleteFileW((holder_record_prefix(mutex_name) + std::to_wstring(GetCurrentProcessId())).c_str());
}

// The live holders other than this process. Stale records are deleted on the way.
inline std::vector<LockHolder> lock_holders(const std::wstring& mutex_name) {
    std::vector<LockHolder> holders;
    const std::wstring      prefix = holder_record_prefix(mutex_name);
    const std::wstring      dir = prefix.substr(0, prefix.find_last_of(L'\\') + 1);
    WIN32_FIND_DATAW        found;
    const HANDLE            search = FindFirstFileW((prefix + L"*").c_str(), &found);
    if (search == INVALID_HANDLE_VALUE) return holders;
    do {
        const std::wstring path = dir + found.cFileName;
        const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) continue;
        char  text[512];
        DWORD size = 0;
        const bool read = ReadFile(file, text, sizeof text - 1, &size, nullptr);
        CloseHandle(file);
        if (!read) continue;
        text[size] = '\0';
        unsigned long      pid = 0;
        unsigned long long created = 0;
        char               role[16] = {};
        int                purpose_at = 0;
        // A record being written reads short and is left alone; only a whole one can be judged stale.
        if (sscanf_s(text, "%lu %llu %15s %n", &pid, &created, role, static_cast<unsigned>(sizeof role), &purpose_at) < 3 || pid == 0) continue;
        if (pid == GetCurrentProcessId()) continue;
        const unsigned long long live = process_created(pid);
        if (live == 0 || created == 0 || (live > created ? live - created : created - live) > kHolderStartSlack) {
            DeleteFileW(path.c_str());
            continue;
        }
        std::string purpose(text + purpose_at);
        while (!purpose.empty() && (purpose.back() == '\n' || purpose.back() == '\r' || purpose.back() == ' ')) purpose.pop_back();
        holders.push_back({static_cast<DWORD>(pid), std::string(role) == "editor", std::move(purpose)});
    } while (FindNextFileW(search, &found));
    FindClose(search);
    return holders;
}

// "your other editor window", "an EchoConstruct test run (bake_gi_tests)", joined with "and"; "another program"
// when no live holder says who it is (an old build, or a holder that has not written its record yet).
inline std::string lock_holders_text(const std::vector<LockHolder>& holders) {
    std::string text;
    for (const LockHolder& h : holders) {
        const std::string who = h.editor          ? std::string("your other editor window")
                              : h.purpose.empty() ? std::string("an EchoConstruct test run")
                                                  : "an EchoConstruct test run (" + h.purpose + ")";
        if (text.find(who) == std::string::npos) text += (text.empty() ? "" : " and ") + who;
    }
    return text.empty() ? "another program" : text;
}

inline std::string machine_lock_holders_text() { return lock_holders_text(lock_holders(machine_mutex_name())); }

// The machine mutex, shared by every thread of this process. A kernel mutex belongs to the thread that
// took it, so one owner thread takes and releases it while the process-wide holder count is above zero.
class MachineLock {
public:
    static MachineLock& instance() {
        static MachineLock lock;
        return lock;
    }

    // Blocks until this process holds the mutex. on_wait runs once if another process holds it.
    // False only when cancelled() turned true first.
    bool acquire(const std::function<bool()>& cancelled, const std::function<void()>& on_wait) {
        std::unique_lock transition(transition_, std::defer_lock);
        while (!transition.try_lock_for(std::chrono::milliseconds(50))) {
            if (cancelled()) return false;
        }
        if (holders_ > 0 || lock_held_by_parent()) {
            ++holders_;
            return true;
        }
        abort_ = release_ = owned_ = false;
        name_ = machine_mutex_name();
        interactive_ = interactive_process();
        // Claimed before the owner thread asks, so a test taker that looks after this point stands aside.
        const HANDLE claim = interactive_ ? CreateEventW(nullptr, TRUE, FALSE, interactive_claim_name(name_).c_str()) : nullptr;
        owner_ = std::thread([this] { own(); });
        const auto asked = std::chrono::steady_clock::now();
        bool told = false;
        std::unique_lock state(state_);
        while (!owned_) {
            if (cancelled()) {
                abort_ = true;
                state.unlock();
                owner_.join();
                if (claim) CloseHandle(claim);
                return false;
            }
            if (!told && std::chrono::steady_clock::now() - asked > std::chrono::milliseconds(100)) {
                told = true;
                state.unlock();
                if (on_wait) on_wait();
                state.lock();
                continue;
            }
            woken_.wait_for(state, std::chrono::milliseconds(50));
        }
        if (claim) CloseHandle(claim);
        ++holders_;
        return true;
    }

    void release() {
        std::lock_guard transition(transition_);
        if (holders_ == 0 || --holders_ > 0 || !owner_.joinable()) return;
        stop_owner();
    }

    // Set for the rest of the process once the mutex failed: bakes then run in Background mode.
    bool degraded() const noexcept { return degraded_; }

    // The last GPU.LOCK.FAILED line, empty while the mutex works.
    std::string failure() {
        std::lock_guard state(state_);
        return failure_;
    }

    ~MachineLock() {
        if (owner_.joinable()) stop_owner();
    }

private:
    MachineLock() = default;

    void stop_owner() {
        {
            std::lock_guard state(state_);
            release_ = true;
        }
        woken_.notify_all();
        owner_.join();
    }

    bool aborted() {
        std::lock_guard state(state_);
        return abort_;
    }

    // Publishes the hold and blocks until release(). False when the acquirer already gave up.
    bool hold() {
        std::unique_lock state(state_);
        if (abort_) return false;
        owned_ = true;
        woken_.notify_all();
        woken_.wait(state, [this] { return release_; });
        return true;
    }

    // A test taker never asks while an interactive editor claims the lock, so that editor waits at most for the
    // job already running.
    bool yield_to_editor() const { return !interactive_ && interactive_claim_exists(name_); }

    void own() {
        const std::wstring& name = name_;
        const HANDLE        mutex = CreateMutexW(nullptr, FALSE, name.c_str());
        if (!mutex) return own_lock_file(name, "CreateMutexW", GetLastError());
        for (;;) {
            if (yield_to_editor()) {
                if (aborted()) {
                    CloseHandle(mutex);
                    return;
                }
                Sleep(50);
                continue;
            }
            // WAIT_ABANDONED: the last holder died holding it, which hands it to us.
            const DWORD r = WaitForSingleObject(mutex, 50);
            if (r == WAIT_OBJECT_0 || r == WAIT_ABANDONED) break;
            if (r == WAIT_FAILED) {
                const DWORD error = GetLastError();
                CloseHandle(mutex);
                return own_lock_file(name, "WaitForSingleObject", error);
            }
            if (aborted()) {
                CloseHandle(mutex);
                return;
            }
        }
        // A process refused the mutex (it is denied access exactly while a live peer holds or waits for
        // it) contends only for the lock file, so every holder takes the file too, mutex first.
        const HANDLE file = open_lock_file(lock_file_path(name), false);
        if (file != nullptr) {
            held_with_record();
            if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        }
        ReleaseMutex(mutex);
        CloseHandle(mutex);
    }

    // The mutex failed (an elevated and a normal process can disagree on a Global object's ACL). Never
    // full speed unguarded: the lock file every holder keeps open excludes the others, and bakes drop to
    // Background mode. Only if the file fails too does the job run unguarded, still in Background mode.
    void own_lock_file(const std::wstring& name, const char* call, DWORD error) {
        degraded_ = true;
        report("GPU.LOCK.FAILED: " + std::string(call) + " on the machine-wide GPU mutex failed (error " + std::to_string(error)
               + "); heavy GPU jobs are serialized by a lock file instead and bakes run in Background mode");
        const HANDLE file = open_lock_file(lock_file_path(name), true);
        if (file == nullptr) return;
        held_with_record();
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    }

    void held_with_record() {
        (void)lock_holders(name_);   // deletes the records of holders that died
        write_holder_record(name_, interactive_, process_exe_name());
        hold();
        remove_holder_record(name_);
    }

    // Opened with no sharing, so it is released when the handle closes or the process dies: a crash
    // never leaves a stale lock. Waits while another process has it open. INVALID_HANDLE_VALUE when the
    // file cannot be opened at all, nullptr when the acquirer gave up first.
    HANDLE open_lock_file(const std::wstring& path, bool degraded) {
        for (;;) {
            if (degraded && yield_to_editor()) {
                if (aborted()) return nullptr;
                Sleep(50);
                continue;
            }
            const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file != INVALID_HANDLE_VALUE) return file;
            const DWORD error = GetLastError();
            if (error != ERROR_SHARING_VIOLATION) {
                const std::string line = "the GPU lock file could not be opened (error " + std::to_string(error) + ")";
                if (degraded) {
                    report("GPU.LOCK.FAILED: " + line + "; this job runs unguarded in Background mode");
                } else {
                    say(line + "; the mutex still serializes processes that can open it");
                }
                return INVALID_HANDLE_VALUE;
            }
            if (aborted()) return nullptr;
            Sleep(50);
        }
    }

    static void say(const std::string& line) {
        std::fprintf(stderr, "gpu: %s\n", line.c_str());
        std::fflush(stderr);
        OutputDebugStringA(("echo " + line + "\n").c_str());
    }

    void report(const std::string& line) {
        say(line);
        std::lock_guard state(state_);
        failure_ = line;
    }

    std::timed_mutex        transition_;
    int                     holders_ = 0;   // guarded by transition_
    std::thread             owner_;
    std::mutex              state_;
    std::condition_variable woken_;
    bool                    owned_ = false, release_ = false, abort_ = false;
    std::wstring            name_;                 // set before the owner thread starts
    bool                    interactive_ = false;  // likewise
    std::string             failure_;   // guarded by state_
    std::atomic<bool>       degraded_{false};
};

// The first device removal or reset any device in this process reported. After it nothing may submit: a reset
// adapter that is fed more work resets again (FREEZE: TDRs 14 s apart), so the bake cancels, no heavy job starts and
// the viewport stops drawing until the editor restarts.
inline std::atomic<HRESULT>& device_lost_reason() {
    static std::atomic<HRESULT> reason{S_OK};
    return reason;
}
inline bool device_lost() { return device_lost_reason().load() != S_OK; }
inline void note_device_lost(HRESULT reason, const char* where) {
    if (!FAILED(reason)) return;
    HRESULT none = S_OK;
    if (!device_lost_reason().compare_exchange_strong(none, reason)) return;
    std::fprintf(stderr, "GPU-SAFE: device lost (0x%08X) at %s; all GPU submission stops.\n", static_cast<unsigned>(reason), where);
    std::fflush(stderr);
}
// W6-RENDER: shell::rebuild_gpu, once the whole chain runs on a new device. FREEZE above concerns the lost device; the
// new one may be fed.
inline void clear_device_lost() { device_lost_reason().store(S_OK); }

// Bakes and probe captures running in this process; the Content pre-render waits while it is above 0.
inline std::atomic<int>& exclusive_jobs() {
    static std::atomic<int> count{0};
    return count;
}

// While a bake or probe capture runs in this process the viewport draws at most one frame per this, so the
// job keeps most of the GPU. Input queues meanwhile and lands on the next frame.
inline constexpr std::chrono::milliseconds kViewportFrameDuringBake{33};

// The earliest the viewport's next frame may start; a time already past when no exclusive job runs.
inline std::chrono::steady_clock::time_point viewport_frame_not_before(std::chrono::steady_clock::time_point last_frame) {
    return exclusive_jobs() > 0 ? last_frame + kViewportFrameDuringBake : std::chrono::steady_clock::time_point{};
}

// Heavy jobs running now in this process, for the log's once-a-second "in flight" line.
struct InFlight {
    std::mutex mutex;
    std::vector<std::pair<const void*, std::pair<const char*, std::chrono::steady_clock::time_point>>> jobs;
};
inline InFlight& in_flight() {
    static InFlight jobs;
    return jobs;
}
inline std::string in_flight_text() {
    InFlight& f = in_flight();
    std::lock_guard lock(f.mutex);
    std::string text;
    const auto now = std::chrono::steady_clock::now();
    for (const auto& [owner, job] : f.jobs) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - job.second).count();
        text += (text.empty() ? "" : ", ") + std::string(job.first) + " " + std::to_string(ms) + " ms";
    }
    return text.empty() ? "no heavy job" : text + " (" + progress_text() + ")";
}

// Gates bakes and probe captures (exclusive jobs) against work that pauses for them, in this process.
struct ExclusiveGate {
    std::mutex              mutex;
    std::condition_variable idle;
    int                     yielding = 0;   // yielding jobs running now
};
inline ExclusiveGate& exclusive_gate() {
    static ExclusiveGate gate;
    return gate;
}

// Shared: nests inside any hold. Exclusive: a bake or probe capture; it first waits (bounded) for running
// yielding jobs to end. Yielding: the Content pre-render; it never starts or keeps waiting while an
// exclusive job is asked for, so a bake and a prop render never overlap on the GPU.
enum class GpuJobKind : unsigned char { Shared, Exclusive, Yielding };

inline constexpr std::chrono::milliseconds kYieldingDrainLimit{10000};

// One heavy GPU job: holds the machine mutex for its lifetime.
class HeavyGpuJob {
public:
    HeavyGpuJob(const char* name, GpuJobKind kind, const std::atomic<bool>* cancel = nullptr,
                const std::function<void()>& on_wait = {})
        : kind_(kind) {
        if (device_lost()) return;
        const auto cancelled = [cancel] { return cancel && cancel->load(); };
        ExclusiveGate& gate = exclusive_gate();
        if (kind_ == GpuJobKind::Exclusive) {
            std::unique_lock lock(gate.mutex);
            ++exclusive_jobs();
            const auto limit = std::chrono::steady_clock::now() + kYieldingDrainLimit;
            while (gate.yielding > 0 && !cancelled() && std::chrono::steady_clock::now() < limit) {
                gate.idle.wait_for(lock, std::chrono::milliseconds(50));
            }
            drain_timed_out_ = gate.yielding > 0 && !cancelled();
        } else if (kind_ == GpuJobKind::Yielding) {
            std::lock_guard lock(gate.mutex);
            if (exclusive_jobs() > 0) {
                yielded_ = true;
                return;
            }
            ++gate.yielding;
            counted_ = true;
        }
        held_ = MachineLock::instance().acquire(
            [&] { return cancelled() || (kind_ == GpuJobKind::Yielding && exclusive_jobs() > 0); }, on_wait);
        if (!held_) {
            yielded_ = kind_ == GpuJobKind::Yielding && !cancelled();
            return;
        }
        std::lock_guard lock(in_flight().mutex);
        in_flight().jobs.push_back({this, {name, std::chrono::steady_clock::now()}});
    }
    HeavyGpuJob(const char* name, bool exclusive, const std::atomic<bool>* cancel = nullptr,
                const std::function<void()>& on_wait = {})
        : HeavyGpuJob(name, exclusive ? GpuJobKind::Exclusive : GpuJobKind::Shared, cancel, on_wait) {}
    ~HeavyGpuJob() {
        if (held_) {
            {
                std::lock_guard lock(in_flight().mutex);
                auto& jobs = in_flight().jobs;
                for (auto it = jobs.begin(); it != jobs.end(); ++it) {
                    if (it->first == this) {
                        jobs.erase(it);
                        break;
                    }
                }
            }
            MachineLock::instance().release();
        }
        ExclusiveGate& gate = exclusive_gate();
        if (kind_ == GpuJobKind::Exclusive) {
            std::lock_guard lock(gate.mutex);
            --exclusive_jobs();
        } else if (counted_) {
            std::lock_guard lock(gate.mutex);
            --gate.yielding;
            gate.idle.notify_all();
        }
    }
    HeavyGpuJob(const HeavyGpuJob&) = delete;
    HeavyGpuJob& operator=(const HeavyGpuJob&) = delete;

    bool held() const noexcept { return held_; }
    // A yielding job that did not run because an exclusive job was running or asked for.
    bool yielded() const noexcept { return yielded_; }
    // An exclusive job that started although a yielding job was still running after kYieldingDrainLimit.
    bool drain_timed_out() const noexcept { return drain_timed_out_; }

private:
    GpuJobKind kind_;
    bool       held_ = false, yielded_ = false, drain_timed_out_ = false, counted_ = false;
};

// A test harness, selftest or bench holds the machine mutex from its first device until it exits.
inline void hold_for_process() {
    if (interactive_process()) return;
    static HeavyGpuJob held("process", false, nullptr, [] {
        set_phase("waiting for the GPU lock");
        std::fprintf(stderr, "gpu: another process holds the GPU lock; waiting for it\n");
        std::fflush(stderr);
    });
}

// Runs on_stall once if still alive after limit_ms: a witness for a wait that cannot be bounded (one
// inside a library), so the stall reaches the log even if that call never returns.
class Watchdog {
public:
    Watchdog(DWORD limit_ms, std::function<void()> on_stall)
        : thread_([this, limit_ms, on_stall = std::move(on_stall)] {
              std::unique_lock lock(mutex_);
              if (woken_.wait_for(lock, std::chrono::milliseconds(limit_ms), [this] { return done_; })) return;
              lock.unlock();
              on_stall();
          }) {}
    ~Watchdog() {
        {
            std::lock_guard lock(mutex_);
            done_ = true;
        }
        woken_.notify_all();
        thread_.join();
    }
    Watchdog(const Watchdog&) = delete;
    Watchdog& operator=(const Watchdog&) = delete;

private:
    std::mutex              mutex_;
    std::condition_variable woken_;
    bool                    done_ = false;
    std::thread             thread_;   // last: starts once the members above exist
};

enum class FenceWait { Done, Stalled, Lost };

// Where a wait that gave up is recorded besides stderr. The renderer points it at the bake log, so an incident's
// log names the stalled fence.
using WaitReport = void (*)(const char* line);
inline std::atomic<WaitReport>& wait_report_sink() {
    static std::atomic<WaitReport> sink{nullptr};
    return sink;
}

inline FenceWait report_gave_up(FenceWait outcome, UINT64 seen, UINT64 value, ULONGLONG waited_ms) {
    char line[200];
    std::snprintf(line, sizeof line, "GPU-SAFE: fence wait gave up (%s): fence %llu, waiting for %llu, after %llu ms",
                  outcome == FenceWait::Lost ? "device removed" : "no progress", static_cast<unsigned long long>(seen),
                  static_cast<unsigned long long>(value), static_cast<unsigned long long>(waited_ms));
    std::fputs(line, stderr);
    std::fputc('\n', stderr);
    std::fflush(stderr);
    if (const WaitReport sink = wait_report_sink().load()) sink(line);
    if (outcome == FenceWait::Lost) note_device_lost(DXGI_ERROR_DEVICE_REMOVED, "a fence wait");
    return outcome;
}

// Waits for fence >= value. Stalled: the fence did not move for stall_ms. Lost: device removed (the
// fence reads UINT64_MAX). Never waits forever; either outcome is reported.
inline FenceWait wait_fence(ID3D12Fence* fence, UINT64 value, HANDLE event, DWORD stall_ms = 3000) {
    const ULONGLONG started = GetTickCount64();
    UINT64          seen = fence->GetCompletedValue();
    ULONGLONG       moved = started;
    if (seen < value && event) fence->SetEventOnCompletion(value, event);
    for (;;) {
        if (seen == UINT64_MAX) return report_gave_up(FenceWait::Lost, seen, value, GetTickCount64() - started);
        if (seen >= value) return FenceWait::Done;
        if (event) WaitForSingleObject(event, 20);
        else Sleep(1);
        const UINT64 now = fence->GetCompletedValue();
        if (now != seen) seen = now, moved = GetTickCount64();
        else if (GetTickCount64() - moved >= stall_ms) return report_gave_up(FenceWait::Stalled, seen, value, GetTickCount64() - started);
    }
}

// Objects the GPU may still read after a bounded wait gave up. Freeing them hands the GPU freed memory: a page
// fault no TDR recovers from, which freezes the whole PC. They stay alive until their fence passes or the
// device is removed (the fence then reads UINT64_MAX), never on a timer.
class GpuParking {
public:
    using Completed = std::function<UINT64()>;

    // Never destroyed: a static's destructor runs on every normal exit and would free what a stalled queue may still
    // read. Whatever is parked at exit stays alive and goes with the process.
    static GpuParking& instance() {
        static GpuParking& parking = make_instance();
        return parking;
    }

    // free_parked_at_exit: probe_safe_tests' must-fail arm, the old static whose destructor freed every entry at exit.
    static bool exit_frees_parked_mutant() { return mutant_arm() == "free_parked_at_exit"; }

    // release_on_timeout: probe_safe_tests' must-fail arm, the old behaviour that freed under the GPU.
    explicit GpuParking(bool release_on_timeout = false) : release_on_timeout_(release_on_timeout) {}

    void park(const char* what, Completed completed, UINT64 value, std::shared_ptr<void> objects) {
        const UINT64 seen = completed();
        std::fprintf(stderr, "GPU-SAFE: %s did not finish on the GPU (fence %llu of %llu); its objects stay alive until it does.\n",
                     what, static_cast<unsigned long long>(seen), static_cast<unsigned long long>(value));
        if (release_on_timeout_) return;
        std::lock_guard lock(mutex_);
        parked_.push_back({what, std::move(completed), value, std::move(objects)});
    }

    // Frees what the GPU has finished with; returns how many entries stay parked.
    std::size_t reap() {
        std::vector<std::shared_ptr<void>> finished;   // released outside the lock: a destructor may park again
        std::size_t                        left = 0;
        {
            std::lock_guard lock(mutex_);
            std::erase_if(parked_, [&](Entry& e) {
                if (e.completed() < e.value) return false;
                finished.push_back(std::move(e.objects));
                return true;
            });
            left = parked_.size();
        }
        return left;
    }

    std::size_t parked() const {
        std::lock_guard lock(mutex_);
        return parked_.size();
    }

    // Entries whose fence has not passed: the GPU may still read their objects.
    std::size_t in_flight() const {
        std::lock_guard lock(mutex_);
        return static_cast<std::size_t>(
            std::count_if(parked_.begin(), parked_.end(), [](const Entry& e) { return e.completed() < e.value; }));
    }

private:
    struct Entry {
        const char*           what;
        Completed             completed;
        UINT64                value;
        std::shared_ptr<void> objects;
    };
    static std::string mutant_arm() {
        char        text[32]{};
        const DWORD n = GetEnvironmentVariableA("ECHO_PROBESAFE_MUTANT", text, sizeof text);
        return n > 0 && n < sizeof text ? std::string(text) : std::string();
    }
    static GpuParking& make_instance() {
        if (exit_frees_parked_mutant()) {
            static GpuParking destroyed_at_exit;
            return destroyed_at_exit;
        }
        GpuParking* kept = new GpuParking(mutant_arm() == "release_on_timeout");
        std::atexit(report_at_exit);
        return *kept;
    }
    static void report_at_exit() {
        if (const std::size_t n = instance().in_flight()) {
            std::fprintf(stderr, "GPU-SAFE: exiting with %zu parked entr%s the GPU has not finished; left to the OS, not freed.\n", n,
                         n == 1 ? "y" : "ies");
            std::fflush(stderr);
        }
    }
    const bool         release_on_timeout_;
    mutable std::mutex mutex_;
    std::vector<Entry> parked_;
};

// The fence's completed value, holding a reference so a parked entry can outlive the fence's owner.
inline GpuParking::Completed fence_progress(ID3D12Fence* fence) {
    fence->AddRef();
    std::shared_ptr<ID3D12Fence> held(fence, [](ID3D12Fence* f) { f->Release(); });
    return [held] { return held->GetCompletedValue(); };
}

// The decision every bounded wait ends in: `objects` drop with their last owner once the GPU finished with them,
// and are parked until `completed` reaches `value` when the wait gave up. Returns `finished`.
inline bool release_or_park(const char* what, bool finished, GpuParking::Completed completed, UINT64 value,
                            std::shared_ptr<void> objects, GpuParking& parking = GpuParking::instance()) {
    if (!finished) parking.park(what, std::move(completed), value, std::move(objects));
    return finished;
}

// For the end of main. With parked work still in flight the process ends here, before exit handlers, static
// destructors and DLL detach run: none of them may release what the GPU still reads, and the kernel tears the
// device context down before the process's memory goes.
inline void end_if_gpu_busy(int exit_code) {
    if (GpuParking::exit_frees_parked_mutant()) return;
    const std::size_t in_flight = GpuParking::instance().in_flight();
    if (in_flight == 0) return;
    std::fprintf(stderr, "GPU-SAFE: %zu parked entr%s still in flight at exit; the process ends without releasing them.\n",
                 in_flight, in_flight == 1 ? "y" : "ies");
    std::fflush(nullptr);
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(exit_code));
}

// For objects a queue reads that cannot be parked (the UI's device objects, the swapchain): `release` runs only
// after `drained` reports the queue finished; otherwise they stay as they are. Returns `drained`.
template <class Release>
bool release_if_drained(const char* what, bool drained, Release&& release) {
    if (drained) {
        release();
        return true;
    }
    std::fprintf(stderr, "GPU-SAFE: %s not released: the GPU queue did not drain.\n", what);
    return false;
}

// Breadcrumbs never recorded read DXGI_ERROR_UNSUPPORTED; a live device recording them answers
// NOT_CURRENTLY_AVAILABLE until it is removed (measured by gpu_guard_tests).
inline bool dred_active(ID3D12Device* device) {
    ID3D12DeviceRemovedExtendedData* dred = nullptr;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dred)))) return false;
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT out{};
    const HRESULT hr = dred->GetAutoBreadcrumbsOutput(&out);
    dred->Release();
    return hr != DXGI_ERROR_UNSUPPORTED;
}

/// Process-wide: applies to every device created after the call. Breadcrumb contexts keep the strings of
// BeginEvent/SetMarker, so a device-lost log names the pass and the draw that was in flight.
inline void enable_dred() {
    ID3D12DeviceRemovedExtendedDataSettings* settings = nullptr;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&settings)))) {
        settings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        settings->Release();
    }
    ID3D12DeviceRemovedExtendedDataSettings1* contexts = nullptr;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&contexts)))) {
        contexts->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        contexts->Release();
    }
}

}  // namespace echo::gpusafe
