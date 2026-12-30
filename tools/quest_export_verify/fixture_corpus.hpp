#pragma once
// A synthetic Quest export corpus for the verifier (QUEST_EXPORT_DESIGN §10.1, §13 P7): a two-row stock Quest data
// folder, a headset pack that adds one part, a second export of the same level (V7's twin), and the PC side the
// pack came from (package index, carry plan, rows, ledger, report). Every byte is made here from small counters;
// nothing is read from game data, so the corpus can be written anywhere and is never committed.
//
// Hand trace of the valid corpus (A, B, C are the first three swap-table types; _q their Quest twins):
//   stock      (C_q,0x50) 12 B, (A_q,0x60) 8 B in frame 0 of part 0
//   PC rows    K1 (A,0x10) Same, K2 (B,0x11) Converted in place, K3 (B,0x12) Dropped, K4 (A,0x13) Converted to the
//              stock stand-in (C_q,0x50); carry K5 (C,0x50) Reference, K6 (C,0x51) Same
//   pack       frame 2 of part 1 (frame 1 closes the stock part): (A_q,0x10) 8 B, (B_q,0x11) 8 B, (C_q,0x51) 8 B, (A_q,0x60) 16 B (repointed, F15
//              Produced; names 0x51 at +8, a PC row the pack holds)
//   V3         K1 and K6 compare equal to their PC rows; K2 (F6, no layouts) and K4 (stand-in) are unchecked
//   V4         the only PC name in our rows is 0x51 at (A_q,0x60)+8, which the pack holds
// Mutants plant one defect each; `mutant` names it (see the test's header for the list).
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <echo/distribution/engine_mount.hpp>
#include <echo/distribution/play.hpp>
#include <echo/platform/platform.hpp>
#include <echo/quest/closure.hpp>
#include <echo/quest/emit_quest.hpp>
#include <echo/quest/export_context.hpp>
#include <echo/quest/export_verify.hpp>
#include <echo/quest/quest_content_pack.hpp>
#include <echo/quest/report.hpp>
#include <echo/quest/rules.hpp>

namespace echo::quest::fixture {

namespace fs = std::filesystem;

inline constexpr u64 kStockManifest = 0x1111222233334444ull;

struct Corpus {
    fs::path                             quest_data;   // rad15/android below it
    fs::path                             pack;         // <export>/content-map.zip
    fs::path                             twin_pack;    // the same level exported a second time
    std::vector<IndexEntry>              pc_index;
    CarryPlan                            carry;
    std::map<AssetKey, std::vector<u8>>  pc_rows;      // the PC package rows and the carried PC stock rows
    std::vector<u64>                     pc_names;     // every PC row name V4 knows
    std::vector<LedgerRow>               ledger;
    ConversionReport                     report;
    AssetKey                             level_row;
    std::vector<AssetKey>                repointed;    // Android stock keys the pack repoints
    bool                                 report_entries_ok = false;
};

inline void put32(std::vector<u8>& b, u32 v) { b.insert(b.end(), reinterpret_cast<u8*>(&v), reinterpret_cast<u8*>(&v) + 4); }
inline void put64(std::vector<u8>& b, u64 v) { b.insert(b.end(), reinterpret_cast<u8*>(&v), reinterpret_cast<u8*>(&v) + 8); }

inline std::string hex16(u64 v) {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

inline bool write_file(const fs::path& p, const std::vector<u8>& bytes) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(f);
}

inline std::vector<u8> wrap_manifest(const dist::Manifest& m) {
    dist::ManifestPayload p;
    p.variant = dist::ManifestVariant::Boot;
    p.manifest = m;
    p.capacity[0] = p.capacity[1] = m.resources.size();
    p.capacity[2] = m.frames.size();
    p.extinfo_extra.assign(m.resources.size() * 24, 0xA5);
    const std::vector<u8> payload = dist::write_manifest_payload(p);
    const std::vector<u8> frame = dist::zstd_raw_frame(payload);
    std::vector<u8>       out = {'Z', 'S', 'T', 'D'};
    put32(out, 0x10);
    put64(out, payload.size());
    put64(out, frame.size());
    out.insert(out.end(), frame.begin(), frame.end());
    return out;
}

inline std::vector<u8> row_bytes(u64 name, u32 size) {
    std::vector<u8> b(size);
    for (u32 i = 0; i < size; ++i) b[i] = static_cast<u8>(name * 31 + i);
    return b;
}

struct FrameBuild {
    std::vector<u8>                       content;
    std::vector<dist::ResourceIndexEntry> rows;
};
inline void add_bytes(FrameBuild& f, u64 type, u64 name, const std::vector<u8>& bytes, u32 frame_index) {
    f.rows.push_back({type, name, frame_index, static_cast<u32>(f.content.size()), static_cast<u32>(bytes.size()), 0});
    f.content.insert(f.content.end(), bytes.begin(), bytes.end());
}
inline dist::FrameEntry seal_frame(const FrameBuild& f, u32 part, std::vector<u8>& part_bytes) {
    const std::vector<u8>  z = dist::zstd_raw_frame(f.content);
    const dist::FrameEntry entry{part, static_cast<u32>(part_bytes.size()), static_cast<u32>(z.size()), static_cast<u32>(f.content.size())};
    part_bytes.insert(part_bytes.end(), z.begin(), z.end());
    return entry;
}

inline void sort_rows(std::vector<dist::ResourceIndexEntry>& rows) {
    std::ranges::sort(rows, [](const auto& a, const auto& b) {
        return std::tuple{static_cast<i64>(a.type_hash), static_cast<i64>(a.resource_hash)} < std::tuple{static_cast<i64>(b.type_hash), static_cast<i64>(b.resource_hash)};
    });
}

struct Types {
    u64 a_pc, a_q, b_pc, b_q, c_pc, c_q;
};
// Types with a Quest twin, from the generated swap table, so retype works as in production.
inline Types pick_types() {
    const auto swaps = platform::type_swaps();
    return {swaps[0].win10, swaps[0].android, swaps[1].win10, swaps[1].android, swaps[2].win10, swaps[2].android};
}

// The combat abilities' scripts the Quest game lacks (quest_missing_scripts.inc, Abilities).
inline constexpr u64 kAbilityScripts[] = {0x190ed14fe3da5ed1ull, 0x190ed14fe6c74dd3ull, 0x190ed14ff6dc4ad8ull, 0x19b82cf84ca4a754ull,
                                          0x221a0a3a2e56d247ull, 0x3a678375df604b4full, 0x9398a165c004a9c0ull, 0x97d0806e6ea89130ull,
                                          0x97d0806e6ead8c27ull, 0xac4e9374a146d3a4ull, 0xcad33e1bc81ffbeeull};

// A combat pack in the runtime's folder layout: `rows` in package 1 of a manifest whose package 0 is the game's, and one
// library for each of `scripts`, which pack.json names and the folder leaves out.
inline bool write_combat_pack(const fs::path& folder, const std::vector<std::pair<AssetKey, std::vector<u8>>>& rows, std::span<const u64> scripts,
                              std::string_view version = "1") {
    FrameBuild frame;
    for (const auto& [key, bytes] : rows) add_bytes(frame, key.first, key.second, bytes, 0);
    std::vector<u8> part;
    dist::Manifest  manifest;
    manifest.package_count = 2;
    manifest.block_size = 0x80000;
    manifest.frames.push_back(seal_frame(frame, 1, part));
    manifest.frames.push_back({0, 0, 0, 0});
    manifest.frames.push_back({1, static_cast<u32>(part.size()), 0, 0});
    manifest.resources = frame.rows;
    sort_rows(manifest.resources);
    ContentPack pack;
    pack.id = "combat";
    pack.version = version;
    pack.order = 10;
    pack.base_manifests.emplace(hex16(kStockManifest), std::string(64, 'a'));
    for (const auto& [member, bytes] : {std::pair{manifest_member(kStockManifest), wrap_manifest(manifest)}, std::pair{package_member(kStockManifest, 1), part}}) {
        pack.files[member] = {dist::digest_hex(dist::Digest::Sha256, bytes), bytes.size()};
        if (!write_file(folder / member, bytes)) return false;
    }
    for (const u64 script : scripts) pack.files[library_member(script)] = {std::string(64, 'b'), 1};
    const std::string json = content_pack_json(pack);
    return write_file(folder / kContentIndex, {json.begin(), json.end()});
}

// One export of the level: the stock frame and rows kept, one appended frame in part 1 holding our rows and the
// repointed one. `reverse_rows` writes the same rows in the other order (V7's nondeterministic-row-order).
inline bool write_pack(const fs::path& pack, const dist::Manifest& stock, const std::vector<std::pair<AssetKey, std::vector<u8>>>& rows,
                       std::string_view mutant, bool reverse_rows) {
    FrameBuild ours;
    if (reverse_rows) {
        for (auto it = rows.rbegin(); it != rows.rend(); ++it) add_bytes(ours, it->first.first, it->first.second, it->second, 2);
    } else {
        for (const auto& [key, bytes] : rows) add_bytes(ours, key.first, key.second, bytes, 2);
    }
    std::vector<u8> part1;
    dist::Manifest  manifest = stock;
    manifest.package_count = 2;
    manifest.frames.push_back(seal_frame(ours, 1, part1));
    if (mutant != "part-not-closed") manifest.frames.push_back({1, static_cast<u32>(part1.size()), 0, 0});
    if (mutant == "frame-corrupt") part1[0] ^= 0xFF;   // the zstd magic; sizes stay, so V1 still holds
    for (dist::ResourceIndexEntry& r : manifest.resources) {
        if (mutant == "stock-entry-changed" && r.frame_index == 0 && r.size == 12) r.size -= 1;   // the stand-in (C_q,0x50)
    }
    std::erase_if(manifest.resources, [&](const dist::ResourceIndexEntry& r) {
        return std::ranges::any_of(ours.rows, [&](const dist::ResourceIndexEntry& o) { return o.type_hash == r.type_hash && o.resource_hash == r.resource_hash; });
    });
    manifest.resources.insert(manifest.resources.end(), ours.rows.begin(), ours.rows.end());
    sort_rows(manifest.resources);
    const std::vector<u8> file = wrap_manifest(manifest);
    ContentPack           content;
    content.id = "map";
    content.version = "1";
    content.base_manifests.emplace(hex16(kStockManifest), dist::digest_hex(dist::Digest::Sha256, wrap_manifest(stock)));
    const ContentMember members[]{{manifest_member(kStockManifest), file}, {package_member(kStockManifest, 1), part1}};
    return write_content_pack(pack, std::move(content), members).ok();
}

// The report entry of `step` for `key`, from the real rules table: the entry's own family first, then any family with
// a code of that step.
inline bool add_entry(ConversionReport& report, Family f, Step step, const AssetKey& key, const std::string& subject) {
    for (const bool own_family : {true, false}) {
        for (const FamilyRules& rules : quest_rules_table()) {
            if (own_family != (rules.f == f)) continue;
            for (std::span<const std::string_view> cell : {rules.same, rules.converted, rules.dropped}) {
                for (std::string_view code : cell) {
                    const RuleCode* rc = find_rule_code(code);
                    if (!rc || rc->step != step) continue;
                    ConversionEntry e;
                    e.step = step;
                    e.unverified = step == Step::Same;
                    e.rule = std::string(code);
                    e.family = std::string(family_name(rules.f));
                    e.subject = subject;
                    e.type = key.first;
                    e.name = key.second;
                    e.original = "PC";
                    e.replacement = "Quest";
                    e.reason = "fixture";
                    e.severity = rc->severity;
                    return report.add(std::move(e)).ok();
                }
            }
        }
    }
    return false;
}

// Writes the stock data under `stock_root` (made read-only) and the export under `out_root`; fills `c`.
inline bool write_corpus(Corpus& c, const fs::path& stock_root, const fs::path& out_root, std::string_view mutant) {
    const Types t = pick_types();
    const fs::path stock_android = stock_root / "rad15" / "android";
    c.quest_data = stock_root;
    c.pack = out_root / content_pack_file_name("map");
    c.twin_pack = out_root / "twin" / content_pack_file_name("map");

    FrameBuild stock_frame;
    add_bytes(stock_frame, t.c_q, 0x50, row_bytes(0x50, 12), 0);
    add_bytes(stock_frame, t.a_q, 0x60, row_bytes(0x60, 8), 0);
    std::vector<u8> part0;
    dist::Manifest  stock;
    stock.package_count = 1;
    stock.block_size = 0x80000;
    stock.frames.push_back(seal_frame(stock_frame, 0, part0));
    stock.frames.push_back({0, static_cast<u32>(part0.size()), 0, 0});
    stock.resources = stock_frame.rows;
    sort_rows(stock.resources);
    if (!write_file(stock_android / "manifests" / hex16(kStockManifest), wrap_manifest(stock))) return false;
    if (!write_file(stock_android / "packages" / (hex16(kStockManifest) + "_0"), part0)) return false;
    std::error_code ec;
    for (const fs::directory_entry& e : fs::recursive_directory_iterator(stock_root, ec)) {
        if (e.is_regular_file(ec)) fs::permissions(e.path(), fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write, fs::perm_options::remove, ec);
    }

    const AssetKey k1{t.a_pc, 0x10}, k2{t.b_pc, 0x11}, k3{t.b_pc, 0x12}, k4{t.a_pc, 0x13};
    const AssetKey k5{t.c_pc, mutant == "reference-not-on-quest" ? 0x52u : 0x50u}, k6{t.c_pc, 0x51};
    c.level_row = k1;
    for (const AssetKey& k : {k1, k2, k3, k4}) {
        c.pc_index.push_back({static_cast<ResourceTypeHash>(k.first), static_cast<ResourceNameHash>(k.second), {}, 8});
        c.pc_rows[k] = row_bytes(k.second, 8);
    }
    c.pc_rows[k6] = row_bytes(k6.second, 8);
    c.carry.items = {{k5, Family::F7, CarryOutcome::Reference, {}}, {k6, Family::F7, CarryOutcome::Same, "QS.F7.SAME"}};
    std::ranges::sort(c.carry.items, {}, &CarryItem::key);
    for (const auto& entry : c.pc_rows) c.pc_names.push_back(entry.first.second);
    c.pc_names.push_back(k5.second);

    const bool omit_k2 = mutant == "row-omitted-from-ledger-and-output";
    c.ledger.push_back({k1.first, k1.second, Family::F1, LedgerOutcome::Same, {}, {}, {}});
    if (!omit_k2) c.ledger.push_back({k2.first, k2.second, Family::F6, LedgerOutcome::Converted, "QS.F6.CONVERTED", {{t.b_q, 0x11}}, {}});
    c.ledger.push_back({k3.first, k3.second, Family::F9, LedgerOutcome::Dropped, "QS.F9.DROPPED", {}, {}});
    c.ledger.push_back({k4.first, k4.second, Family::F6, LedgerOutcome::Converted, "MAT.NEAREST", {{t.c_q, 0x50}}, {}});
    c.ledger.push_back({k5.first, k5.second, Family::F7, LedgerOutcome::Reference, {}, {}, {}});
    c.ledger.push_back({k6.first, k6.second, Family::F7, LedgerOutcome::Same, {}, {}, {}});
    c.ledger.push_back({t.a_pc, 0x60, Family::F15, LedgerOutcome::Produced, "QS.F15.STOCK_REPLACED", {{t.a_q, 0x60}}, "F15"});
    c.repointed = {{t.a_q, 0x60}};

    std::vector<u8> k1_out = row_bytes(0x10, 8);
    if (mutant == "reimport-same-row-differs") k1_out[3] ^= 0x01;
    std::vector<u8> level_out = row_bytes(0x60, 16);
    const u64 named = mutant == "reference-dangles" ? k3.second : k6.second;   // the dangle names the Dropped PC row
    std::memcpy(level_out.data() + 8, &named, 8);
    std::vector<std::pair<AssetKey, std::vector<u8>>> rows;
    rows.push_back({{t.a_q, 0x10}, k1_out});
    if (!omit_k2) rows.push_back({{t.b_q, 0x11}, row_bytes(0x11, 8)});
    rows.push_back({{t.c_q, 0x51}, row_bytes(0x51, 8)});
    rows.push_back({{t.a_q, 0x60}, level_out});
    if (mutant == "extra-row-unexplained") rows.push_back({{t.b_q, 0x99}, row_bytes(0x99, 8)});
    if (!write_pack(c.pack, stock, rows, mutant, false)) return false;
    if (!write_pack(c.twin_pack, stock, rows, mutant, mutant == "nondeterministic-row-order")) return false;

    c.report_entries_ok = true;
    if (mutant != "drop-without-entry") c.report_entries_ok &= add_entry(c.report, Family::F9, Step::Dropped, k3, "fixture light");
    c.report_entries_ok &= add_entry(c.report, Family::F15, Step::Converted, c.level_row, "fixture level");
    c.report.assign_ids();
    return true;
}

// The PC side as V3 reads it.
inline RowReader pc_reader(const Corpus& c) {
    return [&c](u64 type, u64 name) -> std::optional<std::vector<u8>> {
        const auto it = c.pc_rows.find({type, name});
        if (it == c.pc_rows.end()) return std::nullopt;
        return it->second;
    };
}

}  // namespace echo::quest::fixture
