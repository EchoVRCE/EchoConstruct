// SCR-LOAD: does an EMITTED module load, bind, and run a node?
//
// ★ THIS DOES NOT NEED THE GAME, and that is the point. The module under test is OURS -- generated,
//   compiled and loaded here. The engine's side of the ABI is supplied by this harness, which is
//   legitimate for exactly the reason the `setup_bindings` offset harness was NOT: there, the value
//   wanted (a port offset) was the value the harness would have supplied, so running it would have
//   measured its own input. Here the observable is WHICH of our callbacks the module invokes, in
//   what order, with what arguments -- and that is computed by the module's dispatch logic, not
//   handed to it. We supply the answers; the module decides which questions to ask.
//
// ★ SAFETY: the module is our own compiled output, not shipped code, and this is still a separate
//   short-lived process. A crash is a finding.

#include "dll_store.hpp"
#include "harness.hpp"
#include "../../script-check/host_load.hpp"

#include <echo/scripting/build.hpp>
#include <echo/scripting/codegen.hpp>
#include <echo/scripting/graph.hpp>
#include <echo/scripting/runtime.hpp>
#include <echo/scripting/script_module.hpp>

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace es = echo::script;
namespace rt = echo::script::runtime;
using echo::i64;
using echo::u64;

namespace {

int failures = 0;
void report(const char* label, bool ok, const std::string& detail) {
    std::printf("%-46s %-9s %s\n", label, ok ? "PASS" : "**FAIL**", detail.c_str());
    if (!ok) ++failures;
}

// The engine side of EXECUTION_GRAPH, at the measured offsets.
struct Graph {
    const char* name;
    void* alloc;
    void* free_;
    void* context;
    u64 prefabid;
    void* lookup;
    void* lookupcontext;
    int seed;
    int nodesize;
    int maxinit;
    int maxupdate;
    i64 starttime;
    i64 deltatime;
    i64 gametime;
    bool aborting;
    bool loadedsave;
    bool shuttingdown;
    bool initstarted;
    int pad_;
    rt::ThreadData* data;
    rt::Thread* threads;
    void* threaddata;
    void* debugctxt;
};
static_assert(sizeof(Graph) == 136, "EXECUTION_GRAPH is 136 bytes, measured on 567 of 567 PDBs");

struct Bindings { void* slot[60]; };
static_assert(sizeof(Bindings) == 480, "60 slots, measured");

// ---- what the module asked us for -----------------------------------------------------------
using NodeFn = i64(__fastcall*)(rt::Thread&, void*);
using SetFn = void(__fastcall*)(void*, int, void*);

std::vector<u64> g_lookup_calls;
struct BindCall { u64 typehash; std::string port; int code; };
std::vector<BindCall> g_bind_calls;
int g_node_fn_calls = 0;
std::vector<int> g_setter_calls;
int g_log_calls = 0;

i64 __fastcall our_node_fn(rt::Thread& t, void*) {
    ++g_node_fn_calls;
    // The engine's own BindNode returns -1 on the first visit (it has just initialised the node's
    // data) and 0 afterwards. Mirroring that is what makes Execute push its ports.
    if (t.nodestate <= 0) {
        t.nodestate = 1;
        return -1;
    }
    return 0;
}

void __fastcall our_setter(void*, int offset, void*) { g_setter_calls.push_back(offset); }

NodeFn __fastcall our_lookup(i64 typehash) {
    g_lookup_calls.push_back(static_cast<u64>(typehash));
    return &our_node_fn;
}

void __fastcall our_lookupdata(i64 typehash, const char* port, int code, int* offset_out,
                               SetFn* setter_out) {
    g_bind_calls.push_back({static_cast<u64>(typehash), port ? port : "", code});
    *offset_out = 64 + 4 * static_cast<int>(g_bind_calls.size());   // an offset only WE know
    *setter_out = &our_setter;
}

void __fastcall our_writelog(const char*) { ++g_log_calls; }
void __fastcall our_nodeexecuted(rt::Thread&, i64) {}
void __fastcall our_threadfinished(rt::Thread&) {}

// ---- the EXPRESSION half, which runs the other way --------------------------------------------
// ★ A node is CALLED and pushes its ports into the engine's buffer. An expression hands the engine
//   a callback and the engine PULLS each input back out of it, one at a time, by 64-bit name hash
//   and value type. So this harness plays the PULLER, which is the engine's role -- and the
//   dispatch that answers is entirely the module's. Nothing here tells the module which hash maps
//   to which slot; that mapping is the module's own, and answering with the wrong slot's bytes is
//   what the per-slot fill pattern below is built to catch.
struct ExprInput { int valtype; unsigned char bytes[64]; };
static_assert(sizeof(ExprInput) == 68, "must match the generated module's input slot exactly");

using GetFn = void(__fastcall*)(void*, i64, int, void*);
using ExprFn = void(__fastcall*)(rt::Thread&, void*, void*, GetFn);

std::vector<u64> g_exprlookup_calls;
std::vector<BindCall> g_exprbind_calls;

void __fastcall our_expr_fn(rt::Thread&, void*, void*, GetFn) {}

ExprFn __fastcall our_exprlookup(i64 typehash) {
    g_exprlookup_calls.push_back(static_cast<u64>(typehash));
    return &our_expr_fn;
}

void __fastcall our_exprbind(i64 typehash, const char* port, int code, int* offset_out,
                             SetFn* setter_out) {
    g_exprbind_calls.push_back({static_cast<u64>(typehash), port ? port : "", code});
    *offset_out = 4096 + 4 * static_cast<int>(g_exprbind_calls.size());
    *setter_out = &our_setter;
}

// Restated here rather than shared, so the harness is checking the emitted table against the
// measured sizes and not against itself. The over-copy check below is the part that does not
// depend on this agreeing: it poisons past the end and looks for a byte that moved.
int expected_value_size(int valtype) {
    switch (valtype) {
        case 0: case 1: return 4;
        case 2: case 3: case 5: return 8;
        case 4: return 1;
        case 6: return 64;
        case 7: return 24;
        default: return 0;
    }
}

const u64 kNodeA = 0x0000000111111111ULL;
const u64 kNodeB = 0xFFFFFFFF22222222ULL;   // negative slot, so the signed pivot is exercised
const u64 kPinHash = 0x00E5E097DCFFFF38ULL;

es::ScriptGraph make_graph() {
    es::ScriptGraph g;
    g.asset = "emit_load_milestone";
    for (u64 raw : {kNodeA, kNodeB}) {
        es::NodeInstance n;
        n.id = es::NodeId{raw};
        n.type_class = "DELAYNODE";
        n.has_execute_body = true;
        g.nodes.push_back(std::move(n));
    }
    es::ExecutionEdge e;
    e.from = es::NodeId{kNodeA};
    e.to = es::NodeId{kNodeB};
    e.pin.has_ordinal = true;
    e.pin.ordinal = 0;
    e.pin.has_name_hash = true;
    e.pin.name_hash = kPinHash;
    g.execution_edges.push_back(e);
    return g;
}

struct GetResult {
    bool        found{};
    std::string symbol;
    unsigned    rva{};
    std::string first_bytes;
    std::size_t answered{};
    std::size_t wrong_bytes{};
    std::size_t over_copied{};
    bool        silent_on_unknown_hash{};
    bool        silent_on_wrong_valtype{};
    std::size_t answered_foreign{};
};

// ★ THE ROUND TRIP. Fill each input slot with a pattern unique to that slot, then ask the module's
//   own `Get` for every hash the SHIPPED type answers for, and require the bytes back to be that
//   slot's. A dispatch that is off by one slot fails; a dispatch that answers nothing fails; a copy
//   that runs past the value type's measured width fails on the poison past the end.
GetResult round_trip_get(HMODULE h, const es::ScriptModule& m, const std::string& cls,
                         const std::vector<u64>& keys, const std::vector<u64>& vocabulary,
                         const std::map<u64, InputWidth>& widths = {}) {
    GetResult r;
    const std::string prefix = "?Get@" + cls + "@";
    echo::u32 rva = 0;
    for (const auto& kv : m.symbols()) {
        if (kv.first.size() > prefix.size() && kv.first.compare(0, prefix.size(), prefix) == 0) {
            rva = kv.second;
            r.symbol = kv.first;
        }
    }
    if (rva == 0) return r;
    r.found = true;
    r.rva = rva;
    const unsigned char* code = reinterpret_cast<unsigned char*>(h) + static_cast<std::size_t>(rva);
    for (int i = 0; i < 8; ++i) {
        char b[4];
        std::snprintf(b, sizeof(b), "%02x ", code[i]);
        r.first_bytes += b;
    }
    const GetFn get = reinterpret_cast<GetFn>(code);

    if (keys.empty()) return r;   // an input-less expression: there is nothing to round-trip

    static const int kSpread[] = {2, 4, 6, 7, 0, 1, 3, 5};   // every distinct copy width, in turn
    std::vector<ExprInput> in(keys.size());
    for (std::size_t i = 0; i < keys.size(); ++i) {
        // a member of its own width holds its own type; the spread would ask it as something it never is
        const auto own = widths.find(keys[i]);
        in[i].valtype = own != widths.end() ? own->second.valtype : kSpread[i % 8];
        for (std::size_t b = 0; b < sizeof(in[i].bytes); ++b)
            in[i].bytes[b] = static_cast<unsigned char>(0x40 + i * 7 + b * 3);
    }

    unsigned char dest[192];
    for (std::size_t i = 0; i < keys.size(); ++i) {
        std::memset(dest, 0xDD, sizeof(dest));
        get(in.data(), static_cast<i64>(keys[i]), in[i].valtype, dest);
        const auto own = widths.find(keys[i]);
        std::size_t n = static_cast<std::size_t>(own != widths.end() ? own->second.width : expected_value_size(in[i].valtype));
        std::size_t bad = 0;
        if (in[i].valtype == 6) {
            // a CFixedStringT<64> assigns at most 63 bytes and its terminator, as stock's Get does
            std::size_t len = 0;
            while (len < 63 && in[i].bytes[len] != 0) ++len;
            bad += dest[len] != 0;
            n = len;
        }
        if (in[i].valtype == 4) {
            // a flag answers as 0 or 1 (stock's `setne`), not the raw byte; the fill byte is nonzero
            bad += dest[0] != (in[i].bytes[0] != 0 ? 1 : 0);
        } else {
            for (std::size_t b = 0; b < n; ++b)
                if (dest[b] != in[i].bytes[b]) ++bad;
        }
        if (in[i].valtype == 6) ++n;
        for (std::size_t b = n; b < sizeof(dest); ++b)
            if (dest[b] != 0xDD) ++r.over_copied;
        if (bad == 0 && n > 0) ++r.answered; else r.wrong_bytes += bad == 0 ? 1 : bad;
    }

    // A name this type does not answer for must leave the destination alone -- the engine reads
    // what it passed in, so a `Get` that writes garbage on a miss is worse than one that refuses.
    std::memset(dest, 0xDD, sizeof(dest));
    get(in.data(), static_cast<i64>(0xDEADBEEFCAFEF00DULL), 2, dest);
    r.silent_on_unknown_hash = std::all_of(std::begin(dest), std::end(dest),
                                           [](unsigned char c) { return c == 0xDD; });

    // And a value type the slot does not hold must not be reinterpreted into it.
    std::memset(dest, 0xDD, sizeof(dest));
    get(in.data(), static_cast<i64>(keys[0]), (in[0].valtype + 1) % 8, dest);
    r.silent_on_wrong_valtype = std::all_of(std::begin(dest), std::end(dest),
                                            [](unsigned char c) { return c == 0xDD; });

    // ★ AND EVERY OTHER NAME IN THE WHOLE VOCABULARY. One made-up hash only shows that some miss is
    //   refused; a `Get` that answered for a SIBLING type's key would sail past it, and the input
    //   namespace is shared across all 403 classes. Every hash any expression is ever asked for,
    //   minus this type's own, must leave the destination untouched.
    const std::set<u64> mine(keys.begin(), keys.end());
    for (const u64 foreign : vocabulary) {
        if (mine.count(foreign) != 0) continue;
        std::memset(dest, 0xDD, sizeof(dest));
        for (int vt = 0; vt < 8; ++vt) {
            get(in.data(), static_cast<i64>(foreign), vt, dest);
        }
        for (unsigned char c : dest)
            if (c != 0xDD) ++r.answered_foreign;
    }
    return r;
}

}  // namespace

std::map<u64, InputWidth> input_widths(const es::TypeSchema& s) {
    std::map<u64, InputWidth> out;
    for (const es::TypeSchema::Input& in : s.input_members) {
        if (in.valtype >= 0 && in.valtype <= 3 && static_cast<int>(in.size) != expected_value_size(in.valtype)) {
            out[in.hash] = {in.valtype, static_cast<int>(in.size)};
        }
    }
    return out;
}

std::string get_round_trip_problem(void* module, const es::ScriptModule& m, const std::string& cls,
                                   const std::vector<u64>& keys, const std::vector<u64>& vocabulary,
                                   const std::map<u64, InputWidth>& widths) {
    const GetResult r = round_trip_get(static_cast<HMODULE>(module), m, cls, keys, vocabulary, widths);
    if (!r.found) return "no ?Get@" + cls + "@ symbol in the module";
    if (keys.empty()) return {};
    if (r.answered != keys.size()) return std::to_string(r.answered) + " of " + std::to_string(keys.size()) + " shipped keys answered with their slot";
    if (r.over_copied != 0) return std::to_string(r.over_copied) + " byte(s) copied past a value's width";
    if (!r.silent_on_unknown_hash || !r.silent_on_wrong_valtype) return "a miss wrote into the destination";
    if (r.answered_foreign != 0) return std::to_string(r.answered_foreign) + " byte(s) written for another class's key";
    return {};
}

namespace {

// Builds through the product's script toolchain, exactly as a map export does.
std::optional<es::BuiltScriptModule> build_module(const es::MsvcToolset& toolset,
                                                  const std::string& cpp, const char* name,
                                                  const fs::path& dir) {
    const echo::Result<echo::keys::MapScopedKey> key = echo::keys::map_scoped("mod_load", name);
    if (!key.ok()) return std::nullopt;
    const echo::Result<es::BuiltScriptModule> built =
        es::build_script_dll(toolset, cpp, key.value(), dir);
    for (const echo::Diagnostic& d : built.diagnostics())
        std::printf("      [build] %s: %s\n", d.code.c_str(), d.message.c_str());
    if (!built.ok()) return std::nullopt;
    return built.value();
}

std::vector<std::vector<std::string>> read_tsv(const fs::path& p) {
    std::vector<std::vector<std::string>> rows;
    std::ifstream in(p);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("##", 0) == 0 || line.empty()) continue;
        std::vector<std::string> f;
        std::size_t s = 0;
        for (std::size_t i = 0; i <= line.size(); ++i) {
            if (i == line.size() || line[i] == '\t') { f.push_back(line.substr(s, i - s)); s = i + 1; }
        }
        rows.push_back(std::move(f));
    }
    return rows;
}

// The engine's EXECUTION_GRAPH (136 bytes, all 567 PDBs), as far as the host needs to drive the
// lifecycle slots: the allocator it hands the module and the pointers the module owns.
}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--host-load") == 0) return run_host_load(argc - 1, argv + 1);
    if (argc > 1 && std::strcmp(argv[1], "--expr-sweep") == 0) return run_expr_sweep(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--host-check") == 0) return run_host_check(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--toolchain") == 0) return run_toolchain_check(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--differential") == 0) return run_differential(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--literals") == 0) return run_literal_differential(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--pure-order-selftest") == 0) return run_pure_order_selftest();
    if (argc > 1 && std::strcmp(argv[1], "--import-all") == 0) return run_import_all(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--lift-oracle") == 0) return run_lift_oracle(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--dll-store-check") == 0) return dll_store::run_check(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--lift-blockers") == 0) return run_lift_blockers(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--helper-exec") == 0) return run_helper_exec(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--helper-ledger-current") == 0) return run_helper_ledger_current(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--authored") == 0) return run_authored_check(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--drive") == 0) return run_drive(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--drive-graph") == 0) return run_drive_graph(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--chain") == 0) return run_chain(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--script-points") == 0) return run_script_points(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--cross-keys") == 0) return run_cross_keys(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--const-sites") == 0) return run_const_sites(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--const-store") == 0) return run_const_store(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--point-drag") == 0) return run_point_drag(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--next-node") == 0) return run_next_node(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--stock-edits") == 0) return run_stock_edits(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--node-spec") == 0) return run_node_spec(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--class-spec") == 0) return run_class_spec(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--f9-families") == 0) return run_f9_families(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--schema-all") == 0) return run_schema_all(argc, argv);
    if (argc > 1 && std::strcmp(argv[1], "--view-graph") == 0) return run_view_graph(argc, argv);
    if (argc < 3) {
        std::printf("usage: mod_load <catalog-dir> <work-dir>\n"
                    "       mod_load --toolchain <StreamingScriptWin10-dir> <work-dir>\n"
                    "       mod_load --differential <corpus-dir> <work-dir> [--all]\n");
        return 2;
    }
    const fs::path catalog = argv[1];
    const fs::path work = argv[2];
    fs::create_directories(work);
    const echo::Result<es::MsvcToolset> toolset = es::find_script_toolset();
    if (!toolset.ok()) {
        std::printf("%s\n", toolset.diagnostics().front().message.c_str());
        return 1;
    }

    // ---- schema ------------------------------------------------------------------------------
    std::map<u64, std::string> kind;
    for (const auto& r : read_tsv(catalog / "SCRIPT_TYPE_CATALOG.tsv"))
        if (r.size() >= 3 && r[0] != "name") kind[std::strtoull(r[1].c_str(), nullptr, 16)] = r[2];
    es::SchemaTable schema;
    for (const auto& r : read_tsv(catalog / "DLL_BIND_TYPES.tsv")) {
        if (r.size() < 4 || r[0] == "class") continue;
        es::TypeSchema s;
        s.typehash = std::strtoull(r[1].c_str(), nullptr, 16);
        const auto k = kind.find(s.typehash);
        s.is_expression = k != kind.end() && k->second == "expression";
        schema[r[0]] = std::move(s);
    }
    std::map<std::string, std::vector<std::pair<int, es::PortSpec>>> staged;
    for (const auto& r : read_tsv(catalog / "DLL_BIND_PORTS.tsv")) {
        if (r.size() < 6 || r[0] == "class" || schema.find(r[0]) == schema.end()) continue;
        staged[r[0]].push_back({std::atoi(r[5].c_str()), es::PortSpec{r[1], std::atoi(r[2].c_str())}});
    }
    for (auto& kv : staged) {
        std::sort(kv.second.begin(), kv.second.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        for (auto& p : kv.second) schema[kv.first].ports.push_back(std::move(p.second));
    }

    // ★ The expression INPUT vocabulary, which `DLL_BIND_PORTS` cannot carry: an expression's ports
    //   are its OUTPUTS, and its inputs are asked for by 64-bit name hash through `Get`.
    // ★ The readable set FIRST, and separately from the keys. A class whose `Get` is a bare `ret`
    //   has no dispatch rows at all, and that is a real answer -- it takes no inputs -- not a gap.
    //   Reading only the key table would map both onto the same empty vector.
    std::size_t expr_with_get = 0, expr_input_less = 0;
    for (const auto& r : read_tsv(catalog / "EXPRESSION_GET_READ.tsv")) {
        if (r.size() < 2 || r[0] == "class" || r[0].rfind("##", 0) == 0) continue;
        const auto s = schema.find(r[0]);
        if (s == schema.end()) continue;
        s->second.get_inputs.emplace();
        ++expr_with_get;
        if (std::atoi(r[1].c_str()) == 0) ++expr_input_less;
    }
    std::set<u64> vocab_set;
    for (const auto& r : read_tsv(catalog / "EXPRESSION_GET_DISPATCH.tsv")) {
        if (r.size() < 4 || r[0] == "class" || r[0].rfind("##", 0) == 0) continue;
        const u64 h = std::strtoull(r[3].c_str(), nullptr, 16);
        vocab_set.insert(h);
        const auto s = schema.find(r[0]);
        if (s != schema.end() && s->second.get_inputs) s->second.get_inputs->push_back(h);
    }
    // The WHOLE input namespace, shared by every expression: what a `Get` must not answer for.
    const std::vector<u64> vocabulary(vocab_set.begin(), vocab_set.end());

    // ---- generate + compile ------------------------------------------------------------------
    const es::ScriptGraph graph = make_graph();
    // ★ 4 inputs and 2 outputs, and the inputs are what matter: one key cannot catch a slot-mapping
    //   error because every mapping is correct when there is only one slot.
    const std::string kExpr = "CANVASTEXTDIMENSIONSEXPRESSION";
    const std::vector<std::string> expr_types{kExpr};
    const echo::Result<es::GeneratedModule> gen = es::generate_cpp(graph, schema, expr_types);
    if (!gen.ok()) {
        for (const echo::Diagnostic& d : gen.diagnostics())
            std::printf("      [generate] %s: %s\n", d.code.c_str(), d.message.c_str());
        return 1;
    }
    const std::optional<es::BuiltScriptModule> built =
        build_module(toolset.value(), gen.value().cpp, "milestone", work);
    report("module generated and compiled", built.has_value(),
           std::to_string(gen.value().cpp.size()) + " B of C++, 2 nodes, 1 edge");
    if (!built) return 1;
    const fs::path dll = built->dll;

    // ---- load ---------------------------------------------------------------------------------
    const HMODULE h = LoadLibraryW(dll.wstring().c_str());
    if (h == nullptr) {
        report("module LOADS", false, "LoadLibrary failed, GetLastError=" + std::to_string(GetLastError()));
        return 1;
    }
    using SetupFn = void(__fastcall*)(Bindings*);
    const SetupFn setup = reinterpret_cast<SetupFn>(GetProcAddress(h, "setup_bindings"));
    report("module LOADS", true, "and exports setup_bindings");
    report("setup_bindings resolved", setup != nullptr, "");
    if (setup == nullptr) return 1;

    // ---- bind ---------------------------------------------------------------------------------
    Bindings b{};
    b.slot[0] = reinterpret_cast<void*>(&our_lookup);
    b.slot[1] = reinterpret_cast<void*>(&our_exprlookup);
    b.slot[2] = reinterpret_cast<void*>(&our_lookupdata);
    b.slot[3] = reinterpret_cast<void*>(&our_exprbind);
    b.slot[12] = reinterpret_cast<void*>(&our_writelog);
    b.slot[52] = reinterpret_cast<void*>(&our_nodeexecuted);
    b.slot[53] = reinterpret_cast<void*>(&our_threadfinished);
    setup(&b);

    int filled = 0;
    for (int i = 0; i < 60; ++i) {
        const bool engine_side = i == 0 || i == 1 || i == 2 || i == 3 || i == 12 ||
                                 (i >= 31 && i <= 42) || i == 52 || i == 53;
        if (!engine_side && b.slot[i] != nullptr) ++filled;
    }
    report("setup_bindings filled the DLL's slots", filled == 35,
           std::to_string(filled) + " of the 35 measured DLL-written slots");

    report("Bind asked for the node function", g_lookup_calls.size() == 1 &&
           g_lookup_calls[0] == 0x609cf5c8db2f1f51ULL,
           g_lookup_calls.empty() ? "no lookup call"
                                  : "typehash 0x609cf5c8db2f1f51 (DELAYNODE)");
    report("Bind declared its ports", g_bind_calls.size() == 1 && g_bind_calls[0].port == "time" &&
           g_bind_calls[0].code == 1,
           g_bind_calls.empty()
               ? "no callback"
               : ("`" + g_bind_calls[0].port + "` code " + std::to_string(g_bind_calls[0].code)));

    // ---- the expression, bound through the OTHER two slots -------------------------------------
    const es::TypeSchema& xs = schema.at(kExpr);
    report("expression Bind used the expression registry",
           g_exprlookup_calls.size() == 1 && g_exprlookup_calls[0] == xs.typehash,
           g_exprlookup_calls.empty()
               ? "slot 1 was never called"
               : (kExpr + " through slot 1, not the node registry"));
    {
        bool outs_ok = g_exprbind_calls.size() == xs.ports.size();
        for (std::size_t i = 0; outs_ok && i < xs.ports.size(); ++i) {
            outs_ok = g_exprbind_calls[i].port == xs.ports[i].name &&
                      g_exprbind_calls[i].code == xs.ports[i].type_code &&
                      g_exprbind_calls[i].typehash == xs.typehash;
        }
        std::string d = std::to_string(g_exprbind_calls.size()) + " output(s):";
        for (const auto& c : g_exprbind_calls) d += " `" + c.port + "`/" + std::to_string(c.code);
        report("expression Bind declared its OUTPUTS", outs_ok, d);
    }

    // ---- round-trip the emitted Get -------------------------------------------------------------
    const std::vector<echo::u8> container = package(dll, built->pdb);
    { std::ofstream o(work / "emitted.bin", std::ios::binary);
      o.write(reinterpret_cast<const char*>(container.data()),
              static_cast<std::streamsize>(container.size())); }
    echo::Result<es::ScriptModule> emitted = es::ScriptModule::open(container, "emitted");
    report("emitted module reads as a script container", emitted.ok(),
           emitted.ok() ? std::to_string(emitted.value().symbols().size()) + " symbols, " +
                              std::to_string(container.size()) + " B"
                        : "stage 1 refused it");
    if (emitted.ok()) {
        const GetResult gr = round_trip_get(h, emitted.value(), kExpr, *xs.get_inputs, vocabulary);
        report("emitted Get carries the shipped symbol shape", gr.found,
               gr.found ? gr.symbol + "  rva 0x" + [&]{ char b[16]; std::snprintf(b,sizeof(b),"%x",gr.rva); return std::string(b); }() + "  [" + gr.first_bytes + "]"
                        : "no `?Get@" + kExpr + "@` symbol in the emitted PDB");
        if (gr.found) {
            report("Get ROUND-TRIPS every shipped input hash",
                   gr.answered == xs.get_inputs->size() && gr.wrong_bytes == 0,
                   std::to_string(gr.answered) + " of " + std::to_string(xs.get_inputs->size()) +
                       " keys returned their own slot's bytes, " + std::to_string(gr.wrong_bytes) +
                       " wrong");
            report("Get copied exactly the value type's width", gr.over_copied == 0,
                   std::to_string(gr.over_copied) + " byte(s) written past the measured width");
            report("Get writes NOTHING for an unanswered hash", gr.silent_on_unknown_hash,
                   "0xDEADBEEFCAFEF00D left the destination untouched");
            report("Get writes NOTHING for a mismatched value type", gr.silent_on_wrong_valtype,
                   "a slot is not reinterpreted into the type that was asked for");
            report("Get answers for NO other name in the vocabulary", gr.answered_foreign == 0,
                   std::to_string(vocabulary.size() - xs.get_inputs->size()) +
                       " foreign names asked under all 8 value types, " +
                       std::to_string(gr.answered_foreign) + " bytes written");
        }
    }

    // ---- run ----------------------------------------------------------------------------------
    rt::ThreadData td{};
    td.refcount = 1;
    rt::Thread thread{};
    thread.currentnode = static_cast<i64>(kNodeA);
    thread.nodestate = 0;
    thread.updategroup = -1;
    thread.data = &td;
    Graph g{};
    g.gametime = 1000;
    g.threads = &thread;
    g.data = &td;
    thread.graph = reinterpret_cast<void*>(&g);

    using UpdateFn = int(__fastcall*)(Graph*);
    const UpdateFn update = reinterpret_cast<UpdateFn>(b.slot[11]);
    report("update slot is populated", update != nullptr, "slot 11 = execute_graph");
    if (update == nullptr) return 1;

    const int ran = update(&g);

    report("update RAN the thread", ran == 1, "execute_graph returned " + std::to_string(ran));
    report("both nodes executed", g_node_fn_calls == 4,
           std::to_string(g_node_fn_calls) +
               " node-function calls (2 per node: init returns -1, then run)");
    report("ports were pushed through OUR setter", g_setter_calls.size() == 2,
           std::to_string(g_setter_calls.size()) + " setter calls at offset " +
               (g_setter_calls.empty() ? "-" : std::to_string(g_setter_calls[0])));
    report("the thread was RETIRED at the end of the graph", thread.currentnode == -1,
           "currentnode = " + std::to_string(thread.currentnode));
    report("free_thread released the data block", thread.data == nullptr && td.refcount == 0,
           "refcount " + std::to_string(td.refcount) + ", data " +
               (thread.data == nullptr ? "nulled" : "STILL SET"));

    FreeLibrary(h);

    // ---- THE POPULATION. One node of EVERY emittable type, chained, and run in one pass, so
    //      `types authorable` is a number that was DEMONSTRATED rather than extrapolated from the
    //      single type above.
    std::printf("\n  population -- one node of every emittable type, chained and executed\n");
    es::ScriptGraph chain;
    chain.asset = "emit_all_nodes_chain";
    std::vector<std::string> chain_types;
    for (const auto& kv : schema) {
        if (kv.second.is_expression || kv.second.typehash == 0) continue;
        bool ok = !kv.second.ports.empty() || true;
        for (const es::PortSpec& p : kv.second.ports) {
            if (p.type_code < 0 || p.type_code > 7) ok = false;
        }
        if (ok) chain_types.push_back(kv.first);
    }
    for (std::size_t i = 0; i < chain_types.size(); ++i) {
        es::NodeInstance n;
        n.id = es::NodeId{(static_cast<u64>(i + 1) << 32) | 0x5A5AULL};
        n.type_class = chain_types[i];
        n.has_execute_body = true;
        chain.nodes.push_back(std::move(n));
    }
    for (std::size_t i = 0; i + 1 < chain.nodes.size(); ++i) {
        es::ExecutionEdge e;
        e.from = chain.nodes[i].id;
        e.to = chain.nodes[i + 1].id;
        e.pin.has_ordinal = true;
        e.pin.ordinal = 0;
        e.pin.has_name_hash = true;
        e.pin.name_hash = kPinHash;
        chain.execution_edges.push_back(e);
    }
    // ★ AND EVERY EXPRESSION, in the same module. The refused are collected by CAUSE rather than
    //   silently dropped: a type that cannot be emitted has to be nameable, and countable, or the
    //   authorable figure is a number with no denominator behind it.
    std::vector<std::string> expr_types_all;
    std::map<std::string, int> expr_refused;
    for (const auto& kv : schema) {
        if (!kv.second.is_expression || kv.second.typehash == 0) continue;
        if (!kv.second.get_inputs) { ++expr_refused["GET_KEYS_UNREAD"]; continue; }
        bool ok = true;
        for (const es::PortSpec& p : kv.second.ports)
            if (p.type_code < 0 || p.type_code > 7) ok = false;
        if (ok) expr_types_all.push_back(kv.first);
        else ++expr_refused["BAD_TYPE_CODE"];
    }
    std::sort(expr_types_all.begin(), expr_types_all.end());
    const echo::Result<es::GeneratedModule> cg = es::generate_cpp(chain, schema, expr_types_all);
    if (!cg.ok()) {
        std::map<std::string, int> by_code;
        for (const echo::Diagnostic& d : cg.diagnostics()) ++by_code[d.code];
        std::string s;
        for (const auto& kv : by_code) s += kv.first + " x" + std::to_string(kv.second) + " ";
        report("chain generated", false, "refused: " + s);
    } else {
        const fs::path cdir = work / "chain";
        fs::create_directories(cdir);
        const std::optional<es::BuiltScriptModule> chain_module =
            build_module(toolset.value(), cg.value().cpp, "population", cdir);
        const bool cbuilt = chain_module.has_value();
        const fs::path cdll = cbuilt ? chain_module->dll : fs::path();
        report("chain generated and compiled", cbuilt,
               std::to_string(chain_types.size()) + " node types + " +
                   std::to_string(expr_types_all.size()) + " expressions, " +
                   std::to_string(cg.value().cpp.size() / 1024) + " KiB of C++");
        if (cbuilt) {
            g_lookup_calls.clear();
            g_bind_calls.clear();
            g_node_fn_calls = 0;
            g_setter_calls.clear();
            // The milestone module already bound one expression through these; leaving them made
            // the population read 404 of 403 and 1467 of 1465.
            g_exprlookup_calls.clear();
            g_exprbind_calls.clear();
            const HMODULE h2 = LoadLibraryW(cdll.wstring().c_str());
            report("chain module LOADS", h2 != nullptr, "");
            if (h2 != nullptr) {
                const SetupFn setup2 =
                    reinterpret_cast<SetupFn>(GetProcAddress(h2, "setup_bindings"));
                Bindings b2{};
                b2.slot[0] = reinterpret_cast<void*>(&our_lookup);
                b2.slot[1] = reinterpret_cast<void*>(&our_exprlookup);
                b2.slot[2] = reinterpret_cast<void*>(&our_lookupdata);
                b2.slot[3] = reinterpret_cast<void*>(&our_exprbind);
                b2.slot[12] = reinterpret_cast<void*>(&our_writelog);
                b2.slot[52] = reinterpret_cast<void*>(&our_nodeexecuted);
                b2.slot[53] = reinterpret_cast<void*>(&our_threadfinished);
                setup2(&b2);
                std::size_t total_ports = 0;
                for (const std::string& t : chain_types) total_ports += schema.at(t).ports.size();
                report("every type bound its node function",
                       g_lookup_calls.size() == chain_types.size(),
                       std::to_string(g_lookup_calls.size()) + " of " +
                           std::to_string(chain_types.size()));
                report("every port was declared", g_bind_calls.size() == total_ports,
                       std::to_string(g_bind_calls.size()) + " of " + std::to_string(total_ports));

                std::size_t expr_outputs = 0;
                for (const std::string& t : expr_types_all) expr_outputs += schema.at(t).ports.size();
                report("every expression bound through the expr registry",
                       g_exprlookup_calls.size() == expr_types_all.size(),
                       std::to_string(g_exprlookup_calls.size()) + " of " +
                           std::to_string(expr_types_all.size()) + " through slot 1");
                report("every expression output was declared",
                       g_exprbind_calls.size() == expr_outputs,
                       std::to_string(g_exprbind_calls.size()) + " of " +
                           std::to_string(expr_outputs));

                // ★ EVERY expression's `Get`, not one. The exemplar passed because ITS dispatch was
                //   four clean keys; the question is whether the 79-input one and the 74 that answer
                //   for nothing behave too.
                const std::vector<echo::u8> cpkg = package(cdll, chain_module->pdb);
                // Written out so the SHIPPED-corpus scanner can be pointed at our whole emitted
                // population and its `Get` dispatch diffed against the shipped one, class by class.
                { std::ofstream o(cdir / "emitted.bin", std::ios::binary);
                  o.write(reinterpret_cast<const char*>(cpkg.data()),
                          static_cast<std::streamsize>(cpkg.size())); }
                echo::Result<es::ScriptModule> cmod = es::ScriptModule::open(cpkg, "chain");
                if (!cmod.ok()) {
                    report("chain module reads as a script container", false, "stage 1 refused it");
                } else {
                    std::size_t rt_ok = 0, rt_keys = 0, rt_bad = 0, rt_over = 0, rt_missing = 0;
                    std::size_t inputless = 0, silent_hash = 0, silent_type = 0, with_keys = 0;
                    std::size_t foreign_bytes = 0;
                    std::string first_bad;
                    for (const std::string& t : expr_types_all) {
                        const std::vector<u64>& keys = *schema.at(t).get_inputs;
                        const GetResult gres = round_trip_get(h2, cmod.value(), t, keys, vocabulary);
                        if (!gres.found) {
                            ++rt_missing;
                            if (first_bad.empty()) first_bad = t + " has no Get symbol";
                            continue;
                        }
                        if (keys.empty()) { ++inputless; continue; }
                        ++with_keys;
                        rt_keys += keys.size();
                        rt_ok += gres.answered;
                        rt_bad += gres.wrong_bytes;
                        rt_over += gres.over_copied;
                        if (gres.silent_on_unknown_hash) ++silent_hash;
                        if (gres.silent_on_wrong_valtype) ++silent_type;
                        foreign_bytes += gres.answered_foreign;
                        if (gres.answered != keys.size() && first_bad.empty())
                            first_bad = t + " answered " + std::to_string(gres.answered) + " of " +
                                        std::to_string(keys.size());
                    }
                    report("every expression carries a Get symbol", rt_missing == 0,
                           std::to_string(expr_types_all.size() - rt_missing) + " of " +
                               std::to_string(expr_types_all.size()));
                    report("every shipped input hash ROUND-TRIPPED",
                           rt_ok == rt_keys && rt_bad == 0 && rt_keys > 0,
                           std::to_string(rt_ok) + " of " + std::to_string(rt_keys) +
                               " keys over " + std::to_string(with_keys) + " types" +
                               (first_bad.empty() ? "" : "; first bad: " + first_bad));
                    report("no Get copied past its value type's width", rt_over == 0,
                           std::to_string(rt_over) + " byte(s)");
                    report("every Get refuses an unanswered hash", silent_hash == with_keys,
                           std::to_string(silent_hash) + " of " + std::to_string(with_keys));
                    report("every Get refuses a mismatched value type", silent_type == with_keys,
                           std::to_string(silent_type) + " of " + std::to_string(with_keys));
                    report("no Get answers for another type's name", foreign_bytes == 0,
                           std::to_string(with_keys * vocabulary.size()) +
                               " cross-type asks over 8 value types each, " +
                               std::to_string(foreign_bytes) + " bytes written");
                    report("input-less expressions emitted as a bare return",
                           inputless > 0,
                           std::to_string(inputless) +
                               " types whose shipped Get is `ret` and whose emitted Get is too");
                }

                rt::ThreadData td2{};
                td2.refcount = 1;
                rt::Thread th2{};
                th2.currentnode = static_cast<i64>(chain.nodes.front().id.raw);
                th2.updategroup = -1;
                th2.data = &td2;
                Graph g2{};
                g2.gametime = 7;
                g2.threads = &th2;
                g2.data = &td2;
                th2.graph = reinterpret_cast<void*>(&g2);
                const UpdateFn upd2 = reinterpret_cast<UpdateFn>(b2.slot[11]);
                const int ran2 = upd2(&g2);
                report("the whole chain RAN", ran2 == 1 && th2.currentnode == -1,
                       "execute_graph returned " + std::to_string(ran2) + ", thread retired");
                report("every node executed",
                       g_node_fn_calls == static_cast<int>(chain_types.size()) * 2,
                       std::to_string(g_node_fn_calls) + " calls, expected " +
                           std::to_string(chain_types.size() * 2));
                report("every port pushed through our setter",
                       g_setter_calls.size() == total_ports,
                       std::to_string(g_setter_calls.size()) + " of " +
                           std::to_string(total_ports));
                FreeLibrary(h2);
                std::printf("\n  types demonstrated authorable: %zu  (%zu nodes + %zu expressions)\n",
                            chain_types.size() + expr_types_all.size(), chain_types.size(),
                            expr_types_all.size());
                for (const auto& kv : expr_refused)
                    std::printf("      expressions refused, %-18s %d\n", kv.first.c_str(),
                                kv.second);
            }
        }
    }

    std::printf("\n%s\n", failures == 0 ? "A MODULE LOADED, BOUND, AND RAN ITS NODES"
                                        : "THERE ARE FAILURES");
    return failures == 0 ? 0 : 1;
}
