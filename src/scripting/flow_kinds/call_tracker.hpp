#pragma once

#include "recognizer.hpp"
#include <echo/scripting/lift_switches.hpp>

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string_view>

namespace echo::script::flow::tracking {

// Offsets the generated code uses: into the 0xE0-byte thread record, and into the graph.
constexpr std::int64_t kThreadGraph = 0x00;
constexpr std::int64_t kThreadData = 0x08;
constexpr std::int64_t kThreadCurrentNode = 0x10;
constexpr std::int64_t kThreadEndTime = 0x38;
constexpr std::int64_t kThreadSentinel = 0x78;
constexpr std::int64_t kThreadNodeBuffer = 0xB0;
constexpr std::int64_t kThreadFunctionCallData = 0xC8;
constexpr std::int64_t kGraphData = 0x68;
constexpr std::int64_t kNodeBufferFunction = 0x08;
constexpr std::int64_t kNodeBufferParams = 0x10;
constexpr std::int64_t kActorIdx = 0x08;      // actor_var_t::idx, genidx follows
constexpr std::int64_t kActorNodeId = 0x10;   // actor_var_t::nodeid

enum class Sym { Unknown, Stack, Thread, Graph, GraphData, ThreadData, NodeBuffer, CallData, Sentinel, CurrentNode, Imm, Var, FParam };

struct Value {
    Sym              sym = Sym::Unknown;
    u64              imm = 0;    // Imm
    std::int64_t     off = 0;    // pointers: bytes past the base; FParam: offset in the caller's block
    u8               size = 0;   // Var, FParam: bytes loaded
    std::string_view var;        // Var
    std::string_view member;     // Var: the member read, when not the whole variable ("nodeid")
};

inline bool is_scalar_move(ZydisMnemonic m) {
    return m == ZYDIS_MNEMONIC_MOVSS || m == ZYDIS_MNEMONIC_MOVSD || m == ZYDIS_MNEMONIC_MOVD || m == ZYDIS_MNEMONIC_MOVQ;
}

inline bool is_pointer(Sym s) {
    return s == Sym::Thread || s == Sym::Graph || s == Sym::GraphData || s == Sym::ThreadData ||
           s == Sym::NodeBuffer || s == Sym::CallData;
}

// is_pointer, or the frame: address arithmetic follows both, but stores to the frame are not script state
inline bool is_address(Sym s) { return s == Sym::Stack || is_pointer(s); }

// A straight-line walk over the body tracking what each general register holds. Branches are not
// followed: the shapes read here keep their stores on the fall-through path. Code that only a forward
// branch reaches (it follows a ret or jmp) starts from the registers at that branch, so an early-return
// epilogue's pops do not leak into it.
// The member a float load at `within` bytes into a real2/3/4 variable reads: "y", "z" or "w". Lane x is
// the variable's own address, read as the whole variable.
inline std::optional<std::string_view> vector_lane_member(std::string_view var, i64 within) {
    static constexpr std::string_view names[] = {"x", "y", "z", "w"};
    const i64 lanes = var.starts_with("variable_real2_") ? 2 : var.starts_with("variable_real3_") ? 3 : var.starts_with("variable_real4_") ? 4 : 0;
    if (within <= 0 || within % 4 != 0 || within / 4 >= lanes) return std::nullopt;
    return names[within / 4];
}

class Tracker {
public:
    // name the y/z/w lanes of vector variables (vector_lane_member) instead of leaving them unknown
    bool vector_lanes = false;

    explicit Tracker(const BodyCtx& body) : body_(body) {
        regs_[gpr_index(BodyCtx::thread_reg)].sym = Sym::Thread;
        // a prologue's copy of rsp in r11 then addresses home slots through r11; those are not pool thread fields
        if (!lift_kind_off("tracker_stack_alias")) regs_[gpr_index(ZYDIS_REGISTER_RSP)].sym = Sym::Stack;
    }

    const Value& reg(ZydisRegister r) const {
        static const Value unknown;
        const int i = slot(r);
        return i < 0 ? unknown : regs_[i];
    }

    // For a register the body reads after a call without loading it again: stock's compiler saw the callee leave it alone.
    void keep(ZydisRegister r, const Value& v) {
        if (const int i = slot(r); i >= 0) regs_[i] = v;
    }

    const Value* base_of(const ZydisDecodedOperand& mem) const {
        if (mem.type != ZYDIS_OPERAND_TYPE_MEMORY || mem.mem.index != ZYDIS_REGISTER_NONE) return nullptr;
        if (gpr_index(mem.mem.base) < 0) return nullptr;
        return &reg(mem.mem.base);
    }

    // Updates the registers for one instruction already inspected by the caller.
    void step(const Decoded& d) {
        const auto category = d.insn.meta.category;
        if (category == ZYDIS_CATEGORY_COND_BR || category == ZYDIS_CATEGORY_UNCOND_BR) {
            if (const std::optional<u32> target = body_.branch_target(d); target && *target > body_.rva_of(d))
                at_branch_target_.emplace(*target, regs_);
        }
        update(d);
        if (category == ZYDIS_CATEGORY_RET || category == ZYDIS_CATEGORY_UNCOND_BR) {
            const auto joined = at_branch_target_.find(static_cast<u32>(body_.rva_of(d) + d.insn.length));
            if (joined != at_branch_target_.end()) regs_ = joined->second;
        }
    }

private:
    void update(const Decoded& d) {
        const ZydisDecodedOperand& dst = d.ops[0];
        const ZydisDecodedOperand& src = d.ops[1];
        const auto mnemonic = d.insn.mnemonic;
        if (mnemonic == ZYDIS_MNEMONIC_CALL) {
            for (ZydisRegister r : {ZYDIS_REGISTER_RAX, ZYDIS_REGISTER_RCX, ZYDIS_REGISTER_RDX, ZYDIS_REGISTER_R8,
                                    ZYDIS_REGISTER_R9, ZYDIS_REGISTER_R10, ZYDIS_REGISTER_R11, ZYDIS_REGISTER_XMM0,
                                    ZYDIS_REGISTER_XMM1, ZYDIS_REGISTER_XMM2, ZYDIS_REGISTER_XMM3, ZYDIS_REGISTER_XMM4,
                                    ZYDIS_REGISTER_XMM5})
                regs_[slot(r)] = Value{};
            return;
        }
        if (!is_reg(dst) || slot(dst.reg.value) < 0 || !(dst.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) return;
        Value next;
        if (is_scalar_move(mnemonic)) {
            if (is_reg(src)) next = reg(src.reg.value);
            else if (const Value* base = base_of(src)) next = load(*base, src);
            if (is_address(next.sym)) next = Value{};
        } else if (mnemonic == ZYDIS_MNEMONIC_MOV && is_imm(src)) {
            next = {Sym::Imm, masked(src.imm.value.u, dst.size)};
        } else if (mnemonic == ZYDIS_MNEMONIC_XOR && is_reg(src) && src.reg.value == dst.reg.value) {
            next = {Sym::Imm, 0};
        } else if (mnemonic == ZYDIS_MNEMONIC_OR && is_imm(src) && masked(src.imm.value.u, dst.size) == masked(~u64{0}, dst.size)) {
            next = {Sym::Imm, masked(~u64{0}, dst.size)};
        } else if (mnemonic == ZYDIS_MNEMONIC_MOV && is_reg(src)) {
            next = reg(src.reg.value);
            if (next.sym == Sym::Imm) next.imm = masked(next.imm, dst.size);
            else if (dst.size != 64 && is_address(next.sym)) next = Value{};
        } else if (mnemonic == ZYDIS_MNEMONIC_LEA) {
            const Value* base = base_of(src);
            if (base && is_address(base->sym)) {
                next = *base;
                next.off += src.mem.disp.value;
            } else if (base && base->sym == Sym::Imm && src.mem.index == ZYDIS_REGISTER_NONE) {
                next = {Sym::Imm, masked(base->imm + static_cast<u64>(src.mem.disp.value), dst.size)};
            }
        } else if ((mnemonic == ZYDIS_MNEMONIC_ADD || mnemonic == ZYDIS_MNEMONIC_SUB) && is_imm(src)) {
            next = reg(dst.reg.value);
            const auto step = static_cast<std::int64_t>(src.imm.value.u);
            if (is_address(next.sym)) next.off += mnemonic == ZYDIS_MNEMONIC_ADD ? step : -step;
            else next = Value{};
        } else if (mnemonic == ZYDIS_MNEMONIC_MOV || mnemonic == ZYDIS_MNEMONIC_MOVZX || mnemonic == ZYDIS_MNEMONIC_MOVSX) {
            if (const Value* base = base_of(src)) next = load(*base, src);
        }
        regs_[slot(dst.reg.value)] = next;
    }

    // general registers, then xmm0-15: a float parameter travels through an xmm register
    static int slot(ZydisRegister r) {
        if (const int g = gpr_index(r); g >= 0) return g;
        if (r >= ZYDIS_REGISTER_XMM0 && r <= ZYDIS_REGISTER_XMM15) return 16 + (r - ZYDIS_REGISTER_XMM0);
        return -1;
    }

    Value load(const Value& base, const ZydisDecodedOperand& src) const {
        const std::int64_t at = base.off + src.mem.disp.value;
        const u8 size = static_cast<u8>(src.size / 8);
        switch (base.sym) {
        case Sym::Thread:
            if (at == kThreadGraph) return {Sym::Graph};
            if (at == kThreadData) return {Sym::ThreadData};
            if (at == kThreadNodeBuffer) return {Sym::NodeBuffer};
            if (at == kThreadFunctionCallData) return {Sym::CallData};
            if (at == kThreadSentinel) return {Sym::Sentinel};
            if (at == kThreadCurrentNode) return {Sym::CurrentNode};
            return {};
        case Sym::Graph:
            return at == kGraphData ? Value{Sym::GraphData} : Value{};
        case Sym::GraphData: {
            const auto placed = body_.index.data_variable_at(at);
            if (!placed) return {};
            if (placed->within == 0) return {Sym::Var, 0, at, size, placed->var->name};
            if (placed->within == kActorNodeId && size == 8 && placed->var->name.starts_with("variable_actor_"))
                return {Sym::Var, 0, at, size, placed->var->name, "nodeid"};
            // idx and genidx read as one qword: the middle of a whole actor copied member by member
            if (placed->within == kActorIdx && size == 8 && placed->var->name.starts_with("variable_actor_"))
                return {Sym::Var, 0, at, size, placed->var->name, "idx"};
            if (vector_lanes && size == 4) {
                if (const auto lane = vector_lane_member(placed->var->name, placed->within)) return {Sym::Var, 0, at, size, placed->var->name, *lane};
            }
            return {};
        }
        case Sym::CallData:
            return {Sym::FParam, 0, at, size};
        default:
            return {};
        }
    }

    const BodyCtx&          body_;
    std::array<Value, 32>   regs_{};
    std::map<u32, std::array<Value, 32>> at_branch_target_;   // forward branch target rva -> registers there
};

}  // namespace echo::script::flow::tracking

namespace echo::script::flow {

struct ScalarOutput {
    std::int64_t offset = 0;   // in the function's parameter block
    u8           size = 0;
};

// A function's number, flag or symbol output set from a computed value: the body's one store into its
// parameter block, `P = [thread+0C8h]; [P+K] = r`. A constant or a variable stored as loaded, a second
// store into the block, or a store through any other pointer the body holds is another shape. Two forms of
// the node's inlined `value` accessor count as computed: another parameter stored as loaded, and the output
// stepped in place (raised or lowered at [P+K]).
inline std::optional<ScalarOutput> scalar_output_store(const BodyCtx& body) {
    if (lift_kind_off("scalar_function_output")) return std::nullopt;
    tracking::Tracker regs(body);
    std::optional<ScalarOutput> found;
    for (const Decoded& d : body.code) {
        const ZydisDecodedOperand& dst = d.ops[0];
        if (dst.type == ZYDIS_OPERAND_TYPE_MEMORY && (dst.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) {
            const tracking::Value* base = regs.base_of(dst);
            if (base != nullptr && base->sym == tracking::Sym::CallData) {
                const ZydisDecodedOperand& src = d.ops[1];
                const ZydisMnemonic op = d.insn.mnemonic;
                const bool in_place = (op == ZYDIS_MNEMONIC_INC || op == ZYDIS_MNEMONIC_DEC || op == ZYDIS_MNEMONIC_ADD ||
                                       op == ZYDIS_MNEMONIC_SUB || lift_kind_off("function_output_in_place_steps")) &&
                                      (dst.actions & ZYDIS_OPERAND_ACTION_MASK_READ) && !lift_kind_off("function_output_in_place");
                if (found) return std::nullopt;
                if (!in_place) {
                    if ((op != ZYDIS_MNEMONIC_MOV && !tracking::is_scalar_move(op)) || !is_reg(src)) return std::nullopt;
                    const tracking::Value& held = regs.reg(src.reg.value);
                    if (held.sym == tracking::Sym::Imm || held.sym == tracking::Sym::Var) return std::nullopt;
                    // the same parameter stored back is no output; another one is a copy the accessor computes
                    const bool copies_other = held.sym == tracking::Sym::FParam && !lift_kind_off("function_output_parameter_copy") &&
                                              (held.off != base->off + dst.mem.disp.value || lift_kind_off("function_output_copy_from_other"));
                    if (held.sym == tracking::Sym::FParam && !copies_other) return std::nullopt;
                }
                const u8 size = static_cast<u8>(dst.size / 8);
                if (size != 1 && size != 4 && size != 8) return std::nullopt;
                found = ScalarOutput{base->off + dst.mem.disp.value, size};
            } else if (base != nullptr && tracking::is_pointer(base->sym)) {
                return std::nullopt;
            }
        }
        regs.step(d);
    }
    return found;
}

}  // namespace echo::script::flow
