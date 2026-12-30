#include <echo/scripting/op_lift.hpp>
#include <echo/scripting/codegen_expr.hpp>
#include <echo/scripting/data_edges.hpp>
#include <echo/scripting/lift_stop.hpp>
#include <echo/scripting/lift_switches.hpp>
#include <echo/scripting/script_module.hpp>

#include "body_frames.hpp"

#include <Zydis.h>

#include <algorithm>
#include <bit>
#include <bitset>
#include <cstdio>
#include <cstring>
#include <optional>
#include <set>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <variant>

namespace echo::script {
namespace detail {
bool g_mutant_vdiv_swap_lanes = false;   // must-fail lever: a vector's logging lanes are called in the reverse of stock's order
bool g_mutant_vdiv_no_order = false;     // must-fail lever: no lane's call order is known, so lanes logging apart must refuse
}
namespace {

constexpr int kMaxPaths = 256;
constexpr std::string_view kPathCap = "more than 256 paths";
constexpr int kMaxSteps = 20000;
constexpr u64 kBranchPinTrue = 0x56CCD1BD99A59D3B;    // the Branch class's exits (flow_kinds/cond.cpp)
constexpr u64 kBranchPinFalse = 0x54DC9983C968AA39;
constexpr i64 kDelayInit = 0xDB;   // EXECUTION_THREAD::needsdelayinit
constexpr std::string_view kUnknownLane = "varg ";   // a lane of a vector argument no caller's literal was found for

struct Unlifted {
    std::string why;
};
// Where oplift.py would raise something other than Unlifted (a KeyError, a TypeError): counted as a lifter error.
struct LifterError {
    std::string why;
};

// ---- values ---------------------------------------------------------------------------------------
// oplift.py's value tuples, hash-consed so that structural equality is id equality.

using Id = i32;
constexpr Id kNone = -1;

struct ProbeHit {
    Id text;
    Id xmm1;
    std::map<i64, Id> lanes;   // the constant 4-byte lanes the probed register addresses in the caller's frame
};

enum class K : u8 { Const, Ptr, Op, Leaf, Psel, Pdiff, Pack, Lowb, Lowc, Tchunk, Achunk, Xmm };
enum class T : u8 { I, Q, B, F, S, A, P, PP, PD, X, LowB, LowC };

struct Node {
    K                k{};
    T                t{};
    std::string      s;      // Leaf text, Op name, Ptr kind, Xmm bytes
    u64              c{};    // Const value, Lowc byte
    i64              off{};  // Ptr / Tchunk offset
    std::vector<Id>  args;   // Op operands; Psel cond, a, b; Pdiff a, b; Lowb flag; Tchunk text; Pack lanes
    std::vector<i64> lanes;  // Pack lane offsets
};

class Values {
public:
    Id make(Node n) {
        std::string key;
        key.reserve(32 + n.s.size() + 4 * n.args.size());
        key.push_back(static_cast<char>(n.k));
        key.push_back(static_cast<char>(n.t));
        key.append(reinterpret_cast<const char*>(&n.c), sizeof n.c);
        key.append(reinterpret_cast<const char*>(&n.off), sizeof n.off);
        for (const Id a : n.args) key.append(reinterpret_cast<const char*>(&a), sizeof a);
        key.push_back('|');
        for (const i64 l : n.lanes) key.append(reinterpret_cast<const char*>(&l), sizeof l);
        key.push_back('|');
        key += n.s;
        const auto [it, fresh] = ids_.try_emplace(std::move(key), static_cast<Id>(nodes_.size()));
        if (fresh) nodes_.push_back(std::move(n));
        return it->second;
    }
    const Node& operator[](Id id) const { return nodes_[static_cast<std::size_t>(id)]; }

private:
    std::unordered_map<std::string, Id> ids_;
    std::vector<Node>                   nodes_;
};

u64 mask_of(T t) {
    return t == T::I ? 0xFFFFFFFFull : t == T::Q ? ~0ull : 1ull;
}

i64 signed_of(u64 v, int bits) {
    // oplift.py's _signed: any bit at or above the sign bit makes it negative (a wider value too)
    if (bits == 64) return static_cast<i64>(v);
    return (v >> (bits - 1)) != 0 ? static_cast<i64>(v - (u64{1} << bits)) : static_cast<i64>(v);
}

char type_char(T t) {
    switch (t) {
    case T::I: return 'i';
    case T::Q: return 'q';
    case T::B: return 'b';
    case T::F: return 'f';
    case T::S: return 's';
    case T::A: return 'a';
    default: return '?';
    }
}

std::string hex_text(u64 v, int width) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "%0*llx", width, static_cast<unsigned long long>(v));
    return buf;
}

// ---- instructions ---------------------------------------------------------------------------------

// Register slots: 0-15 the GPRs by their 64-bit register, 16-31 xmm0-15.
constexpr int kRax = 0, kRcx = 2, kRdx = 3, kRsp = 7, kR8 = 8, kXmm0 = 16;
constexpr int kVolatile[] = {0, 2, 3, 8, 9, 10, 11, 16, 17, 18, 19, 20, 21};

bool is_xmm(ZydisRegister r) { return r >= ZYDIS_REGISTER_XMM0 && r <= ZYDIS_REGISTER_XMM15; }

int gpr_slot(ZydisRegister r) {
    switch (r) {
    case ZYDIS_REGISTER_RAX: return 0;
    case ZYDIS_REGISTER_RBX: return 1;
    case ZYDIS_REGISTER_RCX: return 2;
    case ZYDIS_REGISTER_RDX: return 3;
    case ZYDIS_REGISTER_RSI: return 4;
    case ZYDIS_REGISTER_RDI: return 5;
    case ZYDIS_REGISTER_RBP: return 6;
    case ZYDIS_REGISTER_RSP: return 7;
    default: return r >= ZYDIS_REGISTER_R8 && r <= ZYDIS_REGISTER_R15 ? 8 + (r - ZYDIS_REGISTER_R8) : -1;
    }
}

// A written register's slot; kNoEffect for one no caller holds a value in across a call (the flags, rip, mxcsr),
// kUnslotted for any other register outside the slots.
constexpr int kNoEffect = -1, kUnslotted = -2;
int written_slot(ZydisRegister r) {
    switch (ZydisRegisterGetClass(r)) {
    case ZYDIS_REGCLASS_GPR8:
    case ZYDIS_REGCLASS_GPR16:
    case ZYDIS_REGCLASS_GPR32:
    case ZYDIS_REGCLASS_GPR64: return gpr_slot(ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, r));
    case ZYDIS_REGCLASS_XMM:
    case ZYDIS_REGCLASS_YMM:
    case ZYDIS_REGCLASS_ZMM: {
        const ZyanI8 id = ZydisRegisterGetId(r);
        return id >= 0 && id < 16 ? kXmm0 + id : kUnslotted;
    }
    case ZYDIS_REGCLASS_FLAGS:
    case ZYDIS_REGCLASS_IP: return kNoEffect;
    default: return r == ZYDIS_REGISTER_MXCSR ? kNoEffect : kUnslotted;
    }
}


struct Opnd {
    enum Type : u8 { None, Reg, Mem, Imm } type = None;
    ZydisRegister reg = ZYDIS_REGISTER_NONE;
    ZydisRegister base = ZYDIS_REGISTER_NONE, index = ZYDIS_REGISTER_NONE;
    u8            scale = 0;
    i64           disp = 0;
    i64           imm = 0;   // branch and call targets are RVAs
    u32           size = 0;  // bytes; a register operand is its register's width, as capstone gives it
};

struct Ins {
    u32               rva{};
    u32               len{};
    std::string       mn;
    std::vector<Opnd> ops;
    u32               written = 0;              // the register slots it writes, hidden operands included
    bool              writes_unslotted = false; // it writes a register with no slot (x87, a mask, xmm16 and up)
    bool              branch = false;           // a jump, a conditional branch or a call
};

// Same operation at another address: a rip-relative operand names the same absolute address.
bool same_effect(const Ins& a, const Ins& b) {
    if (a.mn != b.mn || a.len != b.len || a.ops.size() != b.ops.size()) return false;
    for (std::size_t i = 0; i < a.ops.size(); ++i) {
        const Opnd &x = a.ops[i], &y = b.ops[i];
        const bool rip = x.type == Opnd::Mem && x.base == ZYDIS_REGISTER_RIP;
        const i64 xd = rip ? static_cast<i64>(a.rva) + a.len + x.disp : x.disp;
        const i64 yd = rip ? static_cast<i64>(b.rva) + b.len + y.disp : y.disp;
        if (x.type != y.type || x.reg != y.reg || x.base != y.base || x.index != y.index || x.scale != y.scale || xd != yd ||
            x.imm != y.imm || x.size != y.size) {
            return false;
        }
    }
    return true;
}

bool same_instruction(const Ins& a, const Ins& b) {
    if (a.mn != b.mn || a.len != b.len || a.ops.size() != b.ops.size()) return false;
    for (std::size_t i = 0; i < a.ops.size(); ++i) {
        const Opnd &x = a.ops[i], &y = b.ops[i];
        if (x.type != y.type || x.reg != y.reg || x.base != y.base || x.index != y.index || x.scale != y.scale ||
            x.disp != y.disp || x.imm != y.imm || x.size != y.size) {
            return false;
        }
    }
    return true;
}

std::vector<Ins> decode(std::span<const u8> code, u32 rva) {
    ZydisDecoder dec;
    ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
    std::vector<Ins> out;
    ZydisDecodedInstruction zi;
    ZydisDecodedOperand zo[ZYDIS_MAX_OPERAND_COUNT];
    std::size_t at = 0;
    while (at < code.size() && ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, code.data() + at, code.size() - at, &zi, zo))) {
        Ins in;
        in.rva = rva + static_cast<u32>(at);
        in.len = zi.length;
        in.mn = ZydisMnemonicGetString(zi.mnemonic);
        for (u8 k = 0; k < zi.operand_count_visible; ++k) {
            const ZydisDecodedOperand& z = zo[k];
            Opnd o;
            o.size = z.size / 8;
            if (z.type == ZYDIS_OPERAND_TYPE_REGISTER) {
                o.type = Opnd::Reg;
                o.reg = z.reg.value;
                o.size = ZydisRegisterGetWidth(ZYDIS_MACHINE_MODE_LONG_64, z.reg.value) / 8;
            } else if (z.type == ZYDIS_OPERAND_TYPE_MEMORY) {
                o.type = Opnd::Mem;
                o.base = z.mem.base;
                o.index = z.mem.index;
                o.scale = z.mem.scale;
                o.disp = z.mem.disp.value;
            } else if (z.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                o.type = Opnd::Imm;
                if (z.imm.is_relative) {
                    ZyanU64 abs = 0;
                    ZydisCalcAbsoluteAddress(&zi, &z, in.rva, &abs);
                    o.imm = static_cast<i64>(abs & 0xFFFFFFFFu);
                } else {
                    o.imm = z.imm.value.s;
                }
            }
            in.ops.push_back(o);
        }
        if (zi.mnemonic == ZYDIS_MNEMONIC_LEA && in.ops.size() == 2) in.ops[1].size = in.ops[0].size;
        in.branch = zi.meta.category == ZYDIS_CATEGORY_COND_BR || zi.meta.category == ZYDIS_CATEGORY_UNCOND_BR ||
                    zi.meta.category == ZYDIS_CATEGORY_CALL;
        const u8 scanned = detail::g_mutant_helper_visible_writes ? zi.operand_count_visible : zi.operand_count;
        for (u8 k = 0; k < scanned; ++k) {
            if (zo[k].type != ZYDIS_OPERAND_TYPE_REGISTER || !(zo[k].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) continue;
            const int slot = written_slot(zo[k].reg.value);
            if (slot >= 0) in.written |= u32{1} << slot;
            else if (slot == kUnslotted) in.writes_unslotted = true;
        }
        out.push_back(std::move(in));
        at += zi.length;
    }
    return out;
}

std::span<const u8> strip_pad(std::span<const u8> b) {
    while (!b.empty() && (b.back() == 0xCC || b.back() == 0x00)) b = b.first(b.size() - 1);
    return b;
}

// Padding is stripped, but not out of the last instruction: a tail `jmp rel32` can end in a 00 byte.
std::vector<Ins> decode_unpadded(std::span<const u8> code, u32 rva) {
    const std::span<const u8> kept = strip_pad(code);
    std::vector<Ins> ins = decode(kept, rva);
    const u32 decoded = ins.empty() ? 0 : ins.back().rva + ins.back().len - rva;
    if (lift_kind_off("op_unpadded_last_instruction") || decoded >= kept.size()) return ins;
    ins = decode(code, rva);
    std::erase_if(ins, [&](const Ins& i) { return i.rva - rva >= kept.size(); });
    return ins;
}

struct Gpr {
    int slot;
    int width;
};

// oplift.py's GPR64 table: the 64-, 32-, 16- and low 8-bit names. Any other name is a KeyError there.
Gpr gpr(ZydisRegister r) {
    const ZydisRegisterClass cls = ZydisRegisterGetClass(r);
    int width = 0;
    if (cls == ZYDIS_REGCLASS_GPR64) width = 8;
    else if (cls == ZYDIS_REGCLASS_GPR32) width = 4;
    else if (cls == ZYDIS_REGCLASS_GPR16 && !lift_kind_off("op_word_register")) width = 2;
    else if (cls == ZYDIS_REGCLASS_GPR8 && r != ZYDIS_REGISTER_AH && r != ZYDIS_REGISTER_CH && r != ZYDIS_REGISTER_DH &&
             r != ZYDIS_REGISTER_BH) width = 1;
    const int slot = width ? gpr_slot(ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, r)) : -1;
    if (slot < 0) throw LifterError{std::string("KeyError: ") + ZydisRegisterGetString(r)};
    return {slot, width};
}

int reg_slot(ZydisRegister r) {
    return is_xmm(r) ? kXmm0 + (r - ZYDIS_REGISTER_XMM0) : gpr(r).slot;
}

// ---- symbolic state -------------------------------------------------------------------------------

struct Slot {
    i64 size{};
    Id  v = kNone;
    bool operator==(const Slot&) const = default;
};
using Places = std::map<i64, Slot>;

struct Flags {
    enum Kind : u8 { Int, Test, Float, Word, Step } kind{};   // Step: inc or dec, a compare that leaves the carry alone
    Id a = kNone, b = kNone;
    bool operator==(const Flags&) const = default;
};

// "node|member" -> what a path put in an engine node's input at its function__ (nullopt: two different values)
using EngineInputs = std::map<std::string, std::optional<Id>>;

// The engine nodes a path evaluated, in order, a node once per evaluation: stock calls a shared accessor at every use.
// The engine input slot a float argument went to: which call of the engine node's ::function__ on the straight line,
// and the slot's offset in the input block that call reads through r8.
struct EngineSlot {
    std::string fn;
    int         nth = 0;
    i64         delta = 0;
    auto operator<=>(const EngineSlot&) const = default;
};

// What one walk of a caller looks for, and how it reads: the caller, the call and its argument slot or the engine
// slot, lane0_merge, joined.
using ProbeKey = std::tuple<std::string, std::optional<std::pair<u32, int>>, std::optional<EngineSlot>, bool, bool>;

struct EvaluationTrail {
    std::vector<std::string> nodes;
    bool                     settled = true;   // false where the paths differ or a repeat may give another value
    bool operator==(const EvaluationTrail&) const = default;

    void append(const EvaluationTrail& callee) {
        nodes.insert(nodes.end(), callee.nodes.begin(), callee.nodes.end());
        settled = settled && callee.settled;
    }
    void join(const EvaluationTrail& other) { settled = settled && *this == other; }
};

struct State {
    EvaluationTrail      trail;
    std::array<Id, 32>   regs;
    Places               frame, ret;
    std::optional<Flags> flags;
    EngineInputs         inputs;
    State() { regs.fill(kNone); }
    Places* places(std::string_view kind) { return kind == "fp" ? &frame : kind == "ret" ? &ret : nullptr; }
};

struct Member {
    std::string name;
    std::string tname;
    i64         size{};
};

// Writes nothing but registers and flags: a branch arm made only of these can merge as selects.
int gpr_slot_or_none(ZydisRegister r) {
    const ZydisRegisterClass cls = ZydisRegisterGetClass(r);
    if (cls != ZYDIS_REGCLASS_GPR8 && cls != ZYDIS_REGCLASS_GPR16 && cls != ZYDIS_REGCLASS_GPR32 && cls != ZYDIS_REGCLASS_GPR64)
        return -1;
    return gpr_slot(ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, r));
}

enum class RegEffect : u8 { None, Read, Kill };

// What instruction i does to the general register in SLOT (oplift.py register_effect): a read, a whole 32- or
// 64-bit write before any read, or neither. Instructions with implicit register operands count as reads.
RegEffect register_effect(const Ins& i, int slot) {
    static constexpr std::string_view kImplicit[] = {"call", "cdq", "cqo", "cdqe", "cwde", "cwd", "mul", "div", "idiv",
                                                     "xchg", "xadd", "cmpxchg", "leave", "enter", "int3", "syscall"};
    static constexpr std::string_view kStringOps[] = {"movsb", "movsw", "movsq", "stosb", "stosw", "stosd", "stosq",
                                                      "lodsb", "lodsw", "lodsd", "lodsq", "scasb", "scasw", "scasd",
                                                      "scasq", "cmpsb", "cmpsw", "cmpsq"};
    static constexpr std::string_view kPureWrites[] = {"mov", "movzx", "movsx", "movsxd", "lea", "cvttss2si", "cvtss2si",
                                                       "movd", "movq", "movss"};
    const auto mine = [&](ZydisRegister r) { return r != ZYDIS_REGISTER_NONE && gpr_slot_or_none(r) == slot; };
    const auto address_reads = [&](const Opnd& o) { return o.type == Opnd::Mem && (mine(o.base) || mine(o.index)); };
    const std::vector<Opnd>& ops = i.ops;
    if ((i.mn == "push" || i.mn == "pop") && ops.size() == 1) {
        const bool own = ops[0].type == Opnd::Reg && mine(ops[0].reg);
        if (slot == kRsp || address_reads(ops[0]) || (i.mn == "push" && own)) return RegEffect::Read;
        return own ? RegEffect::Kill : RegEffect::None;
    }
    // zydis names a string op without its rep prefix, and a string movsd / cmpsd has no visible operand
    if (std::ranges::find(kImplicit, i.mn) != std::end(kImplicit) || std::ranges::find(kStringOps, i.mn) != std::end(kStringOps) ||
        ((i.mn == "movsd" || i.mn == "cmpsd") && ops.empty()) || (i.mn == "imul" && ops.size() == 1))
        return RegEffect::Read;
    if (ops.size() == 2 && (i.mn == "xor" || i.mn == "sub") && ops[0].type == Opnd::Reg && ops[1].type == Opnd::Reg &&
        ops[0].reg == ops[1].reg && (ops[0].size == 4 || ops[0].size == 8) && mine(ops[0].reg))
        return RegEffect::Kill;   // the zeroing idiom reads nothing
    for (std::size_t k = 0; k < ops.size(); ++k) {
        if (address_reads(ops[k]) || (k > 0 && ops[k].type == Opnd::Reg && mine(ops[k].reg))) return RegEffect::Read;
    }
    if (ops.empty() || ops[0].type != Opnd::Reg || !mine(ops[0].reg)) return RegEffect::None;
    const bool whole = ops[0].size == 4 || ops[0].size == 8;
    return whole && std::ranges::find(kPureWrites, i.mn) != std::end(kPureWrites) ? RegEffect::Kill : RegEffect::Read;
}

bool is_actor_word(const Node& n) {
    return n.k == K::Op && (n.s == "aw8" || n.s == "aw10" || n.s == "aw12");
}

bool register_only(const Ins& i) {
    static constexpr std::string_view kReads[] = {"cmp", "test", "comiss", "ucomiss", "nop"};
    static constexpr std::string_view kMemory[] = {"call", "push", "pop", "xchg", "xadd", "cmpxchg", "leave", "enter"};
    if (std::ranges::find(kReads, i.mn) != std::end(kReads)) return true;
    if (std::ranges::find(kMemory, i.mn) != std::end(kMemory)) return false;
    return !i.ops.empty() && i.ops[0].type == Opnd::Reg;
}

// The lanes of the module's NRadMath::StepToTarget<float, V> instantiation `name` that lifts; 0 for any other name.
int step_to_target_lanes(std::string_view name) {
    if (name == "??$StepToTarget@MUreal3_t@@@NRadMath@@YA?AUreal3_t@@MU1@0@Z") return lift_kind_off("op_real3_step_to_target") ? 0 : 3;
    if (name == "??$StepToTarget@MUreal4_t@@@NRadMath@@YA?AUreal4_t@@MU1@0@Z" && !lift_kind_off("op_real4_step_to_target"))
        return detail::g_mutant_real4_step_as_real3 ? 3 : 4;
    return 0;
}

bool is_log_call(std::string_view name) {
    if (name.starts_with('?')) name.remove_prefix(1);
    return name.substr(0, name.find('@')) == "write_log";
}

// The class whose constructor `CLASS::CLASS(EXECUTION_THREAD&)` the symbol names.
std::optional<std::string> engine_ctor_class(std::string_view name) {
    constexpr std::string_view kTail = "@@QEAA@AEAUEXECUTION_THREAD@@@Z";
    if (!name.starts_with("??0") || !name.ends_with(kTail)) return std::nullopt;
    const std::string_view cls = name.substr(3, name.size() - 3 - kTail.size());
    if (cls.empty() || cls.find('@') != std::string_view::npos || cls.starts_with('?')) return std::nullopt;
    return std::string(cls);
}

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// the module's static NRadMath float math -> its operator
constexpr std::string_view kRadmathClampFloat = "??$Clamp@M@NRadMath@@YAMMMM@Z";

const char* radmath_op(const std::string& name) {
    if (name == "?Sin@NRadMath@@YAMM@Z") return "fsin";
    if (name == "?InvSqrt@NRadMath@@YAMM@Z") return "finvsqrt";
    if (name == "?InvCos@NRadMath@@YAMM@Z") return "facos";
    if (name == "?InvTan@NRadMath@@YAMM@Z") return "fatan";
    return nullptr;
}

char member_char(const std::string& tname, i64 size) {
    const std::string t = lower(tname);
    if ((t == "float" || t == "real") && size == 4) return 'f';
    if ((t == "bool" || t == "bool8" || t == "bool8_t" || t == "flag_t") && size == 1) return 'b';
    if (size == 4 && (t.find("int") != std::string::npos || t == "long" || t == "unsigned long")) return 'i';
    // `quad`: every quad member a Bind declares is a type-code-2 (64-bit symbol) port
    if (size == 8 && (t.find("int64") != std::string::npos || t.find("csymbol64") != std::string::npos ||
                      t.find("uint64") != std::string::npos || t.find("symbol") != std::string::npos || t == "quad")) {
        return 'q';
    }
    if (t == "string_t" && size == 64) return 's';
    return 0;
}

using Components = std::vector<std::pair<i64, std::string>>;   // a float vector's (offset, member)

// assetelement_t {i64 assettype, assetname, elementname, elementtype}, named as the engine binds its parts.
const Components& asset_element_parts() {
    static const Components parts{{0, "asset.type"}, {8, "asset.name"}, {16, "elementname"}, {24, "elementtype"}};
    return parts;
}

// A destination's type: a scalar's char, a float vector's members, an asset element's four ids, or nothing known.
struct DstType {
    char       scalar = 0;
    Components vector;
    bool       ids = false;   // `vector` holds an asset element's parts
    bool known() const { return scalar != 0 || !vector.empty(); }
};

struct Script {
    const ScriptModule&                    m;
    BodyFrames                             frames;
    std::unordered_map<u32, std::string>   rev;          // rva -> the symbol a call or constant names
    std::unordered_map<u32, std::string>   port_func;    // rva -> CLASS::..._func / function__
    std::unordered_map<u32, std::string>   other_data;
    std::unordered_set<std::string>        output_members;   // "CLASS|member" from CLASS::output_member_offset
    const ExpressionInputs*                expression_inputs = nullptr;   // lift_operators' catalogue inputs
    std::unordered_set<std::string>        engine_evaluations;   // each CLASS whose CLASS::function__ the module binds
    std::unordered_map<u32, std::vector<std::string>> executes;   // rva -> the classes whose Execute is compiled there
    std::map<i64, StructMember>            exec_data, exec_graph, exec_thread;
    std::unordered_map<u32, std::optional<std::bitset<32>>> callee_writes_memo;
    std::map<std::string, std::string>     helper_calls;    // OperatorLift::helper_calls
    std::map<std::string, std::set<i64>>   home_stores;     // class -> home-window stores, from the entry rsp
    std::set<std::pair<std::string, i64>>  unpooled_rip_texts;
    int                                    memo_hits = 0;
    // A walk to a node's n-th accessor passes the n - 1 before it, each of which probes the same caller: without
    // the memo the walks double with every accessor. The Ids are those of the one Values each Script is read with.
    std::map<ProbeKey, std::optional<ProbeHit>> probes;
    std::optional<std::unordered_map<u32, u32>> longest_proc_lens;   // built on first use: only a nested body's clobber scan reads it
    std::optional<std::unordered_map<u32, int>> code_refs;           // built on first use: only the vector lane guard reads it

    // the longest PDB proc length of any name compiled at rva, 0 if none
    u32 longest_proc_len(u32 rva) {
        if (!longest_proc_lens) {
            longest_proc_lens.emplace();
            for (const auto& [nm, at] : m.symbols())
                if (const auto pl = m.proc_lengths().find(nm); pl != m.proc_lengths().end() && pl->second) {
                    u32& longest = (*longest_proc_lens)[at];
                    longest = std::max(longest, pl->second);
                }
        }
        const auto found = longest_proc_lens->find(rva);
        return found != longest_proc_lens->end() ? found->second : 0;
    }

    explicit Script(const ScriptModule& mod) : m(mod), frames(mod) {
        // A folded RVA keeps its smallest name: oplift.py keeps the first in PDB order, which no map here keeps.
        const auto keep = [](std::unordered_map<u32, std::string>& at, u32 rva, const std::string& nm) {
            auto [it, fresh] = at.try_emplace(rva, nm);
            if (!fresh && nm < it->second) it->second = nm;
        };
        for (const auto& [nm, rva] : m.symbols()) keep(rev, rva, nm);
        std::unordered_map<u32, std::string> data_rev;
        for (const auto& [nm, rva] : m.data_symbols()) {
            keep(data_rev, rva, nm);
            if (const std::size_t at = nm.find("::output_"); at != std::string::npos && nm.ends_with("_offset"))
                output_members.insert(nm.substr(0, at) + "|" + nm.substr(at + 9, nm.size() - at - 9 - 7));
            if (nm.ends_with("_offset")) continue;
            keep(nm.ends_with("_func") || nm.ends_with("function__") ? port_func : other_data, rva, nm);
            if (nm.ends_with("::function__")) engine_evaluations.insert(nm.substr(0, nm.size() - 12));
        }
        for (const auto& [rva, nm] : data_rev) rev.try_emplace(rva, nm);
        exec_data = frames.struct_map("EXECUTION_DATA");
        exec_graph = frames.struct_map("EXECUTION_GRAPH");
        exec_thread = frames.struct_map("EXECUTION_THREAD");
        executes = in_module_executes(mod);
    }

    // The sites anywhere in the module's code that call, jump to or take the address of `target`.
    int code_refs_to(u32 target) {
        if (!code_refs) {
            code_refs.emplace();
            std::map<u32, u32> bodies;
            for (const auto& [nm, at] : m.symbols())
                if (const std::optional<u32> end = body_end(nm)) bodies[at] = std::max(bodies[at], *end);
            for (const auto& [start, end] : m.function_bounds()) bodies[start] = std::max(bodies[start], end);
            std::unordered_set<u32> seen;   // a chained unwind range restates part of its body
            for (const auto& [start, end] : bodies) {
                if (end <= start) continue;
                for (const Ins& i : decode_unpadded(read_rva(start, end - start), start)) {
                    if (!seen.insert(i.rva).second) continue;
                    const bool branch = i.mn == "call" || i.mn.starts_with("j");
                    for (const Opnd& o : i.ops) {
                        if (branch && o.type == Opnd::Imm) ++(*code_refs)[static_cast<u32>(o.imm)];
                        else if (o.type == Opnd::Mem && o.base == ZYDIS_REGISTER_RIP && o.index == ZYDIS_REGISTER_NONE)
                            ++(*code_refs)[static_cast<u32>(static_cast<i64>(i.rva) + i.len + o.disp)];
                    }
                }
            }
        }
        const auto found = code_refs->find(target);
        return found != code_refs->end() ? found->second : 0;
    }

    std::vector<u8> read_rva(u32 rva, std::size_t n) const {
        const std::optional<std::span<const u8>> at = m.bytes_at_rva(rva);
        if (!at) return {};
        return {at->begin(), at->begin() + static_cast<std::ptrdiff_t>(std::min(n, at->size()))};
    }

    std::optional<u32> body_end(const std::string& proc) const {
        const auto sym = m.symbols().find(proc);
        if (sym == m.symbols().end()) return std::nullopt;
        // The PDB's proc length first: MSVC splits a shrink-wrapped body over chained RUNTIME_FUNCTION entries.
        if (const auto pl = m.proc_lengths().find(proc); pl != m.proc_lengths().end() && pl->second) return sym->second + pl->second;
        if (const auto fb = m.function_bounds().find(sym->second); fb != m.function_bounds().end()) return fb->second;
        return std::nullopt;
    }

    // Where the code at rva must have ended: a shrink-wrapped body with no PDB length has only its first range's end.
    std::optional<u32> next_symbol(u32 rva) const {
        std::optional<u32> next;
        for (const auto& [nm, at] : m.symbols())
            if (at > rva && (!next || at < *next)) next = at;
        return next && *next - rva <= 0x4000 ? next : std::nullopt;
    }

    Components vector_components(const std::string& tname) {
        if (tname.empty() || !tname.ends_with("_t")) return {};
        const std::map<i64, StructMember>& mt = frames.struct_map(tname);
        Components out;
        for (const auto& [off, mi] : mt) {
            if (lower(mi.tname) != "float" || mi.size != 4) return {};
            out.emplace_back(off, mi.name);
        }
        return out;
    }

    DstType type_of(const std::string& tname, i64 size) {
        DstType t;
        t.scalar = member_char(tname, size);
        if (!t.scalar && lower(tname) == "actor_var_t" && size == 24 && !lift_kind_off("op_actor_result")) t.scalar = 'a';
        if (!t.scalar) t.vector = vector_components(tname);
        if (!t.known() && lower(tname) == "assetelement_t" && size == 32 && !lift_kind_off("op_asset_element")) {
            t.vector = asset_element_parts();
            t.ids = true;
        }
        return t;
    }
};

using RegSlots = std::bitset<32>;

// Instructions whose register effects or successors the walk below cannot follow.
bool unknown_effect(const ZydisDecodedInstruction& zi) {
    switch (zi.meta.category) {
    case ZYDIS_CATEGORY_INTERRUPT:
    case ZYDIS_CATEGORY_SYSCALL:
    case ZYDIS_CATEGORY_SYSRET: return true;
    default: break;
    }
    switch (zi.mnemonic) {
    case ZYDIS_MNEMONIC_INT:
    case ZYDIS_MNEMONIC_INT1:
    case ZYDIS_MNEMONIC_INT3:
    case ZYDIS_MNEMONIC_INTO:
    case ZYDIS_MNEMONIC_SYSCALL:
    case ZYDIS_MNEMONIC_SYSENTER:
    case ZYDIS_MNEMONIC_UD0:
    case ZYDIS_MNEMONIC_UD1:
    case ZYDIS_MNEMONIC_UD2:
    case ZYDIS_MNEMONIC_HLT:
    case ZYDIS_MNEMONIC_IRET:
    case ZYDIS_MNEMONIC_IRETD:
    case ZYDIS_MNEMONIC_IRETQ:
    case ZYDIS_MNEMONIC_LOOP:
    case ZYDIS_MNEMONIC_LOOPE:
    case ZYDIS_MNEMONIC_LOOPNE:
    case ZYDIS_MNEMONIC_VZEROALL: return true;
    default: return false;
    }
}

std::optional<RegSlots> walk_callee(Script& s, u32 entry, std::set<u32>& active);

// The register slots a static callee writes on some path from its entry to a ret, its own callees' writes included,
// or nullopt where that cannot be proven (an indirect jump or call, an interrupt, a call cycle, an undecodable or
// overlong body). MSVC keeps every other register live across a call into code it compiled with the caller
// (156208a7's c8433de7 reads r10 after NRadMath::Sin). oplift.py callee_writes.
std::optional<RegSlots> callee_writes(Script& s, u32 entry, std::set<u32>& active) {
    if (const auto memo = s.callee_writes_memo.find(entry); memo != s.callee_writes_memo.end()) return memo->second;
    if (!active.insert(entry).second) return std::nullopt;
    const std::optional<RegSlots> written = walk_callee(s, entry, active);
    active.erase(entry);
    s.callee_writes_memo.emplace(entry, written);
    return written;
}

std::optional<RegSlots> callee_writes(Script& s, u32 entry) {
    std::set<u32> active;
    return callee_writes(s, entry, active);
}

std::optional<RegSlots> walk_callee(Script& s, u32 entry, std::set<u32>& active) {
    ZydisDecoder dec;
    ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
    ZydisDecodedInstruction zi;
    ZydisDecodedOperand zo[ZYDIS_MAX_OPERAND_COUNT];
    RegSlots written;
    std::set<u32> seen;
    std::vector<u32> todo{entry};
    while (!todo.empty()) {
        u32 at = todo.back();
        todo.pop_back();
        while (seen.insert(at).second) {
            const std::vector<u8> code = s.read_rva(at, 16);
            if (seen.size() > 4096 || code.empty() || !ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, code.data(), code.size(), &zi, zo)) ||
                unknown_effect(zi))
                return std::nullopt;
            const bool call = zi.meta.category == ZYDIS_CATEGORY_CALL;
            const bool jmp = zi.meta.category == ZYDIS_CATEGORY_UNCOND_BR;
            const bool branch = call || jmp || zi.meta.category == ZYDIS_CATEGORY_COND_BR;
            if (branch && zo[0].type != ZYDIS_OPERAND_TYPE_IMMEDIATE) return std::nullopt;
            for (u8 k = 0; k < zi.operand_count; ++k) {
                if (zo[k].type != ZYDIS_OPERAND_TYPE_REGISTER || (zo[k].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) == 0) continue;
                const ZydisRegister full = ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, zo[k].reg.value);
                const int slot = full >= ZYDIS_REGISTER_ZMM0 && full <= ZYDIS_REGISTER_ZMM15 ? kXmm0 + (full - ZYDIS_REGISTER_ZMM0)
                                                                                             : gpr_slot(full);
                if (slot >= 0) written.set(static_cast<std::size_t>(slot));
            }
            if (zi.meta.category == ZYDIS_CATEGORY_RET) break;
            if (branch) {
                ZyanU64 target = 0;
                if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&zi, &zo[0], at, &target))) return std::nullopt;
                if (call) {
                    const std::optional<RegSlots> inner = callee_writes(s, static_cast<u32>(target), active);
                    if (!inner) return std::nullopt;
                    written |= *inner;
                } else {
                    todo.push_back(static_cast<u32>(target));
                    if (jmp) break;
                }
            }
            at += zi.length;
        }
    }
    return written;
}

// ---- the body lifter ------------------------------------------------------------------------------

struct Result {
    bool                     vec{};
    Id                       value = kNone;
    std::vector<Id>          lanes;
    std::vector<std::string> names;
    EngineInputs             inputs;   // merged over the paths, by the conditions that split them
    std::optional<Places>    range;    // a nested Execute's exit slots of its struct range, merged over the paths
    EvaluationTrail          trail;
};

DstType input_type(Script& s, const std::string& proc);

i64 struct_size_of(Script& s, const std::string& cls) {
    i64 end = 0;
    for (const auto& [off, mi] : s.frames.struct_map(cls)) end = std::max(end, off + mi.size);
    return end;
}

// HELPER_CLASS_DESIGN 4.2 / 4.3.1: a helper's Execute lifted on its caller's frame.
struct ExecuteRun {
    std::vector<std::pair<i64, Slot>> stores;   // offsets relative to self, merged over the paths
};
struct NestGuard {
    std::vector<std::string> in_progress;
    int                      depth = 0;
};
using ExecMemoKey = std::tuple<std::string, i64, std::vector<std::tuple<i64, i64, Id>>>;
using ExecMemo = std::map<ExecMemoKey, ExecuteRun>;
struct StoresMode {
    std::string cls;
    i64         self = 0, size = 0, entry_sp = 0;
};
enum class Window : u8 { Range, Scratch, Home, Outside };

// A logging divide at `rva` that stock runs only where `cond` is `holds`.
using DivideGuard = std::tuple<u32, Id, bool>;
// The walk found such divides: it is run again with them guarded.
struct GuardDivides {
    std::set<DivideGuard> add;
};

class BodyLifter {
public:
    BodyLifter(Script& s, Values& v) : s_(s), V(v) {}

    std::vector<Id>                                  pulls;    // output leaves and logging realdivs, in the order the body runs them
    std::map<std::string, std::optional<std::string>> inputs;  // "node|member" -> the DAG an engine input holds
    std::optional<u32>                               inlined_float_arg;   // the literal an inlining caller gives the float argument
    std::set<DivideGuard>                            guards;   // divides whose divisor is 1 off their arm
    bool                                             lane0_merge = false;   // see lane0_select
    bool                                             joined = false;   // see run_reading

    Result run(const std::string& proc, const DstType& dst);
    std::map<u64, Id> log_arguments;   // log_argument_key -> the value printed; kNone where two paths print different ones
    std::set<std::string> single_lane_inputs;   // keys of `inputs` that are one number and take one lane of a vector output
    std::string serialise(Id result, const std::unordered_set<Id>& also_evaluated = {}, const EvaluationTrail* trail = nullptr) const;
    std::multimap<std::size_t, std::string> repeated_evaluations(const std::vector<Id>& leaves, const EvaluationTrail& trail) const;
    std::unordered_set<Id> leaves_that_settle_order(const std::vector<Id>& lanes) const;
    std::map<std::string, std::vector<std::string>> input_orders() const;
    void check_value(Id v) const;
    bool inputs_hold_divides() const;
    bool reads_unknown_lane(const Result& r) const;
    bool returns_vector_argument(const Result& r, const DstType& dst) const;
    Id branch_condition(Id result);
    std::optional<std::vector<std::string>> lane_pull_order(const Result& r) const;
    bool lanes_log_apart(const Result& r, bool shared_ok = false) const;
    struct UnreadEngineNodes {
        std::vector<Id>            pulled;     // the first output leaf the body pulls of each, in pull order
        std::optional<std::string> unpulled;   // one it evaluates without pulling any output, which no leaf names
    };
    UnreadEngineNodes unread_engine_nodes(const Result& r) const;

    ExecuteRun run_execute(const std::string& cls, const State& caller, i64 self_off, NestGuard& guard);
    ExecuteRun run_execute_standalone(const std::string& cls);
    i64        struct_size(const std::string& cls) { return struct_size_of(s_, cls); }
    std::string member_at(const std::string& cls, i64 rel);
    std::string probe_home_erase();

private:
    std::optional<StoresMode> stores_;    // set while this lifter runs a helper's Execute in "stores" mode
    NestGuard*                guard_ = nullptr;   // the top-level lifter's, passed into each nested one
    NestGuard                 own_guard_;
    ExecMemo*                 memo_ = nullptr;
    ExecMemo                  own_memo_;
    NestGuard& guard() { return guard_ ? *guard_ : own_guard_; }
    ExecMemo&  memo() { return memo_ ? *memo_ : own_memo_; }
    Window     window_of(i64 off, i64 size) const;
    std::vector<int> clobbered_by(u32 rva, const std::string& name) const;
    Id radmath_clamp(Id x, Id lo, Id hi);
    std::optional<u32> writes_of(u32 rva, const std::string& name, std::set<u32>& visiting) const;
    ExecuteRun nested_run(const std::string& cls, State entry, i64 self_off, i64 entry_sp, NestGuard& guard);
    void       call_nested_execute(State& st, const Ins& i, const std::vector<std::string>& classes, const std::string& site = {});
    void       write_back(State& st, i64 self_off, i64 entry_sp, const ExecuteRun& run, const std::string& site = {}, const std::string& cls = {});
    Slot       observed_output(const std::string& key, Slot slot, bool closes_text = false);
    bool       closes_constant_text(const State& st, i64 self_off, const ExecuteRun& run, const std::string& cls, i64 rel);
    Result     stores_result(State& st);
    Places     merge_range(Id c, const Places& a, const Places& b);

    Script&                         s_;
    Values&                         V;
    std::vector<Ins>                ins_;
    std::unordered_map<u32, std::size_t> a2i_;
    std::map<std::size_t, std::optional<std::size_t>> meets_;   // meeting_point's answers for ins_
    std::set<std::size_t>           joining_;   // the branches a joined walk is inside the arms of
    std::set<i64>                   copied_;
    DstType                         dst_;
    int                             paths_ = 0, steps_ = 0;
    int                             skipped_paths_ = 0;   // the paths probe_past_test took on the way here: they leave the way a straight line
    Id                              caller_text_ = kNone;    // what an "argtext" pointer addresses
    Id                              caller_float_ = kNone;   // the constant the caller passes in xmm1: an engine input may hold it whole
    std::map<i64, Id>               caller_lanes_;           // what an "arglanes" pointer addresses, by offset
    std::string                     proc_;
    int                             depth_ = 0;              // nesting of inlined expression calls
    std::vector<Id>                 divides_;                // logging realdivs the walk ran, every arm's
    std::vector<std::optional<u32>> divide_sites_;           // each one's divide instruction; none for an inlined callee's
    std::vector<std::pair<Id, bool>> path_;                  // the forks above here: condition, whether it holds
    std::optional<u32>              lambda_site_;            // the call a lambda is walked in place from: frame places are named as of it
    std::optional<std::pair<u32, int>> probe_;                // a caller probe stops at a call to this rva, reading this register
    std::optional<EngineSlot>  slot_probe_;    // ... or at this engine call, reading this slot of its input block
    std::optional<std::pair<std::string, int>> engine_call_;   // the function__ call record_inputs runs for
    std::map<std::string, int> engine_calls_;  // function__ -> calls so far
    std::map<i64, EngineSlot>  farg_slots_;    // frame offset -> the engine input slot the float argument went to
    std::vector<std::string>   evaluated_;     // engine nodes, in the order the body first evaluates them
    std::map<std::string, std::set<std::string>> engine_reads_;   // engine node -> the nodes whose outputs its inputs hold
    struct InputReads {
        std::set<std::string> nodes;
        bool                  computed = false;   // by an operator, not a plain copy
    };
    std::map<std::string, std::map<std::string, InputReads>> input_reads_;   // the same, input by input
    bool add_upstream(const std::string& node, std::set<std::size_t>& evaluations) const;
    std::map<std::string, std::set<std::string>> callee_reads_;   // the same, recorded by the accessors the body calls
    std::vector<Id> leaf_order(const std::unordered_set<Id>& reached) const;

    // value constructors
    Id C(T t, u64 v) { return V.make(Node{K::Const, t, {}, v & mask_of(t)}); }
    Id ptr(std::string kind, i64 off = 0) { return V.make(Node{K::Ptr, T::P, std::move(kind), 0, off}); }
    Id op(std::string name, T t, std::vector<Id> args) { return V.make(Node{K::Op, t, std::move(name), 0, 0, std::move(args)}); }
    Id leaf(T t, std::string text) { return V.make(Node{K::Leaf, t, std::move(text)}); }
    Id psel_node(Id c, Id a, Id b) { return V.make(Node{K::Psel, T::PP, {}, 0, 0, {c, a, b}}); }
    Id lowb(Id b) { return V.make(Node{K::Lowb, T::LowB, {}, 0, 0, {b}}); }
    Id lowc(u64 v) { return V.make(Node{K::Lowc, T::LowC, {}, v}); }
    Id pack(std::vector<std::pair<i64, Id>> parts) {
        Node n{K::Pack, T::X};
        for (const auto& [off, v] : parts) {
            n.lanes.push_back(off);
            n.args.push_back(v);
        }
        return V.make(std::move(n));
    }

    bool is_c(Id v) const { return v != kNone && V[v].k == K::Const; }
    bool is_op(Id v, std::string_view name) const { return v != kNone && V[v].k == K::Op && V[v].s == name; }
    T    type(Id v) const { return V[v].t; }
    bool typed(Id v, T t) const { return v != kNone && V[v].t == t; }
    bool is_ptr(Id v) const { return typed(v, T::P); }
    Id   lane0(Id pk) const {
        const Node& n = V[pk];
        for (std::size_t k = 0; k < n.lanes.size(); ++k)
            if (n.lanes[k] == 0) return n.args[k];
        return kNone;
    }

    Id as_bool(Id v);
    Id b2i(Id b) { return is_c(b) ? C(T::I, V[b].c) : op("b2i", T::I, {b}); }
    Id notb(Id b) {
        if (is_c(b)) return C(T::B, 1 - V[b].c);
        if (is_op(b, "not")) return V[b].args[0];
        return op("not", T::B, {b});
    }
    Id sel(Id c, Id a, Id b);
    Id pick(Id c, Id a, Id b);
    Id select_low_byte(Id v);
    Id byte_bool(Id v);
    Id psel(Id c, Id a, Id b) {
        if (a == kNone || b == kNone) return kNone;
        return a == b ? a : psel_node(c, a, b);
    }
    Id padd(Id x, Id y);
    Id psub(Id a, Id b);
    Id iop(std::string_view name, Id a, Id b, T t = T::I);
    Id icmp(std::string name, Id a, Id b);
    Id cond(const std::optional<Flags>& flags, std::string cc);
    Id lane_float(Id v) {
        if (v != kNone && is_c(v) && type(v) == T::I) return leaf(T::F, "f " + hex_text(V[v].c, 8));
        return v;
    }

    // memory and registers
    Id   address(const State& st, const Ins& i, const Opnd& m);
    Id   frame_table_place(const State& st, Id base, Id idx, i64 stride);
    Id   add_ptr(Id a, i64 k);
    Id   load(State& st, Id a, i64 size, char want);
    Id   vector_variable_load(i64 off, i64 size, char want);
    Id   actor_piece(Id actor, i64 at, i64 size);
    Id   param_actor_word(i64 at);
    Id   actor_field(Id v);
    Id   actor_word(Id v);
    Id   word_operand(const State& st, const Opnd& o, Id v);
    bool dead_at(std::size_t k, int slot) const;
    std::optional<std::string> const_symbol(u32 rva) const;
    void overwrite(Places& places, i64 off, i64 size);
    void store(State& st, Id a, i64 size, Id v);
    Id   reg(const State& st, ZydisRegister r);
    void set_reg(State& st, ZydisRegister r, Id v);
    Id   read(State& st, const Ins& i, const Opnd& o, i64 size, char want = 'i');
    void write(State& st, const Ins& i, const Opnd& o, Id v, i64 size);

    // execution
    Result exec_from(std::size_t k, State st);
    std::optional<std::size_t> branch_join(std::size_t k) const;
    std::optional<std::size_t> merge_branch(State& st, std::size_t k, Id c);
    Id lane0_select(Id c, Id a, Id b);
    bool run_to(State& st, std::size_t k, std::size_t join);
    std::optional<std::size_t> known_shape(State& st, std::size_t k);
    std::optional<std::size_t> meeting_point(std::size_t k);
    std::vector<std::size_t> successors(std::size_t k) const;
    State merge_states(Id c, const State& taken, const State& fall);
    Places merge_places(Id c, State& taken, State& fall, Places State::*kind);
    bool leaves_for_routine(const Ins& i) const;
    State run_to_return(std::size_t k, State st);
    void call_static(State& st, const Ins& call, u32 rva, const std::string& name);
    std::optional<std::size_t> whole_power_loop(State& st, std::size_t k);
    Id whole_power(Id c, Id a, Id b);
    bool own_accessor_calls_only(const std::string& proc, u32 rva) const;
    struct PopPath {
        std::vector<std::pair<Id, bool>>& path;
        ~PopPath() { path.pop_back(); }
    };
    template <class Run> auto on_arm(Id c, bool holds, Run&& run) {
        path_.emplace_back(c, holds);
        const PopPath pop{path_};
        return run();
    }
    bool is_zero_leaf(Id v) const { return v != kNone && V[v].k == K::Leaf && V[v].s == "f 00000000"; }
    std::optional<float> constant_float(Id v) const;
    bool nonneg_float_leaf(Id v, bool strict) const;
    bool magnitude_of(Id x, Id d) const;
    bool proves_nonzero(Id c, bool holds, Id d) const;
    bool path_proves_nonzero(Id divisor) const;
    bool zero_test_on_arm(Id c, Id divisor, bool taken_arm) const;
    void require_divides_on_both_arms(Id c, std::size_t taken_from, std::size_t fall_from) const;
    std::optional<std::size_t> string_copy_loop(State& st, std::size_t k);
    std::optional<std::size_t> string_compare_loop(State& st, std::size_t k, bool first_bytes_known);
    std::optional<std::size_t> string_length_loop(State& st, std::size_t k);
    std::optional<std::size_t> string_upper_loop(State& st, std::size_t k);
    std::optional<std::size_t> guarded_divide(State& st, std::size_t k);
    bool logs_text(const Ins& i, std::string_view text) const;
    bool reloads_alike_after_call(const Ins& i, const Ins* earlier, bool frame) const;
    Id   text_at(State& st, Id a, i64 bound);
    void record_log_arguments(State& st, const Ins& call);
    std::optional<u64> tested_last(Id index) const;
    Id   scaled_table_place(const State& st, Id base, Id offset);
    void decode_body(u32 rva, u32 end);
    struct CallerArgs {
        Id text      = kNone;   // the constant text passed in the argument slot
        Id float_arg = kNone;   // the float constant loaded into xmm1
        std::map<i64, Id> lanes; // the constant vector lanes the argument slot addresses in the caller's frame
        bool called = false;    // the caller calls the accessor rather than inlining it
    };
    std::map<i64, Id> frame_lanes(State& st, Id a);
    CallerArgs caller_args(const std::string& proc, u32 rva, int slot);
    std::optional<ProbeHit> probe_caller(const std::string& proc, std::optional<std::pair<u32, int>> call,
                                         std::optional<EngineSlot> slot);
    void probe_past_test(std::size_t k, const State& st);
    bool probe_past_output(State& st, const Ins& i, const std::string& name);
    std::optional<u32> inlined_caller_float(const std::string& proc, const EngineSlot& slot);
    void record_inputs(State& st, const Ins& i, Id blk);
    std::optional<i64> actor_param_copy(const Places& places, i64 off);
    void put_output(State& st, i64 off, const std::string& node, const std::string& member, const StructMember& info);
    void call_inline_execute(State& st, const Ins& i, const std::vector<std::string>& classes);
    Id frame_piece(State& st, i64 off, i64 size, char want);
    Id constant_piece(const Places& places, i64 off, i64 size, char want);
    void call_real4_lerp(State& st);
    void construct_engine_node(State& st, const Ins& i, const std::string& cls);
    EngineInputs merge_inputs(Id c, const EngineInputs& taken, const EngineInputs& fall);
    void finish_inputs(const EngineInputs& merged);
    std::vector<Id> input_values_;   // the values finish_inputs recorded
    std::set<std::string> recordable_inputs_;   // keys some path set to an operator, text or parameter
    std::size_t target(const Ins& i) const;
    std::optional<std::string> tail_jump_expression(const Ins& i) const;
    Id     ret_lane(const State& st, i64 off);
    Result result(State& st);
    void step(State& st, const Ins& i);
    Id   lea_int(const State& st, const Opnd& m);
    void alu(State& st, const Ins& i, const std::string& m);
    void logic_ps(State& st, const Ins& i, const std::string& m);
    void call(State& st, const Ins& i);
    void call_expression(State& st, const std::string& name, const DstType& callee_type);
    void call_lambda(State& st, const Ins& call, const std::string& name);
    u32 place_rva(const Ins& i) const { return lambda_site_ ? *lambda_site_ : i.rva; }

    void leaves(Id v, std::unordered_set<Id>& out, std::unordered_set<Id>& seen) const;
    bool reads_engine(Id v) const;
};

Id BodyLifter::as_bool(Id v) {
    if (v == kNone) return kNone;
    const Node& n = V[v];
    if (n.t == T::B) return v;
    if (n.t == T::LowB) return n.args[0];
    if (n.t == T::LowC) return C(T::B, n.c ? 1 : 0);
    if (n.k == K::Op && n.s == "b2i") return n.args[0];
    if (n.k == K::Op && n.s == "sel" && n.t == T::I) {   // cmov between two flags held as ints
        const Id c = n.args[0], x = n.args[1], y = n.args[2];
        const Id a = as_bool(x), b = as_bool(y);
        return a != kNone && b != kNone ? sel(c, a, b) : kNone;
    }
    if (n.k == K::Const) return C(T::B, n.c & 0xFF ? 1 : 0);
    return kNone;
}

// The truth in a register's low byte when that byte is 0 or 1 (a stored flag or a constant), or kNone.
Id BodyLifter::byte_bool(Id v) {
    const Node& n = V[v];
    if (n.t == T::LowB) return n.args[0];
    if (n.t == T::LowC || n.k == K::Const) return (n.c & 0xFF) <= 1 ? C(T::B, n.c & 0xFF) : kNone;
    if (n.k == K::Op && n.s == "b2i") return n.args[0];
    if (n.k == K::Op && n.s == "sel" && n.t == T::I && !lift_kind_off("op_byte_bool_select")) {   // a select of 0/1 bytes
        const Id c = n.args[0], a = n.args[1], b = n.args[2];   // V grows below
        const Id x = byte_bool(a), y = byte_bool(b);
        return x == kNone || y == kNone ? kNone : sel(c, x, y);
    }
    return kNone;
}

// A select the body computes (a cmov, a load through a cmov'd place). Where both arms agree, stock still
// evaluates the condition's engine nodes (961fcc53's Select of the function's own parameter on IsDev), so
// the select stays; a branch merge's untouched registers go through sel and fold.
// The flag an execute body returning Branch pins selects on, a select of pins becoming a select of flags, else kNone.
Id BodyLifter::branch_condition(Id result) {
    if (result == kNone) return kNone;
    if (is_c(result)) {
        if (V[result].c == kBranchPinTrue) return C(T::B, 1);
        if (V[result].c == kBranchPinFalse) return C(T::B, 0);
        return kNone;
    }
    const Node n = V[result];   // a copy: the recursion grows V
    if (n.k != K::Op || n.s != "sel" || n.args.size() != 3 || type(n.args[0]) != T::B) return kNone;
    const Id c = n.args[0];
    const Id a = branch_condition(n.args[1]);
    const Id b = branch_condition(n.args[2]);
    if (a == kNone || b == kNone) return kNone;
    if (is_c(a) && is_c(b) && V[a].c != V[b].c) return V[a].c ? c : notb(c);
    return sel(c, a, b);
}

Id BodyLifter::pick(Id c, Id a, Id b) {
    const T t = a == kNone ? T::X : type(a);
    if (a != b || !(t == T::F || t == T::I || t == T::Q || t == T::B || t == T::S) || !reads_engine(c) ||
        lift_kind_off("op_select_engine_condition"))
        return sel(c, a, b);
    return op("sel", t, {c, a, b});
}

Id BodyLifter::sel(Id c, Id a, Id b) {
    if (a == b) return a;
    if (is_c(c)) return V[c].c ? a : b;
    if (a != kNone && b != kNone && type(a) == T::P && type(b) == T::P) return psel_node(c, a, b);
    // a real2 picked by cmov between two frame places, then copied out as one qword; one stored as two immediate
    // dwords reads back as a whole constant (d7c76b8b's 6913791e)
    const auto constant_pair = [&](Id v, Id other) {
        const bool pair = v != kNone && other != kNone && V[v].k == K::Const && type(v) == T::Q && V[other].k == K::Pack &&
                          V[other].lanes == std::vector<i64>{0, 4} && !lift_kind_off("op_pack_select_constant");
        if (!pair) return v;
        const u64 bits = V[v].c;
        return pack({{0, C(T::I, bits & 0xFFFFFFFFull)}, {4, C(T::I, bits >> 32)}});
    };
    a = constant_pair(a, b);
    b = constant_pair(b, a);
    if (a != kNone && b != kNone && V[a].k == K::Pack && V[b].k == K::Pack && !lift_kind_off("op_pack_select")) {
        const Node x = V[a], y = V[b];
        if (x.lanes != y.lanes) return kNone;
        std::vector<std::pair<i64, Id>> lanes;
        for (std::size_t k = 0; k < x.lanes.size(); ++k) {
            Id u = x.args[k], w = y.args[k];
            if (u != kNone && w != kNone && type(u) != type(w)) u = lane_float(u), w = lane_float(w);
            const Id v = sel(c, u, w);
            if (v == kNone) return kNone;
            lanes.emplace_back(x.lanes[k], v);
        }
        return pack(std::move(lanes));
    }
    // the same piece of two whole actors, picked by cmov between their frame places: that piece of the picked actor
    if (a != kNone && b != kNone && V[a].k == K::Achunk && V[b].k == K::Achunk && V[a].off == V[b].off && V[a].c == V[b].c &&
        !lift_kind_off("op_actor_select"))
        return V.make(Node{K::Achunk, T::X, {}, V[a].c, V[a].off, {op("sel", T::A, {c, V[a].args[0], V[b].args[0]})}});
    const auto low_byte = [&](Id v) { return type(v) == T::LowB || type(v) == T::LowC; };
    if (a != kNone && b != kNone && (low_byte(a) || low_byte(b)) && !lift_kind_off("op_low_byte_merge")) {
        const Id x = byte_bool(a), y = byte_bool(b);
        if (x == kNone || y == kNone) return kNone;
        const Id s = sel(c, x, y);
        return is_c(s) ? lowc(V[s].c) : lowb(s);
    }
    if (a == kNone || b == kNone || type(a) != type(b)) return kNone;
    const T t = type(a);
    if (t != T::F && t != T::I && t != T::Q && t != T::B && t != T::S) return kNone;
    if (joined && t == T::F) {
        if (const Id power = whole_power(c, a, b); power != kNone) return power;
    }
    // two paths into one division: the dividend is picked, since dividing on the path not taken can fault
    const Node x = V[a], y = V[b];
    if (x.k == K::Op && y.k == K::Op && x.s == y.s && (x.s == "idiv" || x.s == "irem") && x.args[1] == y.args[1] && !lift_kind_off("op_divide_picked"))
        return op(x.s, t, {sel(c, x.args[0], y.args[0]), x.args[1]});
    return op("sel", t, {c, a, b});
}

Id BodyLifter::padd(Id x, Id y) {
    if (x == kNone || y == kNone) return kNone;
    const Node X = V[x], Y = V[y];
    if (X.k == K::Psel && Y.k == K::Psel && X.args[0] == Y.args[0])
        return psel(X.args[0], padd(X.args[1], Y.args[1]), padd(X.args[2], Y.args[2]));
    if (X.k == K::Psel) return psel(X.args[0], padd(X.args[1], y), padd(X.args[2], y));
    if (Y.k == K::Psel) return psel(Y.args[0], padd(x, Y.args[1]), padd(x, Y.args[2]));
    if (Y.k == K::Pdiff) std::swap(x, y);
    if (V[x].k == K::Pdiff) {
        const Node a = V[V[x].args[0]], b = V[V[x].args[1]];
        const Node& yn = V[y];
        return yn.t == T::P && yn.s == b.s ? ptr(a.s, a.off + yn.off - b.off) : kNone;
    }
    if (is_c(x) && type(y) == T::P) std::swap(x, y);
    if (type(x) == T::P && is_c(y)) return ptr(V[x].s, V[x].off + static_cast<i64>(V[y].c));
    if (is_c(x) && is_c(y)) return C(T::Q, V[x].c + V[y].c);
    return kNone;
}

Id BodyLifter::psub(Id a, Id b) {
    if (a == kNone || b == kNone) return kNone;
    if (V[b].k == K::Psel) {
        const Node bn = V[b];
        return psel(bn.args[0], psub(a, bn.args[1]), psub(a, bn.args[2]));
    }
    if (type(a) == T::P && type(b) == T::P && V[a].s == V[b].s) return C(T::Q, static_cast<u64>(V[a].off - V[b].off));
    if (type(a) == T::P && type(b) == T::P) return V.make(Node{K::Pdiff, T::PD, {}, 0, 0, {a, b}});
    return kNone;
}

Id BodyLifter::iop(std::string_view name, Id a, Id b, T t) {
    if (a == kNone || b == kNone) return kNone;
    if (type(a) == T::P && (type(b) == T::I || type(b) == T::Q) && is_c(b) && (name == "iadd" || name == "isub")) {
        const i64 k = static_cast<i64>(V[b].c);
        return ptr(V[a].s, V[a].off + (name == "iadd" ? k : -k));
    }
    if (type(a) != t || type(b) != t) return kNone;
    if (is_c(a) && is_c(b)) {
        const u64 x = V[a].c, y = V[b].c;
        if (name == "iadd") return C(t, x + y);
        if (name == "isub") return C(t, x - y);
        if (name == "imul") return C(t, x * y);
        if (name == "iand") return C(t, x & y);
        if (name == "ior") return C(t, x | y);
        if (name == "ixor") return C(t, x ^ y);
        if (name == "ishl") return C(t, x << (y & 31));
        if (name == "ishr") return C(t, x >> (y & 31));
        if (name == "imulhi") return C(t, static_cast<u64>((signed_of(x, 32) * signed_of(y, 32)) >> 32));
    }
    if (t == T::Q) {
        // a qword select of two constants, offset by a constant (`sbb r, r; add r, K`), is a select of the
        // folded constants: codegen has no qword arithmetic but the editor shows a qword select
        const auto const_select = [&](Id v) { return V[v].k == K::Op && V[v].s == "sel" && is_c(V[v].args[1]) && is_c(V[v].args[2]); };
        const bool foldable = name == "iadd" || name == "isub" || name == "iand" || name == "ior" || name == "ixor";
        if (foldable && !lift_kind_off("op_select_const_fold")) {
            if (const_select(a) && is_c(b)) {
                const Node s = V[a];
                return sel(s.args[0], iop(name, s.args[1], b, t), iop(name, s.args[2], b, t));
            }
            if (is_c(a) && const_select(b)) {
                const Node s = V[b];
                return sel(s.args[0], iop(name, a, s.args[1], t), iop(name, a, s.args[2], t));
            }
        }
        // a clock difference: the graph's game time minus a thread's start time
        if (name == "isub" && !lift_kind_off("op_elapsed_time")) return op("qsub", T::Q, {a, b});
        return kNone;
    }
    return op(std::string(name), T::I, {a, b});
}

Id BodyLifter::icmp(std::string name, Id a, Id b) {
    if (type(a) == T::B) a = b2i(a);
    if (type(b) == T::B) b = b2i(b);
    if (V[a].k == K::Ptr && V[b].k == K::Psel) std::swap(a, b);
    if (V[a].k == K::Psel && V[b].k == K::Ptr && (name == "ieq" || name == "ine") && !lift_kind_off("op_selected_place_compare")) {
        const Node place = V[a];   // a copy: the compares grow V
        const Id taken = icmp(name, place.args[1], b), fall = icmp(name, place.args[2], b);
        return sel(place.args[0], taken, fall);
    }
    if (V[a].k == K::Ptr && V[b].k == K::Ptr && (name == "ieq" || name == "ine")) {
        // a string copy's self-assignment guard: frame, parameter block and execution data are separate
        // allocations, so two places are equal only as the same place
        const bool same = V[a].s == V[b].s && V[a].off == V[b].off;
        return C(T::B, same == (name == "ieq") ? 1 : 0);
    }
    if (type(a) != type(b) || (type(a) != T::I && type(a) != T::Q)) throw Unlifted{"compare of mismatched values"};
    if (is_c(a) && is_c(b)) {
        const int bits = type(a) == T::I ? 32 : 64;
        const u64 x = V[a].c, y = V[b].c;
        const i64 sx = signed_of(x, bits), sy = signed_of(y, bits);
        bool r = false;
        if (name == "ieq") r = x == y;
        else if (name == "ine") r = x != y;
        else if (name == "iugt") r = x > y;
        else if (name == "iuge") r = x >= y;
        else if (name == "iult") r = x < y;
        else if (name == "iule") r = x <= y;
        else if (name == "igt") r = sx > sy;
        else if (name == "ige") r = sx >= sy;
        else if (name == "ilt") r = sx < sy;
        else if (name == "ile") r = sx <= sy;
        return C(T::B, r ? 1 : 0);
    }
    // `0 <u y`, the borrow of neg, is `y != 0`, which an editor operator computes
    if (name == "iult" && is_c(a) && V[a].c == 0) return icmp("ine", b, a);
    if (type(a) == T::Q) {
        if (name != "ieq" && name != "ine") throw Unlifted{"64-bit ordered compare"};
        name = "q" + name;
    }
    return op(std::move(name), T::B, {a, b});
}

const std::map<std::string, std::string, std::less<>> kIntCc{{"e", "ieq"}, {"ne", "ine"}, {"a", "iugt"}, {"ae", "iuge"},
                                                              {"b", "iult"}, {"be", "iule"}, {"g", "igt"}, {"ge", "ige"},
                                                              {"l", "ilt"}, {"le", "ile"}};
const std::map<std::string, std::string, std::less<>> kCcAlias{{"z", "e"},   {"nz", "ne"}, {"nbe", "a"}, {"nb", "ae"},
                                                               {"c", "b"},   {"nae", "b"}, {"nc", "ae"}, {"na", "be"},
                                                               {"nle", "g"}, {"nl", "ge"}, {"nge", "l"}, {"ng", "le"}};

Id BodyLifter::cond(const std::optional<Flags>& flags, std::string cc) {
    if (const auto al = kCcAlias.find(cc); al != kCcAlias.end()) cc = al->second;
    if (!flags) throw Unlifted{"flags not modelled for j/set/cmov " + cc};
    const Id a = flags->a, b = flags->b;
    if (a == kNone || b == kNone) throw Unlifted{"condition over an unknown value"};
    const auto bad = [&]() -> Id { throw Unlifted{"condition code " + cc}; };
    // both sides of a word compare are zero-extended words: equality and the unsigned orders read the same on 32 bits
    if (flags->kind == Flags::Step && (cc == "a" || cc == "ae" || cc == "b" || cc == "be")) return bad();
    if (flags->kind == Flags::Word && cc != "e" && cc != "ne" && cc != "a" && cc != "ae" && cc != "b" && cc != "be") return bad();
    if (flags->kind == Flags::Float) {
        if (type(a) != T::F || type(b) != T::F) throw Unlifted{"float compare of a non-float"};
        // a module routine called with constants takes the arm those constants decide
        if (joined && depth_ != 0 && !lift_kind_off("op_constant_float_compare")) {
            const std::optional<float> x = constant_float(a), y = constant_float(b);
            if (x && y) {
                if (cc == "a") return C(T::B, *x > *y);
                if (cc == "ae") return C(T::B, *x >= *y);
                if (cc == "b") return C(T::B, !(*x >= *y));
                if (cc == "be") return C(T::B, !(*x > *y));
            }
        }
        if (cc == "a") return op("fgt", T::B, {a, b});
        if (cc == "ae") return op("fge", T::B, {a, b});
        if (cc == "b") return notb(op("fge", T::B, {a, b}));
        if (cc == "be") return notb(op("fgt", T::B, {a, b}));
        if (cc == "e") return op("fue", T::B, {a, b});
        if (cc == "ne") return notb(op("fue", T::B, {a, b}));
        if (cc == "p") return op("funo", T::B, {a, b});
        if (cc == "np") return notb(op("funo", T::B, {a, b}));
        return bad();
    }
    if (flags->kind == Flags::Test) {
        Id x;
        if (a == b) {
            const Id ba = as_bool(a);
            if (ba != kNone && (cc == "e" || cc == "ne")) return cc == "e" ? notb(ba) : ba;
            x = a;
        } else {
            x = iop("iand", a, b, type(a) == T::I || type(a) == T::Q ? type(a) : T::I);
        }
        if (x == kNone) throw Unlifted{"test over an unmodelled value"};
        const Id zero = C(type(x), 0);
        if (cc == "e" || cc == "ne") return icmp(kIntCc.find(cc)->second, x, zero);
        if (cc == "s" || cc == "ns") return icmp(cc == "s" ? "ilt" : "ige", x, zero);
        // a logic op clears OF, so the signed conditions read the sign of the result
        if (cc == "g" || cc == "ge" || cc == "l" || cc == "le") return icmp(kIntCc.find(cc)->second, x, zero);
        return bad();
    }
    if ((cc == "s" || cc == "ns") && (type(a) == T::I || type(a) == T::Q) && !lift_kind_off("op_sign_of_difference")) {
        // SF after cmp/sub/neg is the sign of the wrapped difference a - b, which is not a signed a < b
        const T t = type(a);
        const Id d = iop("isub", a, b, t);
        if (d == kNone) return bad();
        return icmp(cc == "s" ? "ilt" : "ige", d, C(t, 0));
    }
    const auto it = kIntCc.find(cc);
    if (it == kIntCc.end()) return bad();
    return icmp(it->second, a, b);
}

Id BodyLifter::add_ptr(Id a, i64 k) {
    if (a == kNone) return kNone;
    const Node n = V[a];
    if (n.k == K::Psel) return psel_node(n.args[0], add_ptr(n.args[1], k), add_ptr(n.args[2], k));
    if (n.t == T::P) return ptr(n.s, n.off + k);
    if (n.k == K::Const) return C(T::Q, n.c + static_cast<u64>(k));
    return kNone;
}

Id BodyLifter::address(const State& st, const Ins& i, const Opnd& m) {
    if (m.base == ZYDIS_REGISTER_RIP) return ptr("rip", static_cast<i64>(i.rva) + i.len + m.disp);
    Id base = m.base != ZYDIS_REGISTER_NONE ? reg(st, m.base) : C(T::Q, 0);
    if (base == kNone) return kNone;
    if (type(base) == T::I && is_c(base)) base = C(T::Q, V[base].c);
    Id addr = base;
    if (m.index != ZYDIS_REGISTER_NONE) {
        Id idx = reg(st, m.index);
        if (m.scale == 1 && idx != kNone) {
            const K ka = V[addr].k, ki = V[idx].k;
            if (ka == K::Psel || ka == K::Pdiff || ki == K::Psel || ki == K::Pdiff) return add_ptr(padd(addr, idx), m.disp);
        }
        if (idx != kNone && type(idx) == T::P && m.scale == 1 && is_c(addr)) std::swap(addr, idx);
        if (idx != kNone && !is_c(idx) && (type(idx) == T::I || type(idx) == T::Q) && V[addr].k == K::Ptr &&
            V[addr].s == "fp" && !lift_kind_off("op_frame_table_index"))
            return frame_table_place(st, add_ptr(addr, m.disp), idx, m.scale);
        if (idx == kNone || !is_c(idx)) return kNone;
        addr = add_ptr(addr, static_cast<i64>(V[idx].c * m.scale));
    }
    return add_ptr(addr, m.disp);
}

// rax = [frame + index*8 + t] behind a bounds check: a table the body built on its own frame, read at a
// bounds-checked index. The place is a select over the table's n slots. The bound must be the live compare
// of this index, so every index the load can see names a slot the body wrote.
Id BodyLifter::frame_table_place(const State& st, Id base, Id idx, i64 stride) {
    if (!st.flags || st.flags->kind != Flags::Int || st.flags->a != idx || !is_c(st.flags->b)) return kNone;
    const u64 last = V[st.flags->b].c;
    if (last == 0 || last > 63) return kNone;
    Id place = kNone;
    for (u64 k = last + 1; k-- > 0;) {
        const i64 off = V[base].off + static_cast<i64>(k) * stride;
        const auto slot = st.frame.find(off);
        const bool halves = stride == 8 && !lift_kind_off("op_name_table_pairs") && slot != st.frame.end() && slot->second.size == 4 && st.frame.contains(off + 4);
        if (slot == st.frame.end() || (slot->second.size != stride && !halves) || slot->second.v == kNone) return kNone;
        const Id here = ptr("fp", off);
        place = place == kNone ? here : psel(icmp("ieq", idx, C(type(idx), k)), here, place);
    }
    return place;
}

// K where the path took `cmp INDEX, K; ja` as not above.
std::optional<u64> BodyLifter::tested_last(Id index) const {
    std::optional<u64> last;
    for (const auto& [test, holds] : path_) {
        if (!holds && is_op(test, "iugt") && V[test].args[0] == index && is_c(V[test].args[1])) last = V[V[test].args[1]].c;
    }
    return last;
}

// `cmp n, last; ja out` earlier on the path, then `shl n, 6; add base, n`: one of the texts the body wrote at
// base, base + 64, ... The place is a select over them.
Id BodyLifter::scaled_table_place(const State& st, Id base, Id offset) {
    if (offset == kNone || V[base].s != "fp" || !is_op(offset, "ishl") || lift_kind_off("op_text_table")) return kNone;
    const Id index = V[offset].args[0], shift = V[offset].args[1];
    if (!is_c(shift) || V[shift].c != 6) return kNone;
    const std::optional<u64> last = tested_last(index);
    if (!last || *last == 0 || *last > 63) return kNone;
    Id place = kNone;
    for (u64 k = *last + 1; k-- > 0;) {
        const i64 off = V[base].off + static_cast<i64>(k) * 64;
        const auto slot = st.frame.find(off);
        if (slot == st.frame.end() || slot->second.v == kNone || type(slot->second.v) != T::S) return kNone;
        const Id here = ptr("fp", off);
        place = place == kNone ? here : psel(icmp("ieq", index, C(type(index), k)), here, place);
    }
    return place;
}

std::optional<std::string> BodyLifter::const_symbol(u32 rva) const {
    for (u32 delta = 0; delta < 64; ++delta) {
        const auto it = s_.rev.find(rva - delta);
        if (it == s_.rev.end()) continue;
        const std::string& nm = it->second;
        if (nm.starts_with("__real@") || nm.starts_with("__xmm@") || nm.starts_with("??_C@") || nm.starts_with("__int64@")) return nm;
        return std::nullopt;
    }
    return std::nullopt;
}

// The parameter block offset a `fparam q <offset>` leaf (a parameter qword the body copied out whole) names.
static std::optional<i64> param_qword_offset(const std::string& s) {
    if (!s.starts_with("fparam q ") || s.size() == 9 || !std::all_of(s.begin() + 9, s.end(), [](char c) { return c >= '0' && c <= '9'; }))
        return std::nullopt;
    return std::stoll(s.substr(9));
}

Id BodyLifter::load(State& st, Id a, i64 size, char want) {
    if (a != kNone && V[a].k == K::Psel) {   // a load through a selected place selects the loads
        const Node n = V[a];
        const Id x = load(st, n.args[1], size, want);
        const Id y = load(st, n.args[2], size, want);
        return pick(n.args[0], x, y);
    }
    if (a == kNone || type(a) != T::P) return kNone;
    const std::string kind = V[a].s;
    const i64 off = V[a].off;
    if (Places* places = st.places(kind)) {
        const auto got = places->find(off);
        if (stores_ && places == &st.frame && got == places->end() && window_of(off, size) == Window::Outside)
            throw Unlifted{stores_->cls + "'s body reads outside its own members"};
        if (got != places->end() && got->second.size == size) return want == 'f' ? lane_float(got->second.v) : got->second.v;
        if (size == 1 && got != places->end() && got->second.v != kNone && type(got->second.v) == T::S && want != 'f')
            return op("s0", T::I, {got->second.v});   // an emptiness test reads a text's first byte
        for (const auto& [start, slot] : *places) {   // a piece of an actor copied out whole is still that actor's
            if (slot.v != kNone && V[slot.v].k == K::Achunk && start <= off && off + size <= start + slot.size)
                return actor_piece(V[slot.v].args[0], V[slot.v].off + off - start, size);
        }
        if (size == 4 && !lift_kind_off("op_vector_lane_follow")) {   // a float lane of a parameter qword the body copied out
            for (const auto& [start, slot] : *places) {
                if (start > off) break;
                if (slot.size != 8 || off + size > start + 8 || slot.v == kNone || V[slot.v].k != K::Leaf) continue;
                if (const std::optional<i64> at = param_qword_offset(V[slot.v].s))
                    return load(st, ptr("params", *at + off - start + (detail::g_mutant_vector_lane_next ? 4 : 0)), size, want);
            }
        }
        if (size == 2) {   // a word of a parameter qword the body copied out
            for (const auto& [start, slot] : *places) {
                if (slot.v == kNone || slot.size != 8 || start > off || off + size > start + 8 || V[slot.v].k != K::Leaf) continue;
                if (const std::optional<i64> at = param_qword_offset(V[slot.v].s)) return param_actor_word(*at + off - start);
            }
        }
        if (size == 4 || size == 8 || size == 16) {   // a piece of a text: copied out whole, it is still that text
            for (const auto& [start, slot] : *places) {
                if (slot.v != kNone && type(slot.v) == T::S && start <= off && off + size <= start + slot.size)
                    return V.make(Node{K::Tchunk, T::X, {}, 0, off - start, {slot.v}});
            }
        }
        if (joined && kind == "fp" && (size == 4 || size == 8 || size == 16)) {
            // ... and so is a text the body wrote byte by byte: a piece of the 64 bytes at its start, whatever follows its end
            for (i64 start = off - 60; start <= off; start += 4) {
                const auto first = places->find(start);
                if (first == places->end() || first->second.size != 1) continue;
                const Id text = text_at(st, ptr("fp", start), 63);
                const i64 length = text == kNone ? 0 : static_cast<i64>(V[text].s.size() - 2) / 2;
                const auto after = places->upper_bound(start + length);
                if (text != kNone && (after == places->end() || after->first >= start + 64))
                    return V.make(Node{K::Tchunk, T::X, {}, 0, off - start, {text}});
            }
        }
        if ((stores_ || joined) && (size == 4 || size == 8))   // a piece of a wider constant store (8 zero bytes over two floats)
            if (const Id piece = constant_piece(*places, off, size, want); piece != kNone) return piece;
        if (size == 8 || size == 16) {
            std::vector<std::pair<i64, Id>> lanes;
            for (i64 k = 0; k < size; k += 4) {
                const auto g = places->find(off + k);
                const bool own = g != places->end() && g->second.size == 4;
                const Id lane = own ? g->second.v : joined && !lift_kind_off("op_constant_lane_piece") ? constant_piece(*places, off + k, 4, 'i') : kNone;
                if (!own && lane == kNone) {
                    if (size != 16 || lift_kind_off("op_asset_element")) return kNone;
                    const Id low = load(st, ptr(kind, off), 8, 'i'), high = load(st, ptr(kind, off + 8), 8, 'i');   // two ids moved as one
                    return typed(low, T::Q) && typed(high, T::Q) ? pack({{0, low}, {8, high}}) : kNone;
                }
                lanes.emplace_back(k, lane);
            }
            // a table of whole numbers copied in by xmm registers, read back one at a time
            if (size == 8 && want == 'i' && is_c(lanes[0].second) && is_c(lanes[1].second) && !lift_kind_off("op_name_table_pairs"))
                return C(T::Q, V[lanes[0].second].c | V[lanes[1].second].c << 32);
            return pack(std::move(lanes));
        }
        return kNone;
    }
    if (kind == "thread") {
        const auto m = s_.exec_thread.find(off);
        if (m == s_.exec_thread.end()) return kNone;
        // the caller reaches the probed call only where no accessor before it asked for a delayed init
        if (joined && probe_ && off == kDelayInit && size == 1) return C(T::I, 0);
        // an inlined random value seeds its hash with the start time's low dword
        if (m->second.name == "starttime" && size == 4 && want != 'f') return leaf(T::I, "thread starttime");
        // a for loop's body thread carries the loop's index here
        if (m->second.name == "iteratorcount" && size == 4 && want != 'f') return leaf(T::I, "thread iteratorcount");
        if (size != 8) return kNone;
        if (m->second.name == "sourceactor" && want != 'f' && !lift_kind_off("op_event_sender")) return leaf(T::Q, "qthread sourceactor");
        // EXECUTION_THREAD's game-time stamps, read whole: an elapsed time's start
        static constexpr std::string_view kClocks[] = {"spawntime", "timelinestarttime", "starttime", "endtime"};
        if (want != 'f' && std::ranges::find(kClocks, m->second.name) != std::end(kClocks) && !lift_kind_off("op_elapsed_time"))
            return leaf(T::Q, "qthread " + m->second.name);
        return m->second.name == "graph" ? ptr("graph") : m->second.name == "functioncalldata" ? ptr("params") : kNone;
    }
    if (kind == "arglanes") {   // the caller's vector literal, read lane by lane or whole
        std::vector<std::pair<i64, Id>> lanes;
        for (i64 k = 0; k < size; k += 4) {
            const auto lane = caller_lanes_.find(off + k + (detail::g_mutant_vector_lane_next ? 4 : 0));
            if ((size != 4 && size != 8 && size != 16) || lane == caller_lanes_.end()) return kNone;
            lanes.emplace_back(k, lane->second);
        }
        if (size == 4) return want == 'f' ? lane_float(lanes[0].second) : lanes[0].second;
        return pack(std::move(lanes));
    }
    if (kind == "params") {   // the enclosing function's parameter block: the load width is the parameter's type
        if (size == 2 && want != 'f') return param_actor_word(off);
        char t = want == 'f' && size == 4 ? 'f' : size == 1 ? 'b' : size == 4 ? 'i' : size == 8 ? 'q' : 0;
        if (!t || (want == 'f' && t != 'f')) return kNone;
        const T tt = t == 'f' ? T::F : t == 'b' ? T::B : t == 'i' ? T::I : T::Q;
        return leaf(tt, std::string("fparam ") + t + " " + std::to_string(off));
    }
    if (kind == "graph") {
        const auto m = s_.exec_graph.find(off);
        if (m != s_.exec_graph.end() && (m->second.name == "deltatime" || m->second.name == "gametime") && size == 8)
            return leaf(T::Q, "graph " + m->second.name);
        if (m != s_.exec_graph.end() && m->second.name == "seed" && size == 4 && want != 'f') return leaf(T::I, "graph seed");
        if (m != s_.exec_graph.end() && m->second.name == "shuttingdown" && size == 1 && want != 'f' && !lift_kind_off("op_graph_shutting_down"))
            return leaf(T::B, "graph shuttingdown");
        return m != s_.exec_graph.end() && m->second.name == "data" && size == 8 ? ptr("data") : kNone;
    }
    if (kind == "data") {
        if (auto in = s_.exec_data.upper_bound(off); in != s_.exec_data.begin()) {
            --in;
            const auto& [start, member] = *in;
            if (lower(member.tname) == "actor_var_t" && off + size <= start + member.size && !lift_kind_off("op_actor_field"))
                return actor_piece(leaf(T::A, "var " + member.name), off - start, size);
        }
        const auto m = s_.exec_data.find(off);
        const char t = m != s_.exec_data.end() && m->second.size == size ? member_char(m->second.tname, size) : 0;
        if (t) {   // otherwise not a scalar: maybe a whole real2 moved as one qword
            if (want == 'f' && t != 'f') return kNone;
            const T tt = t == 'f' ? T::F : t == 'b' ? T::B : t == 'i' ? T::I : t == 'q' ? T::Q : T::S;
            return leaf(tt, "var " + m->second.name);
        }
        return vector_variable_load(off, size, want);
    }
    if (kind == "rip") {
        if (off < 0 || off > 0xFFFFFFFF || !const_symbol(static_cast<u32>(off))) return kNone;
        const std::vector<u8> raw = s_.read_rva(static_cast<u32>(off), static_cast<std::size_t>(size));
        if (raw.empty() || static_cast<i64>(raw.size()) < size) return kNone;
        u64 v = 0;
        for (i64 k = std::min<i64>(size, 8) - 1; k >= 0; --k) v = (v << 8) | raw[static_cast<std::size_t>(k)];
        if (want == 'f') return size == 4 ? leaf(T::F, "f " + hex_text(v, 8)) : kNone;
        if (want == 'x') return V.make(Node{K::Xmm, T::X, std::string(raw.begin(), raw.end())});
        if (size == 16 || want == 'l') {
            std::vector<std::pair<i64, Id>> lanes;
            for (i64 k = 0; k + 4 <= size; k += 4) {
                const auto at = static_cast<std::size_t>(k);
                const u64 lane = raw[at] | raw[at + 1] << 8 | raw[at + 2] << 16 | static_cast<u64>(raw[at + 3]) << 24;
                lanes.emplace_back(k, C(T::I, lane));
            }
            return pack(std::move(lanes));
        }
        return C(size == 8 ? T::Q : T::I, v);
    }
    return kNone;
}

// The bytes [at, at + size) of an actor_var_t {i64 gamespace; int idx; int genidx; i64 nodeid}: a word at +8,
// +10 or +12 as a zero-extended word or a word compare reads it, else a chunk. A chunk is only moved (a whole copy
// into an engine input stays the data-edge lift's variable edge) until a compare reads it as a field (actor_field).
Id BodyLifter::actor_piece(Id actor, i64 at, i64 size) {
    const bool words = !lift_kind_off("op_actor_words");
    if (size == 2 && (at == 8 || (words && (at == 10 || at == 12)))) return op("aw" + std::to_string(at), T::I, {actor});
    if (at >= 0 && at + size <= 24 && (size == 4 || size == 8 || (words && size == 16)))
        return V.make(Node{K::Achunk, T::X, {}, static_cast<u64>(size), at, {actor}});
    return kNone;
}

// No parameter type is 16 bits wide, so a word of the parameter block at `at` is a word of an actor parameter: of
// its second qword {int idx; int genidx}, the one an actor's words are read from. Actors sit at 8-byte offsets.
Id BodyLifter::param_actor_word(i64 at) {
    const i64 within = at % 8, base = at - within - 8;
    if (lift_kind_off("op_param_actor_word") || base < 0 || within % 2 != 0 || within > 4) return kNone;
    return actor_piece(leaf(T::A, "fparam a " + std::to_string(base)), 8 + within, 2);
}

// A compare reads an actor chunk as its gamespace or its nodeid qword.
Id BodyLifter::actor_field(Id v) {
    if (v == kNone || V[v].k != K::Achunk) return v;
    if (V[v].c != 8 || (V[v].off != 0 && (V[v].off != 16 || lift_kind_off("op_actor_words")))) return kNone;
    return op(V[v].off == 0 ? "aq0" : "aq16", T::Q, {V[v].args[0]});
}

// The low word of a register holding an actor chunk or one of its words, as `ax` or `r8w` reads it.
Id BodyLifter::actor_word(Id v) {
    if (v == kNone || lift_kind_off("op_actor_words")) return kNone;
    if (V[v].k == K::Achunk) return actor_piece(V[v].args[0], V[v].off, 2);
    return is_actor_word(V[v]) ? v : kNone;
}

Id BodyLifter::word_operand(const State& st, const Opnd& o, Id v) {
    if (is_c(v)) return C(T::I, V[v].c & 0xFFFF);
    if (v == kNone && o.type == Opnd::Reg) return actor_word(st.regs[static_cast<std::size_t>(gpr(o.reg).slot)]);
    return v != kNone && is_actor_word(V[v]) ? v : kNone;
}

// True when every path from instruction k writes the general register in SLOT whole before anything reads it,
// or returns with it not rax (oplift.py dead_at). A jump it cannot follow counts as a read.
bool BodyLifter::dead_at(std::size_t k, int slot) const {
    std::vector<std::size_t> todo{k};
    std::vector<bool> seen(ins_.size());
    while (!todo.empty()) {
        const std::size_t n = todo.back();
        todo.pop_back();
        if (n >= ins_.size()) return false;
        if (seen[n]) continue;
        seen[n] = true;
        const Ins& i = ins_[n];
        if (i.mn == "ret") {
            if (slot == kRax) return false;
            continue;
        }
        if (i.mn.starts_with('j')) {
            if (i.ops.empty() || i.ops[0].type != Opnd::Imm) return false;
            const auto to = a2i_.find(static_cast<u32>(i.ops[0].imm));
            if (to == a2i_.end()) return false;
            todo.push_back(to->second);
            if (i.mn != "jmp") todo.push_back(n + 1);
            continue;
        }
        const RegEffect e = register_effect(i, slot);
        if (e == RegEffect::Read) return false;
        if (e == RegEffect::None) todo.push_back(n + 1);
    }
    return true;
}

// A load inside a float-vector variable reads its components: `var <member>.<axis>` per 4-byte lane.
Id BodyLifter::vector_variable_load(i64 off, i64 size, char want) {
    if (lift_kind_off("op_vector_variable_read")) return kNone;
    auto m = s_.exec_data.upper_bound(off);
    if (m == s_.exec_data.begin()) return kNone;
    --m;
    const auto& [start, member] = *m;
    if (off >= start + member.size) return kNone;
    if (lower(member.tname) == "assetelement_t" && !lift_kind_off("op_asset_element")) {
        for (const auto& [k, name] : asset_element_parts())
            if (off == start + k && size == 8) return leaf(T::Q, "var " + member.name + "." + name);
        return kNone;
    }
    std::map<i64, std::string> axis;
    for (const auto& [k, name] : s_.vector_components(member.tname)) axis.emplace(start + k, name);
    if (axis.empty()) return kNone;
    const auto component = [&](i64 at) { return leaf(T::F, "var " + member.name + "." + axis.at(at)); };
    if (size == 4 && want != 'l') return axis.contains(off) ? component(off) : kNone;
    if (size != 8 && size != 16) return kNone;
    std::vector<std::pair<i64, Id>> lanes;
    for (i64 k = 0; k < size; k += 4)
        if (axis.contains(off + k)) lanes.emplace_back(k, component(off + k));
    return lanes.empty() ? kNone : pack(std::move(lanes));
}

// Forgets the places a store of `size` bytes at `off` covers, but keeps the bytes of a constant it does not cover.
void BodyLifter::overwrite(Places& places, i64 off, i64 size) {
    std::vector<std::pair<i64, Slot>> kept;
    for (auto it = places.begin(); it != places.end();) {
        const i64 start = it->first;
        const Slot slot = it->second;
        if (!(start < off + size && off < start + slot.size)) {
            ++it;
            continue;
        }
        it = places.erase(it);
        if (!is_c(slot.v) || slot.size > 8 || lift_kind_off("op_const_store_remainder")) continue;
        const auto piece = [&](i64 from, i64 to) {
            const u64 bits = V[slot.v].c >> (8 * (from - start));   // a piece is narrower than its 8-byte-at-most slot
            kept.push_back({from, {to - from, C(T::I, bits & ((u64{1} << (8 * (to - from))) - 1))}});
        };
        if (start < off) piece(start, off);
        if (off + size < start + slot.size) piece(off + size, start + slot.size);
    }
    for (const auto& [at, slot] : kept) places[at] = slot;
}

void BodyLifter::store(State& st, Id a, i64 size, Id v) {
    if (a == kNone || type(a) != T::P) throw Unlifted{"store through an unknown address"};
    Places* places = st.places(V[a].s);
    if (!places) throw Unlifted{"store outside the frame (" + V[a].s + ")"};
    const i64 off = V[a].off;
    if (stores_ && places == &st.frame) {
        const Window w = window_of(off, size);
        if ((w == Window::Outside || (w == Window::Home && detail::g_mutant_helper_home_refused)) &&
            !detail::g_mutant_helper_drop_outside)
            throw Unlifted{stores_->cls + "'s body writes outside its own members"};
        if (w == Window::Home) s_.home_stores[stores_->cls].insert(off - stores_->entry_sp);
    }
    overwrite(*places, off, size);
    if (v != kNone && V[v].k == K::Pack) {
        const Node n = V[v];
        for (std::size_t k = 0; k < n.lanes.size(); ++k) {
            if (n.lanes[k] < size) (*places)[off + n.lanes[k]] = {typed(n.args[k], T::Q) ? 8 : 4, n.args[k]};
        }
        return;
    }
    if (v != kNone && type(v) == T::F && size == 16) size = 4;   // a float in lane 0, the rest unknown
    (*places)[off] = {size, v};
}

Id BodyLifter::reg(const State& st, ZydisRegister r) {
    if (is_xmm(r)) return st.regs[static_cast<std::size_t>(kXmm0 + (r - ZYDIS_REGISTER_XMM0))];
    if (ZydisRegisterGetClass(r) == ZYDIS_REGCLASS_XMM || ZydisRegisterGetClass(r) == ZYDIS_REGCLASS_YMM) {
        throw LifterError{std::string("KeyError: ") + ZydisRegisterGetString(r)};
    }
    const Gpr g = gpr(r);
    const Id v = st.regs[static_cast<std::size_t>(g.slot)];
    if (v == kNone) return kNone;
    if (g.width == 8) return v;
    const Node& n = V[v];
    if (g.width == 4) {
        if (n.k == K::Const) return C(T::I, n.c);
        if (n.t == T::I || n.t == T::B || (n.k == K::Op && n.s == "b2i")) return n.t == T::I ? v : kNone;
        // a float lane or a dword of a text moved through a GPR
        return n.t == T::F || n.k == K::Tchunk ? v : kNone;
    }
    // a word register is read only as a constant's low half (MSVC zeroes edi and stores di)
    if (g.width == 2) return n.k == K::Const ? C(T::I, n.c & 0xFFFF) : kNone;
    if (n.k == K::Const) return C(T::I, n.c & 0xFF);
    if (const Id b = as_bool(v); b != kNone) return lowb(b);
    if (V[v].t == T::I) return iop("iand", v, C(T::I, 0xFF));
    return lift_kind_off("op_select_low_byte") ? kNone : select_low_byte(v);
}

// The low byte of a register that held a constant and had it set on two arms (0 / 1).
Id BodyLifter::select_low_byte(Id v) {
    if (V[v].k == K::Const) return C(T::I, V[v].c & 0xFF);
    if (V[v].k != K::Op || V[v].s != "sel") return kNone;
    const std::vector<Id> args = V[v].args;   // V grows below
    const Id a = select_low_byte(args[1]), b = select_low_byte(args[2]);
    return a == kNone || b == kNone ? kNone : sel(args[0], a, b);
}

void BodyLifter::set_reg(State& st, ZydisRegister r, Id v) {
    if (is_xmm(r)) {
        st.regs[static_cast<std::size_t>(kXmm0 + (r - ZYDIS_REGISTER_XMM0))] = v;
        return;
    }
    const Gpr g = gpr(r);
    Id& slot = st.regs[static_cast<std::size_t>(g.slot)];
    if (g.width == 8) {
        slot = v;
    } else if (g.width == 4) {
        const bool keep = v == kNone || type(v) == T::I || type(v) == T::B || type(v) == T::F || V[v].k == K::Op || V[v].k == K::Tchunk;
        slot = keep ? v : kNone;
        if (v != kNone && type(v) == T::B) slot = b2i(v);
    } else if (g.width == 2) {
        slot = kNone;
    } else {
        const Id old = slot;
        const Id b = v != kNone && (type(v) == T::B || type(v) == T::LowB) ? as_bool(v) : kNone;
        if (b != kNone) {
            slot = is_c(old) && V[old].c == 0 ? b2i(b) : lowb(b);
        } else if (is_c(v) && is_c(old)) {
            slot = C(type(old) == T::Q ? T::Q : T::I, (V[old].c & ~0xFFull) | (V[v].c & 0xFF));
        } else if (is_c(v)) {
            slot = lowc(V[v].c & 0xFF);
        } else {
            slot = kNone;
        }
    }
}

Id BodyLifter::read(State& st, const Ins& i, const Opnd& o, i64 size, char want) {
    if (o.type == Opnd::Reg) {
        const Id v = reg(st, o.reg);
        if (v != kNone && V[v].k == K::Pack && size == 4) {
            const Id lane = lane0(v);
            return want == 'f' ? lane_float(lane) : lane;
        }
        if (v != kNone && V[v].k == K::Lowc) return size == 1 ? C(T::I, V[v].c) : kNone;
        if (v != kNone && V[v].k == K::Lowb) return size == 1 ? v : kNone;
        return v;
    }
    if (o.type == Opnd::Imm) return C(size == 8 ? T::Q : T::I, static_cast<u64>(o.imm));
    if (o.type == Opnd::Mem) return load(st, address(st, i, o), size, want);
    return kNone;
}

void BodyLifter::write(State& st, const Ins& i, const Opnd& o, Id v, i64 size) {
    if (o.type == Opnd::Reg) {
        set_reg(st, o.reg, v);
    } else if (o.type == Opnd::Mem) {
        const Id a = address(st, i, o);
        if (a == kNone && size == 1 && o.index != ZYDIS_REGISTER_NONE && o.base != ZYDIS_REGISTER_NONE) {
            // the terminator a skipped string copy writes at its unknown end: [start + n], or [n + start] with n scaled by 1
            const auto copied_start = [&](ZydisRegister r) {
                const Id at = reg(st, r);
                return at != kNone && type(at) == T::P && V[at].s == "fp" && copied_.contains(V[at].off + o.disp);
            };
            if (copied_start(o.base) || (o.scale == 1 && reg(st, o.base) == kNone && copied_start(o.index))) return;
        }
        store(st, a, size, v);
    } else {
        throw Unlifted{"write to a non-place"};
    }
}

Result BodyLifter::run(const std::string& proc, const DstType& dst) {
    const auto sym = s_.m.symbols().find(proc);
    const std::optional<u32> end = s_.body_end(proc);
    if (sym == s_.m.symbols().end() || !end) throw Unlifted{"no bounds"};
    const u32 rva = sym->second;
    const bool vector = !dst.vector.empty();
    const bool buffered = vector || dst.scalar == 's' || dst.scalar == 'a';
    const int arg_slot = buffered ? kR8 : kRdx;
    // the probe analyses the caller's frame, so it runs before this body's frame map is set
    proc_ = proc;
    const CallerArgs caller = caller_args(proc, rva, arg_slot);
    caller_text_ = caller.text;
    caller_float_ = buffered || lift_kind_off("op_caller_float_input") ? kNone : caller.float_arg;
    caller_lanes_ = buffered && caller.text == kNone ? caller.lanes : std::map<i64, Id>{};
    const BodyFrames::Analysis b = s_.frames.analyse(proc);   // sets the frame map place() reads
    if (!b.err.empty()) throw Unlifted{"frame: " + b.err};
    // MSVC x64 returns a struct wider than 8 bytes through a hidden buffer, whatever the frame map says
    if (vector && dst.vector.size() * 4 <= 8 && !b.buffer_return) throw Unlifted{"vector returned in rax"};
    if (!buffered && b.buffer_return) throw Unlifted{"aggregate return (not a float vector or a text)"};
    decode_body(rva, *end);
    State st;
    st.regs[kRsp] = ptr("fp", b.frame_top);
    // an aggregate is returned through a hidden buffer in rcx, which moves the thread to rdx
    if (buffered) {
        st.regs[kRcx] = ptr("ret");
        st.regs[kRdx] = ptr("thread");
    } else {
        st.regs[kRcx] = ptr("thread");
        // xmm1 is the second argument slot: a scalar accessor that reads it before writing it takes a float
        // argument after the thread, which every stock caller loads with the input's own literal; where the
        // caller's straight line loads a constant, the accessor computes with that constant
        if (!lift_kind_off("op_accessor_float_arg"))
            st.regs[kXmm0 + 1] = caller.float_arg != kNone ? caller.float_arg : leaf(T::F, "farg 1");
        // so is rdx, for a 64-bit argument: each caller loads it with its own input's literal (0e197156's
        // SYMBOLCONCAT value_l), so it stays a leaf even where one caller's straight line loads a constant
        if (!lift_kind_off("op_accessor_symbol_arg")) st.regs[kRdx] = leaf(T::Q, "qarg 1");
    }
    if (caller_text_ != kNone) st.regs[static_cast<std::size_t>(arg_slot)] = ptr("argtext");
    else if (!caller_lanes_.empty()) st.regs[static_cast<std::size_t>(arg_slot)] = ptr("arglanes");
    else if (joined && vector && !dst.ids && !lift_kind_off("uncalled_vector_argument_return")) {   // named, so that a body returning them untouched shows
        for (const auto& [off, lane] : dst.vector) caller_lanes_.emplace(off, leaf(T::F, std::string(kUnknownLane) + std::to_string(off)));
        st.regs[static_cast<std::size_t>(arg_slot)] = ptr("arglanes");
    }
    paths_ = steps_ = skipped_paths_ = 0;
    dst_ = dst;
    Result r = exec_from(0, std::move(st));
    finish_inputs(r.inputs);
    // the call ordinals only line up with the caller's on a straight line
    if (!buffered && caller.float_arg == kNone && !caller.called && paths_ == 1 && farg_slots_.size() == 1 &&
        !lift_kind_off("op_inlined_caller_float_arg")) {
        inlined_float_arg = inlined_caller_float(proc, farg_slots_.begin()->second);
        s_.frames.analyse(proc);   // the probe analysed the caller's frame
    }
    return r;
}

void BodyLifter::decode_body(u32 rva, u32 end) {
    const std::vector<u8> bytes = s_.read_rva(rva, end > rva ? end - rva : 0);
    ins_ = decode_unpadded(bytes, rva);
    a2i_.clear();
    meets_.clear();
    for (std::size_t k = 0; k < ins_.size(); ++k) a2i_.emplace(ins_[k].rva, k);
}

// The constants expression_<id>_<port>'s caller, execute_node_<id>, passes it: MSVC turns an operator's constant
// text input into an argument in `slot` holding a frame copy, and loads a float argument from the input's literal.
// Read only on the caller's straight line.
BodyLifter::CallerArgs BodyLifter::caller_args(const std::string& proc, u32 rva, int slot) {
    const bool want_text = !lift_kind_off("op_caller_text_arg");
    const bool want_float = !lift_kind_off("op_caller_float_arg");
    const bool want_lanes = !lift_kind_off("op_vector_lane_follow");
    if (!want_text && !want_float && !want_lanes) return {};
    const std::optional<ProbeHit> hit = probe_caller(proc, std::make_pair(rva, slot), std::nullopt);
    CallerArgs args;
    if (!hit) return args;
    // the lane switch probes too, but must not change what the text and float switches report
    args.called = want_text || want_float;
    if (want_text && hit->text != kNone && V[hit->text].k == K::Leaf && V[hit->text].s.starts_with("s ")) args.text = hit->text;
    if (want_float && hit->xmm1 != kNone && V[hit->xmm1].k == K::Leaf && V[hit->xmm1].s.starts_with("f ")) args.float_arg = hit->xmm1;
    // any other call site (stop_graph, execute_thread, ...) could pass other lanes, and the lift keeps one copy of the accessor
    if (want_lanes && !hit->lanes.empty() &&
        (s_.code_refs_to(rva) + (detail::g_planted_accessor_caller == proc ? 1 : 0) == 1 || (joined && own_accessor_calls_only(proc, rva))))
        args.lanes = hit->lanes;
    return args;
}

// Accessors of one body are folded to one address: true where every reference to it is the one call an execute_node_<id>
// makes for its own expression_<id>_<port>, so that PROC's caller passes PROC's literal.
bool BodyLifter::own_accessor_calls_only(const std::string& proc, u32 rva) const {
    constexpr std::string_view kPrefix = "expression_";
    if (detail::g_planted_accessor_caller == proc) return false;
    std::map<u32, int> calls;   // execute body -> its references
    for (const auto& [name, at] : s_.m.symbols()) {
        if (at != rva || !name.starts_with(kPrefix)) continue;
        const std::string caller = "execute_node_" + name.substr(kPrefix.size(), name.find('_', kPrefix.size()) - kPrefix.size());
        const auto body = s_.m.symbols().find(caller);
        const std::optional<u32> end = s_.body_end(caller);
        if (body == s_.m.symbols().end() || !end || *end <= body->second) return false;
        int& n = calls[body->second];
        if (n != 0) return false;   // two accessors of one node, or of two nodes with one folded body
        for (const Ins& i : decode_unpadded(s_.read_rva(body->second, *end - body->second), body->second)) {
            if (i.mn == "call" && i.ops[0].type == Opnd::Imm && static_cast<u32>(i.ops[0].imm) == rva) ++n;
        }
        if (n != 1) return false;
    }
    return s_.code_refs_to(rva) == static_cast<int>(calls.size());
}

// The constant 4-byte lanes of a vector the caller built in its frame at `a` (MSVC passes a vector input's literal
// as a pointer to such a copy): the lanes the accessor reads through its argument slot.
std::map<i64, Id> BodyLifter::frame_lanes(State& st, Id a) {
    std::map<i64, Id> lanes;
    if (a == kNone || V[a].k != K::Ptr || V[a].s != "fp") return lanes;
    for (i64 k = 0; k < 16; k += 4) {
        const Id v = frame_piece(st, V[a].off + k, 4, 'i');
        if (is_c(v) || (v != kNone && V[v].k == K::Leaf && type(v) == T::F && V[v].s.starts_with("f "))) lanes.emplace(k, v);
    }
    return lanes;
}

// Walks expression_<id>_<port>'s caller, execute_node_<id>, until it reaches the probed call or engine slot.
std::optional<ProbeHit> BodyLifter::probe_caller(const std::string& proc, std::optional<std::pair<u32, int>> call,
                                                 std::optional<EngineSlot> slot) {
    constexpr std::string_view kPrefix = "expression_";
    if (!proc.starts_with(kPrefix)) return std::nullopt;
    const std::size_t cut = proc.find('_', kPrefix.size());
    if (cut == std::string::npos) return std::nullopt;
    const std::string caller = "execute_node_" + proc.substr(kPrefix.size(), cut - kPrefix.size());
    const auto sym = s_.m.symbols().find(caller);
    const std::optional<u32> end = s_.body_end(caller);
    if (sym == s_.m.symbols().end() || !end) return std::nullopt;
    ProbeKey key{caller, call, slot, lane0_merge, joined};
    if (const auto known = s_.probes.find(key); known != s_.probes.end()) return known->second;
    const BodyFrames::Analysis b = s_.frames.analyse(caller);
    if (!b.err.empty()) return std::nullopt;
    BodyLifter probe(s_, V);
    probe.probe_ = std::move(call);
    probe.slot_probe_ = std::move(slot);
    probe.lane0_merge = lane0_merge;
    probe.joined = joined;
    probe.decode_body(sym->second, *end);
    State st;
    st.regs[kRsp] = probe.ptr("fp", b.frame_top);
    st.regs[kRcx] = probe.ptr("thread");
    std::optional<ProbeHit> found;
    try {
        probe.exec_from(0, std::move(st));
    } catch (const ProbeHit& hit) {
        found = hit;
    } catch (const Unlifted&) {
    } catch (const LifterError&) {
    }
    return s_.probes.emplace(std::move(key), std::move(found)).first->second;
}

// A probed body leaves early where its delayed input is not ready, by a flag the lift does not read: the one arm
// that reaches the probed call is the body's way to it.
void BodyLifter::probe_past_test(std::size_t k, const State& st) {
    std::optional<ProbeHit> found;
    const int line = paths_ - skipped_paths_;   // only one arm may reach the call, so the way to it is still one straight line
    for (const std::size_t arm : {target(ins_[k]), k + 1}) {
        if (!lift_kind_off("op_probe_past_test_line")) skipped_paths_ = paths_ + 1 - line;   // paths_ itself keeps counting: it ends a loop
        try {
            exec_from(arm, st);
        } catch (const ProbeHit& hit) {
            if (found) return;
            found = hit;
            if (!lift_kind_off("op_probe_past_test_line")) found->text = found->xmm1 = kNone;   // only a vector's lanes are taken past a test
        } catch (const Unlifted&) {
        }
    }
    if (found) throw *found;
}

// A probe only reads the constants a caller passes, so an engine output pulled into a frame place without a name need
// not stop it: the place holds an unknown value of that output's type. False leaves the pull to call(), which refuses.
bool BodyLifter::probe_past_output(State& st, const Ins& i, const std::string& name) {
    constexpr std::string_view kOutput = "::output_", kPull = "_func";
    const std::size_t cut = name.find(kOutput);
    if ((!probe_ && !slot_probe_) || cut == std::string::npos || !name.ends_with(kPull) || lift_kind_off("op_probe_past_output")) return false;
    const Id dst = st.regs[kR8];
    if (dst == kNone || type(dst) != T::P || V[dst].s != "fp") return false;
    const i64 off = V[dst].off;
    if (const std::optional<BodyFrames::Place> place = s_.frames.place(off, place_rva(i)); place && place->member) return false;
    const std::string member = name.substr(cut + kOutput.size(), name.size() - cut - kOutput.size() - kPull.size());
    for (const auto& [at, m] : s_.frames.struct_map(name.substr(0, cut))) {
        const char t = m.name == member ? member_char(m.tname, m.size) : 0;
        if (!t) continue;
        overwrite(st.frame, off, m.size);
        st.frame[off] = {m.size, leaf(t == 'f' ? T::F : t == 'b' ? T::B : t == 'i' ? T::I : t == 'q' ? T::Q : T::S, "unnamed output " + name)};
        return true;
    }
    return false;
}

// An execute body that inlines its accessor passes it no argument: it loads the input's literal straight into the
// engine input slot the accessor stores its float argument to (ac4e9374's 23.5 into BALANCEQUERY's rdef).
std::optional<u32> BodyLifter::inlined_caller_float(const std::string& proc, const EngineSlot& slot) {
    const std::optional<ProbeHit> hit = probe_caller(proc, std::nullopt, slot);
    if (!hit || hit->xmm1 == kNone) return std::nullopt;
    const Node& n = V[hit->xmm1];
    if (n.k != K::Leaf || !n.s.starts_with("f ") || n.s.size() != 10) return std::nullopt;
    return static_cast<u32>(std::stoul(n.s.substr(2), nullptr, 16));
}

Result BodyLifter::exec_from(std::size_t k, State st) {
    end_stopped_lift();
    if (++paths_ > kMaxPaths) throw Unlifted{std::string(kPathCap)};
    for (;;) {
        if (++steps_ > kMaxSteps || k >= ins_.size()) throw Unlifted{"ran off the body"};
        const Ins& i = ins_[k];
        const std::string& m = i.mn;
        if (m == "ret") {
            Result r = result(st);
            r.inputs = std::move(st.inputs);
            r.trail = std::move(st.trail);
            return r;
        }
        if (m == "jmp") {
            // `return expression_<other>_<port>(t);` compiled as a jmp. Identical bodies are folded, so the
            // callee's name may be another port's: the value is this accessor's, of this accessor's type.
            if (const std::optional<std::string> callee = tail_jump_expression(i)) {
                call_expression(st, *callee, dst_);
                Result r = result(st);
                r.inputs = std::move(st.inputs);
                r.trail = std::move(st.trail);
                return r;
            }
            k = target(i);
            continue;
        }
        if (m.starts_with("j")) {
            if (const std::optional<std::size_t> next = known_shape(st, k)) {
                k = *next;
                continue;
            }
            if ((probe_ || slot_probe_) && st.flags && (st.flags->a == kNone || st.flags->b == kNone) && !lift_kind_off("op_probe_past_test"))
                probe_past_test(k, st);
            const Id c = cond(st.flags, m.substr(1));
            if (is_c(c)) {
                k = V[c].c ? target(i) : k + 1;
                continue;
            }
            if (const std::optional<std::size_t> join = merge_branch(st, k, c)) {
                k = *join;
                continue;
            }
            const std::size_t to = target(i);
            const std::size_t taken_from = divides_.size();
            const Result taken = on_arm(c, true, [&] { return exec_from(to, st); });
            const std::size_t fall_from = divides_.size();
            const Result fall = on_arm(c, false, [&] { return exec_from(k + 1, std::move(st)); });
            require_divides_on_both_arms(c, taken_from, fall_from);
            Result r;
            r.inputs = merge_inputs(c, taken.inputs, fall.inputs);
            r.trail = taken.trail;
            r.trail.join(fall.trail);
            if (taken.range || fall.range) {
                if (!taken.range || !fall.range) throw Unlifted{"branches return different kinds of value"};
                r.range = merge_range(c, *taken.range, *fall.range);
                return r;
            }
            if (taken.vec && fall.vec) {
                r.vec = true;
                r.names = taken.names;
                for (std::size_t n = 0; n < std::min(taken.lanes.size(), fall.lanes.size()); ++n) {
                    const Id lane = sel(c, taken.lanes[n], fall.lanes[n]);
                    if (lane == kNone) throw Unlifted{"branches return different kinds of value"};
                    r.lanes.push_back(lane);
                }
                return r;
            }
            if (taken.vec || fall.vec) throw Unlifted{"branches return different kinds of value"};
            r.value = sel(c, taken.value, fall.value);
            if (r.value == kNone) throw Unlifted{"branches return different kinds of value"};
            return r;
        }
        step(st, i);
        ++k;
    }
}

// The jump at k when it opens a shape read as one operation (a logging divide, a loop over a text, a whole power):
// the instruction after it.
std::optional<std::size_t> BodyLifter::known_shape(State& st, std::size_t k) {
    if (const std::optional<std::size_t> join = guarded_divide(st, k)) return join;
    if (!st.flags) return std::nullopt;
    // a byte of the parameter block is a text parameter's when a string copy reads it
    bool param_byte = false;
    for (const Id v : {st.flags->a, st.flags->b}) {
        if (v != kNone && V[v].k == K::Leaf && V[v].s.starts_with("fparam b ")) param_byte = true;
    }
    const bool flags_unknown = st.flags->a == kNone || st.flags->b == kNone || param_byte;
    if (flags_unknown) {
        if (const std::optional<std::size_t> exit_k = string_copy_loop(st, k)) return exit_k;
        if (const std::optional<std::size_t> join = string_compare_loop(st, k, false)) return join;
        if (const std::optional<std::size_t> out = string_length_loop(st, k)) return out;
    } else if (const std::optional<std::size_t> join = string_compare_loop(st, k, true)) {
        // its first test reads the text's first byte, which a text held whole in the frame names (s0)
        return join;
    }
    if (const std::optional<std::size_t> out = string_upper_loop(st, k)) return out;
    return whole_power_loop(st, k);
}

// A forward branch whose arms write only registers and meet again (a clamp, a min or max, a select MSVC kept
// as jumps): the instruction both arms reach first, else nullopt.
std::optional<std::size_t> BodyLifter::branch_join(std::size_t k) const {
    std::size_t join = target(ins_[k]);
    if (join <= k) return std::nullopt;
    for (std::size_t n = k + 1; n < join; ++n) {
        const Ins& i = ins_[n];
        if (i.mn.starts_with('j')) {
            if (i.ops.empty() || i.ops[0].type != Opnd::Imm) return std::nullopt;
            const auto to = a2i_.find(static_cast<u32>(i.ops[0].imm));
            if (to == a2i_.end() || to->second <= n) return std::nullopt;
            join = std::max(join, to->second);
        } else if (!register_only(i)) {
            return std::nullopt;
        }
    }
    return join;
}

// Both arms run to the join and their registers merge as selects on c, so the paths after it are not doubled.
std::optional<std::size_t> BodyLifter::merge_branch(State& st, std::size_t k, Id c) {
    if (c == kNone || lift_kind_off("op_branch_merge")) return std::nullopt;
    const std::optional<std::size_t> join = joined ? meeting_point(k) : branch_join(k);
    if (!join) return std::nullopt;
    if (joined && !joining_.insert(k).second) throw Unlifted{"a loop the editor cannot read"};
    struct Leave {
        std::set<std::size_t>& joining;
        std::size_t            k;
        ~Leave() { joining.erase(k); }
    } const leave{joining_, k};
    State taken = st;
    State fall = st;
    const std::size_t taken_from = divides_.size();
    if (!on_arm(c, true, [&] { return run_to(taken, target(ins_[k]), *join); })) return std::nullopt;
    const std::size_t fall_from = divides_.size();
    if (!on_arm(c, false, [&] { return run_to(fall, k + 1, *join); })) return std::nullopt;
    require_divides_on_both_arms(c, taken_from, fall_from);
    if (joined) {
        st = merge_states(c, taken, fall);
        return join;
    }
    if (taken.frame != fall.frame || taken.ret != fall.ret || taken.inputs != fall.inputs) return std::nullopt;
    std::array<Id, 32> regs;
    for (std::size_t r = 0; r < regs.size(); ++r) {
        regs[r] = sel(c, taken.regs[r], fall.regs[r]);
        if (regs[r] == kNone && r >= static_cast<std::size_t>(kXmm0)) regs[r] = lane0_select(c, taken.regs[r], fall.regs[r]);
        // a value with no select of its kind (a low byte, a vector against a float) stays forked, unless the
        // register is dead at the join: it merges as unknown
        if (regs[r] == kNone && (taken.regs[r] != kNone || fall.regs[r] != kNone) &&
            (r >= static_cast<std::size_t>(kXmm0) || lift_kind_off("op_dead_register_merge") || !dead_at(*join, static_cast<int>(r))))
            return std::nullopt;
    }
    st.regs = regs;
    st.trail = std::move(taken.trail);
    st.trail.join(fall.trail);
    st.flags = taken.flags == fall.flags ? taken.flags : std::nullopt;
    return join;
}

// With lane0_merge, an xmm register the arms leave a vector on one (`xorps` zero) and a float on the other
// (a float load) merges as a select of lane 0, the other lanes unknown, as they are for any float in a register.
Id BodyLifter::lane0_select(Id c, Id a, Id b) {
    if ((!lane0_merge && !joined) || a == kNone || b == kNone || (V[a].k != K::Pack && V[b].k != K::Pack)) return kNone;
    const auto low = [&](Id v) { return V[v].k == K::Pack ? lane_float(lane0(v)) : v; };
    const Id x = low(a), y = low(b);
    if (!typed(x, T::F) || !typed(y, T::F)) return kNone;
    return sel(c, x, y);
}

// True when c being taken_arm's outcome means DIVISOR is zero or unordered (the divisor compared with 0).
bool BodyLifter::zero_test_on_arm(Id c, Id divisor, bool taken_arm) const {
    if (is_op(c, "not")) {
        c = V[c].args[0];
        taken_arm = !taken_arm;
    }
    return taken_arm && is_op(c, "fue") && V[c].args.size() == 2 && V[c].args[0] == divisor && is_zero_leaf(V[c].args[1]);
}

std::optional<float> BodyLifter::constant_float(Id v) const {
    if (v == kNone || V[v].k != K::Leaf || V[v].s.size() != 10 || !V[v].s.starts_with("f ")) return std::nullopt;
    return std::bit_cast<float>(static_cast<u32>(std::stoul(V[v].s.substr(2), nullptr, 16)));
}

bool BodyLifter::nonneg_float_leaf(Id v, bool strict) const {
    if (v == kNone || V[v].k != K::Leaf || V[v].s.size() != 10 || !V[v].s.starts_with("f ")) return false;
    const unsigned long bits = std::stoul(V[v].s.substr(2), nullptr, 16);
    return bits <= 0x7F800000ul && (bits != 0 || !strict);
}

// X is D or |D| (MSVC's fabs of D, or of 0 - D).
bool BodyLifter::magnitude_of(Id x, Id d) const {
    if (x == d) return true;
    if (!is_op(x, "fabs")) return false;
    const Id y = V[x].args[0];
    return y == d || (is_op(y, "fsub") && is_zero_leaf(V[y].args[0]) && V[y].args[1] == d);
}

// True when the fork condition C with outcome HOLDS proves D nonzero or unordered: x > k >= 0, x >= k > 0, or
// not ordered-equal to 0, for x D or |D|. A real divide by an unordered divisor does not log either.
bool BodyLifter::proves_nonzero(Id c, bool holds, Id d) const {
    if (is_op(c, "not")) {
        c = V[c].args[0];
        holds = !holds;
    }
    if (c == kNone || V[c].k != K::Op || V[c].args.size() != 2) return false;
    const Id a = V[c].args[0], b = V[c].args[1];
    if (holds) return magnitude_of(a, d) && ((V[c].s == "fgt" && nonneg_float_leaf(b, false)) || (V[c].s == "fge" && nonneg_float_leaf(b, true)));
    if (V[c].s == "fue") return a == d && is_zero_leaf(b);
    return magnitude_of(b, d) && ((V[c].s == "fge" && nonneg_float_leaf(a, false)) || (V[c].s == "fgt" && nonneg_float_leaf(a, true)));
}

bool BodyLifter::path_proves_nonzero(Id divisor) const {
    return std::any_of(path_.begin(), path_.end(), [&](const auto& fork) { return proves_nonzero(fork.first, fork.second, divisor); });
}

// The generated code evaluates both arms of a select, so a logging divide that stock runs on one arm only
// would log where stock does not. divides_[taken_from, fall_from) are the taken arm's, the rest the fall arm's.
// A divide on the arm the fork's own zero test of its divisor leads to is safe: the other arm has a nonzero
// divisor, where fdivz cannot log.
// A divide of this body's own (not an inlined callee's, outside a caller probe) is guarded instead: the
// walk runs again with its divisor selected to 1 off the arm, where the divide cannot log.
void BodyLifter::require_divides_on_both_arms(Id c, std::size_t taken_from, std::size_t fall_from) const {
    if (lift_kind_off("op_divide_arm_refusal")) return;
    const auto begin = divides_.begin();
    const std::set<Id> taken(begin + static_cast<std::ptrdiff_t>(taken_from), begin + static_cast<std::ptrdiff_t>(fall_from));
    const std::set<Id> fall(begin + static_cast<std::ptrdiff_t>(fall_from), divides_.end());
    std::set<DivideGuard> add;
    for (std::size_t k = taken_from; k < divides_.size(); ++k) {
        const bool taken_arm = k < fall_from;
        const Id quotient = divides_[k];
        if ((taken_arm ? fall : taken).contains(quotient) || zero_test_on_arm(c, V[quotient].args[1], taken_arm) ||
            (divide_sites_[k] && guards.contains({*divide_sites_[k], c, taken_arm})))
            continue;
        if (lift_kind_off("op_divide_arm_guard") || probe_ || slot_probe_ || depth_ != 0 || !divide_sites_[k])
            throw Unlifted{"a logging real divide runs on one arm of a branch"};
        add.emplace(*divide_sites_[k], c, taken_arm);
    }
    if (!add.empty()) throw GuardDivides{std::move(add)};
}

// False when a branch inside does not merge: the caller forks instead.
bool BodyLifter::run_to(State& st, std::size_t k, std::size_t join) {
    while (k != join) {
        if (++steps_ > kMaxSteps || k >= ins_.size()) throw Unlifted{"ran off the body"};
        const Ins& i = ins_[k];
        if (i.mn == "jmp") {
            k = target(i);
        } else if (i.mn.starts_with('j')) {
            if (joined) {
                if (const std::optional<std::size_t> next = known_shape(st, k)) {
                    k = *next;
                    continue;
                }
            }
            const Id c = cond(st.flags, i.mn.substr(1));
            if (is_c(c)) {
                k = V[c].c ? target(i) : k + 1;
            } else {
                const std::optional<std::size_t> inner = merge_branch(st, k, c);
                if (!inner) return false;
                k = *inner;
            }
        } else {
            step(st, i);
            ++k;
        }
    }
    return true;
}

// None for a return or a jump out of the body.
std::vector<std::size_t> BodyLifter::successors(std::size_t k) const {
    const Ins& i = ins_[k];
    if (i.mn == "ret") return {};
    std::vector<std::size_t> out;
    if (i.mn.starts_with('j')) {
        const auto to = !i.ops.empty() && i.ops[0].type == Opnd::Imm ? a2i_.find(static_cast<u32>(i.ops[0].imm)) : a2i_.end();
        if (to == a2i_.end()) return {};
        out.push_back(to->second);
    }
    if (i.mn != "jmp") out.push_back(k + 1);
    return out;
}

// The first instruction every way out of the branch at k runs, or nullopt where one returns before any such.
std::optional<std::size_t> BodyLifter::meeting_point(std::size_t k) {
    if (const auto known = meets_.find(k); known != meets_.end()) return known->second;
    // walks from k without entering AVOID; the way it first reached a return, else empty
    const auto way_out = [&](std::size_t avoid) {
        std::map<std::size_t, std::size_t> from;
        std::vector<std::size_t> todo{k};
        std::vector<std::size_t> way;
        while (!todo.empty()) {
            const std::size_t at = todo.back();
            todo.pop_back();
            const std::vector<std::size_t> nexts = successors(at);
            if (nexts.empty()) {
                for (std::size_t n = at; n != k; n = from.at(n)) way.push_back(n);
                std::reverse(way.begin(), way.end());
                break;
            }
            for (const std::size_t next : nexts) {
                if (next >= ins_.size()) throw Unlifted{"ran off the body"};
                if (next != avoid && next != k && from.try_emplace(next, at).second) todo.push_back(next);
            }
        }
        return way;
    };
    std::optional<std::size_t>& meet = meets_[k];
    for (const std::size_t n : way_out(k)) {
        if (!way_out(n).empty()) continue;
        if (!successors(n).empty()) meet = n;
        break;
    }
    return meet;
}

// The places of two arms that meet: a select where both hold a value of the same bytes, unknown (left out) elsewhere.
Places BodyLifter::merge_places(Id c, State& taken, State& fall, Places State::*kind) {
    const bool frame = kind == &State::frame;
    const std::string name = frame ? "fp" : "ret";
    Places out;
    const auto covered = [&](i64 off, i64 size) {
        return std::any_of(out.begin(), out.end(), [&](const auto& s) { return s.first < off + size && off < s.first + s.second.size; });
    };
    const auto holds_text = [&](const State& st, i64 off) {
        const auto at = (st.*kind).find(off);
        return at != (st.*kind).end() && at->second.v != kNone && type(at->second.v) == T::S;
    };
    const Places &a = taken.*kind, &b = fall.*kind;
    for (const Places* side : {&a, &b}) {
        for (const auto& [off, slot] : *side) {
            if (!frame || covered(off, 64) || (!holds_text(taken, off) && !holds_text(fall, off))) continue;
            const Id x = text_at(taken, ptr(name, off), 63), y = text_at(fall, ptr(name, off), 63);
            if (const Id v = x == kNone || y == kNone ? kNone : sel(c, x, y); v != kNone) out[off] = {64, v};
        }
    }
    for (const Places* side : {&a, &b}) {
        for (const auto& [off, slot] : *side) {
            if (covered(off, slot.size)) continue;
            const auto same_a = a.find(off), same_b = b.find(off);
            Id x = same_a != a.end() && same_a->second.size == slot.size ? same_a->second.v : load(taken, ptr(name, off), slot.size, 'i');
            Id y = same_b != b.end() && same_b->second.size == slot.size ? same_b->second.v : load(fall, ptr(name, off), slot.size, 'i');
            if (x == kNone || y == kNone) continue;
            if (type(x) != type(y)) x = lane_float(x), y = lane_float(y);   // a float one arm stores as an integer constant
            if (const Id v = sel(c, x, y); v != kNone) out[off] = {slot.size, v};
        }
    }
    return out;
}

State BodyLifter::merge_states(Id c, const State& taken, const State& fall) {
    State a = taken, b = fall, out;
    for (std::size_t r = 0; r < out.regs.size(); ++r) {
        out.regs[r] = sel(c, a.regs[r], b.regs[r]);
        if (out.regs[r] == kNone && r >= static_cast<std::size_t>(kXmm0)) out.regs[r] = lane0_select(c, a.regs[r], b.regs[r]);
    }
    if (a.regs[kRsp] != b.regs[kRsp]) throw Unlifted{"branches leave the stack at two places"};
    out.frame = merge_places(c, a, b, &State::frame);
    out.ret = merge_places(c, a, b, &State::ret);
    if (a.flags == b.flags) out.flags = a.flags;
    out.inputs = merge_inputs(c, a.inputs, b.inputs);
    out.trail = std::move(a.trail);
    out.trail.join(b.trail);
    return out;
}

// A jump out of the body to the start of another of the module's routines.
bool BodyLifter::leaves_for_routine(const Ins& i) const {
    if (i.ops.empty() || i.ops[0].type != Opnd::Imm || lift_kind_off("op_routine_tail_call")) return false;
    const u32 to = static_cast<u32>(i.ops[0].imm);
    return !a2i_.contains(to) && s_.rev.contains(to);
}

// Runs a body entered by call_static to its return, its arms joined.
State BodyLifter::run_to_return(std::size_t k, State st) {
    if (++paths_ > kMaxPaths) throw Unlifted{std::string(kPathCap)};
    for (;;) {
        if (++steps_ > kMaxSteps || k >= ins_.size()) throw Unlifted{"ran off the body"};
        const Ins& i = ins_[k];
        if (i.mn == "ret") return st;
        if (i.mn == "jmp") {
            if (leaves_for_routine(i)) {   // `return InvTan(x);` compiled as a jump: the routine returns to our caller
                Ins call = i;
                call.mn = "call";
                const Id sp = st.regs[kRsp];
                if (sp == kNone || V[sp].k != K::Ptr) throw Unlifted{"a routine leaves with an unknown stack"};
                st.regs[kRsp] = add_ptr(sp, 8);
                step(st, call);
                st.regs[kRsp] = sp;
                return st;
            }
            k = target(i);
        } else if (i.mn.starts_with('j')) {
            if (const std::optional<std::size_t> next = known_shape(st, k)) {
                k = *next;
                continue;
            }
            const Id c = cond(st.flags, i.mn.substr(1));
            if (is_c(c)) {
                k = V[c].c ? target(i) : k + 1;
            } else if (const std::optional<std::size_t> join = merge_branch(st, k, c)) {
                k = *join;
            } else {
                const std::size_t taken_from = divides_.size();
                const State taken = on_arm(c, true, [&] { return run_to_return(target(i), st); });
                const std::size_t fall_from = divides_.size();
                const State fall = on_arm(c, false, [&] { return run_to_return(k + 1, st); });
                require_divides_on_both_arms(c, taken_from, fall_from);
                return merge_states(c, taken, fall);
            }
        } else {
            step(st, i);
            ++k;
        }
    }
}

// A routine compiled into the module (rotation_t's operators, an eased blend): its own code runs on the caller's state,
// so whatever it writes is what it writes. One that calls out of the module or stores anywhere unknown refuses there.
void BodyLifter::call_static(State& st, const Ins& call, u32 rva, const std::string& name) {
    const Id sp = st.regs[kRsp];
    const std::optional<u32> end = s_.next_symbol(rva);
    if (!end || depth_ >= 4 || sp == kNone || V[sp].k != K::Ptr || V[sp].s != "fp") throw Unlifted{"call " + name.substr(0, 60)};
    struct Enter {
        BodyLifter&                          self;
        std::vector<Ins>                     ins;
        std::unordered_map<u32, std::size_t> a2i;
        std::map<std::size_t, std::optional<std::size_t>> meets;
        std::set<std::size_t>                joining;
        std::optional<u32>                   site;
        explicit Enter(BodyLifter& b) : self(b), ins(std::move(b.ins_)), a2i(std::move(b.a2i_)), meets(std::move(b.meets_)),
              joining(std::exchange(b.joining_, {})), site(b.lambda_site_) {
            ++self.depth_;
        }
        ~Enter() {
            self.ins_ = std::move(ins);
            self.a2i_ = std::move(a2i);
            self.meets_ = std::move(meets);
            self.joining_ = std::move(joining);
            self.lambda_site_ = site;
            --self.depth_;
        }
    };
    const i64 sp_off = V[sp].off;
    const State before = st;
    const u32 site = place_rva(call);
    {
        const Enter enter(*this);
        lambda_site_ = site;
        decode_body(rva, *end);
        State entry = st;
        entry.regs[kRsp] = ptr("fp", sp_off - 8);   // the return address
        entry.flags.reset();
        st = run_to_return(0, std::move(entry));
    }
    const Id top = st.regs[kRsp];
    if (top == kNone || V[top].k != K::Ptr || V[top].s != "fp" || V[top].off != sp_off - 8)
        throw Unlifted{name.substr(0, 60) + " leaves the stack unbalanced"};
    st.frame.erase(st.frame.begin(), st.frame.lower_bound(sp_off));
    // the calling convention keeps every other register, whatever the walk could follow of its save and restore
    for (std::size_t r = 0; r < st.regs.size(); ++r) {
        if (std::find(std::begin(kVolatile), std::end(kVolatile), static_cast<int>(r)) == std::end(kVolatile)) st.regs[r] = before.regs[r];
    }
    st.flags.reset();
}

// The module's float to a whole power, by squaring, from its loop test on:
//     if n > 1 do { if n odd { r *= x; --n } n >>= 1; x *= x } while n > 1; END: r *= x
// with r 1 at entry. It leaves r = fpowsq(x, n), which is x where n is below 2. Returns the index after END.
std::optional<std::size_t> BodyLifter::whole_power_loop(State& st, std::size_t k) {
    if (!joined || lift_kind_off("op_whole_power") || k + 10 >= ins_.size() || ins_[k].mn != "jle" || !st.flags ||
        st.flags->kind != Flags::Int || !is_c(st.flags->b) || V[st.flags->b].c != 1)
        return std::nullopt;
    static constexpr std::string_view kShape[] = {"jle", "test", "jz", "mulss", "dec", "sar", "mulss", "cmp", "jnle", "mulss"};
    std::array<std::size_t, std::size(kShape)> at;   // the compiler may align the loop's head with a nop
    for (std::size_t n = 0, next = k; n < at.size(); ++n, ++next) {
        while (next < ins_.size() && ins_[next].mn == "nop") ++next;
        if (next >= ins_.size() || ins_[next].mn != kShape[n]) return std::nullopt;
        at[n] = next;
    }
    const auto op_reg = [&](std::size_t n, std::size_t o) { return ins_[at[n]].ops.size() > o && ins_[at[n]].ops[o].type == Opnd::Reg ? reg_slot(ins_[at[n]].ops[o].reg) : -1; };
    const auto imm_one = [&](std::size_t n) { return ins_[at[n]].ops.size() == 2 && ins_[at[n]].ops[1].type == Opnd::Imm && ins_[at[n]].ops[1].imm == 1; };
    const int n = op_reg(4, 0), r = op_reg(3, 0), x = op_reg(3, 1);
    if (n < 0 || r < 0 || x < 0 || r == x || op_reg(1, 0) != n || !imm_one(1) || op_reg(5, 0) != n || (ins_[at[5]].ops.size() == 2 && !imm_one(5)) || op_reg(7, 0) != n ||
        !imm_one(7) || op_reg(6, 0) != x || op_reg(6, 1) != x || op_reg(9, 0) != r || op_reg(9, 1) != x || target(ins_[k]) != at[9] ||
        target(ins_[at[2]]) != at[5] || target(ins_[at[8]]) != at[1])
        return std::nullopt;
    const auto value = [&](int slot) { return st.regs[static_cast<std::size_t>(slot)]; };
    const auto low = [&](Id v) { return v != kNone && V[v].k == K::Pack ? lane_float(lane0(v)) : v; };
    const Id count = value(n), base = low(value(x)), one = low(value(r));
    if (count != st.flags->a || !typed(count, T::I) || !typed(base, T::F) || one == kNone || V[one].k != K::Leaf || V[one].s != "f 3f800000")
        return std::nullopt;
    st.regs[static_cast<std::size_t>(r)] = op("fpowsq", T::F, {base, count});
    st.regs[static_cast<std::size_t>(n)] = st.regs[static_cast<std::size_t>(x)] = kNone;
    st.flags.reset();
    return at[9] + 1;
}

// NRadMath's whole power around that loop: 1 where n is 0, and 1 / x to the power -n where n is negative.
Id BodyLifter::whole_power(Id c, Id a, Id b) {
    const auto test = [&](Id t, std::string_view name) -> Id {   // the n of `n <name> 0`
        return is_op(t, name) && is_c(V[t].args[1]) && V[V[t].args[1]].c == 0 ? V[t].args[0] : kNone;
    };
    const auto one = [&](Id v) { return V[v].k == K::Leaf && V[v].s == "f 3f800000"; };
    Id n = test(c, "ieq");
    if (n == kNone && (n = test(c, "ine")) != kNone) std::swap(a, b);
    if (n == kNone || !one(a) || !is_op(b, "fpowsq")) return kNone;
    const Id base = V[b].args[0], count = V[b].args[1];
    if (!is_op(base, "sel") || !is_op(count, "sel") || V[base].args[0] != V[count].args[0]) return kNone;
    const Id sign = V[base].args[0];
    const bool negative = test(sign, "ilt") == n;
    if (!negative && test(sign, "ige") != n) return kNone;
    const std::size_t below = negative ? 1 : 2, above = 3 - below;
    const Id x = V[base].args[above], inverse = V[base].args[below], opposite = V[count].args[below];
    if (V[count].args[above] != n || !is_op(inverse, "fdiv") || !one(V[inverse].args[0]) || V[inverse].args[1] != x ||
        !is_op(opposite, "isub") || !is_c(V[opposite].args[0]) || V[V[opposite].args[0]].c != 0 || V[opposite].args[1] != n)
        return kNone;
    return op("fpowi", T::F, {x, n});
}

std::optional<u64> log_block_constant(const Ins& x, const std::array<std::optional<u64>, 16>& known);

// Stock's real divide, which logs and keeps the dividend when the divisor is an ordered zero:
//     if b == 0 <write_log(.., 8, "realdiv(%x) divide by zero", ..)>
//     else DIV: d /= b
//     JOIN: ...
// is one `fdivz d b`. The log block may only load the call's arguments. MSVC may end the log block with
// its own copy of JOIN's code up to the ret instead of the jmp, or load the dividend at DIV's head and
// repeat that load after the call: `<log>; d = K; else DIV: d = K; d /= b`. A repeated
// load may read a register the load before it set, and may be followed by the copy of JOIN's code instead of
// the jmp. The log block may also sit after the ret, ending in its
// jmp back to JOIN or its own copy of JOIN's code.
// Returns the index of JOIN.
std::optional<std::size_t> BodyLifter::guarded_divide(State& st, std::size_t k) {
    if (ins_[k].mn != "jp" || !st.flags || st.flags->kind != Flags::Float || k + 2 >= ins_.size()) return std::nullopt;
    const Id divisor = st.flags->a, zero = st.flags->b;
    if (divisor == kNone || zero == kNone || V[zero].k != K::Leaf || V[zero].s != "f 00000000") return std::nullopt;
    const std::size_t div = target(ins_[k]);
    if (ins_[k + 1].mn != "jnz" || target(ins_[k + 1]) != div || div + 1 >= ins_.size()) return std::nullopt;
    const bool out_of_line = div < k;
    if (out_of_line ? lift_kind_off("op_divide_out_of_line") : div <= k + 2) return std::nullopt;
    std::size_t log_jmp = div - 1;
    if (out_of_line) {
        log_jmp = k + 2;
        while (log_jmp < ins_.size() && !ins_[log_jmp].mn.starts_with('j') && ins_[log_jmp].mn != "ret") ++log_jmp;
        if (log_jmp >= ins_.size()) return std::nullopt;
    }
    const bool chained = !lift_kind_off("op_divide_reload_chain");
    const bool lanes = !lift_kind_off("op_vector_realdiv_lanes");
    std::size_t hoisted = 0;
    if (!lift_kind_off("op_divide_hoisted_dividend")) {
        while (hoisted < 2 && div + hoisted + 1 < ins_.size() &&
               reloads_alike_after_call(ins_[div + hoisted], chained && hoisted > 0 ? &ins_[div + hoisted - 1] : nullptr, lanes)) {
            ++hoisted;
        }
    }
    const std::size_t at = div + hoisted;
    State s = st;
    for (std::size_t j = 0; j < hoisted; ++j) step(s, ins_[div + j]);
    const Ins& d = ins_[at];
    if (d.mn != "divss" || d.ops[0].type != Opnd::Reg || d.ops[1].type != Opnd::Reg || read(s, d, d.ops[1], 4, 'f') != divisor) {
        return std::nullopt;
    }
    std::size_t log_end = log_jmp;
    const Ins& jmp = ins_[log_jmp];
    if (jmp.mn == "jmp" && target(jmp) == at + 1) {
        if (log_jmp < k + 2 + hoisted) return std::nullopt;
        log_end = log_jmp - hoisted;
    } else {
        if (lift_kind_off("op_divide_tail") || (hoisted > 0 && lift_kind_off("op_divide_reload_then_tail"))) return std::nullopt;
        std::size_t call = k + 2;
        while (call < log_jmp && ins_[call].mn != "call") ++call;
        log_end = call + 1;
        if (jmp.mn != "ret" || log_end + hoisted > log_jmp) return std::nullopt;
        const std::size_t tail = log_jmp + 1 - (log_end + hoisted);
        if (at + tail >= ins_.size()) return std::nullopt;
        for (std::size_t j = 0; j < tail; ++j) {
            if (!same_instruction(ins_[log_end + hoisted + j], ins_[at + 1 + j])) return std::nullopt;
        }
    }
    for (std::size_t j = 0; j < hoisted; ++j) {
        if (!same_effect(ins_[log_end + j], ins_[div + j])) return std::nullopt;
    }
    bool logged = false, level = false, text = false;
    // a vector lane's dividend reloads from its frame slot: the log block may not move that slot's base
    std::set<int> frame_bases;
    for (std::size_t j = 0; j < hoisted; ++j) {
        const Opnd& m = ins_[div + j].ops[1];
        if (m.type == Opnd::Mem && m.base != ZYDIS_REGISTER_RIP) frame_bases.insert(gpr_slot(m.base));
    }
    std::array<std::optional<u64>, 16> known{};
    for (int r = 0; r < 16; ++r) {
        if (is_c(st.regs[static_cast<std::size_t>(r)])) known[static_cast<std::size_t>(r)] = V[st.regs[static_cast<std::size_t>(r)]].c;
    }
    for (std::size_t j = k + 2; j < log_end; ++j) {
        const Ins& x = ins_[j];
        if ((x.mn == "mov" || x.mn == "lea") && x.ops[0].type == Opnd::Reg && !logged && !is_xmm(x.ops[0].reg)) {
            const int dst = reg_slot(x.ops[0].reg);
            if (frame_bases.contains(dst) || (!frame_bases.empty() && x.mn == "lea" && x.ops[1].base != ZYDIS_REGISTER_RIP))
                return std::nullopt;
            if (lanes) known[static_cast<std::size_t>(dst)] = log_block_constant(x, known);
        }
        if (x.mn == "call") {
            const Opnd& o = x.ops[0];
            if (logged || o.type != Opnd::Mem || o.base != ZYDIS_REGISTER_RIP) return std::nullopt;
            const auto od = s_.other_data.find(static_cast<u32>(static_cast<i64>(x.rva) + x.len + o.disp));
            if (od == s_.other_data.end() || !is_log_call(od->second)) return std::nullopt;
            logged = true;
        } else if ((x.mn == "mov" || x.mn == "lea") && x.ops[0].type == Opnd::Reg && !logged) {
            level = level || (!lanes && x.mn == "mov" && x.ops[0].reg == ZYDIS_REGISTER_EDX && x.ops[1].type == Opnd::Imm && x.ops[1].imm == 8);
            text = text || (x.ops[0].reg == ZYDIS_REGISTER_R8 && logs_text(x, "realdiv(%x) divide by zero"));
        } else {
            return std::nullopt;
        }
    }
    // the level is what edx holds at the call, however the block computes it
    level = level || (lanes && known[kRdx] && (*known[kRdx] & 0xffffffffu) == 8);
    const Id dividend = read(s, d, d.ops[0], 4, 'f');
    if (!logged || !level || !text || dividend == kNone || type(dividend) != T::F || type(divisor) != T::F) return std::nullopt;
    st = std::move(s);
    // registers the repeated loads set hold the same value on both arms
    std::array<bool, 32> reloaded{};
    for (std::size_t j = 0; chained && j < hoisted; ++j) {
        const int slot = reg_slot(ins_[div + j].ops[0].reg);
        if (slot >= 0) reloaded[static_cast<std::size_t>(slot)] = true;
    }
    for (const int r : kVolatile) {
        if (!reloaded[static_cast<std::size_t>(r)]) st.regs[static_cast<std::size_t>(r)] = kNone;
    }
    // a fork above proved the divisor nonzero: the divide cannot log, and is a plain one on either arm
    if (!lift_kind_off("op_divide_proven_nonzero") && path_proves_nonzero(divisor)) {
        write(st, d, d.ops[0], op("fdiv", T::F, {dividend, divisor}), 4);
        st.flags.reset();
        return at + 1;
    }
    Id guarded = divisor;
    for (const auto& [c, holds] : path_) {
        if (!guards.contains({ins_[k].rva, c, holds})) continue;
        const Id one = leaf(T::F, "f 3f800000");
        guarded = holds ? sel(c, guarded, one) : sel(c, one, guarded);
    }
    const Id quotient = op("fdivz", T::F, {dividend, guarded});
    divides_.push_back(quotient);
    divide_sites_.push_back(ins_[k].rva);
    write(st, d, d.ops[0], quotient, 4);
    if (!lift_kind_off("op_realdiv_in_body_order") && std::find(pulls.begin(), pulls.end(), quotient) == pulls.end())
        pulls.push_back(quotient);
    st.flags.reset();
    return at + 1;
}

// The constant a log block's `mov r, imm|r'` or `lea r, [r' + disp]` leaves in r, given the constants KNOWN
// before it; nullopt for anything else, and for a write narrower than 32 bits.
std::optional<u64> log_block_constant(const Ins& x, const std::array<std::optional<u64>, 16>& known) {
    const Gpr dst = gpr(x.ops[0].reg);
    if (dst.width < 4) return std::nullopt;
    const Opnd& src = x.ops[1];
    std::optional<u64> value;
    if (x.mn == "mov" && src.type == Opnd::Imm) {
        value = static_cast<u64>(src.imm);
    } else if (x.mn == "mov" && src.type == Opnd::Reg && !is_xmm(src.reg)) {
        value = known[static_cast<std::size_t>(gpr(src.reg).slot)];
    } else if (x.mn == "lea" && src.type == Opnd::Mem && src.index == ZYDIS_REGISTER_NONE && src.base != ZYDIS_REGISTER_NONE &&
               src.base != ZYDIS_REGISTER_RIP) {
        if (const std::optional<u64> base = known[static_cast<std::size_t>(gpr(src.base).slot)]) value = *base + static_cast<u64>(src.disp);
    }
    if (!value) return std::nullopt;
    return dst.width == 4 ? *value & 0xffffffffu : *value;
}

// A register load that gives the same value before the log call as after it: from an immediate, a
// rip-relative constant, a register the call preserves, one the EARLIER repeated load set, or (FRAME) a
// frame slot, which the log call cannot write.
bool BodyLifter::reloads_alike_after_call(const Ins& i, const Ins* earlier, bool frame) const {
    static constexpr std::string_view kLoads[] = {"mov", "movss", "movsd", "movaps", "movups"};
    if (std::find(std::begin(kLoads), std::end(kLoads), i.mn) == std::end(kLoads) || i.ops.size() != 2 || i.ops[0].type != Opnd::Reg) {
        return false;
    }
    const Opnd& src = i.ops[1];
    if (src.type == Opnd::Imm) return true;
    if (src.type == Opnd::Mem) {
        return src.index == ZYDIS_REGISTER_NONE &&
               (src.base == ZYDIS_REGISTER_RIP || (frame && (src.base == ZYDIS_REGISTER_RSP || src.base == ZYDIS_REGISTER_RBP)));
    }
    if (src.type != Opnd::Reg) return false;
    const ZydisRegisterClass cls = ZydisRegisterGetClass(src.reg);
    if (!is_xmm(src.reg) && cls != ZYDIS_REGCLASS_GPR64 && cls != ZYDIS_REGCLASS_GPR32) return false;
    const int slot = reg_slot(src.reg);
    if (slot >= 0 && earlier && earlier->ops.size() == 2 && earlier->ops[0].type == Opnd::Reg && reg_slot(earlier->ops[0].reg) == slot) return true;
    return slot >= 0 && std::find(std::begin(kVolatile), std::end(kVolatile), slot) == std::end(kVolatile);
}

// `lea r, [rip+x]` where x holds exactly TEXT and its terminator.
bool BodyLifter::logs_text(const Ins& i, std::string_view text) const {
    const Opnd& m = i.ops[1];
    if (i.mn != "lea" || m.type != Opnd::Mem || m.base != ZYDIS_REGISTER_RIP || m.index != ZYDIS_REGISTER_NONE) return false;
    const u32 rva = static_cast<u32>(static_cast<i64>(i.rva) + i.len + m.disp);
    const std::vector<u8> bytes = s_.read_rva(rva, static_cast<u32>(text.size() + 1));
    return bytes.size() == text.size() + 1 && bytes.back() == 0 && std::equal(text.begin(), text.end(), bytes.begin());
}

// A bounded byte copy of an inline string (string_t: at most BOUND bytes, then a terminator):
//     loop: r = byte [src+idx]; if !r leave; ++n; byte [dst+idx] = r; ++idx; while n < BOUND
//     OUT: ...; byte [dst+idx] = 0
// The text the source holds at entry is stored at dst as one value; a source it cannot name leaves dst
// forgotten. The loop's registers become unknown. Returns the index after the loop.
std::optional<std::size_t> BodyLifter::string_copy_loop(State& st, std::size_t k) {
    const Ins& je = ins_[k];
    if (je.ops.empty() || je.ops[0].type != Opnd::Imm) return std::nullopt;
    const auto exit_at = a2i_.find(static_cast<u32>(je.ops[0].imm));
    if (exit_at == a2i_.end() || je.mn != "jz" || exit_at->second < 1) return std::nullopt;
    const std::size_t exit_k = exit_at->second;
    std::size_t end = exit_k;   // the index after the loop's jb
    if (ins_[end - 1].mn != "jb" && !lift_kind_off("op_text_loop_shared_end")) {
        // the loop stands apart from its terminator, which it shares with another copy: `jb L; jmp OUT`
        std::size_t jump = k + 1;
        while (jump < ins_.size() && jump < k + 8 && ins_[jump].mn != "jb") ++jump;
        ++jump;
        if (jump >= ins_.size() || ins_[jump].mn != "jmp" || ins_[jump].ops.empty() || ins_[jump].ops[0].type != Opnd::Imm ||
            ins_[jump].ops[0].imm != je.ops[0].imm)
            return std::nullopt;
        end = jump;
    }
    const Ins& back = ins_[end - 1];
    if (back.mn != "jb" || back.ops.empty() || back.ops[0].type != Opnd::Imm) return std::nullopt;
    const auto top_at = a2i_.find(static_cast<u32>(back.ops[0].imm));
    if (top_at == a2i_.end() || top_at->second > k) return std::nullopt;
    std::optional<i64> bound;
    int counter = -1;
    std::set<int> written;
    std::vector<std::size_t> loads, stores;
    for (std::size_t n = top_at->second; n < end; ++n) {
        const Ins& i = ins_[n];
        if (n == k || n == end - 1 || i.mn == "test") continue;
        const std::vector<Opnd>& o = i.ops;
        if (i.mn == "cmp" && o.size() == 2 && o[1].type == Opnd::Imm && o[0].type == Opnd::Reg) {
            bound = o[1].imm;
            counter = gpr(o[0].reg).slot;
        } else if (i.mn == "inc" && !o.empty() && o[0].type == Opnd::Reg) {
            written.insert(gpr(o[0].reg).slot);
        } else if (i.mn == "movzx" && o.size() == 2 && o[0].type == Opnd::Reg && o[1].type == Opnd::Mem && o[1].size == 1) {
            written.insert(gpr(o[0].reg).slot);
            loads.push_back(n);
        } else if (i.mn == "mov" && o.size() == 2 && o[0].type == Opnd::Mem && o[0].size == 1 && o[1].type == Opnd::Reg) {
            stores.push_back(n);
        } else {
            return std::nullopt;
        }
    }
    if (!bound || stores.size() != 1 || loads.size() != 1) return std::nullopt;
    const Ins& load_i = ins_[loads[0]];
    const Ins& store_i = ins_[stores[0]];
    const Opnd& load_m = load_i.ops[1];
    const Opnd& store_m = store_i.ops[0];
    // only the load and test before this branch ran of the first pass; the counter moves before the store
    const std::set<int> moved{counter, gpr(load_i.ops[0].reg).slot};
    bool overlap = false;
    for (const Opnd* m : {&load_m, &store_m}) {
        for (const ZydisRegister r : {m->base, m->index}) {
            if (r != ZYDIS_REGISTER_NONE && moved.contains(gpr(r).slot)) overlap = true;
        }
    }
    Id dst = overlap ? kNone : address(st, store_i, store_m);
    Id text = kNone;
    if (dst == kNone || type(dst) != T::P || V[dst].s != "fp") {
        // a copy at an index this cannot name is forgotten, as before the text model
        const Id base = store_m.base != ZYDIS_REGISTER_NONE ? reg(st, store_m.base) : kNone;
        if (base == kNone || type(base) != T::P || V[base].s != "fp" || store_m.index == ZYDIS_REGISTER_NONE) return std::nullopt;
        dst = ptr("fp", V[base].off + store_m.disp);
    } else {
        text = text_at(st, address(st, load_i, load_m), *bound);
    }
    const i64 start = V[dst].off;
    overwrite(st.frame, start, *bound + 1);
    if (text != kNone) st.frame[start] = {*bound + 1, text};
    copied_.insert(start);
    written.insert(counter);
    for (const int r : written) st.regs[static_cast<std::size_t>(r)] = kNone;
    st.flags.reset();
    return exit_k;
}

// MSVC's inline text compare of two string_t buffers (a STRINGEQUAL compiled into its reader):
//   top: c = byte [p+da]; [one = 1]; if !c and byte [p+db] == 0 goto EQ
//   L1:  d = byte [p+db]; unless f, c and d to lower case when in A..Z
//   CMP: if c < d goto LT; if c > d goto GT; ++p; goto top
//   EQ:  r = 0, to J    GT: r = one, to J (or GT is J, r already 1)    LT: r = -1    J:
// The second layout presets -1 in a register m (at the top in either order with one = 1, or ahead
// of the loop) and LT is r = m.
// r is the sign of the first differing signed byte. With the case flag f a constant, the loop is one
// operator, scmp (exact) or sicmp (folded). Returns J, or nullopt for any other shape.
// first_bytes_known: the dispatcher reached the loop with its first tests decided, because a text held byte by
// byte in the frame (an empty default) is a constant; the loop lifts only if the other text is not one.
std::optional<std::size_t> BodyLifter::string_compare_loop(State& st, std::size_t k, bool first_bytes_known) {
    if (lift_kind_off("op_text_compare") || k < 2 || k + 19 > ins_.size()) return std::nullopt;
    if (first_bytes_known && lift_kind_off("op_text_compare_known_bytes")) return std::nullopt;
    const auto is = [&](std::size_t n, std::string_view mn) { return n < ins_.size() && ins_[n].mn == mn; };
    const auto jump_of = [&](std::size_t n) -> std::optional<std::size_t> {
        const Ins& i = ins_[n];
        if (i.ops.empty() || i.ops[0].type != Opnd::Imm) return std::nullopt;
        const auto at = a2i_.find(static_cast<u32>(i.ops[0].imm));
        if (at == a2i_.end()) return std::nullopt;
        return at->second;
    };
    const auto reg_slot = [&](const Opnd& o) { return o.type == Opnd::Reg ? gpr(o.reg).slot : -1; };
    const auto is_byte_load = [&](std::size_t n) {
        const Ins& i = ins_[n];
        return is(n, "movzx") && i.ops.size() == 2 && i.ops[0].type == Opnd::Reg && i.ops[1].type == Opnd::Mem && i.ops[1].size == 1;
    };
    const auto holds = [&](const Opnd& o, u64 value) {
        if (o.type == Opnd::Imm) return static_cast<u64>(o.imm) == value;
        if (o.type != Opnd::Reg) return false;
        const Id v = reg(st, o.reg);
        return is_c(v) && V[v].c == value;
    };
    if (!is(k, "jnz") || !is(k - 1, "test") || jump_of(k) != k + 3) return std::nullopt;
    std::size_t top = k - 2;
    int one_slot = -1, minus_one_slot = -1;
    const bool layout2 = !lift_kind_off("op_text_icmp_layout2");
    for (int presets = 0; presets < (layout2 ? 2 : 1) && top > 0; ++presets) {
        const Ins& w = ins_[top];
        if (w.ops.size() != 2 || w.ops[0].type != Opnd::Reg || w.ops[1].type != Opnd::Imm) break;
        const int r = reg_slot(w.ops[0]);
        if (one_slot < 0 && r != minus_one_slot && is(top, "mov") && w.ops[1].imm == 1) {
            one_slot = r;
        } else if (layout2 && minus_one_slot < 0 && r != one_slot && is(top, "or") &&
                   (static_cast<u64>(w.ops[1].imm) & 0xFFFFFFFFu) == 0xFFFFFFFFu) {
            minus_one_slot = r;
        } else {
            break;
        }
        --top;
    }
    if (!is_byte_load(top) || !is_byte_load(k + 3)) return std::nullopt;
    const Ins& load_a = ins_[top];
    const Ins& load_b = ins_[k + 3];
    const Opnd& mem_a = load_a.ops[1];
    const Opnd& mem_b = load_b.ops[1];
    const int c = reg_slot(load_a.ops[0]), d = reg_slot(load_b.ops[0]);
    const int p = mem_a.base != ZYDIS_REGISTER_NONE ? gpr(mem_a.base).slot : -1;
    if (p < 0 || mem_a.index != ZYDIS_REGISTER_NONE || mem_b.index != ZYDIS_REGISTER_NONE || mem_b.base == ZYDIS_REGISTER_NONE ||
        gpr(mem_b.base).slot != p || c == p || d == p || c == d) {
        return std::nullopt;
    }
    const Ins& test_c = ins_[k - 1];
    if (test_c.ops.size() != 2 || reg_slot(test_c.ops[0]) != c || reg_slot(test_c.ops[1]) != c) return std::nullopt;
    const Ins& cmp_end = ins_[k + 1];
    if (!is(k + 1, "cmp") || cmp_end.ops.size() != 2 || cmp_end.ops[0].type != Opnd::Mem || cmp_end.ops[0].size != 1 ||
        cmp_end.ops[0].disp != mem_b.disp || cmp_end.ops[0].index != ZYDIS_REGISTER_NONE || cmp_end.ops[0].base == ZYDIS_REGISTER_NONE ||
        gpr(cmp_end.ops[0].base).slot != p || !holds(cmp_end.ops[1], 0)) {
        return std::nullopt;
    }
    if (!is(k + 2, "jz")) return std::nullopt;
    const std::optional<std::size_t> eq = jump_of(k + 2);
    const Ins& test_f = ins_[k + 4];
    if (!is(k + 4, "test") || test_f.ops.size() != 2 || test_f.ops[0].type != Opnd::Reg || reg_slot(test_f.ops[1]) != reg_slot(test_f.ops[0])) {
        return std::nullopt;
    }
    const Id flag = reg(st, test_f.ops[0].reg);
    if (!is_c(flag) || !is(k + 5, "jnz") || jump_of(k + 5) != k + 14) return std::nullopt;
    for (const auto& [at, folded] : {std::pair{k + 6, c}, std::pair{k + 10, d}}) {
        const Ins& lea = ins_[at];
        if (!is(at, "lea") || lea.ops.size() != 2 || lea.ops[1].type != Opnd::Mem || lea.ops[1].disp != -0x41 ||
            lea.ops[1].base == ZYDIS_REGISTER_NONE || gpr(lea.ops[1].base).slot != folded || lea.ops[1].index != ZYDIS_REGISTER_NONE) {
            return std::nullopt;
        }
        const int scratch = reg_slot(lea.ops[0]);
        if (!is(at + 1, "cmp") || ins_[at + 1].ops.size() != 2 || reg_slot(ins_[at + 1].ops[0]) != scratch || !holds(ins_[at + 1].ops[1], 0x19)) {
            return std::nullopt;
        }
        if (!is(at + 2, "jnbe") || jump_of(at + 2) != at + 4) return std::nullopt;
        if (!is(at + 3, "add") || ins_[at + 3].ops.size() != 2 || reg_slot(ins_[at + 3].ops[0]) != folded || !holds(ins_[at + 3].ops[1], 0x20)) {
            return std::nullopt;
        }
    }
    const Ins& cmp_cd = ins_[k + 14];
    if (!is(k + 14, "cmp") || cmp_cd.ops.size() != 2 || reg_slot(cmp_cd.ops[0]) != c || reg_slot(cmp_cd.ops[1]) != d) return std::nullopt;
    // xs_compare is a signed byte compare; a compare of zero-extended bytes is an unsigned one
    const bool byte_compare = cmp_cd.ops[0].size == 1 && cmp_cd.ops[1].size == 1;
    if (!is(k + 15, "jl") || !is(k + 16, "jnle") || !is(k + 17, "inc") || reg_slot(ins_[k + 17].ops[0]) != p) return std::nullopt;
    if (!is(k + 18, "jmp") || jump_of(k + 18) != top) return std::nullopt;
    const std::optional<std::size_t> lt = jump_of(k + 15), gt = jump_of(k + 16);
    if (!eq || !lt || !gt) return std::nullopt;
    // the presets hold their constants at every arm only if the loop body never writes them
    const int scratch_c = reg_slot(ins_[k + 6].ops[0]), scratch_d = reg_slot(ins_[k + 10].ops[0]);
    const auto loop_writes = [&](int at) { return at == c || at == d || at == p || at == scratch_c || at == scratch_d; };
    if ((one_slot >= 0 && loop_writes(one_slot)) || (minus_one_slot >= 0 && loop_writes(minus_one_slot))) return std::nullopt;
    // the loop's own `mov one, 1` has not run yet on this path
    const auto is_one = [&](const Opnd& o) { return (one_slot >= 0 && reg_slot(o) == one_slot) || holds(o, 1); };
    // Each arm leaves its result, 0 (EQ), -1 (LT) or 1 (GT), in one register at one join. It writes it
    // (`mov r, 0`, `or r, -1`, `mov r, 1`) and jumps or falls into the join, or jumps straight to the join
    // with the register preset to it before the loop.
    const auto writes_value = [&](std::size_t n, int value) {
        const Ins& w = ins_[n];
        if (w.ops.size() != 2 || w.ops[0].type != Opnd::Reg) return false;
        // a register's value before the loop is its value at the arm only if the loop never writes it (the
        // `one` preset is checked above)
        if (w.ops[1].type == Opnd::Reg && reg_slot(w.ops[1]) != one_slot && loop_writes(reg_slot(w.ops[1]))) return false;
        if (value == -1) {
            if (layout2 && is(n, "mov") && w.ops[1].type == Opnd::Reg) {
                const Id m = reg(st, w.ops[1].reg);
                return is_c(m) && (V[m].c & 0xFFFFFFFFu) == 0xFFFFFFFFu;
            }
            return is(n, "or") && w.ops[1].type == Opnd::Imm && (static_cast<u64>(w.ops[1].imm) & 0xFFFFFFFFu) == 0xFFFFFFFFu;
        }
        return is(n, "mov") && (value == 0 ? holds(w.ops[1], 0) : is_one(w.ops[1]));
    };
    struct Arm {
        std::size_t at;
        int         value;
        bool        written = false;
    };
    // MSVC may give each arm its own copy of the join's tail: identical instructions up to the ret are one join
    const auto same_join = [&](std::size_t x, std::size_t y) {
        if (x == y) return true;
        if (lift_kind_off("op_text_compare_tail_copies")) return false;
        for (std::size_t j = 0; j < 16 && x + j < ins_.size() && y + j < ins_.size(); ++j) {
            const Ins &a = ins_[x + j], &b = ins_[y + j];
            if (!same_effect(a, b)) return false;
            if (a.mn == "ret") return true;
            if (a.mn.starts_with("j") || a.mn == "call") return false;
        }
        return false;
    };
    std::array<Arm, 3> arms{{{*eq, 0}, {*lt, -1}, {*gt, 1}}};
    const Opnd* out = nullptr;
    std::optional<std::size_t> join;
    for (Arm& arm : arms) {
        if (arm.at + 1 >= ins_.size() || !writes_value(arm.at, arm.value)) continue;
        const std::optional<std::size_t> to = is(arm.at + 1, "jmp") ? jump_of(arm.at + 1) : std::optional<std::size_t>(arm.at + 1);
        if (!to || (out && (reg_slot(*out) != reg_slot(ins_[arm.at].ops[0]) || !same_join(*join, *to)))) return std::nullopt;
        out = &ins_[arm.at].ops[0];
        if (!join) join = to;
        arm.written = true;
    }
    if (!out) return std::nullopt;
    const int out_slot = reg_slot(*out);
    // a value preset before the loop survives it only in a register the loop never writes
    const bool out_kept = !loop_writes(out_slot);
    const Id preset = reg(st, out->reg);
    for (const Arm& arm : arms) {
        if (arm.written) continue;
        const bool held = arm.value == 1   ? is_one(*out)
                          : arm.value == 0 ? holds(*out, 0)
                                           : is_c(preset) && (V[preset].c & 0xFFFFFFFFu) == 0xFFFFFFFFu;
        if (!same_join(arm.at, *join) || !out_kept || !held) return std::nullopt;
    }
    const Id a = text_at(st, address(st, load_a, mem_a), 63);
    const Id b = text_at(st, address(st, load_b, mem_b), 63);
    if (a == kNone || b == kNone) return std::nullopt;
    // two constant texts compare byte by byte on the walk itself, as before
    const auto constant_text = [&](Id t) { return V[t].k == K::Leaf && V[t].s.starts_with("s "); };
    if (first_bytes_known && constant_text(a) && constant_text(b)) return std::nullopt;
    if (!byte_compare) throw Unlifted{"a text compare loop compares wider than a byte"};
    const Id result = op(V[flag].c != 0 ? "scmp" : "sicmp", T::I, {a, b});
    for (const int r : {c, d, p, scratch_c, scratch_d}) st.regs[static_cast<std::size_t>(r)] = kNone;
    if (one_slot >= 0) st.regs[static_cast<std::size_t>(one_slot)] = C(T::I, 1);
    st.regs[static_cast<std::size_t>(out_slot)] = result;
    st.flags.reset();
    return join;
}

// MSVC's inline STRINGLENGTH: the UTF-8 characters before the terminator, at most 64. A 3-byte lead
// (1110xxxx) before two continuation bytes (10xxxxxx), or a 2-byte lead (110xxxxx) before one, is one
// character; any other byte is one:
//   top:  b = byte [p]; if !b goto OUT; if (b & 0xf0) != 0xe0 goto TWO
//         if ([p+1] & 0xc0) != 0x80 or ([p+2] & 0xc0) != 0x80 goto TWO; x = 3, to STEP
//   TWO:  b &= 0xe0; if b != 0xc0 goto ONE; x = [p+1] & b (0xc0 here); if x == 0x80 { x = 2, to STEP }
//   ONE:  x = 1
//   STEP: ++n; p += x; if n < 0x40 goto top
//   OUT:
// The width register (here x) and the second-byte register in TWO may be either x or b, and the width may be
// copied once at STEP before the add. With n zero at entry the loop is one operator, slen, which n holds at OUT. Returns OUT, or nullopt for any other shape.
std::optional<std::size_t> BodyLifter::string_length_loop(State& st, std::size_t k) {
    constexpr std::size_t kOut = 28;
    if (lift_kind_off("op_text_length") || k < 2 || k + kOut >= ins_.size()) return std::nullopt;
    const auto reg_slot = [&](const Opnd& o) { return o.type == Opnd::Reg ? gpr(o.reg).slot : -1; };
    const auto is = [&](std::size_t n, std::string_view mn, std::size_t operands) {
        return ins_[n].mn == mn && ins_[n].ops.size() == operands;
    };
    const auto jumps_to = [&](std::size_t n, std::string_view mn, std::size_t to) {
        if (!is(n, mn, 1) || ins_[n].ops[0].type != Opnd::Imm) return false;
        const auto at = a2i_.find(static_cast<u32>(ins_[n].ops[0].imm));
        return at != a2i_.end() && at->second == to;
    };
    // the loop's byte compares are 8-bit, so an immediate is matched on its low byte whatever its sign extension
    const auto byte_imm = [](const Opnd& o, u64 value) { return o.type == Opnd::Imm && (static_cast<u64>(o.imm) & 0xFFu) == value; };
    const auto reg_imm = [&](std::size_t n, std::string_view mn, int slot, u64 value) {
        return is(n, mn, 2) && reg_slot(ins_[n].ops[0]) == slot && byte_imm(ins_[n].ops[1], value);
    };
    const auto reg_exact = [&](std::size_t n, std::string_view mn, int slot, i64 value) {
        return is(n, mn, 2) && reg_slot(ins_[n].ops[0]) == slot && ins_[n].ops[1].type == Opnd::Imm && ins_[n].ops[1].imm == value;
    };
    const std::size_t top = k - 2;
    if (!is(top, "movzx", 2) || ins_[top].ops[0].type != Opnd::Reg) return std::nullopt;
    const Opnd& text_mem = ins_[top].ops[1];
    if (text_mem.type != Opnd::Mem || text_mem.size != 1 || text_mem.base == ZYDIS_REGISTER_NONE || text_mem.index != ZYDIS_REGISTER_NONE ||
        text_mem.disp != 0) {
        return std::nullopt;
    }
    const int b = reg_slot(ins_[top].ops[0]), p = gpr(text_mem.base).slot;
    const auto byte_at = [&](std::size_t n, int slot, i64 disp) {
        if (!is(n, "movzx", 2) || reg_slot(ins_[n].ops[0]) != slot) return false;
        const Opnd& m = ins_[n].ops[1];
        return m.type == Opnd::Mem && m.size == 1 && m.base != ZYDIS_REGISTER_NONE && gpr(m.base).slot == p &&
               m.index == ZYDIS_REGISTER_NONE && m.disp == disp;
    };
    if (!is(k - 1, "test", 2) || reg_slot(ins_[k - 1].ops[0]) != b || reg_slot(ins_[k - 1].ops[1]) != b) return std::nullopt;
    if (!is(k, "jz", 1) || !is(k + 1, "movzx", 2) || reg_slot(ins_[k + 1].ops[1]) != b) return std::nullopt;
    const int x = reg_slot(ins_[k + 1].ops[0]);
    const std::size_t two = k + 15, one = k + 23, step = k + 24;
    if (!reg_imm(k + 2, "and", x, 0xF0) || !reg_imm(k + 3, "cmp", x, 0xE0) || !jumps_to(k + 4, "jnz", two)) return std::nullopt;
    for (const auto& [at, disp] : {std::pair<std::size_t, i64>{k + 5, 1}, std::pair<std::size_t, i64>{k + 9, 2}}) {
        if (!byte_at(at, x, disp) || !reg_imm(at + 1, "and", x, 0xC0) || !reg_imm(at + 2, "cmp", x, 0x80) || !jumps_to(at + 3, "jnz", two)) {
            return std::nullopt;
        }
    }
    // the byte width goes to x or to b, whichever register allocation picked, and may be copied once before the add
    if (!is(k + 13, "mov", 2)) return std::nullopt;
    const int width = reg_slot(ins_[k + 13].ops[0]);
    // the 3 may come from a register that holds it before the loop
    const int kept = reg_slot(ins_[k + 13].ops[1]);
    if (kept >= 0) {
        const Id three = st.regs[static_cast<std::size_t>(kept)];
        if (lift_kind_off("op_text_length_kept_three") || kept == x || kept == b || kept == p || three == kNone || !is_c(three) || V[three].c != 3) return std::nullopt;
    }
    if ((width != x && width != b) || (kept < 0 && !reg_exact(k + 13, "mov", width, 3)) || !jumps_to(k + 14, "jmp", step)) return std::nullopt;
    if (!reg_imm(two, "and", b, 0xE0) || !reg_imm(two + 1, "cmp", b, 0xC0) || !jumps_to(two + 2, "jnz", one)) return std::nullopt;
    if (!is(two + 3, "movzx", 2)) return std::nullopt;
    const int second = reg_slot(ins_[two + 3].ops[0]);
    // b is 0xc0 on this path, so masking with it (while it still holds it) is masking with 0xc0
    const bool mask_ok = is(two + 4, "and", 2) && reg_slot(ins_[two + 4].ops[0]) == second &&
                         ((second != b && reg_slot(ins_[two + 4].ops[1]) == b) || byte_imm(ins_[two + 4].ops[1], 0xC0));
    if ((second != x && second != b) || !byte_at(two + 3, second, 1) || !mask_ok || !reg_imm(two + 5, "cmp", second, 0x80) ||
        !reg_exact(two + 6, "mov", width, 2) || !jumps_to(two + 7, "jz", step)) {
        return std::nullopt;
    }
    if (!reg_exact(one, "mov", width, 1)) return std::nullopt;
    std::size_t inc = step;
    int added = width;
    if (is(step, "mov", 2) && ins_[step].ops[1].type == Opnd::Reg && reg_slot(ins_[step].ops[1]) == width) {
        added = reg_slot(ins_[step].ops[0]);
        ++inc;
    }
    if (!is(inc, "inc", 1)) return std::nullopt;
    const int n = reg_slot(ins_[inc].ops[0]);
    if (kept >= 0 && (kept == n || kept == added)) return std::nullopt;
    if (!is(inc + 1, "add", 2) || reg_slot(ins_[inc + 1].ops[0]) != p || reg_slot(ins_[inc + 1].ops[1]) != added ||
        !reg_exact(inc + 2, "cmp", n, 0x40) || !jumps_to(inc + 3, "jb", top)) {
        return std::nullopt;
    }
    const std::size_t out = inc + 4;
    if (n < 0 || x < 0 || b < 0 || added < 0 || std::set<int>{n, x, b, p}.size() != 4 || n == added || p == added ||
        !jumps_to(k, "jz", out)) {
        return std::nullopt;
    }
    const Id count = reg(st, ins_[inc].ops[0].reg);
    if (!is_c(count) || V[count].c != 0) return std::nullopt;
    const Id text = text_at(st, address(st, ins_[top], text_mem), 63);
    if (text == kNone) return std::nullopt;
    for (const int r : {b, x, p, added}) st.regs[static_cast<std::size_t>(r)] = kNone;
    st.regs[static_cast<std::size_t>(n)] = op("slen", T::I, {text});
    st.flags.reset();
    return out;
}

// MSVC's STRINGUPPER, inline or as the class's Execute: at most 63 bytes copied with a..z moved to A..Z:
//   top:  a = byte [p]; if !a goto OUT; c = a; if a - 0x61 <= 0x19 { c -= 0x20 }
//   KEEP: ++n; byte [dst] = c; ++p; if n < 0x3f goto top
//   OUT:  the terminator at dst + n
// dst moves with p: [p+d], or [r+p] with r = dst - src fixed across the loop. With n zero at entry the loop is one
// operator, supper, stored whole at dst. Returns OUT, or nullopt for any other shape.
std::optional<std::size_t> BodyLifter::string_upper_loop(State& st, std::size_t k) {
    if (lift_kind_off("op_text_upper") || k < 2 || k + 11 > ins_.size()) return std::nullopt;
    const auto reg_slot = [&](const Opnd& o) { return o.type == Opnd::Reg ? gpr(o.reg).slot : -1; };
    const auto is = [&](std::size_t n, std::string_view mn, std::size_t operands) {
        return ins_[n].mn == mn && ins_[n].ops.size() == operands;
    };
    const auto jumps_to = [&](std::size_t n, std::string_view mn, std::size_t to) {
        if (!is(n, mn, 1) || ins_[n].ops[0].type != Opnd::Imm) return false;
        const auto at = a2i_.find(static_cast<u32>(ins_[n].ops[0].imm));
        return at != a2i_.end() && at->second == to;
    };
    const auto reg_exact = [&](std::size_t n, std::string_view mn, int slot, i64 value) {
        return is(n, mn, 2) && reg_slot(ins_[n].ops[0]) == slot && ins_[n].ops[1].type == Opnd::Imm && ins_[n].ops[1].imm == value;
    };
    const std::size_t top = k - 2, keep = k + 6, out = k + 11;
    if (!is(top, "movzx", 2) || ins_[top].ops[0].type != Opnd::Reg) return std::nullopt;
    const Opnd& src_m = ins_[top].ops[1];
    if (src_m.type != Opnd::Mem || src_m.size != 1 || src_m.base == ZYDIS_REGISTER_NONE || src_m.base == ZYDIS_REGISTER_RIP ||
        src_m.index != ZYDIS_REGISTER_NONE) {
        return std::nullopt;
    }
    const int a = reg_slot(ins_[top].ops[0]), p = gpr(src_m.base).slot;
    if (!is(k - 1, "test", 2) || reg_slot(ins_[k - 1].ops[0]) != a || reg_slot(ins_[k - 1].ops[1]) != a || !jumps_to(k, "jz", out)) {
        return std::nullopt;
    }
    if (!is(k + 1, "lea", 2)) return std::nullopt;
    const Opnd& minus = ins_[k + 1].ops[1];
    if (minus.type != Opnd::Mem || minus.base == ZYDIS_REGISTER_NONE || minus.base == ZYDIS_REGISTER_RIP ||
        gpr(minus.base).slot != a || minus.index != ZYDIS_REGISTER_NONE || minus.disp != -0x61) {
        return std::nullopt;
    }
    const int c = reg_slot(ins_[k + 1].ops[0]);
    // a byte or a dword compare of (a - 0x61) is the same test: a is a zero-extended byte
    if (!reg_exact(k + 2, "cmp", c, 0x19) || !(is(k + 3, "movsx", 2) || is(k + 3, "movzx", 2)) ||
        reg_slot(ins_[k + 3].ops[0]) != c || reg_slot(ins_[k + 3].ops[1]) != a || !jumps_to(k + 4, "jnbe", keep) ||
        !reg_exact(k + 5, "sub", c, 0x20) || !is(keep, "inc", 1)) {
        return std::nullopt;
    }
    const int n = reg_slot(ins_[keep].ops[0]);
    const Ins& store_i = ins_[keep + 1];
    if (!is(keep + 1, "mov", 2) || store_i.ops[0].type != Opnd::Mem || store_i.ops[0].size != 1 || reg_slot(store_i.ops[1]) != c ||
        !is(keep + 2, "inc", 1) || reg_slot(ins_[keep + 2].ops[0]) != p || !reg_exact(keep + 3, "cmp", n, 0x3F) ||
        !jumps_to(keep + 4, "jb", top)) {
        return std::nullopt;
    }
    if (a < 0 || c < 0 || n < 0 || p < 0 || std::set<int>{a, c, n, p}.size() != 4) return std::nullopt;
    // dst steps with p once per byte only when p is in the address exactly once, unscaled, beside a register the loop never writes
    const Opnd& dst_m = store_i.ops[0];
    const int dst_base = dst_m.base == ZYDIS_REGISTER_NONE || dst_m.base == ZYDIS_REGISTER_RIP ? -2 : gpr(dst_m.base).slot;
    const int dst_index = dst_m.index == ZYDIS_REGISTER_NONE ? -2 : gpr(dst_m.index).slot;
    const bool p_base = dst_base == p && (dst_index == -2 || (dst_m.scale == 1 && dst_index != a && dst_index != c && dst_index != n && dst_index != p));
    const bool p_index = dst_index == p && dst_m.scale == 1 && dst_base != -2 && dst_base != a && dst_base != c && dst_base != n;
    if (!p_base && !p_index) return std::nullopt;
    const Id count = reg(st, ins_[keep].ops[0].reg);
    if (!is_c(count) || V[count].c != 0) return std::nullopt;
    const Id src = address(st, ins_[top], src_m);
    const Id dst = address(st, store_i, dst_m);
    if (src == kNone || dst == kNone || V[src].k != K::Ptr || V[dst].k != K::Ptr || V[dst].s != "fp") return std::nullopt;
    // the loop would read bytes it already wrote
    if (V[src].s == "fp" && V[dst].off > V[src].off - 64 && V[dst].off < V[src].off + 64) return std::nullopt;
    const Id text = text_at(st, src, 63);
    if (text == kNone) return std::nullopt;
    const i64 start = V[dst].off;
    overwrite(st.frame, start, 64);
    st.frame[start] = {64, op("supper", T::S, {text})};
    copied_.insert(start);
    for (const int r : {a, c, n, p}) st.regs[static_cast<std::size_t>(r)] = kNone;
    st.flags.reset();
    return out;
}

// What an engine step's own log call prints from the frame or from a computed register. Constants, variables and the
// step's own outputs are the data lift's.
void BodyLifter::record_log_arguments(State& st, const Ins& call) {
    if (stores_ || lift_kind_off("expr_trace_computed")) return;
    constexpr int kFirstSlot = 3, kLastSlot = 10;
    const Id sp = st.regs[kRsp];
    for (int slot = kFirstSlot; slot <= kLastSlot; ++slot) {
        Id v = kNone;
        if (slot == kFirstSlot) {
            v = st.regs[kR8 + 1];   // r9
        } else if (sp != kNone && V[sp].k == K::Ptr && V[sp].s == "fp") {
            const auto at = st.frame.find(V[sp].off + 8 * slot);
            if (at != st.frame.end()) v = at->second.v;
        }
        if (v != kNone && ((V[v].k == K::Ptr && V[v].s == "fp") || V[v].k == K::Psel)) v = text_at(st, v, 63);
        else if (v != kNone && type(v) != T::I && type(v) != T::B) v = kNone;
        const auto [seen, fresh] = log_arguments.try_emplace(log_argument_key(call.rva, slot), v);
        if (!fresh && seen->second != v) seen->second = kNone;
    }
}

Id BodyLifter::text_at(State& st, Id a, i64 bound) {
    if (a == kNone) return kNone;
    if (V[a].k == K::Psel) {
        const Node n = V[a];
        const Id x = text_at(st, n.args[1], bound);
        const Id y = text_at(st, n.args[2], bound);
        return sel(n.args[0], x, y);
    }
    if (type(a) != T::P) return kNone;
    const std::string kind = V[a].s;
    const i64 off = V[a].off;
    std::string text;
    if (kind == "rip") {
        if (off < 0 || off > 0xFFFFFFFF) return kNone;
        // a writable global's image bytes are only its initial value (2.6 V2)
        if (!const_symbol(static_cast<u32>(off))) {
            if (stores_) throw Unlifted{stores_->cls + "'s body reads a text that is not a constant"};
            s_.unpooled_rip_texts.emplace(proc_, off);
        }
        const std::vector<u8> raw = s_.read_rva(static_cast<u32>(off), static_cast<std::size_t>(bound));
        const auto zero = std::find(raw.begin(), raw.end(), u8{0});
        if (static_cast<i64>(raw.size()) < bound && zero == raw.end()) return kNone;
        text.assign(raw.begin(), zero);
    } else if (kind == "params") {   // a text parameter, held inline in the caller's parameter block
        return leaf(T::S, "fparam s " + std::to_string(off));
    } else if (kind == "argtext") {
        return off == 0 ? caller_text_ : kNone;
    } else if (kind == "data") {
        const auto m = s_.exec_data.find(off);
        if (m == s_.exec_data.end() || lower(m->second.tname) != "string_t") return kNone;
        return leaf(T::S, "var " + m->second.name);
    } else if (kind == "fp") {
        const auto got = st.frame.find(off);
        if (got != st.frame.end() && got->second.v != kNone && type(got->second.v) == T::S)
            return got->second.size <= bound + 1 ? got->second.v : kNone;   // a longer text would be cut here
        // a string_t copied whole in pieces of one text, as an xmm block move does
        Id whole = kNone;
        for (i64 k = 0; k < 64;) {
            const auto g = st.frame.find(off + k);
            const Id chunk = g != st.frame.end() ? g->second.v : kNone;
            if (chunk == kNone || V[chunk].k != K::Tchunk || V[chunk].off != k || (whole != kNone && whole != V[chunk].args[0])) {
                whole = kNone;
                break;
            }
            whole = V[chunk].args[0];
            k += g->second.size;
        }
        if (whole != kNone) return bound >= 63 ? whole : kNone;
        while (static_cast<i64>(text.size()) < bound) {
            const auto g = st.frame.find(off + static_cast<i64>(text.size()));
            if (g == st.frame.end() || g->second.size != 1 || !is_c(g->second.v)) return kNone;
            if ((V[g->second.v].c & 0xFF) == 0) break;
            text.push_back(static_cast<char>(V[g->second.v].c & 0xFF));
        }
    } else {
        return kNone;
    }
    std::string hex;
    for (const char c : text) hex += hex_text(static_cast<u8>(c), 2);
    return leaf(T::S, "s " + hex);
}

// A leaf an engine input may hold as its whole value. A thread member (a For Loop's `iteratorcount`) is
// read nowhere else: the data-edge lift has no source for it.
bool plain_input_leaf(std::string_view leaf) {
    return leaf.starts_with("s ") || leaf.starts_with("fparam ") || leaf.starts_with("port ") || leaf == "qarg 1" ||
           (leaf == "farg 1" && !lift_kind_off("op_accessor_float_arg_input")) ||
           (leaf.starts_with("thread ") && !lift_kind_off("op_thread_member_input"));
}

// A number variable, or one part of a vector variable, stored into one part of a vector input
bool number_variable(const Node& n) {
    return n.t == T::F && n.s.starts_with("var ") && !lift_kind_off("op_vector_part_variable");
}

// An operator the body computes into an engine node's input block (arena's BALANCEQUERY `key` =
// matchisprivate ? one symbol : another), or a text constant, has no edge form; the node's Get reads it from here.

// The parameter offset whose words a body stored at off, off + 8 (one qword or two dwords) and off + 16: an actor
// copied word by word from the calling function's actor parameter is that parameter.
std::optional<i64> BodyLifter::actor_param_copy(const Places& places, i64 off) {
    const auto word = [&](i64 at, i64 size) -> std::optional<i64> {
        const auto got = places.find(at);
        if (got == places.end() || got->second.size != size || got->second.v == kNone || V[got->second.v].k != K::Leaf)
            return std::nullopt;
        const std::string head = size == 8 ? "fparam q " : "fparam i ";
        const std::string& s = V[got->second.v].s;
        if (!s.starts_with(head) || s.size() == head.size() ||
            !std::all_of(s.begin() + head.size(), s.end(), [](char c) { return c >= '0' && c <= '9'; }))
            return std::nullopt;
        return std::stoll(s.substr(head.size())) - (at - off);
    };
    const std::optional<i64> base = word(off, 8);
    const bool middle = places.contains(off + 12) ? word(off + 8, 4) == base && word(off + 12, 4) == base : word(off + 8, 8) == base;
    if (!base || *base < 0 || !middle || word(off + 16, 8) != base) return std::nullopt;
    return base;
}

void BodyLifter::record_inputs(State& st, const Ins& i, Id blk) {
    if (blk == kNone || type(blk) != T::P || V[blk].s != "fp") return;
    const i64 blk_off = V[blk].off;
    const std::optional<BodyFrames::Place> head = s_.frames.place(blk_off, place_rva(i));
    if (!head) return;
    if (std::find(evaluated_.begin(), evaluated_.end(), head->node) == evaluated_.end()) evaluated_.push_back(head->node);
    st.trail.nodes.push_back(head->node);
    if (head->cls.find("RANDOM") != std::string::npos) st.trail.settled = false;
    const auto text_member = [&](const BodyFrames::Place& p) {
        for (const auto& [member_off, mi] : s_.frames.struct_map(p.cls)) {
            if (mi.name == *p.member) return member_char(mi.tname, mi.size) == 's';
        }
        return false;
    };
    const auto actor_member = [&](const BodyFrames::Place& p) {
        for (const auto& [member_off, mi] : s_.frames.struct_map(p.cls)) {
            if (mi.name == *p.member) return mi.size == 24 && lower(mi.tname) == "actor_var_t";
        }
        return false;
    };
    const auto output_only = [&](const BodyFrames::Place& p) {
        const std::string key = p.cls + "|" + *p.member;
        return s_.expression_inputs && s_.output_members.contains(key) && !s_.expression_inputs->contains(key) &&
               !lift_kind_off("op_output_is_no_input");
    };
    const auto note_engine_reads = [&](const std::string& input, Id v) {
        std::unordered_set<Id> read, seen;
        leaves(v, read, seen);
        for (const Id l : read) {
            if (!V[l].s.starts_with("port ")) continue;
            const std::string node = V[l].s.substr(5, V[l].s.find(' ', 5) - 5);
            engine_reads_[head->node].insert(node);
            InputReads& reads = input_reads_[head->node][input];
            reads.nodes.insert(node);
            reads.computed |= V[v].k == K::Op;
        }
    };
    // A float lane of a vector input stored on its own must be the same lane of the value lane 0 holds: the
    // graph feeds the input whole through one data edge (oplift.py check_vector_input_lane)
    const auto check_vector_input_lane = [&](const BodyFrames::Place& p, i64 off, Id v) {
        if (!s_.expression_inputs || !s_.expression_inputs->contains(p.cls + "|" + *p.member)) return;
        Components lanes;
        for (const auto& [member_off, mi] : s_.frames.struct_map(p.cls)) {
            if (mi.name == *p.member) {
                lanes = s_.vector_components(mi.tname);
                break;
            }
        }
        if (lanes.empty() || lanes.front().first != 0) return;
        const std::string& lane0_name = lanes.front().second;
        const auto first = st.frame.find(off - p.delta);
        const Id lane0 = first != st.frame.end() && first->second.size == 4 ? first->second.v : kNone;
        const std::string text0 = lane0 != kNone && V[lane0].k == K::Leaf ? V[lane0].s : "";
        // only a lane of an engine output stands for a data edge that feeds the input whole
        if (!text0.starts_with("port ")) return;
        const auto lane = std::find_if(lanes.begin(), lanes.end(), [&](const auto& c) { return c.first == p.delta; });
        const std::string lane_name = lane != lanes.end() ? lane->second : std::to_string(p.delta);
        const bool same_source = text0.ends_with("." + lane0_name) && lane != lanes.end() && V[v].k == K::Leaf &&
                                 V[v].s == text0.substr(0, text0.size() - lane0_name.size()) + lane_name;
        if (!same_source)
            throw Unlifted{p.cls + " `" + *p.member + "`: its lane " + lane_name + " is not lane " + lane_name +
                           " of the value lane " + lane0_name + " holds, so one data edge cannot feed it"};
    };
    // The part (`x`) a float stored on its own fills in a vector input no single value feeds whole; empty otherwise
    const auto separate_lane = [&](const BodyFrames::Place& p, i64 off, Id v) -> std::string {
        if (!s_.expression_inputs || !s_.expression_inputs->contains(p.cls + "|" + *p.member) || type(v) != T::F || lift_kind_off("op_vector_input_parts"))
            return {};
        const auto& members = s_.frames.struct_map(p.cls);
        const auto member = std::find_if(members.begin(), members.end(), [&](const auto& m) { return m.second.name == *p.member; });
        if (member == members.end()) return {};
        const Components lanes = s_.vector_components(member->second.tname);
        if (lanes.size() < 2 || lanes.front().first != 0) return {};
        const auto first = st.frame.find(off - p.delta);
        if (first == st.frame.end() || first->second.size != 4 || first->second.v == kNone) return {};
        const Node& lane0 = V[first->second.v];
        if (lane0.k == K::Leaf && lane0.s.starts_with("port ") && lane0.s.ends_with("." + lanes.front().second)) {
            // one output's lanes in their own places are one data edge; a lane from elsewhere beside them makes parts
            const std::string output = lane0.s.substr(0, lane0.s.size() - lanes.front().second.size());
            const bool mixed = std::any_of(lanes.begin() + 1, lanes.end(), [&](const auto& c) {
                const auto at = st.frame.find(off - p.delta + c.first);
                if (at == st.frame.end() || at->second.size != 4 || at->second.v == kNone) return false;
                const Node& other = V[at->second.v];
                return other.t == T::F && !(other.k == K::Leaf && other.s == output + c.second);
            });
            if (!mixed || lift_kind_off("op_vector_input_mixed_parts")) return {};
        }
        const auto lane = std::find_if(lanes.begin(), lanes.end(), [&](const auto& c) { return c.first == p.delta; });
        return lane == lanes.end() ? std::string{} : lane->second;
    };
    const auto single_number = [&](const BodyFrames::Place& p) {
        const auto& members = s_.frames.struct_map(p.cls);
        const auto member = std::find_if(members.begin(), members.end(), [&](const auto& m) { return m.second.name == *p.member; });
        return member != members.end() && s_.vector_components(member->second.tname).empty();
    };
    const auto record = [&](const std::string& key, Id v, bool recordable) {
        if (recordable) recordable_inputs_.insert(key);
        const auto [it, fresh] = st.inputs.try_emplace(key, v);
        if (!fresh && it->second != v) it->second.reset();   // set twice on one path
    };
    for (const auto& [off, slot] : st.frame) {
        // a flag stored as its register's low byte is the flag itself
        Id v = slot.v != kNone && V[slot.v].k == K::Lowb ? V[slot.v].args[0] : slot.v;
        if (off < blk_off || v == kNone) continue;
        const std::optional<BodyFrames::Place> place = s_.frames.place(off, place_rva(i));
        if (!place || place->node != head->node || !place->member) continue;
        if (slot.size == 4) {
            if (const std::string part = separate_lane(*place, off, v); !part.empty()) {
                note_engine_reads(*place->member + "_" + part, v);
                // the data-edge lift does not order the parts of one input
                if (const auto reads = input_reads_[head->node].find(*place->member + "_" + part); reads != input_reads_[head->node].end())
                    reads->second.computed = true;
                record(place->node + "|" + *place->member + "." + part, v, V[v].k == K::Op || (V[v].k == K::Leaf && (plain_input_leaf(V[v].s) || number_variable(V[v]))));
                continue;
            }
        }
        if (place->delta != 0) {
            if (!lift_kind_off("op_vector_input_lanes")) check_vector_input_lane(*place, off, v);
            // another node's output stored into a word of this input (6f6afc66's list item symbol as a
            // TRANSFORMEXPRESSION actor's nodeid) is read by this node through the graph's data edge
            if (!lift_kind_off("op_input_word_read")) note_engine_reads(*place->member, v);
            continue;
        }
        // a text whose bytes the body stored one by one: the copy loops of a constant text the compiler ran
        // whole (db94b293's empty STRINGCONST into a STRINGTOSYMBOL leaves just the terminator)
        // An output's constructor zeroes its first byte too (db94's R15NETGAMEEXPRESSION player names): not an input
        if (slot.size == 1 && is_c(v) && text_member(*place) &&
            (!s_.output_members.contains(place->cls + "|" + *place->member) || lift_kind_off("op_text_bytes_not_output"))) {
            const Id text = text_at(st, ptr("fp", off), 63);
            if (text != kNone && !lift_kind_off("op_text_bytes_input")) v = text;
        }
        // a text constant has no edge form either; a parameter read does not either, but recording one reaches
        // nodes stock evaluates on fewer paths than the generated accessor (58fcc84e's 01f8d916), so it stays unset.
        // Another expression's output copied in whole is recorded too: stock_lift keeps it only where the data-edge
        // lift found no edge into the input.
        if (actor_member(*place) && !lift_kind_off("op_actor_input_param")) {
            if (const std::optional<i64> from = actor_param_copy(st.frame, off)) v = leaf(T::A, "fparam a " + std::to_string(*from));
        }
        // stock reuses the bytes of an output nobody has filled yet for a text it is still building
        if (output_only(*place)) continue;
        const bool text_variable = V[v].k == K::Leaf && V[v].s.starts_with("var ") && text_member(*place) && !lift_kind_off("op_text_variable_input");
        const bool plain = V[v].k == K::Leaf && (plain_input_leaf(V[v].s) || text_variable);
        if (slot.size == 4 && V[v].k == K::Leaf && V[v].s.starts_with("port ") && V[v].s.find('.') != std::string::npos && single_number(*place))
            single_lane_inputs.insert(place->node + "|" + *place->member);
        // an output copied whole into this input is moved as chunks: the copy reads that output
        const bool moved = V[v].k == K::Achunk || V[v].k == K::Tchunk;
        note_engine_reads(*place->member, moved && !lift_kind_off("op_moved_output_read") ? V[v].args[0] : v);
        if (engine_call_ && slot.size == 4 && V[v].k == K::Leaf && V[v].s == "farg 1")
            farg_slots_.try_emplace(off, EngineSlot{engine_call_->first, engine_call_->second, off - blk_off});
        const bool passed = slot.size == 4 && v == caller_float_ && single_number(*place);
        record(place->node + "|" + *place->member, v, V[v].k == K::Op || plain || passed);
    }
}

// An input one path sets and another does not is the first's: the node runs only where it is set.
EngineInputs BodyLifter::merge_inputs(Id c, const EngineInputs& taken, const EngineInputs& fall) {
    EngineInputs out = taken;
    const bool by_condition = !lift_kind_off("merged_engine_inputs");
    for (const auto& [key, v] : fall) {
        const auto [it, fresh] = out.try_emplace(key, v);
        if (fresh || !it->second || *it->second == v) continue;
        const Id picked = v && by_condition ? sel(c, *it->second, *v) : kNone;
        if (picked != kNone) it->second = picked;
        else it->second.reset();
    }
    return out;
}

// Whether every divide the body logs is in a value an engine input was recorded with.
bool BodyLifter::inputs_hold_divides() const {
    std::unordered_set<Id> used, reached;
    for (const Id v : input_values_) leaves(v, used, reached);
    return std::all_of(divides_.begin(), divides_.end(), [&](Id d) { return reached.contains(d); });
}

bool BodyLifter::reads_unknown_lane(const Result& r) const {
    std::unordered_set<Id> read, seen;
    for (const Id v : r.lanes) leaves(v, read, seen);
    return std::any_of(read.begin(), read.end(), [&](Id l) { return V[l].s.starts_with(kUnknownLane); });
}

bool BodyLifter::returns_vector_argument(const Result& r, const DstType& dst) const {
    for (std::size_t k = 0; k < r.lanes.size(); ++k) {
        const Node& n = V[r.lanes[k]];
        if (n.k != K::Leaf || n.s != std::string(kUnknownLane) + std::to_string(dst.vector[k].first)) return false;
    }
    return true;
}

void BodyLifter::finish_inputs(const EngineInputs& merged) {
    for (const auto& [key, v] : merged) {
        if (!recordable_inputs_.contains(key)) continue;
        std::optional<std::string> text;
        if (v) {
            const Node& n = V[*v];
            const bool text_variable = n.t == T::S && n.s.starts_with("var ");
            if (n.k != K::Op && *v != caller_float_ && !(n.k == K::Leaf && (plain_input_leaf(n.s) || number_variable(n) || text_variable))) continue;
            try {
                check_value(*v);
                text = serialise(*v);
                input_values_.push_back(*v);
            } catch (const Unlifted&) {
            }
        }
        inputs.emplace(key, std::move(text));
    }
}

std::size_t BodyLifter::target(const Ins& i) const {
    if (i.ops.empty() || i.ops[0].type != Opnd::Imm) throw Unlifted{"indirect or external jump"};
    const auto it = a2i_.find(static_cast<u32>(i.ops[0].imm));
    if (it == a2i_.end()) throw Unlifted{"indirect or external jump"};
    return it->second;
}

std::optional<std::string> BodyLifter::tail_jump_expression(const Ins& i) const {
    if (lift_kind_off("op_expression_tail_jump") || i.ops.empty() || i.ops[0].type != Opnd::Imm) return std::nullopt;
    const u32 to = static_cast<u32>(i.ops[0].imm);
    if (a2i_.contains(to)) return std::nullopt;
    const auto r = s_.rev.find(to);
    if (r == s_.rev.end() || !r->second.starts_with("expression_")) return std::nullopt;
    return r->second;
}

// The float lane at `off` of the return buffer. A parameter dword or qword copied whole through a GPR is
// the parameter's float lanes there: the move keeps the bits, and the destination lane is a float.
Id BodyLifter::ret_lane(const State& st, i64 off) {
    const auto slot = [&](i64 start, i64 size) {
        const auto got = st.ret.find(start);
        return got != st.ret.end() && got->second.size == size ? got->second.v : kNone;
    };
    const auto parameter_lane = [&](Id v, char width, i64 lane) {
        const std::string head = std::string("fparam ") + width + " ";
        if (v == kNone || V[v].k != K::Leaf || !V[v].s.starts_with(head) || lift_kind_off("op_vector_param_lanes"))
            return width == 'i' ? v : kNone;
        return leaf(T::F, "fparam f " + std::to_string(std::stoll(V[v].s.substr(head.size())) + lane));
    };
    if (const Id v = slot(off, 4); v != kNone) return parameter_lane(lane_float(v), 'i', 0);
    if (const Id v = slot(off, 8); v != kNone) return parameter_lane(v, 'q', 0);
    return parameter_lane(slot(off - 4, 8), 'q', 4);
}

Result BodyLifter::result(State& st) {
    if (stores_) return stores_result(st);
    Result r;
    if (!dst_.vector.empty()) {
        r.vec = true;
        for (const auto& [off, name] : dst_.vector) {
            const auto whole = st.ret.find(off);
            const Id v = !dst_.ids ? ret_lane(st, off) : whole != st.ret.end() && whole->second.size == 8 ? whole->second.v : kNone;
            if (v == kNone || type(v) != (dst_.ids ? T::Q : T::F)) throw Unlifted{"vector component is not a lifted value"};
            r.lanes.push_back(v);
            r.names.push_back(name);
        }
        return r;
    }
    char t = dst_.scalar;
    if (!t) {   // no class for the destination node (an intrinsic): the value says it
        const Id rax = st.regs[kRax], xmm0 = st.regs[kXmm0];
        if (rax != kNone && (type(rax) == T::B || type(rax) == T::LowB)) t = 'b';
        else if (xmm0 != kNone && type(xmm0) == T::F && (rax == kNone || (type(rax) != T::I && type(rax) != T::Q))) t = 'f';
        else if (rax != kNone && (type(rax) == T::I || type(rax) == T::Q) && (xmm0 == kNone || type(xmm0) != T::F))
            t = type(rax) == T::I ? 'i' : 'q';
    }
    if (t == 'f') {
        Id v = st.regs[kXmm0];
        if (v != kNone && V[v].k == K::Pack) v = lane_float(lane0(v));
        if (v == kNone || type(v) != T::F) throw Unlifted{"float result is not a lifted value"};
        r.value = v;
        return r;
    }
    Id v = st.regs[kRax];
    if (t == 'b') {
        r.value = as_bool(v);
        if (r.value == kNone) throw Unlifted{"flag result is not a lifted value"};
        return r;
    }
    if (t == 'i') {
        if (v != kNone && type(v) == T::Q && is_c(v)) v = C(T::I, V[v].c);
        if (v == kNone || type(v) != T::I) throw Unlifted{"int result is not a lifted value"};
        r.value = v;
        return r;
    }
    if (t == 'q') {
        if (v == kNone || type(v) != T::Q) throw Unlifted{"symbol result is not a lifted value"};
        r.value = v;
        return r;
    }
    if (t == 's') {   // a string_t comes back through the hidden buffer as qwords or dwords of one text
        Id text = kNone;
        i64 k = 0;
        while (k < 64) {
            const auto got = st.ret.find(k);
            const Id chunk = got != st.ret.end() && (got->second.size == 4 || got->second.size == 8) ? got->second.v : kNone;
            if (chunk == kNone || V[chunk].k != K::Tchunk || V[chunk].off != k || (text != kNone && text != V[chunk].args[0]))
                throw Unlifted{"text result is not a lifted value"};
            text = V[chunk].args[0];
            k += got->second.size;
        }
        r.value = text;
        return r;
    }
    if (t == 'a') {   // an actor_var_t {i64 gamespace; int idx; int genidx; i64 nodeid} comes back through the hidden buffer
        // pieces of one actor stored at their own offsets: the accessor returns that actor, a plain copy
        Id whole = kNone;
        i64 at = 0;
        while (at < 24) {
            const auto got = st.ret.find(at);
            const Id piece = got != st.ret.end() ? got->second.v : kNone;
            if (piece == kNone || V[piece].k != K::Achunk || V[piece].off != at || static_cast<i64>(V[piece].c) != got->second.size ||
                (whole != kNone && V[piece].args[0] != whole))
                break;
            whole = V[piece].args[0];
            at += got->second.size;
        }
        if (at == 24 && !lift_kind_off("op_actor_output_copy")) {
            r.value = whole;
            return r;
        }
        // the enclosing function's actor parameter copied word by word: the accessor returns that parameter
        if (const std::optional<i64> param_base = actor_param_copy(st.ret, 0); param_base && !lift_kind_off("op_actor_param_copy")) {
            r.value = leaf(T::A, "fparam a " + std::to_string(*param_base));
            return r;
        }
        const auto field = [&](i64 off, i64 size) {
            const T want = size == 8 ? T::Q : T::I;
            if (const auto got = st.ret.find(off); got != st.ret.end() && got->second.size == size) {
                const Id v = got->second.v;
                if (v != kNone && type(v) == want && (V[v].k == K::Const || V[v].k == K::Leaf || V[v].k == K::Op)) return v;
                // the id of another actor
                if (v != kNone && V[v].k == K::Achunk && size == 8 && off == 16 && V[v].off == 16 && !lift_kind_off("op_actor_from_actor_id"))
                    if (const Id id = actor_field(v); id != kNone) return id;
            }
            // idx and genidx stored together as one qword constant
            const auto pair = st.ret.find(off == 12 ? 8 : off);
            if (size == 4 && pair != st.ret.end() && pair->second.size == 8 && pair->second.v != kNone && is_c(pair->second.v))
                return C(T::I, V[pair->second.v].c >> (off == 12 ? 32 : 0));
            throw Unlifted{"actor result field is not a lifted value"};
        };
        r.value = op("actor", T::A, {field(0, 8), field(8, 4), field(12, 4), field(16, 8)});
        return r;
    }
    throw Unlifted{"destination port type unknown"};
}

void BodyLifter::step(State& st, const Ins& i) {
    const std::string& m = i.mn;
    const std::vector<Opnd>& o = i.ops;
    const std::size_t n = o.size();
    const i64 sz = n ? o[0].size : 0;
    if (m == "nop" || m == "int3" || m.starts_with("prefetch")) return;
    if (m == "push") {
        const Id rsp = add_ptr(st.regs[kRsp], -8);
        st.regs[kRsp] = rsp;
        store(st, rsp, 8, read(st, i, o[0], 8));
        return;
    }
    if (m == "pop") {
        const Id rsp = st.regs[kRsp];
        write(st, i, o[0], load(st, rsp, 8, 'i'), 8);
        st.regs[kRsp] = add_ptr(rsp, 8);
        return;
    }
    if (m == "call") return call(st, i);
    if (m == "mov") {
        Id v = read(st, i, o[1], sz, 'i');
        if (v != kNone && type(v) == T::Q && sz == 4) v = is_c(v) ? C(T::I, V[v].c) : kNone;
        if (v != kNone && is_c(v) && sz == 8 && type(v) == T::I && o[1].type == Opnd::Imm) v = C(T::Q, static_cast<u64>(o[1].imm));
        write(st, i, o[0], v, sz);
        return;
    }
    if (m == "movzx" || m == "movsx" || m == "movsxd") {
        Id v = read(st, i, o[1], o[1].size, 'i');
        if (v == kNone && o[1].type == Opnd::Reg && o[1].size == 2) v = actor_word(st.regs[static_cast<std::size_t>(gpr(o[1].reg).slot)]);
        if (v != kNone && V[v].k == K::Lowb) v = V[v].args[0];
        if (v != kNone && type(v) == T::B) {
            v = b2i(v);
        } else if (is_c(v)) {
            const int bits = static_cast<int>(o[1].size * 8);
            const u64 x = m != "movzx" && bits > 0 && bits <= 64 ? static_cast<u64>(signed_of(V[v].c, bits)) : V[v].c;
            v = C(sz == 8 ? T::Q : T::I, x);
        } else if (v != kNone && !(type(v) == T::I && o[1].size == 4 && m == "movsxd") &&
                   !(m == "movzx" && sz == 4 && o[1].size == 2 && is_actor_word(V[v]))) {
            v = kNone;
        }
        write(st, i, o[0], v, sz);
        return;
    }
    if (m == "lea") {
        Id a = address(st, i, o[1]);
        if (a == kNone && sz == 4) a = lea_int(st, o[1]);
        if (a != kNone && is_c(a) && sz == 4) a = C(T::I, V[a].c);
        write(st, i, o[0], a, sz);
        return;
    }
    if (m == "imul" && o.size() == 1) {   // edx:eax = eax * r/m, signed: the division-by-constant idiom
        if (sz != 4) {
            st.regs[kRax] = kNone;
            st.regs[kRdx] = kNone;
        } else {
            const Id eax = reg(st, ZYDIS_REGISTER_EAX);
            const Id src = read(st, i, o[0], 4);
            set_reg(st, ZYDIS_REGISTER_EAX, iop("imul", eax, src));
            set_reg(st, ZYDIS_REGISTER_EDX, iop("imulhi", eax, src));
        }
        st.flags.reset();
        return;
    }
    if (m == "idiv" && !lift_kind_off("op_signed_divide")) {   // eax, edx = edx:eax / r/m, signed
        const Id eax = reg(st, ZYDIS_REGISTER_EAX), edx = reg(st, ZYDIS_REGISTER_EDX);
        const Id by = sz == 4 ? read(st, i, o[0], 4) : kNone;
        // a 32-bit divide only when the dividend is eax widened by cdq; any other edx is a 64-bit dividend
        const bool widened = eax != kNone && edx != kNone && V[edx].k == K::Op && V[edx].s == "isar" && V[edx].args[0] == eax &&
                             is_c(V[edx].args[1]) && V[V[edx].args[1]].c == 31;
        const bool dividend = widened || (detail::g_mutant_divide_any_dividend && eax != kNone);
        if (!dividend || by == kNone || type(eax) != T::I || type(by) != T::I) throw Unlifted{"instruction idiv"};
        set_reg(st, ZYDIS_REGISTER_EAX, op("idiv", T::I, {eax, by}));
        set_reg(st, ZYDIS_REGISTER_EDX, op("irem", T::I, {eax, by}));
        st.flags.reset();
        return;
    }
    if (m == "add" || m == "sub" || m == "and" || m == "or" || m == "xor" || m == "imul" || m == "shl" || m == "shr" || m == "sar")
        return alu(st, i, m);
    if (m == "inc" || m == "dec" || m == "neg" || m == "not") {
        Id v = read(st, i, o[0], sz);
        const T t = sz == 8 ? T::Q : T::I;
        // A register zeroed by its low half, copied and incremented: a dword write clears the upper half, so the constant is the qword too
        if (sz == 8 && v != kNone && type(v) == T::I && is_c(v) && !lift_kind_off("op_step_zero_extended")) v = C(T::Q, V[v].c);
        Id r;
        if (v != kNone && type(v) == T::P && (m == "inc" || m == "dec")) r = add_ptr(v, m == "inc" ? 1 : -1);
        else if (m == "neg") r = iop("isub", C(t, 0), v, t);
        else if (m == "not") r = iop("ixor", v, C(t, ~0ull), t);
        else r = iop(m == "inc" ? "iadd" : "isub", v, C(t, 1), t);
        write(st, i, o[0], r, sz);
        st.flags.reset();
        // neg sets the flags of `0 - x`: CF is x != 0, which `sbb r, r` turns into a mask
        const Id x = sz == 1 ? as_bool(v) : v;
        if (m == "neg" && x != kNone && (sz == 1 || (sz >= 4 && type(x) == t)) && !lift_kind_off("op_neg_flags"))
            st.flags = Flags{Flags::Int, C(type(x) == T::Q ? T::Q : T::I, 0), x};
        // dec x leaves the zero, sign and overflow flags of `cmp x, 1`, inc x those of `cmp x, -1`
        if ((m == "inc" || m == "dec") && v != kNone && sz >= 4 && type(v) == t && !lift_kind_off("op_step_flags"))
            st.flags = Flags{Flags::Step, v, C(t, m == "dec" ? 1 : ~0ull)};
        return;
    }
    if (m == "sbb" && n == 2 && o[0].type == Opnd::Reg && o[1].type == Opnd::Reg && o[0].reg == o[1].reg && (sz == 4 || sz == 8)) {
        if (lift_kind_off("op_sbb_borrow")) throw Unlifted{"instruction sbb"};
        // r - r - CF: all ones when the borrow is set, else zero
        const Id borrow = cond(st.flags, "b");
        // codegen has no qword arithmetic, so the qword mask is a select the editor can show
        const Id mask = sz == 4 ? iop("isub", C(T::I, 0), b2i(borrow)) : sel(borrow, C(T::Q, ~0ull), C(T::Q, 0));
        write(st, i, o[0], mask, sz);
        st.flags.reset();
        return;
    }
    if (m == "cmp" || m == "test") {
        Id a = actor_field(read(st, i, o[0], sz));
        Id b = actor_field(read(st, i, o[1], sz));
        if (a != kNone && type(a) == T::LowB) a = V[a].args[0];
        if (b != kNone && type(b) == T::LowB) b = V[b].args[0];
        if (m == "cmp" && sz == 2 && !lift_kind_off("op_actor_words")) {   // a word compare: an actor's words, or constants' low halves
            st.flags = Flags{Flags::Word, word_operand(st, o[0], a), word_operand(st, o[1], b)};
            return;
        }
        if (m == "cmp" && a != kNone && b != kNone && is_c(b) && type(a) == T::Q && type(b) == T::I)
            b = C(T::Q, static_cast<u64>(signed_of(V[b].c, 32)));
        if (m == "cmp" && a != kNone && is_c(b) && (type(a) == T::I || type(a) == T::B) && sz == 1) {
            b = C(T::I, V[b].c & 0xFF);
            if (type(a) == T::B) a = b2i(a);
        }
        st.flags = Flags{m == "cmp" ? Flags::Int : Flags::Test, a, b};
        return;
    }
    if (m.starts_with("set")) {
        // an engine flag may hold any byte, and a count adds whether it is set
        Id flag = kNone;
        if ((m == "setne" || m == "setnz") && st.flags && st.flags->kind == Flags::Test && st.flags->a == st.flags->b && !lift_kind_off("op_counted_flag"))
            flag = as_bool(st.flags->a);
        const bool engine_flag = flag != kNone && V[flag].k == K::Leaf && V[flag].s.starts_with("port ");
        write(st, i, o[0], engine_flag ? icmp("ine", flag, C(T::I, 0)) : cond(st.flags, m.substr(3)), 1);
        return;
    }
    if (m.starts_with("cmov")) {
        const Id c = cond(st.flags, m.substr(4));
        const Id x = read(st, i, o[1], sz);
        const Id y = read(st, i, o[0], sz);
        const Id r = pick(c, x, y);
        if (r == kNone && o[0].type == Opnd::Reg && o[1].type == Opnd::Reg) {
            // only the low bytes are known (a `setcc al` result): select the flags they hold
            const int to = gpr(o[0].reg).slot;
            const Id taken = as_bool(st.regs[static_cast<std::size_t>(gpr(o[1].reg).slot)]);
            const Id kept = as_bool(st.regs[static_cast<std::size_t>(to)]);
            const Id low = taken != kNone && kept != kNone ? sel(c, taken, kept) : kNone;
            if (low != kNone) {
                st.regs[static_cast<std::size_t>(to)] = lowb(low);
                return;
            }
        }
        write(st, i, o[0], r, sz);
        return;
    }
    if (m == "comiss" || m == "ucomiss") {
        const Id a = read(st, i, o[0], 4, 'f');
        const Id b = read(st, i, o[1], 4, 'f');
        st.flags = Flags{Flags::Float, a, b};
        return;
    }
    if ((m == "movss" || m == "movd") && n == 2) {
        Id v;
        if (m == "movd") {
            v = read(st, i, o[1], 4, 'i');
            const bool to_xmm = o[0].type == Opnd::Reg && is_xmm(o[0].reg);
            if (to_xmm && is_c(v)) v = leaf(T::F, "f " + hex_text(V[v].c, 8));
            else if (!(to_xmm && v != kNone && type(v) == T::I)) v = kNone;   // an int in lane 0, for cvtdq2ps
        } else {
            v = read(st, i, o[1], 4, 'f');
        }
        write(st, i, o[0], v, 4);
        return;
    }
    if (m == "movaps" || m == "movups" || m == "movdqa" || m == "movdqu" || m == "movq" || m == "movsd" || m == "movapd") {
        Id v;
        if (o[0].type == Opnd::Mem || o[1].type == Opnd::Reg) v = read(st, i, o[1], 16);
        else if (o[1].size == 4) v = read(st, i, o[1], 4, 'f');
        else v = read(st, i, o[1], o[1].size, 'l');
        if (o[0].type == Opnd::Mem && !lift_kind_off("op_store_width") && !detail::g_mutant_store_full_xmm) {
            // a store writes its memory operand's bytes (movsd / movq 8), never past them; a float scalar is lane 0 of those
            if (v != kNone && type(v) == T::F) v = pack({{0, v}});
            write(st, i, o[0], v, o[0].size);
            return;
        }
        write(st, i, o[0], v, 16);
        return;
    }
    if (m == "addss" || m == "subss" || m == "mulss" || m == "divss" || m == "minss" || m == "maxss") {
        const Id a = read(st, i, o[0], 4, 'f');
        const Id b = read(st, i, o[1], 4, 'f');
        const Id r = a != kNone && b != kNone && type(a) == T::F && type(b) == T::F ? op("f" + m.substr(0, 3), T::F, {a, b}) : kNone;
        write(st, i, o[0], r, 4);
        return;
    }
    if (m == "shufps" && n == 3 && o[1].type == Opnd::Reg && !lift_kind_off("op_shuffled_lanes")) {
        const std::vector<i64> whole{0, 4, 8, 12};
        const auto lanes_of = [&](Id v) {   // a constant loaded whole is its four numbers
            if (v == kNone || V[v].k != K::Xmm || V[v].s.size() != 16) return v;
            const std::string bytes = V[v].s;
            std::vector<std::pair<i64, Id>> lanes;
            for (const i64 at : whole) {
                u32 bits = 0;
                std::memcpy(&bits, bytes.data() + at, 4);
                lanes.emplace_back(at, leaf(T::F, "f " + hex_text(bits, 8)));
            }
            return pack(std::move(lanes));
        };
        const Id a = lanes_of(reg(st, o[0].reg)), b = lanes_of(reg(st, o[1].reg));
        Id r = kNone;
        if (a != kNone && b != kNone && V[a].k == K::Pack && V[b].k == K::Pack && V[a].lanes == whole && V[b].lanes == whole) {
            const auto from = [&](Id v, int at) { return V[v].args[static_cast<std::size_t>(o[2].imm >> at & 3)]; };
            r = pack({{0, from(a, 0)}, {4, from(a, 2)}, {8, from(b, 4)}, {12, from(b, 6)}});
        }
        write(st, i, o[0], r, 16);
        return;
    }
    if (m == "xorps" || m == "andps" || m == "andnps" || m == "orps" || m == "pxor") return logic_ps(st, i, m);
    if (m == "cvtsi2ss" || m == "cvttss2si" || m == "cvtss2si") {
        // a float source is the register's low lane, whatever width the operand names
        const bool lane = m != "cvtsi2ss" && o[1].type == Opnd::Reg && !lift_kind_off("op_convert_low_lane");
        const Id v = read(st, i, o[1], lane ? 4 : o[1].size, m != "cvtsi2ss" ? 'f' : 'i');
        Id r = kNone;
        if (m == "cvtsi2ss") {
            if (v != kNone && type(v) == T::I && o[1].size == 4) r = op("i2f", T::F, {v});
            else if (v != kNone && type(v) == T::Q && o[1].size == 8) r = op("q2f", T::F, {v});
            // an int in a 64-bit register came from a 32-bit write, which zero-extends: an unsigned convert
            else if (v != kNone && type(v) == T::I && o[1].size == 8) r = op("u2f", T::F, {v});
        } else if (m == "cvttss2si" && v != kNone && type(v) == T::F && sz == 4) {
            r = op("f2i", T::I, {v});
        }
        write(st, i, o[0], r, m != "cvtsi2ss" ? sz : 4);
        return;
    }
    if (m == "cvtdq2ps" && o[1].type == Opnd::Reg) {
        Id v = is_xmm(o[1].reg) ? st.regs[static_cast<std::size_t>(reg_slot(o[1].reg))]
               : ZydisRegisterGetClass(o[1].reg) == ZYDIS_REGCLASS_GPR64 ? st.regs[static_cast<std::size_t>(gpr(o[1].reg).slot)]
                                                                       : kNone;
        if (v != kNone && V[v].k == K::Pack) v = lane0(v);
        write(st, i, o[0], v != kNone && type(v) == T::I ? op("i2f", T::F, {v}) : kNone, 4);
        return;
    }
    if (m == "cdq") {   // edx = eax's sign, all ones or zero
        const Id eax = reg(st, ZYDIS_REGISTER_EAX);
        set_reg(st, ZYDIS_REGISTER_EDX, eax != kNone && type(eax) == T::I ? iop("isar", eax, C(T::I, 31)) : kNone);
        return;
    }
    if (m == "cdqe" && (joined || !lift_kind_off("op_name_table_pairs")) && st.flags && st.flags->kind == Flags::Int && st.regs[kRax] != kNone && st.regs[kRax] == st.flags->a &&
        typed(st.flags->a, T::I) && is_c(st.flags->b) && V[st.flags->b].c <= 0x7FFFFFFF) {
        // below a bounds check that passed, eax has no sign to extend
        const Id above = cond(st.flags, "a");
        if (std::find(path_.begin(), path_.end(), std::make_pair(above, false)) != path_.end()) return;
    }
    if (m == "cdqe" || m == "cqo") {
        st.regs[m == "cdqe" ? kRax : kRdx] = kNone;
        return;
    }
    throw Unlifted{"instruction " + m};
}

Id BodyLifter::lea_int(const State& st, const Opnd& mm) {
    const Id base = mm.base != ZYDIS_REGISTER_NONE ? reg(st, mm.base) : C(T::I, 0);
    if (base == kNone || type(base) != T::I) return kNone;
    Id r = base;
    if (mm.index != ZYDIS_REGISTER_NONE) {
        const Id idx = reg(st, mm.index);
        r = iop("iadd", r, iop("imul", idx, C(T::I, mm.scale)));
    }
    return mm.disp ? iop("iadd", r, C(T::I, static_cast<u64>(mm.disp))) : r;
}

void BodyLifter::alu(State& st, const Ins& i, const std::string& m) {
    const std::vector<Opnd>& o = i.ops;
    const i64 sz = o[0].size;
    const T t = sz == 8 ? T::Q : T::I;
    if (m == "xor" && o[1].type == Opnd::Reg && o[0].reg == o[1].reg) {
        write(st, i, o[0], C(t, 0), sz);
        st.flags.reset();
        return;
    }
    // MSVC loads -1 as `or r, -1`: the result does not depend on the register's old value
    if (m == "or" && (sz == 4 || sz == 8) && o[1].type == Opnd::Imm && (static_cast<u64>(o[1].imm) & mask_of(t)) == mask_of(t) &&
        !lift_kind_off("op_or_all_ones")) {
        const Id ones = C(t, ~0ull);
        write(st, i, o[0], ones, sz);
        st.flags = Flags{Flags::Test, ones, ones};
        return;
    }
    Id a = read(st, i, o[0], sz);
    Id b = read(st, i, o.back(), o.back().type != Opnd::Imm ? o.back().size : sz);
    if (o.size() == 3) {   // imul r, r/m, imm
        a = read(st, i, o[1], sz);
        b = C(t, static_cast<u64>(o[2].imm));
    }
    if (a != kNone && V[a].k == K::Lowc) a = kNone;
    if (b != kNone && is_c(b) && type(b) != t) b = C(t, V[b].c);
    const std::string name = m == "add" ? "iadd" : m == "sub" ? "isub" : m == "and" ? "iand" : m == "or" ? "ior" : m == "xor" ? "ixor"
                             : m == "imul" ? "imul" : m == "shl" ? "ishl" : m == "shr" ? "ishr" : "isar";
    Id r;
    if (const Id place = m == "add" && a != kNone && type(a) == T::P ? scaled_table_place(st, a, b) : kNone; place != kNone) {
        r = place;
    } else if (m == "sub" && a != kNone && type(a) == T::P && b != kNone && (V[b].k == K::Psel || V[b].k == K::Ptr)) {
        r = psub(a, b);
    } else if (a != kNone && type(a) == T::P && (m == "add" || m == "sub" || m == "and")) {
        r = m != "and" ? iop(name, a, b) : a;   // stack realignment keeps the frame base
        if (V[a].s == "fp" && m == "and") throw Unlifted{"stack realignment"};
    } else if (name == "isar") {
        r = t == T::I && a != kNone && b != kNone && type(a) == T::I && type(b) == T::I ? op("isar", T::I, {a, b}) : kNone;
        if (r != kNone && is_c(a) && is_c(b)) r = C(T::I, static_cast<u64>(signed_of(V[a].c, 32) >> (V[b].c & 31)));
    } else if (m == "shl" && sz == 8 && a != kNone && !is_c(a) && type(a) == T::I && b != kNone && is_c(b) && V[b].c == 6 &&
               tested_last(a).value_or(64) < 64 && !lift_kind_off("op_text_table")) {
        r = op("ishl", T::I, {a, C(T::I, 6)});   // a table index too small to lose bits
    } else {
        r = iop(name, a, b, t);
    }
    write(st, i, o[0], r, sz);
    if ((m == "and" || m == "or" || m == "xor") && r != kNone) st.flags = Flags{Flags::Test, r, r};
    else st.flags.reset();
    if (m == "sub" && a != kNone && b != kNone && (type(a) == T::I || type(a) == T::Q)) st.flags = Flags{Flags::Int, a, b};
}

void BodyLifter::logic_ps(State& st, const Ins& i, const std::string& m) {
    const std::vector<Opnd>& o = i.ops;
    if (o[1].type == Opnd::Reg && o[0].reg == o[1].reg && (m == "xorps" || m == "pxor")) {
        const Id zero = leaf(T::F, "f 00000000");
        write(st, i, o[0], pack({{0, zero}, {4, zero}, {8, zero}, {12, zero}}), 16);
        return;
    }
    const Id a = read(st, i, o[0], 4, 'f');
    std::optional<u32> mask;
    if (o[1].type == Opnd::Mem) {
        const Id mv = load(st, address(st, i, o[1]), 16, 'x');
        if (mv != kNone) {
            // oplift.py unpacks the loaded bytes; anything but constant bytes is a TypeError there
            if (V[mv].k != K::Xmm || V[mv].s.size() < 4) throw LifterError{"TypeError: mask is not constant bytes"};
            const std::string& bytes = V[mv].s;
            mask = static_cast<u8>(bytes[0]) | static_cast<u8>(bytes[1]) << 8 | static_cast<u8>(bytes[2]) << 16 |
                   static_cast<u32>(static_cast<u8>(bytes[3])) << 24;
        }
    } else if (o[1].type == Opnd::Reg && !lift_kind_off("op_register_sign_mask")) {
        // a mask loaded into a register first
        const Id mv = read(st, i, o[1], 4, 'f');
        if (mv != kNone && V[mv].k == K::Leaf && V[mv].s.starts_with("f "))
            mask = static_cast<u32>(std::strtoul(V[mv].s.c_str() + 2, nullptr, 16));
    }
    Id r = kNone;
    if (a != kNone && type(a) == T::F && mask) {
        if (m == "andps" && *mask == 0x7FFFFFFF) r = op("fabs", T::F, {a});
        else if (m == "xorps" && *mask == 0x80000000) r = op("fneg", T::F, {a});
    }
    write(st, i, o[0], r, 16);
}

void BodyLifter::call(State& st, const Ins& i) {
    const Opnd& o = i.ops[0];
    std::optional<std::string> name;
    std::optional<u32> direct;
    if (o.type == Opnd::Mem && o.base == ZYDIS_REGISTER_RIP) {
        const u32 rva = static_cast<u32>(static_cast<i64>(i.rva) + i.len + o.disp);
        if (const auto pf = s_.port_func.find(rva); pf != s_.port_func.end()) name = pf->second;
        else if (const auto od = s_.other_data.find(rva); od != s_.other_data.end()) name = od->second;
    } else if (o.type == Opnd::Imm) {
        if (probe_ && static_cast<u32>(o.imm) == probe_->first)
            throw ProbeHit{paths_ - skipped_paths_ == 1 ? text_at(st, st.regs[static_cast<std::size_t>(probe_->second)], 63) : kNone,
                           paths_ - skipped_paths_ == 1 ? st.regs[kXmm0 + 1] : kNone,
                           paths_ - skipped_paths_ == 1 ? frame_lanes(st, st.regs[static_cast<std::size_t>(probe_->second)]) : std::map<i64, Id>{}};
        direct = static_cast<u32>(o.imm);
        if (const auto r = s_.rev.find(*direct); r != s_.rev.end()) name = r->second;
    }
    if (!name) throw Unlifted{"call to an unnamed target"};
    const auto inline_exec = direct ? s_.executes.find(*direct) : s_.executes.end();
    const std::optional<std::string> ctor_class = engine_ctor_class(*name);
    const auto does_more = [&] {
        std::string shown = name->starts_with('?') ? name->substr(1) : *name;
        shown = shown.substr(0, shown.find('@')).substr(0, 60);
        return Unlifted{stores_->cls + "'s own body calls " + shown + ", which does more than compute a value"};
    };
    if (stores_ && (name->ends_with("::function__") || (name->ends_with("_func") && name->find("::output_") != std::string::npos) ||
                    is_log_call(*name) || ctor_class))
        throw does_more();
    const bool nested = inline_exec != s_.executes.end() && *name != "?Execute@REALROUND@@QEAAXXZ" &&
                        !lift_kind_off("op_inline_execute") && !lift_kind_off("helper_execute_nested");
    if (name->ends_with("::function__")) {
        const int nth = engine_calls_[*name]++;
        const Id blk = st.regs[kR8];
        if (slot_probe_ && slot_probe_->fn == *name && slot_probe_->nth == nth) {
            const bool frame_block = blk != kNone && type(blk) == T::P && V[blk].s == "fp";
            const auto at = frame_block ? st.frame.find(V[blk].off + slot_probe_->delta) : st.frame.end();
            throw ProbeHit{kNone, paths_ - skipped_paths_ == 1 && at != st.frame.end() && at->second.size == 4 ? at->second.v : kNone};
        }
        engine_call_ = std::make_pair(*name, nth);
        record_inputs(st, i, blk);
        engine_call_.reset();
    } else if (*name == "?Execute@REAL4LERP@@QEAAXXZ" && !lift_kind_off("op_real4_lerp")) {
        call_real4_lerp(st);
    } else if (ctor_class && s_.engine_evaluations.contains(*ctor_class) && !lift_kind_off("op_engine_ctor")) {
        construct_engine_node(st, i, *ctor_class);
        return;
    } else if (nested && stores_) {
        call_nested_execute(st, i, inline_exec->second);   // a refusal inside a nested body refuses the whole run
    } else if (nested) {
        std::string site = proc_;
        for (const std::string& c : inline_exec->second) site += "|" + c;
        const auto at = a2i_.find(i.rva);   // a lambda's instructions are not this body's
        site += "|" + (at != a2i_.end() ? std::to_string(at->second) : "lambda");
        try {
            call_nested_execute(st, i, inline_exec->second, site);
            s_.helper_calls.try_emplace(site);
        } catch (const Unlifted& e) {   // today's path, unchanged: the script keeps what it has
            s_.helper_calls[site] = e.why;
            call_inline_execute(st, i, inline_exec->second);
        } catch (const LifterError& e) {
            s_.helper_calls[site] = "lifter error: " + e.why;
            call_inline_execute(st, i, inline_exec->second);
        }
    } else if (inline_exec != s_.executes.end() && *name != "?Execute@REALROUND@@QEAAXXZ" &&
               !lift_kind_off("op_inline_execute")) {  // REALROUND's Execute has its own lift, fround
        call_inline_execute(st, i, inline_exec->second);
    } else if (probe_past_output(st, i, *name)) {
        // held as an unknown value
    } else if (name->ends_with("_func") && name->find("::output_") != std::string::npos) {
        const Id dst = st.regs[kR8];
        if (dst == kNone || type(dst) != T::P || V[dst].s != "fp") throw Unlifted{"output pull into an unknown place"};
        const i64 dst_off = V[dst].off;
        const std::optional<BodyFrames::Place> place = s_.frames.place(dst_off, place_rva(i));
        if (!place || !place->member) throw Unlifted{"output pull into an unnamed frame place"};
        std::string member = *place->member;
        const std::map<i64, StructMember>& mt = s_.frames.struct_map(place->cls);
        std::optional<StructMember> info;
        for (const auto& [off, mi] : mt) {
            if (mi.name == member) {
                info = mi;
                break;
            }
        }
        const Components comps = info ? s_.vector_components(info->tname) : Components{};
        if (!comps.empty()) {   // one float lane of a vector output, e.g. output_position_y_func -> position.y
            const auto lane = std::find_if(comps.begin(), comps.end(), [&](const auto& c) { return c.first == place->delta; });
            if (lane == comps.end()) throw Unlifted{"output pull into an unnamed frame place"};
            member += "." + lane->second;
            info = StructMember{{}, "float", 4};
        } else if (info && lower(info->tname) == "assetelement_t" && !lift_kind_off("op_asset_element")) {   // one of its four ids
            const Components& parts = asset_element_parts();
            const auto part = std::find_if(parts.begin(), parts.end(), [&](const auto& c) { return c.first == place->delta; });
            if (part == parts.end()) throw Unlifted{"output pull into an unnamed frame place"};
            member += "." + part->second;
            info = StructMember{{}, "quad", 8};
        } else if (place->delta != 0) {
            throw Unlifted{"output pull into an unnamed frame place"};
        }
        put_output(st, dst_off, place->node, member, info ? *info : StructMember{});
    } else if (*name == "??H@YA?AUstring_t@@AEBU0@0@Z") {   // string_t operator+(const string_t&, const string_t&)
        const Id out = st.regs[kRcx];
        if (out == kNone || type(out) != T::P || V[out].s != "fp") throw Unlifted{"text concatenation into an unknown place"};
        const Id a = text_at(st, st.regs[kRdx], 63);
        const Id b = text_at(st, st.regs[kR8], 63);
        if (a == kNone || b == kNone) throw Unlifted{"text concatenation of an unknown text"};
        const i64 off = V[out].off;
        for (auto it = st.frame.begin(); it != st.frame.end();) {
            if (it->first < off + 64 && off < it->first + it->second.size) it = st.frame.erase(it);
            else ++it;
        }
        st.frame[off] = {64, op("scat", T::S, {a, b})};
        for (const int r : kVolatile) st.regs[static_cast<std::size_t>(r)] = kNone;
        st.regs[kRax] = out;
        st.flags.reset();
        return;
    } else if (*name == "?SubString@NRadString@@YAXPEADPEBDII@Z" && !lift_kind_off("op_substring_call")) {
        // void SubString(char* out, const char* text, unsigned start, unsigned count). Its UTF-8 path leaves `out`
        // untouched when it copies no character, so the lift needs `out` to hold the empty text, as SUBSTRING's
        // own frame copy does
        const Id out = st.regs[kRcx];
        if (out == kNone || type(out) != T::P || V[out].s != "fp") throw Unlifted{"substring into an unknown place"};
        const Id before = text_at(st, out, 63);
        if (before == kNone || V[before].k != K::Leaf || V[before].s != "s ") throw Unlifted{"substring into a place holding text"};
        const Id text = text_at(st, st.regs[kRdx], 63);
        const Id start = reg(st, ZYDIS_REGISTER_R8D);
        const Id count = reg(st, ZYDIS_REGISTER_R9D);
        if (text == kNone || start == kNone || count == kNone || type(start) != T::I || type(count) != T::I)
            throw Unlifted{"substring of an unknown text"};
        const i64 off = V[out].off;
        for (auto it = st.frame.begin(); it != st.frame.end();) {
            if (it->first < off + 64 && off < it->first + it->second.size) it = st.frame.erase(it);
            else ++it;
        }
        st.frame[off] = {64, op("ssub", T::S, {text, start, count})};
    } else if (*name == "?Execute@REALROUND@@QEAAXXZ" && !lift_kind_off("op_real_round")) {
        // MSVC keeps REALROUND's Execute out of line: a frame copy of the node is filled, then executed
        const Id self = st.regs[kRcx];
        if (self == kNone || type(self) != T::P || V[self].s != "fp") throw Unlifted{"REALROUND on an unknown place"};
        const std::map<i64, StructMember>& mt = s_.frames.struct_map("REALROUND");
        const auto member = [&](std::string_view wanted) {
            for (const auto& [off, mi] : mt) {
                if (mi.name == wanted) return off;
            }
            throw Unlifted{"REALROUND without " + std::string(wanted)};
        };
        const Id value = load(st, add_ptr(self, member("value_in")), 4, 'f');
        const Id digits = load(st, add_ptr(self, member("sigdigits")), 4, 'i');
        if (value == kNone || digits == kNone || type(value) != T::F || type(digits) != T::I)
            throw Unlifted{"REALROUND of an unknown value"};
        const i64 out = V[self].off + member("value_out");
        for (auto it = st.frame.begin(); it != st.frame.end();) {
            if (it->first < out + 4 && out < it->first + it->second.size) it = st.frame.erase(it);
            else ++it;
        }
        st.frame[out] = {4, op("fround", T::F, {value, digits})};
    } else if (const auto radmath = radmath_op(*name);
               (radmath || (stores_ && *name == kRadmathClampFloat)) && !lift_kind_off("op_radmath_calls")) {
        // the engine's own float math, compiled into every script module as static code
        const Id x = st.regs[kXmm0];
        if (x == kNone || type(x) != T::F) throw Unlifted{"radmath call on an unknown value"};
        const Id r = radmath ? op(radmath, T::F, {x}) : radmath_clamp(x, st.regs[kXmm0 + 1], st.regs[kXmm0 + 2]);
        if (stores_ && direct) {
            for (const int reg : clobbered_by(*direct, *name)) st.regs[static_cast<std::size_t>(reg)] = kNone;
        } else {
            const std::optional<std::bitset<32>> written =
                direct && !lift_kind_off("op_callee_kept_registers") ? callee_writes(s_, *direct) : std::nullopt;
            for (const int reg : kVolatile) {
                if (!written || written->test(static_cast<std::size_t>(reg))) st.regs[static_cast<std::size_t>(reg)] = kNone;
            }
        }
        st.regs[kXmm0] = r;
        st.flags.reset();
        return;
    } else if (*name == "?Normalized@real3_t@@QEAA?AU1@XZ" && !lift_kind_off("op_real3_normalized")) {
        // the engine's static real3_t::Normalized: length 1 / InvSqrt(x*x + y*y + z*z); above FLT_EPSILON each
        // lane is scaled by 1 / length, otherwise (NaN too) the result is zero
        const Id self = st.regs[kRcx];
        const Id out = st.regs[kRdx];
        if (self == kNone || out == kNone || type(self) != T::P || type(out) != T::P || V[out].s != "fp")
            throw Unlifted{"real3 normalize of an unknown place"};
        Id lane[3];
        for (int c = 0; c < 3; ++c) {
            lane[c] = load(st, add_ptr(self, 4 * c), 4, 'f');
            if (lane[c] == kNone || type(lane[c]) != T::F) throw Unlifted{"real3 normalize of an unknown value"};
        }
        const Id one = leaf(T::F, "f 3f800000");
        const Id square = op("fadd", T::F, {op("fadd", T::F, {op("fmul", T::F, {lane[0], lane[0]}), op("fmul", T::F, {lane[1], lane[1]})}),
                                             op("fmul", T::F, {lane[2], lane[2]})});
        const Id length = op("fdiv", T::F, {one, op("finvsqrt", T::F, {square})});
        const Id nonzero = op("fgt", T::B, {length, leaf(T::F, "f 34000000")});
        const Id scale = op("fdiv", T::F, {one, length});
        const i64 off = V[out].off;
        for (auto it = st.frame.begin(); it != st.frame.end();) {
            if (it->first < off + 12 && off < it->first + it->second.size) it = st.frame.erase(it);
            else ++it;
        }
        for (int c = 0; c < 3; ++c)
            st.frame[off + 4 * c] = {4, op("sel", T::F, {nonzero, op("fmul", T::F, {scale, lane[c]}), leaf(T::F, "f 00000000")})};
        for (const int reg : kVolatile) st.regs[static_cast<std::size_t>(reg)] = kNone;
        st.regs[kRax] = out;
        st.flags.reset();
        return;
    } else if (const int step_lanes = step_to_target_lanes(*name); step_lanes != 0) {
        // the module's NRadMath::StepToTarget<float, V>(out, step, &from, &to): `to` when |to - from| <= step (NaN
        // too), otherwise from + |step| * the unit direction, which is zero at or below FLT_EPSILON length.
        // real3_t::Normalized multiplies by 1 / length; real4_t::Normalized divides by the length.
        const std::string kind = step_lanes == 3 ? "real3" : "real4";
        const Id out = st.regs[kRcx];
        const Id from_at = st.regs[kR8];
        const Id to_at = st.regs[kR8 + 1];
        const Id step = st.regs[kXmm0 + 1];
        if (out == kNone || from_at == kNone || to_at == kNone || type(out) != T::P || type(from_at) != T::P || type(to_at) != T::P ||
            V[out].s != "fp")
            throw Unlifted{kind + " step to target of an unknown place"};
        Id from[4], to[4], d[4];
        for (int c = 0; c < step_lanes; ++c) {
            from[c] = load(st, add_ptr(from_at, 4 * c), 4, 'f');
            to[c] = load(st, add_ptr(to_at, 4 * c), 4, 'f');
            if (from[c] == kNone || to[c] == kNone || type(from[c]) != T::F || type(to[c]) != T::F)
                throw Unlifted{kind + " step to target of an unknown value"};
        }
        if (step == kNone || type(step) != T::F) throw Unlifted{kind + " step to target of an unknown value"};
        for (int c = 0; c < step_lanes; ++c) d[c] = op("fsub", T::F, {to[c], from[c]});
        const Id one = leaf(T::F, "f 3f800000");
        Id square = op("fadd", T::F, {op("fmul", T::F, {d[1], d[1]}), op("fmul", T::F, {d[0], d[0]})});
        for (int c = 2; c < step_lanes; ++c) square = op("fadd", T::F, {square, op("fmul", T::F, {d[c], d[c]})});
        const Id beyond = op("fgt", T::B, {square, op("fmul", T::F, {step, step})});
        const Id length = op("fdiv", T::F, {one, op("finvsqrt", T::F, {square})});
        const Id nonzero = op("fgt", T::B, {length, leaf(T::F, "f 34000000")});
        const Id scale = step_lanes == 3 ? op("fdiv", T::F, {one, length}) : kNone;
        const Id reach = op("fabs", T::F, {step});
        const i64 off = V[out].off;
        for (auto it = st.frame.begin(); it != st.frame.end();) {
            if (it->first < off + 4 * step_lanes && off < it->first + it->second.size) it = st.frame.erase(it);
            else ++it;
        }
        for (int c = 0; c < step_lanes; ++c) {
            const Id along = step_lanes == 3 ? op("fmul", T::F, {scale, d[c]}) : op("fdiv", T::F, {d[c], length});
            const Id unit = op("sel", T::F, {nonzero, along, leaf(T::F, "f 00000000")});
            st.frame[off + 4 * c] = {4, op("sel", T::F, {beyond, op("fadd", T::F, {from[c], op("fmul", T::F, {reach, unit})}), to[c]})};
        }
        for (const int reg : kVolatile) st.regs[static_cast<std::size_t>(reg)] = kNone;
        st.regs[kRax] = out;
        st.flags.reset();
        return;
    } else if (joined && depth_ != 0 && !stores_ && direct && name->starts_with("<lambda_") && !lift_kind_off("op_routine_lambda")) {
        call_static(st, i, *direct, *name);   // a module routine's own lambda, which may loop
        return;
    } else if (name->starts_with("<lambda_") && name->ends_with(">::operator()") && !lift_kind_off("op_lambda_call")) {
        // a lambda the module defines runs on its caller's frame and reaches the caller's slots through its
        // captures: it is walked in place
        call_lambda(st, i, *name);
        return;
    } else if (name->starts_with("expression_") && !lift_kind_off("op_expression_call")) {
        // stock shares one accessor between ports that read the same operator chain: the callee's value is
        // lifted in place, on the same thread
        call_expression(st, *name, input_type(s_, *name));
        return;
    } else if (is_log_call(*name) && is_c(st.regs[kRdx]) && V[st.regs[kRdx]].c != 8) {
        // an engine node's own trace, carried by the data lift (LiftFacts::traces): it writes no value the
        // accessor reads. Level 8 is realdiv's divide-by-zero log, which only guarded_divide accounts for.
        record_log_arguments(st, i);
    } else if (joined && !stores_ && direct) {
        call_static(st, i, *direct, *name);
        return;
    } else {
        if (stores_) throw does_more();
        const std::string head = name->substr(0, name->find('@'));
        throw Unlifted{"call " + head.substr(0, 60)};
    }
    for (const int r : kVolatile) st.regs[static_cast<std::size_t>(r)] = kNone;
    st.flags.reset();
}

void BodyLifter::put_output(State& st, i64 off, const std::string& node, const std::string& member, const StructMember& info) {
    for (auto it = st.frame.begin(); it != st.frame.end();) {
        if (it->first < off + std::max<i64>(info.size, 1) && off < it->first + it->second.size) it = st.frame.erase(it);
        else ++it;
    }
    if (const char t = member_char(info.tname, info.size)) {
        const T tt = t == 'f' ? T::F : t == 'b' ? T::B : t == 'i' ? T::I : t == 'q' ? T::Q : T::S;
        const Id l = leaf(tt, "port " + node + " " + member);
        st.frame[off] = {info.size, l};
        if (std::find(pulls.begin(), pulls.end(), l) == pulls.end()) pulls.push_back(l);
    } else if (lower(info.tname) == "actor_var_t" && info.size == 24 && !lift_kind_off("op_actor_output_copy")) {
        // an actor output pulled whole: the pieces later loaded from it are that output's
        const Id actor = leaf(T::A, "port " + node + " " + member);
        st.frame[off] = {24, V.make(Node{K::Achunk, T::X, {}, 24, 0, {actor}})};
    }
}

// A node's own Execute compiled into the module (a header-defined one, ANGLEBETWEENREAL3's) runs on the
// accessor's frame: what the body stored into the node before the call are its inputs, and its members read
// back after it are its outputs, as data_inline_execute reads them in the execute bodies.
// An engine node's constructor kept out of line (SELECTSTRINGEXPRESSION's sixteen texts) stores its class
// defaults: what the body stores after it are the inputs, and an input left alone holds the default, which the
// data lift binds from the constructor's stores.
void BodyLifter::construct_engine_node(State& st, const Ins& i, const std::string& cls) {
    const Id self = st.regs[kRcx];
    if (self == kNone || type(self) != T::P || V[self].s != "fp") throw Unlifted{"engine node constructed on an unknown place"};
    const i64 base = V[self].off;
    const std::optional<BodyFrames::Place> head = s_.frames.place(base, place_rva(i));
    const std::map<i64, StructMember>& members = s_.frames.struct_map(cls);
    if (!head || head->cls != cls || members.empty()) throw Unlifted{"engine node constructed on another class's place"};
    if (members.begin()->first != 0 || head->member != members.begin()->second.name || head->delta != 0)
        throw Unlifted{"engine node constructed inside a node"};
    i64 end = base;
    std::optional<i64> thread;
    for (const auto& [member_off, mi] : members) {
        end = std::max(end, base + member_off + mi.size);
        if (mi.name == "thread__") thread = member_off;
    }
    for (auto it = st.frame.begin(); it != st.frame.end();) {
        if (it->first < end && base < it->first + it->second.size) it = st.frame.erase(it);
        else ++it;
    }
    if (thread && st.regs[kRdx] != kNone) st.frame[base + *thread] = {8, st.regs[kRdx]};
    for (const int r : kVolatile) st.regs[static_cast<std::size_t>(r)] = kNone;
    st.regs[kRax] = self;
    st.flags.reset();
}

void BodyLifter::call_inline_execute(State& st, const Ins& i, const std::vector<std::string>& classes) {
    const Id self = st.regs[kRcx];
    if (self == kNone || type(self) != T::P || V[self].s != "fp") throw Unlifted{"in-module Execute on an unknown place"};
    const i64 base = V[self].off;
    const std::optional<BodyFrames::Place> head = s_.frames.place(base, place_rva(i));
    if (!head || std::find(classes.begin(), classes.end(), head->cls) == classes.end())
        throw Unlifted{"in-module Execute on another class's node"};
    const std::map<i64, StructMember>& members = s_.frames.struct_map(head->cls);
    if (members.empty() || members.begin()->first != 0 || head->member != members.begin()->second.name || head->delta != 0)
        throw Unlifted{"in-module Execute inside a node"};
    record_inputs(st, i, self);
    for (const auto& [member_off, mi] : members) {
        if (mi.name == "thread__") continue;
        const i64 at = base + member_off;
        const Components lanes = s_.vector_components(mi.tname);
        if (lanes.empty()) {
            put_output(st, at, head->node, mi.name, mi);
        } else {
            for (const auto& [lane_off, lane] : lanes) put_output(st, at + lane_off, head->node, mi.name + "." + lane, StructMember{{}, "float", 4});
        }
    }
}

// The nested Execute's frame (4.3.1, RB1): its struct range, its own stack below the entry rsp E, the home
// window [E + 8, E + 40) the ABI gives the callee, and everything else, which belongs to the caller.
Window BodyLifter::window_of(i64 off, i64 size) const {
    const StoresMode& m = *stores_;
    if (off >= m.self && off + size <= m.self + m.size) return Window::Range;
    if (off + size <= m.entry_sp) return Window::Scratch;
    if (off >= m.entry_sp + 8 && off + size <= m.entry_sp + 40) return Window::Home;
    return Window::Outside;
}

// NRadMath::Clamp<float>(x, lo, hi) swaps lo and hi when lo > hi (its loop then fails its test, so it runs once), then
// clamps with the compares of its body, so a NaN falls the way the compiled code sends it.
Id BodyLifter::radmath_clamp(Id x, Id lo, Id hi) {
    // a float argument is the register's low lane (xorps zeroes all four)
    const auto low_lane = [&](Id v) {
        if (v == kNone || V[v].k != K::Pack || V[v].lanes.empty() || V[v].lanes[0] != 0) return v;
        return lane_float(V[v].args[0]);
    };
    lo = low_lane(lo), hi = low_lane(hi);
    if (lo == kNone || hi == kNone || type(lo) != T::F || type(hi) != T::F) throw Unlifted{"radmath call on an unknown value"};
    const Id swap = cond(Flags{Flags::Float, lo, hi}, "a");
    const Id low = sel(swap, hi, lo), high = sel(swap, lo, hi);
    const Id kept_under = sel(cond(Flags{Flags::Float, high, x}, "a"), x, high);
    return sel(cond(Flags{Flags::Float, low, kept_under}, "b"), kept_under, low);
}

std::optional<u32> scan_register_writes(const std::vector<Ins>& body, u32 rva, u32 end, std::vector<u32>& callees) {
    u32 written = 0;
    for (const Ins& i : body) {
        if (i.writes_unslotted && !detail::g_mutant_helper_keep_unslotted) return std::nullopt;
        if (i.branch) {
            if (i.ops.empty() || i.ops[0].type != Opnd::Imm) return std::nullopt;
            const u32 target = static_cast<u32>(i.ops[0].imm);
            if (target < rva || target >= end) {
                if (i.mn != "call" && i.mn != "jmp") return std::nullopt;
                callees.push_back(target);
                continue;
            }
        }
        written |= i.written;
    }
    return written;
}

// MSVC keeps a value in a volatile register across a call to a function it compiled into the module when that function,
// with every in-module function it calls or jumps to, never writes the register (ANGLEBETWEENREAL3 keeps `this` in r11
// over InvSqrt).
std::vector<int> BodyLifter::clobbered_by(u32 rva, const std::string& name) const {
    std::set<u32> visiting;
    const std::optional<u32> written = writes_of(rva, name, visiting);
    std::vector<int> out;
    // the callee restores every nonvolatile register it writes (x64 ABI)
    for (const int reg : kVolatile)
        if (!written || (*written >> reg & 1)) out.push_back(reg);
    return out;
}

std::optional<u32> BodyLifter::writes_of(u32 rva, const std::string& name, std::set<u32>& visiting) const {
    static constexpr std::size_t kMaxClobberFuncs = 16;
    // A leaf has no unwind entry: its PDB proc length, under whichever of its names carries one.
    u32 proc_len = s_.longest_proc_len(rva);
    if (const auto pl = s_.m.proc_lengths().find(name); pl != s_.m.proc_lengths().end()) proc_len = std::max(proc_len, pl->second);
    std::optional<u32> end;
    if (proc_len) end = rva + proc_len;
    else if (const auto fb = s_.m.function_bounds().find(rva); fb != s_.m.function_bounds().end()) end = fb->second;
    if (!end || *end <= rva || visiting.size() >= kMaxClobberFuncs) return std::nullopt;
    visiting.insert(rva);
    std::vector<u32> callees;
    std::optional<u32> written = scan_register_writes(decode_unpadded(s_.read_rva(rva, *end - rva), rva), rva, *end, callees);
    for (const u32 target : callees) {
        if (!written) break;
        if (visiting.contains(target)) continue;
        const std::optional<u32> inner = writes_of(target, "", visiting);
        if (!inner) return std::nullopt;
        *written |= *inner;
    }
    return written;
}

std::string BodyLifter::member_at(const std::string& cls, i64 rel) {
    for (const auto& [off, mi] : s_.frames.struct_map(cls)) {
        if (rel < off || rel >= off + mi.size) continue;
        for (const auto& [lane_off, lane] : s_.vector_components(mi.tname))
            if (off + lane_off == rel) return mi.name + "." + lane;
        return mi.name;
    }
    return "the bytes at " + std::to_string(rel);
}

Result BodyLifter::stores_result(State& st) {
    const StoresMode& m = *stores_;
    const Id sp = st.regs[kRsp];
    if (sp == kNone || V[sp].k != K::Ptr || V[sp].s != "fp" || V[sp].off != m.entry_sp)
        throw Unlifted{m.cls + "'s body leaves the stack unbalanced"};
    Result r;
    r.range.emplace();
    for (const auto& [off, slot] : st.frame) {
        const Window w = window_of(off, slot.size);
        if (w == Window::Range || (w == Window::Home && detail::g_mutant_helper_home_in_w)) r.range->emplace(off, slot);
    }
    return r;
}

Places BodyLifter::merge_range(Id c, const Places& a, const Places& b) {
    const StoresMode& m = *stores_;
    const Unlifted shapes{m.cls + "'s body writes its members in shapes the editor cannot merge"};
    const auto overlaps = [](const Places& p, i64 off, i64 size) {
        return std::any_of(p.begin(), p.end(), [&](const auto& s) { return s.first < off + size && off < s.first + s.second.size; });
    };
    const auto unset = [&](i64 off) { return Unlifted{m.cls + "'s body leaves " + member_at(m.cls, off - m.self) + " unset on some inputs"}; };
    Places out;
    for (const auto& [off, sa] : a) {
        const auto sb = b.find(off);
        if (sb == b.end() || sb->second.size != sa.size) throw sb != b.end() || overlaps(b, off, sa.size) ? shapes : unset(off);
        Id va = sa.v, vb = sb->second.v;
        // a float member that one path zeroes with an integer store
        if (sa.size == 4 && va != kNone && vb != kNone && type(va) != type(vb)) va = lane_float(va), vb = lane_float(vb);
        const Id v = va == vb ? va : sel(c, va, vb);
        if (v == kNone && va != vb) throw shapes;
        out[off] = {sa.size, v};
    }
    for (const auto& [off, sb] : b)
        if (!a.contains(off)) throw overlaps(a, off, sb.size) ? shapes : unset(off);
    return out;
}

ExecuteRun BodyLifter::nested_run(const std::string& cls, State entry, i64 self_off, i64 entry_sp, NestGuard& guard) {
    const std::string proc = cls + "::Execute";
    const auto sym = s_.m.symbols().find(proc);
    const std::optional<u32> end = s_.body_end(proc);
    if (sym == s_.m.symbols().end() || !end) throw Unlifted{cls + "'s body is not in the module"};
    if (std::find(guard.in_progress.begin(), guard.in_progress.end(), cls) != guard.in_progress.end() || guard.depth >= 2)
        throw Unlifted{cls + "'s body runs itself"};
    // a backstop for a lost guard: the guard is what names re-entry
    if (depth_ >= 8) throw Unlifted{cls + "'s body nests too deep"};
    const i64 size = struct_size(cls);
    if (size <= 0) throw Unlifted{cls + " has no members"};
    if (self_off < entry_sp + 40 && entry_sp < self_off + size) throw Unlifted{cls + " sits where the call's own scratch space is"};
    // the body gets no frame map: in stores mode nothing reads one (engine calls, output pulls and constructors
    // refuse first), so the caller keeps its own and is not analysed again
    BodyLifter child(s_, V);
    child.depth_ = depth_ + 1;
    child.lane0_merge = lane0_merge;
    child.memo_ = &memo();
    child.guard_ = detail::g_mutant_helper_guard_lost ? nullptr : &guard;
    child.stores_ = StoresMode{cls, self_off, size, entry_sp};
    child.proc_ = proc;
    child.decode_body(sym->second, *end);
    const Places before = entry.frame;
    guard.in_progress.push_back(cls);
    ++guard.depth;
    struct Leave {
        NestGuard& g;
        ~Leave() {
            g.in_progress.pop_back();
            --g.depth;
        }
    } leave{guard};
    const Result r = child.exec_from(0, std::move(entry));
    ExecuteRun run;
    const i64 base = detail::g_mutant_helper_memo_absolute ? 0 : self_off;
    for (const auto& [off, slot] : *r.range) {
        if (const auto was = before.find(off); was != before.end() && was->second == slot) continue;
        if (slot.v == kNone) throw Unlifted{cls + "'s body stores a value the editor cannot follow into " + member_at(cls, off - self_off)};
        run.stores.emplace_back(off - base, slot);
    }
    return run;
}

ExecuteRun BodyLifter::run_execute(const std::string& cls, const State& caller, i64 self_off, NestGuard& guard) {
    const Id sp = caller.regs[kRsp];
    if (sp == kNone || V[sp].k != K::Ptr || V[sp].s != "fp") throw Unlifted{cls + " is called with an unknown stack"};
    const i64 entry_sp = V[sp].off - 8;   // the return address
    const i64 size = struct_size(cls);
    State entry;
    std::vector<std::tuple<i64, i64, Id>> range;
    for (auto it = caller.frame.lower_bound(self_off); it != caller.frame.end() && it->first < self_off + size; ++it) {
        if (it->first + it->second.size > self_off + size) continue;
        entry.frame.insert(*it);
        range.emplace_back(it->first - self_off, it->second.size, it->second.v);
    }
    entry.regs[kRcx] = ptr("fp", self_off);
    entry.regs[kRsp] = ptr("fp", entry_sp);
    if (detail::g_mutant_helper_memo_class_only) range.clear();
    ExecMemoKey key{cls, detail::g_mutant_helper_memo_absolute || detail::g_mutant_helper_memo_class_only ? 0 : self_off, std::move(range)};
    ExecMemo& runs = memo();
    if (const auto hit = runs.find(key); hit != runs.end()) {
        ++s_.memo_hits;
        return hit->second;
    }
    ExecuteRun run = nested_run(cls, std::move(entry), self_off, entry_sp, guard);
    runs.emplace(std::move(key), run);
    return run;
}

ExecuteRun BodyLifter::run_execute_standalone(const std::string& cls) {
    const std::string proc = cls + "::Execute";
    // laid out as a call site's: self above the return address [F, F + 8) and the home window [F + 8, F + 40).
    // F is the top-level entry's frame_top; a body with no frame map takes F = 0, which moves every offset alike.
    const BodyFrames::Analysis b = s_.frames.analyse(proc);
    const i64 entry_sp = b.err.empty() ? b.frame_top : 0, self_off = entry_sp + 0x48;
    State entry;
    for (const auto& [off, mi] : s_.frames.struct_map(cls)) {
        const Components lanes = s_.vector_components(mi.tname);
        for (const auto& [lane_off, lane] : lanes) entry.frame[self_off + off + lane_off] = {4, leaf(T::F, "m " + mi.name + "." + lane)};
        if (!lanes.empty()) continue;
        if (const char t = member_char(mi.tname, mi.size)) {
            const T tt = t == 'f' ? T::F : t == 'b' ? T::B : t == 'i' ? T::I : t == 'q' ? T::Q : T::S;
            entry.frame[self_off + off] = {mi.size, leaf(tt, "m " + mi.name)};
        } else if (lower(mi.tname) == "actor_var_t" && !lift_kind_off("op_actor_select")) {   // a whole actor, read in pieces
            entry.frame[self_off + off] = {mi.size, V.make(Node{K::Achunk, T::X, {}, static_cast<u64>(mi.size), 0, {leaf(T::A, "m " + mi.name)}})};
        }
    }
    entry.regs[kRcx] = ptr("fp", self_off);
    entry.regs[kRsp] = ptr("fp", entry_sp);
    return nested_run(cls, std::move(entry), self_off, entry_sp, guard());
}

// True when the zero at rel ends a text member the body fills whole: constant bytes from the member's start, none of them
// zero before rel, at least one, and nothing known behind rel in the member, neither the body's nor the caller's.
bool BodyLifter::closes_constant_text(const State& st, i64 self_off, const ExecuteRun& run, const std::string& cls, i64 rel) {
    if (lift_kind_off("op_helper_closing_zero")) return false;
    for (const auto& [off, mi] : s_.frames.struct_map(cls)) {
        if (rel <= off || rel >= off + mi.size) continue;
        if (lower(mi.tname) != "string_t" || rel + 1 >= off + mi.size) return false;   // no room for a longer text
        std::set<i64> text;
        for (const auto& [at, slot] : run.stores) {
            if (at + slot.size <= off || at >= off + mi.size) continue;
            if (at < off || at > rel || slot.size != 1 || !is_c(slot.v) || ((V[slot.v].c & 0xFF) == 0) != (at == rel)) return false;
            text.insert(at);
        }
        if (static_cast<i64>(text.size()) != rel - off + 1) return false;
        return std::none_of(st.frame.begin(), st.frame.end(), [&](const auto& s) {
            return s.first < self_off + off + mi.size && self_off + rel + 1 < s.first + s.second.size;
        });
    }
    return false;
}

void BodyLifter::write_back(State& st, i64 self_off, i64 entry_sp, const ExecuteRun& run, const std::string& site, const std::string& cls) {
    // the callee may have clobbered the home window the caller allocated for it
    if (!detail::g_mutant_helper_no_home_erase) overwrite(st.frame, entry_sp + 8, 32);
    const bool rebase = !detail::g_mutant_helper_memo_absolute && !detail::g_mutant_helper_no_rebase;
    for (const auto& [rel, slot] : run.stores) {
        const i64 at = rebase ? self_off + rel : rel;
        overwrite(st.frame, at, slot.size);
        if (site.empty()) {
            st.frame[at] = slot;
            continue;
        }
        const bool closes = slot.size == 1 && is_c(slot.v) && V[slot.v].c == 0 && closes_constant_text(st, self_off, run, cls, rel);
        st.frame[at] = observed_output(site + "|" + std::to_string(rel), slot, closes);
        if (closes && st.frame[at].v != slot.v) st.frame[at + 1] = slot;   // the longer text ends one byte later
    }
}

Slot BodyLifter::observed_output(const std::string& key, Slot slot, bool closes_text) {
    if (slot.v == kNone) return slot;   // an unknown value refuses wherever it is read
    const T t = type(slot.v);
    // doubled, not offset: an output the differential only ever sees as 0 stays unobserved, so its body is not exercised.
    // A constant integer 0 folds to itself, so its perturbed lift would read as an output that reaches nothing.
    std::string unperturbable;
    if (t != T::F && t != T::I && t != T::Q && t != T::B) unperturbable = "its type cannot be perturbed";
    else if ((t == T::I || t == T::Q) && is_c(slot.v) && V[slot.v].c == 0 && !closes_text && !detail::g_mutant_helper_zero_perturbable)
        unperturbable = "it is the constant 0, which doubling leaves unchanged";
    if (const auto [at, fresh] = detail::g_helper_outputs.emplace(key, unperturbable); !fresh && at->second.empty())
        at->second = unperturbable;
    if (!unperturbable.empty() || (detail::g_helper_perturb != key && detail::g_helper_perturb != "*")) return slot;
    // decided 2026-12-25: every character of a constant text is perturbed on its own, its closing zero by a text one character longer
    if (closes_text) slot.v = C(t, 'x');
    else slot.v = t == T::F ? op("fadd", T::F, {slot.v, slot.v}) : t == T::B ? notb(slot.v) : iop("iadd", slot.v, slot.v, t);
    return slot;
}

void BodyLifter::call_nested_execute(State& st, const Ins& i, const std::vector<std::string>& classes, const std::string& site) {
    const Id self = st.regs[kRcx];
    if (self == kNone || type(self) != T::P || V[self].s != "fp") throw Unlifted{"in-module Execute on an unknown place"};
    const i64 self_off = V[self].off;
    std::string cls;
    if (stores_) {   // a helper inside a helper: its class is the one the called body is compiled for
        if (classes.size() != 1) throw Unlifted{stores_->cls + "'s body runs a helper body shared by several classes"};
        cls = classes.front();
    } else {
        const std::optional<BodyFrames::Place> head = s_.frames.place(self_off, place_rva(i));
        if (!head || std::find(classes.begin(), classes.end(), head->cls) == classes.end())
            throw Unlifted{"in-module Execute on another class's node"};
        const std::map<i64, StructMember>& members = s_.frames.struct_map(head->cls);
        if (members.empty() || members.begin()->first != 0 || head->member != members.begin()->second.name || head->delta != 0)
            throw Unlifted{"in-module Execute inside a node"};
        cls = head->cls;
    }
    ExecuteRun run = run_execute(cls, st, self_off, guard());
    if (detail::g_mutant_helper_outputs_only)
        std::erase_if(run.stores, [&](const auto& s) { return !detail::g_helper_output_members.contains(cls + "." + member_at(cls, s.first)); });
    write_back(st, self_off, V[st.regs[kRsp]].off - 8, run, site, cls);
}

std::string BodyLifter::probe_home_erase() {
    State st;
    const i64 sp = 0x100;
    st.regs[kRsp] = ptr("fp", sp);
    st.frame[sp + 8] = {8, leaf(T::Q, "m home")};   // a value the caller kept at its rsp before the call
    write_back(st, sp + 0x40, sp - 8, ExecuteRun{});
    return load(st, ptr("fp", sp + 8), 8, 'i') == kNone ? "erased" : "kept";
}

// What the frame holds at `off`, also where it is a piece of a wider constant store (a qword 0 over two float lanes).
Id BodyLifter::frame_piece(State& st, i64 off, i64 size, char want) {
    if (const Id v = load(st, ptr("fp", off), size, want); v != kNone) return v;
    return constant_piece(st.frame, off, size, want);
}

// The bytes [off, off + size) of a constant store of at most 8 bytes that covers them, or kNone.
Id BodyLifter::constant_piece(const Places& places, i64 off, i64 size, char want) {
    for (const auto& [start, slot] : places) {
        if (start > off) break;
        if (!is_c(slot.v) || slot.size > 8 || off + size > start + slot.size) continue;
        const u64 bits = V[slot.v].c >> (8 * (off - start));
        const Id piece = size == 8 ? C(T::Q, bits) : C(T::I, bits & ((u64{1} << (8 * size)) - 1));
        return want == 'f' ? lane_float(piece) : piece;
    }
    return kNone;
}

// REAL4LERP's Execute, compiled into the module: each lane of value_out is (1 - b) * start + b * end, b the
// blend. Stock never sets clamp in an accessor, so a set one is refused.
void BodyLifter::call_real4_lerp(State& st) {
    const Id self = st.regs[kRcx];
    if (self == kNone || type(self) != T::P || V[self].s != "fp") throw Unlifted{"REAL4LERP on an unknown place"};
    const i64 base = V[self].off;
    const std::map<i64, StructMember>& mt = s_.frames.struct_map("REAL4LERP");
    const auto member = [&](std::string_view wanted) -> const std::pair<const i64, StructMember>& {
        for (const auto& m : mt) {
            if (m.second.name == wanted) return m;
        }
        throw Unlifted{"REAL4LERP without " + std::string(wanted)};
    };
    const auto& [start_off, start] = member("start");
    const auto& [end_off, end] = member("end");
    const i64 blend_off = member("blend").first;
    const auto& [out_off, out] = member("value_out");
    const i64 clamp_off = member("clamp").first;
    const Components lanes = s_.vector_components(out.tname);
    if (lanes.empty() || s_.vector_components(start.tname) != lanes || s_.vector_components(end.tname) != lanes)
        throw Unlifted{"REAL4LERP over unlike vectors"};
    const Id clamp = frame_piece(st, base + clamp_off, 1, 'i');
    if (!is_c(clamp) || (V[clamp].c & 0xFF) != 0) throw Unlifted{"REAL4LERP with its blend clamped"};
    const Id blend = frame_piece(st, base + blend_off, 4, 'f');
    if (blend == kNone || type(blend) != T::F) throw Unlifted{"REAL4LERP of an unknown blend"};
    std::vector<std::pair<i64, Id>> results;
    for (const auto& lane : lanes) {
        const Id a = frame_piece(st, base + start_off + lane.first, 4, 'f');
        const Id b = frame_piece(st, base + end_off + lane.first, 4, 'f');
        if (a == kNone || b == kNone || type(a) != T::F || type(b) != T::F) throw Unlifted{"REAL4LERP of an unknown value"};
        results.emplace_back(lane.first, op("flerp", T::F, {a, b, blend}));
    }
    const i64 out_at = base + out_off;
    overwrite(st.frame, out_at, 4 * static_cast<i64>(lanes.size()));
    for (const auto& [lane_off, r] : results) st.frame[out_at + lane_off] = {4, r};
}

void BodyLifter::call_lambda(State& st, const Ins& call, const std::string& name) {
    const auto sym = s_.m.symbols().find(name);
    const std::optional<u32> end = s_.body_end(name);
    const Id sp = st.regs[kRsp];
    if (sym == s_.m.symbols().end() || !end || sp == kNone || V[sp].k != K::Ptr || V[sp].s != "fp" || lambda_site_)
        throw Unlifted{"call " + name.substr(0, 60)};
    const u32 rva = sym->second;
    const std::vector<Ins> body = decode_unpadded(s_.read_rva(rva, *end > rva ? *end - rva : 0), rva);
    const i64 sp_off = V[sp].off;
    lambda_site_ = call.rva;
    st.regs[kRsp] = add_ptr(sp, -8);
    bool returned = false;
    try {
        for (const Ins& i : body) {
            if (i.mn == "ret") {
                returned = true;
                break;
            }
            if (i.mn.starts_with('j')) throw Unlifted{"lambda with branches"};
            step(st, i);
        }
    } catch (...) {
        lambda_site_.reset();
        throw;
    }
    lambda_site_.reset();
    const Id top = st.regs[kRsp];
    if (!returned) throw Unlifted{"ran off the body"};
    if (top == kNone || V[top].k != K::Ptr || V[top].s != "fp" || V[top].off != sp_off - 8)
        throw Unlifted{"lambda leaves the stack unbalanced"};
    st.regs[kRsp] = sp;
    st.frame.erase(st.frame.begin(), st.frame.lower_bound(sp_off));   // the lambda's own frame is gone
    for (const int reg : kVolatile)
        if (reg != kRax && reg != kXmm0) st.regs[static_cast<std::size_t>(reg)] = kNone;
    st.flags.reset();
}

void BodyLifter::call_expression(State& st, const std::string& name, const DstType& callee_type) {
    // a text comes back through the hidden buffer in rcx, which moves the thread to rdx
    const bool text = callee_type.scalar == 's' && !lift_kind_off("op_expression_text_call");
    const Id thread = st.regs[text ? kRdx : kRcx];
    const Id out = text ? st.regs[kRcx] : kNone;
    if (thread == kNone || V[thread].k != K::Ptr || V[thread].s != "thread" || depth_ >= 4 ||
        !callee_type.vector.empty() || (callee_type.scalar == 's' && !text) || callee_type.scalar == 'a' ||
        (text && (out == kNone || type(out) != T::P || V[out].s != "fp")))
        throw Unlifted{"call " + name.substr(0, 60)};
    BodyLifter callee(s_, V);
    callee.depth_ = depth_ + 1;
    callee.lane0_merge = lane0_merge;
    callee.joined = joined;
    const Result r = callee.run(name, callee_type);
    s_.frames.analyse(proc_);   // the callee's run set its own frame map
    // an engine input the callee sets is its node's, which the callee's own lift records: the caller reads
    // that node's output and so evaluates it with the same inputs
    if (r.vec || (!callee.inputs.empty() && lift_kind_off("op_expression_call_inputs"))) throw Unlifted{"call " + name.substr(0, 60)};
    st.trail.append(r.trail);
    for (const Id l : callee.pulls)
        if (std::find(pulls.begin(), pulls.end(), l) == pulls.end()) pulls.push_back(l);
    for (const auto* reads : {&callee.engine_reads_, &callee.callee_reads_}) {
        for (const auto& [node, from] : *reads) callee_reads_[node].insert(from.begin(), from.end());
    }
    divides_.insert(divides_.end(), callee.divides_.begin(), callee.divides_.end());
    divide_sites_.resize(divides_.size());
    for (const int reg : kVolatile) st.regs[static_cast<std::size_t>(reg)] = kNone;
    if (text) {
        const i64 off = V[out].off;
        for (auto it = st.frame.begin(); it != st.frame.end();) {
            if (it->first < off + 64 && off < it->first + it->second.size) it = st.frame.erase(it);
            else ++it;
        }
        st.frame[off] = {64, r.value};
        st.regs[kRax] = out;
    } else {
        st.regs[type(r.value) == T::F ? kXmm0 : kRax] = r.value;
    }
    st.flags.reset();
}

void BodyLifter::leaves(Id v, std::unordered_set<Id>& out, std::unordered_set<Id>& seen) const {
    if (!seen.insert(v).second) return;
    if (V[v].k == K::Leaf) out.insert(v);
    else if (V[v].k == K::Op)
        for (const Id a : V[v].args) leaves(a, out, seen);
}

bool BodyLifter::reads_engine(Id v) const {
    if (v == kNone) return false;
    std::unordered_set<Id> used, seen;
    leaves(v, used, seen);
    return std::any_of(used.begin(), used.end(), [&](Id l) { return V[l].s.starts_with("port "); });
}

// The lanes of a vector result that read the engine, in the order the body first pulls their engine nodes (and
// logging realdivs). Codegen gives such lanes their own accessors when no engine node is shared, so this is the
// order those accessors run in; lanes that share or interleave pulls have none.
std::optional<std::vector<std::string>> BodyLifter::lane_pull_order(const Result& r) const {
    const auto item = [&](std::size_t i) {
        const Node& n = V[pulls[i]];
        return n.k == K::Leaf && n.s.starts_with("port ") ? n.s.substr(5, n.s.find(' ', 5) - 5) : "#" + std::to_string(i);
    };
    std::unordered_map<std::string, std::size_t> first;
    for (std::size_t i = 0; i < pulls.size(); ++i) first.emplace(item(i), i);
    struct Span {
        std::size_t lo, hi;
        std::string name;
    };
    std::vector<Span> spans;
    for (std::size_t k = 0; k < r.lanes.size(); ++k) {
        std::unordered_set<Id> used, reached;
        leaves(r.lanes[k], used, reached);
        std::optional<Span> span;
        for (std::size_t i = 0; i < pulls.size(); ++i) {
            if (!reached.contains(pulls[i])) continue;
            const std::size_t at = first.at(item(i));
            if (!span) span = Span{at, at, r.names[k]};
            span->lo = std::min(span->lo, at);
            span->hi = std::max(span->hi, at);
        }
        if (span) spans.push_back(std::move(*span));
    }
    std::sort(spans.begin(), spans.end(), [](const Span& a, const Span& b) { return a.lo < b.lo; });
    std::vector<std::string> names;
    for (std::size_t k = 0; k < spans.size(); ++k) {
        if (k > 0 && spans[k - 1].hi >= spans[k].lo) return std::nullopt;
        names.push_back(spans[k].name);
    }
    return names;
}

// Whether two lanes of a vector result log different realdivs and read no engine node in common. Lanes that
// share a node keep one accessor, where the divides log in body order; lanes apart get one accessor each, whose
// call order (lane_pull_order) is the only order their logs can have. Lanes that all log the same divisions
// (one quotient every lane scales by) log them in body order whatever that call order is, so they are not
// apart. SHARED_OK: also when they share a node.
bool BodyLifter::lanes_log_apart(const Result& r, bool shared_ok) const {
    const std::set<Id> divides(divides_.begin(), divides_.end());
    std::map<std::string, std::size_t> node_lanes;
    std::vector<std::set<Id>> lane_divides;
    for (const Id lane : r.lanes) {
        std::unordered_set<Id> used, reached;
        leaves(lane, used, reached);
        std::set<Id> logged;
        for (const Id v : reached) {
            if (divides.contains(v)) logged.insert(v);
        }
        if (!logged.empty()) lane_divides.push_back(std::move(logged));
        std::set<std::string> nodes;
        for (const Id l : used) {
            if (V[l].s.starts_with("port ")) nodes.insert(V[l].s.substr(5, V[l].s.find(' ', 5) - 5));
        }
        for (const std::string& n : nodes) ++node_lanes[n];
    }
    const bool shared = std::any_of(node_lanes.begin(), node_lanes.end(), [](const auto& n) { return n.second > 1; });
    const bool differ = std::any_of(lane_divides.begin(), lane_divides.end(), [&](const std::set<Id>& d) { return d != lane_divides.front(); });
    return differ && (shared_ok || !shared);
}

// The engine nodes the body evaluates that no value of the result reads, directly or through the inputs of the
// nodes it does read (its own or those an accessor it calls recorded): codegen evaluates only what the value reads,
// so the recompiled body would skip those evaluations (17d77f27's bc815c84 symbol runs an Early Quit Penalty
// expression and drops its output).
BodyLifter::UnreadEngineNodes BodyLifter::unread_engine_nodes(const Result& r) const {
    const auto node_of = [](const std::string& leaf) { return leaf.substr(5, leaf.find(' ', 5) - 5); };
    std::unordered_set<Id> used, seen;
    for (const Id v : r.vec ? r.lanes : std::vector<Id>{r.value}) {
        if (v != kNone) leaves(v, used, seen);
    }
    std::vector<std::string> todo;
    for (const Id l : used) {
        if (V[l].s.starts_with("port ")) todo.push_back(node_of(V[l].s));
    }
    std::set<std::string> read;
    while (!todo.empty()) {
        const std::string node = todo.back();
        todo.pop_back();
        if (!read.insert(node).second) continue;
        for (const auto* reads : {&engine_reads_, &callee_reads_}) {
            if (const auto from = reads->find(node); from != reads->end()) todo.insert(todo.end(), from->second.begin(), from->second.end());
        }
    }
    UnreadEngineNodes out;
    std::set<std::string> pulled;
    for (const Id p : pulls) {
        if (V[p].k != K::Leaf || !V[p].s.starts_with("port ")) continue;
        const std::string node = node_of(V[p].s);
        if (!read.contains(node) && pulled.insert(node).second) out.pulled.push_back(p);
    }
    for (const std::string& node : evaluated_) {
        if (!read.contains(node) && !pulled.contains(node)) {
            out.unpulled = node;
            break;
        }
    }
    return out;
}

void BodyLifter::check_value(Id v) const {
    if (v == kNone) throw Unlifted{"unknown value in the result"};
    if (V[v].k == K::Op) {
        for (const Id a : V[v].args) check_value(a);
    } else if ((V[v].k != K::Const && V[v].k != K::Leaf) || V[v].s.starts_with(kUnknownLane)) {
        throw Unlifted{"non-value in the result"};
    }
}

// Adds the evaluation positions of NODE and of every engine node its inputs need; false where one is evaluated elsewhere.
bool BodyLifter::add_upstream(const std::string& node, std::set<std::size_t>& evaluations) const {
    std::vector<std::string> todo{node};
    std::set<std::string> seen;
    while (!todo.empty()) {
        const std::string next = todo.back();
        todo.pop_back();
        if (!seen.insert(next).second) continue;
        const auto at = std::find(evaluated_.begin(), evaluated_.end(), next);
        if (at == evaluated_.end()) return false;
        evaluations.insert(static_cast<std::size_t>(at - evaluated_.begin()));
        if (const auto reads = engine_reads_.find(next); reads != engine_reads_.end()) todo.insert(todo.end(), reads->second.begin(), reads->second.end());
    }
    return true;
}

// The order that runs each group of evaluations whole and keeps closest to the body: a later group goes first when
// it still needs an evaluation the body makes before every one the earlier group still needs.
static std::vector<std::size_t> evaluation_order(const std::vector<std::set<std::size_t>>& groups) {
    std::set<std::size_t> evaluated;
    std::vector<bool> placed(groups.size(), false);
    const auto first_needed = [&](std::size_t k) -> std::optional<std::size_t> {
        for (const std::size_t p : groups[k]) {
            if (!evaluated.contains(p)) return p;
        }
        return std::nullopt;
    };
    std::vector<std::size_t> order;
    while (order.size() < groups.size()) {
        std::size_t pick = 0;
        while (placed[pick]) ++pick;
        if (const std::optional<std::size_t> key = first_needed(pick)) {
            std::size_t best = *key;
            for (std::size_t k = pick + 1; k < groups.size(); ++k) {
                const std::optional<std::size_t> other = placed[k] ? std::nullopt : first_needed(k);
                if (other && *other < best) best = *other, pick = k;
            }
        }
        placed[pick] = true;
        evaluated.insert(groups[pick].begin(), groups[pick].end());
        order.push_back(pick);
    }
    return order;
}

// For each engine node this body feeds from other engine nodes through an operator and at least one more input: the
// order in which those inputs run. Inputs fed by plain copies alone are ordered by the data-edge lift.
std::map<std::string, std::vector<std::string>> BodyLifter::input_orders() const {
    std::map<std::string, std::vector<std::string>> out;
    for (const auto& [node, inputs_of] : input_reads_) {
        if (inputs_of.size() < 2 || std::none_of(inputs_of.begin(), inputs_of.end(), [](const auto& in) { return in.second.computed; })) continue;
        std::vector<std::string> names;
        std::vector<std::set<std::size_t>> groups;
        bool here = true;   // every evaluation is this body's own
        for (const auto& [input, reads] : inputs_of) {
            names.push_back(input);
            groups.emplace_back();
            for (const std::string& from : reads.nodes) here = here && add_upstream(from, groups.back());
        }
        if (!here) continue;
        for (const std::size_t k : evaluation_order(groups)) out[node].push_back(names[k]);
    }
    return out;
}

// The output leaves RESULT reaches, in body order, except that a later leaf goes first when its upstream holds
// an engine node the body evaluates before every node the earlier leaf still needs: codegen evaluates a leaf's
// whole upstream where the leaf stands (a6c3b768's bec0e439 runs the alignment chain its concat reads before
// the Net User the other leaf reads). Body order where a realdiv is among them, or a node is evaluated elsewhere.
std::vector<Id> BodyLifter::leaf_order(const std::unordered_set<Id>& reached) const {
    std::vector<Id> out;
    for (const Id l : pulls) {
        if (reached.contains(l)) out.push_back(l);
    }
    if (lift_kind_off("op_leaf_upstream_order")) return out;
    std::vector<std::set<std::size_t>> upstream(out.size());   // each leaf's engine nodes, by evaluation position
    for (std::size_t k = 0; k < out.size(); ++k) {
        const std::string& text = V[out[k]].s;
        if (!text.starts_with("port ")) return out;
        if (!add_upstream(text.substr(5, text.find(' ', 5) - 5), upstream[k])) return out;
    }
    std::vector<Id> ordered;
    for (const std::size_t k : evaluation_order(upstream)) ordered.push_back(out[k]);
    return ordered;
}

// One accessor computes every lane and evaluates each engine node once. Where the lanes' own leaf orders leave two
// nodes unordered (b9e13691's Teleport: only y reads one, only z another), the output leaves of all lanes: the
// first lane then lists them too, unused, in body order. Empty where the lanes settle it.
std::unordered_set<Id> BodyLifter::leaves_that_settle_order(const std::vector<Id>& lanes) const {
    const auto nodes_in_order = [&](const std::unordered_set<Id>& reached) {
        std::vector<std::string> nodes;
        for (const Id l : leaf_order(reached)) {
            const std::string& text = V[l].s;
            if (!text.starts_with("port ")) continue;
            std::string node = text.substr(5, text.find(' ', 5) - 5);
            if (std::find(nodes.begin(), nodes.end(), node) == nodes.end()) nodes.push_back(std::move(node));
        }
        return nodes;
    };
    std::unordered_set<Id> all, seen;
    std::set<std::pair<std::string, std::string>> adjacent;
    for (const Id lane : lanes) {
        std::unordered_set<Id> reached, visited;
        leaves(lane, reached, visited);
        leaves(lane, all, seen);
        const std::vector<std::string> nodes = nodes_in_order(reached);
        for (std::size_t k = 1; k < nodes.size(); ++k) adjacent.emplace(nodes[k - 1], nodes[k]);
    }
    const std::vector<std::string> nodes = nodes_in_order(all);
    bool settled = true;
    for (std::size_t k = 1; k < nodes.size(); ++k) settled = settled && adjacent.contains({nodes[k - 1], nodes[k]});
    if (settled) return {};
    std::erase_if(all, [&](Id l) { return !V[l].s.starts_with("port "); });
    return all;
}

// The nodes TRAIL evaluates once more, by how many of LEAVES stand before the repeat. A leaf evaluates its node's
// whole upstream where it stands; empty where that cannot keep the trail's order.
std::multimap<std::size_t, std::string> BodyLifter::repeated_evaluations(const std::vector<Id>& leaves, const EvaluationTrail& trail) const {
    if (!trail.settled || lift_kind_off("op_repeated_engine_reads")) return {};
    std::vector<std::string> leaf_nodes;
    for (const Id l : leaves) {
        const std::string& text = V[l].s;
        if (!text.starts_with("port ")) return {};
        leaf_nodes.push_back(text.substr(5, text.find(' ', 5) - 5));
    }
    std::multimap<std::size_t, std::string> repeats;
    std::set<std::string> seen, placed;
    std::size_t next = 0;
    for (const std::string& node : trail.nodes) {
        if (!seen.insert(node).second) {
            if (placed != seen) return {};
            repeats.emplace(next, node);
            continue;
        }
        for (; next < leaf_nodes.size() && seen.contains(leaf_nodes[next]); ++next) {
            std::vector<std::string> todo{leaf_nodes[next]};
            while (!todo.empty()) {
                const std::string at = std::move(todo.back());
                todo.pop_back();
                if (!placed.insert(at).second) continue;
                for (const auto* reads : {&engine_reads_, &callee_reads_}) {
                    if (const auto from = reads->find(at); from != reads->end()) todo.insert(todo.end(), from->second.begin(), from->second.end());
                }
            }
        }
    }
    return next == leaf_nodes.size() ? repeats : std::multimap<std::size_t, std::string>{};
}

// The DAG in postorder, except that the output leaves and realdivs it reaches come first, in leaf_order:
// codegen evaluates an upstream node where its leaf stands, and a realdiv's log is an effect. `again <node>` is one
// more evaluation of a node, by TRAIL; no step reads it.
std::string BodyLifter::serialise(Id result, const std::unordered_set<Id>& also_evaluated, const EvaluationTrail* trail) const {
    std::vector<std::string> order;
    std::unordered_map<Id, std::size_t> index;
    Values& values = V;
    const auto visit = [&](auto&& self, Id v) -> std::size_t {
        if (const auto it = index.find(v); it != index.end()) return it->second;
        const Node n = values[v];
        std::string text;
        if (n.k == K::Const) {
            if (n.t == T::I) text = "i " + hex_text(n.c, 8);
            else if (n.t == T::Q) text = "q " + hex_text(n.c, 16);
            else {   // a constant flag: 1 != 0 or 0 != 0
                const std::size_t one = self(self, values.make(Node{K::Const, T::I, {}, n.c & 0xFFFFFFFFull}));
                const std::size_t zero = self(self, values.make(Node{K::Const, T::I, {}, 0}));
                text = "ine #" + std::to_string(one) + " #" + std::to_string(zero);
            }
        } else if (n.k == K::Leaf) {
            text = n.s;
        } else if (n.k == K::Op) {
            std::vector<std::size_t> args;
            for (const Id a : n.args) args.push_back(self(self, a));
            text = n.s;
            for (const std::size_t a : args) text += " #" + std::to_string(a);
        } else {
            throw Unlifted{"unserialisable value"};
        }
        index.emplace(v, order.size());
        order.push_back(std::move(text));
        return order.size() - 1;
    };
    std::unordered_set<Id> used, reached;
    leaves(result, used, reached);
    reached.insert(also_evaluated.begin(), also_evaluated.end());
    const std::vector<Id> first = leaf_order(reached);
    // the last step is the result, so an output copied whole has no place for a repeat after it
    const auto repeats = trail && V[result].k == K::Op ? repeated_evaluations(first, *trail) : std::multimap<std::size_t, std::string>{};
    for (std::size_t k = 0; k <= first.size(); ++k) {
        for (auto [again, end] = repeats.equal_range(k); again != end; ++again) order.push_back("again " + again->second);
        if (k < first.size()) visit(visit, first[k]);
    }
    visit(visit, result);
    std::string out(1, type_char(V[result].t));
    out += ';';
    for (std::size_t k = 0; k < order.size(); ++k) out += (k ? ";" : "") + order[k];
    return out;
}

// ---- the script -----------------------------------------------------------------------------------

// node_<id> -> class, from the frame maps (execute_node_<id>'s `node`, or a node_<id> local).
std::unordered_map<std::string, std::string> port_types(const Script& s) {
    std::unordered_map<std::string, std::string> out;
    for (const std::string& proc : s.frames.framed_procs()) {
        const std::optional<std::string> nid =
            node_body_digits(proc) ? std::optional<std::string>(*node_body_digits(proc)) : std::nullopt;
        for (const BodyFrames::Local& l : *s.frames.locals(proc)) {
            if (!l.has_members) continue;
            if (l.name.starts_with("node_")) out.try_emplace(l.name, l.tname);
            else if (l.name == "node" && nid) out["node_" + *nid] = l.tname;
        }
    }
    return out;
}

DstType dst_type(Script& s, const std::unordered_map<std::string, std::string>& classes, const std::string& proc) {
    const std::string t = proc.substr(11);
    const std::size_t k = t.find('_');
    if (k == std::string::npos) return {};
    const auto cls = classes.find("node_" + t.substr(0, k));
    if (cls == classes.end() || cls->second.empty()) return {};
    const std::string port = t.substr(k + 1);
    for (const auto& [off, mi] : s.frames.struct_map(cls->second)) {
        if (mi.name == port) return s.type_of(mi.tname, mi.size);
    }
    return {};
}

// The body's `input` local is declared with the destination port's type.
DstType input_type(Script& s, const std::string& proc) {
    if (const std::vector<BodyFrames::Local>* locals = s.frames.locals(proc)) {
        for (const BodyFrames::Local& l : *locals) {
            if (l.name == "input") return s.type_of(l.tname, l.size);
        }
    }
    return {};
}

// Per node with two or more accessors, the order execute_node_<id> evaluates them in: by its direct
// `call expression_<id>_<port>`, and an accessor without one (inlined) at its first engine call. An
// inlined accessor that makes no engine call is placed by the delayed-init test stock puts after every
// accessor: the one test with no direct call since the previous. Two inlined accessors cannot be told
// apart by their calls; each one's result stored into its own input member of the node's local, after
// an engine call, places it instead (a real's store is a float move, 027e0002's three rotation angles). Two
// inlined accessors told apart by neither record no order. One inlined accessor placed by none of these
// evaluates nothing an engine evaluation could order against, so the accessors with calls are still
// ordered and it goes unlisted.
std::map<std::string, std::vector<std::string>> accessor_order(Script& s) {
    const bool float_stores = !lift_kind_off("accessor_order_float_store");
    // true unless every call or jump out of the body is known not to evaluate an engine expression
    const auto evaluates_engine = [&](const std::string& accessor) {
        const auto at = s.m.symbols().find(accessor);
        const std::optional<u32> stop = at == s.m.symbols().end() ? std::nullopt : s.body_end(accessor);
        if (!stop) return true;
        const std::vector<u8> code = s.read_rva(at->second, *stop > at->second ? *stop - at->second : 0);
        for (const Ins& i : decode(strip_pad(code), at->second)) {
            if ((i.mn != "call" && i.mn != "jmp") || i.ops.empty()) continue;
            const Opnd& o = i.ops[0];
            if (o.type == Opnd::Imm) {
                const auto r = s.rev.find(static_cast<u32>(o.imm));
                if (r != s.rev.end() && r->second.starts_with("expression_")) return true;
            } else if (o.type == Opnd::Mem && o.base == ZYDIS_REGISTER_RIP) {
                const auto pf = s.port_func.find(static_cast<u32>(static_cast<i64>(i.rva) + i.len + o.disp));
                const std::string name = pf != s.port_func.end() ? pf->second : std::string();
                if (name.ends_with("::function__") || (name.ends_with("_func") && name.find("::output_") != std::string::npos)) return true;
            } else {
                return true;
            }
        }
        return false;
    };
    std::map<std::string, std::vector<std::string>> ports_of;   // node id -> accessor ports, sorted
    for (const auto& [nm, rva] : s.m.symbols()) {
        if (!nm.starts_with("expression_")) continue;
        const std::size_t k = nm.find('_', 11);
        if (k != std::string::npos) ports_of[nm.substr(11, k - 11)].push_back(nm.substr(k + 1));
    }
    std::map<std::string, std::vector<std::string>> order;
    for (auto& [node, ports] : ports_of) {
        if (ports.size() < 2) continue;
        std::sort(ports.begin(), ports.end());
        std::string proc = "execute_node_" + node;
        if (!s.m.symbols().contains(proc)) proc = "execute_timeline_" + node + "_node";
        const auto sym = s.m.symbols().find(proc);
        const std::optional<u32> end = s.body_end(proc);
        if (sym == s.m.symbols().end() || !end) continue;
        const std::string prefix = "expression_" + node + "_";
        const std::vector<u8> bytes = s.read_rva(sym->second, *end > sym->second ? *end - sym->second : 0);
        std::vector<std::pair<std::string, u32>> placed;   // insertion order, as the dict it ports
        const auto placed_at = [&](const std::string& port) {
            return std::find_if(placed.begin(), placed.end(), [&](const auto& p) { return p.first == port; });
        };
        std::optional<u32> first_engine_call;
        std::vector<u32> lone_tests;
        bool called_since_test = false;
        const BodyFrames::Analysis frame = s.frames.analyse(proc);
        i64 rsp = 0;   // from the entry rsp
        std::optional<i64> rbp;
        bool engine_since_store = false;
        bool first_call_stored = false;   // the first engine call is an accessor's already placed by its store
        std::map<std::string, u32> later_stores;   // other results stored into their input members after an engine call
        for (const Ins& i : decode(strip_pad(bytes), sym->second)) {
            const bool two = i.ops.size() == 2;
            if (i.mn == "push") {
                rsp -= 8;
            } else if (i.mn == "sub" && two && i.ops[0].type == Opnd::Reg && i.ops[0].reg == ZYDIS_REGISTER_RSP && i.ops[1].type == Opnd::Imm) {
                rsp -= i.ops[1].imm;
            } else if (i.mn == "lea" && two && i.ops[0].type == Opnd::Reg && i.ops[0].reg == ZYDIS_REGISTER_RBP &&
                       i.ops[1].base == ZYDIS_REGISTER_RSP && i.ops[1].index == ZYDIS_REGISTER_NONE) {
                rbp = rsp + i.ops[1].disp;
            } else if ((((i.mn == "mov" || (float_stores && (i.mn == "movss" || i.mn == "movsd"))) && two &&
                         i.ops[0].type == Opnd::Mem && i.ops[1].type == Opnd::Reg) ||
                        (i.mn.starts_with("set") && i.ops.size() == 1 && i.ops[0].type == Opnd::Mem)) &&
                       first_engine_call && frame.err.empty() && i.ops[0].index == ZYDIS_REGISTER_NONE) {
                // a bool result may be set straight into its member
                std::optional<i64> off;
                if (i.ops[0].base == ZYDIS_REGISTER_RSP) off = frame.frame_top + rsp + i.ops[0].disp;
                else if (i.ops[0].base == ZYDIS_REGISTER_RBP && rbp) off = frame.frame_top + *rbp + i.ops[0].disp;
                const std::optional<BodyFrames::Place> p = off ? s.frames.place(*off, i.rva) : std::nullopt;
                if (p && p->node == "node_" + node && p->member && p->delta == 0 &&
                    std::find(ports.begin(), ports.end(), *p->member) != ports.end() && placed_at(*p->member) == placed.end()) {
                    if (engine_since_store) {
                        placed.emplace_back(*p->member, i.rva);
                        engine_since_store = false;
                        first_call_stored = first_call_stored || placed.size() == 1;
                    } else {
                        later_stores.emplace(*p->member, i.rva);
                    }
                }
            }
            if (i.mn == "cmp" && i.ops.size() == 2 && i.ops[0].type == Opnd::Mem && i.ops[0].size == 1 && i.ops[0].disp == kDelayInit &&
                i.ops[1].type == Opnd::Imm && i.ops[1].imm == 0) {
                if (!called_since_test) lone_tests.push_back(i.rva);
                called_since_test = false;
                continue;
            }
            if (i.mn != "call" || i.ops.empty()) continue;
            const Opnd& o = i.ops[0];
            if (o.type == Opnd::Imm) {
                const auto r = s.rev.find(static_cast<u32>(o.imm));
                if (r != s.rev.end() && r->second.starts_with(prefix)) {
                    const std::string port = r->second.substr(prefix.size());
                    if (placed_at(port) == placed.end()) placed.emplace_back(port, i.rva);
                    called_since_test = true;
                }
            } else if (o.type == Opnd::Mem && o.base == ZYDIS_REGISTER_RIP) {
                const auto pf = s.port_func.find(static_cast<u32>(static_cast<i64>(i.rva) + i.len + o.disp));
                const std::string name = pf != s.port_func.end() ? pf->second : std::string();
                const bool engine = name.ends_with("::function__") || (name.ends_with("_func") && name.find("::output_") != std::string::npos);
                if (engine && !first_engine_call) first_engine_call = i.rva;
                engine_since_store = engine_since_store || engine;
            }
        }
        std::vector<std::string> inlined;
        for (const std::string& p : ports)
            if (placed_at(p) == placed.end()) inlined.push_back(p);
        // an inlined accessor whose own body makes no engine call evaluates nothing an engine evaluation could
        // order against (6a0f689e's attachment and effectparams.1 beside its engine reads): it goes unlisted
        if (inlined.size() > 1 && !lift_kind_off("accessor_order_inert_inlined"))
            std::erase_if(inlined, [&](const std::string& p) { return !evaluates_engine(prefix + p); });
        if (inlined.size() > 1) {
            if (first_engine_call || placed.size() < 2 || lift_kind_off("accessor_order_inlined_no_engine")) continue;
        } else if (!inlined.empty()) {
            std::optional<u32> at = first_engine_call ? first_engine_call
                                    : lone_tests.size() == 1 ? std::optional<u32>(lone_tests[0])
                                                             : std::nullopt;
            // that call belongs to another accessor and this one makes none: its own store places it (f8085bf1's disable)
            const auto own_store = later_stores.find(inlined[0]);
            if (first_call_stored && own_store != later_stores.end() && !lift_kind_off("accessor_order_own_store") &&
                !evaluates_engine(prefix + inlined[0]))
                at = own_store->second;
            if (!at && placed.size() < 2) continue;
            if (at) placed.emplace_back(inlined[0], *at);
        }
        // fewer than two left once the inert ones are unlisted: nothing to order
        if (placed.size() < 2) continue;
        std::stable_sort(placed.begin(), placed.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
        std::vector<std::string>& out = order["node_" + node];
        for (const auto& [port, at] : placed) out.push_back(port);
    }
    return order;
}

bool is_reg(const Opnd& o, ZydisRegister r) { return o.type == Opnd::Reg && o.reg == r; }

bool is_rip_mem(const Opnd& o) { return o.type == Opnd::Mem && o.base == ZYDIS_REGISTER_RIP; }

std::optional<u32> rip_const(const Script& s, const Ins& i, const Opnd& o) {
    const std::vector<u8> b = s.read_rva(static_cast<u32>(static_cast<i64>(i.rva) + i.len + o.disp), 4);
    if (b.size() != 4) return std::nullopt;
    u32 v;
    std::memcpy(&v, b.data(), 4);
    return v;
}

// `<op>ss xmm, src`: the mnemonic and src, a rip constant's bits or (nullopt) an xmm register, which an inlined
// copy may hold in another register.
using ScalarOp = std::pair<std::string, std::optional<u32>>;

std::optional<ScalarOp> scalar_op(const Script& s, const Ins& i) {
    if (i.ops.size() != 2) return std::nullopt;
    const Opnd& o = i.ops[1];
    if (is_rip_mem(o)) {
        const std::optional<u32> bits = rip_const(s, i, o);
        if (!bits) return std::nullopt;
        return ScalarOp{i.mn, bits};
    }
    if (o.type == Opnd::Reg && o.reg >= ZYDIS_REGISTER_XMM0 && o.reg <= ZYDIS_REGISTER_XMM15) return ScalarOp{i.mn, std::nullopt};
    return std::nullopt;
}

// The scalar operation into xmm0 an accessor's every return follows, past the epilogue's stack pops and register restores.
std::optional<ScalarOp> accessor_tail(Script& s, const std::string& proc) {
    static constexpr std::string_view kOps[] = {"addss", "subss", "mulss", "divss", "minss", "maxss"};
    const auto sym = s.m.symbols().find(proc);
    const std::optional<u32> end = s.body_end(proc);
    if (sym == s.m.symbols().end() || !end || *end <= sym->second) return std::nullopt;
    const std::vector<Ins> code = decode(strip_pad(s.read_rva(sym->second, *end - sym->second)), sym->second);
    const auto epilogue = [](const Ins& i) {
        return i.mn == "pop" || (i.mn == "add" && !i.ops.empty() && is_reg(i.ops[0], ZYDIS_REGISTER_RSP)) ||
               ((i.mn == "movaps" || i.mn == "movups" || i.mn == "movdqa") && !i.ops.empty() && i.ops[0].type == Opnd::Reg &&
                i.ops[0].reg != ZYDIS_REGISTER_XMM0);
    };
    std::set<std::optional<ScalarOp>> tails;
    for (std::size_t k = 0; k < code.size(); ++k) {
        if (code[k].mn != "ret") continue;
        std::size_t j = k;
        while (j > 0 && epilogue(code[j - 1])) --j;
        if (j == 0) return std::nullopt;
        const Ins& t = code[j - 1];
        if (std::find(std::begin(kOps), std::end(kOps), t.mn) == std::end(kOps) || t.ops.size() != 2 ||
            !is_reg(t.ops[0], ZYDIS_REGISTER_XMM0))
            return std::nullopt;
        tails.insert(scalar_op(s, t));
    }
    if (tails.size() != 1 || !*tails.begin()) return std::nullopt;
    return *tails.begin();
}

// expression_<id>_<port> -> the multiplies execute_node_<id> applies to the float its inlined accessor computes
// before it stores it into the node's member: a multiply by K between the accessor's last operation and
// the store. Stock applies 1e6/30 so to 5054e8b7's Play Animation start times, authored in frames and
// stored in microseconds; its literal start times are stored converted. The inlined copy is placed by its last
// operation, the one every return of the out-of-line accessor follows (a constant compared by value: each copy has
// its own). A member stored both scaled and unscaled, or by two scales, `differs`.
struct StoreScale {
    u32  bits{};
    int  count{};
    bool differs{};
};

std::map<std::string, StoreScale> store_scales(Script& s) {
    std::map<std::string, std::vector<std::string>> ports_of;   // node id -> accessor ports
    for (const auto& [nm, rva] : s.m.symbols()) {
        if (!nm.starts_with("expression_")) continue;
        const std::size_t k = nm.find('_', 11);
        if (k != std::string::npos) ports_of[nm.substr(11, k - 11)].push_back(nm.substr(k + 1));
    }
    std::map<std::string, std::set<std::pair<u32, int>>> seen;   // {0, 0}: stored unscaled
    for (const auto& [node, ports] : ports_of) {
        std::map<std::string, ScalarOp> tails;
        for (const std::string& p : ports)
            if (std::optional<ScalarOp> t = accessor_tail(s, "expression_" + node + "_" + p)) tails.emplace(p, std::move(*t));
        if (tails.empty()) continue;
        std::string proc = "execute_node_" + node;
        if (!s.m.symbols().contains(proc)) proc = "execute_timeline_" + node + "_node";
        const auto sym = s.m.symbols().find(proc);
        const std::optional<u32> end = s.body_end(proc);
        if (sym == s.m.symbols().end() || !end) continue;
        const BodyFrames::Analysis frame = s.frames.analyse(proc);
        if (!frame.err.empty()) continue;
        const std::vector<Ins> code =
            decode(strip_pad(s.read_rva(sym->second, *end > sym->second ? *end - sym->second : 0)), sym->second);
        i64 rsp = 0;   // from the entry rsp
        std::optional<i64> rbp;
        for (std::size_t k = 0; k < code.size(); ++k) {
            const Ins& i = code[k];
            const bool two = i.ops.size() == 2;
            if (i.mn == "push") {
                rsp -= 8;
            } else if (i.mn == "sub" && two && is_reg(i.ops[0], ZYDIS_REGISTER_RSP) && i.ops[1].type == Opnd::Imm) {
                rsp -= i.ops[1].imm;
            } else if (i.mn == "lea" && two && is_reg(i.ops[0], ZYDIS_REGISTER_RBP) && i.ops[1].base == ZYDIS_REGISTER_RSP &&
                       i.ops[1].index == ZYDIS_REGISTER_NONE) {
                rbp = rsp + i.ops[1].disp;
            }
            if (i.mn != "movss" || !two || i.ops[0].type != Opnd::Mem || i.ops[1].type != Opnd::Reg || i.ops[0].index != ZYDIS_REGISTER_NONE)
                continue;
            std::optional<i64> off;
            if (i.ops[0].base == ZYDIS_REGISTER_RSP) off = frame.frame_top + rsp + i.ops[0].disp;
            else if (i.ops[0].base == ZYDIS_REGISTER_RBP && rbp) off = frame.frame_top + *rbp + i.ops[0].disp;
            const std::optional<BodyFrames::Place> p = off ? s.frames.place(*off, i.rva) : std::nullopt;
            if (!p || p->node != "node_" + node || !p->member || p->delta != 0) continue;
            const auto tail = tails.find(*p->member);
            if (tail == tails.end()) continue;
            const ZydisRegister value = i.ops[1].reg;
            u32 bits = 0;
            int n = 0;
            std::size_t j = k;
            for (; j > 0; --j) {
                const Ins& m = code[j - 1];
                if (m.mn != "mulss" || m.ops.size() != 2 || !is_reg(m.ops[0], value) || !is_rip_mem(m.ops[1])) break;
                const std::optional<u32> kbits = rip_const(s, m, m.ops[1]);
                if (!kbits || (n > 0 && *kbits != bits)) break;
                bits = *kbits;
                ++n;
            }
            if (j == 0 || code[j - 1].ops.size() != 2 || !is_reg(code[j - 1].ops[0], value) || scalar_op(s, code[j - 1]) != tail->second)
                continue;
            seen["expression_" + node + "_" + *p->member].insert(n ? std::pair{bits, n} : std::pair{0u, 0});
        }
    }
    std::map<std::string, StoreScale> out;
    for (const auto& [proc, scales] : seen) {
        if (scales.size() == 1 && scales.begin()->second == 0) continue;
        out[proc] = scales.size() == 1 ? StoreScale{scales.begin()->first, scales.begin()->second, false} : StoreScale{0, 0, true};
    }
    return out;
}

bool is_component_read(const Node& n) {
    return n.k == K::Leaf && n.s.starts_with("var ") && n.s.find('.') != std::string::npos;
}

// every lane is the lane of the same name of one variable
static bool copies_one_variable(const Values& values, const Result& r) {
    const std::string& first = values[r.lanes.front()].s;
    const std::string variable = first.substr(0, first.find('.') + 1);
    for (std::size_t k = 0; k < r.lanes.size(); ++k)
        if (values[r.lanes[k]].s != variable + r.names[k]) return false;
    return true;
}

// `port <node> <member>.x`: one lane of an engine node's vector output
bool is_port_lane_read(const Node& n) {
    const std::size_t dot = n.s.rfind('.');
    return n.k == K::Leaf && n.s.starts_with("port ") && dot != std::string::npos && dot + 2 == n.s.size() &&
           std::string_view("xyzw").find(n.s.back()) != std::string_view::npos;
}

// Whether any bytes of the image could reach `rva`: a rel8 or rel32 branch, a rip-relative operand followed by up
// to 4 immediate bytes, or an absolute pointer. A chance match only keeps a root, so the scan errs that way.
bool image_references(const ScriptModule& m, u32 rva) {
    const std::span<const u8> dll = m.dll();
    if (dll.size() < 0x40) return true;
    u32 pe = 0;
    std::memcpy(&pe, dll.data() + 0x3C, 4);
    if (u64{pe} + 56 > dll.size()) return true;
    u16 magic = 0;
    std::memcpy(&magic, dll.data() + pe + 24, 2);
    if (magic != 0x20B) return true;
    u64 image_base = 0;
    std::memcpy(&image_base, dll.data() + pe + 48, 8);   // PE32+: signature 4, file header 20, ImageBase at +24
    const u64 absolute = image_base + rva;
    for (const PeSection& sec : m.sections()) {
        if (sec.raw_pointer >= dll.size()) continue;
        const std::size_t size = std::min<std::size_t>(sec.raw_size, dll.size() - sec.raw_pointer);
        const u8* p = dll.data() + sec.raw_pointer;
        for (std::size_t o = 0; o < size; ++o) {
            const i64 at = i64{sec.virtual_address} + static_cast<i64>(o);
            if (o + 2 <= size && (p[o] == 0xEB || (p[o] & 0xF0) == 0x70) && at + 2 + static_cast<signed char>(p[o + 1]) == rva)
                return true;
            if (o + 4 <= size) {
                i32 rel = 0;
                std::memcpy(&rel, p + o, 4);
                for (const i64 imm : {0, 1, 2, 4})
                    if (at + 4 + imm + rel == rva) return true;
            }
            if (o + 8 <= size) {
                u64 q = 0;
                std::memcpy(&q, p + o, 8);
                if (q == absolute) return true;
            }
        }
    }
    return false;
}

// A node body may copy an actor parameter of the enclosing function into its node's own actor input, word by word,
// with no accessor kept for it: the input is that parameter.
void add_inlined_actor_params(Script& s, std::map<std::string, std::map<std::string, std::string>>& inputs) {
    constexpr std::string_view kProc = "execute_node_";
    std::optional<i64> params_at;
    for (const auto& [off, mi] : s.frames.struct_map("EXECUTION_THREAD")) {
        if (mi.name == "functioncalldata") params_at = off;
    }
    if (!params_at) return;
    const auto actor_input = [&](const std::string& cls, const std::string& member) {
        const auto& members = s.frames.struct_map(cls);
        return std::any_of(members.begin(), members.end(), [&](const auto& m) {
            return m.second.name == member && m.second.size == 24 && lower(m.second.tname) == "actor_var_t";
        });
    };
    struct Held {
        enum Kind : u8 { Thread, Params, Word } kind = Thread;
        i64 at = 0;   // Word: its offset in the parameter block
    };
    for (const auto& [proc, rva] : s.m.symbols()) {
        const std::optional<u32> end = proc.starts_with(kProc) ? s.body_end(proc) : std::nullopt;
        if (!end || *end <= rva) continue;
        const BodyFrames::Analysis frame = s.frames.analyse(proc);
        if (!frame.err.empty()) continue;
        const std::string node = proc.substr(kProc.size());
        std::map<ZydisRegister, Held> regs{{ZYDIS_REGISTER_RCX, {Held::Thread, 0}}};
        std::map<std::string, std::map<i64, i64>> words;   // actor input -> its word's offset -> the parameter word stored there
        i64 rsp = 0;   // from the entry rsp
        std::optional<i64> rbp;
        for (const Ins& i : decode(strip_pad(s.read_rva(rva, *end - rva)), rva)) {
            const bool two = i.ops.size() == 2;
            const bool moves = i.mn == "mov" && two;
            if (i.mn == "push") {
                rsp -= 8;
            } else if (i.mn == "sub" && two && is_reg(i.ops[0], ZYDIS_REGISTER_RSP) && i.ops[1].type == Opnd::Imm) {
                rsp -= i.ops[1].imm;
            } else if (i.mn == "lea" && two && is_reg(i.ops[0], ZYDIS_REGISTER_RBP) && i.ops[1].base == ZYDIS_REGISTER_RSP &&
                       i.ops[1].index == ZYDIS_REGISTER_NONE) {
                rbp = rsp + i.ops[1].disp;
            } else if (moves && is_reg(i.ops[0], ZYDIS_REGISTER_RBP) && is_reg(i.ops[1], ZYDIS_REGISTER_RSP)) {
                rbp = rsp;
            }
            if (moves && i.ops[0].type == Opnd::Mem && i.ops[0].index == ZYDIS_REGISTER_NONE) {
                std::optional<i64> off;
                if (i.ops[0].base == ZYDIS_REGISTER_RSP) off = frame.frame_top + rsp + i.ops[0].disp;
                else if (i.ops[0].base == ZYDIS_REGISTER_RBP && rbp) off = frame.frame_top + *rbp + i.ops[0].disp;
                const std::optional<BodyFrames::Place> p = off ? s.frames.place(*off, i.rva) : std::nullopt;
                if (!p || p->node != "node_" + node || !p->member || !actor_input(p->cls, *p->member)) continue;
                const auto held = i.ops[1].type == Opnd::Reg && i.ops[1].size == 8 ? regs.find(i.ops[1].reg) : regs.end();
                if (held != regs.end() && held->second.kind == Held::Word) words[*p->member][p->delta] = held->second.at;
                else if (const auto at = words.find(*p->member); at != words.end()) at->second.erase(p->delta);
                continue;
            }
            std::optional<Held> loaded;
            if (moves && i.ops[0].type == Opnd::Reg && i.ops[0].size == 8) {
                const Opnd& from = i.ops[1];
                const bool plain = from.type == Opnd::Mem && from.index == ZYDIS_REGISTER_NONE;
                const auto held = regs.find(from.type == Opnd::Reg ? from.reg : plain ? from.base : ZYDIS_REGISTER_NONE);
                if (held != regs.end()) {
                    const Held& h = held->second;
                    if (from.type == Opnd::Reg) loaded = h;
                    else if (h.kind == Held::Thread && from.disp == *params_at) loaded = Held{Held::Params, 0};
                    else if (h.kind == Held::Params) loaded = Held{Held::Word, from.disp};
                }
            }
            if (i.mn == "call") {
                for (const ZydisRegister r : {ZYDIS_REGISTER_RAX, ZYDIS_REGISTER_RCX, ZYDIS_REGISTER_RDX, ZYDIS_REGISTER_R8, ZYDIS_REGISTER_R9,
                                              ZYDIS_REGISTER_R10, ZYDIS_REGISTER_R11})
                    regs.erase(r);
            }
            std::erase_if(regs, [&](const auto& r) { return (i.written >> gpr_slot(r.first)) & 1u; });
            if (loaded) regs[i.ops[0].reg] = *loaded;
        }
        for (const auto& [member, stored] : words) {
            const auto first = stored.find(0);
            if (first == stored.end() || stored != std::map<i64, i64>{{0, first->second}, {8, first->second + 8}, {16, first->second + 16}}) continue;
            if (s.m.symbols().contains("expression_" + node + "_" + member)) continue;
            inputs[proc].emplace("node_" + node + "|" + member, "a;fparam a " + std::to_string(first->second));
        }
    }
}

// A vector accessor whose lanes codegen emits one by one runs them where the node's order places the whole
// vector; the node's only accessor puts them in an order of their own.
void order_vector_lanes(const std::vector<std::string>& procs, const std::map<std::string, std::vector<std::string>>& lane_orders,
                        std::map<std::string, std::vector<std::string>>& order) {
    std::map<std::string, std::size_t> accessors;   // node id -> its accessor count
    for (const std::string& proc : procs) {
        const std::size_t k = proc.find('_', 11);
        if (k != std::string::npos) ++accessors[proc.substr(11, k - 11)];
    }
    for (const auto& [proc, lanes] : lane_orders) {
        const std::size_t k = proc.find('_', 11);
        if (k == std::string::npos) continue;
        const std::string node = proc.substr(11, k - 11), port = proc.substr(k + 1);
        std::vector<std::string> ports;
        for (const std::string& lane : lanes) ports.push_back(port + "_" + lane);
        const auto it = order.find("node_" + node);
        if (it == order.end()) {
            if (accessors[node] == 1 && ports.size() >= 2) order.emplace("node_" + node, std::move(ports));
            continue;
        }
        const auto at = std::find(it->second.begin(), it->second.end(), port);
        if (at == it->second.end()) continue;
        const auto next = it->second.erase(at);
        it->second.insert(next, ports.begin(), ports.end());
    }
}

}  // namespace

// Each walk that finds an unguarded one-arm divide adds its guard; a body with more than kMaxGuardWalks is refused.
static Result run_guarding_divides(std::optional<BodyLifter>& walk, Script& s, Values& values, const std::string& proc,
                                   const DstType& t, bool lane0_merge, bool joined) {
    constexpr int kMaxGuardWalks = 8;
    std::set<DivideGuard> guards;
    for (int n = 0;; ++n) {
        walk.emplace(s, values);
        walk->guards = guards;
        walk->lane0_merge = lane0_merge;
        walk->joined = joined;
        try {
            return walk->run(proc, t);
        } catch (const GuardDivides& g) {
            if (n + 1 == kMaxGuardWalks) throw Unlifted{"a logging real divide runs on one arm of a branch"};
            guards.insert(g.add.begin(), g.add.end());
        }
    }
}

// A body whose forks pass the path cap (93a890c1's chain of float selects, each arm a float constant or
// an `xorps` zero) walks again with those arms merged at lane 0. Bodies within the cap keep their forks.
static Result run_within_path_cap(std::optional<BodyLifter>& walk, Script& s, Values& values, const std::string& proc,
                                  const DstType& t) {
    try {
        return run_guarding_divides(walk, s, values, proc, t, false, false);
    } catch (const Unlifted& u) {
        if (u.why != kPathCap || lift_kind_off("op_xmm_lane0_merge")) throw;
    }
    return run_guarding_divides(walk, s, values, proc, t, true, false);
}

// A body the walk above refuses is read again with every branch joined where its arms meet, and with the module's own
// routines run in place. Bodies the first reading lifts keep it, so their values stay as they are.
static Result run_reading(std::optional<BodyLifter>& walk, Script& s, Values& values, const std::string& proc, const DstType& t) {
    try {
        return run_within_path_cap(walk, s, values, proc, t);
    } catch (const Unlifted&) {
        if (lift_kind_off("op_joined_reading")) throw;
    } catch (const LifterError&) {
        if (lift_kind_off("op_joined_reading")) throw;
    }
    return run_guarding_divides(walk, s, values, proc, t, true, true);
}

// execute_node_<id> when it computes Branch <id>'s condition itself: it loads both Branch pins and never calls or
// jumps to expression_<id>_condition.
static std::optional<std::string> inlined_branch_body(const Script& s, const std::string& accessor) {
    constexpr std::string_view prefix = "expression_", suffix = "_condition";
    if (!accessor.starts_with(prefix) || !accessor.ends_with(suffix)) return std::nullopt;
    const std::string body = "execute_node_" + accessor.substr(prefix.size(), accessor.size() - prefix.size() - suffix.size());
    const auto sym = s.m.symbols().find(body);
    if (sym == s.m.symbols().end()) return std::nullopt;
    const std::optional<u32> end = s.body_end(body);
    if (!end || *end <= sym->second) return std::nullopt;
    const u32 accessor_rva = s.m.symbols().at(accessor);
    bool loads_true = false, loads_false = false;
    for (const Ins& i : decode_unpadded(s.read_rva(sym->second, *end - sym->second), sym->second)) {
        if ((i.mn == "call" || i.mn == "jmp") && !i.ops.empty() && i.ops[0].type == Opnd::Imm &&
            static_cast<u32>(i.ops[0].imm) == accessor_rva)
            return std::nullopt;
        for (const Opnd& o : i.ops) {
            if (o.type != Opnd::Imm) continue;
            loads_true = loads_true || static_cast<u64>(o.imm) == kBranchPinTrue;
            loads_false = loads_false || static_cast<u64>(o.imm) == kBranchPinFalse;
        }
    }
    if (!loads_true || !loads_false) return std::nullopt;
    return body;
}

// /fp:fast lets MSVC order a float compare's NaN case differently in two copies of one condition; an integer or
// flag compare compiles exactly in both.
static bool has_float_compare(const std::string& dag) {
    for (const std::string_view op : {";fgt ", ";fge ", ";fue ", ";funo "})
        if (dag.find(op) != std::string::npos) return true;
    return false;
}

// The condition execute_node_<id> computes for itself, which is the one the game runs (e887de97's 5a63821b: the
// accessor's test is true on NaN, the body's false); nullopt where the body does not lift.
static std::optional<std::string> inlined_branch_condition(Script& s, Values& values, const std::string& body) {
    try {
        std::optional<BodyLifter> walk;
        const Result r = run_within_path_cap(walk, s, values, body, DstType{'q'});
        const Id c = r.vec || r.range ? kNone : walk->branch_condition(r.value);
        if (c == kNone) return std::nullopt;
        walk->check_value(c);
        return walk->serialise(c, {}, &r.trail);
    } catch (const Unlifted&) {
    } catch (const LifterError&) {
    }
    return std::nullopt;
}

OperatorLift lift_operators(const ScriptModule& m, const ExpressionInputs& expression_inputs) {
    Script s(m);
    s.expression_inputs = &expression_inputs;
    Values values;
    const std::unordered_map<std::string, std::string> classes = port_types(s);
    OperatorLift out;
    std::vector<std::string> procs;
    for (const auto& [nm, rva] : m.symbols())
        if (nm.starts_with("expression_")) procs.push_back(nm);
    std::sort(procs.begin(), procs.end());
    std::map<std::string, std::vector<std::string>> lane_orders;   // vector accessor -> its lanes' accessor ports, in pull order
    const std::map<std::string, StoreScale> scales = lift_kind_off("op_store_scale") ? std::map<std::string, StoreScale>{} : store_scales(s);
    for (const std::string& proc : procs) {
        DstType t = dst_type(s, classes, proc);
        if (!t.known()) t = input_type(s, proc);
        std::optional<BodyLifter> walk;
        try {
            const Result r = run_reading(walk, s, values, proc, t);
            BodyLifter& lifter = *walk;
            // recorded only from a body walked to its end: a path cut short could have set the input otherwise
            for (const auto& [key, text] : lifter.inputs) {
                if (!text) out.unlifted[proc + "|" + key] = "engine input set differently on two paths";
                else out.inputs[proc][key] = *text;
            }
            out.single_lane_inputs.insert(lifter.single_lane_inputs.begin(), lifter.single_lane_inputs.end());
            for (const auto& [key, v] : lifter.log_arguments) {
                try {
                    lifter.check_value(v);
                    out.log_arguments[proc][key] = lifter.serialise(v);
                } catch (const Unlifted&) {   // the stock lift refuses a line that needs it
                }
            }
            if (!lift_kind_off("op_inlined_input_order")) out.input_orders[proc] = lifter.input_orders();
            if (lifter.inlined_float_arg) out.float_args[proc] = *lifter.inlined_float_arg;
            // a select of two equal arms folds to that arm, but stock still evaluates the engine nodes its
            // condition reads; a constant root would drop those evaluations
            const auto constant = [&](Id v) {
                const Node& x = values[v];
                return x.k == K::Const || (x.k == K::Leaf && (x.s.starts_with("f ") || x.s.starts_with("s ")));
            };
            const bool pulls_engine = std::any_of(lifter.pulls.begin(), lifter.pulls.end(), [&](Id p) {
                return values[p].k == K::Leaf && values[p].s.starts_with("port ");
            });
            if (pulls_engine && !lift_kind_off("op_constant_result_pulls") &&
                (r.vec ? std::all_of(r.lanes.begin(), r.lanes.end(), constant) : constant(r.value)))
                throw Unlifted{"a constant result of a body that evaluates engine nodes"};
            std::vector<Id> discarded;   // engine outputs stock pulls and drops, kept as `then` evaluations
            if (!lift_kind_off("op_unread_engine_node")) {
                BodyLifter::UnreadEngineNodes unread = lifter.unread_engine_nodes(r);
                if (unread.unpulled || (!unread.pulled.empty() && (r.vec || lift_kind_off("op_discarded_engine_read")))) {
                    const std::string& leaf = unread.unpulled ? *unread.unpulled : values[unread.pulled.front()].s;
                    const std::string node = unread.unpulled ? leaf : leaf.substr(5, leaf.find(' ', 5) - 5);
                    throw Unlifted{"the body evaluates engine node " + node + ", whose outputs its value does not read"};
                }
                discarded = std::move(unread.pulled);
            }
            if (r.vec) {   // a vector has no edge form, so even a lane-by-lane copy is lifted
                if (lifter.reads_unknown_lane(r)) {
                    // the argument returned untouched by a body no code reaches: stock stored the literal in its place
                    if (lifter.returns_vector_argument(r, t) && lifter.pulls.empty() && lifter.inputs.empty() &&
                        !image_references(m, m.symbols().at(proc))) {
                        out.uncalled_argument_returns.insert(proc);
                        throw Unlifted{"not an operator (a plain copy)"};
                    }
                    throw Unlifted{"vector component is not a lifted value"};
                }
                for (const Id c : r.lanes) lifter.check_value(c);
                // ... except one variable copied whole, which the data-edge lift reads: it cannot tell lanes taken from
                // two variables, or in another order, from that
                const bool reads_components =
                    std::all_of(r.lanes.begin(), r.lanes.end(), [&](Id c) { return is_component_read(values[c]); });
                if (reads_components && (copies_one_variable(values, r) || lift_kind_off("op_vector_mixed_variables")))
                    throw Unlifted{"not an operator (a plain copy)"};
                std::optional<std::vector<std::string>> order = lifter.lane_pull_order(r);
                if (detail::g_mutant_vdiv_no_order) order.reset();
                if (!order && !lift_kind_off("op_vector_realdiv_lanes") && lifter.lanes_log_apart(r))
                    throw Unlifted{"the two divisions of this vector are logged in an order the editor cannot rebuild"};
                std::map<std::string, std::string>& lanes = out.vector_ops[proc];
                std::unordered_set<Id> settling;   // lanes with a pull order get an accessor each: listed in the first too, a node would run twice
                if (!order && values[r.lanes[0]].k == K::Op && !lift_kind_off("op_vector_node_order"))
                    settling = lifter.leaves_that_settle_order(r.lanes);
                for (std::size_t k = 0; k < r.lanes.size(); ++k)
                    lanes[r.names[k]] = lifter.serialise(r.lanes[k], k == 0 ? settling : std::unordered_set<Id>{});
                if (order && !order->empty()) {
                    if (detail::g_mutant_vdiv_swap_lanes && lifter.lanes_log_apart(r, true)) std::reverse(order->begin(), order->end());
                    lane_orders.emplace(proc, std::move(*order));
                }
                continue;
            }
            lifter.check_value(r.value);
            Id value = r.value;
            if (const auto scale = scales.find(proc); scale != scales.end()) {
                if (scale->second.differs) throw Unlifted{"the node body scales its stores of the value differently"};
                if (values[value].t != T::F) throw Unlifted{"the node body scales a value that is not a float"};
                if (values[value].k != K::Op) throw Unlifted{"the node body scales a plain copy"};
                const Id k = values.make(Node{K::Leaf, T::F, "f " + hex_text(scale->second.bits, 8)});
                for (int c = 0; c < scale->second.count; ++c) value = values.make(Node{K::Op, T::F, "fmul", 0, 0, {value, k}});
            }
            // a copy that also evaluates a node it drops is no plain copy: the data-edge lift's edge would drop it
            for (auto p = discarded.rbegin(); p != discarded.rend(); ++p)
                value = values.make(Node{K::Op, values[value].t, "then", 0, 0, {*p, value}});
            const Node& n = values[value];
            Id copied = kNone;
            if (n.k == K::Op && n.s == "b2i" && values[n.args[0]].k == K::Leaf) copied = n.args[0];
            else if (n.k != K::Op) copied = value;
            // a parameter read, a thread field or a constant (a text constant too) has no edge form, so even a plain
            // copy of one is lifted as a root; so is a text output copied whole, which the data-edge lift sees only as
            // a byte loop, and one lane of an engine vector, whose edge carries the whole vector
            const Node& c = values[copied == kNone ? value : copied];
            const bool edgeless = copied != kNone && ((c.k == K::Leaf && (c.s.starts_with("fparam ") || c.s.starts_with("f ") ||
                                                                          c.s.starts_with("thread ") ||
                                                                          (c.s.starts_with("s ") && !lift_kind_off("op_text_constant_copy")) ||
                                                                          (c.t == T::S && c.s.starts_with("port ")) ||
                                                                          (is_port_lane_read(c) && !lift_kind_off("op_port_lane_copy")))) ||
                                                      (c.k == K::Const && (c.t != T::B || !lift_kind_off("op_const_flag"))));
            if (copied != kNone && !edgeless) {
                // the data-edge lift sees a whole text-variable copy only as a byte loop; the stock lift reads it here
                if (c.k == K::Leaf && c.t == T::S && c.s.starts_with("var ") && c.s.find('.') == std::string::npos)
                    out.text_copies[proc] = c.s.substr(4);
                // the data-edge lift names most whole copies of an engine output as an edge; the stock lift roots
                // the ones it cannot name from this reading
                const bool whole_port = copied == value && c.k == K::Leaf && c.s.starts_with("port ") && !is_port_lane_read(c);
                if (!lift_kind_off("op_port_copy_root") && (whole_port || (detail::g_mutant_port_copy_claims_any_leaf && c.k == K::Leaf)))
                    out.port_copies[proc] = lifter.serialise(value);
                if (whole_port && lifter.inputs_hold_divides()) out.divide_accounted_copies.insert(proc);
                // returning the argument alone, which a caller loads with the input's literal: where no code can reach
                // the body, stock inlined it and stored that literal in its place
                if (copied == value && c.k == K::Leaf && (c.s == "farg 1" || c.s == "qarg 1") && lifter.pulls.empty() &&
                    lifter.inputs.empty() && !lift_kind_off("uncalled_argument_return") && !image_references(m, m.symbols().at(proc)))
                    out.uncalled_argument_returns.insert(proc);
                throw Unlifted{"not an operator (a plain copy)"};
            }
            out.ops[proc] = lifter.serialise(value, {}, &r.trail);
            if (has_float_compare(out.ops[proc])) {
                const std::optional<std::string> body = inlined_branch_body(s, proc);
                std::optional<std::string> condition;
                if (body && !lift_kind_off("op_inlined_branch_condition")) condition = inlined_branch_condition(s, values, *body);
                if (condition) out.ops[proc] = std::move(*condition);
            }
        } catch (const Unlifted& e) {
            out.unlifted[proc] = e.why;
        } catch (const LifterError& e) {   // a lifter gap is counted, never guessed around
            out.unlifted[proc] = "lifter error: " + e.why;
        }
    }
    if (!lift_kind_off("op_inlined_actor_param")) add_inlined_actor_params(s, out.inputs);
    out.order = accessor_order(s);
    if (!lift_kind_off("op_vector_lane_order")) order_vector_lanes(procs, lane_orders, out.order);
    out.helper_calls = std::move(s.helper_calls);
    out.helper_memo_hits = s.memo_hits;
    out.unpooled_rip_texts = static_cast<int>(s.unpooled_rip_texts.size());
    return out;
}

std::string helper_output_ledger_refusal(const std::string& output, const HelperTable& table, const HelperLedger& ledger) {
    std::vector<std::string> parts;
    for (std::size_t from = 0;;) {
        const std::size_t bar = output.find('|', from);
        parts.push_back(output.substr(from, bar - from));
        if (bar == std::string::npos) break;
        from = bar + 1;
    }
    if (parts.size() < 4) return "the output names no helper class";
    const auto verdict_text = [](HelperVerdictKind k) { return k == HelperVerdictKind::Pass ? "Pass" : k == HelperVerdictKind::Fail ? "Fail" : "NotRun"; };
    for (std::size_t k = 1; k + 2 < parts.size(); ++k) {
        const std::string& cls = parts[k];
        const HelperClass* row = table.find(cls, HelperKind::Row);
        if (!row) row = table.find(cls, HelperKind::Routine);
        if (!row) return "no helper table row describes " + cls + ", so no execution check covers it";
        const HelperVerdict* v = ledger.find(cls, row->kind, row->key);
        if (!v) return "the helper ledger has no verdict for " + cls + "'s current row";
        if (detail::g_mutant_helper_ledger_any_verdict) continue;
        if (v->exec != HelperVerdictKind::Pass || v->structure != HelperVerdictKind::Pass)
            return "the helper ledger's verdict for " + cls + " is exec " + verdict_text(v->exec) + ", structure " + verdict_text(v->structure);
    }
    return {};
}

std::vector<HelperExecuteLift> lift_helper_executes(const ScriptModule& m) {
    Script s(m);
    Values values;
    std::set<std::string> classes;
    for (const auto& [rva, at] : s.executes)
        for (const std::string& cls : at)
            if (!s.engine_evaluations.contains(cls)) classes.insert(cls);   // a helper is no engine node
    std::vector<HelperExecuteLift> out;
    for (const std::string& cls : classes) {
        HelperExecuteLift h{cls, struct_size_of(s, cls)};
        BodyLifter lifter(s, values);
        try {
            for (const auto& [rel, slot] : lifter.run_execute_standalone(cls).stores) h.writes.emplace_back(rel, lifter.member_at(cls, rel));
        } catch (const Unlifted& e) {
            h.why = e.why;
        } catch (const LifterError& e) {
            h.why = "lifter error: " + e.why;
        }
        if (const auto home = s.home_stores.find(cls); home != s.home_stores.end()) h.home = home->second;
        out.push_back(std::move(h));
    }
    return out;
}

namespace {

std::optional<std::span<const u8>> image_bytes(const ScriptModule& m, u32 rva, u32 len) {
    for (const PeSection& sec : m.sections()) {
        if (rva < sec.virtual_address || rva + len > sec.virtual_address + (std::min)(sec.virtual_size, sec.raw_size)) continue;
        const std::size_t at = sec.raw_pointer + (rva - sec.virtual_address);
        if (at + len > m.dll().size()) return std::nullopt;
        return m.dll().subspan(at, len);
    }
    return std::nullopt;
}

// A RIP-relative load is read from the module; a synthetic body (m null) has none to read.
void harvest_constants(std::span<const u8> code, u32 rva, const ScriptModule* m, std::set<u64>& out) {
    if (detail::g_mutant_harvest_nothing) return;
    for (const Ins& i : decode(code, rva)) {
        const bool branch = i.mn.starts_with('j') || i.mn == "call";
        for (const Opnd& o : i.ops) {
            if (o.type == Opnd::Imm && !branch) {
                out.insert(static_cast<u64>(o.imm));
                out.insert(static_cast<u64>(o.imm) & 0xFFFFFFFFull);
            } else if (m && o.type == Opnd::Mem && o.base == ZYDIS_REGISTER_RIP && (o.size == 4 || o.size == 8)) {
                const u32 target = static_cast<u32>(static_cast<i64>(i.rva) + i.len + o.disp);
                if (const auto b = image_bytes(*m, target, o.size)) {
                    u64 v = 0;
                    std::memcpy(&v, b->data(), o.size);
                    out.insert(v);
                }
            }
        }
    }
}

void harvest_body_constants(const ScriptModule& m, const std::string& proc, std::set<u64>& out) {
    const auto at = m.symbols().find(proc);
    const auto len = m.proc_lengths().find(proc);
    if (at == m.symbols().end() || len == m.proc_lengths().end()) return;
    if (const auto code = image_bytes(m, at->second, len->second)) harvest_constants(*code, at->second, &m, out);
}

T type_of_letter(char c) {
    switch (c) {
    case 'f': return T::F;
    case 'i': return T::I;
    case 'b': return T::B;
    case 'q': return T::Q;
    case 's': return T::S;
    default: return T::A;
    }
}

std::vector<std::string> split_words(std::string_view s) {
    std::vector<std::string> out;
    for (std::size_t from = 0; from < s.size();) {
        const std::size_t sp = (std::min)(s.find(' ', from), s.size());
        if (sp > from) out.emplace_back(s.substr(from, sp - from));
        from = sp + 1;
    }
    return out;
}

// The row's steps as values, input n the leaf `m <member>` (or its domain literal), in the lifter's own spelling.
std::vector<Id> row_values(Values& V, const HelperClass& row, std::vector<Id>& inputs, std::string& why) {
    std::map<std::string, std::string> domain;
    for (const std::string& d : split_words(row.domain)) {
        if (const std::size_t eq = d.find('='); eq != std::string::npos) domain[d.substr(0, eq)] = d.substr(eq + 1);
    }
    for (const HelperPort& p : row.inputs) {
        const auto lit = domain.find(p.member);
        if (lit == domain.end()) {
            inputs.push_back(V.make(Node{K::Leaf, type_of_letter(p.type), "m " + p.member}));
        } else if (p.type == 'f') {
            const float f = std::strtof(lit->second.c_str(), nullptr);
            u32 bits = 0;
            std::memcpy(&bits, &f, 4);
            inputs.push_back(V.make(Node{K::Leaf, T::F, "f " + hex_text(bits, 8)}));
        } else {
            inputs.push_back(V.make(Node{K::Const, type_of_letter(p.type), {}, std::strtoull(lit->second.c_str(), nullptr, 0)}));
        }
    }
    std::vector<Id> steps;
    for (const std::string& step : row.steps) {
        const std::vector<std::string> tok = split_words(step);
        if (tok.empty()) return why = "an empty step", std::vector<Id>{};
        if (tok[0] == "f" && tok.size() == 2) {
            steps.push_back(V.make(Node{K::Leaf, T::F, "f " + tok[1]}));
            continue;
        }
        if ((tok[0] == "i" || tok[0] == "q") && tok.size() == 2) {
            steps.push_back(V.make(Node{K::Const, tok[0] == "i" ? T::I : T::Q, {}, std::strtoull(tok[1].c_str(), nullptr, 16)}));
            continue;
        }
        if (tok[0] == "s") {
            steps.push_back(V.make(Node{K::Leaf, T::S, step}));
            continue;
        }
        const std::string sig = operator_key_text(tok[0]);
        if (sig.size() < 3) return why = "the step '" + step + "' names no operation", std::vector<Id>{};
        std::vector<Id> args;
        for (std::size_t k = 1; k < tok.size(); ++k) {
            const bool step_ref = tok[k].starts_with('#');
            const std::size_t n = std::strtoull(tok[k].c_str() + (step_ref ? 1 : 0), nullptr, 10);
            const std::vector<Id>& from = step_ref ? steps : inputs;
            if (n >= from.size()) return why = "the step '" + step + "' reads past its operands", std::vector<Id>{};
            args.push_back(from[n]);
        }
        const char result = sig[sig.find('\t') + 1];
        const T t = result == '*' ? (args.size() > 1 ? V[args[1]].t : T::A) : type_of_letter(result);
        steps.push_back(V.make(Node{K::Op, t, tok[0], 0, 0, std::move(args)}));
    }
    return steps;
}

void collect_constants(const Values& V, Id root, std::set<Id>& seen, std::set<u64>& out) {
    if (root == kNone || !seen.insert(root).second) return;
    const Node& n = V[root];
    if (n.k == K::Const) out.insert(n.c);
    if (n.k == K::Leaf && n.s.starts_with("f ")) out.insert(std::strtoull(n.s.c_str() + 2, nullptr, 16));
    for (const Id a : n.args) collect_constants(V, a, seen, out);
}

// One spelling for the truth forms the lifter keeps as the body computed them: a bool member written as the low byte of a
// register, a flag compared with 0 read as ieq/ine of b2i, and a select on a negated condition. Each rewrite is an identity
// given the MSVC ABI's bool byte of 0 or 1 (only the k = 1 forms of ieq/ine of b2i lean on it),
// so two values meet here only when they are equal on every input. A body that stores a bool by branching to
// a stored flag of 0 or 1 lifts as a select between those bytes, which is the truth the select spells, and a constant
// truth in an arm of a select is its condition or the condition's negation, since the condition is known there.
class TruthSpelling {
public:
    explicit TruthSpelling(Values& V) : V(V) {}

    void fix(Id input, Id value) { done_[input] = value; }

    Id member(Id v, char member_type) {
        v = canon(v);
        if (member_type != 'b' || v == kNone) return v;
        const Node n = V[v];
        if (n.k == K::Lowb) return n.args[0];
        if (const Id truth = byte_truth(v); truth != kNone) return truth;
        if (n.k == K::Op && n.s == "b2i") return n.args[0];
        return v;
    }

    Id canon(Id v) {
        if (v == kNone) return v;
        if (const auto at = done_.find(v); at != done_.end()) return at->second;
        Node n = V[v];
        for (Id& a : n.args) a = canon(a);
        const Id out = rewrite(std::move(n));
        done_.emplace(v, out);
        return out;
    }

private:
    Id byte_truth(Id v) {
        const Node n = V[v];
        if ((n.k == K::Lowc || n.k == K::Const) && n.c <= 1) return V.make(Node{K::Const, T::B, {}, n.c});
        if (n.k != K::Op || n.s != "sel" || n.args.size() != 3) return kNone;
        const Id picked = byte_truth(n.args[1]);
        const Id other = picked == kNone ? kNone : byte_truth(n.args[2]);
        return other == kNone ? kNone : rewrite(Node{K::Op, T::B, "sel", 0, 0, {n.args[0], picked, other}});
    }

    Id rewrite(Node n) {
        if (n.k != K::Op) return V.make(std::move(n));
        if (n.s == "not" && n.args.size() == 1) return negate(n.args[0]);
        if ((n.s == "ieq" || n.s == "ine") && n.args.size() == 2) {
            for (int side = 0; side < 2; ++side) {
                const Node& x = V[n.args[side]];
                const Node& k = V[n.args[1 - side]];
                if (x.k == K::Op && x.s == "b2i" && k.k == K::Const && k.c <= 1) {
                    const Id truth = x.args[0];
                    return (n.s == "ieq") == (k.c == 1) ? truth : negate(truth);
                }
            }
        }
        // flerp is defined as (1 - blend) * start + blend * end; a product reads the same either way round
        if (n.s == "fadd" && n.args.size() == 2 && !lift_kind_off("helper_lerp_spelled_out")) {
            const Node& x = V[n.args[0]];
            const Node& y = V[n.args[1]];
            if (x.k == K::Op && x.s == "fmul" && y.k == K::Op && y.s == "fmul") {
                const Node& rest = V[x.args[0]];
                if (rest.k == K::Op && rest.s == "fsub" && V[rest.args[0]].k == K::Leaf && V[rest.args[0]].s == "f 3f800000" &&
                    (y.args[0] == rest.args[1] || y.args[1] == rest.args[1])) {
                    const Id blend = rest.args[1], end = y.args[y.args[0] == blend ? 1 : 0];
                    return V.make(Node{K::Op, T::F, "flerp", 0, 0, {x.args[1], end, blend}});
                }
            }
        }
        if (n.s == "sel" && n.args.size() == 3) {
            const Node& c = V[n.args[0]];
            if (c.k == K::Op && c.s == "not") n.args = {c.args[0], n.args[2], n.args[1]};
            if (V[n.args[0]].k == K::Const) return n.args[V[n.args[0]].c ? 1 : 2];
            if (n.args[1] == n.args[2]) return n.args[1];
            // a lerp per arm of its picked blend is one lerp by that blend
            const Node p = V[n.args[1]], q = V[n.args[2]];
            if (p.k == K::Op && p.s == "flerp" && q.k == K::Op && q.s == "flerp" && p.args[0] == q.args[0] && p.args[1] == q.args[1]) {
                const Id blend = V.make(Node{K::Op, T::F, "sel", 0, 0, {n.args[0], p.args[2], q.args[2]}});
                return V.make(Node{K::Op, T::F, "flerp", 0, 0, {p.args[0], p.args[1], blend}});
            }
            if (n.t == T::B) {
                for (std::size_t arm = 1; arm <= 2; ++arm) {
                    const Node& x = V[n.args[arm]];
                    if (x.k == K::Const && x.c <= 1) n.args[arm] = (x.c == 1) == (arm == 1) ? n.args[0] : negate(n.args[0]);
                }
                if (n.args[1] == n.args[2]) return n.args[1];
            }
        }
        return V.make(std::move(n));
    }

    Id negate(Id b) {
        const Node n = V[b];
        if (n.k == K::Op && n.s == "not") return n.args[0];
        if (n.k == K::Const) return V.make(Node{K::Const, T::B, {}, n.c ? 0u : 1u});
        return V.make(Node{K::Op, T::B, "not", 0, 0, {b}});
    }

    Values& V;
    std::unordered_map<Id, Id> done_;
};

}  // namespace

void harvest_code_constants(std::span<const u8> code, u32 rva, std::set<u64>& out) { harvest_constants(code, rva, nullptr, out); }

std::vector<u32> body_import_slots(const ScriptModule& m, const std::string& proc) {
    std::vector<u32> slots;
    const auto at = m.symbols().find(proc);
    const auto len = m.proc_lengths().find(proc);
    if (at == m.symbols().end() || len == m.proc_lengths().end()) return slots;
    const auto code = image_bytes(m, at->second, len->second);
    if (!code) return slots;
    const auto slot_of = [](const Ins& i) -> std::optional<u32> {
        if ((i.mn != "call" && i.mn != "jmp") || i.ops.empty()) return std::nullopt;
        const Opnd& o = i.ops[0];
        if (o.type != Opnd::Mem || o.base != ZYDIS_REGISTER_RIP || o.size != 8) return std::nullopt;
        return static_cast<u32>(static_cast<i64>(i.rva) + i.len + o.disp);
    };
    for (const Ins& i : decode(*code, at->second)) {
        if (const auto s = slot_of(i)) {
            slots.push_back(*s);
        } else if ((i.mn == "call" || i.mn.starts_with('j')) && !i.ops.empty() && i.ops[0].type == Opnd::Imm) {
            const u32 target = static_cast<u32>(i.ops[0].imm);
            if (target >= at->second && target < at->second + len->second) continue;
            if (const auto thunk = image_bytes(m, target, 6)) {
                const auto first = decode(*thunk, target);
                if (!first.empty()) {
                    if (const auto via = slot_of(first.front())) slots.push_back(*via);
                }
            }
        }
    }
    return slots;
}

HelperStructure check_helper_structure(const ScriptModule& m, const HelperClass& row) {
    HelperStructure out;
    harvest_body_constants(m, row.cls + "::Execute", out.constants);
    Script s(m);
    Values values;
    BodyLifter lifter(s, values);
    ExecuteRun run;
    try {
        run = lifter.run_execute_standalone(row.cls);
    } catch (const Unlifted& e) {
        out.why = e.why;
        return out;
    } catch (const LifterError& e) {
        out.why = "lifter error: " + e.why;
        return out;
    }
    std::map<std::string, Id> stored;
    std::map<std::string, std::vector<std::pair<i64, Slot>>> pieces;   // run.stores is in offset order
    std::set<Id> seen;
    for (const auto& [rel, slot] : run.stores) {
        const std::string member = lifter.member_at(row.cls, rel);
        out.writes.push_back(member);
        stored[member] = slot.v;
        pieces[member].emplace_back(rel, slot);
        collect_constants(values, slot.v, seen, out.constants);
    }
    // an actor member stored piece by piece holds the one actor all of its pieces are of
    const auto whole_actor = [&](const std::string& member) {
        const std::vector<std::pair<i64, Slot>>& ps = pieces[member];
        Id whole = kNone;
        i64 at = 0;
        for (const auto& [rel, slot] : ps) {
            if (slot.v == kNone) return kNone;
            const Node& n = values[slot.v];
            if (n.k != K::Achunk || n.off != at || rel - ps.front().first != at || static_cast<i64>(n.c) != slot.size ||
                (whole != kNone && n.args[0] != whole))
                return kNone;
            whole = n.args[0];
            at += slot.size;
        }
        return at == 24 ? whole : kNone;
    };
    std::vector<Id> inputs;
    const std::vector<Id> steps = row_values(values, row, inputs, out.why);
    if (!out.why.empty()) return out.verdict = HelperVerdictKind::Fail, out;
    out.verdict = HelperVerdictKind::Pass;
    TruthSpelling spelling(values);
    for (std::size_t n = 0; n < row.inputs.size() && n < inputs.size(); ++n) {   // a routine row describes its helper at those inputs alone
        if (values[inputs[n]].k == K::Const) spelling.fix(values.make(Node{K::Leaf, type_of_letter(row.inputs[n].type), "m " + row.inputs[n].member}), inputs[n]);
    }
    std::set<std::string> described;
    for (const HelperOutput& o : row.outputs) {
        described.insert(o.member);
        const bool step_ref = o.ref.starts_with('#');
        const std::size_t n = std::strtoull(o.ref.c_str() + (step_ref ? 1 : 0), nullptr, 10);
        const std::vector<Id>& from = step_ref ? steps : inputs;
        const auto have = stored.find(o.member);
        const Id want = n < from.size() ? spelling.member(from[n], o.type) : kNone;
        const Id stored_value = have == stored.end()                                  ? kNone
                                : o.type == 'a' && !lift_kind_off("op_actor_select") ? whole_actor(o.member)
                                                                                      : have->second;
        const Id got = stored_value != kNone ? spelling.member(stored_value, o.type) : kNone;
        if (want == kNone || got == kNone || want != got) {
            out.verdict = HelperVerdictKind::Fail;
            out.why = "member " + o.member;
            return out;
        }
    }
    for (const std::string& w : out.writes) {
        if (!described.contains(w)) {
            const auto fixed = std::ranges::find(row.inputs, w, &HelperPort::member);   // an input stored back as it came is no result
            if (fixed != row.inputs.end() && stored[w] != kNone &&
                spelling.member(stored[w], fixed->type) == values.make(Node{K::Leaf, type_of_letter(fixed->type), "m " + w}))
                continue;
            out.verdict = HelperVerdictKind::Fail;
            out.why = "member " + w + " (stored, not described)";
            return out;
        }
    }
    return out;
}

namespace detail {
std::optional<std::uint32_t> body_register_writes(std::span<const std::uint8_t> code, std::uint32_t rva, std::uint32_t end,
                                                  std::vector<std::uint32_t>& callees) {
    return scan_register_writes(decode(code, rva), rva, end, callees);
}

std::string probe_home_window_erase(const ScriptModule& m) {
    Script s(m);
    Values values;
    return BodyLifter(s, values).probe_home_erase();
}
}  // namespace detail

}  // namespace echo::script
