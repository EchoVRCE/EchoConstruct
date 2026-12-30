// The host-load check (`mod_load --host-load`, `script_check.exe`): one graph DLL loaded and bound the
// way the engine binds a stock script, with the engine's side of the ABI supplied here. Every slot the
// engine calls is called with poisoned out-parameters (the L5 crash), and every expression output the
// module binds must resolve to an offset and a setter.

#include "host_load.hpp"

#include <echo/scripting/build.hpp>
#include <echo/scripting/runtime.hpp>

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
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

struct Bindings { void* slot[60]; };
static_assert(sizeof(Bindings) == 480, "60 slots, measured");

using NodeFn = i64(__fastcall*)(rt::Thread&, void*);
using SetFn = void(__fastcall*)(void*, int, void*);
using GetFn = void(__fastcall*)(void*, i64, int, void*);
using ExprFn = void(__fastcall*)(rt::Thread&, void*, void*, GetFn);

struct BindCall { u64 typehash; std::string port; int code; bool resolved; };
std::vector<u64> g_lookup_calls;
std::vector<BindCall> g_bind_calls;
std::vector<u64> g_exprlookup_calls;
std::vector<BindCall> g_exprbind_calls;

i64 __fastcall our_node_fn(rt::Thread&, void*) { return 0; }
void __fastcall our_expr_fn(rt::Thread&, void*, void*, GetFn) {}
void __fastcall our_setter(void*, int, void*) {}

NodeFn __fastcall our_lookup(i64 typehash) {
    g_lookup_calls.push_back(static_cast<u64>(typehash));
    return &our_node_fn;
}

ExprFn __fastcall our_exprlookup(i64 typehash) {
    g_exprlookup_calls.push_back(static_cast<u64>(typehash));
    return &our_expr_fn;
}

// A module that passes a null out-parameter would have the engine write through it; record it as
// unresolved rather than crash the checker.
void bind_call(std::vector<BindCall>& calls, i64 typehash, const char* port, int code, int* offset_out, SetFn* setter_out) {
    const bool resolved = offset_out != nullptr && setter_out != nullptr;
    calls.push_back({static_cast<u64>(typehash), port ? port : "", code, resolved});
    if (!resolved) return;
    *offset_out = 64 + 4 * static_cast<int>(calls.size());
    *setter_out = &our_setter;
}

void __fastcall our_lookupdata(i64 typehash, const char* port, int code, int* offset_out, SetFn* setter_out) {
    bind_call(g_bind_calls, typehash, port, code, offset_out, setter_out);
}

void __fastcall our_exprbind(i64 typehash, const char* port, int code, int* offset_out, SetFn* setter_out) {
    bind_call(g_exprbind_calls, typehash, port, code, offset_out, setter_out);
}

void __fastcall our_writelog(const char*) {}
void __fastcall our_nodeexecuted(rt::Thread&, i64) {}
void __fastcall our_threadfinished(rt::Thread&) {}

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

std::string upper(std::string s) {
    for (char& ch : s) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return s;
}

struct HostGraph {
    const char* name; void* alloc; void* free_; void* context; u64 prefabid;
    void* lookup; void* lookupcontext; int seed; int nodesize; int maxinit; int maxupdate;
    i64 starttime; i64 deltatime; i64 gametime;
    bool aborting; bool loadedsave; bool shuttingdown; bool initstarted; int pad_;
    void* data; void* threads; void* threaddata; void* debugctxt;
};
static_assert(sizeof(HostGraph) == 136);

std::set<void*> g_live_blocks;
void* host_alloc(void*, u64 size) {
    void* p = std::malloc(static_cast<std::size_t>(size));
    std::memset(p, 0xCD, static_cast<std::size_t>(size));
    g_live_blocks.insert(p);
    return p;
}
void host_free(void*, void* p) {
    if (p == nullptr) return;
    report("free is given only blocks the module allocated", g_live_blocks.erase(p) == 1, "");
    std::free(p);
}

constexpr u64 kPoison = 0xCDCDCDCDCDCDCDCDull;
constexpr int kPoisonInt = static_cast<int>(0xCDCDCDCD);

// The engine calls these slots with UNINITIALISED out-parameters (DIAG_SCRIPT: slot 50 at level
// load), so each is called here with 0xCD-filled ones and must write every one, with the values the
// shipped modules give a graph without that content.
void check_slot_calls(const Bindings& b, std::uintptr_t base, std::uintptr_t end) {
    const auto in_image = [&](const void* p) {
        const auto a = reinterpret_cast<std::uintptr_t>(p);
        return a >= base && a < end;
    };
    // rad_hash("<kind>s") for every variable kind, and "events".
    const std::pair<const char*, u64> keys[] = {
        {"actors", 0x41D2C63E0E2C150Dull}, {"events", 0x41D2C22B1F2D130Dull}, {"flags", 0xE32DC7DCD58E43A3ull},
        {"reals", 0xE32DC7C8DC8E48A3ull}, {"ints", 0xC8C33E48337D0AA3ull}, {"symbols", 0x2FC496925C7B5B99ull},
        {"strings", 0x2FC49B8D577A5099ull}, {"real2s", 0x41D2D5381B2F550Dull}, {"real3s", 0x41D2D5381B2F540Dull},
        {"real4s", 0x41D2D5381B2F530Dull}, {"rotations", 0x24C0451B8627489Bull},
        {"soundsymbols", 0xB285D309273F7FC9ull}, {"no such key", 0x0123456789ABCDEFull}};
    using DebugNamesFn = int (*)(i64, char***, int*);
    const auto debug_names = reinterpret_cast<DebugNamesFn>(b.slot[50]);
    for (const auto& [label, key] : keys) {
        char** names = reinterpret_cast<char**>(kPoison);
        int count = kPoisonInt;
        const int found = debug_names(static_cast<i64>(key), &names, &count);
        const bool written = names != reinterpret_cast<char**>(kPoison) && count != kPoisonInt;
        bool listed_ok = written && names != nullptr && in_image(names) && count >= 0 && found == (count > 0 ? 1 : 0);
        std::string listed;
        for (int i = 0; listed_ok && i < count; ++i) {
            listed_ok = names[i] != nullptr && in_image(names[i]) && std::strlen(names[i]) < 256;
            if (listed_ok) listed += std::string(" ") + names[i];
        }
        report((std::string("slot 50 debug_names(\"") + label + "\") writes names and count").c_str(), listed_ok,
               written ? "returned " + std::to_string(found) + ", " + std::to_string(count) + " name(s):" + listed
                       : "an out-parameter was left unwritten");
    }

    using StateNamesFn = void (*)(i64, i64**, i64**, int*);
    i64* state_names = reinterpret_cast<i64*>(kPoison);
    i64* prefixes = reinterpret_cast<i64*>(kPoison);
    int state_count = kPoisonInt;
    reinterpret_cast<StateNamesFn>(b.slot[47])(0, &state_names, &prefixes, &state_count);
    report("slot 47 state_names writes names = null and count = 0", state_names == nullptr && state_count == 0,
           state_count == kPoisonInt ? "count left unwritten" : "");

    using StateComponentsFn = void (*)(i64**, int*);
    i64* components = reinterpret_cast<i64*>(kPoison);
    int component_count = kPoisonInt;
    reinterpret_cast<StateComponentsFn>(b.slot[48])(&components, &component_count);
    report("slot 48 state_components writes components = null and count = 0",
           components == nullptr && component_count == 0, component_count == kPoisonInt ? "count left unwritten" : "");

    using MetadataFn = int (*)(i64, i64, void*);
    const auto metadata = reinterpret_cast<MetadataFn>(b.slot[51]);
    constexpr u64 kIntType = 0xC8E8D0B1A899ECFEull;
    for (const u64 name : {0x1757E34CFEE649ull, 0x3A836AFE4672AF48ull}) {
        int value = kPoisonInt;
        const int found = metadata(static_cast<i64>(name), static_cast<i64>(kIntType), &value);
        report("slot 51 metadata answers its int keys with 0, as 390 of 567 modules do", found == 1 && value == 0,
               "returned " + std::to_string(found) + ", value " + std::to_string(value));
    }
    int untouched = kPoisonInt;
    report("slot 51 metadata refuses an unknown key without writing",
           metadata(0x0123456789ABCDEFll, static_cast<i64>(kIntType), &untouched) == 0 && untouched == kPoisonInt, "");

    const i64 unknown_function = 0x0123456789ABCDEFll;
    report("slot 17 function_exists(unknown) is false",
           !reinterpret_cast<bool (*)(u64)>(b.slot[17])(static_cast<u64>(unknown_function)), "");
    report("slot 18 function_num_params(unknown) is 0",
           reinterpret_cast<u64 (*)(u64)>(b.slot[18])(static_cast<u64>(unknown_function)) == 0, "");
    report("slot 19 function_param_name(unknown) is ~0",
           reinterpret_cast<u64 (*)(u64, u64)>(b.slot[19])(static_cast<u64>(unknown_function), 0) == ~u64{0}, "");
    report("slot 20 function_param_type(unknown) is ~0",
           reinterpret_cast<u64 (*)(u64, u64)>(b.slot[20])(static_cast<u64>(unknown_function), 0) == ~u64{0}, "");

    const int thread_count = reinterpret_cast<int (*)()>(b.slot[43])();
    const int thread_data_count = reinterpret_cast<int (*)()>(b.slot[44])();
    report("slots 43/44 thread and thread-data counts are positive", thread_count > 0 && thread_data_count > 0,
           std::to_string(thread_count) + " / " + std::to_string(thread_data_count));

    // The lifecycle as the engine runs it: allocate, query, save and load, stop, shut down.
    HostGraph g{};
    g.name = "host";
    g.alloc = reinterpret_cast<void*>(&host_alloc);
    g.free_ = reinterpret_cast<void*>(&host_free);
    g.nodesize = 256;
    g.seed = 0x5EED;
    g.gametime = 1'000'000;
    using GraphFn = void (*)(HostGraph*);
    reinterpret_cast<GraphFn>(b.slot[4])(&g);
    report("slot 4 init_allocate allocates the data, threads and thread data",
           g.data != nullptr && g.threads != nullptr && g.threaddata != nullptr, std::to_string(g_live_blocks.size()) + " block(s)");

    using GroupFn = void (*)(HostGraph*, i64);
    reinterpret_cast<void (*)(HostGraph*, i64, i64)>(b.slot[26])(&g, 5, 7);
    reinterpret_cast<GroupFn>(b.slot[27])(&g, 7);
    reinterpret_cast<GroupFn>(b.slot[30])(&g, 7);

    std::vector<char> save(1 << 16, static_cast<char>(0xCD));
    int saved = kPoisonInt;
    using SaveFn = void (*)(HostGraph*, char*, int*);
    reinterpret_cast<SaveFn>(b.slot[13])(&g, save.data(), &saved);
    report("slot 13 save writes a version-1 buffer and its size",
           saved > 5 && saved <= static_cast<int>(save.size()) && save[0] == 1,
           saved == kPoisonInt ? "size left unwritten" : std::to_string(saved) + " B");
    g.seed = 0;
    int loaded = kPoisonInt;
    if (saved > 5 && saved <= static_cast<int>(save.size())) {
        reinterpret_cast<SaveFn>(b.slot[14])(&g, save.data(), &loaded);
    }
    report("slot 14 load consumes what save wrote and restores the seed", loaded == saved && g.seed == 0x5EED,
           loaded == kPoisonInt ? "size left unwritten" : std::to_string(loaded) + " B");

    reinterpret_cast<GraphFn>(b.slot[9])(&g);
    report("slot 9 stop leaves the graph not aborting", !g.aborting && g.gametime == 1'000'000, "");
    reinterpret_cast<GraphFn>(b.slot[10])(&g);
    report("slot 10 shutdown frees every block and clears the graph's pointers",
           g_live_blocks.empty() && g.data == nullptr && g.threads == nullptr && g.threaddata == nullptr && !g.shuttingdown,
           std::to_string(g_live_blocks.size()) + " block(s) still live");
}

}  // namespace

// SV1: an EXPORTED module, loaded and bound the way the engine binds a stock script: the one export,
// setup_bindings, called with the engine's slots filled. It must fill exactly its 35 slots with
// addresses inside its own image and ask the node registry for exactly the graph's node types.
namespace {

Bindings recording_bindings() {
    Bindings b{};
    b.slot[0] = reinterpret_cast<void*>(&our_lookup);
    b.slot[1] = reinterpret_cast<void*>(&our_exprlookup);
    b.slot[2] = reinterpret_cast<void*>(&our_lookupdata);
    b.slot[3] = reinterpret_cast<void*>(&our_exprbind);
    b.slot[12] = reinterpret_cast<void*>(&our_writelog);
    b.slot[52] = reinterpret_cast<void*>(&our_nodeexecuted);
    b.slot[53] = reinterpret_cast<void*>(&our_threadfinished);
    return b;
}

}  // namespace

int run_host_load(int argc, char** argv) {
    // --carried: a stock module carried unchanged from a shipped level. RAD's compiler asks the
    // expression registry for its inlined expressions too, so a carried module's lookups are listed,
    // not judged.
    const bool carried = argc > 3 && std::strcmp(argv[3], "--carried") == 0;
    const int  first_node = carried ? 4 : 3;
    if (argc < first_node) {
        std::printf("usage: mod_load --host-load <catalog-dir> <dll> [--carried] [NodeClass|ExpressionClass]...\n");
        return 2;
    }
    const fs::path catalog = argv[1];
    const fs::path dll = argv[2];
    std::map<std::string, u64> hash_of;
    std::set<u64> expression_hashes;
    for (const auto& r : read_tsv(catalog / "SCRIPT_TYPE_CATALOG.tsv")) {
        if (r.size() < 3 || r[0] == "name") continue;
        const u64 h = std::strtoull(r[1].c_str(), nullptr, 16);
        hash_of[upper(r[0])] = h;   // GeneratedModule::types spells classes as the DLL does: upper case
        if (r[2] == "expression") expression_hashes.insert(h);
    }
    // Shipped modules bind some classes under another registered class's hash (DebugPrintErrorNode and
    // DebugPrintWarningNode bind as DebugPrintNode), and codegen names such a class as the module does.
    std::set<u64> registered;
    for (const auto& [name, h] : hash_of) registered.insert(h);
    for (const auto& r : read_tsv(catalog / "DLL_BIND_TYPES.tsv")) {
        if (r.size() < 2 || r[0] == "class") continue;
        const u64 h = std::strtoull(r[1].c_str(), nullptr, 16);
        if (registered.count(h) != 0) hash_of.emplace(upper(r[0]), h);
    }
    std::map<std::string, std::vector<std::pair<int, std::pair<std::string, int>>>> bind_ports;
    for (const auto& r : read_tsv(catalog / "DLL_BIND_PORTS.tsv")) {
        if (r.size() >= 6 && r[0] != "class") bind_ports[r[0]].push_back({std::atoi(r[5].c_str()), {r[1], std::atoi(r[2].c_str())}});
    }
    // The outputs each listed expression's shipped `Bind` declares, in declaration order.
    std::map<u64, std::vector<std::pair<std::string, int>>> outputs_of;
    std::set<u64> expected, expected_expressions;
    for (int i = first_node; i < argc; ++i) {
        const auto h = hash_of.find(upper(argv[i]));
        report("class is in the catalogue", h != hash_of.end(), argv[i]);
        if (h == hash_of.end()) continue;
        if (expression_hashes.count(h->second) == 0) {
            expected.insert(h->second);
            continue;
        }
        expected_expressions.insert(h->second);
        auto ports = bind_ports[upper(argv[i])];
        std::stable_sort(ports.begin(), ports.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        for (const auto& p : ports) outputs_of[h->second].push_back(p.second);
    }

    std::ifstream in(dll, std::ios::binary);
    const std::vector<echo::u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const echo::Status pe = es::pe_validate(bytes, dll.filename().string());
    report("pe_validate (setup_bindings is the sole export)", pe.ok(),
           pe.ok() ? std::to_string(bytes.size()) + " B" : pe.diagnostics().front().message);

    const HMODULE h = LoadLibraryW(dll.wstring().c_str());
    report("module LOADS", h != nullptr, h ? "" : "GetLastError=" + std::to_string(GetLastError()));
    if (h == nullptr) return 1;
    using SetupFn = void(__fastcall*)(Bindings*);
    const auto setup = reinterpret_cast<SetupFn>(GetProcAddress(h, "setup_bindings"));
    report("setup_bindings resolved by name", setup != nullptr, "");
    if (setup == nullptr) return 1;

    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(h);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(reinterpret_cast<const char*>(h) + dos->e_lfanew);
    const auto base = reinterpret_cast<std::uintptr_t>(h);
    const std::uintptr_t end = base + nt->OptionalHeader.SizeOfImage;

    Bindings b = recording_bindings();
    const Bindings engine_side = b;
    setup(&b);

    int filled = 0, inside = 0, engine_kept = 0, engine_slots = 0;
    for (int i = 0; i < 60; ++i) {
        const bool engine = i <= 3 || i == 12 || (i >= 31 && i <= 42) || i == 52 || i == 53;
        if (engine) {
            ++engine_slots;
            engine_kept += b.slot[i] == engine_side.slot[i];
            continue;
        }
        if (b.slot[i] == nullptr) continue;
        ++filled;
        const auto at = reinterpret_cast<std::uintptr_t>(b.slot[i]);
        inside += at >= base && at < end;
    }
    report("setup_bindings filled the DLL's slots", filled == 35, std::to_string(filled) + " of 35");
    report("every filled slot points into our image", inside == filled, std::to_string(inside) + " of " + std::to_string(filled));
    report("the engine's slots are left as the engine set them", engine_kept == engine_slots,
           std::to_string(engine_kept) + " of " + std::to_string(engine_slots));

    const std::set<u64> asked(g_lookup_calls.begin(), g_lookup_calls.end());
    std::string names;
    for (const u64 t : g_lookup_calls) {
        std::string n = "?";
        for (const auto& [k, v] : hash_of) if (v == t) n = k;
        char hex[24];
        std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(t));
        names += " " + n + "(" + hex + ")";
    }
    report("node registry asked for exactly the graph's types", asked == expected, std::to_string(g_lookup_calls.size()) + " lookup(s):" + names);
    std::string ports;
    bool ports_resolved = true;
    for (const BindCall& c : g_bind_calls) {
        ports += " " + c.port + "/" + std::to_string(c.code);
        ports_resolved &= c.resolved;
    }
    report("ports declared through lookupdata, each resolved", (expected.empty() || !g_bind_calls.empty()) && ports_resolved, std::to_string(g_bind_calls.size()) + ":" + ports);
    if (carried) {
        std::printf("%-46s INFO      %zu expression lookup(s) (carried stock module)\n", "expression registry use", g_exprlookup_calls.size());
    } else {
        const std::set<u64> asked_expressions(g_exprlookup_calls.begin(), g_exprlookup_calls.end());
        report("expression registry asked for exactly the graph's", asked_expressions == expected_expressions,
               std::to_string(g_exprlookup_calls.size()) + " expression lookup(s) for " +
                   std::to_string(expected_expressions.size()) + " class(es)");
        for (const auto& [typehash, outputs] : outputs_of) {
            std::vector<std::pair<std::string, int>> bound;
            bool resolved = true;
            for (const BindCall& c : g_exprbind_calls) {
                if (c.typehash != typehash) continue;
                bound.push_back({c.port, c.code});
                resolved &= c.resolved;
            }
            std::string detail;
            for (const auto& [k, v] : hash_of) if (v == typehash) detail = k + ":";
            for (const auto& [port, code] : bound) detail += " " + port + "/" + std::to_string(code);
            report("expression outputs bound as its shipped Bind", bound == outputs && resolved,
                   resolved ? detail : detail + " (a null offset or setter out-parameter)");
        }
    }
    if (filled == 35 && inside == filled) check_slot_calls(b, base, end);
    FreeLibrary(h);
    std::printf("HOST-LOAD %s: %s (%d failed)\n", dll.filename().string().c_str(), failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}


std::vector<BoundPort> capture_bound_ports(const fs::path& dll, std::string& error) {
    g_lookup_calls.clear();
    g_bind_calls.clear();
    g_exprlookup_calls.clear();
    g_exprbind_calls.clear();
    std::vector<BoundPort> out;
    const HMODULE h = LoadLibraryW(dll.wstring().c_str());
    if (h == nullptr) {
        error = "the module does not load: GetLastError=" + std::to_string(GetLastError());
        return out;
    }
    using SetupFn = void(__fastcall*)(Bindings*);
    if (const auto setup = reinterpret_cast<SetupFn>(GetProcAddress(h, "setup_bindings"))) {
        Bindings b = recording_bindings();
        setup(&b);
        for (const BindCall& c : g_bind_calls) out.push_back({c.typehash, c.port, c.code, false, c.resolved});
        for (const BindCall& c : g_exprbind_calls) out.push_back({c.typehash, c.port, c.code, true, c.resolved});
    } else {
        error = "no setup_bindings export";
    }
    FreeLibrary(h);
    return out;
}
