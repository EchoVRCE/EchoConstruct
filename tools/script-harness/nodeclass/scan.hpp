#pragma once

// node_class_scan core: which class a graph node runs, read from the code of its `execute_node_<hex>` body.
//
// The PDB frame locals name a class for a node only when the compiler kept a class-typed local for it
// (ScriptModule::node_classes). Many node bodies keep none, yet the body still reaches its class's code:
//
//     execute_node_<hex>:  ... jmp  CLASS::Execute                   ; call or tail jump to the class's Execute
//     execute_node_<hex>:  ... call [rip + CLASS::nodefunction]      ; the Execute inlined: it calls the class's
//                                                                    ; engine fn through the global Bind fills
//
// Both targets carry the class's OWN name in the PDB: the proc `?Execute@CLASS@@QEAA_JAEAUEXECUTION_THREAD@@@Z`
// and the data symbol `CLASS::nodefunction`. So a node's class is the one class whose Execute or engine global
// its body reaches. Nothing is looked up by type hash: classes that share one engine function
// (ENABLECANVASNODE and ENABLECOMPONENTNODE bind the same typehash in DLL_BIND_TYPES.tsv) still have separate
// Execute procs and separate globals, so the wrapper name is kept. `Mode::TypehashName` is the mutant that
// names through the shared typehash instead, which is all a symbol-free mapper can do.
//
// NOT evidence, measured on the stock corpus: an expression's engine global (`CLASS::function__`) or an
// expression / operator `Execute` (no EXECUTION_THREAD) read in a node body. That is the body evaluating one of
// its INPUTS inline; where the frame locals name the node, such a read never agreed with them.
//
// A body that reaches no node class, or more than one, gets no row: absent is a measurement, a guess is not.

#include <Zydis.h>

#include <echo_contracts.hpp>

#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::nodeclass {

// What the scan reads from one module. ScriptModule fills it for a real container; the unit test by hand.
struct ModuleView {
    std::map<u32, std::vector<std::string>> procs_at;   // rva -> every PDB name at that rva
    std::map<u32, std::string>              globals;    // rva -> CLASS, from the data symbol CLASS::nodefunction
    std::vector<std::pair<u64, u32>>        nodes;      // node id -> its execute_node_<hex> body rva
    std::map<u32, std::span<const u8>>      code;       // body rva -> the body's bytes
};

enum class Mode { Wrapper, TypehashName };

struct NodeClass {
    u64         node{};
    std::string cls;
    std::string route;   // "execute": calls / jumps to CLASS::Execute; "global": reads CLASS::nodefunction
};

// `CLASS::nodefunction` -> CLASS; anything else -> empty.
inline std::string global_class(std::string_view data_symbol) {
    static constexpr std::string_view kTail = "::nodefunction";
    if (data_symbol.size() <= kTail.size() || data_symbol.substr(data_symbol.size() - kTail.size()) != kTail) return {};
    const std::string_view c = data_symbol.substr(0, data_symbol.size() - kTail.size());
    return c.find(':') == std::string_view::npos ? std::string(c) : std::string{};
}

// `?Execute@CLASS@@QEAA_JAEAUEXECUTION_THREAD@@@Z` (a node class's Execute) -> CLASS; anything else -> empty.
inline std::string execute_class(std::string_view proc) {
    static constexpr std::string_view kHead = "?Execute@";
    static constexpr std::string_view kTail = "@@QEAA_JAEAUEXECUTION_THREAD@@@Z";
    if (proc.size() <= kHead.size() + kTail.size() || proc.substr(0, kHead.size()) != kHead ||
        proc.substr(proc.size() - kTail.size()) != kTail)
        return {};
    const std::string_view c = proc.substr(kHead.size(), proc.size() - kHead.size() - kTail.size());
    return c.find('@') == std::string_view::npos ? std::string(c) : std::string{};
}

// (class, route) pairs one body reaches.
inline std::set<std::pair<std::string, std::string>> reach(std::span<const u8> code, u32 rva, const ModuleView& v) {
    std::set<std::pair<std::string, std::string>> out;
    ZydisDecoder dec;
    ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
    ZydisDecodedInstruction zi;
    ZydisDecodedOperand zo[ZYDIS_MAX_OPERAND_COUNT];
    std::size_t off = 0;
    while (off < code.size() &&
           ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, code.data() + off, code.size() - off, &zi, zo))) {
        const u64 at = rva + off;
        for (u8 k = 0; k < zi.operand_count_visible; ++k) {
            const ZydisDecodedOperand& z = zo[k];
            ZyanU64 abs = 0;
            if (z.type == ZYDIS_OPERAND_TYPE_MEMORY && z.mem.base == ZYDIS_REGISTER_RIP &&
                (z.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) == 0 &&   // Bind WRITES the global; a node reads it
                ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&zi, &z, at, &abs))) {
                const auto g = v.globals.find(static_cast<u32>(abs));
                if (g != v.globals.end()) out.emplace(g->second, "global");
            } else if (z.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && z.imm.is_relative &&
                       (zi.mnemonic == ZYDIS_MNEMONIC_CALL || zi.mnemonic == ZYDIS_MNEMONIC_JMP) &&
                       ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&zi, &z, at, &abs))) {
                const auto p = v.procs_at.find(static_cast<u32>(abs));
                if (p == v.procs_at.end()) continue;
                for (const std::string& n : p->second) {
                    const std::string c = execute_class(n);
                    if (!c.empty()) out.emplace(c, "execute");
                }
            }
        }
        off += zi.length;
    }
    return out;
}

// typehash_of: CLASS -> typehash (DLL_BIND_TYPES.tsv). Only the TypehashName mutant reads it.
inline std::vector<NodeClass> scan(const ModuleView& v, Mode mode = Mode::Wrapper,
                                   const std::map<std::string, u64>& typehash_of = {}) {
    std::vector<NodeClass> out;
    for (const auto& [node, rva] : v.nodes) {
        const auto c = v.code.find(rva);
        if (c == v.code.end()) continue;
        const auto r = reach(c->second, rva, v);
        std::set<std::string> names;
        for (const auto& [cls, route] : r) names.insert(cls);
        if (names.size() != 1) continue;
        NodeClass nc{node, *names.begin(), r.begin()->second};
        if (mode == Mode::TypehashName) {
            // The mutant: the first class (by name) that binds the same typehash.
            const auto th = typehash_of.find(nc.cls);
            if (th != typehash_of.end()) {
                for (const auto& [other, h] : typehash_of) {
                    if (h == th->second) {
                        nc.cls = other;
                        break;
                    }
                }
            }
        }
        out.push_back(std::move(nc));
    }
    return out;
}

}  // namespace echo::nodeclass
