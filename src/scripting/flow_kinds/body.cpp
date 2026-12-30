#include "recognizer.hpp"
#include <echo/scripting/lift_switches.hpp>

#include <algorithm>
#include <cstdio>

namespace echo::script::flow {

std::vector<Decoded> decode(std::span<const u8> code) {
    ZydisDecoder dec;
    ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
    std::vector<Decoded> out;
    Decoded d{};
    std::size_t off = 0;
    while (off < code.size() &&
           ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, code.data() + off, code.size() - off, &d.insn, d.ops))) {
        d.offset = static_cast<u32>(off);
        out.push_back(d);
        off += d.insn.length;
    }
    return out;
}

u64 masked(u64 v, u16 bits) { return bits >= 64 ? v : v & ((u64{1} << bits) - 1); }

bool is_imm(const ZydisDecodedOperand& op) { return op.type == ZYDIS_OPERAND_TYPE_IMMEDIATE; }
bool is_reg(const ZydisDecodedOperand& op) { return op.type == ZYDIS_OPERAND_TYPE_REGISTER; }

int gpr_index(ZydisRegister reg) {
    switch (ZydisRegisterGetClass(reg)) {
    case ZYDIS_REGCLASS_GPR8:
    case ZYDIS_REGCLASS_GPR16:
    case ZYDIS_REGCLASS_GPR32:
    case ZYDIS_REGCLASS_GPR64: break;
    default: return -1;
    }
    const ZydisRegister wide = ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, reg);
    return wide >= ZYDIS_REGISTER_RAX && wide <= ZYDIS_REGISTER_R15 ? wide - ZYDIS_REGISTER_RAX : -1;
}

std::optional<u64> returned_constant(std::span<const Decoded> code) {
    if (code.size() < 2 || code[1].insn.mnemonic != ZYDIS_MNEMONIC_RET) return std::nullopt;
    for (std::size_t k = 2; k < code.size(); ++k) {
        if (code[k].insn.mnemonic != ZYDIS_MNEMONIC_INT3) return std::nullopt;
    }
    const Decoded& first = code[0];
    if (!is_reg(first.ops[0]) || gpr_index(first.ops[0].reg.value) != 0 || first.ops[0].size < 32) return std::nullopt;
    if (first.insn.mnemonic == ZYDIS_MNEMONIC_MOV && is_imm(first.ops[1])) return masked(first.ops[1].imm.value.u, first.ops[0].size);
    if (first.insn.mnemonic == ZYDIS_MNEMONIC_XOR && is_reg(first.ops[1]) && first.ops[1].reg.value == first.ops[0].reg.value) return 0;
    return std::nullopt;
}

ModuleIndex::ModuleIndex(const ScriptModule& m)
    : module(m), data_edges(lift_data_edges(m)), const_facts(lift_constants(m, data_edges)) {
    for (const auto& [name, rva] : m.symbols()) symbols_at_[rva].push_back(name);
    for (auto& [rva, names] : symbols_at_) std::sort(names.begin(), names.end());
    for (const auto& [name, rva] : m.data_symbols()) slot_names_[rva].push_back(name);
    for (auto& [rva, names] : slot_names_) std::sort(names.begin(), names.end());
    for (const VariableWriteRow& w : data_edges.variable_writes) writes_[w.proc].push_back(&w);
    for (const VariableEdgeRow& r : data_edges.variable_edges) reads_[r.proc].push_back(&r);
    for (const LiftedConstant& c : const_facts.constants) constants_by_store_.push_back(&c);
    std::stable_sort(constants_by_store_.begin(), constants_by_store_.end(),
                     [](const LiftedConstant* a, const LiftedConstant* b) { return a->store_rva < b->store_rva; });
    for (const DataVariable& v : data_edges.data_variables) variables_by_off_.push_back(&v);
    std::stable_sort(variables_by_off_.begin(), variables_by_off_.end(), [](const DataVariable* a, const DataVariable* b) { return a->off < b->off; });
    if (const Result<std::span<const u8>> save = m.function_body("save_graph"); save.has_value()) {
        for (const Decoded& d : decode(save.value())) {
            // a 32-bit immediate arrives sign-extended; an id from 80000000 up would then never match
            if (d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && is_reg(d.ops[0]) && is_imm(d.ops[1]))
                saved_ids_.insert(lift_kind_off("saved_id_width") ? d.ops[1].imm.value.u : masked(d.ops[1].imm.value.u, d.ops[0].size));
        }
    }
    for (const DataVariable& v : data_edges.data_variables) {
        const std::optional<SaveCounter> counter = save_counter_of(v.name);
        if (!counter) continue;
        saved_ids_.erase(counter->key);
        saved_ids_.erase(counter->group);
    }
}

std::span<const std::string_view> ModuleIndex::symbols_at(u32 rva) const {
    const auto it = symbols_at_.find(rva);
    return it == symbols_at_.end() ? std::span<const std::string_view>{} : std::span<const std::string_view>(it->second);
}

std::span<const std::string_view> ModuleIndex::slot_names(u32 slot_rva) const {
    const auto it = slot_names_.find(slot_rva);
    return it == slot_names_.end() ? std::span<const std::string_view>{} : std::span<const std::string_view>(it->second);
}

std::span<const VariableWriteRow* const> ModuleIndex::variable_writes(std::string_view proc) const {
    const auto it = writes_.find(proc);
    return it == writes_.end() ? std::span<const VariableWriteRow* const>{} : std::span<const VariableWriteRow* const>(it->second);
}

std::span<const VariableEdgeRow* const> ModuleIndex::variable_reads(std::string_view proc) const {
    const auto it = reads_.find(proc);
    return it == reads_.end() ? std::span<const VariableEdgeRow* const>{} : std::span<const VariableEdgeRow* const>(it->second);
}

std::span<const LiftedConstant* const> ModuleIndex::constants_stored_in(u32 begin, u32 end) const {
    const auto by_rva = [](const LiftedConstant* c, u32 rva) { return c->store_rva < rva; };
    const auto first = std::lower_bound(constants_by_store_.begin(), constants_by_store_.end(), begin, by_rva);
    const auto last = std::lower_bound(first, constants_by_store_.end(), end, by_rva);
    return {first, last};
}

std::optional<u32> BodyCtx::branch_target(const Decoded& d) const {
    if (d.insn.meta.branch_type == ZYDIS_BRANCH_TYPE_NONE || !is_imm(d.ops[0])) return std::nullopt;
    ZyanU64 target = 0;
    if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&d.insn, &d.ops[0], rva_of(d), &target))) return std::nullopt;
    return static_cast<u32>(target);
}

std::span<const std::string_view> BodyCtx::call_symbols(const Decoded& d) const {
    if (d.insn.meta.branch_type == ZYDIS_BRANCH_TYPE_NONE) return {};
    const ZydisDecodedOperand& op = d.ops[0];
    if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
        ZyanU64 slot = 0;
        if (op.mem.base != ZYDIS_REGISTER_RIP ||
            !ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&d.insn, &op, rva_of(d), &slot))) {
            return {};
        }
        return index.slot_names(static_cast<u32>(slot));
    }
    const std::optional<u32> target = branch_target(d);
    return target ? index.symbols_at(*target) : std::span<const std::string_view>{};
}

}  // namespace echo::script::flow
