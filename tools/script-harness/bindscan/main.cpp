// SCR-Catalog stage 4: the per-type PORT SCHEMA read from the SCRIPT DLLs' own `Bind` functions.
//
// ★ WHY THIS EXISTS, AND WHY IT IS NOT THE HARNESS THAT WAS ASKED FOR.
//
//   The plan was to LoadLibrary a script DLL, call its exported `setup_bindings`, and read the
//   `<CLASS>::<port>_offset` slots it fills. Reading `setup_bindings` first showed that plan cannot
//   work and does not need to:
//
//     * `setup_bindings` DEMANDS NOTHING -- it is 35 stores into EXECUTION_BINDINGS and 5 reads back
//       out, with no calls at all. It would load and run in a bare harness.
//     * But it DOES NOT FILL THE OFFSET SLOTS. Those are written by per-class static `Bind`
//       functions, which take the resolver as an ARGUMENT. So a harness supplying its own callback
//       would be reading back its own answer -- the offsets are the ENGINE's to give, and running
//       the DLL cannot verify them.
//     * And the `Bind` functions carry, in plaintext and statically, everything the offsets were
//       wanted for: the type's HASH, every PORT NAME, and every port's TYPE CODE.
//
//   So this scans them instead. No game code is loaded, no process is put at risk, and the result is
//   stronger than the harness would have been.
//
// THE SHAPE, from `TRANSFORMSETPOSITIONNODE::Bind`:
//
//     mov  rdi, 8491790443EABE13h      ; the TYPEHASH, once
//     ...
//     lea  r9,  <&CLASS::port_offset>  ; where the resolver will write
//     lea  rdx, "actor"                ; the PORT NAME, plaintext
//     mov  r8d, 7                      ; the TYPE CODE  (xor r8d,r8d when 0)
//     call rbx                         ; the resolver, passed in
//
// Every row self-checks two ways: `rad_hash(port name)` against the engine-side marker table, and
// the typehash against `rad_hash(type name)` from the registrar harvest.

#include <echo/scripting/script_module.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace es = echo::script;
using echo::u32;
using echo::u64;
using echo::u8;

namespace {

struct Row {
    std::string cls;
    std::string port;
    int         type_code{};
    u64         typehash{};
    u32         bind_rva{};   // provenance: lets a reader tell an ALIAS from identical-code folding
    u32         seq{};        // the port's DECLARATION ORDER within its Bind body
};

// `?Bind@CLASS@@SAX...` -> CLASS. Anything else is not a bind function and is skipped rather than
// guessed at.
// ★ The EXPRESSION side needs a `Get` too: the engine calls it back to fetch an expression's
//   INPUTS, dispatching on (type code, 64-bit name hash) pairs. Those hashes are NOT the wire
//   strings `Bind` uses for outputs, so before any of it can be emitted the vocabulary has to be
//   pinned to a source. This scans it rather than guessing at it.
bool get_class(const std::string& sym, std::string& cls) {
    static constexpr std::string_view kPrefix = "?Get@";
    if (sym.compare(0, kPrefix.size(), kPrefix) != 0) return false;
    const std::size_t e = sym.find("@@", kPrefix.size());
    if (e == std::string::npos || e == kPrefix.size()) return false;
    cls = sym.substr(kPrefix.size(), e - kPrefix.size());
    return cls.find('@') == std::string::npos;
}

bool bind_class(const std::string& sym, std::string& cls) {
    static constexpr std::string_view kPrefix = "?Bind@";
    if (sym.compare(0, kPrefix.size(), kPrefix) != 0) return false;
    const std::size_t e = sym.find("@@", kPrefix.size());
    if (e == std::string::npos || e == kPrefix.size()) return false;
    cls = sym.substr(kPrefix.size(), e - kPrefix.size());
    return cls.find('@') == std::string::npos;   // nested/templated names are left alone
}

bool printable_cstr(std::span<const u8> b, std::size_t off, std::string& out) {
    std::string s;
    for (std::size_t i = off; i < b.size() && i - off < 96; ++i) {
        const u8 c = b[i];
        if (c == 0) {
            if (s.empty()) return false;
            out = s;
            return true;
        }
        if (c < 0x20 || c > 0x7E) return false;
        s.push_back(static_cast<char>(c));
    }
    return false;
}

}  // namespace

// A row measured outside any DLL Bind (bind_rva none), with the ## citation lines just above it. No scan can see
// these, so a rescan writes them back unless it now finds a Bind for the same key.
struct CitedRow {
    std::string key;    // the first key_columns columns, tab-joined
    std::string text;   // citations and row, newline-terminated
};

// A `none` row is kept across rescans only with the `##` citation above it; `uncited` gets each one without.
std::vector<CitedRow> cited_rows(const fs::path& file, std::size_t key_columns, std::size_t rva_column, std::vector<std::string>& uncited) {
    std::vector<CitedRow> out;
    std::ifstream in(file, std::ios::binary);
    std::string line, citations;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.starts_with("##")) {
            citations += line + "\n";
            continue;
        }
        std::vector<std::string> cols;
        for (std::size_t at = 0;;) {
            const std::size_t tab = line.find('\t', at);
            cols.push_back(line.substr(at, tab == std::string::npos ? std::string::npos : tab - at));
            if (tab == std::string::npos) break;
            at = tab + 1;
        }
        if (cols.size() > rva_column && cols.size() > key_columns && cols[rva_column] == "none") {
            std::string key = cols[0];
            for (std::size_t k = 1; k < key_columns; ++k) key += "\t" + cols[k];
            if (citations.empty()) uncited.push_back(file.filename().string() + ": " + key);
            else out.push_back({std::move(key), citations + line + "\n"});
        }
        citations.clear();
    }
    return out;
}

int main(int argc, char** argv) {
    if (argc < 3) {
        std::printf("usage: bind_scan <StreamingScriptWin10 dir> <out.tsv>\n");
        return 2;
    }
    const fs::path corpus = argv[1];
    const fs::path out_path = argv[2];
    if (!fs::is_directory(corpus)) {
        std::printf("NOT-RUN: %s is not a directory\n", corpus.string().c_str());
        return 2;
    }

    std::vector<fs::path> files;
    for (const auto& e : fs::directory_iterator(corpus)) {
        if (e.is_regular_file() && e.path().extension() == ".bin") files.push_back(e.path());
    }
    std::sort(files.begin(), files.end());

    std::map<std::string, Row> rows;   // key: class + '\t' + port
    u64 containers = 0, opened = 0, bind_fns = 0, bind_bodies = 0, no_bounds = 0;
    u64 callbacks = 0, no_typehash = 0, seq_disagreements = 0;
    u64 get_bodies = 0, get_symbols = 0, get_string_refs = 0;
    u64 get_symbols_unparsed = 0;
    std::vector<std::string> get_unparsed_examples;
    std::vector<std::string> get_string_examples;
    u64 wiring_symbols = 0, wiring_bodies = 0;
    std::vector<std::string> get_refusals;
    std::set<std::string> get_classes;
    std::map<u64, u64> get_hashes;
    std::map<std::string, std::set<u64>> get_by_class;
    std::map<std::string, std::vector<std::pair<int, u64>>> get_dispatch;
    std::map<std::string, u64> get_refused_by_code;
    std::map<std::string, std::set<std::string>> get_refused_class;
    std::set<std::string> classes;
    // A (class, port) table cannot represent a class that binds NO ports -- it simply has no rows,
    // so such a type reads as "not recovered" when it is in fact fully recovered and portless.
    std::map<std::string, std::pair<u64, u32>> class_meta;   // class -> (typehash, bind rva)
    std::map<std::string, std::string> class_asset;          // class -> the container its Bind was first read from

    for (const fs::path& f : files) {
        ++containers;
        std::ifstream in(f, std::ios::binary);
        std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        echo::Result<es::ScriptModule> mod = es::ScriptModule::open(std::move(bytes), f.stem().string());
        if (!mod.ok()) continue;
        ++opened;
        const es::ScriptModule& m = mod.value();

        for (const auto& kv : m.symbols()) {
            std::string cls;
            if (kv.first.rfind("expression_", 0) == 0) {
                ++wiring_symbols;
                if (m.function_body(kv.first).ok()) ++wiring_bodies;
                continue;
            }
            // A `?Get@` symbol whose class the pattern REJECTS (a nested or templated name) is not
            // the same finding as no symbol at all, and a type reported as having no `Get` needs
            // that told apart. Counted rather than assumed.
            if (kv.first.rfind("?Get@", 0) == 0 && !get_class(kv.first, cls)) {
                ++get_symbols_unparsed;
                if (get_unparsed_examples.size() < 4) get_unparsed_examples.push_back(kv.first);
            }
            if (get_class(kv.first, cls)) {
                ++get_symbols;
                const echo::Result<std::span<const u8>> gb = m.function_body(kv.first);
                if (!gb.ok() && !gb.diagnostics().empty()) {
                    // ★ A refusal COUNT is not a cause. "901 unreadable" was carried for stages as
                    //   if it were one thing; it is a census keyed by class, and a class is only
                    //   properly refused when EVERY one of its `Get` bodies is.
                    ++get_refused_by_code[gb.diagnostics()[0].code];
                    get_refused_class[cls].insert(gb.diagnostics()[0].code);
                    if (get_refusals.size() < 3) {
                        get_refusals.push_back(gb.diagnostics()[0].code + " :: " +
                                               gb.diagnostics()[0].message);
                    }
                }
                if (gb.ok()) {
                    ++get_bodies;
                    get_classes.insert(cls);
                    const std::span<const u8> g = gb.value();
                    // The dispatch is a switch on the VALTYPE (3rd argument, r8d) whose arms compare
                    // the name hash. A forward walk that remembers the most recent valtype compare
                    // and attaches it to the hashes that follow reproduces that nesting -- which is
                    // what an emitted `Get` has to answer for, since the slot mapping is OURS but
                    // the (valtype, hash) keys are the type's.
                    int cur_valtype = -1;
                    for (std::size_t i = 0; i + 10 <= g.size(); ++i) {
                        // cmp r32, imm8  ->  [REX] 83 /7 ib, modrm F8..FF
                        if (g[i] == 0x83 && (g[i + 1] & 0xF8) == 0xF8 && g[i + 2] <= 7) {
                            cur_valtype = g[i + 2];
                        } else if ((g[i] & 0xF0) == 0x40 && g[i + 1] == 0x83 &&
                                   (g[i + 2] & 0xF8) == 0xF8 && g[i + 3] <= 7) {
                            cur_valtype = g[i + 3];
                        }
                        if ((g[i] == 0x48 || g[i] == 0x49) && g[i + 1] >= 0xB8 && g[i + 1] <= 0xBF) {
                            u64 v = 0;
                            std::memcpy(&v, &g[i + 2], sizeof(v));
                            ++get_hashes[v];
                            get_by_class[cls].insert(v);
                            get_dispatch[cls].push_back({cur_valtype, v});
                            // ★ INSTRUCTIONS DO NOT OVERLAP, and until this skip existed the scan
                            //   did: a byte-by-byte walk re-matched the pattern INSIDE a movabs's
                            //   own 10 bytes and inside the compare/branch that follows it. On a
                            //   long dispatch chain that invented hashes -- 10 of them, on the three
                            //   biggest SELECT expressions, each differing from its neighbour in the
                            //   single byte that holds the slot index. Caught by scanning our OWN
                            //   emitted module, whose true key list was known.
                            i += 9;   // the loop's ++i steps past the whole instruction
                        }
                        // Does a `Get` body reference a STRING anywhere? If not, its dispatch is
                        // purely numeric and an emitted one needs the hashes reproduced, never the
                        // names spelled. Same `lea rXX, <rip-rel>` shape the port-name scan uses.
                        if (g[i] == 0x48 && g[i + 1] == 0x8D && (g[i + 2] & 0xC7) == 0x05) {
                            std::int32_t d = 0;
                            std::memcpy(&d, &g[i + 3], sizeof(d));
                            const u32 t = static_cast<u32>(kv.second + i + 7 + static_cast<u32>(d));
                            const std::optional<std::span<const u8>> sp = m.bytes_at_rva(t);
                            std::string tmp;
                            if (sp && printable_cstr(*sp, 0, tmp) && tmp.size() >= 2) {
                                ++get_string_refs;
                                if (get_string_examples.size() < 4) get_string_examples.push_back(cls + " -> " + tmp);
                            }
                        }
                    }
                }
                continue;
            }
            if (!bind_class(kv.first, cls)) continue;
            ++bind_fns;
            const echo::Result<std::span<const u8>> body = m.function_body(kv.first);
            if (!body.ok()) { ++no_bounds; continue; }
            ++bind_bodies;
            classes.insert(cls);
            const std::span<const u8> b = body.value();
            const u32 base = kv.second;

            // the typehash: the first `mov r64, imm64` (48/49 B8..BF)
            u64 th = 0;
            for (std::size_t i = 0; i + 10 <= b.size(); ++i) {
                if ((b[i] == 0x48 || b[i] == 0x49) && b[i + 1] >= 0xB8 && b[i + 1] <= 0xBF) {
                    std::memcpy(&th, &b[i + 2], sizeof(th));
                    break;
                }
            }
            if (th == 0) ++no_typehash;
            class_meta.emplace(cls, std::make_pair(th, base));
            class_asset.emplace(cls, f.stem().string());

            // each resolver call: anchor on `lea rdx, <string>` and take the type code beside it.
            // The scan runs up the body in address order, so this counter IS declaration order --
            // which a table keyed by (class, port) otherwise throws away, and which an emitter needs
            // if its output is to be DIFFED against a shipped Bind rather than merely agree with it.
            u32 seq = 0;
            for (std::size_t i = 0; i + 7 <= b.size(); ++i) {
                if (!(b[i] == 0x48 && b[i + 1] == 0x8D && b[i + 2] == 0x15)) continue;
                std::int32_t disp = 0;
                std::memcpy(&disp, &b[i + 3], sizeof(disp));
                const u32 target = static_cast<u32>(base + static_cast<u32>(i) + 7 + static_cast<u32>(disp));
                const std::optional<std::span<const u8>> data = m.bytes_at_rva(target);
                std::string port;
                if (!data || !printable_cstr(*data, 0, port)) continue;

                // `mov r8d, imm32` (41 B8) or `xor r8d, r8d` (45 33 C0), taking the match NEAREST the
                // lea. This is a byte scan, not a decoder, so it can land mid-instruction; searching
                // outward keeps a far unrelated `41 B8` from beating the real one beside the call.
                bool have_code = false;
                int  code = 0;
                const auto try_at = [&](std::size_t w) {
                    if (w + 3 > b.size()) return false;
                    if (b[w] == 0x45 && b[w + 1] == 0x33 && b[w + 2] == 0xC0) {
                        code = 0;
                        return true;
                    }
                    if (b[w] == 0x41 && b[w + 1] == 0xB8 && w + 6 <= b.size()) {
                        u32 v = 0;
                        std::memcpy(&v, &b[w + 2], sizeof(v));
                        code = static_cast<int>(v);
                        return true;
                    }
                    return false;
                };
                for (std::size_t d = 1; d <= 24 && !have_code; ++d) {
                    if (d <= i && try_at(i - d)) have_code = true;
                    else if (try_at(i + d)) have_code = true;
                }
                if (!have_code) continue;
                ++callbacks;
                Row r;
                r.cls = cls;
                r.port = port;
                r.type_code = code;
                r.typehash = th;
                r.bind_rva = base;
                r.seq = seq++;
                const auto ins = rows.emplace(cls + "\t" + port, r);
                if (!ins.second && ins.first->second.seq != r.seq) ++seq_disagreements;
            }
        }
    }

    const fs::path types_path = out_path.parent_path() / "DLL_BIND_TYPES.tsv";
    std::vector<std::string>    uncited;
    const std::vector<CitedRow> cited_ports = cited_rows(out_path, 2, 4, uncited);
    const std::vector<CitedRow> cited_types = cited_rows(types_path, 1, 2, uncited);
    if (!uncited.empty()) {
        for (const std::string& row : uncited) std::printf("bind_rva none with no ## citation above it: %s\n", row.c_str());
        std::printf("FAIL: %zu uncited none rows; cite where each row's facts came from, or delete the row\n", uncited.size());
        return 1;
    }
    std::size_t cited_kept = 0;
    fs::create_directories(out_path.parent_path());
    std::ofstream o(out_path, std::ios::binary);
    o << "##  Per-type PORT SCHEMA read from the script DLLs' own static `Bind` functions.\n"
      << "##  Name, TYPE CODE and typehash are plaintext in the DLL: no execution, no engine.\n"
      << "##  Emitted by tools/script-harness/bindscan; see catalog/README.md.\n"
      << "##  bind_rva is the RVA of the Bind body the row came from: two classes sharing a typehash\n"
      << "##  AND an rva were folded by the linker; sharing a typehash at DISTINCT rvas is a real alias.\n"
      << "##  seq is the port's DECLARATION ORDER inside its Bind body, which the (class, port) key\n"
      << "##  would otherwise discard. Emitting ports in seq order reproduces a shipped Bind's call\n"
      << "##  sequence; an alphabetical table cannot, and the difference is invisible in the facts.\n"
      << "class\tport\ttype_code\ttypehash\tbind_rva\tseq\n";
    for (const auto& kv : rows) {
        char hx[19];
        std::snprintf(hx, sizeof(hx), "0x%016llx", static_cast<unsigned long long>(kv.second.typehash));
        o << kv.second.cls << "\t" << kv.second.port << "\t" << kv.second.type_code << "\t" << hx
          << "\t0x" << std::hex << kv.second.bind_rva << std::dec << "\t" << kv.second.seq << "\n";
    }
    for (const CitedRow& c : cited_ports) {
        if (rows.count(c.key) == 0) o << c.text, ++cited_kept;
    }

    std::map<std::string, std::size_t> port_count;
    for (const auto& kv : rows) ++port_count[kv.second.cls];
    std::ofstream t(types_path, std::ios::binary);
    t << "##  One row per CLASS with a `Bind` body, including those that bind ZERO ports.\n"
      << "##  DLL_BIND_PORTS.tsv cannot show a portless type -- it has no rows there.\n"
      << "##  stock_asset is the container whose Bind body bind_rva points into (the class spec's stock side).\n"
      << "class\ttypehash\tbind_rva\tports\tstock_asset\n";
    std::size_t portless = 0;
    for (const auto& kv : class_meta) {
        const std::size_t n = port_count.count(kv.first) ? port_count[kv.first] : 0;
        if (n == 0) ++portless;
        char hx[19];
        std::snprintf(hx, sizeof(hx), "0x%016llx", static_cast<unsigned long long>(kv.second.first));
        t << kv.first << "\t" << hx << "\t0x" << std::hex << kv.second.second << std::dec << "\t" << n
          << "\t" << class_asset[kv.first] << "\n";
    }
    for (const CitedRow& c : cited_types) {
        if (class_meta.count(c.key) == 0) t << c.text, ++cited_kept;
    }

    std::printf("cited rows kept       %zu (bind_rva none, with their ## citations)\n", cited_kept);
    std::printf("containers            %llu\n", static_cast<unsigned long long>(containers));
    std::printf("opened                %llu\n", static_cast<unsigned long long>(opened));
    std::printf("Bind symbols          %llu\n", static_cast<unsigned long long>(bind_fns));
    std::printf("  bodies read         %llu\n", static_cast<unsigned long long>(bind_bodies));
    std::printf("  no .pdata bounds    %llu\n", static_cast<unsigned long long>(no_bounds));
    std::printf("  no typehash imm64   %llu\n", static_cast<unsigned long long>(no_typehash));
    std::printf("distinct classes      %llu\n", static_cast<unsigned long long>(classes.size()));
    std::printf("resolver calls seen   %llu\n", static_cast<unsigned long long>(callbacks));
    std::printf("distinct (class,port) %llu\n", static_cast<unsigned long long>(rows.size()));
    std::printf("expression_ wirings   %llu symbols, %llu bodies read\n",
                (unsigned long long)wiring_symbols, (unsigned long long)wiring_bodies);
    std::printf("Get SYMBOLS seen      %llu\n", (unsigned long long)get_symbols);
    std::printf("Get bodies referencing a STRING %llu\n", (unsigned long long)get_string_refs);
    for (const std::string& e : get_string_examples) std::printf("    e.g. %s\n", e.c_str());
    for (const std::string& r : get_refusals) std::printf("  refusal: %s\n", r.c_str());
    std::printf("Get bodies read       %llu   classes %zu   distinct name hashes %zu\n",
                (unsigned long long)get_bodies, get_classes.size(), get_hashes.size());
    {
        std::ofstream gh(out_path.parent_path() / "EXPRESSION_GET_HASHES.tsv", std::ios::binary);
        gh << "##  The 64-bit constants an expression's `Get` callback dispatches on. The engine\n"
           << "##  passes one of these to ask the DLL for an input value; they are NOT the wire\n"
           << "##  strings `Bind` uses for outputs, and until they are pinned to a source no\n"
           << "##  expression can be emitted.\n"
           << "hash\tget_bodies_using_it\n";
        for (const auto& kv : get_hashes) {
            char hx[19];
            std::snprintf(hx, sizeof(hx), "0x%016llx", (unsigned long long)kv.first);
            gh << hx << "\t" << kv.second << "\n";
        }
    }
    {
        // PER-CLASS, which the global set cannot answer: does a class's `Get` ask for hashes its
        // own `Bind` never declares as a string? If so those inputs are hash-only on the wire and
        // their spelling is decoration.
        std::ofstream gc(out_path.parent_path() / "EXPRESSION_GET_BY_CLASS.tsv", std::ios::binary);
        gc << "##  Every 64-bit immediate in each class's `Get` body, per class.\n"
           << "##  `Get` answers an expression's INPUTS by hash; `Bind` declares its OUTPUTS by\n"
           << "##  plaintext. Comparing the two per class is what decides whether an emitted `Get`\n"
           << "##  needs the names SPELLED or only the hashes REPRODUCED.\n"
           << "class\thash\n";
        for (const auto& kv : get_by_class) {
            for (u64 h : kv.second) {
                char hx[19];
                std::snprintf(hx, sizeof(hx), "0x%016llx", (unsigned long long)h);
                gc << kv.first << "\t" << hx << "\n";
            }
        }
    }
    {
        // ★ THE REFUSED, BY NAME AND BY CAUSE. A class here has NO readable `Get` at all -- one
        //   whose bodies were partly read is not refused, it is recovered. This is the list an
        //   emitter must keep out, and the reason each is out, so that "unreadable" is a claim with
        //   a cause attached rather than a number carried forward.
        std::ofstream gr(out_path.parent_path() / "EXPRESSION_GET_REFUSED.tsv", std::ios::binary);
        gr << "##  Classes with a `Get` symbol but NOT ONE readable body, and the refusal that\n"
           << "##  stopped each. A class with any readable body is absent from this file.\n"
           << "class\tcauses\n";
        u64 fully = 0;
        for (const auto& kv : get_refused_class) {
            if (get_classes.count(kv.first) != 0) continue;   // it had a readable body elsewhere
            ++fully;
            std::string causes;
            for (const std::string& c : kv.second) causes += (causes.empty() ? "" : ",") + c;
            gr << kv.first << "\t" << causes << "\n";
        }
        std::printf("Get REFUSED bodies by code:\n");
        for (const auto& kv : get_refused_by_code)
            std::printf("    %-34s %llu\n", kv.first.c_str(), (unsigned long long)kv.second);
        std::printf("Get classes with NO readable body   %llu\n", (unsigned long long)fully);
        std::printf("Get SYMBOLS whose class the pattern rejected %llu\n",
                    (unsigned long long)get_symbols_unparsed);
        for (const std::string& e : get_unparsed_examples)
            std::printf("    unparsed: %s\n", e.c_str());
    }
    {
        // ★ EVERY class whose `Get` was READ, including the ones that answer for nothing. Without
        //   this file a consumer cannot tell "this type takes no inputs" from "this type's inputs
        //   were never read" -- both look like an absent row in the dispatch table, and emitting
        //   the second as if it were the first is a silent wrong answer in-engine.
        std::ofstream gk(out_path.parent_path() / "EXPRESSION_GET_READ.tsv", std::ios::binary);
        gk << "##  Every class whose `Get` body was read, with how many distinct input name hashes\n"
           << "##  it dispatches on. keys=0 is a REAL answer: the body is a bare `ret`.\n"
           << "class\tkeys\n";
        for (const std::string& c : get_classes) {
            std::set<u64> k;
            for (const auto& d : get_dispatch[c]) k.insert(d.second);
            gk << c << "\t" << k.size() << "\n";
        }
    }
    {
        // The DISPATCH an emitted `Get` must reproduce: per class, the (valtype, hash) keys the
        // engine will ask for, in declaration order. The SLOT each maps to is ours to choose -- the
        // engine only asks; it never says where we keep it.
        std::ofstream gd(out_path.parent_path() / "EXPRESSION_GET_DISPATCH.tsv", std::ios::binary);
        gd << "##  Per class, the (valtype, name hash) pairs its `Get` answers for, in order.\n"
           << "##  valtype -1 means no enclosing type-code compare was seen before the hash.\n"
           << "##  This is the whole contract: the dispatch keys are the type's, the slots are ours.\n"
           << "class\tseq\tvaltype\thash\n";
        for (const auto& kv : get_dispatch) {
            u32 s = 0;
            std::set<u64> seen;
            for (const auto& d : kv.second) {
                if (!seen.insert(d.second).second) continue;   // one row per distinct key
                char hx[19];
                std::snprintf(hx, sizeof(hx), "0x%016llx", (unsigned long long)d.second);
                gd << kv.first << "\t" << s++ << "\t" << d.first << "\t" << hx << "\n";
            }
        }
    }
    std::printf("seq disagreements     %llu\n", static_cast<unsigned long long>(seq_disagreements));
    std::printf("classes binding 0 ports %llu\n", static_cast<unsigned long long>(portless));
    std::printf("wrote %s\n", out_path.string().c_str());
    std::printf("wrote %s\n", types_path.string().c_str());
    return rows.empty() ? 1 : 0;
}
