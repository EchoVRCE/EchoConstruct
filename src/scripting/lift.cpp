#include <echo/scripting/lift.hpp>

#include <algorithm>
#include <map>
#include <unordered_map>
#include <unordered_set>

namespace echo::script {
namespace {

Diagnostic block(std::string code, std::string subject, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.subject = std::move(subject);
    d.message = std::move(message);
    return d;
}

constexpr u64 kNoSuccessor = 0xFFFFFFFFFFFFFFFFull;   // next_node's -1
constexpr u32 kRcx = 1;
constexpr u32 kRdx = 2;
constexpr u32 kRax = 0;

// A path budget. The shipped corpus's worst case is 6,259 paths on mp_spectator, so this is three
// orders of magnitude of headroom -- and it is a REFUSAL, not a truncation: a lifter that silently
// stopped enumerating would report a short edge list as a complete one.
constexpr u32 kMaxPaths = 4'000'000;

enum class Op : u8 {
    Ret, Jmp, Je, Jne, Jg, Jle, MovImm, MovReg, CmpImm, CmpReg, TestReg, OrImm,
};

struct Insn {
    u32  addr{};
    u32  size{};
    Op   op{Op::Ret};
    u8   dst{};
    u8   src{};
    u64  imm{};
    u32  target{};        // branch destination, as a body offset
    bool wide{};          // 64-bit operand; false = 32-bit, which ZERO-EXTENDS
};

// ---------------------------------------------------------------------------
// decode
// ---------------------------------------------------------------------------
class Decoder {
public:
    Decoder(std::span<const u8> body) : b_(body) {}

    // Returns false and fills `why` for anything outside the measured whitelist.
    bool decode_all(std::vector<Insn>& out, std::string& why) {
        // .pdata and PROCSYM32 bounds include the int3 alignment tail; it is padding, not code.
        std::size_t n = b_.size();
        while (n > 0 && b_[n - 1] == 0xCC) --n;

        std::size_t p = 0;
        while (p < n) {
            Insn in{};
            in.addr = static_cast<u32>(p);
            if (!one(p, n, in, why)) return false;
            in.size = static_cast<u32>(p) - in.addr;
            out.push_back(in);
        }
        return true;
    }

private:
    static bool is_reg_reg(u8 modrm) { return (modrm >> 6) == 3; }

    bool at(std::size_t p, u8& v) const {
        if (p >= b_.size()) return false;
        v = b_[p];
        return true;
    }

    bool imm8(std::size_t& p, u64& v) {
        i64 d;
        if (!disp8(p, d)) return false;
        v = static_cast<u64>(d);
        return true;
    }

    // ★ BRANCH DISPLACEMENTS ARE SIGNED, AND THE TARGET IS COMPUTED WITHOUT MIXING SIGNEDNESS.
    //
    //   This used to read `in.target = static_cast<u32>(p + d)` with `d` a sign-extended u64. MSVC
    //   19.38 at /O2 narrowed that add to 32 bits and DROPPED the 8-bit sign extension, putting
    //   every backward rel8 target exactly 256 bytes forward -- 563 of the 567 shipped scripts. At
    //   /Od it was correct, and at /O2 it became correct again the moment `d` acquired any other
    //   use, so nothing in the source said the result was wrong. The form below never adds a
    //   signed quantity to a size_t and never narrows an out-of-range value, so there is nothing to
    //   narrow wrongly.
    //
    //   What caught it was the boundary invariant, not a test: a target 256 bytes past its block is
    //   almost never an instruction boundary, so the lifter REFUSED instead of wiring 61,849 edges
    //   to the wrong nodes. A lifter that guessed would have produced a plausible, silently wrong
    //   graph on 99.3 % of the corpus.
    bool disp8(std::size_t& p, i64& d) {
        u8 x;
        if (!at(p, x)) return false;
        ++p;
        d = (x & 0x80u) ? static_cast<i64>(x) - 256 : static_cast<i64>(x);
        return true;
    }

    bool disp32(std::size_t& p, i64& d) {
        if (p + 4 > b_.size()) return false;
        u32 x = 0;
        for (int i = 0; i < 4; ++i) x |= static_cast<u32>(b_[p + static_cast<std::size_t>(i)]) << (8 * i);
        p += 4;
        d = (x & 0x80000000u) ? static_cast<i64>(x) - 4294967296LL : static_cast<i64>(x);
        return true;
    }

    bool branch_target(std::size_t after, i64 d, u32& out) const {
        if (d < 0) {
            const std::size_t back = static_cast<std::size_t>(-d);
            if (back > after) return false;
            out = static_cast<u32>(after - back);
            return true;
        }
        const std::size_t t = after + static_cast<std::size_t>(d);
        if (t > b_.size()) return false;
        out = static_cast<u32>(t);
        return true;
    }
    bool imm32(std::size_t& p, u64& v, bool sign_extend) {
        if (p + 4 > b_.size()) return false;
        u32 x = 0;
        for (int i = 0; i < 4; ++i) x |= static_cast<u32>(b_[p + static_cast<std::size_t>(i)]) << (8 * i);
        p += 4;
        v = (sign_extend && (x & 0x80000000u)) ? (0xFFFFFFFF00000000ull | x) : x;
        return true;
    }
    bool imm64(std::size_t& p, u64& v) {
        if (p + 8 > b_.size()) return false;
        v = 0;
        for (int i = 0; i < 8; ++i) v |= static_cast<u64>(b_[p + static_cast<std::size_t>(i)]) << (8 * i);
        p += 8;
        return true;
    }

    bool fail(std::string& why, std::size_t p, const char* what) const {
        why = std::string(what) + " at body offset " + std::to_string(p);
        return false;
    }

    bool one(std::size_t& p, std::size_t n, Insn& in, std::string& why) {
        const std::size_t start = p;
        u8 rex = 0;
        u8 op = b_[p];

        if (op == 0xF3) {   // `repz ret`
            if (p + 1 < n && b_[p + 1] == 0xC3) {
                p += 2;
                in.op = Op::Ret;
                return true;
            }
            return fail(why, start, "F3 prefix on something other than `repz ret`");
        }
        if (op >= 0x40 && op <= 0x4F) {
            rex = op;
            ++p;
            if (p >= n) return fail(why, start, "REX prefix at end of body");
            op = b_[p];
        }
        const bool w = (rex & 0x08) != 0;
        const u8 rex_r = static_cast<u8>((rex & 0x04) ? 8 : 0);
        const u8 rex_b = static_cast<u8>((rex & 0x01) ? 8 : 0);

        switch (op) {
            case 0xC3:
                ++p;
                in.op = Op::Ret;
                return true;

            case 0xEB: {   // jmp rel8
                ++p;
                i64 d;
                if (!disp8(p, d)) return fail(why, start, "truncated jmp rel8");
                if (!branch_target(p, d, in.target)) return fail(why, start, "jmp rel8 leaves the body");
                in.op = Op::Jmp;
                return true;
            }
            case 0xE9: {   // jmp rel32
                ++p;
                i64 d;
                if (!disp32(p, d)) return fail(why, start, "truncated jmp rel32");
                if (!branch_target(p, d, in.target)) return fail(why, start, "jmp rel32 leaves the body");
                in.op = Op::Jmp;
                return true;
            }
            case 0x74: case 0x75: case 0x7F: case 0x7E: {   // je / jne / jg / jle rel8
                const Op k = op == 0x74 ? Op::Je
                           : op == 0x75 ? Op::Jne
                           : op == 0x7F ? Op::Jg
                                        : Op::Jle;
                ++p;
                i64 d;
                if (!disp8(p, d)) return fail(why, start, "truncated conditional rel8");
                if (!branch_target(p, d, in.target)) return fail(why, start, "rel8 leaves the body");
                in.op = k;
                return true;
            }
            case 0x0F: {
                ++p;
                u8 op2;
                if (!at(p, op2)) return fail(why, start, "truncated 0F escape");
                if (op2 != 0x84 && op2 != 0x85 && op2 != 0x8F && op2 != 0x8E) {
                    return fail(why, start, "unsupported 0F opcode");
                }
                ++p;
                i64 d;
                if (!disp32(p, d)) return fail(why, start, "truncated conditional rel32");
                if (!branch_target(p, d, in.target)) return fail(why, start, "rel32 leaves the body");
                in.op = op2 == 0x84 ? Op::Je
                      : op2 == 0x85 ? Op::Jne
                      : op2 == 0x8F ? Op::Jg
                                    : Op::Jle;
                return true;
            }

            case 0x0D: case 0x3D: {   // or rAX,imm32 / cmp rAX,imm32 -- the accumulator short forms
                ++p;
                u64 v;
                if (!imm32(p, v, w)) return fail(why, start, "truncated accumulator imm32");
                in.op = op == 0x0D ? Op::OrImm : Op::CmpImm;
                in.dst = 0;   // rAX, and REX.B does not extend it in this encoding
                in.imm = v;
                in.wide = w;
                return true;
            }

            case 0x39: case 0x3B: {   // cmp rm,r  /  cmp r,rm
                ++p;
                u8 modrm;
                if (!at(p, modrm)) return fail(why, start, "truncated cmp modrm");
                ++p;
                if (!is_reg_reg(modrm)) return fail(why, start, "cmp with a memory operand");
                const u8 reg = static_cast<u8>(((modrm >> 3) & 7) | rex_r);
                const u8 rm = static_cast<u8>((modrm & 7) | rex_b);
                in.op = Op::CmpReg;
                in.dst = op == 0x39 ? rm : reg;
                in.src = op == 0x39 ? reg : rm;
                in.wide = w;
                return true;
            }
            case 0x85: {   // test rm, r
                ++p;
                u8 modrm;
                if (!at(p, modrm)) return fail(why, start, "truncated test modrm");
                ++p;
                if (!is_reg_reg(modrm)) return fail(why, start, "test with a memory operand");
                in.op = Op::TestReg;
                in.dst = static_cast<u8>((modrm & 7) | rex_b);
                in.src = static_cast<u8>(((modrm >> 3) & 7) | rex_r);
                in.wide = w;
                return true;
            }
            case 0x89: case 0x8B: {   // mov rm,r / mov r,rm
                ++p;
                u8 modrm;
                if (!at(p, modrm)) return fail(why, start, "truncated mov modrm");
                ++p;
                if (!is_reg_reg(modrm)) return fail(why, start, "mov with a memory operand");
                const u8 reg = static_cast<u8>(((modrm >> 3) & 7) | rex_r);
                const u8 rm = static_cast<u8>((modrm & 7) | rex_b);
                in.op = Op::MovReg;
                in.dst = op == 0x89 ? rm : reg;
                in.src = op == 0x89 ? reg : rm;
                in.wide = w;
                return true;
            }
            case 0x81: case 0x83: {   // grp1 rm, imm
                ++p;
                u8 modrm;
                if (!at(p, modrm)) return fail(why, start, "truncated grp1 modrm");
                ++p;
                if (!is_reg_reg(modrm)) return fail(why, start, "grp1 with a memory operand");
                const u8 ext = static_cast<u8>((modrm >> 3) & 7);
                u64 v;
                if (op == 0x81) {
                    if (!imm32(p, v, true)) return fail(why, start, "truncated grp1 imm32");
                } else {
                    if (!imm8(p, v)) return fail(why, start, "truncated grp1 imm8");
                }
                if (ext == 7) in.op = Op::CmpImm;
                else if (ext == 1) in.op = Op::OrImm;
                else return fail(why, start, "unsupported grp1 extension");
                in.dst = static_cast<u8>((modrm & 7) | rex_b);
                in.imm = v;
                in.wide = w;
                return true;
            }
            case 0xC7: {   // mov rm, imm32 -- SIGN-extended to 64 under REX.W
                // The compact way to load a small constant, and the way MSVC loads `-1` when it
                // does not pick `or rax, -1`. The shipped corpus only ever uses the `or` form, so
                // this encoding is outside the eleven mnemonics measured there -- but it is an
                // ordinary `mov` and refusing it would refuse a correct body. Unlike B8+r, C7
                // SIGN-extends: reading it zero-extended would turn a returned -1 (next_node's "no
                // successor") into 0x00000000FFFFFFFF and invent an edge to node 4294967295.
                ++p;
                u8 modrm;
                if (!at(p, modrm)) return fail(why, start, "truncated C7 modrm");
                ++p;
                if (!is_reg_reg(modrm)) return fail(why, start, "C7 with a memory operand");
                if (((modrm >> 3) & 7) != 0) return fail(why, start, "C7 with a non-zero extension");
                u64 v;
                if (!imm32(p, v, w)) return fail(why, start, "truncated C7 imm32");
                in.op = Op::MovImm;
                in.dst = static_cast<u8>((modrm & 7) | rex_b);
                in.imm = v;
                in.wide = w;
                return true;
            }
            default:
                if (op >= 0xB8 && op <= 0xBF) {   // mov r32,imm32 / movabs r64,imm64
                    const u8 reg = static_cast<u8>((op - 0xB8) | rex_b);
                    ++p;
                    u64 v;
                    if (w) {
                        if (!imm64(p, v)) return fail(why, start, "truncated movabs imm64");
                    } else {
                        // ZERO-extends. A sign-extending read here breaks 50 of 50 sampled scripts.
                        if (!imm32(p, v, false)) return fail(why, start, "truncated mov imm32");
                    }
                    in.op = Op::MovImm;
                    in.dst = reg;
                    in.imm = v;
                    in.wide = w;
                    return true;
                }
                return fail(why, start, "unsupported opcode");
        }
    }

    std::span<const u8> b_;
};

// ---------------------------------------------------------------------------
// symbolic state
// ---------------------------------------------------------------------------
enum class VK : u8 { Undef, Const, Node, Pin };

struct Val {
    VK  k{VK::Undef};
    u64 c{};
};

// One symbolic input's constraint: pinned to a value, or bounded-and-excluded. The bounds are
// SIGNED because the comparison that produces them (`jg`) is.
struct Constraint {
    bool             pinned{};
    // TRUE when the comparison that pinned this value read only its low 32 bits. The full 64-bit
    // value is then not determined -- any value sharing that low half takes the same branch, which
    // is the SHIPPED function's behaviour and not an artifact of this lifter. Counted and published
    // rather than left implicit, because "pinned" and "pinned in its low half" are not the same
    // claim and a table that mixed them silently would be asserting more than it knows.
    bool             masked32{};
    // The widths of the comparisons this input has met. `value` and the bounds are 64-bit, so a 32-bit
    // pin (which fixes only the low half) cannot be combined with a 64-bit comparison of the same input:
    // the 64-bit test would read the low half as the whole id and prune a feasible path or keep an
    // infeasible one. No shipped script mixes them; a body that does is refused, not guessed.
    bool             seen32{};
    bool             seen64{};
    u64              value{};
    i64              lo{INT64_MIN};
    i64              hi{INT64_MAX};
    std::vector<u64> excluded;

    bool allows(u64 v) const {
        if (pinned) return value == v;
        const i64 s = static_cast<i64>(v);
        if (s < lo || s > hi) return false;
        return std::find(excluded.begin(), excluded.end(), v) == excluded.end();
    }
    bool satisfiable() const {
        if (pinned) {
            const i64 s = static_cast<i64>(value);
            if (s < lo || s > hi) return false;
            return std::find(excluded.begin(), excluded.end(), value) == excluded.end();
        }
        if (lo > hi) return false;
        // The excluded set can only empty a range that is smaller than it.
        const u64 width = static_cast<u64>(hi) - static_cast<u64>(lo);
        if (width >= excluded.size()) return true;
        for (i64 v = lo; ; ++v) {
            if (std::find(excluded.begin(), excluded.end(), static_cast<u64>(v)) == excluded.end()) {
                return true;
            }
            if (v == hi) break;
        }
        return false;
    }
    bool add_eq(u64 v) {
        if (pinned) return value == v;
        if (!allows(v)) return false;
        pinned = true;
        value = v;
        return true;
    }
    bool add_ne(u64 v) {
        if (pinned) return value != v;
        if (std::find(excluded.begin(), excluded.end(), v) == excluded.end()) excluded.push_back(v);
        return satisfiable();
    }
    bool add_gt(i64 v) {   // signed >
        if (v == INT64_MAX) return false;
        lo = std::max(lo, v + 1);
        return satisfiable();
    }
    bool add_le(i64 v) {   // signed <=
        hi = std::min(hi, v);
        return satisfiable();
    }
};

// The flag state a `cmp` or `test` leaves behind, kept as the two operands rather than as booleans.
// It has to travel along every forked path: MSVC lowers a three-way pivot as ONE comparison feeding
// TWO conditional jumps, so at the second jump there is no comparison in scope to re-derive.
struct Flags {
    bool valid{};
    bool w32{};    // the comparison was 32-bit, so it read only the low half of each operand
    Val  lhs;
    Val  rhs;
};

struct State {
    u32        pc{};
    // Instructions executed on THIS path. A path that executes more instructions than the body
    // decodes to must, by the pigeonhole principle, have revisited one -- which is a CYCLE. That
    // makes the bound below exact rather than a heuristic, and it costs one u32 per state.
    u32        steps{};
    Val        reg[16];
    Constraint node;
    Constraint pin;
    Flags      flags;
};

// Resolves a register to a concrete value where the path's constraints pin it.
bool concrete(const State& s, const Val& v, u64& out) {
    switch (v.k) {
        case VK::Const: out = v.c; return true;
        case VK::Node:  if (!s.node.pinned) return false; out = s.node.value; return true;
        case VK::Pin:   if (!s.pin.pinned) return false; out = s.pin.value; return true;
        case VK::Undef: return false;
    }
    return false;
}

Constraint* constraint_for(State& s, const Val& v) {
    if (v.k == VK::Node) return &s.node;
    if (v.k == VK::Pin) return &s.pin;
    return nullptr;
}

}  // namespace

Result<LiftStats> lift_dispatch_body(std::span<const u8> body, std::string_view subject,
                                     LiftFacts& facts) {
    Result<LiftStats> out;
    LiftStats stats;
    const std::string subj(subject);

    std::vector<Insn> code;
    std::string why;
    if (!Decoder(body).decode_all(code, why)) {
        out.add(block("SCR.LIFT.UNSUPPORTED_INSTRUCTION", subj,
                      "next_node contains an instruction outside the measured whitelist: " + why +
                          ". The lifter refuses rather than guessing, so a corpus-wide yield figure "
                          "stays honest by construction."));
        return out;
    }
    stats.instructions = static_cast<u32>(code.size());

    std::unordered_map<u32, std::size_t> index;
    index.reserve(code.size() * 2);
    for (std::size_t i = 0; i < code.size(); ++i) index.emplace(code[i].addr, i);

    // Checked BEFORE any path is walked, so a decode fault is a decode diagnostic rather than a
    // confusing one from the middle of a symbolic execution. This is the invariant that caught the
    // /O2 narrowing fault described in Decoder::disp8.
    for (const Insn& q : code) {
        const bool branches = q.op == Op::Jmp || q.op == Op::Je || q.op == Op::Jne || q.op == Op::Jg ||
                             q.op == Op::Jle;
        if (!branches) continue;
        if (index.find(q.target) != index.end()) continue;
        out.add(block("SCR.LIFT.TARGET_NOT_A_BOUNDARY", subj,
                      "the branch at body offset " + std::to_string(q.addr) + " targets " +
                          std::to_string(q.target) +
                          ", which is not the first byte of any decoded instruction. The decode is "
                          "wrong, and an edge list built on it would be plausible and wrong."));
        return out;
    }

    std::unordered_set<u32> visited;
    visited.reserve(code.size() * 2);

    // (node, pin) -> target, and the "pin otherwise" defaults, kept apart exactly as the shipped
    // lowering keeps them.
    std::map<std::pair<u64, u64>, u64> edges;
    std::map<u64, u64>                 defaults;

    std::vector<State> work;
    State s0;
    s0.reg[kRcx] = Val{VK::Node, 0};
    s0.reg[kRdx] = Val{VK::Pin, 0};
    work.push_back(std::move(s0));

    while (!work.empty()) {
        State st = std::move(work.back());
        work.pop_back();

        for (;;) {
            const auto it = index.find(st.pc);
            if (it == index.end()) {
                out.add(block("SCR.LIFT.BRANCH_OFF_BODY", subj,
                              "a branch targets body offset " +
                                  std::to_string(st.pc) +
                                  ", which is not an instruction boundary."));
                return out;
            }
            const Insn& in = code[it->second];
            // ★ THE CYCLE BOUND, AND IT IS THE FIRST THING THIS LOOP DOES.
            //
            //   `kMaxPaths` counts PATHS and is incremented at `ret`, so a body that never reaches a
            //   `ret` never trips it: a single backward branch to an instruction boundary spins here
            //   forever, on flat memory, with no diagnostic. An audit produced it from a 20-byte
            //   body and from ONE FLIPPED BYTE of a real shipped script, and the boundary invariant
            //   passes it because the target IS an instruction boundary.
            //
            //   The input is a user-supplied map package. A hang is the worst failure this path can
            //   have: not a refusal, not a wrong answer -- no answer and no message, while the editor
            //   looks like it is working. `06` s8 requires it to fail LOUDLY.
            //
            //   The shipped corpus is acyclic on 567/567, so a revisit is not something a stock
            //   script can produce -- which is exactly why this went unseen. Safety that comes from
            //   the corpus is not safety that comes from the code.
            if (st.steps++ > code.size()) {
                out.add(block("SCR.LIFT.CYCLIC_DISPATCH", subj,
                              "a path through this body executed more instructions than the body "
                              "contains (" + std::to_string(code.size()) +
                                  "), so it revisited an instruction: the control-flow graph has a "
                                  "CYCLE. next_node's CFG is acyclic on all 567 shipped scripts and "
                                  "this lifter's path enumeration relies on that, so the graph is "
                                  "refused rather than walked forever."));
                return out;
            }
            visited.insert(in.addr);
            const u32 next = in.addr + in.size;

            if (in.op == Op::Ret) {
                ++stats.paths;
                if (stats.paths > kMaxPaths) {
                    out.add(block("SCR.LIFT.PATH_BUDGET", subj,
                                  "path enumeration passed " + std::to_string(kMaxPaths) +
                                      " classes. Refusing rather than reporting a truncated edge "
                                      "list as a complete one."));
                    return out;
                }
                u64 target = 0;
                if (!concrete(st, st.reg[kRax], target)) {
                    out.add(block("SCR.LIFT.SYMBOLIC_TARGET", subj,
                                  "a return leaves a symbolic value in rax, so this path's target "
                                  "is not a constant. No shipped script does this."));
                    return out;
                }
                if (target == kNoSuccessor) {
                    ++stats.no_successor_leaves;
                } else if (!st.node.pinned) {
                    ++stats.open_paths;
                } else if (!st.pin.pinned) {
                    ++stats.default_exits;
                    defaults[st.node.value] = target;
                } else {
                    edges[{st.node.value, st.pin.value}] = target;
                    if (st.node.masked32 || st.pin.masked32) ++stats.entries_from_32bit_compare;
                }
                break;
            }

            if (in.op == Op::Jmp) {
                st.pc = in.target;
                continue;
            }

            if (in.op == Op::Je || in.op == Op::Jne || in.op == Op::Jg ||
                in.op == Op::Jle) {
                if (!st.flags.valid) {
                    out.add(block("SCR.LIFT.BRANCH_WITHOUT_FLAGS", subj,
                                  "a conditional jump at body offset " + std::to_string(in.addr) +
                                      " has no comparison in scope. Flags are shared across a fork "
                                      "in this lowering and must travel with the path."));
                    return out;
                }
                // Apply the predicate to whichever side is symbolic. A comparison between two
                // concrete values decides the branch outright.
                if (st.flags.lhs.k == VK::Undef || st.flags.rhs.k == VK::Undef) {
                    out.add(block("SCR.LIFT.UNDEFINED_OPERAND", subj,
                                  "the comparison feeding the jump at body offset " +
                                      std::to_string(in.addr) +
                                      " reads a register this body never wrote. Dropping the path "
                                      "would lose whatever edges lie beyond it."));
                    return out;
                }
                u64 lv = 0, rv = 0;
                const bool lc = concrete(st, st.flags.lhs, lv);
                const bool rc = concrete(st, st.flags.rhs, rv);
                const bool w32 = st.flags.w32;
                if (w32) { lv &= 0xFFFFFFFFull; rv &= 0xFFFFFFFFull; }

                bool failed = false;
                bool failed32 = false;
                const auto take = [&](State branch, bool taken) {
                    Constraint* c = nullptr;
                    u64 other = 0;
                    if (!lc && rc) { c = constraint_for(branch, st.flags.lhs); other = rv; }
                    else if (lc && !rc) { c = constraint_for(branch, st.flags.rhs); other = lv; }
                    // Unreachable: both-concrete and both-symbolic are handled before this
                    // lambda is called, and an Undef operand was refused above. Kept as a hard stop
                    // rather than a silent `return`, which would drop the path.
                    if (w32 && c != nullptr) c->masked32 = true;
                    if (c == nullptr) {
                        out.add(block("SCR.LIFT.UNCLASSIFIED_COMPARISON", subj,
                                      "a comparison at body offset " + std::to_string(in.addr) +
                                          " resolved to neither a concrete nor a symbolic form."));
                        failed = true;
                        return;
                    }
                    const bool swapped = (lc && !rc);
                    bool ok = true;
                    if (in.op == Op::Je) ok = taken ? c->add_eq(other) : c->add_ne(other);
                    else if (in.op == Op::Jne) ok = taken ? c->add_ne(other) : c->add_eq(other);
                    else if (w32) {
                        // A 32-bit `jg` orders only the low half, which the 64-bit bounds this
                        // lifter carries cannot express. Refuse rather than approximate.
                        failed32 = true;
                        return;
                    }
                    else {
                        // jg is SIGNED greater, on (lhs - rhs). If the symbolic side is the RIGHT
                        // operand the inequality flips, and `o - 1` has to be spelled out at
                        // INT64_MIN rather than allowed to wrap.
                        //
                        // `jle` is the SAME comparison read with the opposite sense, so it folds
                        // into one `gt` here rather than into a second copy of the interval
                        // algebra. The shipped corpus contains only `jg` -- MSVC picks whichever
                        // sense makes the fall-through cheaper -- but a tree WE emit produces
                        // `jle` at the outermost pivot, and refusing it would be refusing a
                        // correct comparison tree.
                        const bool gt = (in.op == Op::Jg) ? taken : !taken;
                        const i64 o = static_cast<i64>(other);
                        if (!swapped) {
                            ok = gt ? c->add_gt(o) : c->add_le(o);
                        } else if (o == INT64_MIN) {
                            ok = gt ? false : true;   // x < INT64_MIN is empty; x >= it is all
                        } else {
                            ok = gt ? c->add_le(o - 1) : c->add_gt(o - 1);
                        }
                    }
                    if (!ok) return;
                    branch.pc = taken ? in.target : next;
                    // The flags are NOT cleared here. One `cmp` feeds two conditional jumps in this
                    // lowering, so the comparison has to survive being read -- it is killed by the
                    // next instruction that writes flags, and by nothing else.
                    work.push_back(std::move(branch));
                };

                // Checked before the both-concrete shortcut too: an input pinned by a 32-bit compare
                // reads as concrete, and a 64-bit compare of it would be decided on the low half alone.
                for (const Val* operand : {&st.flags.lhs, &st.flags.rhs}) {
                    const Constraint* seen = constraint_for(st, *operand);
                    if (seen == nullptr || !(w32 ? seen->seen64 : seen->seen32)) continue;
                    out.add(block("SCR.LIFT.MIXED_WIDTH_COMPARE", subj,
                                  "the comparison at body offset " + std::to_string(in.addr) + " reads the " +
                                      (w32 ? "low 32 bits" : "full 64 bits") + " of an input this path already compared at " +
                                      (w32 ? "64" : "32") + " bits. The lifter carries one 64-bit value per input, so "
                                      "it cannot say which ids share the branch; refusing rather than emitting a "
                                      "table that may hold an impossible row or miss a real one."));
                    return out;
                }
                for (const Val* operand : {&st.flags.lhs, &st.flags.rhs}) {
                    if (Constraint* c = constraint_for(st, *operand)) (w32 ? c->seen32 : c->seen64) = true;
                }
                if (lc && rc) {
                    bool taken = false;
                    if (in.op == Op::Je) taken = lv == rv;
                    else if (in.op == Op::Jne) taken = lv != rv;
                    else if (in.op == Op::Jg) taken = static_cast<i64>(lv) > static_cast<i64>(rv);
                    else taken = static_cast<i64>(lv) <= static_cast<i64>(rv);
                    st.pc = taken ? in.target : next;
                    continue;
                }
                if (!lc && !rc) {
                    out.add(block("SCR.LIFT.TWO_SYMBOLIC_OPERANDS", subj,
                                  "a comparison at body offset " + std::to_string(in.addr) +
                                      " has two unpinned symbolic operands. No shipped script "
                                      "compares the node id against the exit pin."));
                    return out;
                }
                take(st, true);
                take(std::move(st), false);
                if (failed) return out;
                if (failed32) {
                    out.add(block("SCR.LIFT.SIGNED_32BIT_BRANCH", subj,
                                  "a signed `jg`/`jle` at body offset " + std::to_string(in.addr) +
                                      " follows a 32-bit comparison, which orders only the low "
                                      "half. The 64-bit bounds this lifter carries cannot express "
                                      "that, so it refuses rather than approximating an ordering."));
                    return out;
                }
                break;
            }

            switch (in.op) {
                case Op::MovImm:
                    st.reg[in.dst] = Val{VK::Const, in.imm};
                    break;
                case Op::MovReg: {
                    Val v = st.reg[in.src];
                    // A 32-bit move ZERO-EXTENDS. Sign-extending here breaks 50 of 50 sampled
                    // scripts, so the width is carried rather than assumed.
                    if (!in.wide) {
                        u64 c = 0;
                        if (v.k == VK::Const) v = Val{VK::Const, v.c & 0xFFFFFFFFull};
                        else if (concrete(st, v, c)) v = Val{VK::Const, c & 0xFFFFFFFFull};
                        else {
                            out.add(block("SCR.LIFT.NARROWED_SYMBOLIC", subj,
                                          "a 32-bit move at body offset " + std::to_string(in.addr) +
                                              " narrows an unpinned symbolic value."));
                            return out;
                        }
                    }
                    st.reg[in.dst] = v;
                    break;
                }
                case Op::OrImm: {
                    // `or rax, -1` is how MSVC loads -1 in four bytes, and it is the "no successor"
                    // leaf of almost every next_node. Its result does not depend on the operand at
                    // all, so requiring the operand to be known would refuse 358 of 567 shipped
                    // scripts on a value that is fully determined.
                    const u64 sat = in.wide ? ~u64{0} : 0xFFFFFFFFull;
                    u64 c = 0;
                    if ((in.imm & sat) == sat) {
                        st.reg[in.dst] = Val{VK::Const, in.imm & sat};
                    } else if (concrete(st, st.reg[in.dst], c)) {
                        st.reg[in.dst] = Val{VK::Const, (c | in.imm) & (in.wide ? ~u64{0} : sat)};
                    } else {
                        out.add(block("SCR.LIFT.SYMBOLIC_ARITHMETIC", subj,
                                      "an `or` at body offset " + std::to_string(in.addr) +
                                          " needs an operand this path has not pinned, and its "
                                          "immediate does not saturate the width."));
                        return out;
                    }
                    // `or` writes flags. `mov`/`movabs` do not, which is why they leave the pivot's
                    // comparison intact for the second jump.
                    st.flags = Flags{true, false, st.reg[in.dst], Val{VK::Const, 0}};
                    break;
                }
                case Op::CmpImm:
                    st.flags = Flags{true, !in.wide, st.reg[in.dst], Val{VK::Const, in.imm}};
                    break;
                case Op::CmpReg:
                    st.flags = Flags{true, !in.wide, st.reg[in.dst], st.reg[in.src]};
                    break;
                case Op::TestReg:
                    if (in.dst != in.src) {
                        out.add(block("SCR.LIFT.UNSUPPORTED_TEST", subj,
                                      "a `test` at body offset " + std::to_string(in.addr) +
                                          " has two different registers. Only the ZF-against-zero "
                                          "form appears in the corpus."));
                        return out;
                    }
                    st.flags = Flags{true, !in.wide, st.reg[in.dst], Val{VK::Const, 0}};
                    break;
                default:
                    break;
            }
            st.pc = next;
        }
    }

    stats.instructions_visited = static_cast<u32>(visited.size());
    if (stats.instructions_visited != stats.instructions) {
        out.add(block("SCR.LIFT.INCOMPLETE_COVERAGE", subj,
                      "path enumeration reached " + std::to_string(stats.instructions_visited) +
                          " of " + std::to_string(stats.instructions) +
                          " decoded instructions. An unvisited instruction means a branch or a leaf "
                          "was missed, so the edge list cannot be called complete."));
        return out;
    }

    for (const auto& kv : edges) {
        facts.exit_table.push_back({kv.first.first, kv.first.second, kv.second});
    }
    for (const auto& kv : defaults) facts.default_exits.push_back({kv.first, kv.second});
    stats.table_entries = static_cast<u32>(edges.size());

    return Result<LiftStats>{stats};
}

Result<LiftStats> lift_next_node(const ScriptModule& m, LiftFacts& facts) {
    Result<LiftStats> out;
    const Result<std::span<const u8>> body = m.function_body("next_node");
    if (!body.ok()) {
        for (const Diagnostic& d : body.diagnostics()) out.add(d);
        return out;
    }
    return lift_dispatch_body(body.value(), m.asset(), facts);
}

}  // namespace echo::script
