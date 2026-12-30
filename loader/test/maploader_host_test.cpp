// Offline host test of EchoMapLoader's core: real .kfclvl zips on disk, the same MapLoader the DLL
// runs, driven through the calls its hooks make. No game process is involved.

#include <windows.h>

#include <cctype>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <echo/distribution/kfclvl_format.hpp>

#include "command_line.hpp"
#include "engine_limits.hpp"
#include "engine_limits_pins.hpp"
#include "map_loader.hpp"
#include "map_loader_pins.hpp"
#include "miniz.h"
#include "prologue_guard.hpp"
#include "sha256.hpp"
#include "testmap.hpp"
#include "guard_groups.hpp"
#include "loader_host.hpp"

#include <nevr/plugin_interface.h>
#include "host_contract_test.hpp"
#include "host_config_test.hpp"

int test_submode_gate(int& checks);   // host_submode_test.cpp
int test_crash_site(int& checks);     // host_crash_site_test.cpp
#include "host_hooks_test.hpp"
#include "host_redirect_test.hpp"
#include "host_session_test.hpp"
#include "host_maploader_test.hpp"
#include "host_block_test.hpp"
#include "host_evr_test.hpp"

using namespace echo::maploader;

namespace {

int g_failures = 0;
int g_checks = 0;

void check(bool ok, const std::string& what) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        std::printf("FAIL  %s\n", what.c_str());
    }
}

std::string fake_sha(char c) { return std::string(64, c); }

void remove_tree(const std::wstring& dir) {
    WIN32_FIND_DATAW fd{};
    HANDLE f = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..") continue;
            const std::wstring path = dir + L"\\" + name;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) remove_tree(path);
            else DeleteFileW(path.c_str());
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    }
    RemoveDirectoryW(dir.c_str());
}

void test_primitives() {
    const auto a = split_command_line(L"\"C:\\Program Files\\echovr.exe\" -level  \"my map\" -kfclvl x");
    check(a.size() == 5 && a[0] == L"C:\\Program Files\\echovr.exe" && a[2] == L"my map" && a[4] == L"x",
          "command line splits on spaces outside quotes");
    Sha256 s;
    s.update("abc", 3);
    check(s.hex_digest() == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "sha256(abc)");
    Sha256 big;
    const std::string million(1000000, 'a');
    big.update(million.data(), 7);
    big.update(million.data() + 7, million.size() - 7);
    check(big.hex_digest() == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", "sha256(1M x a)");
}

// Serves RVAs of a PE file on disk through its section table, as the loader maps them.
class PeFileBytes final : public echo::loader::ByteSource {
public:
    explicit PeFileBytes(const wchar_t* path) {
        HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return;
        LARGE_INTEGER size{};
        GetFileSizeEx(h, &size);
        image_.resize(static_cast<std::size_t>(size.QuadPart));
        DWORD got = 0;
        const bool read = ReadFile(h, image_.data(), static_cast<DWORD>(image_.size()), &got, nullptr) && got == image_.size();
        CloseHandle(h);
        if (!read || image_.size() < sizeof(IMAGE_DOS_HEADER)) {
            image_.clear();
            return;
        }
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image_.data());
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image_.data() + dos->e_lfanew);
        sections_ = IMAGE_FIRST_SECTION(nt);
        section_count_ = nt->FileHeader.NumberOfSections;
    }
    bool loaded() const noexcept { return section_count_ > 0; }
    std::uint32_t timestamp() const noexcept {
        if (!loaded()) return 0;
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image_.data());
        return reinterpret_cast<const IMAGE_NT_HEADERS64*>(image_.data() + dos->e_lfanew)->FileHeader.TimeDateStamp;
    }
    bool read(std::uint32_t rva, std::uint8_t* dst, std::size_t n) const override {
        for (unsigned i = 0; i < section_count_; ++i) {
            const IMAGE_SECTION_HEADER& s = sections_[i];
            if (rva >= s.VirtualAddress && rva + n <= s.VirtualAddress + s.SizeOfRawData) {
                std::memcpy(dst, image_.data() + s.PointerToRawData + (rva - s.VirtualAddress), n);
                return true;
            }
        }
        return false;
    }

private:
    std::vector<std::uint8_t>   image_;
    const IMAGE_SECTION_HEADER* sections_ = nullptr;
    unsigned                    section_count_ = 0;
};

}  // namespace

namespace tmap = echo::maploader::testmap;

void test_testmap() {
    using Press = tmap::PressRequest;
    const std::vector<Press> two = tmap::parse_presses(L"2f0b8e0ef26293e0@20,BD09D48AE5AC119D@5");
    check(two == std::vector<Press>{{0x2f0b8e0ef26293e0ull, 20000}, {0xbd09d48ae5ac119dull, 5000}},
          "ECHO_TESTMAP_PRESS reads each element and its delay, hex in either case");
    check(tmap::parse_presses(L"2f0b8e0ef26293e0@20,2F0B8E0EF26293E0@30").size() == 2, "an element can be pressed again later");
    check(tmap::parse_presses(L"2f0b8e0ef26293e0@20,2F0B8E0EF26293E0@20").empty(), "a repeated press refuses the whole list");
    check(tmap::parse_presses(L"2f0b8e0ef26293e@20").empty() && tmap::parse_presses(L"2f0b8e0ef26293e0").empty() &&
              tmap::parse_presses(L"2f0b8e0ef26293e0@").empty() && tmap::parse_presses(L"2f0b8e0ef26293eg@1").empty() &&
              tmap::parse_presses(L"2f0b8e0ef26293e0@1x").empty() && tmap::parse_presses(L"0000000000000000@1").empty() &&
              tmap::parse_presses(L"2f0b8e0ef26293e0@1,").size() == 1,
          "a short name, a missing or non-digit delay, a non-hex digit or a zero element refuses; a trailing comma is harmless");
    check(tmap::parse_text_watch(L"2f0b8e0ef26293e0,BD09D48AE5AC119D") ==
              std::vector<std::uint64_t>{0x2f0b8e0ef26293e0ull, 0xbd09d48ae5ac119dull} &&
              tmap::parse_text_watch(L"2f0b8e0ef26293e0,2F0B8E0EF26293E0").empty() &&
              tmap::parse_text_watch(L"2f0b8e0ef26293e0@1").empty() && tmap::parse_text_watch(L"0000000000000000").empty(),
          "ECHO_TESTMAP_TEXTS reads hex element names; a repeat, a delay or a zero refuses the list");
    {
        std::vector<std::uint8_t> canvas(tmap::kCanvasPoolOff + tmap::kCanvasPoolBytesOff + 8);
        std::vector<std::uint8_t> rows(3 * tmap::kCanvasRowBytes);
        const std::uint32_t offsets[2] = {0, 5};
        const char bytes[] = "xxxxxHELLO WORLD";
        const auto put = [](std::uint8_t* at, auto v) { std::memcpy(at, &v, sizeof v); };
        const std::uint8_t* rows_at = rows.data();
        const std::uint32_t* offsets_at = offsets;
        const char* bytes_at = bytes;
        put(canvas.data() + tmap::kCanvasRowCountOff, std::uint32_t{3});
        put(canvas.data() + tmap::kCanvasRowsOff, rows_at);
        put(canvas.data() + tmap::kCanvasPoolOff, offsets_at);
        put(canvas.data() + tmap::kCanvasPoolOff + tmap::kCanvasPoolBytesOff, bytes_at);
        const auto row = [&](int i, std::uint64_t name, std::uint32_t kind, std::uint32_t slot, std::uint32_t capacity) {
            std::uint8_t* r = rows.data() + i * tmap::kCanvasRowBytes;
            put(r, name);
            put(r + tmap::kCanvasRowKindOff, kind);
            put(r + tmap::kCanvasRowSlotOff, slot);
            put(r + tmap::kCanvasRowCapacityOff, capacity);
        };
        row(0, 0xAAull, 2, 0, 16);
        row(1, 0xBBull, 1, 1, 6);
        row(2, 0xCCull, 1, 1, 64);
        check(tmap::canvas_text(canvas.data(), 0xBB) == std::optional<std::string>("HELLO ") &&
                  tmap::canvas_text(canvas.data(), 0xCC) == std::optional<std::string>("HELLO WORLD") &&
                  !tmap::canvas_text(canvas.data(), 0xAA) && !tmap::canvas_text(canvas.data(), 0xDD),
              "canvas_text reads a text row's pooled string up to its capacity or terminator; a non-text or absent name is none");
        put(canvas.data() + tmap::kCanvasRowCountOff, ~std::uint32_t{0});
        check(!tmap::canvas_text(canvas.data(), 0xBB), "a canvas with no element rows (~0) has no text");
    }
    std::wstring nine;
    for (int i = 1; i <= 9; ++i) nine += (i > 1 ? L"," : L"") + std::wstring(15, L'0') + std::to_wstring(i) + L"@1";
    check(tmap::parse_presses(nine).empty(), "more than 8 presses refuse the whole list");
}

namespace lim = echo::maploader::limits;

// A mapped stand-in for echovr.exe: every pinned site planted at its RVA, its page protected as the
// image's own (.rdata read-only, .text execute-read), and the thread-init globals zero. VirtualAlloc'd,
// so apply() runs its real VirtualProtect path on it. One page past the image is reserved and never
// committed, so VirtualProtect on it fails.
class LimitsImage final : public echo::loader::ByteSource {
public:
    static constexpr std::uint32_t kUncommittedRva = (lim::kRvaThreadInitCallback + 0x1FFFu) & ~0xFFFu;

    LimitsImage() {
        base_ = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, kUncommittedRva + 0x1000, MEM_RESERVE, PAGE_NOACCESS));
        VirtualAlloc(base_, kSize, MEM_COMMIT, PAGE_READWRITE);
        for (const lim::Site* site : lim::kSites) std::memcpy(base_ + site->rva, site->bytes.data(), site->len);
        for (const lim::Site* site : lim::kSites) {
            DWORD old = 0;
            VirtualProtect(base_ + site->rva, site->len, site->code ? PAGE_EXECUTE_READ : PAGE_READONLY, &old);
        }
    }
    // One byte as another build would have it, written through the page protection.
    void poke(std::uint32_t rva, std::uint8_t value) const {
        DWORD old = 0;
        VirtualProtect(base_ + rva, 1, PAGE_READWRITE, &old);
        base_[rva] = value;
        VirtualProtect(base_ + rva, 1, old, &old);
    }
    bool protected_as_image(const lim::Write& w) const {
        MEMORY_BASIC_INFORMATION info{};
        return VirtualQuery(base_ + w.rva, &info, sizeof info) != 0 &&
               info.Protect == static_cast<DWORD>(w.code ? PAGE_EXECUTE_READ : PAGE_READONLY);
    }
    bool pristine() const {
        for (const lim::Site* site : lim::kSites) {
            if (std::memcmp(base_ + site->rva, site->bytes.data(), site->len) != 0) return false;
        }
        return true;
    }
    ~LimitsImage() { VirtualFree(base_, 0, MEM_RELEASE); }
    LimitsImage(const LimitsImage&) = delete;
    LimitsImage& operator=(const LimitsImage&) = delete;
    std::uintptr_t base() const { return reinterpret_cast<std::uintptr_t>(base_); }
    std::uint8_t*  at(std::uint32_t rva) const { return base_ + rva; }
    bool read(std::uint32_t rva, std::uint8_t* dst, std::size_t n) const override {
        if (std::size_t{rva} + n > kSize) return false;
        std::memcpy(dst, base_ + rva, n);
        return true;
    }
    template <class T>
    T get(std::uint32_t rva) const {
        T v{};
        std::memcpy(&v, base_ + rva, sizeof v);
        return v;
    }

private:
    static constexpr std::size_t kSize = kUncommittedRva;
    std::uint8_t*                base_ = nullptr;
};

lim::MapRequest limits_request(const char* map, std::uint64_t thread_mb, std::uint64_t zone_mb, std::uint64_t allocs) {
    return {map, {thread_mb, zone_mb, allocs}, {}};
}

bool has_line(const lim::Plan& plan, const std::string& text) {
    for (const auto* lines : {&plan.lines, &plan.applied}) {
        for (const std::string& l : *lines) {
            if (l.find(text) != std::string::npos) return true;
        }
    }
    return false;
}

void test_engine_limits() {
    const LimitsImage  image;
    const LimitsImage& live = image;

    const lim::Plan none = lim::plan({limits_request("a.kfclvl", 0, 0, 0)}, live, "");
    check(none.outcome == lim::Outcome::Stock && none.writes.empty() && has_line(none, "loader.limits.stock (no installed map"),
          "no request: stock, nothing written");
    const lim::Plan below = lim::plan({limits_request("a.kfclvl", 2, 4, 100)}, live, "");
    check(below.outcome == lim::Outcome::Stock && below.writes.empty(), "requests below stock are floored at stock: nothing written");

    // (b) max over maps, clamped, floored; the count group stays off when no map raises it.
    const lim::Plan mixed = lim::plan(
        {limits_request("a.kfclvl", 6, 0, 0), limits_request("b.kfclvl", 4, 12, 0), limits_request("c.kfclvl", 40, 0, 100)}, live, "");
    check(mixed.outcome == lim::Outcome::Apply && mixed.writes.size() == 2 && mixed.writes[0].rva == lim::kThreadSize.rva &&
              mixed.writes[1].rva == lim::kZoneSize.rva,
          "two raised sizes: exactly the two .rdata qwords are written");
    check(has_line(mixed, "loader.limits.clamped thread_scratch_mb 40 requested by c.kfclvl -> ceiling 16") &&
              has_line(mixed, "loader.limits.applied thread_scratch 3145728 -> 16777216 (max request: c.kfclvl; cap 16777216)") &&
              has_line(mixed, "loader.limits.applied physics_zone_stack 8388608 -> 12582912 (max request: b.kfclvl;"),
          "the largest request wins, 40 MB is clamped to the 16 MB ceiling, and the log names the map");
    const lim::Plan huge = lim::plan({limits_request("h.kfclvl", 0xFFFFFFFFull, 0, 0)}, live, "");
    check(huge.writes.size() == 1 && huge.writes[0].bytes == std::vector<std::uint8_t>{0, 0, 0, 1, 0, 0, 0, 0},
          "a 4294967295 MB request cannot overflow the byte count: 16 MB is written");

    MapManifest parsed;
    std::string error;
    const std::string overlay(echo::kfclvl::kOverlayPlatformDir);
    const std::string manifest_head =
        "{\"format\":2,\"name\":\"m\",\"level_hash\":\"" + hash16(1) +
        "\",\"parent\":\"p\",\"parent_hash\":\"3f9915d3001dc28e\",\"gametypes\":[],\"author\":\"\",\"version\":\"1\","
        "\"loader_min\":2,\"loader_max\":2,\"replaces_stock\":false,\"clone_source_hash\":\"0000000000000000\","
        "\"adds\":{\"package\":\"00000000000000ee\",\"parts\":1,\"rows\":[]},\"overrides\":[],"
        "\"config_redirects\":[],\"scripts\":[],"
        "\"members\":[{\"path\":\"" + overlay + "manifests/00000000000000ee\",\"size\":0,\"sha256\":\"" + fake_sha('0') +
        "\"},{\"path\":\"" + overlay + "packages/00000000000000ee_0\",\"size\":0,\"sha256\":\"" + fake_sha('0') + "\"}],\"thumbnail\":\"\"";
    const bool malformed_ok = parse_map_manifest(
        manifest_head + ",\"engine_limits\":{\"thread_scratch_mb\":\"6\",\"bogus\":1,\"stack_max_allocs\":4294967296,"
                        "\"physics_zone_stack_mb\":16}}",
        parsed, error);
    check(malformed_ok && parsed.engine_limits.thread_scratch_mb == 0 && parsed.engine_limits.stack_max_allocs == 0 &&
              parsed.engine_limits.physics_zone_stack_mb == 16 && parsed.engine_limits_notes.size() == 3,
          "malformed engine_limits entries are dropped with a note each; the map itself is accepted (" + error + ")");
    const lim::Plan noted = lim::plan({{"m.kfclvl", parsed.engine_limits, parsed.engine_limits_notes}}, live, "");
    check(noted.outcome == lim::Outcome::Apply &&
              has_line(noted, "loader.limits.ignored m.kfclvl: \"thread_scratch_mb\" is not an integer") &&
              has_line(noted, "loader.limits.ignored m.kfclvl: unknown key \"bogus\""),
          "each dropped entry is logged as loader.limits.ignored");
    check(parse_map_manifest(manifest_head + ",\"engine_limits\":[6]}", parsed, error) && parsed.engine_limits_notes.size() == 1,
          "a non-object engine_limits is one note, and the map is accepted");
    check(parse_map_manifest(manifest_head + "}", parsed, error) && parsed.engine_limits_notes.empty() &&
              parsed.engine_limits.thread_scratch_mb == 0,
          "an absent engine_limits is stock with no note");

    // (c) one byte off anywhere refuses everything.
    for (const lim::Site* site : lim::kSites) {
        for (const std::size_t offset : {std::size_t{0}, std::size_t{site->len - 1u}}) {
            const LimitsImage bad;
            bad.poke(static_cast<std::uint32_t>(site->rva + offset), static_cast<std::uint8_t>(bad.at(site->rva)[offset] ^ 0x01));
            const lim::Plan p =
                lim::plan({limits_request("a.kfclvl", 6, 16, 0x4000)}, bad, "");
            check(p.outcome == lim::Outcome::Refused && p.writes.empty() &&
                      has_line(p, std::string("loader.limits.refused ") + site->name) && has_line(p, "nothing patched"),
                  std::string("a flipped byte in ") + site->name + " refuses every write");
        }
    }
    // (f) the count group alone: either count check moved refuses all four immediates.
    for (const lim::Site* moved : {&lim::kAllocCountCheck, &lim::kCanAllocCountCheck}) {
        const LimitsImage bad;
        bad.poke(moved->rva + 3, 0x10);
        const lim::Plan p = lim::plan({limits_request("a.kfclvl", 0, 0, 0x4000)}, bad, "");
        check(p.outcome == lim::Outcome::Refused && p.writes.empty(),
              std::string("a count request with ") + moved->name + " moved writes none of the four");
    }
    // (d) thread memory init already ran.
    for (const std::uint32_t rva : {lim::kRvaThreadInitCallback, lim::kRvaScratchTlsSlot}) {
        const LimitsImage late;
        late.at(rva)[0] = 0x07;
        const lim::Plan p = lim::plan({limits_request("a.kfclvl", 6, 0, 0)}, late, "");
        check(p.outcome == lim::Outcome::Late && p.writes.empty() && has_line(p, "loader.limits.late"),
              "a nonzero thread-init global (rva " + hash16(rva) + ") means too late: nothing written");
    }
    // (g) the environment switch.
    const lim::Plan off = lim::plan({limits_request("a.kfclvl", 6, 0, 0)}, live, "stock");
    check(off.outcome == lim::Outcome::Disabled && off.writes.empty() && has_line(off, "ECHOMAPS_LIMITS=stock"),
          "ECHOMAPS_LIMITS=stock: nothing written");
    const lim::Plan other = lim::plan({limits_request("a.kfclvl", 6, 0, 0)}, live, "yes");
    check(other.outcome == lim::Outcome::Apply && has_line(other, "ECHOMAPS_LIMITS=yes is not \"stock\""),
          "any other ECHOMAPS_LIMITS value is logged and ignored");
    for (const char* spelled : {"STOCK", "Stock", " stock ", "stock\t"}) {
        const lim::Plan p = lim::plan({limits_request("a.kfclvl", 6, 0, 0)}, live, spelled);
        check(p.outcome == lim::Outcome::Disabled && p.writes.empty(),
              std::string("ECHOMAPS_LIMITS=\"") + spelled + "\" disables the raise too");
    }

    // (e) applied to the mapped stand-in: the loads resolve to the new sizes, the three counts agree.
    const lim::Plan all = lim::plan({limits_request("a.kfclvl", 6, 16, 0x4000)}, live, "");
    std::string              apply_error;
    std::vector<std::string> apply_warnings;
    check(all.outcome == lim::Outcome::Apply && all.writes.size() == 6 &&
              lim::apply(all, image.base(), apply_error, apply_warnings) && apply_warnings.empty(),
          "the full plan applies (" + apply_error + ")");
    const auto through = [&](const lim::Site& load) {
        const std::int32_t disp = image.get<std::int32_t>(load.rva + 3);
        return image.get<std::uint64_t>(static_cast<std::uint32_t>(static_cast<std::int64_t>(load.rva) + 7 + disp));
    };
    check(through(lim::kThreadSizeLoad) == (6ull << 20) && through(lim::kZoneSizeLoadAlloc) == (16ull << 20) &&
              through(lim::kZoneSizeLoadInit) == (16ull << 20),
          "every load of the constants now reads the raised size");
    const std::uint32_t c1 = image.get<std::uint32_t>(lim::kThreadMaxAllocs.rva + 5);
    const std::uint32_t c2 = image.get<std::uint32_t>(lim::kZoneMaxAllocs.rva + 5);
    const std::uint32_t c3 = image.get<std::uint32_t>(lim::kAllocCountCheck.rva + 2);
    const std::uint32_t c4 = image.get<std::uint32_t>(lim::kCanAllocCountCheck.rva + 2);
    check(c1 == 0x4000 && c2 == 0x4000 && c3 == 0x4000 && c4 == 0x4000, "C1 == C2 == C3 == C4 == 0x4000 after the count raise");
    check(std::memcmp(image.at(lim::kThreadMaxAllocs.rva), lim::kThreadMaxAllocs.bytes.data(), 5) == 0 &&
              std::memcmp(image.at(lim::kZoneMaxAllocs.rva), lim::kZoneMaxAllocs.bytes.data(), 5) == 0 &&
              std::memcmp(image.at(lim::kAllocCountCheck.rva), lim::kAllocCountCheck.bytes.data(), 2) == 0 &&
              std::memcmp(image.at(lim::kCanAllocCountCheck.rva), lim::kCanAllocCountCheck.bytes.data(), 2) == 0,
          "only the immediates change; the opcodes are untouched");
    bool protection_back = true;
    for (const lim::Write& w : all.writes) protection_back = protection_back && image.protected_as_image(w);
    check(protection_back, "every written page is back to its own protection: .rdata read-only, .text execute-read");
    const lim::Plan again = lim::plan({limits_request("a.kfclvl", 6, 16, 0x4000)}, live, "");
    check(again.outcome == lim::Outcome::Refused && again.writes.empty(), "an already-raised image is not the pinned one: refused");

    // The last write's page cannot be made writable: the six written before it are put back.
    const LimitsImage partial;
    lim::Plan         failing = lim::plan({limits_request("a.kfclvl", 6, 16, 0x4000)}, partial, "");
    failing.writes.push_back({LimitsImage::kUncommittedRva, {0x01}, {0x00}, false, "an uncommitted page"});
    std::string              rollback_error;
    std::vector<std::string> rollback_warnings;
    const bool               written = lim::apply(failing, partial.base(), rollback_error, rollback_warnings);
    bool                     rolled_back_protection = true;
    for (std::size_t i = 0; i + 1 < failing.writes.size(); ++i) {
        rolled_back_protection = rolled_back_protection && partial.protected_as_image(failing.writes[i]);
    }
    check(!written && partial.pristine() && rolled_back_protection && rollback_warnings.empty() &&
              rollback_error.find("VirtualProtect failed at an uncommitted page") != std::string::npos &&
              rollback_error.find("the 6 site(s) written before it were restored") != std::string::npos,
          "a failed write mid-plan puts every site back to its original bytes and protection (" + rollback_error + ")");
}

// --verify-exe: the stack allocator sites against the pinned binary on disk.
bool verify_limit_sites(const PeFileBytes& exe) {
    bool ok = true;
    for (const lim::Site* site : lim::kSites) {
        std::uint8_t live[16]{};
        const bool   match = exe.read(site->rva, live, site->len) && std::memcmp(live, site->bytes.data(), site->len) == 0;
        std::printf("%s  limits %s @ rva 0x%X (%u bytes)\n", match ? "ok  " : "FAIL", site->name, site->rva, site->len);
        ok = ok && match;
    }
    for (const std::uint32_t rva : {lim::kRvaThreadInitCallback, lim::kRvaScratchTlsSlot}) {
        std::uint32_t value = 0;
        // Past a section's raw data is BSS, zero-filled when the image is mapped.
        const bool in_file = exe.read(rva, reinterpret_cast<std::uint8_t*>(&value), 4);
        std::printf("%s  limits precondition global @ rva 0x%X is %s\n", value == 0 ? "ok  " : "FAIL", rva,
                    in_file ? (value == 0 ? "0 in the file" : "NONZERO in the file") : "BSS (zero at map time)");
        ok = ok && value == 0;
    }
    return ok;
}

namespace ml = echo::maploader;

// T3: the loader root comes from the plugin's own path, unless ECHOMAPS_ROOT names one.
void test_nevr_host() {
    check(ml::choose_loader_root(L"", L"C:\\N\\nevr\\echovr\\plugins\\EchoMapLoader.dll") == L"C:\\N\\nevr\\echovr\\echomaps",
          "<X>\\plugins\\EchoMapLoader.dll gives <X>\\echomaps");
    check(ml::choose_loader_root(L"", L"C:\\N\\echovr\\Plugins\\EchoMapLoader.dll") == L"C:\\N\\echovr\\echomaps",
          "the plugins folder matches case-insensitively");
    {
        // nevr reads every folder of <X>\content as a content pack: one of ours there refuses every real pack beside it.
        const std::wstring nevr_root = echo::nevr_layout::nevr_root_from_plugin_dll(L"C:\\N\\plugins\\EchoMapLoader.dll");
        const std::wstring root = ml::choose_loader_root(L"", L"C:\\N\\plugins\\EchoMapLoader.dll");
        const std::wstring under = root.rfind(nevr_root + L"\\", 0) == 0 ? root.substr(nevr_root.size() + 1) : std::wstring();
        check(nevr_root == L"C:\\N" && !under.empty() && !echo::nevr_layout::inside_content_dir(under),
              "the loader root is under the nevr root and outside its content folder");
        check(echo::nevr_layout::inside_content_dir(echo::nevr_layout::kOldLoaderRootUnderNevrRoot) &&
                  echo::nevr_layout::inside_content_dir(L"Content/x") && !echo::nevr_layout::inside_content_dir(L"contents"),
              "must-fail control: the old root content\\echomaps reads as inside the content folder");
    }
    check(ml::choose_loader_root(L"D:\\run\\FR\\EchoMaps\\", L"C:\\N\\plugins\\EchoMapLoader.dll") == L"D:\\run\\FR\\EchoMaps",
          "ECHOMAPS_ROOT wins, without its trailing separator");
    check(ml::choose_loader_root(L"", L"C:\\N\\other\\EchoMapLoader.dll").empty(), "a DLL outside a plugins folder has no root");
    check(ml::choose_loader_root(L"", L"plugins\\EchoMapLoader.dll").empty() && ml::choose_loader_root(L"", L"").empty(),
          "a path with no folder above plugins has no root");
    check(ml::maps_folder(L"").empty(), "no root, no maps folder");

    check(ml::host_log_level("loader.guard.refused sub_140FA1FE0 ...") == ml::kHostLogWarning &&
              ml::host_log_level("loader.d2c.refused site=0xFA1FE0") == ml::kHostLogWarning &&
              ml::host_log_level("loader.limits.late the stack sizes were read") == ml::kHostLogWarning &&
              ml::host_log_level("loader.cache.error x") == ml::kHostLogWarning,
          "a first token naming .refused, .error or .late goes to the host as a warning");
    check(ml::host_log_level("loader.map.indexed alpha.kfclvl name=a.refused") == ml::kHostLogInfo &&
              ml::host_log_level("loader.attach EchoMapLoader") == ml::kHostLogInfo,
          "only the first token counts; everything else is info");
    check(ml::testmap_from_env(L"1") && !ml::testmap_from_env(L"") && !ml::testmap_from_env(L"0") &&
              !ml::testmap_from_env(L"true"),
          "ECHOMAPS_TESTMAP is a test launch only when it is exactly 1");
}

// The pinned prologue bytes of both guard groups, one site patchable at a time.
class GuardImage final : public echo::loader::ByteSource {
public:
    GuardImage() {
        for (const echo::loader::PrologueGuard& g : ml::kMapLoaderGuards) bytes_[g.rva].assign(g.expected.begin(), g.expected.end());
        for (const echo::loader::PrologueGuard& g : ml::kD2cGuards) bytes_[g.rva].assign(g.expected.begin(), g.expected.end());
    }
    void patch(std::uint32_t rva, std::uint8_t first) { bytes_.at(rva)[0] = first; }
    void jmp(std::uint32_t rva, std::int32_t rel) {
        bytes_.at(rva)[0] = 0xE9;
        std::memcpy(bytes_.at(rva).data() + 1, &rel, sizeof rel);
    }
    bool read(std::uint32_t rva, std::uint8_t* dst, std::size_t n) const override {
        const auto it = bytes_.find(rva);
        if (it == bytes_.end() || n > it->second.size()) return false;
        std::memcpy(dst, it->second.data(), n);
        return true;
    }

private:
    std::map<std::uint32_t, std::vector<std::uint8_t>> bytes_;
};

// T1b (M1): nevr's own MinHook on IndexLookup costs only the D2c group. EMK2_MUTANT_ONE_GUARD_GROUP folds the
// groups back into one, and the E9 case then refuses the core hooks too.
void test_guard_groups() {
    const ml::GuardGroups clean = ml::verify_guard_groups(GuardImage{});
    check(clean.core && clean.d2c && clean.failures.empty() && clean.d2c_refusals.empty(), "the pinned prologues pass both groups");

    GuardImage detoured;
    check(ml::kIndexLookupGuard.rva == 0xFA1FE0u && ml::kIndexLookupGuard.expected[0] != 0xE9, "IndexLookup is 0x140FA1FE0");
    detoured.patch(ml::kIndexLookupGuard.rva, 0xE9);
    const ml::GuardGroups nevr = ml::verify_guard_groups(detoured);
    check(nevr.core, "a foreign E9 at IndexLookup leaves the core group, so the four core hooks still install");
    check(!nevr.d2c && nevr.d2c_refusals.size() == 1 && nevr.failures.size() == 1 &&
              nevr.d2c_refusals[0].rfind("loader.d2c.refused site=0xFA1FE0 symbol=", 0) == 0 &&
              nevr.d2c_refusals[0].find(" foreign_patch=E9") != std::string::npos,
          "and drops D2c, naming the site and the foreign bytes: " + (nevr.d2c_refusals.empty() ? std::string("-") : nevr.d2c_refusals[0]));

    GuardImage core_patched;
    core_patched.patch(ml::kMapLoaderGuards[0].rva, static_cast<std::uint8_t>(ml::kMapLoaderGuards[0].expected[0] ^ 0xFF));
    const ml::GuardGroups core = ml::verify_guard_groups(core_patched);
    check(!core.core && core.d2c && core.d2c_refusals.empty(), "a foreign byte on a core site still refuses the core group");
}

std::string lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// MinHook on x64, as nevr hooks: the prologue's E9 lands on a relay in a page MinHook VirtualAllocs itself
// (no module holds it), and the relay's jmp [rip+0] carries the detour's absolute address. The loaded-late
// refusal must name the module that detour is in. EMK2_MUTANT_NO_RELAY_FOLLOW names the landing only.
void test_loaded_late_refusal() {
    const HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    auto* page = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    auto* freed = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    check(kernel32 != nullptr && page != nullptr && freed != nullptr, "loaded late: kernel32 and two VirtualAlloc pages");
    if (kernel32 == nullptr || page == nullptr || freed == nullptr) return;
    VirtualFree(freed, 0, MEM_RELEASE);
    HMODULE page_module = nullptr;
    check(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                             reinterpret_cast<LPCWSTR>(page), &page_module) == FALSE &&
              GetLastError() == ERROR_MOD_NOT_FOUND,
          "loaded late: the relay page is in no module, as MinHook's is");

    const auto relay = [&](std::size_t at, std::uintptr_t target) {
        constexpr std::uint8_t kJmpRipZero[6] = {0xFF, 0x25, 0, 0, 0, 0};
        std::memcpy(page + at, kJmpRipZero, sizeof kJmpRipZero);
        std::memcpy(page + at + sizeof kJmpRipZero, &target, sizeof target);
        return reinterpret_cast<std::uintptr_t>(page + at);
    };
    const auto at = [&](std::size_t offset) { return reinterpret_cast<std::uintptr_t>(page + offset); };
    const std::uintptr_t in_kernel32 = reinterpret_cast<std::uintptr_t>(kernel32) + 0x1000;

    const echo::loader::PrologueGuard& load = ml::kMapLoaderGuards[2];
    const echo::loader::PrologueGuard& other = ml::kMapLoaderGuards[0];
    check(load.rva == 0x4FE050u && other.rva == 0xE15E0u, "loaded late: kMapLoaderGuards[2] is CncaGameSpace::Load, [0] FileOpen");
    // The E9 at CncaGameSpace::Load has rel32 0, so it lands on `landing` for this image base.
    const auto refusal_landing_at = [&](std::uintptr_t landing) {
        GuardImage image;
        image.jmp(load.rva, 0);
        return ml::loaded_late_refusal(image, landing - load.rva - 5, "give it early: true");
    };
    const std::string kernel32_name = std::string("CncaGameSpace::Load") + " by kernel32.dll";

    const std::string one = refusal_landing_at(relay(0, in_kernel32));
    check(lower_ascii(one).find(lower_ascii(kernel32_name)) != std::string::npos, "loaded late: a MinHook relay into kernel32 names kernel32.dll: " + one);
    check(one.rfind("loader.install.refused RefusedLoadedLate: already detoured: ", 0) == 0 && one.find("early: true") != std::string::npos,
          "loaded late: the line is RefusedLoadedLate and asks for early: true: " + one);
    check(one.find("md5") == std::string::npos && one.find("unmapped") == std::string::npos && one.find("sub_") == std::string::npos,
          "loaded late: the line names no exe md5, no unmapped memory and no sub_ address: " + one);

    relay(0x200, in_kernel32);
    const std::uintptr_t second = relay(0x100, at(0x200));
    page[0x300] = 0xE9;
    const std::int32_t to_second = static_cast<std::int32_t>(second - (at(0x300) + 5));
    std::memcpy(page + 0x301, &to_second, sizeof to_second);
    const std::string chain = refusal_landing_at(at(0x300));
    check(lower_ascii(chain).find(lower_ascii(kernel32_name)) != std::string::npos,
          "loaded late: a chain of relays (E9, then two jmp [rip+0]) names kernel32.dll: " + chain);

    const auto no_module = [&](const std::string& line, const std::string& what) {
        check(line.find(std::string("CncaGameSpace::Load") + " by code in no loaded module") != std::string::npos &&
                  line.find("unmapped") == std::string::npos,
              "loaded late: " + what + " says code in no loaded module: " + line);
    };
    std::memset(page + 0x400, 0xCC, 16);
    no_module(refusal_landing_at(relay(0x500, at(0x400))), "a relay to a detour outside every module");
    no_module(refusal_landing_at(relay(0x600, reinterpret_cast<std::uintptr_t>(freed))), "a relay to released memory");
    no_module(refusal_landing_at(relay(0x700, at(0x700))), "a relay that jumps to itself");
    no_module(refusal_landing_at(reinterpret_cast<std::uintptr_t>(freed)), "an E9 straight into released memory");

    GuardImage both;
    both.jmp(load.rva, 0);
    const std::uintptr_t base = relay(0x800, in_kernel32) - load.rva - 5;
    const std::uintptr_t other_relay = relay(0x900, in_kernel32);
    both.jmp(other.rva, static_cast<std::int32_t>(other_relay - (base + other.rva + 5)));
    const std::string two = ml::loaded_late_refusal(both, base, "");
    check(lower_ascii(two).find(lower_ascii(std::string("FileOpen by kernel32.dll, ") + kernel32_name)) != std::string::npos,
          "loaded late: two detoured core sites are both named, in guard order: " + two);

    GuardImage mixed;
    mixed.jmp(load.rva, 0);
    mixed.patch(other.rva, static_cast<std::uint8_t>(other.expected[0] ^ 0xFF));
    check(ml::loaded_late_refusal(mixed, relay(0xA00, in_kernel32) - load.rva - 5, "").empty(),
          "loaded late: not claimed when another core site differs for another reason");
    check(ml::loaded_late_refusal(GuardImage{}, 0x140000000ull, "").empty(), "loaded late: not claimed for the pinned prologues");

    VirtualFree(page, 0, MEM_RELEASE);
}

// --load: a stand-in nevr host. Every host-log line is printed as "host| <level> <message>".
std::mutex g_host_print;
void capture_host_log(const char* plugin_id, std::uint32_t level, const char* message, const NevrLogField*, std::uint32_t) {
    const std::lock_guard<std::mutex> lock(g_host_print);
    std::printf("host| %s %u %s\n", plugin_id != nullptr ? plugin_id : "(null)", level, message != nullptr ? message : "");
}

bool exists(const std::wstring& path) { return !path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

// pre_rename: a host from before nevr's Nvr -> Nevr export rename (6.16.x): it resolves only the Nvr* names
// and passes a context without the v8 tail.
int load_as_nevr_host(const wchar_t* dll, bool pre_rename) {
    // Where the plugin should put its root: ECHOMAPS_ROOT, else beside the plugins folder it was loaded from.
    wchar_t env_root[1024]{};
    const DWORD length = GetEnvironmentVariableW(L"ECHOMAPS_ROOT", env_root, 1024);
    if (length >= 1024) return 2;
    const std::wstring root = ml::choose_loader_root(std::wstring_view(env_root, length), dll);
    std::printf("load.root %ls\n", root.empty() ? L"(none)" : root.c_str());
    const std::wstring log = root.empty() ? std::wstring() : root + L"\\EchoMapLoader.log";
    const HMODULE      plugin = LoadLibraryW(dll);
    if (plugin == nullptr) return 3;
    std::printf("load.after_loadlibrary log=%s root=%s\n", exists(log) ? "yes" : "no", exists(root) ? "yes" : "no");
    const std::string prefix = pre_rename ? "Nvr" : "Nevr";
    const auto entry = [&](const char* name) { return GetProcAddress(plugin, (prefix + name).c_str()); };
    const auto info = reinterpret_cast<NevrPluginGetInfo_fn>(entry("PluginGetInfo"));
    const auto api = reinterpret_cast<NevrPluginGetApiVersion_fn>(entry("PluginGetApiVersion"));
    const auto caps = reinterpret_cast<NevrPluginGetCapabilities_fn>(entry("PluginGetCapabilities"));
    const auto init = reinterpret_cast<NevrPluginInitEx_fn>(entry("PluginInitEx"));
    const auto state = reinterpret_cast<NevrPluginOnGameStateChange_fn>(entry("PluginOnGameStateChange"));
    std::printf("load.exports prefix=%s found=%s\n", prefix.c_str(),
                info && api && caps && init && state ? "all" : "missing");
    if (info == nullptr || api == nullptr || caps == nullptr || init == nullptr || state == nullptr) return 4;
    const NevrPluginInfo about = info();
    std::printf("load.info name=%s version=%u.%u.%u api=%u caps=0x%X\n", about.name, about.version_major, about.version_minor,
                about.version_patch, api(), caps());

    NevrGameContext ctx{};
    ctx.base_addr = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));   // a foreign image: every guard refuses
    ctx.ctx_size = static_cast<std::uint32_t>(pre_rename ? offsetof(NevrGameContext, level_symbol) : sizeof ctx);
    ctx.plugin_id = "EchoMapLoader";
    ctx.log = capture_host_log;
    const int rc = init(&ctx, "{}");
    std::printf("load.after_init rc=%d log=%s root=%s maps=%s\n", rc, exists(log) ? "yes" : "no", exists(root) ? "yes" : "no",
                exists(root.empty() ? root : root + L"\\maps") ? "yes" : "no");
    ctx.level_symbol = 0x1234567890ABCDEFull;
    ctx.level_name = "mpl_arena_a";
    state(&ctx, 1, 2);
    Sleep(1000);   // a notice thread the plugin started gets to run before the exit
    return 0;
}

int wmain(int argc, wchar_t** argv) {
    if (argc >= 2 && is_notice_child(argv[1])) return run_notice_child(argc, argv);
    if (argc >= 6 && std::wstring(argv[1]) == L"--evr-child") return run_evr_child(argv);
    // --fixture <root>: only write alpha.kfclvl and beta.kfclvl under <root>\maps, for loading the
    // real DLL into a stand-in host.
    if (argc == 3 && std::wstring(argv[1]) == L"--fixture") {
        return write_fixture_maps(argv[2]) ? 0 : 1;
    }
    // --resolve <root> [-testmap]: the seam check (D2c section 12.1 group 8) for a map the editor wrote.
    if ((argc == 3 || argc == 4) && std::wstring(argv[1]) == L"--resolve") {
        return resolve_installed_maps(argv[2], argc == 4 && std::wstring(argv[3]) == L"-testmap");
    }
    // --renamed <game scripts folder> <work folder> <map>...: the loader's renamed copies against an older editor's.
    if (argc >= 5 && std::wstring(argv[1]) == L"--renamed") {
        const std::vector<std::wstring> maps(argv + 4, argv + argc);
        return check_renamed_copies(argv[2], argv[3], maps);
    }
    // --verify-exe <echovr.exe>: the plugin's own guard table against the pinned binary on disk.
    if (argc == 3 && std::wstring(argv[1]) == L"--verify-exe") {
        const PeFileBytes exe(argv[2]);
        std::vector<echo::loader::GuardFailure> failures;
        const bool ok = exe.loaded() && echo::loader::verify_prologues(exe, failures, kMapLoaderGuards);
        for (const auto& g : kMapLoaderGuards) {
            bool bad = !exe.loaded();
            for (const auto& f : failures) bad = bad || f.rva == g.rva;
            std::printf("%s  %s @ rva 0x%X (20 prologue bytes)\n", bad ? "FAIL" : "ok  ", g.symbol, g.rva);
        }
        const bool d2c_ok = verify_d2c_sites(exe);
        const bool config_ok = verify_config_sites(exe);
        return ok && verify_limit_sites(exe) && d2c_ok && config_ok ? 0 : 1;
    }
    // --load <dll> [args]: a stand-in nevr host for the real plugin (plugin_static_check.ps1).
    if (argc >= 3 && std::wstring(argv[1]) == L"--load") return load_as_nevr_host(argv[2], false);
    if (argc >= 3 && std::wstring(argv[1]) == L"--load-pre-rename") return load_as_nevr_host(argv[2], true);
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    const std::wstring base = std::wstring(temp) + L"maploader_host_test_" + std::to_wstring(GetCurrentProcessId());
    remove_tree(base);
    CreateDirectoryW(base.c_str(), nullptr);

    std::setvbuf(stdout, nullptr, _IONBF, 0);
    auto run = [](const char* name, auto&& test) {
        const int before = g_failures;
        std::printf("%-44s", name);
        test();
        std::printf("%s\n", g_failures == before ? "ok" : "FAILED");
    };
    run("test presses and canvas texts", [] { test_testmap(); });
    run("nevr host: loader root, log levels", [] { test_nevr_host(); });
    run("guard groups: D2c apart from core (M1)", [] { test_guard_groups(); });
    run("loaded late: the refusal names the module behind a MinHook relay", [] { test_loaded_late_refusal(); });
    run("command line and sha256", [] { test_primitives(); });
    run("engine limits plan and apply", [] { test_engine_limits(); });
    run("D2c frozen contracts (PS)", [] {
        const ContractTally t = test_d2c_contracts();
        g_checks += t.checks;
        g_failures += t.failures;
    });
    run("D2c manifest + redirect tables (P1a)", [] {
        const RedirectTally t = test_d2c_redirect();
        g_checks += t.checks;
        g_failures += t.failures;
    });
    run("D2c level session (P1b)", [] {
        const SessionTally t = test_d2c_session();
        g_checks += t.checks;
        g_failures += t.failures;
    });
    run("D2c map loader integration (P1c)", [&] {
        const MapLoaderTally t = test_d2c_maploader(base);
        g_checks += t.checks;
        g_failures += t.failures;
    });
    run("EvrMapLoader.dll through evr_host.h (E1)", [&] { g_failures += test_evr_host(g_checks, base); });
    run("D2c notices and block exit (P2b)", [&] {
        const BlockTally t = test_d2c_notice_block(base);
        g_checks += t.checks;
        g_failures += t.failures;
    });

    run("D2c hooks and engine probe (P2a)", [] {
        const HooksTally t = test_d2c_hooks();
        g_checks += t.checks;
        g_failures += t.failures;
    });
    run("D2c JsonConfig key swap (P5L)", [] {
        const ConfigTally t = test_d2c_config();
        g_checks += t.checks;
        g_failures += t.failures;
    });

    run("Custom-named payload and capture point (SUBMODE)", [] {
        int checks = 0;
        g_failures += test_submode_gate(checks);
        g_checks += checks;
    });

    run("Crash-site recorder (CRASHSITE)", [] {
        int checks = 0;
        g_failures += test_crash_site(checks);
        g_checks += checks;
    });

    remove_tree(base);
    std::printf("%s: %d checks, %d failed\n", g_failures ? "FAILED" : "PASSED", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
