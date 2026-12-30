#include "recognizer.hpp"

#include <echo/scripting/lift_switches.hpp>

#include <algorithm>
#include <array>
#include <set>
#include <utility>

namespace echo::script::flow {
namespace {

// flow_facts.py's BRANCH_TRUE / BRANCH_FALSE: the two pins of a Branch node.
constexpr u64 kBranchTrue = 0x56CCD1BD99A59D3B;
constexpr u64 kBranchFalse = 0x54DC9983C968AA39;
constexpr i64 kThreadFunctionCallData = 0xC8;   // EXECUTION_THREAD::functioncalldata

using Regs = std::array<std::optional<u64>, 16>;   // a known constant per GPR, or nothing
using Visited = std::set<std::pair<std::size_t, Regs>>;

std::optional<std::size_t> index_at(const BodyCtx& body, u32 rva) {
    for (std::size_t k = 0; k < body.code.size(); ++k) {
        if (body.rva_of(body.code[k]) == rva) return k;
    }
    return std::nullopt;
}

bool writes_memory_off_stack(const Decoded& d) {
    for (u8 k = 0; k < d.insn.operand_count_visible; ++k) {
        const ZydisDecodedOperand& op = d.ops[k];
        if (op.type == ZYDIS_OPERAND_TYPE_MEMORY && (op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) &&
            op.mem.base != ZYDIS_REGISTER_RSP) {
            return true;
        }
    }
    return false;
}

bool is_branch(const Decoded& d) {
    return d.insn.meta.category == ZYDIS_CATEGORY_COND_BR || d.insn.meta.category == ZYDIS_CATEGORY_UNCOND_BR ||
           d.insn.meta.category == ZYDIS_CATEGORY_RET || d.insn.meta.category == ZYDIS_CATEGORY_CALL;
}

bool is_cmov(const Decoded& d) {
    return d.insn.mnemonic >= ZYDIS_MNEMONIC_CMOVB && d.insn.mnemonic <= ZYDIS_MNEMONIC_CMOVZ;
}

void step(const Decoded& d, Regs& regs) {
    const ZydisDecodedOperand& dst = d.ops[0];
    const int r = is_reg(dst) ? gpr_index(dst.reg.value) : -1;
    if (r >= 0 && dst.size >= 32) {
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && is_imm(d.ops[1])) {
            regs[r] = masked(d.ops[1].imm.value.u, dst.size);
            return;
        }
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && is_reg(d.ops[1]) && gpr_index(d.ops[1].reg.value) >= 0) {
            const std::optional<u64> v = regs[gpr_index(d.ops[1].reg.value)];
            regs[r] = v ? std::optional<u64>(masked(*v, dst.size)) : std::nullopt;
            return;
        }
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_XOR && is_reg(d.ops[1]) && d.ops[1].reg.value == dst.reg.value) {
            regs[r] = 0;
            return;
        }
    }
    if (is_cmov(d) && r >= 0 && dst.size == 64 && is_reg(d.ops[1]) && gpr_index(d.ops[1].reg.value) >= 0) return;
    if (d.insn.mnemonic == ZYDIS_MNEMONIC_CALL) {
        for (const int volatile_reg : {0, 1, 2, 8, 9, 10, 11}) regs[volatile_reg].reset();
        return;
    }
    for (u8 k = 0; k < d.insn.operand_count; ++k) {
        const ZydisDecodedOperand& op = d.ops[k];
        if (is_reg(op) && (op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) && gpr_index(op.reg.value) >= 0) {
            regs[gpr_index(op.reg.value)].reset();
        }
    }
}

// The registers after a `cmovcc reg, reg` that moves. step() takes the side where it does not.
std::optional<Regs> cmov_fired(const Decoded& d, const Regs& regs) {
    if (!is_cmov(d) || !is_reg(d.ops[0]) || !is_reg(d.ops[1])) return std::nullopt;
    const int dst = gpr_index(d.ops[0].reg.value), src = gpr_index(d.ops[1].reg.value);
    if (dst < 0 || src < 0 || d.ops[0].size != 64) return std::nullopt;
    Regs fired = regs;
    fired[dst] = regs[src];
    return fired;
}

// Every way out of the body from instruction `k`, with what rax holds there. A path that leaves by a
// jump out of the body returns an unknown value. A store off the stack, or a path that runs off the
// decoded code, makes the body unreadable.
struct Exits {
    std::vector<std::optional<u64>> returns;
    bool readable = true;
};

void explore(const BodyCtx& body, std::size_t k, Regs regs, Exits& out, Visited& seen) {
    while (out.readable) {
        if (k >= body.code.size()) {
            out.readable = false;
            return;
        }
        // A loop, or a tail reached again in the same registers, adds no new exit. Not rax alone: the two
        // sides of a cmov into another register share rax.
        if (!seen.emplace(k, regs).second) return;
        const Decoded& d = body.code[k];
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_RET) {
            out.returns.push_back(regs[0]);
            return;
        }
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_INT3 || writes_memory_off_stack(d)) {
            out.readable = false;
            return;
        }
        if (d.insn.meta.category == ZYDIS_CATEGORY_UNCOND_BR || d.insn.meta.category == ZYDIS_CATEGORY_COND_BR) {
            const std::optional<u32> target = body.branch_target(d);
            const std::optional<std::size_t> to = target ? index_at(body, *target) : std::nullopt;
            if (d.insn.meta.category == ZYDIS_CATEGORY_UNCOND_BR) {
                if (!to) {
                    out.returns.push_back(std::nullopt);
                    return;
                }
                k = *to;
                continue;
            }
            if (!to) {
                out.readable = false;
                return;
            }
            explore(body, *to, regs, out, seen);
            ++k;
            continue;
        }
        if (const std::optional<Regs> fired = cmov_fired(d, regs)) explore(body, k + 1, *fired, out, seen);
        step(d, regs);
        ++k;
    }
}

// The one value every exit from `k` returns.
std::optional<u64> tail_constant(const BodyCtx& body, std::size_t k, const Regs& regs) {
    Exits exits;
    Visited seen;
    explore(body, k, regs, exits, seen);
    if (!exits.readable || exits.returns.empty() || !exits.returns.front()) return std::nullopt;
    for (const std::optional<u64>& v : exits.returns) {
        if (v != exits.returns.front()) return std::nullopt;
    }
    return exits.returns.front();
}

bool calls_symbol(const BodyCtx& body, const Decoded& d, std::string_view name) {
    for (const std::string_view s : body.call_symbols(d)) {
        if (s == name) return true;
    }
    return false;
}

bool is_test_al(const Decoded& d) {
    return d.insn.mnemonic == ZYDIS_MNEMONIC_TEST && is_reg(d.ops[0]) && is_reg(d.ops[1]) &&
           d.ops[0].reg.value == ZYDIS_REGISTER_AL && d.ops[1].reg.value == ZYDIS_REGISTER_AL;
}

// `v = expression_<id>_condition(...); result = F; if ( !?v ) return T; return result;`
bool called_condition(const BodyCtx& body, const std::string& accessor, FlowNodeRow& out) {
    std::size_t call = body.code.size();
    for (std::size_t k = 0; k < body.code.size(); ++k) {
        const Decoded& d = body.code[k];
        if (d.insn.mnemonic != ZYDIS_MNEMONIC_CALL) continue;
        if (call != body.code.size() || !calls_symbol(body, d, accessor)) return false;
        call = k;
    }
    if (call == body.code.size()) return false;

    Regs regs;
    std::size_t k = 0;
    for (; k < call; ++k) {
        if (is_branch(body.code[k]) || writes_memory_off_stack(body.code[k])) return false;
        step(body.code[k], regs);
    }
    step(body.code[call], regs);
    for (k = call + 1; k < body.code.size() && !is_test_al(body.code[k]); ++k) {
        const Decoded& d = body.code[k];
        if (is_branch(d) || writes_memory_off_stack(d)) return false;
        for (u8 o = 0; o < d.insn.operand_count; ++o) {
            if (is_reg(d.ops[o]) && (d.ops[o].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) &&
                gpr_index(d.ops[o].reg.value) == 0) {
                return false;
            }
        }
        step(d, regs);
    }
    for (++k; k < body.code.size() && body.code[k].insn.mnemonic == ZYDIS_MNEMONIC_MOV; ++k) {
        if (writes_memory_off_stack(body.code[k])) return false;
        step(body.code[k], regs);
    }
    if (k >= body.code.size()) return false;
    // `result = v ? T : F` as a conditional move on the test: the moved value is T, or F when it moves on v clear.
    const Decoded& select = body.code[k];
    if (select.insn.mnemonic == ZYDIS_MNEMONIC_CMOVZ || select.insn.mnemonic == ZYDIS_MNEMONIC_CMOVNZ) {
        const std::optional<Regs> fired = cmov_fired(select, regs);
        if (!fired) return false;
        const std::optional<u64> pin_true = tail_constant(body, k + 1, *fired);
        const std::optional<u64> pin_false = tail_constant(body, k + 1, regs);
        if (!pin_true || !pin_false) return false;
        out.fields.emplace("negate", select.insn.mnemonic == ZYDIS_MNEMONIC_CMOVZ ? "true" : "false");
        out.fields.emplace("pin_true", FactValue::bits(*pin_true));
        out.fields.emplace("pin_false", FactValue::bits(*pin_false));
        return true;
    }
    const Decoded& jcc = select;
    if (jcc.insn.mnemonic != ZYDIS_MNEMONIC_JZ && jcc.insn.mnemonic != ZYDIS_MNEMONIC_JNZ) return false;
    const std::optional<u32> target = body.branch_target(jcc);
    const std::optional<std::size_t> taken = target ? index_at(body, *target) : std::nullopt;
    if (!taken) return false;

    // The fall-through path is the `return T` the `if` guards; the branch skips it when v is set.
    const std::optional<u64> pin_true = tail_constant(body, k + 1, regs);
    const std::optional<u64> pin_false = tail_constant(body, *taken, regs);
    if (!pin_true || !pin_false) return false;
    out.fields.emplace("negate", jcc.insn.mnemonic == ZYDIS_MNEMONIC_JNZ ? "true" : "false");
    out.fields.emplace("pin_true", FactValue::bits(*pin_true));
    out.fields.emplace("pin_false", FactValue::bits(*pin_false));
    return true;
}

bool calls_any(const BodyCtx& body, bool (*matches)(std::string_view)) {
    for (const Decoded& d : body.code) {
        if (d.insn.mnemonic != ZYDIS_MNEMONIC_CALL && d.insn.mnemonic != ZYDIS_MNEMONIC_JMP) continue;
        for (const std::string_view s : body.call_symbols(d)) {
            if (matches(s)) return true;
        }
    }
    return false;
}

bool has_side_effect_call(std::string_view s) {
    return s.find("::nodefunction") != std::string_view::npos || s.find("::Execute") != std::string_view::npos ||
           s.find("event_handler") != std::string_view::npos || s.find("start_thread") != std::string_view::npos ||
           s.find("allocate_thread") != std::string_view::npos || s.find("execute_thread") != std::string_view::npos;
}

bool is_expression_call(std::string_view s) {
    return s.starts_with("expression_") || s.find("::function__") != std::string_view::npos;
}

bool is_node_function_call(std::string_view s) {
    return s.find("::") != std::string_view::npos && s.ends_with("_func");
}

// flow_facts.py's COND_VAR, which it checks before COND_EXPR: one graph variable tested for zero
// (data + disp compared with 0, then a zero or nonzero test of the flags) and no call. An ordered test
// (`cmovg`, `jl`) is the inlined condition `variable > 0`, which COND_VAR does not express.
bool tests_one_variable(const BodyCtx& body) {
    for (const Decoded& d : body.code) {
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_CALL) return false;
    }
    std::optional<std::size_t> test_at;
    for (const ChainAccess& a : body.chain_accesses()) {
        // a condition that also reads a function parameter is more than the one variable
        if (a.base == ChainBase::Thread && a.disp == kThreadFunctionCallData && !lift_kind_off("cond_expr_variable_and_parameter")) return false;
        if (a.base != ChainBase::Data) continue;
        if (a.store || test_at) return false;
        test_at = a.at;
    }
    if (!test_at) return false;
    const Decoded& d = body.code[*test_at];
    if (d.insn.mnemonic != ZYDIS_MNEMONIC_CMP || !is_imm(d.ops[1]) || d.ops[1].imm.value.u != 0) return false;
    if (lift_kind_off("cond_expr_ordered_test")) return true;
    for (std::size_t k = *test_at + 1; k < body.code.size(); ++k) {
        const Decoded& c = body.code[k];
        const ZydisMnemonic m = c.insn.mnemonic;
        const bool tests_flags = c.insn.meta.category == ZYDIS_CATEGORY_COND_BR || is_cmov(c) ||
                                 (m >= ZYDIS_MNEMONIC_SETB && m <= ZYDIS_MNEMONIC_SETZ);
        if (!tests_flags) {
            if (is_branch(c)) return true;
            continue;
        }
        return m == ZYDIS_MNEMONIC_JZ || m == ZYDIS_MNEMONIC_JNZ || m == ZYDIS_MNEMONIC_CMOVZ || m == ZYDIS_MNEMONIC_CMOVNZ ||
               m == ZYDIS_MNEMONIC_SETZ || m == ZYDIS_MNEMONIC_SETNZ;
    }
    return true;
}

// MSVC inlined the node's own `condition` accessor: the body computes the condition itself, has no
// side effect, and returns one of the two Branch pins.
bool inlined_condition(const BodyCtx& body, FlowNodeRow& out) {
    if (body.node_class || !body.variable_writes().empty() || calls_any(body, has_side_effect_call)) return false;
    if (tests_one_variable(body)) return false;
    // A node-function call without an expression call is flow_facts.py's BIND_INLINED.
    if (calls_any(body, is_node_function_call) && !calls_any(body, is_expression_call)) return false;
    Exits exits;
    Visited seen;
    explore(body, 0, Regs{}, exits, seen);
    if (!exits.readable) return false;
    bool returns_true = false, returns_false = false;
    for (const std::optional<u64>& v : exits.returns) {
        if (v == kBranchTrue) {
            returns_true = true;
        } else if (v == kBranchFalse) {
            returns_false = true;
        } else {
            return false;
        }
    }
    if (!returns_true || !returns_false) return false;
    out.fields.emplace("negate", "false");
    out.fields.emplace("pin_true", FactValue::bits(kBranchTrue));
    out.fields.emplace("pin_false", FactValue::bits(kBranchFalse));
    out.fields.emplace("inlined", "true");
    return true;
}

// The bool every `ret` of a call-free accessor leaves in al: each ret read back to the one write of rax
// before it, with no branch landing in between. A write other than a constant 0 or 1 into rax's low bytes
// reads as nothing.
std::optional<bool> returned_bool(const BodyCtx& fn) {
    std::set<std::size_t> joins;
    for (const Decoded& d : fn.code) {
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_CALL || writes_memory_off_stack(d)) return std::nullopt;
        if (d.insn.meta.category != ZYDIS_CATEGORY_COND_BR && d.insn.meta.category != ZYDIS_CATEGORY_UNCOND_BR) continue;
        const std::optional<u32> target = fn.branch_target(d);
        const std::optional<std::size_t> to = target ? index_at(fn, *target) : std::nullopt;
        if (!to) return std::nullopt;
        joins.insert(*to);
    }
    std::optional<bool> result;
    for (std::size_t r = 0; r < fn.code.size(); ++r) {
        if (fn.code[r].insn.mnemonic != ZYDIS_MNEMONIC_RET) continue;
        std::optional<u64> al;
        for (std::size_t k = r; k-- > 0 && !joins.contains(k + 1);) {
            const Decoded& d = fn.code[k];
            if (is_branch(d) || d.insn.mnemonic == ZYDIS_MNEMONIC_INT3) break;
            const bool writes_rax = std::any_of(d.ops, d.ops + d.insn.operand_count, [](const ZydisDecodedOperand& op) {
                return is_reg(op) && (op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) && gpr_index(op.reg.value) == 0;
            });
            if (!writes_rax) continue;
            const ZydisRegister dst = d.ops[0].reg.value;
            const bool low = is_reg(d.ops[0]) && (dst == ZYDIS_REGISTER_AL || dst == ZYDIS_REGISTER_EAX);
            if (low && d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && is_imm(d.ops[1])) al = d.ops[1].imm.value.u & 0xFF;
            if (low && d.insn.mnemonic == ZYDIS_MNEMONIC_XOR && is_reg(d.ops[1]) && d.ops[1].reg.value == dst) al = 0;
            break;
        }
        if (!al || *al > 1 || (result && *result != (*al == 1))) return std::nullopt;
        result = *al == 1;
    }
    return result;
}

}  // namespace

// MSVC folded the node's own condition accessor to a constant and the Branch to the pin it selects: the
// body is a stub returning that pin, and the kept accessor returns the constant.
bool folded_condition(const BodyCtx& body) {
    if (lift_kind_off("cond_expr_folded")) return false;
    const std::optional<u64> pin = stub_pin(body);
    if (!pin || (*pin != kBranchTrue && *pin != kBranchFalse)) return false;
    const std::optional<std::string> accessor = own_condition_accessor(body);
    const ScriptModule& m = body.index.module;
    const std::optional<u32> rva = accessor ? m.symbol_rva(*accessor) : std::nullopt;
    if (!rva) return false;
    const Result<std::span<const u8>> bytes = m.function_body(*accessor);
    if (!bytes.has_value()) return false;
    const BodyCtx fn{body.index, *accessor, 0, *rva, bytes.value(), decode(bytes.value()), nullptr};
    const std::optional<bool> condition = returned_bool(fn);
    return condition && *pin == (*condition ? kBranchTrue : kBranchFalse);
}

// flow_facts.py's COND_EXPR: a Branch on the node's own `expression_<id>_condition` accessor, called,
// inlined, or folded to a constant.
bool recognize_cond_expr(const BodyCtx& body, FlowNodeRow& out) {
    const std::optional<std::string> accessor = own_condition_accessor(body);
    if (!accessor) return false;
    if (folded_condition(body)) {
        out.fields.emplace("negate", "false");
        out.fields.emplace("pin_true", FactValue::bits(kBranchTrue));
        out.fields.emplace("pin_false", FactValue::bits(kBranchFalse));
        out.fields.emplace("inlined", "true");
        return true;
    }
    return called_condition(body, *accessor, out) || inlined_condition(body, out);
}

std::optional<std::string> own_condition_accessor(const BodyCtx& body) {
    constexpr std::string_view prefix = "execute_node_";
    if (!body.fn.starts_with(prefix)) return std::nullopt;
    std::string accessor = "expression_" + std::string(body.fn.substr(prefix.size())) + "_condition";
    if (!body.index.module.symbols().contains(accessor)) return std::nullopt;
    return accessor;
}

namespace {

constexpr i64 kThreadEndTime = 0x38;

// What a straight-line tail from `k` to its `ret` returns when the bool in al is `al`: MSVC lowers
// `return v ? T : F` to negate, subtract-with-borrow and decrement chains. Only rax and CF are
// modelled; a read of rax's upper bits before they are known gives nothing. A tail entered at the `sbb`
// of `neg rax; sbb rax, rax` starts from the carry that `neg` left, `cf`; one entered after a computed
// value starts from it, `rax`.
std::optional<u64> bool_tail(std::span<const Decoded> code, std::size_t k, u8 al, std::optional<bool> cf = std::nullopt,
                             std::optional<u64> rax = std::nullopt) {   // all 64 bits, once known
    u8 low = rax ? static_cast<u8>(*rax) : al;
    for (; k < code.size(); ++k) {
        const Decoded& d = code[k];
        const ZydisDecodedOperand& o0 = d.ops[0];
        const ZydisDecodedOperand& o1 = d.ops[1];
        const bool on_rax = is_reg(o0) && gpr_index(o0.reg.value) == 0;
        const bool on_rsp = is_reg(o0) && o0.reg.value == ZYDIS_REGISTER_RSP;
        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_RET:
            return rax;
        case ZYDIS_MNEMONIC_ADD:
        case ZYDIS_MNEMONIC_SUB:
            if (!on_rsp || !is_imm(o1)) return std::nullopt;
            break;
        case ZYDIS_MNEMONIC_NEG:
            if (!on_rax) return std::nullopt;
            if (o0.size == 8) {
                cf = low != 0;
                low = static_cast<u8>(-low);
                rax.reset();
            } else if (o0.size == 64 && rax) {
                cf = *rax != 0;
                rax = ~*rax + 1;
                low = static_cast<u8>(*rax);
            } else {
                return std::nullopt;
            }
            break;
        case ZYDIS_MNEMONIC_SBB:
            if (!on_rax || !is_reg(o1) || o1.reg.value != o0.reg.value || !cf || o0.size < 32) return std::nullopt;
            rax = masked(*cf ? ~u64{0} : 0, o0.size);
            low = static_cast<u8>(*rax);
            break;
        case ZYDIS_MNEMONIC_DEC:
        case ZYDIS_MNEMONIC_INC:
            if (!on_rax || !rax || o0.size < 32) return std::nullopt;
            rax = masked(d.insn.mnemonic == ZYDIS_MNEMONIC_INC ? *rax + 1 : *rax - 1, o0.size);
            low = static_cast<u8>(*rax);
            break;
        case ZYDIS_MNEMONIC_MOVZX:
            if (!on_rax || !is_reg(o1) || o1.reg.value != ZYDIS_REGISTER_AL) return std::nullopt;
            rax = low;
            break;
        default:
            return std::nullopt;
        }
    }
    return std::nullopt;
}

std::optional<u64> bool_tail(const BodyCtx& body, std::size_t k, u8 al, std::optional<bool> cf = std::nullopt,
                             std::optional<u64> rax = std::nullopt) {
    return bool_tail(std::span<const Decoded>(body.code), k, al, cf, rax);
}

bool writes_memory(const Decoded& d) {
    for (u8 k = 0; k < d.insn.operand_count; ++k) {
        if (d.ops[k].type == ZYDIS_OPERAND_TYPE_MEMORY && (d.ops[k].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) return true;
    }
    return false;
}

bool is_compare(ZydisMnemonic m) {
    return m == ZYDIS_MNEMONIC_CMP || m == ZYDIS_MNEMONIC_TEST || m == ZYDIS_MNEMONIC_COMISS || m == ZYDIS_MNEMONIC_UCOMISS ||
           m == ZYDIS_MNEMONIC_COMISD || m == ZYDIS_MNEMONIC_UCOMISD;
}

// What an inlined compare may do before it leaves its bool: load a value or a constant, zero a
// register, compare. Nothing is stored and nothing branches.
bool compare_operand_step(const Decoded& d) {
    if (writes_memory(d)) return false;
    switch (d.insn.mnemonic) {
    case ZYDIS_MNEMONIC_MOV:
    case ZYDIS_MNEMONIC_MOVZX:
    case ZYDIS_MNEMONIC_MOVSXD:
    case ZYDIS_MNEMONIC_MOVSS:
    case ZYDIS_MNEMONIC_MOVSD:
        return true;
    case ZYDIS_MNEMONIC_XOR:
        return is_reg(d.ops[0]) && is_reg(d.ops[1]) && d.ops[0].reg.value == d.ops[1].reg.value;
    default:
        return is_compare(d.insn.mnemonic);
    }
}

// Whether D, which reads at the delayinit flag's offset, reads a script variable that happens to lie there.
bool reads_variable_data(const BodyCtx& body, const Decoded& d) {
    if (lift_kind_off("wait_until_variable_offset")) return false;
    const std::size_t at = static_cast<std::size_t>(&d - body.code.data());
    const std::vector<ChainAccess> accesses = body.chain_accesses();
    const auto here = [&](const ChainAccess& a) { return a.at == at; };
    return std::any_of(accesses.begin(), accesses.end(), here) &&
           std::all_of(accesses.begin(), accesses.end(), [&](const ChainAccess& a) { return !here(a) || (a.base == ChainBase::Data && a.var); });
}

// An instruction an inlined condition accessor in [from, to) may hold: no store off its frame, no
// delayinit access, and a branch only to somewhere inside [from, to), which `target` gets.
bool inside_wait_accessor(const BodyCtx& body, const Decoded& d, std::size_t from, std::size_t to, std::optional<std::size_t>& target) {
    target.reset();
    if (writes_memory_off_stack(d)) return false;
    for (u8 o = 0; o < d.insn.operand_count_visible; ++o) {
        if (d.ops[o].type == ZYDIS_OPERAND_TYPE_MEMORY && d.ops[o].mem.disp.value == kNeedsDelayInitDisp && !reads_variable_data(body, d)) return false;
    }
    if (d.insn.meta.category == ZYDIS_CATEGORY_COND_BR || d.insn.meta.category == ZYDIS_CATEGORY_UNCOND_BR) {
        const std::optional<u32> rva = body.branch_target(d);
        target = rva ? index_at(body, *rva) : std::nullopt;
        if (!target || *target < from || *target >= to) return false;
    }
    return true;
}

// MSVC inlined the node's own condition accessor into the waiting code [from, to): it only evaluates
// engine expressions and other accessors and writes its own frame, then leaves the condition in al,
// or in a frame byte an output getter filled (a zero-extended byte of the frame). Returns where the tail that
// turns that bool into the returned pin starts.
std::optional<std::size_t> inlined_wait_tail(const BodyCtx& body, std::size_t from, std::size_t to) {
    std::optional<std::size_t> last_call;
    for (std::size_t j = from; j < to; ++j) {
        const Decoded& d = body.code[j];
        std::optional<std::size_t> target;
        if (!inside_wait_accessor(body, d, from, to, target)) return std::nullopt;
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_CALL) {
            const auto names = body.call_symbols(d);
            const auto reads = [](std::string_view s) { return is_expression_call(s) || is_node_function_call(s); };
            if (std::any_of(names.begin(), names.end(), has_side_effect_call) || std::none_of(names.begin(), names.end(), reads))
                return std::nullopt;
            last_call = j;
        }
    }
    if (!last_call) return std::nullopt;
    std::size_t tail = *last_call + 1;
    if (tail < to) {
        const Decoded& d = body.code[tail];
        const ZydisDecodedOperand& src = d.ops[1];
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_MOVZX && is_reg(d.ops[0]) && d.ops[0].reg.value == ZYDIS_REGISTER_EAX &&
            src.type == ZYDIS_OPERAND_TYPE_MEMORY && src.size == 8 && src.mem.base == ZYDIS_REGISTER_RSP && src.mem.index == ZYDIS_REGISTER_NONE)
            ++tail;
    }
    return tail;
}

// An instruction bool_tail follows.
bool bool_tail_step(const Decoded& d) {
    const bool on_rax = is_reg(d.ops[0]) && gpr_index(d.ops[0].reg.value) == 0;
    switch (d.insn.mnemonic) {
    case ZYDIS_MNEMONIC_ADD:
    case ZYDIS_MNEMONIC_SUB:
        return is_reg(d.ops[0]) && d.ops[0].reg.value == ZYDIS_REGISTER_RSP && is_imm(d.ops[1]);
    case ZYDIS_MNEMONIC_NEG:
    case ZYDIS_MNEMONIC_SBB:
    case ZYDIS_MNEMONIC_DEC:
    case ZYDIS_MNEMONIC_INC:
        return on_rax;
    case ZYDIS_MNEMONIC_MOVZX:
        return on_rax && is_reg(d.ops[1]) && d.ops[1].reg.value == ZYDIS_REGISTER_AL;
    default:
        return false;
    }
}

bool writes_gpr(const Decoded& d, int r) {
    for (u8 k = 0; k < d.insn.operand_count; ++k) {
        const ZydisDecodedOperand& op = d.ops[k];
        if (is_reg(op) && (op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) && gpr_index(op.reg.value) == r) return true;
    }
    return false;
}

// r = 0 ... r = flag ... rax = r + disp, at the last one: rax is the bool plus disp when nothing
// writes r between the zeroing and the setcc or between the setcc and the lea, and no branch from
// outside the zeroing..lea span lands inside it. Returns disp.
std::optional<i64> bool_plus_constant(const BodyCtx& body, std::size_t from, std::size_t lea,
                                      const std::vector<std::pair<std::size_t, std::size_t>>& branches) {
    const Decoded& l = body.code[lea];
    const ZydisDecodedOperand& m = l.ops[1];
    if (l.insn.mnemonic != ZYDIS_MNEMONIC_LEA || !is_reg(l.ops[0]) || gpr_index(l.ops[0].reg.value) != 0 || l.ops[0].size != 64 ||
        m.mem.index != ZYDIS_REGISTER_NONE || m.mem.base == ZYDIS_REGISTER_NONE) {
        return std::nullopt;
    }
    const int r = gpr_index(m.mem.base);
    if (r < 0) return std::nullopt;
    const auto last_writer = [&](std::size_t before) -> std::optional<std::size_t> {
        for (std::size_t j = before; j > from; --j) {
            if (writes_gpr(body.code[j - 1], r)) return j - 1;
        }
        return std::nullopt;
    };
    const std::optional<std::size_t> set = last_writer(lea);
    if (!set) return std::nullopt;
    const Decoded& s = body.code[*set];
    const bool high_byte = is_reg(s.ops[0]) && (s.ops[0].reg.value == ZYDIS_REGISTER_AH || s.ops[0].reg.value == ZYDIS_REGISTER_BH ||
                                                s.ops[0].reg.value == ZYDIS_REGISTER_CH || s.ops[0].reg.value == ZYDIS_REGISTER_DH);
    if (s.insn.mnemonic < ZYDIS_MNEMONIC_SETB || s.insn.mnemonic > ZYDIS_MNEMONIC_SETZ || !is_reg(s.ops[0]) || s.ops[0].size != 8 || high_byte) {
        return std::nullopt;
    }
    const std::optional<std::size_t> zero = last_writer(*set);
    if (!zero) return std::nullopt;
    const Decoded& z = body.code[*zero];
    if (z.insn.mnemonic != ZYDIS_MNEMONIC_XOR || !is_reg(z.ops[0]) || !is_reg(z.ops[1]) || z.ops[0].reg.value != z.ops[1].reg.value ||
        z.ops[0].size < 32) {
        return std::nullopt;
    }
    for (const auto& [source, target] : branches) {
        if (target > *zero && target <= lea && (source < *zero || source > lea)) return std::nullopt;
    }
    return m.mem.disp.value;
}

// The inlined accessor of [from, to) reads script state and calls nothing, so no call marks where its
// bool is left. Each `ret` ends a straight run of bool_tail's instructions that starts from that bool:
// A negation of al, or a negation and subtract-with-borrow on a number that is zero or not, or a
// bool_plus_constant. For either sense of the bool, every run returns the pin or -1, and both occur.
bool call_free_wait(const BodyCtx& body, std::size_t from, std::size_t to, u64 pin) {
    std::set<std::size_t> targets;
    std::vector<std::pair<std::size_t, std::size_t>> branches;   // source, target
    for (std::size_t j = from; j < to; ++j) {
        const Decoded& d = body.code[j];
        std::optional<std::size_t> target;
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_CALL || !inside_wait_accessor(body, d, from, to, target)) return false;
        if (target) {
            targets.insert(*target);
            branches.emplace_back(j, *target);
        }
    }
    bool leaves = false, waits = false;
    for (std::size_t r = from; r < to; ++r) {
        if (body.code[r].insn.mnemonic != ZYDIS_MNEMONIC_RET) continue;
        std::size_t start = r;
        while (start > from && !targets.count(start) && bool_tail_step(body.code[start - 1])) --start;
        // [decrement;] negate; subtract-with-borrow tests a loaded number against 0 or 1
        std::size_t neg = start;
        if (!lift_kind_off("wait_until_number_test")) {
            while (neg < r && (body.code[neg].insn.mnemonic == ZYDIS_MNEMONIC_DEC || body.code[neg].insn.mnemonic == ZYDIS_MNEMONIC_INC)) ++neg;
        }
        const Decoded& test = body.code[neg];
        const bool number = test.insn.mnemonic == ZYDIS_MNEMONIC_NEG &&
                            (test.ops[0].size == 64 || (test.ops[0].size == 32 && !lift_kind_off("wait_until_number_test")));
        if (number && (neg + 1 >= r || body.code[neg + 1].insn.mnemonic != ZYDIS_MNEMONIC_SBB)) return false;
        const std::optional<i64> lea_disp =
            start > from && !targets.count(start) ? bool_plus_constant(body, from, start - 1, branches) : std::nullopt;
        for (const u8 al : {u8{0}, u8{1}}) {
            const std::optional<u64> v = lea_disp ? bool_tail(body, start, al, std::nullopt, static_cast<u64>(al + *lea_disp))
                                         : number ? bool_tail(body, neg + 1, 0, al != 0)
                                                  : bool_tail(body, start, al);
            if (v == pin) {
                leaves = true;
            } else if (v == ~u64{0}) {
                waits = true;
            } else {
                return false;
            }
        }
    }
    return leaves && waits;
}

}  // namespace

bool compared_wait_tail(std::span<const Decoded> code, std::size_t from, u64 pin) {
    if (lift_kind_off("wait_until_compared_output")) return false;
    std::size_t ret = from;
    while (ret < code.size() && code[ret].insn.mnemonic != ZYDIS_MNEMONIC_RET) ++ret;
    if (ret >= code.size()) return false;
    std::optional<std::size_t> set, zero_test;
    for (std::size_t j = from; j < ret; ++j) {
        const Decoded& d = code[j];
        const bool on_rax = is_reg(d.ops[0]) && gpr_index(d.ops[0].reg.value) == 0;
        if (d.insn.mnemonic >= ZYDIS_MNEMONIC_SETB && d.insn.mnemonic <= ZYDIS_MNEMONIC_SETZ && on_rax &&
            d.ops[0].reg.value == ZYDIS_REGISTER_AL)
            set = j;
        if (!zero_test && d.insn.mnemonic == ZYDIS_MNEMONIC_NEG && on_rax && d.ops[0].size >= 32) zero_test = j;
    }
    std::optional<u64> met, unmet;
    std::size_t operands_end = 0;
    if (set) {
        // A compare stored in al: al is the bool; rax is all of it when it was zeroed before the compare
        if (*set == from || !is_compare(code[*set - 1].insn.mnemonic)) return false;
        operands_end = *set;
        bool rax_zero = false;
        for (std::size_t j = from; j < *set; ++j) {
            const Decoded& d = code[j];
            const bool writes_rax = is_reg(d.ops[0]) && gpr_index(d.ops[0].reg.value) == 0 && (d.ops[0].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE);
            if (writes_rax) rax_zero = d.insn.mnemonic == ZYDIS_MNEMONIC_XOR && d.ops[0].size >= 32;
        }
        met = bool_tail(code, *set + 1, 1, std::nullopt, rax_zero ? std::optional<u64>(1) : std::nullopt);
        unmet = bool_tail(code, *set + 1, 0, std::nullopt, rax_zero ? std::optional<u64>(0) : std::nullopt);
    } else if (zero_test) {
        // The value loaded, negated, subtracted with borrow: the carry is "the value is not zero"
        const std::size_t neg = *zero_test;
        if (neg == from || neg + 1 >= ret || code[neg + 1].insn.mnemonic != ZYDIS_MNEMONIC_SBB) return false;
        const Decoded& load = code[neg - 1];
        if (load.insn.mnemonic != ZYDIS_MNEMONIC_MOV || !is_reg(load.ops[0]) || load.ops[0].reg.value != code[neg].ops[0].reg.value ||
            load.ops[1].type != ZYDIS_OPERAND_TYPE_MEMORY)
            return false;
        operands_end = neg;
        met = bool_tail(code, neg + 1, 0, true);
        unmet = bool_tail(code, neg + 1, 0, false);
    } else {
        return false;
    }
    for (std::size_t j = from; j < operands_end; ++j) {
        if (!compare_operand_step(code[j])) return false;
    }
    if (!met || !unmet) return false;
    // a guard the must-fail drops: with it off any two returned values pass, a two-way branch among them
    if (lift_kind_off("wait_until_compared_leaves_or_waits")) return true;
    return (met == pin && unmet == ~u64{0}) || (met == ~u64{0} && unmet == pin);
}

// A Wait Until: `if (thread->endtime > 0) return P; return expression_<id>_condition(thread) ? P : -1;`.
// The thread runs the node again each step while it returns -1, so the condition is polled until it
// holds; an ending thread leaves by the same pin.
bool recognize_wait_until(const BodyCtx& body, FlowNodeRow& out) {
    constexpr std::string_view prefix = "execute_node_";
    if (!body.fn.starts_with(prefix)) return false;
    const std::string accessor = "expression_" + std::string(body.fn.substr(prefix.size())) + "_condition";
    if (!body.index.module.symbols().contains(accessor)) return false;

    std::size_t k = 0;
    for (; k < body.code.size(); ++k) {
        const Decoded& d = body.code[k];
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_CMP) break;
        const bool frame = d.insn.mnemonic == ZYDIS_MNEMONIC_SUB && is_reg(d.ops[0]) &&
                           d.ops[0].reg.value == ZYDIS_REGISTER_RSP && is_imm(d.ops[1]);
        if (!frame) return false;
    }
    if (k + 2 >= body.code.size()) return false;
    const Decoded& cmp = body.code[k];
    const ZydisDecodedOperand& m = cmp.ops[0];
    if (m.type != ZYDIS_OPERAND_TYPE_MEMORY || m.mem.base != ZYDIS_REGISTER_RCX || m.mem.index != ZYDIS_REGISTER_NONE ||
        m.mem.disp.value != kThreadEndTime || m.size != 64 || !is_imm(cmp.ops[1]) || cmp.ops[1].imm.value.u != 0) {
        return false;
    }
    // `jle wait` falls through to the ending return; `jg ending` jumps to it. MSVC may schedule a
    // register copy, which leaves the flags alone, between the compare and the jump.
    std::size_t at = k + 1;
    while (at + 1 < body.code.size() && body.code[at].insn.mnemonic == ZYDIS_MNEMONIC_MOV && is_reg(body.code[at].ops[0]) &&
           is_reg(body.code[at].ops[1]) && !lift_kind_off("wait_until_copy_before_jump"))
        ++at;
    const Decoded& jcc = body.code[at];
    const std::optional<u32> target = body.branch_target(jcc);
    const std::optional<std::size_t> taken = target ? index_at(body, *target) : std::nullopt;
    if (!taken) return false;
    std::size_t ending = 0, waiting = 0;
    if (jcc.insn.mnemonic == ZYDIS_MNEMONIC_JLE) {
        ending = at + 1;
        waiting = *taken;
    } else if (jcc.insn.mnemonic == ZYDIS_MNEMONIC_JNLE) {
        ending = *taken;
        waiting = at + 1;
    } else {
        return false;
    }
    const std::optional<u64> pin = tail_constant(body, ending, Regs{});
    if (!pin) return false;

    if (waiting >= body.code.size()) return false;
    const Decoded& call = body.code[waiting];
    if (call.insn.mnemonic == ZYDIS_MNEMONIC_CALL && calls_symbol(body, call, accessor)) {
        for (std::size_t j = waiting + 1; j < body.code.size(); ++j) {
            if (body.code[j].insn.mnemonic == ZYDIS_MNEMONIC_CALL) return false;
        }
        const std::optional<u64> held = bool_tail(body, waiting + 1, 1);
        const std::optional<u64> unmet = bool_tail(body, waiting + 1, 0);
        if (held != pin || unmet != ~u64{0}) return false;
        out.fields.emplace("pin", FactValue::bits(*pin));
        return true;
    }
    // The inlined accessor may end in a negation the call form keeps inside it, so either
    // sense of the inlined bool is the condition; the recompile calls the accessor itself.
    const std::size_t waiting_end = jcc.insn.mnemonic == ZYDIS_MNEMONIC_JLE ? body.code.size() : ending;
    if (waiting_end <= waiting) return false;
    if (!lift_kind_off("wait_until_call_free") && call_free_wait(body, waiting, waiting_end, *pin)) {
        out.fields.emplace("pin", FactValue::bits(*pin));
        out.fields.emplace("call_free", "true");
        return true;
    }
    const std::optional<std::size_t> tail = inlined_wait_tail(body, waiting, waiting_end);
    if (!tail) return false;
    const std::optional<u64> on_true = bool_tail(body, *tail, 1);
    const std::optional<u64> on_false = bool_tail(body, *tail, 0);
    const bool waits = (on_true == pin && on_false == ~u64{0}) || (on_true == ~u64{0} && on_false == pin);
    if (lift_kind_off("wait_until_inlined")) return false;
    // the inlined accessor may also compare the output it read, where bool_tail finds no bool yet
    if (!waits && !(waiting_end == body.code.size() && compared_wait_tail(body.code, *tail, *pin))) return false;
    out.fields.emplace("pin", FactValue::bits(*pin));
    return true;
}

}  // namespace echo::script::flow
