// node_class_scan: the class each graph node runs, read from its execute_node_<hex> body (scan.hpp), for every
// StreamingScriptWin10 container in a folder, and checked against the classes the PDB's frame locals name.
//
//     node_class_scan <corpus>/StreamingScriptWin10 <out.tsv> [<DLL_BIND_TYPES.tsv>] [--mutant typehash-name]
//
// One row per node the scan classes, tab-separated, hex without 0x:
//     <asset> <node> <class> <route> <typehash or -> <frame-local class or ->
// `route` is execute (the body calls / jumps to CLASS::Execute) or global (it reads CLASS's engine fn).
// The frame-local column is ScriptModule::node_classes() for the same node id (the thread-entry instance
// 0x1_<hex> falls back to <hex>, whose class it runs; other high halves, 0xfffffffc_<hex> for one, are separate
// nodes and never share), so every row carries its own cross-check.
//
// Exit 0 when every node both sides class agrees, 1 on any disagreement or unreadable container, 2 on usage.
// --mutant typehash-name names each class through its typehash (the first DLL_BIND_TYPES class that binds it),
// as a symbol-free mapper must; on the stock corpus the alias families make it disagree, so it must exit 1.
#include "scan.hpp"

#include <echo/scripting/script_module.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace es = echo::script;
namespace nc = echo::nodeclass;
using echo::u32;
using echo::u64;
using echo::u8;

namespace {

// Containers are named 0x<hash>.bin, but a corpus with recovered names holds some as <NAME>.bin; both are keyed
// by the hash, so rows line up across corpus layouts and with lift_dump's.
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

std::map<std::string, u64> read_bind_types(const fs::path& p) {
    std::map<std::string, u64> out;
    std::ifstream in(p);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#' || line.rfind("class\t", 0) == 0) continue;
        const std::size_t t1 = line.find('\t');
        if (t1 == std::string::npos) continue;
        const std::size_t t2 = line.find('\t', t1 + 1);
        out[line.substr(0, t1)] = std::strtoull(line.substr(t1 + 1, t2 - t1 - 1).c_str(), nullptr, 16);
    }
    return out;
}

nc::ModuleView view_of(const es::ScriptModule& m) {
    nc::ModuleView v;
    for (const auto& [name, rva] : m.symbols()) {
        v.procs_at[rva].push_back(name);
        if (const auto digits = es::node_body_digits(name)) {
            v.nodes.emplace_back(std::strtoull(std::string(*digits).c_str(), nullptr, 16), rva);
            echo::Result<std::span<const u8>> body = m.function_body(name);
            if (body.ok()) v.code.emplace(rva, body.value());
        }
    }
    for (const auto& [name, rva] : m.data_symbols()) {
        const std::string c = nc::global_class(name);
        if (!c.empty()) v.globals.emplace(rva, c);
    }
    std::sort(v.nodes.begin(), v.nodes.end());
    return v;
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> args(argv + 1, argv + argc);
    nc::Mode mode = nc::Mode::Wrapper;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--mutant" && i + 1 < args.size() && args[i + 1] == "typehash-name") {
            mode = nc::Mode::TypehashName;
            args.erase(args.begin() + static_cast<std::ptrdiff_t>(i), args.begin() + static_cast<std::ptrdiff_t>(i) + 2);
            break;
        }
    }
    if (args.size() < 2) {
        std::printf("usage: node_class_scan <StreamingScriptWin10 folder> <out.tsv> [<DLL_BIND_TYPES.tsv>] [--mutant typehash-name]\n");
        return 2;
    }
    const std::map<std::string, u64> types = args.size() > 2 ? read_bind_types(args[2]) : std::map<std::string, u64>{};
    if (mode == nc::Mode::TypehashName && types.empty()) {
        std::printf("--mutant typehash-name needs DLL_BIND_TYPES.tsv\n");
        return 2;
    }
    std::vector<fs::path> files;
    std::error_code ec;
    for (const auto& f : fs::directory_iterator(args[0], ec)) {
        if (f.path().extension() == ".bin") files.push_back(f.path());
    }
    std::sort(files.begin(), files.end());
    if (files.empty()) {
        std::printf("NOT-RUN: no .bin containers in %s\n", args[0].c_str());
        return 2;
    }
    std::FILE* out = nullptr;
    if (fopen_s(&out, args[1].c_str(), "wb") != 0 || out == nullptr) {
        std::printf("cannot write %s\n", args[1].c_str());
        return 2;
    }
    std::fprintf(out, "asset\tnode\tclass\troute\ttypehash\tframe_local_class\n");
    u64 refused = 0, nodes = 0, classed = 0, framed = 0, both = 0, agree = 0, fills = 0, no_typehash = 0;
    std::map<std::pair<std::string, std::string>, u64> disagree;
    for (const fs::path& f : files) {
        std::ifstream in(f, std::ios::binary);
        std::vector<u8> bytes{std::istreambuf_iterator<char>(in), {}};
        const std::string asset = asset_key(f);
        echo::Result<es::ScriptModule> mod = es::ScriptModule::open(std::move(bytes), asset);
        if (!mod.ok()) {
            std::printf("REFUSED %s %s\n", asset.c_str(), mod.diagnostics().empty() ? "open" : mod.diagnostics()[0].code.c_str());
            ++refused;
            continue;
        }
        const es::ScriptModule& m = mod.value();
        const auto& frame = m.node_classes();
        const auto frame_of = [&frame](u64 n) {
            auto it = frame.find(n);
            if (it == frame.end() && (n >> 32) == 1) it = frame.find(n & 0xFFFFFFFFull);   // thread-entry instance
            return it;
        };
        const nc::ModuleView v = view_of(m);
        nodes += v.nodes.size();
        for (const auto& [n, rva] : v.nodes) framed += frame_of(n) != frame.end() ? 1 : 0;
        for (const nc::NodeClass& r : nc::scan(v, mode, types)) {
            ++classed;
            const auto fl = frame_of(r.node);
            const auto th = types.find(r.cls);
            if (th == types.end()) ++no_typehash;
            if (fl == frame.end()) {
                ++fills;
            } else {
                ++both;
                if (fl->second == r.cls) ++agree;
                else ++disagree[{fl->second, r.cls}];
            }
            char thx[24] = "-";
            if (th != types.end()) std::snprintf(thx, sizeof thx, "%016llx", static_cast<unsigned long long>(th->second));
            std::fprintf(out, "%s\t%016llx\t%s\t%s\t%s\t%s\n", asset.c_str(), static_cast<unsigned long long>(r.node),
                         r.cls.c_str(), r.route.c_str(), thx, fl == frame.end() ? "-" : fl->second.c_str());
        }
    }
    std::fclose(out);
    u64 dis = 0;
    for (const auto& [k, n] : disagree) dis += n;
    std::printf("node_class_scan: %zu containers, %llu refused; %llu node bodies, %llu classed by the scan, "
                "%llu by frame locals; both %llu: agree %llu, disagree %llu; scan-only %llu; no DLL_BIND_TYPES row %llu\n",
                files.size(), static_cast<unsigned long long>(refused), static_cast<unsigned long long>(nodes),
                static_cast<unsigned long long>(classed), static_cast<unsigned long long>(framed),
                static_cast<unsigned long long>(both), static_cast<unsigned long long>(agree),
                static_cast<unsigned long long>(dis), static_cast<unsigned long long>(fills),
                static_cast<unsigned long long>(no_typehash));
    std::vector<std::pair<u64, std::pair<std::string, std::string>>> top;
    for (const auto& [k, n] : disagree) top.emplace_back(n, k);
    std::sort(top.rbegin(), top.rend());
    for (std::size_t i = 0; i < top.size() && i < 20; ++i)
        std::printf("DISAGREE %llu frame-local %s, scan %s\n", static_cast<unsigned long long>(top[i].first),
                    top[i].second.first.c_str(), top[i].second.second.c_str());
    return (refused == 0 && dis == 0) ? 0 : 1;
}
