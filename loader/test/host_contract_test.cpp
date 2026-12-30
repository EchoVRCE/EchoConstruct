#include "host_contract_test.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/level_roles.hpp>

#include "config_hook.hpp"
#include "engine_probe.hpp"
#include "level_session.hpp"
#include "map_loader_pins.hpp"
#include "map_manifest.hpp"
#include "origin_log.hpp"
#include "redirect_index.hpp"
#include "ui_notice.hpp"

namespace {

namespace f2 = echo::kfclvl::format2;
namespace lv = echo::levels;
namespace ml = echo::maploader;

static_assert(f2::kFormatVersion == 2 && f2::kLoaderApiVersion == 3);
static_assert(f2::kPlainMapLoaderApi == 2 && f2::kScriptNamesLoaderApi == 3);
static_assert(f2::kRequiredManifestKeys == 18);
static_assert(f2::kManifestKeys[10] == "replaces_stock" && f2::kManifestKeys[11] == "clone_source_hash");
static_assert(f2::kMaxOverrides == 1048576 && f2::kMaxConfigRedirects == 4);
static_assert(ml::kBlockExitCode == 0xEC19u && ml::kMaxLiveSwaps == f2::kMaxConfigRedirects);

static_assert(f2::manifest_format("{\n  \"format\": 2,\n  \"name\": \"x\"") == 2);
static_assert(f2::manifest_format("{\"format\":1}") == 1);
static_assert(f2::manifest_format(" \r\n{ \"format\" : 12 ,") == 12);
static_assert(!f2::manifest_format("{\"name\": \"x\", \"format\": 2}"));
static_assert(!f2::manifest_format("{\"format\": \"2\"}"));
static_assert(!f2::manifest_format("{\"format\": 02}"));
static_assert(!f2::manifest_format("{\"format\": 2x}"));
static_assert(!f2::manifest_format("{\"format\": 1234567890}"));
static_assert(!f2::manifest_format("{\"format\": "));
static_assert(!f2::manifest_format(""));

static_assert(f2::is_texture_packfile_type(0xAE49FAD43254367AULL) && f2::is_texture_packfile_type(0x0B527700DE1F04C7ULL));
static_assert(!f2::is_texture_packfile_type(0));

static_assert(f2::pick_precedes(L"_x.kfclvl", L"B.kfclvl"), "fold before comparing");
static_assert(f2::pick_precedes(L"gauss.kfclvl", L"gauss_2.kfclvl"));
static_assert(!f2::pick_precedes(L"a.kfclvl", L"a.kfclvl"));
static_assert(f2::pick_precedes(L"A.kfclvl", L"a.kfclvl") != f2::pick_precedes(L"a.kfclvl", L"A.kfclvl"), "total");

static_assert(lv::replacement_scope(lv::StockRole::Play) == lv::Scope::Play);
static_assert(lv::replacement_scope(lv::StockRole::Parent) == lv::Scope::Load);
static_assert(lv::replacement_scope(lv::StockRole::SubLevel) == lv::Scope::Load);
static_assert(lv::replacement_scope(lv::StockRole::Session) == lv::Scope::Process);
static_assert(lv::parse_role("sublevel") == lv::StockRole::SubLevel && !lv::parse_role("root"));
static_assert(lv::role_token(lv::StockRole::Session) == "session" && lv::scope_token(lv::Scope::Load) == "load");

static_assert(ml::slot_count(0) == 0 && ml::slot_count(1) == 2 && ml::slot_count(3) == 8 && ml::slot_count(4) == 8 &&
              ml::slot_count(5) == 16);
static_assert(ml::slot_hash(0, 0) == 0);
static_assert(ml::slot_hash(1, 0) == (0x9E3779B97F4A7C15ull ^ (0x9E3779B97F4A7C15ull >> 29)));

static_assert(ml::kIndexLookupPatch.rva == ml::kIndexLookupGuard.rva && ml::kLevelRequestPatch.rva == ml::kLevelRequestGuard.rva &&
              ml::kGsUnloadPatch.rva == ml::kGsUnloadGuard.rva && ml::kJsonConfigFindPatch.rva == ml::kJsonConfigFindGuard.rva);
static_assert(ml::kRvaLevelRequestTarget == ml::kRvaLevelRequest);
static_assert(ml::kOriginSites.size() == 6 && ml::kOriginSites[0].origin == ml::Origin::Api);
static_assert(ml::kD2cGuards.size() == 6);

constexpr bool patch_is_boundary(const echo::loader::PinnedPatch& p) {
    for (std::uint8_t b : p.boundaries) {
        if (b == p.relocate) return p.relocate >= 5 && p.relocate <= echo::loader::kPrologueBytes;
    }
    return false;
}
static_assert(patch_is_boundary(ml::kIndexLookupPatch) && patch_is_boundary(ml::kLevelRequestPatch) &&
              patch_is_boundary(ml::kGsUnloadPatch) && patch_is_boundary(ml::kJsonConfigFindPatch));

ContractTally g_tally;

void expect(bool ok, const std::string& what) {
    ++g_tally.checks;
    if (!ok) {
        ++g_tally.failures;
        std::printf("FAIL  %s\n", what.c_str());
    }
}

const std::filesystem::path kRepo = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();

// Non-comment lines of a TSV, split on tabs; the first is the header.
std::vector<std::vector<std::string>> read_tsv(const std::filesystem::path& path) {
    std::vector<std::vector<std::string>> rows;
    std::ifstream in(path);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        std::vector<std::string> cells;
        std::size_t start = 0;
        for (std::size_t tab; (tab = line.find('\t', start)) != std::string::npos; start = tab + 1)
            cells.push_back(line.substr(start, tab - start));
        cells.push_back(line.substr(start));
        rows.push_back(std::move(cells));
    }
    return rows;
}

template <std::size_t N>
bool header_is(const std::vector<std::vector<std::string>>& rows, const std::array<std::string_view, N>& columns) {
    if (rows.empty() || rows[0].size() != N) return false;
    for (std::size_t i = 0; i < N; ++i) {
        if (rows[0][i] != columns[i]) return false;
    }
    return true;
}

void test_pick_fixture() {
    const auto rows = read_tsv(kRepo / "loader/test/fixtures/pick_order.tsv");
    expect(rows.size() >= 9, "pick_order.tsv has its header and cases");
    for (std::size_t r = 1; r < rows.size(); ++r) {
        const auto& row = rows[r];
        std::wstring best;
        bool         listed = false;
        for (std::size_t c = 1; c < row.size(); ++c) {
            const std::wstring file(row[c].begin(), row[c].end());
            if (best.empty() || f2::pick_precedes(file, best)) best = file;
            listed = listed || row[c] == row[0];
        }
        expect(listed && best == std::wstring(row[0].begin(), row[0].end()), "pick_order.tsv row " + std::to_string(r) + " picks " + row[0]);
    }
}

void test_registry_formats() {
    expect(header_is(read_tsv(kRepo / "registry/level_session_roles.tsv"), lv::kRolesColumns),
           "level_session_roles.tsv header = levels::kRolesColumns");
    expect(header_is(read_tsv(kRepo / "registry/level_json_reads.tsv"), lv::kJsonReadsColumns),
           "level_json_reads.tsv header = levels::kJsonReadsColumns");
}

void test_sentences() {
    expect(f2::wrong_format_sentence("old.kfclvl", 1) ==
               "old.kfclvl was made by an older editor (format 1). Open its project in EchoConstruct and export it again; "
               "this game's map loader reads format 2 only.",
           "format-1 refusal sentence");
    expect(f2::wrong_format_sentence("new.kfclvl", 3).starts_with("new.kfclvl was made by a newer editor (format 3)."),
           "newer-format refusal sentence");
}

void test_manifest_defaults() {
    const ml::MapManifest m;
    expect(!m.replaces_stock && m.clone_source_hash == 0 && m.parent_hash == 0 && m.override_entries.empty() &&
               m.config_redirects.empty(),
           "format-2 manifest fields default to a custom map with no overrides");
}

}  // namespace

// nevr 6.18 detours CncaGameSpace::Load before a plugin in its normal pass initialises; the refusal
// names that detour only for a 5-byte jmp over an otherwise stock prologue.
void test_foreign_detour() {
    const echo::loader::PrologueGuard* load = nullptr;
    for (const auto& g : ml::kMapLoaderGuards) {
        if (g.rva == 0x4FE050u) load = &g;
    }
    expect(load != nullptr, "foreign detour: CncaGameSpace::Load is a core guard");
    if (load == nullptr) return;
    constexpr std::uintptr_t base = 0x140000000ull;
    const auto target = [&](const std::array<std::uint8_t, echo::loader::kPrologueBytes>& bytes) {
        return echo::loader::foreign_detour_target(base, load->rva, bytes, load->expected);
    };
    const auto jmp = [&](std::int32_t rel) {
        std::array<std::uint8_t, echo::loader::kPrologueBytes> bytes = load->expected;
        bytes[0] = 0xE9;
        std::memcpy(bytes.data() + 1, &rel, sizeof rel);
        return bytes;
    };
    expect(target(load->expected) == 0, "foreign detour: a stock prologue is not one");
    expect(target(jmp(0x10203040)) == base + 0x4FE050u + 5 + 0x10203040, "foreign detour: forward jmp lands where rel32 says");
    expect(target(jmp(-0x1000)) == base + 0x4FE050u + 5 - 0x1000, "foreign detour: backward jmp lands where rel32 says");
    auto torn = jmp(0x100);
    torn[7] ^= 0xFF;
    expect(target(torn) == 0, "foreign detour: a jmp over a changed prologue is not one");
    auto other = load->expected;
    other[2] ^= 0xFF;
    expect(target(other) == 0, "foreign detour: a changed byte with no jmp is not one");
}

ContractTally test_d2c_contracts() {
    g_tally = {};
    test_pick_fixture();
    test_registry_formats();
    test_sentences();
    test_manifest_defaults();
    test_foreign_detour();
    return g_tally;
}

bool verify_d2c_sites(const echo::loader::ByteSource& exe) {
    std::vector<echo::loader::GuardFailure> failures;
    bool ok = echo::loader::verify_prologues(exe, failures, ml::kD2cGuards);
    for (const auto& g : ml::kD2cGuards) {
        bool bad = false;
        for (const auto& f : failures) bad = bad || f.rva == g.rva;
        std::printf("%s  d2c %s @ rva 0x%X\n", bad ? "FAIL" : "ok  ", g.symbol, g.rva);
    }

    const auto rip_target = [&](std::uint32_t disp_rva, std::uint32_t next_rva) -> std::uint64_t {
        std::int32_t disp = 0;
        if (!exe.read(disp_rva, reinterpret_cast<std::uint8_t*>(&disp), 4)) return 0;
        return static_cast<std::uint64_t>(static_cast<std::int64_t>(next_rva) + disp);
    };
    const bool r_ok = rip_target(ml::kRvaIsResidentLoadsR + 3, ml::kRvaIsResidentLoadsRNext) == ml::kRvaResourceManager;
    const bool j_ok = rip_target(ml::kRvaJsonConfigFindRegistryLoad + 3, ml::kRvaJsonConfigFindRegistryLoad + 7) ==
                      ml::kRvaJsonRegistry;
    std::printf("%s  d2c resource manager global = rva 0x%X\n", r_ok ? "ok  " : "FAIL", ml::kRvaResourceManager);
    std::printf("%s  d2c JsonConfig registry global = rva 0x%X\n", j_ok ? "ok  " : "FAIL", ml::kRvaJsonRegistry);
    ok = ok && r_ok && j_ok;

    // The file holds the unrelocated address, at the preferred image base.
    std::uint64_t slot = 0;
    const bool    slot_ok = exe.read(ml::kRvaWorldLevelRequestSlot, reinterpret_cast<std::uint8_t*>(&slot), 8) &&
                         slot == 0x140000000ull + ml::kRvaLevelRequestTarget;
    std::printf("%s  d2c world vtable slot rva 0x%X = sub_1404EAC60\n", slot_ok ? "ok  " : "FAIL", ml::kRvaWorldLevelRequestSlot);
    ok = ok && slot_ok;
    for (const ml::OriginSite& site : ml::kOriginSites) {
        std::uint8_t call[6]{};
        std::int32_t operand = 0;
        const bool   read = exe.read(site.return_rva - 6, call, 6);
        std::memcpy(&operand, call + 2, 4);
        const bool direct = read && call[1] == 0xE8 &&
                            static_cast<std::int64_t>(site.return_rva) + operand == ml::kRvaLevelRequestTarget;
        const bool virtual_call = read && call[0] == 0xFF && call[1] == 0x90 &&
                                  operand == static_cast<std::int32_t>(ml::kWorldLevelRequestSlot);
        std::printf("%s  d2c origin site rva 0x%X: %s\n", direct || virtual_call ? "ok  " : "FAIL", site.return_rva,
                    direct ? "call sub_1404EAC60" : virtual_call ? "call [rax+338h]" : "not a call into the funnel");
        ok = ok && (direct || virtual_call);
    }
    return ok;
}
