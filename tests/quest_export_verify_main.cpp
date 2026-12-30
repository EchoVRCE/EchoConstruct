// quest_export_verify_tests <scratch dir> [--mutant <name>]
//
// The Quest export verifier (QUEST_EXPORT_DESIGN §10.1, §9.3) over the synthetic corpus of
// tools/quest_export_verify/fixture_corpus.hpp (its header holds the hand trace). The valid corpus passes every check;
// each mutant plants one defect and must turn exactly its check red:
//   row-omitted-from-ledger-and-output  V6: one PC row has no ledger row, no output and no entry (a silent drop)
//   extra-row-unexplained               V6: the pack writes a row no input and no Produced row explains
//   drop-without-entry                  V6: a Dropped row has no report entry
//   reference-not-on-quest              V6: a carry item is Reference but the Quest stock lacks it
//   part-not-closed                     V1: the pack's part has no record that closes it
//   stock-entry-changed                 V1: a stock entry changes without being listed as repointed
//   frame-corrupt                       V2: the pack's frame does not decompress
//   selftest-writes-quest-data          §9.3: the write guard is not given the Quest data root
//   planted-link-call                   §9.3: a scanned source calls create_hard_link
//   reimport-same-row-differs           V3: a Same row's Quest bytes differ from its PC row in one byte
//   reference-dangles                   V4: a row the pack writes names a Dropped PC row
//   nondeterministic-row-order          V7: the second export writes the same rows in another order
//   standin-output-unwritten            S1: a stand-in's Dropped STANDIN row names an output the pack does not write
//   census-twin-tables-only             QF2e: the census takes twins from the swap tables only (product perf::mutant)
#include <echo/quest/texture_quest_format.hpp>
#include <echo/quest/quest_stage.hpp>
#include <echo/quest/quest_map_writer.hpp>
#include <echo/codecs/component_space_keys.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/skeleton_resource.hpp>
#include <echo/distribution/engine_mount.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/platform/platform.hpp>
#include <echo/quest/closure.hpp>
#include <echo/quest/combat_names.hpp>
#include <echo/quest/emit_quest.hpp>
#include <echo/quest/export_context.hpp>
#include <echo/assembler/package.hpp>
#include <echo/quest/export_verify.hpp>
#include <echo/quest/merge_report.hpp>
#include <echo/quest/quest_source.hpp>
#include <echo/quest/report.hpp>
#include <echo/quest/rules.hpp>
#include <echo/scripting/quest_script.hpp>
#include <echo/scripting/script_rekey.hpp>

#include "../tools/quest_export_verify/fixture_corpus.hpp"
#include "elf_fixture.hpp"

#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <tuple>
#include <vector>

namespace {

using namespace echo;
using namespace echo::quest;
namespace fs = std::filesystem;
using platform::Platform;

int         g_failures = 0;
std::string g_mutant;

bool mutant(std::string_view name) { return g_mutant == name; }

void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++g_failures;
}

// One FAIL line per defect, so a must-fail row's pattern matches the defect itself.
void check_clean(const std::string& what, const std::vector<std::string>& defects) {
    if (defects.empty()) check(true, what + ": clean");
    for (const std::string& d : defects) check(false, what + ": " + d);
}

using Snapshot = std::map<std::string, std::pair<u64, fs::file_time_type>>;
Snapshot snapshot(const fs::path& root) {
    Snapshot out;
    std::error_code ec;
    for (const fs::directory_entry& e : fs::recursive_directory_iterator(root, ec)) {
        out[path_utf8(fs::relative(e.path(), root, ec))] = {e.is_regular_file(ec) ? e.file_size(ec) : 0, e.last_write_time(ec)};
    }
    return out;
}

using fixture::hex16;
using fixture::write_file;
using fixture::kStockManifest;
using Fixture = fixture::Corpus;

void test_ledger_tsv(const Fixture& fx) {
    std::vector<LedgerRow> shuffled(fx.ledger.rbegin(), fx.ledger.rend());
    const std::string tsv = ledger_tsv(fx.ledger);
    check(ledger_tsv(shuffled) == tsv, "ledger: quest_ledger.tsv is the same bytes whatever the row order");
    Result<std::vector<LedgerRow>> parsed = parse_ledger_tsv(tsv);
    check(parsed.has_value() && ledger_tsv(parsed.value()) == tsv && parsed.value().size() == fx.ledger.size(), "ledger: quest_ledger.tsv parses back to the same rows");
    std::string bad = tsv;
    bad.replace(bad.find("\tSame\t"), 6, "\tSAME\t");
    check(!parse_ledger_tsv(bad).has_value(), "ledger: a line ledger_tsv cannot write (outcome SAME) is refused");
    check(!parse_ledger_tsv(tsv.substr(0, tsv.size() - 1)).has_value(), "ledger: a file cut short of its last newline is refused");
    const std::string not_built = std::string(kNotBuilt) + ": ledger_tsv is not built yet (Quest export P7)\n";
    check(!parse_ledger_tsv(not_built).has_value(), "ledger: P0's stub text is refused, so it is never read as an empty ledger");
}

void test_guard(const Fixture& fx, const fs::path& scratch) {
    const fs::path quest_root = fx.quest_data;
    const std::vector<fs::path> roots = mutant("selftest-writes-quest-data") ? std::vector<fs::path>{} : std::vector<fs::path>{quest_root};
    std::wstring upper = (quest_root / "rad15" / ".." / "rad15" / "verify.txt").wstring();
    for (wchar_t& c : upper) c = static_cast<wchar_t>(std::towupper(c));
    const Status into_data = write_guarded(fs::path(upper),"verify\n", roots);
    check(!into_data.ok() && into_data.diagnostics().front().code == kInsideQuestData,
          "guard: a verify output aimed into the Quest data under another spelling is refused with QUEST.WRITE.INSIDE_QUEST_DATA");
    check(write_guarded(scratch / "out" / "verify.txt", "verify\n", roots).ok(), "guard: a verify output beside the pack is written");
    check(!remove_scratch_dir(fx.pack.parent_path()).ok(), "scratch: a folder without the scratch marker is never deleted");
}

void test_link_scan(const fs::path& scratch) {
    std::vector<fs::path> roots;
    for (const char* sub : {"src/quest", "src/distribution", "tools/quest_export_verify"}) roots.push_back(fs::path(ECHO_SOURCE_DIR) / sub);
    if (mutant("planted-link-call")) {
        write_file(scratch / "planted" / "planted.cpp", {});
        std::ofstream(scratch / "planted" / "planted.cpp") << "void f() { std::filesystem::create_hard_link(a, b); }\n";
        roots.push_back(scratch / "planted");
    }
    check_clean("no-link scan over src/quest, src/distribution and tools/quest_export_verify", scan_for_link_calls(roots));
}

// A stand-in (a texture that does not decode for Quest) keeps its PC name, so the pack writes the Quest default's rows
// under it: the ledger row is Dropped with cause STANDIN and names them, and they count as explained. Any other
// Dropped row still names no output.
void test_standin_census() {
    u64 texture = 0;
    for (const FamilyType& t : quest_family_types())
        if (!t.sidecar && t.name == "cgtextureresource") texture = t.win10;
    constexpr u64  kName = 0x5354414E44494E31ull;
    constexpr u64  kAndroidTexture = 0xA0D0000000000001ull, kAndroidTextureGpu = 0xA0D0000000000002ull;
    const AssetKey dropped{texture, kName};
    const std::vector<IndexEntry> pc_index{{static_cast<ResourceTypeHash>(texture), static_cast<ResourceNameHash>(kName), {}, 8}};
    const CarryPlan               no_carry;
    ConversionReport              report;
    ConversionEntry               unreadable;
    unreadable.step = Step::Dropped;
    unreadable.rule = "QS.TEX.UNREADABLE";
    unreadable.family = "F7";
    unreadable.subject = "stand-in fixture";
    unreadable.type = texture;
    unreadable.name = kName;
    unreadable.original = "0x5354414E44494E31";
    unreadable.reason = "fixture";
    unreadable.severity = Severity::Warning;
    check(texture != 0 && report.add(unreadable).ok(), "stand-in: the report takes a QS.TEX.UNREADABLE entry for a PC texture");

    std::vector<AssetKey>        written{{kAndroidTexture, kName}, {kAndroidTextureGpu, kName}};
    const std::vector<LedgerRow> ledger{{texture, kName, Family::F7, LedgerOutcome::Dropped, "QS.TEX.UNREADABLE", written, "STANDIN"}};
    if (mutant("standin-output-unwritten")) written.pop_back();
    const QuestPresence stock_holds_nothing = [](u64, u64) { return false; };
    check_clean("S1 stand-in census", census_export({pc_index, no_carry, written, ledger, report, stock_holds_nothing, dropped}));

    std::vector<LedgerRow> not_standin = ledger;
    not_standin.front().cause.clear();
    const std::vector<std::string> defects = census_export({pc_index, no_carry, written, not_standin, report, stock_holds_nothing, dropped});
    check(std::ranges::any_of(defects, [](const std::string& d) { return d.find("is Dropped but names outputs") != std::string::npos; }),
          "S2 a Dropped row that is not a stand-in and names outputs is a census defect (" + std::to_string(defects.size()) + " defects)");
}

// QF2e: the emitter writes an F2 PC-layout row under its derived type rad_hash(<name>Android); the census must take
// that as the row's twin, and must still report a Same row whose type has no Quest twin at all.
void test_f2_carry_census() {
    // Every F2 type now has a derived twin, so the twinless subject is any family type with none (a PC-only one).
    u64    trigger = 0, twinless = 0;
    Family twinless_family = Family::F2;
    for (const FamilyType& t : quest_family_types()) {
        if (t.sidecar) continue;
        if (t.family == Family::F2 && t.name == "CR15TriggerCR") trigger = t.win10;
        else if (twinless == 0 && !emit::quest_type(t.win10)) {
            twinless = t.win10;
            twinless_family = t.family;
        }
    }
    check(trigger != 0 && !platform::retype(trigger, Platform::Android), "F2 carry: CR15TriggerCR is an F2 type with no swap row");
    check(twinless != 0, "F2 carry: some family type has no Quest twin at all");

    constexpr u64       kName = 0xc8c33e482b7911b2ull;
    const u64           derived = rad_hash_seeded(~0ull, "CR15TriggerCRAndroid");
    const CarryPlan     no_carry;
    ConversionReport    report;
    const QuestPresence stock_holds_nothing = [](u64, u64) { return false; };

    const std::vector<IndexEntry> pc_index{{static_cast<ResourceTypeHash>(trigger), static_cast<ResourceNameHash>(kName), {}, 8}};
    const std::vector<AssetKey>   written{{derived, kName}};
    const std::vector<LedgerRow>  ledger{{trigger, kName, Family::F2, LedgerOutcome::Same, "QS.F2.ENGINE_CARRY", {}, ""}};
    check_clean("F2 carry census", census_export({pc_index, no_carry, written, ledger, report, stock_holds_nothing, {trigger, kName}}));

    const std::vector<IndexEntry> twinless_index{{static_cast<ResourceTypeHash>(twinless), static_cast<ResourceNameHash>(kName), {}, 8}};
    const std::vector<LedgerRow>  twinless_ledger{{twinless, kName, twinless_family, LedgerOutcome::Same, "QS.F2.ENGINE_CARRY", {}, ""}};
    const std::vector<std::string> defects =
        census_export({twinless_index, no_carry, {}, twinless_ledger, report, stock_holds_nothing, {twinless, kName}});
    check(std::ranges::any_of(defects, [](const std::string& d) { return d.find("is Same, but its type has no Quest twin") != std::string::npos; }),
          "F2 carry: a Same row whose type has no Quest twin is still a census defect");
}

// A game script rebuilt for Quest only: its stub comes along Same, and only the library the export made explains it.
void test_rebuilt_script_census() {
    constexpr u64       kName = 0x30;
    const u64           stub = script::kScriptResourceType, library = script::kStreamingScriptType;
    const AssetKey      quest_stub{platform::retype(stub, Platform::Android).value_or(0), kName}, quest_library{platform::retype(library, Platform::Android).value_or(0), kName};
    const LedgerRow     carried{stub, kName, Family::F4, LedgerOutcome::Same, {}, {quest_stub}, {}};
    const LedgerRow     made{library, kName, Family::F4, LedgerOutcome::Produced, {}, {quest_library}, "SCRIPT"};
    const CarryPlan     no_carry;
    ConversionReport    report;
    const QuestPresence stock_holds_nothing = [](u64, u64) { return false; };
    const auto census = [&](std::vector<AssetKey> written, std::vector<LedgerRow> ledger) {
        return census_export({{}, no_carry, written, ledger, report, stock_holds_nothing, {stub, kName}});
    };
    const auto finds = [&](const std::vector<std::string>& defects, std::string_view what) {
        return std::ranges::any_of(defects, [&](const std::string& d) { return d.find(what) != std::string::npos; });
    };
    check_clean("rebuilt script census", census({quest_stub, quest_library}, {carried, made}));
    check(finds(census({quest_stub}, {carried}), "neither a PC row nor a carry item"), "rebuilt script census: a stub no library came with is a defect");
    check(finds(census({quest_library}, {carried, made}), "which the pack does not write"), "rebuilt script census: a stub the pack lacks is a defect");
}

// M1: the emitter sees the merged package, yet the ledger must account for the PC file's rows: the changed table, the
// model that left, and the merged model no PC row explains. The report says it in names.
void test_merge_ledger() {
    u64 model = 0;
    for (const FamilyType& t : quest_family_types())
        if (!t.sidecar && t.family == Family::F5 && platform::retype(t.win10, Platform::Android)) model = t.win10;
    const u64     quest_model = platform::retype(model, Platform::Android).value_or(0);
    constexpr u64 kTable = 1, kOld = 2, kMerged = 3;
    const auto    package = [&](std::initializer_list<std::pair<u64, std::vector<u8>>> rows) {
        BuilderState builder;
        for (const auto& [name, bytes] : rows)
            builder.artifacts.push_back({static_cast<ResourceTypeHash>(model), static_cast<ResourceNameHash>(name), SpecId{}, bytes});
        return seal_package(builder);
    };
    const Result<Package> original = package({{kTable, {1, 2}}, {kOld, {3}}});
    const Result<Package> merged = package({{kTable, {1, 9}}, {kMerged, {4}}});
    check(original.has_value() && merged.has_value(), "merge: the fixture packages seal");
    if (!original.has_value() || !merged.has_value()) return;

    std::vector<LedgerRow> ledger{{model, kTable, Family::F5, LedgerOutcome::Same, {}, {{quest_model, kTable}}, {}},
                                  {model, kMerged, Family::F5, LedgerOutcome::Same, {}, {{quest_model, kMerged}}, {}}};
    const CarryPlan no_carry;
    ledger_against_original(ledger, original.value(), merged.value(), no_carry);

    ConversionReport  report;
    QuestLevelSummary summary;
    summary.level = "my_map";
    summary.merged = {{"Merged mesh 1", {{10, "Diamond"}, {11, "Diamond 2"}}, 8, 4}};
    summary.separate = {{{12, "Door"}, KeptReason::Scripted}};
    summary.spot_draws_before = 3;
    summary.spot_draws_after = 2;
    check(report_merge(std::move(summary), {model, kTable}, report).ok() && report.entries().size() == 2 && report.summaries().size() == 1,
          "merge: the report takes one line for the combined objects and one for the separate one");
    for (const ConversionEntry& e : report.entries()) std::printf("INFO merge: %s\n", render_entry(e).c_str());

    const std::vector<AssetKey> written{{quest_model, kTable}, {quest_model, kMerged}};
    const QuestPresence         stock_holds_nothing = [](u64, u64) { return false; };
    check_clean("M1 merge census", census_export({original.value().index(), no_carry, written, ledger, report, stock_holds_nothing, {model, kTable}}));
}

// What ends a level's load in the Quest game, each fault alone in an otherwise good level: one line that names the file.
void test_load_faults() {
    const auto type = [](std::string_view name) {
        for (const platform::TypeSwap& s : platform::type_swaps())
            if (s.name == name) return s.android;
        return u64{0};
    };
    constexpr u64 kLevelName = 0x10, kPicture = 0x20, kScript = 0x30;
    const u64     space = type("CComponentSpaceResource"), archive = type("carchiveresource"), texture = type("cgtextureresource"), script = type("StreamingScript");
    const codecs::ComponentSpaceKey* system = nullptr;
    for (const codecs::ComponentSpaceKey& k : codecs::component_space_keys())
        if (system == nullptr && emit::quest_type(static_cast<u64>(k.system))) system = &k;
    if (system == nullptr) return check(false, "load: some component system has a Quest table");
    const u64  table = *emit::quest_type(static_cast<u64>(system->system));
    const auto space_of = [](u64 name) {
        std::vector<u8> b(0x50);
        const u64       count = 1;
        std::memcpy(b.data() + 0x38, &count, 8);
        std::memcpy(b.data() + 0x40, &name, 8);
        return b;
    };
    const auto put_word = [](std::vector<u8>& b, std::size_t at, u32 v) { std::memcpy(b.data() + at, &v, 4); };
    std::vector<u8> picture(248 + 16);   // one 8 x 8 ASTC block in the file itself
    std::fill_n(picture.begin(), 128, u8{0xFF});
    put_word(picture, 216, quest_format_rules().front().quest_format);
    put_word(picture, 232, 4);
    put_word(picture, 236, 4);
    put_word(picture, 240, 1);
    put_word(picture, 244, 16);

    using Rows = std::map<AssetKey, std::vector<u8>>;
    ArchiveList list;
    list.entries = {{texture, kPicture}, {script, kScript}};
    const Rows good{{{space, kLevelName}, space_of(system->key)}, {{table, kLevelName}, {}}, {{archive, kLevelName}, encode_archive_list(list)}, {{texture, kPicture}, picture}};
    const auto findings = [&](const Rows& rows, bool map_file) {
        std::vector<AssetKey> written;
        for (const auto& row : rows) written.push_back(row.first);
        const QuestPresence in_stock = [&](u64 t, u64 n) { return t == script && n == kScript; };
        return verify_load({written,
                            [&](u64 t, u64 n) { const auto at = rows.find({t, n}); return at == rows.end() ? std::nullopt : std::optional(at->second); },
                            [&](u64 t, u64 n) { return rows.contains({t, n}) || in_stock(t, n); }, in_stock, {}, {}, map_file});
    };
    check_clean("load: a good level", findings(good, false));

    const auto one_line = [&](const Rows& rows, u64 name, std::string_view what, const std::string& label, bool map_file = false) {
        const std::vector<std::string> lines = findings(rows, map_file);
        char                           hex[17];
        std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(name));
        check(lines.size() == 1 && lines.front().find(hex) != std::string::npos && lines.front().find(what) != std::string::npos,
              "load: " + label + (lines.empty() ? ": nothing found" : ": " + lines.front()));
    };
    Rows bad = good;
    bad[{space, kLevelName}] = space_of(static_cast<u64>(system->system));
    one_line(bad, kLevelName, "does not know", "a system under its table's name");
    bad = good;
    bad.erase({table, kLevelName});
    one_line(bad, kLevelName, "no table of it", "a system without its table");
    bad = good;
    bad.erase({texture, kPicture});
    one_line(bad, kPicture, "is missing", "a missing picture");
    bad = good;
    bad[{texture, kPicture}].pop_back();
    one_line(bad, kPicture, "bytes of pixels", "a cut-off picture");
    bad = good;
    bad[{script, 0x31}] = {};
    one_line(bad, 0x31, "no library", "a script the Quest game lacks");
    one_line(bad, 0x31, "no library", "a map file's script without a library", true);
    const auto module = [](const test_elf::Image& image) {
        return script::wrap_quest_script({1, 2, 3}, test_elf::build(image), "own script", script::QuestElfCheck::Header).value();
    };
    bad[{script, 0x31}] = module({});
    check_clean("load: a map file's script with its library", findings(bad, true));
    one_line(bad, 0x31, "no library", "a pack without the library of that script");
    bad[{script, 0x31}] = module({.export_setup = false});
    one_line(bad, 0x31, "no library", "a map file's script with a library that can't start", true);

    // One shader set of one element that reads one input. A scene's own meshes get no instance buffers.
    constexpr u64 kShader = 0x40;
    const auto    shader_reading = [](std::string_view input) {
        constexpr std::size_t kElement = 96, kElementBytes = 1072;
        std::vector<u8>       b(kElement + kElementBytes + 32);
        const auto            put = [&](std::size_t at, u64 v) { std::memcpy(b.data() + at, &v, sizeof v); };
        put(8, kElementBytes);
        put(48, 1);
        put(kElement + 128 + 48, 1);
        put(kElement + kElementBytes, static_cast<u64>(rad_hash(input)));
        return b;
    };
    codecs::SceneResource level;
    level.irradiance_volumes.resize(44);   // the sections carried as bytes, each with nothing in its lists
    level.shape_lists.resize(120);
    level.sound_volumes.resize(4);
    level.sound_portal_groups.resize(4);
    level.table_2888.emplace_back();
    std::memcpy(level.table_2888.front().data(), &kShader, sizeof kShader);
    bad = good;
    bad[{type("CGSceneResource"), kLevelName}] = codecs::encode_scene_resource(level).value();
    bad[{type("CGShaderSetResource"), kShader}] = shader_reading("k_ambient_lightmaps");
    check_clean("load: a scene's mesh with a shader of its own kind", findings(bad, false));
    bad[{type("CGShaderSetResource"), kShader}] = shader_reading("k_instancedata");
    one_line(bad, kLevelName, "the game would crash", "a scene's mesh with a shader for placed models");

    // A moving model of one mesh with one draw, whose skeleton drives a property of the draw's material.
    constexpr u64         kModel = 0x50, kMaterial = 0x51;
    constexpr u32         kProperty = 0x52;
    constexpr std::size_t kMeshListTrailer = 16;
    codecs::SceneResource look = level;
    look.table_2888.clear();
    look.symbols_2832 = {kMaterial};
    std::vector<u8> meshes;
    for (const auto& [rows, row_bytes] : {std::pair<u32, std::size_t>{1, 152}, {1, 112}, {1, 336}, {0, 0}, {0, 0}, {1, 16}, {0, 0}, {0, 0}, {0, 0}, {0, 0}}) {
        const std::size_t at = meshes.size();
        meshes.resize(at + 4 + rows * row_bytes);
        put_word(meshes, at, rows);
    }
    put_word(meshes, 4 + 56, 1);   // the mesh's one draw
    meshes.resize(meshes.size() + kMeshListTrailer);
    std::vector<u8> skeleton(codecs::kSkeletonHeaderSize + sizeof(codecs::SkeletonMaterialProperty));
    put_word(skeleton, 528, static_cast<u32>(sizeof(codecs::SkeletonMaterialProperty)));
    put_word(skeleton, codecs::kSkeletonHeaderSize, kProperty);
    codecs::MaterialResource plain;
    bad = good;
    bad[{type("CGSceneResource"), kModel}] = codecs::encode_scene_resource(look).value();
    bad[{type("CGMeshListResource"), kModel}] = meshes;
    bad[{type("CSkeletonResource"), kModel}] = skeleton;
    bad[{type("CGMaterialResource"), kMaterial}] = codecs::encode_material_resource(plain);
    one_line(bad, kProperty, "the level would not load", "a skeleton that drives a property its material lacks");
    plain.properties = {0};
    plain.prop_handles = {{kProperty, {.offset = 0, .size = 4}}};
    bad[{type("CGMaterialResource"), kMaterial}] = codecs::encode_material_resource(plain);
    check_clean("load: a skeleton that drives a property its material has", findings(bad, false));
}

// The ledger beside a map file: a level's own rows under the names the file has, one row per PC file however many levels hold
// it, and a file one level leaves out and another writes counts as written.
void test_map_ledger() {
    const u64 table = static_cast<u64>(rad_hash("CGameLevelResourceWin10")), quest_table = emit::android_type(table).value_or(0);
    const u64 map = static_cast<u64>(rad_hash("my_map"));
    const auto level = [](std::vector<LedgerRow> ledger) {
        BuilderState builder;
        builder.artifacts.push_back({static_cast<ResourceTypeHash>(1), static_cast<ResourceNameHash>(1), SpecId{}, {1}});
        return QuestEmitOutput{std::move(seal_package(builder).value()), std::move(ledger), {}, {}};
    };
    std::vector<QuestEmitOutput> levels;
    levels.push_back(level({{table, map, Family::F15, LedgerOutcome::Same, {}, {{quest_table, map}}, {}}, {table, 5, Family::F15, LedgerOutcome::Dropped, "QS.F15.REBUILT", {}, {}}}));
    levels.push_back(level({{table, 5, Family::F15, LedgerOutcome::Same, {}, {{quest_table, 5}}, {}}}));
    const std::vector<LedgerRow> rows = map_ledger(levels, std::vector<std::string>{"my_map", "other"}, "my_map", QuestApk::Standard);
    const AssetKey               renamed{quest_table, static_cast<u64>(rad_hash("my_map_lowspec"))};
    check(rows.size() == 2, "map ledger: one row for each PC file");
    for (const LedgerRow& r : rows)
        check(r.outcome == LedgerOutcome::Same && r.outputs == std::vector<AssetKey>{r.name == map ? renamed : AssetKey{quest_table, 5}},
              r.name == map ? "map ledger: the level's own row has the name in the file" : "map ledger: a row one level writes is written");
}

// Each damage alone: the pack is refused before anything of it is read, and the folder is gone again.
void test_damaged_packs(const Fixture& fx, const fs::path& scratch) {
    std::ifstream         in(fx.pack, std::ios::binary);
    const std::vector<u8> good(std::istreambuf_iterator<char>(in), {});
    const fs::path        zip = scratch / "damaged.zip", folder = scratch / "damaged";
    const auto refused = [&](const std::string& what, const std::vector<u8>& bytes) {
        write_file(zip, bytes);
        check(!unpack_content_pack(zip, folder).has_value() && !fs::exists(folder), "pack file: " + what + " is refused");
    };
    refused("a cut-off file", {good.begin(), good.begin() + static_cast<std::ptrdiff_t>(good.size() / 2)});
    std::vector<u8> changed = good;
    const std::string part = package_member(kStockManifest, 1);
    const auto        at = std::ranges::search(changed, part).begin();
    if (at != changed.end()) *(at + static_cast<std::ptrdiff_t>(part.size() + 20)) ^= 1;
    refused("one changed bit in a package part", changed);

    ContentPack pack;
    pack.id = "map";
    pack.version = "1";
    pack.base_manifests.emplace(hex16(kStockManifest), std::string(64, 'a'));
    pack.files = {{manifest_member(kStockManifest), {std::string(64, 'b'), 1}}, {package_member(kStockManifest, 1), {std::string(64, 'c'), 1}}};
    const auto rule = [&](const std::string& what, const auto& change) {
        ContentPack broken = pack;
        change(broken);
        check(!parse_content_pack(content_pack_json(broken)).has_value(), "pack.json: " + what + " is refused");
    };
    check(parse_content_pack(content_pack_json(pack)).has_value(), "pack.json: one that keeps the rules reads back");
    rule("a name of the runtime's own packs", [](ContentPack& p) { p.id = "combat"; });
    rule("a manifest without its base", [](ContentPack& p) { p.base_manifests.clear(); });
    rule("a hole between the package parts", [](ContentPack& p) { p.files.emplace(package_member(kStockManifest, 3), ContentPack::File{std::string(64, 'd'), 1}); });
    rule("a file from outside the pack's folders", [](ContentPack& p) { p.files.emplace("data/../../config.json", ContentPack::File{std::string(64, 'd'), 1}); });
    pack.needs_combat = {"2026.12.21", std::string(64, 'e')};
    const Result<ContentPack> back = parse_content_pack(content_pack_json(pack));
    check(back.has_value() && back.value().needs_combat && back.value().needs_combat->pack_json_sha256 == std::string(64, 'e'), "pack.json: the combat pack a map needs reads back");
}

// QCOMBAT-PLAN section 3: a combat map may name what only the combat pack has, and nothing else gets a pass for it.
void test_combat_pack(const fs::path& scratch) {
    Fixture        fx;
    const fs::path root = scratch / "combat", unpacked = root / "unpacked";
    if (!fixture::write_corpus(fx, root / "stock", root / "out", "reference-dangles")) return check(false, "combat: the fixture is written");
    const fixture::Types t = fixture::pick_types();
    constexpr u64        kDropped = 0x12, kLevelRow = 0x60, kNewLevel = 0x70;   // the map's row 0x60 names 0x12, which the game lacks
    const std::vector<u8> theirs(24, 7);
    const auto layer = [&](const char* name, u64 holds, std::vector<u64> scripts) {
        const bool wrote = fixture::write_combat_pack(root / name, {{{t.a_q, kLevelRow}, theirs}, {{t.a_q, kNewLevel}, theirs}, {{t.b_q, holds}, theirs}}, scripts);
        return wrote ? open_combat_layer(root / name) : Result<CombatLayer>(std::vector<Diagnostic>{});
    };
    const Result<CombatLayer> row = layer("row", kDropped, {}), library = layer("library", 0x77, {kDropped}), neither = layer("neither", 0x77, {0x78});
    const Result<ContentPack> content = unpack_content_pack(fx.pack, unpacked);
    const Result<PackManifests> manifests = read_pack_manifests(fx.quest_data, unpacked);
    if (!row.has_value() || !library.has_value() || !neither.has_value() || !content.has_value() || !manifests.has_value()) return check(false, "combat: the made-up packs open");

    const auto findings = [&](const CombatLayer* combat) {
        std::vector<u64> names;
        if (combat != nullptr) {
            Result<QuestSource> with_pack = lay_combat_over(std::move(QuestSource::open(fx.quest_data).value()), *combat);
            if (with_pack.has_value()) names = combat_pack_names(with_pack.value(), *combat);
        }
        return verify_references(fx.quest_data, unpacked, manifests.value(), fx.pc_names, names).size();
    };
    check(findings(nullptr) == 1, "combat: without the pack, a name only the pack has is one finding");
    check(findings(&row.value()) == 0, "combat: none with the pack that has it");
    check(findings(&library.value()) == 0, "combat: none with the pack that brings a library for it");
    check(findings(&neither.value()) == 1, "combat: a name the pack lacks too stays a finding");

    const AndroidKey    replaced{t.a_q, kLevelRow}, added{t.a_q, kNewLevel};
    Result<QuestSource> game = lay_combat_over(std::move(QuestSource::open(fx.quest_data).value()), row.value());
    Result<QuestSource> map = lay_combat_over(std::move(open_overlay_source(fx.quest_data, manifests.value().pack_file, unpacked).value()), row.value());
    const bool          opened = game.has_value() && map.has_value();
    check(opened && game.value().read(replaced).value() == theirs && game.value().size(replaced) == 24u && game.value().read(added).value() == theirs,
          "combat: the pack's rows take the place of the game's, and new ones are there");
    check(opened && map.value().read(replaced).value().size() == 16 && map.value().read(added).value() == theirs, "combat: the map's own row stays over the pack's");

    const auto checked = [&](const char* folder, std::optional<std::string> level, std::optional<NeedsCombat> needs, const CombatLayer* combat) {
        const std::vector<u8> manifest = manifests.value().pack_file;
        std::ifstream         in(unpacked / package_member(kStockManifest, 1), std::ios::binary);
        const std::vector<u8> part(std::istreambuf_iterator<char>(in), {});
        const ContentMember   members[]{{manifest_member(kStockManifest), manifest}, {package_member(kStockManifest, 1), part}};
        ContentPack           pack = content.value();
        pack.replaces_level = std::move(level);
        pack.needs_combat = std::move(needs);
        const fs::path zip = root / folder / "content-map.zip";
        if (!write_content_pack(zip, pack, members).ok()) return std::string("not written");
        std::vector<LedgerRow> ledger = fx.ledger;
        for (const PackCheck::Finding& f : check_pack_file(zip, root / folder / "open", fx.quest_data, ledger, combat).findings)
            if (f.check == "combat pack") return f.defects.front();
        return std::string();
    };
    const NeedsCombat other{"0", std::string(64, 'e')};
    check(checked("dyson", "mpl_combat_dyson_lowspec", {}, &row.value()).empty(), "combat: a map in Dyson's place may lean on the pack");
    check(checked("arena", "mpl_arena_a_lowspec", {}, &row.value()).find("without Echo Combat") != std::string::npos, "combat: a map in the arena's place may not");
    check(checked("other", "mpl_combat_dyson_lowspec", other, &row.value()).find("export the map again") != std::string::npos, "combat: a map made for another version of the pack is named");
    check(checked("none", "mpl_combat_dyson_lowspec", other, nullptr).find("none was given") != std::string::npos, "combat: a map that needs the pack is named when there is none");

    const auto hash = [](std::string_view name) { return static_cast<u64>(rad_hash(name)); };
    const Result<std::optional<CombatLayer>> arena = combat_layer_for(hash("mpl_arena_a"), root / "row"), wing = combat_layer_for(hash("mpl_lobby_b_combat"), root / "row");
    check(arena.has_value() && !arena.value() && wing.has_value() && wing.value(), "combat: the pack is laid for the combat wing and never for the arena");
    check(!combat_layer_for(hash("mpl_combat_gauss"), root / "no_such").has_value(), "combat: a combat map without a pack is refused");

    for (const std::string_view table : combat_pack_tables())
        if (std::ranges::none_of(quest_family_types(), [&](const FamilyType& f) { return f.name == table; })) check(false, "combat: " + std::string(table) + " is a table of the game");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: quest_export_verify_tests <scratch dir> [--mutant <name>]\n");
        return 2;
    }
    for (int i = 2; i < argc; ++i) {
        if (std::string(argv[i]) == "--mutant" && i + 1 < argc) g_mutant = argv[++i];
    }
    perf::set_mutants(g_mutant);
    Result<fs::path> made = make_scratch_dir(fs::path(argv[1]));
    if (!made.has_value()) {
        std::printf("FAIL the scratch folder: %s\n", made.diagnostics().front().message.c_str());
        return 1;
    }
    const fs::path scratch = made.value();

    // The stock data goes on another drive when the temp folder is on one, so the overlay is proved across drives.
    fs::path stock_scratch = scratch / "stock";
    std::error_code ec;
    const fs::path temp = fs::temp_directory_path(ec);
    const bool cross_drive = !ec && temp.root_name() != fs::absolute(scratch).root_name();
    if (cross_drive) {
        // Named after this row's scratch folder: the must-fail rows run side by side.
        Result<fs::path> other = make_scratch_dir(temp / ("qev_stock_" + path_utf8(scratch.filename())));
        if (other.has_value()) stock_scratch = other.value();
    }
    std::printf("INFO stock data on %s, pack on %s%s\n", path_utf8(stock_scratch.root_name()).c_str(), path_utf8(fs::absolute(scratch).root_name()).c_str(),
                cross_drive ? " (two drives)" : " (one drive on this machine)");

    Fixture fx;
    if (!fixture::write_corpus(fx, stock_scratch, scratch / "out", g_mutant)) {
        std::printf("FAIL the fixture could not be written under %s\n", path_utf8(scratch).c_str());
        return 1;
    }
    check(fx.report_entries_ok, "fixture: the report takes a Dropped F9 entry and a Converted F15 entry from the rules table");
    const Snapshot before = snapshot(fx.quest_data);

    const fs::path            pack = scratch / "unpacked";
    const Result<ContentPack> content = unpack_content_pack(fx.pack, pack);
    check(content.has_value() && content.value().files.size() == 2, "the pack unpacks, and every file in it is the one pack.json lists");
    test_damaged_packs(fx, scratch);

    Result<PackManifests> manifests = read_pack_manifests(fx.quest_data, pack);
    check(manifests.has_value(), "the pack's manifest and the stock manifest it replaces decode");
    if (manifests.has_value()) {
        check_clean("V1 container", verify_container(manifests.value(), fx.repointed));
        check_clean("V2 reopen through the overlay source", verify_reopen(fx.quest_data, pack, manifests.value()));

        Result<QuestSource> stock = QuestSource::open(fx.quest_data);
        check(stock.has_value(), "the stock Quest data opens read-only");
        if (stock.has_value()) {
            const QuestPresence presence = [&](u64 type, u64 name) { return stock.value().has(AndroidKey{type, name}); };
            const std::vector<AssetKey> written = written_quest_index(manifests.value());
            const CensusInput census{fx.pc_index, fx.carry, written, fx.ledger, fx.report, presence, fx.level_row};
            check_clean("V6 census", census_export(census));

            Result<QuestSource> overlay = open_overlay_source(fx.quest_data, manifests.value().pack_file, pack);
            check(overlay.has_value(), "the overlay source opens for V3");
            if (overlay.has_value()) {
                const RowReader ours = [&](u64 type, u64 name) -> std::optional<std::vector<u8>> {
                    Result<std::vector<u8>> bytes = overlay.value().read(AndroidKey{type, name});
                    if (!bytes.has_value()) return std::nullopt;
                    return std::move(bytes.value());
                };
                const ReimportResult reimport = verify_reimport({fx.ledger, fixture::pc_reader(fx), ours, written, nullptr});
                check_clean("V3 re-import", reimport.defects);
                for (const std::string& line : reimport.unchecked) std::printf("INFO V3 unchecked: %s\n", line.c_str());
                if (g_mutant.empty())
                    check(reimport.checked == 2 && reimport.unchecked.size() == 2,
                          "V3: the two Same rows are compared, the F6 row and the stand-in are listed unchecked (" + std::to_string(reimport.checked) +
                              " compared, " + std::to_string(reimport.unchecked.size()) + " unchecked)");
            }
        }
        check_clean("V4 references", verify_references(fx.quest_data, pack, manifests.value(), fx.pc_names));
    }
    check_clean("V7 determinism: the level exported twice", verify_determinism(fx.pack, fx.twin_pack));
    check(!verify_determinism(fx.pack, pack / kContentIndex).empty(), "V7: another file is not taken as the same export");
    check_clean("V9 report", verify_report(fx.report));
    test_load_faults();
    if (g_mutant.empty()) test_combat_pack(scratch);
    test_map_ledger();
    test_ledger_tsv(fx);

    {
        const fs::path installed = scratch / "installed";
        for (const fs::directory_entry& e : fs::recursive_directory_iterator(fx.quest_data, ec)) {
            if (!e.is_regular_file(ec)) continue;
            std::ifstream in(e.path(), std::ios::binary);
            write_file(installed / fs::relative(e.path(), fx.quest_data, ec), std::vector<u8>(std::istreambuf_iterator<char>(in), {}));
        }
        write_file(installed / "rad15" / "android" / "packages" / (hex16(kStockManifest) + "_1.echoconstruct"), {});
        if (manifests.has_value()) {
            Result<QuestSource> overlay = open_overlay_source(installed, manifests.value().pack_file, pack);
            check(!overlay.has_value(), "overlay: Quest data holding an installed pack's markers is refused as stock");

            // The install itself: the pack's parts beside the stock parts, its manifest live, the stock one kept as <id>.stock.
            const fs::path android = installed / "rad15" / "android";
            const fs::path live = android / "manifests" / hex16(kStockManifest);
            std::ifstream stock_in(live, std::ios::binary);
            const std::vector<u8> stock_manifest(std::istreambuf_iterator<char>(stock_in), {});
            stock_in.close();
            write_file(android / "manifests" / (hex16(kStockManifest) + ".stock"), stock_manifest);
            write_file(live, manifests.value().pack_file);
            for (const fs::directory_entry& e : fs::recursive_directory_iterator(pack, ec)) {
                if (!e.is_regular_file(ec) || e.path().parent_path().filename() != "packages") continue;
                std::ifstream in(e.path(), std::ios::binary);
                write_file(android / "packages" / e.path().filename(), std::vector<u8>(std::istreambuf_iterator<char>(in), {}));
            }
            const std::vector<u8>& read_as_stock = g_mutant == "under-pack-reads-live" ? manifests.value().pack_file : stock_manifest;
            Result<QuestSource> under = open_stock_under_pack(installed, kStockManifest, read_as_stock);
            Result<QuestSource> clean = QuestSource::open(fx.quest_data);
            bool same = under.has_value() && clean.has_value() && std::ranges::equal(under.value().keys(), clean.value().keys());
            if (same) {
                for (const AndroidKey& key : clean.value().keys()) {
                    Result<std::vector<u8>> a = under.value().read(key), b = clean.value().read(key);
                    same = same && a.has_value() && b.has_value() && a.value() == b.value();
                }
            }
            check(same, "under-pack: Quest data with an installed pack reads, through its stock copy, exactly the clean stock rows");
        }
    }

    test_guard(fx, scratch);
    test_link_scan(scratch);
    test_standin_census();
    test_f2_carry_census();
    test_rebuilt_script_census();
    test_merge_ledger();
    check(snapshot(fx.quest_data) == before, "the planted Quest data folder is unchanged: nothing was written, linked or removed there");

    if (stock_scratch != scratch / "stock") remove_scratch_dir(stock_scratch);
    if (g_failures == 0) remove_scratch_dir(scratch);
    std::printf("%s quest_export_verify_tests: %d failure(s)%s\n", g_failures ? "FAIL" : "PASS", g_failures,
                g_mutant.empty() ? "" : (" under --mutant " + g_mutant).c_str());
    return g_failures ? 1 : 0;
}
