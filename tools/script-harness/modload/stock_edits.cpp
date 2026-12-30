// mod_load --stock-edits <corpus> <recon> <catalog> <work> [--min-scripts N]
//          [--drive <asset> <scenario.scn> <node_classes.tsv>] [--mutate ignore-edit]
// (SCRIPTING_V3 X1b). On every script X1a patches: a rewire, a disabled branch, a bypass and a deleted node,
// each exported alone through X1a and executed on the CPU. The generated next_node must answer the edited
// table on every probe and differ from stock somewhere. Then a one-edge bypass in the offline driver: the
// bypassed node is never entered, its successor is, and the trace differs from stock's. The mutant exports
// the stock table in place of the edited one, so the edit never reaches the module.
#include "harness.hpp"
#include "mapped_image.hpp"

#include <echo/scripting/lift.hpp>
#include <echo/scripting/stock_edits.hpp>
#include <echo/scripting/view_graph.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/persistence/stock_graph_edits.hpp>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>

#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

namespace es = echo::script;
namespace fs = std::filesystem;
using echo::u8;
using echo::u32;
using echo::u64;

std::string hex16(u64 v) {
    char b[17];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v));
    return b;
}

std::string first_diag(std::span<const echo::Diagnostic> ds) {
    return ds.empty() ? std::string("refused with no diagnostic") : ds.front().code + " " + ds.front().message;
}

using ExitIndex = std::map<std::pair<u64, u64>, u64>;

ExitIndex index_exits(std::span<const es::LiftedExitEntry> rows) {
    ExitIndex index;
    for (const auto& e : rows) index[{e.from, e.pin_key}] = e.to;
    return index;
}

u64 answer(const ExitIndex& index, u64 node, u64 pin) {
    const auto it = index.find({node, pin});
    return it == index.end() ? es::kExitEnds : it->second;
}

std::vector<u64> successors(std::span<const es::LiftedExitEntry> rows, u64 node) {
    std::set<u64> out;
    for (const auto& e : rows)
        if (e.from == node) out.insert(e.to);
    return {out.begin(), out.end()};
}

struct ProbeResult {
    u64         probes{};
    u64         wrong{};     // the generated lookup disagrees with the edited table
    u64         changed{};   // the generated lookup disagrees with the stock table
    std::string first;
};

ProbeResult probe_export(const es::NextNodePatch& patch, std::span<const es::LiftedExitEntry> stock,
                         std::span<const es::LiftedExitEntry> edited) {
    std::set<u64> nodes{0, ~u64{0}}, pins{0, ~u64{0}};
    for (const auto& e : stock) {
        nodes.insert(e.from);
        nodes.insert(e.to);
        pins.insert(e.pin_key);
    }
    const ExitIndex want = index_exits(edited), was = index_exits(stock);
    ProbeResult r;
    const MappedImage mapped(patch.image);
    const auto generated = mapped.at(patch.generated_rva);
    if (!generated) {
        r.wrong = 1;
        r.first = "the patched image could not be mapped";
        return r;
    }
    for (u64 n : nodes) {
        for (u64 p : pins) {
            ++r.probes;
            const u64 got = static_cast<u64>(generated(static_cast<long long>(n), p));
            if (got != answer(was, n, p)) ++r.changed;
            if (got != answer(want, n, p) && r.wrong++ == 0)
                r.first = "next_node(" + hex16(n) + ", " + hex16(p) + ") = " + hex16(got) + ", edited table says " +
                          hex16(answer(want, n, p));
        }
    }
    return r;
}

const char* kind_name(es::StockEditKind k) {
    switch (k) {
    case es::StockEditKind::Rewire: return "rewire";
    case es::StockEditKind::Bypass: return "bypass";
    case es::StockEditKind::DisableBranch: return "disable-branch";
    case es::StockEditKind::DeleteNode: return "delete-node";
    }
    return "?";
}

// One edit of each kind on `rows` (sorted by (from, pin)); a kind the table has no subject for is absent.
std::vector<es::StockEdit> pick_edits(std::span<const es::LiftedExitEntry> rows) {
    std::vector<es::StockEdit> edits;
    if (rows.empty()) return edits;
    const es::LiftedExitEntry& first = rows.front();
    edits.push_back({es::StockEditKind::DisableBranch, first.from, first.pin_key, 0});
    std::optional<u64> other;
    for (const auto& e : rows) {
        if (e.to != first.to) { other = e.to; break; }
        if (e.from != first.to) { other = e.from; break; }
    }
    if (other) edits.push_back({es::StockEditKind::Rewire, first.from, first.pin_key, *other});
    std::set<u64> targets;
    for (const auto& e : rows) targets.insert(e.to);
    for (u64 n : targets) {
        const auto next = successors(rows, n);
        if (next.size() == 1 && next.front() != n) {
            edits.push_back({es::StockEditKind::Bypass, n, 0, 0});
            break;
        }
    }
    edits.push_back({es::StockEditKind::DeleteNode, first.to, 0, 0});
    return edits;
}

// The class a drive TRACE line names, or empty for any other line.
std::string traced_class(const std::string& line) {
    if (!line.starts_with("TRACE ")) return {};
    const std::size_t at = line.find(" class=");
    if (at == std::string::npos) return {};
    const std::size_t from = at + 7;
    return line.substr(from, line.find(' ', from) - from);
}

std::map<std::string, u32> traced_classes(const DriveLog& log) {
    std::map<std::string, u32> counts;
    for (const std::string& line : log.behaviour)
        if (std::string c = traced_class(line); !c.empty()) ++counts[c];
    return counts;
}

struct DriveSpec {
    u64      asset{};
    fs::path scenario;
    fs::path classes;
};

// X1c: the bypass reaches the module through the project: authored as the panel authors it, saved,
// reloaded, then shipped by the map export's stock-edit step. drop_saved saves a copy without the edits.
bool ship_through_project(const fs::path& corpus, const fs::path& work, u64 asset, const es::StockEdit& edit, bool mutate,
                          bool drop_saved, std::vector<u8>& image) {
    using namespace echo;
    using namespace echo::persist;
    model::Document doc{};
    model::CommandStack stack(doc);
    const std::vector<es::StockEdit> edits{edit};
    auto authored = author_set_stock_graph_edits(doc, asset, es::stored_stock_edits(edits), "Bypass");
    if (!authored.ok()) {
        std::printf("STOCK-STORE.FAIL author: %s\n", first_diag(authored.diagnostics()).c_str());
        return false;
    }
    stack.apply(std::move(authored.value().command));
    model::Document saved = doc;
    if (drop_saved) saved.stock_graph_edits.clear();
    const fs::path project = work / "stock_store.echoproj";
    const ProjectSettings settings{"stock_store", std::nullopt};
    if (const auto wrote = save(saved, settings, {}, model::CarriedSet{}, {}, project); !wrote.ok()) {
        std::printf("STOCK-STORE.FAIL save: %s\n", first_diag(wrote.diagnostics()).c_str());
        return false;
    }
    auto loaded = load(project);
    if (!loaded.ok()) {
        std::printf("STOCK-STORE.FAIL load: %s\n", first_diag(loaded.diagnostics()).c_str());
        return false;
    }
    const model::Document& reloaded = loaded.value().doc;
    if (reloaded.stock_graph_edits != doc.stock_graph_edits) {
        std::printf("STOCK-STORE.FAIL reload: %zu stored script(s) before save, %zu after reload\n", doc.stock_graph_edits.size(),
                    reloaded.stock_graph_edits.size());
        return false;
    }
    stack.undo();
    const bool undone = doc.stock_graph_edits.empty();
    stack.redo();
    if (!undone || doc.stock_graph_edits != reloaded.stock_graph_edits) {
        std::printf("STOCK-STORE.FAIL undo: undo or redo of the stored edit does not restore the list\n");
        return false;
    }
    std::vector<es::ShippedScript> shipped;
    const auto ship = es::ship_stock_graph_edits(reloaded, corpus, "stock_store", shipped,
                                                 mutate ? es::StoredEditsMutant::IgnoreStored : es::StoredEditsMutant::None);
    if (!ship.ok() || shipped.size() != 1 || shipped.front().source_asset != asset) {
        std::printf("STOCK-STORE.FAIL export: %s\n", ship.ok() ? "the export did not ship exactly the edited script"
                                                                 : first_diag(ship.diagnostics()).c_str());
        return false;
    }
    // A script the export already ships, as S4P's constant pass leaves one, is patched on top of that copy:
    // a marker in the held DLL's DOS stub must survive into the shipped module beside the stored edit.
    auto stock_dll = es::stock_script_dll(corpus, asset);
    if (!stock_dll.ok() || !stock_dll.value() || stock_dll.value()->empty()) {
        std::printf("STOCK-STORE.FAIL held: the corpus holds no DLL for %s\n", hex16(asset).c_str());
        return false;
    }
    std::vector<es::ShippedScript> held{{asset, asset, std::move(*stock_dll.value()), 0}};
    held.front().dll[0x50] ^= 0x5A;
    std::vector<u8> expected = shipped.front().dll;
    expected[0x50] ^= 0x5A;
    const auto reship = es::ship_stock_graph_edits(reloaded, corpus, "stock_store", held,
                                                   mutate ? es::StoredEditsMutant::IgnoreStored : es::StoredEditsMutant::None);
    if (!reship.ok() || held.size() != 1 || held.front().asset != asset || held.front().dll != expected) {
        std::printf("STOCK-STORE.FAIL held: %s\n", reship.ok() ? "the held copy did not ship as the edited module carrying its marker"
                                                               : first_diag(reship.diagnostics()).c_str());
        return false;
    }
    std::printf("STOCK-STORE   %s: bypass of %s saved, reloaded equal, undo/redo restore it, shipped as %s\n", hex16(asset).c_str(),
                hex16(edit.node).c_str(), hex16(shipped.front().asset).c_str());
    std::printf("STOCK-STORE   held copy patched on top, marker kept\n");
    image = std::move(shipped.front().dll);
    return true;
}

int drive_bypass(const fs::path& corpus, const fs::path& recon, const fs::path& catalog, const fs::path& work,
                 const DriveSpec& spec, bool mutate, bool via_project = false, bool drop_saved = false) {
    const std::string name = hex16(spec.asset);
    LiftedScript lifted;
    std::string why;
    if (!lift_for_chain(corpus, recon, catalog, work / "lift", spec.asset, 0, lifted, why)) {
        std::printf("STOCK-EDITS.FAIL drive %s: %s\n", name.c_str(), why.c_str());
        return 1;
    }
    auto module = es::ScriptModule::open(read_bytes(corpus / "StreamingScriptWin10" / ("0x" + name + ".bin")), name);
    es::LiftFacts facts;
    if (!module.ok() || !es::lift_next_node(module.value(), facts).ok()) {
        std::printf("STOCK-EDITS.FAIL drive %s: the container or its next_node does not lift\n", name.c_str());
        return 1;
    }
    auto table = es::NodeClassTable::load(spec.classes);
    if (!table.ok()) {
        std::printf("STOCK-EDITS.FAIL drive: %s\n", first_diag(table.diagnostics()).c_str());
        return 1;
    }
    std::unordered_map<u64, std::string> class_of;
    std::map<std::string, u32> nodes_of_class;
    for (const auto& row : table.value().rows_for(spec.asset)) {
        if (row.type_class.empty()) continue;
        class_of[row.node] = row.type_class;
        ++nodes_of_class[row.type_class];
    }

    const fs::path vars = work / "variables.txt";
    {
        std::ofstream out(vars, std::ios::binary);
        for (const std::string& v : lifted.variables) out << v << '\n';
    }
    const auto drive = [&](const fs::path& dll, const char* side) -> std::optional<DriveLog> {
        const fs::path log = work / ("drive_" + std::string(side) + ".txt");
        const auto code = run_self({L"--drive", dll.wstring(), spec.scenario.wstring(), L"--catalog", catalog.wstring(), L"--vars",
                                    vars.wstring(), L"--per-class-offsets", L"--net-vars"},
                                   log, 20000);
        DriveLog d = read_drive_log(log);
        if (!code || d.verdict.empty()) {
            std::printf("STOCK-EDITS.FAIL drive: the %s module did not finish (see %s)\n", side, log.string().c_str());
            return std::nullopt;
        }
        return d;
    };
    const auto stock = drive(lifted.stock_dll, "stock");
    if (!stock) return 1;
    if (!stock->verdict.starts_with("DRIVE PASS")) {
        std::printf("STOCK-EDITS.FAIL drive: stock does not meet the scenario: %s\n", stock->verdict.c_str());
        return 1;
    }
    const auto stock_classes = traced_classes(*stock);

    // A debug print has no effect but its own trace line, so bypassing one must leave stock's trace with
    // only lines of that class removed. Candidates: a print node with one successor whose class stock
    // enters; nodes of one class are not told apart in the trace, so the first candidate whose bypass
    // changes the trace is the one this scenario reaches.
    std::set<u64> reached;
    for (const auto& e : facts.exit_table) reached.insert(e.to);
    u32 tried = 0;
    for (u64 n : reached) {
        const auto next = successors(facts.exit_table, n);
        const auto cls = class_of.find(n);
        if (next.size() != 1 || next.front() == n || cls == class_of.end() || !cls->second.starts_with("DEBUGPRINT") ||
            !stock_classes.count(cls->second))
            continue;
        if (++tried > 12) break;
        const es::StockEdit bypass{es::StockEditKind::Bypass, n, 0, 0};
        std::vector<u8> image;
        if (via_project) {
            if (!ship_through_project(corpus, work, spec.asset, bypass, mutate, drop_saved, image)) return 1;
        } else {
            auto patch = es::export_stock_edits(module.value(), facts.exit_table,
                                                mutate ? std::span<const es::StockEdit>{} : std::span<const es::StockEdit>(&bypass, 1));
            if (!patch.ok()) {
                std::printf("STOCK-EDITS.FAIL drive: export: %s\n", first_diag(patch.diagnostics()).c_str());
                return 1;
            }
            image = std::move(patch.value().image);
        }
        const fs::path patched_dll = work / "patched" / (name + ".dll");
        fs::create_directories(patched_dll.parent_path());
        std::ofstream(patched_dll, std::ios::binary | std::ios::trunc)
            .write(reinterpret_cast<const char*>(image.data()), static_cast<std::streamsize>(image.size()));
        const auto edited = drive(patched_dll, "bypassed");
        if (!edited) return 1;
        if (edited->behaviour == stock->behaviour) {
            std::printf("STOCK-EDITS   bypass of %s (%s): trace equals stock, this scenario does not reach it\n", hex16(n).c_str(),
                        cls->second.c_str());
            continue;
        }
        const auto& a = stock->behaviour;
        const auto& b = edited->behaviour;
        std::size_t i = 0, j = 0, removed = 0, prints = 0;
        bool after_removed = false;
        while (i < a.size()) {
            if (j < b.size() && a[i] == b[j]) { ++i; ++j; after_removed = false; continue; }
            if (traced_class(a[i]) == cls->second) {
                ++removed;
                after_removed = true;
            } else if (after_removed && !a[i].starts_with("TRACE ") && a[i].find(": PRINT ") != std::string::npos) {
                ++prints;   // the skipped node's own write_log output, printed right after its TRACE entry
            } else {
                break;
            }
            ++i;
        }
        if (i != a.size() || j != b.size()) {
            std::printf("STOCK-EDITS.FAIL drive: bypass of %s (%s) changed more than its own entries; stock line %zu: %s | bypassed "
                        "line %zu: %s\n",
                        hex16(n).c_str(), cls->second.c_str(), i + 1, i < a.size() ? a[i].substr(0, 200).c_str() : "(ended)", j + 1,
                        j < b.size() ? b[j].substr(0, 200).c_str() : "(ended)");
            return 1;
        }
        std::printf("STOCK-EDITS drive PASS: bypass of %s (%s) -> %s removed exactly %zu %s entr%s and the %zu PRINT line(s) "
                    "they wrote from stock's %zu trace lines; every other line identical; bypassed module: %s\n",
                    hex16(n).c_str(), cls->second.c_str(), hex16(next.front()).c_str(), removed, cls->second.c_str(),
                    removed == 1 ? "y" : "ies", prints, a.size(), edited->verdict.c_str());
        return 0;
    }
    std::printf("STOCK-EDITS.FAIL drive trace equals stock for all %u bypass candidates: no bypass reached the module\n", tried);
    return 1;
}

}  // namespace

int run_stock_edits(int argc, char** argv) {
    if (argc < 6) {
        std::printf("usage: mod_load --stock-edits <corpus> <recon> <catalog> <work> [--min-scripts N]\n"
                    "                [--drive <asset> <scenario.scn> <node_classes.tsv>] [--mutate ignore-edit]\n");
        return 2;
    }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const fs::path corpus = argv[2], recon = argv[3], catalog = argv[4], work = argv[5];
    u32 min_scripts = 0;
    bool mutate = false;
    bool store = false;
    bool drop_saved = false;
    std::optional<DriveSpec> drive;
    for (int i = 6; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--min-scripts" && i + 1 < argc) min_scripts = static_cast<u32>(std::strtoul(argv[++i], nullptr, 10));
        else if (a == "--store") store = true;
        else if (a == "--mutate" && i + 1 < argc && std::strcmp(argv[i + 1], "drop-saved") == 0) {
            drop_saved = true;
            ++i;
        } else if (a == "--mutate" && i + 1 < argc && std::strcmp(argv[i + 1], "ignore-edit") == 0) {
            mutate = true;
            ++i;
        } else if (a == "--drive" && i + 3 < argc) {
            drive = DriveSpec{std::strtoull(argv[i + 1], nullptr, 16), argv[i + 2], argv[i + 3]};
            i += 3;
        } else {
            std::printf("STOCK-EDITS.FAIL unknown argument %s\n", a.c_str());
            return 2;
        }
    }
    fs::create_directories(work);
    if (store) {
        if (!drive) {
            std::printf("STOCK-EDITS.FAIL --store needs --drive\n");
            return 2;
        }
        return drive_bypass(corpus, recon, catalog, work, *drive, mutate, true, drop_saved);
    }

    std::vector<std::pair<u64, fs::path>> files;
    for (const auto& e : fs::directory_iterator(corpus / "StreamingScriptWin10")) {
        const std::string stem = e.path().stem().string();
        u64 asset = 0;
        if (e.path().extension() != ".bin" || stem.size() != 18 || stem.rfind("0x", 0) != 0 ||
            std::from_chars(stem.data() + 2, stem.data() + 18, asset, 16).ec != std::errc{})
            continue;
        files.emplace_back(asset, e.path());
    }
    std::sort(files.begin(), files.end());

    u32 patched = 0, all_edits_ok = 0, values_only = 0, no_exits = 0;
    std::map<std::string, u32> applied, passed;
    std::map<u64, std::string> failed;
    u64 probes = 0;
    for (const auto& [asset, path] : files) {
        auto module = es::ScriptModule::open(read_bytes(path), hex16(asset));
        if (!module.ok()) continue;
        es::LiftFacts facts;
        auto lifted = es::lift_next_node(module.value(), facts);
        if (!lifted.ok() || lifted.value().open_paths || !facts.default_exits.empty()) continue;   // X1a refuses these too
        if (auto stock = es::export_stock_edits(module.value(), facts.exit_table, {}); !stock.ok()) {
            values_only += first_diag(stock.diagnostics()).rfind("SCR.NEXTNODE.NO_REFERENCE", 0) == 0;
            continue;
        }
        ++patched;
        std::vector<es::LiftedExitEntry> rows = facts.exit_table;
        std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
            return a.from != b.from ? a.from < b.from : a.pin_key < b.pin_key;
        });
        if (rows.empty()) {
            ++no_exits;
            ++all_edits_ok;
            continue;
        }
        bool ok = true;
        for (const es::StockEdit& edit : pick_edits(rows)) {
            const std::string kind = kind_name(edit.kind);
            ++applied[kind];
            const auto edited = es::apply_stock_edits(rows, {&edit, 1});
            auto patch = es::export_stock_edits(module.value(), rows,
                                                mutate ? std::span<const es::StockEdit>{} : std::span<const es::StockEdit>(&edit, 1));
            std::string why;
            if (!edited.ok() || !patch.ok()) {
                why = first_diag(edited.ok() ? patch.diagnostics() : edited.diagnostics());
            } else {
                const ProbeResult r = probe_export(patch.value(), rows, edited.value());
                probes += r.probes;
                if (r.wrong) why = std::to_string(r.wrong) + " probes answer other than the edited table, first " + r.first;
                else if (!r.changed) why = "the export answers exactly as stock";
            }
            if (why.empty()) {
                ++passed[kind];
                continue;
            }
            ok = false;
            failed.emplace(asset, kind + " of " + hex16(edit.node) + ": " + why);
        }
        all_edits_ok += ok;
    }

    std::printf("STOCK-EDITS corpus: %zu scripts, %u patched by X1a (%u values only), %u with no exits; %llu probes\n",
                files.size(), patched, values_only, no_exits, static_cast<unsigned long long>(probes));
    for (const auto& [kind, n] : applied)
        std::printf("STOCK-EDITS   %s: %u of %u scripts (the rest have no subject for it)\n", kind.c_str(), passed[kind], n);
    std::printf("STOCK-EDITS every edit exports and behaves on %u of %u patched scripts\n", all_edits_ok, patched);
    std::size_t shown = 0;
    for (const auto& [asset, why] : failed)
        if (shown++ < 12) std::printf("STOCK-EDITS   %s: %s\n", hex16(asset).c_str(), why.c_str());

    int rc = 0;
    if (!failed.empty()) {
        std::printf("STOCK-EDITS.FAIL%s %zu script(s) where an edit failed\n", mutate ? " planted ignore-edit:" : "", failed.size());
        rc = 1;
    } else if (all_edits_ok < min_scripts) {
        std::printf("STOCK-EDITS.FAIL %u scripts is below the ratchet %u\n", all_edits_ok, min_scripts);
        rc = 1;
    }
    if (drive && drive_bypass(corpus, recon, catalog, work, *drive, mutate) != 0) rc = 1;
    if (rc == 0) std::printf("STOCK-EDITS PASS\n");
    return rc;
}
