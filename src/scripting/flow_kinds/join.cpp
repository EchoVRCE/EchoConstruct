#include "recognizer.hpp"

#include <cstdio>

namespace echo::script::flow {

namespace {
constexpr i64 kThreadEndTime = 0x38;
constexpr i64 kThreadDataPtr = 0x08;

}  // namespace

// Stock's join, as its compiler emits it for every one in the shipped scripts (56 bodies in 12, one
// instruction sequence): the thread data's own `wait_<id>__` counter counts the thread's arrivals, and
// the arrival that reaches the node's count clears it and leaves by exit 0; the others leave by exit 1.
//   if (endtime > 0) return 0; if (++data->wait_<id>__ == N) { data->wait_<id>__ = 0; return 0; } return 1;
bool recognize_join(const BodyCtx& body, FlowNodeRow& out) {
    if (body.node_class) return false;
    std::vector<std::size_t> steps;
    for (std::size_t k = 0; k < body.code.size(); ++k) {
        if (body.code[k].insn.mnemonic == ZYDIS_MNEMONIC_INT3) break;
        steps.push_back(k);
    }
    if (steps.size() != 12) return false;
    const auto insn = [&](std::size_t i) -> const Decoded& { return body.code[steps[i]]; };
    const auto is = [&](std::size_t i, ZydisMnemonic m) { return insn(i).insn.mnemonic == m; };
    const auto reg = [&](std::size_t i, int op, ZydisRegister r) { return is_reg(insn(i).ops[op]) && insn(i).ops[op].reg.value == r; };
    const auto imm = [&](std::size_t i, int op, u64 v) { return is_imm(insn(i).ops[op]) && insn(i).ops[op].imm.value.u == v; };
    const auto mem = [&](std::size_t i, ZydisRegister base, i64 disp, u16 bits) {
        const ZydisDecodedOperand& op = insn(i).ops[0];
        return op.type == ZYDIS_OPERAND_TYPE_MEMORY && op.mem.base == base && op.mem.index == ZYDIS_REGISTER_NONE &&
               op.mem.disp.value == disp && op.size == bits;
    };
    const auto data_load = [&](std::size_t i) {
        const ZydisDecodedOperand& src = insn(i).ops[1];
        return is(i, ZYDIS_MNEMONIC_MOV) && reg(i, 0, ZYDIS_REGISTER_RAX) && src.type == ZYDIS_OPERAND_TYPE_MEMORY &&
               src.mem.base == ZYDIS_REGISTER_RCX && src.mem.index == ZYDIS_REGISTER_NONE && src.mem.disp.value == kThreadDataPtr;
    };
    const auto jumps_to = [&](std::size_t i, std::size_t step) {
        const std::optional<u32> t = body.branch_target(insn(i));
        return t && *t == body.rva_of(insn(step));
    };

    if (!is(3, ZYDIS_MNEMONIC_INC) || insn(3).ops[0].type != ZYDIS_OPERAND_TYPE_MEMORY) return false;
    const i64 slot = insn(3).ops[0].mem.disp.value;
    if (slot < 12 || slot % 4 != 0) return false;
    if (!is(0, ZYDIS_MNEMONIC_CMP) || !mem(0, ZYDIS_REGISTER_RCX, kThreadEndTime, 64) || !imm(0, 1, 0)) return false;
    if (!is(1, ZYDIS_MNEMONIC_JNLE) || !jumps_to(1, 8)) return false;
    if (!data_load(2)) return false;
    if (!mem(3, ZYDIS_REGISTER_RAX, slot, 32)) return false;
    if (!is(4, ZYDIS_MNEMONIC_CMP) || !mem(4, ZYDIS_REGISTER_RAX, slot, 32) || !is_imm(insn(4).ops[1])) return false;
    const u64 arrivals = insn(4).ops[1].imm.value.u;
    if (arrivals == 0 || arrivals > 0x7fffffff) return false;
    if (!is(5, ZYDIS_MNEMONIC_JNZ) || !jumps_to(5, 10)) return false;
    if (!data_load(6)) return false;
    if (!is(7, ZYDIS_MNEMONIC_MOV) || !mem(7, ZYDIS_REGISTER_RAX, slot, 32) || !imm(7, 1, 0)) return false;
    if (!is(8, ZYDIS_MNEMONIC_XOR) || !reg(8, 0, ZYDIS_REGISTER_EAX) || !reg(8, 1, ZYDIS_REGISTER_EAX)) return false;
    if (!is(9, ZYDIS_MNEMONIC_RET)) return false;
    if (!is(10, ZYDIS_MNEMONIC_MOV) || !reg(10, 0, ZYDIS_REGISTER_EAX) || !imm(10, 1, 1)) return false;
    if (!is(11, ZYDIS_MNEMONIC_RET)) return false;
    out.fields.emplace("arrivals", FactValue::bits(arrivals));
    out.fields.emplace("slot", FactValue::bits(static_cast<u64>(slot)));
    return true;
}

}  // namespace echo::script::flow
