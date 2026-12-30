#include "call_tracker.hpp"

#include <algorithm>
#include <cstring>
#include <map>
#include <string>
#include <string_view>
#include <optional>
#include <vector>

namespace echo::script::flow {
namespace {

constexpr i64 kThreadFunctionCallData = 0xC8;   // EXECUTION_THREAD::functioncalldata

struct ParameterRead {
    const DataVariable* var = nullptr;
    i64                 offset = 0;   // in the function's parameter block
    i64                 size = 0;     // bytes copied from it
};

// actor_var_t {i64 gamespace; int idx; int genidx; i64 nodeid}: stock stores an actor parameter as its
// nodeid and sets the 16-bit idx, poolidx and genidx words to -1, leaving gamespace and genidx's top half.
constexpr i64 kActorSize = 24;
constexpr i64 kActorNodeId = 16;
constexpr i64 kActorIndexWords = 8;
constexpr i64 kActorIndexWordsEnd = 14;

// The parameter a set-variable body copies into one variable: every store into the graph's data is a
// piece of that variable loaded from the parameter block at the same relative offset, and the pieces
// cover the variable. An actor variable is set from an actor parameter in stock's form instead: its nodeid
// loaded from the parameter and its index words stored as -1. A store through any other pointer the body
// holds (the parameter block itself, the thread) is another shape. Stores to the stack (the node's name
// copied into a local) are not writes.
std::optional<ParameterRead> parameter_read(const BodyCtx& body) {
    struct Piece {
        i64 within;
        i64 param;
        i64 size;
    };
    tracking::Tracker regs(body);
    const DataVariable* var = nullptr;
    std::vector<Piece> pieces;
    std::vector<Piece> index_fills;   // `param` unused: the -1 words of an actor variable
    for (const Decoded& d : body.code) {
        const ZydisDecodedOperand& dst = d.ops[0];
        if (dst.type == ZYDIS_OPERAND_TYPE_MEMORY && (dst.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) {
            const tracking::Value* base = regs.base_of(dst);
            if (base != nullptr && base->sym == tracking::Sym::GraphData) {
                const ZydisDecodedOperand& src = d.ops[1];
                if ((d.insn.mnemonic != ZYDIS_MNEMONIC_MOV && !tracking::is_scalar_move(d.insn.mnemonic)) ||
                    (!is_reg(src) && !is_imm(src)))
                    return std::nullopt;
                const auto placed = body.index.data_variable_at(base->off + dst.mem.disp.value);
                if (!placed || (var != nullptr && var != placed->var)) return std::nullopt;
                var = placed->var;
                const i64 width = dst.size / 8;
                const u64 ones = (u64{1} << 8 * width) - 1;
                std::optional<u64> stored_imm;
                if (is_imm(src)) stored_imm = src.imm.value.u;
                else if (regs.reg(src.reg.value).sym == tracking::Sym::Imm) stored_imm = regs.reg(src.reg.value).imm;
                if (stored_imm && width < 8 && (*stored_imm & ones) == ones) {
                    index_fills.push_back({placed->within, 0, width});
                    regs.step(d);
                    continue;
                }
                if (!is_reg(src)) return std::nullopt;
                const tracking::Value& value = regs.reg(src.reg.value);
                if (value.sym != tracking::Sym::FParam || value.size != width) return std::nullopt;
                pieces.push_back({placed->within, value.off, value.size});
            } else if (base != nullptr && tracking::is_pointer(base->sym)) {
                return std::nullopt;
            }
        }
        regs.step(d);
    }
    if (var == nullptr || pieces.empty()) return std::nullopt;
    const auto by_within = [](const Piece& a, const Piece& b) { return a.within < b.within; };
    if (!index_fills.empty()) {
        if (!var->name.starts_with("variable_actor_") || var->size != kActorSize || pieces.size() != 1 ||
            pieces[0].within != kActorNodeId || pieces[0].size != 8 || pieces[0].param < 0)
            return std::nullopt;
        std::sort(index_fills.begin(), index_fills.end(), by_within);
        i64 filled = kActorIndexWords;
        for (const Piece& p : index_fills) {
            if (p.within != filled) return std::nullopt;
            filled += p.size;
        }
        if (filled != kActorIndexWordsEnd) return std::nullopt;
        return ParameterRead{var, pieces[0].param, 8};
    }
    std::sort(pieces.begin(), pieces.end(), by_within);
    const i64 offset = pieces.front().param - pieces.front().within;
    i64 covered = 0;
    for (const Piece& p : pieces) {
        if (p.within != covered || p.param - p.within != offset) return std::nullopt;
        covered += p.size;
    }
    if (covered != var->size || offset < 0) return std::nullopt;
    return ParameterRead{var, offset, var->size};
}

struct VariableOutput {
    i64              offset = 0;   // in the function's parameter block
    u8               size = 0;
    std::string_view var;
};

// A function's number, flag or symbol output set from a whole variable as loaded: the body's one store
// into its parameter block, `P = [thread+0C8h]; [P+K] = r` with r the variable's own bytes.
std::optional<VariableOutput> variable_output_store(const BodyCtx& body) {
    tracking::Tracker regs(body);
    std::optional<VariableOutput> found;
    for (const Decoded& d : body.code) {
        const ZydisDecodedOperand& dst = d.ops[0];
        if (dst.type == ZYDIS_OPERAND_TYPE_MEMORY && (dst.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) {
            const tracking::Value* base = regs.base_of(dst);
            if (base != nullptr && base->sym == tracking::Sym::CallData) {
                const ZydisDecodedOperand& src = d.ops[1];
                if (found || (d.insn.mnemonic != ZYDIS_MNEMONIC_MOV && !tracking::is_scalar_move(d.insn.mnemonic)) || !is_reg(src))
                    return std::nullopt;
                const tracking::Value& held = regs.reg(src.reg.value);
                const u8 size = static_cast<u8>(dst.size / 8);
                const auto placed = held.sym == tracking::Sym::Var ? body.index.data_variable_at(held.off) : std::nullopt;
                if (!placed || placed->within != 0 || !held.member.empty() || held.size != size || placed->var->size != size ||
                    (size != 1 && size != 4 && size != 8))
                    return std::nullopt;
                found = VariableOutput{base->off + dst.mem.disp.value, size, placed->var->name};
            } else if (base != nullptr && tracking::is_pointer(base->sym)) {
                return std::nullopt;
            }
        }
        regs.step(d);
    }
    return found;
}

struct ConstantOutput {
    i64 offset = 0;   // in the function's parameter block
    u8  size = 0;
    u64 bits = 0;
};

// A function's number, flag or symbol output set to a constant: the body's one store into its parameter
// block, of an immediate or of a register holding one.
std::optional<ConstantOutput> constant_output_store(const BodyCtx& body) {
    tracking::Tracker regs(body);
    std::optional<ConstantOutput> found;
    for (const Decoded& d : body.code) {
        const ZydisDecodedOperand& dst = d.ops[0];
        if (dst.type == ZYDIS_OPERAND_TYPE_MEMORY && (dst.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) {
            const tracking::Value* base = regs.base_of(dst);
            if (base != nullptr && base->sym == tracking::Sym::CallData) {
                const ZydisDecodedOperand& src = d.ops[1];
                const u8 size = static_cast<u8>(dst.size / 8);
                if (found || d.insn.mnemonic != ZYDIS_MNEMONIC_MOV || (size != 1 && size != 4 && size != 8)) return std::nullopt;
                std::optional<u64> bits;
                if (is_imm(src)) bits = masked(src.imm.value.u, dst.size);
                else if (is_reg(src) && regs.reg(src.reg.value).sym == tracking::Sym::Imm) bits = masked(regs.reg(src.reg.value).imm, dst.size);
                if (!bits) return std::nullopt;
                found = ConstantOutput{base->off + dst.mem.disp.value, size, *bits};
            } else if (base != nullptr && tracking::is_pointer(base->sym)) {
                return std::nullopt;
            }
        }
        regs.step(d);
    }
    return found;
}

struct VectorOutput {
    i64              offset = 0;   // in the function's parameter block
    u8               lanes = 0;
    std::vector<u32> constants;    // every lane a constant, in lane order
    std::string_view var;          // or every lane the same lane of one real2/3/4 variable
};

ZydisRegister enclosing(ZydisRegister r) { return ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, r); }

// The bits a 4-byte load from the module's own image reads, into an xmm or a 32-bit register.
std::optional<u32> image_float(const BodyCtx& body, const Decoded& d) {
    const ZydisDecodedOperand& src = d.ops[1];
    if ((d.insn.mnemonic != ZYDIS_MNEMONIC_MOVSS && d.insn.mnemonic != ZYDIS_MNEMONIC_MOV) || !is_reg(d.ops[0]) ||
        src.type != ZYDIS_OPERAND_TYPE_MEMORY || src.mem.base != ZYDIS_REGISTER_RIP || src.size != 32)
        return std::nullopt;
    ZyanU64 rva = 0;
    if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&d.insn, &src, body.rva_of(d), &rva))) return std::nullopt;
    const auto bytes = body.index.module.bytes_at_rva(static_cast<u32>(rva));
    if (!bytes || bytes->size() < 4) return std::nullopt;
    u32 bits = 0;
    std::memcpy(&bits, bytes->data(), 4);
    return bits;
}

u8 vector_variable_lanes(std::string_view var) {
    return var.starts_with("variable_real2_") ? 2 : var.starts_with("variable_real3_") ? 3 : var.starts_with("variable_real4_") ? 4 : 0;
}

// A function's real2/3/4 output stored lane by lane: one 4-byte store per lane into the parameter block,
// every lane a constant (an immediate, a float from the image, a zeroed register) or every lane the same
// lane of one vector variable. The Tracker leaves image loads unknown, so their bits are followed here,
// with the same forward-branch join.
std::optional<VectorOutput> vector_output_store(const BodyCtx& body) {
    if (lift_kind_off("function_output_vector")) return std::nullopt;
    struct Lane {
        i64                at = 0;
        std::optional<u32> bits;
        std::string_view   var;
        std::size_t        lane = 0;
    };
    using Floats = std::map<ZydisRegister, u32>;
    tracking::Tracker regs(body);
    regs.vector_lanes = true;
    Floats floats;
    std::map<u32, Floats> at_branch_target;
    std::vector<Lane> lanes;
    for (const Decoded& d : body.code) {
        const ZydisDecodedOperand& dst = d.ops[0];
        const ZydisDecodedOperand& src = d.ops[1];
        if (dst.type == ZYDIS_OPERAND_TYPE_MEMORY && (dst.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) {
            const tracking::Value* base = regs.base_of(dst);
            if (base != nullptr && base->sym == tracking::Sym::CallData) {
                if (dst.size != 32 || (d.insn.mnemonic != ZYDIS_MNEMONIC_MOV && d.insn.mnemonic != ZYDIS_MNEMONIC_MOVSS)) return std::nullopt;
                Lane l{base->off + dst.mem.disp.value};
                const auto image = is_reg(src) ? floats.find(enclosing(src.reg.value)) : floats.end();
                if (is_imm(src)) {
                    l.bits = static_cast<u32>(src.imm.value.u);
                } else if (!is_reg(src)) {
                    return std::nullopt;
                } else if (image != floats.end()) {
                    l.bits = image->second;
                } else if (const tracking::Value& held = regs.reg(src.reg.value); held.sym == tracking::Sym::Imm) {
                    l.bits = static_cast<u32>(held.imm);
                } else if (held.sym == tracking::Sym::Var && held.size == 4 && held.member.size() <= 1) {
                    l.var = held.var;
                    l.lane = held.member.empty() ? 0 : std::string_view("xyzw").find(held.member[0]);
                } else {
                    return std::nullopt;
                }
                lanes.push_back(l);
            } else if (base != nullptr && tracking::is_pointer(base->sym)) {
                return std::nullopt;
            }
        }
        const auto category = d.insn.meta.category;
        if (category == ZYDIS_CATEGORY_COND_BR || category == ZYDIS_CATEGORY_UNCOND_BR) {
            if (const std::optional<u32> target = body.branch_target(d); target && *target > body.rva_of(d)) at_branch_target.emplace(*target, floats);
        }
        for (u8 i = 0; i < d.insn.operand_count; ++i) {
            if (d.ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER && (d.ops[i].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) floats.erase(enclosing(d.ops[i].reg.value));
        }
        const bool zeroed = (d.insn.mnemonic == ZYDIS_MNEMONIC_XORPS || d.insn.mnemonic == ZYDIS_MNEMONIC_PXOR) && is_reg(dst) && is_reg(src) &&
                            dst.reg.value == src.reg.value;
        if (const std::optional<u32> bits = zeroed ? std::optional<u32>{0} : image_float(body, d)) floats[enclosing(dst.reg.value)] = *bits;
        if (category == ZYDIS_CATEGORY_RET || category == ZYDIS_CATEGORY_UNCOND_BR) {
            const auto joined = at_branch_target.find(body.rva_of(d) + d.insn.length);
            if (joined != at_branch_target.end()) floats = joined->second;
        }
        regs.step(d);
    }
    if (lanes.size() < 2 || lanes.size() > 4) return std::nullopt;
    std::sort(lanes.begin(), lanes.end(), [](const Lane& a, const Lane& b) { return a.at < b.at; });
    VectorOutput out{lanes.front().at, static_cast<u8>(lanes.size())};
    for (std::size_t i = 0; i < lanes.size(); ++i) {
        const Lane& l = lanes[i];
        if (l.at != out.offset + static_cast<i64>(4 * i)) return std::nullopt;
        if (l.bits) {
            out.constants.push_back(*l.bits);
        } else if (l.lane == i && (out.var.empty() || out.var == l.var)) {
            out.var = l.var;
        } else {
            return std::nullopt;
        }
    }
    const bool constant = out.constants.size() == lanes.size();
    const bool copied = out.constants.empty() && vector_variable_lanes(out.var) == lanes.size();
    if (out.offset < 0 || (!constant && !copied)) return std::nullopt;
    return out;
}

}  // namespace

// flow_facts.py's FUNCTION_OUTPUT: a body inside a script function that reads its thread's parameter block
// (`thread->functioncalldata`) to set a variable from a parameter, or a parameter from a constant or a
// variable. flow_facts.py reads a body that calls anything as another kind first (EXPR_DEP, BIND_*,
// EVENT_SEND, FUNCALL, SPAWN_WAIT), so a body with a call or a tail jump to a symbol is not this kind.
// A variable set from a parameter is read (`fparam`, `var`, `size`), as is an output set from a computed
// value (`param_out`, `size`), from a variable (`out_var`) or, with no delayed-init read, a constant (`const`).
bool recognize_function_output(const BodyCtx& body, FlowNodeRow& out) {
    for (const Decoded& d : body.code) {
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_CALL) return false;
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_JMP && !body.call_symbols(d).empty()) return false;
    }
    bool reads_call_data = false;
    bool reads_delayinit = false;
    for (const ChainAccess& a : body.chain_accesses()) {
        if (a.base != ChainBase::Thread || a.store) continue;
        reads_call_data = reads_call_data || a.disp == kThreadFunctionCallData;
        reads_delayinit = reads_delayinit || a.disp == kNeedsDelayInitDisp;
    }
    if (!reads_call_data) return false;
    if (const std::optional<ParameterRead> read = parameter_read(body)) {
        out.fields.emplace("fparam", FactValue::bits(static_cast<u64>(read->offset)));
        out.fields.emplace("var", read->var->name);
        out.fields.emplace("size", FactValue::bits(static_cast<u64>(read->size)));
        if (reads_delayinit) out.fields.emplace("delayinit", "true");
    } else if (const std::optional<ScalarOutput> scalar = scalar_output_store(body)) {
        out.fields.emplace("param_out", FactValue::bits(static_cast<u64>(scalar->offset)));
        out.fields.emplace("size", FactValue::bits(u64{scalar->size}));
        if (reads_delayinit) out.fields.emplace("delayinit", "true");
    } else if (const std::optional<VariableOutput> copied = variable_output_store(body)) {
        out.fields.emplace("param_out", FactValue::bits(static_cast<u64>(copied->offset)));
        out.fields.emplace("size", FactValue::bits(u64{copied->size}));
        out.fields.emplace("out_var", std::string(copied->var));
        if (reads_delayinit) out.fields.emplace("delayinit", "true");
    } else if (const std::optional<ConstantOutput> constant = reads_delayinit ? std::nullopt : constant_output_store(body)) {
        out.fields.emplace("param_out", FactValue::bits(static_cast<u64>(constant->offset)));
        out.fields.emplace("size", FactValue::bits(u64{constant->size}));
        out.fields.emplace("const", FactValue::bits(constant->bits));
    } else if (const std::optional<VectorOutput> vector = vector_output_store(body)) {
        out.fields.emplace("param_out", FactValue::bits(static_cast<u64>(vector->offset)));
        out.fields.emplace("size", FactValue::bits(u64{4} * vector->lanes));
        if (!vector->var.empty()) {
            out.fields.emplace("out_var", std::string(vector->var));
        } else {
            FactValue lanes = FactValue::run();
            for (const u32 bits : vector->constants) lanes.add(FactValue::bits(u64{bits}));
            out.fields.emplace("const_lanes", std::move(lanes));
        }
        if (reads_delayinit) out.fields.emplace("delayinit", "true");
    } else if (reads_delayinit) {
        out.fields.emplace("delayinit", "true");
    }
    return true;
}

}  // namespace echo::script::flow
