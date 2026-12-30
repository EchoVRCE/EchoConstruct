// mod_load --const-sites <corpus> <recon> <catalog> <home_pairs.tsv> <out.tsv> [--mutate in-place|off-by-one]
// (SCRIPTING_V3 S4). Locates the site of every lifted constant over the shipped corpus, measures the
// header room each stock DLL has for one more section, and patches the TELEPORTNODE /
// TRANSFORMSETPOSITIONNODE positions of mpl_arena_a's scripts through the overlay. The mutants plant a
// writer that edits the pooled value in place, or redirects a disp32 one byte off, and must be caught.
#include "harness.hpp"

#include <echo/scripting/const_overlay.hpp>
#include <echo/scripting/host_check.hpp>
#include <echo/scripting/pe_section_writer.hpp>
#include <echo/scripting/script_rekey.hpp>
#include <echo/scripting/script_const_export.hpp>
#include <echo/scripting/script_points.hpp>
#include <scr/json.hpp>

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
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

struct Script {
    u64                      asset{};
    es::LiftFacts            facts;
    std::vector<std::string> classes;   // dst_cls per constant
};

// The lift names a shipped script's graph by its 16-digit asset hash; a few graphs carry a script name instead.
std::optional<u64> asset_of(const fs::path& file) {
    const std::string stem = file.stem().string();
    u64 v = 0;
    const auto [end, ec] = std::from_chars(stem.data(), stem.data() + stem.size(), v, 16);
    if (stem.size() != 16 || ec != std::errc{} || end != stem.data() + stem.size()) return std::nullopt;
    return v;
}

std::optional<Script> load_script(const fs::path& file, u64 asset, std::string& why) {
    std::ifstream in(file, std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    scr::Json j;
    if (!j.parse(std::move(text), why)) return std::nullopt;
    Script s;
    s.asset = asset;
    s.facts.asset = file.stem().string();
    const auto str = [&](u32 e, std::string_view k) {
        const u32 v = j.find(e, k);
        return v == scr::Json::kNone || j.type(v) != scr::JType::String ? std::string{} : std::string(j.as_string(v));
    };
    const u32 arr = j.find(j.root(), "constants");
    if (arr == scr::Json::kNone || j.type(arr) != scr::JType::Array) return s;
    for (u32 i = 0; i < j.size(arr); ++i) {
        const u32 e = j.at(arr, i);
        es::LiftedConstant c;
        c.dst_node = str(e, "dst_node");
        c.dst_port = str(e, "dst_port");
        c.is_rdata = str(e, "kind") == "rdata";
        bool ok = false, ok_addr = false;
        c.bits = j.as_u64(j.find(e, c.is_rdata ? "rdata" : "value"), ok);
        c.store_rva = static_cast<u32>(j.as_u64(j.find(e, "addr"), ok_addr));
        if (!ok || !ok_addr) {
            why = "a constant without a payload or an addr";
            return std::nullopt;
        }
        s.facts.constants.push_back(std::move(c));
        s.classes.push_back(str(e, "dst_cls"));
    }
    return s;
}

bool is_position(const std::string& cls, const std::string& port) {
    const std::string base = port.substr(0, port.find('.'));
    return (cls == "TELEPORTNODE" && base == "targetpos") || (cls == "TRANSFORMSETPOSITIONNODE" && base == "position");
}

std::string hex(u64 v) {
    char b[17];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v));
    return b;
}

void print_diags(const char* tag, std::span<const echo::Diagnostic> d) {
    for (const auto& x : d) std::printf("CONST-SITES.FAIL %s %s %s: %s\n", tag, x.code.c_str(), x.subject.c_str(), x.message.c_str());
}

float as_float(u32 bits) { return std::bit_cast<float>(bits); }

// Every editable position constant of `s`, moved by +1.0 (float lanes) in a copy of the DLL.
std::vector<es::ConstEdit> position_edits(const Script& s, std::span<const u8> dll) {
    std::vector<es::ConstEdit> edits;
    const auto sections = es::pe_sections(dll);
    if (!sections) return edits;
    for (std::size_t i = 0; i < s.facts.constants.size(); ++i) {
        const es::LiftedConstant& c = s.facts.constants[i];
        if (!is_position(s.classes[i], c.dst_port) || !c.site || c.site->width != 4) continue;
        u32 old_bits = 0;
        if (c.site->kind == es::ConstSiteKind::Imm) {
            std::memcpy(&old_bits, dll.data() + c.site->file_offset, 4);
        } else if (c.site->kind == es::ConstSiteKind::Rdata) {
            const auto first = es::pe_rva_to_offset(*sections, c.site->target_rva + c.site->lane);
            const auto last = es::pe_rva_to_offset(*sections, c.site->target_rva + c.site->lane + 3);
            if (!first || !last || *last != *first + 3) continue;
            std::memcpy(&old_bits, dll.data() + *first, 4);
        } else {
            continue;
        }
        edits.push_back({s.asset, c.dst_node, c.dst_port, std::bit_cast<u32>(as_float(old_bits) + 1.0f)});
    }
    return edits;
}

}  // namespace

int run_const_sites(int argc, char** argv) {
    if (argc < 7) {
        std::printf("usage: mod_load --const-sites <corpus> <recon> <catalog> <home_pairs.tsv> <out.tsv> [--mutate in-place|off-by-one]\n");
        return 2;
    }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const fs::path corpus = argv[2], recon = argv[3], catalog = argv[4], pairs = argv[5], out_path = argv[6];
    const fs::path graphs = recon / "script_data_edges" / "graphs";
    const std::string mutate = argc >= 9 && std::strcmp(argv[7], "--mutate") == 0 ? argv[8] : "";

    std::set<u64> arena;
    {
        std::ifstream in(pairs);
        for (std::string line; std::getline(in, line);) {
            std::istringstream row(line);
            std::string level, kind, host, asset;
            if (std::getline(row, level, '\t') && level == "mpl_arena_a" && std::getline(row, kind, '\t') &&
                std::getline(row, host, '\t') && std::getline(row, asset, '\t'))
                arena.insert(std::stoull(asset, nullptr, 16));
        }
    }
    if (arena.empty()) {
        std::printf("CONST-SITES.FAIL no mpl_arena_a scripts in %s\n", pairs.string().c_str());
        return 1;
    }

    std::vector<std::pair<fs::path, u64>> files;
    u32 named_graphs = 0;
    for (const auto& e : fs::directory_iterator(graphs)) {
        if (e.path().extension() != ".json") continue;
        if (const auto asset = asset_of(e.path())) files.emplace_back(e.path(), *asset);
        else ++named_graphs;
    }
    std::sort(files.begin(), files.end());

    fs::create_directories(out_path.parent_path());
    std::ofstream out(out_path, std::ios::binary);
    out << "# generated by: mod_load --const-sites (SCRIPTING_V3 S4)\n"
           "asset\tconstants\timm\trdata\trdata_shared\tsite_form\theader_room\n";

    es::ConstSiteCensus all, pos;
    u32 scripts = 0, no_dll = 0, no_room = 0, min_room = ~0u, max_room = 0, sampled = 0, sampled_ok = 0;
    u32 patched_scripts = 0, patched_edits = 0, failures = 0, host_differential = 0;
    std::set<u64> editable_scripts;
    std::map<std::string, u32> refusal_kinds;
    for (const auto& [file, asset] : files) {
        std::string why;
        std::optional<Script> s = load_script(file, asset, why);
        if (!s) {
            std::printf("CONST-SITES.FAIL %s: %s\n", file.filename().string().c_str(), why.c_str());
            ++failures;
            continue;
        }
        auto dll = es::stock_script_dll(corpus, s->asset);
        if (!dll.ok() || !dll.value()) {
            ++no_dll;
            continue;
        }
        const std::vector<u8>& image = *dll.value();
        ++scripts;
        const es::ConstSiteCensus c = es::locate_const_sites(image, s->facts);
        const u32 room = es::pe_header_room(image).value_or(0);
        min_room = std::min(min_room, room);
        max_room = std::max(max_room, room);
        if (room < 40) ++no_room;
        all.constants += c.constants; all.imm += c.imm; all.rdata += c.rdata;
        all.rdata_shared += c.rdata_shared; all.site_form += c.site_form;
        out << hex(s->asset) << '\t' << c.constants << '\t' << c.imm << '\t' << c.rdata << '\t' << c.rdata_shared
            << '\t' << c.site_form << '\t' << room << '\n';
        for (const es::LiftedConstant& k : s->facts.constants)
            if (k.site && k.site->kind == es::ConstSiteKind::Unresolved)
                ++refusal_kinds[k.site->why_not.substr(k.site->why_not.find(": ") + 2)];
        // An immediate is rewritten in place; a pooled value needs the new section.
        if (std::any_of(s->facts.constants.begin(), s->facts.constants.end(), [&](const auto& k) {
                return k.site && k.site->width >= 1 && k.site->width <= 8 &&
                       (k.site->kind == es::ConstSiteKind::Imm || (k.site->kind == es::ConstSiteKind::Rdata && room >= 40));
            }))
            editable_scripts.insert(s->asset);

        if (c.constants != 0 && sampled < 10) {
            ++sampled;
            const bool every = std::all_of(s->facts.constants.begin(), s->facts.constants.end(), [](const auto& k) {
                return k.site && (k.site->kind != es::ConstSiteKind::Unresolved || !k.site->why_not.empty());
            });
            if (every) ++sampled_ok;
        }
        if (!arena.count(s->asset)) continue;
        for (std::size_t i = 0; i < s->facts.constants.size(); ++i) {
            const es::LiftedConstant& k = s->facts.constants[i];
            if (!is_position(s->classes[i], k.dst_port)) continue;
            ++pos.constants;
            if (k.site->kind == es::ConstSiteKind::Imm) ++pos.imm;
            else if (k.site->kind == es::ConstSiteKind::Unresolved) ++pos.site_form;
            else { ++pos.rdata; if (k.site->rdata_refs > 1) ++pos.rdata_shared; }
        }
        const std::vector<es::ConstEdit> edits = position_edits(*s, image);
        if (edits.empty()) continue;

        if (!mutate.empty()) {
            auto plan = es::plan_const_edits(image, s->facts, edits);
            const auto shared = !plan.ok() ? plan.value().sites.end()
                : std::find_if(plan.value().sites.begin(), plan.value().sites.end(), [](const es::ConstPatchSite& p) {
                      return p.site.kind == es::ConstSiteKind::Rdata && p.site.rdata_refs > 1;
                  });
            if (!plan.ok() || shared == plan.value().sites.end()) continue;
            auto w = es::SectionWriter::open(image);
            const auto sections = es::pe_sections(image);
            if (mutate == "in-place") {
                const u32 pooled = *es::pe_rva_to_offset(*sections, shared->site.target_rva);
                (void)w.value().write_in_place(pooled, shared->bytes);
            } else {
                const auto sec = w.value().add_section(".echov", false).value();
                const u32 rva = w.value().append(sec, shared->bytes, 16);
                (void)w.value().redirect_disp32(shared->site.file_offset + 1, shared->site.insn_end_rva, rva);
            }
            auto planted = w.value().finish();
            const echo::Status v = es::verify_const_patch(image, planted.value(), plan.value());
            if (v.ok()) {
                std::printf("CONST-SITES planted %s writer on %s was NOT caught\n", mutate.c_str(), hex(s->asset).c_str());
                return 0;
            }
            print_diags("planted", v.diagnostics());
            return 1;
        }

        auto patched = es::apply_const_edits(image, s->facts, edits);
        if (!patched.ok()) {
            print_diags(hex(s->asset).c_str(), patched.diagnostics());
            ++failures;
            continue;
        }
        // Same file name in two folders, so the checker's verdicts on the two modules compare as text.
        const auto write_dll = [&](const char* folder, std::span<const u8> bytes) {
            const fs::path p = out_path.parent_path() / folder / (hex(s->asset) + ".dll");
            fs::create_directories(p.parent_path());
            std::ofstream(p, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
            return p;
        };
        const fs::path dll_out = write_dll("patched", patched.value());
        // The classes the module registers, as the chain gate host-checks a generated module with; the lift's
        // edge tables name only the nodes that carry an edge or a constant.
        LiftedScript lifted;
        std::string lift_why;
        if (!lift_for_chain(corpus, recon, catalog, out_path.parent_path() / "lift", s->asset, 0, lifted, lift_why)) {
            // With no class list the checker's verdict names every lookup the module makes; a data-only
            // overlay must leave that verdict exactly as the stock module's.
            const auto verdict = [](const echo::Status& st) {
                std::string text = st.ok() ? "pass" : "";
                for (const auto& d : st.diagnostics()) text += d.code + " " + d.message + "\n";
                return text;
            };
            const std::string stock_verdict = verdict(es::script_host_check(write_dll("stock", image), {}));
            const std::string patched_verdict = verdict(es::script_host_check(dll_out, {}));
            if (stock_verdict != patched_verdict) {
                std::printf("CONST-SITES.FAIL %s: the host check differs from the stock module's (the script does not lift: %s)\n"
                            "  stock:   %s  patched: %s",
                            hex(s->asset).c_str(), lift_why.c_str(), stock_verdict.c_str(), patched_verdict.c_str());
                ++failures;
                continue;
            }
            ++host_differential;
            ++patched_scripts;
            patched_edits += static_cast<u32>(edits.size());
            continue;
        }
        if (const echo::Status host = es::script_host_check(dll_out, lifted.types); !host.ok()) {
            print_diags(hex(s->asset).c_str(), host.diagnostics());
            ++failures;
            continue;
        }
        ++patched_scripts;
        patched_edits += static_cast<u32>(edits.size());
    }
    if (!mutate.empty()) {
        std::printf("CONST-SITES no shared rdata position site to plant the %s writer on\n", mutate.c_str());
        return 0;
    }

    const auto pct = [](u32 n, u32 d) { return d == 0 ? 0.0 : 100.0 * n / d; };
    std::printf("CONST-SITES corpus: %u scripts (%u without a stock DLL, %u graphs named rather than hashed skipped), %u constants: imm %u, rdata %u (shared %u = %.1f%% of rdata), SITE_FORM %u (%.1f%%)\n",
                scripts, no_dll, named_graphs, all.constants, all.imm, all.rdata, all.rdata_shared,
                pct(all.rdata_shared, all.rdata), all.site_form, pct(all.site_form, all.constants));
    for (const auto& [why, n] : refusal_kinds) std::printf("CONST-SITES   SITE_FORM %u: %s\n", n, why.c_str());
    std::printf("CONST-SITES header room: %u of %u DLLs lack 40 bytes for a section header (NO_SECTION_ROOM %.1f%%); room min %u max %u\n",
                no_room, scripts, pct(no_room, scripts), min_room, max_room);
    std::printf("CONST-SITES editable: %u of %u scripts have at least one constant with a located site and section room\n",
                static_cast<u32>(editable_scripts.size()), scripts);
    std::printf("CONST-SITES mpl_arena_a positions: %u constants: imm %u, rdata %u (SHARED %u = %.1f%%), SITE_FORM %u (%.1f%%)\n",
                pos.constants, pos.imm, pos.rdata, pos.rdata_shared, pct(pos.rdata_shared, pos.rdata), pos.site_form,
                pct(pos.site_form, pos.constants));
    std::printf("CONST-SITES ladder 3 sample: %u of %u scripts have a site or a named refusal for every constant\n", sampled_ok, sampled);
    std::printf("CONST-SITES patched %u mpl_arena_a scripts (%u position edits): diff, other-users and host checks passed (%u of them do not lift and matched the stock module's verdict)\n",
                patched_scripts, patched_edits, host_differential);
    if (failures != 0 || sampled_ok != sampled || patched_scripts == 0) {
        std::printf("CONST-SITES.FAIL %u failure(s)\n", failures);
        return 1;
    }
    std::printf("CONST-SITES PASS\n");
    return 0;
}

// S4P: one shared pooled constant edited the way the project stores it, then applied by the export path.
// The export must read the new value at that use, leave the pooled block every other use reads unchanged,
// and pass verify_const_patch.
//   mod_load --const-store <corpus> <recon> [--mutate skip-apply]
int run_const_store(int argc, char** argv) {
    if (argc < 4) {
        std::printf("usage: mod_load --const-store <corpus> <recon> [--mutate skip-apply]\n");
        return 2;
    }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const fs::path corpus = argv[2];
    const fs::path graphs = fs::path(argv[3]) / "script_data_edges" / "graphs";
    const bool skip_apply = argc >= 6 && std::strcmp(argv[4], "--mutate") == 0 && std::strcmp(argv[5], "skip-apply") == 0;

    std::vector<std::pair<fs::path, u64>> files;
    for (const auto& e : fs::directory_iterator(graphs)) {
        if (e.path().extension() != ".json") continue;
        if (const auto asset = asset_of(e.path())) files.emplace_back(e.path(), *asset);
    }
    std::sort(files.begin(), files.end());

    for (const auto& [file, asset] : files) {
        std::string why;
        std::optional<Script> s = load_script(file, asset, why);
        if (!s) continue;
        auto dll = es::stock_script_dll(corpus, s->asset);
        if (!dll.ok() || !dll.value()) continue;
        const std::vector<u8>& stock = *dll.value();
        if (es::pe_header_room(stock).value_or(0) < 40) continue;
        es::locate_const_sites(stock, s->facts);
        const auto sections = es::pe_sections(stock);
        if (!sections) continue;
        for (const es::LiftedConstant& k : s->facts.constants) {
            if (!k.site || k.site->kind != es::ConstSiteKind::Rdata || k.site->rdata_refs < 2 || k.site->width != 4) continue;
            const es::ConstSite& site = *k.site;
            const auto at = es::pe_rva_to_offset(*sections, site.target_rva + site.lane);
            const auto at_end = es::pe_rva_to_offset(*sections, site.target_rva + site.lane + 3);
            if (!at || !at_end || *at_end != *at + 3) continue;
            u32 old_bits = 0;
            std::memcpy(&old_bits, stock.data() + *at, 4);
            const u32 new_bits = std::bit_cast<u32>(as_float(old_bits) + 1.0f);
            echo::Result<echo::model::ScriptConstEdit> edit = es::script_const_edit(s->facts, s->asset, k.dst_node, k.dst_port, new_bits);
            if (!edit.ok()) continue;

            const std::string use = hex(s->asset) + " " + k.dst_node + "." + k.dst_port;
            std::vector<es::ShippedScript> shipped;
            const u64 running[] = {s->asset};
            const echo::Status applied = es::apply_script_const_edits(
                std::span<const echo::model::ScriptConstEdit>(&edit.value(), 1), running, corpus, "s4p_store", shipped,
                skip_apply ? es::ConstExportMutant::SkipApply : es::ConstExportMutant::None);
            if (!applied.ok()) {
                print_diags("CONST-STORE.FAIL", applied.diagnostics());
                return 1;
            }
            // With nothing shipped the rows still run the stock DLL, so that is what the export holds.
            const bool one_copy = shipped.size() == 1 && shipped[0].source_asset == s->asset && shipped[0].asset != s->asset;
            const std::vector<u8>& exported = shipped.empty() ? stock : shipped[0].dll;
            u32 read_bits = 0;
            bool pool_kept = false;
            const auto out_sections = es::pe_sections(exported);
            if (out_sections && site.file_offset + 4 <= exported.size()) {
                echo::i32 disp = 0;
                std::memcpy(&disp, exported.data() + site.file_offset, 4);
                const u32 target = static_cast<u32>(static_cast<echo::i64>(site.insn_end_rva) + disp);
                const auto value_at = es::pe_rva_to_offset(*out_sections, target + site.lane);
                if (value_at && *value_at + 4 <= exported.size()) std::memcpy(&read_bits, exported.data() + *value_at, 4);
                const auto pool_out = es::pe_rva_to_offset(*out_sections, site.target_rva);
                const auto pool_in = es::pe_rva_to_offset(*sections, site.target_rva);
                pool_kept = pool_out && pool_in && *pool_out + site.load_width <= exported.size() &&
                            std::memcmp(exported.data() + *pool_out, stock.data() + *pool_in, site.load_width) == 0;
            }
            const es::ConstEdit wanted{s->asset, k.dst_node, k.dst_port, new_bits};
            auto plan = es::plan_const_edits(stock, s->facts, std::span<const es::ConstEdit>(&wanted, 1));
            const bool verified = plan.ok() && es::verify_const_patch(stock, exported, plan.value()).ok();
            std::printf("CONST-STORE %s: stock %08x new %08x export reads %08x, pooled block %s, %zu shipped\n", use.c_str(),
                        old_bits, new_bits, read_bits, pool_kept ? "unchanged" : "CHANGED", shipped.size());
            if (one_copy && read_bits == new_bits && pool_kept && verified) {
                std::printf("CONST-STORE.OK the export holds the new value at %s only\n", use.c_str());
                return 0;
            }
            std::printf("CONST-STORE.FAIL %s: copy %d, new value read %d, pool kept %d, verified %d\n", use.c_str(),
                        one_copy, read_bits == new_bits, pool_kept, verified);
            return 1;
        }
    }
    std::printf("CONST-STORE.FAIL no script holds an editable shared pooled 4-byte constant\n");
    return 1;
}

namespace {

std::optional<u32> read_site_bits(std::span<const u8> image, const es::ConstSite& site) {
    const auto sections = es::pe_sections(image);
    if (!sections || site.file_offset + 4 > image.size()) return std::nullopt;
    u32 v = 0;
    if (site.kind == es::ConstSiteKind::Imm) {
        std::memcpy(&v, image.data() + site.file_offset, 4);
        return v;
    }
    echo::i32 disp = 0;
    std::memcpy(&disp, image.data() + site.file_offset, 4);
    const u32 target = static_cast<u32>(static_cast<echo::i64>(site.insn_end_rva) + disp);
    const auto at = es::pe_rva_to_offset(*sections, target + site.lane);
    if (!at || *at + 4 > image.size()) return std::nullopt;
    std::memcpy(&v, image.data() + *at, 4);
    return v;
}

}  // namespace

//   mod_load --point-drag <corpus> <recon> [--mutate every-lane]
int run_point_drag(int argc, char** argv) {
    if (argc < 4) {
        std::printf("usage: mod_load --point-drag <corpus> <recon> [--mutate every-lane]\n");
        return 2;
    }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const fs::path corpus = argv[2];
    const fs::path graphs = fs::path(argv[3]) / "script_data_edges" / "graphs";
    const bool every_lane = argc >= 6 && std::strcmp(argv[4], "--mutate") == 0 && std::strcmp(argv[5], "every-lane") == 0;

    std::vector<std::pair<fs::path, u64>> files;
    for (const auto& e : fs::directory_iterator(graphs)) {
        if (e.path().extension() != ".json") continue;
        if (const auto asset = asset_of(e.path())) files.emplace_back(e.path(), *asset);
    }
    std::sort(files.begin(), files.end());

    std::size_t points_seen = 0, editable = 0;
    for (const auto& [file, asset] : files) {
        std::string why;
        std::optional<Script> s = load_script(file, asset, why);
        if (!s) continue;
        auto dll = es::stock_script_dll(corpus, s->asset);
        if (!dll.ok() || !dll.value()) continue;
        const std::vector<u8>& stock = *dll.value();
        if (es::pe_header_room(stock).value_or(0) < 40) continue;
        es::locate_const_sites(stock, s->facts);
        const std::vector<es::ScriptPoint> points = es::script_points(s->facts, stock);
        points_seen += points.size();
        for (const es::ScriptPoint& p : points) {
            if (!p.why_not.empty()) continue;
            ++editable;
            std::array<const es::ConstSite*, 3> sites{};
            for (int i = 0; i < 3; ++i)
                for (const es::LiftedConstant& k : s->facts.constants)
                    if (k.dst_node == p.node && k.dst_port == p.port + "." + "xyz"[i]) sites[i] = &*k.site;
            if (sites[0]->kind != es::ConstSiteKind::Rdata || sites[0]->rdata_refs < 2 || sites[0]->width != 4) continue;

            // The drag: one metre along x. Only the x lane may change in the export.
            const echo::Vec3 next{p.value.x + 1.0f, p.value.y, p.value.z};
            auto edits = es::script_point_edits(s->facts, s->asset, p, next,
                                                every_lane ? es::PointEditMutant::EveryLane : es::PointEditMutant::None);
            const std::string use = hex(s->asset) + " " + p.node + "." + p.port;
            if (!edits.ok()) {
                print_diags("POINTS.FAIL", edits.diagnostics());
                return 1;
            }
            std::vector<es::ShippedScript> shipped;
            const u64 running[] = {s->asset};
            const echo::Status applied = es::apply_script_const_edits(edits.value(), running, corpus, "s5b_points", shipped);
            if (!applied.ok()) {
                print_diags("POINTS.FAIL", applied.diagnostics());
                return 1;
            }
            if (shipped.size() != 1) {
                std::printf("POINTS.FAIL %s: %zu scripts shipped, expected one patched copy\n", use.c_str(), shipped.size());
                return 1;
            }
            const std::vector<u8>& exported = shipped[0].dll;
            std::array<u32, 3> read{};
            for (int i = 0; i < 3; ++i) read[i] = read_site_bits(exported, *sites[i]).value_or(~p.bits[i]);
            const auto in_sections = es::pe_sections(stock);
            const auto out_sections = es::pe_sections(exported);
            const auto pool_in = es::pe_rva_to_offset(*in_sections, sites[0]->target_rva);
            const auto pool_out = out_sections ? es::pe_rva_to_offset(*out_sections, sites[0]->target_rva) : std::nullopt;
            const bool pool_kept = pool_in && pool_out && *pool_out + sites[0]->load_width <= exported.size() &&
                                   std::memcmp(exported.data() + *pool_out, stock.data() + *pool_in, sites[0]->load_width) == 0;
            std::vector<es::ConstEdit> wanted;
            for (const echo::model::ScriptConstEdit& e : edits.value()) wanted.push_back({s->asset, e.node, e.port, e.new_bits});
            auto plan = es::plan_const_edits(stock, s->facts, wanted);
            const bool verified = plan.ok() && es::verify_const_patch(stock, exported, plan.value()).ok();
            const u32 new_x = std::bit_cast<u32>(next.x);
            std::printf("POINTS %s (%g %g %g): export reads x %08x (want %08x), y %08x (stock %08x), z %08x (stock %08x), "
                        "pooled block %s, %zu edit(s)\n",
                        use.c_str(), p.value.x, p.value.y, p.value.z, read[0], new_x, read[1], p.bits[1], read[2], p.bits[2],
                        pool_kept ? "unchanged" : "CHANGED", edits.value().size());
            const bool ok = read[0] == new_x && read[1] == p.bits[1] && read[2] == p.bits[2] && pool_kept && verified &&
                            edits.value().size() == 1;
            if (ok) {
                std::printf("POINTS.OK %zu points lifted (%zu editable) before the first shared one; the drag exports at %s.x only\n",
                            points_seen, editable, use.c_str());
                return 0;
            }
            std::printf("POINTS.FAIL %s: x %d, y kept %d, z kept %d, pool kept %d, verified %d\n", use.c_str(),
                        read[0] == new_x, read[1] == p.bits[1], read[2] == p.bits[2], pool_kept, verified);
            return 1;
        }
    }
    std::printf("POINTS.FAIL no script holds an editable point with a shared pooled x lane (%zu points, %zu editable)\n",
                points_seen, editable);
    return 1;
}
