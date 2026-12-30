// The Quest .nevrmap (CDN_DESIGN 10.4 E4) over synthetic Quest and PC stock: each ledger row's route, the stand-in,
// the recipe hand-off to the E1 writer, the PC list check, and the written package. Must-fails (tests/cdn/e4.cmake):
// --mutant quest-nevrmap-ships-pc-stock, quest-nevrmap-trusts-derived, quest-nevrmap-ships-referenced,
// quest-nevrmap-ships-stock-script, quest-nevrmap-drops-level-notes.
#include <echo/quest/quest_nevrmap_writer.hpp>
#include <echo/distribution/nevrres_writer.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/work_counters.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <miniz.h>
#include <yyjson.h>

#include "../scratch_guard.hpp"

namespace {

using namespace echo;
namespace fs = std::filesystem;
namespace nm = echo::nevrmap;

int g_failures = 0;

void check(bool ok, std::string_view what) {
    std::printf("%s %.*s\n", ok ? "PASS" : "FAIL", static_cast<int>(what.size()), what.data());
    if (!ok) ++g_failures;
}

u64 hash_of(std::string_view s) { return static_cast<u64>(rad_hash(s)); }

std::string hex16(u64 v) {
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(v));
    return text;
}

std::vector<u8> bytes_of(std::size_t n, u32 seed) {
    std::vector<u8> out(n);
    u32             x = seed;
    for (std::size_t i = 0; i < n; ++i) out[i] = static_cast<u8>((x = x * 1103515245u + 12345u) >> 16);
    return out;
}

class FakeStock final : public nm::StockFacts {
public:
    std::map<std::pair<u64, u64>, std::vector<u8>> rows;
    std::map<u64, u64>                             levels;
    std::vector<u8>                                planted;   // a block of this stock: find_stock_block reports `planted_of`
    u64                                            planted_of = 0;

    bool         contains(u64 type, u64 name) const override { return rows.count({type, name}) != 0; }
    Result<bool> same_bytes(u64 type, u64 name, std::span<const u8> bytes) const override {
        const std::vector<u8>& stock = rows.at({type, name});
        return std::equal(stock.begin(), stock.end(), bytes.begin(), bytes.end());
    }
    bool                      contains_bytes_sha256(const nm::Sha256&) const override { return false; }
    std::span<const u64>      stock_scripts() const override { return {}; }
    std::optional<nm::Sha256> stock_script_sha256(u64) const override { return std::nullopt; }
    std::optional<u64>        stock_parent(u64 level) const override {
        const auto at = levels.find(level);
        return at == levels.end() ? std::nullopt : std::optional(at->second);
    }
    Result<std::vector<u8>> stock_bytes(u64 type, u64 name) const override {
        const auto at = rows.find({type, name});
        if (at == rows.end()) return std::vector<Diagnostic>{{Severity::Blocking, "TEST.NO_STOCK_BYTES", "no stock bytes", {}, std::nullopt}};
        return at->second;
    }
    Result<std::vector<u8>> stock_script_bytes(u64) const override {
        return std::vector<Diagnostic>{{Severity::Blocking, "TEST.NO_STOCK_SCRIPT", "no stock script files", {}, std::nullopt}};
    }
    std::optional<u64> find_stock_block(std::span<const u8> bytes) const override {
        if (planted.empty()) return std::nullopt;
        const auto hit = std::search(bytes.begin(), bytes.end(), planted.begin(), planted.end());
        return hit == bytes.end() ? std::nullopt : std::optional(planted_of);
    }
};

constexpr u64 kMeshWin10 = 0x1A2B3C4D5E6F7081ULL;
constexpr u64 kMeshAndroid = 0x2B3C4D5E6F708192ULL;
constexpr u64 kTextureWin10 = 0x4A4C32C49300B8A0ULL;
constexpr u64 kTextureAndroid = 0xE2EFE7289D5985B8ULL;

struct Fixture {
    FakeStock                   quest, pc;
    std::deque<std::vector<u8>> owned;
    std::vector<nm::StockMark>  marks;
    std::vector<quest::LedgerRow> ledger;
    dist::MapFile               map;
    std::vector<dist::StockScript> quest_scripts;

    std::span<const u8> keep(std::vector<u8> b) { return owned.emplace_back(std::move(b)); }

    // One row of the Quest export and the ledger row it came from.
    void row(u64 win10_type, u64 android_type, std::string_view name, std::span<const u8> bytes, quest::LedgerOutcome outcome,
             std::string cause = {}) {
        const u64 hash = hash_of(name);
        map.resources.push_back({android_type, hash, bytes});
        ledger.push_back({win10_type, hash, {}, outcome, {}, {{android_type, hash}}, std::move(cause)});
    }

    Fixture() {
        quest.levels[hash_of("r14_glb_global_mp_lowspec")] = 0;
        map.name = "e4_map";
        map.parent = "r14_glb_global_mp_lowspec";
        map.gametypes = {"echo_arena"};
        map.version = "1";
    }
};

// own: a converted authored mesh and a 4-byte stub. Referenced: PC stock the Quest stock holds. Dropped: optional PC
// stock Quest lacks. Stood in: a duplicated PC texture Quest has no copy of.
void publishable(Fixture& fx) {
    fx.row(kMeshWin10, kMeshAndroid, "e4_map/mesh", fx.keep(bytes_of(2000, 1)), quest::LedgerOutcome::Converted);
    fx.row(kMeshWin10, kMeshAndroid, "e4_map/stub", fx.keep(std::vector<u8>(4, 0)), quest::LedgerOutcome::Same);

    fx.pc.rows[{kMeshWin10, hash_of("stock_mesh")}] = bytes_of(3000, 2);
    fx.quest.rows[{kMeshAndroid, hash_of("stock_mesh")}] = bytes_of(2600, 3);
    fx.row(kMeshWin10, kMeshAndroid, "stock_mesh", fx.keep(bytes_of(2600, 4)), quest::LedgerOutcome::Converted);

    fx.pc.rows[{kMeshWin10, hash_of("optional_pc_mesh")}] = bytes_of(3000, 5);
    fx.row(kMeshWin10, kMeshAndroid, "optional_pc_mesh", fx.keep(bytes_of(2600, 6)), quest::LedgerOutcome::Converted);

    fx.marks.push_back({kTextureWin10, hash_of("pc_only_texture"), {}, kTextureWin10, hash_of("e4_map/texture_copy")});
    fx.row(kTextureWin10, kTextureAndroid, "e4_map/texture_copy", fx.keep(bytes_of(9000, 7)), quest::LedgerOutcome::Converted);
}

quest::QuestNevrmapRows rows_of(const Fixture& fx) {
    quest::QuestNevrmapRows rows;
    rows.map = fx.map;
    rows.ledgers = {fx.ledger};
    rows.pc_level = hash_of("e4_map");
    rows.quest_level = hash_of("e4_map_lowspec");
    return rows;
}

quest::QuestNevrmapSources sources_of(const Fixture& fx) {
    return {fx.quest, fx.pc, fx.marks, [](const quest::LedgerRow& row) { return row.name == hash_of("optional_pc_mesh"); }, fx.quest_scripts};
}

const nm::NevrmapFinding* finding(const std::vector<nm::NevrmapFinding>& findings, std::string_view code, u64 name) {
    const auto at = std::find_if(findings.begin(), findings.end(), [&](const nm::NevrmapFinding& f) { return f.diagnostic.code == code && f.name == name; });
    return at == findings.end() ? nullptr : &*at;
}

nm::NevrmapOptions options() {
    nm::NevrmapOptions o;
    o.platform = nm::kPlatformPc;   // write_quest_nevrmap sets the Quest platform itself
    o.source_sha256.fill(0x5A);
    o.game_build = "echovr.exe 34.4.631547";
    o.stock_data_version = nm::StockDataVersion{1, 2, 3, 4, 5, 6, 7, 8};
    return o;
}

struct Zip {
    std::map<std::string, std::vector<u8>> members;
};

Zip read_zip(const std::vector<u8>& file) {
    Zip            out;
    mz_zip_archive zip{};
    if (!mz_zip_reader_init_mem(&zip, file.data(), file.size(), 0)) return out;
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&zip); ++i) {
        char name[256];
        mz_zip_reader_get_filename(&zip, i, name, sizeof name);
        std::size_t size = 0;
        void*       data = mz_zip_reader_extract_to_heap(&zip, i, &size, 0);
        out.members[name] = data == nullptr ? std::vector<u8>{} : std::vector<u8>(static_cast<u8*>(data), static_cast<u8*>(data) + size);
        mz_free(data);
    }
    mz_zip_reader_end(&zip);
    return out;
}

void test_standin_texture() {
    const Result<quest::QuestTextureFiles>& t = quest::quest_standin_texture();
    check(t.has_value() && t.value().resource.size() >= nm::kStockBytesMinSize, "the stand-in texture builds from no game bytes");
}

// A list of the Quest game's files knows no levels; the export's own level list is asked for the map's parent instead.
void test_parent_from_levels() {
    Fixture fx;
    publishable(fx);
    fx.quest.levels.clear();
    quest::QuestNevrmapSources sources = sources_of(fx);
    sources.quest_parent = [](u64 level) { return level == hash_of("r14_glb_global_mp_lowspec") ? std::optional<u64>(0) : std::nullopt; };
    const auto refused_parent = [](const std::vector<nm::NevrmapFinding>& findings) {
        return std::ranges::any_of(findings, [](const nm::NevrmapFinding& f) { return f.diagnostic.code == nm::kFindingParent; });
    };
    check(!refused_parent(quest::quest_nevrmap_findings(rows_of(fx), sources)), "a map under a level the Quest game ships is not refused for its parent");
    fx.map.parent = "no_such_level_lowspec";
    check(refused_parent(quest::quest_nevrmap_findings(rows_of(fx), sources)), "a map under a level the Quest game lacks still is");
}

void test_written_package(const fs::path& scratch) {
    Fixture fx;
    publishable(fx);
    const Result<quest::QuestNevrmapResult> written = quest::write_quest_nevrmap(rows_of(fx), sources_of(fx), options(), scratch, scratch);
    if (!written.has_value()) {
        for (const Diagnostic& d : written.diagnostics()) std::printf("  refused %s: %s\n", d.code.c_str(), d.message.c_str());
    }
    check(written.has_value() && written.value().file.filename() == "e4_map.android-arm64.nevrmap",
          "the publishable Quest map writes as <id>.android-arm64.nevrmap");
    if (!written.has_value()) return;
    const std::vector<nm::NevrmapFinding>& notes = written.value().notes;
    check(finding(notes, quest::kFindingQuestReferenced, hash_of("stock_mesh")) != nullptr, "the referenced PC stock row is listed as served by the Quest stock");
    check(finding(notes, quest::kFindingQuestStockDropped, hash_of("optional_pc_mesh")) != nullptr &&
              finding(notes, quest::kFindingQuestStockDropped, hash_of("optional_pc_mesh"))->diagnostic.severity == Severity::Warning,
          "an optional PC stock row Quest lacks is dropped with a Warning");
    const nm::NevrmapFinding* standin = finding(notes, quest::kFindingQuestStandin, hash_of("e4_map/texture_copy"));
    check(standin != nullptr && standin->diagnostic.severity == Severity::Warning &&
              standin->diagnostic.message.find(hex16(hash_of("pc_only_texture"))) != std::string::npos,
          "a Duplicate asset row with no Quest copy is stood in with NEVRMAP.QUEST_STANDIN naming its stock source");
    check(written.value().standins == std::vector<u64>{hash_of("e4_map/texture_copy")}, "the result lists the stand-in");

    Result<std::vector<u8>> file = fs_bytes::read_all_bytes(written.value().file);
    const Zip               zip = read_zip(file.has_value() ? file.value() : std::vector<u8>{});
    const auto              set = zip.members.find("set/android-arm64.nevrres");
    u32                     records = 0;
    if (set != zip.members.end() && set->second.size() >= 0x10) std::memcpy(&records, set->second.data() + 0x0c, 4);
    check(set != zip.members.end() && nm::validate_nevrres(set->second).ok() && records == 3,
          "a row whose output the Quest stock holds is absent from the set: it holds the mesh, the stub and the stand-in only");
    std::string text;
    if (zip.members.count("package.json")) text.assign(zip.members.at("package.json").begin(), zip.members.at("package.json").end());
    yyjson_doc* doc = yyjson_read(text.data(), text.size(), 0);
    yyjson_val* root = yyjson_doc_get_root(doc);
    const char* level_name = yyjson_get_str(yyjson_obj_get(root, "level_name"));
    const char* platform = yyjson_get_str(yyjson_obj_get(root, "platform"));
    yyjson_val* standins = yyjson_obj_get(root, "standins");
    const char* first = yyjson_get_str(yyjson_arr_get(standins, 0));
    check(level_name != nullptr && std::string_view(level_name) == "e4_map_lowspec" && platform != nullptr && std::string_view(platform) == "android-arm64",
          "the index's level is <id>_lowspec on android-arm64");
    check(yyjson_arr_size(standins) == 1 && first != nullptr && std::string_view(first) == "0x" + hex16(hash_of("e4_map/texture_copy")),
          "the index lists the stand-in in standins[]");
    yyjson_doc_free(doc);
}

// The CDN package has no Quest report: a parent Quest lacks, swapped for its family's Quest level, must reach the
// Publish page (the result's notes) and the preflight (the findings), never be swapped silently.
void test_level_notes(const fs::path& scratch) {
    Fixture fx;
    publishable(fx);
    quest::QuestNevrmapRows rows = rows_of(fx);
    quest::ConversionEntry  swapped;
    swapped.step = quest::Step::Converted;
    swapped.rule = "QS.F15.LEVEL_COUNTERPART";
    swapped.family = "F15";
    swapped.subject = "e4_map";
    swapped.original = "mpl_lobby_b_combat";
    swapped.replacement = "mpl_lobby_b_arena";
    swapped.reason = "parent level";
    swapped.severity = Severity::Warning;
    rows.level_notes.push_back(swapped);
    const auto names_swap = [](const std::vector<nm::NevrmapFinding>& findings) {
        return std::any_of(findings.begin(), findings.end(), [](const nm::NevrmapFinding& f) {
            const std::string& m = f.diagnostic.message;
            return f.diagnostic.code == "QS.F15.LEVEL_COUNTERPART" && f.diagnostic.severity == Severity::Warning &&
                   m.find("mpl_lobby_b_combat, isn't on Quest") != std::string::npos && m.find("used mpl_lobby_b_arena") != std::string::npos;
        });
    };
    check(names_swap(quest::quest_nevrmap_findings(rows, sources_of(fx))), "the preflight names the Quest level that stands in for a parent Quest lacks");
    const Result<quest::QuestNevrmapResult> written = quest::write_quest_nevrmap(rows, sources_of(fx), options(), scratch, scratch);
    check(written.has_value() && names_swap(written.value().notes), "the Publish page names the Quest level that stands in for a parent Quest lacks");
}

void test_routes(const fs::path& scratch) {
    Fixture fx;
    publishable(fx);
    fx.pc.rows[{kMeshWin10, hash_of("pc_only_mesh")}] = bytes_of(3000, 10);
    fx.row(kMeshWin10, kMeshAndroid, "pc_only_mesh", fx.keep(bytes_of(2600, 11)), quest::LedgerOutcome::Converted);
    fx.pc.rows[{kMeshWin10, hash_of("pc_only_same")}] = bytes_of(3000, 12);
    fx.row(kMeshWin10, kMeshAndroid, "pc_only_same", fx.keep(bytes_of(3000, 12)), quest::LedgerOutcome::Same);

    // A small edit of a texture the Quest stock holds: a recipe over the Quest copy (the E1 writer's route).
    const std::vector<u8> quest_texture = bytes_of(9000, 13);
    fx.quest.rows[{kTextureAndroid, hash_of("both_texture")}] = quest_texture;
    std::vector<u8> edited = quest_texture;
    edited[4000] ^= 0x5A;
    fx.marks.push_back({kTextureWin10, hash_of("both_texture"), {}, kTextureWin10, hash_of("e4_map/texture_edit")});
    fx.row(kTextureWin10, kTextureAndroid, "e4_map/texture_edit", fx.keep(std::move(edited)), quest::LedgerOutcome::Converted);

    // The map's own row, which holds a block of the PC stock: E1's check runs over the PC lists too.
    fx.pc.planted = bytes_of(4096, 14);
    fx.pc.planted_of = hash_of("pc_planted_source");
    std::vector<u8> planted = bytes_of(6000, 15);
    std::copy(fx.pc.planted.begin(), fx.pc.planted.end(), planted.begin() + 1000);
    fx.row(kMeshWin10, kMeshAndroid, "e4_map/planted", fx.keep(std::move(planted)), quest::LedgerOutcome::Converted);

    // A row the ledger does not explain.
    fx.map.resources.push_back({kMeshAndroid, hash_of("e4_map/unexplained"), fx.keep(bytes_of(500, 16))});

    const std::vector<nm::NevrmapFinding> findings = quest::quest_nevrmap_findings(rows_of(fx), sources_of(fx));
    const auto blocking = [&](std::string_view code, std::string_view name) {
        const nm::NevrmapFinding* f = finding(findings, code, hash_of(name));
        return f != nullptr && f->diagnostic.severity == Severity::Blocking;
    };
    check(blocking(quest::kFindingQuestStockDerived, "pc_only_mesh"), "a Converted row from a PC stock source Quest lacks is refused NEVRMAP.QUEST_STOCK_DERIVED");
    check(blocking(quest::kFindingQuestStockDerived, "pc_only_same"), "a Same row from a PC stock source Quest lacks is refused NEVRMAP.QUEST_STOCK_DERIVED");
    check(finding(findings, nm::kFindingDerivedRoute, hash_of("e4_map/texture_edit")) != nullptr &&
              finding(findings, quest::kFindingQuestStandin, hash_of("e4_map/texture_edit")) == nullptr,
          "a Duplicate asset row never ships as the map's own: a small edit of a Quest copy goes to the writer as a recipe");
    check(finding(findings, quest::kFindingQuestStandin, hash_of("e4_map/texture_copy")) != nullptr,
          "a Duplicate asset row never ships as the map's own: one Quest lacks is stood in");
    check(blocking(nm::kFindingStockBlocks, "e4_map/planted"), "a shipped row holding a PC stock block is refused NEVRMAP.STOCK_BLOCKS");
    check(blocking(quest::kFindingQuestLedger, "e4_map/unexplained"), "a row with no ledger row is refused NEVRMAP.QUEST_LEDGER");
    check(finding(findings, quest::kFindingQuestStockDerived, hash_of("stock_mesh")) == nullptr &&
              finding(findings, quest::kFindingQuestReferenced, hash_of("stock_mesh")) != nullptr,
          "a row whose output the Quest stock holds is referenced, never refused");

    const quest::QuestNevrmapRows rows = rows_of(fx);
    check(!quest::write_quest_nevrmap(rows, sources_of(fx), options(), scratch / "refused", scratch / "refused").has_value(),
          "a Converted row from a PC stock source is refused, never shipped: the export stops");
}

nm::Sha256 sha_of(std::span<const u8> bytes) {
    const std::string hex = dist::digest_hex(dist::Digest::Sha256, bytes);
    nm::Sha256        out{};
    for (std::size_t i = 0; i < out.size() && 2 * i + 1 < hex.size(); ++i) out[i] = static_cast<u8>(std::stoi(hex.substr(2 * i, 2), nullptr, 16));
    return out;
}

// Quest scripts travel as Android StreamingScript rows; the Quest list (quest_stock_scripts) tells the game's own
// scripts from the map's.
void test_scripts() {
    constexpr u64 kScriptWin10 = 0x3C4D5E6F708192A3ULL;
    const u64     script = quest::quest_stock_script_type();
    check(script == static_cast<u64>(rad_hash("StreamingScriptAndroid")), "the Quest script type is StreamingScriptAndroid");
    Fixture fx;
    publishable(fx);
    const std::vector<u8> stock_module = bytes_of(5000, 31), other_module = bytes_of(5000, 32);
    fx.quest_scripts = {{hash_of("stock_script"), sha_of(stock_module)}, {hash_of("stock_script_other"), sha_of(other_module)}};
    std::sort(fx.quest_scripts.begin(), fx.quest_scripts.end(), [](const dist::StockScript& a, const dist::StockScript& b) { return a.hash < b.hash; });
    std::vector<u8> edited = other_module;
    edited[100] ^= 1;
    fx.row(kScriptWin10, script, "stock_script", fx.keep(stock_module), quest::LedgerOutcome::Same);
    fx.row(kScriptWin10, script, "stock_script_other", fx.keep(std::move(edited)), quest::LedgerOutcome::Converted);
    fx.row(kScriptWin10, script, "e4_map/script_copy", fx.keep(other_module), quest::LedgerOutcome::Same);
    fx.row(kScriptWin10, script, "e4_map/own_script", fx.keep(bytes_of(5000, 33)), quest::LedgerOutcome::Converted);

    const std::vector<nm::NevrmapFinding> findings = quest::quest_nevrmap_findings(rows_of(fx), sources_of(fx));
    const auto blocking = [&](std::string_view code, std::string_view name) {
        const nm::NevrmapFinding* f = finding(findings, code, hash_of(name));
        return f != nullptr && f->diagnostic.severity == Severity::Blocking;
    };
    check(finding(findings, quest::kFindingQuestReferenced, hash_of("stock_script")) != nullptr,
          "a Quest stock script is referenced, never shipped");
    check(blocking(nm::kFindingScriptOverride, "stock_script_other"), "a changed Quest stock script is refused NEVRMAP.SCRIPT_OVERRIDE");
    check(blocking(nm::kFindingStockBytes, "e4_map/script_copy"), "a copy of a Quest stock script under a new name is refused NEVRMAP.STOCK_BYTES");
    check(std::none_of(findings.begin(), findings.end(),
                       [](const nm::NevrmapFinding& f) { return f.name == hash_of("e4_map/own_script") && f.diagnostic.severity == Severity::Blocking; }),
          "the map's own Quest script ships");
}

}  // namespace

int main(int argc, char** argv) {
    fs::path scratch = fs::temp_directory_path() / "quest_nevrmap_writer_tests";
    for (int i = 1; i + 1 < argc; ++i) {
        const std::string_view arg = argv[i], value = argv[i + 1];
        if (arg == "--scratch") scratch = path_from_utf8(value);
        if (arg == "--mutant") perf::set_mutants(value);
    }
    std::error_code ec;
    if (!echo::test::claim_scratch(scratch)) return 2;
    test_standin_texture();
    test_parent_from_levels();
    test_written_package(scratch);
    test_level_notes(scratch / "level_notes");
    test_routes(scratch);
    test_scripts();
    fs::remove_all(scratch, ec);
    std::printf("quest_nevrmap_writer_tests: %d failure(s)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
