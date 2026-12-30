#include <echo/scripting/timeline_clips.hpp>

#include <echo/scripting/lift_switches.hpp>

#include <Zydis.h>

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstdio>
#include <map>
#include <optional>
#include <set>
#include <unordered_map>

namespace echo::script {
namespace {

constexpr i64 kTimelineStartDisp = 0x28;   // EXECUTION_THREAD::timelinestarttime
constexpr i64 kOverrideTimeDisp  = 0x40;   // EXECUTION_THREAD::overridetime
constexpr i64 kGraphDataDisp     = 0x68;   // EXECUTION_GRAPH::data
constexpr int kKeyFloats         = 6;

// Skeletons of the compiler's output for the clip wrapper, registers renamed in order of appearance and
// the per-clip values abstracted. Measured on the 1,232 non-inlined clips of the 567-script corpus; a
// body outside these is refused rather than read by resemblance.
constexpr std::array<u64, 4> kWrapperSkeletons = {
    0x85ceb2f0c0797e34ull,   // start 0: endtime = start + length, overridetime = length
    0x23363a57a7747e4eull,   // start and end sums, overridetime the length
    0xc96f2aebe9f05db3ull,   // zero length at a start: both sums equal, overridetime zeroed
    0xfb78065d53cf8f86ull,   // zero length at 0: no sums, overridetime zeroed
};
// A clip whose node only stores a constant into a variable, inlined at both places that call it (adf5c8a95aebe54e).
constexpr u64 kStoreWrapperSkeleton = 0xce08761012e603a9ull;
constexpr std::string_view kSampler = kCurveSamplerSymbol;

struct Insn {
    ZydisDecodedInstruction z;
    ZydisDecodedOperand     ops[ZYDIS_MAX_OPERAND_COUNT];
    u32                     rva;
};

std::optional<std::vector<Insn>> decode(std::span<const u8> code, u32 rva) {
    ZydisDecoder dec;
    ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
    std::vector<Insn> out;
    for (std::size_t off = 0; off < code.size();) {
        Insn i;
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, code.data() + off, code.size() - off, &i.z, i.ops))) return std::nullopt;
        i.rva = rva + static_cast<u32>(off);
        off += i.z.length;
        if (i.z.mnemonic == ZYDIS_MNEMONIC_INT3) break;
        out.push_back(i);
    }
    return out;
}

std::optional<u32> branch_target(const Insn& i) {
    for (u8 k = 0; k < i.z.operand_count_visible; ++k) {
        const ZydisDecodedOperand& o = i.ops[k];
        if (o.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && o.imm.is_relative) {
            ZyanU64 to = 0;
            ZydisCalcAbsoluteAddress(&i.z, &o, i.rva, &to);
            return static_cast<u32>(to);
        }
    }
    return std::nullopt;
}

std::optional<u32> rip_target(const Insn& i, const ZydisDecodedOperand& o) {
    if (o.type != ZYDIS_OPERAND_TYPE_MEMORY || o.mem.base != ZYDIS_REGISTER_RIP) return std::nullopt;
    ZyanU64 to = 0;
    ZydisCalcAbsoluteAddress(&i.z, &o, i.rva, &to);
    return static_cast<u32>(to);
}

// FNV-1a over the instruction stream with registers renamed by first use, rip displacements and
// branch distances replaced by what they reach inside the body, and the listed immediates and
// displacements (by instruction index) abstracted.
u64 skeleton(const std::vector<Insn>& code, const std::set<std::size_t>& abstracted) {
    std::map<ZydisRegister, int> names;
    std::unordered_map<u32, std::size_t> index_of;
    for (std::size_t k = 0; k < code.size(); ++k) index_of.emplace(code[k].rva, k);
    u64 h = 0xcbf29ce484222325ull;
    const auto mix = [&h](u64 v) {
        for (int b = 0; b < 8; ++b) {
            h ^= (v >> (8 * b)) & 0xff;
            h *= 0x100000001b3ull;
        }
    };
    const auto reg = [&](ZydisRegister r) -> u64 {
        if (r == ZYDIS_REGISTER_NONE) return 0;
        if (r == ZYDIS_REGISTER_RSP || r == ZYDIS_REGISTER_RIP) return 1000 + r;
        const ZydisRegister big = ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, r);
        const int name = names.try_emplace(big, static_cast<int>(names.size()) + 1).first->second;
        return (static_cast<u64>(name) << 16) | static_cast<u64>(ZydisRegisterGetWidth(ZYDIS_MACHINE_MODE_LONG_64, r));
    };
    for (std::size_t k = 0; k < code.size(); ++k) {
        const Insn& i = code[k];
        const bool hide = abstracted.contains(k);
        mix(i.z.mnemonic);
        for (u8 n = 0; n < i.z.operand_count_visible; ++n) {
            const ZydisDecodedOperand& o = i.ops[n];
            mix(o.type);
            mix(o.size);
            if (o.type == ZYDIS_OPERAND_TYPE_REGISTER) {
                mix(reg(o.reg.value));
            } else if (o.type == ZYDIS_OPERAND_TYPE_MEMORY) {
                mix(reg(o.mem.base));
                mix(reg(o.mem.index));
                mix(o.mem.scale);
                mix(o.mem.base == ZYDIS_REGISTER_RIP || hide ? 0 : static_cast<u64>(o.mem.disp.value));
            } else if (o.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                if (o.imm.is_relative) {
                    const auto to = branch_target(i);
                    const auto at = to ? index_of.find(*to) : index_of.end();
                    mix(at == index_of.end() ? ~0ull : at->second);
                } else {
                    mix(hide ? 0 : o.imm.value.u);
                }
            }
        }
    }
    return h;
}

template <std::size_t N>
bool known(const std::array<u64, N>& set, u64 h) {
    for (const u64 v : set)
        if (v == h) return true;
    return false;
}

std::string hex(u64 v) {
    char b[24];
    std::snprintf(b, sizeof b, "%llx", static_cast<unsigned long long>(v));
    return b;
}

bool is_mem(const ZydisDecodedOperand& o, i64 disp) {
    return o.type == ZYDIS_OPERAND_TYPE_MEMORY && o.mem.base != ZYDIS_REGISTER_RIP && o.mem.index == ZYDIS_REGISTER_NONE &&
           o.mem.disp.value == disp;
}

class Reader {
public:
    explicit Reader(const ScriptModule& m) : m_(m) {}

    std::optional<float> f32(u32 rva) const {
        const auto v = m_.read_u32_at_rva(rva);
        if (!v) return std::nullopt;
        return std::bit_cast<float>(*v);
    }

    std::optional<std::vector<Insn>> body(const std::string& name, std::string& why) const {
        const auto bytes = m_.function_body(name);
        const auto rva = m_.symbol_rva(name);
        if (!bytes.has_value() || !rva) {
            why = name + " has no bounds";
            return std::nullopt;
        }
        auto code = decode(bytes.value(), *rva);
        if (!code) why = name + " does not decode";
        return code;
    }

    // The clip wrapper: its window, read from the two `timelinestarttime + imm` sums and the
    // overridetime store, after the whole body matched a known skeleton.
    bool wrapper(TimelineClip& c, std::string& why) const {
        const auto code = body(c.proc, why);
        if (!code) return false;
        const auto node_rva = m_.symbol_rva(c.node_proc);
        if (!node_rva) {
            why = c.node_proc + " is absent";
            return false;
        }
        std::vector<i64> sums;
        std::optional<i64> override_imm;
        std::set<std::size_t> abstracted;
        bool calls_node = false;
        for (std::size_t k = 0; k < code->size(); ++k) {
            const Insn& i = (*code)[k];
            if (i.z.mnemonic == ZYDIS_MNEMONIC_CALL) {
                if (branch_target(i) != node_rva) {
                    why = c.proc + " calls something other than " + c.node_proc + " (the node body is inlined)";
                    return false;
                }
                calls_node = true;
            }
            if (i.z.mnemonic == ZYDIS_MNEMONIC_ADD && k > 0 && i.ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
                (*code)[k - 1].z.mnemonic == ZYDIS_MNEMONIC_MOV && is_mem((*code)[k - 1].ops[1], kTimelineStartDisp)) {
                sums.push_back(i.ops[1].imm.value.s);
                abstracted.insert(k);
            }
            if (i.z.mnemonic == ZYDIS_MNEMONIC_MOV && is_mem(i.ops[0], kOverrideTimeDisp) &&
                i.ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                override_imm = i.ops[1].imm.value.s;
                abstracted.insert(k);
            }
        }
        if (!calls_node && lift_kind_off("timeline_clip_store")) {
            why = c.proc + " never calls " + c.node_proc + " (the node body is inlined)";
            return false;
        }
        // a clip that sets a variable: its one store stands in the wrapper, once per place that calls the node
        for (std::size_t k = 1; k < code->size() && !calls_node; ++k) {
            const Insn &load = (*code)[k - 1], &store = (*code)[k];
            if (load.z.mnemonic == ZYDIS_MNEMONIC_MOV && is_mem(load.ops[1], kGraphDataDisp) && store.z.mnemonic == ZYDIS_MNEMONIC_MOV &&
                store.ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY && store.ops[0].mem.base == load.ops[0].reg.value &&
                store.ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                abstracted.insert(k);
            }
        }
        const u64 h = skeleton(*code, abstracted);
        if (calls_node ? !known(kWrapperSkeletons, h) : h != kStoreWrapperSkeleton) {
            why = c.proc + " wrapper skeleton " + hex(h) + " is not a known clip form (" + std::to_string(sums.size()) +
                  " sums, override " + (override_imm ? std::to_string(*override_imm) : std::string("zeroed")) + ")";
            return false;
        }
        // First sum: endtime = timelinestarttime + end; second: starttime = timelinestarttime + start. The
        // three values are rounded from frames one by one, so end - start can miss length by a microsecond.
        if (sums.size() > 2 || override_imm.value_or(0) < 0) {
            why = c.proc + " window is not two sums and a length";
            return false;
        }
        c.end_us = sums.empty() ? 0 : sums[0];
        c.start_us = sums.size() > 1 ? sums[1] : 0;
        c.length_us = override_imm.value_or(0);
        return true;
    }

    struct Sampler {
        std::optional<i64>   floats;          // the count a specialised copy scans
        std::optional<u32>   keys;            // the key table a copy with one caller holds itself; it takes none in rcx
        std::array<bool, 16> xmm_written{};
        std::array<bool, 16> gpr_written{};   // rax..r15
    };

    static int gpr_index(ZydisRegister r) {
        const ZydisRegister big = ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, r);
        return big >= ZYDIS_REGISTER_RAX && big <= ZYDIS_REGISTER_R15 ? static_cast<int>(big - ZYDIS_REGISTER_RAX) : -1;
    }
    // rax, rcx, rdx, r8-r11: what a call may leave changed.
    static bool volatile_gpr(int index) { return index <= 2 || (index >= 8 && index <= 11); }

    // The key table and float count of a sampler copy specialised for its one curve: it takes the table's
    // two ends as addresses of its own (keys and end) and scans until
    // it meets the end. Nullopt for a copy that reads its rcx argument.
    static std::optional<std::pair<u32, i64>> own_table(const std::vector<Insn>& code) {
        std::map<ZydisRegister, u32> address_in;
        std::optional<u32> end;
        bool rcx_written = false;
        for (const Insn& i : code) {
            for (u8 n = 0; n < i.z.operand_count; ++n) {
                const ZydisDecodedOperand& o = i.ops[n];
                const bool reads_reg = o.type == ZYDIS_OPERAND_TYPE_REGISTER && (o.actions & ZYDIS_OPERAND_ACTION_MASK_READ) &&
                                       gpr_index(o.reg.value) == 1;
                const bool reads_mem = o.type == ZYDIS_OPERAND_TYPE_MEMORY && (gpr_index(o.mem.base) == 1 || gpr_index(o.mem.index) == 1);
                if (!rcx_written && (reads_reg || reads_mem)) return std::nullopt;
            }
            const ZydisDecodedOperand& a = i.ops[0];
            const ZydisDecodedOperand& b = i.ops[1];
            if (a.type == ZYDIS_OPERAND_TYPE_REGISTER && (a.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) && gpr_index(a.reg.value) == 1) rcx_written = true;
            if (i.z.mnemonic == ZYDIS_MNEMONIC_LEA) {
                if (const auto to = rip_target(i, b)) address_in[a.reg.value] = *to;
            } else if (i.z.mnemonic == ZYDIS_MNEMONIC_CMP && b.type == ZYDIS_OPERAND_TYPE_REGISTER && address_in.contains(b.reg.value) && !end) {
                end = address_in[b.reg.value];
            }
        }
        if (!end || address_in.size() != 2) return std::nullopt;
        const u32 first = address_in.begin()->second == *end ? address_in.rbegin()->second : address_in.begin()->second;
        if (first >= *end || (*end - first) % (kKeyFloats * 4) != 0) return std::nullopt;
        return std::pair{first, static_cast<i64>(*end - first) / 4};
    }

    // The float count a copy of the sampler was specialised for (every call in the DLL passes the
    // same count, so the linker folded it into the scan bound; absent when the copy reads edx), and
    // the xmm registers it writes: the caller keeps the others live across the call.
    const Sampler& sampler_at(u32 rva) {
        if (const auto it = samplers_.find(rva); it != samplers_.end()) return it->second;
        Sampler out;
        out.xmm_written.fill(true);
        out.gpr_written.fill(true);
        std::optional<i64> floats;
        const auto end = m_.function_bounds().find(rva);
        const auto bytes = m_.bytes_at_rva(rva);
        std::optional<std::vector<Insn>> code;
        if (end != m_.function_bounds().end() && bytes && end->second > rva)
            code = decode(bytes->first(std::min<std::size_t>(bytes->size(), end->second - rva)), rva);
        bool reads_edx = false;
        if (code) {
            out.xmm_written.fill(false);
            out.gpr_written.fill(false);
            for (const Insn& i : *code) {
                for (u8 n = 0; n < i.z.operand_count; ++n) {
                    const ZydisDecodedOperand& o = i.ops[n];
                    if (o.type == ZYDIS_OPERAND_TYPE_REGISTER && (o.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) {
                        const ZydisRegister big = ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, o.reg.value);
                        if (big >= ZYDIS_REGISTER_ZMM0 && big <= ZYDIS_REGISTER_ZMM15)
                            out.xmm_written[static_cast<std::size_t>(big - ZYDIS_REGISTER_ZMM0)] = true;
                        if (const int g = gpr_index(o.reg.value); g >= 0) out.gpr_written[static_cast<std::size_t>(g)] = true;
                    }
                    if (o.type == ZYDIS_OPERAND_TYPE_REGISTER && (o.actions & ZYDIS_OPERAND_ACTION_MASK_READ) &&
                        ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, o.reg.value) == ZYDIS_REGISTER_RDX &&
                        o.visibility == ZYDIS_OPERAND_VISIBILITY_EXPLICIT)
                        reads_edx = true;
                }
                if (!floats && i.z.mnemonic == ZYDIS_MNEMONIC_CMP && i.ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
                    i.ops[1].imm.value.s > 0)
                    floats = i.ops[1].imm.value.s;
            }
            if (reads_edx) floats.reset();
            out.floats = floats;
            if (const auto table = own_table(*code)) {
                out.keys = table->first;
                out.floats = table->second;
            }
        }
        return samplers_.emplace(rva, out).first->second;
    }

    // The node body's curve samples: each address of keys in rcx, then a call to a sampler, the clamp
    // range in xmm2/xmm3, and the frame scale the elapsed time is multiplied and divided by.
    bool curves(TimelineClip& c, std::string& why) {
        const auto code = body(c.node_proc, why);
        if (!code) return false;
        std::array<std::optional<float>, 16> xmm{};
        std::optional<u32> rcx_keys;
        std::optional<i64> edx;
        std::array<std::optional<i64>, 16> gpr{};   // integer registers holding a known constant
        std::optional<float> fps, scale;
        const auto sampler = m_.symbol_rva(kSampler);
        const auto xmm_index = [](ZydisRegister r) {
            return r >= ZYDIS_REGISTER_XMM0 && r <= ZYDIS_REGISTER_XMM15 ? static_cast<int>(r - ZYDIS_REGISTER_XMM0) : -1;
        };
        for (const Insn& i : *code) {
            const ZydisDecodedOperand& a = i.ops[0];
            const ZydisDecodedOperand& b = i.ops[1];
            const int xa = a.type == ZYDIS_OPERAND_TYPE_REGISTER ? xmm_index(a.reg.value) : -1;
            const int xb = b.type == ZYDIS_OPERAND_TYPE_REGISTER ? xmm_index(b.reg.value) : -1;
            const ZydisMnemonic m = i.z.mnemonic;
            if (m == ZYDIS_MNEMONIC_CALL) {
                const auto to = branch_target(i);
                if (to && sampler && *to == *sampler) {
                    const Sampler& sm = sampler_at(*to);
                    if (sm.keys) rcx_keys = sm.keys;
                    const std::optional<i64> floats = edx && !sm.keys ? edx : sm.floats;
                    if (!rcx_keys || !xmm[2] || !xmm[3] || !floats || *floats <= 0 || *floats % kKeyFloats != 0) {
                        why = c.node_proc + " samples a curve whose " +
                              (!rcx_keys ? "key table is read at run time, not held in the script"
                               : !xmm[2] || !xmm[3]
                                   ? "clamp is not a constant"
                                   : "key count is not a constant");
                        return false;
                    }
                    const auto keys = static_cast<std::size_t>(*floats / kKeyFloats);
                    TimelineCurve curve{i.rva, *rcx_keys, *xmm[2], *xmm[3], {}};
                    for (std::size_t k = 0; k < keys; ++k) {
                        std::array<float, kKeyFloats> f{};
                        for (int q = 0; q < kKeyFloats; ++q) {
                            const auto v = f32(*rcx_keys + static_cast<u32>((k * kKeyFloats + q) * 4));
                            if (!v) {
                                why = c.node_proc + " key table at " + hex(*rcx_keys) + " has no bytes on disk";
                                return false;
                            }
                            f[static_cast<std::size_t>(q)] = *v;
                        }
                        curve.keys.push_back({f[0], f[1], f[2], f[3], f[4], f[5]});
                    }
                    c.curves.push_back(std::move(curve));
                    // xmm6-15 are callee-saved: a sampler that writes them restores them before it returns.
                    for (int r = 0; r < 6; ++r)
                        if (sm.xmm_written[static_cast<std::size_t>(r)]) xmm[static_cast<std::size_t>(r)].reset();
                    for (int r = 0; r < 16; ++r)
                        if (volatile_gpr(r) && sm.gpr_written[static_cast<std::size_t>(r)]) gpr[static_cast<std::size_t>(r)].reset();
                } else {
                    for (int r = 0; r < 6; ++r) xmm[static_cast<std::size_t>(r)].reset();
                    for (int r = 0; r < 16; ++r)
                        if (volatile_gpr(r)) gpr[static_cast<std::size_t>(r)].reset();
                }
                rcx_keys.reset();
                edx.reset();
                continue;
            }
            if (m == ZYDIS_MNEMONIC_MOV && a.type == ZYDIS_OPERAND_TYPE_REGISTER && a.reg.value == ZYDIS_REGISTER_EDX &&
                b.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                edx = b.imm.value.s;
                gpr[2] = edx;
                continue;
            }
            // A constant added to a zeroed register: a key count built from a zeroed register.
            const int ga = a.type == ZYDIS_OPERAND_TYPE_REGISTER ? gpr_index(a.reg.value) : -1;
            if (ga >= 0 && m == ZYDIS_MNEMONIC_XOR && b.type == ZYDIS_OPERAND_TYPE_REGISTER && b.reg.value == a.reg.value) {
                gpr[static_cast<std::size_t>(ga)] = 0;
                if (ga == 2) edx = 0;
                continue;
            }
            if (m == ZYDIS_MNEMONIC_LEA && a.type == ZYDIS_OPERAND_TYPE_REGISTER && a.reg.value == ZYDIS_REGISTER_EDX &&
                b.mem.index == ZYDIS_REGISTER_NONE && gpr_index(b.mem.base) >= 0 && gpr[static_cast<std::size_t>(gpr_index(b.mem.base))]) {
                edx = *gpr[static_cast<std::size_t>(gpr_index(b.mem.base))] + b.mem.disp.value;
                gpr[2] = edx;
                continue;
            }
            if (m == ZYDIS_MNEMONIC_LEA && a.type == ZYDIS_OPERAND_TYPE_REGISTER && a.reg.value == ZYDIS_REGISTER_RCX) {
                rcx_keys = rip_target(i, b);
                gpr[1].reset();
                continue;
            }
            if (xa >= 0 && (m == ZYDIS_MNEMONIC_MULSS || m == ZYDIS_MNEMONIC_DIVSS) && (rip_target(i, b) || xb >= 0)) {
                (m == ZYDIS_MNEMONIC_MULSS ? fps : scale) = xb >= 0 ? xmm[static_cast<std::size_t>(xb)] : f32(*rip_target(i, b));
                xmm[static_cast<std::size_t>(xa)].reset();
                continue;
            }
            if (xa >= 0 && m == ZYDIS_MNEMONIC_MOVSS && rip_target(i, b)) {
                xmm[static_cast<std::size_t>(xa)] = f32(*rip_target(i, b));
                continue;
            }
            if (xa >= 0 && xb == xa && (m == ZYDIS_MNEMONIC_XORPS || m == ZYDIS_MNEMONIC_PXOR)) {
                xmm[static_cast<std::size_t>(xa)] = 0.0f;
                continue;
            }
            if (xa >= 0 && xb >= 0 && (m == ZYDIS_MNEMONIC_MOVAPS || m == ZYDIS_MNEMONIC_MOVSS)) {
                xmm[static_cast<std::size_t>(xa)] = xmm[static_cast<std::size_t>(xb)];
                continue;
            }
            for (u8 n = 0; n < i.z.operand_count; ++n) {
                const ZydisDecodedOperand& o = i.ops[n];
                if (o.type != ZYDIS_OPERAND_TYPE_REGISTER || !(o.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) continue;
                const ZydisRegister big = ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, o.reg.value);
                if (big == ZYDIS_REGISTER_RCX) rcx_keys.reset();
                if (big == ZYDIS_REGISTER_RDX) edx.reset();
                if (const int g = gpr_index(o.reg.value); g >= 0) gpr[static_cast<std::size_t>(g)].reset();
                const int x = xmm_index(o.reg.value) >= 0 ? xmm_index(o.reg.value)
                              : (big >= ZYDIS_REGISTER_ZMM0 && big <= ZYDIS_REGISTER_ZMM15 ? static_cast<int>(big - ZYDIS_REGISTER_ZMM0) : -1);
                if (x >= 0) xmm[static_cast<std::size_t>(x)].reset();
            }
        }
        if (!c.curves.empty()) {
            if (!fps || !scale || *scale != 1e6f || *fps <= 0.0f) {
                why = c.node_proc + " samples curves without a frame scale of fps / 1e6";
                return false;
            }
            c.frames_per_second = *fps;
        }
        return true;
    }

private:
    const ScriptModule& m_;
    std::unordered_map<u32, Sampler> samplers_;
};

}  // namespace

TimelineLift lift_timeline_clips(const ScriptModule& m) {
    static constexpr std::string_view kPrefix = "execute_timeline_";
    TimelineLift out;
    Reader r(m);
    std::vector<std::pair<u64, std::string>> procs;
    for (const auto& [name, rva] : m.symbols()) {
        if (!name.starts_with(kPrefix) || name.ends_with("_node")) continue;
        u64 id = 0;
        const char* digits = name.data() + kPrefix.size();
        const auto [end, ec] = std::from_chars(digits, name.data() + name.size(), id, 16);
        if (ec != std::errc{} || end != name.data() + name.size()) {
            out.refused.emplace_back(name, "the clip name holds no hexadecimal node id");
            continue;
        }
        procs.emplace_back(id, name);
    }
    std::sort(procs.begin(), procs.end());
    for (const auto& [id, name] : procs) {
        TimelineClip c;
        c.id = id;
        c.proc = name;
        c.node_proc = name + "_node";
        std::string why;
        if (r.wrapper(c, why) && r.curves(c, why)) out.clips.push_back(std::move(c));
        else out.refused.emplace_back(name, why);
    }
    return out;
}

std::vector<std::string> timeline_clip_rows(const TimelineLift& lift) {
    std::vector<std::string> rows;
    char b[96];
    for (const TimelineClip& c : lift.clips) {
        std::snprintf(b, sizeof b, "\t%lld\t%lld\t%lld\t%g\t%zu", static_cast<long long>(c.start_us), static_cast<long long>(c.end_us),
                      static_cast<long long>(c.length_us),
                      c.frames_per_second, c.curves.size());
        rows.push_back("clip\t" + hex(c.id) + b);
        for (std::size_t k = 0; k < c.curves.size(); ++k) {
            const TimelineCurve& cv = c.curves[k];
            std::snprintf(b, sizeof b, "\t%zu\t%g\t%g", k, cv.lo, cv.hi);
            std::string row = "curve\t" + hex(c.id) + b;
            for (const TimelineKey& key : cv.keys) {
                std::snprintf(b, sizeof b, "\t%g,%g,%g,%g,%g,%g", key.frame, key.value, key.in_frame, key.in_value, key.out_frame,
                              key.out_value);
                row += b;
            }
            rows.push_back(std::move(row));
        }
    }
    for (const auto& [proc, why] : lift.refused) rows.push_back("refused\t" + proc + "\t" + why);
    return rows;
}

std::string curve_body(const TimelineCurve& c) {
    char b[24];
    const auto bits = [&](float v) {
        std::snprintf(b, sizeof b, "%x", std::bit_cast<u32>(v));
        return std::string(b);
    };
    std::string s = std::string(kCurveSourcePrefix) + bits(c.lo) + "," + bits(c.hi);
    for (const TimelineKey& k : c.keys) {
        s += ";" + bits(k.frame) + "," + bits(k.value) + "," + bits(k.in_frame) + "," + bits(k.in_value) + "," + bits(k.out_frame) +
             "," + bits(k.out_value);
    }
    return s;
}

std::optional<TimelineCurve> parse_curve_body(std::string_view body) {
    if (!body.starts_with(kCurveSourcePrefix)) return std::nullopt;
    body.remove_prefix(kCurveSourcePrefix.size());
    std::vector<float> floats;
    std::vector<std::size_t> group_sizes{0};
    for (std::size_t at = 0; at <= body.size();) {
        const std::size_t end = std::min(body.find_first_of(",;", at), body.size());
        u32 v = 0;
        const auto [p, ec] = std::from_chars(body.data() + at, body.data() + end, v, 16);
        if (ec != std::errc{} || p != body.data() + end || end == at) return std::nullopt;
        floats.push_back(std::bit_cast<float>(v));
        ++group_sizes.back();
        if (end < body.size() && body[end] == ';') group_sizes.push_back(0);
        at = end + 1;
    }
    if (group_sizes.size() < 2 || group_sizes.front() != 2) return std::nullopt;
    for (std::size_t g = 1; g < group_sizes.size(); ++g) {
        if (group_sizes[g] != kKeyFloats) return std::nullopt;
    }
    TimelineCurve c;
    c.lo = floats[0];
    c.hi = floats[1];
    for (std::size_t i = 2; i < floats.size(); i += kKeyFloats) {
        c.keys.push_back({floats[i], floats[i + 1], floats[i + 2], floats[i + 3], floats[i + 4], floats[i + 5]});
    }
    return c;
}

std::vector<std::string> carry_timeline_clips(ScriptGraph& g, const TimelineLift& lift) {
    std::vector<std::string> problems;
    for (const auto& [proc, why] : lift.refused) problems.push_back("timeline clip not read: " + why);
    for (const TimelineClip& clip : lift.clips) {
        const auto node = std::find_if(g.nodes.begin(), g.nodes.end(), [&](const NodeInstance& n) { return n.id.raw == clip.id; });
        if (node == g.nodes.end()) {
            problems.push_back("timeline clip " + hex64(clip.id) + " has no node in the lifted graph");
            continue;
        }
        std::vector<std::pair<ExpressionRoot*, const TimelineCurve*>> fed_by;
        std::string why;
        for (const TimelineCurve& curve : clip.curves) {
            char source[32];
            std::snprintf(source, sizeof source, "curve:%x", curve.call);
            std::vector<ExpressionRoot*> fed;
            for (ExpressionRoot& r : g.expression_roots) {
                if (r.body == source) fed.push_back(&r);
            }
            if (fed.size() != 1 || fed.front()->dst.node != node->id) {
                why = "timeline clip " + hex64(clip.id) + ": the curve sampled at " + source + " feeds " + std::to_string(fed.size()) +
                      " inputs" + (fed.size() == 1 ? " of another node" : "") + ", not one input of the clip's node";
                break;
            }
            fed_by.emplace_back(fed.front(), &curve);
        }
        if (!why.empty()) {
            problems.push_back(std::move(why));
            continue;
        }
        for (const auto& [root, curve] : fed_by) root->body = curve_body(*curve);
        const std::pair<std::string_view, u64> window[] = {
            {kClipStartPort, static_cast<u64>(clip.start_us)},
            {kClipEndPort, static_cast<u64>(clip.end_us)},
            {kClipLengthPort, static_cast<u64>(clip.length_us)},
            {kClipFpsPort, u64{std::bit_cast<u32>(clip.frames_per_second)}},
        };
        for (const auto& [port, bits] : window) node->port_values.emplace_back(std::string(port), ConstValue{false, bits});
    }
    return problems;
}

}  // namespace echo::script
