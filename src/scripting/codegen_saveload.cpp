// save_graph / load_graph: the byte stream the engine keeps for a script across a checkpoint or a
// net rejoin (CScriptCS SaveLoad: at most 786432 bytes, and a load must consume exactly the bytes the
// save wrote or the engine reports the script corrupted). The format is stock's, read from the
// shipped save_graph / load_graph / allocate_thread / load_function_data in the shipped modules (all 567):
//
//   u8 version 1, u32 seed
//   17 sections, each u32 count then entries {u64 key, value}: events, delegate groups, variable
//     delegate groups, function semaphores, limits, shuffles, real, real2, real3, real4, rotation,
//     int, symbol, soundsymbol, flag (1 byte), string (text and NUL), actor (24 bytes)
//   u32 count, then 161 bytes per running thread that no timeline or spawn owns (while and for-loop
//     sentinels in slots of their own), and 12 more (index, node state) for a thread on a for loop
//   u32 count, then per live thread data: userdata, refcount less its timeline owners, 8 sections
//     (while counters, for-loop counters, six empty)
//   for every thread parked on a call node, its call's sentinel, function name and parameter block
//   for every thread parked on an external-call node, the node buffer's first 56 bytes
//
// Pointers travel as keys or thread indices and times as offsets from the graph clock, so a save
// loads into a fresh graph of the same script, ours or stock's.

#include "codegen_internal.hpp"
#include <echo/scripting/lift_switches.hpp>

#include <algorithm>
#include <set>
#include <sstream>

namespace echo::script::detail {
namespace {

struct ValueSection {
    VarKind  kind;
    unsigned size;
};
// The value sections after limits and shuffles, in stream order.
constexpr ValueSection kValueSections[] = {
    {VarKind::Real, 4},     {VarKind::Real2, 8},  {VarKind::Real3, 12},       {VarKind::Real4, 16},
    {VarKind::Rotation, 16}, {VarKind::Int, 4},   {VarKind::Symbol, 8},       {VarKind::SoundSymbol, 4},
    {VarKind::Flag, 1},     {VarKind::String, 0}, {VarKind::Actor, 24},
};

}  // namespace

std::string semaphore_member(u64 function) {
    char b[40];
    std::snprintf(b, sizeof(b), "function_semaphor_%016llx", static_cast<unsigned long long>(function));
    return b;
}

std::string full_semaphore_member(u64 function) {
    char b[56];
    std::snprintf(b, sizeof(b), "function_out_of_memory_semaphor_%016llx", static_cast<unsigned long long>(function));
    return b;
}

namespace {

// `bool name(i64 v)`: true for exactly the listed values.
void emit_membership(std::ostream& o, const char* name, const std::vector<u64>& values) {
    o << "static bool " << name << "(u64 v) {\n";
    if (values.empty()) o << "    (void)v;\n    return false;\n";
    else {
        o << "    return";
        for (std::size_t i = 0; i < values.size(); ++i) o << (i ? " ||" : "") << " v == " << hex_u64(values[i]);
        o << ";\n";
    }
    o << "}\n";
}

void emit_helpers(std::ostream& o, u32 threads, bool actor_name_arguments) {
    o << "static void put_bytes(char*& p, const void* v, int n) { copy_bytes(p, v, n); p += n; }\n"
      << "static void put_i32(char*& p, int v) { put_bytes(p, &v, 4); }\n"
      << "static void put_u64(char*& p, u64 v) { put_bytes(p, &v, 8); }\n"
      << "static void put_i64(char*& p, i64 v) { put_bytes(p, &v, 8); }\n"
      << "static void put_text(char*& p, const char* s) {\n"
      << "    for (int n = 0; n < 63 && s[n] != 0; ++n) *p++ = s[n];\n"
      << "    *p++ = 0;\n"
      << "}\n"
      << "static int read_i32(const char* p) { int v; copy_bytes(&v, p, 4); return v; }\n"
      << "static u64 read_u64(const char* p) { u64 v; copy_bytes(&v, p, 8); return v; }\n"
      << "static i64 read_i64(const char* p) { i64 v; copy_bytes(&v, p, 8); return v; }\n"
      << "static void read_text(char* dst, const char* src) {\n"
      << "    int n = 0;\n"
      << "    for (; n < 63 && src[n] != 0; ++n) dst[n] = src[n];\n"
      << "    dst[n] = 0;\n"
      << "}\n"
      // stock's load steps past a string by its code point count plus one, not its byte length
      << "static const char* skip_text(const char* text) {\n"
      << "    const unsigned char* s = reinterpret_cast<const unsigned char*>(text);\n"
      << "    int points = 0;\n"
      << "    while (points < 64 && *s != 0) {\n"
      << "        int width = 1;\n"
      << "        if ((*s & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) width = 3;\n"
      << "        else if ((*s & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) width = 2;\n"
      << "        ++points;\n"
      << "        s += width;\n"
      << "    }\n"
      << "    return text + points + 1;\n"
      << "}\n"
      << "static bool saved_thread(const EXECUTION_THREAD& t) { return t.currentnode != -1 && t.timeline_sentinel == nullptr; }\n"
      << "static i64 thread_of_buffer(EXECUTION_GRAPH* g, const void* p, int offset) {\n"
      << "    if (p == nullptr) return -1;\n"
      << "    for (int k = 0; k < " << threads << "; ++k) {\n"
      << "        if (static_cast<const char*>(g->threads[k].nodebuffer) + offset == p) return k;\n"
      << "    }\n"
      << "    return -1;\n"
      << "}\n"
      // allocate_thread's shape: the asked slot when it is free, else the first free one
      << "static EXECUTION_THREAD* restore_thread(EXECUTION_GRAPH* g, int at) {\n"
      << "    if (at < 0 || at >= " << threads << " || g->threads[at].currentnode != -1) {\n"
      << "        at = 0;\n"
      << "        while (at < " << threads << " && g->threads[at].currentnode != -1) ++at;\n"
      << "        if (at == " << threads << ") return nullptr;\n"
      << "    }\n"
      << "    EXECUTION_THREAD& t = g->threads[at];\n"
      << "    t.spawntime = t.timelinestarttime = t.starttime = g->gametime;\n"
      << "    t.endtime = 0;\n"
      << "    t.overridetime = -1;\n"
      << "    t.nodestate = 0;\n"
      << "    t.spawnedthread = -1;\n"
      << "    t.timeline_sentinel = t.event_sentinel = t.function_complete_sentinel = nullptr;\n"
      << "    t.function_semaphor_sentinel = t.while_sentinel = t.forloop_sentinel = nullptr;\n"
      << "    t.repeat_sentinel = t.r15playcinobjective_sentinel = nullptr;\n"
      << "    t.iteratorcount = 0;\n"
      << "    t.rootexternalfunctioncallmemslot = -1;\n"
      << "    t.externalfunctioncallmemslot = -1;\n"
      << "    t.functioncalldata = nullptr;\n"
      << "    t.manualupdate = t.fastforward = t.initializeinprogress = t.needsdelayinit = false;\n"
      << "    t.updategroup = -1;\n"
      << "    t.threadindex = at;\n"
      << "    return &t;\n"
      << "}\n"
      // load_function_data: a call into one of this script's functions carries its arguments
      << "static int argument_size(u64 type) {\n"
      << "    switch (type) {\n"
      << "    case 0x41D2D429082A0919ULL: return 64;\n"
      << "    case 0xC8E8D0B1A899ECFEULL: case 0xC8C33E4828761FBCULL: case 0xC9B9CF7ABAD53918ULL: return 4;\n"
      << "    case 0xE32DC7C8DC8E48E2ULL: case 0x41D2D42417210812ULL: return 8;\n"
      << "    case 0xE32DC7C8DC8E48E3ULL: return 12;\n"
      << "    case 0xE32DC7C8DC8E48E4ULL: case 0x24E280163DF68B68ULL: return 16;\n"
      << "    case 0xC8C33E483C7F1FB7ULL: return 1;\n"
      << "    case 0xE32DC7DBDA9B4BA2ULL: return 24;\n"
      << "    case 0x1EF60D6CAA3AE73AULL: return 32;\n"
      << (actor_name_arguments ? "    case " + hex_u64(kActorNameTypehash) + ": return 8;\n" : std::string())
      << "    default: return 0;\n"
      << "    }\n"
      << "}\n";
}

}  // namespace

std::vector<std::string> save_section_keys(const ScriptGraph& graph, const FlowPlan& flow, const VariablePlan& vars) {
    std::vector<std::string> keys;
    const auto counters_in = [&](bool grouped, bool variable) {
        return std::any_of(flow.saved_counters.begin(), flow.saved_counters.end(), [&](const FlowPlan::SavedCounter& c) {
            return (c.group != 0) == grouped && c.variable == variable;
        });
    };
    if (counters_in(false, false)) keys.push_back("save:events");
    if (counters_in(true, false)) keys.push_back("save:delegates");
    if (counters_in(true, true)) keys.push_back("save:variable_delegates");
    if (!graph.functions.empty()) keys.push_back("save:semaphores");
    if (!flow.while_nodes.empty()) keys.push_back("save:while_counters");
    if (!flow.forloop_nodes.empty()) keys.push_back("save:forloop_counters");
    if (!flow.repeat_nodes.empty()) keys.push_back("save:repeat_counters");
    if (!flow.join_nodes.empty()) keys.push_back("save:join_counters");
    if (!flow.limit_nodes.empty()) keys.push_back("save:limits");
    if (!flow.shuffles.empty()) keys.push_back("save:shuffles");
    for (const ValueSection& s : kValueSections) {
        const bool saved = std::any_of(vars.saved.begin(), vars.saved.end(), [&](const VariablePlan::Saved& v) { return v.kind == s.kind; });
        if (saved) keys.push_back("save:var_k" + std::to_string(static_cast<int>(s.kind)));
    }
    return keys;
}

std::string emit_save_load(const ScriptGraph& graph, const FlowPlan& flow, const VariablePlan& vars) {
    const u32 threads = flow.thread_count;
    const u32 thread_data = flow.thread_data_count;
    std::vector<u64> call_nodes, external_calls, functions;
    for (const NodeInstance& n : graph.nodes) {
        if (n.type_class == "FLOW_CALLFUNCTION") call_nodes.push_back(n.id.raw);
        if (n.type_class == "FLOW_CALLEXTERNAL") external_calls.push_back(n.id.raw);
    }
    std::set<u64> full;   // the functions that start past their limit
    bool actor_name_arguments = false;
    for (const FunctionDefinition& f : graph.functions) {
        functions.push_back(f.name_hash);
        if (f.full_k != 0) full.insert(f.name_hash);
        actor_name_arguments = actor_name_arguments || std::ranges::any_of(f.params, &FunctionParam::actor_name);
    }
    std::vector<const FlowPlan::SavedCounter*> events;
    std::vector<u64> groups, variable_groups;   // in first-listed order
    for (const FlowPlan::SavedCounter& c : flow.saved_counters) {
        std::vector<u64>& section = c.variable ? variable_groups : groups;
        if (c.group == 0) events.push_back(&c);
        else if (std::find(section.begin(), section.end(), c.group) == section.end()) section.push_back(c.group);
    }
    const auto in_group = [&](u64 group, bool variable) {
        std::vector<const FlowPlan::SavedCounter*> out;
        for (const FlowPlan::SavedCounter& c : flow.saved_counters) {
            if (c.group == group && c.variable == variable) out.push_back(&c);
        }
        return out;
    };
    const auto put_groups = [&](std::ostream& o, const std::vector<u64>& section, bool variable) {
        o << "    put_i32(p, " << section.size() << ");\n";
        for (u64 group : section) {
            const auto entries = in_group(group, variable);
            o << "    put_u64(p, " << hex_u64(group) << "); put_i32(p, " << entries.size() << ");\n";
            for (const FlowPlan::SavedCounter* c : entries) {
                o << "    put_u64(p, " << hex_u64(c->key) << "); put_i32(p, d->" << c->member << ");\n";
            }
        }
    };
    const auto load_groups = [&](std::ostream& o, const std::vector<u64>& section, bool variable) {
        o << "    n = read_i32(p);\n"
          << "    p += 4;\n"
          << "    for (int i = 0; i < n; ++i) {\n"
          << "        const u64 group = read_u64(p);\n"
          << "        (void)group;\n"
          << "        const int entries = read_i32(p + 8);\n"
          << "        p += 12;\n"
          << "        for (int k = 0; k < entries; ++k, p += 12) {\n"
          << "            const u64 key = read_u64(p);\n"
          << "            (void)key;\n";
        for (u64 group : section) {
            for (const FlowPlan::SavedCounter* c : in_group(group, variable)) {
                o << "            if (group == " << hex_u64(group) << " && key == " << hex_u64(c->key) << ") d->" << c->member
                  << " = read_i32(p + 8);\n";
            }
        }
        o << "        }\n"
          << "    }\n";
    };
    const auto of_kind = [&](VarKind k) {
        std::vector<const VariablePlan::Saved*> out;
        for (const VariablePlan::Saved& v : vars.saved) {
            if (v.kind == k) out.push_back(&v);
        }
        // A second start's semaphore is an entry the section's count leaves out, so a load reads what follows out of
        // step and the order shows: stock's, ascending signed name hash.
        if (!full.empty() && !lift_kind_off("codegen_saved_in_stock_order"))
            std::ranges::stable_sort(out, {}, [](const VariablePlan::Saved* v) { return static_cast<i64>(v->name_hash); });
        return out;
    };

    std::ostringstream o;
    emit_helpers(o, threads, actor_name_arguments);
    emit_membership(o, "is_call_node", call_nodes);
    emit_membership(o, "is_own_function", functions);
    emit_membership(o, "is_external_call", external_calls);
    // stock parks a thread on a repeat as on a for loop: the node buffer's int and the node state follow its record
    std::vector<u64> loop_parks = flow.forloop_nodes;
    loop_parks.insert(loop_parks.end(), flow.repeat_nodes.begin(), flow.repeat_nodes.end());
    emit_membership(o, "parks_loop_state", loop_parks);

    // A call into one of this script's functions saves its parameter block as {name, type, value}
    // per parameter (stock's save_function_data / load_function_data). The block's layout is the
    // callee's funcdata struct: the same member types in the same order.
    std::ostringstream put_args, load_args;
    for (std::size_t i = 0; i < graph.functions.size(); ++i) {
        const FunctionDefinition& f = graph.functions[i];
        const std::string block = "savedargs_" + std::to_string(i);
        if (!f.params.empty()) {
            o << "struct " << block << " {";
            for (std::size_t k = 0; k < f.params.size(); ++k) o << " " << var_ctype(f.params[k].kind) << " m" << k << ";";
            o << " };\n";
        }
        put_args << "    if (f == " << hex_u64(f.name_hash) << ") {\n"
                 << "        put_u64(p, " << f.params.size() << ");\n";
        for (std::size_t k = 0; k < f.params.size(); ++k) {
            const FunctionParam& prm = f.params[k];
            const std::string member = "->m" + std::to_string(k);
            put_args << "        put_u64(p, " << hex_u64(prm.name) << "); put_u64(p, " << hex_u64(param_typehash(prm))
                     << "); put_bytes(p, &reinterpret_cast<const " << block << "*>(block)" << member << ", "
                     << var_size(prm.kind) << ");\n";
            load_args << "        if (f == " << hex_u64(f.name_hash) << " && name == " << hex_u64(prm.name)
                      << " && type == " << hex_u64(param_typehash(prm)) << ") copy_bytes(&reinterpret_cast<" << block
                      << "*>(block)" << member << ", p, "
                      << var_size(prm.kind) << ");\n";
        }
        put_args << "        return;\n    }\n";
    }
    o << "static void put_call_arguments(char*& p, u64 f, const char* block) {\n"
      << "    (void)block;\n"
      << put_args.str()
      << "    put_u64(p, 0);\n"
      << "}\n"
      << "static const char* load_call_arguments(const char* p, u64 f, char* block) {\n"
      << "    (void)f; (void)block;\n"
      << "    u64 count = read_u64(p);\n"
      << "    p += 8;\n"
      << "    for (; count != 0; --count) {\n"
      << "        const u64 name = read_u64(p), type = read_u64(p + 8);\n"
      << "        (void)name;\n"
      << "        p += 16;\n"
      << load_args.str()
      << "        p += argument_size(type);\n"
      << "    }\n"
      << "    return p;\n"
      << "}\n";

    o << "static void save_graph(EXECUTION_GRAPH* g, char* buffer, int* size) {\n"
      << "    EXECUTION_DATA* d = g->data;\n"
      << "    (void)d;\n"
      << "    EXECUTION_THREAD_DATA* td = static_cast<EXECUTION_THREAD_DATA*>(g->threaddata);\n"
      << "    char* p = buffer;\n"
      << "    *p++ = 1;\n"
      << "    put_i32(p, g->seed);\n"
      << "    put_i32(p, " << events.size() << ");\n";
    for (const FlowPlan::SavedCounter* c : events) {
        o << "    put_u64(p, " << hex_u64(c->key) << "); put_i32(p, d->" << c->member << ");\n";
    }
    put_groups(o, groups, false);
    put_groups(o, variable_groups, true);
    o << "    put_i32(p, " << functions.size() << ");\n";
    for (u64 f : functions) {
        o << "    put_u64(p, " << hex_u64(f) << "); put_i32(p, d->" << semaphore_member(f) << ");\n";
        if (full.contains(f)) o << "    put_u64(p, " << hex_u64(f) << "); put_i32(p, d->" << full_semaphore_member(f) << ");\n";
    }
    // limits, then shuffles: each its id, the exits dealt this round in order, and the generator's state
    o << "    put_i32(p, " << flow.limit_nodes.size() << ");\n";
    for (u64 l : flow.limit_nodes) o << "    put_u64(p, " << hex_u64(l) << "); put_i32(p, d->" << limit_counter(l) << ");\n";
    o << "    put_i32(p, " << flow.shuffles.size() << ");\n";
    for (const FlowPlan::Shuffle& s : flow.shuffles) {
        if (s.count == 1) {   // it has no state
            o << "    put_u64(p, " << hex_u64(s.node) << "); put_i32(p, 0); put_i32(p, 0);\n";
            continue;
        }
        const std::string idx = "d->" + shuffle_member("idx", s.node);
        o << "    put_u64(p, " << hex_u64(s.node) << "); put_i32(p, " << idx << ");\n"
          << "    for (int i = 0; i < " << idx << "; ++i) put_i32(p, d->" << shuffle_member("out", s.node) << "[i]);\n"
          << "    put_i32(p, static_cast<int>(d->" << shuffle_member("rng", s.node) << ".state));\n";
    }
    for (const ValueSection& s : kValueSections) {
        const auto list = of_kind(s.kind);
        o << "    put_i32(p, " << list.size() << ");\n";
        for (const VariablePlan::Saved* v : list) {
            o << "    put_u64(p, " << hex_u64(v->name_hash) << "); ";
            if (s.kind == VarKind::String) o << "put_text(p, d->" << v->member << ".data);\n";
            else o << "put_bytes(p, &d->" << v->member << ", " << s.size << ");\n";
        }
    }
    o << "    int live = 0;\n"
      << "    for (int i = 0; i < " << threads << "; ++i) live += saved_thread(g->threads[i]);\n"
      << "    put_i32(p, live);\n"
      << "    for (int i = 0; i < " << threads << "; ++i) {\n"
      << "        const EXECUTION_THREAD& t = g->threads[i];\n"
      << "        if (!saved_thread(t)) continue;\n"
      << "        int data = 0;\n"
      << "        for (int k = 0; k < " << thread_data << "; ++k) {\n"
      << "            if (td[k].refcount__ == 0) continue;\n"
      << "            if (t.data == &td[k]) break;\n"
      << "            ++data;\n"
      << "        }\n"
      << "        u64 event = ~0ULL, delegate_event = ~0ULL, while_loop = ~0ULL, for_loop = ~0ULL, repeat_loop = ~0ULL, semaphore = ~0ULL;\n";
    for (const FlowPlan::SavedCounter& c : flow.saved_counters) {
        o << "        if (t.event_sentinel == &d->" << c.member << ") ";
        if (c.group == 0) o << "event = " << hex_u64(c.key) << ";\n";
        else o << "{ event = " << hex_u64(c.group) << "; delegate_event = " << hex_u64(c.key) << "; }\n";
    }
    for (u64 w : flow.while_nodes) {
        o << "        if (t.data && t.while_sentinel == &t.data->" << while_counter(w) << ") while_loop = " << hex_u64(w) << ";\n";
    }
    for (u64 f : flow.forloop_nodes) {
        o << "        if (t.data && t.forloop_sentinel == &t.data->" << forloop_counter(f) << ") for_loop = " << hex_u64(f) << ";\n";
    }
    for (u64 r : flow.repeat_nodes) {
        o << "        if (t.data && t.repeat_sentinel == &t.data->" << repeat_counter(r) << ") repeat_loop = " << hex_u64(r) << ";\n";
    }
    if (!full.empty()) o << "        u64 full_semaphore = ~0ULL;\n";
    for (u64 f : functions) {
        o << "        if (t.function_semaphor_sentinel == &d->" << semaphore_member(f) << ") semaphore = " << hex_u64(f) << ";\n";
        if (full.contains(f)) o << "        if (t.function_semaphor_sentinel == &d->" << full_semaphore_member(f) << ") full_semaphore = " << hex_u64(f) << ";\n";
    }
    o << "        put_i32(p, i);\n"
      << "        put_i32(p, data);\n"
      << "        put_i64(p, t.currentnode);\n"
      << "        put_i64(p, g->gametime - t.spawntime);\n"
      << "        put_i64(p, g->gametime - t.timelinestarttime);\n"
      << "        put_i64(p, g->gametime - t.starttime);\n"
      << "        put_u64(p, event);\n"
      << "        put_u64(p, delegate_event);\n"
      << "        put_u64(p, while_loop);\n"
      << "        put_u64(p, for_loop);\n"
      << "        put_u64(p, repeat_loop);\n"
      << "        for (int k = 0; k < 2; ++k) put_i64(p, -1);\n"
      << "        put_u64(p, semaphore);\n"
      << (full.empty() ? "        put_i64(p, -1);\n" : "        put_u64(p, full_semaphore);\n")
      << "        put_i64(p, thread_of_buffer(g, t.function_complete_sentinel, 0));\n"
      << "        put_i64(p, thread_of_buffer(g, t.functioncalldata, 16));\n"
      << "        put_i64(p, t.rootexternalfunctioncallmemslot);\n"
      << "        put_i64(p, t.externalfunctioncallmemslot);\n"
      << "        put_i64(p, t.updategroup);\n"
      << "        put_bytes(p, &t.manualupdate, 1);\n"
      << "        put_i64(p, t.spawnedthread);\n"
      << "        if (parks_loop_state(static_cast<u64>(t.currentnode))) {\n"
      << "            put_i32(p, *static_cast<const int*>(t.nodebuffer));\n"
      << "            put_i64(p, t.nodestate);\n"
      << "        }\n"
      << "    }\n"
      << "    int kept = 0;\n"
      << "    for (int k = 0; k < " << thread_data << "; ++k) kept += td[k].refcount__ != 0;\n"
      << "    put_i32(p, kept);\n"
      << "    for (int k = 0; k < " << thread_data << "; ++k) {\n"
      << "        if (td[k].refcount__ == 0) continue;\n"
      << "        put_u64(p, reinterpret_cast<u64>(td[k].userdata__));\n"
      << "        int refs = td[k].refcount__;\n"
      << "        for (int i = 0; i < " << threads << "; ++i) {\n"
      << "            if (g->threads[i].data == &td[k] && g->threads[i].timeline_sentinel) --refs;\n"
      << "        }\n"
      << "        put_i32(p, refs);\n"
      << "        put_i32(p, " << flow.while_nodes.size() << ");\n";
    for (u64 w : flow.while_nodes) o << "        put_u64(p, " << hex_u64(w) << "); put_i32(p, td[k]." << while_counter(w) << ");\n";
    o << "        put_i32(p, " << flow.forloop_nodes.size() << ");\n";
    for (u64 f : flow.forloop_nodes) o << "        put_u64(p, " << hex_u64(f) << "); put_i32(p, td[k]." << forloop_counter(f) << ");\n";
    o << "        put_i32(p, " << flow.repeat_nodes.size() << ");\n";
    for (u64 r : flow.repeat_nodes) o << "        put_u64(p, " << hex_u64(r) << "); put_i32(p, td[k]." << repeat_counter(r) << ");\n";
    o << "        put_i32(p, " << flow.join_nodes.size() << ");\n";
    for (u64 j : flow.join_nodes) o << "        put_u64(p, " << hex_u64(j) << "); put_i32(p, td[k]." << join_counter(j) << ");\n";
    o << "        for (int s = 0; s < 4; ++s) put_i32(p, 0);\n"
      << "    }\n"
      << "    for (int i = 0; i < " << threads << "; ++i) {\n"
      << "        if (!is_call_node(static_cast<u64>(g->threads[i].currentnode))) continue;\n"
      << "        const char* nb = static_cast<const char*>(g->threads[i].nodebuffer);\n"
      << "        const u64 name = read_u64(nb + 8);\n"
      << "        put_i32(p, read_i32(nb));\n"
      << "        put_u64(p, name);\n"
      << "        if (is_own_function(name)) put_call_arguments(p, name, nb + 16);\n"
      << "    }\n"
      << "    for (int i = 0; i < " << threads << "; ++i) {\n"
      << "        if (is_external_call(static_cast<u64>(g->threads[i].currentnode))) put_bytes(p, g->threads[i].nodebuffer, 56);\n"
      << "    }\n"
      << "    *size = static_cast<int>(p - buffer);\n"
      << "}\n";

    o << "static void load_graph(EXECUTION_GRAPH* g, char* buffer, int* size) {\n"
      << "    if (buffer[0] != 1) return;\n"
      << "    EXECUTION_DATA* d = g->data;\n"
      << "    (void)d;\n"
      << "    EXECUTION_THREAD_DATA* td = static_cast<EXECUTION_THREAD_DATA*>(g->threaddata);\n"
      << "    g->seed = read_i32(buffer + 1);\n"
      << "    const char* p = buffer + 5;\n"
      << "    int n = read_i32(p);\n"
      << "    p += 4;\n"
      << "    for (int i = 0; i < n; ++i, p += 12) {\n"
      << "        const u64 key = read_u64(p);\n"
      << "        (void)key;\n";
    for (const FlowPlan::SavedCounter* c : events) {
        o << "        if (key == " << hex_u64(c->key) << ") d->" << c->member << " = read_i32(p + 8);\n";
    }
    o << "    }\n";
    load_groups(o, groups, false);
    load_groups(o, variable_groups, true);
    o << "    n = read_i32(p);\n"
      << "    p += 4;\n"
      << "    for (int i = 0; i < n; ++i, p += 12) {\n"
      << "        const u64 key = read_u64(p);\n"
      << "        (void)key;\n";
    for (u64 f : functions) {
        o << "        if (key == " << hex_u64(f) << ") d->" << semaphore_member(f) << " = read_i32(p + 8);\n";
        if (!full.contains(f)) continue;
        o << "        if (key == " << hex_u64(f) << ") {\n"
          << "            p += 12;\n"
          << "            d->" << full_semaphore_member(f) << " = read_i32(p + 8);\n"
          << "        }\n";
    }
    o << "    }\n"
      << "    n = read_i32(p);\n"
      << "    p += 4;\n";
    if (flow.limit_nodes.empty()) {
        o << "    if (n > 0) p += 12 * n;\n";
    } else {
        o << "    for (int i = 0; i < n; ++i, p += 12) {\n"
          << "        const u64 key = read_u64(p);\n";
        for (u64 l : flow.limit_nodes) o << "        if (key == " << hex_u64(l) << ") d->" << limit_counter(l) << " = read_i32(p + 8);\n";
        o << "    }\n";
    }
    o << "    n = read_i32(p);\n"
      << "    p += 4;\n"
      << "    for (int i = 0; i < n; ++i) {\n"
      << "        const u64 key = read_u64(p);\n"
      << "        const int dealt = read_i32(p + 8);\n"
      << "        const char* saved = p + 12;\n"
      << "        const unsigned state = static_cast<unsigned>(read_i32(saved + 4 * dealt));\n"
      << "        p = saved + 4 * (dealt + 1);\n"
      << "        (void)key; (void)state;\n";
    // stock's load: each saved exit is swapped to the front of the fresh deal, in saved order
    for (const FlowPlan::Shuffle& s : flow.shuffles) {
        if (s.count == 1) continue;
        const std::string out = "d->" + shuffle_member("out", s.node);
        o << "        if (key == " << hex_u64(s.node) << ") {\n"
          << "            int placed = 0;\n"
          << "            for (int k = 0; k < dealt; ++k) {\n"
          << "                const int exit = read_i32(saved + 4 * k);\n"
          << "                for (int j = 0; j < " << s.count << "; ++j) {\n"
          << "                    if (" << out << "[j] != exit) continue;\n"
          << "                    " << out << "[j] = " << out << "[placed];\n"
          << "                    " << out << "[placed] = exit;\n"
          << "                    if (++placed >= " << s.count << ") break;\n"
          << "                }\n"
          << "            }\n"
          << "            d->" << shuffle_member("idx", s.node) << " = placed;\n"
          << "            if (state) d->" << shuffle_member("rng", s.node) << ".state = state;\n"
          << "        }\n";
    }
    o << "    }\n";
    for (const ValueSection& s : kValueSections) {
        const auto list = of_kind(s.kind);
        o << "    n = read_i32(p);\n"
          << "    p += 4;\n";
        if (s.kind == VarKind::String) {
            o << "    for (int i = 0; i < n; ++i) {\n"
              << "        const u64 key = read_u64(p);\n"
              << "        (void)key;\n";
            for (const VariablePlan::Saved* v : list) {
                o << "        if (key == " << hex_u64(v->name_hash) << ") read_text(d->" << v->member << ".data, p + 8);\n";
            }
            o << "        p = skip_text(p + 8);\n"
              << "    }\n";
            continue;
        }
        const unsigned stride = 8 + s.size;
        // stock's load_graph reads past its rotation entries, so a rotation keeps its initialize_graph default
        // (613c0c2d: the same stream bytes, and stock's loaded rotation is 0,0,1,0 where ours was the saved one)
        const bool skipped = s.kind == VarKind::Rotation && !lift_kind_off("codegen_rotation_load_skipped");
        if (list.empty() || skipped) {
            o << "    if (n > 0) p += " << stride << " * n;\n";
            continue;
        }
        o << "    for (int i = 0; i < n; ++i, p += " << stride << ") {\n"
          << "        const u64 key = read_u64(p);\n";
        for (const VariablePlan::Saved* v : list) {
            o << "        if (key == " << hex_u64(v->name_hash) << ") ";
            if (s.kind == VarKind::Flag) o << "d->" << v->member << " = p[8] != 0;\n";
            else o << "copy_bytes(&d->" << v->member << ", p + 8, " << s.size << ");\n";
        }
        o << "    }\n";
    }
    o << "    n = read_i32(p);\n"
      << "    p += 4;\n"
      << "    if (n > " << threads << ") return;\n"
      // a thread parked on a for loop carries the loop's index and node state after its 161 bytes
      << "    int record = 161;\n"
      << "    for (int i = 0; i < n; ++i, p += record) {\n"
      << "        const bool on_forloop = parks_loop_state(read_u64(p + 8));\n"
      << "        record = on_forloop ? 173 : 161;\n"
      << "        EXECUTION_THREAD* t = restore_thread(g, read_i32(p));\n"
      << "        if (t == nullptr) continue;\n"
      << "        const int data = read_i32(p + 4);\n"
      << "        t->data = data >= 0 && data < " << thread_data << " ? &td[data] : nullptr;\n"
      << "        t->currentnode = read_i64(p + 8);\n"
      << "        t->spawntime = g->gametime - read_i64(p + 16);\n"
      << "        t->timelinestarttime = g->gametime - read_i64(p + 24);\n"
      << "        t->starttime = g->gametime - read_i64(p + 32);\n"
      << "        const u64 event = read_u64(p + 40), delegate_event = read_u64(p + 48);\n"
      << "        const u64 while_loop = read_u64(p + 56), for_loop = read_u64(p + 64), repeat_loop = read_u64(p + 72);\n"
      << "        const u64 semaphore = read_u64(p + 96);\n"
      << "        const i64 complete = read_i64(p + 112), calldata = read_i64(p + 120);\n"
      << "        (void)event; (void)delegate_event; (void)while_loop; (void)for_loop; (void)repeat_loop; (void)semaphore;\n"
      << "        t->rootexternalfunctioncallmemslot = read_i64(p + 128);\n"
      << "        t->externalfunctioncallmemslot = read_i64(p + 136);\n"
      << "        t->updategroup = read_i64(p + 144);\n"
      << "        copy_bytes(&t->manualupdate, p + 152, 1);\n"
      << "        t->spawnedthread = read_i64(p + 153);\n"
      << "        if (on_forloop) {\n"
      << "            copy_bytes(t->nodebuffer, p + 161, 4);\n"
      << "            t->nodestate = read_i64(p + 165);\n"
      << "        }\n";
    for (const FlowPlan::SavedCounter& c : flow.saved_counters) {
        if (c.group == 0) o << "        if (event == " << hex_u64(c.key) << " && delegate_event == ~0ULL)";
        else o << "        if (event == " << hex_u64(c.group) << " && delegate_event == " << hex_u64(c.key) << ")";
        o << " t->event_sentinel = &d->" << c.member << ";\n";
    }
    for (u64 w : flow.while_nodes) {
        o << "        if (while_loop == " << hex_u64(w) << " && t->data) t->while_sentinel = &t->data->" << while_counter(w) << ";\n";
    }
    for (u64 f : flow.forloop_nodes) {
        o << "        if (for_loop == " << hex_u64(f) << " && t->data) t->forloop_sentinel = &t->data->" << forloop_counter(f) << ";\n";
    }
    for (u64 r : flow.repeat_nodes) {
        o << "        if (repeat_loop == " << hex_u64(r) << " && t->data) t->repeat_sentinel = &t->data->" << repeat_counter(r) << ";\n";
    }
    for (u64 f : functions) {
        o << "        if (semaphore == " << hex_u64(f) << ") t->function_semaphor_sentinel = &d->" << semaphore_member(f) << ";\n";
        if (full.contains(f)) o << "        if (read_u64(p + 104) == " << hex_u64(f) << ") t->function_semaphor_sentinel = &d->" << full_semaphore_member(f) << ";\n";
    }
    o << "        if (complete >= 0 && complete < " << threads << ") t->function_complete_sentinel = static_cast<int*>(g->threads[complete].nodebuffer);\n"
      << "        if (calldata >= 0 && calldata < " << threads << ") t->functioncalldata = static_cast<char*>(g->threads[calldata].nodebuffer) + 16;\n"
      << "    }\n"
      << "    n = read_i32(p);\n"
      << "    p += 4;\n"
      << "    if (n > " << thread_data << ") return;\n"
      << "    for (int k = 0; k < n; ++k) {\n"
      << "        td[k].userdata__ = reinterpret_cast<void*>(read_u64(p));\n"
      << "        td[k].refcount__ = read_i32(p + 8);\n"
      << "        p += 12;\n"
      << "        int entries = read_i32(p);\n"
      << "        p += 4;\n"
      << "        for (int i = 0; i < entries; ++i, p += 12) {\n"
      << "            const u64 key = read_u64(p);\n"
      << "            (void)key;\n";
    for (u64 w : flow.while_nodes) o << "            if (key == " << hex_u64(w) << ") td[k]." << while_counter(w) << " = read_i32(p + 8);\n";
    o << "        }\n"
      << "        entries = read_i32(p);\n"
      << "        p += 4;\n"
      << "        for (int i = 0; i < entries; ++i, p += 12) {\n"
      << "            const u64 key = read_u64(p);\n"
      << "            (void)key;\n";
    for (u64 f : flow.forloop_nodes) o << "            if (key == " << hex_u64(f) << ") td[k]." << forloop_counter(f) << " = read_i32(p + 8);\n";
    o << "        }\n"
      << "        entries = read_i32(p);\n"
      << "        p += 4;\n"
      << "        for (int i = 0; i < entries; ++i, p += 12) {\n"
      << "            const u64 key = read_u64(p);\n"
      << "            (void)key;\n";
    for (u64 r : flow.repeat_nodes) o << "            if (key == " << hex_u64(r) << ") td[k]." << repeat_counter(r) << " = read_i32(p + 8);\n";
    o << "        }\n"
      << "        entries = read_i32(p);\n"
      << "        p += 4;\n"
      << "        for (int i = 0; i < entries; ++i, p += 12) {\n"
      << "            const u64 key = read_u64(p);\n"
      << "            (void)key;\n";
    for (u64 j : flow.join_nodes) o << "            if (key == " << hex_u64(j) << ") td[k]." << join_counter(j) << " = read_i32(p + 8);\n";
    o << "        }\n"
      << "        for (int s = 0; s < 3; ++s) {\n"
      << "            entries = read_i32(p);\n"
      << "            p += 4;\n"
      << "            if (entries > 0) p += 12 * entries;\n"
      << "        }\n"
      << "        entries = read_i32(p);\n"
      << "        p += 4;\n"
      << "        if (entries > 0) p += 9 * entries;\n"
      << "    }\n"
      << "    for (int i = 0; i < " << threads << "; ++i) {\n"
      << "        EXECUTION_THREAD& t = g->threads[i];\n"
      << "        if (!is_call_node(static_cast<u64>(t.currentnode))) continue;\n"
      << "        char* nb = static_cast<char*>(t.nodebuffer);\n"
      << "        copy_bytes(nb, p, 4);\n"
      << "        copy_bytes(nb + 8, p + 4, 8);\n"
      << "        const u64 name = read_u64(p + 4);\n"
      << "        p += 12;\n"
      << "        if (is_own_function(name)) p = load_call_arguments(p, name, nb + 16);\n"
      << "    }\n"
      << "    for (int i = 0; i < " << threads << "; ++i) {\n"
      << "        EXECUTION_THREAD& t = g->threads[i];\n"
      << "        if (!is_external_call(static_cast<u64>(t.currentnode))) continue;\n"
      << "        copy_bytes(t.nodebuffer, p, 56);\n"
      << "        p += 56;\n"
      << "    }\n"
      << "    g->loadedsave = true;\n"
      << "    *size = static_cast<int>(p - buffer);\n"
      << "}\n";
    return o.str();
}

}  // namespace echo::script::detail
