#include "recognizer.hpp"

namespace echo::script::flow {

namespace {
constexpr i64 kThreadEndTime = 0x38;
constexpr i64 kThreadNodeState = 0x18;
}  // namespace

// Stock's wait-for-event, as its compiler emits it for every one in the shipped scripts (55 bodies in 18,
// one instruction sequence): the node's own `event_<id>` counter, which event_handler increments for each
// thread standing on the node when the event arrives.
//   if (endtime <= 0) { if (!nodestate) { event_<id> = 0; nodestate = 1; } if (!event_<id>) return -1; --event_<id>; }
//   return 0;
// The thread and graph loads in between are the chain's, and nothing else may touch memory.
bool recognize_wait_event(const BodyCtx& body, FlowNodeRow& out) {
    if (body.node_class) return false;
    const std::vector<ChainAccess> accesses = body.chain_accesses();
    std::vector<bool> chain_load(body.code.size(), false);
    std::vector<const ChainAccess*> data;
    for (const ChainAccess& a : accesses) {
        const bool chain = (a.base == ChainBase::Thread && a.disp == 0) || (a.base == ChainBase::Graph && a.disp == kGraphDataDisp);
        if (chain) {
            if (a.store) return false;
            chain_load[a.at] = true;
        } else if (a.base == ChainBase::Data) {
            data.push_back(&a);
        } else if (a.base != ChainBase::Thread || (a.disp != kThreadEndTime && a.disp != kThreadNodeState)) {
            return false;
        }
    }
    if (data.size() != 3) return false;
    const ChainAccess& first = *data[0];
    if (!first.var || first.within != 0 || first.width != 4) return false;
    for (const ChainAccess* a : data) {
        if (a->disp != first.disp || a->width != 4 || a->address) return false;
    }
    if (!data[0]->store || data[1]->store || !data[2]->store) return false;

    std::vector<std::size_t> steps;
    for (std::size_t k = 0; k < body.code.size(); ++k) {
        if (chain_load[k]) continue;
        if (body.code[k].insn.mnemonic == ZYDIS_MNEMONIC_INT3) break;
        steps.push_back(k);
    }
    if (steps.size() != 16) return false;
    const auto insn = [&](std::size_t i) -> const Decoded& { return body.code[steps[i]]; };
    const auto is = [&](std::size_t i, ZydisMnemonic m) { return insn(i).insn.mnemonic == m; };
    const auto reg = [&](std::size_t i, int op, ZydisRegister r) { return is_reg(insn(i).ops[op]) && insn(i).ops[op].reg.value == r; };
    const auto imm = [&](std::size_t i, int op, u64 v) { return is_imm(insn(i).ops[op]) && insn(i).ops[op].imm.value.u == v; };
    const auto mem = [&](std::size_t i, i64 disp) {
        const ZydisDecodedOperand& op = insn(i).ops[0];
        return op.type == ZYDIS_OPERAND_TYPE_MEMORY && op.mem.disp.value == disp;
    };
    const auto at_data = [&](std::size_t i, std::size_t k) { return steps[i] == data[k]->at; };
    const auto jumps_to = [&](std::size_t i, std::size_t code_index) {
        const std::optional<u32> t = body.branch_target(insn(i));
        return t && code_index < body.code.size() && *t == body.rva_of(body.code[code_index]);
    };

    if (!is(0, ZYDIS_MNEMONIC_CMP) || !mem(0, kThreadEndTime) || !imm(0, 1, 0)) return false;
    if (!is(1, ZYDIS_MNEMONIC_MOV) || !reg(1, 0, ZYDIS_REGISTER_RDX) || !reg(1, 1, ZYDIS_REGISTER_RCX)) return false;
    if (!is(2, ZYDIS_MNEMONIC_JNLE) || !jumps_to(2, steps[14])) return false;
    if (!is(3, ZYDIS_MNEMONIC_CMP) || !mem(3, kThreadNodeState) || !imm(3, 1, 0)) return false;
    if (!is(4, ZYDIS_MNEMONIC_JNZ) || !jumps_to(4, steps[6] + 1)) return false;
    if (!is(5, ZYDIS_MNEMONIC_MOV) || !at_data(5, 0) || !imm(5, 1, 0)) return false;
    if (!is(6, ZYDIS_MNEMONIC_MOV) || !mem(6, kThreadNodeState) || !imm(6, 1, 1)) return false;
    if (!is(7, ZYDIS_MNEMONIC_MOV) || !at_data(7, 1) || !reg(7, 0, ZYDIS_REGISTER_EAX)) return false;
    if (!is(8, ZYDIS_MNEMONIC_TEST) || !reg(8, 0, ZYDIS_REGISTER_EAX) || !reg(8, 1, ZYDIS_REGISTER_EAX)) return false;
    if (!is(9, ZYDIS_MNEMONIC_JNZ) || !jumps_to(9, steps[12])) return false;
    if (!is(10, ZYDIS_MNEMONIC_OR) || !reg(10, 0, ZYDIS_REGISTER_RAX) || !is_imm(insn(10).ops[1]) ||
        insn(10).ops[1].imm.value.s != -1) return false;
    if (!is(11, ZYDIS_MNEMONIC_RET)) return false;
    if (!is(12, ZYDIS_MNEMONIC_DEC) || !reg(12, 0, ZYDIS_REGISTER_EAX)) return false;
    if (!is(13, ZYDIS_MNEMONIC_MOV) || !at_data(13, 2) || !reg(13, 1, ZYDIS_REGISTER_EAX)) return false;
    if (!is(14, ZYDIS_MNEMONIC_XOR) || !reg(14, 0, ZYDIS_REGISTER_EAX) || !reg(14, 1, ZYDIS_REGISTER_EAX)) return false;
    if (!is(15, ZYDIS_MNEMONIC_RET)) return false;
    out.fields.emplace("member", first.var->name);
    return true;
}

}  // namespace echo::script::flow
