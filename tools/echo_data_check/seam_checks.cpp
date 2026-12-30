// The seam's own data checks (FW design 2.0 items 13 and 15, 2.5): the evidence tables, the prefab starters and the
// template lists. Packet tables are checked by their owners' checks.d/fw_<pkt>.cpp.
#include <algorithm>
#include <array>
#include <map>
#include <set>
#include <string>
#include <utility>

#include <ui/evidence_gate.hpp>
#include <ui/feature_keys.hpp>

#include "data_check.hpp"

namespace echo::data_check {
namespace {

namespace ev = ui::evidence;
namespace keys = ui::feature_keys;

const std::filesystem::path kFeatures = "evidence/features.tsv";
const std::filesystem::path kIngameChecks = "evidence/ingame_checks.tsv";
const std::filesystem::path kPrefwTemplates = "evidence/prefw_templates.tsv";
const std::filesystem::path kUngatedTemplates = "evidence/ungated_templates.d";
const std::filesystem::path kPrefabs = "templates/prefabs/prefabs.tsv";
const std::filesystem::path kStarters = "templates/graphs/starters.tsv";
const std::filesystem::path kPatterns = "templates/graphs/patterns.tsv";

// The tables whose rows carry an evidence cell (1.2 B); "none" is a check by ear, which gates nothing.
// Rows of the packet tables are matched to their gates by those tables' owners.
constexpr std::array<std::string_view, 4> kCheckTables{"features", "none", "published_values", "volume_kinds"};

bool is_feature_key(std::string_view key) { return std::ranges::find(keys::kAll, key) != keys::kAll.end(); }

// Returns whether the table loaded; every later check reads it.
bool check_features(Context& c) {
    const Status loaded = ev::load_features(c.data_dir);
    for (const Diagnostic& d : loaded.diagnostics()) {
        if (d.severity == Severity::Blocking) c.fail(kFeatures, 0, d.code + ": " + d.message);
    }
    if (!loaded.ok()) return false;
    for (const TsvRow& row : c.read(kFeatures)) {
        if (!is_feature_key(row.cells[0])) {
            c.fail(kFeatures, row.line, "key '" + row.cells[0] + "' has no constant in ui/feature_keys.hpp");
        }
    }
    for (const std::string_view key : keys::kAll) {
        if (ev::feature(key) == nullptr) c.fail(kFeatures, 0, "ui/feature_keys.hpp's '" + std::string(key) + "' has no row");
    }
    return true;
}

void check_ingame_checks(Context& c) {
    std::set<std::string, std::less<>> checked;
    for (const TsvRow& row : c.read(kIngameChecks)) {
        if (row.cells.size() != 4 || std::ranges::any_of(row.cells, [](const std::string& s) { return s.empty(); })) {
            c.fail(kIngameChecks, row.line, "a check row is: ig <TAB> table <TAB> key <TAB> how to check");
            continue;
        }
        const std::string& ig = row.cells[0];
        const std::string& table = row.cells[1];
        const std::string& key = row.cells[2];
        if (std::ranges::find(kCheckTables, table) == kCheckTables.end()) {
            c.fail(kIngameChecks, row.line, ig + " names table '" + table + "', which has no evidence gates");
            continue;
        }
        if (table != "features") continue;
        const ev::Feature* f = ev::feature(key);
        if (f == nullptr) {
            c.fail(kIngameChecks, row.line, ig + " names no gate: features.tsv has no row '" + key + "'");
        } else if (f->ig != ig) {
            c.fail(kIngameChecks, row.line, ig + " checks '" + key + "', whose features.tsv row names " + f->ig);
        } else {
            checked.insert(key);
        }
    }
    for (const std::string_view key : keys::kAll) {
        const ev::Feature* f = ev::feature(key);
        if (f != nullptr && f->evidence == ev::Evidence::Read && !checked.contains(key)) {
            c.fail(kFeatures, 0, "R row '" + std::string(key) + "' has no ingame_checks.tsv row (table features)");
        }
    }
}

// Prefabs ship, so each starter one inserts must be tested in game.
bool g_prefab_gate_skipped = false;

void check_prefab_starters(Context& c) {
    if (g_prefab_gate_skipped) return;
    for (const TsvRow& row : c.read(kPrefabs)) {
        if (row.cells.size() < 4 || row.cells[0] != "step" || row.cells[2] != "graph") continue;
        const ev::TemplateGate gate = ev::template_gate(false, row.cells[3]);
        if (!gate.offered || !gate.note.empty()) {
            c.fail(kPrefabs, row.line, "prefab '" + row.cells[1] + "' inserts starter '" + row.cells[3] +
                                           "', which is not tested in game yet. Prefabs ship, so they may use only tested starters.");
        }
    }
}

// The template gate's own rule (item 15, evidence_gate.cpp template_row): a pattern is gated by a "part.<key>" in
// feature_keys::kAll or features.tsv, a starter by its fw_ prefix. Asked directly, so a Verified gate still counts.
bool template_gated(bool pattern, const std::string& key) {
    if (!pattern) return key.starts_with("fw_");
    const std::string part = "part." + key;
    return ev::feature(part) != nullptr || std::ranges::find(keys::kAll, std::string_view{part}) != keys::kAll.end();
}

bool g_prefw_gate_skipped = false;

// prefw_templates.tsv's promise (item 15): a pre-FW template is never gated, so it never carries the note.
// Each row must also name a shipped template, or a test that walks the list proves nothing about the real rows.
void check_template_lists(Context& c) {
    std::map<std::pair<std::string, std::string>, int> prefw;
    for (const TsvRow& row : c.read(kPrefwTemplates)) {
        if (row.cells.size() != 2 || (row.cells[0] != "starter" && row.cells[0] != "pattern") || row.cells[1].empty()) {
            c.fail(kPrefwTemplates, row.line, "a row is: starter|pattern <TAB> key");
            continue;
        }
        if (!prefw.try_emplace({row.cells[0], row.cells[1]}, row.line).second) {
            c.fail(kPrefwTemplates, row.line, row.cells[0] + " '" + row.cells[1] + "' is listed twice");
            continue;
        }
        if (!g_prefw_gate_skipped && template_gated(row.cells[0] == "pattern", row.cells[1])) {
            c.fail(kPrefwTemplates, row.line, "pre-FW " + row.cells[0] + " '" + row.cells[1] +
                                                  "' is gated by the template rule");
        }
    }
    std::set<std::pair<std::string, std::string>> shipped;
    std::set<std::string, std::less<>> ungated;
    std::error_code ec;
    if (std::filesystem::is_directory(c.data_dir / kUngatedTemplates, ec)) {
        std::vector<std::filesystem::path> files;
        for (const auto& entry : std::filesystem::directory_iterator(c.data_dir / kUngatedTemplates, ec)) {
            if (entry.path().extension() == ".tsv") files.push_back(kUngatedTemplates / entry.path().filename());
        }
        if (ec) c.fail(kUngatedTemplates, 0, "cannot be listed: " + ec.message());
        std::ranges::sort(files);
        for (const std::filesystem::path& file : files) {
            for (const TsvRow& row : c.read(file)) {
                if (row.cells.size() != 2 || row.cells[0].empty() || row.cells[1].empty()) {
                    c.fail(file, row.line, "a row is: key <TAB> why it needs no gate");
                    continue;
                }
                ungated.insert(row.cells[0]);
            }
        }
    }
    const std::array<std::pair<std::string, std::filesystem::path>, 2> tables{{{"starter", kStarters}, {"pattern", kPatterns}}};
    for (const auto& [kind, file] : tables) {
        for (const TsvRow& row : c.read(file)) {
            if (row.cells.size() < 2 || row.cells[0] != kind) continue;
            const std::string& key = row.cells[1];
            shipped.emplace(kind, key);
            if (prefw.contains({kind, key}) || ungated.contains(key) || template_gated(kind == "pattern", key)) continue;
            c.fail(file, row.line, kind + " '" + key + "' is new since FW and ungated: gate it, or list it with a reason "
                                   "in evidence/ungated_templates.d/fw_<pkt>.tsv");
        }
    }
    for (const auto& [template_key, line] : prefw) {
        if (shipped.contains(template_key)) continue;
        const auto& [kind, key] = template_key;
        const std::filesystem::path& table = kind == "starter" ? kStarters : kPatterns;
        c.fail(kPrefwTemplates, line, "pre-FW " + kind + " '" + key + "' names no row of " + table.generic_string());
    }
}

void seam_checks(Context& c) {
    if (!check_features(c)) return;
    check_ingame_checks(c);
    check_prefab_starters(c);
    check_template_lists(c);
}

const CheckRegistration kSeam{"fw_seam", seam_checks};

}  // namespace

void detail::set_prefab_gate_skipped(bool skipped) noexcept { g_prefab_gate_skipped = skipped; }
void detail::set_prefw_gate_skipped(bool skipped) noexcept { g_prefw_gate_skipped = skipped; }

}  // namespace echo::data_check
