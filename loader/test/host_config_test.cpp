#include "host_config_test.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "config_hook.hpp"
#include "d2c_hooks.hpp"
#include "level_session.hpp"
#include "map_loader_pins.hpp"
#include "redirect_index.hpp"
#include "stock_levels.hpp"

std::size_t host_allocation_count() noexcept;

namespace {

namespace ml = echo::maploader;
namespace ld = echo::loader;
using u64 = std::uint64_t;
using u8 = std::uint8_t;

ConfigTally g_tally;

void expect(bool ok, const std::string& what) {
    ++g_tally.checks;
    if (!ok) {
        ++g_tally.failures;
        std::printf("\n    FAIL: %s", what.c_str());
    }
}

// The JsonConfig lookup exactly as the pinned image holds it: a binary search over the
// registry's {key, entry*} pairs comparing keys signed (cmp [rbx+rdx*8],rcx / jge). Its only
// RIP-relative operand is the registry load at +4; every branch is rel8 inside the function; no call.
// --verify-exe checks these bytes against echovr.exe.
constexpr std::array<u8, 0x7B> kJsonConfigFindBody{{
    0x48, 0x83, 0xEC, 0x08, 0x4C, 0x8B, 0x1D, 0x7D, 0x3F, 0xBF, 0x01, 0x4D, 0x85, 0xDB, 0x74, 0x64,
    0x4D, 0x8B, 0x43, 0x70, 0x48, 0x89, 0x1C, 0x24, 0x4D, 0x85, 0xC0, 0x74, 0x3B, 0x49, 0x8B, 0x5B,
    0x40, 0x45, 0x33, 0xC9, 0x4D, 0x85, 0xC0, 0x74, 0x2F, 0x0F, 0x1F, 0x80, 0x00, 0x00, 0x00, 0x00,
    0x49, 0x8B, 0xC0, 0x49, 0x2B, 0xC1, 0x48, 0xD1, 0xE8, 0x49, 0x03, 0xC1, 0x48, 0x8B, 0xD0, 0x48,
    0x03, 0xD2, 0x48, 0x39, 0x0C, 0xD3, 0x7D, 0x06, 0x4C, 0x8D, 0x48, 0x01, 0xEB, 0x05, 0x7E, 0x13,
    0x4C, 0x8B, 0xC0, 0x4D, 0x3B, 0xC8, 0x72, 0xD8, 0x48, 0x8B, 0x1C, 0x24, 0x33, 0xC0, 0x48, 0x83,
    0xC4, 0x08, 0xC3, 0x48, 0x03, 0xC0, 0x48, 0x8B, 0x44, 0xC3, 0x08, 0x48, 0x8B, 0x1C, 0x24, 0x48,
    0x83, 0xC4, 0x08, 0xC3, 0x33, 0xC0, 0x48, 0x83, 0xC4, 0x08, 0xC3,
}};

constexpr std::uintptr_t kPinnedBase = 0x140000000ull;
constexpr u64 kArenaRules = 0x12220D7A60D8F9C3ULL;   // mp_arena_rules
constexpr u64 kAlias = 0xE1A5C0DE00000001ULL;        // a map's own <map>_arena_rules, >= 2^63
constexpr u64 kLow = 0x77, kMid = 0x4000000000000000ULL;
constexpr u64 kMin = 0x8000000000000000ULL, kHigh = 0xFFFFFFFFFFFFFFFEULL;

struct Pair {
    u64         key;
    const void* entry;
};

// The registry object: sorted pairs at +64, count at +112 (P0 F11).
struct FakeRegistry {
    u8          head[ml::kJsonRegistryMapOffset]{};
    const Pair* pairs = nullptr;
    u8          mid[ml::kJsonRegistryCountOffset - ml::kJsonRegistryMapOffset - sizeof(const Pair*)]{};
    u64         count = 0;
};
static_assert(offsetof(FakeRegistry, pairs) == ml::kJsonRegistryMapOffset);
static_assert(offsetof(FakeRegistry, count) == ml::kJsonRegistryCountOffset);

// A reserved image span with two committed pages: the lookup at its real RVA and the registry global
// at its real RVA, so the lookup's own rip-relative load reaches the fake global.
class FakeImage {
public:
    FakeImage() {
        constexpr std::size_t kPage = 0x1000;
        const std::size_t span = (ml::kRvaJsonRegistry + kPage) & ~(kPage - 1);
        void* p = VirtualAlloc(nullptr, span, MEM_RESERVE, PAGE_NOACCESS);
        if (p == nullptr) return;
        base_ = reinterpret_cast<std::uintptr_t>(p);
        void* code = VirtualAlloc(reinterpret_cast<void*>(base_ + (ml::kRvaJsonConfigFind & ~(kPage - 1))), kPage,
                                  MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        void* data = VirtualAlloc(reinterpret_cast<void*>(base_ + (ml::kRvaJsonRegistry & ~(kPage - 1))), kPage,
                                  MEM_COMMIT, PAGE_READWRITE);
        if (code == nullptr || data == nullptr) return;
        std::memset(code, 0xCC, kPage);
        std::memcpy(reinterpret_cast<void*>(base_ + ml::kRvaJsonConfigFind), kJsonConfigFindBody.data(),
                    kJsonConfigFindBody.size());
        FlushInstructionCache(GetCurrentProcess(), code, kPage);
        ok_ = true;
    }
    ~FakeImage() {
        if (base_ != 0) VirtualFree(reinterpret_cast<void*>(base_), 0, MEM_RELEASE);
    }
    FakeImage(const FakeImage&) = delete;
    FakeImage& operator=(const FakeImage&) = delete;

    bool           ok() const noexcept { return ok_; }
    std::uintptr_t base() const noexcept { return base_; }
    void set_registry(const FakeRegistry* r) noexcept {
        *reinterpret_cast<const FakeRegistry**>(base_ + ml::kRvaJsonRegistry) = r;
    }
    ml::FnJsonConfigFind lookup() const noexcept {
        return reinterpret_cast<ml::FnJsonConfigFind>(base_ + ml::kRvaJsonConfigFind);
    }
    const u8* site() const noexcept { return reinterpret_cast<const u8*>(base_ + ml::kRvaJsonConfigFind); }

private:
    std::uintptr_t base_ = 0;
    bool           ok_ = false;
};

int g_entries[8];

std::vector<Pair> registered_pairs() {
    return {{kArenaRules, &g_entries[0]}, {kAlias, &g_entries[1]}, {kLow, &g_entries[2]},
            {kMid, &g_entries[3]},        {kMin, &g_entries[4]},   {kHigh, &g_entries[5]}};
}

const void* reference_find(const std::vector<Pair>& pairs, u64 key) {
    for (const Pair& p : pairs) {
        if (p.key == key) return p.entry;
    }
    return nullptr;
}

const std::vector<u64>& probe_keys() {
    static const std::vector<u64> keys{kArenaRules, kAlias,    kLow,  kMid,     kMin,
                                       kHigh,       0,         1,     kLow + 1, 0x7FFFFFFFFFFFFFFFULL,
                                       ~0ULL,       kMin + 1,  kArenaRules + 1, kAlias - 1, kHigh - 1};
    return keys;
}

std::string hex(u64 v) {
    char b[24];
    std::snprintf(b, sizeof b, "0x%016llX", static_cast<unsigned long long>(v));
    return b;
}

// The first probe key `find` answers differently from the reference model, if any.
std::optional<u64> first_difference(ml::FnJsonConfigFind find, const std::vector<Pair>& pairs) {
    for (u64 key : probe_keys()) {
        if (find(key) != reference_find(pairs, key)) return key;
    }
    return std::nullopt;
}

// -- relocation byte vectors -------------------------------------------------------------------

std::vector<u8> expected_jsonconfig_trampoline(std::uintptr_t base) {
    const u64 target = base + ml::kRvaJsonRegistry;
    std::vector<u8> v{0x48, 0x83, 0xEC, 0x08, 0x49, 0xBB};
    for (int i = 0; i < 8; ++i) v.push_back(static_cast<u8>(target >> (8 * i)));
    v.insert(v.end(), {0x4D, 0x8B, 0x1B});
    return v;
}

ld::Relocation relocate(const ld::PinnedPatch& pin, const u8* stolen, std::uintptr_t base, std::vector<u8>& out) {
    u8 buffer[ld::kMaxRelocatedBytes]{};
    const ld::Relocation r = ld::relocate_prologue(pin, stolen, base, buffer);
    out.assign(buffer, buffer + r.length);
    return r;
}

// A synthetic pin shaped like 4B4340's at rva 0x1000: sub rsp,8 / a 7-byte instruction at +4 /
// test r11,r11, with the declared target at rva 0x2000 (disp32 0xFF5 from the end of the load).
constexpr ld::PinnedPatch kSyntheticPin{
    0x1000, 11, "synthetic", {{0, 4, 11, 14, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}}, 4, 0x2000};

ld::Relocation relocate_form(std::array<u8, 7> instruction, std::vector<u8>& out) {
    std::array<u8, 14> bytes{0x48, 0x83, 0xEC, 0x08};
    std::copy(instruction.begin(), instruction.end(), bytes.begin() + 4);
    bytes[11] = 0x4D;
    bytes[12] = 0x85;
    bytes[13] = 0xDB;
    return relocate(kSyntheticPin, bytes.data(), kPinnedBase, out);
}

std::array<u8, 7> rip_form(u8 rex, u8 opcode, u8 modrm) { return {rex, opcode, modrm, 0xF5, 0x0F, 0x00, 0x00}; }

void test_relocation_vectors() {
    const u8* real = ml::kJsonConfigFindGuard.expected.data();
    std::vector<u8> out;
    ld::Relocation r = relocate(ml::kJsonConfigFindPatch, real, kPinnedBase, out);
    expect(r.status == ld::HookStatus::Ok && out == expected_jsonconfig_trampoline(kPinnedBase),
           "the real 4B4340 prologue relocates to sub rsp,8 / mov r11,0x1420A82C8 / mov r11,[r11]");
    constexpr std::uintptr_t kRebased = 0x7FF712340000ull;
    r = relocate(ml::kJsonConfigFindPatch, real, kRebased, out);
    expect(r.status == ld::HookStatus::Ok && out == expected_jsonconfig_trampoline(kRebased),
           "rebased image: the emitted address follows the base (base + 0x20A82C8)");

    ld::PinnedPatch wrong = ml::kJsonConfigFindPatch;
    wrong.rip_target_rva += 8;
    expect(relocate(wrong, real, kPinnedBase, out).status == ld::HookStatus::RefusedRelocationRipTarget,
           "a displacement that does not resolve to the pinned global refuses (rip-target)");
    ld::PinnedPatch shifted = ml::kJsonConfigFindPatch;
    shifted.rip_load_at = 5;
    expect(relocate(shifted, real, kPinnedBase, out).status == ld::HookStatus::RefusedRelocationRipForm,
           "a declared load that is not on a pinned boundary refuses");
    ld::PinnedPatch past = ml::kJsonConfigFindPatch;
    past.relocate = 4;
    expect(relocate(past, real, kPinnedBase, out).status == ld::HookStatus::RefusedRelocationRipForm,
           "a declared load past the stolen bytes refuses");

    r = relocate_form(rip_form(0x4C, 0x8B, 0x1D), out);
    expect(r.status == ld::HookStatus::Ok && out.size() == 17, "control: synthetic mov r11,[rip+d] is accepted");
    r = relocate_form(rip_form(0x48, 0x8B, 0x05), out);
    std::vector<u8> want{0x48, 0x83, 0xEC, 0x08, 0x48, 0xB8};
    for (int i = 0; i < 8; ++i) want.push_back(static_cast<u8>((kPinnedBase + 0x2000) >> (8 * i)));
    want.insert(want.end(), {0x48, 0x8B, 0x00});
    expect(r.status == ld::HookStatus::Ok && out == want, "mov rax,[rip+d] -> mov rax,imm64 / mov rax,[rax]");
    r = relocate_form(rip_form(0x4C, 0x8B, 0x05), out);
    expect(r.status == ld::HookStatus::Ok && out.size() == 17 && out[4] == 0x49 && out[5] == 0xB8 && out[14] == 0x4D &&
               out[15] == 0x8B && out[16] == 0x00,
           "mov r8,[rip+d] -> mov r8,imm64 / mov r8,[r8] (REX.B and REX.R carry the high register)");

    struct Refused {
        std::array<u8, 7> bytes;
        const char*       what;
    };
    const Refused refused[]{
        {rip_form(0x48, 0x8D, 0x05), "lea rax,[rip+d]"},
        {rip_form(0x48, 0x3B, 0x05), "cmp rax,[rip+d]"},
        {rip_form(0x4C, 0x8B, 0x25), "mov r12,[rip+d] (its [reg] form needs a SIB byte)"},
        {rip_form(0x48, 0x8B, 0x2D), "mov rbp,[rip+d] (its [reg] form needs a displacement)"},
        {rip_form(0x4D, 0x8B, 0x1D), "REX.B set"},
        {rip_form(0x4E, 0x8B, 0x1D), "REX.X set"},
        {rip_form(0x44, 0x8B, 0x1D), "no REX.W (a 32-bit load)"},
        {{0x4C, 0x8B, 0x5D, 0x10, 0x90, 0x90, 0x90}, "mod=01, not RIP-relative"},
        {{0x83, 0x3D, 0xF4, 0x0F, 0x00, 0x00, 0x00}, "cmp dword [rip+d],0 (the D0B170 form)"},
    };
    for (const Refused& f : refused) {
        expect(relocate_form(f.bytes, out).status == ld::HookStatus::RefusedRelocationRipForm,
               std::string("refused RIP form: ") + f.what);
    }
    const ld::PinnedPatch plain{0x1000, 5, "plain", {{0, 5, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}}};
    const u8 plain_bytes[5]{0x48, 0x89, 0x4C, 0x24, 0x08};
    r = relocate(plain, plain_bytes, kPinnedBase, out);
    expect(r.status == ld::HookStatus::Ok && out == std::vector<u8>(plain_bytes, plain_bytes + 5),
           "a pin without a RIP load is copied byte for byte");
}

// -- the real lookup, direct and hooked --------------------------------------------------------

void test_real_lookup() {
    FakeImage img;
    expect(img.ok(), "fake image with the lookup at 0x4B4340 and the registry global at 0x20A82C8");
    if (!img.ok()) return;

    std::vector<Pair> pairs = registered_pairs();
    std::sort(pairs.begin(), pairs.end(), [](const Pair& a, const Pair& b) {
        return static_cast<std::int64_t>(a.key) < static_cast<std::int64_t>(b.key);
    });
    FakeRegistry reg;
    reg.pairs = pairs.data();
    reg.count = pairs.size();
    img.set_registry(&reg);
    const std::optional<u64> direct = first_difference(img.lookup(), pairs);
    expect(!direct, "unhooked: the real lookup over a signed-sorted table answers every probe key" +
                        (direct ? " (differs at " + hex(*direct) + ")" : std::string()));

    std::vector<Pair> unsigned_order = pairs;
    std::sort(unsigned_order.begin(), unsigned_order.end(), [](const Pair& a, const Pair& b) { return a.key < b.key; });
    FakeRegistry unsigned_reg;
    unsigned_reg.pairs = unsigned_order.data();
    unsigned_reg.count = unsigned_order.size();
    img.set_registry(&unsigned_reg);
    bool lost = false;
    for (const Pair& p : unsigned_order) lost = lost || img.lookup()(p.key) == nullptr;
    expect(lost, "the engine compares signed: over an unsigned-sorted table (keys on both sides of 2^63) it loses a key");
    img.set_registry(&reg);

    std::atomic<const ml::LiveTable*>      live{nullptr};
    ml::FnJsonConfigFind                   original = nullptr;
    const ld::HookRequest                  request = ml::config_hook_request(live, &original);
    const ld::LiveModuleBytes              bytes(img.base());
    const std::array<ld::PrologueGuard, 1> guards{ml::kJsonConfigFindGuard};
    std::vector<ld::GuardFailure>          failures;

    {
        ld::HookRequest bad = request;
        bad.patch.rip_target_rva += 8;
        ld::HookSet          refused;
        const ld::HookStatus s = refused.install(img.base(), std::span(&bad, 1), bytes, guards, failures);
        expect(s == ld::HookStatus::RefusedRelocationRipTarget && original == nullptr &&
                   std::memcmp(img.site(), kJsonConfigFindBody.data(), kJsonConfigFindBody.size()) == 0,
               "install with a mis-pinned displacement refuses (rip-target) and leaves the site and the original untouched");
    }

    ld::HookSet          hooks;
    const ld::HookStatus status = hooks.install(img.base(), std::span(&request, 1), bytes, guards, failures);
    expect(status == ld::HookStatus::Ok && original != nullptr && img.site()[0] == 0xE9,
           std::string("install: ") + ld::hook_status_name(status));
    if (status != ld::HookStatus::Ok) return;

    const auto*           tramp = reinterpret_cast<const u8*>(original);
    const std::vector<u8> want = expected_jsonconfig_trampoline(img.base());
    u64                   imm = 0, back = 0;
    std::memcpy(&imm, tramp + 6, 8);
    std::memcpy(&back, tramp + want.size() + 6, 8);
    expect(std::memcmp(tramp, want.data(), want.size()) == 0 && imm == img.base() + ml::kRvaJsonRegistry,
           "trampoline: the relocated load reads base+0x20A82C8 (imm64 " + hex(imm) + ")");
    expect(tramp[want.size()] == 0xFF && tramp[want.size() + 1] == 0x25 && back == img.base() + ml::kRvaJsonConfigFind + 11,
           "trampoline: jumps back to +11 (test r11,r11)");

    std::optional<u64> diff = first_difference(img.lookup(), pairs);
    expect(!diff, "hooked, nothing live: every probe key answered exactly as unhooked" +
                      (diff ? " (differs at " + hex(*diff) + ")" : std::string()));
    diff = first_difference(original, pairs);
    expect(!diff, "the trampoline (the relocated original) answers every probe key exactly as unhooked" +
                      (diff ? " (differs at " + hex(*diff) + ")" : std::string()));

    img.set_registry(nullptr);
    bool all_null = true;
    for (u64 key : probe_keys()) all_null = all_null && img.lookup()(key) == nullptr && original(key) == nullptr;
    expect(all_null, "registry not created yet (global null): hooked and trampoline both answer 0");
    FakeRegistry empty;
    empty.pairs = pairs.data();
    img.set_registry(&empty);
    all_null = true;
    for (u64 key : probe_keys()) all_null = all_null && img.lookup()(key) == nullptr;
    expect(all_null, "empty registry (count 0): the hooked lookup answers 0");
    img.set_registry(&reg);

    // The map's swap: mp_arena_rules -> its own registered alias (>= 2^63, so the signed search runs).
    ml::MapRedirects               arena(0, {}, {{kArenaRules, kAlias}});
    std::vector<ml::MapRedirects*> one{&arena};
    const auto                     table = ml::LiveTable::build(one, [](std::string_view) {});
    live.store(table.get(), std::memory_order_release);
    expect(img.lookup()(kArenaRules) == &g_entries[1], "live: mp_arena_rules answers the map's alias entry");
    bool others_kept = true;
    for (u64 key : probe_keys()) {
        if (key != kArenaRules) others_kept = others_kept && img.lookup()(key) == reference_find(pairs, key);
    }
    expect(others_kept, "live: every other key answers as stock");
    expect(original(kArenaRules) == &g_entries[0], "live: the unswapped original (the probe's path) answers the stock entry");

    ml::MapRedirects               unregistered(0, {}, {{kArenaRules, 0x5555}});
    std::vector<ml::MapRedirects*> two{&unregistered};
    const auto                     fallback = ml::LiveTable::build(two, [](std::string_view) {});
    live.store(fallback.get(), std::memory_order_release);
    expect(img.lookup()(kArenaRules) == &g_entries[0], "live, alias not registered: falls back to the stock entry");

    ml::MapRedirects               high(0, {}, {{kMin, kLow}, {kHigh, kArenaRules}});
    std::vector<ml::MapRedirects*> three{&high};
    const auto                     signed_keys = ml::LiveTable::build(three, [](std::string_view) {});
    live.store(signed_keys.get(), std::memory_order_release);
    expect(img.lookup()(kMin) == &g_entries[2] && img.lookup()(kHigh) == &g_entries[0],
           "keys >= 2^63 swap and resolve through the hook");

    // The counter is process-wide and an earlier group's helper thread can still allocate, so the
    // best of three runs is taken: an allocating detour would allocate in every one of them.
    std::size_t allocations = ~std::size_t{0};
    std::size_t hits = 0;
    for (int attempt = 0; attempt < 3 && allocations != 0; ++attempt) {
        hits = 0;
        live.store(table.get(), std::memory_order_release);
        const std::size_t before = host_allocation_count();
        for (int i = 0; i < 100000; ++i) hits += img.lookup()(i % 2 ? kArenaRules : kLow) != nullptr;
        live.store(nullptr, std::memory_order_release);
        for (int i = 0; i < 100000; ++i) hits += img.lookup()(kArenaRules) != nullptr;
        allocations = host_allocation_count() - before;
    }
    expect(allocations == 0 && hits == 200000, "2e5 hooked lookups, live and not: 0 allocations (got " +
                                                   std::to_string(allocations) + ", " + std::to_string(hits) + " hits)");
    expect(img.lookup()(kArenaRules) == &g_entries[0], "nothing live again: mp_arena_rules answers the stock entry");

    hooks.uninstall();
    expect(std::memcmp(img.site(), kJsonConfigFindBody.data(), 11) == 0 && !first_difference(img.lookup(), pairs),
           "uninstall restores the 11 stolen bytes and the lookup's answers");
}

// -- the swap follows the session: custom arena, then a stock arena in the same process ----------

constexpr u64           kGlobalMp = 0x3F9915D3001DC28EULL;
constexpr u64           kStockArena = 0x576ED3F8428EBC4BULL;
constexpr u64           kCustomArena = 0xC0570A0000000002ULL;
constexpr std::uintptr_t kFakeBase = 0x7FF600000000ull;
constexpr std::uintptr_t kApiReturn = 0x100660u;   // an origin site that classifies as a play request

class NoResidency final : public ml::ResidencyProbe {
public:
    void          barrier() override {}
    ml::Residency resource(const ml::OverrideRow&) override { return ml::Residency::Released; }
    const void*   json_entry(u64) override { return nullptr; }
    ml::Residency module(const std::wstring&) override { return ml::Residency::Released; }
    ml::Residency program(u64) override { return ml::Residency::Released; }
};

void* __fastcall stub_find(u64 key) {
    if (key == kArenaRules) return &g_entries[0];
    if (key == kAlias) return &g_entries[1];
    return nullptr;
}
std::uint32_t __fastcall stub_unload(void*) { return 0; }

void test_session_scope() {
    std::vector<ml::InstalledMap> maps(1);
    maps[0].file_name = "arena_custom.kfclvl";
    maps[0].manifest.name = "arena_custom";
    maps[0].manifest.level_hash = kCustomArena;
    maps[0].manifest.parent_hash = kGlobalMp;
    ml::MapRedirects                  redirects(0, {}, {{kArenaRules, kAlias}});
    std::atomic<const ml::LiveTable*> live{nullptr};
    std::vector<std::string>          lines;
    const auto                        sink = [&](std::string_view l) { lines.emplace_back(l); };
    ml::LevelSession session(maps, std::vector<ml::MapRedirects*>{&redirects}, ml::kStockLevels, std::nullopt, live, sink);
    session.on_adds_merged(0, true);
    NoResidency  probe;
    ml::D2cHooks hooks(session, probe, kFakeBase, sink);

    ml::FnJsonConfigFind original = &stub_find;
    (void)ml::config_hook_request(live, &original);
    ml::g_d2c.gs_unload = &stub_unload;
    ml::g_d2c.hooks.store(&hooks);
    const void* space = reinterpret_cast<const void*>(std::uintptr_t{0x10000});

    expect(ml::h_JsonConfigFind(kArenaRules) == &g_entries[0], "boot, nothing live: stock mp_arena_rules");
    hooks.on_level_request(kCustomArena, kFakeBase + kApiReturn);
    const ml::Verdict custom = hooks.before_load(space, kCustomArena);
    hooks.after_load(space);
    expect(!custom.block && ml::h_JsonConfigFind(kArenaRules) == &g_entries[1],
           "custom arena plays: mp_arena_rules answers <map>_arena_rules");
    ml::h_GsUnload(const_cast<void*>(space));
    expect(live.load() == nullptr && ml::h_JsonConfigFind(kArenaRules) == &g_entries[0],
           "custom arena unloaded: stock mp_arena_rules again");
    hooks.on_level_request(kStockArena, kFakeBase + kApiReturn);
    const ml::Verdict stock = hooks.before_load(space, kStockArena);
    hooks.after_load(space);
    expect(!stock.block && ml::h_JsonConfigFind(kArenaRules) == &g_entries[0],
           "a stock arena next in the same process: not blocked, stock rules");
    ml::g_d2c.hooks.store(nullptr);
    ml::g_d2c.gs_unload = nullptr;
}

}  // namespace

ConfigTally test_d2c_config() {
    g_tally = {};
    test_relocation_vectors();
    test_real_lookup();
    test_session_scope();
    return g_tally;
}

bool verify_config_sites(const ld::ByteSource& exe) {
    std::array<u8, 0x7B> body{};
    const bool body_ok = exe.read(ml::kRvaJsonConfigFind, body.data(), body.size()) && body == kJsonConfigFindBody;
    std::printf("%s  d2c sub_1404B4340 body (0x7B bytes) = the host test's copy\n", body_ok ? "ok  " : "FAIL");
    u8                   relocated[ld::kMaxRelocatedBytes]{};
    const ld::Relocation r = ld::relocate_prologue(ml::kJsonConfigFindPatch, body.data(), kPinnedBase, relocated);
    u64                  imm = 0;
    std::memcpy(&imm, relocated + 6, 8);
    const bool reloc_ok = r.status == ld::HookStatus::Ok && imm == kPinnedBase + ml::kRvaJsonRegistry;
    std::printf("%s  d2c sub_1404B4340 prologue relocates: mov r11,[rip+d] -> mov r11,0x%llX (%s)\n",
                reloc_ok ? "ok  " : "FAIL", static_cast<unsigned long long>(imm), ld::hook_status_name(r.status));
    return body_ok && reloc_ok;
}
