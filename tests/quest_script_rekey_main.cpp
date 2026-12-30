// quest_script_rekey_tests [--corpus <PC extract> --quest-scripts <StreamingScriptAndroid folder>]
//
// A stock Quest script pointed at a map's own name (script_rekey_arm64). The fixture covers each way arm64 code builds a
// hash; the corpus half re-keys every stock Quest script that names an arena, lobby or combat level.
// Control: a module where one use keeps the old name must be refused.
#include <echo/foundation/primitives.hpp>
#include <echo/quest/script_rekey_arm64.hpp>
#include <echo/scripting/quest_script.hpp>
#include <echo/scripting/script_rekey.hpp>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace echo;
namespace fs = std::filesystem;

namespace {

int g_failed = 0;

bool check(bool ok, const std::string& what) {
    if (!ok) ++g_failed;
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    return ok;
}

// An ELF with one executable section holding `code`; only what the re-key reads is filled in.
std::vector<u8> elf_with(const std::vector<u32>& code) {
    std::vector<u8> b(64 + code.size() * 4 + 64);
    std::memcpy(b.data() + 64, code.data(), code.size() * 4);
    const u64 table = 64 + code.size() * 4, offset = 64, size = code.size() * 4, flags = 6;
    const u32 progbits = 1;
    const u16 sections = 1;
    std::memcpy(b.data() + 0x28, &table, 8);
    std::memcpy(b.data() + 0x3c, &sections, 2);
    std::memcpy(b.data() + table + 4, &progbits, 4);
    std::memcpy(b.data() + table + 8, &flags, 8);
    std::memcpy(b.data() + table + 24, &offset, 8);
    std::memcpy(b.data() + table + 32, &size, 8);
    return b;
}

u32 move_wide(u32 opcode, u32 rd, u16 imm, u32 half) { return opcode | half << 21 | u32{imm} << 5 | rd; }
u32 movz(u32 rd, u16 imm, u32 half) { return move_wide(0xd2800000, rd, imm, half); }
u32 movn(u32 rd, u16 imm, u32 half) { return move_wide(0x92800000, rd, imm, half); }
u32 movk(u32 rd, u16 imm, u32 half) { return move_wide(0xf2800000, rd, imm, half); }
u32 movz_w(u32 rd, u16 imm, u32 half) { return move_wide(0x52800000, rd, imm, half); }
u32 movk_w(u32 rd, u16 imm, u32 half) { return move_wide(0x72800000, rd, imm, half); }
u16 half_of(u64 v, u32 half) { return static_cast<u16>(v >> (16 * half)); }

void fixture_checks() {
    constexpr u64 from = 0x1122334455667788ull, to = 0xa1b2c3d4e5f60718ull;
    const std::vector<std::pair<u64, u64>> renames{{from, to}};
    constexpr u32 kLoad = 0xf9400000;   // ldr x0, [x0]: sits between a chain's parts
    const std::vector<u32> code{
        movz(8, half_of(from, 0), 0), movk(8, half_of(from, 1), 1), kLoad, movk(8, half_of(from, 2), 2), movk(8, half_of(from, 3), 3),
        movn(9, static_cast<u16>(~half_of(from, 3)), 3), movk(9, half_of(from, 0), 0), movk(9, half_of(from, 1), 1), movk(9, half_of(from, 2), 2),
        movz_w(10, half_of(from, 0), 0), movk_w(10, half_of(from, 1), 1), movk(10, half_of(from, 2), 2), movk(10, half_of(from, 3), 3),
        movz(11, 0x1234, 0), movk(11, 0x5678, 1)};
    const std::vector<u8> before = elf_with(code);
    const Result<std::vector<u8>> after = quest::rekey_arm64(before, renames, "fixture");
    if (!check(after.has_value(), "three spellings of the level's name are replaced")) return;
    check(std::equal(before.end() - 72, before.end(), after.value().end() - 72), "another constant beside them is unchanged");

    std::vector<u8> tampered = after.value();
    std::memcpy(tampered.data() + 64 + 6 * 4, before.data() + 64 + 6 * 4, 4);
    check(!quest::check_rekeyed_arm64(before, tampered, renames, "fixture").ok(), "control: a module where one use keeps part of the old name is refused");

    const std::vector<u8> derived = elf_with({movz(8, half_of(from, 0), 0), movk(8, half_of(from, 1), 1), movk(8, half_of(from, 2), 2),
                                              movk(8, half_of(from, 3), 3), movk(8, 0x9999, 3)});
    check(!quest::rekey_arm64(derived, renames, "fixture").has_value(), "a name another constant is built from is refused");
    constexpr u64 short_name = 0x1122334400007788ull;
    const std::vector<u8> short_chain = elf_with({movz(8, 0x7788, 0), movk(8, 0x3344, 2), movk(8, 0x1122, 3)});
    check(!quest::rekey_arm64(short_chain, std::vector<std::pair<u64, u64>>{{short_name, to}}, "fixture").has_value(),
          "a name that needs one more instruction than the code has is refused");
}

std::vector<u8> read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

void corpus_checks(const fs::path& pc, const fs::path& quest_scripts) {
    constexpr const char* kLevels[] = {"mpl_arena_a", "mpl_lobby_b2", "mpl_lobby_b_combat", "mpl_combat_combustion",
                                       "mpl_combat_dyson", "mpl_combat_fission", "mpl_combat_gauss"};
    const u64 to = static_cast<u64>(rad_hash("my_map_01"));
    std::size_t renamed = 0;
    for (const auto& file : fs::directory_iterator(quest_scripts)) {
        const u64 asset = std::strtoull(file.path().stem().string().c_str(), nullptr, 16);
        const Result<std::optional<std::vector<u8>>> dll = script::stock_script_dll(pc, asset);
        if (!dll.has_value() || !dll.value()) continue;
        quest::HashRenames renames;
        for (const char* level : kLevels) {
            const u64  hash = static_cast<u64>(rad_hash(level));
            const auto scan = script::scan_level_hash(*dll.value(), hash, "stock");
            if (scan.has_value() && !scan.value().immediates.empty()) renames.emplace_back(hash, to);
        }
        if (renames.empty()) continue;
        Result<script::QuestScriptResource> module = script::unwrap_quest_script(read_file(file.path()), "stock");
        if (!module.has_value()) continue;
        const std::string name = file.path().stem().string();
        const Result<std::vector<u8>> out = quest::rekey_arm64(std::move(module.value().elf), renames, name);
        std::printf("      %s names %zu level(s): %s\n", name.c_str(), renames.size(),
                    out.has_value() ? "renamed" : out.diagnostics().front().message.c_str());
        renamed += out.has_value();
        if (name.find("FB4AD385") != std::string::npos || name.find("F808C072") != std::string::npos)
            check(out.has_value(), name + " (arena or lobby script) takes the map's name");
    }
    check(renamed >= 2, "stock Quest scripts take the map's name (" + std::to_string(renamed) + ")");
}

}  // namespace

int main(int argc, char** argv) {
    fs::path pc, quest_scripts;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (std::string(argv[i]) == "--corpus") pc = argv[i + 1];
        if (std::string(argv[i]) == "--quest-scripts") quest_scripts = argv[i + 1];
    }
    fixture_checks();
    if (pc.empty() || quest_scripts.empty()) std::printf("SKIP  stock scripts: needs --corpus and --quest-scripts\n");
    else corpus_checks(pc, quest_scripts);
    std::printf("%d failed\n", g_failed);
    return g_failed == 0 ? 0 : 1;
}
