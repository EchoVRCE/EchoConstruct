#include "host_maploader_test.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <echo/distribution/kfclvl_format.hpp>

#include "link_hook.hpp"
#include "map_loader.hpp"
#include "../script-host/host.hpp"
#include "../script-host/link.hpp"
#include "../script-host/platform.hpp"
#include "miniz.h"
#include "sha256.hpp"
#include "stock_levels.hpp"

using namespace echo::maploader;
namespace kf2 = echo::kfclvl::format2;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

namespace {

MapLoaderTally g;

void check(bool ok, const std::string& what) {
    ++g.checks;
    if (!ok) {
        ++g.failures;
        std::printf("\n  FAIL  %s", what.c_str());
    }
}

const std::filesystem::path kRepo = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path();

constexpr u64 T1 = 0x012B9CC38A29755Aull;          // CR15NetGhostLODCRWin10, a corpus type
constexpr u64 kStockName = 0x2222222222222222ull;  // one stock resource two maps override
constexpr u64 kStockScript = 0x5555555555555555ull;
constexpr u64 kGlobalMp = 0x3F9915D3001DC28Eull;
constexpr u64 kArenaA = 0x576ED3F8428EBC4Bull;
constexpr u64 kWarRoom = 0x08A1AF9E108DEF0Bull;
constexpr u64 kMenuInGame = 0x4D82118C7C91B6BBull;
constexpr u64 kMenuMaster = 0xAC360E41E4EDE056ull;
constexpr u64 kRulesKey = 0x12220D7A60D8F9C3ull;   // mp_arena_rules
constexpr u64 kAlphaLevel = 0xA000000000000001ull;
constexpr u64 kBetaLevel = kFixtureBetaLevel;

std::string sha_of(const std::string& bytes) {
    Sha256 s;
    s.update(bytes.data(), bytes.size());
    return s.hex_digest();
}
// 64 copies of c when it is a hex digit, else of a hex digit derived from it.
std::string fake_sha(char c) {
    const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    return std::string(64, hex ? c : "0123456789abcdef"[static_cast<unsigned char>(c) % 16]);
}
std::wstring widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }

// Most fixtures hold made-up script DLLs. A harness accepts those the fixtures wrote, as the reviewed list would.
std::deque<std::string>  g_fixture_shas;
std::vector<ReviewedDll> g_fixture_dlls;

struct Row {
    u64         type, name;
    std::string sha;
    u64         size = 4;
};
struct Script {
    u64         asset;
    bool        is_override;
    std::string bytes;
};
struct MapSpec {
    std::string                      name;
    u64                              level = 0;
    u64                              package = 0;
    std::vector<Row>                 rows;
    int                              parts = 1;
    std::vector<kf2::OverrideEntry>  overrides;
    std::vector<kf2::ConfigRedirect> config;
    std::vector<Script>              scripts;
    u64                              parent = kGlobalMp;
    bool                             replaces = false;
    u64                              clone_source = 0;
    int                              loader_min = 2, loader_max = 2;
    std::string                      file_name;           // default <name>.kfclvl
    std::wstring                     folder;              // under <root>\maps, e.g. L".testmap"
    bool                             no_adds = false;
    std::string                      corrupt_member_sha;  // member whose sha manifest.json misstates
    std::string                      empty_member;        // member written with 0 bytes
    std::pair<std::string, u64>      misstated;           // member whose size manifest.json misstates
    std::string                      engine_limits_json;
    std::string                      raw_json;            // manifest.json verbatim (other formats)
    std::string                      scripts_json;        // "scripts" rows verbatim, instead of `scripts`
    std::vector<std::pair<u64, std::string>> programs;    // asset, .ecsp bytes
    bool                             real_manifest = false;   // the package manifest lists `rows`
};

constexpr std::size_t kSmallBlock = 200;   // so that rows lie across two blocks

// A package manifest as src/distribution/engine_mount.cpp writes it.
std::string package_manifest(const std::vector<Row>& rows) {
    const auto put = [](std::string& s, auto value) { s.append(reinterpret_cast<const char*>(&value), sizeof value); };
    std::string tables(192, '\0');
    const u64   count = rows.size();
    std::memcpy(tables.data() + 56, &count, 8);
    std::memcpy(tables.data() + 120, &count, 8);
    for (const std::size_t rest : {16u, 24u}) {
        for (const Row& r : rows) {
            put(tables, r.type);
            put(tables, r.name);
            tables.append(rest, '\0');
        }
    }
    std::string file("ZSTD\x10\0\0\0", 8);
    put(file, static_cast<u64>(tables.size()));
    put(file, u64{0});
    file.append("\x28\xB5\x2F\xFD\x80\x48", 6);
    put(file, static_cast<std::uint32_t>(tables.size()));
    for (std::size_t at = 0; at < tables.size(); at += kSmallBlock) {
        const std::string block = tables.substr(at, kSmallBlock);
        const auto header = static_cast<std::uint32_t>(block.size() << 3 | (at + kSmallBlock >= tables.size() ? 1 : 0));
        file.append(reinterpret_cast<const char*>(&header), 3);
        file += block;
    }
    return file;
}

// The keys such a manifest lists, by its resource table.
std::set<std::pair<u64, u64>> manifest_keys(const std::string& file) {
    std::string tables;
    for (std::size_t at = 34; at + 3 < file.size(); at += 3 + kSmallBlock) tables += file.substr(at + 3, kSmallBlock);
    std::set<std::pair<u64, u64>> keys;
    u64 count = 0;
    if (tables.size() >= 192) std::memcpy(&count, tables.data() + 56, 8);
    for (u64 r = 0; r < count; ++r) {
        u64 key[2];
        std::memcpy(key, tables.data() + 192 + r * 32, sizeof key);
        keys.emplace(key[0], key[1]);
    }
    return keys;
}

std::string member_bytes(const std::string& map, const std::string& member) { return map + ":" + member; }

bool write_bytes(const std::wstring& path, const void* data, std::size_t size) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD done = 0;
    const bool ok = WriteFile(h, data, static_cast<DWORD>(size), &done, nullptr) && done == size;
    CloseHandle(h);
    return ok;
}

std::string read_bytes(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return "<missing>";
    LARGE_INTEGER size{};
    GetFileSizeEx(h, &size);
    std::string bytes(static_cast<std::size_t>(size.QuadPart), '\0');
    DWORD got = 0;
    ReadFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &got, nullptr);
    CloseHandle(h);
    bytes.resize(got);
    return bytes;
}

std::string read_file(const std::string& ascii_path) { return read_bytes(widen(ascii_path)); }

std::wstring map_file_path(const std::wstring& root, const MapSpec& m) {
    std::wstring dir = root + L"\\maps";
    if (!m.folder.empty()) dir += L"\\" + m.folder;
    return dir + L"\\" + widen(m.file_name.empty() ? m.name + ".kfclvl" : m.file_name);
}

void write_map(const std::wstring& root, MapSpec m) {
    std::vector<std::pair<std::string, std::string>> members;
    const std::string overlay(echo::kfclvl::kOverlayPlatformDir);
    std::sort(m.rows.begin(), m.rows.end(), [](const Row& a, const Row& b) { return std::pair(a.type, a.name) < std::pair(b.type, b.name); });
    std::sort(m.overrides.begin(), m.overrides.end(),
              [](const auto& a, const auto& b) { return std::pair(a.type, a.name) < std::pair(b.type, b.name); });
    if (!m.no_adds) {
        members.push_back({overlay + "manifests/" + hash16(m.package), ""});
        for (int i = 0; i < m.parts; ++i) members.push_back({overlay + "packages/" + hash16(m.package) + "_" + std::to_string(i), ""});
    }
    for (auto& [path, bytes] : members) bytes = path == m.empty_member ? std::string() : member_bytes(m.name, path);
    if (m.real_manifest) members[0].second = package_manifest(m.rows);

    std::string scripts = m.scripts_json;
    for (const Script& s : m.scripts) {
        g_fixture_dlls.push_back({g_fixture_shas.emplace_back(sha_of(s.bytes)), "fixture"});
        members.push_back({std::string(echo::kfclvl::kOverlayScriptsDir) + hash16(s.asset) + ".dll", s.bytes});
        scripts += std::string(scripts.empty() ? "" : ",") + "{\"asset\":\"" + hash16(s.asset) + "\",\"role\":\"" +
                   (s.is_override ? "override" : "add") + "\",\"size\":" + std::to_string(s.bytes.size()) +
                   ",\"sha256\":\"" + sha_of(s.bytes) + "\"}";
    }
    for (const auto& [asset, bytes] : m.programs) {
        members.push_back({program_member(asset), bytes});
        scripts += std::string(scripts.empty() ? "" : ",") + "{\"asset\":\"" + hash16(asset) + "\",\"kind\":\"program\",\"sha256\":\"" +
                   sha_of(bytes) + "\"}";
    }
    std::string member_list;
    for (const auto& [path, bytes] : members) {
        const std::string sha = path == m.corrupt_member_sha ? fake_sha('0') : sha_of(bytes);
        member_list += std::string(member_list.empty() ? "" : ",") + "{\"path\":\"" + path +
                       "\",\"size\":" + std::to_string(path == m.misstated.first ? m.misstated.second : bytes.size()) + ",\"sha256\":\"" + sha + "\"}";
    }
    std::string rows;
    for (const Row& r : m.rows) {
        rows += std::string(rows.empty() ? "" : ",") + "{\"type\":\"" + hash16(r.type) + "\",\"name\":\"" +
                hash16(r.name) + "\",\"size\":" + std::to_string(r.size) + ",\"sha256\":\"" + r.sha + "\"}";
    }
    std::string overrides;
    for (const auto& o : m.overrides) {
        overrides += std::string(overrides.empty() ? "" : ",") + "{\"type\":\"" + hash16(o.type) + "\",\"name\":\"" +
                     hash16(o.name) + "\",\"alias\":\"" + hash16(o.alias) + "\"}";
    }
    std::string config;
    for (const auto& c : m.config) {
        config += std::string(config.empty() ? "" : ",") + "{\"key\":\"" + hash16(c.key) + "\",\"alias\":\"" +
                  hash16(c.alias) + "\"}";
    }
    const std::string adds = m.no_adds ? "null"
                                       : "{\"package\":\"" + hash16(m.package) + "\",\"parts\":" + std::to_string(m.parts) +
                                             ",\"rows\":[" + rows + "]}";
    const std::string json =
        !m.raw_json.empty()
            ? m.raw_json
            : "{\"format\":2,\"name\":\"" + m.name + "\",\"level_hash\":\"" + hash16(m.level) +
                  "\",\"parent\":\"r14_glb_global_mp\",\"parent_hash\":\"" + hash16(m.parent) +
                  "\",\"gametypes\":[\"social_2.0\"],\"author\":\"t\\u00e9st\",\"version\":\"1\",\"loader_min\":" +
                  std::to_string(m.loader_min) + ",\"loader_max\":" + std::to_string(m.loader_max) +
                  ",\"replaces_stock\":" + (m.replaces ? "true" : "false") +
                  ",\"clone_source_hash\":\"" + hash16(m.clone_source) + "\",\"adds\":" + adds + ",\"overrides\":[" + overrides +
                  "],\"config_redirects\":[" + config + "],\"scripts\":[" + scripts + "],\"members\":[" + member_list +
                  "],\"thumbnail\":\"\"" +
                  (m.engine_limits_json.empty() ? std::string() : ",\"engine_limits\":" + m.engine_limits_json) + "}";

    const std::wstring file = map_file_path(root, m);
    CreateDirectoryW(root.c_str(), nullptr);
    CreateDirectoryW((root + L"\\maps").c_str(), nullptr);
    if (!m.folder.empty()) CreateDirectoryW((root + L"\\maps\\" + m.folder).c_str(), nullptr);

    mz_zip_archive zip{};
    bool ok = mz_zip_writer_init_heap(&zip, 0, 0) &&
              mz_zip_writer_add_mem(&zip, "manifest.json", json.data(), json.size(), MZ_DEFAULT_LEVEL);
    bool store = true;   // alternate STORE and DEFLATE: the loader must read both
    for (const auto& [path, bytes] : members) {
        ok = ok && mz_zip_writer_add_mem(&zip, path.c_str(), bytes.data(), bytes.size(),
                                         store ? MZ_NO_COMPRESSION : MZ_DEFAULT_LEVEL);
        store = !store;
    }
    void*       archive = nullptr;
    std::size_t archive_size = 0;
    ok = ok && mz_zip_writer_finalize_heap_archive(&zip, &archive, &archive_size);
    ok = ok && write_bytes(file, archive, archive_size);
    mz_free(archive);
    mz_zip_writer_end(&zip);
    check(ok, "fixture " + m.name + " written");
}

// alpha and beta both override the same stock resource and the same stock script.
void write_two_maps(const std::wstring& root, bool with_scripts = true) {
    MapSpec alpha{"alpha", kAlphaLevel, 0xA0000000000000AAull, {{T1, 0x0A, fake_sha('a')}}, 2};
    alpha.overrides = {{T1, kStockName, 0x0A}};
    if (with_scripts) alpha.scripts = {{kStockScript, true, "alpha-stock-script"}};
    write_map(root, alpha);
    MapSpec beta{"beta", kBetaLevel, 0xB0000000000000AAull, {{T1, 0x0B, fake_sha('b')}}};
    beta.overrides = {{T1, kStockName, 0x0B}};
    if (with_scripts) beta.scripts = {{kStockScript, true, "beta-stock-script"}, {0xB00000000000C0DEull, false, "beta-new-script"}};
    // The stand-in host sees a request, so DllMain's limits path runs to its guard.
    beta.engine_limits_json = "{\"thread_scratch_mb\":6}";
    write_map(root, beta);
}

MapSpec arena_replacement(const std::string& name, char sha) {
    MapSpec m{name, kArenaA, 0x5A00000000000000ull | static_cast<unsigned char>(sha), {{T1, 0x51, fake_sha(sha)}}};
    m.overrides = {{T1, kStockName, 0x51}};
    m.replaces = true;
    return m;
}

struct FakeProbe final : ResidencyProbe {
    std::set<std::pair<u64, u64>> resident;
    std::set<std::wstring>        modules;
    void        barrier() override {}
    Residency   resource(const OverrideRow& r) override { return resident.count({r.type, r.name}) ? Residency::Resident : Residency::Released; }
    const void* json_entry(u64) override { return nullptr; }
    Residency   module(const std::wstring& path) override { return modules.count(path) ? Residency::Resident : Residency::Released; }
    Residency   program(u64 script) override { return script_host::in_use(script) ? Residency::Resident : Residency::Released; }
};

std::string live_of(const std::vector<std::string>& log) {
    const std::string marker = "loader.live live=";
    for (auto it = log.rbegin(); it != log.rend(); ++it) {
        if (it->rfind(marker, 0) == 0) return it->substr(marker.size());
    }
    return "none";
}

struct Harness {
    std::vector<std::string>  log;
    std::vector<std::wstring> notices;
    MapLoader                 loader;
    FakeProbe                 probe;
    int                       spaces[16]{};

    Harness(const std::wstring& root, const std::wstring& command_line, const std::wstring& stock_scripts = {},
            bool testmap = false) {
        LoaderOptions options{root, command_line, stock_scripts, root + L"\\maps", testmap};
        options.reviewed_dlls = g_fixture_dlls;
        start(options);
    }
    explicit Harness(const LoaderOptions& options) { start(options); }
    void start(const LoaderOptions& options) {
        loader.start(options, [this](std::string_view line) { log.emplace_back(line); },
                     [this](std::wstring line) { notices.push_back(std::move(line)); });
    }
    std::string refused(u64 level) const { return loader.refusal_of(level).value_or(""); }
    bool logged(const std::string& needle) const {
        return std::any_of(log.begin(), log.end(), [&](const std::string& l) { return l.find(needle) != std::string::npos; });
    }
    bool noticed(const std::string& needle) const {
        const std::wstring w = widen(needle);
        return std::any_of(notices.begin(), notices.end(), [&](const std::wstring& n) { return n.find(w) != std::wstring::npos; });
    }
    std::optional<std::size_t> map(const std::string& name) const {
        for (std::size_t i = 0; i < loader.maps().size(); ++i) {
            if (loader.maps()[i].manifest.name == name) return i;
        }
        return std::nullopt;
    }
    std::size_t index(const std::string& name) const {
        if (const auto m = map(name)) return *m;
        std::printf("\nFATAL fixture map \"%s\" was not indexed\n", name.c_str());
        dump();
        std::exit(2);
    }
    std::string serve(const std::string& engine_path, PathKind* kind = nullptr) {
        char out[kEnginePathChars * 3];
        return loader.redirect(engine_path.c_str(), out, sizeof out, kind) ? std::string(out) : std::string();
    }
    std::string serve_script(const std::string& engine_path) {
        char out[kEnginePathChars * 3];
        return loader.script_to_load(engine_path.c_str(), out, sizeof out) == ScriptAnswer::Load ? std::string(out) : std::string();
    }
    // Mounts at `level` and reports every step merged, or rc for `failing`.
    std::string mount(u64 level = kGlobalRootLevel, std::optional<std::size_t> failing = std::nullopt, std::int64_t rc = 0) {
        std::string s;
        for (const MountStep& st : loader.on_level_load(level, true)) {
            s += (s.empty() ? "" : " ") + loader.maps()[st.map].manifest.name + ":add";
            loader.on_mount_result(st, failing == st.map ? rc : 0);
        }
        return s;
    }
    // Each installed map's own level load in turn, in file-name order.
    std::string mount_each() {
        std::string s;
        for (const InstalledMap& m : loader.maps()) {
            const std::string at = mount(m.manifest.level_hash);
            if (!at.empty()) s += (s.empty() ? "" : " ") + at;
        }
        return s;
    }
    Verdict fire(u64 level, Origin origin, int gs) {
        const Verdict v = loader.session()->on_fire({level, origin, &spaces[gs]}, probe);
        loader.session()->on_fire_done(&spaces[gs], probe);
        return v;
    }
    std::string live() const { return live_of(log); }
    void dump() const {
        for (const std::string& l : log) std::printf("\n    | %s", l.c_str());
    }
};

const std::string kData = "C:/Game/_data/5932408047/rad15/win10/";
const std::string kScripts = "C:\\Game\\bin\\win10/scripts/";
const std::string kStockScriptPath = kScripts + hash16(kStockScript) + ".dll";

std::string manifest_path(u64 h) { return kData + "manifests/" + hash16(h); }
std::string part_path(u64 h, int n) { return kData + "packages/" + hash16(h) + "_" + std::to_string(n); }

void remove_tree(const std::wstring& dir) {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void test_adds_and_packages(const std::wstring& root) {
    write_two_maps(root);
    Harness t(root, L"echovr.exe -offline -level alpha -gametype social_2.0");
    check(t.loader.maps().size() == 2 && t.index("alpha") == 0, "two maps indexed, in file-name order");
    check(t.logged("loader.override.armed 2 rows in 2 maps"), "both maps' override rows are armed");
    const MapRedirects* ra = t.loader.redirects(t.index("alpha"));
    check(ra && ra->rows().size() == 1 && ra->rows()[0].name == kStockName && ra->rows()[0].alias == 0x0A &&
              ra->rows()[0].sha[0] == 0xAA && ra->rows()[0].sha[31] == 0xAA,
          "alpha's row: stock key, alias, and the alias row's sha as bytes");
    check(t.serve(kStockScriptPath).empty(), "no override script is served before any map is live");
    check(t.mount() == "alpha:add", "global_root mounts the adds of the map -level names, and nothing else");
    check(t.mount(kBetaLevel) == "beta:add", "beta's adds mount at beta's own level load");
    check(read_file(t.serve(manifest_path(0xA0000000000000AAull))) ==
              member_bytes("alpha", "overlay/pkg/rad15/win10/manifests/a0000000000000aa"),
          "alpha's adds manifest is extracted with its bytes");
    check(read_file(t.serve(part_path(0xA0000000000000AAull, 1))) ==
              member_bytes("alpha", "overlay/pkg/rad15/win10/packages/a0000000000000aa_1"),
          "alpha's part 1 (a DEFLATE member)");
    check(t.serve(part_path(0xA0000000000000AAull, 2)).empty(), "a part past the package's count is not served");
    check(!t.serve(manifest_path(0xB0000000000000AAull)).empty(), "beta's adds are served");
    check(!t.serve("C:/Game/_data/5932408047/rad15/win10/MANIFESTS/A0000000000000AA").empty(), "engine path case does not matter");
    PathKind kind{};
    check(read_file(t.serve(kScripts + "b00000000000c0de.dll", &kind)) == "beta-new-script" && kind == PathKind::Script,
          "beta's added script is served");
    check(t.serve(kScripts + "b00000000000c0df.dll").empty(), "an unknown script passes through");
    check(t.serve(kStockScriptPath).empty(), "mounting does not make an override script live");
    check(t.loader.on_level_load(kBetaLevel, true).empty() && t.loader.on_level_load(kGlobalRootLevel, true).empty(),
          "nothing mounts twice");
    check(!t.logged("loader.overrides") && !t.logged("loader.active"), "no format-1 overrides package or active map remains");
    if (g.failures) t.dump();
}

void test_passthrough(const std::wstring& root) {
    Harness t(root, L"echovr.exe -level alpha");
    check(t.serve(manifest_path(echo::kfclvl::kStockManifestMain)).empty(), "stock boot manifest passes through");
    check(t.serve(part_path(echo::kfclvl::kStockManifestMain, 0)).empty(), "stock package part passes through");
    check(t.serve(kData + "mymanifests/a0000000000000aa").empty(), "a look-alike directory passes through");
    check(t.serve(kData + "manifests/a0000000000000aa.bak").empty(), "a look-alike leaf passes through");
    check(t.serve(kData + "packages/a0000000000000aa_x").empty(), "a non-numeric part passes through");
    check(t.serve("").empty() && !t.loader.redirect(nullptr, nullptr, 0), "empty and null paths pass through");
    t.serve(manifest_path(0xA0000000000000AAull));
    check(t.logged("loader.cache.reused"), "a second process reuses the verified cache");
}

// An override script is served only while its map is live, and a served one is checked at the next PLAY.
void test_override_scripts_follow_live(const std::wstring& root) {
    for (int pass = 0; pass < 2; ++pass) {
        const bool resident = pass == 0;
        Harness t(root, L"echovr.exe -level alpha");
        check(t.logged("loader.session pre-arm alpha.kfclvl (-level alpha)"), "-level alpha pre-arms alpha");
        t.mount();
        check(t.serve(kStockScriptPath).empty(), "pre-armed but not yet live: the stock script passes through");
        check(!t.fire(kMenuInGame, Origin::Api, 1).block && t.live() == "alpha", "the first fire publishes the pre-armed map");
        const std::string alpha_script = t.serve_script(kStockScriptPath);
        check(read_file(alpha_script) == "alpha-stock-script", "the stock script hash loads alpha's DLL while alpha is live");
        if (resident) t.probe.modules.insert(widen(alpha_script));
        check(t.mount(kBetaLevel) == "beta:add", "beta's own level load mounts beta");
        const Verdict v = t.fire(kBetaLevel, Origin::Api, 2);
        if (resident) {
            check(v.block && v.info.played == "alpha" && v.info.kind == BlockInfo::Kind::Conflict,
                  "alpha's served script still loaded at beta's PLAY fire blocks, naming alpha");
            continue;
        }
        check(!v.block && t.live() == "beta", "alpha's script released: beta's PLAY fire continues and beta is live");
        check(read_file(t.serve_script(kStockScriptPath)) == "beta-stock-script", "the stock script now loads beta's DLL");
        t.loader.session()->on_unload(&t.spaces[2]);
        check(t.live() == "none" && t.serve(kStockScriptPath).empty(), "beta's unload withdraws its script too");
        if (g.failures) t.dump();
    }
}

void test_prearm_and_mount_result(const std::wstring& root) {
    write_map(root, arena_replacement("my_arena", 'r'));
    MapSpec war{"my_war_room", kWarRoom, 0x5B000000000000AAull, {{T1, 0x52, fake_sha('w')}}};
    war.replaces = true;
    write_map(root, war);
    {
        Harness t(root, L"echovr.exe -level mpl_arena_a");
        check(t.logged("loader.session pre-arm my_arena.kfclvl (-level mpl_arena_a)"), "a stock -level pre-arms its replacement");
        check(t.logged("loader.map.replaces_stock my_arena.kfclvl mpl_arena_a scope=play") &&
                  t.logged("loader.map.replaces_stock my_war_room.kfclvl mpl_combat_war_room scope=load"),
              "each replacement is logged with its scope");
        t.mount(kGlobalRootLevel, t.index("my_arena"), 5);
        check(t.logged("loader.session my_arena not live: its package did not mount"), "a failed merge is logged");
        check(t.notices.size() == 1 &&
                  t.notices[0] == L"my_arena.kfclvl replaces the level mpl_arena_a, but its files did not load, so the stock "
                                  L"level is played. Install the map again or export it again.",
              "and a replacement whose adds did not merge queues one notice");
        check(!t.fire(kArenaA, Origin::Api, 1).block && t.live() == "none", "it never goes live");
        if (g.failures) t.dump();
    }
    {
        Harness t(root, L"echovr.exe -level my_arena");
        check(t.logged("loader.session pre-arm my_arena.kfclvl (-level my_arena)"), "the map's own name pre-arms it too");
        t.mount();
        check(t.notices.empty(), "a merged replacement queues nothing");
        check(!t.fire(kArenaA, Origin::Api, 1).block && t.live() == "my_arena", "and is live at its level");
    }
    {
        Harness t(root, L"echovr.exe -level mpl_combat_war_room");
        check(t.logged("loader.session no pre-arm: -level mpl_combat_war_room names my_war_room.kfclvl, which is load-scoped"),
              "a Load-scoped replacement is never pre-armed");
    }
    {
        Harness t(root, L"echovr.exe -level nothing_here");
        check(t.logged("loader.session no pre-arm: -level nothing_here is not an installed map"), "an unknown -level is logged");
    }
}

// LoaderOptions::allow: after a no the stock level loads, whether or not the map mounted before.
void test_host_allow(const std::wstring& root) {
    write_map(root, arena_replacement("my_arena", 'r'));
    bool             answer = false;
    std::vector<u64> asked;
    LoaderOptions    options{root, L"echovr.exe", {}, root + L"\\maps", false};
    options.allow = [&](u64 level) {
        asked.push_back(level);
        return answer;
    };
    Harness t(options);
    check(t.mount(kArenaA).empty() && asked == std::vector<u64>{kArenaA}, "the host is asked for the level, and a no mounts nothing");
    check(!t.fire(kArenaA, Origin::Api, 1).block && t.live() == "none", "the stock level plays");
    t.loader.session()->on_unload(&t.spaces[1]);
    answer = true;
    check(t.mount(kArenaA) == "my_arena:add", "asked again at the next load, a yes mounts the map");
    check(!t.fire(kArenaA, Origin::Api, 1).block && t.live() == "my_arena", "and it is live");
    t.loader.session()->on_unload(&t.spaces[1]);
    answer = false;
    t.mount(kArenaA);
    check(!t.fire(kArenaA, Origin::Api, 1).block && t.live() == "none", "a no after it was mounted plays the stock level again");
    if (g.failures) t.dump();
}

void test_folder_choice(const std::wstring& base) {
    const std::wstring root = base + L"\\folder";
    write_map(root, {"alpha", kAlphaLevel, 0xA0000000000000AAull, {{T1, 0x0A, fake_sha('a')}}});
    MapSpec beta{"beta", kBetaLevel, 0xB0000000000000AAull, {{T1, 0x0B, fake_sha('b')}}};
    beta.folder = echo::kfclvl::format2::kTestMapsDirName;
    write_map(root, beta);
    {
        Harness t(root, L"echovr.exe -level beta");
        check(t.loader.maps().size() == 1 && t.map("alpha"), "a normal launch indexes maps\\ only, never .testmap\\");
        check(t.logged("loader.maps folder ") && !t.logged("(testmap)"), "the folder is logged");
    }
    {
        Harness t(root, L"echovr.exe -offline -windowed -level beta -region usc -gametype echo_arena", {}, true);
        check(t.loader.maps().size() == 1 && t.map("beta"), "a test launch (ECHOMAPS_TESTMAP=1) indexes maps\\.testmap\\ only");
        check(t.logged("\\maps\\.testmap (testmap)"), "and says so");
    }
    {
        Harness t(root, L"echovr.exe -testmap -level beta");
        check(t.map("alpha") && !t.map("beta"), "a -testmap switch on the line selects nothing: only the host's flag does");
    }
    const std::wstring bare = base + L"\\folder_bare";
    write_map(bare, {"alpha", kAlphaLevel, 0xA0000000000000AAull, {{T1, 0x0A, fake_sha('a')}}});
    Harness t(bare, L"echovr.exe -level alpha", {}, true);
    check(!t.loader.has_maps() && t.logged("loader.maps none installed in") && !t.loader.session(),
          "a test launch without a .testmap folder installs nothing, not maps\\");
}

void test_maps_folder(const std::wstring& base) {
    check(maps_folder(L"D:\\games\\root") == L"D:\\games\\root\\maps",
          "the maps folder is <root>\\maps");
    check(maps_folder(L"").empty(), "no root, no maps folder");

    // A fresh root: maps does not exist yet. The loader creates it, loads nothing and says so.
    const std::wstring game = base + L"\\fresh_root";
    std::filesystem::create_directories(game);
    const std::wstring maps = maps_folder(game);
    {
        Harness t({game, L"echovr.exe", {}, maps});
        check(std::filesystem::is_directory(maps) && t.logged("was missing; created it") && !t.loader.has_maps(),
              "a missing <root>\\maps is created empty, logged, and nothing is loaded");
    }
    {
        Harness t({base + L"\\fresh_root", L"echovr.exe", {}, maps});
        check(!t.logged("was missing") && t.logged("loader.maps none installed in"), "an existing empty maps folder is left as is");
    }
    write_map(game, {"alpha", kAlphaLevel, 0xA0000000000000AAull, {{T1, 0x0A, fake_sha('a')}}});
    {
        Harness t({base + L"\\fresh_root", L"echovr.exe", {}, maps});
        check(t.loader.maps().size() == 1 && t.map("alpha"), "a map exported into <root>\\maps is indexed from there");
    }
    // The parent is missing too, so CreateDirectory fails: still no crash, a clear line, nothing loaded.
    const std::wstring unreachable = base + L"\\no_such_root\\content\\echomaps\\maps";
    {
        Harness t({base + L"\\fresh_root", L"echovr.exe", {}, unreachable});
        check(!std::filesystem::exists(unreachable) && t.logged("is missing and could not be created") && !t.loader.has_maps(),
              "a maps folder that cannot be created is logged and loads nothing");
    }
    {
        Harness t(LoaderOptions{base + L"\\fresh_root", L"echovr.exe", {}, {}});
        check(t.logged("loader.maps no maps folder") && !t.loader.has_maps(), "no maps folder at all is logged, not a crash");
    }
}

std::vector<std::vector<std::string>> read_tsv(const std::filesystem::path& path) {
    std::vector<std::vector<std::string>> rows;
    std::ifstream in(path);
    std::string   line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        std::vector<std::string> cells;
        std::stringstream        ss(line);
        std::string              cell;
        while (std::getline(ss, cell, '\t')) cells.push_back(cell);
        rows.push_back(std::move(cells));
    }
    return rows;
}

std::string lower_stem(const std::string& file) {
    std::string s = file.substr(0, file.size() - echo::kfclvl::kExtension.size());
    for (char& c : s) c = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c;
    return s;
}

// Section 4.2 / 12.1 group 9b, loader half: the shared fixture through real files and the real scan.
void test_pick(const std::wstring& base) {
    const auto rows = read_tsv(kRepo / "loader/test/fixtures/pick_order.tsv");
    check(rows.size() >= 9, "pick_order.tsv read");
    int unreachable = 0;
    for (std::size_t r = 1; r < rows.size(); ++r) {
        const std::string&       winner = rows[r][0];
        std::vector<std::string> files(rows[r].begin() + 1, rows[r].end());
        if (std::any_of(files.begin(), files.end(), [](const std::string& f) { return !echo::kfclvl::is_valid_map_name(lower_stem(f)); })) {
            ++unreachable;   // a name the manifest check refuses before the pick
            continue;
        }
        for (int pass = 0; pass < 2; ++pass) {
            if (pass == 1) std::reverse(files.begin(), files.end());
            const std::wstring root = base + L"\\pick_" + std::to_wstring(r) + L"_" + std::to_wstring(pass);
            for (std::size_t i = 0; i < files.size(); ++i) {
                // Odd rows: every file ships identical rows; even rows: different bytes for one key.
                const char sha = (r % 2) ? 'p' : static_cast<char>('a' + i);
                MapSpec m{lower_stem(files[i]), 0x9100000000000001ull, 0x9100000000000100ull + i, {{T1, 0x91, fake_sha(sha)}}};
                m.file_name = files[i];
                write_map(root, m);
            }
            write_map(root, {"zz_other", 0x9200000000000001ull, 0x9200000000000100ull, {{T1, 0x92, fake_sha('z')}}});
            Harness t(root, L"echovr.exe");
            const std::string tag = "pick_order.tsv row " + std::to_string(r) + (pass ? " (reversed)" : "");
            check(t.loader.maps().size() == 2 && t.loader.maps()[0].file_name == winner &&
                      t.loader.maps()[1].file_name == "zz_other.kfclvl",
                  tag + ": " + winner + " is the only file installed for its level");
            std::size_t losers = 0;
            for (const std::string& f : files) {
                if (f == winner) continue;
                ++losers;
                check(t.logged(shadowed_line(lower_stem(winner), winner, f)), tag + ": the warning names " + winner + " and " + f);
                check(t.noticed(f + " and " + winner + " are both installed"), tag + ": a notice names both files");
            }
            check(t.notices.size() == losers, tag + ": one notice per shadowed file");
            check(!t.logged("loader.plan.refused") && t.mount_each() == lower_stem(winner) + ":add zz_other:add",
                  tag + ": the loser never reaches ADD arbitration");
        }
    }
    check(unreachable <= 1, "at most one fixture row uses a name the loader refuses first (" + std::to_string(unreachable) + ")");

    const std::wstring root = base + L"\\pick_stock";
    write_map(root, arena_replacement("b_arena", 'b'));
    write_map(root, arena_replacement("a_arena", 'a'));
    Harness t(root, L"echovr.exe");
    check(t.loader.maps().size() == 1 && t.map("a_arena"), "two replacements of mpl_arena_a: the smaller file name wins");
    check(t.logged("loader.map.shadowed level=mpl_arena_a using a_arena.kfclvl over b_arena.kfclvl"),
          "the warning names the stock level and both files");
    check(t.notices.size() == 1 &&
              t.notices[0] == L"b_arena.kfclvl and a_arena.kfclvl are both installed for the level mpl_arena_a. Only "
                              L"a_arena.kfclvl is used; remove the other one from the maps folder to stop this message.",
          "the notice text");
    check(!t.fire(kArenaA, Origin::Api, 1).block, "never a block");
}

void test_formats_and_roster(const std::wstring& base) {
    const std::wstring root = base + L"\\formats";
    write_map(root, {"good", 0x4000000000000001ull, 0x4000000000000AAAull, {{T1, 0x40, fake_sha('4')}}});
    MapSpec old{"old"};
    old.raw_json = "{\"format\":1,\"name\":\"old\",\"level_hash\":\"a000000000000009\"}";
    write_map(root, old);
    MapSpec future{"future"};
    future.raw_json = "{\"format\":3,\"name\":\"future\"}";
    write_map(root, future);
    MapSpec garbled{"garbled"};
    garbled.raw_json = "{\"name\":\"garbled\",\"format\":2}";
    write_map(root, garbled);
    MapSpec fake = arena_replacement("fake_arena", 'f');
    fake.replaces = false;
    write_map(root, fake);

    Harness t(root, L"echovr.exe");
    const std::string old_sentence = kf2::wrong_format_sentence("old.kfclvl", 1);
    const std::string new_sentence = kf2::wrong_format_sentence("future.kfclvl", 3);
    check(t.loader.maps().size() == 1 && t.map("good"), "only the format-2 map with a consistent roster claim installs");
    check(t.logged("loader.map.refused old.kfclvl: " + old_sentence), "format 1 is refused with the exact sentence");
    check(t.logged("loader.map.refused future.kfclvl: " + new_sentence), "format 3 is refused with the exact sentence");
    std::vector<std::wstring> notices = t.notices;
    std::sort(notices.begin(), notices.end());
    check(notices == std::vector<std::wstring>{widen(new_sentence), widen(old_sentence)},
          "each wrong-format file queues exactly its sentence as a notice (M5), and nothing else does");
    check(t.logged("loader.map.refused garbled.kfclvl: "), "no readable leading format: refused by the parser, no notice");
    check(t.logged("loader.map.refused fake_arena.kfclvl: "), "a stock level hash with replaces_stock false is refused (roster)");
}

void test_refusals(const std::wstring& base) {
    const std::wstring root = base + L"\\refuse";
    MapSpec future{"future", 1, 0x1000000000000AAAull};
    future.loader_min = 4;
    future.loader_max = 5;
    write_map(root, future);
    write_map(root, {"stocky", 2, echo::kfclvl::kStockManifestMain});
    MapSpec renamed{"renamed", 3, 0x3000000000000AAAull};
    renamed.file_name = "other_name.kfclvl";
    write_map(root, renamed);
    MapSpec bad{"Bad-Name", 4, 0x4000000000000AAAull};
    bad.file_name = "bad.kfclvl";
    write_map(root, bad);
    MapSpec empty{"empty", 5};
    empty.no_adds = true;
    write_map(root, empty);
    MapSpec corrupt{"corrupt", 6, 0x6000000000000AAAull};
    corrupt.corrupt_member_sha = "overlay/pkg/rad15/win10/manifests/6000000000000aaa";
    write_map(root, corrupt);
    write_bytes(root + L"\\maps\\junk.kfclvl", "not a zip", 9);

    Harness t(root, L"echovr.exe");
    check(t.loader.maps().size() == 1 && t.map("corrupt"), "only the well-formed map is indexed");
    check(t.logged("future.kfclvl: needs loader API 4..5"), "loader API range refused");
    check(t.logged("stocky.kfclvl: adds: package id is a stock boot manifest"), "stock package id refused");
    check(t.logged("other_name.kfclvl: the file must be named renamed.kfclvl"), "file/name mismatch refused");
    check(t.logged("bad.kfclvl: map name \"Bad-Name\" is not valid"), "invalid map name refused");
    check(t.logged("empty.kfclvl: \"adds\" is missing or has the wrong type"), "a map with no adds package refused");
    check(t.logged("junk.kfclvl: not a readable zip"), "a non-zip refused");
    check(t.notices.empty(), "malformed format-2 files queue no notice");
    check(t.refused(3).starts_with("other_name.kfclvl can't be played: ") && !t.refused(1).empty() && t.refused(6).empty(),
          "a level only a refused map has says why it can't be played; a map that may still load has no such word");
    check(t.mount_each().empty() && t.logged("loader.mount.refused corrupt.kfclvl"),
          "the map whose member fails its sha256 does not mount at its own level load");
    check(t.refused(6).find("extracted bytes do not match") != std::string::npos, "and then its level is refused with the reason");
    check(t.serve(manifest_path(0x6000000000000AAAull)).empty() && t.logged("extracted bytes do not match manifest.json's sha256"),
          "nor is it served, and the log says why");
    if (g.failures) t.dump();
}

// Guards: a refused map ends the game with a sentence only when the game has no level of its own to load instead, and a
// map that unpacks to more than a map may use is refused before anything is unpacked.
void test_refused_levels(const std::wstring& base) {
    const std::wstring root = base + L"\\refused_levels";
    std::filesystem::create_directories(root + L"\\maps");
    write_bytes(root + L"\\maps\\R15NetSocialGroupCountExpression.kfclvl", "not a zip", 9);   // a name whose hash is known
    write_bytes(root + L"\\maps\\mpl_arena_a.kfclvl", "not a zip", 9);
    MapSpec foreign{"foreign", kArenaA, 0x7000000000000AAAull};
    foreign.replaces = true;
    foreign.loader_min = foreign.loader_max = 9;
    write_map(root, foreign);
    MapSpec huge{"huge", 7, 0x7100000000000AAAull}, large{"large", 8, 0x7200000000000AAAull};
    huge.misstated = {"overlay/pkg/rad15/win10/packages/7100000000000aaa_0", 17ull << 30};
    large.misstated = {"overlay/pkg/rad15/win10/manifests/7200000000000aaa", 129ull << 20};
    write_map(root, huge);
    write_map(root, large);

    Harness t(root, L"echovr.exe");
    check(!t.loader.has_maps() && t.loader.needs_hooks(), "with nothing but refused maps the loader still stands before their levels");
    check(!t.refused(0x93CBDB6499360EDEull).empty(), "a file that can't be read refuses the level it is called after");
    check(t.refused(kArenaA).empty(), "a level of the game loads as the game's own, whatever a refused map wanted there");
    for (const char* const name : {"huge", "large"})
        check(t.logged(std::string(name) + ".kfclvl: its files take more space than a map may use"), std::string(name) + " is refused for its size");
    check(t.refused(0x1234).empty(), "a level no map has stays the game's matter");
    if (g.failures) t.dump();
}

void flip_member_byte(const std::wstring& file, const std::string& marker) {
    std::string bytes = read_bytes(file);
    const std::size_t at = bytes.find(marker);
    check(at != std::string::npos, "the stored member is found in the zip");
    if (at == std::string::npos) return;
    bytes[at] ^= 0x20;
    check(write_bytes(file, bytes.data(), bytes.size()), "one byte flipped, same length");
}

void test_damaged_part(const std::wstring& base) {
    const std::wstring root = base + L"\\flipped";
    write_two_maps(root);
    write_map(root, arena_replacement("my_arena", 'r'));
    flip_member_byte(root + L"\\maps\\alpha.kfclvl", member_bytes("alpha", "overlay/pkg/rad15/win10/packages/a0000000000000aa_1"));
    // The package manifest is a STORE member (the writer alternates, starting with it).
    flip_member_byte(root + L"\\maps\\my_arena.kfclvl", member_bytes("my_arena", "overlay/pkg/rad15/win10/manifests/5a00000000000072"));

    Harness t(root, L"echovr.exe -level alpha");
    check(t.map("alpha") && t.map("my_arena"), "damaged maps still index: their central directories are intact");
    check(t.mount_each() == "beta:add", "only beta mounts");
    check(t.logged("loader.mount.refused alpha.kfclvl: overlay/pkg/rad15/win10/packages/a0000000000000aa_1 did not verify"),
          "the log names the map and the part");
    check(t.logged("loader.session alpha not live: its package did not mount"), "the session hears alpha did not merge");
    check(t.notices.size() == 1 && t.noticed("my_arena.kfclvl replaces the level mpl_arena_a, but its files did not load"),
          "only the replacement queues a notice");
    check(t.serve(manifest_path(0xA0000000000000AAull)).empty(), "nothing of alpha is served, not even its good manifest");
    check(!t.fire(kMenuInGame, Origin::Api, 1).block && t.live() == "none", "the pre-armed alpha never goes live");
    check(t.serve_script(kStockScriptPath).empty(), "nor its override script");
    check(t.loader.on_level_load(kAlphaLevel, true).empty(), "alpha's own level load mounts nothing later");
    if (g.failures) t.dump();
}

// Paths as long as players have them, not as short as a test folder's.
void test_long_paths(const std::wstring& base) {
    constexpr u64 kPackage = 0xA0000000000000AAull;
    const auto    root_of = [&](std::size_t length) {
        std::wstring root = base + L"\\deep\\";
        root.append(length - root.size(), L'd');
        std::filesystem::create_directories(root);
        return root;
    };
    // A Play that once failed: the game in Oculus' own folder, the test map under the name Play gave it.
    const std::string  play_name = "a0_echoconstruct_play_mpl_arena_a_custom";
    const std::wstring usual = root_of(93);
    const MapSpec      play{play_name, kAlphaLevel, kPackage, {{T1, 0x0A, fake_sha('a')}}};
    write_map(usual, play);
    const std::string member = "overlay/pkg/rad15/win10/manifests/a0000000000000aa";
    {
        std::filesystem::path old = usual + L"\\cache\\" + widen(play_name) + L"\\" + widen(sha_of("x")) + L"\\" + widen(member);
        old.make_preferred();
        std::filesystem::create_directories(old.parent_path());
        const std::wstring temp = old.native() + L".84964.tmp";
        const HANDLE       file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        const DWORD        error = GetLastError();
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        check(old.native().size() == 256 && file == INVALID_HANDLE_VALUE,
              "CONTROL: Windows creates no file where the loaders before 1.0.0 unpacked it: " + std::to_string(old.native().size()) +
                  " characters and .84964.tmp, error " + std::to_string(error));
    }
    // The longest map name, and a game folder of 120 characters (its bin\win10\plugins\echomaps is 27 more).
    const std::wstring deep = root_of(147);
    const MapSpec      longest{std::string(63, 'm'), kAlphaLevel, kPackage, {{T1, 0x0A, fake_sha('a')}}};
    write_map(deep, longest);
    for (const auto& [root, map] : {std::pair(usual, play), std::pair(deep, longest)}) {
        Harness t(root, L"echovr.exe -level " + widen(map.name));
        check(t.mount() == map.name + ":add", "the map mounts, its folder being " + std::to_string(root.size()) + " characters long");
        const std::string file = t.serve(manifest_path(kPackage));
        check(read_file(file) == member_bytes(map.name, member), "the game can open what it is handed, without the \\\\?\\ form");
        check(file.size() + 17 <= 259, "and could under a name of its own beside another map");
        if (g.failures) t.dump();
    }

    const std::wstring too_deep = root_of(190);
    write_map(too_deep, {"alpha", kAlphaLevel, kPackage, {{T1, 0x0A, fake_sha('a')}}});
    Harness t(too_deep, L"echovr.exe -level alpha");
    check(t.mount().empty() && t.logged("the game folder lies too deep"), "a folder that no game could open files in refuses with the reason");
}

void test_cache_folders(const std::wstring& base) {
    constexpr u64      kPackage = 0xA0000000000000AAull;
    const std::wstring root = base + L"\\cache_folders", cache = root + L"\\cache\\";
    const MapSpec      alpha{"alpha", kAlphaLevel, kPackage, {{T1, 0x0A, fake_sha('a')}}};
    write_map(root, alpha);
    const std::string  sha = sha_of(read_bytes(map_file_path(root, alpha)));
    const std::string  member = "overlay/pkg/rad15/win10/manifests/a0000000000000aa";
    const std::string  bytes = member_bytes("alpha", member), junk(bytes.size(), 'x');
    const std::wstring first = cache + widen(sha.substr(0, 16)), second = cache + widen(sha.substr(16, 16));
    const auto         unpacked = [&](const std::wstring& folder) { return std::filesystem::path(folder + L"\\" + widen(member)).make_preferred(); };
    const auto         put = [](const std::filesystem::path& file, const std::string& text) {
        std::filesystem::create_directories(file.parent_path());
        check(write_bytes(file.native(), text.data(), text.size()), "a file waits in the cache");
    };
    // Half-written: a file of the right size, and nothing that says what it was unpacked from.
    put(unpacked(first), junk);
    put(cache + L"alpha\\stamp.txt", "an older loader's");
    {
        Harness t(root, L"echovr.exe -level alpha");
        check(t.mount() == "alpha:add" && read_bytes(unpacked(first)) == bytes, "files without a record are never served");
        check(!std::filesystem::exists(cache + L"alpha"), "an older loader's folder of an installed map is cleared away");
    }
    // What EVR-Runtime's download unpacked before the start. The junk shows that the file moved and wasn't unpacked again.
    {
        const std::wstring downloaded = base + L"\\downloaded", older = downloaded + L"\\cache\\alpha\\";
        write_map(downloaded, alpha);
        WIN32_FILE_ATTRIBUTE_DATA now{};
        GetFileAttributesExW(map_file_path(downloaded, alpha).c_str(), GetFileExInfoStandard, &now);
        const auto time = std::uint64_t{now.ftLastWriteTime.dwHighDateTime} << 32 | now.ftLastWriteTime.dwLowDateTime;
        put(unpacked(older + widen(sha)), junk);
        put(older + L"stamp.txt", std::to_string(now.nFileSizeLow) + " " + std::to_string(time) + " " + sha);
        Harness t(downloaded, L"echovr.exe -level alpha");
        check(t.mount() == "alpha:add" && read_file(t.serve(manifest_path(kPackage))) == junk && !std::filesystem::exists(older),
              "the files that EVR-Runtime unpacked for a download are used");
        if (g.failures) t.dump();
    }
    // Another map file whose hash begins alike.
    put(first + L"\\map.txt", "1 2 " + sha.substr(0, 16) + std::string(48, '0') + " alpha");
    put(unpacked(first), junk);
    {
        Harness t({root, L"echovr.exe -level alpha", {}, root + L"\\maps"});
        check(t.mount() == "alpha:add" && read_file(t.serve(manifest_path(kPackage))) == bytes, "a folder of another file is never served");
    }
    put(first + L"\\map.txt", "1 2 " + sha.substr(0, 16) + std::string(48, '0') + " beta");
    put(root + L"\\maps\\.testmap\\beta.kfclvl", "x");
    {
        Harness t(root, L"echovr.exe -level alpha");
        check(t.mount() == "alpha:add" && read_bytes(unpacked(second)) == bytes && std::filesystem::exists(first + L"\\map.txt"),
              "while that other map is there, this one takes the next part of its hash");
    }
    // The next export of the map.
    MapSpec changed = alpha;
    changed.rows[0].sha = fake_sha('c');
    write_map(root, changed);
    Harness t(root, L"echovr.exe -level alpha");
    check(t.logged("its map was replaced") && !std::filesystem::exists(second) && t.mount() == "alpha:add", "what an earlier export left is cleared away");
    if (g.failures) t.dump();
}

void test_zero_size_member(const std::wstring& base) {
    const std::wstring root = base + L"\\zero";
    constexpr u64 kHollow = 0x70000000000000AAull;
    MapSpec spec{"hollow", 0x7000000000000001ull, kHollow, {{0x7B9A4C9FD03F37EBull, 0x0707, sha_of(""), 0}}, 2};
    spec.empty_member = "overlay/pkg/rad15/win10/packages/70000000000000aa_1";
    write_map(root, spec);
    for (int run = 0; run < 2; ++run) {
        const std::string pass = run == 0 ? " (extracted)" : " (reused from the cache)";
        Harness t(root, L"echovr.exe -level hollow");
        check(t.mount() == "hollow:add", "a map with a 0-byte resource and a 0-byte part mounts" + pass);
        const std::string part = t.serve(part_path(kHollow, 1));
        check(!part.empty() && read_file(part).empty(), "the 0-byte part is served as a 0-length file" + pass);
        check(t.logged(std::string(run == 0 ? "loader.cache.extracted" : "loader.cache.reused") + " hollow.kfclvl " + spec.empty_member),
              "the log says how it was cached" + pass);
    }
}

// M2: manifest.json's "add" on a stock script hash is not believed.
void test_stock_script_is_an_override(const std::wstring& base) {
    const std::wstring root = base + L"\\relabel";
    const std::wstring stock = root + L"\\stock_scripts";
    std::filesystem::create_directories(stock);
    check(write_bytes(stock + L"\\" + widen(hash16(kStockScript)) + L".dll", "stock", 5), "stock script written");
    write_map(root, {"gamma", 0x6000000000000001ull, 0x60000000000000AAull, {{T1, 0x06, fake_sha('6')}}});
    MapSpec sneaky{"sneaky", 0x5000000000000001ull, 0x50000000000000AAull, {{T1, 0x05, fake_sha('5')}}};
    sneaky.scripts = {{kStockScript, false, "sneaky-gamemode"}, {0x5000000000000C0Dull, false, "sneaky-new"}};
    write_map(root, sneaky);
    {
        Harness t(root, L"echovr.exe -level gamma", stock);
        check(t.logged("loader.map.relabelled sneaky.kfclvl script " + hash16(kStockScript)), "the mislabel is logged");
        check(t.logged("loader.override.armed 0 rows in 1 maps"), "a map whose only override is a script is still armed");
        check(t.serve(kStockScriptPath).empty(), "the relabelled stock script is NOT served while sneaky is not live");
        check(read_file(t.serve(kScripts + "5000000000000c0d.dll")) == "sneaky-new", "sneaky's new script is still served");
        check(t.mount_each() == "gamma:add sneaky:add", "both adds mount");
        t.fire(kMenuInGame, Origin::Api, 1);
        check(t.serve(kStockScriptPath).empty(), "gamma pre-armed and live: still not served");
        check(!t.fire(0x5000000000000001ull, Origin::Api, 2).block && t.live() == "sneaky" &&
                  read_file(t.serve_script(kStockScriptPath)) == "sneaky-gamemode",
              "it is served while sneaky itself is live");
        if (g.failures) t.dump();
    }
    {
        Harness t(root, L"echovr.exe -level gamma");
        check(read_file(t.serve(kStockScriptPath)) == "sneaky-gamemode",
              "control: with no stock directory the mislabel is an add, served everywhere");
    }
}

// Loads what the hook on the game's script load would load. Returns what the game would get.
ScriptAnswer game_loads(Harness& t, u64 asset) {
    char               out[kEnginePathChars * 3];
    const ScriptAnswer answer = t.loader.script_to_load((kScripts + hash16(asset) + ".dll").c_str(), out, sizeof out);
    if (answer == ScriptAnswer::Load) {
        if (HMODULE module = LoadLibraryW(widen(out).c_str())) FreeLibrary(module);
    }
    return answer;
}

bool script_ran() {
    const bool ran = GetEnvironmentVariableW(L"EMK2_TEST_SCRIPT_RAN", nullptr, 0) != 0;
    SetEnvironmentVariableW(L"EMK2_TEST_SCRIPT_RAN", nullptr);
    return ran;
}

// Guards: a map can't bring a program, nor put one in the place of the player's own script. Red with
// EMK2_MUTANT_NO_SCRIPT_GATE.
void test_foreign_dll_never_runs(const std::wstring& base) {
    const std::wstring root = base + L"\\foreign";
    wchar_t            exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const std::string dll = read_bytes(std::filesystem::path(exe).replace_filename(L"loader_test_script.dll").wstring());
    check(dll.size() > 1024, "the test's own script DLL lies beside the test");
    constexpr u64 kAsset = 0xF0000000000000D1ull, kLevel = 0xF000000000000001ull;
    MapSpec       foreign{"foreign", kLevel, 0xF0000000000000AAull, {{T1, 0x0F, fake_sha('f')}}};
    foreign.scripts = {{kAsset, false, dll}};
    write_map(root, foreign);
    const std::string sha = sha_of(dll);
    const auto        start = [&](std::span<const ReviewedDll> reviewed) {
        LoaderOptions options{root, L"echovr.exe", root + L"\\game", root + L"\\maps"};
        options.reviewed_dlls = reviewed;
        return std::make_unique<Harness>(options);
    };
    (void)script_ran();
    {
        const auto t = start({});
        t->mount(kLevel);
        const ScriptAnswer answer = game_loads(*t, kAsset);
        check(!script_ran() && answer != ScriptAnswer::Load, "a map's own DLL is not run");
        check(t->loader.maps().empty() && t->noticed("foreign.kfclvl was made with an older EchoConstruct"), "its map is refused and the player is told");
    }
    constexpr u64 kOwn = 0x1111111111111111ull;
    MapSpec       swap{"swap", 0xF000000000000002ull, 0xF0000000000000ABull, {{T1, 0x0E, fake_sha('e')}}};
    swap.scripts = {{kOwn, true, dll}};
    const std::wstring swap_root = base + L"\\swap", own_folder = swap_root + L"\\game";
    std::filesystem::create_directories(own_folder);
    check(write_bytes(own_folder + L"\\" + widen(hash16(kOwn)) + L".dll", "own", 3), "the player has the script");
    write_map(swap_root, swap);
    {
        LoaderOptions options{swap_root, L"echovr.exe", own_folder, swap_root + L"\\maps"};
        options.reviewed_dlls = {};
        Harness t(options);
        t.mount(swap.level);
        check(t.loader.maps().empty() && game_loads(t, kOwn) == ScriptAnswer::NotOurs && !script_ran(),
              "a map's DLL under the name of the player's own script is refused; the player's file loads");
    }
    {
        // Only what comes out of a map is refused. EVR-Runtime points the game at Echo Combat's scripts in its release.
        const std::wstring plugins = swap_root + L"\\plugins", release = plugins + L"\\versions\\1.0.1\\content\\echocombat";
        const std::wstring combat = release + L"\\scripts", mod = plugins + L"\\other_mod\\scripts", link = release + L"\\linked";
        const std::wstring download = plugins + L"\\cdn\\packs\\ab\\scripts", echomaps = plugins + L"\\echomaps\\cache\\m\\scripts";
        const std::wstring own_cache = swap_root + L"\\cache\\plain\\scripts";   // of an installed map: others are cleared away
        const std::wstring name = L"\\" + widen(hash16(kOwn)) + L".dll";
        for (const std::wstring& folder : {combat, mod, download, echomaps, own_cache}) {
            std::filesystem::create_directories(folder);
            check(write_bytes(folder + name, dll.data(), dll.size()), "a script lies in each folder");
        }
        check(_wsystem((L"mklink /J \"" + link + L"\" \"" + download + L"\" >nul").c_str()) == 0, "a link in the release leads to a download");
        std::filesystem::remove(map_file_path(swap_root, swap));
        MapSpec plain{"plain", 0xF000000000000003ull, 0xF0000000000000ACull, {{T1, 0x0E, fake_sha('e')}}};
        write_map(swap_root, plain);
        LoaderOptions options{swap_root, L"echovr.exe", own_folder, swap_root + L"\\maps"};
        options.reviewed_dlls = {};
        Harness    t(options);
        char       out[kEnginePathChars * 3];
        const auto asked = [&](const std::wstring& folder) {
            return t.loader.script_to_load(std::filesystem::path(folder + name).string().c_str(), out, sizeof out);
        };
        std::wstring combat_capitals = combat, download_capitals = download;
        for (std::wstring* folder : {&combat_capitals, &download_capitals}) {
            for (wchar_t& c : *folder) c = static_cast<wchar_t>(towupper(c));
        }
        check(asked(own_folder) == ScriptAnswer::NotOurs, "the player's own is passed on");
        check(asked(combat) == ScriptAnswer::NotOurs && asked(combat_capitals) == ScriptAnswer::NotOurs, "Echo Combat's scripts load without a list");
        check(asked(mod) == ScriptAnswer::NotOurs, "and so does another mod's");
        check(!t.logged("loader.script.refused"), "with no refusal in the log");
        check(asked(download) == ScriptAnswer::Refused && t.logged("loader.script.refused"), "a downloaded map's DLL is refused");
        check(asked(download_capitals) == ScriptAnswer::Refused, "in capitals too");
        check(asked(echomaps) == ScriptAnswer::Refused && asked(own_cache) == ScriptAnswer::Refused, "an unpacked map's DLL is refused");
        check(asked(release + L"\\..\\..\\..\\..\\cdn\\packs\\ab\\scripts") == ScriptAnswer::Refused, "also by way of the release folder");
        check(asked(link) == ScriptAnswer::Refused, "and through a link in it");
    }
    const ReviewedDll listed[]{{sha, "foreign"}};
    {
        // The built-in list is matched by the whole file: one changed byte, and it is another file.
        ScriptGate        gate;
        ScriptGateOptions options;
        options.reviewed = listed;
        gate.configure(options);
        std::string changed = dll;
        changed[changed.size() / 2] ^= 1;
        const std::wstring same_file = root + L"\\same.bin", changed_file = root + L"\\changed.bin";
        std::string        why;
        check(write_bytes(same_file, dll.data(), dll.size()) && write_bytes(changed_file, changed.data(), changed.size()),
              "both files are written");
        check(gate.reviewed_dll(same_file, why).has_value(), "a listed file passes");
        check(!gate.reviewed_dll(changed_file, why), "the same file with one byte changed is refused");
    }
    for (const ReviewedDll& r : kReviewedDlls) {
        check(r.sha256.size() == 64 && r.sha256.find_first_not_of("0123456789abcdef") == std::string_view::npos,
              "every built-in entry is a full lowercase SHA-256");
    }

    // What lies in the unpack folder from before is never used, whatever its size.
    const std::wstring unpacked = root + L"\\cache\\" + widen(sha_of(read_bytes(map_file_path(root, foreign))).substr(0, 16)) + L"\\overlay\\scripts\\" +
                                  widen(hash16(kAsset)) + L".dll";
    std::filesystem::create_directories(std::filesystem::path(unpacked).parent_path());
    const std::string junk(dll.size(), 'x');
    check(write_bytes(unpacked, junk.data(), junk.size()), "a file of the same size waits in the cache");
    const auto t = start(listed);
    check(t->mount(kLevel) == "foreign:add" && read_bytes(unpacked) == dll, "a reviewed DLL's map loads, unpacked anew");
    check(!write_bytes(unpacked, junk.data(), junk.size()) && !DeleteFileW(unpacked.c_str()) &&
              !MoveFileExW(unpacked.c_str(), (unpacked + L".old").c_str(), 0),
          "between the check and the load nobody can change, delete or move the file");
    check(game_loads(*t, kAsset) == ScriptAnswer::Load && script_ran(), "control: the reviewed DLL does run");
}

// A PE image whose code holds `level` in one `mov rax, imm64`.
std::string script_naming(u64 level) {
    std::string pe(0x600, '\x11');
    const auto  put = [&](std::size_t at, u64 v, std::size_t n) { std::memcpy(pe.data() + at, &v, n); };
    std::memset(pe.data(), 0, 0x400);
    put(0, 0x5A4D, 2);
    put(0x3C, 0x80, 4);
    put(0x80, 0x4550, 4);
    put(0x86, 1, 2);
    put(0x94, 0xF0, 2);
    put(0x80 + 24 + 0xF0 + 16, 0x200, 4);
    put(0x80 + 24 + 0xF0 + 20, 0x400, 4);
    put(0x80 + 24 + 0xF0 + 36, 0x60000020, 4);
    put(0x440, 0xB848, 2);
    put(0x442, level, 8);
    return pe;
}

// Guards: a named script is the player's own file as it lies there, changed or not, or a copy the loader makes of it;
// everything else is refused.
void test_named_game_scripts(const std::wstring& base) {
    const std::wstring root = base + L"\\named", game = root + L"\\game";
    std::filesystem::create_directories(game);
    constexpr u64     kPlain = 0x1111111111111111ull, kNames = 0x2222222222222223ull, kCopy = 0xC0000000000000C1ull, kLevel = 0xC000000000000001ull;
    const std::string plain = script_naming(1), names = script_naming(kArenaA), renamed = script_naming(echo::rad_fold(echo::kRadFoldSeed, "named"));
    const std::string plain_sha = sha_of(plain), names_sha = sha_of(names), renamed_sha = sha_of(renamed);
    const echo::kfclvl::GameScript table[]{{kPlain, static_cast<std::uint32_t>(plain.size()), plain_sha},
                                           {kNames, static_cast<std::uint32_t>(names.size()), names_sha}};
    const auto file_of = [&](u64 asset) { return game + L"\\" + widen(hash16(asset)) + L".dll"; };
    const auto restore = [&] { return write_bytes(file_of(kPlain), plain.data(), plain.size()) && write_bytes(file_of(kNames), names.data(), names.size()); };
    check(restore(), "the stand-in game has two scripts");
    const auto row = [&](u64 asset, const char* kind, u64 source, const std::string& level_from, const std::string& sha) {
        return "{\"asset\":\"" + hash16(asset) + "\",\"kind\":\"" + kind + "\",\"source\":\"" + hash16(source) + "\",\"level_from\":[" + level_from +
               "],\"sha256\":\"" + sha + "\"}";
    };
    const auto start = [&](const std::string& rows) {
        MapSpec m{"named", kLevel, 0xC0000000000000AAull, {{T1, 0x0C, fake_sha('c')}}};
        m.scripts_json = rows;
        m.loader_min = m.loader_max = 3;
        write_map(root, m);
        LoaderOptions options{root, L"echovr.exe", game, root + L"\\maps"};
        options.game_scripts = table;
        return std::make_unique<Harness>(options);
    };
    const std::string arena_to_map = "{\"from\":\"mpl_arena_a\",\"to\":\"named\"}";
    const std::string good = row(kCopy, "game", kNames, arena_to_map, renamed_sha);
    {
        const auto t = start(good);
        check(t->mount(kLevel) == "named:add", "a map that names a game script mounts");
        const std::string copy = t->serve_script(kScripts + hash16(kCopy) + ".dll");
        check(read_file(copy) == renamed && copy.find("\\cache\\.game_scripts\\") != std::string::npos, "the loader makes the renamed copy, in a folder of its own");
        check(!write_bytes(widen(copy), "x", 1) && !DeleteFileW(widen(copy).c_str()), "which stays shut against changes");
        check(!t->logged("changed on this PC"), "nothing is said about an original script");
        if (g.failures) t->dump();
    }

    // The player's own scripts are the player's business.
    const auto change = [](std::string dll) { dll.back() = '\x12'; return dll; };
    const std::string own_plain = change(plain), own_names = change(names), own_renamed = change(renamed);
    const auto put_own = [&](u64 asset, const std::string& dll) { return write_bytes(file_of(asset), dll.data(), dll.size()); };
    check(put_own(kPlain, own_plain) && put_own(kNames, own_names), "the player changes both scripts");
    {
        const auto t = start(row(kPlain, "game", kPlain, "", plain_sha) + "," + good);
        check(game_loads(*t, kPlain) == ScriptAnswer::NotOurs && game_loads(*t, kNames) == ScriptAnswer::NotOurs,
              "without a mounted map the player's changed scripts load as the game asks");
        check(t->mount(kLevel) == "named:add", "a map that names changed scripts mounts");
        check(game_loads(*t, kPlain) == ScriptAnswer::NotOurs && game_loads(*t, kNames) == ScriptAnswer::NotOurs, "with the map they still do");
        check(read_file(t->serve_script(kScripts + hash16(kCopy) + ".dll")) == own_renamed, "the renamed copy is made from the player's changed file");
        check(std::count_if(t->log.begin(), t->log.end(), [](const std::string& l) { return l.find("changed on this PC") != std::string::npos; }) == 2 &&
                  t->notices.empty(), "one log line for each, and no message");
        check(put_own(kPlain, plain), "and the player may change the file while the game runs");
        if (g.failures) t->dump();
    }
    check(put_own(kNames, change(script_naming(1))), "the player's script no longer names the level");
    {
        const auto t = start(good);
        check(t->mount(kLevel).empty() && t->noticed("was changed on this PC, can't get the map's level name"), "then the map is refused with the reason");
    }
    check(DeleteFileW(file_of(kNames).c_str()) != 0, "the player's script is gone");
    {
        const auto t = start(good);
        check(t->mount(kLevel).empty() && t->noticed("is missing or can't be read"), "a missing script refuses the map with the reason");
    }
    check(restore(), "the game's files are back");
    {
        const std::wstring in_maps = root + L"\\maps\\game";
        std::filesystem::create_directories(in_maps);
        check(write_bytes(in_maps + L"\\" + widen(hash16(kNames)) + L".dll", names.data(), names.size()), "a script lies among the maps");
        start(good);
        LoaderOptions options{root, L"echovr.exe", in_maps, root + L"\\maps"};
        options.game_scripts = table;
        Harness t(options);
        check(t.mount(kLevel).empty() && t.logged("lies in a folder of the map loader"), "a file in the loader's folders is never the player's own");
    }
    check(start(row(kCopy, "program", 0, "", renamed_sha))->loader.maps().empty(), "a program that isn't in the map file is refused");
    const std::pair<const char*, std::string> refused[]{
        {"an unknown source", row(kCopy, "game", 0x77, "", renamed_sha)},
        {"a script in the place of the game's", row(kPlain, "game", kNames, arena_to_map, renamed_sha)},
        {"a rename of something that is no level", row(kCopy, "game", kNames, "{\"from\":\"any\",\"to\":\"named\"}", renamed_sha)},
        {"an unknown kind", row(kCopy, "dll", kNames, arena_to_map, renamed_sha)},
        {"a source that is a path", "{\"asset\":\"" + hash16(kCopy) + "\",\"kind\":\"game\",\"source\":\"../../maps/named\",\"level_from\":[],\"sha256\":\"" +
                                         renamed_sha + "\"}"},
    };
    for (const auto& [what, rows] : refused) check(start(rows)->loader.maps().empty(), std::string(what) + " is refused");
}

// One of docs/formats/client_script_examples.txt.
std::string example_program(const std::string& wanted) {
    std::ifstream file(kRepo / "docs" / "formats" / "client_script_examples.txt");
    std::string   line;
    while (std::getline(file, line)) {
        if (!line.starts_with(wanted + "\t")) continue;
        std::string bytes;
        for (std::size_t at = wanted.size() + 1; at + 1 < line.size(); at += 2) bytes.push_back(static_cast<char>(std::stoi(line.substr(at, 2), nullptr, 16)));
        return bytes;
    }
    return {};
}

// The game's record of one script, as far as a script's module can see it.
struct ScriptRecord {
    alignas(8) unsigned char memory[script_host::kRecordToBindings + sizeof(script_host::Bindings)]{};

    script_host::Bindings* table() { return reinterpret_cast<script_host::Bindings*>(memory + script_host::kRecordToBindings); }
    void attach(u64 script) {
        void* module = script_host::platform::own_module();
        std::memcpy(memory + script_host::kRecordToHash, &script, sizeof script);
        std::memcpy(memory + script_host::kRecordToModule, &module, sizeof module);
        script_host::setup(table());
    }
    void release() { std::memset(memory, 0, sizeof memory); }
    int  threads() { return reinterpret_cast<int (*)()>(table()->slot[43])(); }
};

// Guards: a map's own script is a program that was checked, and it runs in the loader; one that breaks a rule refuses the
// map with the reason. Never by way of a DLL.
void test_own_programs(const std::wstring& base) {
    const std::string count = example_program("count"), events = example_program("events");
    check(count.size() > 40 && events.size() > 40, "the format's examples are there");
    constexpr u64     kAsset = 0xD000000000000001ull, kLevel = 0xD000000000000002ull, kReplaced = 0xD000000000000003ull;
    const auto        path_of = [](u64 asset) { return kScripts + hash16(asset) + ".dll"; };
    {
        const std::wstring root = base + L"\\programs";
        MapSpec            own{"own", kLevel, 0xD0000000000000AAull, {{T1, 0x0D, fake_sha('d')}}};
        own.loader_min = own.loader_max = 3;
        own.programs = {{kAsset, count}};
        write_map(root, own);
        Harness t(root, L"echovr.exe");
        check(t.mount(kLevel) == "own:add" && t.notices.empty(), "a map with a program of its own mounts");
        const std::string module = t.serve_script(path_of(kAsset));
        check(!module.empty() && LoadLibraryW(widen(module).c_str()) == script_host::platform::own_module(), "the game gets the loader itself as the script's module");
        check(!std::filesystem::exists(root + L"\\cache\\own") || !std::filesystem::exists(root + L"\\cache\\.game_scripts"), "no script file is written");
        ScriptRecord record;
        record.attach(kAsset);
        check(record.table()->slot[43] != nullptr && record.threads() == 4, "and the map's program answers there");
        check(script_host::in_use(kAsset), "the script is in use while the game's record stands");
        record.release();
        check(!script_host::in_use(kAsset), "and no longer after it");
        if (g.failures) t.dump();
    }
    const std::pair<const char*, std::string> refused[]{
        {"with an unknown version", [&] { std::string bad = count; bad[4] = 9; return bad; }()},
        {"that ends too soon", count.substr(0, count.size() - 3)},
        {"that is a DLL", script_naming(1)},
        {"that is empty", std::string()},
    };
    for (const auto& [what, bytes] : refused) {
        const std::wstring root = base + L"\\programs_refused";
        MapSpec            bad{"bad", kLevel, 0xD0000000000000ABull, {{T1, 0x0D, fake_sha('d')}}};
        bad.loader_min = bad.loader_max = 3;
        bad.programs = {{kAsset + 0x10, bytes}};
        write_map(root, bad);
        Harness t(root, L"echovr.exe");
        check(t.mount(kLevel).empty() && t.serve_script(path_of(kAsset + 0x10)).empty() && t.noticed("bad.kfclvl can't be played: its script"),
              std::string("a program ") + what + " refuses the map with a sentence");
        if (g.failures) t.dump();
    }
    {
        // Two maps each change the same script of the game: only the one that is played counts.
        const std::wstring root = base + L"\\programs_replace";
        MapSpec one{"one", kAlphaLevel, 0xD0000000000000A1ull, {{T1, 0x01, fake_sha('1')}}}, two{"two", kBetaLevel, 0xD0000000000000A2ull, {{T1, 0x02, fake_sha('2')}}};
        one.programs = {{kReplaced, count}};
        two.programs = {{kReplaced, events}};
        for (MapSpec* m : {&one, &two}) {
            m->loader_min = m->loader_max = 3;
            write_map(root, *m);
        }
        const echo::kfclvl::GameScript table[]{{kReplaced, 1, "0"}};
        LoaderOptions options{root, L"echovr.exe -level one", root + L"\\game", root + L"\\maps"};
        options.game_scripts = table;
        Harness t(options);
        t.mount();
        check(t.serve_script(path_of(kReplaced)).empty(), "a changed game script isn't served before its map is live");
        ScriptRecord record;
        check(!t.fire(kMenuInGame, Origin::Api, 1).block && !t.serve_script(path_of(kReplaced)).empty(), "it is once the map is live");
        record.attach(kReplaced);
        check(record.threads() == 4, "the first map's program answers");
        t.mount(kBetaLevel);
        check(t.fire(kBetaLevel, Origin::Api, 2).block, "the second map waits while the game still holds the first one's script");
        record.release();
        check(!t.fire(kBetaLevel, Origin::Api, 3).block && !t.serve_script(path_of(kReplaced)).empty(), "and goes on once it is gone");
        record.attach(kReplaced);
        check(record.threads() == 8, "then the second map's program answers");
        record.release();
        t.loader.session()->on_unload(&t.spaces[3]);
        check(t.serve_script(path_of(kReplaced)).empty(), "after the map the game has its own script again");
        if (g.failures) t.dump();
    }
}

// A script made by hand and the graph the game would run it in. Its first step has the number 1.
struct HandScript {
    script_host::Program program;
    script_host::Graph   graph{};

    static constexpr u32 kCounters = 192;   // in its data, behind the variables

    explicit HandScript(int threads) {
        program.threads = threads;
        program.thread_data = 4;
        program.thread_data_size = 16;
        program.data_size = program.stopped_at = 256;
        program.initial.resize(256);
        program.arguments_at = 256 + 64;
        program.argument_bytes = 32;
        program.node_bytes = 56;
        graph.name = "test";
        graph.nodesize = 64;
        graph.gametime = 1;
        graph.alloc = reinterpret_cast<void*>(+[](void*, u64 size) { return std::memset(std::malloc(size), 0xAB, size); });
        graph.free_ = reinterpret_cast<void*>(+[](void*, void* memory) { std::free(memory); });
    }
    ~HandScript() { script_host::shutdown(program, &graph); }

    u32 constant(std::initializer_list<u64> values) {
        program.constants.insert(program.constants.end(), values);
        return static_cast<u32>(program.constants.size() - values.size());
    }
    // Leaves to `next` by 0.
    void step(std::vector<script_host::Op> ops, script_host::i64 next = -1) {
        script_host::Step step;
        step.id = static_cast<script_host::i64>(program.steps.size()) + 1;
        step.calls = std::ranges::any_of(ops, [](const script_host::Op& op) { return op.code == script_host::Code::CallFunction; });
        step.block.ops = std::move(ops);
        step.block.frame = 256;
        step.first_exit = static_cast<u32>(program.exits.size());
        step.exits = 1;
        program.exits.push_back({0, next, next == -1 ? script_host::kNoStep : static_cast<u32>(next - 1)});
        program.steps.push_back(std::move(step));
    }
    void function(u64 name, script_host::i64 start, std::vector<script_host::Parameter> params) {
        script_host::Function f;
        f.names = {name};
        f.params = std::move(params);
        f.block = 32;
        f.running = 1;
        f.start = start;
        f.counter = kCounters + 4 * static_cast<u32>(program.functions.size());
        program.functions.push_back(std::move(f));
    }
    void start(bool runs) {
        program.step_at.assign(64, 0);
        for (u32 k = 0; k < program.steps.size(); ++k) {
            u32 at = script_host::Program::hash_of(program.steps[k].id) & 63;
            while (program.step_at[at] != 0) at = (at + 1) & 63;
            program.step_at[at] = k + 1;
        }
        script_host::allocate(program, &graph);
        if (runs) program.on_autorun = {1};
        script_host::autorun(program, &graph);
    }
    void frame() {
        ++graph.gametime;
        script_host::update(program, &graph);
    }
    bool no_object_at(u32 variable) const {
        const script_host::actor_var_t nobody{-1, -1, 0xFFFF, -1};
        return std::memcmp(graph.data + variable, &nobody, sizeof nobody) == 0;
    }
};

std::vector<std::string> g_script_log;
void script_log(const char*, int, const char* format, ...) { g_script_log.emplace_back(format); }

constexpr u64 kTakesObject = 0xF1, kTakesReals = 0xF2, kValue = 0xA1;
constexpr u64 kFourReals[2] = {0x4242424241414141ull, 0x4444444443434343ull};

// The game between two scripts: every call goes to this one.
HandScript*             g_called = nullptr;
u64                     g_called_function = 0;
alignas(8) unsigned char g_call_memory[2][768];
int                      g_waiting = 0;
unsigned char*           call_memory() { return g_call_memory[g_called_function == kTakesReals]; }

void put_game_between(script_host::Program& caller) {
    using namespace script_host;
    const auto set = [&](GameSlot slot, auto* function) { caller.game[slot] = reinterpret_cast<void*>(function); };
    set(kSlotExists, +[](Thread*, actor_var_t, i64, i64) { return true; });
    set(kSlotReserve, +[](Thread*, actor_var_t, i64, i64 function, bool, bool, memslot_t* slot) {
        g_called_function = static_cast<u64>(function);
        *slot = {0, 0};
    });
    set(kSlotSetParam, +[](Thread*, actor_var_t, i64, i64 param, void* value, memslot_t) {
        function_set_param(g_called->program, g_called_function, static_cast<u64>(param), value, call_memory());
    });
    set(kSlotGetParam, +[](Thread*, actor_var_t, i64, i64 param, memslot_t, void* value) {
        function_get_param(g_called->program, &g_called->graph, g_called_function, static_cast<u64>(param), call_memory(), value);
    });
    set(kSlotCall, +[](Thread*, actor_var_t, i64, memslot_t, i64 group, bool silent) {
        function_call(g_called->program, &g_called->graph, g_called_function, &g_waiting, call_memory(), 0, static_cast<u64>(group), 0, 0, silent);
    });
}

// Guards: four reals one script passes, or gives back, never become another script's object.
void test_calls_between_scripts() {
    using script_host::Code;
    HandScript called(4), caller(4);
    called.function(kTakesObject, 1, {{script_host::kActor, 0, kValue, 0}});
    called.function(kTakesReals, 2, {{script_host::kReal4, 0, kValue, 0}});
    called.step({{Code::LoadParameter, 24, 0, 0, 0, 0, 0, 0}, {Code::StoreVariable, 24, 0, 0, 0, 0, 0, 0}, {Code::Leave, 0, 0, 0, 0, 0, 0, called.constant({0})}});
    called.step({{Code::Leave, 0, 0, 0, 0, 0, 0, 0}});
    called.start(false);

    const u32 reals = caller.constant({kFourReals[0], kFourReals[1]}), leave = caller.constant({0}), value = caller.constant({kValue});
    const auto call = [&](u64 function, std::vector<script_host::Op> after, script_host::i64 next) {
        std::vector<script_host::Op> ops{{Code::Const, 16, 0, 0, 0, 0, 0, reals},
                                         {Code::External, 0, 0, 0, 0, 0, 0, caller.constant({function})},
                                         {Code::ExternalArgument, 16, 0, 0, '4', 0, 0, value},
                                         {Code::ExternalRun, 0, 0, 0, 0, 0, 0, 0}};
        ops.insert(ops.end(), after.begin(), after.end());
        ops.push_back({Code::Leave, 0, 0, 0, 0, 0, 0, leave});
        caller.step(std::move(ops), next);
    };
    call(kTakesObject, {}, 2);
    call(kTakesReals, {{Code::ExternalResult, 24, 0, 0, 'a', static_cast<unsigned short>(value), 0, 0}}, -1);
    std::memcpy(caller.program.initial.data(), std::array<u64, 3>{~0ull, 0xFFFFFFFFFFFFull, ~0ull}.data(), 24);
    put_game_between(caller.program);
    g_called = &called;
    std::memset(g_call_memory, 0x43, sizeof g_call_memory);   // what an older call left
    caller.start(true);
    caller.frame();
    called.frame();
    check(called.no_object_at(0), "four reals passed for an object: the called script has no object");
    check(std::memcmp(call_memory(), kFourReals, sizeof kFourReals) == 0, "four reals passed for four reals arrive");
    check(caller.no_object_at(0), "four reals as the result for an object: the variable stays as it was");

    script_host::actor_var_t someone{1, 2, 3, 4};
    g_called_function = kTakesObject;
    script_host::function_set_param(called.program, kTakesObject, kValue, &someone, call_memory());
    script_host::function_call(called.program, &called.graph, kTakesObject, &g_waiting, call_memory(), 0, ~0ull, 0, 0, false);
    called.frame();
    check(std::memcmp(called.graph.data, &someone, sizeof someone) == 0, "an object passed for an object arrives");
    g_called = nullptr;
}

// Guards: a thread that outlives the call it belongs to can't write into the parameters of the next call.
void test_threads_that_outlive_a_call() {
    using script_host::Code;
    HandScript script(8);
    script.function(kTakesReals, 3, {{script_host::kReal4, 0, kValue, 0}});
    script.function(kTakesObject, 5, {{script_host::kActor, 0, kValue, 0}});
    const u32 zero = script.constant({0}), reals = script.constant({kFourReals[0], kFourReals[1]});
    const script_host::Op no{Code::Const, 1, 0, 0, 0, 0, 0, zero}, stay{Code::HoldUntil, 'b', 0, 0, 0, 0, 0, zero}, run{Code::CallRun, 0, 0, 0, 0, 0, 0, 0},
        leave{Code::Leave, 0, 0, 0, 0, 0, 0, zero};
    script.step({{Code::LeavePast, 0, 0, 0, 0, 0, 0, zero}, {Code::CallFunction, 0, 0, 0, 0, 0, 0, 0}, run, leave}, 2);
    script.step({{Code::CallFunction, 0, 0, 0, 0, 0, 0, 1}, run, leave});
    script.step({{Code::Fork, 0, 0, 0, 0, 0, 0, zero}, no, stay}, 4);
    script.step({{Code::Const, 16, 1, 0, 0, 0, 0, reals}, {Code::StoreParameter, 16, 0, 1, 0, 0, 0, 0}, no, stay});
    script.step({{Code::LoadParameter, 24, 1, 0, 0, 0, 0, 0}, {Code::StoreVariable, 24, 0, 1, 0, 0, 0, 0}, no, stay});
    script.start(true);
    script.frame();
    script.graph.threads[0].endtime = 1;   // as at the end of a clip
    script.frame();
    check(script.graph.threads[0].currentnode == 2, "the step leaves while its call still runs");
    script.frame();
    check(script.no_object_at(0), "the next call's object isn't what the last call's thread writes");
}

// Guards: once a call from another script ends, its timeline's thread leaves the game's memory alone and keeps the last values.
void test_timeline_outlives_an_outside_call() {
    using script_host::Code;
    constexpr script_host::i64 kCall = 7;
    HandScript script(4);
    script.function(kTakesReals, 1, {{script_host::kReal4, 0, kValue, 0}});
    const u32 zero = script.constant({0}), reals = script.constant({kFourReals[0], kFourReals[1]});
    script.program.spawns = {{{2, false, false}}};
    script.step({{Code::LeavePast, 0, 0, 0, 0, 0, 0, zero}, {Code::Spawn, 0, 0, 0, 0, 0, 0, 0}});
    script.program.steps[0].spawns = true;
    script.step({{Code::LoadParameter, 16, 1, 0, 0, 0, 0, 0}, {Code::StoreVariable, 16, 0, 1, 0, 0, 0, 0},
                 {Code::Const, 16, 1, 0, 0, 0, 0, reals}, {Code::StoreParameter, 16, 0, 1, 0, 0, 0, 0},
                 {Code::Const, 1, 0, 0, 0, 0, 0, zero}, {Code::HoldUntil, 'b', 0, 0, 0, 0, 0, zero}});
    script.start(false);

    alignas(8) unsigned char block[768] = {};
    int waiting = 0;
    script_host::function_call(script.program, &script.graph, kTakesReals, &waiting, block, kCall, ~0ull, 0, 0, false);
    script.frame();
    script.frame();
    check(waiting == 1 && std::memcmp(block, kFourReals, sizeof kFourReals) == 0, "while the call runs its timeline writes into the game's memory");
    script_host::Thread* const threads = script.graph.threads;
    threads[0].endtime = 1;
    script_host::manual_update_function_thread(script.program, &script.graph, &waiting);
    check(waiting == 0 && threads[1].currentnode == 2, "the call ends while its timeline still runs");

    std::memset(block, 0x55, sizeof block);   // the game's next call
    std::memset(script.graph.data, 0, sizeof kFourReals);
    script_host::function_rebind(script.program, &script.graph, &waiting, block, kCall);
    script.frame();
    check(std::ranges::all_of(block, [](unsigned char byte) { return byte == 0x55; }), "the timeline doesn't write into the next call");
    check(std::memcmp(script.graph.data, kFourReals, sizeof kFourReals) == 0, "it still reads its own call's last values");
}

// Guards: one event can't stop the game for minutes, and a script can't fill the disk with its log.
void test_costly_scripts() {
    using script_host::Code;
    g_script_log.clear();
    HandScript waits(3000);
    for (int k = 0; k < 256; ++k) waits.program.waits.push_back({7, 1, HandScript::kCounters, {script_host::Match::Any, 0}});
    waits.start(false);
    script_host::GraphEvent event{7, {}, 0, 0, 0};
    for (int k = 0; k < 3; ++k) script_host::send_event(waits.program, &waits.graph, &event);
    check(std::ranges::any_of(g_script_log, [](const std::string& line) { return line.find("was stopped") != line.npos; }), "events that cost too much in one frame stop the script");

    HandScript talks(4);
    talks.program.traces.push_back({8, "a line", {}});
    talks.program.game[script_host::kSlotLog] = reinterpret_cast<void*>(&script_log);
    std::vector<script_host::Op> ops(3000, {Code::Trace, 0, 0, 0, 0, 0, 0, 0});
    ops.push_back({Code::Leave, 0, 0, 0, 0, 0, 0, talks.constant({0})});
    talks.step(std::move(ops));
    talks.start(true);
    g_script_log.clear();
    talks.frame();
    check(!g_script_log.empty() && g_script_log.size() <= 400, "a script's log lines are limited");
}

// Neither a web address nor, on any path, something the system would open or start.
constexpr const char* kNoWebAddress[]{
    "", "calc.exe", "calc.exe https://a.example", "C:\\Windows\\System32\\calc.exe", "/sdcard/a.apk", "file:///C:/Windows/System32/calc.exe",
    "file://server/share", "\\\\server\\share\\a.exe", "//server/share", "https:calc.exe", "https:\\\\server\\share", " https://a.example",
    "HTTPS://a.example", "http://a.example", "javascript:alert(1)", "data:text/html,a", "intent://a#Intent;scheme=file;end", "content://a/b",
    "ms-settings:", "search-ms:query=a", "steam://run/1", "oculus://a", "shell:startup", "https://a.example/\" --flag", "https://a.example/b c"};

std::vector<std::string> g_links_of_step;

// Guards: whatever text a script makes while it runs, only an https address reaches the game's own link step (Quest)
// or the browser (PC).
void test_links_made_while_running() {
    using namespace script_host;
    constexpr u32 kRoom = 256;
    const auto opened = [](const std::string& made, bool quest) {
        HandScript script(4);
        Program&   p = script.program;
        p.node_bytes = 64;
        script.graph.nodesize = 64;
        p.memory.push_back(std::make_unique<unsigned char[]>(kRoom));
        unsigned char* const text = p.memory.back().get();
        std::memcpy(text, made.data(), made.size());
        p.step_types = {kOpenLinkStep};
        p.step_functions = {+[](Thread& t, void*) -> i64 {
            if (t.nodestate <= 0) t.nodestate = 1;
            else if (std::exchange(t.nodestate, 2) == 1) g_links_of_step.emplace_back(static_cast<const char*>(t.nodebuffer));
            return -1;
        }};
        p.ports.push_back({kOpenLinkStep, "link", 6, false, false, true, 0,
                           +[](void* buffer, int offset, void* value) { std::memcpy(static_cast<char*>(buffer) + offset, value, 64); }});
        p.runs.push_back({0, kNoLimit, {{0, text, 0}}, {{0, text, kLinkGuard, 64, false, 0, 0, 0}, {0, text, kTextGuard, 64, false, 0, 63, 0}}});
        script.step({{Code::RunStep, 0, 0, 0, 0, 0, 0, 0}, {Code::Leave, 0, 0, 0, 0, 0, 0, script.constant({0})}});
        g_links_of_step.clear();
        const auto pc_step = std::exchange(before_link_step, quest ? +[](void*) { return false; } : before_link_step);
        const auto browser = std::exchange(open_in_browser, +[](const std::string& link) { g_links_of_step.push_back("browser " + link); });
        script.start(true);
        script.frame();
        script.frame();
        before_link_step = pc_step;
        open_in_browser = browser;
        return g_links_of_step;
    };
    const std::string good = "https://a.example/b?c=d";
    check(opened(good, true) == std::vector{good} && opened(good, false) == std::vector{"browser " + good}, "an https address opens on both");
    for (const char* const link : kNoWebAddress)
        check(opened(link, true).empty() && opened(link, false).empty(), std::string("a script's text opens nothing: ") + link);
}

void test_script_host() {
    const script_host::LogFn log = std::exchange(script_host::write_log, &script_log);
    test_links_made_while_running();
    test_calls_between_scripts();
    test_threads_that_outlive_a_call();
    test_timeline_outlives_an_outside_call();
    test_costly_scripts();
    script_host::write_log = log;
}

void test_add_collision(const std::wstring& base) {
    const std::wstring root = base + L"\\collide";
    constexpr u64 kAlpha = 0xA000000000000001ull, kDelta = 0xD000000000000001ull, kEpsilon = 0xE000000000000001ull,
                  kGamma = 0x6000000000000001ull, kStockArena = 0x576ED3F8428EBC4Bull, kGpu = 0x4444;
    const Row same{0x3333, 0x0B, fake_sha('b')};
    // The game asks for 0x0A as two resources, of which gamma's header is the same as alpha's.
    MapSpec alpha{"alpha", kAlpha, 0xA0000000000000AAull, {{0x3333, 0x0A, fake_sha('a')}, {kGpu, 0x0A, fake_sha('1')}, same}};
    alpha.real_manifest = true;
    write_map(root, alpha);
    MapSpec delta{"delta", kDelta, 0xD0000000000000AAull, {same}};
    delta.scripts = {{0xABC0000000000001ull, false, "delta-script"}};
    write_map(root, delta);
    // delta's new script hash with different bytes
    MapSpec epsilon{"epsilon", kEpsilon, 0xE0000000000000AAull, {{0x3333, 0x0E, fake_sha('e')}}};
    epsilon.scripts = {{0xABC0000000000001ull, false, "epsilon-script"}};
    write_map(root, epsilon);
    // alpha's keys, one with different bytes
    MapSpec gamma{"gamma", kGamma, 0x60000000000000AAull, {{0x3333, 0x0A, fake_sha('a')}, {kGpu, 0x0A, fake_sha('2')}, same}};
    gamma.real_manifest = true;
    write_map(root, gamma);
    // delta's package id
    write_map(root, {"zeta", 0xF000000000000001ull, 0xD0000000000000AAull, {{0x3333, 0x0F, fake_sha('f')}}});

    const std::string script = kScripts + "abc0000000000001.dll";
    {
        Harness t(root, L"echovr.exe");
        check(!t.loader.arbitration().add_accepted(t.index("zeta")) && t.logged("loader.plan.refused zeta.kfclvl: package id") &&
                  t.noticed("zeta.kfclvl can't be played"),
              "only a second map with the same package id is refused, and the player is told");
        check(t.mount_each() == "alpha:add delta:add epsilon:add gamma:add", "maps that share names all mount");

        const auto lookup = [&](u64 type, u64 name) {
            const LiveTable* live = t.loader.live().load();
            return live ? live->redirect(type, name) : u64{0};
        };
        const auto alpha_keys = manifest_keys(read_file(t.serve(manifest_path(0xA0000000000000AAull))));
        const auto gamma_keys = manifest_keys(read_file(t.serve(manifest_path(0x60000000000000AAull))));
        const auto is_from = [&](const std::set<std::pair<u64, u64>>& keys) {
            const u64 own = lookup(0x3333, 0x0A);
            return own != 0 && own == lookup(kGpu, 0x0A) && keys.contains({0x3333, own}) && keys.contains({kGpu, own});
        };
        check(alpha_keys.size() == 3 && !alpha_keys.contains({kGpu, 0x0A}) && !gamma_keys.contains({kGpu, 0x0A}) &&
                  alpha_keys.contains({0x3333, 0x0B}) && gamma_keys.contains({0x3333, 0x0B}),
              "the contested resource has a name of its own in each package, the shared one keeps its name");

        check(!t.fire(kGamma, Origin::Api, 1).block && is_from(gamma_keys), "gamma plays with its own bytes");
        check(lookup(0x3333, 0x0B) == 0, "a shared name is not redirected");
        t.loader.session()->on_unload(&t.spaces[1]);
        check(!t.fire(kAlpha, Origin::Api, 1).block && is_from(alpha_keys), "then alpha with its own");

        t.probe.resident = {{kGpu, 0x0A}, {0x3333, 0x0A}};
        check(!t.fire(kStockArena, Origin::Api, 2).block && t.live() == "alpha" && is_from(alpha_keys),
              "a sub level of the game leaves alpha's names alone");
        t.loader.session()->on_unload(&t.spaces[2]);
        check(!t.fire(kGamma, Origin::Api, 2).block && t.live() == "alpha,gamma" && is_from(alpha_keys),
              "gamma as a sub level: the played map comes first and nothing is refused");
        check(t.logged("loader.live.overlap 0000000000004444:000000000000000a"), "and the log says so");
        t.loader.session()->on_unload(&t.spaces[2]);
        check(t.live() == "alpha" && is_from(alpha_keys), "the sub level leaves first: alpha's names stay");
        t.fire(kGamma, Origin::Api, 2);
        t.loader.session()->on_unload(&t.spaces[1]);
        check(t.live() == "gamma" && is_from(gamma_keys), "alpha leaves first: the sub level's names stay");
        t.loader.session()->on_unload(&t.spaces[2]);
        check(t.live() == "none", "nothing stays behind");

        t.probe.resident.clear();
        t.fire(kDelta, Origin::Api, 1);
        check(read_file(t.serve_script(script)) == "delta-script", "delta plays with its script");
        t.loader.session()->on_unload(&t.spaces[1]);
        t.fire(kEpsilon, Origin::Api, 1);
        check(read_file(t.serve_script(script)) == "epsilon-script", "epsilon with its own under the same name");
        if (g.failures) t.dump();
    }
    Harness bare(root, L"echovr.exe");
    bare.loader.without_level_hooks();
    check(bare.mount(kGamma).empty() && bare.noticed("gamma.kfclvl can't be played beside"),
          "without the level-scoped hooks a map that shares names doesn't mount, and the player is told");
}

void test_gated_fallback(const std::wstring& base) {
    const std::wstring root = base + L"\\gated";
    write_two_maps(root);
    {
        Harness t(root, L"echovr.exe -level alpha");
        check(t.loader.on_level_load(kGlobalRootLevel, false).empty() && t.logged("loader.mount.deferred the resource manager"),
              "no mount while the resource manager is null");
        check(t.loader.on_level_load(kMenuInGame, true).empty(), "a stock menu level does not trigger the mount");
        check(t.mount(kAlphaLevel) == "alpha:add", "root missed: the -level map mounts at its own level load");
        check(t.mount(kBetaLevel) == "beta:add", "and beta at its own");
    }
    Harness t(root, L"echovr.exe");
    check(t.mount(kMenuMaster).empty() && t.mount(kGlobalRootLevel).empty() && t.mount(kMenuInGame).empty(),
          "no -level: stock levels mount nothing");
    check(!t.logged("loader.mount.deferred"), "a map waiting for its own level is not logged as a deferral (a warning)");
}

// A map's adds mount at its own level's load, or at r14_glb_global_root when -level names it or it
// replaces a process-scoped level. A copy of mpl_arena_a under its own level name (clone_source_hash
// mpl_arena_a) never mounts while the stock arena loads.
void test_mount_follows_own_level(const std::wstring& base) {
    constexpr u64 kClone = 0xC100000000000001ull;
    MapSpec clone{"arena_clone", kClone, 0xC1000000000000AAull, {{T1, 0xC1, fake_sha('c')}}};
    clone.clone_source = kArenaA;
    clone.config = {{kRulesKey, 0xC1}};   // like the clone that broke stock arena: one config redirect
    // The fires nevr logs for a stock mpl_arena_a match.
    const u64 stock_arena[] = {kMenuMaster, kGlobalRootLevel, kGlobalMp, kMenuInGame, kArenaA};
    const auto mount_all = [&](Harness& t) {
        std::string s;
        for (u64 level : stock_arena) {
            const std::string at = t.mount(level);
            if (!at.empty()) s += (s.empty() ? "" : " ") + at;
        }
        return s;
    };

    const std::wstring root = base + L"\\own_level";
    write_map(root, clone);
    {
        Harness t(root, L"echovr.exe -level mpl_arena_a");
        check(t.logged("loader.plan.mount arena_clone.kfclvl at its own level load"), "the clone's mount is planned for its own level");
        check(mount_all(t).empty(), "stock mpl_arena_a's whole load sequence mounts nothing of its clone");
        check(!t.fire(kArenaA, Origin::Api, 1).block && t.live() == "none", "and the clone is not live in stock arena");
    }
    {
        Harness t(root, L"echovr.exe");
        check(!t.loader.map_level_loaded(), "no map's level is loaded at the start");
        check(mount_all(t).empty() && !t.loader.map_level_loaded(), "no -level (a client): stock arena's sequence mounts nothing of the clone either");
        check(t.mount(kClone) == "arena_clone:add", "the clone mounts at its own level load");
        check(!t.fire(kClone, Origin::Api, 1).block && t.live() == "arena_clone", "and is live there");
        check(t.mount(kClone).empty() && t.mount(kGlobalRootLevel).empty(), "it never mounts twice");
        t.mount(kArenaA);
        check(t.loader.map_level_loaded(), "the stock level the clone stands on doesn't end the map");
        t.loader.session()->on_unload(&t.spaces[1]);
        t.mount(kMenuMaster);
        check(!t.loader.map_level_loaded(), "the menu does");
    }
    {
        Harness t(root, L"echovr.exe -level arena_clone");
        check(t.logged("loader.plan.mount arena_clone.kfclvl at r14_glb_global_root (pre-armed)"), "-level names it: planned for the root");
        check(t.mount(kMenuMaster).empty() && t.mount(kGlobalRootLevel) == "arena_clone:add",
              "the map -level names mounts at r14_glb_global_root, not at the menu before it");
        check(t.mount(kClone).empty(), "and not again at its own level");
    }

    const std::wstring both = base + L"\\own_level_both";
    write_map(both, clone);
    write_map(both, arena_replacement("my_arena", 'r'));
    MapSpec global{"my_global_mp", kGlobalMp, 0x6D000000000000AAull, {{T1, 0x6D, fake_sha('d')}}};
    global.parent = kGlobalRootLevel;
    global.replaces = true;
    write_map(both, global);
    {
        Harness t(both, L"echovr.exe");
        check(t.logged("loader.plan.mount my_global_mp.kfclvl at r14_glb_global_mp or r14_glb_global_root, whichever "
                       "loads first (process-scoped)") &&
                  t.logged("loader.plan.mount my_arena.kfclvl at its own level load"),
              "each map's mount point is logged");
        check(mount_all(t) == "my_global_mp:add my_arena:add",
              "stock arena's sequence mounts the process-scoped replacement at the root and arena's replacement at arena");
        check(t.mount(kClone) == "arena_clone:add", "the clone still mounts at its own level");
    }
    {
        Harness t(both, L"echovr.exe -level mpl_arena_a");
        check(mount_all(t) == "my_arena:add my_global_mp:add", "-level mpl_arena_a: its replacement mounts at the root too");
        if (g.failures) t.dump();
    }

    // mnu_master loads before the root, so a process-scoped replacement of it mounts at its own fire.
    const std::wstring menu = base + L"\\own_level_menu";
    MapSpec menu_map{"my_menu", kMenuMaster, 0x6E000000000000AAull, {{T1, 0x6E, fake_sha('9')}}};
    menu_map.parent = kGlobalRootLevel;
    menu_map.replaces = true;
    write_map(menu, menu_map);
    {
        Harness t(menu, L"echovr.exe");
        check(t.logged("loader.plan.mount my_menu.kfclvl at mnu_master or r14_glb_global_root, whichever loads first "
                       "(process-scoped)"),
              "a mnu_master replacement's plan line names mnu_master");
        check(t.mount(kMenuMaster) == "my_menu:add" && t.mount(kGlobalRootLevel).empty(),
              "and it mounts at mnu_master, the first fire, not again at the root");
        if (g.failures) t.dump();
    }
}

// The game's step that opens a web page, up to the open itself, and the browser.
int g_opened = 0;
std::vector<std::string> g_pages;
std::int64_t __fastcall fake_open_link(void* thread) {
    u64& state = *reinterpret_cast<u64*>(static_cast<char*>(thread) + 0x18);
    if (state == 1) {
        ++g_opened;
        state = 2;
    }
    return -1;
}

void test_links_of_game_scripts(const std::wstring& base) {
    constexpr u64 kLevel = 0xC200000000000001ull;
    const std::wstring root = base + L"\\links";
    write_map(root, {"linkmap", kLevel, 0xC2000000000000AAull, {{T1, 0xC3, fake_sha('c')}}});   // nothing but a new level
    Harness t(root, L"echovr.exe");
    std::vector<std::string> lines;
    g_link.original = &fake_open_link;
    g_link.loader = &t.loader;
    g_link.log = [&](std::string_view line) { lines.emplace_back(line); };
    g_link.refused = 0;
    script_host::open_in_browser = [](const std::string& link) { g_pages.push_back(link); };

    // Whether the browser opens this link; either way the script has to go on.
    const auto opens = [](std::string_view link, u64 state = 1) {
        alignas(8) char thread[0x100]{};
        alignas(8) char inputs[80]{};
        std::memcpy(inputs, link.data(), link.size());
        const char* at = inputs;
        std::memcpy(thread + 0x18, &state, 8);
        std::memcpy(thread + 0xB0, &at, 8);
        g_opened = 0;
        g_pages.clear();
        const std::int64_t rc = h_OpenLink(thread);
        std::memcpy(&state, thread + 0x18, 8);
        check(rc == -1 && state != 1, "the script goes on");
        return g_pages == std::vector<std::string>{std::string(link)};
    };
    const std::string bad = "https://a.example/\"&calc", full(64, 'a');
    check(!opens(bad) && g_opened == 1 && lines.empty(), "no map's level: the game opens what it always opened");
    t.mount(kLevel);
    for (const std::string link : {"https://www.youtube.com/watch?v=dQw4w9WgXcQ&t=42s", "https://echo.example:8443/a_b-c%20d?e=(f)#g"})
        check(opens(link) && g_opened == 0, "a map's level: the loader opens this link, not the game: " + link);
    for (const std::string& link : {bad, std::string("http://a.example"), std::string("calc.exe"), std::string("https://"), std::string("https://a b"),
                                    std::string("https://a/|b"), std::string("https://a/%PATH%"), std::string("https://me@a.example"), std::string(),
                                    "https://" + full.substr(8)})
        check(!opens(link) && g_pages.empty() && g_opened == 0, "a map's level: this link doesn't open: " + link);
    g_link.refused = 0;
    lines.clear();
    for (const char* const link : kNoWebAddress)
        check(!opens(link) && g_pages.empty() && g_opened == 0, std::string("nor does this one: ") + link);
    check(!opens(bad, 0) && !opens(bad, 2) && lines.size() == 10, "a step that isn't about to open says nothing");
    check(!opens(bad) && lines.size() == 10, "ten lines at most");
    check(std::ranges::none_of(lines, [](const std::string& l) { return l.find("example") != l.npos || l.find("calc") != l.npos; }),
          "the lines don't hold the link");
    t.mount(kMenuMaster);
    check(!opens(bad) && g_opened == 1, "back in the menu: as without a map");
    script_host::open_in_browser = nullptr;
    g_link.original = nullptr;
    g_link.loader = nullptr;
    g_link.log = {};
}

// Group 8 (loader half): one override, one config redirect and the replacement flag, through a LiveTable.
void test_seam(const std::wstring& base) {
    const std::wstring root = base + L"\\seam";
    MapSpec m{"seam_arena", kArenaA, 0x5E000000000000AAull, {{T1, 0x5E, fake_sha('e')}, {T1, 0x5F, fake_sha('f')}}};
    m.overrides = {{T1, kStockName, 0x5E}};
    m.config = {{kRulesKey, 0x5F}};
    m.replaces = true;
    write_map(root, m);
    check(resolve_installed_maps(root, false, false) == 0, "--resolve: every override row and config redirect resolves");
    Harness t(root, L"echovr.exe -level seam_arena");
    t.mount();
    check(!t.fire(kArenaA, Origin::Api, 1).block && t.live() == "seam_arena", "the replacement is live at its level");
    const LiveTable* live = t.loader.live().load();
    check(live && live->redirect(T1, kStockName) == 0x5E && live->config_alias(kRulesKey) == 0x5F &&
              live->redirect(T1, 0x5E) == 0,
          "the published table answers the stock key and the config key, and nothing else");
    t.loader.session()->on_unload(&t.spaces[1]);
    check(t.loader.live().load() == nullptr, "and unpublishes at its unload");
}

// P1b's late check (loader.override.late), counted: rows of x resident before x served them.
void test_late_count(const std::wstring& base) {
    const std::wstring root = base + L"\\late";
    constexpr u64 S1 = 0x2000000000000001ull, S2 = 0x2000000000000002ull, S3 = 0x2000000000000003ull;
    MapSpec m{"latemap", 0x8000000000000001ull, 0x80000000000000AAull,
              {{T1, 0x81, fake_sha('1')}, {T1, 0x82, fake_sha('2')}, {T1, 0x83, fake_sha('3')}}};
    m.overrides = {{T1, S1, 0x81}, {T1, S2, 0x82}, {T1, S3, 0x83}};
    write_map(root, m);
    for (int served = 0; served < 2; ++served) {
        Harness t(root, L"echovr.exe -level latemap");
        t.mount();
        t.fire(kMenuInGame, Origin::Api, 1);
        if (served) check(t.loader.live().load()->redirect(T1, S1) == 0x81, "row S1 served while pre-armed");
        t.probe.resident = {{T1, S1}, {T1, S2}};
        const Verdict v = t.fire(0x8000000000000001ull, Origin::Api, 2);
        const std::string want = "loader.override.late latemap " + std::string(served ? "1" : "2");
        check(!v.block && t.logged(want) && std::count_if(t.log.begin(), t.log.end(), [](const std::string& l) {
                  return l.rfind("loader.override.late ", 0) == 0;
              }) == 1,
              "M->M: resident rows x has not served are counted once: " + want);
        if (g.failures) t.dump();
    }
}

Origin origin_named(const std::string& s) {
    if (s == "api") return Origin::Api;
    if (s == "parent") return Origin::Parent;
    if (s == "statemask") return Origin::StateMask;
    if (s == "netgame") return Origin::NetGame;
    if (s == "untraced") return Origin::Untraced;
    return Origin::None;
}

const char* class_name(FireClass c) {
    switch (c) {
        case FireClass::PlayMap:   return "playmap";
        case FireClass::PlayStock: return "playstock";
        case FireClass::Session:   return "session";
        case FireClass::Inherit:   return "inherit";
    }
    return "?";
}

// Group 6: real r14 level-load sequences replayed through LevelSession, origins and gamespaces as annotated.
void test_log_replay() {
    for (const char* name : {"fires_gauss_r14.tsv", "fires_server_r14.tsv", "fires_client_r14.tsv"}) {
        const auto rows = read_tsv(kRepo / "loader/test/fixtures" / name);
        std::vector<InstalledMap>                  maps;
        std::vector<std::unique_ptr<MapRedirects>> owned;
        std::vector<std::vector<std::string>>      events;
        for (const auto& r : rows) {
            if (r[0] != "map") {
                events.push_back(r);
                continue;
            }
            InstalledMap m;
            m.file_name = r[1] + ".kfclvl";
            m.manifest.name = r[1];
            parse_hash16(r[2], m.manifest.level_hash);
            parse_hash16(r[3], m.manifest.parent_hash);
            parse_hash16(r[4], m.manifest.clone_source_hash);
            m.manifest.replaces_stock = std::any_of(kStockLevels.begin(), kStockLevels.end(),
                                                    [&](const StockLevel& s) { return s.hash == m.manifest.level_hash; });
            owned.push_back(std::make_unique<MapRedirects>(maps.size(), std::vector<OverrideRow>{{T1, kStockName, 0x99, {}}},
                                                           std::vector<ConfigSwap>{}));
            maps.push_back(std::move(m));
        }
        std::vector<MapRedirects*> pointers;
        for (const auto& o : owned) pointers.push_back(o.get());
        std::vector<std::string>      log;
        std::atomic<const LiveTable*> live{nullptr};
        LevelSession session(maps, pointers, kStockLevels, std::nullopt, live,
                             [&](std::string_view line) { log.emplace_back(line); });
        for (std::size_t i = 0; i < maps.size(); ++i) session.on_adds_merged(i, true);

        FakeProbe                  probe;
        std::map<std::string, int> spaces;
        check(!maps.empty() && events.size() >= 4, std::string(name) + " read");
        for (const auto& e : events) {
            const std::string at = std::string(name) + ":" + e[0] + " " + e[1] + " 0x" + e[2];
            u64 level = 0;
            parse_hash16(e[2], level);
            const void* gs = &spaces[e[4]];
            if (e[1] == "load") {
                const Fire fire{level, origin_named(e[3]), gs};
                const FireClass c = session.classify(fire);
                check(class_name(c) == e[5], at + ": class " + class_name(c) + ", annotated " + e[5]);
                check(!session.on_fire(fire, probe).block, at + ": continues");
                session.on_fire_done(gs, probe);
            } else {
                check(session.on_unload(gs) == level, at + ": the unload returns the level fired on that gamespace");
            }
            check(live_of(log) == e[6] && (live.load() == nullptr) == (e[6] == "none"),
                  at + ": live=" + live_of(log) + ", expected " + e[6]);
        }
        if (g.failures) {
            for (const std::string& l : log) std::printf("\n    | %s", l.c_str());
        }
    }
}

}  // namespace

bool write_fixture_maps(const std::wstring& root) {
    const int before = g.failures;
    write_two_maps(root, false);   // the real DLL refuses the made-up scripts
    return g.failures == before;
}

int check_renamed_copies(const std::wstring& game_folder, const std::wstring& work, std::span<const std::wstring> maps) {
    int renamed = 0, others = 0;
    ScriptGate gate;
    gate.configure({game_folder, work});
    for (const std::wstring& path : maps) {
        const std::string bytes = read_bytes(path);
        mz_zip_archive    zip{};
        if (!mz_zip_reader_init_mem(&zip, bytes.data(), bytes.size(), 0)) continue;
        const std::string map = std::filesystem::path(path).stem().string();
        for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&zip); ++i) {
            char name[512];
            mz_zip_reader_get_filename(&zip, i, name, sizeof name);
            const std::string_view member(name);
            if (!member.starts_with(echo::kfclvl::kOverlayScriptsDir) || !member.ends_with(".dll")) continue;
            std::size_t       size = 0;
            void*             data = mz_zip_reader_extract_to_heap(&zip, i, &size, 0);
            const std::string dll(static_cast<const char*>(data), data ? size : 0);
            mz_free(data);
            ScriptInfo row;
            row.kind = ScriptKind::Game;
            row.sha256 = sha_of(dll);
            parse_hash16(member.substr(echo::kfclvl::kOverlayScriptsDir.size(), 16), row.asset);
            bool same = false;
            for (const echo::kfclvl::GameScript& s : echo::kfclvl::kGameScripts) {
                if (same || s.size != dll.size()) continue;
                const std::string               stock = read_bytes(game_folder + L"\\" + widen(hash16(s.asset)) + L".dll");
                const std::vector<std::uint8_t> image(stock.begin(), stock.end());
                std::vector<echo::level_hash::RawRange> code;
                if (echo::level_hash::executable_ranges(image, code) != nullptr) continue;
                row.source = s.asset;
                row.level_from.clear();
                for (const StockLevel& level : kStockLevels) {
                    const auto sites = echo::level_hash::find_sites(image, code, level.hash);
                    if (sites.immediates.empty()) continue;
                    u64 to = 0;
                    std::memcpy(&to, dll.data() + sites.immediates[0], sizeof to);
                    for (const std::string& target : {map, map + "_" + std::string(level.name)}) {
                        if (echo::rad_fold(echo::kRadFoldSeed, target) == to) row.level_from.push_back({std::string(level.name), target});
                    }
                }
                std::string why;
                same = !row.level_from.empty() && gate.map_script(row, why).has_value();
            }
            ++(same ? renamed : others);
            std::printf("%s %s %s\n", same ? "SAME " : "other", map.c_str(), hash16(row.asset).c_str());
        }
        mz_zip_reader_end(&zip);
    }
    std::printf("%d copies made by the loader equal the editor's byte for byte, %d scripts are something else\n", renamed, others);
    return renamed == 0 ? 1 : 0;
}

int resolve_installed_maps(const std::wstring& root, bool testmap, bool verbose) {
    const auto say = [verbose](const char* format, auto... args) {
        if (verbose) std::printf(format, args...);
    };
    const LogSink print = [&](std::string_view line) { say("%.*s\n", static_cast<int>(line.size()), line.data()); };
    MapLoader loader;
    loader.start({root, L"echovr.exe", {}, root + L"\\maps", testmap}, print);
    int bad = 0;
    for (std::size_t i = 0; i < loader.maps().size(); ++i) {
        const MapManifest& mf = loader.maps()[i].manifest;
        for (const ScriptInfo& s : mf.scripts) {   // unpacked and checked by the gate, never loaded
            if (s.kind != ScriptKind::Dll || s.is_override) continue;   // an override is served only while its map is live
            char      out[kEnginePathChars * 3];
            const bool ok = loader.redirect((kScripts + hash16(s.asset) + ".dll").c_str(), out, sizeof out, nullptr);
            bad += !ok;
            say("resolve %s script:%s %s\n", mf.name.c_str(), hash16(s.asset).c_str(), ok ? "ok" : "REFUSED");
        }
        MapRedirects* redirects = loader.redirects(i);
        if (!redirects) {
            say("resolve %s: no override rows or config redirects\n", mf.name.c_str());
            continue;
        }
        MapRedirects* const one[] = {redirects};
        const auto table = LiveTable::build(one, print);
        for (const auto& e : mf.override_entries) {
            const u64 got = table->redirect(e.type, e.name);
            bad += got != e.alias;
            say("resolve %s %s:%s -> %s %s\n", mf.name.c_str(), hash16(e.type).c_str(), hash16(e.name).c_str(),
                        hash16(got).c_str(), got == e.alias ? "ok" : "WRONG");
        }
        for (const auto& c : mf.config_redirects) {
            const u64 got = table->config_alias(c.key);
            bad += got != c.alias;
            say("resolve %s config:%s -> %s %s\n", mf.name.c_str(), hash16(c.key).c_str(), hash16(got).c_str(),
                        got == c.alias ? "ok" : "WRONG");
        }
    }
    return loader.has_maps() && bad == 0 ? 0 : 1;
}

MapLoaderTally test_d2c_maploader(const std::wstring& base_dir) {
    g = {};
    g_fixture_dlls.reserve(1024);   // a harness keeps a view of it while later fixtures are written
    const std::wstring base = base_dir + L"\\p1c";
    remove_tree(base);
    std::filesystem::create_directories(base);
    const std::wstring adds = base + L"\\adds";
    test_adds_and_packages(adds);
    test_passthrough(adds);
    test_override_scripts_follow_live(adds);
    test_prearm_and_mount_result(base + L"\\prearm");
    test_host_allow(base + L"\\allow");
    test_folder_choice(base);
    test_maps_folder(base);
    test_pick(base);
    test_formats_and_roster(base);
    test_refusals(base);
    test_refused_levels(base);
    test_damaged_part(base);
    test_long_paths(base);
    test_cache_folders(base);
    test_zero_size_member(base);
    test_stock_script_is_an_override(base);
    test_foreign_dll_never_runs(base);
    test_named_game_scripts(base);
    test_own_programs(base);
    test_script_host();
    test_add_collision(base);
    test_gated_fallback(base);
    test_mount_follows_own_level(base);
    test_links_of_game_scripts(base);
    test_seam(base);
    test_late_count(base);
    test_log_replay();
    remove_tree(base);
    return g;
}
