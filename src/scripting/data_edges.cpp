#include <echo/scripting/op_lift.hpp>
#include <echo/scripting/data_edges.hpp>
#include <echo/scripting/timeline_clips.hpp>
#include <echo/scripting/script_module.hpp>

#include <echo/scripting/const_overlay.hpp>
#include <echo/scripting/lift_stop.hpp>
#include <echo/scripting/lift_switches.hpp>

#include "body_frames.hpp"

#include <Zydis.h>

#include <algorithm>
#include <array>
#include <functional>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <set>
#include <span>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace echo::script {
namespace {

struct Malformed {};

u16 le16(std::span<const u8> b, std::size_t o) {
    if (o + 2 > b.size()) throw Malformed{};
    return static_cast<u16>(b[o] | (b[o + 1] << 8));
}

u32 le32(std::span<const u8> b, std::size_t o) {
    if (o + 4 > b.size()) throw Malformed{};
    return static_cast<u32>(b[o]) | static_cast<u32>(b[o + 1]) << 8 | static_cast<u32>(b[o + 2]) << 16 |
           static_cast<u32>(b[o + 3]) << 24;
}

u64 le64(std::span<const u8> b, std::size_t o) {
    return static_cast<u64>(le32(b, o)) | static_cast<u64>(le32(b, o + 4)) << 32;
}

// A CodeView numeric leaf; advances `o` past it.
i64 numeric(std::span<const u8> b, std::size_t& o) {
    const u16 v = le16(b, o);
    if (v < 0x8000) {
        o += 2;
        return v;
    }
    i64 out = 0;
    std::size_t n = 0;
    switch (v) {
    case 0x8000: if (o + 3 > b.size()) throw Malformed{}; out = static_cast<signed char>(b[o + 2]); n = 1; break;
    case 0x8001: out = static_cast<i16>(le16(b, o + 2)); n = 2; break;
    case 0x8002: out = le16(b, o + 2); n = 2; break;
    case 0x8003: out = static_cast<i32>(le32(b, o + 2)); n = 4; break;
    case 0x8004: out = le32(b, o + 2); n = 4; break;
    case 0x8009:
    case 0x800A: out = static_cast<i64>(le64(b, o + 2)); n = 8; break;
    default: throw Malformed{};
    }
    o += 2 + n;
    return out;
}

std::string cstr(std::span<const u8> b, std::size_t& o) {
    if (o > b.size()) throw Malformed{};
    const auto end = std::find(b.begin() + static_cast<std::ptrdiff_t>(o), b.end(), u8{0});
    if (end == b.end()) throw Malformed{};
    std::string s(b.begin() + static_cast<std::ptrdiff_t>(o), end);
    o = static_cast<std::size_t>(end - b.begin()) + 1;
    return s;
}

// Up to the first NUL, or the whole tail (a Python `split(b"\0")[0]`).
std::string name_at(std::span<const u8> b, std::size_t o) {
    if (o >= b.size()) return {};
    const auto end = std::find(b.begin() + static_cast<std::ptrdiff_t>(o), b.end(), u8{0});
    return std::string(b.begin() + static_cast<std::ptrdiff_t>(o), end);
}

std::string format_hex(const char* fmt, u32 v) {
    char buf[32];
    std::snprintf(buf, sizeof buf, fmt, v);
    return buf;
}

// ---- TPI ----------------------------------------------------------------------------------------

constexpr u16 kLfModifier = 0x1001, kLfPointer = 0x1002, kLfProcedure = 0x1008, kLfMFunction = 0x1009;
constexpr u16 kLfFieldList = 0x1203, kLfBitfield = 0x1205, kLfArray = 0x1503, kLfClass = 0x1504;
constexpr u16 kLfStructure = 0x1505, kLfUnion = 0x1506, kLfEnum = 0x1507, kLfMember = 0x150D;
constexpr u16 kLfStMember = 0x150E, kLfMethod = 0x150F, kLfNestType = 0x1510, kLfOneMethod = 0x1511;
constexpr u16 kLfEnumerate = 0x1502, kLfBClass = 0x1400, kLfVFuncTab = 0x1409, kLfIndex = 0x1404;

struct BasicType {
    const char* name;
    i64         size;
};

std::optional<BasicType> basic_type(u32 low) {
    switch (low) {
    case 0x00: return BasicType{"T_NOTYPE", 0};
    case 0x03: return BasicType{"void", 0};
    case 0x10: return BasicType{"char", 1};
    case 0x20: return BasicType{"uchar", 1};
    case 0x68: return BasicType{"int8", 1};
    case 0x69: return BasicType{"uint8", 1};
    case 0x70: return BasicType{"char", 1};
    case 0x71: return BasicType{"wchar", 2};
    case 0x11: return BasicType{"short", 2};
    case 0x21: return BasicType{"ushort", 2};
    case 0x72: return BasicType{"int16", 2};
    case 0x73: return BasicType{"uint16", 2};
    case 0x12: return BasicType{"long", 4};
    case 0x22: return BasicType{"ulong", 4};
    case 0x74: return BasicType{"int32", 4};
    case 0x75: return BasicType{"uint32", 4};
    case 0x13: return BasicType{"quad", 8};
    case 0x23: return BasicType{"uquad", 8};
    case 0x76: return BasicType{"int64", 8};
    case 0x77: return BasicType{"uint64", 8};
    case 0x40: return BasicType{"float", 4};
    case 0x41: return BasicType{"double", 8};
    case 0x30: return BasicType{"bool8", 1};
    case 0x31: return BasicType{"bool16", 2};
    default: return std::nullopt;
    }
}

struct TypeMember {
    i64         off{};
    std::string name;
    u32         ti{};
};

struct StructDef {
    u32                     ti{};
    i64                     size{};
    std::vector<TypeMember> members;
};

struct MemberInfo {
    std::string name;
    std::string tname;
    i64         size{};
};

class Tpi {
public:
    explicit Tpi(std::span<const u8> s) {
        try {
            const u32 header = le32(s, 4);
            begin_ = le32(s, 8);
            const u32 bytes = le32(s, 16);
            std::size_t o = header;
            const std::size_t end = static_cast<std::size_t>(header) + bytes;
            while (o < end && o + 4 <= s.size()) {
                const u16 len = le16(s, o);
                if (len < 2) break;
                const std::size_t body_end = std::min<std::size_t>(o + 2 + len, s.size());
                recs_.push_back({le16(s, o + 2), s.subspan(o + 4, body_end > o + 4 ? body_end - o - 4 : 0)});
                o += 2u + len;
            }
        } catch (Malformed) {
        }
        scan_structs();
    }

    const StructDef* find(const std::string& name) const {
        const auto it = structs_.find(name);
        return it == structs_.end() ? nullptr : &it->second;
    }

    std::string tname(u32 ti, int depth = 0) const {
        if (ti < 0x1000) {
            const std::optional<BasicType> b = basic_type(ti & 0xFF);
            std::string base = b ? std::string(b->name) : format_hex("T_%04x", ti);
            const u32 mode = (ti >> 8) & 0xF;
            if (mode == 4 || mode == 5 || mode == 6) base += "*";
            return base;
        }
        const Rec* r = rec(ti);
        if (depth > 6 || !r) return format_hex("ti_%x", ti);
        try {
            switch (r->kind) {
            case kLfStructure:
            case kLfClass:
            case kLfUnion:
            case kLfEnum: {
                const auto it = name_.find(ti);
                return it == name_.end() ? format_hex("ti_%x", ti) : it->second;
            }
            case kLfPointer: return tname(le32(r->body, 0), depth + 1) + "*";
            case kLfModifier: return tname(le32(r->body, 0), depth + 1);
            case kLfArray: {
                const u32 elem = le32(r->body, 0);
                i64 n = 0;
                try {
                    std::size_t p = 8;
                    n = numeric(r->body, p);
                } catch (Malformed) {
                }
                return tname(elem, depth + 1) + "[" + std::to_string(n) + "]";
            }
            case kLfBitfield: return tname(le32(r->body, 0), depth + 1) + ":bf";
            case kLfProcedure:
            case kLfMFunction: return "func";
            default: break;
            }
        } catch (Malformed) {
        }
        return format_hex("ti_%x", ti);
    }

    i64 tsize(u32 ti, int depth = 0) const {
        if (ti < 0x1000) {
            const u32 mode = (ti >> 8) & 0xF;
            if (mode == 4 || mode == 5 || mode == 6) return 8;
            const std::optional<BasicType> b = basic_type(ti & 0xFF);
            return b ? b->size : 0;
        }
        const Rec* r = rec(ti);
        if (depth > 6 || !r) return 0;
        try {
            switch (r->kind) {
            case kLfStructure:
            case kLfClass:
            case kLfUnion: {
                // A forward reference carries size 0: resolve by name to the complete definition.
                const auto nm = name_.find(ti);
                if (nm != name_.end()) {
                    const StructDef* d = find(nm->second);
                    if (d && d->size) return d->size;
                }
                const auto sz = size_.find(ti);
                return sz == size_.end() ? 0 : sz->second;
            }
            case kLfPointer: return 8;
            case kLfModifier: return tsize(le32(r->body, 0), depth + 1);
            case kLfArray: {
                std::size_t p = 8;
                try {
                    return numeric(r->body, p);
                } catch (Malformed) {
                    return 0;
                }
            }
            case kLfEnum: return 4;
            default: return 0;
            }
        } catch (Malformed) {
        }
        return 0;
    }

    // offset -> member, the later member winning a shared offset (unions, bitfields).
    const std::map<i64, MemberInfo>& struct_map(const std::string& name) const {
        const auto cached = maps_.find(name);
        if (cached != maps_.end()) return cached->second;
        std::map<i64, MemberInfo> out;
        if (const StructDef* d = find(name)) {
            for (const TypeMember& m : d->members) out[m.off] = MemberInfo{m.name, tname(m.ti), tsize(m.ti)};
        }
        return maps_.emplace(name, std::move(out)).first->second;
    }

private:
    struct Rec {
        u16                 kind{};
        std::span<const u8> body;
    };

    const Rec* rec(u32 ti) const {
        if (ti < begin_ || ti - begin_ >= recs_.size()) return nullptr;
        return &recs_[ti - begin_];
    }

    std::vector<TypeMember> field_members(u32 fl) const {
        std::vector<TypeMember> out;
        const Rec* r = rec(fl);
        if (!r || r->kind != kLfFieldList) return out;
        const std::span<const u8> b = r->body;
        std::size_t o = 0;
        while (o + 4 <= b.size()) {
            bool known = true;
            try {
                const u16 leaf = le16(b, o);
                std::size_t p = o + 8;
                switch (leaf) {
                case kLfMember: {
                    const u32 ti = le32(b, o + 4);
                    const i64 off = numeric(b, p);
                    std::string nm = cstr(b, p);
                    out.push_back({off, std::move(nm), ti});
                    o = p;
                    break;
                }
                case kLfStMember:
                case kLfNestType:
                case kLfMethod: cstr(b, p); o = p; break;
                case kLfBClass: numeric(b, p); o = p; break;
                case kLfVFuncTab:
                case kLfIndex: o += 8; break;
                case kLfOneMethod: {
                    const u32 kind = (le16(b, o + 2) >> 2) & 7;
                    if (kind == 4 || kind == 6) p += 4;   // introducing virtual: a vtable offset follows
                    cstr(b, p);
                    o = p;
                    break;
                }
                case kLfEnumerate:
                    p = o + 4;
                    numeric(b, p);
                    cstr(b, p);
                    o = p;
                    break;
                default: known = false; break;
                }
            } catch (Malformed) {
                break;
            }
            if (!known) break;
            while (o < b.size() && b[o] >= 0xF0) ++o;
        }
        return out;
    }

    void scan_structs() {
        for (std::size_t k = 0; k < recs_.size(); ++k) {
            const Rec& r = recs_[k];
            if (r.kind != kLfStructure && r.kind != kLfClass && r.kind != kLfUnion) continue;
            const u32 ti = begin_ + static_cast<u32>(k);
            u16 prop = 0;
            u32 fl = 0;
            i64 size = 0;
            std::string nm;
            try {
                prop = le16(r.body, 2);
                fl = le32(r.body, 4);
                std::size_t p = r.kind == kLfUnion ? 8 : 16;
                size = numeric(r.body, p);
                nm = cstr(r.body, p);
            } catch (Malformed) {
                continue;
            }
            size_[ti] = size;
            name_[ti] = nm;
            if (prop & 0x80) continue;   // forward reference
            std::vector<TypeMember> mem = field_members(fl);
            const auto it = structs_.find(nm);
            if (it == structs_.end() || !mem.empty()) structs_[nm] = StructDef{ti, size, std::move(mem)};
        }
    }

    u32                                        begin_{};
    std::vector<Rec>                           recs_;
    std::unordered_map<u32, std::string>       name_;
    std::unordered_map<u32, i64>               size_;
    std::unordered_map<std::string, StructDef> structs_;
    mutable std::unordered_map<std::string, std::map<i64, MemberInfo>> maps_;
};

// ---- frame map: S_REGREL32 locals per procedure ------------------------------------------------

constexpr u16 kCvRsp = 335;

struct FrameMember {
    i64         off{};
    std::string name;
    std::string tname;
    i64         size{};
    auto operator<=>(const FrameMember&) const = default;
};

struct FrameLocal {
    std::string              name;
    i64                      off{};
    u16                      reg{};
    std::string              tname;
    i64                      size{};
    std::vector<FrameMember> members;   // sorted

    const FrameMember* member_at(i64 delta) const {
        const FrameMember* best = nullptr;
        for (const FrameMember& m : members) {
            if (m.off <= delta && (m.size == 0 || delta < m.off + m.size) && (!best || m.off > best->off)) best = &m;
        }
        if (!best) {
            for (const FrameMember& m : members) {
                if (m.off <= delta && (!best || m.off > best->off)) best = &m;
            }
        }
        return best;
    }
};

// The bytes of a class's output an accessor port fills: the member it names, or one lane of a vector
// member for a `<member>_<lane>` port (EXTERNALSCRIPTREAL3EXPRESSION's output_x is output.x).
struct PortBytes {
    std::string member;
    i64         at = 0;
    i64         size = 0;
    bool        lane = false;
};

const TypeMember* member_named(const Tpi& tpi, const std::string& cls, const std::string& name) {
    const StructDef* d = tpi.find(cls);
    if (d == nullptr) return nullptr;
    for (const TypeMember& tm : d->members)
        if (tm.name == name) return &tm;
    return nullptr;
}

std::optional<PortBytes> port_bytes(const Tpi& tpi, const std::string& cls, const std::string& port) {
    if (const TypeMember* tm = member_named(tpi, cls, port)) return PortBytes{port, 0, tpi.tsize(tm->ti), false};
    const std::size_t sep = port.rfind('_');
    if (sep == std::string::npos || sep == 0 || lift_kind_off("data_vector_lane_pull")) return std::nullopt;
    const std::string member = port.substr(0, sep);
    const TypeMember* vec = member_named(tpi, cls, member);
    if (vec == nullptr) return std::nullopt;
    const TypeMember* lane = member_named(tpi, tpi.tname(vec->ti), port.substr(sep + 1));
    if (lane == nullptr) return std::nullopt;
    return PortBytes{member, lane->off, tpi.tsize(lane->ti), true};
}

// {byte offset: size} of each lane of a class's vector member
std::map<i64, i64> member_lanes(const Tpi& tpi, const std::string& cls, const std::string& member) {
    std::map<i64, i64> lanes;
    if (const TypeMember* vec = member_named(tpi, cls, member)) {
        if (const StructDef* d = tpi.find(tpi.tname(vec->ti)))
            for (const TypeMember& tm : d->members) lanes[tm.off] = tpi.tsize(tm.ti);
    }
    return lanes;
}

std::unordered_map<std::string, std::vector<FrameLocal>> read_frames(const ScriptModule& m, const Tpi& tpi) {
    std::unordered_map<std::string, std::vector<FrameLocal>> out;
    for (const u32 si : m.module_streams()) {
        const std::span<const u8> b = m.pdb_stream(si);
        std::vector<FrameLocal>* cur = nullptr;
        std::size_t o = 4;
        while (o + 4 <= b.size()) {
            const u16 len = le16(b, o);
            const u16 kind = le16(b, o + 2);
            if (len < 2) break;
            const std::span<const u8> body =
                b.subspan(o + 4, std::min<std::size_t>(o + 2 + len, b.size()) - std::min(o + 4, b.size()));
            if ((kind == 0x1110 || kind == 0x110F) && body.size() >= 35) {
                std::vector<FrameLocal>& fm = out[name_at(body, 35)];
                fm.clear();
                cur = &fm;
            } else if (kind == 0x0006) {
                cur = nullptr;
            } else if (kind == 0x1111 && cur && body.size() >= 10) {
                FrameLocal l;
                l.off = static_cast<i32>(le32(body, 0));
                const u32 ti = le32(body, 4);
                l.reg = le16(body, 8);
                l.name = name_at(body, 10);
                l.tname = tpi.tname(ti);
                l.size = tpi.tsize(ti);
                if (const StructDef* d = tpi.find(l.tname)) {
                    for (const TypeMember& tm : d->members)
                        l.members.push_back({tm.off, tm.name, tpi.tname(tm.ti), tpi.tsize(tm.ti)});
                    std::sort(l.members.begin(), l.members.end());
                }
                cur->push_back(std::move(l));
            }
            o += 2u + len;
        }
    }
    return out;
}

// ---- abstract values ----------------------------------------------------------------------------

class Interner {
public:
    i32 id(const std::string& s) {
        const auto [it, fresh] = ids_.try_emplace(s, static_cast<i32>(strs_.size()));
        if (fresh) strs_.push_back(s);
        return it->second;
    }
    const std::string& str(i32 id) const { return strs_[static_cast<std::size_t>(id)]; }
    std::string opt(i32 id) const { return id < 0 ? std::string("-") : strs_[static_cast<std::size_t>(id)]; }

private:
    std::unordered_map<std::string, i32> ids_;
    std::vector<std::string>             strs_;
};

// The origin of one frame byte.
enum class TK : u8 { None, Conflict, Port, Var, Imm, Rdata, Expr, Derived, Addr };
struct Tag {
    TK   k = TK::None;
    bool idx = false;            // Rdata read by an indexed copy loop: one RVA for every byte
    i32  s1 = -1, s2 = -1, s3 = -1;   // Port: local, class, member (-1 none). Var/Expr: name. Derived: set
    i64  a = 0, b = 0;           // Port: delta. Var: delta. Imm/Expr/Derived: byte q. Rdata: rva, q. Addr: fref, q
    u64  v = 0;                  // Imm value
    u32  n = 0;                  // Imm width
    bool operator==(const Tag&) const = default;
};

enum class VK : u8 { None, Fref, Sptr, Retbuf, Imm, Load, Derived, Eret, Rip, Fsel, Sdelta, Fdelta };
enum : i32 { kSptrData = 0, kSptrGraph = 1, kSptrThread = 2 };
struct Val {
    VK               k = VK::None;
    i64              a = 0, b = 0;   // Fref: offset. Rip: rva. Fsel: both arms. Sptr: offset. Sdelta: offset, frame. Fdelta: frame, offset
    u64              v = 0;          // Imm
    u32              n = 0;          // Imm width
    i32              s = -1;         // Sptr kind, Derived set, Eret name, Fsel local
    std::vector<Tag> load;
    bool operator==(const Val&) const = default;
};

Val fref(i64 off) { return Val{VK::Fref, off}; }

constexpr int kRax = 0, kRcx = 2, kRdx = 3, kRsp = 7, kR8 = 8, kR9 = 9, kXmm0 = 16;
constexpr std::array<int, 13> kVolatile{0, 2, 3, 8, 9, 10, 11, 16, 17, 18, 19, 20, 21};

// Registers keyed like the Python dict: 32 named slots, the `__flags` pseudo-register, and the slot an
// unmapped register name (Python's None key) lands in. The last two vanish at a join.
struct Regs {
    std::array<Val, 32> r;
    std::optional<Val>  flags;
    std::optional<Val>  unnamed;
    u32                 apart_cmp = 0;   // rva of a cmp of a frame address with a graph pointer: never equal
    bool operator==(const Regs&) const = default;

    Val get(int i) const {
        if (i >= 0) return r[static_cast<std::size_t>(i)];
        return unnamed ? *unnamed : Val{};
    }
    void set(int i, Val v) {
        if (i >= 0) r[static_cast<std::size_t>(i)] = std::move(v);
        else unnamed = std::move(v);
    }
};

using Mem = std::map<i64, Tag>;

int reg_index(ZydisRegister reg) {
    if (reg >= ZYDIS_REGISTER_XMM0 && reg <= ZYDIS_REGISTER_XMM15) return kXmm0 + (reg - ZYDIS_REGISTER_XMM0);
    switch (ZydisRegisterGetClass(reg)) {
    case ZYDIS_REGCLASS_GPR8:
    case ZYDIS_REGCLASS_GPR16:
    case ZYDIS_REGCLASS_GPR32:
    case ZYDIS_REGCLASS_GPR64: break;
    default: return -1;
    }
    switch (ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, reg)) {
    case ZYDIS_REGISTER_RAX: return 0;
    case ZYDIS_REGISTER_RBX: return 1;
    case ZYDIS_REGISTER_RCX: return 2;
    case ZYDIS_REGISTER_RDX: return 3;
    case ZYDIS_REGISTER_RSI: return 4;
    case ZYDIS_REGISTER_RDI: return 5;
    case ZYDIS_REGISTER_RBP: return 6;
    case ZYDIS_REGISTER_RSP: return 7;
    case ZYDIS_REGISTER_R8: return 8;
    case ZYDIS_REGISTER_R9: return 9;
    case ZYDIS_REGISTER_R10: return 10;
    case ZYDIS_REGISTER_R11: return 11;
    case ZYDIS_REGISTER_R12: return 12;
    case ZYDIS_REGISTER_R13: return 13;
    case ZYDIS_REGISTER_R14: return 14;
    case ZYDIS_REGISTER_R15: return 15;
    default: return -1;
    }
}

// ---- decoded instructions -----------------------------------------------------------------------

struct Op {
    enum Type : u8 { None, Reg, Mem, Imm } type = None;
    int  reg = -1;          // Reg: register slot
    ZydisRegister raw_reg = ZYDIS_REGISTER_NONE;
    bool has_base = false, base_rip = false, has_index = false;
    int  base = -1, index = -1;
    i64  disp = 0;
    u64  imm = 0;           // branch and call targets are absolute RVAs
    u32  size = 0;          // bytes
    bool write = false;
};

struct Insn {
    u32             rva{};
    u32             end{};   // rva + length
    std::string     mn;
    std::vector<Op> ops;
    bool            jump{};
    bool            ret{};
};

std::vector<Insn> decode(std::span<const u8> code, u32 rva) {
    ZydisDecoder dec;
    ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
    std::vector<Insn> out;
    std::size_t off = 0;
    ZydisDecodedInstruction zi;
    ZydisDecodedOperand zo[ZYDIS_MAX_OPERAND_COUNT];
    while (off < code.size() &&
           ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, code.data() + off, code.size() - off, &zi, zo))) {
        Insn in;
        in.rva = rva + static_cast<u32>(off);
        in.end = in.rva + zi.length;
        in.mn = ZydisMnemonicGetString(zi.mnemonic);
        in.jump = zi.meta.category == ZYDIS_CATEGORY_COND_BR || zi.meta.category == ZYDIS_CATEGORY_UNCOND_BR;
        in.ret = zi.mnemonic == ZYDIS_MNEMONIC_RET;
        for (u8 k = 0; k < zi.operand_count_visible; ++k) {
            const ZydisDecodedOperand& z = zo[k];
            Op op;
            op.size = z.size / 8;
            op.write = (z.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0;
            if (z.type == ZYDIS_OPERAND_TYPE_REGISTER) {
                op.type = Op::Reg;
                op.raw_reg = z.reg.value;
                op.reg = reg_index(z.reg.value);
            } else if (z.type == ZYDIS_OPERAND_TYPE_MEMORY) {
                op.type = Op::Mem;
                op.has_base = z.mem.base != ZYDIS_REGISTER_NONE;
                op.base_rip = z.mem.base == ZYDIS_REGISTER_RIP;
                op.base = reg_index(z.mem.base);
                op.has_index = z.mem.index != ZYDIS_REGISTER_NONE;
                op.index = reg_index(z.mem.index);
                op.disp = z.mem.disp.value;
            } else if (z.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                op.type = Op::Imm;
                if (z.imm.is_relative) {
                    ZyanU64 abs = 0;
                    ZydisCalcAbsoluteAddress(&zi, &z, in.rva, &abs);
                    op.imm = abs & 0xFFFFFFFFu;
                } else {
                    // At the instruction's operand width, as capstone reports it: a qword store of imm32 -1
                    // is all ones, a dword store of it is 0xFFFFFFFF.
                    op.imm = z.imm.value.u;
                    if (zi.operand_width > 0 && zi.operand_width < 64) op.imm &= (u64{1} << zi.operand_width) - 1;
                }
            }
            in.ops.push_back(op);
        }
        if (zi.mnemonic == ZYDIS_MNEMONIC_LEA && in.ops.size() == 2) in.ops[1].size = in.ops[0].size;
        out.push_back(std::move(in));
        off += zi.length;
    }
    return out;
}

std::optional<std::pair<i64, i64>> unwind_alloc(const ScriptModule& m, u32 unwind_rva) {
    const std::optional<std::span<const u8>> head = m.bytes_at_rva(unwind_rva);
    if (!head || head->size() < 4) return std::nullopt;
    const u8 ver_flags = (*head)[0], size_prolog = (*head)[1], count = (*head)[2];
    if ((ver_flags & 7) != 1) return std::nullopt;
    if (head->size() < 4 + 2 * static_cast<std::size_t>(count)) return std::nullopt;
    const std::span<const u8> codes = head->subspan(4);
    i64 total = 0;
    std::size_t i = 0;
    try {
        while (i < count) {
            const u8 op = codes[2 * i + 1] & 0xF, info = codes[2 * i + 1] >> 4;
            switch (op) {
            case 0: total += 8; i += 1; break;                                  // PUSH_NONVOL
            case 1:                                                             // ALLOC_LARGE
                if (info == 0) {
                    total += static_cast<i64>(le16(codes, 2 * (i + 1))) * 8;
                    i += 2;
                } else {
                    total += le32(codes, 2 * (i + 1));
                    i += 3;
                }
                break;
            case 2: total += info * 8 + 8; i += 1; break;                       // ALLOC_SMALL
            case 3: i += 1; break;                                              // SET_FPREG
            case 4: case 8: i += 2; break;                                      // SAVE_NONVOL, SAVE_XMM128
            case 5: case 9: i += 3; break;                                      // ..._FAR
            case 10: total += info ? 40 : 32; i += 1; break;                    // PUSH_MACHFRAME
            default: return std::nullopt;
            }
        }
    } catch (Malformed) {
        return std::nullopt;
    }
    return std::pair<i64, i64>{total, size_prolog};
}

// No UNWIND_INFO (leaf thunks): the leading run of pushes and stack adjustments is the whole prologue.
// The register slots a leaf procedure writes, every operand counted (implicit ones too); nullopt when
// it calls, jumps outside its bounds or does not decode whole, since then any register may change.
// `callee` answers for the target of a direct call inside the code; none: any call ends the scan.
std::optional<std::array<bool, 32>> leaf_writes(std::span<const u8> code, u32 rva,
                                                const std::function<std::optional<std::array<bool, 32>>(u32)>& callee) {
    ZydisDecoder dec;
    ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
    std::array<bool, 32> written{};
    std::size_t off = 0;
    ZydisDecodedInstruction zi;
    ZydisDecodedOperand zo[ZYDIS_MAX_OPERAND_COUNT];
    while (off < code.size()) {
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, code.data() + off, code.size() - off, &zi, zo))) return std::nullopt;
        if (zi.meta.category == ZYDIS_CATEGORY_SYSCALL) return std::nullopt;
        if (zi.meta.category == ZYDIS_CATEGORY_CALL) {
            // a direct call writes what its own target writes; rsp is back where it was on return
            if (!callee || zo[0].type != ZYDIS_OPERAND_TYPE_IMMEDIATE || !zo[0].imm.is_relative) return std::nullopt;
            ZyanU64 to = 0;
            ZydisCalcAbsoluteAddress(&zi, &zo[0], rva + off, &to);
            const std::optional<std::array<bool, 32>> inner = callee(static_cast<u32>(to));
            if (!inner) return std::nullopt;
            for (std::size_t r = 0; r < written.size(); ++r) written[r] = written[r] || (*inner)[r];
            off += zi.length;
            continue;
        }
        for (u8 k = 0; k < zi.operand_count; ++k) {
            const ZydisDecodedOperand& z = zo[k];
            if (z.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && z.imm.is_relative &&
                (zi.meta.category == ZYDIS_CATEGORY_COND_BR || zi.meta.category == ZYDIS_CATEGORY_UNCOND_BR)) {
                ZyanU64 to = 0;
                ZydisCalcAbsoluteAddress(&zi, &z, rva + off, &to);
                if (to < rva || to >= rva + code.size()) return std::nullopt;
            }
            if (z.type == ZYDIS_OPERAND_TYPE_REGISTER && (z.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) {
                if (z.reg.value == ZYDIS_REGISTER_RSP || z.reg.value == ZYDIS_REGISTER_RIP || z.reg.value == ZYDIS_REGISTER_RFLAGS) continue;
                const int slot = reg_index(z.reg.value);
                if (slot < 0) {
                    if (ZydisRegisterGetClass(z.reg.value) != ZYDIS_REGCLASS_FLAGS) return std::nullopt;   // ymm, x87, ...
                    continue;
                }
                written[static_cast<std::size_t>(slot)] = true;
            }
        }
        if ((zi.meta.category == ZYDIS_CATEGORY_UNCOND_BR && zo[0].type != ZYDIS_OPERAND_TYPE_IMMEDIATE)) return std::nullopt;
        off += zi.length;
    }
    return written;
}

std::pair<i64, i64> scan_prologue(const std::vector<Insn>& ins) {
    i64 total = 0;
    for (const Insn& i : ins) {
        if (i.mn == "push") {
            total += 8;
        } else if (i.mn == "sub" && i.ops.size() == 2 && i.ops[0].type == Op::Reg && i.ops[0].reg == kRsp &&
                   i.ops[1].type == Op::Imm) {
            total += static_cast<i64>(i.ops[1].imm);
        } else if (i.mn == "mov" || i.mn == "lea" || i.mn == "nop" || i.mn == "xor" || i.mn == "movaps" ||
                   i.mn == "movups") {
            continue;
        } else {
            break;
        }
    }
    return {total, 0};
}

// ---- record sources -----------------------------------------------------------------------------

enum class SK : u8 { Unknown, Conflict, Node, Var, Const, Rdata, Expr, Derived, Other };
struct Src {
    SK  k = SK::Unknown;
    i32 s1 = -1, s2 = -1, s3 = -1;   // Node: local, class, member. Var/Expr: name. Derived: set
    u64 v = 0;                        // Const bits, Rdata rva
    u32 n = 0;                        // Const width
    bool operator==(const Src&) const = default;
};

struct Rec {
    Src src;
    u32 bytes{};
    i64 at{};
    u32 addr{};
    i64 var_at{};   // a variable source: the byte of the variable the copy starts at
};

struct WriteKey {
    i32  local{};
    i32  member{};
    bool operator==(const WriteKey&) const = default;
};

struct Binding {
    i32                        local{};
    std::optional<std::string> member;
    Rec                        rec;
    bool                       ctor_default = false;   // the class constructor's value, which the body never overwrites
    std::optional<Rec>         literal_before;         // a constant (4 bytes, or the whole member) the body stores before the value it computes
    std::string                component;              // one float lane of a vector variable source ("y"); empty: the whole value
};

// One float copied out of a float-vector variable reads the lane at its byte offset (real3 + 4 is "y").
std::string vector_lane(std::string_view var, i64 at) {
    const i64 lanes = var.starts_with("variable_real2_")   ? 2
                      : var.starts_with("variable_real3_") ? 3
                      : var.starts_with("variable_real4_") ? 4
                                                           : 0;
    if (at < 0 || at % 4 != 0 || at / 4 >= lanes) return {};
    if (lift_kind_off("data_vector_lane_read")) return "x";
    return std::string(1, "xyzw"[at / 4]);
}

struct VarWrite {
    i32 var{};
    Src src;
    u32 addr{};
    i64 at{};   // the variable's first byte the store writes
};

struct NodeLocal {
    const FrameLocal* l{};
    i32               alias{};
    i32               cls{};
    i64               span() const { return l->size ? l->size : 8; }
};

struct BodyOut {
    std::string                                       err;
    u32                                               n_ins{}, n_blocks{}, n_joins{};
    u32                                               n_named{}, n_scratch{}, n_unres{};
    std::vector<LiftedLocal>                          locals;
    std::map<i64, std::string>                        pins;
    std::vector<std::pair<WriteKey, std::vector<Rec>>> writes;
    std::vector<Binding>                              bindings;
    std::vector<VarWrite>                             var_writes;
    std::vector<Src>                                  returns;
    std::set<i64>                                     copied_texts;
    bool                                              writes_log{};
    std::vector<i64>                                  log_levels;
    std::string                                       node_local;    // node_<id> for an execute_node_<id> body
    std::map<u32, TraceCall>                          trace;         // by call address
    std::set<u32>                                     call_sites;    // every other call's address
    std::map<u32, std::string>                        engine_calls;  // a function__ call's address -> the node local it runs
    std::set<u32>                                     pull_calls;    // an output pull's address
    std::set<u32>                                     log_sites;     // every write_log call's address
    std::set<std::string>                             called_accessors;   // expression_ bodies called in place
    std::string                                       trace_error;
};

enum class RetKind : u8 { None, Scalar, Buffer };

struct MemRef {
    enum Kind : u8 { None, Frame, Rip, Data, Graph, Thread, Expr, Retbuf, Fsel } kind = None;
    i64  off = 0;
    bool idx = false;
    i32  s = -1;   // Expr: name. Fsel: local alias
};

// ---- the analyser -------------------------------------------------------------------------------

class Analyzer {
public:
    explicit Analyzer(const ScriptModule& m) : m_(m), tpi_(m.pdb_stream(2)), frames_(read_frames(m, tpi_)) {
        for (const PeSection& sec : m.sections()) {
            if (sec.name != ".pdata") continue;
            const std::optional<std::span<const u8>> b = m.bytes_at_rva(sec.virtual_address);
            if (!b) continue;
            const std::size_t n = std::min<std::size_t>(b->size(), sec.virtual_size) / 12;
            for (std::size_t k = 0; k < n; ++k) unwind_[le32(*b, 12 * k)] = le32(*b, 12 * k + 8);
        }
        for (const auto& [off, mi] : tpi_.struct_map("EXECUTION_DATA")) ed_.push_back({off, mi.name, mi.size, mi.tname});

        std::vector<std::pair<std::string, u32>> data(m.data_symbols().begin(), m.data_symbols().end());
        std::sort(data.begin(), data.end());
        for (const auto& [nm, rva] : data) {
            if (nm.ends_with("::function__") || nm.ends_with("::nodefunction"))
                cls_of_fn_[rva] = nm.substr(0, nm.find("::"));
            if (std::string_view plain = nm; (plain.starts_with('?') ? plain.substr(1) : plain).starts_with("write_log@") ||
                                             plain == "write_log")
                log_slots_.insert(rva);
            const bool is_func = nm.ends_with("_func") || nm.ends_with("function__");
            const std::size_t sep = nm.find("::");
            if (is_func && !nm.ends_with("_offset") && sep != std::string::npos && nm.ends_with("_func") &&
                !nm.ends_with("::function__")) {
                const std::string port = nm.substr(sep + 2);
                portfunc_[rva] = {nm.substr(0, sep), port.substr(0, port.size() - 5)};
            }
        }
        // ICF folds identical bodies onto one RVA; an expression name is the one a call can mean.
        for (const auto& [nm, rva] : m.symbols()) {
            if (!nm.starts_with("expression_")) continue;
            auto [it, fresh] = expr_at_.try_emplace(rva, nm);
            if (!fresh && nm < it->second) it->second = nm;
        }
        for (const auto& [nm, rva] : m.symbols()) {
            const std::size_t sep = nm.find("::");
            if (sep != std::string::npos && nm.compare(sep + 2, std::string::npos, nm, 0, sep) == 0)
                ctor_name_at_.try_emplace(rva, nm);
        }
        execute_classes_at_ = in_module_executes(m);
        if (const auto sampler = m.symbol_rva(kCurveSamplerSymbol)) expr_at_.try_emplace(*sampler, std::string(kCurveSourcePrefix));
    }

    Interner&       strings() { return in_; }
    const Interner& strings() const { return in_; }
    const Tpi&      tpi() const { return tpi_; }
    const ScriptModule& module() const { return m_; }

    BodyOut analyse(const std::string& name);
    // The frame alone, without following the body's values. Its error, empty when place_at() now answers for that body.
    std::string open_frame(const std::string& name) {
        BodyOut b;
        open_body(name, b);
        return b.err;
    }
    // After either: the body's return kind, its prologue's allocation, and the frame place a byte holds.
    RetKind            ret_kind() const { return retkind_; }
    i64                frame_top() const { return frame_top_; }
    std::optional<Tag> place_at(i64 off, u32 addr) { return place_frame(off, addr); }
    const auto&        frames() const { return frames_; }

    std::string canon(const Src& s) const {
        switch (s.k) {
        case SK::Unknown: return "unknown";
        case SK::Conflict: return "conflict";
        case SK::Node: return "node:" + in_.str(s.s1) + ":" + in_.str(s.s2) + ":" + in_.opt(s.s3);
        case SK::Var: return "var:" + in_.str(s.s1);
        case SK::Const: return "const:" + std::to_string(s.v) + ":" + std::to_string(s.n);
        case SK::Rdata: return "rdata:" + std::to_string(s.v);
        case SK::Expr: return "expr:" + in_.str(s.s1);
        case SK::Derived: return "derived:" + contributors_text(s.s1);
        case SK::Other: return "other:addr";
        }
        return "unknown";
    }

    const std::vector<std::string>& contributors(i32 set) const { return sets_[static_cast<std::size_t>(set)]; }

    std::string contributors_text(i32 set) const {
        std::string out = "{";
        for (const std::string& c : contributors(set)) out += (out.size() > 1 ? "," : "") + c;
        return out + "}";
    }

    const auto& data_variables() const { return ed_; }

private:
    // places
    std::optional<Tag> place_ed(i64 off) {
        const EdVar* best = nullptr;
        for (const EdVar& e : ed_) {
            if (e.off <= off && (e.size == 0 || off < e.off + e.size) && (!best || e.off > best->off)) best = &e;
        }
        if (!best) {
            for (const EdVar& e : ed_) {
                if (e.off <= off && (!best || e.off > best->off)) best = &e;
            }
        }
        if (!best) return std::nullopt;
        Tag t;
        t.k = TK::Var;
        t.s1 = in_.id(best->name);
        t.a = off - best->off;
        return t;
    }

    const NodeLocal* local_at(i64 off, u32 addr) {
        const NodeLocal* first = nullptr;
        std::vector<const NodeLocal*> cands;
        for (const NodeLocal& n : nodes_) {
            if (n.l->off <= off && off < n.l->off + n.span()) cands.push_back(&n);
        }
        if (cands.empty()) return nullptr;
        if (cands.size() > 1) {
            i64 base = cands[0]->l->off;
            for (const NodeLocal* c : cands) base = std::min(base, c->l->off);
            const auto segs = occ_.find(base);
            std::optional<std::string> cls;
            if (segs != occ_.end()) {
                std::size_t k = 0;
                for (std::size_t j = 0; j < segs->second.size(); ++j)
                    if (segs->second[j].first <= addr) k = j;
                cls = segs->second[k].second;
            }
            for (const NodeLocal* c : cands)
                if (cls && !cls->empty() && c->l->tname == *cls) return c;
            amb_.insert(addr);
            std::stable_sort(cands.begin(), cands.end(), [](const NodeLocal* x, const NodeLocal* y) {
                if (x->l->off != y->l->off) return x->l->off > y->l->off;
                return x->l->size < y->l->size;
            });
        }
        first = cands[0];
        return first;
    }

    std::optional<Tag> place_frame(i64 off, u32 addr) {
        const NodeLocal* n = local_at(off, addr);
        if (!n) return std::nullopt;
        const i64 d = off - n->l->off;
        Tag t;
        t.k = TK::Port;
        t.s1 = n->alias;
        t.s2 = n->cls;
        if (const FrameMember* fm = n->l->member_at(d)) {
            t.s3 = in_.id(fm->name);
            t.a = d - fm->off;
        } else {
            t.a = d;
        }
        return t;
    }

    i32 intern_set(std::vector<std::string> items) {
        std::sort(items.begin(), items.end());
        items.erase(std::unique(items.begin(), items.end()), items.end());
        std::string key;
        for (const std::string& s : items) key += s + '\x1f';
        const auto [it, fresh] = set_ids_.try_emplace(key, static_cast<i32>(sets_.size()));
        if (fresh) sets_.push_back(std::move(items));
        return it->second;
    }

    // The normalised contributor a tag adds to a derived value, if it is a named place.
    std::optional<std::string> norm(const Tag& t) const {
        switch (t.k) {
        case TK::Port: return "port:" + in_.str(t.s1) + ":" + in_.str(t.s2) + ":" + in_.opt(t.s3);
        case TK::Var: return "var:" + in_.str(t.s1) + ":0";
        case TK::Rdata: return "rdata:" + std::to_string(t.idx ? t.a : t.a - t.b) + ":0";
        case TK::Expr: return "expr:" + in_.str(t.s1) + ":0";
        default: return std::nullopt;
        }
    }

    std::optional<Val> derive(const std::vector<std::vector<std::string>>& parts) {
        std::vector<std::string> u;
        for (const auto& p : parts) u.insert(u.end(), p.begin(), p.end());
        std::sort(u.begin(), u.end());
        u.erase(std::unique(u.begin(), u.end()), u.end());
        if (u.empty() || u.size() > 8) return std::nullopt;
        Val v;
        v.k = VK::Derived;
        v.s = intern_set(std::move(u));
        return v;
    }

    Val derive_or_none(const std::vector<std::vector<std::string>>& parts) {
        std::optional<Val> v = derive(parts);
        return v ? *v : Val{};
    }

    Tag origin(const Mem& mem, i64 off, u32 addr) {
        const auto it = mem.find(off);
        if (it != mem.end()) return it->second;
        std::optional<Tag> p = place_frame(off, addr);
        return p ? *p : Tag{};
    }

    std::vector<std::string> val_origins(const Op& o, const Regs& st, const Mem& mem, const Insn& i, u32 addr) {
        std::vector<std::string> out;
        Val v;
        if (o.type == Op::Reg) {
            v = st.get(o.reg);
        } else if (o.type == Op::Mem) {
            if (o.base_rip) return {"rdata:" + std::to_string(static_cast<i64>(i.end) + o.disp) + ":0"};
            const Val bv = o.has_base ? (o.base >= 0 ? st.get(o.base) : Val{}) : Val{};
            if (bv.k == VK::Fref && !o.has_index) {
                const Tag t = origin(mem, bv.a + o.disp, addr);
                if (std::optional<std::string> n = norm(t)) out.push_back(*n);
            }
            return out;
        } else {
            return out;
        }
        if (v.k == VK::Load) {
            for (const Tag& t : v.load)
                if (std::optional<std::string> n = norm(t)) out.push_back(*n);
        } else if (v.k == VK::Derived) {
            out = contributors(v.s);
        }
        return out;
    }

    MemRef msrc(const Op& o, const Regs& st, const Insn& i, bool allow_index) {
        MemRef r;
        if (o.base_rip) {
            r.kind = MemRef::Rip;
            r.off = static_cast<i64>(i.end) + o.disp;
            return r;
        }
        Val v = (o.has_base && o.base >= 0) ? st.get(o.base) : Val{};
        if (o.has_index) {
            // A byte stored at frame + index: MSVC's inline string_t copy loop. One of base and index
            // is the frame or image pointer, the other the loop counter.
            if (!allow_index) return r;
            const Val iv = st.get(o.index);
            // [a + b] with a = (data + k) - frame and b walking a frame buffer: the copy of
            // that buffer into the graph data member at k.
            const Val* delta = v.k == VK::Sdelta && iv.k == VK::Fref ? &v : iv.k == VK::Sdelta && v.k == VK::Fref ? &iv : nullptr;
            if (delta) {
                const Val& walker = delta == &v ? iv : v;
                r.kind = delta->s == kSptrData ? MemRef::Data : delta->s == kSptrGraph ? MemRef::Graph : MemRef::Thread;
                r.off = delta->a + walker.a - delta->b + o.disp;
                r.idx = true;
                return r;
            }
            // [a + b] with a = frame - (data + k) and b walking the data member at k: the copy of
            // that member into the frame buffer
            const Val* back = v.k == VK::Fdelta && iv.k == VK::Sptr ? &v : iv.k == VK::Fdelta && v.k == VK::Sptr ? &iv : nullptr;
            if (back) {
                const Val& walker = back == &v ? iv : v;
                if (walker.s != back->s) return r;
                r.kind = MemRef::Frame;
                r.off = back->a + walker.a - back->b + o.disp;
                r.idx = true;
                return r;
            }
            const Val* p = nullptr;
            if (v.k == VK::Fref || v.k == VK::Rip) p = &v;
            else if (iv.k == VK::Fref || iv.k == VK::Rip) p = &iv;
            if (!p) return r;
            r.kind = p->k == VK::Fref ? MemRef::Frame : MemRef::Rip;
            r.off = p->a + o.disp;
            r.idx = true;
            return r;
        }
        switch (v.k) {
        case VK::Fref: r.kind = MemRef::Frame; r.off = v.a + o.disp; break;
        case VK::Sptr:
            r.kind = v.s == kSptrData ? MemRef::Data : v.s == kSptrGraph ? MemRef::Graph : MemRef::Thread;
            r.off = v.a + o.disp;
            break;
        case VK::Eret: r.kind = MemRef::Expr; r.s = v.s; r.off = o.disp; break;
        case VK::Retbuf: r.kind = MemRef::Retbuf; r.off = o.disp; break;
        case VK::Fsel: r.kind = MemRef::Fsel; r.off = v.a + o.disp; r.s = v.s; break;
        default: break;
        }
        return r;
    }

    const FrameMember* member_named(const WriteKey& key) const {
        for (const NodeLocal& n : nodes_) {
            if (n.alias != key.local) continue;
            for (const FrameMember& fm : n.l->members)
                if (key.member >= 0 && fm.name == in_.str(key.member)) return &fm;
        }
        return nullptr;
    }

    i64 member_size(const WriteKey& key) const {
        const FrameMember* fm = member_named(key);
        return fm ? (fm->size ? fm->size : 1) : 1;
    }

    struct LaneBinding {
        std::string lane;
        Rec         rec;
        std::string component;   // the source's lane where one vector variable lane feeds it
    };

    std::optional<std::vector<LaneBinding>> lane_literals(const WriteKey& key, const std::vector<Rec>& recs) {
        const FrameMember* fm = member_named(key);
        if (!fm || !fm->tname.ends_with("_t")) return std::nullopt;
        const std::map<i64, MemberInfo>& lanes = tpi_.struct_map(fm->tname);
        if (lanes.empty()) return std::nullopt;
        for (const auto& [off, mi] : lanes) {
            std::string t = mi.tname;
            std::transform(t.begin(), t.end(), t.begin(), [](char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); });
            if (t != "float" || mi.size != 4) return std::nullopt;
        }
        std::vector<LaneBinding> out;
        std::set<i32> lane_vars;
        std::size_t var_lanes = 0;
        std::set<i32> component_vars;
        bool components_in_place = true;   // every vector variable lane so far copies its own lane
        for (const auto& [off, mi] : lanes) {
            const Rec* last = nullptr;
            for (const Rec& r : recs) {
                if (r.at < off + 4 && off < r.at + r.bytes && (!last || r.addr > last->addr)) last = &r;
            }
            if (!last) return std::nullopt;
            if (!(last->at <= off && off + 4 <= last->at + last->bytes)) return std::nullopt;
            const i64 skip = off - last->at;
            Rec lane = *last;
            if (last->src.k == SK::Rdata) {
                lane.src.v = last->src.v + static_cast<u64>(skip);
            } else if (last->src.k == SK::Const) {
                lane.src.v = skip >= 8 ? 0 : (last->src.v >> (8 * skip)) & 0xFFFFFFFFu;
                lane.src.n = 4;
            } else if (last->src.k == SK::Var && skip == 0 && last->bytes == 4 &&
                       in_.str(last->src.s1).starts_with("variable_real_") && !lift_kind_off("lane_scalar_variable")) {
                lane_vars.insert(last->src.s1);
                ++var_lanes;
            } else if (std::string component;
                       last->src.k == SK::Var && skip == 0 && last->bytes == 4 && !lift_kind_off("lane_vector_component") &&
                       !(component = vector_lane(in_.str(last->src.s1), last->var_at)).empty()) {
                component_vars.insert(last->src.s1);
                components_in_place = components_in_place && component == mi.name;
                lane.bytes = 4;
                lane.at = 0;
                out.push_back({mi.name, lane, std::move(component)});
                continue;
            } else if (last->src.k != SK::Expr || skip != 0 || last->bytes != 4 || lift_kind_off("lane_curve") ||
                       !in_.str(last->src.s1).starts_with(kCurveSourcePrefix)) {   // a timeline curve animates one lane
                return std::nullopt;
            }
            lane.bytes = 4;
            lane.at = 0;
            out.push_back({mi.name, lane, {}});
        }
        // one number variable in every lane is stock's splat, which binds whole
        if (var_lanes == out.size() && lane_vars.size() == 1) return std::nullopt;
        // so does one vector variable copied lane for lane, its missing lanes the port's literals (a real3 into a real4)
        if (components_in_place && component_vars.size() == 1 && var_lanes == 0) return std::nullopt;
        return out;
    }

    struct OpenBody {
        std::vector<Insn> ins;
        Regs              entry;
    };
    std::optional<OpenBody> open_body(const std::string& name, BodyOut& b);
    void pin(const std::vector<Insn>& ins, i64 frame_top, BodyOut& b);
    void step(BodyOut& b, Regs& st, Mem& mem, const Insn& i);
    void ret(BodyOut& b, const Val& val, u32 n);
    void store(BodyOut& b, Mem& mem, i64 off, u32 n, const Val& val, u32 addr);
    void store_ed(BodyOut& b, i64 off, u32 n, const Val& val, u32 addr);
    void record(BodyOut& b, i64 off, u32 n, const std::vector<Tag>& tags, u32 addr);
    void call(BodyOut& b, Regs& st, Mem& mem, const Insn& i);
    struct CtorStore {
        i64                off{};
        u32                n{};
        std::optional<std::array<u8, 16>> value;   // little-endian, n bytes; none: a store the walk cannot evaluate
        u32                addr{};
        std::optional<u32> rdata;                  // a pointer to read-only data (a default text), by rva
        bool               copies_text = false;    // a copy loop of the text at `rdata` into the text member at off
    };
    const std::vector<CtorStore>& ctor_stores(u32 rva);
    void apply_ctor(i64 self, u32 ctor_rva, u32 call_addr);
    std::vector<Tag> tags_of(const Val& val, u32 n, bool keep_addr) const;
    void lift_trace_call(BodyOut& b, const Regs& st, const Mem& mem, const Insn& i, i32 level);
    Src srckey(const Tag& t) const;

    struct EdVar {
        i64         off{};
        std::string name;
        i64         size{};
        std::string tname;
    };

    const ScriptModule&                               m_;
    Tpi                                               tpi_;
    std::unordered_map<std::string, std::vector<FrameLocal>> frames_;
    std::unordered_map<u32, u32>                      unwind_;
    std::vector<EdVar>                                ed_;
    std::unordered_map<u32, std::string>              cls_of_fn_;
    std::unordered_map<u32, std::pair<std::string, std::string>> portfunc_;
    std::set<u32>                                                log_slots_;   // the module's write_log pointer
    std::unordered_map<u32, std::string>              expr_at_;
    std::unordered_map<u32, std::string>              ctor_name_at_;
    std::unordered_map<u32, std::vector<std::string>> execute_classes_at_;   // ICF folds identical bodies
    std::unordered_map<u32, std::vector<CtorStore>>   ctor_stores_;
    std::unordered_map<u32, std::optional<std::array<bool, 32>>> callee_writes_;
    std::vector<std::pair<u32, u32>>                  pdata_sorted_;
    // A leaf that touches neither rsp nor a nonvolatile has no .pdata entry (NRadMath::Sin); its code
    // runs at most to the next function with one, and any leaf between them only adds writes.
    std::optional<u32> callee_end(u32 rva) {
        if (const auto fb = m_.function_bounds().find(rva); fb != m_.function_bounds().end()) return fb->second;
        if (lift_kind_off("data_call_keeps_unwritten_regs")) return std::nullopt;
        if (pdata_sorted_.empty()) {
            pdata_sorted_.assign(m_.function_bounds().begin(), m_.function_bounds().end());
            std::sort(pdata_sorted_.begin(), pdata_sorted_.end());
        }
        const auto next = std::upper_bound(pdata_sorted_.begin(), pdata_sorted_.end(), std::pair<u32, u32>{rva, ~u32{0}});
        if (next == pdata_sorted_.end()) return std::nullopt;
        if (next != pdata_sorted_.begin() && std::prev(next)->second > rva) return std::nullopt;   // inside another function
        return next->first;
    }
    std::optional<std::array<bool, 32>> callee_writes(u32 rva) {
        if (const auto it = callee_writes_.find(rva); it != callee_writes_.end()) return it->second;
        // MSVC allocates across the whole module: a callee that itself calls a module function (an accessor
        // calling NRadMath::Sin) still leaves alone what neither writes. A function reached again while it is
        // being read (recursion) answers none.
        callee_writes_.emplace(rva, std::nullopt);
        std::optional<std::array<bool, 32>> w;
        const std::optional<u32> end = callee_end(rva);
        const std::optional<std::span<const u8>> raw = m_.bytes_at_rva(rva);
        const auto through = [this](u32 target) { return callee_writes(target); };
        if (end && raw && *end > rva) {
            w = leaf_writes(raw->first(std::min<std::size_t>(raw->size(), *end - rva)), rva,
                            lift_kind_off("data_call_keeps_through_calls") ? std::function<std::optional<std::array<bool, 32>>(u32)>{} : through);
        }
        return callee_writes_[rva] = w;
    }
    Interner                                          in_;
    std::vector<std::vector<std::string>>             sets_;
    std::unordered_map<std::string, i32>              set_ids_;

    // per body
    const std::vector<FrameLocal>*                    fm_{};
    std::vector<NodeLocal>                            nodes_;
    std::map<i64, std::vector<std::pair<u32, std::string>>> occ_;   // shared base -> [(start, class or "")]
    std::unordered_set<u32>                           amb_;
    std::unordered_set<u32>                           seen_mem_;
    std::unordered_map<i32, u32>                      last_use_;   // node alias -> last call or jump passing its block in r8
    // Texts copied by an indexed loop into frame bytes the PDB does not name, by offset. Not joined:
    // the path that skips the loop (an empty text) would otherwise turn the byte into a conflict.
    std::map<i64, Tag>                                staged_texts_;
    // frame offset -> (copy store's rva -> what that loop stored); a terminator belongs to the loop just above it
    std::map<i64, std::map<u32, std::vector<Tag>>>    copied_member_texts_;
    struct CtorMember {
        std::map<i64, std::optional<u8>> bytes;   // offset in the member -> the byte stored (none: not evaluated)
        std::map<i64, u32>               rdata;   // offset in the member -> the rva an 8-byte pointer stored there names
        std::optional<u32>               copied_text;   // the read-only text a copy loop puts in this text member
        u32                              addr{};

        bool unreadable(i64 at, i64 n) const {
            for (i64 q = 0; q < n; ++q) {
                const auto b = bytes.find(at + q);
                if (b != bytes.end() && !b->second) return true;
            }
            return false;
        }
        std::optional<u64> value(i64 at, i64 n) const {
            u64 v = 0;
            for (i64 q = 0; q < n; ++q) {
                const auto b = bytes.find(at + q);
                if (b == bytes.end() || !b->second) return std::nullopt;
                v |= u64{*b->second} << (8 * q);
            }
            return v;
        }
    };
    std::map<std::pair<i32, i32>, CtorMember>         ctor_members_;   // (local, member) -> constructor default
    i32                                               own_accessor_ = -1;   // expression_<node>_value, when the image keeps it
    RetKind                                           retkind_{};
    i64                                               frame_top_{};
};

// Decodes one body and sets its frame map; without either, `b.err` says why and the last body's map stays.
std::optional<Analyzer::OpenBody> Analyzer::open_body(const std::string& name, BodyOut& b) {
    end_stopped_lift();
    if (name.starts_with("execute_node_")) b.node_local = "node_" + name.substr(13);
    seen_mem_.clear();
    last_use_.clear();
    staged_texts_.clear();
    copied_member_texts_.clear();
    ctor_members_.clear();
    const auto sym = m_.symbols().find(name);
    if (sym == m_.symbols().end()) {
        b.err = "no symbol";
        return std::nullopt;
    }
    const auto fmi = frames_.find(name);
    if (fmi == frames_.end()) {
        b.err = "no frame map";
        return std::nullopt;
    }
    own_accessor_ = -1;
    if (name.starts_with("execute_node_")) {
        const std::string accessor = "expression_" + name.substr(13) + "_value";
        if (m_.symbols().contains(accessor)) own_accessor_ = in_.id(accessor);
    }
    const u32 rva = sym->second;
    // The PDB's proc length first: a shrink-wrapped body spans chained RUNTIME_FUNCTION entries.
    std::optional<u32> end;
    const auto pl = m_.proc_lengths().find(name);
    if (pl != m_.proc_lengths().end() && pl->second) end = rva + pl->second;
    else if (const auto fb = m_.function_bounds().find(rva); fb != m_.function_bounds().end()) end = fb->second;
    if (!end) {
        b.err = "no bounds";
        return std::nullopt;
    }
    const std::optional<std::span<const u8>> raw = m_.bytes_at_rva(rva);
    if (!raw) {
        b.err = "no bytes";
        return std::nullopt;
    }
    const std::span<const u8> bounded = raw->first(std::min<std::size_t>(raw->size(), *end > rva ? *end - rva : 0));
    std::span<const u8> code = bounded;
    while (!code.empty() && (code.back() == 0xCC || code.back() == 0x00)) code = code.first(code.size() - 1);
    std::vector<Insn> ins = decode(code, rva);
    // padding is stripped, but not out of the last instruction: a tail `jmp rel32` can end in a 00 byte
    if (!ins.empty() && ins.back().end - rva < code.size() && !lift_kind_off("op_unpadded_last_instruction")) {
        const std::size_t kept = code.size();
        ins = decode(bounded, rva);
        std::erase_if(ins, [&](const Insn& i) { return i.rva - rva >= kept; });
    }
    if (ins.empty()) {
        b.err = "empty";
        return std::nullopt;
    }
    b.n_ins = static_cast<u32>(ins.size());
    std::optional<std::pair<i64, i64>> al;
    if (const auto u = unwind_.find(rva); u != unwind_.end()) al = unwind_alloc(m_, u->second);
    if (!al) al = scan_prologue(ins);
    const i64 T = al->first;
    frame_top_ = T;

    fm_ = &fmi->second;
    nodes_.clear();
    occ_.clear();
    amb_.clear();
    const std::optional<std::string> nid =
        node_body_digits(name) ? std::optional<std::string>(*node_body_digits(name)) : std::nullopt;
    for (const FrameLocal& l : *fm_) {
        if (l.reg != kCvRsp || l.members.empty()) continue;
        std::string alias;
        if (l.name.starts_with("node_")) alias = l.name;
        else if (l.name == "node" && nid) alias = "node_" + *nid;
        else continue;
        nodes_.push_back({&l, in_.id(alias), in_.id(l.tname)});
        b.locals.push_back({alias, l.tname, static_cast<i32>(l.off), static_cast<u32>(l.size)});
    }
    pin(ins, T, b);

    Regs init;
    init.r[kRsp] = fref(T);
    static constexpr std::array<int, 4> kArgReg{kRcx, kRdx, kR8, kR9};
    std::optional<i64> ctx_idx;
    for (const FrameLocal& l : *fm_) {
        if (l.reg != kCvRsp || l.off < T + 8) continue;
        const i64 idx = (l.off - T - 8) / 8;
        if (idx < 0 || idx >= 4) continue;
        i32 kind = -1;
        if (l.tname == "EXECUTION_THREAD*") kind = kSptrThread;
        else if (l.tname == "EXECUTION_GRAPH*") kind = kSptrGraph;
        else if (l.tname == "EXECUTION_DATA*") kind = kSptrData;
        if (kind < 0) continue;
        Val v;
        v.k = VK::Sptr;
        v.s = kind;
        init.r[static_cast<std::size_t>(kArgReg[static_cast<std::size_t>(idx)])] = v;
        if (kind == kSptrThread && !ctx_idx) ctx_idx = idx;
    }
    // An expression returning an aggregate takes a hidden return buffer in rcx, pushing context to rdx.
    retkind_ = RetKind::None;
    if (name.starts_with("expression_") && ctx_idx == 1) {
        init.r[kRcx] = Val{VK::Retbuf};
        retkind_ = RetKind::Buffer;
    } else if (name.starts_with("expression_")) {
        retkind_ = RetKind::Scalar;
    }
    return OpenBody{std::move(ins), std::move(init)};
}

BodyOut Analyzer::analyse(const std::string& name) {
    BodyOut b;
    const std::optional<OpenBody> body = open_body(name, b);
    if (!body) return b;
    const std::vector<Insn>& ins = body->ins;

    // CFG
    std::unordered_map<u32, std::size_t> a2i;
    for (std::size_t k = 0; k < ins.size(); ++k) a2i.emplace(ins[k].rva, k);
    std::set<std::size_t> start_set{0};
    for (std::size_t k = 0; k < ins.size(); ++k) {
        if (ins[k].jump) {
            for (const Op& o : ins[k].ops)
                if (o.type == Op::Imm)
                    if (const auto t = a2i.find(static_cast<u32>(o.imm)); t != a2i.end() && o.imm <= 0xFFFFFFFFu)
                        start_set.insert(t->second);
            if (k + 1 < ins.size()) start_set.insert(k + 1);
        } else if (ins[k].ret) {
            if (k + 1 < ins.size()) start_set.insert(k + 1);
        }
    }
    const std::vector<std::size_t> starts(start_set.begin(), start_set.end());
    b.n_blocks = static_cast<u32>(starts.size());
    std::unordered_map<std::size_t, std::size_t> nxt;
    for (std::size_t j = 0; j < starts.size(); ++j) nxt[starts[j]] = j + 1 < starts.size() ? starts[j + 1] : ins.size();

    std::unordered_map<std::size_t, std::pair<Regs, Mem>> st_in;
    st_in.emplace(starts[0], std::pair<Regs, Mem>{body->entry, Mem{}});
    std::unordered_map<std::size_t, u32> npred;
    std::vector<std::size_t> work{starts[0]};
    int rounds = 0;
    while (!work.empty() && rounds < 4000) {
        end_stopped_lift();
        ++rounds;
        const std::size_t k0 = work.back();
        work.pop_back();
        Regs regs = st_in[k0].first;
        Mem mem = st_in[k0].second;
        const std::size_t hi = nxt[k0];
        for (std::size_t k = k0; k < hi; ++k) step(b, regs, mem, ins[k]);
        const Insn& last = ins[hi - 1];
        std::vector<std::size_t> succ;
        // the copy loop's `src == dst` guard: a frame buffer is never the graph data, so only one arm runs
        const bool apart = hi - k0 >= 2 && regs.apart_cmp != 0 && regs.apart_cmp == ins[hi - 2].rva;
        if (apart && last.mn == "jz") {
            succ.push_back(hi);
        } else if (apart && last.mn == "jnz") {
            for (const Op& o : last.ops)
                if (o.type == Op::Imm)
                    if (const auto t = a2i.find(static_cast<u32>(o.imm)); t != a2i.end() && o.imm <= 0xFFFFFFFFu)
                        succ.push_back(t->second);
        } else if (last.jump) {
            for (const Op& o : last.ops)
                if (o.type == Op::Imm)
                    if (const auto t = a2i.find(static_cast<u32>(o.imm)); t != a2i.end() && o.imm <= 0xFFFFFFFFu)
                        succ.push_back(t->second);
            if (last.mn != "jmp" && hi < ins.size()) succ.push_back(hi);
        } else if (!last.ret && hi < ins.size()) {
            succ.push_back(hi);
        }
        for (const std::size_t sc : succ) {
            if (!nxt.contains(sc)) continue;
            ++npred[sc];
            const auto old = st_in.find(sc);
            if (old == st_in.end()) {
                st_in.emplace(sc, std::pair<Regs, Mem>{regs, mem});
                work.push_back(sc);
                continue;
            }
            Regs nr;
            for (std::size_t r = 0; r < 32; ++r)
                nr.r[r] = old->second.first.r[r] == regs.r[r] ? regs.r[r] : Val{};
            Mem nm;
            if (old->second.second == mem) {
                nm = mem;
            } else {
                const Tag conflict{TK::Conflict};
                for (const auto& [off, t] : old->second.second) {
                    const auto o2 = mem.find(off);
                    const Tag other = o2 == mem.end() ? Tag{} : o2->second;
                    nm[off] = t == other ? t : conflict;
                }
                for (const auto& [off, t] : mem) {
                    if (old->second.second.contains(off)) continue;
                    nm[off] = t == Tag{} ? t : conflict;
                }
            }
            if (!(nr == old->second.first) || nm != old->second.second) {
                old->second = {std::move(nr), std::move(nm)};
                work.push_back(sc);
            }
        }
    }
    for (const std::size_t s : starts)
        if (npred[s] > 1) ++b.n_joins;

    // A write past a node's last call cannot reach it when no jump leads back over that call: the
    // compiler reuses the dead block's slots (a table built after the node ran).
    std::vector<std::pair<u32, u32>> back_jumps;
    for (const Insn& in : ins)
        if (in.jump)
            for (const Op& o : in.ops)
                if (o.type == Op::Imm && o.imm < in.rva) back_jumps.emplace_back(in.rva, static_cast<u32>(o.imm));
    const bool cut_dead_writes = !lift_kind_off("data_writes_reach_last_use");
    const auto reaching = [&](const WriteKey& key, const std::vector<Rec>& recs) {
        const auto use = last_use_.find(key.local);
        if (!cut_dead_writes || use == last_use_.end()) return recs;
        const u32 last = use->second;
        if (std::any_of(back_jumps.begin(), back_jumps.end(), [&](const auto& j) { return j.first > last && j.second <= last; }))
            return recs;
        std::vector<Rec> kept;
        for (const Rec& r : recs)
            if (r.addr < last) kept.push_back(r);
        return kept;
    };

    // Final binding per (node, member) = the last write in address order. MSVC's inline string_t copy
    // ends with a 1-byte NUL store that would mask the literal it copied, so a zero store into a
    // member wider than 8 bytes is skipped when the member has any other write.
    for (const auto& [key, written] : b.writes) {
        const std::vector<Rec> recs = reaching(key, written);
        if (recs.empty()) continue;
        if (auto lanes = lane_literals(key, recs)) {
            for (LaneBinding& l : *lanes) {
                Binding lane{key.local, in_.str(key.member) + "." + l.lane, l.rec};
                lane.component = std::move(l.component);
                b.bindings.push_back(std::move(lane));
            }
            continue;
        }
        const i64 msz = member_size(key);
        std::vector<const Rec*> wide;
        for (const Rec& r : recs)
            if (!(msz > 8 && r.src.k == SK::Const && r.src.v == 0)) wide.push_back(&r);
        if (msz > 8 && std::none_of(wide.begin(), wide.end(), [](const Rec* r) { return r->src.k != SK::Unknown; }))
            wide.clear();
        const FrameMember* fm = member_named(key);
        bool rebuilt_actor = false;
        if (fm && fm->tname == "actor_var_t") {
            // an actor is written field by field over the no-actor pattern; `nodeid` (+16) names it
            std::vector<const Rec*> at16;
            for (const Rec& r : recs)
                if (r.at == 16) at16.push_back(&r);
            if (!at16.empty()) wide = std::move(at16);
            // gamespace (+0) left at the no-actor -1 instead of copied: the body keeps only the source's node id
            const Rec* at0 = nullptr;
            for (const Rec& r : recs)
                if (r.at == 0 && (at0 == nullptr || r.addr > at0->addr)) at0 = &r;
            rebuilt_actor = at0 != nullptr && at0->bytes == 8 && at0->src.k == SK::Const && at0->src.v == ~u64{0};
        }
        std::vector<const Rec*> pool = wide;
        if (pool.empty())
            for (const Rec& r : recs) pool.push_back(&r);
        const Rec* best = pool[0];
        for (const Rec* r : pool)
            if (r->addr > best->addr) best = r;
        std::optional<std::string> member = key.member >= 0 ? std::optional<std::string>(in_.str(key.member)) : std::nullopt;
        // a symbol variable already stores over the node id alone; only an actor variable needs the mark
        if (member && rebuilt_actor && best->src.k == SK::Var && in_.str(best->src.s1).starts_with("variable_actor_"))
            *member += ".nodeid";
        Binding bound{key.local, std::move(member), *best};
        if (best->src.k == SK::Var && msz == 4 && best->bytes == 4) bound.component = vector_lane(in_.str(best->src.s1), best->var_at);
        if (best->src.k != SK::Const && best->src.k != SK::Rdata) {
            for (const Rec& r : written)
                if (r.src.k == SK::Const && r.at == 0 && (r.bytes == 4 || r.bytes == msz) && r.addr < best->addr &&
                    (!bound.literal_before || r.addr > bound.literal_before->addr))
                    bound.literal_before = r;
        }
        b.bindings.push_back(std::move(bound));
    }
    // A member the body never writes keeps its constructor's value (EDITBLACKBOARDVALUENODE's valtype
    // starts as feec99a8b1d0e8c8, not the null symbol). Only a value the generated code would not
    // already start with becomes a literal: ~0 for an unset 8-byte symbol, zero for the rest.
    // A float vector's lanes are separate literals (axis.y = 1, a rotation's w = 1).
    for (const auto& [lm, cm] : ctor_members_) {
        const WriteKey key{lm.first, lm.second};
        const auto written = std::find_if(b.writes.begin(), b.writes.end(), [&](const auto& kv) { return kv.first == key; });
        const FrameMember* fm = member_named(key);
        if (!fm) continue;
        const auto add = [&](std::string member, i64 at, i64 n, u64 implicit) {
            if (written != b.writes.end() && std::any_of(written->second.begin(), written->second.end(), [&](const Rec& r) {
                    return r.at < at + n && at < r.at + r.bytes;
                }))
                return;
            if (const auto text = cm.rdata.find(at); n == 8 && text != cm.rdata.end()) {
                // a default text: the constructor points the member at a string in read-only data
                const Src src{SK::Rdata, -1, -1, -1, text->second, 8};
                b.bindings.push_back({key.local, std::move(member), Rec{src, 8, 0, cm.addr}, true});
                return;
            }
            if (cm.unreadable(at, n)) {
                // the constructor stores a value the walk cannot evaluate: the consumer refuses the body
                // unless a wire feeds the port, never lifts it as 0
                b.bindings.push_back({key.local, std::move(member), Rec{Src{}, static_cast<u32>(n), 0, cm.addr}, true});
                return;
            }
            const std::optional<u64> v = cm.value(at, n);
            if (!v || *v == implicit) return;
            const Src src{SK::Const, -1, -1, -1, *v, static_cast<u32>(n)};
            b.bindings.push_back({key.local, std::move(member), Rec{src, static_cast<u32>(n), 0, cm.addr}, true});
        };
        // a text member the body never writes holds the text its constructor copies in
        if (cm.copied_text && fm->size > 8) {
            if (written == b.writes.end()) {
                const Src src{SK::Rdata, -1, -1, -1, *cm.copied_text, 8};
                b.bindings.push_back({key.local, in_.str(key.member), Rec{src, 8, 0, cm.addr}, true});
            }
            continue;
        }
        if (!fm->tname.ends_with("_t")) {
            if (fm->size >= 1 && fm->size <= 8) add(in_.str(key.member), 0, fm->size, fm->size == 8 ? ~u64{0} : 0);
            continue;
        }
        // a vector the body writes at all binds as a whole or per lane above, never partly from here
        if (written != b.writes.end()) continue;
        const std::map<i64, MemberInfo>& lanes = tpi_.struct_map(fm->tname);
        if (lanes.empty() || !std::all_of(lanes.begin(), lanes.end(), [](const auto& l) {
                std::string t = l.second.tname;
                for (char& c : t) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                return l.second.size == 4 && t == "float";
            }))
            continue;
        for (const auto& [off, mi] : lanes) add(in_.str(key.member) + "." + mi.name, off, 4, 0);
    }
    return b;
}

void Analyzer::pin(const std::vector<Insn>& ins, i64 frame_top, BodyOut& b) {
    std::map<i64, std::vector<const NodeLocal*>> shared;
    for (const NodeLocal& n : nodes_) shared[n.l->off].push_back(&n);
    std::erase_if(shared, [](const auto& kv) { return kv.second.size() < 2; });
    if (shared.empty()) return;
    std::array<std::optional<i64>, 33> regs{};   // frame-relative pointers; slot 32 is the unmapped name
    const auto slot = [](int r) { return static_cast<std::size_t>(r < 0 ? 32 : r); };
    regs[kRsp] = frame_top;
    std::map<i64, std::vector<u32>> ctor;
    std::map<i64, std::vector<std::pair<u32, std::string>>> anchor;
    std::map<i64, std::vector<u32>> stores;
    std::map<int, std::optional<i64>> lastlea;
    const bool setup_after_last_use = !lift_kind_off("data_slot_setup_after_last_use");
    const auto fr = [&](const Op& o) -> std::optional<i64> {
        if (o.type != Op::Mem || o.base_rip || o.has_index) return std::nullopt;
        if (!o.has_base || o.base < 0) return std::nullopt;
        const std::optional<i64> v = regs[slot(o.base)];
        return v ? std::optional<i64>(*v + o.disp) : std::nullopt;
    };
    for (const Insn& i : ins) {
        const u32 a = i.rva;
        for (std::size_t k = 0; k < i.ops.size(); ++k) {
            const Op& o = i.ops[k];
            if (o.type != Op::Mem) continue;
            const std::optional<i64> base = fr(o);
            if (!base) continue;
            for (u32 q = 0; q < (o.size ? o.size : 1); ++q) {
                for (const auto& [bs, cands] : shared) {
                    const NodeLocal* hit = nullptr;
                    int hits = 0;
                    for (const NodeLocal* c : cands)
                        if (c->l->off <= *base + q && *base + q < c->l->off + c->span()) {
                            hit = c;
                            ++hits;
                        }
                    if (hits == 1) anchor[bs].emplace_back(a, hit->l->tname);
                }
            }
            if (shared.contains(*base) && o.size >= 8 && k == 0) ctor[*base].push_back(a);
            if (o.write)
                for (const auto& [bs, cands] : shared)
                    if (std::any_of(cands.begin(), cands.end(), [&](const NodeLocal* c) { return c->l->off <= *base && *base < c->l->off + c->span(); }))
                        stores[bs].push_back(a);
        }
        // an indexed access (a text copy loop) runs from the start of one candidate's text member
        for (const Op& o : i.ops) {
            if (!setup_after_last_use) break;
            if (o.type != Op::Mem || o.base_rip || !o.has_index || !o.has_base || o.base < 0) continue;
            const std::optional<i64> rb = regs[slot(o.base)];
            if (!rb) continue;
            const i64 at = *rb + o.disp;
            for (const auto& [bs, cands] : shared) {
                const NodeLocal *hit = nullptr, *text = nullptr;
                int hits = 0, texts = 0;
                for (const NodeLocal* c : cands) {
                    if (at < c->l->off || at >= c->l->off + c->span()) continue;
                    const FrameMember* fm = c->l->member_at(at - c->l->off);
                    if (fm && fm->off == at - c->l->off && fm->size > 8) {
                        hit = c;
                        ++hits;
                        if (fm->size == 64) {
                            text = c;
                            ++texts;
                        }
                    }
                }
                // beside another candidate's actor or vector, a loop over single bytes copies the text
                if (hits > 1 && texts == 1 && o.size == 1 && !lift_kind_off("data_slot_text_loop")) {
                    hit = text;
                    hits = 1;
                }
                if (hits == 1) anchor[bs].emplace_back(a, hit->l->tname);
            }
        }
        const std::vector<Op>& ops = i.ops;
        if (i.mn == "push") {
            regs[kRsp] = regs[kRsp] ? std::optional<i64>(*regs[kRsp] - 8) : std::nullopt;
        } else if ((i.mn == "sub" || i.mn == "add") && ops.size() == 2 && ops[0].type == Op::Reg && ops[1].type == Op::Imm) {
            const i64 d = i.mn == "add" ? static_cast<i64>(ops[1].imm) : -static_cast<i64>(ops[1].imm);
            auto& r = regs[slot(ops[0].reg)];
            r = r ? std::optional<i64>(*r + d) : std::nullopt;
        } else if (i.mn == "lea" && ops.size() == 2 && ops[0].type == Op::Reg) {
            const std::optional<i64> base = fr(ops[1]);
            regs[slot(ops[0].reg)] = base;
            lastlea[ops[0].reg] = base;
        } else if (i.mn == "call") {
            for (const Op& o : ops) {
                if (o.type != Op::Mem || !o.base_rip) continue;
                const u32 t = static_cast<u32>(static_cast<i64>(i.end) + o.disp);
                const auto cls = cls_of_fn_.find(t);
                const auto r8 = lastlea.find(kR8);
                if (cls != cls_of_fn_.end() && r8 != lastlea.end() && r8->second && shared.contains(*r8->second)) {
                    anchor[*r8->second].emplace_back(a, cls->second);
                    b.pins[*r8->second] = cls->second;
                }
            }
            // a node's own Execute compiled into the module runs on the node rcx points at
            const auto executes = !ops.empty() && ops[0].type == Op::Imm ? execute_classes_at_.find(static_cast<u32>(ops[0].imm)) : execute_classes_at_.end();
            const std::optional<i64> self = regs[slot(kRcx)];
            if (executes != execute_classes_at_.end() && self && shared.contains(*self) && !lift_kind_off("data_slot_inline_execute")) {
                for (const NodeLocal* c : shared.at(*self))
                    if (std::ranges::find(executes->second, c->l->tname) != executes->second.end()) anchor[*self].emplace_back(a, c->l->tname);
            }
            for (const int r : kVolatile) regs[static_cast<std::size_t>(r)].reset();
        } else if (i.mn == "mov" && ops.size() == 2 && ops[0].type == Op::Reg && ops[1].type == Op::Reg) {
            regs[slot(ops[0].reg)] = regs[slot(ops[1].reg)];
        } else {
            for (const Op& o : ops)
                if (o.type == Op::Reg && o.write && o.reg >= 0 && o.reg != kRsp) regs[slot(o.reg)].reset();
        }
    }
    for (const auto& [base, cands] : shared) {
        std::vector<u32> cuts = ctor[base];
        std::sort(cuts.begin(), cuts.end());
        cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
        const bool leading_inserted = !cuts.empty() && cuts[0] != 0;
        if (cuts.empty() || cuts[0] != 0) cuts.insert(cuts.begin(), 0);
        std::vector<std::pair<u32, std::string>> segs;
        for (const u32 c : cuts) segs.emplace_back(c, std::string{});
        std::vector<std::pair<u32, std::string>> anchors = anchor[base];
        std::sort(anchors.begin(), anchors.end());
        for (const auto& [a, cls] : anchors) {
            std::size_t k = 0;
            for (std::size_t j = 0; j < cuts.size(); ++j)
                if (cuts[j] <= a) k = j;
            const bool named = std::any_of(cands.begin(), cands.end(), [&](const NodeLocal* c) { return c->l->tname == cls; });
            if (named && segs[k].second.empty()) segs[k].second = cls;
        }
        // A node with its own accesses inside a segment another node named shares that segment (an
        // expression without a construction store at the slot); it is not the owner of a blank one.
        const bool skip_anchored = !lift_kind_off("data_slot_anchored_not_eliminated");
        const auto eliminate = [&] {
            std::vector<std::string> unassigned;
            for (const NodeLocal* c : cands) {
                if (std::any_of(segs.begin(), segs.end(), [&](const auto& sg) { return sg.second == c->l->tname; })) continue;
                if (skip_anchored && std::any_of(anchors.begin(), anchors.end(), [&](const auto& an) { return an.second == c->l->tname; }))
                    continue;
                unassigned.push_back(c->l->tname);
            }
            std::vector<std::pair<u32, std::string>*> blanks;
            for (auto& sg : segs)
                if (sg.second.empty()) blanks.push_back(&sg);
            if (blanks.size() == 1 && unassigned.size() == 1) blanks[0]->second = unassigned[0];
        };
        eliminate();
        // Still ambiguous: the accesses before the first construction are that node's own setup (its port
        // stores and its address hoisted above the store that constructs it), not a node of their own.
        if (leading_inserted && segs[0].second.empty() && !segs[1].second.empty() && !lift_kind_off("data_slot_leading_setup")) {
            segs[0].second = segs[1].second;
            eliminate();
        }
        // The next node's port stores are hoisted above its construction but below the previous
        // occupant's last access: from the first store after that access, the segment is the next node's.
        if (setup_after_last_use) {
            std::vector<u32>& st = stores[base];
            std::sort(st.begin(), st.end());
            for (std::size_t k = 0; k + 1 < segs.size(); ++k) {
                const std::string& owner = segs[k].second;
                const std::string& next = segs[k + 1].second;
                if (owner.empty() || next.empty() || owner == next) continue;
                std::optional<u32> last;
                for (const auto& [a, cls] : anchors)
                    if (cls == owner && a >= segs[k].first && a < segs[k + 1].first) last = a;
                if (!last) continue;
                const auto s = std::upper_bound(st.begin(), st.end(), *last);
                if (s == st.end() || *s >= segs[k + 1].first) continue;
                segs.insert(segs.begin() + static_cast<std::ptrdiff_t>(k + 1), {*s, next});
                ++k;
            }
        }
        occ_[base] = std::move(segs);
    }
}

std::vector<Tag> Analyzer::tags_of(const Val& val, u32 n, bool keep_addr) const {
    std::vector<Tag> tags(n);
    for (u32 q = 0; q < n; ++q) {
        Tag& t = tags[q];
        switch (val.k) {
        case VK::Imm: t.k = TK::Imm; t.v = val.v; t.n = val.n; t.a = q; break;
        case VK::Load: if (q < val.load.size()) t = val.load[q]; break;
        case VK::Eret: t.k = TK::Expr; t.s1 = val.s; t.a = q; break;
        case VK::Derived: t.k = TK::Derived; t.s1 = val.s; t.a = q; break;
        case VK::Fref: if (keep_addr) { t.k = TK::Addr; t.a = val.a; t.b = q; } break;
        case VK::Rip: t.k = TK::Rdata; t.a = val.a; t.b = q; break;
        default: break;
        }
    }
    return tags;
}

Src Analyzer::srckey(const Tag& t) const {
    Src s;
    switch (t.k) {
    case TK::None: s.k = SK::Unknown; break;
    case TK::Conflict: s.k = SK::Conflict; break;
    case TK::Port: s.k = SK::Node; s.s1 = t.s1; s.s2 = t.s2; s.s3 = t.s3; break;
    case TK::Var: s.k = SK::Var; s.s1 = t.s1; break;
    case TK::Imm: s.k = SK::Const; s.v = t.v; s.n = t.n; break;
    case TK::Rdata: s.k = SK::Rdata; s.v = static_cast<u64>(t.idx ? t.a : t.a - t.b); break;
    case TK::Expr: s.k = SK::Expr; s.s1 = t.s1; break;
    case TK::Derived: s.k = SK::Derived; s.s1 = t.s1; break;
    case TK::Addr: s.k = SK::Other; break;
    }
    return s;
}

// The .rdata RVA a destination member's byte 0 lines up with: bytes of one member that share it are
// one contiguous copy. An indexed string-copy load carries one RVA for every byte it moves.
i64 rdata_member_start(const Tag& t, i64 within) { return t.idx ? t.a : t.a + t.b - within; }

void Analyzer::ret(BodyOut& b, const Val& val, u32 n) {
    const auto push_tag = [&](const Tag& t) {
        if (t.k == TK::Addr) return;
        b.returns.push_back(srckey(t));
    };
    switch (val.k) {
    case VK::None: b.returns.push_back(Src{SK::Unknown}); break;
    case VK::Load:
        for (std::size_t q = 0; q < std::min<std::size_t>(val.load.size(), std::max<u32>(1, n)); ++q) push_tag(val.load[q]);
        break;
    case VK::Imm: b.returns.push_back(Src{SK::Const, -1, -1, -1, val.v, val.n}); break;
    case VK::Eret: b.returns.push_back(Src{SK::Expr, val.s}); break;
    case VK::Derived: b.returns.push_back(Src{SK::Derived, val.s}); break;
    case VK::Rip: b.returns.push_back(Src{SK::Rdata, -1, -1, -1, static_cast<u64>(val.a)}); break;
    default: b.returns.push_back(Src{SK::Unknown}); break;
    }
}

void Analyzer::store(BodyOut& b, Mem& mem, i64 off, u32 n, const Val& val, u32 addr) {
    const std::vector<Tag> tags = tags_of(val, n, true);
    for (u32 q = 0; q < n; ++q) mem[off + q] = tags[q];
    record(b, off, n, tags, addr);
}

void Analyzer::store_ed(BodyOut& b, i64 off, u32 n, const Val& val, u32 addr) {
    const std::vector<Tag> tags = tags_of(val, n, false);
    std::vector<std::pair<i32, Src>> seen;
    std::vector<std::pair<u32, i64>> landed;   // per seen write: the store's bytes in it, and where the first sits in the value
    const std::size_t first = b.var_writes.size();
    const bool const_lanes = !lift_kind_off("data_store_const_lanes");
    for (u32 q = 0; q < n; ++q) {
        const std::optional<Tag> p = place_ed(off + q);
        if (!p) continue;
        const Tag& t = tags[q];
        Src sk = srckey(t);
        if (t.k == TK::Rdata) sk.v = static_cast<u64>(rdata_member_start(t, p->a));
        const std::pair<i32, Src> k{p->s1, sk};
        // A constant's byte continues a write only as the constant's next byte: one value built on the
        // stack from the same immediate stored into two lanes, then copied whole, is two writes.
        const auto continues = [&](std::size_t e) {
            return seen[e] == k && (!const_lanes || sk.k != SK::Const || t.a == landed[e].second + landed[e].first);
        };
        std::size_t e = 0;
        while (e < seen.size() && !continues(e)) ++e;
        if (e < seen.size()) {
            ++landed[e].first;
            // the bytes one store copies out of the constant table
            if (sk.k == SK::Rdata) ++b.var_writes[first + e].src.n;
            continue;
        }
        seen.push_back(k);
        landed.push_back({1, t.a});
        Src src = sk;
        if (src.k == SK::Rdata) {
            src.v += static_cast<u64>(p->a);
            src.n = 1;
        }
        b.var_writes.push_back({p->s1, src, addr, p->a});
    }
    // A constant stored narrower than the register holding it (a zeroed xmm stored one lane at a time)
    // or across several variables: each write is the bytes that land in its variable.
    if (lift_kind_off("data_store_const_width")) return;
    for (std::size_t e = 0; e < landed.size(); ++e) {
        Src& s = b.var_writes[first + e].src;
        const auto [count, from] = landed[e];
        if (s.k != SK::Const || count >= s.n) continue;
        const u64 shift = 8 * static_cast<u64>(from);
        s.v = (shift >= 64 ? 0 : s.v >> shift) & (count >= 8 ? ~u64{0} : (u64{1} << (8 * count)) - 1);
        s.n = count;
    }
}

void Analyzer::record(BodyOut& b, i64 off, u32 n, const std::vector<Tag>& tags, u32 addr) {
    struct Group {
        WriteKey key;
        Src      sk;
        u32      count{};
        i64      within{};
        Tag      first;
    };
    std::vector<Group> groups;
    const bool const_lanes = !lift_kind_off("data_store_const_lanes");
    for (u32 q = 0; q < n; ++q) {
        const std::optional<Tag> dp = place_frame(off + q, addr);
        if (!dp) continue;
        const Tag& t = tags[q];
        if (t.k == TK::Port && t.s1 == dp->s1) continue;   // intra-node shuffle
        const WriteKey key{dp->s1, dp->s3};
        Src sk = srckey(t);
        if (t.k == TK::Rdata) sk.v = static_cast<u64>(rdata_member_start(t, dp->a));
        // As in store_ed: a constant's byte continues a write only as the constant's next byte, so the same
        // immediate in two lanes, copied in whole (a point at 1, 1), is two writes.
        auto g = std::find_if(groups.begin(), groups.end(), [&](const Group& x) {
            return x.key == key && x.sk == sk && (!const_lanes || sk.k != SK::Const || t.a == x.first.a + x.count);
        });
        if (g == groups.end()) {
            groups.push_back({key, sk, 0, dp->a, t});
            g = groups.end() - 1;
        }
        ++g->count;
    }
    for (const Group& g : groups) {
        Src src = g.sk;
        if (src.k == SK::Rdata) {
            src.v += static_cast<u64>(g.within);
        } else if (src.k == SK::Const && g.count < g.first.n) {
            // one immediate store spanning several members: each gets its own bytes
            const u64 shift = 8 * static_cast<u64>(g.first.a);
            src.v = (shift >= 64 ? 0 : g.first.v >> shift) & (g.count >= 8 ? ~u64{0} : (u64{1} << (8 * g.count)) - 1);
            src.n = g.count;
        }
        auto w = std::find_if(b.writes.begin(), b.writes.end(), [&](const auto& kv) { return kv.first == g.key; });
        if (w == b.writes.end()) {
            b.writes.emplace_back(g.key, std::vector<Rec>{});
            w = b.writes.end() - 1;
        }
        w->second.push_back({src, g.count, g.within, addr, src.k == SK::Var ? g.first.a : 0});
    }
}

const std::vector<Analyzer::CtorStore>& Analyzer::ctor_stores(u32 rva) {
    if (const auto it = ctor_stores_.find(rva); it != ctor_stores_.end()) return it->second;
    std::vector<CtorStore> out;
    std::optional<u32> end;
    const auto pl = m_.proc_lengths().find(ctor_name_at_.at(rva));
    if (pl != m_.proc_lengths().end() && pl->second) end = rva + pl->second;
    else if (const auto fb = m_.function_bounds().find(rva); fb != m_.function_bounds().end()) end = fb->second;
    const std::optional<std::span<const u8>> raw = m_.bytes_at_rva(rva);
    if (end && raw && *end > rva) {
        // One straight pass: a constructor stores its defaults through `this`, and its only branch is a
        // default text's copy loop, whose indexed stores land in a text member this does not model.
        static const std::unordered_set<std::string_view> kValueStore{
            "mov", "movss", "movsd", "movups", "movaps", "movdqu", "movdqa", "movq", "movd"};
        static const std::unordered_set<std::string_view> kWholeCopy{"mov", "movups", "movaps", "movdqu", "movdqa"};
        using Bytes = std::array<u8, 16>;
        const auto le = [](u64 v) {
            Bytes out{};
            for (int q = 0; q < 8; ++q) out[q] = static_cast<u8>(v >> (8 * q));
            return out;
        };
        const auto keep_low = [](std::optional<Bytes>& v, u32 n) {
            if (v) std::fill(v->begin() + std::min<u32>(n, 16), v->end(), u8{0});
        };
        // A default loaded from read-only data (a vector's lanes, a symbol) is the bytes found there;
        // the load zeroes the rest of the register.
        const auto in_rdata = [&](u32 from, u32 size) {
            return std::any_of(m_.sections().begin(), m_.sections().end(), [&](const PeSection& sec) {
                return sec.name == ".rdata" && sec.virtual_address <= from && u64{from} + size <= u64{sec.virtual_address} + sec.virtual_size;
            });
        };
        const auto read_only = [&](const Insn& at, const Op& src) -> std::optional<Bytes> {
            if (src.type != Op::Mem || !src.base_rip || src.has_index || src.size == 0 || src.size > 16) return std::nullopt;
            const u32 from = static_cast<u32>(static_cast<i64>(at.end) + src.disp);
            const std::optional<std::span<const u8>> got = in_rdata(from, src.size) ? m_.bytes_at_rva(from) : std::nullopt;
            if (!got || got->size() < src.size) return std::nullopt;
            Bytes out{};
            std::copy_n(got->begin(), src.size, out.begin());
            return out;
        };
        std::array<std::optional<Bytes>, 32> known{};
        std::array<std::optional<u32>, 32> rdata_ptr{};   // `lea reg, [rip + x]` into .rdata: a default text's address
        std::array<bool, 32> self{};
        std::array<std::optional<i64>, 32> self_member{};   // `lea reg, [this + off]`: a copy loop's destination
        self[kRcx] = true;
        for (const Insn& i : decode(raw->first(std::min<std::size_t>(raw->size(), *end - rva)), rva)) {
            if (i.ret) break;
            if (i.mn == "call") {
                for (const int r : {kRax, kRcx, kRdx, kR8, kR9, 10, 11}) {
                    known[r].reset();
                    rdata_ptr[r].reset();
                    self[r] = false;
                    self_member[r].reset();
                }
                for (int r = kXmm0; r < kXmm0 + 6; ++r) known[r].reset();
                continue;
            }
            if (i.ops.empty()) continue;
            const Op& d = i.ops[0];
            if (d.type == Op::Mem) {
                if (!d.write || !d.has_base || d.has_index || d.base < 0 || d.base >= 32 || !self[d.base]) continue;
                std::optional<Bytes> v;
                std::optional<u32> text;
                if (kValueStore.contains(i.mn) && i.ops.size() == 2 && d.size <= 16) {
                    const Op& s = i.ops[1];
                    if (s.type == Op::Imm) v = le(s.imm);
                    else if (s.type == Op::Reg && s.reg >= 0 && s.reg < 32) v = known[s.reg];
                    keep_low(v, d.size);
                    if (i.mn == "mov" && d.size == 8 && s.type == Op::Reg && s.reg >= 0 && s.reg < 32) text = rdata_ptr[s.reg];
                }
                out.push_back({d.disp, d.size, v, i.rva, text});
                continue;
            }
            if (d.type != Op::Reg || !d.write || d.reg < 0 || d.reg >= 32) continue;
            const Op* s = i.ops.size() == 2 ? &i.ops[1] : nullptr;
            // `sub dst, src` with dst = this + off and src at a read-only text: the pointer form of a copy loop,
            // which stores at dst + src while src walks the text, so the member at off starts as that text
            if (s && i.mn == "sub" && s->type == Op::Reg && s->reg >= 0 && s->reg < 32 && self_member[d.reg] &&
                rdata_ptr[s->reg] && !lift_kind_off("data_ctor_text_copy"))
                out.push_back({*self_member[d.reg], 0, std::nullopt, i.rva, rdata_ptr[s->reg], true});
            self_member[d.reg].reset();
            if (s && i.mn == "lea" && d.size == 8 && s->type == Op::Mem && s->has_base && !s->has_index && s->base >= 0 &&
                s->base < 32 && self[s->base])
                self_member[d.reg] = s->disp;
            std::optional<Bytes> v;
            bool is_self = false;
            if (s && (i.mn == "xor" || i.mn == "xorps" || i.mn == "xorpd" || i.mn == "pxor") && s->type == Op::Reg &&
                s->raw_reg == d.raw_reg) {
                v = Bytes{};
            } else if (s && i.mn == "mov" && s->type == Op::Imm) {
                v = le(s->imm);
                keep_low(v, d.size);
            } else if (s && kWholeCopy.contains(i.mn) && s->type == Op::Reg && s->reg >= 0 && s->reg < 32) {
                v = known[s->reg];
                is_self = i.mn == "mov" && self[s->reg] && d.size == 8;
                if (i.mn == "mov") keep_low(v, d.size);
            } else if (s && kValueStore.contains(i.mn) && s->type == Op::Mem) {
                v = read_only(i, *s);
            }
            if (d.size < 4) v.reset();   // a byte or word write keeps the rest of the register
            known[d.reg] = v;
            self[d.reg] = is_self;
            std::optional<u32> text;
            if (s && i.mn == "lea" && d.size == 8 && s->type == Op::Mem && s->base_rip && !s->has_index) {
                const u32 from = static_cast<u32>(static_cast<i64>(i.end) + s->disp);
                if (in_rdata(from, 1)) text = from;
            } else if (s && i.mn == "mov" && d.size == 8 && s->type == Op::Reg && s->reg >= 0 && s->reg < 32) {
                text = rdata_ptr[s->reg];
            }
            rdata_ptr[d.reg] = text;
        }
    }
    return ctor_stores_.emplace(rva, std::move(out)).first->second;
}

// A trace call's arguments, from the registers and the outgoing stack slots: text pointers, 32-bit
// constants, the node's own members and EXECUTION_DATA members. The format's conversions say how many.
void Analyzer::lift_trace_call(BodyOut& b, const Regs& st, const Mem& mem, const Insn& i, i32 level) {
    if (b.trace.contains(i.rva)) return;   // a block walked again
    const auto fail = [&](const std::string& why) {
        if (!b.trace_error.empty()) return;
        char at[16];
        std::snprintf(at, sizeof at, "%x", i.rva);
        b.trace_error = std::string("the write_log call at ") + at + " " + why;
    };
    const auto slot_tags = [&](int k) {   // argument k: 2 is r8, 3 is r9, then the stack slots
        if (k == 2 || k == 3) return tags_of(st.get(k == 2 ? kR8 : kR9), 8, true);
        std::vector<Tag> tags(8);
        if (const Val sp = st.get(kRsp); sp.k == VK::Fref) {
            for (u32 q = 0; q < 8; ++q) {
                if (const auto at = mem.find(sp.a + 8 * k + q); at != mem.end()) tags[q] = at->second;
            }
        }
        return tags;
    };
    const auto slot_stored = [&](int k, u32 n) {   // a stack argument's first n bytes were all written
        if (k == 2 || k == 3) return true;
        const Val sp = st.get(kRsp);
        if (sp.k != VK::Fref) return false;
        for (u32 q = 0; q < n; ++q) {
            if (mem.find(sp.a + 8 * k + q) == mem.end()) return false;
        }
        return true;
    };
    const auto text_pointer = [&](const std::vector<Tag>& t) -> std::optional<std::string> {
        for (u32 q = 0; q < 8; ++q) {
            if (t[q].k != TK::Rdata || t[q].idx || t[q].a != t[0].a || t[q].b != q) return std::nullopt;
        }
        const std::optional<std::span<const u8>> raw = m_.bytes_at_rva(static_cast<u32>(t[0].a));
        if (!raw) return std::nullopt;
        const auto end = std::find(raw->begin(), raw->end(), u8{0});
        if (end == raw->end()) return std::nullopt;
        return std::string(raw->begin(), end);
    };
    const std::optional<std::string> format = text_pointer(slot_tags(2));
    if (!format) return fail("has a format that is not constant text");
    TraceCall c{0, false, level, *format, {}};
    // the operator lift reads what an accessor computed; the stock lift puts it in
    const auto computed = [&](TraceArg& a, int slot) {
        if (!b.node_local.empty() || lift_kind_off("expr_trace_computed")) return false;
        a.kind = TraceArg::Kind::Computed;
        a.value = log_argument_key(i.rva, slot);
        return true;
    };
    int k = 3;
    for (std::size_t p = format->find('%'); p != std::string::npos; p = format->find('%', p + 1)) {
        if (++p < format->size() && (*format)[p] == '%') continue;
        const std::size_t conv = format->find_first_of("diouxXcspnaAeEfFgG*", p);
        if (conv == std::string::npos) return fail("has a format with an unfinished conversion");
        // ll, I64, I, j, z and t read 8 bytes; every other integer conversion reads the int's 4
        const std::string_view length(format->data() + p, conv - p);
        const bool reads_qword = length.find("ll") != std::string_view::npos || length.find("I64") != std::string_view::npos ||
                                 (length.find('I') != std::string_view::npos && length.find("I32") == std::string_view::npos) ||
                                 length.find_first_of("jzt") != std::string_view::npos;
        p = conv;
        const char spec = (*format)[conv];
        const int slot = k++;
        const std::vector<Tag> t = slot_tags(slot);
        TraceArg& a = c.args.emplace_back();
        if (spec == 's') {
            const std::optional<std::string> text = text_pointer(t);
            if (!text) {
                if (computed(a, slot)) continue;
                return fail("passes a %s argument that is not constant text");
            }
            a.kind = TraceArg::Kind::Text;
            a.text = *text;
            continue;
        }
        if (std::string_view("diouxXc").find(spec) == std::string_view::npos) {
            return fail(std::string("has a %") + spec + " conversion");
        }
        const auto same = [&](u32 n, auto&& pred) {
            for (u32 q = 0; q < n; ++q) {
                if (t[q].k != t[0].k || t[q].s1 != t[0].s1 || t[q].s3 != t[0].s3 || !pred(t[q], q)) return false;
            }
            return true;
        };
        // a variable narrower than its slot, passed as the int a %d-style conversion reads: the compiler
        // widens an unsigned or bool member with zeros and stores those 4 bytes
        const auto narrow_variable = [&]() -> const EdVar* {
            if (reads_qword || t[0].k != TK::Var || t[0].s1 < 0 || t[0].a != 0) return nullptr;
            const auto var = std::find_if(ed_.begin(), ed_.end(), [&](const EdVar& e) { return e.name == in_.str(t[0].s1); });
            if (var == ed_.end() || (var->size != 1 && var->size != 2 && var->size != 4)) return nullptr;
            constexpr std::array<std::string_view, 7> kUnsigned{"bool8", "bool16", "uchar", "uint8", "ushort", "uint16", "wchar"};
            if (var->size < 4 && std::ranges::find(kUnsigned, std::string_view(var->tname)) == kUnsigned.end()) return nullptr;
            const u32 n = static_cast<u32>(var->size);
            if (!same(n, [&](const Tag& x, u32 q) { return x.a == static_cast<i64>(q); })) return nullptr;
            for (u32 q = n; q < 4; ++q) {
                if (t[q].k != TK::None) return nullptr;
            }
            if (!slot_stored(slot, 4) || lift_kind_off("accessor_variable_trace")) return nullptr;
            return &*var;
        };
        if (t[0].k == TK::Imm && t[0].n <= 4 && same(t[0].n, [&](const Tag& x, u32) { return x.v == t[0].v; })) {
            a.kind = TraceArg::Kind::Int;
            a.value = t[0].v & 0xffffffffu;
        } else if (t[0].k == TK::Port && t[0].s1 >= 0 && t[0].s3 >= 0 && !b.node_local.empty() && in_.str(t[0].s1) == b.node_local && t[0].a == 0 &&
                   same(8, [&](const Tag& x, u32 q) { return x.a == static_cast<i64>(q); })) {
            a.kind = TraceArg::Kind::Member;
            a.text = in_.str(t[0].s3);
        } else if (t[0].k == TK::Var && t[0].s1 >= 0 && same(8, [&](const Tag& x, u32 q) { return x.a == t[0].a + static_cast<i64>(q); })) {
            const auto var = std::find_if(ed_.begin(), ed_.end(), [&](const EdVar& e) { return e.name == in_.str(t[0].s1); });
            if (var == ed_.end()) return fail("passes an EXECUTION_DATA member the layout does not have");
            // by member, not by offset: our EXECUTION_DATA orders its members differently from stock's
            a.kind = TraceArg::Kind::Data;
            a.text = var->name;
            a.value = static_cast<u64>(t[0].a);
        } else if (const EdVar* narrow = narrow_variable()) {
            a.kind = TraceArg::Kind::Data;
            a.text = narrow->name;
            a.width = static_cast<u32>(narrow->size);
        } else if (t[0].k == TK::None && !b.node_local.empty() && c.args.size() >= 2 &&
                   c.args[c.args.size() - 2].kind == TraceArg::Kind::Text) {
            // a value copied out of a pull carries no tag; stock names its port in the text argument before it,
            // and the differential compares the formatted line
            a.kind = TraceArg::Kind::Member;
            a.text = "m_" + c.args[c.args.size() - 2].text;
        } else if (reads_qword || !computed(a, slot)) {
            return fail("passes argument " + std::to_string(k - 1) + " from a source of kind " +
                        std::to_string(static_cast<int>(t[0].k)) + " (" + std::to_string(t[0].s1) + "," +
                        std::to_string(t[0].s3) + "," + std::to_string(t[0].a) + ")");
        }
    }
    b.trace.emplace(i.rva, std::move(c));
}

void Analyzer::apply_ctor(i64 self, u32 ctor_rva, u32 call_addr) {
    for (const CtorStore& s : ctor_stores(ctor_rva)) {
        if (s.copies_text) {
            const std::optional<Tag> dp = place_frame(self + s.off, call_addr);
            if (!dp || dp->s3 < 0 || dp->a != 0) continue;
            CtorMember& cm = ctor_members_[{dp->s1, dp->s3}];
            cm.addr = s.addr;
            cm.copied_text = s.rdata;
            continue;
        }
        for (u32 q = 0; q < s.n; ++q) {
            const std::optional<Tag> dp = place_frame(self + s.off + q, call_addr);
            if (!dp || dp->s3 < 0 || dp->a < 0) continue;
            CtorMember& cm = ctor_members_[{dp->s1, dp->s3}];
            cm.addr = s.addr;
            cm.bytes[dp->a] = s.value && q < 16 ? std::optional<u8>((*s.value)[q]) : std::nullopt;
            if (q == 0 && s.rdata) cm.rdata[dp->a] = *s.rdata;
            const i64 own = s.rdata ? dp->a - q : -1;   // this store's own pointer survives its later bytes
            for (auto r = cm.rdata.begin(); r != cm.rdata.end();)
                r = r->first != own && r->first <= dp->a && dp->a < r->first + 8 ? cm.rdata.erase(r) : std::next(r);
        }
    }
}

void Analyzer::call(BodyOut& b, Regs& st, Mem& mem, const Insn& i) {
    std::optional<std::pair<bool, u32>> tgt;   // (through the import-style global, rva)
    for (const Op& o : i.ops) {
        if (o.type == Op::Imm) tgt = {false, static_cast<u32>(o.imm)};
        else if (o.type == Op::Mem && o.base_rip) tgt = {true, static_cast<u32>(static_cast<i64>(i.end) + o.disp)};
    }
    if (tgt && tgt->first && log_slots_.contains(tgt->second)) {
        b.writes_log = true;
        b.log_sites.insert(i.rva);
        const Val level = st.get(kRdx);
        b.log_levels.push_back(level.k == VK::Imm ? static_cast<i64>(level.v) : -1);
        if (level.k == VK::Imm && level.v != 8) lift_trace_call(b, st, mem, i, static_cast<i32>(level.v));
    } else {
        b.call_sites.insert(i.rva);
        if (tgt && tgt->first && cls_of_fn_.contains(tgt->second)) {
            const Val node = st.get(kR8);
            const NodeLocal* n = node.k == VK::Fref ? local_at(node.a, i.rva) : nullptr;
            b.engine_calls[i.rva] = n && n->l->off == node.a ? in_.str(n->alias) : std::string{};
        } else if (tgt && tgt->first && portfunc_.contains(tgt->second)) {
            b.pull_calls.insert(i.rva);
        }
    }
    if (tgt && !tgt->first && ctor_name_at_.contains(tgt->second)) {
        if (const Val self = st.get(kRcx); self.k == VK::Fref) apply_ctor(self.a, tgt->second, i.rva);
    }
    // a node's own Execute compiled into the module fills that node's members in place: read back after it,
    // they are the node's outputs, not the stores the body made before the call
    if (tgt && !tgt->first && !lift_kind_off("data_inline_execute")) {
        const auto ex = execute_classes_at_.find(tgt->second);
        const Val self = st.get(kRcx);
        const NodeLocal* l = ex != execute_classes_at_.end() && self.k == VK::Fref ? local_at(self.a, i.rva) : nullptr;
        if (l && l->l->off == self.a && std::find(ex->second.begin(), ex->second.end(), l->l->tname) != ex->second.end()) {
            for (const FrameMember& fm : l->l->members) {
                if (fm.name == "thread__") continue;
                mem.erase(mem.lower_bound(self.a + fm.off), mem.lower_bound(self.a + fm.off + std::max<i64>(fm.size, 1)));
            }
        }
    }
    std::optional<Val> result;
    if (tgt && tgt->first) {
        const auto pf = portfunc_.find(tgt->second);
        if (pf != portfunc_.end()) {
            const Val r8 = st.get(kR8);
            if (r8.k == VK::Fref) {
                const std::string& cls = pf->second.first;
                std::string port = pf->second.second;
                if (port.starts_with("output_")) port.erase(0, 7);
                const std::optional<PortBytes> pb = port_bytes(tpi_, cls, port);
                if (const std::optional<Tag> p = place_frame(r8.a, i.rva)) {
                    // the pull copies the whole output: 24 bytes for an actor, 8 for a symbol
                    const i64 n = pb && pb->size ? pb->size : 4;
                    for (i64 q = 0; q < n; ++q) {
                        Tag t = *p;
                        t.a = q;
                        mem[r8.a + q] = t;
                    }
                } else if (nodes_.empty() && pb) {
                    // A flow body with an accessor the compiler inlined pulls its output into a plain
                    // local; tagged by class and port, named by the row assembly. A one-lane pull
                    // (output_x of a vector output) also names the lane's byte offset.
                    const std::string tag = "inline:" + cls + ":" + pb->member +
                                            (pb->lane ? "+" + std::to_string(pb->at) : std::string());
                    const i32 id = in_.id(tag);
                    for (i64 q = 0; q < pb->size; ++q) mem[r8.a + q] = Tag{TK::Expr, false, id, -1, -1, pb->at + q};
                }
            }
        }
    } else if (tgt) {
        const auto ex = expr_at_.find(tgt->second);
        if (ex != expr_at_.end()) {
            b.called_accessors.insert(ex->second);
            Val v;
            v.k = VK::Eret;
            v.s = ex->second == kCurveSourcePrefix ? in_.id(std::string(kCurveSourcePrefix) + format_hex("%x", i.rva))
                                                   : in_.id(ex->second);
            result = v;
            // An aggregate result comes back through the hidden buffer rcx points at.
            const Val rcx = st.get(kRcx);
            if (rcx.k == VK::Fref) {
                for (const FrameLocal& l : *fm_) {
                    if (l.reg == kCvRsp && l.off == rcx.a && l.size > 8)
                        for (i64 q = 0; q < l.size; ++q) mem[rcx.a + q] = Tag{TK::Expr, false, v.s, -1, -1, q};
                }
                // a text result into a compiler temporary the PDB does not name: the buffer was staged by
                // its default-construction copy, and the result replaces that text on this path
                if (staged_texts_.contains(rcx.a)) mem[rcx.a] = Tag{TK::Expr, false, v.s, -1, -1, 0};
            }
        }
    }
    // MSVC's whole-program register allocation keeps a value in a volatile register its known callee
    // never writes: an execute body holds the thread in r11 across its leaf accessor, the graph in r10
    // across a static math leaf.
    std::optional<std::array<bool, 32>> kept;
    if (tgt && (result || (!tgt->first && !lift_kind_off("data_call_keeps_unwritten_regs")))) kept = callee_writes(tgt->second);
    for (const int r : kVolatile) {
        if (!kept || (*kept)[static_cast<std::size_t>(r)]) st.r[static_cast<std::size_t>(r)] = Val{};
    }
    if (result) {
        st.r[kRax] = *result;
        st.r[kXmm0] = *result;
    }
}

void Analyzer::step(BodyOut& b, Regs& st, Mem& mem, const Insn& i) {
    const std::string& mn = i.mn;
    const std::vector<Op>& ops = i.ops;
    const u32 addr = i.rva;
    for (const Op& o : ops) {
        if (o.type != Op::Mem || o.base_rip || seen_mem_.contains(addr)) continue;
        const MemRef src = msrc(o, st, i, true);

        if (src.kind == MemRef::Frame) {
            if (place_frame(src.off, addr)) ++b.n_named;
            else ++b.n_scratch;
        } else if (src.kind == MemRef::Data || src.kind == MemRef::Graph || src.kind == MemRef::Thread ||
                   src.kind == MemRef::Expr) {
            ++b.n_named;
        } else {
            ++b.n_unres;
        }
    }
    seen_mem_.insert(addr);

    if (i.ret) {
        if (retkind_ == RetKind::Scalar) {
            ret(b, st.get(kRax), 8);
            ret(b, st.get(kXmm0), 8);
        }
        return;
    }
    // a tail jump into another port's accessor returns what that accessor returns
    if (mn == "jmp" && retkind_ == RetKind::Scalar && !i.ops.empty() && i.ops[0].type == Op::Imm &&
        !lift_kind_off("op_expression_tail_jump")) {
        const auto ex = expr_at_.find(static_cast<u32>(i.ops[0].imm));
        if (ex != expr_at_.end() && ex->second.starts_with("expression_")) {
            Val v;
            v.k = VK::Eret;
            v.s = in_.id(ex->second);
            ret(b, v, 8);
            return;
        }
    }
    if (mn == "nop" || mn == "int3" || mn == "leave") return;
    if (mn == "push" || mn == "pop") {
        const Val sp = st.get(kRsp);
        st.r[kRsp] = sp.k == VK::Fref ? fref(sp.a + (mn == "push" ? -8 : 8)) : Val{};
        if (mn == "pop" && !ops.empty() && ops[0].type == Op::Reg) st.set(ops[0].reg, Val{});
        return;
    }
    if (i.jump || mn == "call") {
        if (const Val r8 = st.get(kR8); r8.k == VK::Fref)
            if (const std::optional<Tag> p = place_frame(r8.a, addr)) last_use_[p->s1] = std::max(last_use_[p->s1], addr);
    }
    if (mn == "call") {
        call(b, st, mem, i);
        return;
    }
    if ((mn == "sub" || mn == "add") && ops.size() == 2 && ops[0].type == Op::Reg && ops[1].type == Op::Imm) {
        const Val v = st.get(ops[0].reg);
        const i64 k = mn == "add" ? static_cast<i64>(ops[1].imm) : -static_cast<i64>(ops[1].imm);
        Val out;
        if (v.k == VK::Fref) out = fref(v.a + k);
        else if (v.k == VK::Sptr) out = Val{VK::Sptr, v.a + k, 0, 0, 0, v.s};
        st.set(ops[0].reg, out);
        return;
    }
    if (mn == "sub" && ops.size() == 2 && ops[0].type == Op::Reg && ops[1].type == Op::Reg) {
        const Val v = st.get(ops[0].reg), f = st.get(ops[1].reg);
        if (v.k == VK::Sptr && f.k == VK::Fref) {
            st.set(ops[0].reg, Val{VK::Sdelta, v.a, f.a, 0, 0, v.s});
            st.flags = Val{};
            return;
        }
        if (v.k == VK::Fref && f.k == VK::Sptr) {
            st.set(ops[0].reg, Val{VK::Fdelta, v.a, f.a, 0, 0, f.s});
            st.flags = Val{};
            return;
        }
    }
    if (mn == "lea" && ops.size() == 2 && ops[0].type == Op::Reg) {
        const MemRef src = msrc(ops[1], st, i, false);
        Val v;
        if (src.kind == MemRef::Frame) v = fref(src.off);
        else if (src.kind == MemRef::Rip) v = Val{VK::Rip, src.off};
        // MSVC derives a log's level from a constant another register still holds
        const Val base = ops[1].has_base && !ops[1].has_index && ops[1].base >= 0 ? st.get(ops[1].base) : Val{};
        if (base.k == VK::Imm && ops[0].size >= 4 && !lift_kind_off("log_level_lea")) {
            v.k = VK::Imm;
            v.n = ops[0].size;
            v.v = base.v + static_cast<u64>(ops[1].disp);
            if (v.n == 4) v.v = static_cast<u32>(v.v);
        }
        st.set(ops[0].reg, v);
        return;
    }
    if ((mn == "xorps" || mn == "xorpd" || mn == "pxor" || mn == "xor") && ops.size() == 2 &&
        ops[0].type == Op::Reg && ops[1].type == Op::Reg && ops[0].raw_reg == ops[1].raw_reg) {
        Val v;
        v.k = VK::Imm;
        v.n = ops[0].size;
        st.set(ops[0].reg, v);
        return;
    }
    if (mn.starts_with("cmov") && ops.size() == 2 && ops[0].type == Op::Reg && ops[1].type == Op::Reg) {
        // Two addresses, value_true and value_false, and a conditional move between them lower a CONDITION node: arms
        // in the same node local select that node's output port.
        const Val av = st.get(ops[0].reg), cv = st.get(ops[1].reg);
        Val res;
        if (av.k == VK::Fref && cv.k == VK::Fref) {
            const NodeLocal* la = local_at(av.a, addr);
            const NodeLocal* lc = local_at(cv.a, addr);
            if (la && lc && la->alias == lc->alias) {
                res.k = VK::Fsel;
                res.a = av.a;
                res.b = cv.a;
                res.s = la->alias;
            }
        }
        st.set(ops[0].reg, res);
        return;
    }

    static const std::unordered_map<std::string_view, u32> kMovWidth{
        {"mov", 0},    {"movzx", 0},  {"movsxd", 0},  {"movsx", 0},  {"movss", 4},  {"movsd", 8},
        {"movaps", 16}, {"movups", 16}, {"movdqa", 16}, {"movdqu", 16}, {"movq", 8}, {"movd", 4}};
    if (const auto mw = kMovWidth.find(mn); mw != kMovWidth.end() && ops.size() == 2) {
        const Op& d = ops[0];
        const Op& sv = ops[1];
        const u32 w = mw->second;
        if (d.type == Op::Mem) {
            const u32 n = w ? w : d.size;
            const MemRef dst = msrc(d, st, i, true);
            Val val;
            if (sv.type == Op::Imm) val = Val{VK::Imm, 0, 0, sv.imm, n};
            else if (sv.type == Op::Reg) val = st.get(sv.reg);
            if (dst.kind == MemRef::Data) {
                store_ed(b, dst.off, n, val, addr);
            } else if (dst.kind == MemRef::Retbuf) {
                ret(b, val, n);
            } else if (dst.kind == MemRef::Frame && dst.idx) {
                // A copy loop stores each byte at its counter, then the NUL at its count. The NUL alone
                // is the empty text; after the loop's own stores it only ends the text they wrote.
                if (val.k == VK::Imm && val.v == 0 && n == 1) {
                    if (b.copied_texts.contains(dst.off)) {
                        // the loop runs zero times only for an empty source, so the buffer holds the source text
                        // on that path too
                        if (const auto c = copied_member_texts_.find(dst.off); c != copied_member_texts_.end()) {
                            if (auto loop = c->second.lower_bound(addr); loop != c->second.begin()) {
                                --loop;
                                for (std::size_t q = 0; q < loop->second.size(); ++q) mem[dst.off + static_cast<i64>(q)] = loop->second[q];
                            }
                        }
                        return;
                    }
                } else {
                    b.copied_texts.insert(dst.off);
                    // a byte copied from a constructor's empty init arrived by a store not followed
                    if (val.k == VK::Load && !val.load.empty() && val.load[0].k == TK::Imm) val = Val{};
                }
                const std::optional<Tag> p = place_frame(dst.off, addr);
                // a text staged in a frame buffer the PDB does not name, read back by a later copy
                if (!p && !(val.k == VK::Imm && val.v == 0 && n == 1)) {
                    const Tag t = tags_of(val, 1, true)[0];
                    const auto [it, fresh] = staged_texts_.try_emplace(dst.off, t);
                    if (!fresh && !(it->second == t)) it->second = Tag{TK::Conflict};
                    if (const auto r = mem.find(dst.off); r != mem.end() && r->second.k == TK::Expr) mem.erase(r);
                }
                if (p && p->s3 >= 0) {
                    const NodeLocal* l = local_at(dst.off, addr);
                    i64 sz = 1;
                    if (l)
                        for (const FrameMember& fm : l->l->members)
                            if (fm.name == in_.str(p->s3)) sz = fm.size ? fm.size : 1;
                    store(b, mem, dst.off, static_cast<u32>(sz), val, addr);
                    if (!(val.k == VK::Imm && val.v == 0 && n == 1)) copied_member_texts_[dst.off][addr] = tags_of(val, static_cast<u32>(sz), true);
                }
            } else if (dst.kind == MemRef::Frame) {
                staged_texts_.erase(staged_texts_.lower_bound(dst.off), staged_texts_.lower_bound(dst.off + n));
                store(b, mem, dst.off, n, val, addr);
            }
            return;
        }
        if (d.type == Op::Reg) {
            const u32 n = w ? w : sv.size;
            Val v;
            if (sv.type == Op::Imm) {
                v = Val{VK::Imm, 0, 0, sv.imm, n};
            } else if (sv.type == Op::Reg) {
                v = st.get(sv.reg);
            } else if (sv.type == Op::Mem) {
                const MemRef src = msrc(sv, st, i, true);
                v.k = VK::Load;
                switch (src.kind) {
                case MemRef::Thread:
                    v = src.off == 0 ? Val{VK::Sptr, 0, 0, 0, 0, kSptrGraph} : Val{};
                    break;
                case MemRef::Graph:
                    v = src.off == 104 ? Val{VK::Sptr, 0, 0, 0, 0, kSptrData} : Val{};
                    break;
                case MemRef::Frame:
                    for (u32 q = 0; q < n; ++q) {
                        const auto staged = staged_texts_.find(src.off + q);
                        const auto result = mem.find(src.off + q);
                        if (staged != staged_texts_.end() && result != mem.end() && result->second.k == TK::Expr)
                            v.load.push_back(result->second);
                        else
                            v.load.push_back(staged != staged_texts_.end() ? staged->second : origin(mem, src.off + q, addr));
                    }
                    break;
                case MemRef::Data:
                    for (u32 q = 0; q < n; ++q) {
                        const std::optional<Tag> t = place_ed(src.off + q);
                        v.load.push_back(t ? *t : Tag{});
                    }
                    break;
                case MemRef::Rip:
                    if (src.idx) {
                        v.load.assign(std::max<u32>(1, n), Tag{TK::Rdata, true, -1, -1, -1, src.off, 0});
                    } else {
                        for (u32 q = 0; q < n; ++q) v.load.push_back(Tag{TK::Rdata, false, -1, -1, -1, src.off, q});
                    }
                    break;
                case MemRef::Expr:
                    for (u32 q = 0; q < n; ++q) v.load.push_back(Tag{TK::Expr, false, src.s, -1, -1, src.off + q});
                    break;
                case MemRef::Fsel: {
                    const NodeLocal* l = local_at(src.off, addr);
                    std::optional<i32> outm;
                    if (l)
                        for (const FrameMember& fm : l->l->members)
                            if (fm.name == "output" || fm.name.ends_with("_out") || fm.name.starts_with("output_")) {
                                outm = in_.id(fm.name);
                                break;
                            }
                    if (l && outm) {
                        for (u32 q = 0; q < n; ++q) v.load.push_back(Tag{TK::Port, false, src.s, l->cls, *outm, q});
                    } else {
                        v = Val{};
                    }
                    break;
                }
                default: v = Val{}; break;
                }
            }
            st.set(d.reg, v);
            return;
        }
    }
    // An increment in place at data + k: the compiler folded a set-variable's accessor (`var + 1`) into a
    // read-modify-write of the variable, so the write's value is that accessor.
    static const std::unordered_set<std::string_view> kReadModifyWrite{"inc", "dec", "add", "sub", "neg", "not",
                                                                        "and", "or",  "xor", "shl", "shr", "sar"};
    if (!ops.empty() && ops[0].type == Op::Mem && ops[0].write && kReadModifyWrite.contains(mn)) {
        const MemRef dst = msrc(ops[0], st, i, true);
        if (dst.kind == MemRef::Data) {
            Val value;
            if (own_accessor_ >= 0) {
                value.k = VK::Eret;
                value.s = own_accessor_;
            }
            store_ed(b, dst.off, ops[0].size, value, addr);
        }
    }
    // Everything else is an expression over its operands: the named places it reads are carried
    // through arithmetic, comparisons and flags as a DERIVED value.
    if (mn == "cmp" || mn == "test" || mn == "comiss" || mn == "comisd" || mn == "ucomiss" || mn == "ucomisd" ||
        mn == "ptest") {
        if (mn == "cmp" && ops.size() == 2 && ops[0].type == Op::Reg && ops[1].type == Op::Reg) {
            const VK x = st.get(ops[0].reg).k, y = st.get(ops[1].reg).k;
            if ((x == VK::Fref && y == VK::Sptr) || (x == VK::Sptr && y == VK::Fref)) st.apart_cmp = addr;
        }
        std::vector<std::vector<std::string>> parts;
        for (const Op& o : ops) parts.push_back(val_origins(o, st, mem, i, addr));
        st.flags = derive_or_none(parts);
        return;
    }
    if (mn.starts_with("set") && ops.size() == 1 && ops[0].type == Op::Reg) {
        st.set(ops[0].reg, st.flags ? *st.flags : Val{});
        return;
    }
    if (mn.starts_with("j")) return;
    bool wrote = false;
    for (const Op& o : ops) {
        if (o.type != Op::Reg || !o.write || o.reg < 0) continue;
        std::vector<std::vector<std::string>> parts;
        for (const Op& x : ops) parts.push_back(val_origins(x, st, mem, i, addr));
        st.set(o.reg, derive_or_none(parts));
        wrote = true;
    }
    if (wrote) st.flags = ops[0].type == Op::Reg ? st.get(ops[0].reg) : Val{};
}

// ---- row assembly (lift_all.py) -----------------------------------------------------------------

const std::set<std::string_view> kInternal{"thread__", "nodehash", "userdata__", "refcount__"};

bool is_internal(const std::string& m) { return kInternal.contains(m) || m.ends_with("__"); }

bool is_output_name(const std::string& m) {
    return m == "output" || m.starts_with("output_") || m.ends_with("_out");
}

// {class: member names the script's port table registers as outputs}
std::map<std::string, std::set<std::string>> class_outputs(const ScriptModule& m, const Tpi& tpi) {
    std::map<std::string, std::set<std::string>> out;
    for (const auto& [nm, rva] : m.data_symbols()) {
        const std::size_t sep = nm.find("::");
        if (sep == std::string::npos || !nm.ends_with("_offset")) continue;
        const std::string cls = nm.substr(0, sep);
        std::string port = nm.substr(sep + 2, nm.size() - sep - 2 - 7);
        if (!port.starts_with("output_")) continue;
        port.erase(0, 7);
        std::optional<std::string> hit;
        for (const auto& [off, mi] : tpi.struct_map(cls)) {
            const std::string& cand = mi.name;
            if ((port == cand || port.starts_with(cand + "_")) && (!hit || cand.size() > hit->size())) hit = cand;
        }
        out[cls].insert(hit ? *hit : port);
    }
    return out;
}


std::string text(const std::optional<std::string>& s) { return s ? *s : std::string("-"); }

}  // namespace

struct BodyFrames::Impl {
    explicit Impl(const ScriptModule& m) : an(m) {}
    Analyzer                                                       an;
    std::unordered_map<std::string, std::vector<BodyFrames::Local>> locals;
    std::unordered_map<std::string, std::map<i64, StructMember>>    structs;
};

BodyFrames::BodyFrames(const ScriptModule& m) : impl_(std::make_unique<Impl>(m)) {
    for (const auto& [proc, frame] : impl_->an.frames()) {
        std::vector<Local>& out = impl_->locals[proc];
        for (const FrameLocal& l : frame) out.push_back({l.name, l.tname, l.size, !l.members.empty()});
    }
}

BodyFrames::~BodyFrames() = default;

BodyFrames::Analysis BodyFrames::analyse(const std::string& proc) {
    std::string err = impl_->an.open_frame(proc);
    return {std::move(err), impl_->an.ret_kind() == RetKind::Buffer, impl_->an.frame_top()};
}

std::optional<BodyFrames::Place> BodyFrames::place(i64 off, u32 addr) {
    const std::optional<Tag> t = impl_->an.place_at(off, addr);
    if (!t) return std::nullopt;
    const Interner& in = impl_->an.strings();
    Place p{in.str(t->s1), in.str(t->s2), std::nullopt, t->a};
    if (t->s3 >= 0) p.member = in.str(t->s3);
    return p;
}

const std::vector<BodyFrames::Local>* BodyFrames::locals(const std::string& proc) const {
    const auto it = impl_->locals.find(proc);
    return it == impl_->locals.end() ? nullptr : &it->second;
}

std::vector<std::string> BodyFrames::framed_procs() const {
    std::vector<std::string> out;
    for (const auto& [proc, locals] : impl_->locals) out.push_back(proc);
    std::sort(out.begin(), out.end());
    return out;
}

const std::map<i64, StructMember>& BodyFrames::struct_map(const std::string& name) {
    const auto [it, fresh] = impl_->structs.try_emplace(name);
    if (fresh) {
        for (const auto& [off, mi] : impl_->an.tpi().struct_map(name)) it->second.emplace(off, StructMember{mi.name, mi.tname, mi.size});
    }
    return it->second;
}

std::unordered_map<std::string, std::vector<DataVariable>> pdb_struct_members(const ScriptModule& m, std::span<const std::string> names) {
    std::unordered_map<std::string, std::vector<DataVariable>> out;
    if (names.empty()) return out;
    const Tpi tpi(m.pdb_stream(2));
    for (const std::string& name : names) {
        const StructDef* d = tpi.find(name);
        if (!d) continue;
        std::vector<DataVariable>& members = out[name];
        for (const TypeMember& tm : d->members) members.push_back({tm.off, tm.name, tpi.tsize(tm.ti)});
    }
    return out;
}

// Names the engine node an accessor's trace at `at` belongs to: the last function__ call before it, with
// only output pulls between the two and none after the trace before the next engine call. Codegen writes
// the trace at exactly that point, so any other placement is refused. Returns why, or empty.
static std::string attribute_expression_trace(const BodyOut& b, u32 at, TraceCall& c) {
    char where[48];
    std::snprintf(where, sizeof where, "the write_log call at %x ", at);
    if (lift_kind_off("expr_node_trace")) return where + std::string("writes a trace from an expression accessor");
    const auto next = b.engine_calls.lower_bound(at);
    if (next == b.engine_calls.begin()) return where + std::string("comes before the accessor runs an engine node");
    const auto& [ran_at, local] = *std::prev(next);
    const std::string_view hex = local.starts_with("node_") ? std::string_view(local).substr(5) : std::string_view{};
    u64 node = 0;
    const auto [end, ec] = std::from_chars(hex.data(), hex.data() + hex.size(), node, 16);
    if (hex.empty() || ec != std::errc{} || end != hex.data() + hex.size())
        return where + std::string("follows an engine call whose node the frame map does not place");
    for (auto s = b.call_sites.upper_bound(ran_at); s != b.call_sites.end() && *s < at; ++s) {
        if (!b.pull_calls.contains(*s)) return where + std::string("sits after a call other than its node's output pulls");
    }
    const u32 until = next == b.engine_calls.end() ? UINT32_MAX : next->first;
    for (auto s = b.call_sites.upper_bound(at); s != b.call_sites.end() && *s < until; ++s) {
        if (b.pull_calls.contains(*s)) return where + std::string("comes before one of its node's output pulls");
    }
    c.node = node;
    c.after_inputs = true;
    return {};
}

// A trace an accessor writes before it makes any other call, behind only traces that open it too, reads no
// engine output: codegen writes it first in the accessor of each port the body computes.
static bool opens_accessor(const BodyOut& b, u32 at, std::size_t opened) {
    if (!b.call_sites.empty() && *b.call_sites.begin() < at) return false;
    if (static_cast<std::size_t>(std::distance(b.log_sites.begin(), b.log_sites.lower_bound(at))) != opened) return false;
    return !lift_kind_off("accessor_variable_trace");
}

std::unordered_map<u32, std::vector<std::string>> in_module_executes(const ScriptModule& m) {
    std::unordered_map<u32, std::vector<std::string>> at;
    for (const auto& [nm, rva] : m.symbols()) {
        const std::size_t sep = nm.find("::");
        if (sep != std::string::npos && nm.compare(sep, std::string::npos, "::Execute") == 0)
            at[rva].push_back(nm.substr(0, sep));
    }
    return at;
}

DataEdgeLift lift_data_edges(const ScriptModule& m) {
    Analyzer an(m);
    Interner& in = an.strings();
    DataEdgeLift out;
    out.asset = m.asset();
    for (const auto& v : an.data_variables()) out.data_variables.push_back({v.off, v.name, v.size});

    std::vector<std::string> names;
    for (const auto& [nm, rva] : m.symbols())
        if (nm.starts_with("expression_") || node_body_digits(nm)) names.push_back(nm);
    std::sort(names.begin(), names.end());

    std::set<std::pair<std::string, std::string>> wired_ports;
    for (const std::string& n : names) {
        if (!n.starts_with("expression_")) continue;
        const std::string t = n.substr(11);
        const std::size_t i = t.find('_');
        if (i != std::string::npos && i > 0) wired_ports.emplace("node_" + t.substr(0, i), t.substr(i + 1));
    }
    const std::map<std::string, std::set<std::string>> outputs = class_outputs(m, an.tpi());

    struct PortEdge {
        std::string proc, dst_node, dst_port;
        Src         src;
    };
    struct VarWriteRow {
        std::string proc;
        i32         var{};
        Src         src;
        u32         addr{};
        i64         at{};
    };
    std::vector<PortEdge> portedges;
    std::vector<VarWriteRow> varwrites;

    for (const std::string& n : names) {
        BodyOut b = an.analyse(n);
        if (!b.err.empty()) {
            out.bodies.push_back({n, b.err});
            continue;
        }
        // What an expression RETURNS is the edge into the wired input port it is named after.
        if (n.starts_with("expression_") && !b.returns.empty()) {
            const std::string t = n.substr(11);
            const std::size_t i2 = t.find('_');
            std::string dstn, dstp;
            if (i2 != std::string::npos && i2 > 0) {
                dstn = "node_" + t.substr(0, i2);
                dstp = t.substr(i2 + 1);
            }
            std::vector<Src> seen;
            for (const Src& r : b.returns) {
                if (std::find(seen.begin(), seen.end(), r) != seen.end()) continue;
                seen.push_back(r);
                portedges.push_back({n, dstn, dstp, r});
            }
        }
        for (const VarWrite& w : b.var_writes) varwrites.push_back({n, w.var, w.src, w.addr, w.at});
        std::unordered_map<std::string, std::string> clsof;
        for (const LiftedLocal& l : b.locals) clsof[l.name] = l.type_class;

        std::string unread_default;
        for (const Binding& bd : b.bindings) {
            const std::string dl = in.str(bd.local);
            const auto c = clsof.find(dl);
            const std::string cls = c == clsof.end() ? std::string{} : c->second;
            const std::string member = bd.member ? bd.member->substr(0, bd.member->find('.')) : std::string{};
            const auto outs = outputs.find(cls);
            if (bd.member && (is_internal(member) || (outs != outputs.end() && outs->second.contains(member)) ||
                              is_output_name(member)))
                continue;
            const Src& s = bd.rec.src;
            const u32 addr = bd.rec.addr;
            if (bd.literal_before && bd.member)
                out.overwritten_constants.push_back({n, false, bd.literal_before->src.v, dl, cls, bd.member, bd.literal_before->addr});
            switch (s.k) {
            case SK::Node:
                out.data_edges.push_back({n, false, in.str(s.s1), in.str(s.s2),
                                          s.s3 >= 0 ? std::optional<std::string>(in.str(s.s3)) : std::nullopt, {}, dl,
                                          cls, bd.member, addr});
                break;
            case SK::Var: out.variable_edges.push_back({n, in.str(s.s1), dl, cls, bd.member, addr, bd.component}); break;
            case SK::Const:
            case SK::Rdata:
                // the port's accessor fills it through the rcx buffer, which the body's dataflow does
                // not follow: the lane stores it sees are the buffer's init
                if (bd.member && member != *bd.member && wired_ports.contains({dl, member})) {
                    out.skipped_constants.push_back({n, s.k == SK::Rdata, s.v, dl, cls, bd.member, addr});
                    break;
                }
                if (bd.ctor_default && wired_ports.contains({dl, member})) break;
                out.constants.push_back({n, s.k == SK::Rdata, s.v, dl, cls, bd.member, addr});
                break;
            case SK::Expr: out.root_edges.push_back({n, in.str(s.s1), dl, cls, bd.member, addr}); break;
            case SK::Unknown:
                if (bd.ctor_default && bd.member && !wired_ports.contains({dl, member}) && unread_default.empty())
                    unread_default = dl + " '" + *bd.member + "' keeps its constructor's default, stored at " +
                                     format_hex("0x%x", addr) + " by an instruction the lift cannot evaluate";
                break;
            case SK::Derived: {
                DataEdgeRow row;
                row.proc = n;
                row.derived = true;
                row.contributors = an.contributors(s.s1);
                row.dst_node = dl;
                row.dst_class = cls;
                row.dst_port = bd.member;
                row.addr = addr;
                out.data_edges.push_back(std::move(row));
                break;
            }
            default: break;
            }
        }
        if (!unread_default.empty()) {
            out.bodies.push_back({n, std::move(unread_default)});
            continue;
        }
        DataBodyRow body;
        body.proc = n;
        body.instructions = b.n_ins;
        body.blocks = b.n_blocks;
        body.joins = b.n_joins;
        body.locals = std::move(b.locals);
        body.mem_named = b.n_named;
        body.mem_scratch = b.n_scratch;
        body.mem_unresolved = b.n_unres;
        body.pins = std::move(b.pins);
        body.writes_log = b.writes_log;
        body.log_levels = std::move(b.log_levels);
        body.trace_error = std::move(b.trace_error);
        body.called_accessors.assign(b.called_accessors.begin(), b.called_accessors.end());
        // stock writes the "executed" line before anything else and the input values right before Execute
        for (auto& [rva, c] : b.trace) {
            if (b.node_local.empty()) {
                if (opens_accessor(b, rva, body.head_trace.size())) {
                    body.head_trace.push_back(std::move(c));
                    continue;
                }
                // an accessor runs its engine nodes inline, and stock writes each one's trace right after the
                // node's output pulls: the trace belongs to the engine node that ran last before it
                if (std::string why = attribute_expression_trace(b, rva, c); body.trace_error.empty() && !why.empty())
                    body.trace_error = std::move(why);
                body.trace.push_back(std::move(c));
                continue;
            }
            const auto before = static_cast<std::size_t>(std::distance(b.call_sites.begin(), b.call_sites.lower_bound(rva)));
            c.node = b.node_local.empty() ? 0 : std::stoull(b.node_local.substr(5), nullptr, 16);
            c.after_inputs = before != 0;
            const bool reads_node = std::ranges::any_of(c.args, [](const TraceArg& a) { return a.kind == TraceArg::Kind::Member; });
            if (body.trace_error.empty() && before != 0 && b.call_sites.size() - before != 1) {
                body.trace_error = "a write_log call sits between the body's other calls";
            } else if (body.trace_error.empty() && before == 0 && reads_node) {
                body.trace_error = "a write_log call reads the node before its inputs are filled";
            }
            body.trace.push_back(std::move(c));
        }
        out.bodies.push_back(std::move(body));
    }

    // An `inline:<CLS>:<port>` source is an output an execute_node_<id> body pulled from an expression
    // the compiler inlined: it names the accessor expression_<id>_* whose lifted return is that same
    // class's port, when exactly one does; otherwise it stays unknown.
    using Out = std::optional<std::pair<std::string, std::string>>;
    std::vector<std::pair<std::string, std::set<Out>>> returns;
    for (const PortEdge& e : portedges) {
        auto r = std::find_if(returns.begin(), returns.end(), [&](const auto& kv) { return kv.first == e.proc; });
        if (e.src.k == SK::Node) {
            if (r == returns.end()) r = returns.insert(returns.end(), {e.proc, {}});
            r->second.insert(std::pair<std::string, std::string>{in.str(e.src.s2), in.opt(e.src.s3)});
        } else if (e.src.k != SK::Unknown) {
            if (r == returns.end()) r = returns.insert(returns.end(), {e.proc, {}});
            r->second.insert(std::nullopt);
        }
    }
    const auto is_inline = [&](const Src& s) { return s.k == SK::Expr && in.str(s.s1).starts_with("inline:"); };
    // One-lane pulls name the accessor only together: each lane stored into the same lane of one
    // variable the vector's size, every lane once, is the whole value copied.
    struct LaneWrites {
        std::map<i64, std::size_t> by_lane;
        std::vector<std::size_t>   all;
        bool                       whole = true;
    };
    std::map<std::tuple<std::string, i32, std::string, std::string>, LaneWrites> lane_groups;
    for (std::size_t wi = 0; wi < varwrites.size(); ++wi) {
        VarWriteRow& w = varwrites[wi];
        if (w.src.k == SK::Derived) {
            const auto& cs = an.contributors(w.src.s1);
            if (std::any_of(cs.begin(), cs.end(), [](const std::string& c) { return c.find("inline:") != std::string::npos; }))
                w.src = Src{SK::Unknown};
        }
        if (!is_inline(w.src)) continue;
        const std::string tag = in.str(w.src.s1);
        const std::size_t c1 = tag.find(':', 7);
        std::string port = tag.substr(c1 + 1);
        const std::size_t plus = port.find('+');
        const std::optional<i64> lane_at =
            plus == std::string::npos ? std::nullopt : std::optional<i64>{std::stoll(port.substr(plus + 1))};
        if (lane_at) port.erase(plus);
        const std::pair<std::string, std::string> want{tag.substr(7, c1 - 7), port};
        const std::string prefix = "expression_" + w.proc.substr(std::min<std::size_t>(13, w.proc.size())) + "_";
        std::vector<std::string> hits;
        for (const auto& [p, outs] : returns)
            if (p.starts_with(prefix) && outs == std::set<Out>{Out{want}}) hits.push_back(p);
        w.src = hits.size() == 1 ? Src{SK::Expr, in.id(hits[0])} : Src{SK::Unknown};
        if (lane_at && w.src.k == SK::Expr) {
            LaneWrites& g = lane_groups[{w.proc, w.var, want.first, want.second}];
            g.all.push_back(wi);
            g.whole = g.whole && w.at == *lane_at && g.by_lane.emplace(*lane_at, wi).second;
        }
    }
    std::vector<bool> dropped(varwrites.size(), false);
    for (const auto& [key, g] : lane_groups) {
        const auto& [proc, var, cls, member] = key;
        const std::map<i64, i64> lanes = member_lanes(an.tpi(), cls, member);
        i64 vec_size = 0;
        for (const auto& [off, sz] : lanes) vec_size = std::max(vec_size, off + sz);
        const std::string& var_name = in.str(var);
        const auto& vars = an.data_variables();
        const auto ev = std::find_if(vars.begin(), vars.end(), [&](const auto& e) { return e.name == var_name; });
        bool whole = g.whole && ev != vars.end() && ev->size == vec_size && g.by_lane.size() == lanes.size();
        for (const auto& [off, wi] : g.by_lane) whole = whole && lanes.contains(off);
        // g.all is in store order: the first lane store stands for the copy
        for (const std::size_t wi : g.all) {
            if (!whole) varwrites[wi].src = Src{SK::Unknown};
            else if (wi != g.all.front()) dropped[wi] = true;
        }
        if (whole) varwrites[g.all.front()].at = 0;
    }
    std::size_t kept = 0;
    for (std::size_t wi = 0; wi < varwrites.size(); ++wi)
        if (!dropped[wi]) {
            if (kept != wi) varwrites[kept] = std::move(varwrites[wi]);
            ++kept;
        }
    varwrites.resize(kept);
    for (PortEdge& e : portedges)
        if (is_inline(e.src)) e.src = Src{SK::Unknown};

    for (const PortEdge& e : portedges) out.wired_port_edges.push_back({e.proc, e.dst_node, e.dst_port, an.canon(e.src)});
    for (const VarWriteRow& w : varwrites) {
        // a table copy states its width; a store into a later lane of a vector states where it lands
        std::string place = an.canon(w.src);
        if (w.src.k == SK::Rdata) place += ":" + std::to_string(w.src.n);
        if ((w.src.k == SK::Rdata || w.src.k == SK::Const) && w.at != 0) place += ":" + std::to_string(w.at);
        out.variable_writes.push_back({w.proc, in.str(w.var), place, w.addr});
    }
    return out;
}

std::vector<std::string> data_edge_rows(const DataEdgeLift& lift) {
    std::vector<std::string> rows;
    const auto join = [](std::initializer_list<std::string> cells) {
        std::string s;
        for (const std::string& c : cells) s += (s.empty() ? "" : "\t") + c;
        return s;
    };
    for (const DataEdgeRow& e : lift.data_edges) {
        if (e.derived) {
            std::string set = "{";
            for (const std::string& c : e.contributors) set += (set.size() > 1 ? "," : "") + c;
            rows.push_back(join({"D", e.proc, set + "}", e.dst_node, e.dst_class, text(e.dst_port), std::to_string(e.addr)}));
        } else {
            rows.push_back(join({"E", e.proc, e.src_node, e.src_class, text(e.src_port), e.dst_node, e.dst_class,
                                 text(e.dst_port), std::to_string(e.addr)}));
        }
    }
    for (const VariableEdgeRow& v : lift.variable_edges)
        rows.push_back(join({"V", v.proc, v.var, v.dst_node, v.dst_class, text(v.dst_port), std::to_string(v.addr)}) +
                       (v.component.empty() ? "" : "\t" + v.component));
    for (const ConstantRow& c : lift.constants)
        rows.push_back(join({"C", c.proc, c.is_rdata ? "rdata" : "const", std::to_string(c.bits), c.dst_node,
                             c.dst_class, text(c.dst_port), std::to_string(c.addr)}));
    for (const RootEdgeRow& r : lift.root_edges)
        rows.push_back(join({"R", r.proc, r.expr, r.dst_node, r.dst_class, text(r.dst_port), std::to_string(r.addr)}));
    for (const WiredPortRow& w : lift.wired_port_edges) rows.push_back(join({"W", w.proc, w.dst_node, w.dst_port, w.source}));
    for (const VariableWriteRow& w : lift.variable_writes)
        rows.push_back(join({"X", w.proc, w.var, w.source, std::to_string(w.addr)}));
    for (const DataBodyRow& b : lift.bodies) {
        if (!b.error.empty()) {
            rows.push_back(join({"B", b.proc, "err:" + b.error}));
            continue;
        }
        std::string locals, pins;
        for (const LiftedLocal& l : b.locals)
            locals += (locals.empty() ? "" : ";") + l.name + "@" + std::to_string(l.frame_offset) + ":" + l.type_class +
                      ":" + std::to_string(l.size);
        for (const auto& [base, cls] : b.pins) pins += (pins.empty() ? "" : ";") + std::to_string(base) + "=" + cls;
        rows.push_back(join({"B", b.proc, std::to_string(b.instructions), std::to_string(b.blocks), std::to_string(b.joins),
                             locals,
                             std::to_string(b.mem_named) + "/" + std::to_string(b.mem_scratch) + "/" +
                                 std::to_string(b.mem_unresolved),
                             pins}));
    }
    std::sort(rows.begin(), rows.end());
    return rows;
}

LiftFacts lift_constants(const ScriptModule& m) { return lift_constants(m, lift_data_edges(m)); }

LiftFacts lift_constants(const ScriptModule& m, const DataEdgeLift& lift) {
    LiftFacts facts;
    facts.asset = m.asset();
    for (const ConstantRow& c : lift.constants) {
        LiftedConstant lc;
        lc.dst_node = c.dst_node;
        lc.dst_port = c.dst_port.value_or(std::string{});
        lc.is_rdata = c.is_rdata;
        lc.bits = c.bits;
        lc.store_rva = c.addr;
        facts.constants.push_back(std::move(lc));
    }
    locate_const_sites(m.dll(), facts);
    return facts;
}

}  // namespace echo::script
