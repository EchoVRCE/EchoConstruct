#include "recognizer.hpp"
#include <echo/scripting/lift_switches.hpp>

#include <algorithm>
#include <array>
#include <cstdint>

namespace echo::script::flow {
namespace {

bool is_category(const Decoded& d, ZydisInstructionCategory c) { return d.insn.meta.category == c; }

// The body's reach through the thread: graph-data accesses, the needsdelayinit read, and anything else.
struct Reach {
    std::size_t                data_stores = 0, data_loads = 0;
    std::size_t                first_store = SIZE_MAX;
    std::size_t                first_data = SIZE_MAX;   // code index of the first graph-data access
    std::optional<std::size_t> delayinit_read;   // code index
    bool                       foreign = false;  // a store outside graph data, another thread field, or an unresolved base
    bool                       other_graph_loads = false;   // graph fields besides data, read only
};

Reach reach_of(const BodyCtx& body) {
    Reach r;
    for (const ChainAccess& a : body.chain_accesses()) {
        switch (a.base) {
        case ChainBase::Data:
            r.first_data = std::min(r.first_data, a.at);
            if (a.store) {
                ++r.data_stores;
                r.first_store = std::min(r.first_store, a.at);
            } else {
                ++r.data_loads;
            }
            break;
        case ChainBase::Thread:
            if (a.disp == kNeedsDelayInitDisp && !a.store && a.width == 1 && !r.delayinit_read) r.delayinit_read = a.at;
            else if (a.disp != 0 || a.store) r.foreign = true;
            break;
        case ChainBase::Graph:
            if (a.store) r.foreign = true;
            else if (a.disp != kGraphDataDisp) r.other_graph_loads = true;
            break;
        case ChainBase::Rdata:
            if (a.store) r.foreign = true;
            break;
        case ChainBase::Other: r.foreign = true; break;
        }
    }
    return r;
}

bool ends_in_ret(std::span<const Decoded> code) {
    std::size_t k = code.size();
    while (k > 0 && code[k - 1].insn.mnemonic == ZYDIS_MNEMONIC_INT3) --k;
    return k > 0 && code[k - 1].insn.mnemonic == ZYDIS_MNEMONIC_RET;
}

std::optional<std::size_t> index_at(const BodyCtx& body, u32 target) {
    for (std::size_t k = 0; k < body.code.size(); ++k) {
        if (body.rva_of(body.code[k]) == target) return k;
    }
    return std::nullopt;
}

// The constants each GPR holds, as far as mov-immediate, xor-self and register copies say.
using Consts = std::array<std::optional<u64>, 16>;

void step_consts(const Decoded& d, Consts& c) {
    const ZydisDecodedOperand& dst = d.ops[0];
    std::optional<u64> value;
    bool set = false;
    if (is_reg(dst) && gpr_index(dst.reg.value) >= 0 && dst.size >= 32) {
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && is_imm(d.ops[1])) {
            value = masked(d.ops[1].imm.value.u, dst.size);
            set = true;
        } else if (d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && is_reg(d.ops[1]) && gpr_index(d.ops[1].reg.value) >= 0) {
            const std::optional<u64> source = c[gpr_index(d.ops[1].reg.value)];
            if (source) value = masked(*source, dst.size);
            set = true;
        } else if (d.insn.mnemonic == ZYDIS_MNEMONIC_XOR && is_reg(d.ops[1]) && d.ops[1].reg.value == dst.reg.value) {
            value = 0;
            set = true;
        }
    }
    for (u8 o = 0; o < d.insn.operand_count; ++o) {
        const ZydisDecodedOperand& op = d.ops[o];
        if (is_reg(op) && (op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) && gpr_index(op.reg.value) >= 0) {
            c[gpr_index(op.reg.value)].reset();
        }
    }
    if (set) c[gpr_index(dst.reg.value)] = value;
}

// eax at the ret reached from `k`, through unconditional jumps inside the body; any other branch or a
// call ends the walk without a value.
std::optional<u64> returned_from(const BodyCtx& body, std::size_t k, Consts c) {
    for (std::size_t steps = 0; k < body.code.size() && steps <= body.code.size(); ++steps) {
        const Decoded& d = body.code[k];
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_RET) return c[0];
        if (is_category(d, ZYDIS_CATEGORY_COND_BR) || is_category(d, ZYDIS_CATEGORY_CALL) ||
            is_category(d, ZYDIS_CATEGORY_CMOV)) {
            return std::nullopt;
        }
        if (is_category(d, ZYDIS_CATEGORY_UNCOND_BR)) {
            const std::optional<u32> target = body.branch_target(d);
            const std::optional<std::size_t> next = target ? index_at(body, *target) : std::nullopt;
            if (!next) return std::nullopt;
            k = *next;
            continue;
        }
        step_consts(d, c);
        ++k;
    }
    return std::nullopt;
}

// Is `d` the zero test of the value loaded at code index `load` ([m] compared with 0 or masked with all ones
// itself, or `test r, r` / `cmp r, 0` on the register it loaded)?
bool zero_test_of(const BodyCtx& body, std::size_t load, std::size_t k) {
    const Decoded& d = body.code[k];
    const bool cmp0 = d.insn.mnemonic == ZYDIS_MNEMONIC_CMP && is_imm(d.ops[1]) && d.ops[1].imm.value.u == 0;
    const bool test_all = d.insn.mnemonic == ZYDIS_MNEMONIC_TEST && is_imm(d.ops[1]) &&
                          masked(d.ops[1].imm.value.u, d.ops[0].size) == masked(~u64{0}, d.ops[0].size);
    if (k == load) return cmp0 || test_all;
    const Decoded& ld = body.code[load];
    if ((ld.insn.mnemonic != ZYDIS_MNEMONIC_MOV && ld.insn.mnemonic != ZYDIS_MNEMONIC_MOVZX) || !is_reg(ld.ops[0])) return false;
    const int loaded = gpr_index(ld.ops[0].reg.value);
    if (!is_reg(d.ops[0]) || gpr_index(d.ops[0].reg.value) != loaded || d.ops[0].size > ld.ops[0].size) return false;
    if (cmp0) return true;
    return d.insn.mnemonic == ZYDIS_MNEMONIC_TEST && is_reg(d.ops[1]) && d.ops[1].reg.value == d.ops[0].reg.value;
}

bool flag_neutral(const Decoded& d) {
    switch (d.insn.mnemonic) {
    case ZYDIS_MNEMONIC_MOV:
    case ZYDIS_MNEMONIC_MOVZX:
    case ZYDIS_MNEMONIC_MOVSX:
    case ZYDIS_MNEMONIC_MOVSS:
    case ZYDIS_MNEMONIC_MOVSD:
    case ZYDIS_MNEMONIC_MOVUPS:
    case ZYDIS_MNEMONIC_MOVAPS:
    case ZYDIS_MNEMONIC_MOVQ:
    case ZYDIS_MNEMONIC_MOVD:
    case ZYDIS_MNEMONIC_XORPS:
    case ZYDIS_MNEMONIC_CVTSI2SS:
    case ZYDIS_MNEMONIC_CVTSI2SD:
    case ZYDIS_MNEMONIC_CVTSS2SD:
    case ZYDIS_MNEMONIC_CVTSD2SS:
    case ZYDIS_MNEMONIC_ADDSS:
    case ZYDIS_MNEMONIC_SUBSS:
    case ZYDIS_MNEMONIC_MULSS:
    case ZYDIS_MNEMONIC_DIVSS:
    case ZYDIS_MNEMONIC_LEA:
    case ZYDIS_MNEMONIC_NOP: return true;
    default: return false;
    }
}

bool writes_gpr(const Decoded& d, int gpr) {
    for (u8 o = 0; o < d.insn.operand_count; ++o) {
        const ZydisDecodedOperand& op = d.ops[o];
        if (is_reg(op) && (op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) && gpr_index(op.reg.value) == gpr) return true;
    }
    return false;
}

bool is_branch(const Decoded& d) {
    return is_category(d, ZYDIS_CATEGORY_COND_BR) || is_category(d, ZYDIS_CATEGORY_CMOV);
}

// The jcc or cmov consuming the zero test of the value loaded at `load`. Only flag-neutral instructions
// may sit between the test and it, and between a register load and its test, none writing that register.
std::optional<std::size_t> branch_on_zero_test(const BodyCtx& body, std::size_t load) {
    const Decoded& ld = body.code[load];
    const int loaded = is_reg(ld.ops[0]) ? gpr_index(ld.ops[0].reg.value) : -1;
    bool tested = false;
    for (std::size_t k = load; k < body.code.size(); ++k) {
        const Decoded& d = body.code[k];
        if (tested) {
            if (is_branch(d)) return k;
            if (!flag_neutral(d)) return std::nullopt;
        } else if (zero_test_of(body, load, k)) {
            tested = true;
        } else if (k != load && (!flag_neutral(d) || (loaded >= 0 && writes_gpr(d, loaded)))) {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

// Branches before `load` land inside the body at or before it: the dead node-name copy loop that
// COND_VAR bodies open with.
bool branches_stay_before(const BodyCtx& body, std::size_t load) {
    for (std::size_t k = 0; k < load; ++k) {
        const Decoded& d = body.code[k];
        if (is_category(d, ZYDIS_CATEGORY_CMOV)) return false;
        if (!is_category(d, ZYDIS_CATEGORY_COND_BR) && !is_category(d, ZYDIS_CATEGORY_UNCOND_BR)) continue;
        const std::optional<u32> target = body.branch_target(d);
        const std::optional<std::size_t> to = target ? index_at(body, *target) : std::nullopt;
        if (!to || *to > load) return false;
    }
    return true;
}

}  // namespace

// flow_facts.py's VARWRITE: straight-line stores into graph data, then `return <pin>;`. Branches may
// only run the dead node-name copy ahead of the first graph-data access.
bool recognize_varwrite(const BodyCtx& body, FlowNodeRow&) {
    if (body.node_class) return false;
    const Reach r = reach_of(body);
    if (r.foreign || r.other_graph_loads || r.delayinit_read || r.data_stores == 0) return false;
    bool name_copy = false;
    for (std::size_t k = 0; k < body.code.size(); ++k) {
        const Decoded& d = body.code[k];
        if (is_category(d, ZYDIS_CATEGORY_CALL)) return false;
        if (is_category(d, ZYDIS_CATEGORY_COND_BR) || is_category(d, ZYDIS_CATEGORY_UNCOND_BR)) {
            if (k >= r.first_data) return false;
            name_copy = true;
        }
    }
    if (name_copy && (!branches_stay_before(body, r.first_data) || lift_kind_off("varwrite_name_copy"))) return false;
    return ends_in_ret(body.code);
}

// A constant write to a variable with a change listener, as the compiler emits it (21 of 21 shipped):
//   if (data->variabledelegate_<node>_<key> < 1 && data-><var> != V) {
//       s = start_thread(graph, <start>); ++data->variabledelegate_..; s->event_sentinel = &data->variabledelegate_..;
//   }
//   data-><var> = V; return 0;
bool recognize_varwrite_delegate(const BodyCtx& body, FlowNodeRow& out) {
    constexpr i64 kEventSentinelDisp = 0x70;   // EXECUTION_THREAD::event_sentinel
    if (body.node_class) return false;
    const std::vector<ChainAccess> accesses = body.chain_accesses();
    std::vector<const ChainAccess*> data;
    const ChainAccess* sentinel = nullptr;
    for (const ChainAccess& a : accesses) {
        if (a.base == ChainBase::Data) data.push_back(&a);
        else if (a.base == ChainBase::Other && a.store && a.disp == kEventSentinelDisp && a.width == 8 && !sentinel) sentinel = &a;
        else if (a.store || a.base == ChainBase::Other || a.base == ChainBase::Rdata) return false;
    }
    if (data.size() != 4 || sentinel == nullptr) return false;
    const ChainAccess &test_counter = *data[0], &test_var = *data[1], &bump = *data[2], &write = *data[3];
    if (!test_counter.var || !test_var.var || test_counter.within != 0 || test_var.within != 0) return false;
    if (!test_counter.var->name.starts_with("variabledelegate_") || !test_var.var->name.starts_with("variable_")) return false;
    if (test_counter.store || test_counter.width != 4 || !bump.store || bump.var != test_counter.var || bump.within != 0 || bump.width != 4) return false;
    if (test_var.store || !write.store || write.var != test_var.var || write.within != 0 || write.width != test_var.width) return false;

    const auto compare_then = [&](std::size_t k, u64 imm, ZydisMnemonic jcc) -> std::optional<u32> {
        const Decoded& c = body.code[k];
        if (c.insn.mnemonic != ZYDIS_MNEMONIC_CMP || !is_imm(c.ops[1]) || masked(c.ops[1].imm.value.u, c.ops[0].size) != imm) return std::nullopt;
        if (k + 1 >= body.code.size() || body.code[k + 1].insn.mnemonic != jcc) return std::nullopt;
        return body.branch_target(body.code[k + 1]);
    };
    const Decoded& store = body.code[write.at];
    if (store.insn.mnemonic != ZYDIS_MNEMONIC_MOV || !is_imm(store.ops[1])) return false;
    const u64 value = masked(store.ops[1].imm.value.u, store.ops[0].size);
    const std::optional<u32> skip = compare_then(test_counter.at, 1, ZYDIS_MNEMONIC_JNL);
    if (!skip || compare_then(test_var.at, value, ZYDIS_MNEMONIC_JZ) != skip) return false;
    const std::optional<std::size_t> join = index_at(body, *skip);
    if (!join || body.code[bump.at].insn.mnemonic != ZYDIS_MNEMONIC_INC) return false;
    if (!(test_var.at < bump.at && bump.at < sentinel->at && sentinel->at < *join && *join <= write.at)) return false;
    for (std::size_t k = sentinel->at + 1; k < *join; ++k) {
        if (body.code[k].insn.mnemonic != ZYDIS_MNEMONIC_NOP) return false;
    }

    std::optional<std::size_t> call;
    std::size_t branches = 0;
    Consts consts{};
    std::optional<u64> start;
    for (std::size_t k = 0; k < body.code.size(); ++k) {
        const Decoded& d = body.code[k];
        if (is_category(d, ZYDIS_CATEGORY_COND_BR) || is_category(d, ZYDIS_CATEGORY_UNCOND_BR) || is_category(d, ZYDIS_CATEGORY_CMOV)) ++branches;
        if (is_category(d, ZYDIS_CATEGORY_CALL)) {
            if (call) return false;
            call = k;
            start = consts[2];   // rdx: start_thread's node
        }
        step_consts(d, consts);
    }
    if (branches != 2 || !call || !start || !(test_var.at < *call && *call < bump.at)) return false;
    const auto callee = body.call_symbols(body.code[*call]);
    if (std::none_of(callee.begin(), callee.end(), [](std::string_view s) { return s == "start_thread"; })) return false;
    if (returned_from(body, *join, Consts{}) != u64{0}) return false;

    out.fields.emplace("var", test_var.var->name);
    out.fields.emplace("counter", test_counter.var->name);
    out.fields.emplace("start", FactValue::bits(*start));
    out.fields.emplace("value", FactValue::bits(value));
    return true;
}

// flow_facts.py's COND_VAR: `result = <pin_false>; if ( [!]data-><var> ) return <pin_true>; return result;`.
// pin_false is the value eax holds when the branch is reached; pin_true the one the other arm sets.
bool recognize_cond_var(const BodyCtx& body, FlowNodeRow& out) {
    if (body.node_class) return false;
    const Reach r = reach_of(body);
    if (r.foreign || r.other_graph_loads || r.delayinit_read || r.data_stores != 0 || r.data_loads != 1) return false;
    const std::vector<ChainAccess> accesses = body.chain_accesses();
    const auto var = std::find_if(accesses.begin(), accesses.end(), [](const ChainAccess& a) { return a.base == ChainBase::Data; });
    if (var == accesses.end() || !var->var || var->within != 0) return false;

    const std::optional<std::size_t> branch = branch_on_zero_test(body, var->at);
    if (!branch || !branches_stay_before(body, var->at)) return false;
    for (std::size_t k = 0; k < body.code.size(); ++k) {
        const Decoded& d = body.code[k];
        if (is_category(d, ZYDIS_CATEGORY_CALL)) return false;
        if (k > var->at && k != *branch && is_branch(d)) return false;
    }

    const Decoded& b = body.code[*branch];
    const ZydisMnemonic mn = b.insn.mnemonic;
    const bool on_nonzero = mn == ZYDIS_MNEMONIC_JNZ || mn == ZYDIS_MNEMONIC_CMOVNZ;
    if (!on_nonzero && mn != ZYDIS_MNEMONIC_JZ && mn != ZYDIS_MNEMONIC_CMOVZ) return false;

    Consts at_branch{};
    for (std::size_t k = 0; k < *branch; ++k) step_consts(body.code[k], at_branch);
    std::optional<u64> taken, fallthrough;   // the jcc taken, or the cmov moving
    if (is_category(b, ZYDIS_CATEGORY_CMOV)) {
        if (!is_reg(b.ops[0]) || !is_reg(b.ops[1]) || gpr_index(b.ops[1].reg.value) < 0) return false;
        Consts moved = at_branch;
        moved[gpr_index(b.ops[0].reg.value)] = at_branch[gpr_index(b.ops[1].reg.value)];
        taken = returned_from(body, *branch + 1, moved);
        fallthrough = returned_from(body, *branch + 1, at_branch);
    } else {
        const std::optional<u32> target = body.branch_target(b);
        const std::optional<std::size_t> to = target ? index_at(body, *target) : std::nullopt;
        if (!to) return false;
        taken = returned_from(body, *to, at_branch);
        fallthrough = returned_from(body, *branch + 1, at_branch);
    }
    const std::optional<u64> before = at_branch[0];
    if (!taken || !fallthrough || !before || *taken == *fallthrough) return false;
    if (*taken != *before && *fallthrough != *before) return false;
    const bool true_arm_taken = *taken != *before;
    const bool var_set_on_true_arm = true_arm_taken == on_nonzero;
    out.fields.emplace("var", var->var->name);
    out.fields.emplace("negate", var_set_on_true_arm ? "false" : "true");
    out.fields.emplace("pin_true", FactValue::bits(true_arm_taken ? *taken : *fallthrough));
    out.fields.emplace("pin_false", FactValue::bits(*before));
    return true;
}

}  // namespace echo::script::flow
