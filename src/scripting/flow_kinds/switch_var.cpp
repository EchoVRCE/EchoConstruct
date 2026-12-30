#include "recognizer.hpp"

#include <echo/scripting/lift_switches.hpp>

#include <algorithm>
#include <array>
#include <limits>
#include <map>

namespace echo::script::flow {
namespace {

constexpr i64 kCaseSize = 16;   // codegen_flow.cpp's `u64 cases[][2]`: key, then pin
constexpr u64 kMaxCases = 4096;

bool is_category(const Decoded& d, ZydisInstructionCategory c) { return d.insn.meta.category == c; }

bool is_branch(const Decoded& d) {
    return is_category(d, ZYDIS_CATEGORY_COND_BR) || is_category(d, ZYDIS_CATEGORY_UNCOND_BR) ||
           is_category(d, ZYDIS_CATEGORY_CALL) || is_category(d, ZYDIS_CATEGORY_CMOV) || d.insn.mnemonic == ZYDIS_MNEMONIC_RET;
}

bool writes_gpr(const Decoded& d, int gpr) {
    for (u8 i = 0; i < d.insn.operand_count; ++i) {
        const ZydisDecodedOperand& op = d.ops[i];
        if (is_reg(op) && (op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) && gpr_index(op.reg.value) == gpr) return true;
    }
    return false;
}

bool is_reg_of(const ZydisDecodedOperand& op, int gpr) { return is_reg(op) && gpr_index(op.reg.value) == gpr; }

bool is_imm_value(const ZydisDecodedOperand& op, u64 v, u16 bits) {
    return is_imm(op) && masked(op.imm.value.u, bits) == masked(v, bits);
}

// The code index at an RVA inside the body; `code` is in address order.
std::optional<std::size_t> index_at(const BodyCtx& body, u32 rva) {
    if (rva < body.rva) return std::nullopt;
    const u32 offset = rva - body.rva;
    const auto it = std::lower_bound(body.code.begin(), body.code.end(), offset,
                                     [](const Decoded& d, u32 off) { return d.offset < off; });
    if (it == body.code.end() || it->offset != offset) return std::nullopt;
    return static_cast<std::size_t>(it - body.code.begin());
}

std::optional<std::size_t> target_index(const BodyCtx& body, const Decoded& d) {
    const std::optional<u32> target = body.branch_target(d);
    return target ? index_at(body, *target) : std::nullopt;
}

// From `k`, only the frame release (the stack adjusted, registers other than rax restored) up to a ret.
bool releases_and_returns(const BodyCtx& body, std::size_t k) {
    for (; k < body.code.size(); ++k) {
        const Decoded& d = body.code[k];
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_RET) return true;
        const bool release = d.insn.mnemonic == ZYDIS_MNEMONIC_ADD && is_reg(d.ops[0]) &&
                             d.ops[0].reg.value == ZYDIS_REGISTER_RSP && is_imm(d.ops[1]);
        const bool pop = d.insn.mnemonic == ZYDIS_MNEMONIC_POP && is_reg(d.ops[0]) && gpr_index(d.ops[0].reg.value) > 0;
        if (!release && !pop) return false;
    }
    return false;
}

using HeldConstants = std::array<std::optional<u64>, 16>;   // by gpr_index

// A `mov r, imm` or `xor r, r` constant: the value the register holds afterwards.
std::optional<u64> constant_written(const Decoded& d) {
    if (!is_reg(d.ops[0]) || gpr_index(d.ops[0].reg.value) < 0 || d.ops[0].size < 32) return std::nullopt;
    if (d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && is_imm(d.ops[1])) return masked(d.ops[1].imm.value.u, d.ops[0].size);
    if (d.insn.mnemonic == ZYDIS_MNEMONIC_XOR && is_reg(d.ops[1]) && d.ops[1].reg.value == d.ops[0].reg.value) return 0;
    return std::nullopt;
}

// rax set to a constant, zeroed, or copied from r with r a held constant at `k`, then the frame release and ret.
std::optional<u64> returns_constant_at(const BodyCtx& body, std::size_t k, const HeldConstants& held) {
    if (k >= body.code.size()) return std::nullopt;
    const Decoded& d = body.code[k];
    if (!is_reg_of(d.ops[0], 0) || d.ops[0].size < 32) return std::nullopt;
    std::optional<u64> value = constant_written(d);
    if (!value && d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && d.ops[0].size == 64 && is_reg(d.ops[1]) && d.ops[1].size == 64 &&
        gpr_index(d.ops[1].reg.value) >= 0) {
        value = held[gpr_index(d.ops[1].reg.value)];
    }
    if (!value || !releases_and_returns(body, k + 1)) return std::nullopt;
    return value;
}

int xmm_index(ZydisRegister r) {
    return r >= ZYDIS_REGISTER_XMM0 && r <= ZYDIS_REGISTER_XMM15 ? static_cast<int>(r - ZYDIS_REGISTER_XMM0) : -1;
}

bool is_vector_move(const Decoded& d) {
    switch (d.insn.mnemonic) {
    case ZYDIS_MNEMONIC_MOVDQA:
    case ZYDIS_MNEMONIC_MOVDQU:
    case ZYDIS_MNEMONIC_MOVAPS:
    case ZYDIS_MNEMONIC_MOVUPS: return true;
    default: return false;
    }
}

u64 read_le64(std::span<const u8> b) {
    u64 v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | b[static_cast<std::size_t>(i)];
    return v;
}

// Frame offsets relative to rsp at entry, through pushes, pops, stack adjustments and rbp set from rsp.
struct Frame {
    i64                rsp = 0;
    std::optional<i64> rbp;
    bool               lost = false;

    std::optional<i64> offset_of(const ZydisDecodedOperand& m) const {
        if (m.type != ZYDIS_OPERAND_TYPE_MEMORY || m.mem.index != ZYDIS_REGISTER_NONE) return std::nullopt;
        if (m.mem.base == ZYDIS_REGISTER_RSP) return rsp + m.mem.disp.value;
        if (m.mem.base == ZYDIS_REGISTER_RBP && rbp) return *rbp + m.mem.disp.value;
        return std::nullopt;
    }

    void step(const Decoded& d) {
        const ZydisDecodedOperand& dst = d.ops[0];
        const bool on_rsp = is_reg(dst) && dst.reg.value == ZYDIS_REGISTER_RSP;
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_PUSH) {
            rsp -= 8;
        } else if (d.insn.mnemonic == ZYDIS_MNEMONIC_POP) {
            rsp += 8;
            if (is_reg(dst) && dst.reg.value == ZYDIS_REGISTER_RBP) rbp.reset();
        } else if (on_rsp && d.insn.mnemonic == ZYDIS_MNEMONIC_SUB && is_imm(d.ops[1])) {
            rsp -= d.ops[1].imm.value.s;
        } else if (on_rsp && d.insn.mnemonic == ZYDIS_MNEMONIC_ADD && is_imm(d.ops[1])) {
            rsp += d.ops[1].imm.value.s;
        } else if (on_rsp || d.insn.mnemonic == ZYDIS_MNEMONIC_CALL) {
            lost = true;
        } else if (is_reg(dst) && dst.reg.value == ZYDIS_REGISTER_RBP) {
            const bool from_rsp = d.insn.mnemonic == ZYDIS_MNEMONIC_LEA && d.ops[1].mem.base == ZYDIS_REGISTER_RSP &&
                                  d.ops[1].mem.index == ZYDIS_REGISTER_NONE;
            if (from_rsp) {
                rbp = rsp + d.ops[1].mem.disp.value;
            } else if (d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && is_reg(d.ops[1]) && d.ops[1].reg.value == ZYDIS_REGISTER_RSP) {
                rbp = rsp;
            } else {
                rbp.reset();
            }
        }
    }
};

// A frame address the inlined accessor uses and the body's address in its place, both relative to rsp at
// entry. `direct` when the instruction reads or writes it, not when a `lea` hands it on.
struct FrameSlot {
    i64  accessor;
    i64  body;
    bool direct;
};

// The same instruction at another address: rip-relative operands and relative targets compare by target.
// With frames, a frame operand on both sides matches wherever it points and the pair goes to `slots`.
bool same_instruction(const Decoded& a, u32 a_rva, const Decoded& b, u32 b_rva, const Frame* a_frame = nullptr,
                      const Frame* b_frame = nullptr, std::vector<FrameSlot>* slots = nullptr,
                      const std::array<bool, 16>* b_zero = nullptr) {
    if (a.insn.mnemonic != b.insn.mnemonic || a.insn.operand_count_visible != b.insn.operand_count_visible) return false;
    for (u8 i = 0; i < a.insn.operand_count_visible; ++i) {
        const ZydisDecodedOperand& x = a.ops[i];
        const ZydisDecodedOperand& y = b.ops[i];
        // `b` may read a register it holds at zero where `a` has the immediate 0
        if (b_zero && x.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && x.imm.value.u == 0 && is_reg(y) && x.size == y.size) {
            const int g = gpr_index(y.reg.value);
            if (g >= 0 && (*b_zero)[g]) continue;
        }
        if (x.type != y.type || x.size != y.size) return false;
        if (slots && x.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            const std::optional<i64> x_at = a_frame->offset_of(x);
            const std::optional<i64> y_at = b_frame->offset_of(y);
            if (x_at || y_at) {
                if (!x_at || !y_at || x.mem.segment != y.mem.segment) return false;
                slots->push_back({*x_at, *y_at, a.insn.mnemonic != ZYDIS_MNEMONIC_LEA});
                continue;
            }
            // an indexed stack address names the same bytes only where both frames stand alike
            if (x.mem.base == ZYDIS_REGISTER_RSP && x.mem.index != ZYDIS_REGISTER_NONE && a_frame->rsp != b_frame->rsp) {
                return false;
            }
        }
        const bool relative = (x.type == ZYDIS_OPERAND_TYPE_MEMORY && x.mem.base == ZYDIS_REGISTER_RIP) ||
                              (x.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && x.imm.is_relative);
        if (relative) {
            ZyanU64 x_target = 0, y_target = 0;
            if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&a.insn, &x, a_rva, &x_target)) ||
                !ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&b.insn, &y, b_rva, &y_target)) || x_target != y_target) {
                return false;
            }
            continue;
        }
        if (x.type == ZYDIS_OPERAND_TYPE_REGISTER && x.reg.value == y.reg.value) continue;
        if (x.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && x.imm.value.u == y.imm.value.u) continue;
        if (x.type == ZYDIS_OPERAND_TYPE_MEMORY && x.mem.base == y.mem.base && x.mem.index == y.mem.index &&
            x.mem.scale == y.mem.scale && x.mem.disp.value == y.mem.disp.value && x.mem.segment == y.mem.segment) {
            continue;
        }
        return false;
    }
    return true;
}

// A prologue instruction: a push, a stack adjustment, or rbp set from rsp.
bool is_frame_setup(const Decoded& d) {
    const ZydisDecodedOperand& dst = d.ops[0];
    const ZydisDecodedOperand& src = d.ops[1];
    if (d.insn.mnemonic == ZYDIS_MNEMONIC_PUSH) return is_reg(dst);
    if (!is_reg(dst)) return false;
    if (dst.reg.value == ZYDIS_REGISTER_RSP) return d.insn.mnemonic == ZYDIS_MNEMONIC_SUB && is_imm(src);
    if (dst.reg.value != ZYDIS_REGISTER_RBP) return false;
    return (d.insn.mnemonic == ZYDIS_MNEMONIC_LEA && src.mem.base == ZYDIS_REGISTER_RSP && src.mem.index == ZYDIS_REGISTER_NONE) ||
           (d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && is_reg(src) && src.reg.value == ZYDIS_REGISTER_RSP);
}

std::size_t prologue_size(std::span<const Decoded> code) {
    std::size_t k = 0;
    while (k < code.size() && is_frame_setup(code[k])) ++k;
    return k;
}

// Whether the body's frame keeps the inlined accessor's slots in one layout: every slot the accessor reads
// or writes, and every address it hands on from among them, moves by one delta. A buffer it only hands on
// (to an engine call) may sit anywhere outside those slots. The addresses map one to one either way.
bool same_slot_layout(const std::vector<FrameSlot>& slots) {
    std::map<i64, i64> to_body, to_accessor;
    std::optional<i64> delta;
    i64 low = 0, high = 0;
    for (const FrameSlot& s : slots) {
        if (to_body.emplace(s.accessor, s.body).first->second != s.body) return false;
        if (to_accessor.emplace(s.body, s.accessor).first->second != s.accessor) return false;
        if (!s.direct) continue;
        if (!delta) {
            delta = s.body - s.accessor;
            low = high = s.accessor;
        }
        if (s.body - s.accessor != *delta) return false;
        low = std::min(low, s.accessor);
        high = std::max(high, s.accessor);
    }
    if (!delta) return false;
    for (const FrameSlot& s : slots) {
        const bool among_direct = s.accessor >= low && s.accessor <= high;
        if (among_direct && s.body - s.accessor != *delta) return false;
        if (!among_direct && s.body >= low + *delta && s.body <= high + *delta) return false;
    }
    return true;
}

// Up to `end`, code that can only be the dead node-name loop: no call or return, no store outside the frame,
// rcx (the thread) kept unless the code moved it elsewhere first, and every jump landing at or before `end`.
bool only_frame_work_before(std::span<const Decoded> code, std::size_t end, bool keeps_rcx = true) {
    for (std::size_t k = 0; k < end; ++k) {
        const Decoded& d = code[k];
        if (is_category(d, ZYDIS_CATEGORY_CALL) || is_category(d, ZYDIS_CATEGORY_RET) || (keeps_rcx && writes_gpr(d, 1))) {
            return false;
        }
        for (u8 o = 0; o < d.insn.operand_count_visible; ++o) {
            const ZydisDecodedOperand& op = d.ops[o];
            if (op.type == ZYDIS_OPERAND_TYPE_MEMORY && (op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) &&
                op.mem.base != ZYDIS_REGISTER_RSP && op.mem.base != ZYDIS_REGISTER_RBP) {
                return false;
            }
        }
        if (!is_category(d, ZYDIS_CATEGORY_COND_BR) && !is_category(d, ZYDIS_CATEGORY_UNCOND_BR)) continue;
        if (!is_imm(d.ops[0])) return false;
        const i64 target = static_cast<i64>(d.offset) + d.insn.length + d.ops[0].imm.value.s;
        const bool lands = std::ranges::any_of(code.first(end + 1), [&](const Decoded& c) { return c.offset == target; });
        if (!lands) return false;
    }
    return true;
}

// The index just past a dead node-name loop starting at `from`: past the last jump before the first call
// (or `limit`), when the code up to there is frame work only.
std::optional<std::size_t> name_loop_end(std::span<const Decoded> code, std::size_t from, std::size_t limit) {
    std::optional<std::size_t> end;
    for (std::size_t k = from; k < limit && !is_category(code[k], ZYDIS_CATEGORY_CALL); ++k) {
        if (is_branch(code[k])) end = k + 1;
    }
    if (!end || !only_frame_work_before(code, *end, false)) return std::nullopt;
    return end;
}

// The registers holding zero at code[end] on every path: zeroed ahead of the first jump target, never
// written after. `code` up to `end` has only direct jumps.
std::array<bool, 16> zero_registers_at(std::span<const Decoded> code, std::size_t end) {
    i64 first_join = std::numeric_limits<i64>::max();
    for (std::size_t k = 0; k < end; ++k) {
        const Decoded& d = code[k];
        if (is_branch(d) && is_imm(d.ops[0])) {
            first_join = std::min(first_join, static_cast<i64>(d.offset) + d.insn.length + d.ops[0].imm.value.s);
        }
    }
    std::array<bool, 16> zero{};
    for (std::size_t k = 0; k < end; ++k) {
        const Decoded& d = code[k];
        for (int g = 0; g < 16; ++g) {
            if (writes_gpr(d, g)) zero[g] = false;
        }
        if (static_cast<i64>(d.offset) < first_join && constant_written(d) == u64{0}) zero[gpr_index(d.ops[0].reg.value)] = true;
    }
    return zero;
}

// A body that starts with its accessor inlined: the accessor's own instructions up to its result load
// rax loaded from its frame (then the return), and in their place the body's load from its own frame of the
// slot X became. The body may lay its frame out differently (switch_inlined_frame): its own prologue,
// and the accessor's slots placed elsewhere, as same_slot_layout allows. The index of that load.
std::optional<std::size_t> inlined_accessor_load(const BodyCtx& body, const std::string& accessor) {
    const Result<std::span<const u8>> bytes = body.index.module.function_body(accessor);
    const std::optional<u32> rva = body.index.module.symbol_rva(accessor);
    if (!bytes.has_value() || !rva) return std::nullopt;
    const std::vector<Decoded> acc = decode(bytes.value());
    const auto ret = std::ranges::find_if(acc, [](const Decoded& d) { return d.insn.mnemonic == ZYDIS_MNEMONIC_RET; });
    if (ret == acc.end() || ret - acc.begin() < 2) return std::nullopt;
    const std::size_t n = static_cast<std::size_t>(ret - acc.begin()) - 2;
    const Decoded& result = acc[n];
    const Decoded& release = acc[n + 1];
    const ZydisDecodedOperand& slot = result.ops[1];
    if (result.insn.mnemonic != ZYDIS_MNEMONIC_MOV || !is_reg_of(result.ops[0], 0) || result.ops[0].size != 64 ||
        slot.type != ZYDIS_OPERAND_TYPE_MEMORY || slot.mem.base != ZYDIS_REGISTER_RSP || slot.mem.index != ZYDIS_REGISTER_NONE ||
        release.insn.mnemonic != ZYDIS_MNEMONIC_ADD || !is_reg(release.ops[0]) || release.ops[0].reg.value != ZYDIS_REGISTER_RSP) {
        return std::nullopt;
    }
    const std::size_t acc_setup = std::min(prologue_size(acc), n);
    const std::size_t body_setup = prologue_size(body.code);
    // Where matching starts: past the prologue, or past each one's own dead node-name loop
    // (switch_inlined_name_loop), which MSVC lays out and allocates differently in the two.
    std::size_t acc_from = acc_setup;
    std::size_t body_from = body_setup;
    std::array<bool, 16> body_zero{};
    const bool acc_loops = std::any_of(acc.begin() + acc_setup, acc.begin() + n, [](const Decoded& d) {
        return is_branch(d) && !is_category(d, ZYDIS_CATEGORY_CALL);
    });
    if (acc_loops) {
        if (lift_kind_off("switch_inlined_name_loop")) return std::nullopt;
        const std::optional<std::size_t> acc_loop = name_loop_end(acc, acc_setup, n);
        const std::optional<std::size_t> body_loop = name_loop_end(body.code, body_setup, body.code.size());
        if (!acc_loop || !body_loop) return std::nullopt;
        acc_from = *acc_loop;
        body_from = *body_loop;
        body_zero = zero_registers_at(body.code, body_from);
    }
    const std::size_t at = body_from + (n - acc_from);
    if (at >= body.code.size()) return std::nullopt;
    const bool own_layout = !lift_kind_off("switch_inlined_frame");
    if (!own_layout) {
        // the accessor's instructions verbatim, prologue and frame addresses included
        if (acc_setup != body_setup) return std::nullopt;
        for (std::size_t k = 0; k < acc_setup; ++k) {
            if (!same_instruction(acc[k], *rva + acc[k].offset, body.code[k], body.rva_of(body.code[k]))) return std::nullopt;
        }
    }
    Frame acc_frame, body_frame;
    for (std::size_t k = 0; k < acc_from; ++k) acc_frame.step(acc[k]);
    for (std::size_t k = 0; k < body_from; ++k) body_frame.step(body.code[k]);
    if (acc_frame.lost || body_frame.lost) return std::nullopt;
    std::vector<FrameSlot> slots;
    for (std::size_t k = acc_from; k < n; ++k) {
        const Decoded& a = acc[k];
        const Decoded& b = body.code[body_from + (k - acc_from)];
        if (is_branch(a) && !is_category(a, ZYDIS_CATEGORY_CALL)) return std::nullopt;
        if (!same_instruction(a, *rva + a.offset, b, body.rva_of(b), &acc_frame, &body_frame, &slots, &body_zero)) {
            return std::nullopt;
        }
        for (int g = 0; g < 16; ++g) {
            if (writes_gpr(b, g)) body_zero[g] = false;
        }
        if (is_category(b, ZYDIS_CATEGORY_CALL)) {
            for (const int volatile_gpr : {0, 1, 2, 8, 9, 10, 11}) body_zero[volatile_gpr] = false;
        }
        // a call returns with the frame as it was
        if (!is_category(a, ZYDIS_CATEGORY_CALL)) {
            acc_frame.step(a);
            body_frame.step(b);
        }
        if (acc_frame.lost || body_frame.lost) return std::nullopt;
    }
    const Decoded& load = body.code[at];
    const ZydisDecodedOperand& m = load.ops[1];
    const int g = is_reg(load.ops[0]) && load.ops[0].size == 64 ? gpr_index(load.ops[0].reg.value) : -1;
    const std::optional<i64> result_at = acc_frame.offset_of(slot);
    const std::optional<i64> load_at = body_frame.offset_of(m);
    if (load.insn.mnemonic != ZYDIS_MNEMONIC_MOV || g < 0 || g == 4 || g == 5 || m.type != ZYDIS_OPERAND_TYPE_MEMORY ||
        !result_at || !load_at) {
        return std::nullopt;
    }
    slots.push_back({*result_at, *load_at, true});
    if (!same_slot_layout(slots)) return std::nullopt;
    if (!own_layout && std::ranges::any_of(slots, [](const FrameSlot& s) { return s.body != s.accessor; })) return std::nullopt;
    return at;
}

constexpr i64 kThreadFunctionCallData = 0xC8;   // EXECUTION_THREAD::functioncalldata

// One of `keys` picked by a 32-bit int: `movsxd x, [base + disp]; cmp x32, keys - 1; ja`, then only
// constants moved into registers and stored to [rsp + o], then `mov v, [rsp + x*8 + b]` over those stores.
// The int is a graph-data member, or (from_parameters) the calling function's parameter at offset disp.
struct IndexedPick {
    i64              disp;
    std::size_t      bound;   // the ja
    std::size_t      load;
    std::vector<u64> keys;
    bool             from_parameters = false;
};

// `mov r, [base + disp]`, 64-bit into a register, no index.
bool loads_qword_from(const Decoded& d, ZydisRegister base, i64 disp) {
    const ZydisDecodedOperand& src = d.ops[1];
    return d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && is_reg(d.ops[0]) && d.ops[0].size == 64 &&
           src.type == ZYDIS_OPERAND_TYPE_MEMORY && src.size == 64 && src.mem.base == base &&
           src.mem.index == ZYDIS_REGISTER_NONE && src.mem.disp.value == disp;
}

// The read at `i` goes through the register the instruction before it loaded.
bool reads_through_previous(std::span<const Decoded> code, std::size_t i) {
    return code[i].ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY && code[i].ops[1].mem.base == code[i - 1].ops[0].reg.value;
}

// The read at `i` is of graph data: `mov a, [rcx]; mov b, [a + data]` just before it.
bool reads_graph_data_at(std::span<const Decoded> code, std::size_t i) {
    return i >= 2 && loads_qword_from(code[i - 2], ZYDIS_REGISTER_RCX, 0) &&
           loads_qword_from(code[i - 1], code[i - 2].ops[0].reg.value, kGraphDataDisp) && reads_through_previous(code, i);
}

// The read at `i` is of the calling function's parameter block: `mov a, [rcx + functioncalldata]` just
// before it, with rcx still the thread and only frame work ahead of that.
bool reads_parameters_at(std::span<const Decoded> code, std::size_t i) {
    return i >= 1 && loads_qword_from(code[i - 1], ZYDIS_REGISTER_RCX, kThreadFunctionCallData) &&
           reads_through_previous(code, i) && only_frame_work_before(code, i - 1);
}

std::optional<IndexedPick> indexed_pick(std::span<const Decoded> code, std::size_t i) {
    if (i + 3 >= code.size()) return std::nullopt;
    const Decoded& read = code[i];
    const Decoded& cmp = code[i + 1];
    if (read.insn.mnemonic != ZYDIS_MNEMONIC_MOVSXD || !is_reg(read.ops[0]) || read.ops[0].size != 64 ||
        read.ops[1].type != ZYDIS_OPERAND_TYPE_MEMORY || read.ops[1].size != 32 || read.ops[1].mem.index != ZYDIS_REGISTER_NONE) {
        return std::nullopt;
    }
    const int x = gpr_index(read.ops[0].reg.value);
    if (cmp.insn.mnemonic != ZYDIS_MNEMONIC_CMP || !is_reg(cmp.ops[0]) || cmp.ops[0].size != 32 ||
        gpr_index(cmp.ops[0].reg.value) != x || !is_imm(cmp.ops[1]) || cmp.ops[1].imm.value.u >= 256 ||
        code[i + 2].insn.mnemonic != ZYDIS_MNEMONIC_JNBE) {
        return std::nullopt;
    }
    const u64 count = cmp.ops[1].imm.value.u + 1;
    std::array<std::optional<u64>, 16> regs{};
    std::map<i64, u64> stack;
    for (std::size_t k = i + 3; k < code.size(); ++k) {
        const Decoded& d = code[k];
        const ZydisDecodedOperand& dst = d.ops[0];
        const ZydisDecodedOperand& src = d.ops[1];
        if (d.insn.mnemonic != ZYDIS_MNEMONIC_MOV || dst.size != 64) return std::nullopt;
        if (is_reg(dst) && src.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            if (src.mem.base != ZYDIS_REGISTER_RSP || gpr_index(src.mem.index) != x || src.mem.scale != 8) return std::nullopt;
            IndexedPick pick{read.ops[1].mem.disp.value, i + 2, k, {}};
            for (u64 n = 0; n < count; ++n) {
                const auto at = stack.find(src.mem.disp.value + i64(8 * n));
                if (at == stack.end()) return std::nullopt;
                pick.keys.push_back(at->second);
            }
            return pick;
        }
        if (is_reg(dst) && is_imm(src)) {
            const int g = gpr_index(dst.reg.value);
            if (g < 0 || g == x || g == 4) return std::nullopt;
            regs[g] = masked(src.imm.value.u, 64);
            continue;
        }
        if (dst.type != ZYDIS_OPERAND_TYPE_MEMORY || dst.mem.base != ZYDIS_REGISTER_RSP || dst.mem.index != ZYDIS_REGISTER_NONE) {
            return std::nullopt;
        }
        std::optional<u64> v;
        if (is_imm(src)) v = masked(src.imm.value.u, 64);
        else if (is_reg(src) && gpr_index(src.reg.value) >= 0) v = regs[gpr_index(src.reg.value)];
        if (!v) return std::nullopt;
        stack[dst.mem.disp.value] = *v;
    }
    return std::nullopt;
}

// An accessor that is one IndexedPick over graph data (its pointer loaded through the thread before it)
// or over the calling function's parameters (functioncalldata loaded before it), the load into
// rax then the return, its out-of-range arm to -1, inlined into the body with that arm sent to the switch
// default instead of to -1: the body repeats the int read on the same member or parameter, the bound and
// the table. The switch tests -1 first, so both reach the default out of range. The body's pick.
std::optional<IndexedPick> inlined_indexed_accessor(const BodyCtx& body, const std::string& accessor) {
    const Result<std::span<const u8>> bytes = body.index.module.function_body(accessor);
    if (!bytes.has_value()) return std::nullopt;
    const std::vector<Decoded> acc = decode(bytes.value());
    const bool parameters_on = !lift_kind_off("switch_indexed_parameter");
    std::optional<IndexedPick> want;
    for (std::size_t i = 1; i < acc.size() && !want; ++i) {
        const bool from_data = reads_graph_data_at(acc, i);
        const bool from_parameters = !from_data && parameters_on && reads_parameters_at(acc, i);
        if (!from_data && !from_parameters) continue;
        want = indexed_pick(acc, i);
        if (want) want->from_parameters = from_parameters;
    }
    if (!want || want->load + 2 >= acc.size() || !is_reg_of(acc[want->load].ops[0], 0) ||
        acc[want->load + 1].insn.mnemonic != ZYDIS_MNEMONIC_ADD || acc[want->load + 2].insn.mnemonic != ZYDIS_MNEMONIC_RET) {
        return std::nullopt;
    }
    const Decoded& ja = acc[want->bound];
    ZyanU64 out_of_range = 0;
    if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&ja.insn, &ja.ops[0], ja.offset, &out_of_range))) return std::nullopt;
    const auto minus_one = std::ranges::find_if(acc, [&](const Decoded& d) { return d.offset == out_of_range; });
    if (minus_one == acc.end() || !is_reg_of(minus_one->ops[0], 0) || minus_one->ops[0].size != 64 || !is_imm(minus_one->ops[1]) ||
        masked(minus_one->ops[1].imm.value.u, 64) != ~u64{0} ||
        (minus_one->insn.mnemonic != ZYDIS_MNEMONIC_OR && minus_one->insn.mnemonic != ZYDIS_MNEMONIC_MOV)) {
        return std::nullopt;
    }
    std::optional<IndexedPick> found;
    const auto take = [&](std::size_t at) {
        std::optional<IndexedPick> pick = indexed_pick(body.code, at);
        if (!pick || pick->keys != want->keys || found) return false;
        pick->from_parameters = want->from_parameters;
        found = std::move(pick);
        return true;
    };
    if (want->from_parameters) {
        for (std::size_t k = 1; k < body.code.size(); ++k) {
            if (reads_parameters_at(body.code, k) && body.code[k].ops[1].mem.disp.value == want->disp && !take(k)) return std::nullopt;
        }
        return found;
    }
    for (const ChainAccess& a : body.chain_accesses()) {
        if (a.base != ChainBase::Data || a.store || a.width != 4 || a.disp != want->disp) continue;
        if (!take(a.at)) return std::nullopt;
    }
    return found;
}

struct ParameterReadAt {
    i64         offset = 0;
    std::size_t read = 0;   // the index of `mov v, [r + off]`
};

// `mov r, [rcx + functioncalldata]; mov v, [r + off]`, both 64-bit, at `k`: a read of the function parameter at off.
// MSVC may set other registers to constants between the two (a switch's default pin).
std::optional<ParameterReadAt> parameter_read_at(std::span<const Decoded> code, std::size_t k) {
    if (k + 1 >= code.size()) return std::nullopt;
    const Decoded& data = code[k];
    std::size_t at = k + 1;
    if (is_reg(data.ops[0]) && !lift_kind_off("switch_parameter_read_past_constants")) {
        const auto sets_other_constant = [&](const Decoded& d) {
            return constant_written(d) && (lift_kind_off("switch_parameter_read_keeps_pointer") ||
                                           gpr_index(d.ops[0].reg.value) != gpr_index(data.ops[0].reg.value));
        };
        while (at + 1 < code.size() && sets_other_constant(code[at])) ++at;
    }
    const Decoded& read = code[at];
    const ZydisDecodedOperand& from = data.ops[1];
    const ZydisDecodedOperand& param = read.ops[1];
    if (data.insn.mnemonic != ZYDIS_MNEMONIC_MOV || read.insn.mnemonic != ZYDIS_MNEMONIC_MOV || !is_reg(data.ops[0]) ||
        data.ops[0].size != 64 || !is_reg(read.ops[0]) || read.ops[0].size != 64) {
        return std::nullopt;
    }
    if (from.type != ZYDIS_OPERAND_TYPE_MEMORY || from.mem.base != ZYDIS_REGISTER_RCX || from.mem.index != ZYDIS_REGISTER_NONE ||
        from.mem.disp.value != kThreadFunctionCallData) {
        return std::nullopt;
    }
    if (param.type != ZYDIS_OPERAND_TYPE_MEMORY || param.mem.base != data.ops[0].reg.value ||
        param.mem.index != ZYDIS_REGISTER_NONE || param.size != 64) {
        return std::nullopt;
    }
    return ParameterReadAt{param.mem.disp.value, at};
}

// The accessor that only returns one 8-byte function parameter, whose read MSVC inlined into the body in place
// of the call: the accessor ends by loading functioncalldata and the value at off (then its frame
// release), the body reads the same parameter into any register, and neither does more before it. The index
// of the body's parameter read.
struct InlinedParameter {
    std::size_t pointer = 0;   // the index of `mov r, [rcx + functioncalldata]`
    std::size_t read = 0;
    i64         offset = 0;
};

std::optional<InlinedParameter> inlined_parameter_load(const BodyCtx& body, const std::string& accessor) {
    if (lift_kind_off("switch_inlined_parameter")) return std::nullopt;
    const Result<std::span<const u8>> bytes = body.index.module.function_body(accessor);
    if (!bytes.has_value()) return std::nullopt;
    const std::vector<Decoded> acc = decode(bytes.value());
    const auto ret = std::ranges::find_if(acc, [](const Decoded& d) { return d.insn.mnemonic == ZYDIS_MNEMONIC_RET; });
    std::size_t end = static_cast<std::size_t>(ret - acc.begin());
    if (ret == acc.end()) return std::nullopt;
    if (end > 0 && acc[end - 1].insn.mnemonic == ZYDIS_MNEMONIC_ADD && is_reg(acc[end - 1].ops[0]) &&
        acc[end - 1].ops[0].reg.value == ZYDIS_REGISTER_RSP) {
        --end;
    }
    if (end < 2 || !is_reg_of(acc[end - 1].ops[0], 0)) return std::nullopt;
    const std::optional<ParameterReadAt> returned = parameter_read_at(acc, end - 2);
    if (!returned || returned->read != end - 1 || !only_frame_work_before(acc, end - 2)) return std::nullopt;

    for (std::size_t k = 0; k + 1 < body.code.size(); ++k) {
        const std::optional<ParameterReadAt> read = parameter_read_at(body.code, k);
        if (!read || read->offset != returned->offset) continue;
        const int g = gpr_index(body.code[read->read].ops[0].reg.value);
        if (g < 0 || g == 4 || g == 5 || !only_frame_work_before(body.code, k)) return std::nullopt;
        return InlinedParameter{k, read->read, read->offset};
    }
    return std::nullopt;
}

bool is_value_reg(const ZydisDecodedOperand& op, const std::array<bool, 16>& value_regs) {
    const int g = is_reg(op) && op.size == 64 ? gpr_index(op.reg.value) : -1;
    return g >= 0 && value_regs[g];
}

// The switch on `data-><var>` (no accessor) or on the node's own `accessor`, whose result arrives in rax.
bool recognize_switch(const BodyCtx& body, FlowNodeRow& out, const std::string* accessor) {
    if (body.node_class) return false;

    const ChainAccess* load = nullptr;
    const std::optional<InlinedParameter> param_load = accessor ? inlined_parameter_load(body, *accessor) : std::nullopt;
    std::optional<std::size_t> inlined =
        param_load ? std::optional(param_load->read) : accessor ? inlined_accessor_load(body, *accessor) : std::nullopt;
    std::optional<IndexedPick> indexed;
    if (accessor && !inlined && !lift_kind_off("switch_indexed_accessor")) {
        indexed = inlined_indexed_accessor(body, *accessor);
        if (indexed) inlined = indexed->load;
    }
    // the inlined accessor's own reads (its expression's inputs) match the accessor instruction for instruction
    const std::size_t accessor_end = inlined && !param_load && !lift_kind_off("switch_inlined_reads") ? *inlined : 0;
    const std::vector<ChainAccess> accesses = body.chain_accesses();
    for (const ChainAccess& a : accesses) {
        if (a.at < accessor_end) continue;
        if (a.store) return false;
        const bool reads_parameters = param_load && a.at == param_load->pointer && a.disp == kThreadFunctionCallData;
        if (a.base == ChainBase::Thread && a.disp != 0 && !reads_parameters) return false;
        if (a.base == ChainBase::Graph && a.disp != kGraphDataDisp) return false;
        if (a.base != ChainBase::Data) continue;
        if (accessor || load || !a.var || a.within != 0 || a.width != 8) return false;
        load = &a;
    }
    std::size_t at = 0;
    std::array<bool, 16> value_regs{};   // the registers holding the switched value, by gpr_index
    std::optional<std::size_t> call;
    for (std::size_t k = inlined.value_or(0); k < body.code.size(); ++k) {
        if (!is_category(body.code[k], ZYDIS_CATEGORY_CALL)) continue;
        const std::span<const std::string_view> callees = body.call_symbols(body.code[k]);
        if (!accessor || inlined || call || std::ranges::find(callees, *accessor) == callees.end()) return false;
        call = k;
    }
    if (inlined) {
        at = *inlined;
        value_regs[gpr_index(body.code[at].ops[0].reg.value)] = true;
    } else if (accessor) {
        if (!call) return false;
        at = *call;
        value_regs[0] = true;
    } else {
        if (!load) return false;
        at = load->at;
        const Decoded& ld = body.code[at];
        if (ld.insn.mnemonic != ZYDIS_MNEMONIC_MOV || !is_reg(ld.ops[0]) || ld.ops[0].size != 64) return false;
        value_regs[gpr_index(ld.ops[0].reg.value)] = true;
    }

    // Before the load: only the dead node-name copy loop, whose branches stay before it.
    std::vector<bool> joins(at + 1);
    for (std::size_t k = 0; k < at; ++k) {
        const Decoded& d = body.code[k];
        if (!is_branch(d) || (inlined && is_category(d, ZYDIS_CATEGORY_CALL)) || (indexed && k == indexed->bound)) continue;
        if (!is_category(d, ZYDIS_CATEGORY_COND_BR) && !is_category(d, ZYDIS_CATEGORY_UNCOND_BR)) return false;
        const std::optional<std::size_t> to = target_index(body, d);
        if (!to || *to > at) return false;
        joins[*to] = true;
    }
    // A register set after the copy loop's last join and never written from the load on holds one value on
    // every path through the switch: a one-case switch keeps its default pin in one.
    HeldConstants held{};
    for (std::size_t k = 0; k <= at; ++k) {
        const Decoded& d = body.code[k];
        if (joins[k]) held.fill(std::nullopt);
        for (int g = 0; g < 16; ++g) {
            if (writes_gpr(d, g)) held[g].reset();
        }
        if (is_category(d, ZYDIS_CATEGORY_CALL)) {
            for (const int volatile_gpr : {0, 1, 2, 8, 9, 10, 11}) held[volatile_gpr].reset();
        }
        if (const std::optional<u64> v = constant_written(d)) held[gpr_index(d.ops[0].reg.value)] = v;
    }
    // From the load to the search the code runs straight, so `live` follows constants set after the load
    // too: the table stores read it. `held` becomes the default's view at the -1 test.
    HeldConstants live = held;

    // One pass after the load: the -1 test, the table stores, the search loop.
    Frame frame;
    // the accessor call returns with the frame as it was
    for (std::size_t k = 0; k <= at; ++k) {
        if (!is_category(body.code[k], ZYDIS_CATEGORY_CALL)) frame.step(body.code[k]);
    }
    std::array<std::optional<u32>, 16> xmm_const{};          // the image RVA each xmm was loaded from
    std::array<std::optional<i64>, 16> frame_addr{};         // `lea r, [frame + d]`
    std::map<i64, u64>                 qwords;               // stack qwords of known value, by frame offset
    std::optional<u64> head_default;
    std::size_t k = at + 1;
    for (; k < body.code.size(); ++k) {
        const Decoded& d = body.code[k];
        if (is_branch(d)) {
            if (head_default) break;
            const Decoded& test = body.code[k - 1];
            if (d.insn.mnemonic != ZYDIS_MNEMONIC_JZ || k - 1 <= at || test.insn.mnemonic != ZYDIS_MNEMONIC_CMP ||
                !is_value_reg(test.ops[0], value_regs) || !is_imm_value(test.ops[1], ~u64{0}, 64)) {
                return false;
            }
            // the default is reached from here and from the search's end: a register counts only if
            // nothing after the test writes it
            held = live;
            for (std::size_t j = k + 1; j < body.code.size(); ++j) {
                for (int g = 0; g < 16; ++g) {
                    if (writes_gpr(body.code[j], g)) held[g].reset();
                }
            }
            const std::optional<std::size_t> to = target_index(body, d);
            head_default = to ? returns_constant_at(body, *to, held) : std::nullopt;
            if (!head_default) return false;
            if (indexed && target_index(body, body.code[indexed->bound]) != to) return false;
            continue;
        }
        for (int g = 0; g < 16; ++g) {
            if (writes_gpr(d, g)) live[g].reset();
        }
        if (const std::optional<u64> v = constant_written(d)) live[gpr_index(d.ops[0].reg.value)] = v;
        const ZydisDecodedOperand& dst = d.ops[0];
        const ZydisDecodedOperand& src = d.ops[1];
        // `mov r, v`: r holds the value too (the accessor's rax is kept in another register)
        const int copy_to = is_reg(dst) && dst.size == 64 ? gpr_index(dst.reg.value) : -1;
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && copy_to >= 0 && copy_to != 4 && copy_to != 5 && is_value_reg(src, value_regs)) {
            value_regs[gpr_index(dst.reg.value)] = true;
            frame_addr[gpr_index(dst.reg.value)].reset();
            continue;
        }
        // a register reused once the value is copied elsewhere stops holding it
        for (int g = 0; g < 16; ++g) {
            if (!value_regs[g] || !writes_gpr(d, g)) continue;
            if (lift_kind_off("switch_value_copy")) return false;
            value_regs[g] = false;
        }
        if (std::ranges::none_of(value_regs, [](bool held_value) { return held_value; })) return false;
        if (dst.type == ZYDIS_OPERAND_TYPE_MEMORY && (dst.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) {
            const std::optional<i64> off = frame.offset_of(dst);
            if (!off) return false;
            for (auto it = qwords.lower_bound(*off - 7); it != qwords.end() && it->first < *off + dst.size / 8;) {
                it = qwords.erase(it);
            }
            // a case as one 16-byte image constant, or (a one-case table) key and pin stored apart
            const int x = is_reg(src) ? xmm_index(src.reg.value) : -1;
            const int g = is_reg(src) && src.size == 64 ? gpr_index(src.reg.value) : -1;
            if (dst.size == 128 && is_vector_move(d) && x >= 0 && xmm_const[x]) {
                const std::optional<std::span<const u8>> image = body.index.module.bytes_at_rva(*xmm_const[x]);
                if (image && image->size() >= static_cast<std::size_t>(kCaseSize)) {
                    qwords[*off] = read_le64(image->first(8));
                    qwords[*off + 8] = read_le64(image->subspan(8, 8));
                }
            } else if (dst.size == 64 && d.insn.mnemonic == ZYDIS_MNEMONIC_MOV) {
                if (is_imm(src)) qwords[*off] = masked(src.imm.value.u, 64);
                else if (g >= 0 && live[g]) qwords[*off] = *live[g];
            }
            continue;
        }
        if (is_reg(dst) && xmm_index(dst.reg.value) >= 0) {
            const int x = xmm_index(dst.reg.value);
            xmm_const[x].reset();
            if (is_vector_move(d) && src.type == ZYDIS_OPERAND_TYPE_MEMORY && src.mem.base == ZYDIS_REGISTER_RIP) {
                ZyanU64 rva = 0;
                if (ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&d.insn, &src, body.rva_of(d), &rva))) xmm_const[x] = static_cast<u32>(rva);
            }
            continue;
        }
        for (int g = 0; g < 16; ++g) {
            if (writes_gpr(d, g)) frame_addr[g].reset();
        }
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_LEA && is_reg(dst) && gpr_index(dst.reg.value) >= 0) {
            frame_addr[gpr_index(dst.reg.value)] = frame.offset_of(src);
        }
        frame.step(d);
        if (frame.lost) return false;
    }

    // The search: `if ([base] == v) found; base += 16; while i < count`.
    if (!head_default || k < 1 || k + 1 >= body.code.size()) return false;
    const std::size_t search = k - 1;
    const Decoded& cmp = body.code[search];
    const Decoded& hit = body.code[k];
    if (cmp.insn.mnemonic != ZYDIS_MNEMONIC_CMP || cmp.ops[0].type != ZYDIS_OPERAND_TYPE_MEMORY || cmp.ops[0].size != 64 ||
        cmp.ops[0].mem.index != ZYDIS_REGISTER_NONE || cmp.ops[0].mem.disp.value != 0 || !is_value_reg(cmp.ops[1], value_regs) ||
        hit.insn.mnemonic != ZYDIS_MNEMONIC_JZ) {
        return false;
    }
    const int value_reg = gpr_index(cmp.ops[1].reg.value);
    const int base_reg = gpr_index(cmp.ops[0].mem.base);
    if (base_reg < 0 || !frame_addr[base_reg]) return false;
    const i64 table = *frame_addr[base_reg];

    std::size_t jb = k + 1;
    bool stepped = false;
    for (; jb < body.code.size() && !is_branch(body.code[jb]); ++jb) {
        const Decoded& d = body.code[jb];
        if (d.ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY && (d.ops[0].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) return false;
        if (!writes_gpr(d, base_reg) && !writes_gpr(d, value_reg)) continue;
        const bool step = !stepped && d.insn.mnemonic == ZYDIS_MNEMONIC_ADD && is_reg_of(d.ops[0], base_reg) &&
                          is_imm_value(d.ops[1], kCaseSize, 64);
        if (!step) return false;
        stepped = true;
    }
    if (!stepped || jb >= body.code.size() || body.code[jb].insn.mnemonic != ZYDIS_MNEMONIC_JB) return false;
    const Decoded& bound = body.code[jb - 1];
    if (bound.insn.mnemonic != ZYDIS_MNEMONIC_CMP || !is_reg(bound.ops[0]) || !is_imm(bound.ops[1])) return false;
    const u64 count = masked(bound.ops[1].imm.value.u, bound.ops[0].size);
    if (count == 0 || count > kMaxCases || target_index(body, body.code[jb]) != search) return false;
    if (returns_constant_at(body, jb + 1, held) != head_default) return false;

    // found: rax = [frame + i*8 + table + 8] (i counts qwords), then the frame release and ret.
    const std::optional<std::size_t> found = target_index(body, hit);
    if (!found || *found <= jb + 1) return false;
    std::size_t f = *found;
    for (; f < body.code.size() && f <= *found + 2; ++f) {
        const Decoded& d = body.code[f];
        if (is_branch(d) || d.ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) return false;
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && d.ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY) break;
    }
    if (f >= body.code.size() || f > *found + 2) return false;
    const Decoded& pick = body.code[f];
    const ZydisDecodedOperand& m = pick.ops[1];
    if (!is_reg_of(pick.ops[0], 0) || pick.ops[0].size != 64 || m.mem.scale != 8 || m.mem.index == ZYDIS_REGISTER_NONE) {
        return false;
    }
    Frame at_pick = frame;   // the jz to `found` leaves the frame as it was at the search
    for (std::size_t i = *found; i < f; ++i) at_pick.step(body.code[i]);
    ZydisDecodedOperand no_index = m;
    no_index.mem.index = ZYDIS_REGISTER_NONE;
    if (at_pick.offset_of(no_index) != table + 8 || !releases_and_returns(body, f + 1)) return false;

    FactValue cases = FactValue::list();
    for (u64 i = 0; i < count; ++i) {
        const i64 at_case = table + static_cast<i64>(i) * kCaseSize;
        const auto key = qwords.find(at_case);
        const auto pin = qwords.find(at_case + 8);
        if (key == qwords.end() || pin == qwords.end()) return false;
        FactValue c = FactValue::object();
        c.add("key", FactValue::bits(key->second)).add("pin", FactValue::bits(pin->second));
        cases.add(std::move(c));
    }
    if (load) out.fields.emplace("var", load->var->name);
    if (param_load) out.fields.emplace("fparam", FactValue::bits(static_cast<u64>(param_load->offset)));
    else if (indexed && indexed->from_parameters) out.fields.emplace("fparam", FactValue::bits(static_cast<u64>(indexed->disp)));
    out.fields.emplace("default", FactValue::bits(*head_default));
    out.fields.emplace("cases", std::move(cases));
    return true;
}

}  // namespace

// flow_facts.py's SWITCH_VAR: `v = data-><var>; if (v == -1) return default;`, then a {key, pin} table
// built on the stack from 16-byte image constants, searched for v; a hit returns the pin beside the key,
// running off the end returns the default.
bool recognize_switch_var(const BodyCtx& body, FlowNodeRow& out) { return recognize_switch(body, out, nullptr); }

// The same switch on `v = expression_<id>_condition(thread)`, the node's own accessor, called first or
// inlined at the top of the body.
bool recognize_switch_expr(const BodyCtx& body, FlowNodeRow& out) {
    constexpr std::string_view prefix = "execute_node_";
    if (!body.fn.starts_with(prefix)) return false;
    const std::string accessor = "expression_" + std::string(body.fn.substr(prefix.size())) + "_condition";
    if (!body.index.module.symbols().contains(accessor)) return false;
    return recognize_switch(body, out, &accessor);
}

}  // namespace echo::script::flow
