#include "recognizer.hpp"
#include <echo/scripting/lift_switches.hpp>

#include <algorithm>

namespace echo::script::flow {
namespace {

// EXECUTION_THREAD field offsets (codegen.cpp's layout, 224 bytes on every PDB).
constexpr ZyanI64 kNodestate = 0x18;
constexpr ZyanI64 kFunctionCompleteSentinel = 0x78;
constexpr ZyanI64 kNeedsDelayInit = 0xDB;

constexpr u32 kVolatileGprs = (1u << 0) | (1u << 1) | (1u << 2) | (0xFu << 8);   // rax rcx rdx r8-r11

// Which registers hold the thread at each instruction, tracked linearly from rcx through register
// copies. A body is straight-line enough for this: the thread is copied once into a saved register.
// An early-return block restores saved registers, so the code after its ret or jmp resumes from
// the state at the conditional branch that skipped it.
std::vector<u32> thread_masks(std::span<const Decoded> code) {
    std::vector<u32> masks;
    masks.reserve(code.size());
    u32 mask = 1u << gpr_index(BodyCtx::thread_reg);
    u32 mask_at_branch = mask;
    for (const Decoded& d : code) {
        masks.push_back(mask);
        if (d.insn.meta.category == ZYDIS_CATEGORY_COND_BR) mask_at_branch = mask;
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_RET || d.insn.mnemonic == ZYDIS_MNEMONIC_JMP) {
            mask = mask_at_branch;
            continue;
        }
        const ZydisDecodedOperand& dst = d.ops[0];
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_CALL) {
            mask &= ~kVolatileGprs;
            continue;
        }
        if (d.insn.operand_count_visible == 0 || !is_reg(dst) || !(dst.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) continue;
        const int to = gpr_index(dst.reg.value);
        if (to < 0) continue;
        const bool copies_thread = d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && dst.size == 64 && is_reg(d.ops[1]) &&
                                   gpr_index(d.ops[1].reg.value) >= 0 && (mask >> gpr_index(d.ops[1].reg.value) & 1);
        if (copies_thread) mask |= 1u << to;
        else mask &= ~(1u << to);
    }
    return masks;
}

bool touches_thread_field(const Decoded& d, u32 thread_mask, ZyanI64 disp) {
    for (u8 k = 0; k < d.insn.operand_count_visible; ++k) {
        const ZydisDecodedOperand& op = d.ops[k];
        if (op.type != ZYDIS_OPERAND_TYPE_MEMORY || op.mem.index != ZYDIS_REGISTER_NONE) continue;
        const int base = gpr_index(op.mem.base);
        if (base >= 0 && (thread_mask >> base & 1) && op.mem.disp.value == disp) return true;
    }
    return false;
}

bool touches_any_thread_field(const Decoded& d, u32 thread_mask) {
    for (u8 k = 0; k < d.insn.operand_count_visible; ++k) {
        const ZydisDecodedOperand& op = d.ops[k];
        const int base = op.type == ZYDIS_OPERAND_TYPE_MEMORY ? gpr_index(op.mem.base) : -1;
        if (base >= 0 && (thread_mask >> base & 1)) return true;
    }
    return false;
}

// Symbols a direct branch or a rip-relative operand names.
std::vector<std::string_view> referenced_symbols(const BodyCtx& body, const Decoded& d) {
    std::vector<std::string_view> names;
    const auto add = [&](u32 target) {
        for (std::string_view s : body.index.symbols_at(target)) names.push_back(s);
    };
    if (const std::optional<u32> target = body.branch_target(d)) add(*target);
    for (u8 k = 0; k < d.insn.operand_count_visible; ++k) {
        const ZydisDecodedOperand& op = d.ops[k];
        if (op.type != ZYDIS_OPERAND_TYPE_MEMORY || op.mem.base != ZYDIS_REGISTER_RIP) continue;
        ZyanU64 target = 0;
        if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&d.insn, &op, body.rva_of(d), &target))) add(static_cast<u32>(target));
    }
    return names;
}

bool ends_with(std::string_view s, std::string_view tail) {
    return s.size() >= tail.size() && s.substr(s.size() - tail.size()) == tail;
}

// `<CLS>::<method>`, or MSVC's `?<method>@<CLS>@...`: CLS is the scope just around the method.
// `outer` reports whether CLS sits in a further scope.
std::pair<std::string_view, std::string_view> class_and_method(std::string_view sym, bool* outer = nullptr) {
    if (sym.starts_with('?')) {
        const size_t at = sym.find('@');
        if (at == std::string_view::npos || at == 1) return {};
        const size_t end = sym.find('@', at + 1);
        if (end == std::string_view::npos) return {};
        if (outer) *outer = end + 1 >= sym.size() || sym[end + 1] != '@';
        return {sym.substr(at + 1, end - at - 1), sym.substr(1, at - 1)};
    }
    const size_t sep = sym.rfind("::");
    if (sep == std::string_view::npos) return {};
    std::string_view cls = sym.substr(0, sep);
    const size_t scope = cls.rfind("::");
    if (outer) *outer = scope != std::string_view::npos;
    if (scope != std::string_view::npos) cls = cls.substr(scope + 2);
    return {cls, sym.substr(sep + 2)};
}

bool is_upper_ident(std::string_view s) {
    if (s.empty() || s[0] < 'A' || s[0] > 'Z') return false;
    return std::all_of(s.begin(), s.end(), [](char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; });
}

// flow_facts.py: `\b([A-Z][A-Z0-9_]*)::(?:nodefunction|\w+_func)\b`.
std::string_view bound_class(std::string_view sym) {
    const auto [cls, method] = class_and_method(sym);
    if (!is_upper_ident(cls)) return {};
    if (method == "nodefunction" || (method.size() > 5 && ends_with(method, "_func"))) return cls;
    return {};
}

// The one class a set of folded names agrees on, or empty when there is none or they disagree.
template <typename Pick>
std::string_view single_class(std::span<const std::string_view> names, Pick pick) {
    std::string_view found;
    for (std::string_view s : names) {
        const std::string_view cls = pick(s);
        if (cls.empty()) continue;
        if (!found.empty() && found != cls) return {};
        found = cls;
    }
    return found;
}

std::string_view nodefunction_class(std::span<const std::string_view> names) {
    return single_class(names, [](std::string_view s) -> std::string_view {
        bool outer = false;
        const auto [cls, method] = class_and_method(s, &outer);
        return method == "nodefunction" && !outer ? cls : std::string_view{};
    });
}

bool reads_needsdelayinit(std::span<const Decoded> code, std::span<const u32> masks) {
    for (size_t i = 0; i < code.size(); ++i)
        if (touches_thread_field(code[i], masks[i], kNeedsDelayInit)) return true;
    return false;
}

// flow_facts.py's bind_inlined delayinit: `if (needsdelayinit) return -1;` directly before
// `if (nodestate > 0 || CLS::nodefunction(...))`.
bool delayinit_before_nodefunction(const BodyCtx& body, std::span<const u32> masks, std::string_view cls) {
    const std::span<const Decoded> code = body.code;
    for (size_t i = 0; i < code.size(); ++i) {
        if (!touches_thread_field(code[i], masks[i], kNeedsDelayInit)) continue;
        size_t j = i + 1;
        while (j < code.size() && !touches_any_thread_field(code[j], masks[j])) {
            if (code[j].insn.mnemonic == ZYDIS_MNEMONIC_CALL) return false;
            ++j;
        }
        if (j >= code.size() || code[j].insn.mnemonic != ZYDIS_MNEMONIC_CMP || !touches_thread_field(code[j], masks[j], kNodestate))
            return false;
        for (size_t k = j + 1; k < code.size(); ++k) {
            if (code[k].insn.mnemonic != ZYDIS_MNEMONIC_CALL) continue;
            return nodefunction_class(referenced_symbols(body, code[k])) == cls;
        }
        return false;
    }
    return false;
}

// The second argument (rdx) of the call at `call_at` is the address of a frame local.
bool passes_stack_address(std::span<const Decoded> code, size_t call_at) {
    for (size_t i = call_at; i-- > 0;) {
        const Decoded& d = code[i];
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_CALL) return false;
        const ZydisDecodedOperand& dst = d.ops[0];
        if (d.insn.operand_count_visible == 0 || !is_reg(dst) || gpr_index(dst.reg.value) != 2) continue;
        if (!(dst.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) continue;
        if (d.insn.mnemonic != ZYDIS_MNEMONIC_LEA) return false;
        const ZydisRegister base = d.ops[1].mem.base;
        return base == ZYDIS_REGISTER_RSP || base == ZYDIS_REGISTER_RBP;
    }
    return false;
}

// flow_facts.py's EXPR_DEP mark: an `expression_<id>_<port>` accessor or a `::function__`. The name is the
// function's own, without its class: R15UPDATEOBJECTIVENODE's setter for its `completeexpression` port,
// `completeexpression_func`, stores a bound value and evaluates nothing.
bool is_expression_call(std::string_view sym) {
    const std::string_view method = class_and_method(sym).second;
    if (lift_kind_off("bind_port_named_expression")) return sym.find("expression_") != std::string_view::npos || method == "function__";
    const std::string_view own = method.empty() ? sym : method;
    return own.starts_with("expression_") || own == "function__";
}

// A lambda the module defines evaluates an expression when its own code calls one (38965d90's Teleport
// evaluates its TRANSFORMEXPRESSION inside `<lambda_...>::operator()`); the op lift walks it in place.
bool lambda_evaluates_expression(const BodyCtx& body, std::string_view sym) {
    if (!sym.starts_with("<lambda_") || !sym.ends_with(">::operator()") || lift_kind_off("delayinit_through_lambda")) return false;
    const ScriptModule& m = body.index.module;
    const std::optional<u32> rva = m.symbol_rva(sym);
    const Result<std::span<const u8>> bytes = m.function_body(sym);
    if (!rva || !bytes.has_value()) return false;
    const BodyCtx lambda{body.index, sym, 0, *rva, bytes.value(), decode(bytes.value()), nullptr};
    for (const Decoded& d : lambda.code) {
        if (d.insn.mnemonic != ZYDIS_MNEMONIC_CALL && d.insn.mnemonic != ZYDIS_MNEMONIC_JMP) continue;
        for (std::string_view s : referenced_symbols(lambda, d))
            if (is_expression_call(s)) return true;
    }
    return false;
}

}  // namespace

// The first needsdelayinit check comes before the first expression call: stock yields before it
// evaluates an input, instead of after it. Other calls may come first (0x1f9db7fc's metrics send
// constructs its node), and they evaluate nothing.
bool delayinit_before_expression(const BodyCtx& body) {
    const std::vector<u32> masks = thread_masks(body.code);
    const bool past_calls = !lift_kind_off("delayinit_early_past_calls");
    for (size_t i = 0; i < body.code.size(); ++i) {
        if (touches_thread_field(body.code[i], masks[i], kNeedsDelayInit)) return true;
        const ZydisMnemonic m = body.code[i].insn.mnemonic;
        if (m != ZYDIS_MNEMONIC_CALL && m != ZYDIS_MNEMONIC_JMP) continue;
        if (!past_calls && m == ZYDIS_MNEMONIC_CALL) return false;
        for (std::string_view s : referenced_symbols(body, body.code[i]))
            if (is_expression_call(s) || lambda_evaluates_expression(body, s)) return false;
    }
    return false;
}

namespace {

void emit_bind(FlowNodeRow& out, std::string_view cls, bool delayinit, const BodyCtx& body) {
    if (!cls.empty()) out.fields.emplace("cls", std::string(cls));
    if (!delayinit) return;
    out.fields.emplace("delayinit", "true");
    if (delayinit_before_expression(body)) out.fields.emplace("delayinit_early", "true");
}

bool is_frame_noise(const Decoded& d) {
    const ZydisDecodedOperand& dst = d.ops[0];
    switch (d.insn.mnemonic) {
    case ZYDIS_MNEMONIC_INT3:
    case ZYDIS_MNEMONIC_NOP:
    case ZYDIS_MNEMONIC_PUSH:
    case ZYDIS_MNEMONIC_POP:
        return true;
    case ZYDIS_MNEMONIC_SUB:
    case ZYDIS_MNEMONIC_ADD:
        return is_reg(dst) && dst.reg.value == ZYDIS_REGISTER_RSP && is_imm(d.ops[1]);
    case ZYDIS_MNEMONIC_MOV:
        return is_reg(dst) && is_reg(d.ops[1]);
    case ZYDIS_MNEMONIC_XOR:   // the nullptr argument
        return is_reg(dst) && is_reg(d.ops[1]) && dst.reg.value == d.ops[1].reg.value && gpr_index(dst.reg.value) == 2;
    default:
        return false;
    }
}

}  // namespace

// flow_facts.py's NODEFN, exactly:
// `if (nodestate > 0 || CLS::nodefunction(t, nullptr) < 0) return CLS::nodefunction(t, nullptr); else return 0;`
// as `if (nodestate <= 0 && CLS::nodefunction() >= 0) return 0; return CLS::nodefunction()`.
bool recognize_nodefn(const BodyCtx& body, FlowNodeRow& out) {
    const std::vector<u32> masks = thread_masks(body.code);
    std::vector<size_t> shape;
    for (size_t i = 0; i < body.code.size(); ++i)
        if (!is_frame_noise(body.code[i])) shape.push_back(i);

    const auto mnemonic = [&](size_t k) { return body.code[shape[k]].insn.mnemonic; };
    const bool tail_jmp = shape.size() == 8 && mnemonic(7) == ZYDIS_MNEMONIC_JMP;
    // The nullptr second argument rules out a local node, which would make the body BIND_INLINED.
    const bool tail_call = shape.size() == 9 && mnemonic(7) == ZYDIS_MNEMONIC_CALL && mnemonic(8) == ZYDIS_MNEMONIC_RET;
    if (!tail_jmp && !tail_call) return false;
    const ZydisMnemonic head[] = {ZYDIS_MNEMONIC_CMP, ZYDIS_MNEMONIC_JNLE, ZYDIS_MNEMONIC_CALL, ZYDIS_MNEMONIC_TEST,
                                  ZYDIS_MNEMONIC_JS, ZYDIS_MNEMONIC_XOR, ZYDIS_MNEMONIC_RET};
    for (size_t k = 0; k < std::size(head); ++k)
        if (mnemonic(k) != head[k]) return false;

    const Decoded& cmp = body.code[shape[0]];
    if (!touches_thread_field(cmp, masks[shape[0]], kNodestate) || !is_imm(cmp.ops[1]) || cmp.ops[1].imm.value.u != 0) return false;
    const Decoded& zero = body.code[shape[5]];
    if (!is_reg(zero.ops[0]) || gpr_index(zero.ops[0].reg.value) != 0 || zero.ops[1].reg.value != zero.ops[0].reg.value) return false;
    const std::optional<u32> late = body.branch_target(body.code[shape[1]]);
    if (!late || late != body.branch_target(body.code[shape[4]])) return false;

    const std::string_view cls = nodefunction_class(referenced_symbols(body, body.code[shape[2]]));
    if (cls.empty() || nodefunction_class(referenced_symbols(body, body.code[shape[7]])) != cls) return false;
    out.fields.emplace("cls", std::string(cls));
    return true;
}

// flow_facts.py's BIND_CALL: the body calls `<CLS>::Execute`.
bool recognize_bind_call(const BodyCtx& body, FlowNodeRow& out) {
    const bool calls_execute = std::any_of(body.code.begin(), body.code.end(), [&](const Decoded& d) {
        const auto names = body.call_symbols(d);
        return std::any_of(names.begin(), names.end(), [](std::string_view s) { return ends_with(s, "::Execute"); });
    });
    if (!calls_execute) return false;
    const std::vector<u32> masks = thread_masks(body.code);
    emit_bind(out, {}, reads_needsdelayinit(body.code, masks), body);
    return true;
}

// flow_facts.py's BIND_INLINED: a frame local of the node's own class passed to its nodefunction, or (when no earlier kind's marks are present)
// a reference to `<CLS>::nodefunction` or `<CLS>::*_func`.
bool recognize_bind_inlined(const BodyCtx& body, FlowNodeRow& out) {
    const std::vector<u32> masks = thread_masks(body.code);
    for (size_t i = 0; i < body.code.size(); ++i) {
        if (body.code[i].insn.mnemonic != ZYDIS_MNEMONIC_CALL || !passes_stack_address(body.code, i)) continue;
        const std::string_view local = nodefunction_class(referenced_symbols(body, body.code[i]));
        // An expression node evaluated inline also passes a frame local; only the node's own class counts.
        if (local.empty() || !body.node_class || local != *body.node_class) continue;
        emit_bind(out, local, delayinit_before_nodefunction(body, masks, local), body);
        return true;
    }
    std::string_view cls;
    for (size_t i = 0; i < body.code.size(); ++i) {
        const Decoded& d = body.code[i];
        if (touches_thread_field(d, masks[i], kFunctionCompleteSentinel)) return false;   // FUNCALL
        const std::vector<std::string_view> names = referenced_symbols(body, d);
        for (std::string_view s : names) {
            if (is_expression_call(s)) return false;                                                       // EXPR_DEP
            if (s.find("event_handler") != std::string_view::npos) return false;                              // EVENT_SEND
        }
        if (cls.empty()) cls = single_class(names, bound_class);
    }
    if (cls.empty()) return false;
    emit_bind(out, cls, delayinit_before_nodefunction(body, masks, cls), body);
    return true;
}

}  // namespace echo::script::flow
