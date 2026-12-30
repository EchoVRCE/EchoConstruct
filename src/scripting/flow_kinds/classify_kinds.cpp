#include "recognizer.hpp"
#include <echo/scripting/lift_switches.hpp>
#include <algorithm>

namespace echo::script::flow {
namespace {

// EXECUTION_THREAD members (codegen.cpp's layout)
constexpr i64 kStartTime        = 0x30;
constexpr i64 kEndTime          = 0x38;
constexpr i64 kSpawnedThread    = 0x48;
constexpr i64 kFunctionCallData = 0xC8;
constexpr i64 kFastForward      = 0xD9;
constexpr i64 kCurrentNode      = 0x10;
// EXECUTION_GRAPH::threads, the pool
constexpr i64 kGraphThreads     = 0x70;

// What flow_facts.py's classify() tests a body's pseudocode for, read off the machine code instead.
struct Traits {
    bool calls = false;             // any call, or a tail jump to a symbol
    bool calls_expression = false;  // an expression accessor or a `::function__`
    bool calls_other_kind = false;  // a Bind's Execute, event_handler, or a `CLASS::nodefunction`/`CLASS::*_func`
    bool calls_start_thread = false, calls_allocate_thread = false, calls_free_thread = false;
    bool calls_external = false;    // an EXTERNALFUNCTIONNODE binding
    bool reads_fastforward = false, reads_starttime = false, reads_endtime = false, reads_delayinit = false;
    bool reads_call_data = false;   // thread->functioncalldata
    bool touches_spawned = false;   // thread->spawnedthread
    bool stores_data = false;
    bool addresses_string = false;  // takes the address of a `variable_string_*` member
    bool branches_on_data = false;  // a jcc or cmov on a `cmp` of a graph-data member against anything but zero
};

// `CLASS::nodefunction` or `CLASS::<name>_func` with an upper-case class: flow_facts.py's inlined Bind.
bool inlined_bind_call(std::string_view s) {
    const std::size_t sep = s.find("::");
    if (sep == 0 || sep == std::string_view::npos || s[0] < 'A' || s[0] > 'Z') return false;
    for (const char c : s.substr(0, sep)) {
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) return false;
    }
    const std::string_view member = s.substr(sep + 2);
    return member == "nodefunction" || (member.size() > 5 && member.ends_with("_func"));
}

bool is_branch_on_flags(const ZydisDecodedInstruction& insn) {
    return insn.meta.category == ZYDIS_CATEGORY_COND_BR || insn.meta.category == ZYDIS_CATEGORY_CMOV;
}

// Is the first instruction after `k` that reads the flags a jcc or cmov, with nothing rewriting them
// first? A setcc counts only as a flag stored, tested and used back to back: the Python lift folds that into
// the `if`, where a flag kept for later stays a separate boolean.
bool flags_branch_after(const BodyCtx& body, std::size_t k) {
    for (std::size_t j = k + 1; j < body.code.size(); ++j) {
        const ZydisDecodedInstruction& insn = body.code[j].insn;
        if (insn.meta.category == ZYDIS_CATEGORY_CALL || insn.meta.category == ZYDIS_CATEGORY_UNCOND_BR ||
            insn.mnemonic == ZYDIS_MNEMONIC_RET) {
            return false;
        }
        if (insn.cpu_flags && insn.cpu_flags->tested) {
            if (insn.meta.category != ZYDIS_CATEGORY_SETCC) return is_branch_on_flags(insn);
            if (j + 2 >= body.code.size()) return false;
            const Decoded& test = body.code[j + 1];
            const ZydisRegister flag = body.code[j].ops[0].reg.value;
            return is_reg(body.code[j].ops[0]) && test.insn.mnemonic == ZYDIS_MNEMONIC_TEST && is_reg(test.ops[0]) &&
                   is_reg(test.ops[1]) && test.ops[0].reg.value == flag && test.ops[1].reg.value == flag &&
                   is_branch_on_flags(body.code[j + 2].insn);
        }
        if (insn.cpu_flags && insn.cpu_flags->modified) return false;
    }
    return false;
}

Traits traits_of(const BodyCtx& body) {
    Traits t;
    for (const Decoded& d : body.code) {
        const bool call = d.insn.mnemonic == ZYDIS_MNEMONIC_CALL;
        const std::span<const std::string_view> names = body.call_symbols(d);
        if (call || (d.insn.mnemonic == ZYDIS_MNEMONIC_JMP && !names.empty())) t.calls = true;
        for (const std::string_view s : names) {
            t.calls_expression |= s.starts_with("expression_") || s.find("::function__") != std::string_view::npos;
            t.calls_other_kind |= s.ends_with("::Execute") || s.find("event_handler") != std::string_view::npos ||
                                  inlined_bind_call(s);
            t.calls_start_thread |= s == "start_thread";
            t.calls_allocate_thread |= s == "allocate_thread";
            t.calls_free_thread |= s == "free_thread";
            t.calls_external |= s.starts_with("EXTERNALFUNCTIONNODE::");
        }
    }
    for (const ChainAccess& a : body.chain_accesses(true)) {
        if (a.base == ChainBase::Thread && !a.address) {
            t.reads_fastforward |= a.disp == kFastForward && !a.store;
            t.reads_starttime |= a.disp == kStartTime && !a.store;
            t.reads_endtime |= a.disp == kEndTime && !a.store;
            t.reads_delayinit |= a.disp == kNeedsDelayInitDisp && !a.store;
            t.reads_call_data |= a.disp == kFunctionCallData && !a.store;
            t.touches_spawned |= a.disp == kSpawnedThread;
        }
        if (a.base != ChainBase::Data) continue;
        if (a.address) {
            t.addresses_string |= a.var && a.var->name.starts_with("variable_string_");
            continue;
        }
        t.stores_data |= a.store;
        const Decoded& d = body.code[a.at];
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_CMP && !t.branches_on_data) {
            const ZydisDecodedOperand& other = d.ops[d.ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY ? 1 : 0];
            t.branches_on_data = !(is_imm(other) && other.imm.value.u == 0) && flags_branch_after(body, a.at);
        }
    }
    return t;
}

bool writes_gpr(const Decoded& d, int gpr) {
    const ZydisDecodedOperand& dst = d.ops[0];
    return d.insn.operand_count_visible > 0 && is_reg(dst) && (dst.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) &&
           gpr_index(dst.reg.value) == gpr;
}

// The constant the last write to `gpr` before code[at] leaves there: `mov r, imm`, `xor r, r`, or
// `lea r, [s + d]` over a constant s.
std::optional<u64> constant_in(const BodyCtx& body, std::size_t at, int gpr) {
    for (std::size_t j = at; j-- > 0;) {
        const Decoded& d = body.code[j];
        if (d.insn.meta.category == ZYDIS_CATEGORY_CALL) return std::nullopt;
        if (!writes_gpr(d, gpr)) continue;
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && is_imm(d.ops[1])) return masked(d.ops[1].imm.value.u, d.ops[0].size);
        if (const ZydisDecodedOperand& m = d.ops[1]; d.insn.mnemonic == ZYDIS_MNEMONIC_LEA && m.mem.index == ZYDIS_REGISTER_NONE &&
                                                     gpr_index(m.mem.base) >= 0 && gpr_index(m.mem.base) != gpr) {
            const std::optional<u64> base = constant_in(body, j, gpr_index(m.mem.base));
            if (!base || lift_kind_off("fork_counted_lea")) return std::nullopt;
            return masked(*base + u64(m.mem.disp.value), d.ops[0].size);
        }
        const bool zeroed = d.insn.mnemonic == ZYDIS_MNEMONIC_XOR && is_reg(d.ops[1]) && gpr_index(d.ops[1].reg.value) == gpr;
        return zeroed ? std::optional<u64>(0) : std::nullopt;
    }
    return std::nullopt;
}

// The one constant every `ret` returns, past the epilogue's stack adjust and register restores.
std::optional<u64> constant_return(const BodyCtx& body) {
    std::optional<u64> pin;
    for (std::size_t i = 0; i < body.code.size(); ++i) {
        if (body.code[i].insn.mnemonic != ZYDIS_MNEMONIC_RET) continue;
        std::size_t at = i;
        while (at > 0) {
            const Decoded& d = body.code[at - 1];
            const bool epilogue = (d.insn.mnemonic == ZYDIS_MNEMONIC_ADD && is_reg(d.ops[0]) && d.ops[0].reg.value == ZYDIS_REGISTER_RSP) ||
                                  (d.insn.mnemonic == ZYDIS_MNEMONIC_POP && gpr_index(d.ops[0].reg.value) != 0);
            if (!epilogue) break;
            --at;
        }
        const std::optional<u64> here = constant_in(body, at, 0);
        if (!here || (pin && *pin != *here)) return std::nullopt;
        pin = here;
    }
    return pin;
}

struct ForkPins {
    u64 first = 0;
    u64 count = 0;
};

std::optional<std::size_t> index_at_offset(const BodyCtx& body, i64 offset) {
    for (std::size_t i = 0; i < body.code.size(); ++i) {
        if (body.code[i].offset == offset) return i;
    }
    return std::nullopt;
}

// Stock folds a run of forks into one counted loop: `mov B, count`, `lea R, [B + d]`, then per pass
// next_node(currentnode, R), `inc R`, `dec B`, `jne head`. The pins are count + d onwards.
std::optional<ForkPins> counted_fork_pins(const BodyCtx& body, std::size_t call) {
    std::optional<int> pin_reg;
    for (std::size_t j = call; j-- > 0;) {
        const Decoded& d = body.code[j];
        if (d.insn.meta.category == ZYDIS_CATEGORY_CALL) return std::nullopt;
        if (!writes_gpr(d, 2)) continue;
        if (d.insn.mnemonic != ZYDIS_MNEMONIC_MOV || !is_reg(d.ops[1])) return std::nullopt;
        pin_reg = gpr_index(d.ops[1].reg.value);
        break;
    }
    if (!pin_reg || *pin_reg < 0) return std::nullopt;
    for (std::size_t back = call + 1; back < body.code.size(); ++back) {
        const Decoded& jne = body.code[back];
        if (jne.insn.mnemonic != ZYDIS_MNEMONIC_JNZ || !is_imm(jne.ops[0])) continue;
        const std::optional<std::size_t> head =
            index_at_offset(body, i64(jne.offset) + jne.insn.length + jne.ops[0].imm.value.s);
        if (!head || *head > call) continue;
        const Decoded& dec = body.code[back - 1];
        if (dec.insn.mnemonic != ZYDIS_MNEMONIC_DEC || !is_reg(dec.ops[0])) return std::nullopt;
        const int counter = gpr_index(dec.ops[0].reg.value);
        std::size_t steps = 0, decs = 0;
        for (std::size_t k = *head; k < back; ++k) {
            const Decoded& d = body.code[k];
            if (writes_gpr(d, *pin_reg)) {
                const bool step = d.insn.mnemonic == ZYDIS_MNEMONIC_INC ||
                                  (d.insn.mnemonic == ZYDIS_MNEMONIC_ADD && is_imm(d.ops[1]) && d.ops[1].imm.value.u == 1);
                if (!step) return std::nullopt;
                ++steps;
            }
            decs += writes_gpr(d, counter);
        }
        if (steps != 1 || decs != 1) return std::nullopt;
        std::optional<std::size_t> init;
        for (std::size_t k = *head; k-- > 0;) {
            if (writes_gpr(body.code[k], *pin_reg)) {
                init = k;
                break;
            }
        }
        if (!init) return std::nullopt;
        const std::optional<u64> count = constant_in(body, *head, counter);
        if (!count || *count == 0) return std::nullopt;
        const Decoded& d = body.code[*init];
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && is_imm(d.ops[1])) return ForkPins{masked(d.ops[1].imm.value.u, d.ops[0].size), *count};
        const ZydisDecodedOperand& m = d.ops[1];
        if (d.insn.mnemonic != ZYDIS_MNEMONIC_LEA || m.mem.index != ZYDIS_REGISTER_NONE || gpr_index(m.mem.base) != counter ||
            constant_in(body, *init, counter) != count) {
            return std::nullopt;
        }
        return ForkPins{masked(*count + u64(m.mem.disp.value), d.ops[0].size), *count};
    }
    return std::nullopt;
}

// The kinds flow_facts.py tests before the late ones below, and that no recognizer ahead of them excludes.
bool earlier_kind(const Traits& t) { return t.calls_expression || t.calls_other_kind || t.reads_call_data || t.reads_delayinit; }

// Stock's inlined allocate_thread hands the forked thread this thread's call data, `mov r, [thread+0xC8]`
// then a store at slot+0xC8: inside a script function the fork's tracker sees that read, since MSVC keeps
// the thread in a register next_node leaves alone. Is every read of the call data that copy?
bool only_copies_call_data(const BodyCtx& body) {
    for (const ChainAccess& a : body.chain_accesses(true)) {
        if (a.base != ChainBase::Thread || a.address || a.disp != kFunctionCallData) continue;
        if (a.store || a.at + 1 >= body.code.size()) return false;
        const Decoded& load = body.code[a.at];
        const Decoded& store = body.code[a.at + 1];
        const ZydisDecodedOperand& to = store.ops[0];
        if (load.insn.mnemonic != ZYDIS_MNEMONIC_MOV || !is_reg(load.ops[0]) || load.ops[0].size != 64 ||
            store.insn.mnemonic != ZYDIS_MNEMONIC_MOV || to.type != ZYDIS_OPERAND_TYPE_MEMORY || to.mem.disp.value != kFunctionCallData ||
            to.mem.index != ZYDIS_REGISTER_NONE || gpr_index(to.mem.base) < 0 ||
            gpr_index(to.mem.base) == gpr_index(load.ops[1].mem.base) || !is_reg(store.ops[1]) ||
            store.ops[1].reg.value != load.ops[0].reg.value)
            return false;
    }
    return true;
}

}  // namespace

// A thread fork, stock's inlined allocate_thread (flow_facts.py calls it EVENT_SEND_RAW): a free pool slot
// armed as a copy of this thread, started at next_node(currentnode, fork pin); this thread goes on by a
// constant pin. The only bodies that call next_node; ours reach the pool through arm_thread.
bool recognize_fork(const BodyCtx& body, FlowNodeRow& out) {
    if (body.node_class) return false;
    Traits t = traits_of(body);
    if (t.reads_call_data && !lift_kind_off("fork_call_data_copy") && only_copies_call_data(body)) t.reads_call_data = false;
    if (earlier_kind(t) || t.calls_start_thread || t.calls_allocate_thread || t.calls_free_thread || t.calls_external ||
        t.touches_spawned || t.stores_data) {
        return false;
    }
    // One call per pin (ours, and stock's single forks), or stock's counted loop over consecutive pins.
    std::optional<ForkPins> forks;
    bool arms = false, counted = false;
    for (std::size_t i = 0; i < body.code.size(); ++i) {
        if (body.code[i].insn.mnemonic != ZYDIS_MNEMONIC_CALL) continue;
        const std::span<const std::string_view> names = body.call_symbols(body.code[i]);
        if (std::find(names.begin(), names.end(), "arm_thread") != names.end()) {
            arms = true;
        } else if (std::find(names.begin(), names.end(), "next_node") != names.end() && !counted) {
            if (const std::optional<u64> pin = constant_in(body, i, 2)) {
                if (!forks) {
                    forks = ForkPins{*pin, 1};
                } else if (*pin == forks->first + forks->count) {
                    ++forks->count;
                } else {
                    return false;
                }
            } else if (!forks) {
                forks = counted_fork_pins(body, i);
                counted = true;
                if (!forks) return false;
            } else {
                return false;
            }
        } else {
            return false;
        }
    }
    if (!forks) return false;
    bool reads_current = false;
    for (const ChainAccess& a : body.chain_accesses()) {
        reads_current |= a.base == ChainBase::Thread && a.disp == kCurrentNode && !a.store;
        arms |= a.base == ChainBase::Graph && a.disp == kGraphThreads && !a.store;
    }
    const std::optional<u64> pin = constant_return(body);
    if (!reads_current || !arms || !pin) return false;
    out.fields.emplace("pin", FactValue::bits(*pin));
    out.fields.emplace("fork_pin", FactValue::bits(forks->first));
    if (forks->count > 1) out.fields.emplace("fork_count", FactValue::bits(forks->count));
    return true;
}

// flow_facts.py's SPAWN_WAIT (`skiponfastforward`, the name of the array it consults while the
// thread fast-forwards): the only bodies that read thread->fastforward, on every committed graph.
bool recognize_spawn_wait(const BodyCtx& body, FlowNodeRow& out) {
    return traits_of(body).reads_fastforward && read_spawn_wait(body, out);
}

// flow_facts.py's RANDOM_BRANCH: the pin drawn from thread->starttime (and the graph seed), with no call,
// no store into graph data and none of the thread fields the kinds tested before it read. Only the
// unseeded draw over N exits carries `random_count`, the form codegen emits. A seeded draw whose node keeps
// its own condition accessor is a Branch on that inlined condition (stock's chance), which COND_EXPR reads.
bool recognize_random_branch(const BodyCtx& body, FlowNodeRow& out) {
    const Traits t = traits_of(body);
    if (!t.reads_starttime || t.calls || t.stores_data || t.reads_endtime || t.touches_spawned || t.reads_delayinit ||
        t.reads_call_data) {
        return false;
    }
    const std::optional<u64> count = random_branch_count(body);
    if (!count && own_condition_accessor(body) && !lift_kind_off("random_draw_condition_branch")) return false;
    if (count) out.fields.emplace("random_count", FactValue::bits(*count));
    return true;
}

// flow_facts.py's COND_VAR_CMP is textual: an `if` comparing a graph-data member with an operator. Two
// machine shapes carry it: a delegate or event fire through start_thread that keeps the started thread
// (a fire that may free it again is an actor-filtered SPAWN), and a delay-init write whose value a
// branch on a member compared against a non-zero value chooses.
bool recognize_cond_var_cmp(const BodyCtx& body, FlowNodeRow&) {
    if (body.node_class) return false;
    const Traits t = traits_of(body);
    if (t.calls_expression || t.calls_other_kind || t.reads_call_data) return false;
    if (t.calls_start_thread) return !t.calls_free_thread;
    return !t.calls && t.reads_delayinit && t.branches_on_data;
}

// flow_facts.py's VARWRITE_DI: any body that reads thread->needsdelayinit and is none of the kinds it
// tests first (a Bind, an expression, a function call or its parameters, an event send).
bool recognize_varwrite_di(const BodyCtx& body, FlowNodeRow&) {
    if (body.node_class) return false;
    const Traits t = traits_of(body);
    return t.reads_delayinit && !t.calls_expression && !t.calls_other_kind && !t.reads_call_data && !arms_call_sentinel(body);
}

// flow_facts.py's SPAWN: a body that starts or steps another thread (spawnedthread, start_thread or
// allocate_thread) and is none of the kinds tested before it. A body that arms a script function call's
// sentinel is a FUNCALL. A call into another actor's script function latches spawnedthread too: its
// `ext_*` fields say what it calls, or `ext_why` why its shape was not read. Such a call whose
// arguments come from the enclosing function's parameters reads its call data; only a call read whole
// claims that body.
std::string body_profile(const BodyCtx& body) {
    const Traits t = traits_of(body);
    const std::pair<bool, const char*> traits[] = {
        {t.calls_expression, "calls_expression"}, {t.calls_other_kind, "calls_other_kind"},
        {t.calls_start_thread, "start_thread"},   {t.calls_allocate_thread, "allocate_thread"},
        {t.calls_free_thread, "free_thread"},     {t.calls_external, "external"},
        {t.reads_fastforward, "fastforward"},     {t.reads_starttime, "starttime"},
        {t.reads_endtime, "endtime"},             {t.reads_delayinit, "delayinit"},
        {t.reads_call_data, "call_data"},         {t.touches_spawned, "spawned"},
        {t.stores_data, "stores_data"},           {t.addresses_string, "string_address"},
        {t.branches_on_data, "branches_on_data"}};
    std::string out = "traits";
    for (const auto& [set, name] : traits)
        if (set) out += std::string(" ") + name;
    out += "; calls";
    std::vector<std::string_view> seen;
    for (const Decoded& d : body.code) {
        if (d.insn.mnemonic != ZYDIS_MNEMONIC_CALL) continue;
        for (const std::string_view s : body.call_symbols(d)) {
            if (std::find(seen.begin(), seen.end(), s) != seen.end()) continue;
            seen.push_back(s);
            out += (seen.size() == 1 ? " " : ", ") + std::string(s.substr(0, 60));
        }
    }
    if (seen.empty()) out += " none";
    return out;
}

bool recognize_spawn(const BodyCtx& body, FlowNodeRow& out) {
    const Traits t = traits_of(body);
    const bool external_from_parameters =
        t.calls_external && t.reads_call_data && !t.calls_expression && !t.calls_other_kind && !t.reads_delayinit;
    if ((earlier_kind(t) && !external_from_parameters) || arms_call_sentinel(body)) return false;
    if (!(t.touches_spawned || t.calls_start_thread || t.calls_allocate_thread)) return false;
    if (t.calls_external) {
        std::string why;
        if (!read_external_call(body, out, why)) {
            if (t.reads_call_data) return false;
            out.fields.emplace("ext_why", why);
        }
    }
    return true;
}

// flow_facts.py's VARWRITE_STRING: a string copied into a `variable_string_*` member through its address.
bool recognize_varwrite_string(const BodyCtx& body, FlowNodeRow&) {
    const Traits t = traits_of(body);
    return t.addresses_string && !earlier_kind(t) && !t.touches_spawned && !t.calls_start_thread;
}

// flow_facts.py's TIMED: delays and counted gates, which keep their state in thread->endtime and nodestate.
bool recognize_timed(const BodyCtx& body, FlowNodeRow&) {
    const Traits t = traits_of(body);
    return t.reads_endtime && !t.calls && !earlier_kind(t) && !t.touches_spawned;
}

}  // namespace echo::script::flow
