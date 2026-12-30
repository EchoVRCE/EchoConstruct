// quest_map_file_tests <scratch> [--mutant quest-map-overrides-global|loader-loads-android]
//   V1  the Quest map file's container: format 2, "platform": "android" last, android members only, no scripts, no
//       engine limits, every changed stock row shipped under its alias and listed in "overrides", the ADDS manifest
//       decodes as a Boot manifest holding exactly the shipped rows
//   D   determinism: the same map written twice is the same bytes
//   P   the PC form of the same map is unchanged in shape: no "platform", engine limits kept
//   L1  the PC loader's manifest parser refuses the Quest manifest and reads the PC one
//   T   the Android packfile and texture type literals equal platform::retype of the Win10 ones
//   N   the Quest load name: <name>_lowspec, global_mp plain on the combat and q15t APKs, <level>.quest.kfclvl
//   LH  the shared self-word table: each type's words renamed in synthetic rows, parents and systems kept; V1H on the
//       fixture file (--mutant plant-pc-hash puts the PC level hash in a row)
//   V1F, V2, V4, V6, V7  the file verifier on a map written over the verifier fixture's Quest stock; each
//       --mutant plant-{unlisted-alias,short-row,dangling,twin-differs,pc-row,plain-name} plants one defect its check
//       must report
//   FAM a host family's rows: every level under <name>_lowspec, plain names kept only where stock keeps them; a clone
//       source with no Quest family
#include <echo/assembler/package.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/distribution/engine_mount.hpp>
#include <echo/distribution/kfclvl_format.hpp>
#include <echo/quest/quest_stage.hpp>
#include <cstring>
#include <echo/distribution/map_stock.hpp>
#include <echo/distribution/play.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/platform/platform.hpp>
#include <echo/quest/export_context.hpp>
#include <echo/quest/export_verify.hpp>
#include <echo/quest/platform_corpus.hpp>
#include <echo/quest/quest_map_writer.hpp>

#include "../loader/plugin/map_manifest.hpp"
#include "../tools/quest_export_verify/fixture_corpus.hpp"

#include <cstdio>
#include <deque>
#include <filesystem>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace echo;
namespace fs = std::filesystem;
using quest::AssetKey;

int g_failed = 0;

void check(bool ok, const char* id, const std::string& what) {
    std::printf("%s %s: %s\n", ok ? "PASS" : "FAIL", id, what.c_str());
    if (!ok) ++g_failed;
}

std::string hex16(u64 v) {
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(v));
    return text;
}

constexpr u64 kNewType = 0x1111, kNewName = 0x2222;         // a key the stock lacks: an ADDS row
// A stock key with other bytes: alias + override. The type is a stock one because the PC loader refuses an override
// of any other type; this one has no Android twin, so both platforms write it unchanged.
const u64 kChangedType = static_cast<u64>(rad_hash("CR15TriggerCRWin10"));
constexpr u64 kChangedName = 0x4444;
constexpr u64 kSameType = 0x5555, kSameName = 0x6666;       // a stock key with the stock bytes: not shipped

class FixtureStock final : public dist::MapStock {
public:
    std::map<std::pair<u64, u64>, std::vector<u8>> rows;
    bool contains(u64 type, u64 name) const noexcept override { return rows.contains({type, name}); }
    Result<bool> same_bytes(u64 type, u64 name, std::span<const u8> bytes) const override {
        const std::vector<u8>& stock = rows.at({type, name});
        return std::equal(stock.begin(), stock.end(), bytes.begin(), bytes.end());
    }
    bool session_held(u64, u64) const noexcept override { return false; }
    std::optional<dist::StockLevelInfo> level(std::string_view) const override { return std::nullopt; }
    std::optional<u64> stock_parent(u64 level_hash) const noexcept override {
        return level_hash == static_cast<u64>(rad_hash(kfclvl::kParentLevelName)) ? std::optional<u64>(0) : std::nullopt;
    }
};

class SourceStock final : public dist::MapStock {
public:
    explicit SourceStock(const quest::QuestSource& source) : source_(source) {}
    bool contains(u64 type, u64 name) const noexcept override { return source_.has(quest::AndroidKey{type, name}); }
    Result<bool> same_bytes(u64 type, u64 name, std::span<const u8> bytes) const override {
        Result<std::vector<u8>> stock = source_.read(quest::AndroidKey{type, name});
        if (!stock.has_value()) return std::vector<Diagnostic>(stock.diagnostics().begin(), stock.diagnostics().end());
        return std::ranges::equal(stock.value(), bytes);
    }
    bool session_held(u64, u64) const noexcept override { return false; }
    std::optional<dist::StockLevelInfo> level(std::string_view) const override { return std::nullopt; }
    std::optional<u64> stock_parent(u64 level_hash) const noexcept override {
        return level_hash == static_cast<u64>(rad_hash(kfclvl::kParentLevelName)) ? std::optional<u64>(0) : std::nullopt;
    }

private:
    const quest::QuestSource& source_;
};

std::vector<u8> row_of(const quest::RowSource& source, const AssetKey& key) {
    Result<std::vector<u8>> bytes = source.read(key.first, key.second);
    return bytes.has_value() ? std::move(bytes.value()) : std::vector<u8>{};
}

std::string first_of(const std::vector<std::string>& defects) { return defects.empty() ? std::string("clean") : defects.front(); }

std::vector<u8> words_row(std::size_t size, std::initializer_list<std::pair<std::size_t, u64>> words) {
    std::vector<u8> row(size, 0);
    for (const auto& [at, word] : words) std::memcpy(row.data() + at, &word, sizeof word);
    return row;
}

std::optional<quest::QuestEmitOutput> level_output(const std::vector<std::pair<AssetKey, std::vector<u8>>>& rows) {
    BuilderState builder;
    for (const auto& [key, bytes] : rows)
        builder.add(static_cast<ResourceTypeHash>(key.first), static_cast<ResourceNameHash>(key.second), codecs::level_info_emitter().layout, bytes);
    Result<Package> sealed = seal_package(builder);
    if (!sealed.has_value()) return std::nullopt;
    return quest::QuestEmitOutput{std::move(sealed.value()), {}, {}, {}};
}

// A host family: the map and one copy, each naming the other in its region table, a loader script naming the map, and
// the copy's level row naming the map as its parent.
void run_family_checks() {
    constexpr u64 kLevel = 0x275ADC4C85E7BA74ULL, kRegion = 0xBA31062F2CDBDD6AULL, kScript = 0x8697CB9FAC0AB0AEULL;
    const std::string main_name = "qf_main", copy_name = "qf_host_custom";
    const auto        plain = [](const std::string& name) { return static_cast<u64>(rad_hash(name)); };
    const u64         main = plain(main_name), copy = plain(copy_name);

    std::vector<std::pair<AssetKey, std::vector<u8>>> copy_rows{{{kLevel, copy}, words_row(0x70, {{0x10, main}, {0x68, copy}})},
                                                                {{kRegion, copy}, words_row(64, {{8, main}})},
                                                                {{kScript, 0x99}, words_row(64, {{16, main}})}};
    std::vector<quest::QuestEmitOutput> levels;
    for (const auto& rows : {std::vector<std::pair<AssetKey, std::vector<u8>>>{{{kLevel, main}, words_row(0x70, {{0x10, kfclvl::kParentLevelHash}, {0x68, main}})},
                                                                               {{kRegion, main}, words_row(64, {{8, copy}})}},
                             copy_rows}) {
        if (std::optional<quest::QuestEmitOutput> level = level_output(rows)) levels.push_back(std::move(*level));
    }
    check(levels.size() == 2, "FAM", "the family's two levels are sealed");
    if (levels.size() != 2) return;

    const std::vector<std::string>  names{main_name, copy_name};
    const quest::QuestExportContext no_data{};
    const quest::QuestMapStock      stock(no_data);
    quest::QuestMapRequest          request;
    request.map.name = main_name;
    request.map.parent.clear();   // there is no Quest data here to look a parent up in
    request.map.clone_source = "zz_nofamily_arena";
    request.levels = levels;
    request.level_names = names;
    dist::MapFile                       map;
    std::deque<std::vector<u8>>         renamed_rows;
    std::vector<quest::ConversionEntry> notes;
    const Status gathered = quest::gather_quest_map(request, stock, map, renamed_rows, &notes);
    const auto   row = [&](u64 type, u64 name) {
        const auto at = std::ranges::find_if(map.resources, [&](const dist::MapResource& r) { return r.type_hash == type && r.resource_hash == name; });
        return at == map.resources.end() ? std::span<const u8>() : at->bytes;
    };
    bool loads = gathered.ok();
    for (const std::string& name : names) {
        const u64 loaded = plain(name + "_lowspec");
        loads = loads && quest::holds_word(row(kLevel, loaded), loaded) && row(kLevel, plain(name)).empty() && row(kRegion, plain(name)).empty();
    }
    check(loads, "FAM", "a host family exports, and every level a region table or script asks for has a <name>_lowspec level row (" +
                            (gathered.ok() ? std::string("ok") : gathered.diagnostics().front().message) + ")");
    check(quest::holds_word(row(kRegion, plain(copy_name + "_lowspec")), main) && quest::holds_word(row(kScript, 0x99), main), "FAM",
          "the region table and the loader script keep the plain name, as the stock ones do");
    check(gathered.ok() && map.clone_source.empty() && notes.size() == 1 && notes[0].rule == "QS.F15.CLONE_SOURCE_PC_ONLY", "FAM",
          "a clone source with no Quest family is left out with one report entry");

    copy_rows.push_back({{kNewType, kNewName}, words_row(64, {{8, copy}})});
    std::optional<quest::QuestEmitOutput> stray = level_output(copy_rows);
    if (stray) levels[1] = std::move(*stray);
    request.levels = levels;
    const Status refused = quest::gather_quest_map(request, stock, map, renamed_rows, nullptr);
    check(stray && !refused.ok() && refused.diagnostics().front().code == "QUEST.MAP.PC_LEVEL_HASH", "FAM",
          "any other row naming a family copy by its PC name is refused");
}

std::string manifest_of(const fs::path& file) {
    const Result<std::string> manifest = dist::read_map_manifest(file);
    return manifest.has_value() ? manifest.value() : std::string();
}

bool has(std::string_view text, std::string_view needle) { return text.find(needle) != std::string_view::npos; }

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: quest_map_file_tests <scratch> [--mutant quest-map-overrides-global|loader-loads-android|plant-...]\n");
        return 2;
    }
    const fs::path scratch = fs::absolute(argv[1]);
    std::string plant;
    for (int i = 2; i + 1 < argc; ++i) {
        const std::string a = argv[i], m = argv[i + 1];
        if (a != "--mutant") continue;
        if (m.starts_with("plant-")) plant = m;
        if (m == "quest-map-overrides-global") perf::set_mutants(m);
        if (m == "loader-loads-android") maploader::accept_any_platform_for_test(true);
    }
    std::error_code ec;
    if (fs::exists(scratch, ec) && !fs::exists(scratch / ".echoconstruct-scratch", ec)) {
        std::printf("FAIL setup: %s exists without the scratch marker; refusing to clear it\n", path_utf8(scratch).c_str());
        return 1;
    }
    if (fs::exists(scratch, ec)) (void)quest::remove_scratch_dir(scratch);   // the fixture's stock is read-only
    fs::create_directories(scratch, ec);
    (void)fs_bytes::write_all_bytes(scratch / ".echoconstruct-scratch", {});

    const std::vector<u8> fresh(64, 0x5A), stock_bytes(48, 0x11), changed(48, 0x22);
    FixtureStock stock;
    stock.rows[{kChangedType, kChangedName}] = stock_bytes;
    stock.rows[{kSameType, kSameName}] = stock_bytes;

    dist::MapFile map;
    map.name = "qb_quest_map";
    map.gametypes = {"echo_arena"};
    map.resources = {{kNewType, kNewName, fresh}, {kChangedType, kChangedName, changed}, {kSameType, kSameName, stock_bytes}};
    map.engine_limits = {6, 16, 0x4000};

    // N: the name the Quest client loads (CR15Game::LoadLevelName appends _lowspec; nEVR keeps global_mp plain on the
    // combat and q15t APKs). The stock pair pins that the append is a rad_hash continuation.
    using quest::QuestApk;
    const u64 arena_lowspec = 0x7691D78D414C5701ULL;
    check(quest::quest_load_name("mpl_arena_a", QuestApk::Standard) == "mpl_arena_a_lowspec" &&
              static_cast<u64>(rad_hash("mpl_arena_a_lowspec")) == arena_lowspec &&
              quest::quest_load_hash(static_cast<u64>(rad_hash("mpl_arena_a")), QuestApk::Standard) == arena_lowspec &&
              quest::quest_load_name("mpl_arena_a", QuestApk::CombatOrQ15t) == "mpl_arena_a_lowspec",
          "N", "every requested level loads as <name>_lowspec, and the hash of the append is the continued hash");
    check(quest::quest_load_name(kfclvl::kParentLevelName, QuestApk::Standard) == std::string(kfclvl::kParentLevelName) + "_lowspec" &&
              quest::quest_load_name(kfclvl::kParentLevelName, QuestApk::CombatOrQ15t) == kfclvl::kParentLevelName &&
              quest::quest_load_hash(kfclvl::kParentLevelHash, QuestApk::CombatOrQ15t) == kfclvl::kParentLevelHash &&
              quest::quest_load_hash(kfclvl::kParentLevelHash, QuestApk::Standard) ==
                  static_cast<u64>(rad_hash(std::string(kfclvl::kParentLevelName) + "_lowspec")),
          "N", "global_mp keeps its plain name on the combat and q15t APKs only");
    check(quest::is_quest_load_name("qb_x_lowspec") && quest::is_quest_load_name(kfclvl::kParentLevelName) && !quest::is_quest_load_name("qb_x") &&
              quest::quest_map_file_name("qb_x_lowspec") == "qb_x_lowspec.quest.kfclvl" &&
              kfclvl::is_quest_map_file_name(path_from_utf8(quest::quest_map_file_name("qb_x_lowspec")).native()),
          "N", "the Quest package is <map>_lowspec.quest.kfclvl, a name every PC loader refuses");

    // LH: the self words of a level's own rows, one table for both writers and the verifier.
    {
        const auto put = [](std::vector<u8>& b, std::size_t at, u64 v) { std::memcpy(b.data() + at, &v, sizeof v); };
        const auto get = [](const std::vector<u8>& b, std::size_t at) { u64 v = 0; std::memcpy(&v, b.data() + at, sizeof v); return v; };
        const u64 pc = static_cast<u64>(rad_hash("qb_lh")), ls = quest::quest_load_hash(pc, QuestApk::Standard), parent = kfclvl::kParentLevelHash;
        bool pinned = !quest::level_self_word_types().empty();
        for (const quest::LevelSelfWordType& t : quest::level_self_word_types())
            pinned = pinned && platform::retype(t.win10_type, platform::Platform::Android) == t.android_type;
        check(pinned, "LH", "the self-word types are the Android twins of CGameLevelResource, CComponentSpaceResource, carchiveresource, COccluderMeshCR");

        std::vector<u8> level(0x70, 0);
        put(level, 0x10, parent);
        put(level, 0x68, pc);
        const auto level_out = quest::rename_level_row(0x275ADC4C85E7BA74ULL, level, pc, ls);
        check(level_out && get(*level_out, 0x68) == ls && get(*level_out, 0x10) == parent && !quest::holds_word(*level_out, pc), "LH",
              "CGameLevelResource: +0x68 takes the _lowspec hash and the parent at +0x10 stays plain");

        std::vector<u8> space(0x60, 0);
        put(space, 0x00, pc);
        put(space, 0x38, 2);
        put(space, 0x40, 0x1111);
        put(space, 0x48, pc);
        put(space, 0x50, 0x2222);
        put(space, 0x58, pc);
        const auto space_out = quest::rename_level_row(0x6D2EC8E751E8B976ULL, space, pc, ls);
        check(space_out && get(*space_out, 0) == ls && get(*space_out, 0x48) == ls && get(*space_out, 0x58) == ls && get(*space_out, 0x40) == 0x1111 &&
                  get(*space_out, 0x50) == 0x2222 && !quest::holds_word(*space_out, pc),
              "LH", "CComponentSpaceResource: the identity word and each entry's level word, never the system keys");

        std::vector<u8> occluder(56 + 48, 0);
        put(occluder, 8, 48);
        put(occluder, 40, 1);
        put(occluder, 48, 1);
        put(occluder, 56 + 32, pc);
        const auto occluder_out = quest::rename_level_row(0xDCC79AAFF1D60454ULL, occluder, pc, ls);
        check(occluder_out && get(*occluder_out, 56 + 32) == ls && !quest::holds_word(*occluder_out, pc), "LH",
              "COccluderMeshCR: a mesh_resource that names the level's own mesh");

        quest::ArchiveList list;
        list.dependencies = {parent};
        list.entries = {{0x1234, pc}, {0x1234, 0x5678}};
        const std::vector<u8> archive = quest::encode_archive_list(list);
        const auto archive_out = quest::rename_level_row(0x004C5273BE3EAB58ULL, archive, pc, ls);
        const auto decoded = archive_out ? quest::decode_archive_list(*archive_out) : std::nullopt;
        check(decoded && decoded->entries.size() == 2 && decoded->entries[0].second == ls && decoded->entries[1].second == 0x5678 &&
                  decoded->dependencies == list.dependencies && !quest::holds_word(*archive_out, pc),
              "LH", "carchiveresource: the load-list entries that name the level, in order; the dependencies stay");
        const std::vector<u8> unaligned{0, 0, 0, static_cast<u8>(pc), static_cast<u8>(pc >> 8), static_cast<u8>(pc >> 16), static_cast<u8>(pc >> 24),
                                        static_cast<u8>(pc >> 32), static_cast<u8>(pc >> 40), static_cast<u8>(pc >> 48), static_cast<u8>(pc >> 56)};
        check(quest::holds_word(unaligned, pc) && !quest::holds_word(unaligned, ls), "LH", "the PC-hash scan finds the word at any byte offset");
    }

    const fs::path quest_file = scratch / "quest" / "qb_quest_map" / quest::quest_map_file_name("qb_quest_map");
    fs::create_directories(quest_file.parent_path(), ec);
    const Status wrote = dist::write_map_file(map, stock, quest::android_map_platform(), quest_file);
    check(wrote.ok() && fs::is_regular_file(quest_file, ec), "V1", "the Quest map file is written through the one map writer");
    const std::string json = manifest_of(quest_file);
    check(!json.empty(), "V1", "it is a format-2 map file whose manifest reads back");

    const std::optional<std::string> platform = kfclvl::manifest_platform(json);
    const std::size_t platform_at = json.rfind("\"platform\"");
    check(platform == "android" && platform_at != std::string::npos && platform_at > json.rfind("\"thumbnail\"") &&
              json.find('"', json.find("\"android\"", platform_at) + 9) == std::string::npos,
          "V1", "\"platform\": \"android\" is the manifest's last key");
    check(has(json, "\"" + std::string(kfclvl::kOverlayAndroidDir) + "manifests/") && has(json, std::string(kfclvl::kOverlayAndroidDir) + "packages/") &&
              !has(json, "win10") && !has(json, "overlay/scripts/") && has(json, "\"scripts\": []"),
          "V1", "the members are under overlay/pkg/rad15/android/ only, and there are no scripts");
    check(!has(json, "\"engine_limits\""), "V1", "the PC engine limits are not written");

    const Result<keys::MapScopedKey> alias = keys::override_alias(map.name, kChangedName);
    const std::string alias_hex = alias.has_value() ? hex16(static_cast<u64>(alias.value().hash)) : std::string("none");
    const std::string override_row = "{\"type\": \"" + hex16(kChangedType) + "\", \"name\": \"" + hex16(kChangedName) + "\", \"alias\": \"" + alias_hex + "\"}";
    const std::string adds = json.substr(json.find("\"adds\""), json.find("\"overrides\"") - json.find("\"adds\""));
    check(has(json, override_row) && has(adds, "\"name\": \"" + alias_hex + "\"") && !has(adds, "\"name\": \"" + hex16(kChangedName) + "\"") &&
              has(adds, "\"name\": \"" + hex16(kNewName) + "\"") && !has(adds, "\"name\": \"" + hex16(kSameName) + "\""),
          "V1", "a changed Quest stock row ships under its alias with an override entry; its stock name is not an ADDS row; an unchanged one is not shipped");

    // The ADDS manifest is a Boot manifest of exactly the shipped rows (built by the Android package builder itself).
    std::vector<dist::Member>     overlay;
    const dist::ShippedRow        row{kNewType, kNewName, fresh};
    const Result<dist::BuiltPackage> built =
        quest::android_map_platform().build_package(std::span(&row, 1), static_cast<u64>(rad_hash(map.name)), scratch, overlay);
    bool boot = false;
    if (built.has_value() && overlay.size() == 2) {
        const Result<quest::ManifestFile> file = quest::unwrap_manifest_file(overlay[0].bytes);
        const Result<dist::ManifestPayload> payload =
            file.has_value() ? dist::read_manifest_payload(file.value().payload, platform::Platform::Android) : Result<dist::ManifestPayload>(std::vector<Diagnostic>{});
        boot = payload.has_value() && payload.value().variant == dist::ManifestVariant::Boot && payload.value().manifest.resources.size() == 1 &&
               payload.value().manifest.resources[0].type_hash == kNewType && payload.value().manifest.resources[0].size == fresh.size() &&
               payload.value().manifest.package_count == 1;
    }
    check(boot, "V1", "the Android ADDS manifest decodes as a Boot manifest holding the shipped row");

    const fs::path again = scratch / "again" / quest::quest_map_file_name("qb_quest_map");
    fs::create_directories(again.parent_path(), ec);
    const Status rewrote = dist::write_map_file(map, stock, quest::android_map_platform(), again);
    const Result<std::vector<u8>> first = fs_bytes::read_all_bytes(quest_file), second = fs_bytes::read_all_bytes(again);
    check(rewrote.ok() && first.has_value() && second.has_value() && first.value() == second.value(), "D", "the same map gives the same Quest bytes twice");

    const Result<std::vector<u8>> pc = dist::build_map_file(map, stock, dist::win10_map_platform(), scratch);
    const fs::path pc_file = scratch / "qb_quest_map.kfclvl";
    const bool pc_saved = pc.has_value() && fs_bytes::write_all_bytes(pc_file, pc.value()).ok();
    const std::string pc_json = pc_saved ? manifest_of(pc_file) : std::string();
    check(!pc_json.empty() && !kfclvl::manifest_platform(pc_json) && has(pc_json, "\"engine_limits\"") && has(pc_json, "overlay/pkg/rad15/win10/"),
          "P", "the PC form of the same map has no platform key and keeps its engine limits");

    maploader::MapManifest parsed;
    std::string            error;
    const bool quest_loads = maploader::parse_map_manifest(json, parsed, error);
    check(!quest_loads && has(error, "Quest map file"), "L1", "the PC loader refuses the Quest manifest (" + (quest_loads ? std::string("it loaded") : error) + ")");
    const bool pc_loads = maploader::parse_map_manifest(pc_json, parsed, error);
    check(pc_loads, "L1", "the PC loader reads the PC manifest (" + (pc_loads ? std::string("it loaded") : error) + ")");

    // T: the Android types the writer repoints packfiles and textures to are the swap table's (platform::retype).
    check(platform::retype(kfclvl::kTypeRawTexturePackfile, platform::Platform::Android) == kfclvl::kTypeRawTexturePackfileAndroid &&
              platform::retype(kfclvl::kTypeTexture, platform::Platform::Android) == kfclvl::kTypeTextureAndroid,
          "T", "the Android packfile and texture types equal platform::retype of the Win10 ones");
    const std::optional<u64> cache_type = platform::retype(kfclvl::kTypeRawTexturePackfileCache, platform::Platform::Android);
    check((!cache_type || *cache_type == kfclvl::kTypeRawTexturePackfileCacheAndroid) &&
              static_cast<u64>(rad_hash("RawTexturePackfileWin10_cache")) == kfclvl::kTypeRawTexturePackfileCache &&
              static_cast<u64>(rad_hash("RawTexturePackfileAndroid_cache")) == kfclvl::kTypeRawTexturePackfileCacheAndroid,
          "T", "the Android packfile cache type is the Win10 one's name with the Android suffix (the swap table has no row for it)");

    // V1F-V7 on a file written over a real Quest stock: the verifier fixture's two-row Quest data.
    const quest::fixture::Types types = quest::fixture::pick_types();
    quest::fixture::Corpus      corpus;
    const bool                  fixture_written = quest::fixture::write_corpus(corpus, scratch / "fx_quest_data", scratch / "fx_export", {});
    Result<quest::QuestSource>  opened = quest::QuestSource::open(corpus.quest_data);
    check(fixture_written && opened.has_value(), "V0", "the fixture Quest data opens");
    if (fixture_written && opened.has_value()) {
        const auto  stock_data = std::make_shared<const quest::QuestSource>(std::move(opened.value()));
        SourceStock over(*stock_data);
        const AssetKey changed_key{types.a_q, 0x60}, same_key{types.c_q, 0x50}, new_key{types.a_q, 0x70};
        const std::vector<u8> stock_row = row_of(*quest::quest_row_source(stock_data), same_key);
        std::vector<u8>       new_row;
        for (const u64 named : {u64{0x50}, plant == "plant-dangling" ? u64{0x99} : u64{0x60}}) {
            for (int i = 0; i < 8; ++i) new_row.push_back(static_cast<u8>(named >> (8 * i)));
        }
        if (plant == "plant-pc-hash") {
            const u64 pc_level = static_cast<u64>(rad_hash("qb_fx_map"));
            for (int i = 0; i < 8; ++i) new_row.push_back(static_cast<u8>(pc_level >> (8 * i)));
        }
        const std::vector<u8> changed_row(8, 0x77);
        const std::vector<u64> pc_names{0x50, 0x60, 0x70, 0x99};

        dist::MapFile fx_map;
        fx_map.name = plant == "plant-plain-name" ? "qb_fx_map" : "qb_fx_map_lowspec";
        fx_map.gametypes = {"echo_arena"};
        fx_map.resources = {{new_key.first, new_key.second, new_row}, {changed_key.first, changed_key.second, changed_row}, {same_key.first, same_key.second, stock_row}};
        const std::vector<u8> pc_row(16, 0x33);
        constexpr u64         kLevelTypeWin10 = 0xE8E38D7781A338A6ULL;   // CGameLevelResourceWin10: it has an Android swap
        if (plant == "plant-pc-row") fx_map.resources.push_back({kLevelTypeWin10, 0x71, pc_row});
        const fs::path fx_file = scratch / "fx_out" / "quest" / fx_map.name / quest::quest_map_file_name(fx_map.name);
        const fs::path fx_twin = scratch / "fx_twin" / quest::quest_map_file_name(fx_map.name);
        fs::create_directories(fx_file.parent_path(), ec);
        fs::create_directories(fx_twin.parent_path(), ec);
        const Status fx_wrote = dist::write_map_file(fx_map, over, quest::android_map_platform(), fx_file);
        std::vector<u8> twin_row = new_row;
        if (plant == "plant-twin-differs") {
            twin_row.back() ^= 1;
            fx_map.resources[0].bytes = twin_row;
        }
        const Status twin_wrote = dist::write_map_file(fx_map, over, quest::android_map_platform(), fx_twin);

        Result<quest::QuestMapContents> read = quest::read_quest_map_file(fx_file);
        check(fx_wrote.ok() && twin_wrote.ok() && read.has_value(), "V1F", "the map file over the fixture stock is written and reads back as a map file");
        if (read.has_value()) {
            const auto              contents = std::make_shared<const quest::QuestMapContents>(std::move(read.value()));
            quest::QuestMapContents tampered = *contents;
            if (plant == "plant-unlisted-alias" && !tampered.overrides.empty()) tampered.overrides.front().second ^= 1;
            const std::vector<std::string> container = quest::verify_map_container(tampered);
            check(container.empty() && contents->overrides.size() == 1, "V1F",
                  "the file's container is clean: zip rules, android members, a Boot ADDS manifest, the one override's alias an ADDS row, "
                  "no PC row, the level named <map>_lowspec (" + first_of(container) + ")");

            const std::unique_ptr<quest::RowSource> source = quest::map_file_source(stock_data, contents);
            quest::QuestMapContents listed = *contents;
            if (plant == "plant-short-row" && !listed.adds.resources.empty()) listed.adds.resources.front().size += 1;
            const std::vector<std::string> reopen = quest::verify_map_reopen(*source, listed);
            check(reopen.empty(), "V2", "every ADDS row reads back at its listed size through the map file source (" + first_of(reopen) + ")");
            check(row_of(*source, changed_key) == changed_row && row_of(*source, same_key) == stock_row && row_of(*source, new_key) == new_row,
                  "V2", "the source serves the changed stock key from its alias, the unchanged one from the stock, and the new row from the map");

            const std::vector<std::string> own_level = quest::verify_map_own_level(*source, *contents);
            check(own_level.empty(), "LH", "no row of the Quest package holds the PC level hash (" + first_of(own_level) + ")");

            const std::vector<std::string> refs = quest::verify_map_references(*stock_data, *source, *contents, pc_names);
            check(refs.empty(), "V4", "a PC name in the map's rows names a stock or ADDS row (" + first_of(refs) + ")");

            std::vector<AssetKey> expected{changed_key, new_key};
            std::ranges::sort(expected);
            check(quest::written_map_index(*contents) == expected, "V6", "the map's written index maps the alias row back to its stock key and skips the unchanged row");

            const std::vector<std::string> same = quest::verify_map_determinism(fx_file, fx_twin);
            check(same.empty(), "V7", "the same map written twice over the stock is the same file (" + first_of(same) + ")");
        }
    }

    run_family_checks();

    std::printf("%s\n", g_failed == 0 ? "quest_map_file_tests: all passed" : "quest_map_file_tests: FAILED");
    return g_failed == 0 ? 0 : 1;
}
