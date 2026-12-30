// flow_facts.py's two tables read from machine code: event_handler's listeners (`listeners`) and
// script_function_call's functions (`functions`). Each function is walked once, front to back, with the
// registers it holds tracked as values (the graph, its data, the event, the called name, constants);
// register states meet at forward branch targets, and a backward branch is refused. The tables are then
// read from what the walk saw: the compares with their branches, the calls with their arguments, and the
// increments and stores. A shape outside the known ones becomes residue, never a guessed row.

#include <echo/scripting/data_edges.hpp>
#include <echo/scripting/flow_facts.hpp>
#include <echo/scripting/lift_switches.hpp>

#include "codegen_internal.hpp"
#include "flow_kinds/recognizer.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <ostream>
#include <unordered_map>

namespace echo::script {
namespace {

using namespace flow;

// EXECUTION_GRAPH_EVENT, event_handler's second argument
constexpr i64 kEventName = 0x00, kEventActor = 0x08, kEventActorNode = 0x18, kEventActorName = 0x20, kEventComponent = 0x28;
constexpr i64 kActorVarNodeId = 0x10;         // actor_var_t::nodeid
constexpr i64 kThreadEventSentinel = 0x70;    // EXECUTION_THREAD::event_sentinel
constexpr i64 kGraphLoadedSave = 0x61;        // EXECUTION_GRAPH::loadedsave

enum class Src : u8 { Unknown, Const, Graph, Data, Event, EventField, DataField, FnName, Image, Thread, Stack, LoadedSave };

// What a register holds. Const: `add` is the value. Data, Event: a pointer `add` bytes in. EventField,
// DataField: the value loaded from `field`, plus `add`. FnName: the entry's name argument plus `add`
// (script_function_call's function, init_checkpoint's checkpoint). Image: the module address `add` (an
// RVA). Thread: the thread start_thread returned. Stack: a value read from the frame. LoadedSave: the
// graph's loadedsave byte.
struct Val {
    Src src = Src::Unknown;
    i64 field = 0;
    u64 add = 0;
    u8  width = 0;   // EventField, DataField: zero-extended from this many bits (0: loaded whole)
    bool operator==(const Val&) const = default;
};

using State = std::array<Val, 16>;

constexpr int kRax = 0, kRcx = 1, kRdx = 2, kR8 = 8;

struct Obs {
    enum class Kind : u8 { Cmp, Call, Inc, Store, Image } kind{};
    std::size_t at = 0;                               // index into Walk::code
    Val a, b;                                         // Cmp: the operands; Store: b is the stored value; Image: b
    ZydisMnemonic jcc = ZYDIS_MNEMONIC_INVALID;       // Cmp: the branch reading its flags, if next
    u32 target = 0;                                   // Cmp: that branch's target, as a code offset
    bool latch = false;                               // Cmp: that branch jumps backward, closing a loop
    std::span<const std::string_view> callee;         // Call
    Val rcx, rdx, r8;                                 // Call: the argument registers
    i64 disp = 0;                                     // Inc: the DataField; Store: the thread member
};

bool has_name(std::span<const std::string_view> names, std::string_view want) {
    return std::find(names.begin(), names.end(), want) != names.end();
}

class Walk {
public:
    Walk(const ModuleIndex& index, std::string_view fn, const State& entry) : index_(index) {
        const ScriptModule& m = index.module;
        const std::optional<u32> rva = m.symbol_rva(fn);
        const Result<std::span<const u8>> body = m.function_body(fn);
        if (!rva || !body.has_value()) {
            why = std::string(fn) + " has no body";
            return;
        }
        rva_ = *rva;
        std::span<const u8> bytes = body.value();
        // .pdata bounds only the first unwind region: a shrink-wrapped body continues in chained
        // regions after it, which the PDB's procedure length covers
        if (const auto len = m.proc_lengths().find(std::string(fn)); len != m.proc_lengths().end() && len->second > bytes.size()) {
            const std::optional<std::span<const u8>> whole = m.bytes_at_rva(rva_);
            if (whole && whole->size() >= len->second) bytes = whole->first(len->second);
        }
        size_ = static_cast<u32>(bytes.size());
        code = decode(bytes);
        if (code.empty() || code.back().offset + code.back().insn.length != size_) {
            why = std::string(fn) + " does not decode to its end";
            return;
        }
        run(entry);
    }

    bool ok() const { return why.empty(); }
    u32 rva_of(std::size_t i) const { return rva_ + code[i].offset; }
    u32 entry_rva() const { return rva_; }
    std::optional<std::size_t> index_of(u32 offset) const {
        const auto it = std::lower_bound(code.begin(), code.end(), offset, [](const Decoded& d, u32 o) { return d.offset < o; });
        if (it == code.end() || it->offset != offset) return std::nullopt;
        return static_cast<std::size_t>(it - code.begin());
    }

    std::vector<Decoded>    code;
    std::vector<Obs>        obs;
    std::vector<int>        cmp_obs;   // per instruction: its Cmp observation, or -1
    std::string             why;       // empty when the walk read the whole function
    std::vector<Val>        returns;   // rax at each ret

    struct FrameStore {
        std::size_t at = 0;
        i64         disp = 0;   // from rsp
        u16         size = 0;
        Val         value;
    };
    std::vector<FrameStore> frame_stores;   // every value stored in the frame

private:
    const ModuleIndex&             index_;
    u32                            rva_ = 0;
    u32                            size_ = 0;
    std::vector<u32>               backward_targets_;
    std::unordered_map<u32, State> arrived_, pinned_;
    bool                           restart_ = false;
    int                            flags_from_ = -1;   // the Cmp observation the flags still hold

public:
    std::optional<u32> target_of(std::size_t i) const {
        const Decoded& d = code[i];
        if (!is_imm(d.ops[0])) return std::nullopt;
        ZyanU64 abs = 0;
        if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&d.insn, &d.ops[0], rva_of(i), &abs))) return std::nullopt;
        return static_cast<u32>(abs);
    }

private:
    std::span<const std::string_view> callee(std::size_t i) const {
        const Decoded& d = code[i];
        const ZydisDecodedOperand& op = d.ops[0];
        if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            ZyanU64 slot = 0;
            if (op.mem.base != ZYDIS_REGISTER_RIP || !ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&d.insn, &op, rva_of(i), &slot))) return {};
            return index_.slot_names(static_cast<u32>(slot));
        }
        const std::optional<u32> t = target_of(i);
        return t ? index_.symbols_at(*t) : std::span<const std::string_view>{};
    }

    // Of r8 to r11, those a function of this module that calls nothing never writes: MSVC keeps a value in one
    // across a call of a function it compiled alongside.
    u32 left_alone(std::span<const std::string_view> names) const {
        constexpr u32 kScratch = 1u << 8 | 1u << 9 | 1u << 10 | 1u << 11;
        if (names.empty() || lift_kind_off("listener_call_registers")) return 0;
        const Result<std::span<const u8>> body = index_.module.function_body(names.front());
        if (!body.has_value()) return 0;
        const std::vector<Decoded> callee = decode(body.value());
        if (callee.empty() || callee.back().offset + callee.back().insn.length != body.value().size()) return 0;
        u32 kept = kScratch;
        for (const Decoded& d : callee) {
            if (d.insn.mnemonic == ZYDIS_MNEMONIC_CALL) return 0;
            const bool jumps = d.insn.mnemonic == ZYDIS_MNEMONIC_JMP || d.insn.meta.category == ZYDIS_CATEGORY_COND_BR;
            const i64 to = is_imm(d.ops[0]) ? static_cast<i64>(d.offset) + d.insn.length + d.ops[0].imm.value.s : -1;
            if (jumps && (to < 0 || to >= static_cast<i64>(body.value().size()))) return 0;
            for (u8 k = 0; k < d.insn.operand_count; ++k) {
                const int r = is_reg(d.ops[k]) && (d.ops[k].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0 ? gpr_index(d.ops[k].reg.value) : -1;
                if (r >= 0) kept &= ~(1u << r);
            }
        }
        return kept;
    }

    static Val reg_value(const State& s, const ZydisDecodedOperand& op) {
        const int r = gpr_index(op.reg.value);
        if (r < 0) return {};
        Val v = s[r];
        if (op.size >= 64) return v;
        if ((v.src == Src::EventField || v.src == Src::DataField) && v.width != 0 && op.size >= v.width) return v;
        if (v.src == Src::Const) return {Src::Const, 0, masked(v.add, op.size)};
        return {};
    }

    // [base + index + disp] as a pointer value: one of base and index may be a constant
    Val address(const State& s, std::size_t i, const ZydisDecodedOperand& op) const {
        if (op.mem.base == ZYDIS_REGISTER_RIP) {
            ZyanU64 abs = 0;
            if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&code[i].insn, &op, rva_of(i), &abs))) return {};
            return {Src::Image, 0, abs};
        }
        const int b = op.mem.base == ZYDIS_REGISTER_NONE ? -1 : gpr_index(op.mem.base);
        const int x = op.mem.index == ZYDIS_REGISTER_NONE ? -1 : gpr_index(op.mem.index);
        if ((op.mem.base != ZYDIS_REGISTER_NONE && b < 0) || (op.mem.index != ZYDIS_REGISTER_NONE && x < 0) || b < 0) return {};
        Val v = s[b];
        if (x >= 0) {
            const Val ix = s[x];
            if (op.mem.scale > 1 && ix.src != Src::Const) return {};
            if (ix.src == Src::Const) {
                v.add += ix.add * (op.mem.scale ? op.mem.scale : 1);
            } else if (v.src == Src::Const && op.mem.scale <= 1) {
                const u64 c = v.add;
                v = ix;
                v.add += c;
            } else {
                return {};
            }
        }
        if (v.src == Src::Unknown) return {};
        v.add += static_cast<u64>(op.mem.disp.value);
        return v;
    }

    Val load(const State& s, std::size_t i, const ZydisDecodedOperand& op) const {
        if (op.mem.base == ZYDIS_REGISTER_RSP) return {Src::Stack, 0, 0};
        if (op.mem.base == ZYDIS_REGISTER_RIP) return {};
        const Val p = address(s, i, op);
        switch (p.src) {
        case Src::Graph:
            if (static_cast<i64>(p.add) == kGraphLoadedSave && op.size == 8) return {Src::LoadedSave, 0, 0};
            return static_cast<i64>(p.add) == kGraphDataDisp && op.size == 64 ? Val{Src::Data, 0, 0} : Val{};
        case Src::Thread: return p.add == 0 && op.size == 64 ? Val{Src::Graph, 0, 0} : Val{};   // EXECUTION_THREAD::graph
        case Src::Event: return {Src::EventField, static_cast<i64>(p.add), 0};
        case Src::Data: return {Src::DataField, static_cast<i64>(p.add), 0};
        default: return {};
        }
    }

    Val operand(const State& s, std::size_t i, const ZydisDecodedOperand& op) const {
        if (is_reg(op)) return reg_value(s, op);
        if (is_imm(op)) return {Src::Const, 0, masked(op.imm.value.u, op.size)};
        if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) return load(s, i, op);
        return {};
    }

    static State meet(const State& a, const State& b) {
        State out;
        for (std::size_t r = 0; r < out.size(); ++r) out[r] = a[r] == b[r] ? a[r] : Val{};
        return out;
    }

    bool branch_to(std::unordered_map<u32, State>& pending, std::size_t i, const State& s) {
        const std::optional<u32> t = target_of(i);
        if (!t) {
            why = "indirect branch at rva " + std::to_string(rva_of(i));
            return false;
        }
        if (*t < rva_ || *t >= rva_ + size_) return true;   // a tail call leaves the function
        const u32 off = *t - rva_;
        if (off <= code[i].offset) {
            // the target was walked already: its state must not be stronger than this edge allows
            const auto arrived = arrived_.find(off);
            if (arrived == arrived_.end()) {
                why = "backward branch into an instruction at rva " + std::to_string(rva_of(i));
                return false;
            }
            const State weaker = meet(arrived->second, s);
            if (weaker != arrived->second) {
                pinned_[off] = weaker;
                restart_ = true;
            }
            return true;
        }
        const auto [it, fresh] = pending.try_emplace(off, s);
        if (!fresh) it->second = meet(it->second, s);
        return true;
    }

    // A backward branch whose state is weaker than the one its target was walked with pins the
    // weaker state there and walks again; the register lattice is shallow, so few walks settle it.
    void run(const State& entry) {
        for (std::size_t k = 0; k + 1 < code.size(); ++k) {
            if (code[k].insn.meta.branch_type == ZYDIS_BRANCH_TYPE_NONE || code[k].insn.mnemonic == ZYDIS_MNEMONIC_CALL) continue;
            const std::optional<u32> t = target_of(k);
            if (t && *t >= rva_ && *t - rva_ <= code[k].offset) backward_targets_.push_back(*t - rva_);
        }
        std::sort(backward_targets_.begin(), backward_targets_.end());
        for (int walk = 0; walk < 8; ++walk) {
            restart_ = false;
            walk_once(entry);
            if (!restart_ || !why.empty()) return;
        }
        why = "backward branches do not settle";
    }

    void walk_once(const State& entry) {
        std::unordered_map<u32, State> pending;
        obs.clear();
        frame_stores.clear();
        arrived_.clear();
        cmp_obs.assign(code.size(), -1);
        returns.clear();
        flags_from_ = -1;
        State s = entry;
        bool live = true;
        for (std::size_t i = 0; i < code.size(); ++i) {
            const Decoded& d = code[i];
            if (const auto p = pending.find(d.offset); p != pending.end()) {
                s = live ? meet(s, p->second) : p->second;
                live = true;
                pending.erase(p);
                flags_from_ = -1;
            } else if (!live) {
                s = State{};
            }
            if (std::binary_search(backward_targets_.begin(), backward_targets_.end(), d.offset)) {
                if (const auto pin = pinned_.find(d.offset); pin != pinned_.end()) s = meet(s, pin->second);
                arrived_[d.offset] = s;
            }
            const ZydisMnemonic mn = d.insn.mnemonic;
            // the compare's flags survive the moves MSVC schedules between it and its branch
            const bool keeps_flags = mn == ZYDIS_MNEMONIC_MOV || mn == ZYDIS_MNEMONIC_LEA || mn == ZYDIS_MNEMONIC_MOVZX ||
                                     mn == ZYDIS_MNEMONIC_MOVSX || mn == ZYDIS_MNEMONIC_MOVSXD || mn == ZYDIS_MNEMONIC_NOP ||
                                     d.insn.meta.category == ZYDIS_CATEGORY_COND_BR;
            if (!keeps_flags) flags_from_ = -1;
            const ZydisDecodedOperand& dst = d.ops[0];
            const ZydisDecodedOperand& src = d.ops[1];
            const int di = is_reg(dst) ? gpr_index(dst.reg.value) : -1;

            if (mn == ZYDIS_MNEMONIC_CALL) {
                Obs o{Obs::Kind::Call, i};
                o.callee = callee(i);
                o.rcx = s[kRcx];
                o.rdx = s[kRdx];
                o.r8 = s[kR8];
                obs.push_back(o);
                const u32 kept = left_alone(o.callee);
                for (int r : {0, 1, 2, 8, 9, 10, 11}) {
                    if ((kept >> r & 1) == 0) s[r] = {};
                }
                if (has_name(o.callee, "start_thread")) s[kRax] = {Src::Thread, 0, 0};
                continue;
            }
            if (mn == ZYDIS_MNEMONIC_JMP) {
                const std::optional<u32> t = target_of(i);
                if (t && (*t < rva_ || *t >= rva_ + size_)) {   // a tail call
                    Obs o{Obs::Kind::Call, i};
                    o.callee = callee(i);
                    o.rcx = s[kRcx];
                    o.rdx = s[kRdx];
                    o.r8 = s[kR8];
                    obs.push_back(o);
                } else if (!branch_to(pending, i, s)) {
                    return;
                }
                live = false;
                continue;
            }
            if (d.insn.meta.category == ZYDIS_CATEGORY_COND_BR) {
                if (!branch_to(pending, i, s)) return;
                if (flags_from_ >= 0) {
                    obs[static_cast<std::size_t>(flags_from_)].jcc = mn;
                    obs[static_cast<std::size_t>(flags_from_)].target = *target_of(i) - rva_;
                    obs[static_cast<std::size_t>(flags_from_)].latch = *target_of(i) <= rva_of(i);
                    flags_from_ = -1;
                }
                continue;
            }

            if (mn == ZYDIS_MNEMONIC_RET) {
                returns.push_back(s[kRax]);
                live = false;
                continue;
            }
            if (d.insn.meta.branch_type != ZYDIS_BRANCH_TYPE_NONE) {
                why = "unmodelled branch at rva " + std::to_string(rva_of(i));
                return;
            }

            if (mn == ZYDIS_MNEMONIC_CMP) {
                flags_from_ = static_cast<int>(obs.size());
                cmp_obs[i] = static_cast<int>(obs.size());
                Obs o{Obs::Kind::Cmp, i};
                o.a = operand(s, i, dst);
                o.b = operand(s, i, src);
                obs.push_back(o);
                continue;
            }
            const bool add_one = mn == ZYDIS_MNEMONIC_ADD && is_imm(src) && src.imm.value.u == 1;
            if ((mn == ZYDIS_MNEMONIC_INC || add_one) && dst.type == ZYDIS_OPERAND_TYPE_MEMORY) {
                const Val p = dst.mem.base == ZYDIS_REGISTER_RSP ? Val{} : address(s, i, dst);
                if (p.src == Src::Data) {
                    Obs o{Obs::Kind::Inc, i};
                    o.disp = static_cast<i64>(p.add);
                    obs.push_back(o);
                }
                continue;
            }
            if (mn == ZYDIS_MNEMONIC_MOV && dst.type == ZYDIS_OPERAND_TYPE_MEMORY) {
                if (dst.mem.base == ZYDIS_REGISTER_RSP && dst.mem.index == ZYDIS_REGISTER_NONE) {
                    frame_stores.push_back({i, static_cast<i64>(dst.mem.disp.value), dst.size, operand(s, i, src)});
                }
                const int b = gpr_index(dst.mem.base);
                if (b >= 0 && dst.mem.index == ZYDIS_REGISTER_NONE && s[b].src == Src::Thread && s[b].add == 0) {
                    Obs o{Obs::Kind::Store, i};
                    o.disp = dst.mem.disp.value;
                    o.b = operand(s, i, src);
                    obs.push_back(o);
                }
                continue;
            }
            if (di >= 0) {
                if (mn == ZYDIS_MNEMONIC_MOV) {
                    s[di] = dst.size < 32 ? Val{} : operand(s, i, src);
                    continue;
                }
                // a narrow event or variable field widened into a register, as the inlined actor_var_t::operator== reads them
                if (mn == ZYDIS_MNEMONIC_MOVZX && src.type == ZYDIS_OPERAND_TYPE_MEMORY && !lift_kind_off("listener_inlined_actor_eq")) {
                    Val v = load(s, i, src);
                    v.width = static_cast<u8>(src.size);
                    s[di] = v.src == Src::EventField || v.src == Src::DataField ? v : Val{};
                    continue;
                }
                if (mn == ZYDIS_MNEMONIC_XOR && is_reg(src) && src.reg.value == dst.reg.value) {
                    s[di] = {Src::Const, 0, 0};
                    continue;
                }
                if (mn == ZYDIS_MNEMONIC_LEA && dst.size == 64) {
                    s[di] = address(s, i, src);
                    if (s[di].src == Src::Image) {
                        Obs o{Obs::Kind::Image, i};
                        o.b = s[di];
                        obs.push_back(o);
                    }
                    continue;
                }
                // A known register plus a constant: a constant built from another one
                if (mn == ZYDIS_MNEMONIC_LEA && dst.size == 32 && !lift_kind_off("tables_lea_constant")) {
                    const Val v = address(s, i, src);
                    s[di] = v.src == Src::Const ? Val{Src::Const, 0, masked(v.add, 32)} : Val{};
                    continue;
                }
                if ((mn == ZYDIS_MNEMONIC_ADD || mn == ZYDIS_MNEMONIC_SUB) && is_imm(src) && dst.size == 64 && s[di].src != Src::Unknown) {
                    const u64 k = src.imm.value.u;
                    s[di].add = mn == ZYDIS_MNEMONIC_ADD ? s[di].add + k : s[di].add - k;
                    continue;
                }
                if (mn == ZYDIS_MNEMONIC_ADD && is_reg(src) && dst.size == 64 && src.size == 64 && gpr_index(src.reg.value) >= 0) {
                    const Val other = s[gpr_index(src.reg.value)];
                    if (s[di].src == Src::Const && other.src != Src::Unknown) {
                        const u64 k = s[di].add;
                        s[di] = other;
                        s[di].add += k;
                        continue;
                    }
                    if (other.src == Src::Const && s[di].src != Src::Unknown) {
                        s[di].add += other.add;
                        continue;
                    }
                }
            }
            for (u8 k = 0; k < d.insn.operand_count; ++k) {
                const ZydisDecodedOperand& op = d.ops[k];
                if (!is_reg(op) || !(op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) continue;
                if (const int w = gpr_index(op.reg.value); w >= 0) s[w] = {};
            }
        }
        if (!pending.empty()) why = "a branch lands inside an instruction";
    }

};

std::string val_text(const Val& v) {
    static constexpr const char* kSrcNames[] = {"unknown", "const ", "graph", "data", "event", "event.",
                                                "data.", "fn", "image", "thread", "stack", "loadedsave"};
    std::string s = kSrcNames[static_cast<u8>(v.src)];
    if (v.src == Src::EventField || v.src == Src::DataField) s += std::to_string(v.field);
    if (v.src == Src::Const) s += std::to_string(v.add);
    else if (v.src != Src::Unknown && v.add != 0) s += "+" + std::to_string(v.add);
    return s;
}

// One side a value from `src`, the other a constant.
bool against_const(const Obs& o, Src src, Val& value, u64& constant) {
    if (o.kind != Obs::Kind::Cmp) return false;
    if (o.a.src == src && o.b.src == Src::Const) {
        value = o.a;
        constant = o.b.add;
        return true;
    }
    if (o.b.src == src && o.a.src == Src::Const) {
        value = o.b;
        constant = o.a.add;
        return true;
    }
    return false;
}

bool calls(const Obs& o, std::string_view name) { return o.kind == Obs::Kind::Call && has_name(o.callee, name); }

std::string callee_text(const Obs& o) { return o.callee.empty() ? std::string("an unnamed target") : std::string(o.callee.front()); }

std::optional<u64> parse_hex(std::string_view digits) {
    u64 v = 0;
    const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), v, 16);
    if (digits.empty() || ec != std::errc{} || end != digits.data() + digits.size()) return std::nullopt;
    return v;
}

std::optional<std::string> member_at(const ModuleIndex& index, i64 disp) {
    const std::optional<PlacedVariable> p = index.data_variable_at(disp);
    if (!p || p->within != 0) return std::nullopt;
    return p->var->name;
}

class ListenerReader {
public:
    ListenerReader(const ModuleIndex& index, FlowFacts& out) : index_(index), out_(out) {}

    void read() {
        if (!index_.module.symbol_rva("event_handler")) return;
        State entry;
        entry[kRcx] = {Src::Graph, 0, 0};
        entry[kRdx] = {Src::Event, 0, 0};
        const Walk w(index_, "event_handler", entry);
        if (!w.ok()) {
            out_.table_residue.push_back("LISTENER_SHAPE: event_handler " + w.why);
            return;
        }
        std::optional<NameTest> name;
        std::optional<CounterTest> test;
        std::optional<Region> open;
        const std::vector<bool> resumes = resume_blocks(w);
        std::size_t block = 0;
        for (const Obs& o : w.obs) {
            Val v;
            u64 c = 0;
            if (against_const(o, Src::EventField, v, c) && v.field == kEventName) {
                finish(open, w);
                name = NameTest{c - v.add, o.target, o.jcc == ZYDIS_MNEMONIC_JNZ};
                ++block;
                continue;
            }
            if (resumes[block]) continue;
            if (against_const(o, Src::DataField, v, c) && v.add == 0 && o.a.src == Src::DataField &&
                (o.jcc == ZYDIS_MNEMONIC_JNL || o.jcc == ZYDIS_MNEMONIC_JNLE)) {
                finish(open, w);
                test = CounterTest{v.field, o.jcc == ZYDIS_MNEMONIC_JNL ? c : c + 1, o.target};
                tested_.push_back(v.field);
                continue;
            }
            if (calls(o, "start_thread")) {
                finish(open, w);
                open = Region{};
                open->start = o.at;
                if (o.rdx.src == Src::Const) open->node = o.rdx.add;
                // rdx still the incoming event: start_thread was specialised and stores the id itself
                // (or anything else: a specialised start_thread does not read rdx)
                else if (o.rdx == Val{Src::Event, 0, 0} || !lift_kind_off("listener_specialised_start")) open->node = specialised();
                open->name = name;
                open->test = test;
                continue;
            }
            if (open) {
                note(*open, o);
            } else if (o.kind != Obs::Kind::Store && o.kind != Obs::Kind::Image) {
                out_.table_residue.push_back("LISTENER_SHAPE: start (event_handler " + describe(o, w) + " outside a listener)");
            }
        }
        finish(open, w);
        std::sort(tested_.begin(), tested_.end());
        tested_.erase(std::unique(tested_.begin(), tested_.end()), tested_.end());
        std::sort(consumed_.begin(), consumed_.end());
        std::vector<std::string> orphans;
        for (const i64 disp : tested_) {
            if (std::binary_search(consumed_.begin(), consumed_.end(), disp)) continue;
            orphans.push_back("LISTENER_SHAPE: counter " + member_at(index_, disp).value_or("at data offset " + std::to_string(disp)) + " has no thread start");
        }
        std::sort(orphans.begin(), orphans.end());
        out_.table_residue.insert(out_.table_residue.end(), orphans.begin(), orphans.end());
    }

private:
    struct NameTest {
        u64  event = 0;
        u32  skip = 0;        // the branch target when the name differs
        bool skips = false;   // the test branches away on a different name
    };
    struct CounterTest {
        i64 disp = 0;
        u64 limit = 0;
        u32 skip = 0;
    };
    // What one started thread meets before the next listener's tests.
    struct Region {
        std::size_t                start = 0;   // the start_thread call's instruction
        std::optional<u64>         node;
        std::optional<NameTest>    name;
        std::optional<CounterTest> test;
        std::optional<i64>         eq_var, name_var, component_var, inc, sentinel;
        std::optional<u64>         node_const, name_const, component, gate;
        int                        expressions = 0;
        bool                       function_call = false, freed = false, eq_call = false;
        std::string                unknown;
        // a gate accessor MSVC inlined: its expression's callback, call, output read and compared key
        int                                inlined_calls = 0;
        bool                               inlined_on_thread = false;
        std::optional<u64>                 last_image, callback, key;
        std::span<const std::string_view>  inlined_fn, inlined_output;
        std::size_t                        inlined_at = 0, output_at = 0, key_at = 0;
        // `event->component == output`: a component filter fed by that inlined expression
        std::optional<std::size_t>         component_output_at;
        bool                               component_expr = false;
        // actor_var_t::operator== MSVC inlined: its all-ones tests and its field compares (bit k: kActorEqFields[k])
        u8                                 eq_event_ones = 0, eq_fields = 0;
        bool                               eq_fields_mixed = false;
        std::optional<i64>                 eq_fields_var;
        std::vector<i64>                   eq_data_ones;
        // a gate accessor MSVC inlined as its flag variable's test: the byte at data+field against 0, then a branch;
        // or as a symbol variable's test against a constant, the 8 bytes at data+field against r with r that constant
        struct FlagGate {
            i64           field = 0;
            u64           constant = 0;
            ZydisMnemonic jcc = ZYDIS_MNEMONIC_INVALID;
            u32           target = 0;
            std::size_t   at = 0;
        };
        std::optional<FlagGate>            flag_gate;
        std::vector<FlagGate>              more_flag_gates;   // "none of these flags": one test each, all to one target
        // `event->actor == output` of that inlined expression: the output's all-ones tests, and the compared fields
        int                                eq_output_ones = 0;
        u8                                 eq_output_fields = 0;
        bool                               actor_expr = false;
        std::optional<std::size_t>         free_at;   // the first free_thread call
    };

    const ModuleIndex&  index_;
    FlowFacts&          out_;
    std::vector<i64>    tested_, consumed_;
    std::optional<std::optional<u64>> specialised_;

    std::optional<u64> specialised() {
        if (!specialised_) specialised_ = specialised_entry(index_.module);
        return *specialised_;
    }

    // Per event-name block (0: before the first name test): true when it starts no thread and its
    // only effect is incrementing `event_<node>` counters, which resumes threads waiting on the event.
    // Such a block, whatever actor test guards it, holds nothing for the listener table; its increments
    // are the wait-for-event nodes' resumes (FlowFacts::resumes).
    std::vector<bool> resume_blocks(const Walk& w) {
        std::vector<bool> out{false};
        bool starts = false, increments = false, other = false, guarded = false, unmodelled_test = false;
        std::optional<u64> event;
        std::vector<std::string> counters;
        Region filter;   // the guard's pieces, read as a listener's actor filter
        const auto close = [&] {
            out.back() = !starts && increments && !other;
            if (!out.back() || !event) return;
            std::string actor_var;
            std::optional<u64> actor_const;
            if (guarded && !unmodelled_test && !lift_kind_off("wait_event_actor_filter")) resume_actor_filter(filter, actor_var, actor_const);
            const bool filtered = !actor_var.empty() || actor_const;
            for (std::string& c : counters) out_.resumes.push_back({*event, std::move(c), guarded && !filtered, actor_var, actor_const});
        };
        for (const Obs& o : w.obs) {
            Val v;
            u64 c = 0;
            if (against_const(o, Src::EventField, v, c) && v.field == kEventName) {
                close();
                out.push_back(false);
                starts = increments = other = guarded = unmodelled_test = false;
                event = c - v.add;
                counters.clear();
                filter = Region{};
                continue;
            }
            switch (o.kind) {
            case Obs::Kind::Call:
                starts = starts || calls(o, "start_thread");
                other = other || !calls_actor_eq(o.callee);
                guarded = true;
                if (!calls_actor_eq(o.callee)) break;
                if (o.rcx.src == Src::Event && o.rcx.add == static_cast<u64>(kEventActor) && o.rdx.src == Src::Data) {
                    filter.eq_call = true;
                    once(filter.eq_var, static_cast<i64>(o.rdx.add), filter.unknown, "actor comparison");
                } else {
                    unmodelled_test = true;
                }
                break;
            case Obs::Kind::Inc:
                if (std::optional<std::string> m = member_at(index_, o.disp); m && m->starts_with("event_")) {
                    increments = true;
                    if (std::find(counters.begin(), counters.end(), *m) == counters.end()) counters.push_back(std::move(*m));
                } else {
                    other = true;
                }
                break;
            case Obs::Kind::Store: other = true; break;
            case Obs::Kind::Cmp: {
                other = other || (against_const(o, Src::DataField, v, c) && (o.jcc == ZYDIS_MNEMONIC_JNL || o.jcc == ZYDIS_MNEMONIC_JNLE));
                const bool tests = o.a.src == Src::EventField || o.a.src == Src::DataField || o.b.src == Src::EventField ||
                                   o.b.src == Src::DataField;
                guarded = guarded || tests;
                if (tests && !note_actor_test(filter, o)) unmodelled_test = true;
                break;
            }
            case Obs::Kind::Image: break;
            }
        }
        close();
        return out;
    }

    static std::string describe(const Obs& o, const Walk& w) {
        const char* what = o.kind == Obs::Kind::Cmp ? "compare" : o.kind == Obs::Kind::Call ? "call" : "increment";
        return std::string(what) + (o.kind == Obs::Kind::Call ? " to " + callee_text(o) : std::string()) + " at rva " + std::to_string(w.rva_of(o.at));
    }

    template <class T>
    static void once(std::optional<T>& slot, T value, std::string& unknown, const char* what) {
        if (slot && unknown.empty()) unknown = std::string("a second ") + what;
        slot = value;
    }

    // What actor_var_t::operator== compares: gamespace, idx, poolidx, genidx, nodeid.
    static constexpr i64 kActorEqFields[] = {0x0, 0x8, 0xa, 0xc, kActorVarNodeId};

    static bool all_ones(u64 c) { return c == 0xff || c == 0xffff || c == 0xffffffff || c == ~u64{0}; }

    // One compare of `event->actor == data var` inlined: `a.gamespace == -1 || b.gamespace == -1` picks the nodeid
    // compare, otherwise every field is compared. finish() decides whether the pieces make the whole operator.
    static bool note_inlined_actor_eq(Region& r, const Obs& o) {
        Val v;
        u64 c = 0;
        if (against_const(o, Src::EventField, v, c)) {
            if (!all_ones(c) || v.add != 0 || (v.field != kEventActor && v.field != kEventActor + 8)) return false;
            r.eq_event_ones |= v.field == kEventActor ? 1 : 2;
            return true;
        }
        if (against_const(o, Src::DataField, v, c)) {
            if (!all_ones(c) || v.add != 0) return false;
            r.eq_data_ones.push_back(v.field);
            return true;
        }
        const bool event_first = o.a.src == Src::EventField;
        const Val& ev = event_first ? o.a : o.b;
        const Val& data = event_first ? o.b : o.a;
        if (ev.src != Src::EventField || data.src != Src::DataField || ev.add != 0 || data.add != 0) return false;
        for (std::size_t k = 0; k < std::size(kActorEqFields); ++k) {
            if (ev.field != kEventActor + kActorEqFields[k]) continue;
            const i64 var = data.field - kActorEqFields[k];
            if (r.eq_fields_var && *r.eq_fields_var != var) r.eq_fields_mixed = true;
            r.eq_fields_var = var;
            r.eq_fields |= static_cast<u8>(1u << k);
            return true;
        }
        return false;
    }

    // The inlined operator== stands for the call only whole: every field against one variable, and the
    // all-ones tests on gamespace's words of the event's actor and of that variable.
    static void finish_inlined_actor_eq(Region& r) {
        if (r.eq_fields == 0 && r.eq_event_ones == 0 && r.eq_data_ones.empty()) return;
        const i64 var = r.eq_fields_var.value_or(0);
        const bool data_ones = !r.eq_data_ones.empty() && std::ranges::all_of(r.eq_data_ones, [&](i64 f) { return f == var || f == var + 8; });
        if (r.eq_fields == (1u << std::size(kActorEqFields)) - 1 && !r.eq_fields_mixed && r.eq_event_ones != 0 && data_ones) {
            r.eq_call = true;
            once(r.eq_var, var, r.unknown, "actor comparison");
        } else if (r.unknown.empty()) {
            r.unknown = "an inlined actor comparison of another shape";
        }
    }

    // One compare of `event->actor == output` inlined, the output of the region's inlined expression on the frame.
    static bool note_actor_output_eq(Region& r, const Obs& o) {
        if (r.inlined_output.empty() || r.eq_event_ones == 0) return false;
        const auto on_frame = [](const Val& v) { return v.src == Src::Stack || v.src == Src::Unknown; };
        if (on_frame(o.a) && o.b.src == Src::Const && all_ones(o.b.add)) {
            ++r.eq_output_ones;
            return true;
        }
        const bool event_first = o.a.src == Src::EventField;
        const Val& ev = event_first ? o.a : o.b;
        if (ev.src != Src::EventField || ev.add != 0 || !on_frame(event_first ? o.b : o.a)) return false;
        for (std::size_t k = 0; k < std::size(kActorEqFields); ++k) {
            if (ev.field != kEventActor + kActorEqFields[k]) continue;
            r.eq_output_fields |= static_cast<u8>(1u << k);
            return true;
        }
        return false;
    }

    // One compare of a listener's actor filter: the event's actor id or name against a constant, its name
    // against a variable's nodeid, or a piece of an inlined `event->actor == variable`.
    static bool note_actor_test(Region& r, const Obs& o) {
        Val v;
        u64 c = 0;
        if (against_const(o, Src::EventField, v, c) && v.add == 0 && v.field == kEventActorNode) {
            once(r.node_const, c, r.unknown, "actor id test");
            return true;
        }
        if (against_const(o, Src::EventField, v, c) && v.add == 0 && v.field == kEventActorName) {
            once(r.name_const, c, r.unknown, "actor name test");
            return true;
        }
        const bool event_first = o.a.src == Src::EventField;
        const Val& ev = event_first ? o.a : o.b;
        const Val& data = event_first ? o.b : o.a;
        if (ev.src == Src::EventField && ev.field == kEventActorName && ev.add == 0 && data.src == Src::DataField && data.add == 0) {
            once(r.name_var, data.field - kActorVarNodeId, r.unknown, "actor name test");
            return true;
        }
        return note_inlined_actor_eq(r, o);
    }

    // The actor a resume's guard filters on, when the guard is exactly a listener's actor filter: on a
    // variable `actor == v || actorname == v.nodeid`, on a constant `actor.nodeid == k || actorname == k`.
    void resume_actor_filter(Region& r, std::string& actor_var, std::optional<u64>& actor_const) const {
        finish_inlined_actor_eq(r);
        if (!r.unknown.empty()) return;
        if (r.eq_var && r.eq_var == r.name_var && !r.node_const && !r.name_const) {
            if (const std::optional<std::string> var = member_at(index_, *r.eq_var)) actor_var = *var;
        } else if (r.node_const && r.node_const == r.name_const && !r.eq_var && !r.name_var) {
            actor_const = r.node_const;
        }
    }

    void note(Region& r, const Obs& o) {
        Val v;
        u64 c = 0;
        switch (o.kind) {
        case Obs::Kind::Image:
            if (r.inlined_calls == 0) r.last_image = o.b.add;
            return;
        case Obs::Kind::Store:
            if (o.disp != kThreadEventSentinel) return;
            if (o.b.src == Src::Data) once(r.sentinel, static_cast<i64>(o.b.add), r.unknown, "sentinel store");
            else if (r.unknown.empty()) r.unknown = "a sentinel store of another value";
            return;
        case Obs::Kind::Inc: once(r.inc, o.disp, r.unknown, "counter increment"); return;
        case Obs::Kind::Call: {
            if (calls(o, "free_thread")) {
                r.freed = true;
                if (!r.free_at) r.free_at = o.at;
                return;
            }
            for (const std::string_view n : o.callee) {
                if (n.find("actor_var_t") != std::string_view::npos && n.find("operator==") != std::string_view::npos) {
                    r.eq_call = true;
                    if (o.rcx.src == Src::Event && o.rcx.add == static_cast<u64>(kEventActor) && o.rdx.src == Src::Data) {
                        once(r.eq_var, static_cast<i64>(o.rdx.add), r.unknown, "actor comparison");
                    } else if (r.unknown.empty()) {
                        r.unknown = "an actor comparison on other operands";
                    }
                    return;
                }
                if (n.starts_with("expression_")) {
                    ++r.expressions;
                    constexpr std::string_view kGate = "_shouldexecute";
                    if (!r.gate && n.ends_with(kGate)) {
                        r.gate = parse_hex(n.substr(11, n.size() - 11 - kGate.size()));
                    }
                    return;
                }
                if (n.ends_with("::function__")) {
                    r.function_call = true;
                    if (++r.inlined_calls == 1) {
                        r.inlined_at = o.at;
                        r.inlined_fn = o.callee;
                        r.callback = r.last_image;
                        r.inlined_on_thread = o.rcx.src == Src::Thread && o.rcx.add == 0;
                    }
                    return;
                }
                if (r.inlined_calls == 1 && r.inlined_output.empty() && n.find("::output_") != std::string_view::npos &&
                    n.ends_with("_func")) {
                    r.inlined_output = o.callee;
                    r.output_at = o.at;
                    return;
                }
            }
            if (r.unknown.empty()) r.unknown = "a call to " + callee_text(o);
            return;
        }
        case Obs::Kind::Cmp: {
            if (against_const(o, Src::EventField, v, c) && v.add == 0) {
                if (v.field == kEventComponent) return once(r.component, c, r.unknown, "component test");
                if (v.field == kEventActorNode) return once(r.node_const, c, r.unknown, "actor id test");
                if (v.field == kEventActorName) return once(r.name_const, c, r.unknown, "actor name test");
            }
            const bool event_first = o.a.src == Src::EventField;
            const Val& ev = event_first ? o.a : o.b;
            const Val& data = event_first ? o.b : o.a;
            if (ev.src == Src::EventField && ev.field == kEventActorName && ev.add == 0 && data.src == Src::DataField && data.add == 0) {
                return once(r.name_var, data.field - kActorVarNodeId, r.unknown, "actor name test");
            }
            if (ev.src == Src::EventField && ev.field == kEventComponent && ev.add == 0 && data.src == Src::DataField && data.add == 0) {
                return once(r.component_var, data.field, r.unknown, "component test");
            }
            if (!r.inlined_output.empty() && !r.component_output_at && o.a.src == Src::EventField && o.a.field == kEventComponent &&
                o.a.add == 0 && o.b.src == Src::Stack && !lift_kind_off("listener_component_expression")) {
                r.component_output_at = o.at;
                return;
            }
            if (!lift_kind_off("listener_actor_expression") && note_actor_output_eq(r, o)) return;
            if (!lift_kind_off("listener_inlined_actor_eq") && note_inlined_actor_eq(r, o)) return;
            // an inlined CFixedStringT<64> built from a literal scans at most 63 bytes; the scan tests no event
            if (o.latch && o.jcc == ZYDIS_MNEMONIC_JB && o.b.src == Src::Const && o.b.add == 0x3f) return;
            if (!r.inlined_output.empty() && !r.key && o.a.src == Src::Stack && o.b.src == Src::Const) {
                r.key = o.b.add;
                r.key_at = o.at;
                return;
            }
            if (o.a.src == Src::DataField && o.a.add == 0 && o.a.width == 0 && o.b.src == Src::Const && o.b.field == 0 &&
                (o.b.add == 0 || !lift_kind_off("listener_symbol_gate")) && (o.jcc == ZYDIS_MNEMONIC_JZ || o.jcc == ZYDIS_MNEMONIC_JNZ) &&
                !lift_kind_off("listener_flag_gate")) {
                const Region::FlagGate gate{o.a.field, o.b.add, o.jcc, o.target, o.at};
                if (r.flag_gate && r.flag_gate->constant == 0 && gate.constant == 0 && r.flag_gate->jcc == ZYDIS_MNEMONIC_JNZ &&
                    gate.jcc == ZYDIS_MNEMONIC_JNZ && gate.target == r.flag_gate->target && !lift_kind_off("listener_flag_gates")) {
                    r.more_flag_gates.push_back(gate);
                    return;
                }
                return once(r.flag_gate, gate, r.unknown, "variable gate");
            }
            if (r.unknown.empty()) r.unknown = "an unmodelled compare of " + val_text(o.a) + " with " + val_text(o.b);
            return;
        }
        }
    }

    void consume(const Region& r) {
        if (r.test) consumed_.push_back(r.test->disp);
    }

    void refuse(const std::string& why) { out_.table_residue.push_back(why); }

    // flow_facts.py's listeners(): the decisions in its order, on what the region saw.
    // The compare's flag stored, tested and branched on, or for an accessor returned after its frame release and ret
    static bool tests_sete(std::span<const Decoded> code, std::size_t k) {
        if (k + 3 >= code.size() || code[k + 1].insn.mnemonic != ZYDIS_MNEMONIC_SETZ || !is_reg(code[k + 1].ops[0])) return false;
        const ZydisRegister flag = code[k + 1].ops[0].reg.value;
        const Decoded& test = code[k + 2];
        return test.insn.mnemonic == ZYDIS_MNEMONIC_TEST && is_reg(test.ops[0]) && is_reg(test.ops[1]) && test.ops[0].reg.value == flag &&
               test.ops[1].reg.value == flag && code[k + 3].insn.mnemonic == ZYDIS_MNEMONIC_JZ;
    }
    static bool returns_sete(std::span<const Decoded> code, std::size_t k, ZydisMnemonic set = ZYDIS_MNEMONIC_SETZ) {
        if (k + 1 >= code.size() || code[k + 1].insn.mnemonic != set || !is_reg(code[k + 1].ops[0]) ||
            code[k + 1].ops[0].reg.value != ZYDIS_REGISTER_AL) {
            return false;
        }
        return releases_then_returns(code, k + 2);
    }
    static bool releases_then_returns(std::span<const Decoded> code, std::size_t from) {
        for (std::size_t i = from; i < code.size(); ++i) {
            const Decoded& d = code[i];
            if (d.insn.mnemonic == ZYDIS_MNEMONIC_RET) return true;
            const bool releases = (d.insn.mnemonic == ZYDIS_MNEMONIC_ADD && is_reg(d.ops[0]) && d.ops[0].reg.value == ZYDIS_REGISTER_RSP) ||
                                  (d.insn.mnemonic == ZYDIS_MNEMONIC_POP && d.ops[0].reg.value != ZYDIS_REGISTER_RAX);
            if (!releases) return false;
        }
        return false;
    }

    // The frame slot whose address r8 hands the call at `call`, when that address was r8's last write.
    static std::optional<i64> r8_frame_slot(std::span<const Decoded> code, std::size_t call) {
        for (std::size_t i = call; i-- > 0;) {
            const Decoded& d = code[i];
            if (d.insn.meta.category == ZYDIS_CATEGORY_COND_BR || d.insn.meta.category == ZYDIS_CATEGORY_UNCOND_BR ||
                d.insn.meta.category == ZYDIS_CATEGORY_CALL) {
                return std::nullopt;
            }
            if (d.insn.operand_count_visible == 0 || !is_reg(d.ops[0]) || d.ops[0].reg.value != ZYDIS_REGISTER_R8) continue;
            if (d.insn.mnemonic != ZYDIS_MNEMONIC_LEA || d.ops[1].mem.base != ZYDIS_REGISTER_RSP || d.ops[1].mem.index != ZYDIS_REGISTER_NONE) {
                return std::nullopt;
            }
            return d.ops[1].mem.disp.value;
        }
        return std::nullopt;
    }
    static bool reads_frame_byte(const ZydisDecodedOperand& op, std::optional<i64> slot) {
        return slot && op.type == ZYDIS_OPERAND_TYPE_MEMORY && op.mem.base == ZYDIS_REGISTER_RSP && op.mem.index == ZYDIS_REGISTER_NONE &&
               op.size == 8 && op.mem.disp.value == *slot;
    }
    // The output byte tested against 0 (the 0 an immediate or a register the walk knows is zero): the region branches
    // on a bool output the inlined call wrote at `output_at`
    static bool tests_output_byte(std::span<const Decoded> code, std::size_t k, std::size_t output_at) {
        if (k + 1 >= code.size()) return false;
        const Decoded& cmp = code[k];
        return cmp.insn.mnemonic == ZYDIS_MNEMONIC_CMP && reads_frame_byte(cmp.ops[0], r8_frame_slot(code, output_at)) &&
               code[k + 1].insn.mnemonic == ZYDIS_MNEMONIC_JZ;
    }
    // The output byte loaded into eax, then the frame release and ret: an accessor returning that bool output
    static bool returns_output_byte(std::span<const Decoded> code, std::size_t output_at) {
        if (output_at + 1 >= code.size()) return false;
        const Decoded& ld = code[output_at + 1];
        return ld.insn.mnemonic == ZYDIS_MNEMONIC_MOVZX && is_reg(ld.ops[0]) && ld.ops[0].reg.value == ZYDIS_REGISTER_EAX &&
               reads_frame_byte(ld.ops[1], r8_frame_slot(code, output_at)) && releases_then_returns(code, output_at + 2);
    }

    // The constants an inlined expression call takes as inputs: the frame stores in [from, to) other than the
    // thread, at their offsets from the thread's slot, which starts the call's parameter block. Nullopt when
    // no slot holds the thread or another store is not a constant.
    using FrameInputs = std::vector<std::tuple<i64, u16, u64>>;
    static std::optional<FrameInputs> frame_inputs(const Walk& w, std::size_t from, std::size_t to) {
        const Val thread{Src::Thread, 0, 0};
        std::optional<i64> thread_slot;
        for (const Walk::FrameStore& f : w.frame_stores) {
            if (f.at >= from && f.at < to && f.value == thread) thread_slot = f.disp;
        }
        if (!thread_slot) return std::nullopt;
        FrameInputs out;
        for (const Walk::FrameStore& f : w.frame_stores) {
            if (f.at < from || f.at >= to || f.value == thread) continue;
            if (f.value.src != Src::Const) return std::nullopt;
            out.emplace_back(f.disp - *thread_slot, f.size, f.value.add);
        }
        std::ranges::sort(out);
        return out;
    }

    // The accessor is nothing but the region's inlined gate: the same callback, expression call on the thread
    // with the same constant inputs, output read and the same test of that output (compared to the key, or the
    // bool itself), and no read of script state.
    static bool same_gate(const Walk& acc, const Region& r, const FrameInputs& inputs, bool byte_gate) {
        if (acc.obs.size() != (byte_gate ? 3u : 4u) || !same_inlined_call(acc, r, inputs)) return false;
        const Obs& output = acc.obs[2];
        if (byte_gate) {
            if (!returns_output_byte(acc.code, output.at)) return false;
        } else {
            const Obs& cmp = acc.obs[3];
            if (cmp.kind != Obs::Kind::Cmp || cmp.a.src != Src::Stack || cmp.b != Val{Src::Const, 0, *r.key} || !returns_sete(acc.code, cmp.at)) {
                return false;
            }
        }
        return true;
    }

    // The accessor's first three observations are the region's inlined expression: the same callback, the
    // call on the thread with the same constant inputs, and the output read; and it reads no script state.
    static bool same_inlined_call(const Walk& acc, const Region& r, const FrameInputs& inputs) {
        if (acc.obs.size() < 3) return false;
        const Obs& image = acc.obs[0];
        const Obs& fn = acc.obs[1];
        const Obs& output = acc.obs[2];
        if (image.kind != Obs::Kind::Image || image.b.add != *r.callback || fn.kind != Obs::Kind::Call ||
            !std::ranges::equal(fn.callee, r.inlined_fn) || fn.rcx != Val{Src::Thread, 0, 0} || output.kind != Obs::Kind::Call ||
            !std::ranges::equal(output.callee, r.inlined_output)) {
            return false;
        }
        if (frame_inputs(acc, 0, fn.at) != inputs) return false;
        return std::ranges::none_of(acc.code, [](const Decoded& d) {
            if (d.insn.mnemonic == ZYDIS_MNEMONIC_LEA) return false;
            for (u8 k = 0; k < d.insn.operand_count_visible; ++k) {
                const ZydisDecodedOperand& op = d.ops[k];
                if (op.type == ZYDIS_OPERAND_TYPE_MEMORY && op.mem.base != ZYDIS_REGISTER_RSP && op.mem.base != ZYDIS_REGISTER_RIP) return true;
            }
            return false;
        });
    }

    // `mov reg, qword [output]` right after the output call: the whole 8-byte output the inlined call wrote
    static std::optional<ZydisRegister> loads_output_qword(std::span<const Decoded> code, std::size_t output_at) {
        const std::optional<i64> slot = r8_frame_slot(code, output_at);
        if (!slot || output_at + 1 >= code.size()) return std::nullopt;
        const Decoded& ld = code[output_at + 1];
        const ZydisDecodedOperand& src = ld.ops[1];
        if (ld.insn.mnemonic != ZYDIS_MNEMONIC_MOV || !is_reg(ld.ops[0]) || src.type != ZYDIS_OPERAND_TYPE_MEMORY ||
            src.mem.base != ZYDIS_REGISTER_RSP || src.mem.index != ZYDIS_REGISTER_NONE || src.size != 64 || src.mem.disp.value != *slot) {
            return std::nullopt;
        }
        return ld.ops[0].reg.value;
    }

    // The listener's own `component` accessor is the expression MSVC inlined ahead of the region's
    // [event+component] compared with the output: the same call on the started thread, its output returned whole.
    // An expression on another thread, or a compare with something other than that output, stays S4.
    bool component_expression(const Region& r, const Walk& w) const {
        if (r.inlined_calls != 1 || r.inlined_output.empty() || !r.callback || !r.inlined_on_thread || !r.node ||
            !r.component_output_at || *r.component_output_at != r.output_at + 2) {
            return false;
        }
        const std::optional<ZydisRegister> output = loads_output_qword(w.code, r.output_at);
        const Decoded& cmp = w.code[*r.component_output_at];
        if (!output || !is_reg(cmp.ops[1]) || cmp.ops[1].reg.value != *output) return false;
        const std::optional<FrameInputs> inputs = frame_inputs(w, r.start, r.inlined_at);
        if (!inputs) return false;
        constexpr std::string_view kPrefix = "expression_", kComponent = "_component";
        State entry;
        entry[kRcx] = {Src::Thread, 0, 0};
        for (const auto& [name, rva] : index_.module.symbols()) {
            const std::string_view n = name;
            if (!n.starts_with(kPrefix) || !n.ends_with(kComponent)) continue;
            if (parse_hex(n.substr(kPrefix.size(), n.size() - kPrefix.size() - kComponent.size())) != *r.node) continue;
            const Walk acc(index_, n, entry);
            if (!acc.ok() || acc.obs.size() != 3 || !same_inlined_call(acc, r, *inputs)) return false;
            const std::size_t at = acc.obs[2].at;
            const std::optional<ZydisRegister> returned = loads_output_qword(acc.code, at);
            return returned == ZYDIS_REGISTER_RAX && releases_then_returns(acc.code, at + 2);
        }
        return false;
    }

    // The listener's own `actor` accessor is the expression MSVC inlined ahead of the region's
    // `event->actor == output`, itself inlined: the same call on the started thread, its output returned whole.
    bool actor_expression(const Region& r, const Walk& w) const {
        constexpr u8 kAllFields = (1u << std::size(kActorEqFields)) - 1;
        if (r.inlined_calls != 1 || !r.callback || !r.inlined_on_thread || !r.node || r.eq_output_fields != kAllFields || r.eq_output_ones != 2 ||
            r.eq_event_ones != 3 || r.eq_fields != 0 || !r.eq_data_ones.empty()) {
            return false;
        }
        const std::optional<ActorInputs> inputs = actor_inputs(w, r.start, r.inlined_at);
        if (!inputs) return false;
        constexpr std::string_view kPrefix = "expression_", kActor = "_actor";
        State entry;
        entry[kRdx] = {Src::Thread, 0, 0};   // rcx holds the returned actor's address
        for (const auto& [name, rva] : index_.module.symbols()) {
            const std::string_view n = name;
            if (!n.starts_with(kPrefix) || !n.ends_with(kActor)) continue;
            if (parse_hex(n.substr(kPrefix.size(), n.size() - kPrefix.size() - kActor.size())) != *r.node) continue;
            const Walk acc(index_, n, entry);
            return acc.ok() && returns_actor_output(acc, r, *inputs);
        }
        return false;
    }

    // What the frame holds for an inlined actor expression: constants and variables, at their offsets from the thread's slot.
    using ActorInputs = std::vector<std::tuple<i64, u16, Val>>;
    static std::optional<ActorInputs> actor_inputs(const Walk& w, std::size_t from, std::size_t to) {
        std::optional<i64> thread_slot;
        for (const Walk::FrameStore& f : w.frame_stores) {
            if (f.at >= from && f.at < to && f.value == Val{Src::Thread, 0, 0}) thread_slot = f.disp;
        }
        if (!thread_slot) return std::nullopt;
        ActorInputs out;
        for (const Walk::FrameStore& f : w.frame_stores) {
            if (f.at < from || f.at >= to || f.disp == *thread_slot) continue;
            if (f.value.src != Src::Const && f.value.src != Src::DataField) return std::nullopt;
            out.emplace_back(f.disp - *thread_slot, f.size, f.value);
        }
        std::ranges::stable_sort(out, {}, [](const auto& input) { return std::get<0>(input); });
        return out;
    }

    // The accessor makes that one call and copies its 24-byte output out.
    static bool returns_actor_output(const Walk& acc, const Region& r, const ActorInputs& inputs) {
        std::optional<u64> callback;
        std::vector<const Obs*> called;
        for (const Obs& o : acc.obs) {
            if (o.kind == Obs::Kind::Image) {
                if (called.empty()) callback = o.b.add;
            } else if (o.kind == Obs::Kind::Call) {
                called.push_back(&o);
            } else if (o.kind != Obs::Kind::Cmp || !o.latch || o.jcc != ZYDIS_MNEMONIC_JB || o.b != Val{Src::Const, 0, 0x3f}) {
                return false;
            }
        }
        if (called.size() != 2 || callback != r.callback || !std::ranges::equal(called[0]->callee, r.inlined_fn) ||
            called[0]->rcx != Val{Src::Thread, 0, 0} || !std::ranges::equal(called[1]->callee, r.inlined_output) ||
            actor_inputs(acc, 0, called[0]->at) != inputs) {
            return false;
        }
        const std::optional<i64> slot = r8_frame_slot(acc.code, called[1]->at);
        std::size_t at = called[1]->at + 1;
        if (!slot || at + 7 > acc.code.size()) return false;
        for (i64 part = 0; part < 24; part += 8, at += 2) {
            const Decoded &load = acc.code[at], &store = acc.code[at + 1];
            const ZydisDecodedOperand &from = load.ops[1], &to = store.ops[0];
            if (load.insn.mnemonic != ZYDIS_MNEMONIC_MOV || !is_reg(load.ops[0]) || from.type != ZYDIS_OPERAND_TYPE_MEMORY || from.size != 64 ||
                from.mem.base != ZYDIS_REGISTER_RSP || from.mem.index != ZYDIS_REGISTER_NONE || from.mem.disp.value != *slot + part ||
                store.insn.mnemonic != ZYDIS_MNEMONIC_MOV || to.type != ZYDIS_OPERAND_TYPE_MEMORY || to.mem.base == ZYDIS_REGISTER_RSP ||
                to.mem.disp.value != part || !is_reg(store.ops[1]) || store.ops[1].reg.value != load.ops[0].reg.value) {
                return false;
            }
        }
        return acc.code[at].insn.mnemonic == ZYDIS_MNEMONIC_MOV && releases_then_returns(acc.code, at + 1);
    }

    // The node whose `shouldexecute` accessor MSVC inlined as the region's gate, when exactly one accessor in
    // the module is that gate (same_gate) and the region branches on its result as on the accessor's.
    std::optional<u64> inlined_gate(const Region& r, const Walk& w) const {
        if (r.inlined_calls != 1 || r.inlined_output.empty() || !r.key || !r.callback || !r.inlined_on_thread) return std::nullopt;
        const bool byte_gate = *r.key == 0 && tests_output_byte(w.code, r.key_at, r.output_at) && !lift_kind_off("listener_inlined_bool_gate");
        if (!byte_gate && !tests_sete(w.code, r.key_at)) return std::nullopt;
        const std::optional<FrameInputs> inputs = frame_inputs(w, r.start, r.inlined_at);
        if (!inputs) return std::nullopt;
        constexpr std::string_view kPrefix = "expression_", kGate = "_shouldexecute";
        State entry;
        entry[kRcx] = {Src::Thread, 0, 0};
        std::vector<u64> found;
        for (const auto& [name, rva] : index_.module.symbols()) {
            const std::string_view n = name;
            if (!n.starts_with(kPrefix) || !n.ends_with(kGate)) continue;
            const Walk acc(index_, n, entry);
            if (!acc.ok() || !same_gate(acc, r, *inputs, byte_gate)) continue;
            const std::optional<u64> id = parse_hex(n.substr(kPrefix.size(), n.size() - kPrefix.size() - kGate.size()));
            if (!id) return std::nullopt;
            found.push_back(*id);
        }
        if (found.size() == 1) return found.front();
        // byte-identical accessors: a delegate listener's gate is the On Event its counter `delegate_<node>_<event>` names
        const std::optional<u64> owner = delegate_owner(r);
        if (found.size() < 2 || !owner || std::ranges::count(found, *owner) != 1 || lift_kind_off("listener_gate_by_delegate_owner")) {
            return std::nullopt;
        }
        return owner;
    }

    // The On Event a delegate listener's counter `delegate_<node>_<event>` names.
    std::optional<u64> delegate_owner(const Region& r) const {
        constexpr std::string_view kDelegate = "delegate_";
        const std::string counter = r.test ? member_at(index_, r.test->disp).value_or("") : "";
        const std::size_t cut = counter.find('_', kDelegate.size());
        if (!counter.starts_with(kDelegate) || cut == std::string::npos) return std::nullopt;
        return parse_hex(std::string_view(counter).substr(kDelegate.size(), cut - kDelegate.size()));
    }

    // The accessor is its flag read alone: past the dead 63-byte text scan stock leaves in it, it returns the
    // byte at `field`, or for `negated` that byte's test against zero. One ret, no call.
    // A symbol's gate is its test against `constant`: equality where the region frees on a mismatch, inequality
    // where it frees on a match.
    static bool reads_flag(const Walk& acc, i64 field, u64 constant, bool negated) {
        const auto rets = std::ranges::count_if(acc.code, [](const Decoded& d) { return d.insn.mnemonic == ZYDIS_MNEMONIC_RET; });
        if (rets != 1 || acc.returns.size() != 1) return false;
        const Obs* test = nullptr;
        for (const Obs& o : acc.obs) {
            if (o.kind == Obs::Kind::Image) continue;
            if (o.kind == Obs::Kind::Cmp && o.latch && o.jcc == ZYDIS_MNEMONIC_JB && o.b == Val{Src::Const, 0, 0x3f}) continue;
            if (o.kind != Obs::Kind::Cmp || test != nullptr) return false;
            test = &o;
        }
        const Val flag{Src::DataField, field, 0};
        if (constant != 0) {
            return test != nullptr && test->a == flag && test->b == Val{Src::Const, 0, constant} && test->jcc == ZYDIS_MNEMONIC_INVALID &&
                   returns_sete(acc.code, test->at, negated ? ZYDIS_MNEMONIC_SETZ : ZYDIS_MNEMONIC_SETNZ);
        }
        if (!negated) return constant == 0 && test == nullptr && acc.returns.front() == Val{Src::DataField, field, 0, 8};
        return test != nullptr && test->a == flag && test->b == Val{Src::Const, 0, constant} && test->jcc == ZYDIS_MNEMONIC_INVALID &&
               returns_sete(acc.code, test->at);
    }

    // From `from` on, the accessor returns the negation of the constant it loads: 1 or 0 in al,
    // tested and inverted, then its frame release and ret.
    static bool returns_not(std::span<const Decoded> code, std::size_t from, bool value) {
        if (from + 2 >= code.size()) return false;
        const auto on_al = [](const ZydisDecodedOperand& op) { return is_reg(op) && op.reg.value == ZYDIS_REGISTER_AL; };
        const Decoded &load = code[from], &test = code[from + 1];
        const bool loads = value ? load.insn.mnemonic == ZYDIS_MNEMONIC_MOV && on_al(load.ops[0]) && is_imm(load.ops[1]) && load.ops[1].imm.value.u == 1
                                 : load.insn.mnemonic == ZYDIS_MNEMONIC_XOR && on_al(load.ops[0]) && on_al(load.ops[1]);
        return loads && test.insn.mnemonic == ZYDIS_MNEMONIC_TEST && on_al(test.ops[0]) && on_al(test.ops[1]) && returns_sete(code, from + 1);
    }

    // The accessor is `!(flag || flag ...)` over the region's flags alone, tested in the region's order: each test
    // leaves for the return of false, and past the last one it returns true.
    static bool reads_no_flag_set(const Walk& acc, const Region& r) {
        std::vector<i64> fields{r.flag_gate->field};
        for (const Region::FlagGate& m : r.more_flag_gates) fields.push_back(m.field);
        std::vector<const Obs*> tests;
        for (const Obs& o : acc.obs) {
            if (o.kind == Obs::Kind::Image) continue;
            if (o.kind != Obs::Kind::Cmp) return false;
            if (o.latch && o.jcc == ZYDIS_MNEMONIC_JB && o.b == Val{Src::Const, 0, 0x3f}) continue;
            tests.push_back(&o);
        }
        if (tests.size() != fields.size() || acc.returns.size() != 2) return false;
        for (std::size_t k = 0; k < tests.size(); ++k) {
            if (tests[k]->a != Val{Src::DataField, fields[k], 0} || tests[k]->b != Val{Src::Const, 0, 0} || tests[k]->jcc != ZYDIS_MNEMONIC_JNZ ||
                tests[k]->target != tests[0]->target || (k > 0 && tests[k]->at != tests[k - 1]->at + 2)) {
                return false;
            }
        }
        const std::optional<std::size_t> set = acc.index_of(tests[0]->target);
        return set && returns_not(acc.code, tests.back()->at + 2, false) && returns_not(acc.code, *set, true);
    }

    // The node whose `shouldexecute` accessor MSVC inlined as the region's flag test. The test branches to the
    // free_thread call, so the gate holds when its condition fails: jz frees on a clear flag (the gate is the
    // flag), jnz on a set one (its negation). Of identical accessors, the one of the On Event the counter
    // names: a delegate counter's owner, else the listener's own node.
    std::optional<u64> flag_gate(const Region& r, const Walk& w, std::string& why) const {
        const Region::FlagGate& g = *r.flag_gate;
        const ZydisDecodedOperand& tested = w.code[g.at].ops[0];
        const std::optional<std::size_t> to = w.index_of(g.target);
        // a flag is one byte, a symbol eight
        const bool symbol = g.constant != 0 && tested.size == 64;
        const bool bytes = std::ranges::all_of(r.more_flag_gates, [&](const Region::FlagGate& m) { return w.code[m.at].ops[0].size == 8; });
        if (!bytes || tested.type != ZYDIS_OPERAND_TYPE_MEMORY || (tested.size != 8 && !symbol) || (g.constant != 0 && !symbol) || !r.free_at || !to ||
            *to > *r.free_at) {
            why = "a " + std::to_string(tested.size) + "-bit test of data." + std::to_string(g.field) + (g.jcc == ZYDIS_MNEMONIC_JNZ ? " (jnz)" : " (jz)") +
                  " that is not a flag's or a symbol's gate on the free_thread call";
            return std::nullopt;
        }
        for (std::size_t k = *to; k < *r.free_at; ++k) {
            if (w.code[k].insn.mnemonic != ZYDIS_MNEMONIC_MOV) {
                why = "a variable gate whose branch runs more than moves before free_thread";
                return std::nullopt;
            }
        }
        constexpr std::string_view kPrefix = "expression_", kGate = "_shouldexecute";
        State entry;
        entry[kRcx] = {Src::Thread, 0, 0};
        std::vector<u64> found;
        for (const auto& [name, rva] : index_.module.symbols()) {
            const std::string_view n = name;
            if (!n.starts_with(kPrefix) || !n.ends_with(kGate)) continue;
            const Walk acc(index_, n, entry);
            if (!acc.ok()) continue;
            if (r.more_flag_gates.empty() ? !reads_flag(acc, g.field, g.constant, g.jcc == ZYDIS_MNEMONIC_JNZ) : !reads_no_flag_set(acc, r)) continue;
            const std::optional<u64> id = parse_hex(n.substr(kPrefix.size(), n.size() - kPrefix.size() - kGate.size()));
            if (!id) return std::nullopt;
            found.push_back(*id);
        }
        if (found.size() == 1) return found.front();
        const bool delegate = r.test && member_at(index_, r.test->disp).value_or("").starts_with("delegate_");
        const std::optional<u64> owner = delegate ? delegate_owner(r) : r.node;
        if (!owner || std::ranges::count(found, *owner) != 1) {
            why = "a variable gate on data." + std::to_string(g.field) + " that " + std::to_string(found.size()) +
                  " shouldexecute accessors read, none of them its owner's";
            return std::nullopt;
        }
        return owner;
    }

    void finish(std::optional<Region>& open, const Walk& w) {
        if (!open) return;
        Region r = std::move(*open);
        open.reset();
        if (!r.gate && r.expressions == 0 && r.function_call && !lift_kind_off("listener_inlined_gate")) {
            if (const std::optional<u64> id = inlined_gate(r, w)) {
                r.gate = id;
                r.expressions = 1;
                r.function_call = false;
            }
        }
        if (r.flag_gate) {
            std::string why = "a variable gate no single shouldexecute accessor reads";
            const std::optional<u64> id = !r.gate && r.expressions == 0 && !r.function_call ? flag_gate(r, w, why) : std::nullopt;
            if (id) {
                r.gate = id;
                r.expressions = 1;
            } else if (r.unknown.empty()) {
                r.unknown = why + (r.gate || r.expressions != 0 || r.function_call ? " beside another gate" : "");
            }
        }
        if (r.component_output_at && !r.gate && r.expressions == 0 && r.function_call && component_expression(r, w)) {
            r.component_expr = true;
            r.function_call = false;
        }
        if (r.eq_output_fields != 0 && !r.gate && r.expressions == 0 && r.function_call && actor_expression(r, w)) {
            r.actor_expr = true;
            r.function_call = false;
            r.eq_event_ones = 0;
        }
        finish_inlined_actor_eq(r);
        const std::string at = " at rva " + std::to_string(w.rva_of(r.start));
        // The gate is a `shouldexecute` accessor: the listener's own, or that of the On Event stock
        // folded the listener away from (one exit pin per event, each listener started at its pin's target).
        const bool gated = r.gate && r.node && r.expressions == 1 && !r.function_call;
        const bool filtered = r.node_const || r.name_const || r.eq_var || r.name_var || r.component || r.component_var || r.component_expr || r.actor_expr;
        if (!gated && (r.expressions > 0 || r.function_call)) {
            consume(r);
            return refuse("EXPR_DEP: delegate listener gated by an expression (S4)");
        }
        if (!r.test || !r.name || !r.node) {
            return refuse("LISTENER_SHAPE: start" + at + (!r.node ? " passes no constant node id" : " has no event-name and counter test"));
        }
        const u32 start_offset = w.code[r.start].offset;
        if (!r.name->skips || r.name->skip <= start_offset || r.test->skip <= start_offset) {
            return refuse("LISTENER_SHAPE: start" + at + " is not guarded by its tests");
        }
        const std::optional<std::string> counter = member_at(index_, r.test->disp);
        if (!counter) return refuse("LISTENER_SHAPE: start" + at + " tests no named counter");
        const bool once = !r.sentinel && !lift_kind_off("listener_once");
        if (r.inc != r.test->disp || (!once && r.sentinel != r.test->disp)) {
            return refuse("LISTENER_SHAPE: counter " + *counter + " not armed as tested");
        }
        consume(r);
        FlowListener l;
        l.once = once;
        l.node = *r.node;
        l.event = r.name->event;
        l.limit = r.test->limit;
        l.counter = *counter;
        const std::string filter = "LISTENER_SHAPE: filter" + at;
        if (!r.unknown.empty()) return refuse(filter + ": " + r.unknown);
        if (gated ? !r.freed : filtered != r.freed) return refuse(filter + ": its filter and free_thread disagree");
        if ((r.component && r.component_var) || ((r.component || r.component_var) && r.component_expr)) {
            return refuse(filter + ": component tests disagree");
        }
        l.component_expression = r.component_expr;
        l.actor_expression = r.actor_expr;
        if (r.actor_expr && (r.node_const || r.name_const || r.eq_var || r.name_var)) return refuse(filter + ": actor tests disagree");
        if (r.component_var) {
            const std::optional<std::string> var = member_at(index_, *r.component_var);
            if (!var) return refuse(filter + ": the component is no named variable");
            l.component_var = *var;
        }
        if (r.node_const || r.name_const) {
            if (!r.node_const || r.node_const != r.name_const || r.eq_var || r.name_var) return refuse(filter + ": actor id tests disagree");
            l.actor_const = r.node_const;
            l.component = r.component;
        } else if (r.eq_var || r.name_var) {
            if (!r.eq_var || r.eq_var != r.name_var) return refuse(filter + ": actor tests disagree");
            const std::optional<std::string> var = member_at(index_, *r.eq_var);
            if (!var) return refuse(filter + ": the actor is no named variable");
            l.actor_var = *var;
            l.component = r.component;
        } else if (r.component || r.component_var || r.component_expr || r.actor_expr) {
            l.component = r.component;
        } else if (!gated && (r.eq_call || r.freed)) {
            return refuse(filter);
        }
        if (gated) {
            l.gate = "shouldexecute";
            if (*r.gate != *r.node) l.gate_node = *r.gate;
        }
        out_.listeners.push_back(std::move(l));
    }
};

}  // namespace

bool refusal_marks_delegate(std::string_view text) {
    constexpr std::string_view kHead = "Tried to call function ", kTail = " externally";
    constexpr std::string_view kWord = "delegate";
    const std::size_t head = text.find(kHead);
    const std::size_t tail = head == std::string_view::npos ? head : text.find(kTail, head + kHead.size());
    if (tail == std::string_view::npos || lift_kind_off("function_named_delegate")) return text.find(kWord) != std::string_view::npos;
    if (detail::g_mutant_delegate_word_is_a_name) return false;
    return text.substr(0, head).find(kWord) != std::string_view::npos || text.substr(tail).find(kWord) != std::string_view::npos;
}

namespace {

class FunctionReader {
public:
    FunctionReader(const ModuleIndex& index, FlowFacts& out) : index_(index), out_(out) {}

    void read() {
        const ScriptModule& m = index_.module;
        if (!m.symbol_rva("script_function_call")) return;
        State entry;
        entry[kRcx] = {Src::Graph, 0, 0};
        entry[kRdx] = {Src::FnName, 0, 0};
        const Walk w(index_, "script_function_call", entry);
        if (!w.ok()) {
            out_.table_residue.push_back("FUNCALL_RUNTIME: script_function_call " + w.why);
            return;
        }
        std::vector<Fn> fns;
        std::unordered_map<std::size_t, std::size_t> fn_of_obs;
        constexpr std::string_view kSemaphor = "function_semaphor_";
        for (std::size_t k = 0; k < w.obs.size(); ++k) {
            Val v;
            u64 c = 0;
            if (!against_const(w.obs[k], Src::DataField, v, c) || v.add != 0) continue;
            const std::optional<std::string> member = member_at(index_, v.field);
            if (!member || !member->starts_with(kSemaphor)) continue;
            Fn f;
            f.obs = k;
            f.hash_text = member->substr(kSemaphor.size());
            f.name = parse_hex(f.hash_text);
            f.limit = limit_of(w.obs[k]);
            fn_of_obs[k] = fns.size();
            fns.push_back(std::move(f));
        }
        if (fns.empty()) return;

        bool delegate = false;
        for (std::size_t f = 0; f < fns.size(); ++f) {
            const std::size_t end = f + 1 < fns.size() ? fns[f + 1].obs : w.obs.size();
            for (std::size_t k = fns[f].obs + 1; k < end; ++k) {
                const Obs& o = w.obs[k];
                if (calls(o, "start_thread") && !fns[f].start_seen) {
                    fns[f].start_seen = true;
                    fns[f].start = o.rdx.src == Src::Const ? std::optional<u64>(o.rdx.add) : specialised();
                } else if (calls(o, "start_thread") && fns[f].full_limit && !fns[f].full_start && o.rdx.src == Src::Const) {
                    fns[f].full_start = o.rdx.add;
                } else if (fns[f].start_seen && !fns[f].full_limit && full_semaphore(o) == fns[f].hash_text) {
                    fns[f].full_limit = limit_of(o);
                }
                // the refusal's write_log may be shared: the block loads its own text and jumps there
                if (o.kind == Obs::Kind::Image && !fns[f].display) {
                    const std::string text = c_string(static_cast<u32>(o.b.add));
                    delegate = delegate || refusal_marks_delegate(text);
                    constexpr std::string_view kHead = "Tried to call function ", kTail = " externally";
                    const std::size_t head = text.find(kHead);
                    const std::size_t tail = head == std::string::npos ? head : text.find(kTail, head + kHead.size());
                    if (tail != std::string::npos) fns[f].display = text.substr(head + kHead.size(), tail - head - kHead.size());
                }
            }
        }
        if (delegate) out_.table_residue.push_back("FUNCALL_RUNTIME: delegate function");

        std::vector<std::string> fallbacks;
        for (std::size_t k = 0; k < w.obs.size(); ++k) {
            Val v;
            u64 c = 0;
            const Obs& o = w.obs[k];
            if (!against_const(o, Src::FnName, v, c)) {
                // a frame slot against a constant: the silentlyfail argument choosing whether to log
                const bool silent_test = o.a.src == Src::Stack && o.b.src == Src::Const;
                if (const std::optional<std::string> full = full_semaphore(o)) {
                    fallbacks.push_back(*full);
                    continue;
                }
                if (o.kind == Obs::Kind::Cmp && !fn_of_obs.contains(k) && !silent_test) {
                    out_.table_residue.push_back("FUNCALL_RUNTIME: call shape at rva " + std::to_string(w.rva_of(o.at)));
                }
                continue;
            }
            const std::optional<std::size_t> f = reached(w, k, c - v.add, fn_of_obs);
            if (!f) {
                out_.table_residue.push_back("FUNCALL_RUNTIME: call shape at rva " + std::to_string(w.rva_of(w.obs[k].at)));
                continue;
            }
            std::vector<u64>& accepted = fns[*f].accepted;
            if (std::find(accepted.begin(), accepted.end(), c - v.add) == accepted.end()) accepted.push_back(c - v.add);
        }

        std::vector<std::string> blocks;
        for (const Fn& f : fns) blocks.push_back("funcdata_" + f.hash_text);
        std::sort(fallbacks.begin(), fallbacks.end());
        const auto members = pdb_struct_members(m, blocks);
        for (const Fn& f : fns) {
            const bool full = std::binary_search(fallbacks.begin(), fallbacks.end(), f.hash_text);
            if (full && (!f.full_limit || !f.full_start || lift_kind_off("tables_full_start"))) {
                out_.table_residue.push_back("FUNCALL_RUNTIME: out-of-memory fallback of " + f.hash_text);
                continue;
            }
            if (full && lift_kind_off("tables_full_start_written")) {
                out_.table_residue.push_back("FUNCALL_RUNTIME: second start of " + f.hash_text + " once its limit runs");
                continue;
            }
            const bool accepted = f.name && std::find(f.accepted.begin(), f.accepted.end(), *f.name) != f.accepted.end();
            if (!f.limit || !f.start || !f.display || !accepted) {
                out_.table_residue.push_back("FUNCALL_RUNTIME: call shape of " + f.hash_text);
                continue;
            }
            FlowFunction fn;
            fn.name = *f.name;
            fn.start = *f.start;
            fn.limit = static_cast<u32>(*f.limit);
            if (full) {
                fn.full_start = *f.full_start;
                fn.full_limit = static_cast<u32>(*f.full_limit);
            }
            fn.display = *f.display;
            fn.accepted = f.accepted;
            const auto block = members.find("funcdata_" + f.hash_text);
            if (block != members.end()) read_params(block->second, fn);
            read_tables(f.hash_text, fn);
            out_.functions.push_back(std::move(fn));
        }
    }

private:
    struct Fn {
        std::size_t                obs = 0;   // its semaphore test
        std::string                hash_text;
        std::optional<u64>         name, limit, start;
        std::optional<u64>         full_limit, full_start;   // the start once `limit` calls run
        std::optional<std::string> display;
        std::vector<u64>           accepted;
        bool                       start_seen = false;
    };

    // The count of calls COMPARE lets run, from the jump that skips the start.
    static std::optional<u64> limit_of(const Obs& compare) {
        Val v;
        u64 c = 0;
        if (!against_const(compare, Src::DataField, v, c)) return std::nullopt;
        if (compare.jcc == ZYDIS_MNEMONIC_JNL || compare.jcc == ZYDIS_MNEMONIC_JL) return c;
        if (compare.jcc == ZYDIS_MNEMONIC_JNLE || compare.jcc == ZYDIS_MNEMONIC_JLE) return c + 1;
        return std::nullopt;
    }

    // The function whose second semaphore, counting the calls started past its limit, O compares.
    std::optional<std::string> full_semaphore(const Obs& o) const {
        constexpr std::string_view kPrefix = "function_out_of_memory_semaphor_";
        Val v;
        u64 c = 0;
        if (!against_const(o, Src::DataField, v, c)) return std::nullopt;
        const std::optional<std::string> member = member_at(index_, v.field);
        if (!member || !member->starts_with(kPrefix)) return std::nullopt;
        return member->substr(kPrefix.size());
    }

    const ModuleIndex&            index_;
    FlowFacts&                    out_;
    std::optional<std::optional<u64>> specialised_;

    std::optional<u64> specialised() {
        if (!specialised_) specialised_ = specialised_entry(index_.module);
        return *specialised_;
    }

    std::string c_string(u32 rva) const {
        const std::optional<std::span<const u8>> bytes = index_.module.bytes_at_rva(rva);
        std::string out;
        if (!bytes) return out;
        for (const u8 ch : *bytes) {
            if (ch == 0) break;
            out += static_cast<char>(ch);
        }
        return out;
    }

    // The function a name compare's equal path reaches: the path is followed with the name known, so
    // each later name compare on it is decided, until it meets a semaphore test.
    static std::optional<std::size_t> reached(const Walk& w, std::size_t cmp, u64 name,
                                              const std::unordered_map<std::size_t, std::size_t>& fn_of_obs) {
        std::size_t i = w.obs[cmp].at;
        for (std::size_t steps = 0; steps < w.code.size() && i < w.code.size(); ++steps) {
            if (const int c = w.cmp_obs[i]; c >= 0) {
                if (const auto f = fn_of_obs.find(static_cast<std::size_t>(c)); f != fn_of_obs.end()) return f->second;
                const Obs& o = w.obs[c];
                Val v;
                u64 constant = 0;
                if (!against_const(o, Src::FnName, v, constant) || (o.jcc != ZYDIS_MNEMONIC_JZ && o.jcc != ZYDIS_MNEMONIC_JNZ)) return std::nullopt;
                const bool equal = name + v.add == constant;
                if ((o.jcc == ZYDIS_MNEMONIC_JZ) == equal) {
                    const std::optional<std::size_t> t = w.index_of(o.target);
                    if (!t) return std::nullopt;
                    i = *t;
                } else {
                    i += 2;
                }
                continue;
            }
            const Decoded& d = w.code[i];
            if (d.insn.mnemonic == ZYDIS_MNEMONIC_JMP) {
                const std::optional<u32> t = w.target_of(i);
                const std::optional<std::size_t> to = t ? w.index_of(*t - w.entry_rva()) : std::nullopt;
                if (!to) return std::nullopt;
                i = *to;
                continue;
            }
            if (d.insn.meta.branch_type != ZYDIS_BRANCH_TYPE_NONE) return std::nullopt;
            ++i;
        }
        return std::nullopt;
    }

    void read_params(const std::vector<DataVariable>& block, FlowFunction& fn) {
        for (const DataVariable& member : block) {
            constexpr std::string_view kPrefix = "variable_";
            const std::string_view n = member.name;
            const std::size_t split = n.rfind('_');
            const std::optional<VarKind> kind =
                n.starts_with(kPrefix) && split > kPrefix.size() ? kind_named(n.substr(kPrefix.size(), split - kPrefix.size())) : std::nullopt;
            const std::optional<u64> name = split == std::string_view::npos ? std::nullopt : parse_hex(n.substr(split + 1));
            if (!kind || !name || member.off < 0) {
                out_.table_residue.push_back("FUNCALL_RUNTIME: parameter " + member.name);
                continue;
            }
            fn.params.push_back({*name, *kind, static_cast<u32>(member.off), detail::var_size(*kind)});
        }
    }

    static std::optional<VarKind> kind_named(std::string_view token) {
        for (int v = 0; v <= static_cast<int>(VarKind::Rotation); ++v) {
            const std::string_view name = var_kind_name(static_cast<VarKind>(v));
            const bool same = name.size() == token.size() && std::equal(name.begin(), name.end(), token.begin(), [](char a, char b) {
                return std::tolower(static_cast<unsigned char>(a)) == b;
            });
            if (same) return static_cast<VarKind>(v);
        }
        return std::nullopt;
    }

    std::optional<u32> table_rva(const std::string& table, const std::string& hash_text) const {
        const ScriptModule& m = index_.module;
        for (const std::string& name : {"funcdata_" + hash_text + "::" + table, "?" + table + "@funcdata_" + hash_text + "@@2QB_JB"}) {
            if (const auto it = m.data_symbols().find(name); it != m.data_symbols().end()) return it->second;
            if (const auto it = m.symbols().find(name); it != m.symbols().end()) return it->second;
        }
        return std::nullopt;
    }

    void read_tables(const std::string& hash_text, FlowFunction& fn) {
        const std::size_t n = fn.params.size();
        bool ok = true;
        const std::pair<const char*, std::vector<u64>*> tables[] = {{"paramnames", &fn.paramnames}, {"paramtypes", &fn.paramtypes}};
        for (const auto& [table, into] : tables) {
            const std::optional<u32> rva = table_rva(table, hash_text);
            const std::optional<std::span<const u8>> bytes = rva ? index_.module.bytes_at_rva(*rva) : std::nullopt;
            if (!bytes || bytes->size() < 8 * n) {
                ok = ok && n == 0;
                continue;
            }
            for (std::size_t k = 0; k < n; ++k) {
                u64 v = 0;
                for (int b = 7; b >= 0; --b) v = v << 8 | (*bytes)[8 * k + static_cast<std::size_t>(b)];
                into->push_back(v);
            }
        }
        for (std::size_t k = 0; ok && k < n; ++k) {
            FlowParam& p = fn.params[k];
            p.actor_name = p.kind == VarKind::Symbol && fn.paramtypes[k] == detail::kActorNameTypehash && !lift_kind_off("tables_actor_name_parameter");
            ok = fn.paramnames[k] == p.name && (p.actor_name || fn.paramtypes[k] == detail::var_typehash(p.kind));
        }
        if (!ok) out_.table_residue.push_back("FUNCALL_RUNTIME: parameter tables of " + hash_text);
    }
};

FactValue hex_list(const std::vector<u64>& values) {
    FactValue list = FactValue::list();
    for (const u64 v : values) list.add(FactValue::bits(v));
    return list;
}

std::string lower_kind(VarKind k) {
    std::string s(var_kind_name(k));
    for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

// init_checkpoint as a row of `if (!graph.loadedsave && name == <checkpoint>) execute_thread(start_thread(graph,
// <node>))`; nullopt when its body does anything else.
std::optional<std::vector<CheckpointEntry>> checkpoint_entries(const ModuleIndex& index) {
    if (lift_kind_off("entry_init_checkpoint")) return std::nullopt;
    State entry;
    entry[kRcx] = {Src::Graph, 0, 0};
    entry[kRdx] = {Src::FnName, 0, 0};
    const Walk w(index, "init_checkpoint", entry);
    if (!w.ok() || w.obs.empty() || w.obs.size() % 4 != 0) return std::nullopt;
    std::vector<CheckpointEntry> out;
    for (std::size_t k = 0; k < w.obs.size(); k += 4) {
        const Obs& loaded = w.obs[k];
        const Obs& name = w.obs[k + 1];
        const Obs& start = w.obs[k + 2];
        const Obs& run = w.obs[k + 3];
        const u32 run_offset = w.code[run.at].offset;
        const auto skips_run = [&](const Obs& o) {
            return o.kind == Obs::Kind::Cmp && o.jcc == ZYDIS_MNEMONIC_JNZ && o.target > run_offset;
        };
        Val v;
        u64 checkpoint = 0;
        if (!skips_run(loaded) || loaded.a != Val{Src::LoadedSave, 0, 0} || loaded.b != Val{Src::Const, 0, 0}) return std::nullopt;
        if (!skips_run(name) || !against_const(name, Src::FnName, v, checkpoint)) return std::nullopt;
        if (!calls(start, "start_thread") || start.rcx != Val{Src::Graph, 0, 0}) return std::nullopt;
        if (!calls(run, "execute_thread") || run.rcx != Val{Src::Thread, 0, 0}) return std::nullopt;
        const std::optional<u64> node = start.rdx.src == Src::Const ? std::optional<u64>(start.rdx.add) : specialised_entry(index.module);
        if (!node) return std::nullopt;
        out.push_back({checkpoint - v.add, *node});
    }
    return out;
}

// No body, a bare `ret`, or a return of 0 or 1: flow_facts.py's '', ';', 'return 0;' and 'return 1;'.
bool trivial_body(const ScriptModule& m, std::string_view name) {
    const Result<std::span<const u8>> body = m.function_body(name);
    if (!m.symbol_rva(name)) return true;
    if (!body.has_value()) return false;
    const std::vector<Decoded> code = decode(body.value());
    std::size_t k = 0;
    if (!code.empty() && is_reg(code[0].ops[0]) && gpr_index(code[0].ops[0].reg.value) == kRax) {
        const Decoded& d = code[0];
        const bool zero = d.insn.mnemonic == ZYDIS_MNEMONIC_XOR && is_reg(d.ops[1]) && d.ops[1].reg.value == d.ops[0].reg.value;
        const bool small = d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && is_imm(d.ops[1]) && d.ops[1].imm.value.u <= 1;
        if (!zero && !small) return false;
        k = 1;
    }
    if (k >= code.size() || code[k].insn.mnemonic != ZYDIS_MNEMONIC_RET) return false;
    for (++k; k < code.size(); ++k) {
        if (code[k].insn.mnemonic != ZYDIS_MNEMONIC_INT3) return false;
    }
    return true;
}

}  // namespace

std::optional<SaveCounter> save_counter_of(std::string_view member) {
    if (member.starts_with("event_")) {
        const std::optional<u64> key = parse_hex(member.substr(6));
        if (key) return SaveCounter{0, 0, *key};
    } else if (member.starts_with("delegate_")) {
        const std::string_view rest = member.substr(9);
        const std::size_t cut = rest.find('_');
        if (cut == std::string_view::npos) return std::nullopt;
        const std::optional<u64> group = parse_hex(rest.substr(0, cut)), key = parse_hex(rest.substr(cut + 1));
        if (group && *group != 0 && key) return SaveCounter{0, *group, *key};
    } else if (member.starts_with("variabledelegate_")) {
        const std::string_view rest = member.substr(17);
        const std::size_t cut = rest.find('_');
        if (cut == std::string_view::npos) return std::nullopt;
        const std::optional<u64> node = parse_hex(rest.substr(0, cut)), key = parse_hex(rest.substr(cut + 1));
        if (node && *node != 0 && key) return SaveCounter{0, *node, *key, true};
    }
    return std::nullopt;
}

bool flow::calls_actor_eq(std::span<const std::string_view> callee) {
    return std::ranges::any_of(callee, [](std::string_view n) {
        return n.find("actor_var_t") != std::string_view::npos && n.find("operator==") != std::string_view::npos;
    });
}

void flow::lift_tables(const ModuleIndex& index, FlowFacts& out) {
    ListenerReader(index, out).read();
    for (const DataVariable& v : index.data_edges.data_variables) {
        if (save_counter_of(v.name)) out.counter_members.push_back(v.name);
    }
    const std::size_t before = out.table_residue.size();
    FunctionReader(index, out).read();
    const bool functions_read = !out.functions.empty() || out.table_residue.size() != before;
    // flow_facts.py's other graph residue: an entry body it does not model
    if (!init_run_entries(index.module) && !trivial_body(index.module, "init_run")) out.table_residue.push_back("ENTRY_SHAPE: init_run");
    if (!trivial_body(index.module, "init_checkpoint")) {
        if (auto entries = checkpoint_entries(index)) out.header.checkpoints = std::move(*entries);
        else out.table_residue.push_back("ENTRY_SHAPE: init_checkpoint");
    }
    if (!functions_read && !trivial_body(index.module, "script_function_call")) {
        out.table_residue.push_back("FUNCALL_RUNTIME: script_function_call");
    }
}

std::string table_residue_class(std::string_view residue) {
    constexpr std::string_view kListener = "LISTENER_SHAPE: ", kFilter = "LISTENER_SHAPE: filter";
    if (!residue.starts_with(kListener)) return std::string(residue);
    if (residue.starts_with(kFilter)) return std::string(kFilter);
    const std::string_view rest = residue.substr(kListener.size());
    if (rest == "gated listener with a filter" ||
        (rest.starts_with("counter ") && (rest.ends_with(" not armed as tested") || rest.ends_with(" has no thread start")))) {
        return std::string(residue);
    }
    return "LISTENER_SHAPE: start";
}

void write_flow_table_rows(std::ostream& out, const FlowFacts& f) {
    using H = FactValue;
    for (const FlowFunction& fn : f.functions) {
        FactValue params = FactValue::list();
        for (const FlowParam& p : fn.params) {
            FactValue param = FactValue::object();
            param.add("kind", lower_kind(p.kind));
            param.add("name", H::bits(p.name));
            param.add("offset", H::integer(p.offset));
            params.add(std::move(param));
        }
        out << "function\t" << H::bits(fn.name) << "\taccepted=" << hex_list(fn.accepted) << "\tdisplay=" << fn.display
            << "\tlimit=" << fn.limit << "\tparamnames=" << hex_list(fn.paramnames) << "\tparams=" << params
            << "\tparamtypes=" << hex_list(fn.paramtypes) << "\tstart=" << H::bits(fn.start);
        if (fn.full_limit != 0) out << "\tfull_limit=" << fn.full_limit << "\tfull_start=" << H::bits(fn.full_start);
        out << '\n';
    }
    for (const FlowListener& l : f.listeners) {
        out << "listener\t" << H::bits(l.node);
        if (l.actor_const) out << "\tactor_const=" << H::bits(*l.actor_const);
        if (!l.actor_var.empty()) out << "\tactor_var=" << l.actor_var;
        if (l.component) out << "\tcomponent=" << H::bits(*l.component);
        if (!l.component_var.empty()) out << "\tcomponent_var=" << l.component_var;
        if (l.component_expression) out << "\tcomponent_expression=1";
        if (l.actor_expression) out << "\tactor_expression=1";
        out << "\tcounter=" << l.counter << "\tevent=" << H::bits(l.event);
        if (!l.gate.empty()) out << "\tgate=" << l.gate;
        if (l.gate_node) out << "\tgate_node=" << H::bits(*l.gate_node);
        out << "\tlimit=" << H::bits(l.limit);
        if (l.once) out << "\tonce=1";
        out << '\n';
    }
    for (const std::string& r : f.table_residue) out << "table_residue\t" << table_residue_class(r) << '\n';
}

}  // namespace echo::script
