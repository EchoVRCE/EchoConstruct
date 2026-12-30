// The .nevrmap writer (CDN_DESIGN 10.3 E1) over a synthetic stock index: the package's members and index, that no
// stock file travels, every refusal with its reason, and the Quest level name. Must-fails (tests/cdn/e1.cmake):
// --mutant ships-stock, no-platform, quest-no-suffix; android-skips-soundbank (QUEST-PARITY Q1).
#include <echo/distribution/nevrmap_writer.hpp>
#include <echo/distribution/nevrres_writer.hpp>
#include <echo/foundation/data_overlay.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <miniz.h>
#include "synthetic_pe.hpp"
#include <yyjson.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#include "../scratch_guard.hpp"
#pragma comment(lib, "bcrypt.lib")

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

nm::Sha256 sha_of(std::span<const u8> bytes) {
    nm::Sha256         out{};
    BCRYPT_ALG_HANDLE  alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 && BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0) {
        BCryptHashData(hash, const_cast<PUCHAR>(bytes.data()), static_cast<ULONG>(bytes.size()), 0);
        BCryptFinishHash(hash, out.data(), static_cast<ULONG>(out.size()), 0);
    }
    if (hash != nullptr) BCryptDestroyHash(hash);
    if (alg != nullptr) BCryptCloseAlgorithmProvider(alg, 0);
    return out;
}

std::string sha_hex_of(std::span<const u8> bytes) {
    std::string text;
    char        digits[3];
    for (const u8 b : sha_of(bytes)) {
        std::snprintf(digits, sizeof digits, "%02x", b);
        text += digits;
    }
    return text;
}

std::vector<u8> bytes_of(std::string_view prefix, std::size_t n, u32 seed) {
    std::vector<u8> out(n);
    u32             x = seed;
    for (std::size_t i = 0; i < n; ++i) out[i] = static_cast<u8>((x = x * 1103515245u + 12345u) >> 16);
    std::memcpy(out.data(), prefix.data(), std::min(prefix.size(), n));
    return out;
}

class FakeStock final : public nm::StockFacts {
public:
    std::map<std::pair<u64, u64>, std::vector<u8>> rows;
    std::vector<nm::Sha256>                        extra_shas;   // stock files under keys this fixture does not list
    std::map<u64, nm::Sha256>                      scripts;
    std::vector<u64>                               script_list;
    std::map<u64, u64>                             levels;
    std::map<u64, std::vector<u8>>                 script_dlls;

    bool contains(u64 type, u64 name) const override { return rows.count({type, name}) != 0; }
    Result<std::vector<u8>> stock_bytes(u64 type, u64 name) const override {
        const auto row = rows.find({type, name});
        if (row != rows.end()) return Result<std::vector<u8>>(row->second);
        return Result<std::vector<u8>>(std::vector<Diagnostic>{{Severity::Blocking, "TEST.NO_STOCK_BYTES", "no stock bytes", {}, {}}});
    }
    Result<std::vector<u8>> stock_script_bytes(u64 asset) const override {
        const auto dll = script_dlls.find(asset);
        if (dll != script_dlls.end()) return Result<std::vector<u8>>(dll->second);
        return Result<std::vector<u8>>(std::vector<Diagnostic>{{Severity::Blocking, "TEST.NO_STOCK_SCRIPT", "no stock script", {}, {}}});
    }
    // Every aligned 4 KiB block of every stock row and script (E0's index, by plain search: the fixture is small).
    std::optional<u64> find_stock_block(std::span<const u8> bytes) const override {
        const auto holds_block_of = [&](const std::vector<u8>& file) {
            for (std::size_t at = 0; at + nm::kStockBlockSize <= file.size(); at += nm::kStockBlockSize) {
                const auto first = file.begin() + static_cast<std::ptrdiff_t>(at);
                if (std::search(bytes.begin(), bytes.end(), first, first + static_cast<std::ptrdiff_t>(nm::kStockBlockSize)) != bytes.end()) return true;
            }
            return false;
        };
        for (const auto& [key, row] : rows) {
            if (holds_block_of(row)) return key.second;
        }
        for (const auto& [asset, dll] : script_dlls) {
            if (holds_block_of(dll)) return asset;
        }
        return std::nullopt;
    }
    Result<bool> same_bytes(u64 type, u64 name, std::span<const u8> bytes) const override {
        const std::vector<u8>& stock = rows.at({type, name});
        return std::equal(stock.begin(), stock.end(), bytes.begin(), bytes.end());
    }
    bool contains_bytes_sha256(const nm::Sha256& sha) const override {
        if (std::find(extra_shas.begin(), extra_shas.end(), sha) != extra_shas.end()) return true;
        return std::any_of(rows.begin(), rows.end(), [&](const auto& row) { return sha_of(row.second) == sha; });
    }
    std::span<const u64>      stock_scripts() const override { return script_list; }
    std::optional<nm::Sha256> stock_script_sha256(u64 asset) const override {
        const auto at = scripts.find(asset);
        return at == scripts.end() ? std::nullopt : std::optional(at->second);
    }
    std::optional<u64> stock_parent(u64 level) const override {
        const auto at = levels.find(level);
        return at == levels.end() ? std::nullopt : std::optional(at->second);
    }
};

// The PNG container E1 and E2 accept (signature, IHDR, IEND; CRCs unread), with `filler` in a private chunk.
std::vector<u8> png_with(std::span<const u8> filler = {}) {
    std::vector<u8> png = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a, 0, 0, 0, 13, 'I', 'H', 'D', 'R', 0, 0, 0, 1, 0, 0, 0, 1, 8, 0, 0, 0, 0, 0, 0, 0, 0};
    if (!filler.empty()) {
        const u32 n = static_cast<u32>(filler.size());
        png.insert(png.end(), {static_cast<u8>(n >> 24), static_cast<u8>(n >> 16), static_cast<u8>(n >> 8), static_cast<u8>(n), 'p', 'r', 'V', 't'});
        png.insert(png.end(), filler.begin(), filler.end());
        png.insert(png.end(), {0, 0, 0, 0});
    }
    png.insert(png.end(), {0, 0, 0, 0, 'I', 'E', 'N', 'D', 0, 0, 0, 0});
    return png;
}

constexpr u64 kType = 0x4A4C32C49300B8A0ULL;
constexpr u64 kRulesType = 0x1E9C2F0C71B4E5A3ULL;

struct Fixture {
    FakeStock                    stock;
    std::deque<std::vector<u8>>  owned;   // a deque: keep() hands out spans into it
    std::vector<u8>              stock_same, stock_changed, stock_rules, stock_planted, stock_dll, rekey_source_dll, stock_texture;
    std::vector<std::size_t>     rekey_sites;
    static constexpr u64         kStockLevel = 0x3F9915D3001DC28Eull;
    u64                          carried_asset = 0xC0FFEE0000000001ull, rekey_source = 0xC0FFEE0000000002ull;

    Fixture() {
        stock_same = bytes_of("same", 300, 1);
        stock_changed = bytes_of("chg", 300, 2);
        stock_rules = bytes_of("{\"rules\":1}", 200, 3);
        stock_planted = bytes_of("planted", 400, 4);
        stock_dll = bytes_of("MZ", 4000, 5);
        const std::vector<u64>  sites{kStockLevel, kStockLevel};
        const test::SyntheticPe source = test::synthetic_pe(5000, 6, sites);
        rekey_source_dll = source.bytes;
        rekey_sites = source.immediates;
        stock.script_dlls[rekey_source] = rekey_source_dll;
        // Another generator than bytes_of's, so no other fixture buffer can share a 4 KiB run with it.
        stock_texture.resize(64 * 1024);
        u32 x = 30;
        for (u8& v : stock_texture) v = static_cast<u8>((x = x * 1664525u + 1013904223u) >> 24);
        stock.rows[{kType, hash_of("stock_texture")}] = stock_texture;
        stock.rows[{kType, hash_of("stock_same")}] = stock_same;
        stock.rows[{kType, hash_of("stock_changed")}] = stock_changed;
        stock.rows[{kRulesType, hash_of("mp_arena_rules")}] = stock_rules;
        stock.extra_shas.push_back(sha_of(stock_planted));
        stock.scripts[carried_asset] = sha_of(stock_dll);
        stock.scripts[rekey_source] = sha_of(rekey_source_dll);
        stock.script_list = {carried_asset, rekey_source};
        stock.levels[hash_of("r14_glb_global_root")] = 0;
        stock.levels[hash_of("r14_glb_global_mp")] = hash_of("r14_glb_global_root");
        stock.levels[hash_of("mpl_arena_a")] = hash_of("r14_glb_global_mp");
    }
    std::span<const u8> keep(std::vector<u8> b) { return owned.emplace_back(std::move(b)); }

    // A publishable map: new files (one over the 512 KiB block limit, one 4-byte stub), a stock file unchanged, the
    // arena rules under the map's own name with a stock-keyed copy the alias supersedes, a carried stock script, a
    // rekeyed stock script, an authored script and a thumbnail.
    dist::MapFile map(std::string_view name = "e1_map") {
        dist::MapFile m;
        m.name = name;
        m.gametypes = {"echo_arena"};
        m.version = "1.2.0";
        m.resources = {{kType, hash_of(std::string(name) + "/mesh_a"), keep(bytes_of("a", 2000, 10))},
                       {kType, hash_of(std::string(name) + "/big"), keep(bytes_of("b", 700 * 1024, 11))},
                       {0x991421B41DE58370ull, hash_of(std::string(name) + "/stub"), keep(std::vector<u8>(4, 0))},
                       {kType, hash_of("stock_same"), stock_same},
                       {kRulesType, hash_of(std::string(name) + "_arena_rules"), keep(bytes_of("{\"rules\":2}", 200, 12))},
                       {kRulesType, hash_of("mp_arena_rules"), keep(bytes_of("{\"rules\":2}", 200, 12))}};
        m.config_redirects = {{hash_of("mp_arena_rules"), hash_of(std::string(name) + "_arena_rules")}};
        const Result<keys::MapScopedKey> rekeyed = keys::map_scoped(name, "rekeyed/" + hex16(rekey_source));
        std::vector<u8>                  rekeyed_dll = rekey_source_dll;
        const u64                        level = hash_of(name);
        for (const std::size_t at : rekey_sites) std::memcpy(rekeyed_dll.data() + at, &level, sizeof level);
        m.scripts = {{carried_asset, stock_dll, dist::RowRole::Override},
                     {static_cast<u64>(rekeyed.value().hash), keep(std::move(rekeyed_dll)), dist::RowRole::Add}};
        m.thumbnail_png = keep(png_with(bytes_of("thumb", 100, 14)));
        return m;
    }
};

nm::NevrmapOptions options(std::string_view platform = nm::kPlatformPc) {
    nm::NevrmapOptions o;
    o.platform = platform;
    o.source_sha256.fill(0x5A);
    o.game_build = "echovr.exe 34.4.631547";
    o.stock_data_version = nm::StockDataVersion{1, 2, 3, 4, 5, 6, 7, 8};
    return o;
}

std::vector<std::string> codes_of(const std::vector<nm::NevrmapFinding>& findings) {
    std::vector<std::string> out;
    for (const nm::NevrmapFinding& f : findings) out.push_back(f.diagnostic.code);
    return out;
}

bool has_code(const std::vector<nm::NevrmapFinding>& findings, std::string_view code) {
    const std::vector<std::string> codes = codes_of(findings);
    return std::find(codes.begin(), codes.end(), code) != codes.end();
}

struct Zip {
    std::vector<std::string>                 names;
    std::map<std::string, std::vector<u8>>   members;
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
        out.names.push_back(name);
        out.members[name] = data == nullptr ? std::vector<u8>{} : std::vector<u8>(static_cast<u8*>(data), static_cast<u8*>(data) + size);
        mz_free(data);
    }
    mz_zip_reader_end(&zip);
    return out;
}

std::string str(yyjson_val* obj, const char* key) {
    const char* s = yyjson_get_str(yyjson_obj_get(obj, key));
    return s == nullptr ? "" : s;
}

std::vector<u8> export_bytes(const dist::MapFile& map, const nm::StockFacts& stock, const nm::NevrmapOptions& o, const fs::path& dir) {
    const Result<fs::path> written = nm::write_nevrmap(map, stock, o, dir, dir);
    if (!written.has_value()) {
        for (const Diagnostic& d : written.diagnostics()) std::printf("  refused %s: %s\n", d.code.c_str(), d.message.c_str());
        return {};
    }
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(written.value());
    return bytes.has_value() ? bytes.value() : std::vector<u8>{};
}

void test_pc_package(Fixture& fx, const fs::path& scratch) {
    const dist::MapFile    map = fx.map();
    const Result<fs::path> written = nm::write_nevrmap(map, fx.stock, options(), scratch / "a", scratch / "a");
    check(written.has_value() && written.value().filename() == "e1_map.windows-x86_64.nevrmap", "the PC package is written as <id>.windows-x86_64.nevrmap");
    if (!written.has_value()) {
        for (const Diagnostic& d : written.diagnostics()) std::printf("  refused %s: %s\n", d.code.c_str(), d.message.c_str());
        return;
    }
    const std::vector<u8> file = fs_bytes::read_all_bytes(written.value()).value();
    dist::MapFile         shuffled = fx.map();
    std::reverse(shuffled.resources.begin(), shuffled.resources.end());
    std::reverse(shuffled.scripts.begin(), shuffled.scripts.end());
    check(export_bytes(map, fx.stock, options(), scratch / "b") == file, "re-exporting the unchanged map gives identical bytes");
    check(export_bytes(shuffled, fx.stock, options(), scratch / "c") == file, "the package does not depend on the document's resource or script order");

    const Zip zip = read_zip(file);
    check(zip.names == std::vector<std::string>{"package.json", "set/windows-x86_64.nevrres", "thumbnail.png"},
          "the members are package.json, set/windows-x86_64.nevrres, thumbnail.png, in that order");
    check(zip.members.count("scripts/" + hex16(fx.carried_asset) + ".dll") == 0, "a carried stock script is absent");

    const std::vector<u8>& set = zip.members.at("set/windows-x86_64.nevrres");
    check(nm::validate_nevrres(set).ok(), "the set member passes validate_nevrres");
    u32 records = 0;
    std::memcpy(&records, set.data() + 0x0c, 4);
    check(records == 4, "the set holds the four map-owned files: no stock-same file, no superseded mp_arena_rules row");

    const std::string text(zip.members.at("package.json").begin(), zip.members.at("package.json").end());
    yyjson_doc*        doc = yyjson_read(text.data(), text.size(), 0);
    yyjson_val*        root = yyjson_doc_get_root(doc);
    check(doc != nullptr && str(root, "schema") == "nevr-map-package" && yyjson_get_int(yyjson_obj_get(root, "schema_version")) == 1,
          "package.json is a nevr-map-package v1 index");
    check(str(root, "platform") == "windows-x86_64", "package.json names its platform");
    check(str(root, "id") == "e1_map" && str(root, "version") == "1.2.0" && str(root, "level_name") == "e1_map" &&
              str(root, "level") == "0x" + hex16(hash_of("e1_map")) && str(root, "parent") == "0x" + hex16(hash_of("r14_glb_global_mp")),
          "the PC index's id, version, level_name <id>, level rad_hash(level_name) and parent");
    std::string source_hex;
    for (int i = 0; i < 32; ++i) source_hex += "5a";
    check(str(root, "source_sha256") == source_hex, "package.json carries the map document's source_sha256");
    // Row 87 golden: the typed version keeps sha_text(...).substr(0, 16)'s bytes, and no version keeps the "" production writes.
    check(text.find(",\"stock_data_version\":\"0102030405060708\",") != std::string::npos,
          "package.json spells stock_data_version as the eight bytes in lowercase hex");
    nm::NevrmapOptions unversioned = options();
    unversioned.stock_data_version.reset();
    const Zip         bare = read_zip(export_bytes(map, fx.stock, unversioned, scratch / "d"));
    const auto        bare_index = bare.members.find("package.json");
    check(bare_index != bare.members.end() &&
              std::string(bare_index->second.begin(), bare_index->second.end()).find(",\"stock_data_version\":\"\",") != std::string::npos,
          "no stock data version writes an empty string");
    yyjson_val* members = yyjson_obj_get(root, "members");
    bool        members_ok = yyjson_arr_size(members) == 1;
    if (members_ok) {
        yyjson_val*            m = yyjson_arr_get(members, 0);
        const std::string      path = str(m, "path");
        const std::vector<u8>& bytes = zip.members.at(path);
        const std::string      sha = sha_hex_of(bytes);
        yyjson_val*            pieces = yyjson_obj_get(m, "pieces");
        members_ok = yyjson_get_uint(yyjson_obj_get(m, "size")) == bytes.size() && str(m, "sha256") == sha && yyjson_arr_size(pieces) == 1 &&
                     str(yyjson_arr_get(pieces, 0), "sha256") == sha && yyjson_get_uint(yyjson_obj_get(yyjson_arr_get(pieces, 0), "size")) == bytes.size() &&
                     str(m, "role") == "set";
    }
    check(members_ok, "the index lists the set, one piece whose size and sha256 match the member; the thumbnail is no member");
    yyjson_val* rekeyed = yyjson_obj_get(root, "rekeyed");
    yyjson_val* pin = yyjson_arr_get(rekeyed, 0);
    check(yyjson_arr_size(rekeyed) == 1 && str(pin, "stock_source") == "0x" + hex16(fx.rekey_source) &&
              str(pin, "stock_sha256") == sha_hex_of(fx.rekey_source_dll),
          "the rekeyed stock script is a rekeyed pin on its stock source, and its DLL is not shipped");
    std::vector<u8> rebuilt = fx.rekey_source_dll;
    yyjson_val*     edits = yyjson_obj_get(pin, "edits");
    bool            edits_ok = yyjson_arr_size(edits) == fx.rekey_sites.size();
    for (std::size_t i = 0; edits_ok && i < yyjson_arr_size(edits); ++i) {
        yyjson_val*      e = yyjson_arr_get(edits, i);
        const std::size_t at = yyjson_get_uint(yyjson_obj_get(e, "at"));
        const u64        to = std::stoull(str(e, "to").substr(2), nullptr, 16);
        edits_ok = at == fx.rekey_sites[i] && yyjson_get_uint(yyjson_obj_get(e, "width")) == 8 && yyjson_obj_get(e, "from") == nullptr;
        if (edits_ok) std::memcpy(rebuilt.data() + at, &to, sizeof to);
    }
    check(edits_ok && str(pin, "result_sha256") == sha_hex_of(rebuilt) && yyjson_get_uint(yyjson_obj_get(pin, "result_size")) == rebuilt.size() &&
              str(pin, "result_sha256") == sha_hex_of(map.scripts[1].dll),
          "the rekeyed pin is a recipe: its edits rebuild the shipped copy, whose sha256 and size it names, and carry no `from`");
    yyjson_val* aliases = yyjson_obj_get(root, "config_aliases");
    yyjson_val* alias = yyjson_arr_get(aliases, 0);
    check(yyjson_arr_size(aliases) == 1 && str(alias, "key_name") == "mp_arena_rules" && str(alias, "alias_name") == "e1_map_arena_rules" &&
              str(alias, "alias") == "0x" + hex16(hash_of("e1_map_arena_rules")),
          "the arena-rules redirect is a config_aliases entry with both names");
    yyjson_doc_free(doc);
}

dist::MapFile with_duplicate(Fixture& fx, std::vector<u8> copy) {
    dist::MapFile m = fx.map();
    m.resources.push_back({kType, hash_of("e1_map/texture_copy"), fx.keep(std::move(copy))});
    return m;
}

nm::NevrmapOptions duplicate_options(const Fixture& fx) {
    nm::NevrmapOptions o = options();
    o.derived_marks = {{kType, hash_of("stock_texture"), sha_of(fx.stock_texture), kType, hash_of("e1_map/texture_copy")}};
    return o;
}

// The index's derived[0] applied to the stock texture, its inserts read from the recipe member.
std::optional<std::vector<u8>> rebuild_derived(yyjson_val* derived, const std::vector<u8>& stock, const std::vector<u8>& member) {
    yyjson_val* edits = yyjson_obj_get(derived, "edits");
    yyjson_val* ops = yyjson_obj_get(edits, "ops");
    std::vector<u8> out;
    if (str(edits, "kind") == "fields") {
        out = stock;
        for (std::size_t i = 0; i < yyjson_arr_size(ops); ++i) {
            yyjson_val*       op = yyjson_arr_get(ops, i);
            const std::size_t at = yyjson_get_uint(yyjson_obj_get(op, "at")), width = yyjson_get_uint(yyjson_obj_get(op, "width"));
            const u64         to = std::stoull(str(op, "to").substr(2), nullptr, 16);
            if (at + width > out.size()) return std::nullopt;
            std::memcpy(out.data() + at, &to, width);
        }
        return out;
    }
    for (std::size_t i = 0; i < yyjson_arr_size(ops); ++i) {
        yyjson_val*            op = yyjson_arr_get(ops, i);
        yyjson_val*            copy = yyjson_obj_get(op, "copy");
        yyjson_val*            range = copy != nullptr ? copy : yyjson_obj_get(op, "insert");
        const std::vector<u8>& source = copy != nullptr ? stock : member;
        const std::size_t      offset = yyjson_get_uint(yyjson_arr_get(range, 0)), size = yyjson_get_uint(yyjson_arr_get(range, 1));
        if (offset + size > source.size()) return std::nullopt;
        out.insert(out.end(), source.begin() + static_cast<std::ptrdiff_t>(offset), source.begin() + static_cast<std::ptrdiff_t>(offset + size));
    }
    return out;
}

void test_duplicates(Fixture& fx, const fs::path& scratch) {
    std::vector<u8> small = fx.stock_texture;
    for (std::size_t at = 1000; at < 1100; ++at) small[at] ^= 0x33;
    const dist::MapFile small_map = with_duplicate(fx, small);
    const std::vector<nm::NevrmapFinding> report = nm::nevrmap_findings(small_map, fx.stock, nm::kPlatformPc, duplicate_options(fx).derived_marks);
    check(has_code(report, nm::kFindingDerivedRoute) && !has_code(report, "NEVRMAP.RECIPE_WRITER") && !has_code(report, nm::kFindingStockBlocks),
          "a small-edit duplicate exports as a recipe, and the report names its route");
    const std::vector<u8> small_file = export_bytes(small_map, fx.stock, duplicate_options(fx), scratch / "dup_small");
    Zip zip = read_zip(small_file);
    check(zip.members.count("recipe/windows-x86_64.bin") == 0 && zip.names.size() == 3, "a fields recipe needs no recipe member");
    std::string text(zip.members["package.json"].begin(), zip.members["package.json"].end());
    check(!text.empty() && text.find("\"from\"") == std::string::npos, "no recipe JSON contains a from field (a fields recipe)");
    yyjson_doc* doc = yyjson_read(text.data(), text.size(), 0);
    yyjson_val* derived = yyjson_arr_get(yyjson_obj_get(yyjson_doc_get_root(doc), "derived"), 0);
    yyjson_val* stock = yyjson_obj_get(derived, "stock");
    check(derived != nullptr && str(derived, "name") == "0x" + hex16(hash_of("e1_map/texture_copy")) &&
              str(stock, "name") == "0x" + hex16(hash_of("stock_texture")) && str(stock, "sha256") == sha_hex_of(fx.stock_texture) &&
              str(yyjson_obj_get(derived, "result"), "sha256") == sha_hex_of(small) && rebuild_derived(derived, fx.stock_texture, {}) == small,
          "derived[] names the copy, its stock source by name and sha256, and fields that rebuild it");
    yyjson_doc_free(doc);

    std::vector<u8> grown = fx.stock_texture;
    const std::vector<u8> added = bytes_of("grow", 2000, 31);
    grown.insert(grown.begin() + 20000, added.begin(), added.end());
    const std::vector<u8> grown_file = export_bytes(with_duplicate(fx, grown), fx.stock, duplicate_options(fx), scratch / "dup_grown");
    zip = read_zip(grown_file);
    check(zip.names == std::vector<std::string>{"package.json", "set/windows-x86_64.nevrres", "recipe/windows-x86_64.bin", "thumbnail.png"},
          "a diff recipe's inserts ship as recipe/<platform>.bin after the set");
    text.assign(zip.members["package.json"].begin(), zip.members["package.json"].end());
    check(!text.empty() && text.find("\"from\"") == std::string::npos, "no recipe JSON contains a from field (a diff recipe)");
    doc = yyjson_read(text.data(), text.size(), 0);
    yyjson_val* root = yyjson_doc_get_root(doc);
    derived = yyjson_arr_get(yyjson_obj_get(root, "derived"), 0);
    yyjson_val* members = yyjson_obj_get(root, "members");
    yyjson_val* recipe = yyjson_arr_get(members, yyjson_arr_size(members) - 1);
    const std::vector<u8>& member = zip.members["recipe/windows-x86_64.bin"];
    check(str(recipe, "role") == "recipe" && str(recipe, "path") == "recipe/windows-x86_64.bin" && str(recipe, "sha256") == sha_hex_of(member) &&
              member.size() <= added.size() && str(yyjson_obj_get(derived, "edits"), "kind") == "diff" &&
              rebuild_derived(derived, fx.stock_texture, member) == grown,
          "a grown duplicate is a diff whose copies and inserts rebuild it from the stock bytes");
    yyjson_doc_free(doc);
    check(export_bytes(with_duplicate(fx, grown), fx.stock, duplicate_options(fx), scratch / "dup_grown2") == grown_file, "a recipe re-exports byte-stable");

    // CODE_AUDIT_EC2 m2: a copy that lost its mark is still a duplicate of the stock file whose block it holds.
    const std::vector<nm::NevrmapFinding> unmarked = nm::nevrmap_findings(with_duplicate(fx, small), fx.stock, nm::kPlatformPc);
    const bool implied = std::any_of(unmarked.begin(), unmarked.end(), [](const nm::NevrmapFinding& f) {
        return f.diagnostic.code == nm::kFindingDerivedRoute && f.diagnostic.message.find("has no Duplicate mark") != std::string::npos;
    });
    const bool unmarked_blocked = std::any_of(unmarked.begin(), unmarked.end(), [](const nm::NevrmapFinding& f) { return f.diagnostic.severity == Severity::Blocking; });
    check(implied && !unmarked_blocked, "a duplicate whose mark was not passed in is found by its stock block and treated as a duplicate");
    const std::vector<u8> unmarked_file = export_bytes(with_duplicate(fx, small), fx.stock, options(), scratch / "dup_unmarked");
    bool unmarked_is_recipe = false;
    if (!unmarked_file.empty()) {
        Zip                    uz = read_zip(unmarked_file);
        const std::vector<u8>& index = uz.members["package.json"];
        yyjson_doc*            udoc = yyjson_read(reinterpret_cast<const char*>(index.data()), index.size(), 0);
        yyjson_val*            uroot = yyjson_doc_get_root(udoc);
        unmarked_is_recipe = yyjson_arr_size(yyjson_obj_get(uroot, "derived")) == 1 &&
                             str(yyjson_arr_get(yyjson_obj_get(uroot, "derived"), 0), "name") == "0x" + hex16(hash_of("e1_map/texture_copy"));
        yyjson_doc_free(udoc);
    }
    check(unmarked_is_recipe, "the unmarked duplicate ships as a recipe of the stock file, never as the map's own bytes");
}

void test_refusals(Fixture& fx) {
    const auto findings_of = [&](auto edit, std::string_view platform = nm::kPlatformPc) {
        dist::MapFile m = fx.map();
        edit(m);
        return nm::nevrmap_findings(m, fx.stock, platform);
    };
    // CODE_AUDIT_EC2 N7: E1 checks the thumbnail as E2 does.
    const std::span<const u8> not_png = fx.keep(bytes_of("\x89PNG", 100, 14));
    check(has_code(findings_of([&](dist::MapFile& m) { m.thumbnail_png = not_png; }), nm::kFindingThumbnail),
          "a thumbnail that is not a PNG container is refused THUMBNAIL");
    const std::span<const u8> stock_png = fx.keep(png_with(fx.stock_texture));
    check(has_code(findings_of([&](dist::MapFile& m) { m.thumbnail_png = stock_png; }), nm::kFindingStockBytes),
          "a thumbnail holding a 4 KiB block of a game file is refused STOCK_BYTES");
    const auto planted = findings_of([&](dist::MapFile& m) { m.resources.push_back({kType, hash_of("e1_map/copy"), fx.stock_planted}); });
    check(has_code(planted, nm::kFindingStockBytes), "a planted copy of a stock file is refused NEVRMAP.STOCK_BYTES (stock bytes never ship)");

    const std::vector<u8> changed = bytes_of("other", 300, 40);
    const auto stock_key = findings_of([&](dist::MapFile& m) { m.resources.push_back({kType, hash_of("stock_changed"), changed}); });
    const auto at = std::find_if(stock_key.begin(), stock_key.end(), [](const nm::NevrmapFinding& f) { return f.diagnostic.code == nm::kFindingStockKeyChanged; });
    check(at != stock_key.end() && at->fix == nm::kFixDuplicate && at->type == kType && at->name == hash_of("stock_changed") &&
              at->diagnostic.message.find("Duplicate asset") != std::string::npos,
          "a changed stock key is refused STOCK_KEY_CHANGED, with the Duplicate asset fix and the asset to go to");

    check(has_code(findings_of([](dist::MapFile& m) { m.name = std::string(56, 'a'); }), nm::kFindingId), "a 56-character id is refused NEVRMAP.ID");
    check(!has_code(findings_of([](dist::MapFile& m) { m.name = std::string(55, 'a'); }), nm::kFindingId), "a 55-character id is accepted");
    check(has_code(findings_of([](dist::MapFile& m) { m.submode = "payload"; }), nm::kFindingSubmode), "a sub-mode is refused NEVRMAP.SUBMODE");
    check(has_code(findings_of([](dist::MapFile& m) { m.engine_limits.thread_scratch_mb = 8; }), nm::kFindingEngineLimits),
          "raised engine limits are refused NEVRMAP.ENGINE_LIMITS");
    // SND design D11: a map adds only its own bank of imported sounds; every other new bank and every changed stock bank stays refused.
    const std::span<const u8> bank_bytes = fx.keep(bytes_of("BKHD", 500, 41));
    const auto with_bank = [&](u64 name, std::span<const u8> bytes) {
        return findings_of([&](dist::MapFile& m) { m.resources.push_back({nm::kTypeSoundBank, name, bytes}); });
    };
    const auto blocks = [](const std::vector<nm::NevrmapFinding>& findings) {
        return std::any_of(findings.begin(), findings.end(), [](const nm::NevrmapFinding& f) { return f.diagnostic.severity == Severity::Blocking; });
    };
    check(has_code(with_bank(hash_of("e1_map/bank"), bank_bytes), nm::kFindingSoundbank),
          "a new sound bank the map did not make is refused NEVRMAP.SOUNDBANK");
    check(has_code(with_bank(data_name_key("other_map_sounds"), bank_bytes), nm::kFindingSoundbank) &&
              has_code(with_bank(data_name_key("e1_map_sounds#16"), bank_bytes), nm::kFindingSoundbank),
          "another map's sound bank, or a salt past #15, is refused NEVRMAP.SOUNDBANK");
    check(!blocks(with_bank(data_name_key("e1_map_sounds"), bank_bytes)) && !blocks(with_bank(data_name_key("e1_map_sounds#15"), bank_bytes)),
          "the map's own sound bank (<map>_sounds, salted up to #15) publishes");
    check(has_code(with_bank(data_name_key("e1_map_sounds"), fx.keep(fx.stock_planted)), nm::kFindingStockBytes),
          "the map's own sound bank still passes the stock-bytes check: a planted game file is refused NEVRMAP.STOCK_BYTES");
    fx.stock.rows[{nm::kTypeSoundBank, data_name_key("e1_map_sounds")}] = fx.stock_changed;
    check(has_code(with_bank(data_name_key("e1_map_sounds"), bank_bytes), nm::kFindingStockKeyChanged),
          "a changed stock sound bank is refused STOCK_KEY_CHANGED, even under the map's own bank name");
    fx.stock.rows.erase({nm::kTypeSoundBank, data_name_key("e1_map_sounds")});
    // QUEST-PARITY Q1: the Quest package's bank (CWWiseSoundBankResourceAndroid) is held to the same rule.
    const auto with_quest_bank = [&](u64 name) {
        return findings_of([&](dist::MapFile& m) { m.resources.push_back({nm::kTypeSoundBankAndroid, name, bank_bytes}); }, nm::kPlatformQuest);
    };
    const auto blocks_row = [](const std::vector<nm::NevrmapFinding>& findings, u64 name) {
        return std::any_of(findings.begin(), findings.end(),
                           [&](const nm::NevrmapFinding& f) { return f.diagnostic.severity == Severity::Blocking && f.name == name; });
    };
    check(!blocks_row(with_quest_bank(data_name_key("e1_map_sounds")), data_name_key("e1_map_sounds")) &&
              !blocks_row(with_quest_bank(data_name_key("e1_map_sounds#3")), data_name_key("e1_map_sounds#3")),
          "the Quest package's own sound bank (<id>_sounds in the <id>_lowspec level) publishes");
    check(has_code(with_quest_bank(data_name_key("other_map_sounds")), nm::kFindingSoundbank) &&
              has_code(with_quest_bank(hash_of("e1_map/bank")), nm::kFindingSoundbank),
          "a Quest sound bank the map did not make is refused NEVRMAP.SOUNDBANK");
    check(has_code(findings_of([](dist::MapFile& m) { m.config_redirects.push_back({hash_of("mp_shared_movement"), hash_of("e1_map_movement")}); }),
                   nm::kFindingConfigKey),
          "a redirect of a key outside the allowlist is refused NEVRMAP.CONFIG_KEY");
    check(has_code(findings_of([](dist::MapFile& m) { m.clone_source = "mpl_arena_a"; }), nm::kFindingClone), "a cloned map is refused NEVRMAP.CLONE");
    check(has_code(findings_of([](dist::MapFile& m) { m.name = "mpl_arena_a"; }), nm::kFindingReplacesStock),
          "a map named after a stock level is refused NEVRMAP.REPLACES_STOCK");
    check(has_code(findings_of([](dist::MapFile&) {}, ""), nm::kFindingPlatform), "a package for no platform is refused NEVRMAP.PLATFORM");
    const std::vector<u8> patched = bytes_of("MZ", 4000, 42);
    check(has_code(findings_of([&](dist::MapFile& m) { m.scripts[0].dll = patched; }), nm::kFindingScriptOverride),
          "a changed stock script is refused NEVRMAP.SCRIPT_OVERRIDE");
    const std::vector<u8> own_dll = bytes_of("MZ", 3000, 13), own_program = bytes_of("ECSP", 3000, 13);
    check(has_code(findings_of([&](dist::MapFile& m) { m.scripts.push_back({0x1234ull, own_dll, dist::RowRole::Add}); }), nm::kFindingScript) &&
              has_code(findings_of([&](dist::MapFile& m) { m.scripts.push_back({0x1234ull, {}, dist::RowRole::Add, 0, {}, own_program}); }), nm::kFindingScript),
          "a PC script of the map's own is refused, as a DLL and as a program");
    check(has_code(findings_of([&](dist::MapFile& m) { m.scripts.push_back({0x1234ull, fx.stock_dll, dist::RowRole::Add}); }), nm::kFindingStockBytes),
          "a stock script copied under a new hash is refused NEVRMAP.STOCK_BYTES");
    std::vector<u8> patched_source = fx.rekey_source_dll;
    patched_source[patched_source.size() - 10] ^= 0xFF;   // past its one whole 4 KiB block
    const std::span<const u8> patched_dll = fx.keep(std::move(patched_source));
    check(has_code(findings_of([&](dist::MapFile& m) { m.scripts.push_back({0x5678ull, patched_dll, dist::RowRole::Add}); }), nm::kFindingScript),
          "a patched stock script under a new hash is refused as a script of the map's own");
    const auto several = findings_of([](dist::MapFile& m) {
        m.submode = "payload";
        m.engine_limits.stack_max_allocs = 0x4000;
    });
    check(has_code(several, nm::kFindingSubmode) && has_code(several, nm::kFindingEngineLimits), "every refusal is reported at once, not only the first");
    // Route notes (Info, e.g. the rekey recipe's) are findings too; publishable means none is Blocking.
    std::size_t blocking = 0;
    for (const nm::NevrmapFinding& f : nm::nevrmap_findings(fx.map(), fx.stock, nm::kPlatformPc)) {
        if (f.diagnostic.severity != Severity::Blocking) continue;
        std::printf("  refused %s: %s\n", f.diagnostic.code.c_str(), f.diagnostic.message.c_str());
        ++blocking;
    }
    check(blocking == 0, "the publishable map has no refusals");

    nm::NevrmapOptions no_source = options();
    no_source.source_sha256 = {};
    const Result<fs::path> refused = nm::write_nevrmap(fx.map(), fx.stock, no_source, {}, {});
    const auto& why = refused.diagnostics();
    check(!refused.has_value() && std::any_of(why.begin(), why.end(), [](const Diagnostic& d) {
              return d.severity == Severity::Blocking && d.code == nm::kFindingSource;
          }),
          "an export that names no source document is refused NEVRMAP.SOURCE");
}

void test_quest(Fixture& fx, const fs::path& scratch) {
    dist::MapFile m = fx.map();
    m.scripts = {{0x00AA11BB22CC33DDull, fx.keep(bytes_of("\x7F" "ELF", 3000, 50)), dist::RowRole::Add}};
    check(nm::level_name_for("e1_map", nm::kPlatformQuest) == "e1_map_lowspec", "the Quest level name is <id>_lowspec");
    const std::vector<u8> file = export_bytes(m, fx.stock, options(nm::kPlatformQuest), scratch / "q");
    const Zip             zip = read_zip(file);
    check(zip.names == std::vector<std::string>{"package.json", "set/android-arm64.nevrres", "scripts/lib00aa11bb22cc33dd.so", "thumbnail.png"},
          "the Quest package's members are set/android-arm64.nevrres and scripts/lib<hash16>.so");
    std::string text;
    if (zip.members.count("package.json")) text.assign(zip.members.at("package.json").begin(), zip.members.at("package.json").end());
    yyjson_doc* doc = yyjson_read(text.data(), text.size(), 0);
    yyjson_val* root = yyjson_doc_get_root(doc);
    check(str(root, "level_name") == "e1_map_lowspec" && str(root, "level") == "0x" + hex16(hash_of("e1_map_lowspec")),
          "the Quest index's level_name ends in _lowspec and its level is rad_hash of it");
    yyjson_doc_free(doc);
    m.scripts = {{0x1234ull, fx.keep(bytes_of("MZ", 3000, 13)), dist::RowRole::Add}};
    check(has_code(nm::nevrmap_findings(m, fx.stock, nm::kPlatformQuest), nm::kFindingScript), "a PC DLL in a Quest package is refused NEVRMAP.SCRIPT");
}

}  // namespace

int main(int argc, char** argv) {
    fs::path scratch = fs::temp_directory_path() / "nevrmap_writer_tests";
    for (int i = 1; i + 1 < argc; ++i) {
        const std::string_view arg = argv[i], value = argv[i + 1];
        if (arg == "--scratch") scratch = path_from_utf8(value);
        if (arg == "--mutant" && value == "android-skips-soundbank") perf::set_mutants(value);
        if (arg == "--mutant") {
            using nm::detail::WriterMutant;
            nm::detail::set_writer_mutant(value == "ships-stock"       ? WriterMutant::ShipsStock
                                          : value == "no-platform"     ? WriterMutant::NoPlatform
                                          : value == "quest-no-suffix" ? WriterMutant::QuestNoSuffix
                                          : value == "unchecked-authored" ? WriterMutant::UncheckedAuthored
                                                                       : WriterMutant::None);
        }
    }
    std::error_code ec;
    if (!echo::test::claim_scratch(scratch)) return 2;
    Fixture fx;
    test_pc_package(fx, scratch);
    test_duplicates(fx, scratch);
    test_refusals(fx);
    test_quest(fx, scratch);
    fs::remove_all(scratch, ec);
    std::printf("nevrmap_writer_tests: %d failure(s)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
