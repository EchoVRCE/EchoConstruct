// lift_dump: the stage-2 exit table of every StreamingScriptWin10 container in a folder, as plain rows, so a
// second, independent lifter can be diffed against it (tools/lift_crosscheck.py).
//
//     lift_dump <corpus>/StreamingScriptWin10 <out.tsv>
//     lift_dump --graph <container.bin> <EditorMk2 checkout>    one script's whole lift, input literals included
//
// One row per fact, tab-separated, hex without 0x:
//     S <asset> ok <instructions> <paths> <table_entries> <default_exits> <open_paths> <entries_from_32bit_compare>
//     S <asset> refused <code>
//     E <asset> <from> <pin> <to>        an exit-table row
//     D <asset> <from> <to>              a default exit ("any other pin")
//     N <asset> <node>                   a node the PDB names (execute_node_<hex>), the instance list
//     W <asset> <node> <port>            an expression input the PDB names (expression_<node>_<port>)
//     C <asset> <node> <class>           a node class the PDB's frame locals name
#include <echo/scripting/lift.hpp>
#include <echo/scripting/lift_facts.hpp>
#include <echo/scripting/script_module.hpp>
#include <echo/scripting/stock_lift.hpp>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace es = echo::script;
using echo::u64;
using echo::u8;

namespace {

// Containers are named 0x<hash>.bin, but a corpus with recovered names holds some as <NAME>.bin. Both are keyed
// by the hash, so dumps of either layout line up with each other and with STOCK_EXIT_DIGESTS.tsv.
std::string asset_key(const fs::path& file) {
    const std::string stem = file.stem().string();
    const std::string_view digits = std::string_view(stem).substr(stem.rfind("0x", 0) == 0 ? 2 : 0);
    u64 hash = 0;
    const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), hash, 16);
    if (digits.size() != 16 || ec != std::errc() || end != digits.data() + digits.size())
        hash = static_cast<u64>(echo::rad_hash(stem));
    char key[17];
    std::snprintf(key, sizeof key, "%016llx", static_cast<unsigned long long>(hash));
    return key;
}

}  // namespace

// The whole lift of one container as graph text, on stdout: its `lit` rows are the nodes' input literals.
// A graph the import refuses for Raw parts still prints; the reason goes on a `# refused:` line.
int dump_graph(const fs::path& container, const fs::path& checkout) {
    const echo::Result<es::NodeCatalog> catalog =
        es::NodeCatalog::load(checkout / "tools" / "script-harness" / "catalog", checkout / "data" / "script_exit_pins.tsv");
    if (!catalog.has_value()) {
        std::printf("cannot load the node catalogue under %s\n", checkout.string().c_str());
        return 2;
    }
    std::ifstream in(container, std::ios::binary);
    std::vector<u8> bytes{std::istreambuf_iterator<char>(in), {}};
    if (bytes.empty()) {
        std::printf("cannot read %s\n", container.string().c_str());
        return 2;
    }
    const u64 asset = std::strtoull(asset_key(container).c_str(), nullptr, 16);
    const es::StockLift lift = es::lift_stock_script(std::move(bytes), asset, catalog.value(), true);
    if (!lift.reason.empty()) std::printf("# refused: %s\n", lift.reason.c_str());
    std::fwrite(lift.graph.data(), 1, lift.graph.size(), stdout);
    return lift.graph.empty() ? 1 : 0;
}

int main(int argc, char** argv) {
    if (argc == 4 && std::string_view(argv[1]) == "--graph") return dump_graph(argv[2], argv[3]);
    if (argc < 3) {
        std::printf("usage: lift_dump <StreamingScriptWin10 folder> <out.tsv>\n"
                    "       lift_dump --graph <container.bin> <EditorMk2 checkout>\n");
        return 2;
    }
    std::vector<fs::path> files;
    std::error_code ec;
    for (const auto& f : fs::directory_iterator(argv[1], ec)) {
        if (f.path().extension() == ".bin") files.push_back(f.path());
    }
    std::sort(files.begin(), files.end());
    if (files.empty()) {
        std::printf("no .bin containers in %s\n", argv[1]);
        return 2;
    }
    std::FILE* out = nullptr;
    if (fopen_s(&out, argv[2], "wb") != 0 || out == nullptr) {
        std::printf("cannot write %s\n", argv[2]);
        return 2;
    }
    int lifted = 0, refused = 0;
    for (const fs::path& f : files) {
        std::ifstream in(f, std::ios::binary);
        std::vector<u8> bytes{std::istreambuf_iterator<char>(in), {}};
        const std::string asset = asset_key(f);
        echo::Result<es::ScriptModule> mod = es::ScriptModule::open(std::move(bytes), asset);
        if (!mod.ok()) {
            std::fprintf(out, "S\t%s\trefused\t%s\n", asset.c_str(),
                         mod.diagnostics().empty() ? "open" : mod.diagnostics()[0].code.c_str());
            ++refused;
            continue;
        }
        for (u64 n : mod.value().node_ids()) std::fprintf(out, "N\t%s\t%016llx\n", asset.c_str(), static_cast<unsigned long long>(n));
        for (const auto& [n, port] : mod.value().wired_ports())
            std::fprintf(out, "W\t%s\t%016llx\t%s\n", asset.c_str(), static_cast<unsigned long long>(n), port.c_str());
        std::vector<std::pair<u64, std::string>> classes(mod.value().node_classes().begin(), mod.value().node_classes().end());
        std::sort(classes.begin(), classes.end());
        for (const auto& [n, c] : classes)
            std::fprintf(out, "C\t%s\t%016llx\t%s\n", asset.c_str(), static_cast<unsigned long long>(n), c.c_str());
        es::LiftFacts facts;
        const echo::Result<es::LiftStats> st = es::lift_next_node(mod.value(), facts);
        if (!st.ok()) {
            std::fprintf(out, "S\t%s\trefused\t%s\n", asset.c_str(),
                         st.diagnostics().empty() ? "lift" : st.diagnostics()[0].code.c_str());
            ++refused;
            continue;
        }
        const es::LiftStats& s = st.value();
        std::fprintf(out, "S\t%s\tok\t%u\t%u\t%u\t%u\t%u\t%u\n", asset.c_str(), s.instructions, s.paths, s.table_entries,
                     s.default_exits, s.open_paths, s.entries_from_32bit_compare);
        for (const es::LiftedExitEntry& e : facts.exit_table)
            std::fprintf(out, "E\t%s\t%016llx\t%016llx\t%016llx\n", asset.c_str(), static_cast<unsigned long long>(e.from),
                         static_cast<unsigned long long>(e.pin_key), static_cast<unsigned long long>(e.to));
        for (const es::LiftedDefaultExit& d : facts.default_exits)
            std::fprintf(out, "D\t%s\t%016llx\t%016llx\n", asset.c_str(), static_cast<unsigned long long>(d.from),
                         static_cast<unsigned long long>(d.to));
        ++lifted;
    }
    std::fclose(out);
    std::printf("lift_dump: %zu containers, %d lifted, %d refused\n", files.size(), lifted, refused);
    return refused == 0 ? 0 : 1;
}
