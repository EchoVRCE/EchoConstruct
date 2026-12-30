// quest_export_verify <content-map.zip> --quest-data <dir> [--pc-source <map.kfclvl>... --pc-extract <dir>] [--twin <content-map.zip>]
//                     [--dump-tables <dir>] [--out <file>]
// quest_export_verify --quest-map <map>_lowspec.quest.kfclvl> --quest-data <dir> [--pc-source <map.kfclvl>... --pc-extract <dir>]
//                     [--twin <map file>] [--dump-tables <dir>] [--out <file>]
// quest_export_verify --make-fixture <dir>
//
// --combat-pack <dir>, with either form: EVR-Runtime's combat pack as the editor keeps it (the folder with pack.json). What
// it brings then counts as there. Only for a map made from a combat level.
//
// Runs the Quest export structure checks (QUEST_EXPORT_DESIGN §10.1) on a pack on disk: V1 container, V2 reopen, V9
// report; V3 re-import, V4 references and the V6 census when the PC map and the PC stock extract are given; V7
// determinism against --twin (the same level exported again, or exported Quest-only); and V5's input with
// --dump-tables (then run tools/quest_census.py --probe-output on that folder). Reads quest_ledger.tsv and
// quest_report.json beside the pack. The Quest data and the extract are only read; --out and --dump-tables refuse a
// folder inside the Quest data or ECHO_QUEST_CORPUS. Exit 0 when every check that ran is clean, 1 on a defect, 2 on
// bad arguments. A package with several levels (a combat map's celebration rooms) needs --pc-source once for each PC file.
//
// The load check reads what would stop the Quest game from loading the level. Every faulty file gets one line, its first
// finding; the last line is RESULT PASS or RESULT FAIL with the number of findings.
//
// --quest-map runs the same checks on a Quest map file (follow-up 3.7) over the whole Quest stock: V1 and V2 on the file,
// V3, V4 and V6 through the map's view of the stock, its aliases mapped back through "overrides", and V7 against a
// second map file.
//
// --make-fixture writes the synthetic corpus of fixture_corpus.hpp (<dir>/quest_data and <dir>/export), so the tool
// can be run without any game data; it prints the command that verifies it. <dir>/combat is a made-up combat pack that
// brings the combat abilities' scripts.
#include <process.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <echo_contracts.hpp>
#include <echo/codecs/texture_resource.hpp>
#include <echo/distribution/play.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/quest/closure.hpp>
#include <echo/quest/emit_quest.hpp>
#include <echo/quest/export_context.hpp>
#include <echo/quest/export_verify.hpp>
#include <echo/quest/quest_content_pack.hpp>
#include <echo/quest/quest_map_writer.hpp>
#include <echo/quest/quest_stage.hpp>
#include <echo/quest/report.hpp>
#include <echo/quest/rules.hpp>

#include "fixture_corpus.hpp"

namespace {

using namespace echo;
using namespace echo::quest;
namespace fs = std::filesystem;

std::optional<std::string> read_text(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return std::nullopt;
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

template <class R>
std::string codes_of(const R& r) {
    std::string out;
    for (const Diagnostic& d : r.diagnostics()) out += (out.empty() ? "" : "; ") + d.code + " " + d.message + " (" + d.subject + ")";
    return out;
}

// A string field of one report.json entry line, as ConversionReport::json writes it.
std::optional<std::string> json_field(std::string_view line, std::string_view key) {
    const std::string marker = "\"" + std::string(key) + "\": \"";
    const std::size_t at = line.find(marker);
    if (at == std::string_view::npos) return std::nullopt;
    std::string out;
    for (std::size_t i = at + marker.size(); i < line.size(); ++i) {
        const char c = line[i];
        if (c == '"') return out;
        if (c != '\\' || i + 1 >= line.size()) {
            out += c;
            continue;
        }
        const char e = line[++i];
        switch (e) {
        case 'n': out += '\n'; break;
        case 't': out += '\t'; break;
        case 'r': out += '\r'; break;
        case 'u': out += '?'; i += 4; break;
        default: out += e; break;
        }
    }
    return std::nullopt;
}

std::optional<u64> hex_field(std::string_view line, std::string_view key) {
    const std::optional<std::string> text = json_field(line, key);
    if (!text || text->size() != 16) return std::nullopt;
    char* end = nullptr;
    const u64 v = std::strtoull(text->c_str(), &end, 16);
    return end == text->c_str() + 16 ? std::optional<u64>(v) : std::nullopt;
}

// The pack unpacked for one run; gone when it ends.
struct Unpacked {
    fs::path folder;
    ~Unpacked() {
        std::error_code ec;
        if (!folder.empty()) fs::remove_all(folder, ec);
    }
};

// Rebuilds the report from quest_report.json through ConversionReport::add, so an entry the rules refuse is a defect.
std::vector<std::string> read_report(std::string_view json, ConversionReport& report) {
    std::vector<std::string> defects;
    const std::size_t entries_at = json.find("\"entries\": [");
    if (entries_at == std::string_view::npos) return {"QUEST.VERIFY.REPORT: quest_report.json has no entries array"};
    if (json.substr(0, entries_at).find("\"code\": \"") != std::string_view::npos) defects.push_back("QUEST.VERIFY.REPORT: the report holds hard stops, so no pack should exist");
    std::size_t pos = entries_at;
    while ((pos = json.find("{\"id\": ", pos)) != std::string_view::npos) {
        const std::size_t end = json.find('\n', pos);
        const std::string_view line = json.substr(pos, end == std::string_view::npos ? std::string_view::npos : end - pos);
        pos += 1;
        ConversionEntry e;
        const std::optional<std::string> step = json_field(line, "step");
        bool step_known = false;
        for (Step s : {Step::Same, Step::Converted, Step::Dropped, Step::Override}) {
            if (step && *step == step_name(s)) {
                e.step = s;
                step_known = true;
            }
        }
        e.rule = json_field(line, "rule").value_or("");
        e.family = json_field(line, "family").value_or("");
        e.subject = json_field(line, "subject").value_or("");
        e.original = json_field(line, "original").value_or("");
        e.replacement = json_field(line, "replacement").value_or("");
        e.reason = json_field(line, "reason").value_or("");
        e.go_to = json_field(line, "go_to").value_or("");
        e.unverified = line.find("\"unverified\": true") != std::string_view::npos;
        const std::optional<u64> type = hex_field(line, "type"), name = hex_field(line, "name"), actor = hex_field(line, "actor");
        const RuleCode* rule = find_rule_code(e.rule);
        if (!step_known || !type || !name || !actor || !rule) {
            defects.push_back("QUEST.VERIFY.REPORT: an entry of quest_report.json does not read back: " + std::string(line.substr(0, 160)));
            continue;
        }
        e.type = *type;
        e.name = *name;
        e.actor = *actor;
        e.severity = rule->severity;
        if (Status added = report.add(e); !added.ok()) defects.push_back("QUEST.VERIFY.REPORT: the rules refuse entry " + e.rule + " for " + e.subject + ": " + codes_of(added));
    }
    report.assign_ids();
    return defects;
}

// The text report. Checks overlap: a cut-off model fails its own check, the census and the re-import. Only the first line
// about a file counts and prints, and a row that names a file already reported missing adds none.
class Findings {
public:
    std::string text;

    void name_files(const ConversionReport& report) {
        for (const ConversionEntry& e : report.entries())
            if (!e.subject.empty()) names_.emplace(e.name, e.subject);
    }
    void section(std::string_view check, const std::vector<std::string>& defects) {
        std::string lines;
        for (const std::string& d : defects) {
            const std::string file = file_of(d);
            const std::size_t named = d.find(kNames);
            const bool        told = (!file.empty() && !files_.insert(file).second) || (named != std::string::npos && missing_.contains(d.substr(named + kNames.size(), 16)));
            if (told) {
                ++repeated_;
                continue;
            }
            if (d.find(" is missing") != std::string::npos && !file.empty()) missing_.insert(file.substr(file.size() - 16));
            ++count_;
            lines += "    " + d + known_name(file) + "\n";
        }
        text += (defects.empty() ? "PASS " : "FAIL ") + std::string(check) + (defects.empty() ? ": clean\n" : lines.empty() ? ": only files named above\n" : ":\n") + lines;
    }
    int finish(std::string_view not_run = {}) {
        if (repeated_ != 0) text += "INFO " + std::to_string(repeated_) + " more lines about the files above are left out\n";
        text += std::string(count_ == 0 ? "RESULT PASS: " : "RESULT FAIL: ") + std::to_string(count_) + (count_ == 1 ? " finding" : " findings") + std::string(not_run) + "\n";
        return count_ == 0 ? 0 : 1;
    }

private:
    static constexpr std::string_view kNames = " names ";
    // The line's first <Type>/<16 hex>, or nothing.
    static std::string file_of(const std::string& line) {
        for (std::size_t slash = line.find('/'); slash != std::string::npos; slash = line.find('/', slash + 1)) {
            if (line.size() < slash + 17 || line.find_first_not_of("0123456789abcdef", slash + 1) < slash + 17) continue;
            const std::size_t space = line.rfind(' ', slash);
            const std::size_t start = space == std::string::npos ? 0 : space + 1;
            return line.substr(start, slash + 17 - start);
        }
        return {};
    }
    std::string known_name(const std::string& file) const {
        if (file.empty()) return {};
        const auto at = names_.find(std::strtoull(file.c_str() + file.size() - 16, nullptr, 16));
        return at == names_.end() ? std::string() : "  [" + at->second + "]";
    }

    std::size_t                          count_ = 0, repeated_ = 0;
    std::set<std::string>                files_, missing_;
    std::unordered_map<u64, std::string> names_;
};

// The PC side of the package: each level's PC file, and what the export takes from the PC stock for them.
struct PcSide {
    std::vector<dist::MapRows>       files;
    std::unique_ptr<RowSource>       stock;
    std::vector<IndexEntry>          index;
    CarryPlan                        carry;
    std::vector<std::pair<u64, u64>> level_names;   // PC level -> the name its rows have in the package
    AssetKey                         level_row;
};

std::optional<std::vector<u8>> read_pc_row(const PcSide& pc, const AssetKey& key) {
    for (const dist::MapRows& rows : pc.files)
        if (const auto own = rows.find(key); own != rows.end()) return own->second;
    if (!pc.stock->has(key.first, key.second)) return std::nullopt;
    Result<std::vector<u8>> bytes = pc.stock->read(key.first, key.second);
    if (!bytes.has_value()) return std::nullopt;
    return std::move(bytes.value());
}

const u64 kArchive = static_cast<u64>(rad_hash("carchiveresourceWin10")), kLevel = static_cast<u64>(rad_hash("CGameLevelResourceWin10")),
          kTexture = static_cast<u64>(rad_hash("cgtextureresourceWin10")), kPackfile = static_cast<u64>(rad_hash("RawTexturePackfileWin10"));

// A PC map's rows, each changed row of the game under the game's name for it.
Result<dist::MapRows> read_pc_map(const fs::path& file) {
    Result<dist::MapRows> rows = dist::read_map_rows(file);
    const Result<std::string> manifest = dist::read_map_manifest(file);
    if (!rows.has_value()) return rows;
    if (!manifest.has_value()) return std::vector<Diagnostic>(manifest.diagnostics().begin(), manifest.diagnostics().end());
    const auto overrides = parse_overrides(manifest.value());
    if (!overrides) return std::vector{Diagnostic{Severity::Blocking, "QUEST.VERIFY.PC_MAP", "manifest.json's \"overrides\" does not read", path_utf8(file), std::nullopt}};
    for (const auto& [stock, alias] : *overrides)
        if (auto row = rows.value().extract({stock.first, alias}); !row.empty()) {
            row.key() = stock;
            rows.value().insert(std::move(row));
        }
    return rows;
}

// One level's own load list plus those of its parents, as the export reads them.
std::vector<std::string> add_level(PcSide& pc, dist::MapRows rows, const std::string& file_name, const AssetGraph& graph, const QuestPresence& in_stock) {
    std::optional<u64>    level;
    std::vector<u64>      own_rows;
    for (const auto& [key, bytes] : rows) {
        pc.index.push_back({static_cast<ResourceTypeHash>(key.first), static_cast<ResourceNameHash>(key.second), {}, static_cast<u32>(bytes.size())});
        if (key.first == kLevel) level = key.second;
        if (!pc.stock->has(key.first, key.second)) own_rows.push_back(key.second);
    }
    // A map that changes a level of the game in place has that level's name and holds only the files it changes.
    if (const u64 in_place = static_cast<u64>(rad_hash(file_name)); !level && pc.stock->has(kLevel, in_place)) {
        level = in_place;
        for (const FamilyType& t : quest_family_types())
            if (t.win10 != 0 && !rows.contains({t.win10, in_place}) && pc.stock->has(t.win10, in_place))
                pc.index.push_back({static_cast<ResourceTypeHash>(t.win10), static_cast<ResourceNameHash>(in_place), {}, 0});
    }
    if (!level) return {"a PC file holds no level, and has no game level's name"};
    pc.level_names.emplace_back(*level, quest_load_hash(*level, QuestApk::Standard));
    if (pc.files.empty()) pc.level_row = {kLevel, *level};
    pc.files.push_back(std::move(rows));

    std::vector<AssetKey>      load_list;
    std::vector<ParentArchive> chain;
    std::vector<u64>           pending;
    std::set<u64>              seen;
    if (const std::optional<std::vector<u8>> archive = read_pc_row(pc, {kArchive, *level}))
        if (const std::optional<ArchiveList> list = decode_archive_list(*archive)) {
            load_list = list->entries;
            pending = list->dependencies;
        }
    while (!pending.empty()) {
        const u64 parent = pending.back();
        pending.pop_back();
        if (!seen.insert(parent).second) continue;
        const std::optional<std::vector<u8>> bytes = read_pc_row(pc, {kArchive, parent});
        const std::optional<ArchiveList>     list = bytes ? decode_archive_list(*bytes) : std::nullopt;
        if (!list) return {"the PC extract does not hold a parent level's load list"};
        chain.push_back({parent, in_stock(emit::android_type(kArchive).value_or(0), parent), list->entries});
        pending.insert(pending.end(), list->dependencies.begin(), list->dependencies.end());
    }
    CarryRules rules;
    rules.project_banks = std::move(own_rows);   // only sound banks are looked up by these names
    Result<CarryPlan> carry = plan_carry(graph, in_stock, needed_assets(load_list, chain), rules);
    if (!carry.has_value()) return {"the carry plan does not recompute: " + codes_of(carry)};
    pc.carry.items.insert(pc.carry.items.end(), carry.value().items.begin(), carry.value().items.end());
    return {};
}

// What the graph doesn't walk: the large levels each written picture streams, and what an asset the user swapped in brings along.
void add_followers(PcSide& pc, std::span<const AssetKey> written, std::span<const LedgerRow> ledger, const ConversionReport& report) {
    std::set<AssetKey> inputs;
    for (const IndexEntry& e : pc.index) inputs.emplace(static_cast<u64>(e.type), static_cast<u64>(e.name));
    for (const CarryItem& item : pc.carry.items) inputs.insert(item.key);
    std::set<AssetKey> native;
    for (const LedgerRow& r : ledger)
        if (r.outcome == LedgerOutcome::Native) native.emplace(r.type, r.name);
    std::set<AssetKey> followers;
    if (std::ranges::any_of(report.entries(), [](const ConversionEntry& e) { return e.step == Step::Override; }))
        for (const LedgerRow& r : ledger)
            if (r.outcome != LedgerOutcome::Produced && r.type != kPackfile && !inputs.contains({r.type, r.name}) && pc.stock->has(r.type, r.name)) followers.emplace(r.type, r.name);
    std::set<AssetKey> pictures = followers;
    pictures.insert(inputs.begin(), inputs.end());
    const u64 quest_texture = emit::android_type(kTexture).value_or(0);
    for (const AssetKey& key : pictures) {
        if (key.first != kTexture || native.contains(key) || !std::ranges::binary_search(written, AssetKey{quest_texture, key.second})) continue;
        const std::optional<std::vector<u8>> header = read_pc_row(pc, key);
        if (!header || header->size() < codecs::TextureResource::kPayloadStart) continue;
        for (std::size_t slot = 0; slot < codecs::TextureResource::kMaxMips; ++slot) {
            u64 level = 0;
            std::memcpy(&level, header->data() + 8 * slot, sizeof level);
            const AssetKey file{kPackfile, level};
            if (level != ~0ull && !inputs.contains(file) && pc.stock->has(file.first, file.second)) followers.insert(file);
        }
    }
    for (const AssetKey& key : followers) pc.carry.items.push_back({key, quest_family_of(key.first).value_or(Family::F7), CarryOutcome::Converted, "QS.F7.ASTC"});
}

int make_fixture(const fs::path& dir, std::span<const fs::path> protected_roots) {
    if (inside_any_root(dir, protected_roots)) {
        std::fprintf(stderr, "%s: refused: --make-fixture %s is inside the Quest data\n", std::string(kInsideQuestData).c_str(), path_utf8(dir).c_str());
        return 2;
    }
    std::error_code ec;
    if (fs::exists(dir, ec) && !fs::is_empty(dir, ec)) {
        std::fprintf(stderr, "refused: --make-fixture %s is not empty\n", path_utf8(dir).c_str());
        return 2;
    }
    fixture::Corpus corpus;
    const fs::path export_dir = dir / "export";
    std::vector<std::pair<AssetKey, std::vector<u8>>> abilities;
    for (const u64 script : fixture::kAbilityScripts) abilities.push_back({{static_cast<u64>(rad_hash("StreamingScriptAndroid")), script}, {1}});
    if (!fixture::write_corpus(corpus, dir / "quest_data", export_dir, {}) ||
        !fixture::write_combat_pack(dir / "combat", abilities, fixture::kAbilityScripts)) {
        std::fprintf(stderr, "the fixture could not be written under %s\n", path_utf8(dir).c_str());
        return 1;
    }
    Status ledger = write_guarded(export_dir / "quest_ledger.tsv", ledger_tsv(corpus.ledger), protected_roots);
    Status report = corpus.report.write(export_dir);
    if (!ledger.ok() || !report.ok()) {
        std::fprintf(stderr, "%s\n", codes_of(ledger.ok() ? report : ledger).c_str());
        return 1;
    }
    std::printf("wrote the synthetic Quest export corpus under %s; verify it with:\n  quest_export_verify \"%s\" --quest-data \"%s\" --twin \"%s\"\n",
                path_utf8(dir).c_str(), path_utf8(corpus.pack).c_str(), path_utf8(corpus.quest_data).c_str(), path_utf8(corpus.twin_pack).c_str());
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    fs::path pack, quest_map, quest_data, combat_pack, pc_extract, out_file, twin, dump_tables, fixture_dir;
    std::vector<fs::path> pc_sources;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const bool has_value = i + 1 < argc;
        if (a == "--quest-data" && has_value) quest_data = argv[++i];
        else if (a == "--combat-pack" && has_value) combat_pack = argv[++i];
        else if (a == "--quest-map" && has_value) quest_map = argv[++i];
        else if (a == "--pc-source" && has_value) pc_sources.emplace_back(argv[++i]);
        else if (a == "--pc-extract" && has_value) pc_extract = argv[++i];
        else if (a == "--out" && has_value) out_file = argv[++i];
        else if (a == "--twin" && has_value) twin = argv[++i];
        else if (a == "--dump-tables" && has_value) dump_tables = argv[++i];
        else if (a == "--make-fixture" && has_value) fixture_dir = argv[++i];
        else if (pack.empty() && !a.starts_with("--")) pack = a;
        else {
            std::fprintf(stderr, "unknown argument %s\n", a.c_str());
            return 2;
        }
    }
    std::vector<fs::path> protected_roots;
    if (!quest_data.empty()) protected_roots.push_back(quest_data);
    char*       corpus = nullptr;
    std::size_t corpus_len = 0;
    if (_dupenv_s(&corpus, &corpus_len, "ECHO_QUEST_CORPUS") == 0 && corpus) {
        if (*corpus) protected_roots.emplace_back(corpus);
        std::free(corpus);
    }
    if (!fixture_dir.empty()) return make_fixture(fixture_dir, protected_roots);
    if (pack.empty() == quest_map.empty() || quest_data.empty()) {
        std::fprintf(stderr, "usage: quest_export_verify <content-map.zip> --quest-data <dir> [--pc-source <map.kfclvl>... --pc-extract <dir>] [--twin <content-map.zip>] "
                             "[--dump-tables <dir>] [--out <file>]\n       quest_export_verify --quest-map <map>_lowspec.quest.kfclvl> --quest-data <dir> "
                             "[--pc-source <map.kfclvl>... --pc-extract <dir>] [--twin <map file>] [--dump-tables <dir>] [--out <file>]\n"
                             "       quest_export_verify --make-fixture <dir>\n"
                             "a map made from a combat level: add --combat-pack <folder with EVR-Runtime's combat pack>\n");
        return 2;
    }
    if (!out_file.empty() && inside_any_root(out_file, protected_roots)) {
        std::fprintf(stderr, "%s: refused: --out %s is inside the Quest data\n", std::string(kInsideQuestData).c_str(), out_file.string().c_str());
        return 2;
    }

    Findings    found;
    const bool  map_mode = !quest_map.empty();
    const char* beside = map_mode ? "the map file" : "the pack";
    const auto  stop = [&](std::string_view what, const std::string& codes) {
        found.section(what, {codes});
        const int result = found.finish();
        std::fputs(found.text.c_str(), stdout);
        return result;
    };

    // What is checked: the pack against the stock manifest it replaces, or the map file over the whole stock.
    Unpacked                                unpacked;
    ContentPack                             content;
    PackManifests                           manifests;
    std::shared_ptr<const QuestMapContents> map;
    std::shared_ptr<const QuestSource>      stock;
    std::unique_ptr<RowSource>              map_rows;
    std::optional<CombatLayer>              combat;
    if (!combat_pack.empty()) {
        Result<CombatLayer> opened = open_combat_layer(combat_pack);
        if (!opened.has_value()) return stop("combat pack", "it does not open: " + codes_of(opened));
        combat = std::move(opened.value());
    }
    if (map_mode) {
        Result<QuestMapContents> read = read_quest_map_file(quest_map);
        if (!read.has_value()) return stop("map file", codes_of(read));
        Result<QuestSource> opened = QuestSource::open(quest_data);
        if (combat && opened.has_value()) opened = lay_combat_over(std::move(opened.value()), *combat);
        if (!opened.has_value()) return stop("map file", "the Quest data does not open: " + codes_of(opened));
        map = std::make_shared<const QuestMapContents>(std::move(read.value()));
        stock = std::make_shared<const QuestSource>(std::move(opened.value()));
        map_rows = map_file_source(stock, map);
    }

    const fs::path export_dir = map_mode ? quest_map.parent_path() : pack.parent_path();
    ConversionReport         report;
    std::vector<std::string> report_defects;
    if (const std::optional<std::string> json = read_text(export_dir / "quest_report.json")) {
        report_defects = read_report(*json, report);
        for (std::string& d : verify_report(report)) report_defects.push_back(std::move(d));
    } else {
        report_defects.push_back("QUEST.VERIFY.REPORT: quest_report.json is missing beside " + std::string(beside));
    }
    found.name_files(report);

    std::vector<LedgerRow> ledger;
    if (const std::optional<std::string> tsv = read_text(export_dir / "quest_ledger.tsv")) {
        Result<std::vector<LedgerRow>> parsed = parse_ledger_tsv(*tsv);
        if (parsed.has_value()) ledger = std::move(parsed.value());
        else found.section("ledger", {codes_of(parsed)});
    } else {
        found.section("ledger", {"QUEST.VERIFY.LEDGER: quest_ledger.tsv is missing beside " + std::string(beside)});
    }

    std::vector<AssetKey> written;
    if (map_mode) {
        found.section("V1 container", verify_map_container(*map));
        found.section("V1F file list", verify_map_file_list(*map_rows, *map));
        found.section("V2 reopen", verify_map_reopen(*map_rows, *map));
        found.section("V1H own level", verify_map_own_level(*map_rows, *map));
        written = written_map_index(*map);
    } else {
        std::error_code ec;
        unpacked.folder = fs::temp_directory_path(ec) / ("quest_export_verify_" + std::to_string(_getpid()));
        PackCheck checked = check_pack_file(pack, unpacked.folder, quest_data, ledger, combat ? &*combat : nullptr);
        for (const PackCheck::Finding& finding : checked.findings) found.section(finding.check, finding.defects);
        if (!checked.rows) {
            const int result = found.finish();
            std::fputs(found.text.c_str(), stdout);
            return result;
        }
        content = std::move(checked.content);
        manifests = std::move(checked.manifests);
        written = std::move(checked.written);
        stock = std::move(checked.stock);
        map_rows = std::move(checked.rows);
    }

    const QuestPresence in_stock = [&](u64 type, u64 name) { return stock->has(AndroidKey{type, name}); };
    const QuestPresence has = [&](u64 type, u64 name) { return map_rows->has(type, name); };
    const RowReader     ours = [&](u64 type, u64 name) -> std::optional<std::vector<u8>> {
        if (!map_rows->has(type, name)) return std::nullopt;
        Result<std::vector<u8>> bytes = map_rows->read(type, name);
        if (!bytes.has_value()) return std::nullopt;
        return std::move(bytes.value());
    };
    if (map_mode) found.section("V10 load", verify_load({written, ours, has, in_stock, stock_type_versions(*stock), {}, true}));
    found.section("V9 report", report_defects);

    if (twin.empty()) found.text += map_mode ? "SKIP V7 determinism: needs --twin <the same level's map file from a second export>\n"
                                             : "SKIP V7 determinism: needs --twin <the same level's pack from a second export>\n";
    else found.section("V7 determinism", map_mode ? verify_map_determinism(quest_map, twin) : verify_determinism(pack, twin));

    if (dump_tables.empty()) {
        found.text += "SKIP V5 layout: needs --dump-tables <dir>, then tools/quest_census.py --probe-output <dir> --quest <Quest extract>\n";
    } else if (Result<std::size_t> dumped = map_mode ? dump_map_tables(*map_rows, *map, dump_tables, protected_roots)
                                                     : dump_pack_tables(quest_data, unpacked.folder, manifests, dump_tables, protected_roots);
               !dumped.has_value()) {
        found.section("V5 table dump", {codes_of(dumped)});
    } else {
        found.text += "INFO V5 layout: " + std::to_string(dumped.value()) + " component tables written to " + path_utf8(dump_tables) +
                      "; run python -I tools/quest_census.py --probe-output \"" + path_utf8(dump_tables) + "\" --quest <Quest extract>\n";
    }

    const bool with_pc = !pc_sources.empty() && !pc_extract.empty();
    if (!with_pc) {
        found.text += "SKIP V3 re-import, V4 references, V6 census: need --pc-source <map.kfclvl> for each level and --pc-extract <PC stock extract>\n";
    } else {
        std::vector<std::string>            census;
        PcSide                              pc;
        Result<std::unique_ptr<AssetGraph>> graph = AssetGraph::load(pc_extract, platform::Platform::Win10);
        if (!graph.has_value()) census.push_back("the PC extract does not load: " + codes_of(graph));
        if (Result<std::unique_ptr<RowSource>> rows = extract_row_source(pc_extract, platform::Platform::Win10); rows.has_value()) pc.stock = std::move(rows.value());
        else census.push_back("the PC extract does not open: " + codes_of(rows));
        for (const fs::path& file : pc_sources) {
            if (!census.empty()) break;
            Result<dist::MapRows> rows = read_pc_map(file);
            census = rows.has_value() ? add_level(pc, std::move(rows.value()), path_utf8(file.stem()), *graph.value(), in_stock) : std::vector{"the PC map does not read: " + codes_of(rows)};
        }
        const u64 quest_level = emit::android_type(kLevel).value_or(0);
        if (const std::optional<std::string>& replaced = content.replaces_level)
            for (auto& level : pc.level_names)
                if (!std::ranges::binary_search(written, AssetKey{quest_level, level.second})) level.second = static_cast<u64>(rad_hash(*replaced));
        for (const AssetKey& key : written)
            if (key.first == quest_level && census.empty() && std::ranges::find(pc.level_names, key.second, &std::pair<u64, u64>::second) == pc.level_names.end())
                census.push_back("the package holds a level none of the PC files has; give each level's PC file with its own --pc-source");
        if (census.empty()) {
            add_followers(pc, written, ledger, report);
            // In place of a game level, a row the headset holds already is left out of the map file too. V3 compares it all the same.
            for (const IndexEntry& e : pc.index)
                for (const auto& [level, on_quest] : pc.level_names) {
                    const std::optional<u64> type = emit::android_type(static_cast<u64>(e.type));
                    if (type && static_cast<u64>(e.name) == level && in_stock(*type, on_quest)) written.push_back({*type, on_quest});
                }
            std::ranges::sort(written);
            written.erase(std::unique(written.begin(), written.end()), written.end());
            CensusInput census_input{pc.index, pc.carry, written, ledger, report, in_stock, pc.level_row};
            census_input.level_names = pc.level_names;
            census = census_export(census_input);
            found.section("V6 census", census);

            const RowReader pc_rows = [&](u64 type, u64 name) { return read_pc_row(pc, {type, name}); };
            // The tool has no Quest material layouts (the export context builds them), so F6 rows are listed unchecked.
            const ReimportResult reimport = verify_reimport({ledger, pc_rows, ours, written, nullptr, pc.level_names, &report});
            found.section("V3 re-import", reimport.defects);
            found.text += "INFO V3: " + std::to_string(reimport.checked) + " rows compared, " + std::to_string(reimport.unchecked.size()) + " unchecked\n";
            std::map<std::string, std::size_t> reasons;
            for (const std::string& line : reimport.unchecked) ++reasons[line.substr(line.find(": ") + 2)];
            for (const auto& [reason, rows] : reasons) found.text += "INFO V3 unchecked: " + std::to_string(rows) + " rows, " + reason + "\n";

            std::vector<u64> pc_names;
            for (const IndexEntry& e : pc.index) pc_names.push_back(static_cast<u64>(e.name));
            for (const FamilyType& t : quest_family_types())
                for (const u64 name : pc.stock->names_of(t.win10)) pc_names.push_back(name);
            const std::vector<u64> combat_names = combat ? combat_pack_names(*stock, *combat) : std::vector<u64>{};
            found.section("V4 references", map_mode ? verify_map_references(*stock, *map_rows, *map, pc_names, combat_names)
                                                    : verify_references(quest_data, unpacked.folder, manifests, pc_names, combat_names));
        } else {
            found.section("PC side", census);
        }
    }
    const int result = found.finish(with_pc ? "" : "; the checks against the PC map did not run");
    std::fputs(found.text.c_str(), stdout);
    if (!out_file.empty()) {
        Status wrote = write_guarded(out_file, found.text, protected_roots);
        if (!wrote.ok()) {
            std::fprintf(stderr, "%s\n", codes_of(wrote).c_str());
            return 1;
        }
    }
    return result;
}
