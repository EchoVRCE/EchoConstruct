// GOALFLASH-V3 §7 byte identity (R7): the TU and saved graph text of graphs with no target sets, frozen before any
// target-set code lands. Base-independent comparisons run first (round trip, reparsed TU, determinism); the
// committed goldens second. P-EXPAND adds D1/D2 (the null/Check/Ship sources and the tset-disabled hook) here.
//
// script_golden_tests <corpus> <scratch> [--golden-dir <dir>] [--mutant golden_byte|reparse_drift]
//                     [--write-goldens --base <main commit>]
#include <algorithm>
#include <bit>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
#include <echo/document-model/document.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/graph_starters.hpp>
#include <echo/scripting/stock_lift.hpp>
#include <echo/scripting/target_sets.hpp>

namespace fs = std::filesystem;
namespace es = echo::script;
using echo::u64;
using echo::u8;

namespace {

struct ShipSource final : es::TargetSource {
    es::ExpandMode mode() const override { return es::ExpandMode::Ship; }
    std::span<const es::LightTarget> runtime_lights() const override { return {}; }
    std::optional<std::array<float, 4>> authored_value(u64, u64) const override { return std::nullopt; }
};

int g_failures = 0;
bool check(bool ok, const std::string& what) {
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++g_failures;
    return ok;
}

std::string read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return in ? std::string(std::istreambuf_iterator<char>(in), {}) : std::string();
}

bool write_file(const fs::path& p, const std::string& bytes) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(out);
}

// "same" or where the two first differ, as line number and both lines, so a red golden says what moved.
std::string first_difference(const std::string& want, const std::string& got) {
    if (want == got) return "same";
    std::size_t at = 0;
    while (at < want.size() && at < got.size() && want[at] == got[at]) ++at;
    const std::size_t line_start = want.rfind('\n', at == 0 ? 0 : at - 1);
    const std::size_t from = line_start == std::string::npos ? 0 : line_start + 1;
    const auto line_of = [from](const std::string& s) { return s.substr(from, std::min<std::size_t>(s.find('\n', from) - from, 160)); };
    const long line = 1 + static_cast<long>(std::count(want.begin(), want.begin() + static_cast<long>(from), '\n'));
    return "line " + std::to_string(line) + " (byte " + std::to_string(at) + ", sizes " + std::to_string(want.size()) + "/" +
           std::to_string(got.size()) + "): want [" + (from < want.size() ? line_of(want) : "") + "] got [" +
           (from < got.size() ? line_of(got) : "") + "]";
}

es::Literal real(float v) { return {es::PinType::Real, std::bit_cast<std::uint32_t>(v), {}}; }
es::Literal event(std::string_view name) { return {es::PinType::Symbol, static_cast<u64>(echo::rad_hash(name)), {}}; }

struct Subject {
    std::string        id;      // golden file stem
    std::string        asset;   // generate's asset name
    es::AuthoredGraph  graph;
    std::string        golden_inst;   // G3 only: the instantiate output
};

}   // namespace

int main(int argc, char** argv) {
    std::vector<std::string> positional;
    std::string mutant, base;
    fs::path golden_dir = fs::path(ECHO_SOURCE_DIR) / "tests" / "data" / "script_golden";
    bool write_goldens = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const bool has_value = i + 1 < argc;
        if (a == "--mutant" && has_value) mutant = argv[++i];
        else if (a == "--golden-dir" && has_value) golden_dir = argv[++i];
        else if (a == "--base" && has_value) base = argv[++i];
        else if (a == "--write-goldens") write_goldens = true;
        else if (a.starts_with("--")) return std::printf("unknown argument %s\n", a.c_str()), 2;
        else positional.push_back(a);
    }
    if (positional.size() != 2) return std::printf("usage: script_golden_tests <corpus> <scratch> [flags]\n"), 2;
    using es::detail::TargetSetMutant;
    if (mutant == "expand_touch_all") es::detail::set_target_set_mutant(TargetSetMutant::ExpandTouchAll);
    else if (mutant == "tset_write_always") es::detail::set_target_set_mutant(TargetSetMutant::TsetWriteAlways);
    else if (!mutant.empty() && mutant != "golden_byte" && mutant != "reparse_drift") return std::printf("unknown mutant %s\n", mutant.c_str()), 2;
    const bool started_tset_disabled = es::detail::tset_disabled();
    const fs::path corpus = positional[0];
    const fs::path scratch = positional[1];
    fs::create_directories(scratch);

    const fs::path src = ECHO_SOURCE_DIR;
    const fs::path catalog_dir = src / "tools" / "script-harness" / "catalog";
    auto loaded_cat = es::NodeCatalog::load(catalog_dir, src / "data" / "script_exit_pins.tsv");
    if (!check(loaded_cat.has_value(), "the node catalogue loads")) return 1;
    const es::NodeCatalog& cat = loaded_cat.value();
    auto loaded_lib = es::load_starters(src / "data" / "templates" / "graphs", cat);
    if (!check(loaded_lib.has_value(), "the starter library loads")) return 1;

    // The fixture level: graphs with no target sets read nothing from it, and an external object literal names the
    // door's object by node id, so an empty document keeps the subjects independent of any level on disk.
    const echo::model::Document fixture;
    std::vector<Subject> subjects;

    {
        es::Literal door_object{es::PinType::Actor, 0x5eed00000000d001ull, {}};
        door_object.external = true;
        const std::vector<es::StarterArg> args = {{"object", door_object, {}, {}}, {"x", real(6.f), {}, {}},
                                                  {"y", real(0.f), {}, {}}, {"z", real(-6.f), {}, {}},
                                                  {"open_relay", event("nevt_round_start"), {}, {}},
                                                  {"close_relay", event("nevt_round_restart"), {}, {}}};
        const es::Edit made = es::instantiate_starter(loaded_lib.value(), cat, "door", "echo_arena", args);
        if (check(made.graph.has_value(), "G3: the door starter instantiates " + made.refusal))
            subjects.push_back({"door", "0x5eed00000000d00e", *made.graph, es::serialize(*made.graph)});
    }
    for (const u64 asset : {0x0886713bbbaa2b59ull, 0x2f08b1f9019e1b2dull}) {
        char hex[19];
        std::snprintf(hex, sizeof hex, "0x%016llX", static_cast<unsigned long long>(asset));
        const fs::path file = corpus / "StreamingScriptWin10" / (std::string(hex) + ".bin");
        const std::string bytes = read_file(file);
        if (!check(!bytes.empty(), "stock script " + file.string() + " is in the corpus")) continue;
        const es::StockLift lift = es::lift_stock_script(std::vector<u8>(bytes.begin(), bytes.end()), asset, cat);
        if (!check(lift.complete(), std::string("stock ") + hex + " imports completely " + lift.reason)) continue;
        auto parsed = es::parse_graph(lift.graph);
        if (!check(parsed.has_value(), std::string("stock ") + hex + "'s imported text parses")) continue;
        // The import holds object references as level node ids; with no level open, name them as stock does.
        for (es::GraphNode& n : parsed.value().nodes)
            for (auto& [port, lit] : n.literals)
                if (lit.type == es::PinType::Actor && !lit.game_none) lit.external = true;
        std::snprintf(hex, sizeof hex, "0x%016llx", static_cast<unsigned long long>(asset));
        subjects.push_back({std::string(hex + 2, 8), hex, std::move(parsed.value()), {}});
    }
    if (!check(subjects.size() == 3, "all three subjects are built (door starter, stock 0886713b, stock 2f08b1f9)")) return 1;

    // Base-independent comparisons: they hold whatever main does, so a red one is this build's own fault.
    struct Output { std::string tu, save; };
    std::vector<Output> outputs;
    bool comparisons_green = true;
    for (Subject& s : subjects) {
        const auto first = es::generate(s.graph, cat, fixture, s.asset);
        const auto again = es::generate(s.graph, cat, fixture, s.asset);
        if (!check(first.has_value() && again.has_value(),
                   s.id + ": generates" + (first.has_value() ? std::string() : ": " + first.diagnostics().front().message))) {
            comparisons_green = false;
            outputs.push_back({});
            continue;
        }
        const std::string save = es::serialize(s.graph);
        comparisons_green &= check(first.value().cpp == again.value().cpp, s.id + ": two generates in one process give the same TU");

        auto reparsed = es::parse_graph(save);
        if (reparsed.has_value() && mutant == "reparse_drift" && !reparsed.value().nodes.empty()) {
            es::GraphNode& n = reparsed.value().nodes.front();
            n.x += 1.f;
            n.literals["golden_drift"] = real(1.f);
        }
        const bool parses = reparsed.has_value();
        comparisons_green &= check(parses && reparsed.value() == s.graph && es::serialize(reparsed.value()) == save,
                                   s.id + ": the saved text parses back to the same graph and the same text");
        if (parses) {
            const auto from_text = es::generate(reparsed.value(), cat, fixture, s.asset);
            comparisons_green &= check(from_text.has_value() && from_text.value().cpp == first.value().cpp,
                                       s.id + ": the graph reopened from its saved text gives the same TU" +
                                           (from_text.has_value() ? " (" + first_difference(first.value().cpp, from_text.value().cpp) + ")" : ""));
        }
        outputs.push_back({first.value().cpp, save});

        // D1: no source, the document's Check source and a Ship source give the same TU for a graph with no sets.
        const ShipSource ship;
        const std::unique_ptr<es::TargetSource> check_source = es::doc_target_source(fixture);
        const auto with_check = es::generate(s.graph, cat, fixture, s.asset, nullptr, check_source.get());
        const auto with_ship = es::generate(s.graph, cat, fixture, s.asset, nullptr, &ship);
        comparisons_green &= check(with_check.has_value() && with_ship.has_value() && with_check.value().cpp == first.value().cpp &&
                                       with_ship.value().cpp == first.value().cpp,
                                   s.id + ": D1 no source, a Check source and a Ship source give the same TU");
        // D2: with the tset reader, writer and expansion switched off, the same text and TU.
        es::detail::set_tset_disabled(true);
        const std::string save_off = es::serialize(s.graph);
        const auto tu_off = es::generate(s.graph, cat, fixture, s.asset);
        es::detail::set_tset_disabled(false);
        const std::string save_on = es::serialize(s.graph);
        const auto tu_on = es::generate(s.graph, cat, fixture, s.asset);
        es::detail::set_tset_disabled(started_tset_disabled);
        comparisons_green &= check(tu_off.has_value() && tu_on.has_value() && save_off == save_on && tu_off.value().cpp == tu_on.value().cpp,
                                   s.id + ": D2 the saved text and TU are the same with the target-set switch off" +
                                       (save_off == save_on ? std::string() : " (" + first_difference(save_off, save_on) + ")"));
    }

    struct GoldenFile { std::string name, bytes; };
    std::vector<GoldenFile> files;
    for (std::size_t i = 0; i < subjects.size(); ++i) {
        files.push_back({"tu_" + subjects[i].id + ".cpp.txt", outputs[i].tu});
        files.push_back({"save_" + subjects[i].id + ".graph.txt", outputs[i].save});
        if (!subjects[i].golden_inst.empty()) files.push_back({"inst_" + subjects[i].id + ".graph.txt", subjects[i].golden_inst});
    }

    if (write_goldens) {
        // Refused unless every comparison above held in this run and the base commit is named.
        if (!check(started_tset_disabled, "write-goldens: run with ECHO_TSET_DISABLED=1 (§7)")) return 1;
        if (!check(comparisons_green, "write-goldens: the base-independent comparisons (D1, D2 included) hold in this run")) return 1;
        if (!check(!base.empty(), "write-goldens: --base names the main commit the goldens are written on")) return 1;
        fs::create_directories(golden_dir);
        std::string manifest = "base " + base + "\n";
        for (const GoldenFile& f : files) {
            check(!f.bytes.empty() && write_file(golden_dir / f.name, f.bytes), "wrote " + (golden_dir / f.name).string());
            manifest += f.name + " " + std::to_string(f.bytes.size()) + "\n";
        }
        check(write_file(golden_dir / "MANIFEST.txt", manifest), "wrote the manifest");
        std::printf("%s\n", g_failures == 0 ? "GOLDENS WRITTEN" : "GOLDENS INCOMPLETE");
        return g_failures == 0 ? 0 : 1;
    }

    // The committed goldens: G1(a) door, G1(b) 0886713b, G1(c) 2f08b1f9, G2 the saved texts, G3 the instantiate output.
    for (const GoldenFile& f : files) {
        std::string want = read_file(golden_dir / f.name);
        if (!check(!want.empty(), "golden " + f.name + " is committed")) continue;
        if (mutant == "golden_byte") want[want.size() / 2] ^= 0x01;
        const std::string diff = first_difference(want, f.bytes);
        if (diff != "same") write_file(scratch / (f.name + ".got"), f.bytes);
        check(diff == "same", "golden " + f.name + " is byte-identical" + (diff == "same" ? "" : ": " + diff));
    }

    std::printf("%s (%d failed)\n", g_failures == 0 ? "ALL PASS" : "FAILED", g_failures);
    return g_failures == 0 ? 0 : 1;
}
