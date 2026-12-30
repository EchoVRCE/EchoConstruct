#include "recognizer.hpp"

#include <array>
#include <map>

namespace echo::script::flow {
namespace {

constexpr i64 kFastForward = 0xD9;

// What the prologue of a SPAWN_WAIT body leaves in its stack frame: the `nodes` and `skiponfastforward`
// arrays it builds from immediates, .rdata blocks and a memset, before its loop reads them.
class FrameEmulator {
public:
    explicit FrameEmulator(const BodyCtx& body) : body_(body) {}

    void run(std::size_t end) {
        for (std::size_t k = 0; k < end; ++k) step(body_.code[k]);
    }

    std::optional<u64> qword_at(i64 frame) const {
        u64 v = 0;
        for (int b = 0; b < 8; ++b) {
            const auto it = bytes_.find(frame + b);
            if (it == bytes_.end()) return std::nullopt;
            v |= static_cast<u64>(it->second) << (8 * b);
        }
        return v;
    }

    // The frame offset a memory operand's base register holds, if it holds one.
    std::optional<i64> frame_base(ZydisRegister reg) const {
        if (reg == ZYDIS_REGISTER_RSP) return rsp_;
        const int r = gpr_index(reg);
        if (r < 0 || gpr_[r].kind != Val::Frame) return std::nullopt;
        return static_cast<i64>(gpr_[r].v);
    }

private:
    struct Val {
        enum Kind : u8 { Unknown, Const, Frame } kind = Unknown;
        u64 v = 0;
    };
    using Xmm = std::optional<std::array<u8, 16>>;

    static u64 imm_bits(const ZydisDecodedOperand& op) {
        return op.imm.is_signed ? static_cast<u64>(op.imm.value.s) : op.imm.value.u;
    }

    static int xmm_index(ZydisRegister reg) {
        if (reg >= ZYDIS_REGISTER_XMM0 && reg <= ZYDIS_REGISTER_XMM15) return reg - ZYDIS_REGISTER_XMM0;
        return -1;
    }

    void set_gpr(const ZydisDecodedOperand& dst, Val v) {
        const int r = gpr_index(dst.reg.value);
        if (r < 0) return;
        if (v.kind == Val::Const && dst.size < 64) v.v &= (1ull << dst.size) - 1;
        if (v.kind == Val::Frame && dst.size != 64) v = {};
        gpr_[r] = v;
    }

    Val read_gpr(ZydisRegister reg) const {
        if (reg == ZYDIS_REGISTER_RSP) return {Val::Frame, static_cast<u64>(rsp_)};
        const int r = gpr_index(reg);
        return r < 0 ? Val{} : gpr_[r];
    }

    void store(i64 frame, unsigned width, const std::optional<std::array<u8, 16>>& value) {
        for (unsigned b = 0; b < width; ++b) {
            if (value && b < 16) bytes_[frame + b] = (*value)[b];
            else bytes_.erase(frame + b);
        }
    }

    std::optional<std::array<u8, 16>> source_bytes(const ZydisDecodedOperand& src) const {
        std::array<u8, 16> out{};
        u64 bits = 0;
        if (is_imm(src)) bits = imm_bits(src);
        else if (is_reg(src) && xmm_index(src.reg.value) >= 0) return xmm_[xmm_index(src.reg.value)];
        else if (is_reg(src)) {
            const Val v = read_gpr(src.reg.value);
            if (v.kind != Val::Const) return std::nullopt;
            bits = v.v;
        } else {
            return std::nullopt;
        }
        for (int b = 0; b < 8; ++b) out[b] = static_cast<u8>(bits >> (8 * b));
        const bool negative = (bits >> 63) != 0;
        for (int b = 8; b < 16; ++b) out[b] = negative ? 0xFF : 0;
        return out;
    }

    Xmm rdata_block(const Decoded& d, const ZydisDecodedOperand& mem) const {
        const u32 target = body_.rva_of(d) + d.insn.length + static_cast<u32>(mem.mem.disp.value);
        const std::optional<std::span<const u8>> bytes = body_.index.module.bytes_at_rva(target);
        if (!bytes || bytes->size() < 16) return std::nullopt;
        std::array<u8, 16> out{};
        const unsigned width = std::min<unsigned>(mem.size / 8, 16);
        for (unsigned b = 0; b < width; ++b) out[b] = (*bytes)[b];
        return out;
    }

    void fill(i64 frame, u64 count, u8 value) {
        for (u64 b = 0; b < count; ++b) bytes_[frame + static_cast<i64>(b)] = value;
    }

    void call(const Decoded& d) {
        for (const std::string_view s : body_.call_symbols(d)) {
            const Val dst = gpr_[1], value = gpr_[2], count = gpr_[8];   // rcx, rdx, r8
            if (s == "memset" && dst.kind == Val::Frame && value.kind == Val::Const && count.kind == Val::Const &&
                count.v <= 0x10000) {
                fill(static_cast<i64>(dst.v), count.v, static_cast<u8>(value.v));
            }
        }
        for (const int volatile_reg : {0, 1, 2, 8, 9, 10, 11}) gpr_[volatile_reg] = {};
        for (Xmm& x : xmm_) x.reset();
    }

    void step(const Decoded& d) {
        const ZydisDecodedInstruction& insn = d.insn;
        const ZydisDecodedOperand& a = d.ops[0];
        const ZydisDecodedOperand& b = d.ops[1];
        switch (insn.mnemonic) {
        case ZYDIS_MNEMONIC_PUSH: rsp_ -= 8; return;
        case ZYDIS_MNEMONIC_POP: rsp_ += 8; if (is_reg(a)) set_gpr(a, {}); return;
        case ZYDIS_MNEMONIC_CALL: call(d); return;
        case ZYDIS_MNEMONIC_SUB:
        case ZYDIS_MNEMONIC_ADD:
            if (is_reg(a) && a.reg.value == ZYDIS_REGISTER_RSP && is_imm(b)) {
                rsp_ += (insn.mnemonic == ZYDIS_MNEMONIC_SUB ? -1 : 1) * static_cast<i64>(imm_bits(b));
                return;
            }
            break;
        case ZYDIS_MNEMONIC_LEA:
            if (is_reg(a) && b.mem.index == ZYDIS_REGISTER_NONE) {
                if (const auto base = frame_base(b.mem.base)) {
                    set_gpr(a, {Val::Frame, static_cast<u64>(*base + b.mem.disp.value)});
                    return;
                }
            }
            break;
        case ZYDIS_MNEMONIC_XOR:
        case ZYDIS_MNEMONIC_XORPS:
        case ZYDIS_MNEMONIC_PXOR:
        case ZYDIS_MNEMONIC_XORPD:
            if (is_reg(a) && is_reg(b) && a.reg.value == b.reg.value) {
                if (const int x = xmm_index(a.reg.value); x >= 0) xmm_[x] = std::array<u8, 16>{};
                else set_gpr(a, {Val::Const, 0});
                return;
            }
            break;
        case ZYDIS_MNEMONIC_STOSB:
        case ZYDIS_MNEMONIC_STOSD:
        case ZYDIS_MNEMONIC_STOSQ: {
            const Val dst = gpr_[7], count = gpr_[1], value = gpr_[0];   // rdi, rcx, rax
            const unsigned unit = insn.mnemonic == ZYDIS_MNEMONIC_STOSB ? 1 : insn.mnemonic == ZYDIS_MNEMONIC_STOSD ? 4 : 8;
            if (insn.attributes & ZYDIS_ATTRIB_HAS_REP && dst.kind == Val::Frame && count.kind == Val::Const &&
                value.kind == Val::Const && count.v * unit <= 0x10000) {
                const bool uniform = unit == 1 || value.v == 0;
                if (uniform) fill(static_cast<i64>(dst.v), count.v * unit, static_cast<u8>(value.v));
            }
            gpr_[7] = {};
            gpr_[1] = {};
            return;
        }
        default: break;
        }
        if (insn.meta.category == ZYDIS_CATEGORY_DATAXFER || insn.meta.category == ZYDIS_CATEGORY_SSE ||
            insn.meta.category == ZYDIS_CATEGORY_AVX) {
            if (a.type == ZYDIS_OPERAND_TYPE_MEMORY && a.mem.index == ZYDIS_REGISTER_NONE &&
                (a.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) {
                if (const auto base = frame_base(a.mem.base)) {
                    const bool plain_copy = insn.mnemonic == ZYDIS_MNEMONIC_MOV || insn.mnemonic == ZYDIS_MNEMONIC_MOVUPS ||
                                            insn.mnemonic == ZYDIS_MNEMONIC_MOVAPS || insn.mnemonic == ZYDIS_MNEMONIC_MOVDQA ||
                                            insn.mnemonic == ZYDIS_MNEMONIC_MOVDQU || insn.mnemonic == ZYDIS_MNEMONIC_MOVQ ||
                                            insn.mnemonic == ZYDIS_MNEMONIC_MOVSD;
                    store(*base + a.mem.disp.value, a.size / 8, plain_copy ? source_bytes(b) : std::nullopt);
                    return;
                }
            }
            if (is_reg(a) && xmm_index(a.reg.value) >= 0) {
                Xmm& x = xmm_[xmm_index(a.reg.value)];
                if (b.type == ZYDIS_OPERAND_TYPE_MEMORY && b.mem.base == ZYDIS_REGISTER_RIP &&
                    (insn.mnemonic == ZYDIS_MNEMONIC_MOVDQA || insn.mnemonic == ZYDIS_MNEMONIC_MOVDQU ||
                     insn.mnemonic == ZYDIS_MNEMONIC_MOVAPS || insn.mnemonic == ZYDIS_MNEMONIC_MOVUPS)) {
                    x = rdata_block(d, b);
                } else if (is_reg(b) && xmm_index(b.reg.value) >= 0 &&
                           (insn.mnemonic == ZYDIS_MNEMONIC_MOVAPS || insn.mnemonic == ZYDIS_MNEMONIC_MOVDQA)) {
                    x = xmm_[xmm_index(b.reg.value)];
                } else {
                    x.reset();
                }
                return;
            }
            if (insn.mnemonic == ZYDIS_MNEMONIC_MOV && is_reg(a) && gpr_index(a.reg.value) >= 0) {
                if (is_imm(b)) set_gpr(a, {Val::Const, imm_bits(b)});
                else if (is_reg(b)) set_gpr(a, read_gpr(b.reg.value));
                else set_gpr(a, {});
                return;
            }
        }
        for (u8 k = 0; k < insn.operand_count; ++k) {
            const ZydisDecodedOperand& op = d.ops[k];
            if (op.type == ZYDIS_OPERAND_TYPE_REGISTER && (op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) {
                if (op.reg.value == ZYDIS_REGISTER_RSP) continue;
                if (const int x = xmm_index(op.reg.value); x >= 0) xmm_[x].reset();
                else if (gpr_index(op.reg.value) >= 0) gpr_[gpr_index(op.reg.value)] = {};
            }
            if (op.type == ZYDIS_OPERAND_TYPE_MEMORY && (op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) {
                if (const auto base = frame_base(op.mem.base); base && op.mem.index == ZYDIS_REGISTER_NONE) {
                    store(*base + op.mem.disp.value, op.size / 8, std::nullopt);
                }
            }
        }
    }

    const BodyCtx&            body_;
    i64                       rsp_ = 0;
    std::array<Val, 16>       gpr_{};
    std::array<Xmm, 16>       xmm_{};
    std::map<i64, u8>         bytes_;
};

}  // namespace

// A SPAWN_WAIT body starts one thread per entry of a constant node list (skipping, while the thread
// fast-forwards, the entries its skip list marks) and waits until they have all finished. The lists
// live in the stack frame the prologue fills; the loop reads them with the same index register.
bool read_spawn_wait(const BodyCtx& body, FlowNodeRow& out) {
    std::optional<std::size_t> ff;
    for (const ChainAccess& a : body.chain_accesses()) {
        if (a.base == ChainBase::Thread && a.disp == kFastForward && !a.store) {
            ff = a.at;
            break;
        }
    }
    if (!ff) return false;
    FrameEmulator frame(body);
    frame.run(*ff);

    const u32 loop_top = body.rva_of(body.code[*ff]);
    std::vector<i64> arrays;   // frame offsets of the indexed reads, in code order: skip list, then node list
    std::optional<u64> count;
    for (std::size_t k = *ff; k < body.code.size(); ++k) {
        const Decoded& d = body.code[k];
        for (u8 i = 0; i < d.insn.operand_count_visible; ++i) {
            const ZydisDecodedOperand& op = d.ops[i];
            if (op.type != ZYDIS_OPERAND_TYPE_MEMORY || op.mem.index == ZYDIS_REGISTER_NONE) continue;
            const auto base = frame.frame_base(op.mem.base);
            if (!base) continue;
            if (op.mem.scale != 1 && op.mem.scale != 8) return false;
            const i64 at = *base + op.mem.disp.value;
            if (std::find(arrays.begin(), arrays.end(), at) == arrays.end()) arrays.push_back(at);
        }
        const std::optional<u32> target = body.branch_target(d);
        if (d.insn.meta.category == ZYDIS_CATEGORY_COND_BR && target && *target <= loop_top) {
            const Decoded* prev = k > 0 ? &body.code[k - 1] : nullptr;
            if (prev && prev->insn.mnemonic == ZYDIS_MNEMONIC_CMP && is_reg(prev->ops[0]) && is_imm(prev->ops[1])) {
                count = prev->ops[1].imm.value.u;
            } else {
                count = 1;   // `++i; while (!i)`: the list has one entry
            }
        }
    }
    if (arrays.size() != 2) return false;
    if (!count) count = 1;
    if (*count == 0 || *count > 64) return false;

    FactValue nodes = FactValue::list(), skip = FactValue::list();
    for (u64 i = 0; i < *count; ++i) {
        const auto s = frame.qword_at(arrays[0] + static_cast<i64>(8 * i));
        const auto n = frame.qword_at(arrays[1] + static_cast<i64>(8 * i));
        if (!s || !n || *n == 0) return false;
        nodes.add(FactValue::bits(*n));
        skip.add(FactValue::bits(*s));
    }
    out.fields["nodes"] = std::move(nodes);
    out.fields["skip"] = std::move(skip);
    return true;
}

}  // namespace echo::script::flow
