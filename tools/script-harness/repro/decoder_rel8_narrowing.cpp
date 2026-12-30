// A committed reproduction of the branch-target defect that made `lift_dispatch_body` refuse 563 of
// the 567 shipped scripts.
//
// WHY THIS FILE EXISTS. `src/scripting/lift.cpp` computes branch targets in a deliberately awkward
// way -- a signed displacement, the sign branched on explicitly, no mixed-signedness addition, and a
// range check before the narrowing cast -- and a comment there says the obvious form was wrong. A
// comment asserting a compiler behaviour that nobody can re-run is not evidence, and an audit could
// not reproduce it from the description alone. So the artifact is here, it builds in one command,
// and it prints the answer. Run `run.bat`.
//
// WHAT IT CONTAINS: the decoder from `lift.cpp` AS IT WAS BEFORE THE FIX -- notably
// `in.target = static_cast<u32>(p + d)` with `d` a sign-extended u64 -- over the real `next_node`
// body of shipped script 01a705a692929f30 (body.inc, 352 bytes, bounds from its own PROCSYM32).
// The instruction at body offset 121 is `74 E6`, a `je` with displacement -26, so the correct
// target is 97.
//
// MEASURED, MSVC 19.38.33145 for x64, these flags, this file:
//
//     /O2                    target=353   <-- WRONG, by exactly +256
//     /O1                    target=353
//     /O2 /GL                target=353
//     /Od                    target=97    <-- correct unoptimised
//     /O2 -DDEAD_STORE       target=97    <-- one extra USE of `d` and it is correct again
//
// The last row is the part worth keeping: storing `d` into a field nothing reads makes the optimised
// build correct. That is why the defect was invisible by reading the source, and why two independent
// rewrites of the sign extension -- both proved identical to the original in isolation -- were not
// the fix. The fix was to stop asking the compiler to narrow a mixed-signedness sum at all.
//
// ★ MINIMISING THIS FURTHER FAILED, AND THAT IS RECORDED RATHER THAN HIDDEN. A 7-byte synthetic
//   body carrying one backward `jne`, with both forms side by side in one small file, gives the
//   CORRECT answer at /Od, /O1, /O2 and /O2 /GL. The defect needs the surrounding decoder -- the
//   switch, the loop, the inlining context -- so an extraction small enough to read at a glance
//   stops exhibiting it. Anyone re-deriving this from a paraphrase will not reproduce it; that is
//   what this file is for.
//
// ★ A REPRODUCTION IS NOT A DIAGNOSIS. This establishes that the two forms differ under optimisation
//   on this compiler build, and nothing more. It does not claim a compiler defect: if the original
//   form has undefined behaviour, this is a demonstration of that instead, and the shipped code is
//   correct either way. What it removes is the possibility of an unfalsifiable claim in a comment.
#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <span>
#include <string>
#include <vector>

namespace echo {
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i32 = std::int32_t;
using i64 = std::int64_t;
}
namespace echo::script {

enum class Op : u8 { Ret, Jmp, Je, Jne, Jg, MovImm, MovReg, CmpImm, CmpReg, TestReg, OrImm, };

struct Insn {
    u32  addr{};
    u32  size{};
    Op   op{Op::Ret};
    u8   dst{};
    u8   src{};
    u64  imm{};
    u32  target{};
    bool wide{};
};

class Decoder {
public:
    Decoder(std::span<const u8> body) : b_(body) {}

    bool decode_all(std::vector<Insn>& out, std::string& why) {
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
        u8 x;
        if (!at(p, x)) return false;
        ++p;
        v = static_cast<u64>(static_cast<i64>(static_cast<std::int8_t>(x)));
        return true;
    }
    bool imm32(std::size_t& p, u64& v, bool sign_extend) {
        if (p + 4 > b_.size()) return false;
        u32 x = 0;
        for (int i = 0; i < 4; ++i) x |= static_cast<u32>(b_[p + static_cast<std::size_t>(i)]) << (8 * i);
        p += 4;
        v = sign_extend ? static_cast<u64>(static_cast<i64>(static_cast<i32>(x))) : x;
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
        if (op == 0xF3) {
            if (p + 1 < n && b_[p + 1] == 0xC3) { p += 2; in.op = Op::Ret; return true; }
            return fail(why, start, "F3");
        }
        if (op >= 0x40 && op <= 0x4F) {
            rex = op; ++p;
            if (p >= n) return fail(why, start, "REX at end");
            op = b_[p];
        }
        const bool w = (rex & 0x08) != 0;
        const u8 rex_r = static_cast<u8>((rex & 0x04) ? 8 : 0);
        const u8 rex_b = static_cast<u8>((rex & 0x01) ? 8 : 0);
        switch (op) {
            case 0xC3: ++p; in.op = Op::Ret; return true;
            case 0xEB: {
                ++p; u64 d;
                if (!imm8(p, d)) return fail(why, start, "trunc jmp8");
                in.op = Op::Jmp;
#ifdef DEAD_STORE
                in.imm = d;
#endif
                in.target = static_cast<u32>(p + d);
                return true;
            }
            case 0xE9: {
                ++p; u64 d;
                if (!imm32(p, d, true)) return fail(why, start, "trunc jmp32");
                in.op = Op::Jmp; in.target = static_cast<u32>(p + d); return true;
            }
            case 0x74: case 0x75: case 0x7F: {
                const Op k = op == 0x74 ? Op::Je : (op == 0x75 ? Op::Jne : Op::Jg);
                ++p; u64 d;
                if (!imm8(p, d)) return fail(why, start, "trunc jcc8");
                in.op = k;
#ifdef DEAD_STORE
                in.imm = d;
#endif
                in.target = static_cast<u32>(p + d);
                return true;
            }
            case 0x0F: {
                ++p; u8 op2;
                if (!at(p, op2)) return fail(why, start, "trunc 0F");
                if (op2 != 0x84 && op2 != 0x85 && op2 != 0x8F) return fail(why, start, "0F op");
                ++p; u64 d;
                if (!imm32(p, d, true)) return fail(why, start, "trunc jcc32");
                in.op = op2 == 0x84 ? Op::Je : (op2 == 0x85 ? Op::Jne : Op::Jg);
                in.target = static_cast<u32>(p + d);
                return true;
            }
            case 0x0D: case 0x3D: {
                ++p; u64 v;
                if (!imm32(p, v, w)) return fail(why, start, "trunc acc");
                in.op = op == 0x0D ? Op::OrImm : Op::CmpImm;
                in.dst = 0; in.imm = v; in.wide = w; return true;
            }
            case 0x39: case 0x3B: {
                ++p; u8 modrm;
                if (!at(p, modrm)) return fail(why, start, "trunc cmp");
                ++p;
                if (!is_reg_reg(modrm)) return fail(why, start, "cmp mem");
                const u8 reg = static_cast<u8>(((modrm >> 3) & 7) | rex_r);
                const u8 rm = static_cast<u8>((modrm & 7) | rex_b);
                in.op = Op::CmpReg; in.dst = op == 0x39 ? rm : reg;
                in.src = op == 0x39 ? reg : rm; in.wide = w; return true;
            }
            case 0x85: {
                ++p; u8 modrm;
                if (!at(p, modrm)) return fail(why, start, "trunc test");
                ++p;
                if (!is_reg_reg(modrm)) return fail(why, start, "test mem");
                in.op = Op::TestReg; in.dst = static_cast<u8>((modrm & 7) | rex_b);
                in.src = static_cast<u8>(((modrm >> 3) & 7) | rex_r); in.wide = w; return true;
            }
            case 0x89: case 0x8B: {
                ++p; u8 modrm;
                if (!at(p, modrm)) return fail(why, start, "trunc mov");
                ++p;
                if (!is_reg_reg(modrm)) return fail(why, start, "mov mem");
                const u8 reg = static_cast<u8>(((modrm >> 3) & 7) | rex_r);
                const u8 rm = static_cast<u8>((modrm & 7) | rex_b);
                in.op = Op::MovReg; in.dst = op == 0x89 ? rm : reg;
                in.src = op == 0x89 ? reg : rm; in.wide = w; return true;
            }
            case 0x81: case 0x83: {
                ++p; u8 modrm;
                if (!at(p, modrm)) return fail(why, start, "trunc grp1");
                ++p;
                if (!is_reg_reg(modrm)) return fail(why, start, "grp1 mem");
                const u8 ext = static_cast<u8>((modrm >> 3) & 7);
                u64 v;
                if (op == 0x81) { if (!imm32(p, v, true)) return fail(why, start, "grp1 imm32"); }
                else { if (!imm8(p, v)) return fail(why, start, "grp1 imm8"); }
                if (ext == 7) in.op = Op::CmpImm;
                else if (ext == 1) in.op = Op::OrImm;
                else return fail(why, start, "grp1 ext");
                in.dst = static_cast<u8>((modrm & 7) | rex_b);
                in.imm = v; in.wide = w; return true;
            }
            default:
                if (op >= 0xB8 && op <= 0xBF) {
                    const u8 reg = static_cast<u8>((op - 0xB8) | rex_b);
                    ++p; u64 v;
                    if (w) { if (!imm64(p, v)) return fail(why, start, "trunc movabs"); }
                    else { if (!imm32(p, v, false)) return fail(why, start, "trunc mov imm32"); }
                    in.op = Op::MovImm; in.dst = reg; in.imm = v; in.wide = w; return true;
                }
                return fail(why, start, "unsupported opcode");
        }
    }
    std::span<const u8> b_;
};
}  // namespace echo::script

static const echo::u8 kBody[] = {
#include "body.inc"
};

int main() {
    std::vector<echo::script::Insn> code;
    std::string why;
    echo::script::Decoder d{std::span<const echo::u8>(kBody, sizeof(kBody))};
    if (!d.decode_all(code, why)) { std::printf("decode failed: %s\n", why.c_str()); return 1; }
    for (const auto& i : code) {
        if (i.addr == 121 || i.addr == 46) {
            std::printf("addr=%u size=%u op=%d target=%u\n", i.addr, i.size,
                        static_cast<int>(i.op), i.target);
        }
    }
    std::printf("%d instructions\n", static_cast<int>(code.size()));
    return 0;
}
