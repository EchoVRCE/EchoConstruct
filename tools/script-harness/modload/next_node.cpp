// mod_load --next-node <corpus> <home_pairs.tsv> <out.tsv> [--mutate wrong-pin]
// (SCRIPTING_V3 X1a). For every stock script in the corpus: lift next_node, generate the table-lookup
// replacement, redirect its references, and run the oracle: the stock next_node and the generated one,
// both executed on the CPU from the mapped patched image, over every (node, pin) the script knows, plus
// out-of-table sentinels. Then the host check: the patched module's verdict must equal the stock one's.
// The mutant flips one pin bit of the first row of every table and must show disagreements.
#include "harness.hpp"
#include "mapped_image.hpp"

#include <echo/scripting/host_check.hpp>
#include <echo/scripting/lift.hpp>
#include <echo/scripting/nextnode_patch.hpp>
#include <echo/scripting/pe_section_writer.hpp>
#include <echo/scripting/script_module.hpp>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <string>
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

struct Oracle {
    u64 probes{};
    u64 disagreements{};
    std::string first;
};

Oracle run_oracle(const es::NextNodePatch& patch, const es::LiftFacts& facts, const es::ScriptModule& module) {
    std::set<u64> nodes{0, ~u64{0}}, pins{0, ~u64{0}};
    for (const auto& e : facts.exit_table) {
        nodes.insert(e.from);
        nodes.insert(e.to);
        pins.insert(e.pin_key);
    }
    for (u64 id : module.node_ids()) nodes.insert(id);

    Oracle o;
    const MappedImage mapped(patch.image);
    const auto stock = mapped.at(patch.stock_rva);
    const auto generated = mapped.at(patch.generated_rva);
    if (!stock || !generated) {
        o.disagreements = 1;
        o.first = "the patched image could not be mapped";
        return o;
    }
    for (u64 n : nodes) {
        for (u64 p : pins) {
            ++o.probes;
            const long long want = stock(static_cast<long long>(n), p);
            const long long got = generated(static_cast<long long>(n), p);
            if (want != got && o.disagreements++ == 0)
                o.first = "next_node(" + hex16(n) + ", " + hex16(p) + "): stock " + hex16(static_cast<u64>(want)) +
                          ", generated " + hex16(static_cast<u64>(got));
        }
    }
    return o;
}

std::string verdict(const echo::Status& st) {
    std::string text = st.ok() ? "pass" : "";
    for (const auto& d : st.diagnostics()) text += d.code + " " + d.message + "\n";
    return text;
}

fs::path write_dll(const fs::path& dir, const char* folder, const std::string& name, std::span<const u8> bytes) {
    const fs::path p = dir / folder / (name + ".dll");
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return p;
}

}  // namespace

int run_next_node(int argc, char** argv) {
    if (argc < 5) {
        std::printf("usage: mod_load --next-node <corpus> <home_pairs.tsv> <out.tsv> [--min-ready N] [--mutate wrong-pin]\n");
        return 2;
    }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const fs::path corpus = argv[2], pairs = argv[3], out_path = argv[4];
    bool mutate = false, clobber_r11 = false, drive_all = false;
    int drive_sample = -1;
    u32 min_ready = 0;
    for (int i = 5; i + 1 < argc; i += 2) {
        if (std::strcmp(argv[i], "--mutate") == 0 && std::strcmp(argv[i + 1], "wrong-pin") == 0) mutate = true;
        else if (std::strcmp(argv[i], "--mutate") == 0 && std::strcmp(argv[i + 1], "clobber-r11") == 0) clobber_r11 = true;
        else if (std::strcmp(argv[i], "--min-ready") == 0) min_ready = static_cast<u32>(std::strtoul(argv[i + 1], nullptr, 10));
        else if (std::strcmp(argv[i], "--drive-sample") == 0 && std::strcmp(argv[i + 1], "all") == 0) drive_all = true, drive_sample = 0;
        else if (std::strcmp(argv[i], "--drive-sample") == 0) drive_sample = std::atoi(argv[i + 1]);
    }
    const fs::path work = out_path.parent_path();

    std::set<u64> arena;
    {
        std::ifstream in(pairs);
        for (std::string line; std::getline(in, line);) {
            std::istringstream row(line);
            std::string level, kind, host, asset;
            u64 v = 0;
            if (std::getline(row, level, '\t') && level == "mpl_arena_a" && std::getline(row, kind, '\t') &&
                std::getline(row, host, '\t') && std::getline(row, asset, '\t') &&
                std::from_chars(asset.data(), asset.data() + asset.size(), v, 16).ec == std::errc{})
                arena.insert(v);
        }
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
    if (files.empty()) {
        std::printf("NEXT-NODE.FAIL no scripts under %s\n", (corpus / "StreamingScriptWin10").string().c_str());
        return 1;
    }

    fs::create_directories(work);
    std::ofstream out(out_path, std::ios::binary);
    out << "# generated by: mod_load --next-node (SCRIPTING_V3 X1a)\n"
           "asset\tentries\tprobes\tdisagreements\tbinding_sites\tcall_sites\thost\treason\n";

    u32 agreed = 0, host_ok = 0, arena_seen = 0, arena_ok = 0, binding_total = 0, call_total = 0;
    u64 probes = 0, disagreements = 0;
    std::map<u64, std::string> refused;
    struct Drivable {
        u64 asset;
        fs::path stock, patched;
        bool arena;
    };
    std::vector<Drivable> drivable;
    std::map<u64, std::string> values_only;   // next_node inlined at every use: nothing to redirect
    for (const auto& [asset, path] : files) {
        const std::string name = hex16(asset);
        const bool in_arena = arena.count(asset) != 0;
        arena_seen += in_arena;
        std::ifstream in(path, std::ios::binary);
        std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const auto fail = [&](std::string why) {
            out << name << "\t\t\t\t\t\t\t" << why << '\n';
            refused[asset] = std::move(why);
        };
        auto module = es::ScriptModule::open(std::move(bytes), name);
        if (!module.ok()) { fail("container: " + first_diag(module.diagnostics())); continue; }
        es::LiftFacts facts;
        auto lifted = es::lift_next_node(module.value(), facts);
        if (!lifted.ok()) { fail("lift: " + first_diag(lifted.diagnostics())); continue; }
        if (lifted.value().open_paths || !facts.default_exits.empty()) {
            fail("lift: " + std::to_string(lifted.value().open_paths) + " open paths and " +
                 std::to_string(facts.default_exits.size()) + " pin-otherwise exits, which a (node, pin) table cannot carry");
            continue;
        }
        if (mutate && !facts.exit_table.empty()) facts.exit_table.front().pin_key ^= 1;

        auto patch = es::patch_next_node(module.value(), facts.exit_table);
        if (!patch.ok()) {
            const std::string why = first_diag(patch.diagnostics());
            if (why.rfind("SCR.NEXTNODE.NO_REFERENCE", 0) == 0) {
                out << name << "\t\t\t\t\t\t\tvalues only: " << why << '\n';
                values_only[asset] = why;
            } else {
                fail("patch: " + why);
            }
            continue;
        }
        if (echo::Status v = es::verify_next_node_patch(module.value().dll(), patch.value()); !v.ok()) {
            fail("verify: " + first_diag(v.diagnostics()));
            continue;
        }
        if (clobber_r11) {   // the first X1a lookup's bug: r11 used without being saved
            std::vector<u8>& img = patch.value().image;
            const auto secs = es::pe_sections(img);
            for (const auto [at, opcode] : {std::pair{6u, u8{0x53}}, std::pair{82u, u8{0x5B}}}) {
                const auto off = secs ? es::pe_rva_to_offset(*secs, patch.value().generated_rva + at) : std::nullopt;
                if (!off || img[*off] != 0x41 || img[*off + 1] != opcode) {
                    std::printf("NEXT-NODE mutant site moved: no push/pop r11 at generated+%u in %s\n", at, name.c_str());
                    return 2;
                }
                img[*off] = 0x66;   // 66 90: two-byte nop
                img[*off + 1] = 0x90;
            }
        }
        binding_total += static_cast<u32>(patch.value().binding_sites.size());
        call_total += static_cast<u32>(patch.value().call_sites.size());
        const Oracle o = run_oracle(patch.value(), facts, module.value());
        probes += o.probes;
        disagreements += o.disagreements;
        const auto row = [&](const char* host, const std::string& why) {
            out << name << '\t' << patch.value().entries << '\t' << o.probes << '\t' << o.disagreements << '\t'
                << patch.value().binding_sites.size() << '\t' << patch.value().call_sites.size() << '\t' << host << '\t'
                << why << '\n';
        };
        if (o.disagreements) {
            row("", "oracle: " + std::to_string(o.disagreements) + " disagreements, first " + o.first);
            refused[asset] = "oracle: " + std::to_string(o.disagreements) + " disagreements, first " + o.first;
            continue;
        }
        ++agreed;
        if (mutate) continue;

        // Same file name in two folders, so the two verdicts compare as text. With no class list the
        // verdict names every registry lookup the module makes; replacing next_node must change none.
        const auto stock_dll = write_dll(work, "stock", name, module.value().dll());
        const auto patched_dll = write_dll(work, "patched", name, patch.value().image);
        const std::string stock_verdict = verdict(es::script_host_check(stock_dll, {}));
        const std::string patched_verdict = verdict(es::script_host_check(patched_dll, {}));
        if (stock_verdict != patched_verdict) {
            row("differs", "host: stock " + stock_verdict + " | patched " + patched_verdict);
            refused[asset] = "host check differs from the stock module's: " + patched_verdict;
            continue;
        }
        row("same", "");
        ++host_ok;
        arena_ok += in_arena;
        drivable.push_back({asset, stock_dll, patched_dll, in_arena});
    }

    // The host check only reads the module; driving it proves the redirected calls run. Unedited, the
    // patched module must print exactly the stock module's trace.
    u32 drive_failed = 0;
    if (drive_sample >= 0 && !mutate) {
        std::vector<const Drivable*> sample, others;
        for (const Drivable& d : drivable) (d.arena || drive_all ? sample : others).push_back(&d);
        std::shuffle(others.begin(), others.end(), std::mt19937(1016));   // fixed seed: the same sample every run
        others.resize(std::min<std::size_t>(others.size(), static_cast<std::size_t>(drive_sample)));
        sample.insert(sample.end(), others.begin(), others.end());
        u32 same = 0, arena_same = 0, arena_driven = 0, stock_unfinished = 0;
        for (const Drivable* d : sample) {
            const auto drive = [&](const fs::path& dll, const char* side) {
                const fs::path log = work / ("drive_" + std::string(side) + "_" + hex16(d->asset) + ".txt");
                const auto code = run_self({L"--drive", dll.wstring(), L"2"}, log, 20000);
                return std::pair{code, read_drive_log(log)};
            };
            const auto [stock_code, stock_log] = drive(d->stock, "stock");
            if (!stock_code || stock_log.verdict.empty()) { ++stock_unfinished; continue; }
            arena_driven += d->arena;
            const auto [patched_code, patched_log] = drive(d->patched, "patched");
            std::string why;
            if (!patched_code || patched_log.verdict.empty())
                why = "the patched module did not finish (exit " + (patched_code ? std::to_string(*patched_code) : "timeout") + ")";
            else if (*patched_code != *stock_code)
                why = "exit " + std::to_string(*patched_code) + ", stock " + std::to_string(*stock_code);
            else if (patched_log.behaviour != stock_log.behaviour)
                why = "trace differs from stock's (" + std::to_string(patched_log.behaviour.size()) + " lines, stock " +
                      std::to_string(stock_log.behaviour.size()) + ")";
            if (!why.empty()) {
                std::printf("NEXT-NODE.FAIL drive %s: %s\n", hex16(d->asset).c_str(), why.c_str());
                ++drive_failed;
                continue;
            }
            ++same;
            arena_same += d->arena;
        }
        std::printf("NEXT-NODE drive: %u of %zu driven patched modules trace exactly as stock (arena %u of %u); "
                    "%u stock modules did not finish and are not compared\n",
                    same, sample.size() - stock_unfinished, arena_same, arena_driven, stock_unfinished);
    }

    const u32 total = static_cast<u32>(files.size());
    std::printf("NEXT-NODE corpus: %u scripts; oracle agrees on %u of %u (%llu probes, %llu disagreements); "
                "references redirected: %u binding lea, %u direct call/jmp\n",
                total, agreed, total, static_cast<unsigned long long>(probes),
                static_cast<unsigned long long>(disagreements), binding_total, call_total);
    if (mutate) {
        if (disagreements == 0) {
            std::printf("NEXT-NODE planted wrong pin was NOT caught\n");
            return 0;
        }
        std::printf("NEXT-NODE.FAIL planted wrong pin: %llu oracle disagreements over %u scripts\n",
                    static_cast<unsigned long long>(disagreements), total - agreed);
        return 1;
    }
    std::printf("NEXT-NODE host check: %u of %u patched modules give the stock module's verdict\n", host_ok, agreed);
    std::printf("NEXT-NODE rewire-ready (oracle and host agree): %u of %u; mpl_arena_a %u of %u\n", host_ok, total,
                arena_ok, arena_seen);
    for (const auto& [asset, why] : values_only)
        std::printf("NEXT-NODE   values only %s: %s\n", hex16(asset).c_str(), why.c_str());
    for (const auto& [asset, why] : refused) std::printf("NEXT-NODE   %s: %s\n", hex16(asset).c_str(), why.c_str());
    if (!refused.empty()) {
        std::printf("NEXT-NODE.FAIL %zu script(s) named above\n", refused.size());
        return 1;
    }
    if (drive_failed) {
        std::printf("NEXT-NODE.FAIL drive: %u patched module(s) named above do not run as stock\n", drive_failed);
        return 1;
    }
    if (host_ok < min_ready) {
        std::printf("NEXT-NODE.FAIL rewire-ready %u is below the ratchet %u\n", host_ok, min_ready);
        return 1;
    }
    std::printf("NEXT-NODE PASS\n");
    return 0;
}
