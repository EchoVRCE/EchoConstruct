// quest_script_tests <scratch> [--mutant M] [--quest-scripts DIR --apk-libs DIR [--pc-scripts DIR]]
//
// The Quest script resource (StreamingScriptAndroid) and the arm64 module store:
//   - wrap / unwrap of synthetic modules, and every refusal: wrong size word, short resource, non-zero
//     trailer, a PC DLL image, a wrong-ABI module, a corrupted ELF;
//   - ScriptSoCache with a stand-in builder (the NDK is not needed for the store's rules): keying,
//     hit, verify on hit, a refused build, one build per key across threads, trim;
//   - with the Android NDK (ANDROID_NDK_ROOT or the SDK's ndk folder): a real module built, stored,
//     wrapped and unwrapped; otherwise that section prints SKIP and why;
//   - with the user's Quest files (flags or ECHO_QUEST_SCRIPTS / ECHO_QUEST_APK_LIBS / ECHO_PC_SCRIPTS):
//     unwrap -> rewrap is byte-identical for every stock resource, and wrap(Quest id, APK lib) equals
//     the stock resource wherever the APK has the lib. PC/Quest id equality is printed, not checked.
//
// --mutant no-size-check | no-abi-check | key-ignores-toolset | no-verify-on-hit each disables one
// rule, so the check named for it must print FAIL.

#include <echo/scripting/build.hpp>
#include <echo/scripting/quest_script.hpp>
#include <echo/scripting/so_cache.hpp>

#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "scratch_guard.hpp"

using namespace echo;
namespace fs = std::filesystem;
namespace es = echo::script;

namespace {

int g_failed = 0;

void check(bool ok, const std::string& what) {
    if (!ok) ++g_failed;
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
}

template <class T>
void put(std::vector<u8>& b, std::size_t at, T v) {
    if (b.size() < at + sizeof v) b.resize(at + sizeof v);
    std::memcpy(b.data() + at, &v, sizeof v);
}

template <class T>
T get(const std::vector<u8>& b, std::size_t at) {
    T v{};
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}

// The smallest module elf_validate accepts: one exported `setup_bindings` in .text, DT_NEEDED libc.so.
// Sections: null, .text (at 0x1000), .dynstr, .dynsym, .dynamic.
std::vector<u8> fixture_elf(u16 machine = 183) {
    std::vector<u8> b(64);
    const std::size_t text_off = b.size();
    put<u32>(b, text_off, 0xD65F03C0);   // ret
    b.resize(72);
    const std::string strings = std::string("\0setup_bindings\0libc.so\0", 24);
    const std::size_t str_off = b.size();
    b.insert(b.end(), strings.begin(), strings.end());
    const std::size_t sym_off = b.size();
    b.resize(b.size() + 24);
    put<u32>(b, b.size(), 1);
    put<u8>(b, sym_off + 28, 0x12);   // STB_GLOBAL, STT_FUNC
    put<u16>(b, sym_off + 30, 1);
    put<u64>(b, sym_off + 32, 0x1000);
    put<u64>(b, sym_off + 40, 4);
    const std::size_t dyn_off = b.size();
    put<u64>(b, dyn_off, 1);   // DT_NEEDED
    put<u64>(b, dyn_off + 8, 16);
    put<u64>(b, dyn_off + 16, 0);
    put<u64>(b, dyn_off + 24, 0);
    const std::size_t sh_off = b.size();
    const auto section = [&](u32 type, u64 flags, u64 addr, std::size_t off, std::size_t size, u32 link) {
        const std::size_t at = b.size();
        b.resize(at + 64);
        put<u32>(b, at + 4, type);
        put<u64>(b, at + 8, flags);
        put<u64>(b, at + 16, addr);
        put<u64>(b, at + 24, off);
        put<u64>(b, at + 32, size);
        put<u32>(b, at + 40, link);
    };
    section(0, 0, 0, 0, 0, 0);
    section(1, 0x6, 0x1000, text_off, 4, 0);
    section(3, 0x2, 0, str_off, strings.size(), 0);
    section(11, 0x2, 0, sym_off, 48, 2);
    section(6, 0x3, 0, dyn_off, 32, 2);
    std::memcpy(b.data(), "\x7f" "ELF", 4);
    b[4] = 2;
    b[5] = 1;
    b[6] = 1;
    put<u16>(b, 16, 3);
    put<u16>(b, 18, machine);
    put<u32>(b, 20, 1);
    put<u64>(b, 0x28, sh_off);
    put<u16>(b, 0x34, 64);
    put<u16>(b, 0x3a, 64);
    put<u16>(b, 0x3c, 5);
    return b;
}

template <class Diags>
bool has_code(const Diags& diags, std::string_view code) {
    for (const Diagnostic& d : diags) {
        if (d.code == code) return true;
    }
    return false;
}

template <class Diags>
std::string codes(const Diags& diags) {
    std::string out;
    for (const Diagnostic& d : diags) out += (out.empty() ? "" : ",") + d.code;
    return out.empty() ? "accepted" : out;
}

std::vector<Diagnostic> diag_vector(std::span<const Diagnostic> d) { return {d.begin(), d.end()}; }

std::optional<std::vector<u8>> slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return std::nullopt;
    return std::vector<u8>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

bool write_bytes(const fs::path& p, const std::vector<u8>& bytes) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(f);
}

const es::ScriptModuleId kId = {0x7a, 0x01, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x0f};

void container_checks(es::detail::QuestScriptMutant mutant) {
    std::printf("\n-- container\n");
    const std::vector<u8> elf = fixture_elf();
    check(es::elf_validate(elf, "fixture").ok(), "the fixture module passes elf_validate");

    const auto wrapped = es::wrap_quest_script(kId, elf, "fixture", es::QuestElfCheck::Full, mutant);
    check(wrapped.has_value(), "a valid module wraps (" + codes(wrapped.diagnostics()) + ")");
    if (!wrapped.has_value()) return;
    const std::vector<u8>& res = wrapped.value();
    check(res.size() == 24 + elf.size() && std::memcmp(res.data(), kId.data(), 16) == 0 &&
              get<u32>(res, 16) == elf.size() && std::memcmp(res.data() + 20, elf.data(), elf.size()) == 0 &&
              get<u32>(res, 20 + elf.size()) == 0,
          "the resource is id + u32 size + ELF + u32 0");

    const auto unwrapped = es::unwrap_quest_script(res, "fixture", mutant);
    check(unwrapped.has_value() && unwrapped.value().id == kId && unwrapped.value().elf == elf,
          "embed -> extract returns the id and the module byte for byte");
    check(unwrapped.has_value() && es::elf_validate(unwrapped.value().elf, "extracted").ok(),
          "the extracted module passes elf_validate");
    if (unwrapped.has_value()) {
        const auto again = es::wrap_quest_script(unwrapped.value().id, unwrapped.value().elf, "fixture",
                                                 es::QuestElfCheck::Header, mutant);
        check(again.has_value() && again.value() == res, "extract -> embed is byte-identical");
    }

    for (const int delta : {+1, -1}) {
        std::vector<u8> bad = res;
        put<u32>(bad, 16, static_cast<u32>(elf.size() + delta));
        const auto r = es::unwrap_quest_script(bad, "fixture", mutant);
        check(!r.has_value() && has_code(r.diagnostics(), "QUEST.EMIT.SCRIPT.SIZE"),
              std::string("a wrong size word (") + (delta > 0 ? "+1" : "-1") + ") is refused (" +
                  codes(r.diagnostics()) + ")");
    }
    {
        const std::vector<u8> shorty(res.begin(), res.begin() + 23);
        const auto r = es::unwrap_quest_script(shorty, "fixture", mutant);
        check(!r.has_value() && has_code(r.diagnostics(), "QUEST.EMIT.SCRIPT.TRUNCATED"),
              "a 23-byte resource is refused (" + codes(r.diagnostics()) + ")");
    }
    {
        std::vector<u8> bad = res;
        bad.back() = 1;
        const auto r = es::unwrap_quest_script(bad, "fixture", mutant);
        check(!r.has_value() && has_code(r.diagnostics(), "QUEST.EMIT.SCRIPT.TRAILER"),
              "a non-zero trailer is refused (" + codes(r.diagnostics()) + ")");
    }
    {
        std::vector<u8> dll(256, 0);
        dll[0] = 'M';
        dll[1] = 'Z';
        const auto w = es::wrap_quest_script(kId, dll, "pc", es::QuestElfCheck::Header, mutant);
        check(!w.has_value() && has_code(w.diagnostics(), "QUEST.EMIT.SCRIPT.PC_IMAGE"),
              "wrapping a PC DLL image is refused (" + codes(w.diagnostics()) + ")");
        std::vector<u8> res_dll(kId.begin(), kId.end());
        put<u32>(res_dll, 16, static_cast<u32>(dll.size()));
        res_dll.insert(res_dll.end(), dll.begin(), dll.end());
        put<u32>(res_dll, res_dll.size(), 0);
        const auto u = es::unwrap_quest_script(res_dll, "pc", mutant);
        check(!u.has_value() && has_code(u.diagnostics(), "QUEST.EMIT.SCRIPT.PC_IMAGE"),
              "a resource holding a PC DLL image is refused (" + codes(u.diagnostics()) + ")");
    }
    {
        const std::vector<u8> x64 = fixture_elf(62);
        const auto w = es::wrap_quest_script(kId, x64, "x86-64", es::QuestElfCheck::Header, mutant);
        check(!w.has_value() && has_code(w.diagnostics(), "QUEST.EMIT.SCRIPT.WRONG_ABI"),
              "wrapping a wrong-ABI (x86-64) module is refused (" + codes(w.diagnostics()) + ")");
        std::vector<u8> elf32 = elf;
        elf32[4] = 1;
        std::vector<u8> res32(kId.begin(), kId.end());
        put<u32>(res32, 16, static_cast<u32>(elf32.size()));
        res32.insert(res32.end(), elf32.begin(), elf32.end());
        put<u32>(res32, res32.size(), 0);
        const auto u = es::unwrap_quest_script(res32, "elf32", mutant);
        check(!u.has_value() && has_code(u.diagnostics(), "QUEST.EMIT.SCRIPT.WRONG_ABI"),
              "a resource holding a wrong-ABI (ELF32) module is refused (" + codes(u.diagnostics()) + ")");
    }
    {
        std::vector<u8> bad_magic = elf;
        bad_magic[1] = 'X';
        const auto w = es::wrap_quest_script(kId, bad_magic, "corrupt", es::QuestElfCheck::Header, mutant);
        check(!w.has_value() && has_code(w.diagnostics(), "QUEST.EMIT.SCRIPT.NOT_ELF"),
              "a module with a corrupted ELF magic is refused (" + codes(w.diagnostics()) + ")");
        std::vector<u8> cut = elf;
        cut.resize(cut.size() - 64);   // drops the last section header
        const auto full = es::wrap_quest_script(kId, cut, "corrupt", es::QuestElfCheck::Full, mutant);
        check(!full.has_value() && !full.diagnostics().empty() && full.diagnostics()[0].code.starts_with("SCR.BUILD.ELF"),
              "a module with a truncated section table is refused by the full check (" + codes(full.diagnostics()) +
                  ")");
    }
    {
        std::vector<u8> pc(kId.begin(), kId.end());
        put<u32>(pc, 16, 64);
        pc.resize(20 + 64, 0);
        pc[20] = 'M';
        pc[21] = 'Z';
        put<u32>(pc, pc.size(), 8);
        pc.resize(pc.size() + 8, 0);
        const auto id = es::pc_script_module_id(pc, "pc");
        check(id.has_value() && id.value() == kId, "the PC container's id is its first 16 bytes");
        pc.push_back(0);
        const auto bad = es::pc_script_module_id(pc, "pc");
        check(!bad.has_value() && has_code(bad.diagnostics(), "QUEST.EMIT.SCRIPT.PC_CONTAINER"),
              "a PC container that does not close is refused (" + codes(bad.diagnostics()) + ")");
    }
}

es::NdkToolset fake_toolset(std::string version, int api) {
    es::NdkToolset t;
    t.version = std::move(version);
    t.api = api;
    return t;
}

void so_cache_checks(const fs::path& scratch, es::detail::ScriptSoCacheMutant mutant) {
    std::printf("\n-- so cache\n");
    const fs::path root = scratch / "so_cache";
    std::error_code ec;
    fs::remove_all(root, ec);

    std::atomic<int> builds{0};
    std::vector<u8>  next_module = fixture_elf();
    bool             fail_build = false;
    es::ScriptSoCache::Options opt;
    opt.root = root;
    opt.mutant = mutant;
    opt.builder = [&](const es::ScriptSoKey& key, std::string_view, const fs::path& work) -> Result<fs::path> {
        ++builds;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (fail_build) return std::vector{Diagnostic{Severity::Blocking, "SCR.BUILD.FAKE", "stand-in failure", key.asset.name, {}}};
        const fs::path so = work / es::script_so_file_name(key.asset.hash);
        if (!write_bytes(so, next_module)) return std::vector{Diagnostic{Severity::Blocking, "SCR.BUILD.FAKE_IO", "write", key.asset.name, {}}};
        return so;
    };
    es::ScriptSoCache cache(opt);

    const keys::MapScopedKey asset{"arena/script_a", Symbol64{0x1234abcd5678ef00ull}};
    const keys::MapScopedKey other{"arena/script_b", Symbol64{0x0bad0bad0bad0badull}};
    const es::NdkToolset     t27 = fake_toolset("27.2.12479018", 29);
    const es::ScriptSoKey    k = cache.key("tu one", t27, asset);
    check(k.digest == cache.key("tu one", t27, asset).digest && k.digest.size() == 64, "the same inputs give the same key");
    check(k.digest != cache.key("tu two", t27, asset).digest, "a changed TU changes the key");
    check(k.digest != cache.key("tu one", t27, other).digest, "a changed asset changes the key");
    check(k.digest != cache.key("tu one", fake_toolset("26.1.10909125", 29), asset).digest &&
              k.digest != cache.key("tu one", fake_toolset("27.2.12479018", 30), asset).digest,
          "a changed toolset id (NDK version or API level) changes the key");

    const auto first = cache.get_or_build(k, "tu one");
    check(first.has_value() && first.value() == next_module && builds == 1, "a miss builds once and returns the module");
    check(fs::exists(cache.so_path(k)) && fs::exists(root / (k.digest + ".ok")), "the store holds <key>.so and <key>.ok");
    const auto second = cache.get_or_build(k, "tu one");
    check(second.has_value() && second.value() == next_module && builds == 1, "a hit returns the stored module without a build");

    {
        auto cached = slurp(cache.so_path(k));
        cached->resize(cached->size() / 2);
        write_bytes(cache.so_path(k), *cached);
        const auto again = cache.get_or_build(k, "tu one");
        check(again.has_value() && again.value() == next_module && builds == 2,
              "a truncated cached module is rebuilt, not returned");
    }
    {
        const es::ScriptSoKey bad_key = cache.key("tu wrong abi", t27, asset);
        next_module = fixture_elf(62);
        const auto r = cache.get_or_build(bad_key, "tu wrong abi");
        check(!r.has_value() && !fs::exists(cache.so_path(bad_key)) && !fs::exists(root / (bad_key.digest + ".ok")),
              "a built module that fails elf_validate is refused and not stored (" + codes(r.diagnostics()) + ")");
        next_module = fixture_elf();
    }
    {
        fail_build = true;
        const es::ScriptSoKey fk = cache.key("tu fails", t27, asset);
        const auto r = cache.get_or_build(fk, "tu fails");
        fail_build = false;
        const bool temp_empty = fs::is_empty(root / "tmp", ec);
        check(!r.has_value() && has_code(r.diagnostics(), "SCR.BUILD.FAKE") && temp_empty,
              "a failed build returns the builder's refusal and leaves no temp dir");
    }
    {
        const es::ScriptSoKey ck = cache.key("tu threads", t27, other);
        const int before = builds;
        Result<std::vector<u8>> a, b;
        std::thread ta([&] { a = cache.get_or_build(ck, "tu threads"); });
        std::thread tb([&] { b = cache.get_or_build(ck, "tu threads"); });
        ta.join();
        tb.join();
        check(a.has_value() && b.has_value() && a.value() == b.value() && builds - before == 1,
              "two threads asking for one key build it once (" + std::to_string(builds - before) + " builds)");
    }
    {
        const auto embedded = es::wrap_quest_script(kId, second.value(), "cached", es::QuestElfCheck::Full);
        const auto extracted = embedded.has_value() ? es::unwrap_quest_script(embedded.value(), "cached")
                                                    : Result<es::QuestScriptResource>(diag_vector(embedded.diagnostics()));
        check(extracted.has_value() && extracted.value().elf == second.value() &&
                  es::elf_validate(extracted.value().elf, "cached").ok(),
              "a stored module embeds, extracts and passes elf_validate");
    }
    {
        const es::ScriptSoKey ka = cache.key("tu lru a", t27, asset);
        const es::ScriptSoKey kb = cache.key("tu lru b", t27, asset);
        es::ScriptSoCache::Options small = opt;
        small.max_bytes = 0;
        es::ScriptSoCache(small).trim();
        cache.get_or_build(ka, "tu lru a");
        cache.get_or_build(kb, "tu lru b");
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        cache.get_or_build(ka, "tu lru a");
        small.max_bytes = cache.store_bytes() / 2;
        es::ScriptSoCache(small).trim();
        check(fs::exists(cache.so_path(ka)) && !fs::exists(cache.so_path(kb)),
              "trim to one entry keeps the most recently used one");
        small.max_bytes = 0;
        es::ScriptSoCache(small).trim();
        check(cache.store_bytes() == 0, "trim to zero empties the store");
    }
}

void ndk_checks(const fs::path& scratch) {
    std::printf("\n-- ndk\n");
    const auto ndk = es::find_ndk_toolset();
    if (!ndk.has_value()) {
        const auto& d = ndk.diagnostics();
        std::printf("SKIP  ndk: %s: %s\n", d.empty() ? "?" : d[0].code.c_str(), d.empty() ? "" : d[0].message.c_str());
        return;
    }
    std::printf("toolset: Android NDK %s, android%d\n", ndk.value().version.c_str(), ndk.value().api);
    es::ScriptSoCache cache({scratch / "so_cache_ndk"});
    const keys::MapScopedKey asset{"quest_q7/minimal", Symbol64{0x00000000c0ffee07ull}};
    const std::string tu = "extern \"C\" __declspec(dllexport) void setup_bindings(void*) {}\n";
    const auto built = cache.get_or_build(cache.key(tu, ndk.value(), asset), tu);
    check(built.has_value(), "the NDK builds and stores a module (" + codes(built.diagnostics()) + ")");
    if (!built.has_value()) return;
    const auto res = es::wrap_quest_script(kId, built.value(), asset.name, es::QuestElfCheck::Full);
    const auto back = res.has_value() ? es::unwrap_quest_script(res.value(), asset.name)
                                      : Result<es::QuestScriptResource>(diag_vector(res.diagnostics()));
    check(back.has_value() && back.value().elf == built.value(), "the NDK module embeds and extracts byte for byte");
    const fs::path out = scratch / "ndk_module" / es::script_so_file_name(asset.hash);
    write_bytes(out, built.value());
    std::printf("module for quest_module_check: %s\n", out.string().c_str());
}

std::string env_or(const char* name, const std::string& given) {
    if (!given.empty()) return given;
    char*       v = nullptr;
    std::size_t n = 0;
    if (_dupenv_s(&v, &n, name) != 0 || !v) return "";
    std::string value(v);
    std::free(v);
    return value;
}

void corpus_checks(const fs::path& scripts, const fs::path& libs, const fs::path& pc) {
    std::printf("\n-- stock corpus\n");
    if (scripts.empty() || libs.empty()) {
        std::printf("SKIP  corpus: pass --quest-scripts and --apk-libs (or set ECHO_QUEST_SCRIPTS, ECHO_QUEST_APK_LIBS)\n");
        return;
    }
    int resources = 0, unwrap_fail = 0, rewrap_diff = 0, with_lib = 0, lib_match = 0, elf_ok = 0;
    int pc_twins = 0, pc_same_id = 0;
    std::error_code ec;
    for (const fs::directory_entry& e : fs::directory_iterator(scripts, ec)) {
        if (!e.is_regular_file()) continue;
        const std::string name = e.path().filename().string();
        const std::optional<std::vector<u8>> bytes = slurp(e.path());
        ++resources;
        const auto un = es::unwrap_quest_script(*bytes, name);
        if (!un.has_value()) {
            if (++unwrap_fail <= 5) std::printf("  unwrap %s: %s\n", name.c_str(), codes(un.diagnostics()).c_str());
            continue;
        }
        const auto re = es::wrap_quest_script(un.value().id, un.value().elf, name, es::QuestElfCheck::Header);
        if (!re.has_value() || re.value() != *bytes) {
            if (++rewrap_diff <= 5) std::printf("  rewrap differs: %s\n", name.c_str());
        }
        if (es::elf_validate(un.value().elf, name).ok()) ++elf_ok;

        std::string hex = e.path().stem().string();
        if (hex.starts_with("0x") || hex.starts_with("0X")) hex = hex.substr(2);
        for (char& c : hex) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (const std::optional<std::vector<u8>> lib = slurp(libs / ("lib" + hex + ".so"))) {
            ++with_lib;
            const auto w = es::wrap_quest_script(un.value().id, *lib, name, es::QuestElfCheck::Header);
            if (w.has_value() && w.value() == *bytes) ++lib_match;
            else std::printf("  wrap(Quest id, APK lib) differs: %s\n", name.c_str());
        }
        if (!pc.empty()) {
            if (const std::optional<std::vector<u8>> twin = slurp(pc / e.path().filename())) {
                const auto id = es::pc_script_module_id(*twin, name);
                if (id.has_value()) {
                    ++pc_twins;
                    pc_same_id += id.value() == un.value().id;
                }
            }
        }
    }
    std::printf("resources %d, unwrap refused %d, rewrap differs %d; with an APK lib %d, wrap equal %d; "
                "stock modules passing elf_validate %d\n",
                resources, unwrap_fail, rewrap_diff, with_lib, lib_match, elf_ok);
    if (!pc.empty()) std::printf("INFO  PC/Quest module id equal for %d of %d twins\n", pc_same_id, pc_twins);
    check(resources > 0 && unwrap_fail == 0 && rewrap_diff == 0,
          "unwrap -> rewrap is byte-identical for all " + std::to_string(resources) + " stock resources");
    check(with_lib > 0 && lib_match == with_lib,
          "wrap(Quest id, APK lib) equals the stock resource for " + std::to_string(lib_match) + " of " +
              std::to_string(with_lib));
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: quest_script_tests <scratch> [--mutant M] [--quest-scripts DIR --apk-libs DIR [--pc-scripts DIR]]\n");
        return 2;
    }
    const fs::path scratch = argv[1];
    es::detail::QuestScriptMutant  container_mutant = es::detail::QuestScriptMutant::None;
    es::detail::ScriptSoCacheMutant cache_mutant = es::detail::ScriptSoCacheMutant::None;
    std::string scripts, libs, pc;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        const bool has_value = i + 1 < argc;
        if (arg == "--mutant" && has_value) {
            const std::string m = argv[++i];
            if (m == "no-size-check") container_mutant = es::detail::QuestScriptMutant::NoSizeCheck;
            else if (m == "no-abi-check") container_mutant = es::detail::QuestScriptMutant::NoAbiCheck;
            else if (m == "key-ignores-toolset") cache_mutant = es::detail::ScriptSoCacheMutant::KeyIgnoresToolset;
            else if (m == "no-verify-on-hit") cache_mutant = es::detail::ScriptSoCacheMutant::NoVerifyOnHit;
            else { std::printf("unknown mutant: %s\n", m.c_str()); return 2; }
        } else if (arg == "--quest-scripts" && has_value) {
            scripts = argv[++i];
        } else if (arg == "--apk-libs" && has_value) {
            libs = argv[++i];
        } else if (arg == "--pc-scripts" && has_value) {
            pc = argv[++i];
        } else {
            std::printf("unknown argument: %s\n", arg.c_str());
            return 2;
        }
    }
    if (!echo::test::claim_scratch(scratch, {fs::path(scripts), fs::path(libs), fs::path(pc)})) return 2;
    container_checks(container_mutant);
    so_cache_checks(scratch, cache_mutant);
    ndk_checks(scratch);
    corpus_checks(env_or("ECHO_QUEST_SCRIPTS", scripts), env_or("ECHO_QUEST_APK_LIBS", libs),
                  env_or("ECHO_PC_SCRIPTS", pc));
    std::printf("%s\n", g_failed == 0 ? "ALL PASS" : "THERE ARE FAILURES");
    return g_failed == 0 ? 0 : 1;
}
