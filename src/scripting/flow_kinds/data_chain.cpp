#include "recognizer.hpp"
#include <echo/scripting/lift_switches.hpp>

#include <algorithm>
#include <array>
#include <map>

namespace echo::script::flow {

// data_edges' place_ed: the member covering disp, else the last member starting at or before it.
std::optional<PlacedVariable> ModuleIndex::data_variable_at(i64 disp) const {
    // The member holding disp with the highest offset, else the highest offset at or below disp; among
    // equal offsets the first in data_edges order.
    const auto end = std::upper_bound(variables_by_off_.begin(), variables_by_off_.end(), disp,
                                      [](i64 d, const DataVariable* v) { return d < v->off; });
    if (end == variables_by_off_.begin()) return std::nullopt;
    const auto first_of_offset = [&](auto it) {
        while (it != variables_by_off_.begin() && (*(it - 1))->off == (*it)->off) --it;
        return it;
    };
    const auto holds = [&](const DataVariable* v) { return v->size == 0 || disp < v->off + v->size; };
    for (auto it = end; it != variables_by_off_.begin();) {
        --it;
        if (!holds(*it)) continue;
        for (auto e = first_of_offset(it); e != it; ++e) {
            if (holds(*e)) return PlacedVariable{*e, disp - (*e)->off};
        }
        return PlacedVariable{*it, disp - (*it)->off};
    }
    const DataVariable* below = *first_of_offset(end - 1);
    return PlacedVariable{below, disp - below->off};
}

std::vector<ChainAccess> BodyCtx::chain_accesses(bool with_addresses) const {
    constexpr int kRsp = 4, kRbp = 5;
    constexpr int kVolatile[] = {0, 1, 2, 8, 9, 10, 11};   // rax rcx rdx r8-r11: Win64 calls clobber them
    // In code order, not per path: a role set on one arm of a branch is still held after the join.
    // Code after a ret or jmp starts from the roles its forward branches carried, not the dead arm's.
    using Roles = std::array<std::optional<ChainBase>, 16>;
    Roles role{};
    std::map<u32, Roles> carried;   // by target rva
    role[gpr_index(thread_reg)] = ChainBase::Thread;
    std::array<bool, 16> frame{};   // registers holding an address in this body's own frame: not script state
    std::vector<ChainAccess> out;
    for (std::size_t k = 0; k < code.size(); ++k) {
        const Decoded& d = code[k];
        if (k > 0 && (code[k - 1].insn.mnemonic == ZYDIS_MNEMONIC_RET ||
                      code[k - 1].insn.meta.category == ZYDIS_CATEGORY_UNCOND_BR)) {
            frame.fill(false);
            const auto entry = carried.find(rva_of(d));
            if (entry != carried.end()) role = entry->second;
        }
        const bool reg_mov = d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && is_reg(d.ops[0]) && d.ops[0].size == 64;
        const bool rip_lea = d.insn.mnemonic == ZYDIS_MNEMONIC_LEA && is_reg(d.ops[0]) && d.ops[0].size == 64 &&
                             d.ops[1].mem.base == ZYDIS_REGISTER_RIP;
        std::optional<ChainBase> loaded;
        // a multi-byte nop (MSVC's loop-head padding) names a memory operand it never reads
        const bool nop = d.insn.mnemonic == ZYDIS_MNEMONIC_NOP && !lift_kind_off("chain_nop_operand");
        for (u8 o = 0; o < d.insn.operand_count_visible && !nop; ++o) {
            const ZydisDecodedOperand& op = d.ops[o];
            if (op.type != ZYDIS_OPERAND_TYPE_MEMORY) continue;
            const bool address = op.mem.type == ZYDIS_MEMOP_TYPE_AGEN && d.insn.mnemonic == ZYDIS_MNEMONIC_LEA;
            if (op.mem.type != ZYDIS_MEMOP_TYPE_MEM && !(with_addresses && address)) continue;
            const int base = gpr_index(op.mem.base);
            if (base < 0 || base == kRsp || base == kRbp) continue;
            if (frame[base] && op.mem.index == ZYDIS_REGISTER_NONE) continue;
            ChainAccess a{};
            const int index_reg = op.mem.index == ZYDIS_REGISTER_NONE ? -1 : gpr_index(op.mem.index);
            if (role[base] == ChainBase::Rdata || (index_reg >= 0 && role[index_reg] == ChainBase::Rdata)) {
                a.base = ChainBase::Rdata;
            } else {
                a.base = role[base] && index_reg < 0 ? *role[base] : ChainBase::Other;
            }
            a.disp = op.mem.disp.value;
            a.width = static_cast<u16>(op.size / 8);
            a.store = (op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0;
            a.at = k;
            if (a.base == ChainBase::Data) {
                if (const std::optional<PlacedVariable> p = index.data_variable_at(a.disp)) {
                    a.var = p->var;
                    a.within = p->within;
                }
            }
            if (reg_mov && o == 1) {
                if (a.base == ChainBase::Thread && a.disp == 0) loaded = ChainBase::Graph;
                if (a.base == ChainBase::Graph && a.disp == kGraphDataDisp) loaded = ChainBase::Data;
            }
            out.push_back(a);
        }
        // `add r, imm` on a register holding graph data: the address of the member at imm
        if (with_addresses && d.insn.mnemonic == ZYDIS_MNEMONIC_ADD && is_reg(d.ops[0]) && d.ops[0].size == 64 &&
            is_imm(d.ops[1]) && gpr_index(d.ops[0].reg.value) >= 0 && role[gpr_index(d.ops[0].reg.value)] == ChainBase::Data) {
            ChainAccess a{};
            a.base = ChainBase::Data;
            a.disp = static_cast<i64>(d.ops[1].imm.value.s);
            a.width = 8;
            a.at = k;
            a.address = true;
            if (const std::optional<PlacedVariable> p = index.data_variable_at(a.disp)) {
                a.var = p->var;
                a.within = p->within;
            }
            out.push_back(a);
        }
        std::optional<ChainBase> copied;
        if (reg_mov && is_reg(d.ops[1]) && gpr_index(d.ops[1].reg.value) >= 0) copied = role[gpr_index(d.ops[1].reg.value)];
        // a frame address stays one through a copy, and through a cmov between two frame addresses
        bool frame_after = false;
        if (is_reg(d.ops[0]) && d.ops[0].size == 64 && gpr_index(d.ops[0].reg.value) >= 0) {
            const ZydisDecodedOperand& src = d.ops[1];
            const int dst = gpr_index(d.ops[0].reg.value);
            const int from = d.insn.operand_count_visible == 2 && is_reg(src) ? gpr_index(src.reg.value) : -1;
            if (d.insn.mnemonic == ZYDIS_MNEMONIC_LEA && src.mem.index == ZYDIS_REGISTER_NONE &&
                (gpr_index(src.mem.base) == kRsp || gpr_index(src.mem.base) == kRbp || (gpr_index(src.mem.base) >= 0 && frame[gpr_index(src.mem.base)])))
                frame_after = true;
            else if (reg_mov && from >= 0) frame_after = from == kRsp || frame[from];
            else if (d.insn.meta.category == ZYDIS_CATEGORY_CMOV && from >= 0) frame_after = frame[dst] && frame[from];
            frame_after = frame_after && !lift_kind_off("chain_frame_pointer");
        }
        for (u8 o = 0; o < d.insn.operand_count; ++o) {
            const ZydisDecodedOperand& op = d.ops[o];
            if (is_reg(op) && (op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) && gpr_index(op.reg.value) >= 0) {
                role[gpr_index(op.reg.value)].reset();
            }
        }
        if (d.insn.meta.category == ZYDIS_CATEGORY_CALL) {
            for (int r : kVolatile) role[r].reset();
        }
        if (reg_mov) {
            const int dst = gpr_index(d.ops[0].reg.value);
            if (loaded) role[dst] = loaded;
            else if (copied) role[dst] = copied;
        }
        if (rip_lea) role[gpr_index(d.ops[0].reg.value)] = ChainBase::Rdata;
        for (u8 o = 0; o < d.insn.operand_count; ++o) {
            const ZydisDecodedOperand& op = d.ops[o];
            if (is_reg(op) && (op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) && gpr_index(op.reg.value) >= 0) frame[gpr_index(op.reg.value)] = false;
        }
        if (d.insn.meta.category == ZYDIS_CATEGORY_CALL) {
            for (int r : kVolatile) frame[r] = false;
        }
        if (frame_after) frame[gpr_index(d.ops[0].reg.value)] = true;
        if (d.insn.meta.category == ZYDIS_CATEGORY_COND_BR || d.insn.meta.category == ZYDIS_CATEGORY_UNCOND_BR) {
            const std::optional<u32> target = branch_target(d);
            if (target && *target > rva_of(d)) {
                const auto [entry, fresh] = carried.try_emplace(*target, role);
                if (!fresh) {
                    for (std::size_t r = 0; r < role.size(); ++r) {
                        if (entry->second[r] != role[r]) entry->second[r].reset();
                    }
                }
            }
        }
    }
    return out;
}

}  // namespace echo::script::flow
