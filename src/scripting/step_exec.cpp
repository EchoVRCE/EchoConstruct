#include "step_exec.hpp"

#include <echo/scripting/lift_switches.hpp>

#include <algorithm>
#include <array>
#include <map>
#include <set>
#include <utility>

namespace echo::script::flow {
namespace {

using Kind = StepByte::Kind;
using Bytes = std::vector<StepByte>;

constexpr i64 kCallDataDisp = 0xc8;      // thread->functioncalldata
constexpr i64 kSourceActorDisp = 0x50;   // thread->sourceactor
constexpr i64 kArgumentArea = 64;        // the largest value a callee leaves through its first argument: a text
constexpr std::size_t kMaxPaths = 256;
constexpr std::size_t kMaxInstructions = 20000;

StepByte constant_byte(u64 v) { return {Kind::Constant, StepBase::None, StepBase::None, 0, static_cast<i64>(v & 0xff)}; }

Bytes constant(u64 v, std::size_t width) {
    Bytes out;
    for (std::size_t k = 0; k < width; ++k) out.push_back(constant_byte(k < 8 ? v >> (8 * k) : 0));
    return out;
}

Bytes numbered(Kind kind, std::size_t width, StepBase base = StepBase::None, i64 at = 0, StepBase other = StepBase::None) {
    Bytes out;
    for (std::size_t k = 0; k < width; ++k) out.push_back({kind, base, other, static_cast<u8>(k), at});
    return out;
}

Bytes computed(std::size_t width) { return Bytes(width, StepByte{Kind::Computed}); }

std::optional<u64> constant_of(const Bytes& b) {
    u64 v = 0;
    for (std::size_t k = 0; k < b.size(); ++k) {
        if (b[k].kind != Kind::Constant) return std::nullopt;
        if (k < 8) v |= static_cast<u64>(b[k].at) << (8 * k);
        else if (b[k].at != 0) return std::nullopt;
    }
    return v;
}

// `b` is one whole address or distance, not pieces of several.
bool is_whole(const Bytes& b, Kind kind) {
    return b.size() == 8 && b[0].kind == kind && b == numbered(kind, 8, b[0].base, b[0].at, b[0].other);
}

i64 signed_value(u64 v, std::size_t width) {
    const int shift = static_cast<int>(64 - 8 * width);
    return shift <= 0 ? static_cast<i64>(v) : static_cast<i64>(v << shift) >> shift;
}

struct Flags {
    enum class State : u8 { Undecided, Known, DelayInit } state = State::Undecided;   // DelayInit: zero while no delayed init is asked for
    bool zero = false, carry = false, sign = false, overflow = false;
};

using Stored = std::map<std::pair<StepBase, i64>, StepByte>;

struct Machine {
    std::array<Bytes, 16>   gpr;
    std::array<Bytes, 16>   xmm;
    std::map<i64, StepByte> frame;
    Stored                  stored;
    Flags                   flags;
    std::optional<bool>     delayinit;   // what this path took it to be
    std::size_t             at = 0;
};

struct Path {
    std::optional<bool> delayinit;
    Stored              stored;
    std::optional<u64>  result;
};

struct Callee {
    u32  clobbers = 0;       // the volatile general registers it may change: MSVC keeps a value in one a function it compiled alongside leaves alone
    bool contained = true;   // stores only to its frame and through its first argument
    bool through_first = true;   // ... and may store through its first argument: Sin, of a number, never does
};

struct Place {
    StepBase base = StepBase::None;   // None: an address the reader cannot name
    i64      at = 0;
};

bool writes(const ZydisDecodedOperand& op) { return (op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0; }
int  xmm_index(ZydisRegister r) { return r >= ZYDIS_REGISTER_XMM0 && r <= ZYDIS_REGISTER_XMM15 ? r - ZYDIS_REGISTER_XMM0 : -1; }
bool is_high_byte(ZydisRegister r) { return r >= ZYDIS_REGISTER_AH && r <= ZYDIS_REGISTER_BH; }

class StepRun {
public:
    StepRun(const BodyCtx& body, std::string& why) : body_(body), why_(why) {}

    std::optional<StepEffects> run() {
        for (std::size_t k = 0; k < body_.code.size(); ++k) index_of_[body_.rva_of(body_.code[k])] = k;
        Machine start;
        start.gpr.fill(Bytes(8));
        start.xmm.fill(Bytes(16));
        start.gpr[gpr_index(BodyCtx::thread_reg)] = numbered(Kind::Pointer, 8, StepBase::Thread);
        start.gpr[gpr_index(ZYDIS_REGISTER_RSP)] = numbered(Kind::Pointer, 8, StepBase::Frame);
        pending_.push_back(std::move(start));
        while (!pending_.empty()) {
            Machine m = std::move(pending_.back());
            pending_.pop_back();
            if (!follow(std::move(m))) return std::nullopt;
            if (paths_.size() + pending_.size() > kMaxPaths) {
                stop("it takes more than " + std::to_string(kMaxPaths) + " ways through");
                return std::nullopt;
            }
        }
        return merge();
    }

private:
    bool stop(std::string why) {
        why_ = std::move(why);
        return false;
    }

    // Runs one path to its return; a branch no value decides leaves the other way in `pending_`.
    bool follow(Machine m) {
        for (;;) {
            if (++executed_ > kMaxInstructions) return stop("it loops until a value the script computes says otherwise");
            if (m.at >= body_.code.size()) return stop("it runs past its own end");
            const Decoded& d = body_.code[m.at++];
            const ZydisMnemonic op = d.insn.mnemonic;
            if (op == ZYDIS_MNEMONIC_RET) {
                const Bytes result(m.gpr[0].begin(), m.gpr[0].begin() + 4);
                paths_.push_back({m.delayinit, std::move(m.stored), constant_of(result)});
                return true;
            }
            if (op == ZYDIS_MNEMONIC_CALL) {
                if (!call(m, d)) return false;
                continue;
            }
            if (op != ZYDIS_MNEMONIC_JMP && d.insn.meta.category != ZYDIS_CATEGORY_COND_BR) {
                if (!step(m, d)) return false;
                continue;
            }
            const std::optional<u32> target = body_.branch_target(d);
            const auto to = target ? index_of_.find(*target) : index_of_.end();
            if (to == index_of_.end()) return stop("it continues in another function");
            if (op == ZYDIS_MNEMONIC_JMP) {
                m.at = to->second;
                continue;
            }
            if (m.flags.state == Flags::State::DelayInit && !m.delayinit) {
                if (op != ZYDIS_MNEMONIC_JZ && op != ZYDIS_MNEMONIC_JNZ) return stop("it tests the delayed-init flag in a way the reader does not know");
                Machine held = m;
                held.delayinit = true;
                m.delayinit = false;
                (op == ZYDIS_MNEMONIC_JZ ? m : held).at = to->second;
                pending_.push_back(std::move(held));
                continue;
            }
            const std::optional<bool> taken = condition(m, op);
            if (!taken) {
                pending_.push_back(m);
                pending_.back().at = to->second;
            } else if (*taken) {
                m.at = to->second;
            }
        }
    }

    static std::optional<bool> condition(const Machine& m, ZydisMnemonic op) {
        Flags f = m.flags;
        if (f.state == Flags::State::DelayInit && m.delayinit) f = {Flags::State::Known, !*m.delayinit};
        if (f.state != Flags::State::Known) return std::nullopt;
        switch (op) {
            case ZYDIS_MNEMONIC_JZ: return f.zero;
            case ZYDIS_MNEMONIC_JNZ: return !f.zero;
            case ZYDIS_MNEMONIC_JB: return f.carry;
            case ZYDIS_MNEMONIC_JNB: return !f.carry;
            case ZYDIS_MNEMONIC_JBE: return f.carry || f.zero;
            case ZYDIS_MNEMONIC_JNBE: return !f.carry && !f.zero;
            case ZYDIS_MNEMONIC_JL: return f.sign != f.overflow;
            case ZYDIS_MNEMONIC_JNL: return f.sign == f.overflow;
            case ZYDIS_MNEMONIC_JLE: return f.zero || f.sign != f.overflow;
            case ZYDIS_MNEMONIC_JNLE: return !f.zero && f.sign == f.overflow;
            default: return std::nullopt;
        }
    }

    Place place(const Machine& m, const Decoded& d, const ZydisDecodedOperand& op) const {
        if (op.mem.segment == ZYDIS_REGISTER_GS || op.mem.segment == ZYDIS_REGISTER_FS) return {};
        if (op.mem.base == ZYDIS_REGISTER_RIP)
            return {StepBase::Image, static_cast<i64>(body_.rva_of(d)) + d.insn.length + op.mem.disp.value};
        StepBase base = StepBase::None, from = StepBase::None, to = StepBase::None;   // base: an address; from, to: a distance
        i64 at = op.mem.disp.value;
        for (const auto& [reg, scale] : {std::pair{op.mem.base, i64{1}}, std::pair{op.mem.index, i64{op.mem.scale}}}) {
            if (reg == ZYDIS_REGISTER_NONE) continue;
            const Bytes& v = m.gpr[gpr_index(reg)];
            if (const auto c = constant_of(v)) {
                at += static_cast<i64>(*c) * scale;
            } else if (is_whole(v, Kind::Pointer) && scale == 1 && base == StepBase::None) {
                base = v[0].base;
                at += v[0].at;
            } else if (is_whole(v, Kind::Distance) && scale == 1 && from == StepBase::None) {
                from = v[0].other;
                to = v[0].base;
                at += v[0].at;
            } else {
                return {};
            }
        }
        if (from == StepBase::None) return {base, at};
        return from == base ? Place{to, at} : Place{};
    }

    Bytes load(const Machine& m, const Place& p, std::size_t width) const {
        if (p.base == StepBase::None) return computed(width);
        Bytes out;
        if (p.base == StepBase::Image) {
            const auto bytes = body_.index.module.bytes_at_rva(static_cast<u32>(p.at));
            if (!bytes || bytes->size() < width) return computed(width);
            for (std::size_t k = 0; k < width; ++k) out.push_back(constant_byte((*bytes)[k]));
            return out;
        }
        if (width == 8 && p.base == StepBase::Thread && p.at == 0) return numbered(Kind::Pointer, 8, StepBase::Graph);
        if (width == 8 && p.base == StepBase::Thread && p.at == kCallDataDisp) return numbered(Kind::Pointer, 8, StepBase::CallData);
        if (width == 8 && p.base == StepBase::Graph && p.at == kGraphDataDisp) return numbered(Kind::Pointer, 8, StepBase::Data);
        for (i64 at = p.at; at < p.at + static_cast<i64>(width); ++at) {
            if (p.base == StepBase::Frame) {
                const auto it = m.frame.find(at);
                out.push_back(it == m.frame.end() ? StepByte{} : it->second);
            } else {
                const auto it = m.stored.find({p.base, at});
                out.push_back(it == m.stored.end() ? StepByte{Kind::Loaded, p.base, StepBase::None, 0, at} : it->second);
            }
        }
        return out;
    }

    bool store(Machine& m, const Place& p, const Bytes& value) {
        switch (p.base) {
            case StepBase::Frame:
                for (std::size_t k = 0; k < value.size(); ++k) m.frame[p.at + static_cast<i64>(k)] = value[k];
                return true;
            case StepBase::Data: case StepBase::CallData: break;
            case StepBase::Thread: return stop("it changes its thread at +" + std::to_string(p.at));
            case StepBase::Graph: return stop("it changes the graph at +" + std::to_string(p.at));
            default: return stop("it stores through an address the reader cannot name");
        }
        for (std::size_t k = 0; k < value.size(); ++k) {
            if (value[k].kind == Kind::Unknown) return stop("it stores a value nothing in the step sets");
            if (value[k].kind == Kind::Pointer || value[k].kind == Kind::Distance) return stop("it stores an address");
            m.stored[{p.base, p.at + static_cast<i64>(k)}] = value[k];
        }
        return true;
    }

    Bytes read(const Machine& m, const Decoded& d, const ZydisDecodedOperand& op, std::size_t width) const {
        if (is_imm(op)) return constant(op.imm.is_signed ? static_cast<u64>(op.imm.value.s) : op.imm.value.u, width);
        Bytes v;
        if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            v = load(m, place(m, d, op), std::min<std::size_t>(op.size / 8u, width));
        } else {
            const int x = is_reg(op) ? xmm_index(op.reg.value) : -1, g = is_reg(op) ? gpr_index(op.reg.value) : -1;
            if (x < 0 && (g < 0 || is_high_byte(op.reg.value))) return computed(width);
            v = x >= 0 ? m.xmm[x] : m.gpr[g];
        }
        v.resize(width, constant_byte(0));
        return v;
    }

    bool write(Machine& m, const Decoded& d, const ZydisDecodedOperand& op, const Bytes& value) {
        if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) return store(m, place(m, d, op), value);
        const int x = is_reg(op) ? xmm_index(op.reg.value) : -1, g = is_reg(op) ? gpr_index(op.reg.value) : -1;
        if (x >= 0) {
            std::copy(value.begin(), value.end(), m.xmm[x].begin());
        } else if (g < 0) {
            return stop("it writes a register the reader does not follow");
        } else if (is_high_byte(op.reg.value)) {
            m.gpr[g][1] = StepByte{Kind::Computed};
        } else {
            std::copy(value.begin(), value.end(), m.gpr[g].begin());
            if (value.size() == 4) std::fill(m.gpr[g].begin() + 4, m.gpr[g].end(), constant_byte(0));   // a 32-bit write clears the upper half
        }
        return true;
    }

    static void set_flags(Machine& m, u64 a, u64 b, std::size_t width, bool subtract) {
        const u16 bits = static_cast<u16>(8 * width);
        a = masked(a, bits);
        b = masked(b, bits);
        const u64 r = masked(subtract ? a - b : a + b, bits);
        const u64 top = u64{1} << (bits - 1);
        const u64 overflow = (subtract ? a ^ b : ~(a ^ b)) & (a ^ r) & top;
        m.flags = {Flags::State::Known, r == 0, subtract ? a < b : r < a, (r & top) != 0, overflow != 0};
    }

    static void compare(Machine& m, const Bytes& a, const Bytes& b) {
        const auto x = constant_of(a), y = constant_of(b);
        m.flags = {};
        if (x && y) {
            set_flags(m, *x, *y, a.size(), true);
        } else if (a.size() == 1 && a[0] == StepByte{Kind::Loaded, StepBase::Thread, StepBase::None, 0, kNeedsDelayInitDisp} && y && *y == 0) {
            m.flags.state = Flags::State::DelayInit;
        } else if (is_whole(a, Kind::Pointer) && is_whole(b, Kind::Pointer) && a[0].base == b[0].base) {
            set_flags(m, static_cast<u64>(a[0].at), static_cast<u64>(b[0].at), 8, true);
        }
    }

    // Two addresses in different blocks are never equal; which is greater nobody knows.
    static bool never_equal(const Bytes& a, const Bytes& b) {
        return is_whole(a, Kind::Pointer) && is_whole(b, Kind::Pointer) && a[0].base != b[0].base;
    }

    // Adds or subtracts, keeping addresses and the distance between two of them apart from plain numbers.
    static Bytes sum(const Bytes& a, const Bytes& b, bool subtract) {
        const auto x = constant_of(a), y = constant_of(b);
        if (x && y) return constant(subtract ? *x - *y : *x + *y, a.size());
        for (const Kind kind : {Kind::Pointer, Kind::Distance}) {
            if (is_whole(a, kind) && y) {
                const i64 by = signed_value(*y, b.size());
                return numbered(kind, 8, a[0].base, subtract ? a[0].at - by : a[0].at + by, a[0].other);
            }
            if (is_whole(b, kind) && x && !subtract) return numbered(kind, 8, b[0].base, b[0].at + static_cast<i64>(*x), b[0].other);
        }
        if (subtract && is_whole(a, Kind::Pointer) && is_whole(b, Kind::Pointer)) {
            if (a[0].base == b[0].base) return constant(static_cast<u64>(a[0].at - b[0].at), 8);
            return numbered(Kind::Distance, 8, a[0].base, a[0].at - b[0].at, b[0].base);
        }
        return computed(a.size());
    }

    bool step(Machine& m, const Decoded& d) {
        const ZydisMnemonic op = d.insn.mnemonic;
        const ZydisDecodedOperand& dst = d.ops[0];
        const ZydisDecodedOperand& src = d.ops[1];
        const std::size_t width = d.insn.operand_count_visible > 0 ? dst.size / 8u : 0;
        const bool same_register = d.insn.operand_count_visible == 2 && is_reg(dst) && is_reg(src) && dst.reg.value == src.reg.value;
        switch (op) {
            case ZYDIS_MNEMONIC_NOP: return true;
            case ZYDIS_MNEMONIC_MOV: case ZYDIS_MNEMONIC_MOVAPS: case ZYDIS_MNEMONIC_MOVUPS: case ZYDIS_MNEMONIC_MOVDQA:
            case ZYDIS_MNEMONIC_MOVDQU: case ZYDIS_MNEMONIC_MOVZX: case ZYDIS_MNEMONIC_MOVD: case ZYDIS_MNEMONIC_MOVQ: {
                Bytes v = read(m, d, src, is_imm(src) ? width : std::min<std::size_t>(src.size / 8u, width));
                v.resize(width, constant_byte(0));
                return write(m, d, dst, v);
            }
            case ZYDIS_MNEMONIC_MOVSS: case ZYDIS_MNEMONIC_MOVSD: {
                Bytes v = read(m, d, src, op == ZYDIS_MNEMONIC_MOVSS ? 4 : 8);
                if (is_reg(dst) && src.type == ZYDIS_OPERAND_TYPE_MEMORY) v.resize(16, constant_byte(0));   // a load clears the other lanes
                return write(m, d, dst, v);
            }
            case ZYDIS_MNEMONIC_MOVSXD: case ZYDIS_MNEMONIC_MOVSX: {
                const std::size_t from = src.size / 8u;
                const auto c = constant_of(read(m, d, src, from));
                return write(m, d, dst, c ? constant(static_cast<u64>(signed_value(*c, from)), width) : computed(width));
            }
            case ZYDIS_MNEMONIC_LEA: {
                const Place p = place(m, d, src);
                if (p.base != StepBase::None) return write(m, d, dst, width == 8 ? numbered(Kind::Pointer, 8, p.base, p.at) : computed(width));
                const auto part = [&](ZydisRegister r) { return r == ZYDIS_REGISTER_NONE ? std::optional<u64>{0} : constant_of(m.gpr[gpr_index(r)]); };
                const auto base = part(src.mem.base), index = part(src.mem.index);
                return write(m, d, dst, base && index ? constant(*base + *index * src.mem.scale + static_cast<u64>(src.mem.disp.value), width) : computed(width));
            }
            case ZYDIS_MNEMONIC_PUSH: case ZYDIS_MNEMONIC_POP: {
                Bytes& rsp = m.gpr[gpr_index(ZYDIS_REGISTER_RSP)];
                if (!is_whole(rsp, Kind::Pointer) || !is_reg(dst)) return stop("it moves its stack in a way the reader does not know");
                const i64 top = rsp[0].at;
                rsp = numbered(Kind::Pointer, 8, StepBase::Frame, op == ZYDIS_MNEMONIC_POP ? top + 8 : top - 8);
                if (op == ZYDIS_MNEMONIC_POP) return write(m, d, dst, load(m, {StepBase::Frame, top}, 8));
                return store(m, {StepBase::Frame, top - 8}, read(m, d, dst, 8));
            }
            case ZYDIS_MNEMONIC_CMP: {
                const Bytes a = read(m, d, dst, width), b = read(m, d, src, width);
                compare(m, a, b);
                if (never_equal(a, b)) {
                    const Decoded* next = m.at < body_.code.size() ? &body_.code[m.at] : nullptr;
                    if (next && (next->insn.mnemonic == ZYDIS_MNEMONIC_JZ || next->insn.mnemonic == ZYDIS_MNEMONIC_JNZ)) m.flags = {Flags::State::Known};
                }
                return true;
            }
            case ZYDIS_MNEMONIC_TEST:
                m.flags = {};
                if (same_register) compare(m, read(m, d, dst, width), constant(0, width));
                return true;
            case ZYDIS_MNEMONIC_XOR: case ZYDIS_MNEMONIC_XORPS: case ZYDIS_MNEMONIC_PXOR:
                if (!same_register) break;
                if (op == ZYDIS_MNEMONIC_XOR) m.flags = {Flags::State::Known, true};
                return write(m, d, dst, constant(0, width));
            case ZYDIS_MNEMONIC_OR: case ZYDIS_MNEMONIC_AND: {
                // all ones or zero whatever the register held
                const u64 decides = op == ZYDIS_MNEMONIC_OR ? masked(~u64{0}, dst.size) : 0;
                const auto c = constant_of(read(m, d, src, width));
                if (!c || masked(*c, dst.size) != decides) break;
                m.flags = {Flags::State::Known, decides == 0, false, decides != 0};
                return write(m, d, dst, constant(decides, width));
            }
            case ZYDIS_MNEMONIC_ADD: case ZYDIS_MNEMONIC_SUB: case ZYDIS_MNEMONIC_INC: case ZYDIS_MNEMONIC_DEC: {
                const bool one = op == ZYDIS_MNEMONIC_INC || op == ZYDIS_MNEMONIC_DEC;
                const bool subtract = op == ZYDIS_MNEMONIC_SUB || op == ZYDIS_MNEMONIC_DEC;
                const Bytes a = read(m, d, dst, width), b = one ? constant(1, width) : read(m, d, src, width);
                const Flags before = m.flags;
                const auto x = constant_of(a), y = constant_of(b);
                m.flags = {};
                if (x && y && (!one || before.state == Flags::State::Known)) {
                    set_flags(m, *x, *y, width, subtract);
                    if (one) m.flags.carry = before.carry;   // inc and dec leave the carry alone
                }
                return write(m, d, dst, sum(a, b, subtract));
            }
            default: break;
        }
        return compute(m, d);
    }

    // Any other instruction only computes: what it writes is a computed value, which outside the step's own
    // frame has to go through a move the reader knows.
    bool compute(Machine& m, const Decoded& d) {
        for (u8 k = 0; k < d.insn.operand_count; ++k) {
            const ZydisDecodedOperand& o = d.ops[k];
            if (!writes(o) || (is_reg(o) && o.reg.value == ZYDIS_REGISTER_RFLAGS)) continue;
            if (o.type == ZYDIS_OPERAND_TYPE_MEMORY && place(m, d, o).base != StepBase::Frame)
                return stop(std::string("it changes memory by `") + ZydisMnemonicGetString(d.insn.mnemonic) + "`");
            if (!write(m, d, o, computed(o.size / 8u))) return false;
        }
        const ZydisAccessedFlags* flags = d.insn.cpu_flags;
        if (flags != nullptr && (flags->modified | flags->set_0 | flags->set_1 | flags->undefined) != 0) m.flags = {};
        return true;
    }

    // The node's own accessors, and any function of the module that keeps to its frame and first argument.
    bool call(Machine& m, const Decoded& d) {
        const std::span<const std::string_view> names = body_.call_symbols(d);
        const std::string called = names.empty() ? "a function without a name" : "`" + std::string(names.front()) + "`";
        const std::optional<u32> target = body_.branch_target(d);
        if (!target) return stop("it calls " + called + " through a pointer");
        if (!m.stored.empty()) return stop("it calls " + called + " after it has stored a value");
        const std::string own = "expression_" + std::string(body_.fn.substr(body_.fn.rfind('_') + 1)) + "_";
        const bool accessor = std::any_of(names.begin(), names.end(), [&](std::string_view s) { return s.starts_with(own); });
        const Callee callee = callee_at(*target, 0);
        const Bytes first = m.gpr[gpr_index(ZYDIS_REGISTER_RCX)];
        const bool into_frame = is_whole(first, Kind::Pointer) && first[0].base == StepBase::Frame;
        if (!accessor && (!callee.contained || (is_whole(first, Kind::Pointer) && !into_frame && callee.through_first)))
            return stop("it calls " + called + ", whose effect the reader does not know");
        for (i64 k = 0; into_frame && k < kArgumentArea; ++k)
            m.frame[first[0].at + k] = accessor ? StepByte{Kind::Buffer, StepBase::None, StepBase::None, 0, k} : StepByte{Kind::Computed};
        for (int r = 0; r < 16; ++r) {
            if (callee.clobbers >> r & 1) m.gpr[r] = Bytes(8);
        }
        for (int x = 0; x < 6; ++x) m.xmm[x] = Bytes(16);
        const Bytes result = accessor ? numbered(Kind::Returned, 8) : computed(8);
        m.gpr[0] = result;
        std::copy(result.begin(), result.end(), m.xmm[0].begin());
        m.flags = {};
        return true;
    }

    Callee callee_at(u32 rva, int depth) {
        static constexpr u32 kVolatile = 1u << 0 | 1u << 1 | 1u << 2 | 1u << 8 | 1u << 9 | 1u << 10 | 1u << 11;
        const Callee unread{kVolatile, false};   // also what a recursion sees
        const auto [known, fresh] = callees_.try_emplace(rva, unread);
        if (!fresh) return known->second;
        const auto names = body_.index.symbols_at(rva);
        if (names.empty() || depth > 4) return unread;
        const auto bytes = body_.index.module.function_body(names.front());
        if (!bytes.has_value()) return unread;
        const std::vector<Decoded> code = decode(bytes.value());
        if (code.empty() || code.back().offset + code.back().insn.length != bytes.value().size()) return unread;
        Callee seen{1u << 0, true, lift_kind_off("step_helper_execute")};
        std::set<int> own{gpr_index(ZYDIS_REGISTER_RSP), gpr_index(ZYDIS_REGISTER_RCX)};   // registers into its frame or its first argument
        for (const Decoded& d : code) {
            const ZydisDecodedOperand& src = d.ops[1];
            const bool copies = (d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && is_reg(src) && own.contains(gpr_index(src.reg.value))) ||
                                (d.insn.mnemonic == ZYDIS_MNEMONIC_LEA && src.mem.index == ZYDIS_REGISTER_NONE && own.contains(gpr_index(src.mem.base)));
            for (u8 k = 0; k < d.insn.operand_count; ++k) {
                const ZydisDecodedOperand& o = d.ops[k];
                if (!writes(o)) continue;
                if (o.type == ZYDIS_OPERAND_TYPE_MEMORY && !own.contains(gpr_index(o.mem.base))) seen.contained = false;
                if (o.type == ZYDIS_OPERAND_TYPE_MEMORY && gpr_index(o.mem.base) != gpr_index(ZYDIS_REGISTER_RSP)) seen.through_first = true;
                const int to = is_reg(o) ? gpr_index(o.reg.value) : -1;
                if (to < 0) continue;
                seen.clobbers |= 1u << to & kVolatile;
                if (copies) own.insert(to);
                else if (to != gpr_index(ZYDIS_REGISTER_RSP)) own.erase(to);
            }
            const bool leaves = d.insn.mnemonic == ZYDIS_MNEMONIC_CALL || d.insn.mnemonic == ZYDIS_MNEMONIC_JMP;
            if (!leaves) continue;
            const ZydisDecodedOperand& to = d.ops[0];
            if (!is_imm(to)) return known->second = unread;
            const u32 target = rva + d.offset + d.insn.length + static_cast<u32>(to.imm.value.s);
            if (target >= rva && target < rva + bytes.value().size()) continue;
            const Callee inner = callee_at(target, depth + 1);
            seen.clobbers |= inner.clobbers;
            seen.contained = seen.contained && inner.contained;
            seen.through_first = seen.through_first || inner.through_first;
            std::erase_if(own, [](int r) { return r >= 0 && (kVolatile >> r & 1); });
        }
        return callees_[rva] = seen;
    }

    std::optional<StepEffects> merge() {
        const auto refuse = [&](std::string why) {
            stop(std::move(why));
            return std::optional<StepEffects>{};
        };
        StepEffects out;
        std::vector<const Path*> live;
        for (const Path& p : paths_) {
            if (p.delayinit != std::optional<bool>{true}) {
                live.push_back(&p);
                continue;
            }
            out.delayinit = true;
            if (!p.stored.empty() || p.result != std::optional<u64>{0xffffffffu}) return refuse("it does more than wait while a delayed init is asked for");
        }
        if (live.empty()) return refuse("it never gets past the delayed init");
        Stored stored = live.front()->stored;
        for (const Path* p : live) {
            if (out.delayinit && !p->delayinit) return refuse("one way through it does not test the delayed init");
            if (!p->result || p->result != live.front()->result) return refuse("its exit depends on a value it reads");
            const bool same_places = std::equal(stored.begin(), stored.end(), p->stored.begin(), p->stored.end(),
                                                [](const auto& a, const auto& b) { return a.first == b.first; });
            if (!same_places) return refuse("what it stores depends on a value it reads");
            for (const auto& [where, byte] : p->stored) {
                if (!(stored[where] == byte)) stored[where] = StepByte{Kind::Computed};
            }
        }
        out.exit = static_cast<i32>(static_cast<u32>(*live.front()->result));
        for (const auto& [where, byte] : stored) {
            const bool continues = !out.stores.empty() && out.stores.back().base == where.first &&
                                   out.stores.back().offset + static_cast<i64>(out.stores.back().bytes.size()) == where.second;
            if (!continues) out.stores.push_back({where.first, where.second, {}});
            out.stores.back().bytes.push_back(byte);
        }
        return out;
    }

    const BodyCtx&             body_;
    std::string&               why_;
    std::map<u32, std::size_t> index_of_;
    std::map<u32, Callee>      callees_;
    std::vector<Machine>       pending_;
    std::vector<Path>          paths_;
    std::size_t                executed_ = 0;
};

// The bytes are one value the step works out or its accessor hands over, in order. A value chosen between
// constants keeps the bytes the choices share.
bool is_computed_value(const Bytes& bytes) {
    bool any = false;
    for (std::size_t k = 0; k < bytes.size(); ++k) {
        const StepByte& b = bytes[k];
        const bool ordered = (b.kind == Kind::Buffer && b.at == static_cast<i64>(k)) || (b.kind == Kind::Returned && b.part == k) || b.kind == Kind::Computed;
        if (!ordered && b.kind != Kind::Constant) return false;
        any = any || ordered;
    }
    return any;
}

// The bytes are one of the function's inputs, as the caller passed it.
bool is_parameter_copy(const Bytes& bytes) {
    for (std::size_t k = 0; k < bytes.size(); ++k) {
        const StepByte& b = bytes[k];
        if (b.kind != Kind::Loaded || b.base != StepBase::CallData || b.at != bytes[0].at + static_cast<i64>(k)) return false;
    }
    return !lift_kind_off("function_output_effects");
}

bool is_constant_text(const Bytes& bytes) {
    for (std::size_t k = 0; k < bytes.size(); ++k) {
        if (bytes[k].kind != Kind::Constant || (bytes[k].at == 0) != (k + 1 == bytes.size())) return false;
    }
    return bytes.size() <= 64;
}

// An actor with no index, whose node id is the actor that sent the event.
bool is_event_sender(const Bytes& bytes) {
    if (bytes.size() != 24) return false;
    for (std::size_t k = 0; k < 16; ++k) {
        if (!(bytes[k] == constant_byte(k < 14 ? 0xff : 0))) return false;
    }
    for (std::size_t k = 0; k < 8; ++k) {
        if (!(bytes[16 + k] == StepByte{Kind::Loaded, StepBase::Thread, StepBase::None, 0, kSourceActorDisp + static_cast<i64>(k)})) return false;
    }
    return true;
}

bool name_effects(const BodyCtx& body, const StepEffects& e, FlowNodeRow& out, std::string& why) {
    const auto unnamed = [&](std::string text) {
        why = std::move(text);
        return false;
    };
    if (e.exit != 0) return unnamed("it leaves by exit " + std::to_string(e.exit));
    if (e.stores.size() != 1) return unnamed("it stores " + std::to_string(e.stores.size()) + " values");
    const StepStore& s = e.stores.front();
    const std::size_t size = s.bytes.size();
    if (s.base == StepBase::CallData) {
        if (!is_computed_value(s.bytes) && !is_parameter_copy(s.bytes)) return unnamed("it sets a function output to a value the reader cannot name");
        if (size != 1 && size != 4 && size != 8 && size != 12 && size != 16) return unnamed("it sets " + std::to_string(size) + " bytes of function outputs");
        if (!e.delayinit) return unnamed("it sets a function output without waiting for a delayed init");
        out.kind = "EXPR_DEP";
        out.fields.clear();
        out.fields.emplace("expr_yield", "true");
        out.fields.emplace("param_out", FactValue::bits(static_cast<u64>(s.offset)));
        out.fields.emplace("size", FactValue::bits(u64{size}));
        return true;
    }
    const std::optional<PlacedVariable> var = body.index.data_variable_at(s.offset);
    if (!var || var->within != 0) return unnamed("it stores into data that is no variable");
    const std::string& name = var->var->name;
    if (is_constant_text(s.bytes) && !e.delayinit && name.starts_with("variable_string_")) {
        out.kind = "VARWRITE_STRING";
        out.fields.clear();
        return true;
    }
    if (static_cast<i64>(size) != var->var->size) return unnamed("it stores a part of `" + name + "`");
    if (is_event_sender(s.bytes) && !e.delayinit) {
        out.kind = "EXPR_DEP";
        out.fields.clear();
        out.fields.emplace("expr_yield", "false");
        return true;
    }
    if (!is_computed_value(s.bytes)) return unnamed("it stores a value the reader cannot name into `" + name + "`");
    out.kind = "EXPR_DEP";
    out.fields.clear();
    out.fields.emplace("expr_yield", e.delayinit ? "true" : "false");
    return true;
}

bool read_effects(const BodyCtx& body, FlowNodeRow& out, std::string& why) {
    if (lift_kind_off("step_effects")) return false;
    const std::optional<StepEffects> effects = run_step(body, why);
    return effects && name_effects(body, *effects, out, why);
}

}  // namespace

std::optional<StepEffects> run_step(const BodyCtx& body, std::string& why) { return StepRun(body, why).run(); }

bool recognize_step_effects(const BodyCtx& body, FlowNodeRow& out) {
    std::string why;
    return read_effects(body, out, why);
}

void complete_by_effects(const BodyCtx& body, FlowNodeRow& row) {
    const bool output = row.kind == "EXPR_DEP" && !row.fields.contains("param_out");
    // a helper's Execute (Round's) compiled out of line, called by a step that is no engine node
    const bool helper = row.kind == "BIND_CALL" && body.node_class == nullptr && !lift_kind_off("step_helper_execute");
    // an output whose accessor is compiled in, of a shape recognize_function_output does not name
    const bool inlined = row.kind == "FUNCTION_OUTPUT" && !row.fields.contains("param_out") && !row.fields.contains("fparam") &&
                         !lift_kind_off("function_output_effects");
    if (!output && !helper && !inlined && !(row.kind == "COND_VAR_CMP" && row.fields.empty())) return;
    std::string why;
    FlowNodeRow read{row.fn, row.kind, {}};
    if (!read_effects(body, read, why)) return;
    // EXPR_DEP already says a variable is set from its accessor: only an output's place is news
    if ((output || inlined) && !read.fields.contains("param_out")) return;
    row = std::move(read);
}

}  // namespace echo::script::flow
