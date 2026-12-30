#include "call_tracker.hpp"
#include <echo/scripting/lift_switches.hpp>

#include <algorithm>
#include <array>
#include <optional>

namespace echo::script::flow {
namespace {

// MSVC may keep the thread in a volatile register across the call to an accessor it compiled alongside
// (r11 = thread; expression_..(); compare a flag at r11): a register stock reads the thread
// through after a call held it across that call, so only a write to it drops it.
bool reads_delayinit_through_call(std::span<const Decoded> code) {
    u32 held = 1u << gpr_index(BodyCtx::thread_reg);
    for (const Decoded& d : code) {
        for (u8 k = 0; k < d.insn.operand_count_visible; ++k) {
            const ZydisDecodedOperand& op = d.ops[k];
            if (op.type != ZYDIS_OPERAND_TYPE_MEMORY || op.mem.index != ZYDIS_REGISTER_NONE || op.mem.disp.value != kNeedsDelayInitDisp) continue;
            const int base = gpr_index(op.mem.base);
            if (base >= 0 && (held >> base & 1) && !(op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) return true;
        }
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_CALL || d.insn.operand_count_visible == 0) continue;
        const ZydisDecodedOperand& dst = d.ops[0];
        if (!is_reg(dst) || !(dst.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) continue;
        const int to = gpr_index(dst.reg.value);
        if (to < 0) continue;
        const bool copies_thread = d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && dst.size == 64 && is_reg(d.ops[1]) &&
                                   gpr_index(d.ops[1].reg.value) >= 0 && (held >> gpr_index(d.ops[1].reg.value) & 1);
        held = copies_thread ? held | 1u << to : held & ~(1u << to);
    }
    return false;
}

struct Lea {
    int base = -1;
    i64 disp = 0;
    bool operator==(const Lea&) const = default;
};

bool same_gpr(const ZydisDecodedOperand& op, ZydisRegister r) {
    return is_reg(op) && gpr_index(op.reg.value) >= 0 && gpr_index(op.reg.value) == gpr_index(r);
}

// The text the node's own accessor returns, copied into the function's parameter block as
// CFixedStringT<64> assigns (a function's text output). The accessor fills a frame buffer passed in
// rcx; then, with counter n zero:
//   P = [thread+0C8h] + K; if P == S skip; D = P - S;
//   loop: c = byte [S]; if !c leave; ++n; [D+S] = c; ++S; while n < 3Fh; then byte [P+n] = 0
// S is that buffer: the address of it, or rax, which the accessor returns it in. Returns K, or nullopt for
// any other shape, a second call, or a store through a pointer the body holds.
std::optional<i64> text_output_offset(const BodyCtx& body, std::string_view accessor) {
    const auto& code = body.code;
    tracking::Tracker regs(body);
    std::optional<Lea> result;   // the buffer the accessor was passed
    std::array<std::optional<Lea>, 16> lea_of{};
    bool rax_is_result = false;
    int calls = 0;
    const auto lea_operand = [](const ZydisDecodedOperand& m) {
        return m.type == ZYDIS_OPERAND_TYPE_MEMORY && m.mem.index == ZYDIS_REGISTER_NONE && gpr_index(m.mem.base) >= 0
                   ? std::optional<Lea>(Lea{gpr_index(m.mem.base), m.mem.disp.value})
                   : std::nullopt;
    };
    const auto holds_result = [&](ZydisRegister r) {
        const int g = gpr_index(r);
        return g >= 0 && ((g == gpr_index(ZYDIS_REGISTER_RAX) && rax_is_result) || (result && lea_of[g] == result));
    };
    for (std::size_t i = 0; i < code.size(); ++i) {
        const Decoded& d = code[i];
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_CALL) {
            const auto names = body.call_symbols(d);
            if (++calls > 1 || std::none_of(names.begin(), names.end(), [&](std::string_view s) { return s == accessor; }))
                return std::nullopt;
            result = lea_of[gpr_index(ZYDIS_REGISTER_RCX)];
            if (!result) return std::nullopt;
            for (auto& l : lea_of) l.reset();
            rax_is_result = true;
            regs.step(d);
            continue;
        }
        const ZydisDecodedOperand& dst = d.ops[0];
        if (dst.type == ZYDIS_OPERAND_TYPE_MEMORY && (dst.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) {
            const tracking::Value* base = regs.base_of(dst);
            if (base != nullptr && tracking::is_pointer(base->sym)) return std::nullopt;
        }
        if (calls == 1 && d.insn.mnemonic == ZYDIS_MNEMONIC_MOVZX && i + 10 <= code.size() && d.ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY &&
            d.ops[1].size == 8 && d.ops[1].mem.index == ZYDIS_REGISTER_NONE && d.ops[1].mem.disp.value == 0 && is_reg(d.ops[0]) &&
            holds_result(d.ops[1].mem.base)) {
            const Decoded* l = &code[i];
            const ZydisRegister s = d.ops[1].mem.base, c = d.ops[0].reg.value;
            const ZydisDecodedOperand& out = l[4].ops[0];
            const ZydisDecodedOperand& end = l[9].ops[0];
            if (l[1].insn.mnemonic != ZYDIS_MNEMONIC_TEST || !same_gpr(l[1].ops[0], c) || !same_gpr(l[1].ops[1], c) ||
                l[2].insn.mnemonic != ZYDIS_MNEMONIC_JZ || body.branch_target(l[2]) != body.rva_of(l[8]) ||
                l[3].insn.mnemonic != ZYDIS_MNEMONIC_INC || !is_reg(l[3].ops[0]) || l[4].insn.mnemonic != ZYDIS_MNEMONIC_MOV ||
                out.type != ZYDIS_OPERAND_TYPE_MEMORY || out.size != 8 || out.mem.disp.value != 0 || out.mem.scale > 1 ||
                !same_gpr(l[4].ops[1], c) || l[5].insn.mnemonic != ZYDIS_MNEMONIC_INC || !same_gpr(l[5].ops[0], s) ||
                l[6].insn.mnemonic != ZYDIS_MNEMONIC_CMP || !same_gpr(l[6].ops[0], l[3].ops[0].reg.value) || !is_imm(l[6].ops[1]) ||
                l[6].ops[1].imm.value.u != 0x3F || l[7].insn.mnemonic != ZYDIS_MNEMONIC_JB || body.branch_target(l[7]) != body.rva_of(l[0]) ||
                l[8].insn.mnemonic != ZYDIS_MNEMONIC_MOV || !same_gpr(l[8].ops[0], ZYDIS_REGISTER_RAX) ||
                !same_gpr(l[8].ops[1], l[3].ops[0].reg.value) || l[9].insn.mnemonic != ZYDIS_MNEMONIC_MOV ||
                end.type != ZYDIS_OPERAND_TYPE_MEMORY || end.size != 8 || end.mem.disp.value != 0 || end.mem.scale > 1 ||
                !is_imm(l[9].ops[1]) || l[9].ops[1].imm.value.u != 0)
                return std::nullopt;
            const tracking::Value& n = regs.reg(l[3].ops[0].reg.value);
            if (n.sym != tracking::Sym::Imm || n.imm != 0) return std::nullopt;
            // the terminator goes to P plus the count; the loop stores through D = P - S
            const ZydisRegister p = gpr_index(end.mem.base) == gpr_index(ZYDIS_REGISTER_RAX) ? end.mem.index : end.mem.base;
            const ZydisRegister dr = gpr_index(out.mem.base) == gpr_index(s) ? out.mem.index : out.mem.base;
            const tracking::Value& block = regs.reg(p);
            if (block.sym != tracking::Sym::CallData || gpr_index(dr) < 0 || gpr_index(dr) == gpr_index(s)) return std::nullopt;
            bool copied = false, offset = false;
            for (std::size_t k = 0; k < i; ++k) {
                const Decoded& e = code[k];
                if (e.insn.operand_count_visible < 2 || !same_gpr(e.ops[0], dr)) continue;
                if (e.insn.mnemonic == ZYDIS_MNEMONIC_MOV) copied = same_gpr(e.ops[1], p), offset = false;
                else if (e.insn.mnemonic == ZYDIS_MNEMONIC_SUB) offset = copied && is_reg(e.ops[1]);
                else copied = offset = false;
            }
            if (!offset) return std::nullopt;
            return block.off;
        }
        if (is_reg(dst) && (dst.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) && gpr_index(dst.reg.value) >= 0) {
            const int g = gpr_index(dst.reg.value);
            lea_of[g] = d.insn.mnemonic == ZYDIS_MNEMONIC_LEA ? lea_operand(d.ops[1]) : std::nullopt;
            if (g == gpr_index(ZYDIS_REGISTER_RAX)) rax_is_result = false;
        }
        regs.step(d);
    }
    return std::nullopt;
}

}  // namespace

// flow_facts.py's EXPR_DEP: the body calls an expression accessor or a `::function__`, and no Bind's
// Execute or event send. A node class does not exclude it: on the proven 32 every node-class body that
// reads an expression is EXPR_DEP, whether or not it shows the class local flow_facts.py keys on.
bool recognize_expr_dep(const BodyCtx& body, FlowNodeRow& out) {
    bool calls_expression = false, calls_external = false;
    for (const Decoded& d : body.code) {
        if (d.insn.mnemonic != ZYDIS_MNEMONIC_CALL && d.insn.mnemonic != ZYDIS_MNEMONIC_JMP) continue;
        for (const std::string_view s : body.call_symbols(d)) {
            if (s.ends_with("::Execute") || s.find("event_handler") != std::string_view::npos) return false;
            calls_expression |= s.starts_with("expression_") || s.find("::function__") != std::string_view::npos;
            calls_external |= s.starts_with("EXTERNALFUNCTIONNODE::");
        }
    }
    // flow_facts.py reads a function call before an expression: a call whose argument an expression
    // computes is FUNCALL there, and no recognizer reads that argument yet
    if (!calls_expression || arms_call_sentinel(body)) return false;
    // A set-variable body yields on needsdelayinit right after its accessor, or not at all: 255 of the
    // 2,752 shipped expression writes do not, and no class, variable kind or initialize reachability
    // separates them, so the body is read.
    const std::vector<ChainAccess> accesses = body.chain_accesses();
    bool reads_delayinit = false;
    for (const ChainAccess& a : accesses)
        reads_delayinit |= a.base == ChainBase::Thread && a.disp == kNeedsDelayInitDisp && !a.store;
    if (!reads_delayinit) reads_delayinit = reads_delayinit_through_call(body.code);
    out.fields.emplace("expr_yield", reads_delayinit ? "true" : "false");
    // the test after the last input accessor: the node yields once its inputs are in, before it runs
    // (8cad334a's Set Text 2 copies its text through an accessor, then tests)
    std::size_t last_accessor = 0;
    for (std::size_t i = 0; i < body.code.size(); ++i) {
        const ZydisMnemonic m = body.code[i].insn.mnemonic;
        if (m != ZYDIS_MNEMONIC_CALL && m != ZYDIS_MNEMONIC_JMP) continue;
        for (const std::string_view s : body.call_symbols(body.code[i]))
            if (s.starts_with("expression_") || s.find("::function__") != std::string_view::npos) last_accessor = i + 1;
    }
    const bool yields_after_inputs = std::any_of(accesses.begin(), accesses.end(), [&](const ChainAccess& a) {
        return a.base == ChainBase::Thread && a.disp == kNeedsDelayInitDisp && !a.store && a.at >= last_accessor;
    });
    if (yields_after_inputs && !lift_kind_off("expr_dep_yield_after_inputs")) out.fields.emplace("yield_after_inputs", "true");
    // stock yields before the first expression too when an earlier input of the node has run
    // (0xf1b93893's Apply Item reads its actor and item, yields, then evaluates the slot)
    if (reads_delayinit && !lift_kind_off("expr_dep_early_yield") && delayinit_before_expression(body))
        out.fields.emplace("delayinit_early", "true");
    const std::string accessor = "expression_" + std::string(body.fn.substr(body.fn.rfind('_') + 1)) + "_value";
    if (const std::optional<i64> at = text_output_offset(body, accessor)) {
        out.fields.emplace("param_out", FactValue::bits(static_cast<u64>(*at)));
        out.fields.emplace("size", FactValue::bits(u64{64}));
    } else if (const std::optional<ScalarOutput> scalar = scalar_output_store(body)) {
        out.fields.emplace("param_out", FactValue::bits(static_cast<u64>(scalar->offset)));
        out.fields.emplace("size", FactValue::bits(u64{scalar->size}));
    }
    // a call into another actor's script function with an argument the node's own accessor computes
    if (calls_external) {
        std::string why;
        if (!read_external_call(body, out, why)) out.fields.emplace("ext_why", why);
    }
    return true;
}

}  // namespace echo::script::flow
