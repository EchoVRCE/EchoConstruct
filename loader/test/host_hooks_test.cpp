#include "host_hooks_test.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "d2c_hooks.hpp"
#include "engine_probe.hpp"
#include "level_session.hpp"
#include "redirect_index.hpp"
#include "stock_levels.hpp"

namespace ml = echo::maploader;
using ml::Origin;
using u64 = std::uint64_t;

namespace {

HooksTally g_tally;

void expect(bool ok, const std::string& what) {
    ++g_tally.checks;
    if (!ok) {
        ++g_tally.failures;
        std::printf("\n    FAIL: %s", what.c_str());
    }
}

constexpr u64 kGlobalMp = 0x3F9915D3001DC28EULL;
constexpr u64 kArena = 0x576ED3F8428EBC4BULL;   // stock, role play
constexpr u64 kCustomA = 0xC0570A0000000001ULL;
constexpr u64 kT = 0x1111, kK1 = 0xA1, kAlias = 0xAA;

// A fake image base: only base + the RVAs below are ever dereferenced, and those land on these slots.
constexpr std::uintptr_t kFakeBase = 0x7FF600000000ull;

const void* gs(int n) { return reinterpret_cast<const void*>(static_cast<std::uintptr_t>(0x10000 * n)); }

class ScriptedProbe final : public ml::ResidencyProbe {
public:
    std::set<std::pair<u64, u64>> resident;
    void          barrier() override {}
    ml::Residency resource(const ml::OverrideRow& row) override {
        return resident.count({row.type, row.name}) ? ml::Residency::Resident : ml::Residency::Released;
    }
    const void*   json_entry(u64) override { return nullptr; }
    ml::Residency module(const std::wstring&) override { return ml::Residency::Released; }
    ml::Residency program(u64) override { return ml::Residency::Released; }
};

// One custom map A (level kCustomA) overriding (kT, kK1), a real LevelSession, and D2cHooks over it.
struct Rig {
    std::vector<ml::InstalledMap>     maps;
    std::unique_ptr<ml::MapRedirects> table;
    std::atomic<const ml::LiveTable*> live{nullptr};
    std::vector<std::string>          lines;
    std::unique_ptr<ml::LevelSession> session;
    ScriptedProbe                     probe;
    std::unique_ptr<ml::D2cHooks>     hooks;

    Rig() {
        ml::InstalledMap m;
        m.file_name = "A.kfclvl";
        m.manifest.name = "A";
        m.manifest.level_hash = kCustomA;
        m.manifest.parent_hash = kGlobalMp;
        maps.push_back(std::move(m));
        ml::OverrideRow row{kT, kK1, kAlias, {}};
        row.sha.fill(1);
        table = std::make_unique<ml::MapRedirects>(0, std::vector<ml::OverrideRow>{row}, std::vector<ml::ConfigSwap>{});
        const auto sink = [this](std::string_view l) { lines.emplace_back(l); };
        session = std::make_unique<ml::LevelSession>(maps, std::vector<ml::MapRedirects*>{table.get()}, ml::kStockLevels,
                                                     std::nullopt, live, sink);
        session->on_adds_merged(0, true);
        hooks = std::make_unique<ml::D2cHooks>(*session, probe, kFakeBase, sink);
    }
    ml::Verdict fire(u64 level, int g) {
        ml::Verdict v = hooks->before_load(gs(g), level);
        if (!v.block) hooks->after_load(gs(g));
        return v;
    }
    std::string last_fire() const {
        for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
            if (it->rfind("loader.session fire ", 0) == 0) return *it;
        }
        return {};
    }
    bool fired_with(const char* origin, const char* cls) const {
        const std::string l = last_fire();
        return l.find(std::string("origin=") + origin + " ") != std::string::npos &&
               l.find(std::string("class=") + cls) != std::string::npos;
    }
};

// -- simulated engine originals -------------------------------------------------------------------

struct LookupCall {
    void* rm;
    u64   type, name, a4, a5;
    void* a6;
    u64   a7;
    void* a8;
};
LookupCall g_lookup_call{};
std::uint32_t __fastcall fake_index_lookup(void* rm, u64 type, u64 name, u64 a4, u64 a5, void* a6, u64 a7, void* a8) {
    g_lookup_call = {rm, type, name, a4, a5, a6, a7, a8};
    return 0x5EED;
}

struct RequestCall {
    void* world;
    void* req;
    u64   nowait;
    int   calls;
};
RequestCall g_request_call{};
std::uint64_t __fastcall fake_level_request(void* world, void* req, std::uint64_t nowait) {
    g_request_call = {world, req, nowait, g_request_call.calls + 1};
    return 0xBEEF;
}

std::uint32_t g_unload_rc = 0;
int           g_unload_calls = 0;
std::uint32_t __fastcall fake_gs_unload(void*) {
    ++g_unload_calls;
    return g_unload_rc;
}

void test_index_lookup_detour() {
    Rig rig;
    ml::g_d2c.live = &rig.live;
    ml::g_d2c.index_lookup = &fake_index_lookup;
    void* rm = reinterpret_cast<void*>(0x1234);
    void* a6 = reinterpret_cast<void*>(0x66);
    void* a8 = reinterpret_cast<void*>(0x88);

    expect(ml::h_IndexLookup(rm, kT, kK1, 4, 5, a6, 7, a8) == 0x5EED, "lookup: the original's result is returned");
    const LookupCall c = g_lookup_call;
    expect(c.rm == rm && c.type == kT && c.name == kK1 && c.a4 == 4 && c.a5 == 5 && c.a6 == a6 && c.a7 == 7 && c.a8 == a8,
           "lookup with nothing live: every argument reaches the original unchanged");

    expect(!rig.fire(kCustomA, 1).block && rig.live.load() != nullptr, "A's play fire publishes its table");
    ml::h_IndexLookup(rm, kT, kK1, 4, 5, a6, 7, a8);
    const LookupCall h = g_lookup_call;
    expect(h.name == kAlias && h.type == kT && h.rm == rm && h.a4 == 4 && h.a5 == 5 && h.a6 == a6 && h.a7 == 7 && h.a8 == a8,
           "lookup of an overridden key while A is live: only the name changes, to A's alias");
    expect(rig.table->any_served(), "the served bit is set by the detour's lookup");
    ml::h_IndexLookup(rm, kT, 0xB2, 4, 5, a6, 7, a8);
    expect(g_lookup_call.name == 0xB2, "a key A does not override passes through while A is live");
    ml::g_d2c.live = nullptr;
    ml::g_d2c.index_lookup = nullptr;
}

void test_level_request_detour() {
    Rig rig;
    ml::g_d2c.level_request = &fake_level_request;
    ml::g_d2c.hooks.store(rig.hooks.get());
    u64   req_hash = kArena;
    void* world = reinterpret_cast<void*>(0x3000);

    g_request_call = {};
    expect(ml::h_LevelRequest(world, &req_hash, 1) == 0xBEEF, "request: the original's result is returned");
    expect(g_request_call.calls == 1 && g_request_call.world == world && g_request_call.req == &req_hash &&
               g_request_call.nowait == 1,
           "request: the original runs once with the engine's arguments");
    // This call site is not one of the pinned origin sites, so the record says untraced (not none).
    rig.fire(kArena, 1);
    expect(rig.fired_with("untraced", "play-stock"), "a request through the detour is recorded: origin=untraced");
    rig.fire(kArena, 2);
    expect(rig.fired_with("none", "play-stock"), "a fire with no request of its own: origin=none");

    ml::g_d2c.hooks.store(nullptr);
    ml::h_LevelRequest(world, &req_hash, 0);
    rig.fire(kArena, 3);
    expect(g_request_call.calls == 2 && rig.fired_with("none", "play-stock"),
           "hooks detached (loader disabled): the original still runs, nothing is recorded");
    expect(ml::h_LevelRequest(world, nullptr, 0) == 0xBEEF, "a null request is passed through, never read");
    ml::g_d2c.level_request = nullptr;
}

void test_origin_classification() {
    Rig rig;
    // The pinned return sites, relative to the image base the hooks were given.
    rig.hooks->on_level_request(kArena, kFakeBase + 0x4FE454u);
    rig.fire(kArena, 1);
    expect(rig.fired_with("parent", "inherit"), "a request from FE050's parent site: a stock play level inherits");
    rig.hooks->on_level_request(kArena, kFakeBase + 0x1B8C6Du);
    rig.fire(kArena, 2);
    expect(rig.fired_with("netgame", "session"), "a request from the network session site: class=session");
    rig.hooks->on_level_request(kArena, kFakeBase + 0x100660u);
    rig.fire(kArena, 3);
    expect(rig.fired_with("api", "play-stock"), "a request from the API site: class=play-stock");
}

void test_unload_detour() {
    Rig rig;
    ml::g_d2c.gs_unload = &fake_gs_unload;
    ml::g_d2c.hooks.store(rig.hooks.get());
    rig.hooks->on_level_request(kCustomA, kFakeBase + 0x100660u);
    expect(!rig.fire(kCustomA, 1).block && rig.live.load() != nullptr, "A plays");

    g_unload_rc = 0x51;
    g_unload_calls = 0;
    expect(ml::h_GsUnload(const_cast<void*>(gs(1))) == 0x51 && g_unload_calls == 1, "unload: rc passes through");
    expect(rig.live.load() != nullptr, "a failed unload (rc != 0) keeps A live: its level is still loaded");

    g_unload_rc = 0;
    ml::h_GsUnload(const_cast<void*>(gs(9)));
    expect(rig.live.load() != nullptr, "an unrelated gamespace's unload keeps A live");
    ml::h_GsUnload(const_cast<void*>(gs(1)));
    expect(rig.live.load() == nullptr, "A's successful unload withdraws it");

    // In progress: FE050 unloads a reused gamespace inside its own load; that must not withdraw.
    rig.hooks->on_level_request(kCustomA, kFakeBase + 0x100660u);
    expect(!rig.hooks->before_load(gs(2), kCustomA).block && rig.live.load() != nullptr, "A plays again");
    ml::h_GsUnload(const_cast<void*>(gs(2)));
    expect(rig.live.load() != nullptr, "an unload while that gamespace's load is in progress withdraws nothing");
    rig.hooks->after_load(gs(2));
    ml::h_GsUnload(const_cast<void*>(gs(2)));
    expect(rig.live.load() == nullptr, "after the load finished, its unload withdraws A");
    ml::g_d2c.hooks.store(nullptr);
    ml::g_d2c.gs_unload = nullptr;
}

void test_disabled_fire() {
    Rig rig;
    expect(!rig.fire(kCustomA, 1).block, "A plays");
    ml::g_d2c.live = &rig.live;
    ml::g_d2c.index_lookup = &fake_index_lookup;
    ml::h_IndexLookup(nullptr, kT, kK1, 0, 0, nullptr, 0, nullptr);
    ml::g_d2c.live = nullptr;
    expect(!rig.hooks->disabled_fire(kCustomA).has_value(), "disabled: A's own level does not block");
    expect(rig.live.load() == nullptr, "disabled: nothing is live");
    const std::optional<ml::BlockInfo> b = rig.hooks->disabled_fire(kArena);
    expect(b.has_value() && b->kind == ml::BlockInfo::Kind::Unknown, "disabled after serving A: a stock play level blocks");
}

// -- EngineProbe over a fake resource manager ------------------------------------------------------

struct FakeRm {
    alignas(16) std::uint8_t bytes[0x60]{};
    std::vector<std::uint8_t> rows;

    SRWLOCK* lock() { return reinterpret_cast<SRWLOCK*>(bytes + ml::kRmLockOffset); }
    void     set_rows(const std::vector<std::pair<u64, const void*>>& named) {
        rows.assign(named.size() * ml::kRmRowStride, 0);
        for (std::size_t i = 0; i < named.size(); ++i) {
            std::memcpy(rows.data() + i * ml::kRmRowStride + 8, &named[i].first, 8);
            std::memcpy(rows.data() + i * ml::kRmRowStride + 16, &named[i].second, 8);
        }
        const std::uint8_t* p = rows.data();
        const u64           n = named.size();
        std::memcpy(bytes + ml::kRmRowsOffset, &p, 8);
        std::memcpy(bytes + ml::kRmRowCountOffset, &n, 8);
    }
    void set_dirty(bool dirty) { bytes[ml::kRmDirtyOffset] = dirty ? 1 : 0; }
};

std::uint8_t*                 g_rm_slot = nullptr;   // base + kRvaResourceManager
std::set<std::pair<u64, u64>> g_fa3410_resident;
int __fastcall fake_is_resident(const ml::ResKey* key) { return g_fa3410_resident.count({key->type, key->name}) ? 1 : 0; }
void* __fastcall fake_json_find(u64 key) { return key == 0x77 ? reinterpret_cast<void*>(0x7700) : nullptr; }

std::uintptr_t fake_rm_base() { return reinterpret_cast<std::uintptr_t>(&g_rm_slot) - ml::kRvaResourceManager; }

long long elapsed_ms(std::chrono::steady_clock::time_point since) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - since).count();
}

// Holds R+80 exclusive on another thread until `release` is set or `cap_ms` passes; returns once it
// is held. The holder stamps `released_at` just before it releases, so a barrier's return is ordered
// against the release itself rather than against a wall-clock wait the scheduler can eat.
std::thread hold_exclusive(FakeRm& rm, const std::atomic<bool>& release, int cap_ms,
                           std::chrono::steady_clock::time_point& released_at) {
    std::atomic<bool> held{false};
    std::thread       t([&rm, &held, &release, &released_at, cap_ms] {
        AcquireSRWLockExclusive(rm.lock());
        held = true;
        const auto cap = std::chrono::steady_clock::now() + std::chrono::milliseconds(cap_ms);
        while (!release && std::chrono::steady_clock::now() < cap) Sleep(1);
        released_at = std::chrono::steady_clock::now();
        ReleaseSRWLockExclusive(rm.lock());
    });
    while (!held) Sleep(1);
    return t;
}

long long us_between(std::chrono::steady_clock::time_point from, std::chrono::steady_clock::time_point to) {
    return std::chrono::duration_cast<std::chrono::microseconds>(to - from).count();
}

void test_engine_probe() {
    FakeRm                   rm;
    std::vector<std::string> lines;
    std::atomic<bool>        stalled{false};
    ml::EngineProbe          probe(fake_rm_base(), &fake_is_resident, &fake_json_find,
                          [&](std::string_view l) {
                              lines.emplace_back(l);
                              if (l.rfind("loader.probe.stall", 0) == 0) stalled = true;
                          },
                          60);
    const ml::OverrideRow row{kT, kK1, kAlias, {}};

    g_rm_slot = nullptr;
    expect(probe.resource(row) == ml::Residency::Unknown, "probe: no resource manager -> unknown");
    auto t0 = std::chrono::steady_clock::now();
    probe.barrier();
    expect(elapsed_ms(t0) < 50, "barrier: no resource manager -> returns at once");

    g_rm_slot = rm.bytes;
    g_fa3410_resident = {{kT, kK1}};
    expect(probe.resource(row) == ml::Residency::Resident, "probe: FA3410 finds the row -> resident");
    g_fa3410_resident.clear();
    const int live_object = 0;
    rm.set_rows({{0x9999, &live_object}, {kK1, &live_object}});
    rm.set_dirty(false);
    expect(probe.resource(row) == ml::Residency::Released, "probe: FA3410 misses on a sorted table -> released");
    rm.set_dirty(true);
    expect(probe.resource(row) == ml::Residency::Resident,
           "probe: FA3410 misses on a dirty table, the scan finds the name with a live object -> resident");
    rm.set_rows({{kK1, nullptr}});
    probe.barrier();   // the next fire
    expect(probe.resource(row) == ml::Residency::Released, "probe: dirty scan ignores a row with no object");
    rm.set_dirty(false);

    expect(probe.json_entry(0x77) == reinterpret_cast<const void*>(0x7700) && probe.json_entry(0x78) == nullptr,
           "json_entry: the registry lookup's answer");
    wchar_t kernel32[MAX_PATH];
    GetModuleFileNameW(GetModuleHandleW(L"kernel32.dll"), kernel32, MAX_PATH);
    expect(probe.module(kernel32) == ml::Residency::Resident, "module: a loaded module -> resident");
    expect(probe.module(L"C:\\no\\such\\emk2_script.dll") == ml::Residency::Released, "module: not loaded -> released");

    // The holder keeps R+80 until the barrier has logged its stall, so the barrier is known to have
    // waited past the watchdog however the threads are scheduled.
    std::chrono::steady_clock::time_point released;
    std::thread holder = hold_exclusive(rm, stalled, 10000, released);
    probe.barrier();
    auto returned = std::chrono::steady_clock::now();
    holder.join();
    expect(returned >= released, "barrier returns only after the exclusive holder of R+80 releases it (returned " +
                                     std::to_string(us_between(released, returned)) + " us after the release)");
    expect(std::count_if(lines.begin(), lines.end(), [](const std::string& l) {
               return l.rfind("loader.probe.stall", 0) == 0;
           }) == 1,
           "a barrier past the watchdog logs loader.probe.stall once and keeps waiting");
    const std::atomic<bool> never{false};
    std::thread             again = hold_exclusive(rm, never, 100, released);
    probe.barrier();
    returned = std::chrono::steady_clock::now();
    again.join();
    expect(returned >= released, "a second held barrier also returns only after the release");
    expect(std::count_if(lines.begin(), lines.end(), [](const std::string& l) {
               return l.rfind("loader.probe.stall", 0) == 0;
           }) == 1,
           "the stall line is logged once per probe");

    AcquireSRWLockShared(rm.lock());
    t0 = std::chrono::steady_clock::now();
    probe.barrier();
    expect(elapsed_ms(t0) < 50, "barrier: a shared holder does not block it");
    ReleaseSRWLockShared(rm.lock());
    g_rm_slot = nullptr;
}

// Design section 8.3: a sweep costs one dirty scan at most, however many served rows FA3410 misses.
void test_dirty_scan_once_per_fire() {
    constexpr u64   kResidentRows = 30000, kServedRows = 2000;
    FakeRm          rm;
    ml::EngineProbe probe(fake_rm_base(), &fake_is_resident, &fake_json_find, {}, 60);
    g_rm_slot = rm.bytes;
    g_fa3410_resident.clear();
    const int                                live_object = 0;
    std::vector<std::pair<u64, const void*>> table;
    for (u64 i = 0; i < kResidentRows; ++i) table.push_back({2 * (kResidentRows - i) - 1, &live_object});   // odd, descending
    table.push_back({2, nullptr});
    rm.set_rows(table);
    rm.set_dirty(true);

    const auto sweep = [&] {
        std::size_t resident = 0;
        probe.barrier();
        for (u64 name = 1; name <= kServedRows; ++name)
            resident += probe.resource({kT, name, kAlias, {}}) == ml::Residency::Resident;
        return resident;
    };

    auto        scans    = probe.dirty_scans();
    auto        t0       = std::chrono::steady_clock::now();
    std::size_t resident = sweep();
    const long long once_us = us_between(t0, std::chrono::steady_clock::now());
    expect(resident == kServedRows / 2, "dirty sweep: exactly the served names with a live row answer resident (got " +
                                            std::to_string(resident) + ")");
    expect(probe.dirty_scans() - scans == 1, "dirty sweep: 2000 misses on a dirty table cost one scan (got " +
                                                 std::to_string(probe.dirty_scans() - scans) + ")");

    table.push_back({4, &live_object});
    rm.set_rows(table);
    scans    = probe.dirty_scans();
    resident = sweep();
    expect(resident == kServedRows / 2 + 1 && probe.dirty_scans() - scans == 1,
           "the next fire scans again and sees a row inserted since the last one");

    probe.barrier();
    rm.set_dirty(false);
    scans = probe.dirty_scans();
    expect(probe.resource({kT, 1, kAlias, {}}) == ml::Residency::Released && probe.dirty_scans() == scans,
           "a clean table at a miss: released, no scan");
    rm.set_dirty(true);
    expect(probe.resource({kT, 1, kAlias, {}}) == ml::Residency::Resident &&
               probe.resource({kT, 3, kAlias, {}}) == ml::Residency::Resident && probe.dirty_scans() - scans == 1,
           "a table that turns dirty later in the same sweep is scanned then, once");

    // The pre-fix cost, for the report: R+80 shared and a linear scan of the rows per missed row.
    t0 = std::chrono::steady_clock::now();
    std::size_t per_row_resident = 0;
    for (u64 name = 1; name <= kServedRows; ++name) {
        AcquireSRWLockShared(rm.lock());
        for (std::size_t i = 0; i < table.size(); ++i) {
            const std::uint8_t* r = rm.rows.data() + i * ml::kRmRowStride;
            u64                 row_name;
            const void*         object;
            std::memcpy(&row_name, r + 8, 8);
            std::memcpy(&object, r + 16, 8);
            if (row_name == name && object != nullptr) {
                ++per_row_resident;
                break;
            }
        }
        ReleaseSRWLockShared(rm.lock());
    }
    const long long per_row_us = us_between(t0, std::chrono::steady_clock::now());
    expect(per_row_resident == kServedRows / 2 + 1, "the per-row reference scan agrees");
    std::printf("[dirty sweep %llu served x %zu rows: once per fire %lld us, once per row %lld us] ",
                static_cast<unsigned long long>(kServedRows), table.size(), once_us, per_row_us);
    rm.set_dirty(false);
    g_rm_slot = nullptr;
}

}  // namespace

HooksTally test_d2c_hooks() {
    g_tally = {};
    test_index_lookup_detour();
    test_level_request_detour();
    test_origin_classification();
    test_unload_detour();
    test_disabled_fire();
    test_engine_probe();
    test_dirty_scan_once_per_fire();
    return g_tally;
}
