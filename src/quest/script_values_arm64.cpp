#include <echo/quest/script_values_arm64.hpp>

#include <echo/scripting/data_edges.hpp>
#include <echo/scripting/quest_script.hpp>
#include <echo/scripting/script_module.hpp>
#include <echo/scripting/script_points.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <optional>
#include <utility>

namespace echo::quest {
namespace {

Diagnostic refuse(std::string_view subject, std::string why) {
    return {Severity::Blocking, "QUEST.SCRIPT.VALUE", std::move(why), std::string(subject), std::nullopt};
}

template <class T>
std::optional<T> read(std::span<const u8> b, u64 at) {
    if (at > b.size() || b.size() - at < sizeof(T)) return std::nullopt;
    T v;
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}

i64 sign_extend(u32 v, u32 bits) { return static_cast<i64>(static_cast<u64>(v) << (64 - bits)) >> (64 - bits); }

struct Function { u64 begin{}, end{}; };

// The one function compiled for a step. Addresses and file offsets are the same in the code segment (code_segment).
std::optional<Function> step_function(std::span<const u8> elf, u64 node) {
    char id[24];
    const std::size_t digits = static_cast<std::size_t>(std::snprintf(id, sizeof id, "%llx", static_cast<unsigned long long>(node)));
    const std::string name = "_ZL" + std::to_string(std::string_view("execute_node_").size() + digits) + "execute_node_" + id + "R16EXECUTION_THREAD";
    const auto table = read<u64>(elf, 0x28);
    const auto count = read<u16>(elf, 0x3c);
    if (!table || !count) return std::nullopt;
    std::optional<Function> found;
    for (u64 i = 0; i < *count; ++i) {
        constexpr u32 kSymbols = 2;
        const u64 section = *table + i * 64;
        if (read<u32>(elf, section + 4) != kSymbols) continue;
        const auto offset = read<u64>(elf, section + 24), size = read<u64>(elf, section + 32);
        const auto link = read<u32>(elf, section + 40);
        const auto names = link ? read<u64>(elf, *table + u64{*link} * 64 + 24) : std::nullopt;
        if (!offset || !size || !names) return std::nullopt;
        for (u64 at = *offset; at + 24 <= *offset + *size; at += 24) {
            const auto name_at = read<u32>(elf, at);
            const auto value = read<u64>(elf, at + 8), length = read<u64>(elf, at + 16);
            if (!name_at || !value || !length) return std::nullopt;
            const u64 text = *names + *name_at;
            if (text > elf.size() || elf.size() - text <= name.size() || std::memcmp(elf.data() + text, name.c_str(), name.size() + 1) != 0) continue;
            if (found || *length % 4 != 0 || *value % 4 != 0 || *value > elf.size() || *length > elf.size() - *value) return std::nullopt;
            found = Function{*value, *value + *length};
        }
    }
    return found;
}

// The loaded, executable part of the module, and how far it can grow into the unused bytes after it.
struct CodeSegment { u64 size_field{}, end{}, limit{}; };

std::optional<CodeSegment> code_segment(std::span<const u8> elf) {
    constexpr u32 kLoad = 1, kExecutable = 1;
    constexpr u64 kPage = 4096;
    const auto table = read<u64>(elf, 0x20);
    const auto count = read<u16>(elf, 0x38);
    if (!table || !count) return std::nullopt;
    std::optional<CodeSegment> code;
    u64                        limit = elf.size();
    for (const bool find_code : {true, false})
        for (u64 i = 0; i < *count; ++i) {
            const u64  at = *table + i * 56;
            const auto type = read<u32>(elf, at), flags = read<u32>(elf, at + 4);
            const auto offset = read<u64>(elf, at + 8), address = read<u64>(elf, at + 16), in_file = read<u64>(elf, at + 32), in_memory = read<u64>(elf, at + 40);
            if (!in_memory) return std::nullopt;
            if (*type != kLoad) continue;
            if (find_code) {
                if ((*flags & kExecutable) == 0) continue;
                if (code || *offset != 0 || *address != 0 || *in_file != *in_memory || *in_file > elf.size()) return std::nullopt;
                code = CodeSegment{at + 32, *in_file, 0};
            } else if (code && at + 32 != code->size_field) {
                limit = std::min({limit, *offset, *address / kPage * kPage});
            }
        }
    if (code) code->limit = limit;
    return code;
}

struct Value {
    enum class Kind : u8 { Unknown, Constant, Frame } kind{};   // Frame: an address, counted from the stack pointer at entry
    u64 bits{};
    i64 frame() const { return static_cast<i64>(bits); }
};
Value constant(u64 v) { return {Value::Kind::Constant, v}; }
Value frame(i64 v) { return {Value::Kind::Frame, static_cast<u64>(v)}; }

struct NumberStore {
    i64  to{};         // the frame address
    u32  bits{};
    u64  insn{};       // the instruction of the function that stores it, or jumps to the code that does
    u32  word{};
    bool alone{};      // stores this number and nothing else
};
bool same_place(const NumberStore& a, const NumberStore& b) { return a.to == b.to && a.insn == b.insn; }

struct Walk {
    std::vector<NumberStore> stores;
    std::vector<u64>         path;      // the function's own instructions, in the order they run
    bool                     whole{};   // false: an instruction this reader does not follow
};

// Follows a function's constants from its entry to its first branch. The shipped modules are unoptimised: constants are
// made at the top, kept in stack slots below every local object, and loaded where they are used. Calls can only write
// objects whose address was taken. Code at or after `added` is what move_points_arm64 wrote; jumps to it are followed.
Walk walk_entry(std::span<const u8> elf, const Function& f, u64 added) {
    struct Slot { Value value; u32 bytes{}; };
    std::array<Value, 32> x{}, s{};   // x[31] is the stack pointer; s holds the low 32 bits of each vector register
    std::map<i64, Slot>   slots;
    i64                   lowest_object = 0;
    Walk                  out;
    x[31] = frame(0);

    const auto forget_from = [&](i64 low) { slots.erase(slots.lower_bound(low), slots.end()); };
    const auto operand = [&](u32 r) { return r == 31 ? constant(0) : x[r]; };
    const auto set_x = [&](u32 r, Value v) { if (r != 31) x[r] = v; };
    const auto take_address = [&](u32 r, Value v) {
        x[r] = v;
        if (r != 31 && v.kind == Value::Kind::Frame) lowest_object = std::min(lowest_object, v.frame());
    };
    u64 jumped_from = 0;
    const auto store = [&](Value base, i64 offset, u32 bytes, Value v, u64 at, u32 word) {
        if (base.kind != Value::Kind::Frame) return forget_from(lowest_object);
        const i64 to = base.frame() + offset;
        for (auto it = slots.lower_bound(to - 15); it != slots.end() && it->first < to + bytes;)
            it = it->first + it->second.bytes > to ? slots.erase(it) : std::next(it);
        slots.emplace(to, Slot{v, bytes});
        if (v.kind != Value::Kind::Constant || (bytes != 4 && bytes != 8)) return;
        const u64 insn = at >= added ? jumped_from : at;
        for (u32 half = 0; half < bytes / 4; ++half)
            out.stores.push_back({to + 4 * half, static_cast<u32>(v.bits >> (32 * half)), insn, word, bytes == 4});
    };
    const auto load = [&](Value base, i64 offset, u32 bytes) -> Value {
        if (base.kind != Value::Kind::Frame) return {};
        const auto slot = slots.find(base.frame() + offset);
        return slot != slots.end() && slot->second.bytes == bytes ? slot->second.value : Value{};
    };

    for (u64 at = f.begin; at >= added || at < f.end; at += 4) {
        const std::optional<u32> word = read<u32>(elf, at);
        if (!word) return out;
        const u32 w = *word, rd = w & 31, rn = (w >> 5) & 31, rm = (w >> 16) & 31;
        if (at < added) out.path.push_back(at);

        if ((w & 0x1c000000) == 0x14000000) {   // branches and system instructions
            if ((w & 0xfc000000) == 0x94000000 || (w & 0xfffffc1f) == 0xd63f0000) {   // bl, blr
                for (u32 r = 0; r <= 18; ++r) x[r] = {};
                x[30] = {};
                for (u32 r = 0; r < 32; ++r)
                    if (r < 8 || r > 15) s[r] = {};
                forget_from(lowest_object);
                continue;
            }
            const u64 target = at + static_cast<u64>(sign_extend(w & 0x03ffffff, 26) * 4);
            if ((w & 0xfc000000) == 0x14000000 && (at >= added || target >= added)) {
                if (at < added) jumped_from = at;
                at = target - 4;
                continue;
            }
            if ((w & 0xffc00000) == 0xd5000000) {
                set_x(rd, {});
                continue;
            }
            out.whole = true;
            return out;
        }

        if ((w & 0x0a000000) == 0x08000000) {   // loads and stores
            const bool vector = (w & 0x04000000) != 0;
            const auto put = [&](u32 r, Value v) { vector ? void(s[r] = v) : set_x(r, v); };
            const auto source = [&](u32 r) { return vector ? s[r] : operand(r); };
            if ((w & 0x3b000000) == 0x39000000 || (w & 0x3b200c00) == 0x38000000 || (w & 0x3b200c00) == 0x38200800) {
                const u32  size = w >> 30, opc = (w >> 22) & 3;
                const u32  scale = vector && (opc & 2) != 0 ? 4 : size, bytes = 1u << scale;
                const bool stores = vector ? (opc & 1) == 0 : opc == 0;
                const bool scaled = (w & 0x01000000) != 0, by_register = !scaled && (w & 0x00200000) != 0;
                const i64  offset = scaled ? i64{(w >> 10) & 0xfff} << scale : sign_extend((w >> 12) & 0x1ff, 9);
                const Value base = by_register ? Value{} : x[rn];
                if (stores) {
                    const Value v = source(rd);
                    store(base, offset, bytes, vector && bytes != 4 ? Value{} : v, at, w);
                } else {
                    const Value v = load(base, offset, bytes);
                    const bool  exact = vector ? bytes == 4 : opc == 1 && bytes >= 4;
                    put(rd, exact ? v : Value{});
                }
                continue;
            }
            if ((w & 0x3b800000) == 0x29000000) {   // a pair at a plain offset
                const u32 opc = w >> 30, bytes = vector ? 4u << opc : (opc & 2) != 0 ? 8 : 4, second = (w >> 10) & 31;
                const i64 offset = sign_extend((w >> 15) & 0x7f, 7) * bytes;
                for (const auto& [r, to] : {std::pair{rd, offset}, std::pair{second, offset + bytes}}) {
                    if ((w & 0x00400000) == 0) store(x[rn], to, bytes, vector && bytes != 4 ? Value{} : source(r), at, w);
                    else put(r, {});
                }
                continue;
            }
            if ((w & 0x3b000000) == 0x18000000) {   // from an address beside the code
                const u64  from = at + static_cast<u64>(sign_extend((w >> 5) & 0x7ffff, 19) * 4);
                const auto literal = read<u32>(elf, from);
                put(rd, vector && (w >> 30) == 0 && literal ? constant(*literal) : Value{});
                continue;
            }
            return out;
        }

        if ((w & 0x0e000000) == 0x0e000000) {   // floating point
            if ((w & 0xfffffc00) == 0x1e270000) {   // fmov s, w
                const Value v = operand(rn);
                s[rd] = v.kind == Value::Kind::Constant ? constant(v.bits & 0xffffffffu) : Value{};
            } else if ((w & 0xfffffc00) == 0x1e204000) {   // fmov s, s
                s[rd] = s[rn];
            } else if ((w & 0xffe01fe0) == 0x1e201000) {   // fmov s, #imm
                const u32 imm = (w >> 13) & 0xff;
                s[rd] = constant((imm & 0x80) << 24 | ((imm & 0x40) != 0 ? 0x3e000000u : 0x40000000u) | (imm & 0x3f) << 19);
            } else {
                s[rd] = {};
                set_x(rd, {});
            }
            continue;
        }

        const bool wide = (w >> 31) != 0;
        if ((w & 0x1f800000) == 0x12800000) {   // movn, movz, movk
            const u32 form = (w >> 29) & 3, shift = 16 * ((w >> 21) & 3);
            const u64 imm = u64{(w >> 5) & 0xffff} << shift;
            u64       v = form == 0 ? ~imm : imm;
            if (form == 3) {
                if (operand(rd).kind != Value::Kind::Constant) {
                    set_x(rd, {});
                    continue;
                }
                v = (x[rd].bits & ~(u64{0xffff} << shift)) | imm;
            }
            set_x(rd, constant(wide ? v : v & 0xffffffffu));
        } else if ((w & 0x7fe0ffe0) == 0x2a0003e0) {   // mov
            const Value v = operand(rm);
            set_x(rd, wide || v.kind != Value::Kind::Constant ? v : constant(v.bits & 0xffffffffu));
        } else if ((w & 0x3f800000) == 0x11000000) {   // add and sub with a number
            const i64   imm = i64{(w >> 10) & 0xfff} << ((w & 0x00400000) != 0 ? 12 : 0);
            const Value from = x[rn];
            if (!wide || from.kind == Value::Kind::Unknown) {
                if (rd == 31) return out;
                x[rd] = {};
            } else {
                take_address(rd, {from.kind, from.bits + static_cast<u64>((w & 0x40000000) != 0 ? -imm : imm)});
            }
        } else if ((w & 0xffe0fc00) == 0x8b000000) {   // add with a register
            const Value a = operand(rn), b = operand(rm);
            const bool  known = a.kind != Value::Kind::Unknown && b.kind != Value::Kind::Unknown && (a.kind == Value::Kind::Constant || b.kind == Value::Kind::Constant);
            if (rd != 31) take_address(rd, known ? Value{a.kind == Value::Kind::Constant ? b.kind : a.kind, a.bits + b.bits} : Value{});
        } else {
            if (rd == 31 && (w & 0x3fe00000) == 0x0b200000) return out;   // the stack pointer moved by a register
            set_x(rd, {});
        }
    }
    return out;
}

// The function's code outside its entry holds nothing that could store another copy of a point, and never comes back to it.
bool entry_stands_alone(std::span<const u8> elf, const Function& f, const Walk& entry) {
    const u64 end = entry.path.back();
    for (u64 at = f.begin; at < f.end; at += 4) {
        const u32 w = *read<u32>(elf, at);
        i64       jump = 0;
        if ((w & 0xfc000000) == 0x14000000) jump = sign_extend(w & 0x03ffffff, 26);
        else if ((w & 0xff000000) == 0x54000000 || (w & 0x7e000000) == 0x34000000) jump = sign_extend((w >> 5) & 0x7ffff, 19);
        else if ((w & 0x7e000000) == 0x36000000) jump = sign_extend((w >> 5) & 0x3fff, 14);
        if (jump != 0 && at + static_cast<u64>(jump * 4) <= end && at + static_cast<u64>(jump * 4) >= f.begin) return false;
        const bool stores_number = (w & 0xffc00000) == 0xbd000000 || (w & 0xffc00000) == 0xbc000000 || (w & 0xffc00000) == 0x2d000000;
        if (at > end && stores_number) return false;
    }
    return true;
}

// A register calls may change and no instruction of the function names.
std::optional<u32> free_number_register(std::span<const u8> elf, const Function& f) {
    u32 named = 0;
    for (u64 at = f.begin; at < f.end; at += 4) {
        const u32  w = *read<u32>(elf, at);
        const bool vector = (w & 0x0e000000) == 0x0e000000 || (w & 0x0e000000) == 0x0c000000;
        if (vector) named |= 1u << (w & 31) | 1u << ((w >> 5) & 31) | 1u << ((w >> 10) & 31) | 1u << ((w >> 16) & 31);
    }
    for (u32 r = 16; r < 32; ++r)
        if ((named >> r & 1) == 0) return r;
    return std::nullopt;
}

struct LanePatch { NumberStore store; u32 bits{}, reg{}; };

Result<std::vector<LanePatch>> plan(std::span<const u8> elf, std::span<const PointChange> points, std::string_view subject) {
    std::vector<LanePatch> out;
    for (const PointChange& p : points) {
        const std::optional<Function> f = step_function(elf, p.node);
        if (!f || f->begin == f->end) return std::vector{refuse(subject, "the Quest script has no such step")};
        const Walk walk = walk_entry(elf, *f, elf.size());
        const std::optional<u32> reg = free_number_register(elf, *f);
        if (!walk.whole || !reg || !entry_stands_alone(elf, *f, walk))
            return std::vector{refuse(subject, "the editor can't follow how the Quest script sets this value")};
        std::vector<std::array<NumberStore, 3>> places;
        for (const NumberStore& a : walk.stores)
            for (const NumberStore& b : walk.stores)
                for (const NumberStore& c : walk.stores)
                    if (b.to == a.to + 4 && c.to == a.to + 8 && a.bits == p.from[0] && b.bits == p.from[1] && c.bits == p.from[2]) places.push_back({a, b, c});
        if (places.empty()) return std::vector{refuse(subject, "the Quest script does not hold this value the way the PC one does")};
        if (places.size() != 1) return std::vector{refuse(subject, "the Quest script holds the same value in more than one place")};
        for (std::size_t lane = 0; lane < 3; ++lane) {
            if (p.from[lane] == p.to[lane]) continue;
            const NumberStore& at = places.front()[lane];
            if (!at.alone) return std::vector{refuse(subject, "the Quest script sets this value together with another one")};
            if (std::ranges::any_of(out, [&](const LanePatch& other) { return other.store.insn == at.insn; }))
                return std::vector{refuse(subject, "the Quest script holds the same value in more than one place")};
            out.push_back({at, p.to[lane], *reg});
        }
    }
    return out;
}

constexpr u64 kLaneCode = 16;   // load the number, store it, jump back, the number
u64 added_code_begin(const CodeSegment& code) { return (code.end + 15) / 16 * 16; }
u32 jump(u64 from, u64 to) { return 0x14000000u | (static_cast<u32>(static_cast<i64>(to - from) / 4) & 0x03ffffff); }

}  // namespace

Result<std::vector<u8>> move_points_arm64(std::vector<u8> elf, std::span<const PointChange> points, std::string_view subject) {
    const Result<std::vector<LanePatch>> planned = plan(elf, points, subject);
    if (!planned.has_value()) return std::vector<Diagnostic>(planned.diagnostics().begin(), planned.diagnostics().end());
    const std::vector<LanePatch>&    lanes = planned.value();
    const std::optional<CodeSegment> code = code_segment(elf);
    const u64 begin = code ? added_code_begin(*code) : 0, end = begin + lanes.size() * kLaneCode;
    if (!code || end > code->limit || std::any_of(elf.begin() + code->end, elf.begin() + end, [](u8 b) { return b != 0; }))
        return std::vector{refuse(subject, "the Quest script has no room for a changed value")};

    std::vector<u8> out = elf;
    const auto      write = [&](u64 at, u32 word) { std::memcpy(out.data() + at, &word, sizeof word); };
    u64             at = begin;
    for (const LanePatch& lane : lanes) {
        constexpr u32 kLoadThreeAhead = 0x1c000000u | 3u << 5, kNumberRegister = 0x04000000;
        write(at, kLoadThreeAhead | lane.reg);
        write(at + 4, (lane.store.word & ~31u) | kNumberRegister | lane.reg);
        write(at + 8, jump(at + 8, lane.store.insn + 4));
        write(at + 12, lane.bits);
        write(lane.store.insn, jump(lane.store.insn, at));
        at += kLaneCode;
    }
    if (!lanes.empty())
        for (const u64 field : {code->size_field, code->size_field + 8}) std::memcpy(out.data() + field, &end, sizeof end);
    if (Status ok = check_moved_points_arm64(elf, out, points, subject); !ok.ok())
        return std::vector<Diagnostic>(ok.diagnostics().begin(), ok.diagnostics().end());
    return out;
}

Status check_moved_points_arm64(std::span<const u8> before, std::span<const u8> after, std::span<const PointChange> points, std::string_view subject) {
    const auto wrong = [&](std::string why) { return Status(std::vector{refuse(subject, std::move(why))}); };
    const Result<std::vector<LanePatch>> planned = plan(before, points, subject);
    if (!planned.has_value()) return Status(std::vector<Diagnostic>(planned.diagnostics().begin(), planned.diagnostics().end()));
    const std::optional<CodeSegment> code = code_segment(before);
    if (!code || before.size() != after.size()) return wrong("the changed Quest script has another size");
    const u64 added = added_code_begin(*code), added_end = added + planned.value().size() * kLaneCode;

    for (const PointChange& p : points) {
        const Function f = *step_function(before, p.node);
        const Walk     was = walk_entry(before, f, before.size()), now = walk_entry(after, f, added);
        if (!now.whole || was.path != now.path || !std::ranges::equal(was.stores, now.stores, same_place))
            return wrong("the changed Quest script runs its step another way");
        for (std::size_t i = 0; i < was.stores.size(); ++i) {
            const auto lane = std::ranges::find_if(planned.value(), [&](const LanePatch& l) { return l.store.insn == was.stores[i].insn; });
            if (now.stores[i].bits != (lane == planned.value().end() ? was.stores[i].bits : lane->bits)) return wrong("the changed Quest script holds a wrong value");
        }
    }
    for (u64 at = 0; at < before.size(); ++at) {
        if (before[at] == after[at] || (at >= added && at < added_end) || (at >= code->size_field && at < code->size_field + 16)) continue;
        if (std::ranges::none_of(planned.value(), [&](const LanePatch& l) { return at >= l.store.insn && at < l.store.insn + 4; }))
            return wrong("the changed Quest script differs outside the value");
    }
    return {};
}

Result<std::vector<PointChange>> point_changes(std::span<const u8> pc_container, std::span<const model::ScriptConstEdit> edits, std::string_view subject) {
    const Result<script::ScriptModule> module = script::ScriptModule::open({pc_container.begin(), pc_container.end()}, std::string(subject));
    if (!module.has_value()) return std::vector<Diagnostic>(module.diagnostics().begin(), module.diagnostics().end());
    const std::vector<script::ScriptPoint> points = script::script_points(script::lift_constants(module.value()), module.value().dll());
    std::vector<PointChange>               out;
    std::vector<const script::ScriptPoint*> changed;   // parallel to `out`
    for (const model::ScriptConstEdit& e : edits) {
        const std::size_t lane = e.port.ends_with(".x") ? 0 : e.port.ends_with(".y") ? 1 : e.port.ends_with(".z") ? 2 : 3;
        const auto        point = std::ranges::find_if(points, [&](const script::ScriptPoint& p) {
            return lane < 3 && p.node == e.node && std::string_view(e.port).substr(0, e.port.size() - 2) == p.port;
        });
        const auto step = script::parse_local_name(e.node);
        if (point == points.end() || !step) return std::vector{refuse(subject, "only a script's places can be changed in the Quest script")};
        auto at = std::ranges::find(changed, &*point);
        if (at == changed.end()) {
            out.push_back({step->node.raw, point->bits, point->bits});
            changed.push_back(&*point);
            at = std::prev(changed.end());
        }
        out[static_cast<std::size_t>(at - changed.begin())].to[lane] = static_cast<u32>(e.new_bits);
    }
    return out;
}

Result<std::vector<u8>> edited_quest_module(std::span<const u8> pc_container, std::span<const u8> quest_container,
                                            std::span<const model::ScriptConstEdit> edits, std::string_view subject) {
    const Result<script::ScriptModuleId> pc_id = script::pc_script_module_id(pc_container, subject);
    Result<script::QuestScriptResource>  quest = script::unwrap_quest_script(quest_container, subject);
    if (!pc_id.has_value() || !quest.has_value()) return std::vector{refuse(subject, "the game's own script could not be read")};
    if (pc_id.value() != quest.value().id) return std::vector{refuse(subject, "the Quest game has another version of this script")};
    const Result<std::vector<PointChange>> points = point_changes(pc_container, edits, subject);
    if (!points.has_value()) return std::vector<Diagnostic>(points.diagnostics().begin(), points.diagnostics().end());
    return move_points_arm64(std::move(quest.value().elf), points.value(), subject);
}

}  // namespace echo::quest
