#include "recognizer.hpp"
#include <echo/scripting/lift_switches.hpp>

#include <vector>

namespace echo::script::flow {

namespace {

bool is_category(const Decoded& d, ZydisInstructionCategory c) { return d.insn.meta.category == c; }

bool adjusts_rsp(const Decoded& d, ZydisMnemonic m, u64 bytes) {
    return d.insn.mnemonic == m && is_reg(d.ops[0]) && d.ops[0].reg.value == ZYDIS_REGISTER_RSP && is_imm(d.ops[1]) &&
           d.ops[1].imm.value.u == bytes;
}

// The pin after MSVC's leftover of the node-name copy: a frame of F bytes, a length scan of the name text in the
// module's image with its terminator stored in the frame, then the pin returned. Nothing
// is called, only the image is read, only the frame written, and every branch lands inside the scan.
std::optional<u64> pin_after_name_copy(const BodyCtx& body) {
    const std::vector<Decoded>& code = body.code;
    std::size_t ret = 0;
    while (ret < code.size() && code[ret].insn.mnemonic != ZYDIS_MNEMONIC_RET) ++ret;
    if (ret < 3 || ret == code.size() || !is_imm(code[0].ops[1]) || !adjusts_rsp(code[0], ZYDIS_MNEMONIC_SUB, code[0].ops[1].imm.value.u) ||
        !adjusts_rsp(code[ret - 1], ZYDIS_MNEMONIC_ADD, code[0].ops[1].imm.value.u)) {
        return std::nullopt;
    }
    const std::size_t pin_at = ret - 2;
    for (std::size_t k = 1; k < pin_at; ++k) {
        const Decoded& d = code[k];
        if (is_category(d, ZYDIS_CATEGORY_CALL) || is_category(d, ZYDIS_CATEGORY_CMOV) || d.insn.mnemonic == ZYDIS_MNEMONIC_RET) return std::nullopt;
        if (!is_category(d, ZYDIS_CATEGORY_COND_BR) && !is_category(d, ZYDIS_CATEGORY_UNCOND_BR)) continue;
        const std::optional<u32> target = body.branch_target(d);
        if (!target || *target <= body.rva_of(code[0]) || *target > body.rva_of(code[pin_at])) return std::nullopt;
    }
    for (const ChainAccess& a : body.chain_accesses(true)) {
        if (a.at >= pin_at || a.base != ChainBase::Rdata || a.store) return std::nullopt;
    }
    std::vector<Decoded> tail{code[pin_at]};
    tail.insert(tail.end(), code.begin() + static_cast<std::ptrdiff_t>(ret), code.end());
    return returned_constant(tail);
}

}  // namespace

std::optional<u64> stub_pin(const BodyCtx& body) {
    std::optional<u64> pin = returned_constant(body.code);
    if (!pin && !lift_kind_off("stub_name_copy")) pin = pin_after_name_copy(body);
    return pin;
}

// flow_facts.py's STUB: an exit stub, `return <pin>;`, possibly behind the dead node-name copy. A Branch
// whose condition folded to a constant has the same body; COND_EXPR takes it.
bool recognize_stub(const BodyCtx& body, FlowNodeRow& out) {
    const std::optional<u64> pin = stub_pin(body);
    if (!pin || folded_condition(body) || single_exit_shuffle(body)) return false;
    out.fields.emplace("pin", FactValue::bits(*pin));
    return true;
}

}  // namespace echo::script::flow
