#include "host_redirect_test.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <new>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <echo/distribution/kfclvl_format.hpp>

#include "level_session.hpp"
#include "map_manifest.hpp"
#include "redirect_index.hpp"

// The one replaceable operator new of maploader_host_test: counts every allocation so the hot path
// can be shown to make none.
namespace {
std::atomic<std::size_t> g_allocations{0};
}

void* operator new(std::size_t size) {
    g_allocations.fetch_add(1, std::memory_order_relaxed);
    if (void* p = std::malloc(size == 0 ? 1 : size)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

std::size_t host_allocation_count() noexcept { return g_allocations.load(); }

namespace {

namespace f2 = echo::kfclvl::format2;
namespace ml = echo::maploader;
using ml::hash16;
using u64 = std::uint64_t;

RedirectTally g_tally;

void expect(bool ok, const std::string& what) {
    ++g_tally.checks;
    if (!ok) {
        ++g_tally.failures;
        std::printf("\n  FAIL: %s", what.c_str());
    }
}

const std::filesystem::path kRepo = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();

// Two stock types from corpus_type_names.inc, sorted T1 < T2.
constexpr u64 T1 = 0x012B9CC38A29755Aull;   // CR15NetGhostLODCRWin10
constexpr u64 T2 = 0x04E7C2E6A7EBD80Eull;   // CSoundCRWin10
constexpr u64 kNotAType = 0x1111111111111111ull;
constexpr u64 S1 = 0x5000000000000001ull, S2 = 0x5000000000000002ull;   // stock names
constexpr u64 A1 = 0xA000000000000001ull, A2 = 0xA000000000000002ull;   // their aliases
constexpr u64 kPlainAdd = 0x1000000000000001ull;
constexpr u64 kRulesKey = 0x12220D7A60D8F9C3ull;   // mp_arena_rules
constexpr u64 kRulesAlias = 0x1000000000000002ull;
constexpr u64 kAddPackage = 0xADD0000000000001ull;
constexpr u64 kMapLevel = 0xC0FFEE0000000001ull;

constexpr u64 kRoot = 0x0000000000000100ull;
constexpr u64 kGlobalMp = echo::kfclvl::kParentLevelHash;
constexpr u64 kCombat = 0x0000000000000300ull;

struct Row {
    u64 type, name;
};
struct Override {
    u64 type, name, alias;
};

struct Spec {
    std::string                        name = "p1a_map";
    u64                                level = kMapLevel;
    u64                                parent_hash = kGlobalMp;
    bool                               replaces_stock = false;
    u64                                clone_source = 0;
    std::vector<Row>                   adds{{T1, kPlainAdd}, {T1, kRulesAlias}, {T1, A1}, {T1, A2}, {T2, A1}};
    std::vector<Override>              overrides{{T1, S1, A1}, {T1, S2, A2}, {T2, S1, A1}};
    std::vector<std::pair<u64, u64>>   config{{kRulesKey, kRulesAlias}};
    std::map<std::string, std::string> raw;    // key -> raw JSON value replacing the built one
    std::set<std::string>              omit;
};

std::string quoted(const std::string& s) { return "\"" + s + "\""; }

std::string manifest_json(const Spec& s) {
    std::vector<Row> rows = s.adds;
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
        return a.type < b.type || (a.type == b.type && a.name < b.name);
    });
    std::string adds = "{\"package\":" + quoted(hash16(kAddPackage)) + ",\"parts\":1,\"rows\":[";
    for (std::size_t i = 0; i < rows.size(); ++i) {
        adds += (i ? "," : "") + std::string("{\"type\":") + quoted(hash16(rows[i].type)) + ",\"name\":" +
                quoted(hash16(rows[i].name)) + ",\"size\":4,\"sha256\":" + quoted(std::string(64, 'a')) + "}";
    }
    adds += "]}";
    std::string overrides = "[";
    for (std::size_t i = 0; i < s.overrides.size(); ++i) {
        const Override& o = s.overrides[i];
        overrides += (i ? "," : "") + std::string("{\"type\":") + quoted(hash16(o.type)) + ",\"name\":" +
                     quoted(hash16(o.name)) + ",\"alias\":" + quoted(hash16(o.alias)) + "}";
    }
    overrides += "]";
    std::string config = "[";
    for (std::size_t i = 0; i < s.config.size(); ++i) {
        config += (i ? "," : "") + std::string("{\"key\":") + quoted(hash16(s.config[i].first)) + ",\"alias\":" +
                  quoted(hash16(s.config[i].second)) + "}";
    }
    config += "]";
    const std::string dir(echo::kfclvl::kOverlayPlatformDir);
    const std::string members = "[{\"path\":" + quoted(dir + "manifests/" + hash16(kAddPackage)) +
                                ",\"size\":4,\"sha256\":" + quoted(std::string(64, 'b')) + "},{\"path\":" +
                                quoted(dir + "packages/" + hash16(kAddPackage) + "_0") +
                                ",\"size\":4,\"sha256\":" + quoted(std::string(64, 'c')) + "}]";
    std::map<std::string, std::string> value{
        {"format", "2"},
        {"name", quoted(s.name)},
        {"level_hash", quoted(hash16(s.level))},
        {"parent", quoted("r14_glb_global_mp")},
        {"parent_hash", quoted(hash16(s.parent_hash))},
        {"gametypes", "[\"echo_arena\"]"},
        {"author", "\"\""},
        {"version", "\"1\""},
        {"loader_min", "2"},
        {"loader_max", "2"},
        {"replaces_stock", s.replaces_stock ? "true" : "false"},
        {"clone_source_hash", quoted(hash16(s.clone_source))},
        {"adds", adds},
        {"overrides", overrides},
        {"config_redirects", config},
        {"scripts", "[]"},
        {"members", members},
        {"thumbnail", "\"\""},
    };
    for (const auto& [key, raw] : s.raw) value[key] = raw;
    std::string out = "{\n";
    bool first = true;
    for (const std::string_view key : f2::kManifestKeys) {
        const std::string k(key);
        if (s.omit.count(k) || !value.count(k)) continue;
        out += (first ? "  " : ",\n  ") + quoted(k) + ": " + value[k];
        first = false;
    }
    return out + "\n}\n";
}

bool parses(const Spec& s, std::string& error) {
    ml::MapManifest m;
    return ml::parse_map_manifest(manifest_json(s), m, error);
}

void expect_refused(const Spec& s, std::string_view needle, const std::string& what) {
    std::string error;
    const bool ok = parses(s, error);
    expect(!ok && error.find(needle) != std::string::npos,
           "refuses " + what + " (error: \"" + error + "\", wanted \"" + std::string(needle) + "\")");
}

void test_valid_manifest() {
    Spec s;
    s.clone_source = kCombat;
    ml::MapManifest m;
    std::string     error;
    const bool      ok = ml::parse_map_manifest(manifest_json(s), m, error);
    expect(ok, "a valid format-2 manifest parses (" + error + ")");
    expect(m.parent_hash == kGlobalMp && !m.replaces_stock && m.clone_source_hash == kCombat,
           "parent_hash, replaces_stock and clone_source_hash are read");
    expect(m.adds && m.adds->rows.size() == 5 && m.adds->hash == kAddPackage, "adds package read");
    const std::vector<f2::OverrideEntry> want{{T1, S1, A1}, {T1, S2, A2}, {T2, S1, A1}};
    expect(m.override_entries == want, "override entries read in order");
    expect(m.config_redirects == std::vector<f2::ConfigRedirect>{{kRulesKey, kRulesAlias}}, "config redirects read");

    Spec plain;
    plain.overrides.clear();
    plain.config.clear();
    expect(parses(plain, error), "a map with no overrides and no config redirects parses (" + error + ")");

    Spec limits;
    limits.raw["engine_limits"] = "{\"thread_scratch_mb\": 8, \"bogus\": 1}";
    ml::MapManifest lm;
    expect(ml::parse_map_manifest(manifest_json(limits), lm, error) && lm.engine_limits.thread_scratch_mb == 8 &&
               lm.engine_limits_notes.size() == 1,
           "engine_limits stays optional, last and advisory");
}

// T4b (NEVR 3.4): a later format's top-level key after every known one is skipped and named. One placed
// among the known keys, or a known key out of order, is still refused.
void test_unknown_trailing_keys() {
    const std::string base = manifest_json(Spec{});
    const std::size_t close = base.rfind("\n}");
    const auto parse = [](const std::string& json, ml::MapManifest& m, std::string& error) {
        return ml::parse_map_manifest(json, m, error);
    };
    ml::MapManifest m;
    std::string     error;
    const std::string trailing = base.substr(0, close) + ",\n  \"map_id\": \"pub.x\",\n  \"game_data\": {}" + base.substr(close);
    expect(parse(trailing, m, error) && m.unknown_keys == std::vector<std::string>{"map_id", "game_data"},
           "unknown keys after the known ones load and are named: " + error);
    expect(parse(base, m, error) && m.unknown_keys.empty(), "a current manifest has no unknown keys");

    std::string between = base;
    between.insert(between.find("\"name\""), "\"map_id\": \"pub.x\",\n  ");
    expect(!parse(between, m, error) && error.find("follows the unknown key \"map_id\"") != std::string::npos,
           "an unknown key among the known keys is refused: " + error);

    std::string swapped = base;
    const std::size_t author = swapped.find("\"author\": \"\",\n  ");
    swapped.erase(author, std::string_view("\"author\": \"\",\n  ").size());
    swapped.insert(swapped.find("\"loader_min\""), "\"author\": \"\",\n  ");
    expect(!parse(swapped, m, error) && error.find("out of order") != std::string::npos,
           "a known key out of order is refused: " + error);

    std::string twice = base.substr(0, close) + ",\n  \"author\": \"\"" + base.substr(close);
    expect(!parse(twice, m, error) && error.find("out of order or listed twice") != std::string::npos,
           "a known key listed twice is refused: " + error);
    // engine_limits may sit anywhere among the known keys (the first LX exporter put it after loader_max), but only once.
    const std::string limits_twice = base.substr(0, close) + ",\n  \"engine_limits\": {},\n  \"engine_limits\": {}" + base.substr(close);
    expect(!parse(limits_twice, m, error) && error.find("\"engine_limits\" is out of order or listed twice") != std::string::npos,
           "engine_limits listed twice is refused: " + error);
}

void test_wrong_format() {
    Spec one;
    one.raw["format"] = "1";
    const std::string json = manifest_json(one);
    const auto refusal = ml::wrong_format_refusal("old_arena.kfclvl", json);
    expect(refusal && *refusal ==
                          "old_arena.kfclvl was made by an older editor (format 1). Open its project in EchoConstruct "
                          "and export it again; this game's map loader reads format 2 only.",
           "format 1 gets the exact section 10.2 sentence");
    expect_refused(one, "format 1 is not the format this loader reads (2)", "format 1 in the parser too");

    Spec three;
    three.raw["format"] = "3";
    const auto newer = ml::wrong_format_refusal("new.kfclvl", manifest_json(three));
    expect(newer && *newer == "new.kfclvl was made by a newer editor (format 3). Update EchoMapLoader.dll; this one "
                              "reads format 2 only.",
           "format 3 asks for a newer loader");
    expect(!ml::wrong_format_refusal("ok.kfclvl", manifest_json(Spec{})), "format 2 is not refused");
    expect(!ml::wrong_format_refusal("junk.kfclvl", "not json"), "unreadable text is left to the parser");

    // One bad file does not change how the next one reads.
    std::string error;
    expect(!parses(one, error) && parses(Spec{}, error), "a good map still parses after a refused one");
}

void test_refusals() {
    Spec s;
    s.omit.insert("clone_source_hash");
    expect_refused(s, "\"clone_source_hash\" is missing", "a missing required key");

    s = Spec{};
    s.raw["adds"] = "null";
    expect_refused(s, "\"adds\" is missing or has the wrong type", "adds null");

    s = Spec{};
    s.raw["overrides"] = "null";
    expect_refused(s, "\"overrides\" is missing or has the wrong type", "overrides null");
    s.raw["overrides"] = "{}";
    expect_refused(s, "\"overrides\" is missing or has the wrong type", "overrides as an object");

    s = Spec{};
    s.overrides = {{T1, S2, A2}, {T1, S1, A1}, {T2, S1, A1}};
    expect_refused(s, "is out of (type, name) order", "unsorted overrides");
    s.overrides = {{T1, S1, A1}, {T2, S1, A1}, {T1, S2, A2}};
    expect_refused(s, "is out of (type, name) order", "overrides unsorted by type");
    s.overrides = {{T1, S1, A1}, {T1, S1, A1}};
    expect_refused(s, "is listed twice", "a duplicate override");

    s = Spec{};
    s.overrides = {{T1, S1, 0}};
    expect_refused(s, "has no alias of its own", "alias 0");
    s.overrides = {{T1, S1, S1}};
    s.adds.push_back({T1, S1});
    expect_refused(s, "has no alias of its own", "alias == name");

    s = Spec{};
    s.overrides.push_back({T2, S2, A2});
    expect_refused(s, "names alias a000000000000002, which is not an adds row", "(type, alias) missing from adds");

    s = Spec{};
    s.adds.push_back({T1, S1});
    expect_refused(s, "is also an adds row", "(type, name) also an adds row");

    s = Spec{};
    s.adds.push_back({T2, A2});
    s.overrides = {{T1, S1, A1}, {T1, S2, A2}, {T2, S1, A2}};
    expect_refused(s, "name 5000000000000001 has two aliases", "one name with two aliases");

    s = Spec{};
    s.overrides = {{T1, S1, A1}, {T1, S2, A1}};
    expect_refused(s, "alias a000000000000001 answers for two names", "one alias for two names");

    for (const u64 texture : {f2::kTypeRawTexturePackfile, f2::kTypeRawTexturePackfileCache}) {
        s = Spec{};
        s.adds.push_back({texture, A1});
        s.overrides = {{texture, S1, A1}};
        expect_refused(s, "is a texture packfile", "texture packfile type " + hash16(texture));
    }
    s = Spec{};
    s.adds.push_back({kNotAType, A1});
    s.overrides = {{kNotAType, S1, A1}};
    expect_refused(s, "has a type that is not a stock type", "a type missing from corpus_type_names.inc");

    // A rebaked stock level's export: its probe, light UV and mesh list GPU halves keep the level's name
    // and share one alias (mpl_arena_a, 2026-11-15). These types have no name in corpus_type_names.inc.
    constexpr u64 kProbeGpu = 0x5004F0B9F6645271ull, kStaticInstanceGpu = 0xDD3FF9850E4EED35ull,
                  kMeshListGpu = 0xE642BFB1ABCF76DFull;
    s = Spec{};
    s.adds.insert(s.adds.end(), {{kProbeGpu, A1}, {kStaticInstanceGpu, A1}, {kMeshListGpu, A1}});
    s.overrides.insert(s.overrides.end(), {{kProbeGpu, S1, A1}, {kStaticInstanceGpu, S1, A1}, {kMeshListGpu, S1, A1}});
    std::string gpu_error;
    expect(parses(s, gpu_error), "stock GPU-half overrides parse (" + gpu_error + ")");
    for (const u64 gpu : {0x0BE45C22FA8C2D3Full, 0x1173FB0C062915D3ull, 0x43DDBD692282A6A7ull, 0x7B9A4C9FD03F37EBull,
                          0x8B1B28EE9B70EF03ull, 0xBEAC1969CB7B8861ull, 0xE7A8AB5CEAEF49CBull}) {
        s = Spec{};
        s.adds.push_back({gpu, A1});
        s.overrides.push_back({gpu, S1, A1});
        gpu_error.clear();
        expect(parses(s, gpu_error), "GPU half " + hash16(gpu) + " override parses (" + gpu_error + ")");
    }

    s = Spec{};
    std::string many = "[";
    for (std::size_t i = 0; i <= f2::kMaxOverrides; ++i) many += i ? ",{}" : "{}";
    s.raw["overrides"] = many + "]";
    expect_refused(s, "1048577 entries, more than 1048576", "more than kMaxOverrides overrides");

    s = Spec{};
    s.config = {{1, kRulesAlias}, {2, kRulesAlias}, {3, kRulesAlias}, {4, kRulesAlias}, {5, kRulesAlias}};
    expect_refused(s, "config_redirects: 5 entries, more than 4", "five config redirects");
    s.config = {{1, kRulesAlias}, {2, kRulesAlias}, {3, kRulesAlias}, {4, kRulesAlias}};
    std::string error;
    expect(parses(s, error), "four config redirects parse (" + error + ")");
    s.config = {{kRulesAlias, kRulesAlias}};
    expect_refused(s, "redirects to itself", "config alias == key");
    s.config = {{kRulesKey, 0x7777777777777777ull}};
    expect_refused(s, "names alias 7777777777777777, which is not an adds row", "config alias not an adds name");
    s.config = {{kRulesKey, kRulesAlias}, {kRulesKey, kPlainAdd}};
    expect_refused(s, "is listed twice", "a config key redirected twice");
    s = Spec{};
    s.raw["config_redirects"] = "null";
    expect_refused(s, "\"config_redirects\" is missing or has the wrong type", "config_redirects null");

    s = Spec{};
    s.raw["adds"] = "{\"package\":\"" + hash16(kAddPackage) + "\",\"parts\":1,\"rows\":[{\"type\":\"" + hash16(T2) +
                    "\",\"name\":\"" + hash16(A1) + "\",\"size\":4,\"sha256\":\"" + std::string(64, 'a') +
                    "\"},{\"type\":\"" + hash16(T1) + "\",\"name\":\"" + hash16(A1) + "\",\"size\":4,\"sha256\":\"" +
                    std::string(64, 'a') + "\"}]}";
    s.overrides.clear();
    s.config.clear();
    expect_refused(s, "adds: rows are not sorted", "unsorted adds rows");

    s = Spec{};
    s.raw["loader_min"] = "1";
    s.raw["loader_max"] = "1";
    expect_refused(s, "needs loader API 1..1; this loader is 3", "a format-1 loader range");

    s = Spec{};
    s.raw["replaces_stock"] = "\"false\"";
    expect_refused(s, "\"replaces_stock\" is missing or has the wrong type", "replaces_stock as a string");
}

void test_stock_levels() {
    const std::array<ml::StockLevel, 3> stock{{
        {kRoot, "root", ml::StockRole::Session, ml::Scope::Process, 0, {}},
        {kGlobalMp, "r14_glb_global_mp", ml::StockRole::Session, ml::Scope::Process, kRoot, {}},
        {kCombat, "combat", ml::StockRole::Play, ml::Scope::Play, kGlobalMp, {}},
    }};
    const auto check = [&](const Spec& s, std::string& error) {
        ml::MapManifest m;
        if (!ml::parse_map_manifest(manifest_json(s), m, error)) return false;
        return ml::check_stock_levels(m, stock, error);
    };
    std::string error;
    Spec        s;
    expect(check(s, error), "a custom map under a stock parent passes (" + error + ")");
    s.replaces_stock = true;
    expect(!check(s, error) && error.find("is not a stock level") != std::string::npos,
           "replaces_stock true on a custom level is refused");
    s = Spec{};
    s.level = kCombat;
    expect(!check(s, error) && error.find("\"replaces_stock\" is false") != std::string::npos,
           "a stock level name without replaces_stock is refused");
    s.replaces_stock = true;
    expect(check(s, error), "a stock level with replaces_stock passes (" + error + ")");
    s = Spec{};
    s.parent_hash = 0x999;
    expect(!check(s, error) && error.find("\"parent_hash\" 0000000000000999 is not a stock level") != std::string::npos,
           "a parent that is not a stock level is refused");
    s.parent_hash = 0;
    expect(!check(s, error), "a custom map with no parent is refused");
    s.level = kRoot;
    s.replaces_stock = true;
    expect(check(s, error), "the root's replacement has no parent (" + error + ")");
    s = Spec{};
    s.level = kGlobalMp;
    s.replaces_stock = true;
    s.parent_hash = 0;
    expect(!check(s, error), "only the root's replacement may have no parent");
    s = Spec{};
    s.clone_source = kCombat;
    expect(check(s, error), "a stock clone source passes (" + error + ")");
    s.clone_source = 0x999;
    expect(!check(s, error) && error.find("\"clone_source_hash\" 0000000000000999") != std::string::npos,
           "a clone source that is not a stock level is refused");
}

std::vector<std::vector<std::string>> read_tsv(const std::filesystem::path& path) {
    std::vector<std::vector<std::string>> rows;
    std::ifstream in(path);
    std::string   line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        std::vector<std::string> cells;
        std::size_t              start = 0;
        for (;;) {
            const std::size_t tab = line.find('\t', start);
            cells.push_back(line.substr(start, tab - start));
            if (tab == std::string::npos) break;
            start = tab + 1;
        }
        rows.push_back(std::move(cells));
    }
    return rows;
}

void test_pick() {
    const auto rows = read_tsv(kRepo / "loader/test/fixtures/pick_order.tsv");
    expect(rows.size() >= 9, "pick_order.tsv read");
    for (std::size_t r = 1; r < rows.size(); ++r) {
        const std::string&       winner = rows[r][0];
        std::vector<std::string> files(rows[r].begin() + 1, rows[r].end());
        files.push_back("other_level.kfclvl");
        for (int pass = 0; pass < 2; ++pass) {
            if (pass == 1) std::reverse(files.begin(), files.end());
            std::vector<ml::PickCandidate> candidates;
            for (const std::string& f : files) candidates.push_back({f, f == "other_level.kfclvl" ? 2u : 1u});
            const std::vector<ml::ShadowedMap> shadowed = ml::pick_one_per_level(candidates);
            bool ok = shadowed.size() == files.size() - 2;
            for (const ml::ShadowedMap& sm : shadowed) {
                ok = ok && files[sm.winner] == winner && files[sm.loser] != winner &&
                     candidates[sm.loser].level_hash == 1;
            }
            expect(ok, "pick_order.tsv row " + std::to_string(r) + " picks " + winner + (pass ? " (reversed)" : ""));
        }
    }
    expect(ml::shadowed_line("mpl_arena_a", "a.kfclvl", "b.kfclvl") ==
               "loader.map.shadowed level=mpl_arena_a using a.kfclvl over b.kfclvl",
           "the shadowed warning names both files");
    const std::vector<ml::PickCandidate> none;
    expect(ml::pick_one_per_level(none).empty(), "no maps, nothing shadowed");
}

// A stand-in for FA1FE0 that records what it was called with.
struct LookupArgs {
    void* rm;
    u64   type, name, a4, a5;
    void* a6;
    u64   a7;
    void* a8;
    bool operator==(const LookupArgs&) const = default;
};
LookupArgs g_seen{};
std::uint32_t __fastcall recording_lookup(void* rm, u64 type, u64 name, u64 a4, u64 a5, void* a6, u64 a7, void* a8) {
    g_seen = {rm, type, name, a4, a5, a6, a7, a8};
    return 0x5EEDu;
}
__declspec(noinline) std::uint32_t __fastcall counting_lookup(void*, u64, u64 name, u64, u64, void*, u64, void*) {
    return static_cast<std::uint32_t>(name);
}

ml::OverrideRow row(u64 type, u64 name, u64 alias) { return {type, name, alias, {}}; }

std::vector<std::string> g_log;
const ml::LogSink        kLog = [](std::string_view line) { g_log.emplace_back(line); };
bool logged(std::string_view text) {
    return std::any_of(g_log.begin(), g_log.end(), [&](const std::string& l) { return l == text; });
}

void test_tables() {
    ml::MapRedirects play(0, {row(T1, S1, A1), row(T1, S2, A2), row(T2, S1, A1)}, {{kRulesKey, kRulesAlias}});
    ml::MapRedirects* one[] = {&play};
    g_log.clear();
    const auto t = ml::LiveTable::build(one, kLog);
    expect(!play.any_served(), "nothing served before a lookup");
    expect(t->redirect(T1, S2) == A2, "hit returns the alias");
    expect(play.served(1).load() == 1 && play.served(0).load() == 0 && play.served(2).load() == 0,
           "a hit marks only its own row served");
    expect(t->redirect(T1, S1) == A1 && t->redirect(T2, S1) == A1, "both type rows of one name redirect");
    expect(play.served(0).load() == 1 && play.served(2).load() == 1, "each type row has its own served byte");
    expect(t->redirect(T2, S2) == 0 && t->redirect(T1, A1) == 0 && t->redirect(0, 0) == 0, "misses return 0");
    expect(play.any_served() && play.clear_if_served(1) && !play.clear_if_served(1) && play.served(1).load() == 0,
           "clear_if_served clears once");
    expect(t->config_alias(kRulesKey) == kRulesAlias && t->config_alias(kRulesAlias) == 0, "config alias hit and miss");
    expect(t->max_probe() >= 1 && g_log.empty(), "no overlap, nothing logged");

    // Precedence: first writer of a key wins; the loser keeps its other rows.
    ml::MapRedirects a(3, {row(T1, S1, A1)}, {});
    ml::MapRedirects b(7, {row(T1, S1, A2), row(T2, S2, A2)}, {{kRulesKey, 0x42}});
    ml::MapRedirects* ab[] = {&a, &b};
    ml::MapRedirects* ba[] = {&b, &a};
    g_log.clear();
    const auto tab = ml::LiveTable::build(ab, kLog);
    expect(tab->redirect(T1, S1) == A1 && tab->redirect(T2, S2) == A2, "the first map wins an overlap; others stay");
    expect(b.served(0).load() == 0, "the losing row is never marked served");
    expect(logged("loader.live.overlap " + hash16(T1) + ":" + hash16(S1) + " #3 over #7") && g_log.size() == 1,
           "the overlap is logged once, winner over loser");
    const auto tba = ml::LiveTable::build(ba, kLog);
    expect(tba->redirect(T1, S1) == A2, "reversed precedence, reversed winner");

    // Config swaps: at most four live; the map that would add a fifth is left out whole.
    std::vector<std::unique_ptr<ml::MapRedirects>> owners;
    std::vector<ml::MapRedirects*>                 five;
    for (u64 k = 1; k <= 5; ++k) {
        owners.push_back(std::make_unique<ml::MapRedirects>(k, std::vector{row(T1, 0x7000 + k, 0x8000 + k)},
                                                            std::vector<ml::ConfigSwap>{{k, 0x900 + k}}));
        five.push_back(owners.back().get());
    }
    g_log.clear();
    const auto t5 = ml::LiveTable::build(five, kLog);
    expect(t5->config_alias(4) == 0x904 && t5->config_alias(5) == 0, "the fifth config redirect is not live");
    expect(t5->redirect(T1, 0x7004) == 0x8004 && t5->redirect(T1, 0x7005) == 0, "and neither are its rows");
    expect(logged("loader.live.refused #5 reason=swaps (max probe 32, max config redirects 4)"),
           "the refusal is logged");
    ml::MapRedirects  dup(9, {}, {{1, 0x999}});
    ml::MapRedirects* dup_after[] = {five[0], &dup};
    g_log.clear();
    const auto tdup = ml::LiveTable::build(dup_after, kLog);
    expect(tdup->config_alias(1) == 0x901 && logged("loader.live.overlap config:" + hash16(1) + " #1 over #9"),
           "a config key's first writer wins, logged");
    expect(tdup->redirect(0, 0) == 0, "a map with swaps and no rows still builds");

    // A map whose rows would need more than kMaxLiveProbe probes is left out; the table is as before it.
    const std::size_t total = 1 + 40;
    const u64         mask = ml::slot_count(total) - 1;
    std::vector<ml::OverrideRow> clustered;
    for (u64 n = 1; clustered.size() < 40; ++n) {
        if ((ml::slot_hash(T2, n) & mask) == 5) clustered.push_back(row(T2, n, 0xB0000 + n));
    }
    ml::MapRedirects  first(0, {row(T1, S1, A1)}, {});
    ml::MapRedirects  crowd(1, clustered, {});
    ml::MapRedirects* fc[] = {&first, &crowd};
    g_log.clear();
    const auto tfc = ml::LiveTable::build(fc, kLog);
    expect(tfc->redirect(T1, S1) == A1 && tfc->redirect(T2, clustered[0].name) == 0 &&
               tfc->redirect(T2, clustered[31].name) == 0,
           "a map past the probe limit is left out whole");
    expect(tfc->max_probe() <= ml::kMaxLiveProbe && logged("loader.live.refused #1 reason=probe (max probe 32, max config redirects 4)"),
           "max_probe stays within the limit and the refusal is logged");
    std::vector<ml::OverrideRow> fits(clustered.begin(), clustered.begin() + 32);
    ml::MapRedirects  crowd32(1, fits, {});
    ml::MapRedirects* c32[] = {&crowd32};
    const auto t32 = ml::LiveTable::build(c32, kLog);
    expect(t32->redirect(T2, fits[31].name) == fits[31].alias, "32 probes are still allowed");

    // Realistic keys: 1e5 rows keep the probe short.
    std::vector<ml::OverrideRow> big;
    u64                          x = 0x243F6A8885A308D3ull;
    const auto next = [&x] {
        x += 0x9E3779B97F4A7C15ull;
        u64 z = x;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    };
    for (int i = 0; i < 100000; ++i) big.push_back(row(i % 3 ? T1 : T2, next(), next() | 1));
    ml::MapRedirects  bigmap(0, big, {});
    ml::MapRedirects* bm[] = {&bigmap};
    const auto tbig = ml::LiveTable::build(bm, kLog);
    bool all = true;
    for (const ml::OverrideRow& r : big) all = all && tbig->redirect(r.type, r.name) == r.alias;
    expect(all, "every one of 1e5 rows redirects");
    std::printf("[1e5 rows: max_probe %u] ", tbig->max_probe());
    expect(tbig->max_probe() <= 8, "max_probe on 1e5 rows is <= 8 (got " + std::to_string(tbig->max_probe()) + ")");

    // Overlaps among many keys: the duplicate check must hold while Robin Hood insertion reorders slots.
    std::vector<ml::OverrideRow> left, right;
    for (int i = 0; i < 3000; ++i) {
        const u64 name = next();
        left.push_back(row(T1, name, 0xAAA0000000000000ull | (name >> 16)));
        if (i % 10 == 0) right.push_back(row(T1, name, 0xBBB0000000000000ull | (name >> 16)));
        right.push_back(row(T2, next(), next() | 1));
    }
    ml::MapRedirects  lm(1, left, {});
    ml::MapRedirects  rm_(2, right, {});
    ml::MapRedirects* lr[] = {&lm, &rm_};
    g_log.clear();
    const auto tlr = ml::LiveTable::build(lr, kLog);
    bool left_wins = true;
    for (const ml::OverrideRow& r : left) left_wins = left_wins && tlr->redirect(r.type, r.name) == r.alias;
    bool right_kept = true;
    for (const ml::OverrideRow& r : right) {
        if (r.type == T2) right_kept = right_kept && tlr->redirect(r.type, r.name) == r.alias;
    }
    expect(left_wins && right_kept && g_log.size() == 2 && g_log[1].find("299 more names") != std::string::npos,
           "300 overlaps of 6300 rows: one named, the rest counted, the first map wins");

    // kMaxOverrides random rows fit under the probe limit.
    std::vector<ml::OverrideRow> most;
    most.reserve(f2::kMaxOverrides);
    for (std::size_t i = 0; i < f2::kMaxOverrides; ++i) most.push_back(row(i % 2 ? T1 : T2, next(), next() | 1));
    ml::MapRedirects  mostmap(0, std::move(most), {});
    ml::MapRedirects* mm[] = {&mostmap};
    g_log.clear();
    const auto tmost = ml::LiveTable::build(mm, kLog);
    bool most_ok = g_log.empty();
    for (const ml::OverrideRow& r : mostmap.rows()) most_ok = most_ok && tmost->redirect(r.type, r.name) == r.alias;
    std::printf("[2^20 rows: max_probe %u] ", tmost->max_probe());
    expect(most_ok && tmost->max_probe() <= 16, "2^20 rows all redirect, max_probe well under the limit");

    // redirected_lookup: every argument but name reaches the original untouched.
    std::atomic<const ml::LiveTable*> live{nullptr};
    int        rm = 0, a6 = 0, a8 = 0;
    const LookupArgs in{&rm, T1, S2, 0x1111, 0x2222, &a6, 0x3333, &a8};
    const auto call = [&](u64 type, u64 name) {
        return ml::redirected_lookup(live, recording_lookup, in.rm, type, name, in.a4, in.a5, in.a6, in.a7, in.a8);
    };
    expect(call(T1, S2) == 0x5EEDu && g_seen == in, "no live table: the original sees identical arguments");
    live.store(t.get());
    LookupArgs want = in;
    want.name = A2;
    expect(call(T1, S2) == 0x5EEDu && g_seen == want, "hit: only name changes");
    want.type = T2;
    want.name = S2;
    expect(call(T2, S2) == 0x5EEDu && g_seen == want, "miss: identical arguments");
}

double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

void test_zero_alloc_and_speed() {
    std::vector<ml::OverrideRow> rows;
    for (u64 i = 1; i <= 100000; ++i) rows.push_back(row(T1, i * 0x9E3779B97F4A7C15ull, i));
    ml::MapRedirects  map(0, rows, {});
    ml::MapRedirects* one[] = {&map};
    const auto        table = ml::LiveTable::build(one, nullptr);
    std::atomic<const ml::LiveTable*> live{nullptr};

    constexpr int kCalls = 1000000;
    std::array<u64, 1024> hit_names{}, miss_names{};
    for (std::size_t i = 0; i < hit_names.size(); ++i) {
        hit_names[i] = rows[i * 97].name;
        miss_names[i] = rows[i * 97].name ^ 0x5A5A;
    }
    volatile std::uint32_t sink = 0;
    const auto run = [&](const std::array<u64, 1024>& names) {
        std::uint32_t acc = 0;
        const auto    start = std::chrono::steady_clock::now();
        for (int i = 0; i < kCalls; ++i) {
            acc += ml::redirected_lookup(live, counting_lookup, nullptr, T1, names[i & 1023], 0, 0, nullptr, 0, nullptr);
        }
        const auto stop = std::chrono::steady_clock::now();
        sink = sink + acc;
        return std::chrono::duration<double, std::nano>(stop - start).count() / kCalls;
    };
    const auto measure = [&](const std::array<u64, 1024>& names, const char* label) {
        std::vector<double> runs;
        runs.reserve(5);
        const std::size_t   before = g_allocations.load();
        for (int r = 0; r < 5; ++r) runs.push_back(run(names));
        const std::size_t allocated = g_allocations.load() - before;
        expect(allocated == 0, std::string(label) + ": 5e6 calls allocate nothing (got " + std::to_string(allocated) + ")");
        const double ns = median(runs);
        std::printf("[%s %.2f ns] ", label, ns);
        return ns;
    };
    const double null_ns = measure(hit_names, "null");
    live.store(table.get());
    const double miss_ns = measure(miss_names, "miss");
    const double hit_ns = measure(hit_names, "hit");
    expect(map.any_served(), "the hit bench marked rows served");
#ifdef NDEBUG
    expect(null_ns <= 10.0, "no live map: <= 10 ns per call");
    expect(hit_ns <= 60.0, "hit: <= 60 ns per call");
    expect(miss_ns <= 60.0, "miss: <= 60 ns per call");
#else
    (void)null_ns, (void)miss_ns, (void)hit_ns;
#endif
}

}  // namespace

RedirectTally test_d2c_redirect() {
    g_tally = {};
    test_valid_manifest();
    test_wrong_format();
    test_unknown_trailing_keys();
    test_refusals();
    test_stock_levels();
    test_pick();
    test_tables();
    test_zero_alloc_and_speed();
    return g_tally;
}
