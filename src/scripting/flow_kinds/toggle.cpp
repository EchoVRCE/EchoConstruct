#include "recognizer.hpp"
#include <echo/scripting/lift_switches.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace echo::script::flow {

// Stock's toggle, as its compiler emits it for every toggle in the shipped scripts (8 bodies in 6):
// `data->toggle_<id> = !data->toggle_<id>; return !data->toggle_<id>;`, a byte member named after the node.
// The first run sets it and leaves by pin 0, the next clears it and leaves by pin 1.
// The thread and graph loads in between are the chain's, and nothing else may touch memory.
bool recognize_toggle(const BodyCtx& body, FlowNodeRow& out) {
    if (body.node_class) return false;
    const std::vector<ChainAccess> accesses = body.chain_accesses();
    std::vector<bool> chain_load(body.code.size(), false);
    std::vector<const ChainAccess*> data;
    for (const ChainAccess& a : accesses) {
        if (a.base == ChainBase::Thread || a.base == ChainBase::Graph) {
            if (a.store) return false;
            chain_load[a.at] = true;
        } else if (a.base == ChainBase::Data) {
            data.push_back(&a);
        } else {
            return false;
        }
    }
    if (data.size() != 3) return false;
    const ChainAccess& first = *data[0];
    if (!first.var || first.within != 0 || first.width != 1) return false;
    const std::array<bool, 3> stores = {false, true, false};
    for (std::size_t k = 0; k < 3; ++k) {
        if (data[k]->disp != first.disp || data[k]->width != 1 || data[k]->store != stores[k] || data[k]->address) return false;
    }

    std::vector<std::size_t> steps;
    for (std::size_t k = 0; k < body.code.size(); ++k) {
        if (chain_load[k]) continue;
        if (body.code[k].insn.mnemonic == ZYDIS_MNEMONIC_INT3) break;
        steps.push_back(k);
    }
    if (steps.size() != 7) return false;
    const auto insn = [&](std::size_t i) -> const Decoded& { return body.code[steps[i]]; };
    const auto reg = [&](std::size_t i, int op, ZydisRegister r) { return is_reg(insn(i).ops[op]) && insn(i).ops[op].reg.value == r; };
    const auto at_data = [&](std::size_t i, std::size_t k) { return steps[i] == data[k]->at; };
    const auto is = [&](std::size_t i, ZydisMnemonic m) { return insn(i).insn.mnemonic == m; };
    if (!is(0, ZYDIS_MNEMONIC_CMP) || !at_data(0, 0) || !is_imm(insn(0).ops[1]) || insn(0).ops[1].imm.value.u != 0) return false;
    if (!is(1, ZYDIS_MNEMONIC_SETZ) || !reg(1, 0, ZYDIS_REGISTER_AL)) return false;
    if (!is(2, ZYDIS_MNEMONIC_MOV) || !at_data(2, 1) || !reg(2, 1, ZYDIS_REGISTER_AL)) return false;
    if (!is(3, ZYDIS_MNEMONIC_XOR) || !reg(3, 0, ZYDIS_REGISTER_EAX) || !reg(3, 1, ZYDIS_REGISTER_EAX)) return false;
    if (!is(4, ZYDIS_MNEMONIC_CMP) || !at_data(4, 2) || !reg(4, 1, ZYDIS_REGISTER_AL)) return false;
    if (!is(5, ZYDIS_MNEMONIC_SETZ) || !reg(5, 0, ZYDIS_REGISTER_AL)) return false;
    if (!is(6, ZYDIS_MNEMONIC_RET)) return false;
    out.fields.emplace("member", first.var->name);
    return true;
}

// Stock's limit (7 bodies in 2 scripts): `if (data->limit_<id> < N) { ++data->limit_<id>; return 0; } return 1;`,
// an int member named after the node.
bool recognize_limit(const BodyCtx& body, FlowNodeRow& out) {
    if (body.node_class || lift_kind_off("limit")) return false;
    std::vector<const ChainAccess*> data;
    const std::vector<ChainAccess> accesses = body.chain_accesses();
    std::vector<bool> chain_load(body.code.size(), false);
    for (const ChainAccess& a : accesses) {
        if (a.base == ChainBase::Data) {
            data.push_back(&a);
        } else if ((a.base == ChainBase::Thread || a.base == ChainBase::Graph) && !a.store) {
            chain_load[a.at] = true;
        } else {
            return false;
        }
    }
    if (data.size() != 2 || data[0]->store || !data[1]->store || data[0]->disp != data[1]->disp) return false;
    const ChainAccess& counter = *data[0];
    if (!counter.var || counter.within != 0 || counter.width != 4 || data[1]->width != 4 || counter.address || data[1]->address) return false;

    std::vector<const Decoded*> steps;
    for (std::size_t k = 0; k < body.code.size() && body.code[k].insn.mnemonic != ZYDIS_MNEMONIC_INT3; ++k) {
        if (!chain_load[k]) steps.push_back(&body.code[k]);
    }
    constexpr std::array kSteps = {ZYDIS_MNEMONIC_MOV, ZYDIS_MNEMONIC_CMP, ZYDIS_MNEMONIC_JL,  ZYDIS_MNEMONIC_MOV, ZYDIS_MNEMONIC_RET,
                                   ZYDIS_MNEMONIC_INC, ZYDIS_MNEMONIC_MOV, ZYDIS_MNEMONIC_XOR, ZYDIS_MNEMONIC_RET};
    if (!std::equal(steps.begin(), steps.end(), kSteps.begin(), kSteps.end(),
                    [](const Decoded* d, ZydisMnemonic m) { return d->insn.mnemonic == m; })) return false;
    const auto eax = [&](std::size_t i, int op) { return is_reg(steps[i]->ops[op]) && steps[i]->ops[op].reg.value == ZYDIS_REGISTER_EAX; };
    if (steps[0] != &body.code[counter.at] || steps[6] != &body.code[data[1]->at]) return false;
    if (!eax(0, 0) || !eax(1, 0) || !eax(3, 0) || !eax(5, 0) || !eax(6, 1) || !eax(7, 0) || !eax(7, 1)) return false;
    if (!is_imm(steps[1]->ops[1]) || !is_imm(steps[3]->ops[1]) || steps[3]->ops[1].imm.value.u != 1) return false;
    if (body.branch_target(*steps[2]) != body.rva_of(*steps[5])) return false;
    const u64 runs = steps[1]->ops[1].imm.value.u;
    if (runs == 0 || runs > 0x7fffffff) return false;
    out.fields.emplace("member", counter.var->name);
    out.fields.emplace("runs", FactValue::bits(runs));
    return true;
}

// Stock's shuffle (37 bodies in 11 scripts), over its node's own members `shuffle_idx_<id>`,
// `shuffle_rng_<id>` (xorshift 13/17/5) and `shuffle_out_<id>[N]`. A body takes one of two forms:
//   if (idx >= N) idx = 0;
//   return out[idx++];
// or reshuffles on the wrap, so that a round never opens with the exit that closed the one before:
//   if (idx >= N) { idx = 0; swap(out[0], out[rng() % (N - 1)]); NRadUtils::Shuffle(out + 1, N - 1, rng); }
//   return out[idx++];
// MSVC inlines that reshuffle in several shapes (`& 1` and one unrolled swap for N = 3, `& 3` or a
// multiply for the first draw, `% n` loops, the array addressed off the member before it), so the body
// is run on chosen states rather than matched by shape, and is claimed only when every run leaves the
// node's data and exit exactly as one of the two forms does.
namespace {

u32 xorshift(u32& state) {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

struct ShuffleState {
    i32              idx;
    u32              rng;
    std::vector<i32> out;
};

// One execute of the node in either form: the exit it leaves by.
i32 step_shuffle(ShuffleState& s, bool reshuffle) {
    const auto n = static_cast<u32>(s.out.size());
    if (s.idx >= static_cast<i32>(n)) {
        s.idx = 0;
        if (reshuffle) {
            std::swap(s.out[0], s.out[xorshift(s.rng) % (n - 1)]);
            for (u32 i = n - 2; i > 0; --i) std::swap(s.out[1 + xorshift(s.rng) % (i + 1)], s.out[1 + i]);
        }
    }
    return s.out[s.idx++];
}

u64 sign_extended(u64 v, u16 bits) {
    if (bits >= 64) return v;
    const u64 sign = u64{1} << (bits - 1);
    return (masked(v, bits) ^ sign) - sign;
}

bool top_bit(u64 v, u16 bits) { return (v >> (bits - 1)) & 1; }

enum class Cond : u8 { Z, NZ, S, NS, L, NL, LE, NLE, B, NB, BE, NBE };

std::optional<Cond> cond_of(ZydisMnemonic m) {
    switch (m) {
    case ZYDIS_MNEMONIC_JZ: case ZYDIS_MNEMONIC_CMOVZ: case ZYDIS_MNEMONIC_SETZ: return Cond::Z;
    case ZYDIS_MNEMONIC_JNZ: case ZYDIS_MNEMONIC_CMOVNZ: case ZYDIS_MNEMONIC_SETNZ: return Cond::NZ;
    case ZYDIS_MNEMONIC_JS: case ZYDIS_MNEMONIC_CMOVS: case ZYDIS_MNEMONIC_SETS: return Cond::S;
    case ZYDIS_MNEMONIC_JNS: case ZYDIS_MNEMONIC_CMOVNS: case ZYDIS_MNEMONIC_SETNS: return Cond::NS;
    case ZYDIS_MNEMONIC_JL: case ZYDIS_MNEMONIC_CMOVL: case ZYDIS_MNEMONIC_SETL: return Cond::L;
    case ZYDIS_MNEMONIC_JNL: case ZYDIS_MNEMONIC_CMOVNL: case ZYDIS_MNEMONIC_SETNL: return Cond::NL;
    case ZYDIS_MNEMONIC_JLE: case ZYDIS_MNEMONIC_CMOVLE: case ZYDIS_MNEMONIC_SETLE: return Cond::LE;
    case ZYDIS_MNEMONIC_JNLE: case ZYDIS_MNEMONIC_CMOVNLE: case ZYDIS_MNEMONIC_SETNLE: return Cond::NLE;
    case ZYDIS_MNEMONIC_JB: case ZYDIS_MNEMONIC_CMOVB: case ZYDIS_MNEMONIC_SETB: return Cond::B;
    case ZYDIS_MNEMONIC_JNB: case ZYDIS_MNEMONIC_CMOVNB: case ZYDIS_MNEMONIC_SETNB: return Cond::NB;
    case ZYDIS_MNEMONIC_JBE: case ZYDIS_MNEMONIC_CMOVBE: case ZYDIS_MNEMONIC_SETBE: return Cond::BE;
    case ZYDIS_MNEMONIC_JNBE: case ZYDIS_MNEMONIC_CMOVNBE: case ZYDIS_MNEMONIC_SETNBE: return Cond::NBE;
    default: return std::nullopt;
    }
}

// What a run of a set-by-name body (stock's Set Variable whose variable its symbol `name` input picks) adds
// to the state: the frame, the module image (the node's dead name copy reads it), the delayed-init flag,
// and the name, read from the parameter block or returned by the node's own `name` accessor.
struct NameProbe {
    u64                name = 0;
    bool               delayinit = false;
    std::string_view   accessor;       // expression_<id>_name
    std::optional<i64> param_offset;   // out: where in the parameter block the body read the name
    bool               called = false; // out: the body called the accessor
};

// One run of an execute body on concrete state: the thread in rcx, its graph, the graph's data, and no
// other memory. nullopt when the body does something this does not model: a call, the stack, an
// instruction outside the integer set MSVC uses for a shuffle, an address outside the three.
class BodyRun {
public:
    BodyRun(const BodyCtx& body, std::vector<u8>& data, std::optional<u64> starttime = std::nullopt)
        : body_(body), data_(data), starttime_(starttime) {}
    BodyRun(const BodyCtx& body, std::vector<u8>& data, NameProbe& probe) : body_(body), data_(data), probe_(&probe) {}

    std::optional<u64> run() {
        std::unordered_map<u32, std::size_t> at_rva;
        for (std::size_t k = 0; k < body_.code.size(); ++k) at_rva.emplace(body_.rva_of(body_.code[k]), k);
        reg_[gpr_index(BodyCtx::thread_reg)] = kThread;
        if (probe_ != nullptr) reg_[gpr_index(ZYDIS_REGISTER_RSP)] = kStackTop;
        constexpr std::size_t kMaxSteps = 1 << 16;
        std::size_t k = 0;
        for (std::size_t steps = 0; k < body_.code.size() && steps < kMaxSteps; ++steps) {
            const Decoded& d = body_.code[k];
            at_ = &d;
            const ZydisDecodedOperand* op = d.ops;
            const u16 bits = op[0].size;
            std::optional<u32> jump;
            switch (d.insn.mnemonic) {
            case ZYDIS_MNEMONIC_MOV: {
                const auto v = read(op[1], bits);
                if (!v || !write(op[0], *v)) return std::nullopt;
                break;
            }
            case ZYDIS_MNEMONIC_MOVSX:
            case ZYDIS_MNEMONIC_MOVSXD:
            case ZYDIS_MNEMONIC_MOVZX: {
                const auto v = read(op[1], op[1].size);
                const bool sign = d.insn.mnemonic != ZYDIS_MNEMONIC_MOVZX;
                if (!v || !write(op[0], masked(sign ? sign_extended(*v, op[1].size) : *v, bits))) return std::nullopt;
                break;
            }
            case ZYDIS_MNEMONIC_LEA: {
                const auto a = address(op[1]);
                if (!a || !write(op[0], masked(*a, bits))) return std::nullopt;
                break;
            }
            case ZYDIS_MNEMONIC_ADD:
            case ZYDIS_MNEMONIC_SUB:
            case ZYDIS_MNEMONIC_CMP:
            case ZYDIS_MNEMONIC_AND:
            case ZYDIS_MNEMONIC_OR:
            case ZYDIS_MNEMONIC_XOR:
            case ZYDIS_MNEMONIC_TEST: {
                const auto a = read(op[0], bits), b = read(op[1], bits);
                if (!a || !b) return std::nullopt;
                const ZydisMnemonic m = d.insn.mnemonic;
                u64 r = 0;
                if (m == ZYDIS_MNEMONIC_ADD) {
                    r = masked(*a + *b, bits);
                    set_flags(r, bits, r < *a, top_bit(~(*a ^ *b) & (*a ^ r), bits));
                } else if (m == ZYDIS_MNEMONIC_SUB || m == ZYDIS_MNEMONIC_CMP) {
                    r = masked(*a - *b, bits);
                    set_flags(r, bits, *a < *b, top_bit((*a ^ *b) & (*a ^ r), bits));
                } else {
                    r = m == ZYDIS_MNEMONIC_OR ? *a | *b : m == ZYDIS_MNEMONIC_XOR ? *a ^ *b : *a & *b;
                    set_flags(r, bits, false, false);
                }
                if (m != ZYDIS_MNEMONIC_CMP && m != ZYDIS_MNEMONIC_TEST && !write(op[0], r)) return std::nullopt;
                break;
            }
            case ZYDIS_MNEMONIC_INC:
            case ZYDIS_MNEMONIC_DEC: {
                const auto a = read(op[0], bits);
                if (!a) return std::nullopt;
                const bool inc = d.insn.mnemonic == ZYDIS_MNEMONIC_INC;
                const u64 r = masked(inc ? *a + 1 : *a - 1, bits);
                const u64 sign = u64{1} << (bits - 1);
                const bool carry = flags_.cf, carry_known = flags_.cf_known;   // inc and dec keep CF
                set_flags(r, bits, carry, inc ? r == sign : *a == sign);
                flags_.cf_known = carry_known;
                if (!write(op[0], r)) return std::nullopt;
                break;
            }
            case ZYDIS_MNEMONIC_SHL:
            case ZYDIS_MNEMONIC_SHR:
            case ZYDIS_MNEMONIC_SAR: {
                const auto a = read(op[0], bits), c = read(op[1], 8);
                if (!a || !c) return std::nullopt;
                const u32 count = static_cast<u32>(*c & (bits == 64 ? 63 : 31));
                const ZydisMnemonic m = d.insn.mnemonic;
                const u64 r = m == ZYDIS_MNEMONIC_SHL ? masked(*a << count, bits)
                            : m == ZYDIS_MNEMONIC_SHR ? *a >> count
                                                      : masked(static_cast<u64>(static_cast<i64>(sign_extended(*a, bits)) >> count), bits);
                flags_ = {};
                if (!write(op[0], r)) return std::nullopt;
                break;
            }
            case ZYDIS_MNEMONIC_IMUL: {
                const u8 n = d.insn.operand_count_visible;
                if (n == 1) {
                    if (!widening_imul(op[0], bits)) return std::nullopt;
                    break;
                }
                if (n != 2 && n != 3) return std::nullopt;
                const auto a = read(op[n - 2], bits), b = read(op[n - 1], bits);
                flags_ = {};
                if (!a || !b || !write(op[0], masked(*a * *b, bits))) return std::nullopt;
                break;
            }
            case ZYDIS_MNEMONIC_CQO:
                reg_[2] = static_cast<i64>(reg_[0]) < 0 ? ~u64{0} : 0;
                break;
            case ZYDIS_MNEMONIC_CDQ:
                reg_[2] = top_bit(reg_[0], 32) ? 0xffffffffull : 0;
                break;
            case ZYDIS_MNEMONIC_CDQE:
                reg_[0] = sign_extended(masked(reg_[0], 32), 32);
                break;
            case ZYDIS_MNEMONIC_NEG: {
                const auto a = read(op[0], bits);
                if (!a) return std::nullopt;
                const u64 r = masked(0 - *a, bits);
                set_flags(r, bits, *a != 0, *a == u64{1} << (bits - 1));
                if (!write(op[0], r)) return std::nullopt;
                break;
            }
            case ZYDIS_MNEMONIC_IDIV: {
                // only the dividend cqo or cdq made: rdx (edx) the sign of rax (eax)
                if (d.insn.operand_count_visible != 1 || (bits != 32 && bits != 64)) return std::nullopt;
                const auto v = read(op[0], bits);
                if (!v) return std::nullopt;
                const i64 divisor = static_cast<i64>(sign_extended(*v, bits));
                const i64 dividend = static_cast<i64>(sign_extended(masked(reg_[0], bits), bits));
                const u64 sign = dividend < 0 ? masked(~u64{0}, bits) : 0;
                const i64 lowest = bits == 64 ? INT64_MIN : INT32_MIN;
                if (masked(reg_[2], bits) != sign || divisor == 0 || (dividend == lowest && divisor == -1)) return std::nullopt;
                flags_ = {};
                reg_[0] = masked(static_cast<u64>(dividend / divisor), bits);
                reg_[2] = masked(static_cast<u64>(dividend % divisor), bits);
                break;
            }
            case ZYDIS_MNEMONIC_MUL:
            case ZYDIS_MNEMONIC_DIV: {
                if (d.insn.operand_count_visible != 1 || bits != 32) return std::nullopt;
                const auto v = read(op[0], 32);
                if (!v) return std::nullopt;
                flags_ = {};
                if (d.insn.mnemonic == ZYDIS_MNEMONIC_MUL) {
                    const u64 product = masked(reg_[0], 32) * *v;
                    reg_[0] = masked(product, 32);
                    reg_[2] = product >> 32;
                } else {
                    const u64 dividend = masked(reg_[2], 32) << 32 | masked(reg_[0], 32);
                    if (*v == 0 || dividend / *v > 0xffffffffull) return std::nullopt;
                    reg_[0] = dividend / *v;
                    reg_[2] = dividend % *v;
                }
                break;
            }
            case ZYDIS_MNEMONIC_CALL: {
                // only the node's own name accessor, which returns the name and clobbers what any callee may
                if (probe_ == nullptr || probe_->accessor.empty()) return std::nullopt;
                const std::span<const std::string_view> callee = body_.call_symbols(d);
                if (std::find(callee.begin(), callee.end(), probe_->accessor) == callee.end()) return std::nullopt;
                for (const ZydisRegister r : {ZYDIS_REGISTER_RCX, ZYDIS_REGISTER_RDX, ZYDIS_REGISTER_R8, ZYDIS_REGISTER_R9,
                                              ZYDIS_REGISTER_R10, ZYDIS_REGISTER_R11}) {
                    reg_[gpr_index(r)] = kClobbered;
                }
                reg_[0] = probe_->name;
                flags_ = {};
                probe_->called = true;
                break;
            }
            case ZYDIS_MNEMONIC_PUSH:
            case ZYDIS_MNEMONIC_POP: {
                if (probe_ == nullptr) return std::nullopt;
                u64& rsp = reg_[gpr_index(ZYDIS_REGISTER_RSP)];
                if (d.insn.mnemonic == ZYDIS_MNEMONIC_PUSH) {
                    const auto v = read(op[0], 64);
                    rsp -= 8;
                    if (!v || !store_stack(rsp, *v, 8)) return std::nullopt;
                } else {
                    const auto v = load_stack(rsp, 8);
                    if (!v || !write(op[0], *v)) return std::nullopt;
                    rsp += 8;
                }
                break;
            }
            case ZYDIS_MNEMONIC_NOP:
                break;
            case ZYDIS_MNEMONIC_JMP:
                jump = body_.branch_target(d);
                if (!jump) return std::nullopt;
                break;
            case ZYDIS_MNEMONIC_RET:
                return reg_[0];
            default: {
                const ZydisInstructionCategory category = d.insn.meta.category;
                const std::optional<bool> taken = condition(d.insn.mnemonic);
                if (!taken) return std::nullopt;
                if (category == ZYDIS_CATEGORY_COND_BR) {
                    if (*taken && !(jump = body_.branch_target(d))) return std::nullopt;
                } else if (category == ZYDIS_CATEGORY_CMOV) {
                    const auto v = read(op[*taken ? 1 : 0], bits);   // a 32-bit cmov clears the high half either way
                    if (!v || !write(op[0], *v)) return std::nullopt;
                } else if (category == ZYDIS_CATEGORY_SETCC) {
                    if (!write(op[0], *taken ? 1 : 0)) return std::nullopt;
                } else {
                    return std::nullopt;
                }
            }
            }
            if (jump) {
                const auto to = at_rva.find(*jump);
                if (to == at_rva.end()) return std::nullopt;
                k = to->second;
            } else {
                ++k;
            }
        }
        return std::nullopt;
    }

private:
    static constexpr u64 kThread = 0x10000, kGraph = 0x20000, kData = 0x1000000;
    static constexpr u64 kStartTimeDisp = 0x30;   // EXECUTION_THREAD::starttime
    static constexpr u64 kCallDataDisp = 0xC8;    // EXECUTION_THREAD::functioncalldata
    static constexpr u64 kCallData = 0x30000, kCallDataSize = 0x100;
    static constexpr u64 kStackTop = 0x40000000, kStackBelow = 0x2000, kStackAbove = 0x28;   // above: the home slots
    static constexpr u64 kImage = 0x100000000ull;
    static constexpr u64 kClobbered = 0xc10bbe7edc10bbe7ull;

    struct Flags {
        bool zf{}, sf{}, cf{}, of{};
        bool known{}, cf_known{};
    };

    void set_flags(u64 r, u16 bits, bool cf, bool of) { flags_ = {r == 0, top_bit(r, bits), cf, of, true, true}; }

    std::optional<bool> condition(ZydisMnemonic m) const {
        const std::optional<Cond> c = cond_of(m);
        if (!c || !flags_.known) return std::nullopt;
        const bool lt = flags_.sf != flags_.of;
        switch (*c) {
        case Cond::Z: return flags_.zf;
        case Cond::NZ: return !flags_.zf;
        case Cond::S: return flags_.sf;
        case Cond::NS: return !flags_.sf;
        case Cond::L: return lt;
        case Cond::NL: return !lt;
        case Cond::LE: return flags_.zf || lt;
        case Cond::NLE: return !flags_.zf && !lt;
        default: break;
        }
        if (!flags_.cf_known) return std::nullopt;
        switch (*c) {
        case Cond::B: return flags_.cf;
        case Cond::NB: return !flags_.cf;
        case Cond::BE: return flags_.cf || flags_.zf;
        default: return !flags_.cf && !flags_.zf;
        }
    }

    static bool high_byte(ZydisRegister r) {
        return r == ZYDIS_REGISTER_AH || r == ZYDIS_REGISTER_CH || r == ZYDIS_REGISTER_DH || r == ZYDIS_REGISTER_BH;
    }

    std::optional<u64> address(const ZydisDecodedOperand& op) const {
        if (op.type != ZYDIS_OPERAND_TYPE_MEMORY || op.mem.segment == ZYDIS_REGISTER_FS || op.mem.segment == ZYDIS_REGISTER_GS) return std::nullopt;
        const auto value = [&](ZydisRegister r) -> std::optional<u64> {
            if (r == ZYDIS_REGISTER_NONE) return 0;
            if (r == ZYDIS_REGISTER_RIP && probe_ != nullptr && at_ != nullptr) return kImage + body_.rva_of(*at_) + at_->insn.length;
            const int i = gpr_index(r);
            if (i < 0 || ZydisRegisterGetWidth(ZYDIS_MACHINE_MODE_LONG_64, r) != 64) return std::nullopt;
            return reg_[i];
        };
        const std::optional<u64> base = value(op.mem.base), index = value(op.mem.index);
        if (!base || !index) return std::nullopt;
        const u64 scale = op.mem.index == ZYDIS_REGISTER_NONE ? 0 : op.mem.scale;
        return *base + *index * scale + static_cast<u64>(op.mem.disp.value);
    }

    std::optional<u64> read(const ZydisDecodedOperand& op, u16 bits) const {
        if (op.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) return masked(op.imm.value.u, bits);
        if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            const int i = gpr_index(op.reg.value);
            if (i < 0 || high_byte(op.reg.value)) return std::nullopt;
            return masked(reg_[i], op.size);
        }
        if (op.type != ZYDIS_OPERAND_TYPE_MEMORY || op.mem.type != ZYDIS_MEMOP_TYPE_MEM) return std::nullopt;
        const auto a = address(op);
        if (!a) return std::nullopt;
        const u16 bytes = op.size / 8;
        if (bytes == 8 && *a == kThread) return kGraph;
        if (starttime_ && (bytes == 8 || bytes == 4) && *a == kThread + kStartTimeDisp) return masked(*starttime_, op.size);
        if (bytes == 8 && *a == kGraph + kGraphDataDisp) return kData;
        if (probe_ != nullptr && !in_data(*a, bytes)) {
            const std::optional<u64> v = probe_read(*a, bytes);
            return v ? std::optional<u64>{masked(*v, op.size)} : std::nullopt;
        }
        if (!in_data(*a, bytes)) return std::nullopt;
        u64 v = 0;
        std::memcpy(&v, data_.data() + (*a - kData), bytes);
        return v;
    }

    bool write(const ZydisDecodedOperand& op, u64 v) {
        if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            const int i = gpr_index(op.reg.value);
            if (i < 0 || high_byte(op.reg.value)) return false;
            if (op.size >= 32) {
                reg_[i] = op.size == 64 ? v : masked(v, 32);
            } else {
                const u64 keep = ~masked(~u64{0}, op.size);
                reg_[i] = (reg_[i] & keep) | masked(v, op.size);
            }
            return true;
        }
        if (op.type != ZYDIS_OPERAND_TYPE_MEMORY || op.mem.type != ZYDIS_MEMOP_TYPE_MEM) return false;
        const auto a = address(op);
        const u16 bytes = op.size / 8;
        if (!a) return false;
        if (!in_data(*a, bytes)) return probe_ != nullptr && store_stack(*a, v, bytes);
        std::memcpy(data_.data() + (*a - kData), &v, bytes);
        return true;
    }

    bool in_data(u64 a, u16 bytes) const {
        return bytes > 0 && bytes <= data_.size() && a >= kData && a - kData <= data_.size() - bytes;
    }

    // a set-by-name run's other memory; the parameter block holds the name in one 8-byte word only
    std::optional<u64> probe_read(u64 a, u16 bytes) const {
        if (bytes == 1 && a == kThread + static_cast<u64>(kNeedsDelayInitDisp)) return probe_->delayinit ? 1 : 0;
        if (bytes == 8 && a == kThread + kCallDataDisp) return kCallData;
        if (a >= kCallData && a < kCallData + kCallDataSize) {
            const auto offset = static_cast<i64>(a - kCallData);
            if (bytes != 8 || (probe_->param_offset && *probe_->param_offset != offset)) return std::nullopt;
            probe_->param_offset = offset;
            return probe_->name;
        }
        if (in_stack(a, bytes)) return load_stack(a, bytes);
        if (bytes > 0 && bytes <= 8 && a >= kImage && a - kImage < 0x100000000ull) {
            const std::optional<std::span<const u8>> image = body_.index.module.bytes_at_rva(static_cast<u32>(a - kImage));
            if (!image || image->size() < bytes) return std::nullopt;
            u64 v = 0;
            std::memcpy(&v, image->data(), bytes);
            return v;
        }
        return std::nullopt;
    }

    static bool in_stack(u64 a, u16 bytes) {
        return bytes > 0 && bytes <= 8 && a >= kStackTop - kStackBelow && a + bytes <= kStackTop + kStackAbove;
    }

    std::optional<u64> load_stack(u64 a, u16 bytes) const {
        if (!in_stack(a, bytes)) return std::nullopt;
        u64 v = 0;
        std::memcpy(&v, stack_.data() + (a - (kStackTop - kStackBelow)), bytes);
        return v;
    }

    bool store_stack(u64 a, u64 v, u16 bytes) {
        if (!in_stack(a, bytes)) return false;
        std::memcpy(stack_.data() + (a - (kStackTop - kStackBelow)), &v, bytes);
        return true;
    }

    // one-operand imul: rdx:rax (edx:eax) = rax (eax) times the operand, both signed
    bool widening_imul(const ZydisDecodedOperand& src, u16 bits) {
        const auto v = read(src, bits);
        if (!v || (bits != 32 && bits != 64)) return false;
        flags_ = {};
        if (bits == 32) {
            const i64 product = static_cast<i64>(static_cast<i32>(*v)) * static_cast<i32>(reg_[0]);
            reg_[0] = masked(static_cast<u64>(product), 32);
            reg_[2] = masked(static_cast<u64>(product) >> 32, 32);
            return true;
        }
        const u64 a = reg_[0], b = *v;
        const u64 a_lo = a & 0xffffffffull, a_hi = a >> 32, b_lo = b & 0xffffffffull, b_hi = b >> 32;
        const u64 lo_lo = a_lo * b_lo, hi_lo = a_hi * b_lo, lo_hi = a_lo * b_hi;
        const u64 middle = (lo_lo >> 32) + (hi_lo & 0xffffffffull) + (lo_hi & 0xffffffffull);
        u64 high = a_hi * b_hi + (hi_lo >> 32) + (lo_hi >> 32) + (middle >> 32);
        if (static_cast<i64>(a) < 0) high -= b;
        if (static_cast<i64>(b) < 0) high -= a;
        reg_[0] = a * b;
        reg_[2] = high;
        return true;
    }

    const BodyCtx&       body_;
    std::vector<u8>&     data_;
    std::optional<u64>   starttime_;
    std::array<u64, 16>  reg_{};
    Flags                flags_{};
    NameProbe*           probe_ = nullptr;
    const Decoded*       at_ = nullptr;
    std::array<u8, kStackBelow + kStackAbove> stack_{};
};

// The form a shuffle body runs as, from runs on chosen states: false without the reshuffle, true with
// it, nullopt when it runs as neither. Each run starts from data filled with a byte pattern, so a body
// that writes anything but the node's three members, or reads another member into them, is seen.
std::optional<bool> shuffle_form(const BodyCtx& body, const DataVariable& idx, const DataVariable& rng,
                                 const DataVariable& arr, u32 count) {
    i64 end = arr.off + 4 * i64{count};
    for (const DataVariable& v : body.index.data_edges.data_variables) end = std::max(end, v.off + std::max<i64>(v.size, 8));
    std::vector<u8> pattern(static_cast<std::size_t>(end) + 64);
    for (std::size_t i = 0; i < pattern.size(); ++i) pattern[i] = static_cast<u8>(i * 37 + 11);
    const auto placed = [&](const ShuffleState& s) {
        std::vector<u8> data = pattern;
        const auto put = [&](i64 off, u32 v) { std::memcpy(data.data() + off, &v, 4); };
        put(idx.off, static_cast<u32>(s.idx));
        put(rng.off, s.rng);
        for (u32 i = 0; i < count; ++i) put(arr.off + 4 * i64{i}, static_cast<u32>(s.out[i]));
        return data;
    };
    const i32 n = static_cast<i32>(count);
    const std::pair<i32, u32> starts[] = {{n, 0x12345678u}, {n + 3, 0x9e3779b9u}, {0x7fffffff, 1u}, {0, 0x0badf00du}, {n - 1, 0x00c0ffeeu}};
    bool plain = true, reshuffling = count >= 2;
    for (const auto& [start, state] : starts) {
        ShuffleState s{start, state, {}};
        for (i32 i = 0; i < n; ++i) s.out.push_back(100 + 7 * i);
        std::vector<u8> data = placed(s);
        const std::optional<u64> exit = BodyRun(body, data).run();
        if (!exit) return std::nullopt;
        for (const bool reshuffle : {false, true}) {
            bool& alive = reshuffle ? reshuffling : plain;
            if (!alive) continue;
            ShuffleState model = s;
            const i32 want = step_shuffle(model, reshuffle);
            alive = *exit == static_cast<u64>(static_cast<i64>(want)) && data == placed(model);
        }
    }
    if (plain == reshuffling) return std::nullopt;
    return reshuffling;
}

}  // namespace

// With one output there is nothing to deal: the compiler drops the members and only save_graph still lists the node.
bool single_exit_shuffle(const BodyCtx& body) {
    return !body.node_class && body.fn.starts_with("execute_node_") && stub_pin(body) == u64{0} && body.index.saves(body.node_id) &&
           !lift_kind_off("shuffle_single_exit");
}

bool recognize_shuffle(const BodyCtx& body, FlowNodeRow& out) {
    if (single_exit_shuffle(body)) {
        out.fields.emplace("shuffle_count", FactValue::bits(1));
        out.fields.emplace("reshuffle", "false");
        return true;
    }
    constexpr std::string_view prefix = "execute_node_";
    if (body.node_class || !body.fn.starts_with(prefix)) return false;
    const std::string id(body.fn.substr(prefix.size()));
    const std::vector<DataVariable>& vars = body.index.data_edges.data_variables;
    const auto member = [&](std::string_view kind) -> const DataVariable* {
        const std::string name = "shuffle_" + std::string(kind) + "_" + id;
        const auto it = std::find_if(vars.begin(), vars.end(), [&](const DataVariable& v) { return v.name == name; });
        return it == vars.end() || it->off < 0 ? nullptr : &*it;
    };
    const DataVariable* idx = member("idx");
    const DataVariable* rng = member("rng");
    const DataVariable* arr = member("out");
    if (!idx || !rng || !arr) return false;
    std::optional<u32> count;
    // The bound is compared in memory (stock) or in the register idx was just loaded into (our own build).
    for (const ChainAccess& a : body.chain_accesses()) {
        if (a.base != ChainBase::Data || a.disp != idx->off || a.store) continue;
        const Decoded* cmp = &body.code[a.at];
        if (cmp->insn.mnemonic == ZYDIS_MNEMONIC_MOV && is_reg(cmp->ops[0]) && a.at + 1 < body.code.size()) {
            const Decoded& next = body.code[a.at + 1];
            if (next.insn.mnemonic != ZYDIS_MNEMONIC_CMP || !is_reg(next.ops[0]) || next.ops[0].reg.value != cmp->ops[0].reg.value) continue;
            cmp = &next;
        } else if (cmp->insn.mnemonic != ZYDIS_MNEMONIC_CMP) {
            continue;
        }
        if (count || !is_imm(cmp->ops[1]) || cmp->ops[1].imm.value.s < 1 || cmp->ops[1].imm.value.s > 4096) return false;
        count = static_cast<u32>(cmp->ops[1].imm.value.u);
    }
    if (!count) return false;
    const std::optional<bool> reshuffle = shuffle_form(body, *idx, *rng, *arr, *count);
    if (!reshuffle) return false;
    out.fields.emplace("shuffle_count", FactValue::bits(*count));
    out.fields.emplace("reshuffle", *reshuffle ? "true" : "false");
    return true;
}

std::optional<u64> random_branch_count(const BodyCtx& body) {
    constexpr i64 kMaxExits = 4096;
    std::vector<u8> no_data;
    const auto exit_at = [&](i64 start) { return BodyRun(body, no_data, static_cast<u64>(start)).run(); };
    i64 count = 0;
    for (i64 start = 1; start <= kMaxExits && count == 0; ++start) {
        const std::optional<u64> exit = exit_at(start);
        if (!exit) return std::nullopt;
        if (*exit == 0) {
            count = start;
        } else if (*exit != static_cast<u64>(start)) {
            return std::nullopt;
        }
    }
    if (count == 0) return std::nullopt;
    // signed i64 `%`: a negative start time draws a negative pin, as stock's does
    const i64 probes[] = {0, -1, -count, -count - 1, 8 * count - 1, 0xffffffffll, 0x100000000ll, 0x123456789abcll,
                          -0x0fedcba987654ll, INT64_MAX, INT64_MIN, INT64_MIN + 1};
    for (const i64 start : probes) {
        const std::optional<u64> exit = exit_at(start);
        if (!exit || *exit != static_cast<u64>(start % count)) return std::nullopt;
    }
    return static_cast<u64>(count);
}

// Stock's Set Variable whose variable its symbol `name` input picks, inside a function (961fcc53's four
// Set Flag nodes, keyed on a parameter or on a list item). The compiler expands it over every variable of
// the kind: `name = <accessor>; if (needsdelayinit) return -1; switch (name) { case <var's name>: var = K;
// return 0; ... } return 0;`, keys in whatever compare tree MSVC builds. So the body is run, not matched:
// once per variable named by its hash, on names around every key and immediate, and once delayed, from two
// complementary fills. It is claimed only when each variable of one kind is stored K by its own name alone,
// nothing else is ever stored, every other name stores nothing, and the delayed run returns -1 untouched.
namespace {

struct SetByName {
    u64                count = 0;   // the variables of the kind, every one a case
    u8                 size = 0;
    u64                bits = 0;    // K
    std::optional<i64> param_offset;   // the name read inline from the function's parameter block
};

// The name hash a data variable `variable_<kind>_<16 hex>` is keyed by, and its kind.
std::optional<std::pair<u64, std::string_view>> variable_key(std::string_view name) {
    constexpr std::string_view prefix = "variable_";
    const std::size_t us = name.rfind('_');
    if (!name.starts_with(prefix) || us == std::string_view::npos || us <= prefix.size() || name.size() - us - 1 != 16) return std::nullopt;
    u64 key = 0;
    for (const char c : name.substr(us + 1)) {
        const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (digit < 0) return std::nullopt;
        key = key << 4 | static_cast<u64>(digit);
    }
    return std::pair{key, name.substr(prefix.size(), us - prefix.size())};
}

std::optional<SetByName> set_by_name(const BodyCtx& body) {
    std::set<std::string_view> written;
    for (const VariableWriteRow* w : body.variable_writes()) written.insert(w->var);
    if (written.size() < 2) return std::nullopt;
    const std::string accessor = "expression_" + std::string(body.fn.substr(13)) + "_name";
    for (const Decoded& d : body.code) {
        if (d.insn.mnemonic != ZYDIS_MNEMONIC_CALL) continue;
        const std::span<const std::string_view> callee = body.call_symbols(d);
        if (std::find(callee.begin(), callee.end(), accessor) == callee.end()) return std::nullopt;
    }

    struct Candidate {
        const DataVariable* var;
        u64                 key;
        std::string_view    kind;
    };
    std::vector<Candidate> candidates;
    i64 end = 0;
    for (const DataVariable& v : body.index.data_edges.data_variables) {
        end = std::max(end, v.off + std::max<i64>(v.size, 8));
        if (const auto key = variable_key(v.name)) candidates.push_back({&v, key->first, key->second});
    }
    std::array<std::vector<u8>, 2> fills;
    fills[0].resize(static_cast<std::size_t>(end) + 64);
    for (std::size_t i = 0; i < fills[0].size(); ++i) fills[0][i] = static_cast<u8>(i * 37 + 11);
    fills[1] = fills[0];
    for (u8& b : fills[1]) b = static_cast<u8>(~b);

    std::optional<NameProbe> source;   // the first run's reading of the name, which every run must repeat
    std::array<std::vector<u8>, 2> after;
    const auto run = [&](u64 name, bool delayinit) {
        for (std::size_t f = 0; f < 2; ++f) {
            after[f] = fills[f];
            NameProbe probe{name, delayinit, accessor, std::nullopt, false};
            const std::optional<u64> exit = BodyRun(body, after[f], probe).run();
            if (!exit || *exit != (delayinit ? ~u64{0} : 0) || (!probe.called && !probe.param_offset)) return false;
            if (!source) source = probe;
            if (probe.called != source->called || probe.param_offset != source->param_offset) return false;
        }
        return true;
    };
    struct Store {
        const DataVariable* var = nullptr;   // null: the run stored nothing
        u64                 bits = 0;
    };
    // the one whole variable a run stored, holding the same bits from either fill
    const auto stored = [&]() -> std::optional<Store> {
        Store s;
        for (std::size_t i = 0; i < fills[0].size(); ++i) {
            if (after[0][i] == fills[0][i] && after[1][i] == fills[1][i]) continue;
            const std::optional<PlacedVariable> placed = body.index.data_variable_at(static_cast<i64>(i));
            if (!placed || (s.var != nullptr && s.var != placed->var)) return std::nullopt;
            s.var = placed->var;
        }
        if (s.var == nullptr) return s;
        const auto at = static_cast<std::size_t>(s.var->off);
        if (s.var->size < 1 || s.var->size > 8 || std::memcmp(after[0].data() + at, after[1].data() + at, static_cast<std::size_t>(s.var->size)) != 0)
            return std::nullopt;
        std::memcpy(&s.bits, after[0].data() + at, static_cast<std::size_t>(s.var->size));
        return s;
    };

    SetByName out;
    std::string_view kind;
    std::set<u64> keys;
    for (const Candidate& c : candidates) {
        if (!run(c.key, false)) return std::nullopt;
        const std::optional<Store> s = stored();
        if (!s || (s->var != nullptr && s->var != c.var)) return std::nullopt;
        if (s->var == nullptr) continue;
        if (keys.empty()) {
            kind = c.kind;
            out.size = static_cast<u8>(c.var->size);
            out.bits = s->bits;
        } else if (c.kind != kind || c.var->size != out.size || s->bits != out.bits) {
            return std::nullopt;
        }
        keys.insert(c.key);
    }
    if (keys.size() < 2) return std::nullopt;
    for (const Candidate& c : candidates) {
        if (c.kind == kind && !keys.count(c.key)) return std::nullopt;
    }
    // a compare tree's answer only changes at a constant it compares with
    std::set<u64> others = {0, ~u64{0}};
    for (const u64 k : keys) {
        for (const u64 edge : {k - 1, k + 1, k ^ (u64{1} << 63), k ^ (u64{1} << 32), k ^ 1}) others.insert(edge);
    }
    for (const Decoded& d : body.code) {
        for (u8 i = 0; i < d.insn.operand_count_visible; ++i) {
            if (d.ops[i].type != ZYDIS_OPERAND_TYPE_IMMEDIATE) continue;
            const u64 v = d.ops[i].imm.value.u;
            for (const u64 edge : {v - 1, v, v + 1}) others.insert(edge);
        }
    }
    for (const u64 name : others) {
        if (keys.count(name)) continue;
        if (!run(name, false)) return std::nullopt;
        const std::optional<Store> s = stored();
        if (!s || s->var != nullptr) return std::nullopt;
    }
    if (!run(*keys.begin(), true)) return std::nullopt;
    if (const std::optional<Store> s = stored(); !s || s->var != nullptr) return std::nullopt;
    out.count = keys.size();
    out.param_offset = source->param_offset;
    return out;
}

}  // namespace

bool recognize_set_by_name(const BodyCtx& body, FlowNodeRow& out) {
    const std::optional<SetByName> s = set_by_name(body);
    if (!s) return false;
    out.fields.emplace("byname_count", FactValue::bits(s->count));
    out.fields.emplace("byname_size", FactValue::bits(u64{s->size}));
    out.fields.emplace("byname_value", FactValue::bits(s->bits));
    if (s->param_offset) out.fields.emplace("name_param", FactValue::bits(static_cast<u64>(*s->param_offset)));
    out.fields.emplace("delayinit", "true");
    return true;
}

}  // namespace echo::script::flow
