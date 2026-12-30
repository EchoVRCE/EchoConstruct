// Indexes the installed maps and arms the prologue-guarded hooks that serve them, in EvrMapLoader.dll and
// EchoMapLoader.dll alike.
//
// The host calls start_loader once, at boot, before any engine file I/O (evr_entry.cpp; nevr_entry.cpp
// from nevr's early plugin pass). It reads the maps (file reads only) and arms four core hooks, plus the three
// D2c hooks (d2c_hooks.hpp) when a map has something to redirect. The D2c sites are verified as a
// group of their own, so a foreign patch there (nevr's own IndexLookup detour) costs only D2c.
// AddManifestPackage is never called here -- the resource manager does not exist yet -- only from
// the level-load hook. Nothing is written inside the game install: maps, cache and log all live
// under the loader root.

#include <windows.h>

#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <cstdio>
#include <exception>
#include <functional>
#include <string>
#include <string_view>
#include <vector>
#include <algorithm>

#include <echo/distribution/kfclvl_format.hpp>

#include "config_hook.hpp"
#include "crash_site.hpp"
#include "submode_gate.hpp"
#include "d2c_hooks.hpp"
#include "echo_hook.hpp"
#include "engine_limits.hpp"
#include "engine_probe.hpp"
#include "link_hook.hpp"
#include "map_loader.hpp"
#include "guard_groups.hpp"
#include "loader_host.hpp"
#include "map_loader_pins.hpp"
#include "offline_launch.hpp"
#include "testmap.hpp"
#include "ui_notice.hpp"
#include "vtable_slot.hpp"
#include "../script-host/host.hpp"
#include "../script-host/link.hpp"

namespace {

using namespace echo;
using namespace echo::maploader;

// Paths the engine may be handed back are UTF-8 of at most kEnginePathChars wide characters.
constexpr std::size_t kRedirectBytes = kEnginePathChars * 3;

HANDLE         g_log = INVALID_HANDLE_VALUE;
SRWLOCK        g_log_lock = SRWLOCK_INIT;
MapLoader      g_loader;
loader::HookSet g_hooks;
std::uintptr_t g_base = 0;
std::unique_ptr<EngineProbe> g_probe;
std::unique_ptr<submode::Gate> g_submode_gate;
std::unique_ptr<D2cHooks>    g_level_hooks;   // null unless the D2c hooks are armed
// The JsonConfig lookup as the engine answers it, never swapped: the function itself, or its trampoline once
// the config hook is armed. The probe asks about the real key, so it calls through this.
FnJsonConfigFind             g_json_find = nullptr;
bool                         g_notices_queued = false;

// Set when any C++ exception reaches a hook or start_loader: from then on every hook is a plain call to
// the engine's original.
std::atomic<bool> g_disabled{false};

// A test launch: no map is mounted, served or live until this game is known to be offline. Set before any hook is in.
bool              g_offline_only = false;
std::atomic<bool> g_early_level_logged{false};

bool waiting_for_offline() noexcept { return g_offline_only && !offline_launch_applied(); }

loader::FnFileOpen   o_FileOpen = nullptr;
loader::FnFileExists o_FileExists = nullptr;
loader::FnLevelLoad  o_LevelLoad = nullptr;
FnLoadScript         o_LoadScript = nullptr;

std::function<void(int, std::string_view)> g_host_log;   // the host's log; empty when it has none

void log_file_line(std::string_view text) noexcept {
    try {
        SYSTEMTIME t;
        GetLocalTime(&t);
        char stamp[32];
        const int n = std::snprintf(stamp, sizeof stamp, "%04u-%02u-%02u %02u:%02u:%02u.%03u ", t.wYear,
                                    t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
        std::string line(stamp, static_cast<std::size_t>(n));
        line.append(text);
        line.append("\r\n");
        AcquireSRWLockExclusive(&g_log_lock);
        if (g_log != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(g_log, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
        }
        ReleaseSRWLockExclusive(&g_log_lock);
        OutputDebugStringA(("[EchoMapLoader] " + line).c_str());
    } catch (...) {
    }
}

void log_line(std::string_view text) noexcept {
    log_file_line(text);
    if (!g_host_log) return;
    try {
        g_host_log(host_log_level(text), text);
    } catch (...) {
    }
}

void flush_log() noexcept {
    AcquireSRWLockExclusive(&g_log_lock);
    if (g_log != INVALID_HANDLE_VALUE) FlushFileBuffers(g_log);
    ReleaseSRWLockExclusive(&g_log_lock);
}

// Stops every redirect without taking the session lock: this may run inside a hook that holds the
// engine's R+80, and the session holds its own lock across the barrier on R+80. The session latches
// its taint at the next level-load fire (D2cHooks::disabled_fire).
void disable(const char* where, const char* why) noexcept {
    g_disabled.store(true);
    g_d2c.hooks.store(nullptr);
    g_loader.live().store(nullptr);
    char line[320];
    std::snprintf(line, sizeof line,
                  "loader.disabled in %s: %s; every hook now passes straight through to the engine", where, why);
    log_line(line);
}

// Runs a hook's own work so nothing it throws (bad_alloc included) ever unwinds into the engine.
template <class Body>
void guarded(const char* where, Body&& body) noexcept {
    if (g_disabled.load(std::memory_order_relaxed) || waiting_for_offline()) return;
    try {
        body();
    } catch (const std::exception& e) {
        disable(where, e.what());
    } catch (...) {
        disable(where, "unknown exception");
    }
}

#ifdef ECHO_LOADER_TEST_SWITCHES
std::wstring env_w(const wchar_t* name) {
    wchar_t buf[1024];
    const DWORD n = GetEnvironmentVariableW(name, buf, 1024);
    return (n == 0 || n >= 1024) ? std::wstring() : std::wstring(buf, n);
}
#endif

std::string to_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

// The root may sit several folders below one that exists (an ECHOMAPS_ROOT a runner set, or a fresh nevr root).
void create_dirs(const std::wstring& dir) {
    for (std::size_t at = dir.find_first_of(L"\\/", 3); at != std::wstring::npos; at = dir.find_first_of(L"\\/", at + 1)) {
        CreateDirectoryW(dir.substr(0, at).c_str(), nullptr);
    }
    CreateDirectoryW(dir.c_str(), nullptr);
}

void open_log(const std::wstring& root) {
    create_dirs(root);
    // Every process starts a fresh log: Build & Play tails it from offset 0, so a MERGED line left
    // from an earlier session must never be read as this one's. One previous session is kept.
    const std::wstring path = root + L"\\" + std::wstring(kfclvl::kLoaderLogName);
    MoveFileExW(path.c_str(), (root + L"\\EchoMapLoader.prev.log").c_str(), MOVEFILE_REPLACE_EXISTING);
    g_log = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_log == INVALID_HANDLE_VALUE) {
        // A second game process (a local server next to a client) holds the main log.
        const std::wstring alt = root + L"\\EchoMapLoader." + std::to_wstring(GetCurrentProcessId()) + L".log";
        g_log = CreateFileW(alt.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
    }
}

std::string hex(std::uint64_t v) {
    char buf[20];
    std::snprintf(buf, sizeof buf, "0x%016llX", static_cast<unsigned long long>(v));
    return buf;
}

std::int64_t __fastcall h_FileExists(const char* path, void* a2, void* a3, void* a4) {
    char redirected[kRedirectBytes];
    const char* target = path;
    guarded("FileExists", [&] {
        if (g_loader.redirect(path, redirected, sizeof redirected)) {
            target = redirected;
            log_line(std::string("loader.redirect.exists ") + path + " -> " + redirected);
        }
    });
    return o_FileExists(target, a2, a3, a4);
}

std::int64_t __fastcall h_FileOpen(const char* path, std::int32_t mode, void* out, void* a4) {
    char redirected[kRedirectBytes];
    const char* target = path;
    guarded("FileOpen", [&] {
        if (g_loader.redirect(path, redirected, sizeof redirected)) {
            target = redirected;
            log_line(std::string("loader.redirect.open ") + path + " -> " + redirected);
        }
    });
    return o_FileOpen(target, mode, out, a4);
}

HMODULE __fastcall h_LoadScript(const char* name, std::int64_t main_arg, int call_main, int try_get_module_handle) {
    char redirected[kRedirectBytes];
    ScriptAnswer answer = ScriptAnswer::NotOurs;
    guarded("script LoadLibrary", [&] {
        answer = ScriptAnswer::Refused;
        answer = g_loader.script_to_load(name, redirected, sizeof redirected);
    });
    if (answer == ScriptAnswer::Refused) {
        guarded("script LoadLibrary", [&] { log_line(std::string("loader.script ") + name + " REFUSED"); });
        SetLastError(ERROR_FILE_INVALID);
        return nullptr;
    }
    const bool ours = answer == ScriptAnswer::Load;
    HMODULE module = o_LoadScript(ours ? redirected : name, main_arg, call_main, try_get_module_handle);
    if (ours) {
        const DWORD error = module ? 0 : GetLastError();
        guarded("script LoadLibrary", [&] {
            log_line(std::string("loader.script ") + name + " -> " + redirected +
                     (module ? " loaded" : " FAILED to load, win32 error " + std::to_string(error)));
        });
    }
    return module;
}

void mount(void* resource_manager, const MountStep& step) {
    const InstalledMap& map = g_loader.maps()[step.map];
    const std::string what = hex(step.package) + " map=" + map.file_name + " kind=adds";
    log_line("loader.mount.attempt AddManifestPackage H=" + what);
    auto add_manifest_package =
        reinterpret_cast<loader::FnAddManifestPackage>(g_base + loader::kRvaAddManifestPackage);
    const std::int64_t rc = add_manifest_package(resource_manager, step.package, 0, nullptr, nullptr, nullptr);
    log_line("loader.mount.result AddManifestPackage(aggr=" +
             hex(reinterpret_cast<std::uintptr_t>(resource_manager)) + ", H=" + what +
             ") rc=" + std::to_string(rc) + " " + (rc == 0 ? std::string(kfclvl::kMountMergedMarker) : "-> NOT MERGED"));
    g_loader.on_mount_result(step, rc);
}

[[noreturn]] void block(const BlockInfo& info) {
    block_and_exit(info, [](std::string_view line) {
        log_line(line);
        flush_log();
    });
}

// Per fire (design section 3): mount the adds, flush notices, ask the session, then either block
// before the level loads or load it and tell the session it finished.
std::int64_t __fastcall h_LevelLoad(void* space, std::uint64_t level_hash, void* a3, void* a4) {
    if (waiting_for_offline() && !g_early_level_logged.exchange(true)) {
        log_line("loader.offline.late a level loads before the offline start has reported success; no map is loaded until it does");
    }
    Verdict verdict;
    bool    fired = false;
    // The CResourceManager singleton is in the BSS tail of .data: zero until boot creates it.
    guarded("level load", [&] {
        void* resource_manager = *reinterpret_cast<void**>(g_base + loader::kRvaAggregator);
        for (const MountStep& step : g_loader.on_level_load(level_hash, resource_manager != nullptr)) {
            mount(resource_manager, step);
        }
    });
    // Asked for a level only a refused map has, the game would crash.
    std::optional<std::string> refusal;
    guarded("refused level", [&] { refusal = g_loader.refusal_of(level_hash); });
    if (refusal) block({.kind = BlockInfo::Kind::Refused, .level = level_hash, .refusal = *refusal});
    flush_notices();
    if (g_level_hooks) {
        guarded("level session", [&] {
            verdict = g_level_hooks->before_load(space, level_hash);
            fired = true;
        });
        if (g_disabled.load()) {
            fired = false;
            if (const std::optional<BlockInfo> info = g_level_hooks->disabled_fire(level_hash)) block(*info);
        } else if (verdict.block) {
            block(verdict.info);
        }
    }
    const std::int64_t rc = o_LevelLoad(space, level_hash, a3, a4);
    if (fired) guarded("level session", [&] { g_level_hooks->after_load(space); });
    return rc;
}

void log_guard_failures(const std::vector<loader::GuardFailure>& failures) {
    for (const loader::GuardFailure& f : failures) {
        char detail[160];
        if (f.unreadable) {
            std::snprintf(detail, sizeof detail, "%s @ rva 0x%X: prologue unreadable", f.symbol, f.rva);
        } else {
            std::snprintf(detail, sizeof detail, "%s @ rva 0x%X: byte %zu expected 0x%02X, found 0x%02X",
                          f.symbol, f.rva, f.offset, f.expected, f.actual);
        }
        log_line(std::string("loader.guard.refused ") + detail);
    }
}

#ifdef ECHO_LOADER_TEST_SWITCHES
// ECHO_TESTMAP_PRESS: a test launch presses named screen buttons with no player, as the pointer would.
using FnPointerPass = void(__fastcall*)(std::uint8_t* list);
using FnFireDelegate = void(__fastcall*)(void* owner, void* entry, std::uint64_t symbol, int one);
FnPointerPass o_PointerPass = nullptr;

struct PendingPress {
    testmap::PressRequest request;
    std::uint64_t         first_seen = 0;   // GetTickCount64 at the first pass holding the element
    std::uint64_t         last_seen = 0;    // the latest pass holding it: other lists never hold it, so absence is by time
    std::uint8_t*         list = nullptr;   // the pass that hovered it: press and release happen in the same list
    int                   stage = 0;        // 0 waiting, 1 hovered, 2 pressed, 3 released
    std::uint64_t         stage_at = 0;
    bool                  after_logged = false;
    bool                  gone_logged = false;
};
// The interact state control polls the pointer behaviour's hover/press words once per frame and picks
// its next state by the current one, so each step must stay up for some frames, as with a real pointer.
constexpr std::uint64_t kHoverToPressMs = 250;
constexpr std::uint64_t kPressHoldMs = 250;
std::array<PendingPress, testmap::kMaxPresses> g_presses{};
std::size_t                                   g_press_count = 0;
std::vector<std::uint64_t>                    g_text_watch;   // ECHO_TESTMAP_TEXTS
constexpr std::uint64_t                       kTextAfterMs = 1000;   // the press's script runs within a few frames
constexpr std::uint64_t                       kGoneAfterMs = 1000;   // a held element's list passes every frame

// Printable, short, and never a line the game.log allow-list would withhold.
std::string loggable_text(const std::string& text) {
    std::string out;
    for (const char ch : text.substr(0, 48)) out += ch >= 0x20 && ch < 0x7F && ch != '"' ? ch : '.';
    std::string lower = out;
    for (char& ch : lower) ch = static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch + 32 : ch);
    for (const char* banned : {"http", "://", "?", "token", "auth", "account", "user"})
        if (lower.find(banned) != std::string::npos) return "(withheld)";
    return out;
}

// One line per canvas of the pass (the entries' distinct owners, in pass order): the watched texts it holds, and
// whether it holds the pressed element.
void log_texts(std::uint8_t* list, std::uint64_t pressed, const char* when) {
    if (g_text_watch.empty()) return;
    const std::uint16_t count = *reinterpret_cast<const std::uint16_t*>(list + 0x18);
    std::uint8_t* const entries = *reinterpret_cast<std::uint8_t**>(list + 0x20);
    std::vector<std::uint8_t*> owners;
    std::vector<bool>          holds;
    for (std::uint16_t i = 0; entries != nullptr && i < count; ++i) {
        std::uint8_t* const entry = entries + i * testmap::kPointerEntryBytes;
        auto* const owner = *reinterpret_cast<std::uint8_t**>(entry + testmap::kPointerOwnerOff);
        const auto* prim = *reinterpret_cast<const std::uint64_t* const*>(entry + testmap::kPointerPrimOff);
        if (owner == nullptr) continue;
        const auto at = std::ranges::find(owners, owner);
        const bool has = prim != nullptr && *prim == pressed;
        if (at == owners.end()) {
            owners.push_back(owner);
            holds.push_back(has);
        } else if (has) {
            holds[static_cast<std::size_t>(at - owners.begin())] = true;
        }
    }
    for (std::size_t c = 0; c < owners.size(); ++c) {
        std::string line;
        for (const std::uint64_t element : g_text_watch) {
            const std::optional<std::string> text = testmap::canvas_text(owners[c], element);
            if (text) line += " " + hex(element) + "=\"" + loggable_text(*text) + "\"";
        }
        if (line.empty()) continue;
        log_line(std::string("loader.testmap.text ") + when + " " + hex(pressed) + " canvas " + std::to_string(c + 1) + "/" +
                 std::to_string(owners.size()) + (holds[c] ? " (pressed here)" : "") + line);
    }
}

// The first entry of the pass whose element is `element`, and how many share that name.
std::uint8_t* entry_named(std::uint8_t* list, std::uint64_t element, std::size_t& sharing) {
    const std::uint16_t count = *reinterpret_cast<const std::uint16_t*>(list + 0x18);
    std::uint8_t* const entries = *reinterpret_cast<std::uint8_t**>(list + 0x20);
    std::uint8_t*       first = nullptr;
    sharing = 0;
    for (std::uint16_t i = 0; entries != nullptr && i < count; ++i) {
        std::uint8_t* const entry = entries + i * testmap::kPointerEntryBytes;
        const auto* prim = *reinterpret_cast<const std::uint64_t* const*>(entry + testmap::kPointerPrimOff);
        if (prim == nullptr || *prim != element) continue;
        if (first == nullptr) first = entry;
        ++sharing;
    }
    return first;
}

void fire_state(std::uint8_t* entry, std::uint32_t symbol_rva) {
    const auto fire = reinterpret_cast<FnFireDelegate>(g_base + testmap::kRvaFireDelegate);
    fire(*reinterpret_cast<void**>(entry + testmap::kPointerOwnerOff), entry,
         *reinterpret_cast<const std::uint64_t*>(g_base + symbol_rva), 1);
}

template <class T>
void put_at(std::uint8_t* entry, std::size_t off, T v) { std::memcpy(entry + off, &v, sizeof v); }

// After the engine's own pass, the steps a real pointer makes: hover, press, release, each a later
// pass of the same list, with the idle countdown held off throughout. Each request is one press; an element named
// twice is pressed again at its later time, or logged gone when no pointer behaviour holds it by then. The watched
// texts are logged before each step, so what the hover and the press wrote is seen before the next step runs.
void __fastcall h_PointerPass(std::uint8_t* list) {
    o_PointerPass(list);
    if (list == nullptr) return;
    guarded("test press", [&] {
        const std::uint64_t now = GetTickCount64();
        for (std::size_t i = 0; i < g_press_count; ++i) {
            PendingPress& p = g_presses[i];
            if (p.stage != 0 && p.list != list) continue;
            if (p.stage == 3) {
                if (!p.after_logged && now - p.stage_at >= kTextAfterMs) {
                    p.after_logged = true;
                    log_texts(list, p.request.element, "after");
                }
                continue;
            }
            std::size_t   sharing = 0;
            std::uint8_t* entry = entry_named(list, p.request.element, sharing);
            if (entry == nullptr) {
                if (p.stage == 0 && p.first_seen != 0 && !p.gone_logged && now - p.first_seen >= p.request.delay_ms &&
                    now - p.last_seen >= kGoneAfterMs) {
                    p.gone_logged = true;
                    log_line("loader.testmap.press gone " + hex(p.request.element) + ": no pointer behaviour holds it at " +
                             std::to_string(p.request.delay_ms) + " ms");
                }
                continue;
            }
            p.last_seen = now;
            if (p.stage == 0) {
                if (p.first_seen == 0) {
                    p.first_seen = now;
                    log_line("loader.testmap.press seen " + hex(p.request.element) + " on " + std::to_string(sharing) +
                             " pointer behaviour(s); pressing the first in " + std::to_string(p.request.delay_ms) + " ms");
                }
                if (now - p.first_seen < p.request.delay_ms) continue;
                log_texts(list, p.request.element, "before");
                put_at<std::uint16_t>(entry, testmap::kPointerHoverOff, 2);
                put_at<float>(entry, testmap::kPointerIdleTimerOff, 1.f);
                fire_state(entry, testmap::kRvaHoverSymbol);
                p.list = list;
                p.stage = 1;
                p.stage_at = now;
                log_line("loader.testmap.press hovered " + hex(p.request.element));
                continue;
            }
            put_at<float>(entry, testmap::kPointerIdleTimerOff, 1.f);
            if (p.stage == 1 && now - p.stage_at >= kHoverToPressMs) {
                log_texts(list, p.request.element, "hovered");
                put_at<std::uint16_t>(entry, testmap::kPointerPressOff, 2);
                fire_state(entry, testmap::kRvaPressSymbol);
                p.stage = 2;
                p.stage_at = now;
                log_line("loader.testmap.press pressed " + hex(p.request.element));
            } else if (p.stage == 2 && now - p.stage_at >= kPressHoldMs) {
                log_texts(list, p.request.element, "pressed");
                put_at<std::uint16_t>(entry, testmap::kPointerPressOff, 1);
                fire_state(entry, testmap::kRvaReleaseSymbol);
                p.stage = 3;
                p.stage_at = now;
                log_line("loader.testmap.press released " + hex(p.request.element));
            }
        }
    });
}

void install_presses() {
    const std::wstring spec = env_w(L"ECHO_TESTMAP_PRESS");
    if (spec.empty()) return;
    const std::vector<testmap::PressRequest> presses = testmap::parse_presses(spec);
    if (presses.empty()) {
        log_line("loader.testmap.press refused ECHO_TESTMAP_PRESS is not <16 hex digits>@<seconds>[,...] "
                 "(at most 8 elements, none repeated)");
        return;
    }
    const loader::LiveModuleBytes     live(g_base);
    std::vector<loader::GuardFailure> failures;
    if (!loader::verify_prologues(live, failures, std::span<const loader::PrologueGuard>(&testmap::kFireDelegateGuard, 1))) {
        log_guard_failures(failures);
        log_line("loader.testmap.press refused");
        return;
    }
    constexpr std::pair<std::uint32_t, const char*> kSymbols[] = {
        {testmap::kRvaHoverSymbol, "OlPrEfIxbhvr_delegate_OnPointerInteractHover"},
        {testmap::kRvaPressSymbol, "OlPrEfIxbhvr_delegate_OnPointerInteractPress"},
        {testmap::kRvaReleaseSymbol, "OlPrEfIxbhvr_delegate_OnPointerInteractRelease"},
    };
    for (const auto& [rva, name] : kSymbols) {
        if (std::memcmp(reinterpret_cast<const void*>(g_base + rva + 8), name, std::strlen(name) + 1) != 0) {
            log_line(std::string("loader.testmap.press refused the symbol at rva ") + hex(rva) + " is not " + (name + 8));
            return;
        }
    }
    void** const slot = reinterpret_cast<void**>(g_base + testmap::kRvaPointerPassSlot);
    if (!slot_holds(slot, g_base + testmap::kRvaPointerPass, "pointer pass", log_line)) return;
    o_PointerPass = reinterpret_cast<FnPointerPass>(g_base + testmap::kRvaPointerPass);
    if (!store_slot(slot, reinterpret_cast<void*>(&h_PointerPass), "pointer pass", log_line)) return;
    for (const testmap::PressRequest& r : presses) g_presses[g_press_count++].request = r;
    log_line("loader.testmap.press armed for " + std::to_string(g_press_count) + " element(s)");
    if (const std::wstring texts = env_w(L"ECHO_TESTMAP_TEXTS"); !texts.empty()) {
        g_text_watch = testmap::parse_text_watch(texts);
        log_line(g_text_watch.empty() ? std::string("loader.testmap.text refused ECHO_TESTMAP_TEXTS is not <16 hex digits>[,...] "
                                                    "(at most 8 elements, none repeated)")
                                      : "loader.testmap.text watching " + std::to_string(g_text_watch.size()) + " element(s)");
    }
}
#endif   // ECHO_LOADER_TEST_SWITCHES

// Some map has something to redirect: override rows, config redirects or an override script (exactly
// the maps MapLoader built a MapRedirects for).
bool any_redirects() {
    for (std::size_t m = 0; m < g_loader.maps().size(); ++m) {
        if (g_loader.redirects(m) != nullptr) return true;
    }
    return false;
}

// The JsonConfig lookup is hooked only when some map swaps a config key (design section 5.2).
std::size_t config_swaps() {
    std::size_t n = 0;
    for (std::size_t m = 0; m < g_loader.maps().size(); ++m) {
        if (const MapRedirects* r = g_loader.redirects(m)) n += r->swaps().size();
    }
    return n;
}

void* __fastcall json_find_unswapped(std::uint64_t key) { return g_json_find(key); }

// Without an armed level-load hook nothing would ever show a refused file's notice, so it gets a thread
// of its own; nothing here waits on it.
DWORD WINAPI flush_notices_thread(void*) {
    flush_notices();
    return 0;
}

void show_notices_without_hooks() {
#ifndef EMK2_MUTANT_NO_UNHOOKED_NOTICE
    if (!g_notices_queued) return;
    if (HANDLE thread = CreateThread(nullptr, 0, &flush_notices_thread, nullptr, 0, nullptr)) {
        CloseHandle(thread);
    } else {
        log_line("loader.notice.ui unavailable: CreateThread failed, error " + std::to_string(GetLastError()));
    }
#else
    (void)&flush_notices_thread;
#endif
}

bool install_hooks(std::string_view early_advice) {
    const loader::LiveModuleBytes live(g_base);
    const GuardGroups groups = verify_guard_groups(live);
    log_guard_failures(groups.failures);
    const auto refuse = [](const std::string& why) {
        log_line("loader.install.refused " + why +
                 "; nothing was patched, the game runs stock (this loader supports echovr.exe md5 " +
                 loader::kPinnedExeMd5 + " only)");
        return false;
    };
    if (!groups.core) {
        // A core prologue only another module's detour changed: this loader started after that module hooked it.
        if (const std::string late = loaded_late_refusal(live, g_base, early_advice); !late.empty()) {
            log_line(late);
            return false;
        }
        return refuse("RefusedPrologueMismatch");
    }
    for (const std::string& line : groups.d2c_refusals) log_line(line);

    std::vector<loader::HookRequest> requests{
        {loader::kFileExistsPatch, reinterpret_cast<void*>(&h_FileExists), reinterpret_cast<void**>(&o_FileExists)},
        {loader::kFileOpenPatch, reinterpret_cast<void*>(&h_FileOpen), reinterpret_cast<void**>(&o_FileOpen)},
        {loader::kLevelLoadPatch, reinterpret_cast<void*>(&h_LevelLoad), reinterpret_cast<void**>(&o_LevelLoad)},
        {kScriptFunnelPatch, reinterpret_cast<void*>(&h_LoadScript), reinterpret_cast<void**>(&o_LoadScript)},
        {kOpenLinkPatch, reinterpret_cast<void*>(&h_OpenLink), reinterpret_cast<void**>(&g_link.original)},
    };
    g_link.loader = &g_loader;
    g_link.log = log_line;
    script_host::open_in_browser = open_in_windows_browser;
    LevelSession* session = g_loader.session();
    const bool    d2c = groups.d2c && session != nullptr && submode::needs_level_hooks(g_loader.maps(), any_redirects());
    const std::size_t swaps = d2c ? config_swaps() : 0;
    if (!d2c) {
        g_loader.without_level_hooks();
        for (const InstalledMap& m : g_loader.maps()) {
            if (m.manifest.submode.empty()) continue;
            log_line("loader.submode.inactive map=" + m.file_name + ": the level-scoped hooks are off, so its " +
                     m.manifest.submode + " sub-mode is not applied");
        }
    }
    if (d2c) {
        g_json_find = reinterpret_cast<FnJsonConfigFind>(g_base + kRvaJsonConfigFind);
        g_probe = std::make_unique<EngineProbe>(g_base, reinterpret_cast<FnIsResident>(g_base + kRvaIsResident),
                                                &json_find_unswapped, log_line);
        g_level_hooks = std::make_unique<D2cHooks>(*session, *g_probe, g_base, log_line);
        g_d2c.live = &g_loader.live();
        g_submode_gate = std::make_unique<submode::Gate>(g_base, log_line);
        g_level_hooks->set_submode_gate(g_submode_gate.get(), g_loader.maps());
        g_d2c.hooks.store(g_level_hooks.get());
        requests.push_back({kIndexLookupPatch, reinterpret_cast<void*>(&h_IndexLookup),
                            reinterpret_cast<void**>(&g_d2c.index_lookup)});
        requests.push_back({kLevelRequestPatch, reinterpret_cast<void*>(&h_LevelRequest),
                            reinterpret_cast<void**>(&g_d2c.level_request)});
        requests.push_back({kGsUnloadPatch, reinterpret_cast<void*>(&h_GsUnload),
                            reinterpret_cast<void**>(&g_d2c.gs_unload)});
        if (swaps != 0) requests.push_back(config_hook_request(g_loader.live(), &g_json_find));
    }
    std::vector<loader::PrologueGuard> guards(kMapLoaderGuards.begin(), kMapLoaderGuards.end());
    if (groups.d2c) guards.insert(guards.end(), kD2cGuards.begin(), kD2cGuards.end());

    std::vector<loader::GuardFailure> failures;
    const loader::HookStatus status = g_hooks.install(g_base, requests, live, guards, failures);

    log_guard_failures(failures);
    if (status != loader::HookStatus::Ok) {
        g_d2c.hooks.store(nullptr);
        g_level_hooks.reset();
        return refuse(loader::hook_status_name(status));
    }
    log_line("loader.install " + std::to_string(requests.size()) +
             " hooks armed: FileExists 0xE0CD0, FileOpen 0xE15E0, CncaGameSpace::Load 0x4FE050, script LoadLibrary "
             "0xEB0F0, OpenLink 0x1079E90" + (d2c ? ", IndexLookup 0xFA1FE0, LevelRequest 0x4EAC60, GsUnload 0x515E40" : "") +
             (swaps != 0 ? ", JsonConfigFind 0x4B4340 (" + std::to_string(swaps) + " config swaps)" : "") + "; " +
             std::to_string(guards.size()) + " prologues verified; image base " + hex(g_base));
    return true;
}

// Before the engine creates any thread: the stack allocator sizes are read once per thread and per physics zone,
// so they only take effect if written now. After install_hooks: a loader that serves no map raises nothing.
void raise_engine_limits() {
    std::vector<limits::MapRequest> requests;
    for (const InstalledMap& m : g_loader.maps()) {
        requests.push_back({m.file_name, m.manifest.engine_limits, m.manifest.engine_limits_notes});
    }
    const std::uintptr_t          base = g_base;
    const loader::LiveModuleBytes live(base);
#ifdef ECHO_LOADER_TEST_SWITCHES
    const std::string test_switch = to_utf8(env_w(L"ECHOMAPS_LIMITS"));
#else
    const std::string test_switch;
#endif
    const limits::Plan            plan = limits::plan(requests, live, test_switch);
    for (const std::string& line : plan.lines) log_line(line);
    if (plan.outcome != limits::Outcome::Apply) return;
    std::string              error;
    std::vector<std::string> warnings;
    const bool               written = limits::apply(plan, base, error, warnings);
    for (const std::string& line : warnings) log_line(line);
    if (!written) {
        log_line("loader.limits.refused " + error + "; the game runs stock limits");
        return;
    }
    for (const std::string& line : plan.applied) log_line(line);
}

std::wstring exe_path() {
    std::wstring path(32768, L'\0');
    const DWORD  length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    path.resize(length < path.size() ? length : 0);
    return path;
}

bool attach(const LoaderHost& host) {
    g_base = host.image_base;
    g_host_log = host.host_log;
    open_log(host.root);

    const std::wstring exe = exe_path();
    log_line("loader.attach EchoMapLoader api=" + std::to_string(kfclvl::kLoaderApiVersion) + " " + host.description +
             " built " __DATE__ " " __TIME__ " pid=" + std::to_string(GetCurrentProcessId()) + " exe=" + to_utf8(exe));

    LoaderOptions options;
    options.root = host.root;
    options.command_line = GetCommandLineW();
    options.maps_dir = maps_folder(host.root);
    options.testmap = host.testmap;
    options.allow = host.allow;
    if (const std::size_t slash = exe.find_last_of(L"\\/"); slash != std::wstring::npos) {
        options.stock_scripts = exe.substr(0, slash) + L"\\scripts";
    }
    set_notice_log(log_line);
    if (host.offline_launch && !verify_offline_launch(g_base, log_line)) {
        log_line("loader.install.refused the test launch cannot start the game offline; nothing was patched");
        return false;
    }
    g_loader.start(options, log_line, [](std::wstring line) {
        queue_notice(std::move(line));
        g_notices_queued = true;
    });

    if (!g_loader.needs_hooks()) {
        log_line("loader.install skipped: no maps are installed, so nothing is hooked");
        show_notices_without_hooks();
        return false;
    }
    // File only: a first-chance handler must not call into the host's logger, which the fault may be inside.
    crash_site::arm(log_file_line, flush_log);
    g_offline_only = host.offline_launch;
    if (!install_hooks(host.early_advice)) {
        show_notices_without_hooks();
        return false;
    }
    if (host.offline_launch && !arm_offline_launch(g_base, log_line)) return false;
    raise_engine_limits();
#ifdef ECHO_LOADER_TEST_SWITCHES
    if (host.testmap) install_presses();
#endif
    return true;
}

}  // namespace

// The game's call for a script whose module it has loaded; for a map's program that is this DLL.
extern "C" __declspec(dllexport) void setup_bindings(script_host::Bindings* table) { script_host::setup(table); }

namespace echo::maploader {

bool start_loader(const LoaderHost& host) {
    if (host.root.empty()) return false;
    bool armed = false;
    guarded("start_loader", [&] { armed = attach(host); });
    if (!armed) {
        g_d2c.hooks.store(nullptr);
        g_hooks.uninstall();
    }
    return armed;
}

void log_loader_line(std::string_view line) { log_line(line); }

}  // namespace echo::maploader
