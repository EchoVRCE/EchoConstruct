// Custom-named payload and capture point maps: the gate qwords in a fake image page that is read-only
// like .rdata, written through the real pinned write.

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include "arbitration.hpp"
#include "submode_gate.hpp"

namespace {

namespace sm = echo::maploader::submode;
using u64 = std::uint64_t;

constexpr std::uint32_t kPageRva = 0x16DF000u;   // both gate qwords sit in this page
constexpr u64           kMapHash = 0x1234ABCD5678EF01ull;
constexpr u64           kOtherHash = 0x0FEDCBA987654321ull;

int g_checks = 0;
int g_failures = 0;

void expect(bool ok, const std::string& what) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::printf("\n    FAIL: %s", what.c_str());
    }
}

struct FakeImage {
    std::uint8_t* page = nullptr;

    FakeImage() {
        page = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        put(sm::kPayload, sm::kPayload.stock);
        put(sm::kCapturePoint, sm::kCapturePoint.stock);
    }
    ~FakeImage() { VirtualFree(page, 0, MEM_RELEASE); }
    FakeImage(const FakeImage&) = delete;
    FakeImage& operator=(const FakeImage&) = delete;

    std::uintptr_t base() const { return reinterpret_cast<std::uintptr_t>(page) - kPageRva; }
    u64            get(const sm::Slot& s) const {
        u64 v = 0;
        std::memcpy(&v, page + (s.rva - kPageRva), 8);
        return v;
    }
    // Writes like a game update would, then leaves the page read-only like .rdata.
    void put(const sm::Slot& s, u64 value) {
        DWORD old = 0;
        VirtualProtect(page, 4096, PAGE_READWRITE, &old);
        std::memcpy(page + (s.rva - kPageRva), &value, 8);
        VirtualProtect(page, 4096, PAGE_READONLY, &old);
    }
    bool read_only() const {
        MEMORY_BASIC_INFORMATION info{};
        return VirtualQuery(page, &info, sizeof info) == sizeof info && info.Protect == PAGE_READONLY;
    }
};

struct Log {
    std::vector<std::string> lines;
    echo::maploader::LogSink sink() {
        return [this](std::string_view line) { lines.emplace_back(line); };
    }
    bool has(std::string_view prefix) const {
        for (const std::string& l : lines) {
            if (l.rfind(prefix, 0) == 0) return true;
        }
        return false;
    }
};

int g_writes = 0;
bool counting_write(std::uintptr_t at, u64 value, std::string& error, std::string& warning) {
    ++g_writes;
    return sm::pinned_write(at, value, error, warning);
}
// A broken writer for the must-fail leg: claims success, writes nothing.
bool lying_write(std::uintptr_t, u64, std::string&, std::string&) { return true; }

sm::Want want(const char* map, std::string_view submode, u64 hash) { return sm::Want{map, std::string(submode), hash}; }

// Arm payload for a map, then let it unload: the slot must hold the map's hash, then stock again.
bool arms_and_restores(sm::WriteQword write) {
    FakeImage img;
    Log       log;
    sm::Gate  gate(img.base(), log.sink(), write);
    gate.sync(want("my_payload.kfclvl", "payload", kMapHash));
    const bool armed = img.get(sm::kPayload) == kMapHash;
    gate.sync(std::nullopt);
    return armed && img.get(sm::kPayload) == sm::kPayload.stock;
}

void test_write_and_restore() {
    FakeImage img;
    Log       log;
    sm::Gate  gate(img.base(), log.sink(), &counting_write);
    g_writes = 0;

    gate.sync(want("my_payload.kfclvl", "payload", kMapHash));
    expect(img.get(sm::kPayload) == kMapHash && gate.armed(), "payload map live: the payload qword holds the map's level hash");
    expect(img.get(sm::kCapturePoint) == sm::kCapturePoint.stock, "the capture point qword is untouched");
    expect(img.read_only(), "the page is read-only again after the write");
    expect(log.has("loader.submode.armed map=my_payload.kfclvl submode=payload"), "the arm is logged");

    const std::size_t lines = log.lines.size();
    gate.sync(want("my_payload.kfclvl", "payload", kMapHash));
    expect(g_writes == 1 && log.lines.size() == lines, "a second fire of the same map writes and logs nothing");

    gate.sync(want("my_cp.kfclvl", "capture_point", kOtherHash));
    expect(img.get(sm::kPayload) == sm::kPayload.stock && img.get(sm::kCapturePoint) == kOtherHash,
           "another map loading: payload restored first, then capture point armed");
    expect(log.has("loader.submode.restored map=my_payload.kfclvl"), "the restore is logged");

    gate.sync(std::nullopt);
    expect(img.get(sm::kCapturePoint) == sm::kCapturePoint.stock && !gate.armed() && img.read_only(),
           "unload: capture point restored, the page read-only");
    expect(g_writes == 4, "two arms and two restores, nothing else written");

    gate.sync(want("plain.kfclvl", "", kMapHash));
    expect(g_writes == 4 && img.get(sm::kPayload) == sm::kPayload.stock, "a map without a sub-mode writes nothing");

    expect(arms_and_restores(&sm::pinned_write), "positive control: the real pinned write arms and restores");
    expect(!arms_and_restores(&lying_write), "must-fail: a writer that writes nothing is caught by the same check");
}

void test_refusals() {
    FakeImage img;
    Log       log;
    sm::Gate  gate(img.base(), log.sink(), &counting_write);
    g_writes = 0;

    img.put(sm::kCapturePoint, 0x1111222233334444ull);
    gate.sync(want("my_cp.kfclvl", "capture_point", kMapHash));
    expect(g_writes == 0 && img.get(sm::kCapturePoint) == 0x1111222233334444ull && !gate.armed(),
           "must-fail: a slot that does not hold the stock hash is never written");
    expect(log.has("loader.submode.refused map=my_cp.kfclvl submode=capture_point") &&
               log.lines.back().find("holds 0x1111222233334444, not the stock 0x42670f2bed45703c") != std::string::npos,
           "the refusal names what the slot holds and what was expected: " + (log.lines.empty() ? "" : log.lines.back()));

    gate.sync(want("my_payload.kfclvl", "payload", kMapHash));
    img.put(sm::kPayload, kOtherHash);
    gate.sync(std::nullopt);
    expect(img.get(sm::kPayload) == kOtherHash && !gate.armed() && log.has("loader.submode.restore_skipped map=my_payload.kfclvl"),
           "a slot changed behind the loader is left as is on unload");

    gate.sync(want("mpl_combat_combustion.kfclvl", "capture_point", sm::kCapturePoint.stock));
    expect(!gate.armed() && log.has("loader.submode.native"), "a map already named for its sub-mode needs no write");
}

}  // namespace

// LEVELFIX6: with no map redirecting anything the hooks stayed off, the payload map played unmarked and the
// game crashed as play started.
void test_hooks_arm_for_a_submode_map() {
    std::vector<echo::maploader::InstalledMap> maps(2);
    maps[0].file_name = "plain.kfclvl";
    maps[1].file_name = "my_payload.kfclvl";
    expect(!sm::needs_level_hooks(std::span(maps).first(1), false), "no redirects and no sub-mode: the hooks stay off");
    expect(sm::needs_level_hooks(std::span(maps).first(1), true), "a redirecting map arms the hooks");
    expect(!sm::needs_level_hooks(maps, false), "a map without a sub-mode does not arm them");
    maps[1].manifest.submode = "payload";
    expect(sm::needs_level_hooks(maps, false), "a payload map arms the hooks with no map redirecting anything");
    maps[1].manifest.submode = "capture_point";
    expect(sm::needs_level_hooks(maps, false), "so does a capture point map");
}

int test_submode_gate(int& checks) {
    g_checks = 0;
    g_failures = 0;
    test_write_and_restore();
    test_refusals();
    test_hooks_arm_for_a_submode_map();
    checks = g_checks;
    return g_failures;
}
