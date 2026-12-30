#include "recognizer.hpp"

#include "../codegen_internal.hpp"
#include <echo/scripting/lift_switches.hpp>
#include <echo/foundation/id_name.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <set>
#include <tuple>

namespace echo::script::flow {
namespace {

// Stock's call into another actor's script function (the EXTERNALFUNCTIONNODE bindings): it asks whether
// the actor's script has the function, reserves a call slot, stores each argument, calls, and latches
// thread->spawnedthread so a later step does not call again. The waiting form also owns or shares an
// update group, steps it, and holds the thread (-1) until the callee's sentinel drops to zero, then frees
// the slot. Both leave by pin 0. Every binding takes the actor by value, which MSVC copies to the frame.
constexpr i64 kThreadGraph = 0x00;
constexpr i64 kThreadEndTime = 0x38;
constexpr i64 kThreadSpawned = 0x48;
constexpr i64 kThreadNodeBuffer = 0xB0;
constexpr i64 kThreadCallData = 0xC8;   // the enclosing script function's parameter block
constexpr i64 kGraphData = 0x68;
constexpr std::string_view kExternal = "EXTERNALFUNCTIONNODE::";
constexpr std::string_view kCue = "CUENODE::";

// OutByte/OutSpan: bytes of an inlined engine node's output lanes, numbered 4 per lane getter call, so a
// copy of x and y in one 8-byte move stays readable as consecutive bytes. OutWord: one of the three words
// of an output a getter copied whole (an actor), numbered 3 per getter call. ImageAddr: an address in the
// module's own image, held in a register only. ExprLane: one float of a vector the node's own accessor
// returned through its buffer, numbered 4 per accessor call.
enum class K : u8 { Unknown, Imm, Frame, Thread, Graph, Data, NodeBuffer, DataCell, DataAddr, CallResult, Expr, CallData, Param, OutByte, OutSpan, ImageCell, OutWord, ImageAddr, ActorWord, ExprLane };

struct Val {
    K   k = K::Unknown;
    i64 v = 0;     // Imm: the bits; Frame/NodeBuffer/DataAddr: offset; DataCell/Param: data or parameter offset loaded; OutByte/OutSpan: first lane byte; ImageCell: the image RVA a 4-byte load read
    u8  width = 0; // a stored cell: bytes written; OutSpan: bytes held
    bool operator==(const Val& o) const { return k == o.k && v == o.v; }
};

const char* kind_name(K k) {
    constexpr const char* names[] = {"unknown", "imm", "frame", "thread", "graph", "data", "nodebuffer", "datacell", "dataaddr", "callresult", "expr", "calldata", "param", "outbyte", "outspan", "imagecell", "outword", "imageaddr", "actorword", "exprlane"};
    return names[static_cast<int>(k)];
}

// One float lane an inlined engine expression wrote: `CLASS::output_<port>_<lane>_func` after the
// `CLASS::function__` evaluation `eval` that filled the buffer it reads. Lane 0: `CLASS::output_<port>_func`
// copied the whole output, after `bindings` binding calls and with none between it and its evaluation.
struct Lane {
    std::string_view cls, port;
    char             lane = 0;
    std::size_t      eval = 0;
    std::size_t      bindings = 0;
};

constexpr u8 kLaneBytes = 4;
constexpr i64 kVectorLanes = 4;  // the widest vector
constexpr i64 kActorWords = 3;   // an actor_var_t {i64 gamespace; int idx; int genidx; i64 nodeid}

const Val kSlot{K::CallResult, -2};   // what reserveslot wrote through its last argument

struct Call {
    std::string_view name;   // the binding, without its class prefix
    Val rcx, r8, r9;
    std::array<Val, 3> actor;
    std::array<Val, 3> stack;   // [rsp+0x20], [rsp+0x28], [rsp+0x30]
    Val stack0_target;          // what the first stack argument points at, when it points into the frame
    std::array<Val, 3> stack0_words;   // the three 8-byte cells from there: a whole actor's
    std::array<Val, 4> stack0_floats;  // the four 4-byte cells from there: a whole vector's
    std::optional<std::string> text;   // the first stack argument is a frame buffer holding this copied text
    std::vector<u64> constant_lanes;   // the constant floats laid end to end from there, stored since the binding before
    std::vector<std::size_t> stack0_lanes;   // the whole lanes laid end to end from there, as indexes into Walker::lanes
};

// The size of the vector a params accessor computes, `params_<k>_real3value`; 0 for any other input.
u32 vector_input_size(std::string_view input) {
    if (!input.starts_with("params_")) return 0;
    if (input.ends_with("_real3value")) return 12;
    return input.ends_with("_real4value") || input.ends_with("_rotationvalue") ? 16 : 0;
}
bool is_vector_input(std::string_view input) { return vector_input_size(input) != 0; }

constexpr i64 kTextLimit = 0x3F;   // stock copies at most 63 characters into a 64-byte frame buffer

// What code takes in from outside itself: a cell of the graph data or of the enclosing function's parameters,
// or a function it calls.
struct Input {
    enum class From : u8 { Data, Param, Call } from{};
    i64              at = 0;      // the cell's offset, or the called function's address
    u8               width = 0;
    std::string_view called;      // the name of a function called through a pointer
    auto operator<=>(const Input&) const = default;
};

class Walker {
public:
    explicit Walker(const BodyCtx& body)
        : body_(body), own_accessor_("expression_" + std::string(body.fn.substr(body.fn.rfind('_') + 1)) + "_") {
        reg(ZYDIS_REGISTER_RCX) = {K::Thread};
        reg(ZYDIS_REGISTER_RSP) = {K::Frame, 0};
    }

    // Straight-line, as funcall's tracker walks: code after a ret or jmp starts from the registers at
    // the forward branch that reaches it, so an early return's epilogue does not leak into it.
    bool run() {
        std::map<u32, std::pair<std::array<Val, 16>, std::array<std::array<Val, 2>, 16>>> at_target;
        for (std::size_t i = 0; i < body_.code.size(); ++i) {
            const Decoded& d = body_.code[i];
            const auto category = d.insn.meta.category;
            if (const std::size_t past = text_copy(i); past != 0) {
                i = past - 1;
                continue;
            }
            if (const std::size_t past = accessor_text_copy(i); past != 0) {
                i = past - 1;
                continue;
            }
            if (category == ZYDIS_CATEGORY_COND_BR || category == ZYDIS_CATEGORY_UNCOND_BR) {
                const auto target = body_.branch_target(d);
                if (target && (*target < body_.rva || *target >= body_.rva + body_.bytes.size()))
                    inputs.push_back({calls.size(), {Input::From::Call, *target, 0, {}}});   // a tail jump into another function
                else if (target && *target > body_.rva_of(d))
                    at_target.emplace(*target, std::pair{gpr_, xmm_});
                continue;
            }
            current_ = &d;
            if (!step(d)) return false;
            if (category == ZYDIS_CATEGORY_RET) {
                const auto it = at_target.find(body_.rva_of(d) + d.insn.length);
                if (it != at_target.end()) std::tie(gpr_, xmm_) = it->second;
            }
        }
        return true;
    }

    std::vector<Call> calls;
    bool latched = false;        // thread->spawnedthread = 1
    bool reads_endtime = false;
    bool data_store = false;
    std::vector<std::size_t> foreign_calls;   // calls of other functions, each by the binding calls made before it
    std::vector<std::string_view> accessed;   // the node's own input accessors called; an Expr value indexes it
    std::size_t actor_accessor_calls = 0;     // calls of the node's own actor accessor
    std::size_t actor_accessor_bindings = 0;  // the bindings called before its last call
    std::vector<Lane> lanes;
    std::optional<u32> text_copy_miss;   // an own accessor's text copy whose head matched and whose loop did not
    std::vector<std::pair<std::size_t, Input>> inputs;   // each with the binding calls made before it

    // The inputs taken after `bindings` binding calls and before the next, sorted, each once.
    std::vector<Input> inputs_after(std::size_t bindings) const {
        std::vector<Input> taken;
        for (const auto& [before, input] : inputs) {
            if (before == bindings) taken.push_back(input);
        }
        std::sort(taken.begin(), taken.end());
        taken.erase(std::unique(taken.begin(), taken.end()), taken.end());
        return taken;
    }

private:
    Val& reg(ZydisRegister r) {
        static thread_local Val sink;
        const int i = gpr_index(r);
        if (i < 0) return sink = Val{};
        return gpr_[i];
    }
    static int xmm(ZydisRegister r) {
        return r >= ZYDIS_REGISTER_XMM0 && r <= ZYDIS_REGISTER_XMM15 ? r - ZYDIS_REGISTER_XMM0 : -1;
    }

    // The base a memory operand addresses, with its displacement (and a constant index) folded in;
    // Unknown when not tracked.
    Val address(const ZydisDecodedOperand& m) {
        if (m.type != ZYDIS_OPERAND_TYPE_MEMORY || gpr_index(m.mem.base) < 0) return {};
        i64 index = 0;
        if (m.mem.index != ZYDIS_REGISTER_NONE) {
            const Val i = gpr_index(m.mem.index) < 0 ? Val{} : reg(m.mem.index);
            if (i.k != K::Imm) return {};
            index = i.v * std::max<i64>(m.mem.scale, 1);
        }
        Val b = reg(m.mem.base);
        if (b.k == K::Frame || b.k == K::NodeBuffer) b.v += m.mem.disp.value + index;
        else if (index != 0) return {};
        else if (b.k == K::Thread || b.k == K::Graph || b.k == K::Data || b.k == K::CallData) b.v = m.mem.disp.value;
        else return {};
        return b;
    }

    static bool same_gpr(const ZydisDecodedOperand& op, ZydisRegister r) {
        return is_reg(op) && gpr_index(op.reg.value) >= 0 && gpr_index(op.reg.value) == gpr_index(r);
    }

    // Stock's copy of an image string into a frame buffer, with counter n and index c both zero:
    //   s = text; loop: b = byte [c+s]; if !b leave; ++n; [fp+c+d] = b; ++c;
    //   while n < 3Fh
    // MSVC also reads the text through a register that already holds an image address, the text's own
    // or __ImageBase with the text's offset in the load:
    //   b = byte [c+s+text]
    // Run as its effect: the text's bytes (at most 63) land at fp+d, and n and c hold the count. The
    // terminator stock writes after the loop is an ordinary store through c. Returns the index past
    // the loop, or 0 when the code at i is not this loop.
    std::size_t text_copy(std::size_t i) {
        const auto& code = body_.code;
        const Decoded& first = code[i];
        const ZydisDecodedOperand& src = first.ops[1];
        if (first.insn.mnemonic == ZYDIS_MNEMONIC_LEA && is_reg(first.ops[0]) && src.type == ZYDIS_OPERAND_TYPE_MEMORY &&
            src.mem.base == ZYDIS_REGISTER_RIP) {
            const ZydisRegister s = first.ops[0].reg.value;
            ZyanU64 rva = 0;
            if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&first.insn, &src, body_.rva_of(first), &rva))) return 0;
            std::size_t head = i + 1;   // the loop head, after any alignment padding
            while (head < code.size() && code[head].insn.mnemonic == ZYDIS_MNEMONIC_NOP) ++head;
            return text_loop(head, s, static_cast<i64>(rva), true);
        }
        if (first.insn.mnemonic != ZYDIS_MNEMONIC_MOVZX || src.type != ZYDIS_OPERAND_TYPE_MEMORY) return 0;
        for (const ZydisRegister s : {src.mem.base, src.mem.index}) {
            if (gpr_index(s) >= 0 && reg(s).k == K::ImageAddr) return text_loop(i, s, reg(s).v, false);
        }
        return 0;
    }

    // text_copy's loop at `head`, reading through s, which holds image address `base`: the text is at base,
    // or with `at_base` false at base plus the load's displacement.
    std::size_t text_loop(std::size_t head, ZydisRegister s, i64 base, bool at_base) {
        const auto& code = body_.code;
        if (head + 8 >= code.size()) return 0;
        const Decoded* l = &code[head];
        const ZydisDecodedOperand& in = l[0].ops[1];
        if (l[0].insn.mnemonic != ZYDIS_MNEMONIC_MOVZX || !is_reg(l[0].ops[0]) || in.type != ZYDIS_OPERAND_TYPE_MEMORY ||
            in.size != 8 || (at_base && in.mem.disp.value != 0) || in.mem.scale > 1)
            return 0;
        const ZydisRegister b = l[0].ops[0].reg.value;
        ZydisRegister c;
        if (gpr_index(in.mem.base) == gpr_index(s)) c = in.mem.index;
        else if (gpr_index(in.mem.index) == gpr_index(s)) c = in.mem.base;
        else return 0;
        const ZydisDecodedOperand& out = l[4].ops[0];
        const Val fp = out.type == ZYDIS_OPERAND_TYPE_MEMORY && gpr_index(out.mem.base) >= 0 ? reg(out.mem.base) : Val{};
        const u32 loop = body_.rva_of(l[0]);
        const u32 exit = body_.rva_of(code[head + 8]);
        if (gpr_index(c) < 0 || l[1].insn.mnemonic != ZYDIS_MNEMONIC_TEST || !same_gpr(l[1].ops[0], b) || !same_gpr(l[1].ops[1], b) ||
            l[2].insn.mnemonic != ZYDIS_MNEMONIC_JZ || body_.branch_target(l[2]) != exit ||
            l[3].insn.mnemonic != ZYDIS_MNEMONIC_INC || !is_reg(l[3].ops[0]) ||
            l[4].insn.mnemonic != ZYDIS_MNEMONIC_MOV || out.size != 8 || fp.k != K::Frame || gpr_index(out.mem.index) != gpr_index(c) ||
            out.mem.scale > 1 || !same_gpr(l[4].ops[1], b) ||
            l[5].insn.mnemonic != ZYDIS_MNEMONIC_INC || !same_gpr(l[5].ops[0], c) ||
            l[6].insn.mnemonic != ZYDIS_MNEMONIC_CMP || !same_gpr(l[6].ops[0], l[3].ops[0].reg.value) || !is_imm(l[6].ops[1]) ||
            l[7].insn.mnemonic != ZYDIS_MNEMONIC_JB || body_.branch_target(l[7]) != loop)
            return 0;
        const ZydisRegister n = l[3].ops[0].reg.value;
        if (l[6].ops[1].imm.value.u != static_cast<u64>(kTextLimit) || reg(n) != Val{K::Imm, 0} || reg(c) != Val{K::Imm, 0} ||
            gpr_index(n) == gpr_index(c) || gpr_index(b) == gpr_index(s))
            return 0;
        const i64 rva = base + (at_base ? 0 : in.mem.disp.value);
        const auto image = rva >= 0 && rva <= 0xFFFFFFFFll ? body_.index.module.bytes_at_rva(static_cast<u32>(rva)) : std::nullopt;
        if (!image) return 0;
        std::string text;
        while (text.size() < static_cast<std::size_t>(kTextLimit) && text.size() < image->size() && (*image)[text.size()] != 0)
            text += static_cast<char>((*image)[text.size()]);
        if (text.size() < static_cast<std::size_t>(kTextLimit) && text.size() == image->size()) return 0;   // ran off the section
        const i64 at = fp.v + out.mem.disp.value;
        for (std::size_t k = 0; k < text.size(); ++k) put(frame_, at + static_cast<i64>(k), {K::Imm, static_cast<u8>(text[k])}, 1);
        reg(n) = reg(c) = {K::Imm, static_cast<i64>(text.size())};
        reg(b) = {};
        if (at_base) reg(s) = {};
        texts_[at] = std::move(text);
        return head + 8;
    }

    // Stock's copy of the text an own accessor returned (rax points at it) into a frame buffer, as
    // CFixedStringT<64> assigns, with counter n zero:
    //   if fp+d == rax skip; q = fp+d - rax; loop: b = byte [rax]; if !b leave;
    //   ++n; [q+rax] = b; ++rax; while n < 3Fh; then byte [fp'+n+d'] = 0
    // Where MSVC holds zero in a register z, n is reset from z before q is formed and the terminator is z's byte.
    // Run as its effect: the 64-byte buffer at fp+d holds that accessor's value. Returns the index past
    // the copy, or 0 when the code at i is not this copy.
    std::size_t accessor_text_copy(std::size_t i) {
        const auto& code = body_.code;
        if (i + 5 >= code.size()) return 0;
        const Decoded& lea = code[i];
        if (lea.insn.mnemonic != ZYDIS_MNEMONIC_LEA || !is_reg(lea.ops[0]) || lea.ops[0].size != 64) return 0;
        const Val buffer = address(lea.ops[1]);
        const Val value = reg(ZYDIS_REGISTER_RAX);
        if (buffer.k != K::Frame || value.k != K::Expr) return 0;
        const Decoded& cmp = code[i + 1];
        const Decoded& same = code[i + 2];
        const Decoded& lea_q = code[i + 3];
        const bool zero_registers = !lift_kind_off("ext_text_copy_zero_register");
        const auto held_zero = [&](const ZydisDecodedOperand& op) {
            return zero_registers && is_reg(op) && gpr_index(op.reg.value) >= 0 &&
                   (lift_kind_off("ext_text_copy_zero_is_tracked") || reg(op.reg.value) == Val{K::Imm, 0});
        };
        const Decoded& reset = code[i + 4];
        const bool resets = reset.insn.mnemonic == ZYDIS_MNEMONIC_MOV && is_reg(reset.ops[0]) && gpr_index(reset.ops[0].reg.value) >= 0 &&
                            held_zero(reset.ops[1]);
        const Decoded& sub = code[i + (resets ? 5 : 4)];
        if (cmp.insn.mnemonic != ZYDIS_MNEMONIC_CMP || !same_gpr(cmp.ops[0], lea.ops[0].reg.value) || !same_gpr(cmp.ops[1], ZYDIS_REGISTER_RAX) ||
            same.insn.mnemonic != ZYDIS_MNEMONIC_JZ)
            return 0;
        text_copy_miss = body_.rva_of(lea);   // the copy's head: a refusal names it until the whole copy is read
        if (lea_q.insn.mnemonic != ZYDIS_MNEMONIC_LEA || !is_reg(lea_q.ops[0]) ||
            !(address(lea_q.ops[1]) == buffer) || sub.insn.mnemonic != ZYDIS_MNEMONIC_SUB || !same_gpr(sub.ops[0], lea_q.ops[0].reg.value) ||
            !same_gpr(sub.ops[1], ZYDIS_REGISTER_RAX))
            return 0;
        const ZydisRegister q = lea_q.ops[0].reg.value;
        std::size_t head = i + (resets ? 6 : 5);
        while (head < code.size() && code[head].insn.mnemonic == ZYDIS_MNEMONIC_NOP) ++head;
        if (head + 10 > code.size()) return 0;
        const Decoded* l = &code[head];
        const ZydisDecodedOperand& in = l[0].ops[1];
        const ZydisDecodedOperand& out = l[4].ops[0];
        const ZydisDecodedOperand& end = l[9].ops[0];
        if (l[0].insn.mnemonic != ZYDIS_MNEMONIC_MOVZX || !is_reg(l[0].ops[0]) || in.type != ZYDIS_OPERAND_TYPE_MEMORY || in.size != 8 ||
            gpr_index(in.mem.base) != gpr_index(ZYDIS_REGISTER_RAX) || in.mem.index != ZYDIS_REGISTER_NONE || in.mem.disp.value != 0)
            return 0;
        const ZydisRegister b = l[0].ops[0].reg.value;
        const u32 exit = body_.rva_of(l[8]);
        const bool store_through_q = out.type == ZYDIS_OPERAND_TYPE_MEMORY && out.size == 8 && out.mem.disp.value == 0 && out.mem.scale <= 1 &&
                                     ((gpr_index(out.mem.base) == gpr_index(q) && gpr_index(out.mem.index) == gpr_index(ZYDIS_REGISTER_RAX)) ||
                                      (gpr_index(out.mem.index) == gpr_index(q) && gpr_index(out.mem.base) == gpr_index(ZYDIS_REGISTER_RAX)));
        if (l[1].insn.mnemonic != ZYDIS_MNEMONIC_TEST || !same_gpr(l[1].ops[0], b) || !same_gpr(l[1].ops[1], b) ||
            l[2].insn.mnemonic != ZYDIS_MNEMONIC_JZ || body_.branch_target(l[2]) != exit ||
            l[3].insn.mnemonic != ZYDIS_MNEMONIC_INC || !is_reg(l[3].ops[0]) ||
            l[4].insn.mnemonic != ZYDIS_MNEMONIC_MOV || !store_through_q || !same_gpr(l[4].ops[1], b) ||
            l[5].insn.mnemonic != ZYDIS_MNEMONIC_INC || !same_gpr(l[5].ops[0], ZYDIS_REGISTER_RAX) ||
            l[6].insn.mnemonic != ZYDIS_MNEMONIC_CMP || !same_gpr(l[6].ops[0], l[3].ops[0].reg.value) || !is_imm(l[6].ops[1]) ||
            l[6].ops[1].imm.value.u != static_cast<u64>(kTextLimit) || l[7].insn.mnemonic != ZYDIS_MNEMONIC_JB ||
            body_.branch_target(l[7]) != body_.rva_of(l[0]))
            return 0;
        const ZydisRegister n = l[3].ops[0].reg.value;
        // a register the copy itself writes no longer holds what the walk tracked before it
        const auto copy_writes = [&](ZydisRegister r) {
            for (const ZydisRegister used : {lea.ops[0].reg.value, q, b, n, ZYDIS_REGISTER_RAX}) {
                if (gpr_index(r) == gpr_index(used)) return true;
            }
            return false;
        };
        const bool counts_from_zero = resets ? same_gpr(reset.ops[0], n) && gpr_index(n) != gpr_index(q) &&
                                                   gpr_index(n) != gpr_index(ZYDIS_REGISTER_RAX) && !copy_writes(reset.ops[1].reg.value)
                                             : reg(n) == Val{K::Imm, 0};
        const bool ends_with_zero = (is_imm(l[9].ops[1]) && l[9].ops[1].imm.value.u == 0) ||
                                    (held_zero(l[9].ops[1]) && !copy_writes(l[9].ops[1].reg.value));
        if (!counts_from_zero || l[8].insn.mnemonic != ZYDIS_MNEMONIC_MOV || !same_gpr(l[8].ops[0], ZYDIS_REGISTER_RAX) ||
            !same_gpr(l[8].ops[1], n) || l[9].insn.mnemonic != ZYDIS_MNEMONIC_MOV || end.type != ZYDIS_OPERAND_TYPE_MEMORY ||
            end.size != 8 || end.mem.scale > 1 || !ends_with_zero)
            return 0;
        // the terminator lands at the buffer plus the count: fp' + rax + d' with fp' + d' the buffer
        const ZydisRegister fp = gpr_index(end.mem.index) == gpr_index(ZYDIS_REGISTER_RAX) ? end.mem.base
                               : gpr_index(end.mem.base) == gpr_index(ZYDIS_REGISTER_RAX) ? end.mem.index : ZYDIS_REGISTER_NONE;
        const Val at = gpr_index(fp) >= 0 ? reg(fp) : Val{};
        if (at.k != K::Frame || at.v + end.mem.disp.value != buffer.v || body_.branch_target(same) != body_.rva_of(l[9]) + l[9].insn.length)
            return 0;
        put(frame_, buffer.v, {K::Expr, value.v}, kTextLimit + 1);
        frame_width_[buffer.v] = kTextLimit + 1;
        texts_.erase(buffer.v);
        for (const ZydisRegister r : {lea.ops[0].reg.value, q, b, n, ZYDIS_REGISTER_RAX}) reg(r) = {};
        text_copy_miss.reset();
        return head + 10;
    }

    // The text copied at a frame offset, while every byte and the terminator after it are still there.
    std::optional<std::string> text_at(i64 at) const {
        const auto it = texts_.find(at);
        if (it == texts_.end()) return std::nullopt;
        const std::string& t = it->second;
        for (std::size_t k = 0; k <= t.size(); ++k) {
            const Val byte = get(frame_, at + static_cast<i64>(k), 1);
            if (byte != Val{K::Imm, k < t.size() ? static_cast<u8>(t[k]) : 0}) return std::nullopt;
        }
        return t;
    }

    using Memory = std::map<i64, Val>;   // offset -> a constant byte (width 1) or a symbolic 8-byte cell

    static void put(Memory& m, i64 at, const Val& v, u8 width) {
        for (auto it = m.lower_bound(at - 7); it != m.end() && it->first < at + width;) {
            const i64 end = it->first + std::max<i64>(it->second.width, 1);
            it = end > at ? m.erase(it) : std::next(it);
        }
        if (v.k == K::Imm) {
            for (u8 i = 0; i < width; ++i) m[at + i] = {K::Imm, static_cast<i64>(static_cast<u64>(v.v) >> (8 * i) & 0xFF), 1};
        } else if (v.k == K::OutSpan) {
            if (v.width == width) {
                for (u8 i = 0; i < width; ++i) m[at + i] = {K::OutByte, v.v + i, 1};
            }
        } else if ((width == 8 && v.k != K::Unknown && v.k != K::ImageAddr) || v.k == K::Expr || (v.k == K::ExprLane && width == kLaneBytes) || ((v.k == K::DataCell || v.k == K::Param) && v.width == width)) {
            m[at] = Val{v.k, v.v, width};   // an accessor's value keeps its width: a float or a bool argument
        }
    }

    static Val get(const Memory& m, i64 at, u8 width) {
        if (const auto it = m.find(at); it != m.end() && it->second.k == K::OutByte) {
            for (u8 i = 1; i < width; ++i) {
                const auto next = m.find(at + i);
                if (next == m.end() || next->second.k != K::OutByte || next->second.v != it->second.v + i) return {};
            }
            return {K::OutSpan, it->second.v, width};
        }
        if (const auto it = m.find(at); it != m.end() && it->second.k != K::Imm) {
            return it->second.width == width ? Val{it->second.k, it->second.v} : Val{};
        }
        u64 bits = 0;
        for (u8 i = 0; i < width; ++i) {
            const auto it = m.find(at + i);
            if (it == m.end() || it->second.k != K::Imm) return {};
            bits |= static_cast<u64>(it->second.v) << (8 * i);
        }
        return {K::Imm, static_cast<i64>(bits)};
    }

    Val load(const Val& at, u8 width = 8) {
        switch (at.k) {
        case K::Frame: return get(frame_, at.v, width);
        case K::NodeBuffer: return get(nb_, at.v, width);
        case K::Thread:
            if (at.v == kThreadGraph) return {K::Graph};
            if (at.v == kThreadNodeBuffer) return {K::NodeBuffer, 0};
            if (at.v == kThreadCallData) return {K::CallData};
            reads_endtime |= at.v == kThreadEndTime;
            return {};
        case K::Graph: return at.v == kGraphData ? Val{K::Data} : Val{};
        case K::Data: return {K::DataCell, at.v};
        case K::CallData: return {K::Param, at.v};
        default: return {};
        }
    }

    void store(const Val& at, Val value, u8 width) {
        if (at.k == K::Frame) {
            put(frame_, at.v, value, width), frame_width_[at.v] = width;
            stored_after_[at.v] = calls.size();
            if (current_ != nullptr) frame_store_rva_[at.v] = body_.rva_of(*current_);
        } else if (at.k == K::NodeBuffer) put(nb_, at.v, value, width);
        else if (at.k == K::Thread && at.v == kThreadSpawned) latched |= value.k == K::Imm && value.v == 1;
        else if (at.k == K::Data) data_store = true;
    }

    bool step(const Decoded& d) {
        const ZydisDecodedOperand& a = d.ops[0];
        const ZydisDecodedOperand& b = d.ops[1];
        const u8 width = static_cast<u8>(a.size / 8);
        for (u8 k = 0; k < d.insn.operand_count_visible && d.insn.mnemonic != ZYDIS_MNEMONIC_LEA; ++k) {
            if (d.ops[k].type != ZYDIS_OPERAND_TYPE_MEMORY || !(d.ops[k].actions & ZYDIS_OPERAND_ACTION_MASK_READ)) continue;
            const Val at = address(d.ops[k]);
            if (at.k == K::Data || at.k == K::CallData)
                inputs.push_back({calls.size(), {at.k == K::Data ? Input::From::Data : Input::From::Param, at.v, static_cast<u8>(d.ops[k].size / 8), {}}});
        }
        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_PUSH: reg(ZYDIS_REGISTER_RSP).v -= 8; return true;
        case ZYDIS_MNEMONIC_POP: reg(ZYDIS_REGISTER_RSP).v += 8; if (is_reg(a)) reg(a.reg.value) = {}; return true;
        case ZYDIS_MNEMONIC_CALL: return call(d);
        case ZYDIS_MNEMONIC_LEA:
            if (is_reg(a)) {
                const Val at = address(b);
                reg(a.reg.value) = at.k == K::Frame || at.k == K::NodeBuffer ? at
                                   : at.k == K::Data                       ? Val{K::DataAddr, at.v}
                                                                           : Val{};
                ZyanU64 rva = 0;
                if (b.type == ZYDIS_OPERAND_TYPE_MEMORY && b.mem.base == ZYDIS_REGISTER_RIP && a.size == 64 &&
                    ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&d.insn, &b, body_.rva_of(d), &rva)) && !lift_kind_off("ext_text_image_address"))
                    reg(a.reg.value) = {K::ImageAddr, static_cast<i64>(rva)};
            }
            return true;
        case ZYDIS_MNEMONIC_MOV:
        case ZYDIS_MNEMONIC_MOVSD:
        case ZYDIS_MNEMONIC_MOVUPS:
        case ZYDIS_MNEMONIC_MOVAPS:
        case ZYDIS_MNEMONIC_MOVAPD:
        case ZYDIS_MNEMONIC_MOVDQU:
        case ZYDIS_MNEMONIC_MOVDQA:
        case ZYDIS_MNEMONIC_MOVQ:
        case ZYDIS_MNEMONIC_MOVSS:
        case ZYDIS_MNEMONIC_MOVD: return move(a, b, width);
        case ZYDIS_MNEMONIC_MOVZX:
            if (is_reg(a) && xmm(a.reg.value) < 0 && b.type == ZYDIS_OPERAND_TYPE_MEMORY) {
                reg(a.reg.value) = narrow_cell(b, load(address(b), static_cast<u8>(b.size / 8)));
                return true;
            }
            break;
        case ZYDIS_MNEMONIC_XORPS:
        case ZYDIS_MNEMONIC_XORPD:
        case ZYDIS_MNEMONIC_PXOR:
            if (is_reg(a) && is_reg(b) && a.reg.value == b.reg.value && xmm(a.reg.value) >= 0) {
                xmm_[xmm(a.reg.value)] = {Val{K::Imm, 0}, Val{K::Imm, 0}};
                return true;
            }
            break;
        case ZYDIS_MNEMONIC_UNPCKHPD:
            if (xmm(a.reg.value) >= 0 && is_reg(b) && xmm(b.reg.value) >= 0) {
                auto& x = xmm_[xmm(a.reg.value)];
                x = {x[1], xmm_[xmm(b.reg.value)][1]};
                return true;
            }
            return false;
        case ZYDIS_MNEMONIC_PSRLDQ:
            // the high half shifted down (`psrldq xmm0, 8`): an actor's second word stored from its xmm copy
            if (is_reg(a) && xmm(a.reg.value) >= 0 && is_imm(b) && b.imm.value.u == 8 && !lift_kind_off("ext_xmm_high_half")) {
                auto& x = xmm_[xmm(a.reg.value)];
                x = {x[1], Val{K::Imm, 0}};
                return true;
            }
            break;
        case ZYDIS_MNEMONIC_OR:
            if (is_reg(a) && is_imm(b) && masked(b.imm.value.u, a.size) == masked(~u64{0}, a.size)) {
                reg(a.reg.value) = {K::Imm, -1};
                return true;
            }
            if (is_reg(a) && is_reg(b) && a.size == 64 && reg(b.reg.value) == Val{K::Imm, -1}) {
                reg(a.reg.value) = {K::Imm, -1};
                return true;
            }
            break;
        case ZYDIS_MNEMONIC_XOR:
            if (is_reg(a) && is_reg(b) && a.reg.value == b.reg.value) {
                if (xmm(a.reg.value) >= 0) xmm_[xmm(a.reg.value)] = {Val{K::Imm, 0}, Val{K::Imm, 0}};
                else reg(a.reg.value) = {K::Imm, 0};
                return true;
            }
            break;
        case ZYDIS_MNEMONIC_SUB:
        case ZYDIS_MNEMONIC_ADD:
            if (is_reg(a) && a.reg.value == ZYDIS_REGISTER_RSP && is_imm(b)) {
                const i64 n = static_cast<i64>(b.imm.value.u);
                reg(a.reg.value).v += d.insn.mnemonic == ZYDIS_MNEMONIC_SUB ? -n : n;
                return true;
            }
            // the graph data's address stepped to a variable's (the pointer at graph+68h plus 38h; +80h is written as minus -80h)
            if ((d.insn.mnemonic == ZYDIS_MNEMONIC_ADD || !lift_kind_off("ext_output_sub_address")) && is_reg(a) && a.size == 64 && is_imm(b) &&
                reg(a.reg.value) == Val{K::Data}) {
                reg(a.reg.value) = {K::DataAddr, d.insn.mnemonic == ZYDIS_MNEMONIC_SUB ? -b.imm.value.s : b.imm.value.s};
                return true;
            }
            break;
        default: break;
        }
        // Anything else may write its first operand: forget a written register; a write to memory the
        // walk tracks is a shape it does not read.
        if (a.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) {
            if (is_reg(a)) {
                if (xmm(a.reg.value) >= 0) xmm_[xmm(a.reg.value)] = {};
                else reg(a.reg.value) = {};
            } else if (a.type == ZYDIS_OPERAND_TYPE_MEMORY) {
                const Val at = address(a);
                if (at.k == K::Data) data_store = true;
                if (at.k == K::Thread && at.v == kThreadSpawned) return false;
                if (at.k == K::Frame) put(frame_, at.v, {}, static_cast<u8>(a.size / 8));
                if (at.k == K::NodeBuffer) put(nb_, at.v, {}, static_cast<u8>(a.size / 8));
            }
        }
        return true;
    }

    // A graph variable or function parameter read into a narrow register keeps the bytes it read, so a
    // copy of a 1- or 4-byte one through a frame slot reads as that value; any other narrow value is not tracked.
    static Val narrow_cell(const ZydisDecodedOperand& source, const Val& v) {
        if (source.type != ZYDIS_OPERAND_TYPE_MEMORY || (v.k != K::DataCell && v.k != K::Param) || source.size >= 64) return {};
        return {v.k, v.v, static_cast<u8>(source.size / 8)};
    }

    bool move(const ZydisDecodedOperand& a, const ZydisDecodedOperand& b, u8 width) {
        const int xa = is_reg(a) ? xmm(a.reg.value) : -1;
        const int xb = is_reg(b) ? xmm(b.reg.value) : -1;
        if (is_reg(a) && xa < 0) {   // general register destination
            Val v;
            if (is_imm(b)) v = {K::Imm, static_cast<i64>(masked(b.imm.value.u, a.size))};
            else if (is_reg(b) && xb < 0) v = reg(b.reg.value);
            else if (b.type == ZYDIS_OPERAND_TYPE_MEMORY) v = load(address(b), static_cast<u8>(b.size / 8));
            if (a.size != 64 && v.k != K::Imm && !(v.k == K::OutSpan && v.width * 8 == a.size)) v = narrow_cell(b, v);
            ZyanU64 rva = 0;
            if (b.type == ZYDIS_OPERAND_TYPE_MEMORY && b.mem.base == ZYDIS_REGISTER_RIP && a.size == 32 &&
                ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&current_->insn, &b, body_.rva_of(*current_), &rva)))
                v = {K::ImageCell, static_cast<i64>(rva)};
            reg(a.reg.value) = v;
            return true;
        }
        if (xa >= 0) {   // xmm destination: track both 8-byte halves
            std::array<Val, 2> v{};
            if (xb >= 0) v = xmm_[xb];
            else if (b.type == ZYDIS_OPERAND_TYPE_MEMORY && b.mem.base == ZYDIS_REGISTER_RIP && b.size <= 64) {
                // a constant from the module's own image
                ZyanU64 rva = 0;
                const auto bytes = ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&current_->insn, &b, body_.rva_of(*current_), &rva))
                                       ? body_.index.module.bytes_at_rva(static_cast<u32>(rva))
                                       : std::nullopt;
                if (bytes && bytes->size() >= b.size / 8) {
                    u64 bits = 0;
                    std::memcpy(&bits, bytes->data(), b.size / 8);
                    v = {Val{K::Imm, static_cast<i64>(bits)}, Val{K::Imm, 0}};
                }
            } else if (b.type == ZYDIS_OPERAND_TYPE_MEMORY) {
                const Val at = address(b);
                v[0] = load(at, static_cast<u8>(std::min<u16>(b.size, 64) / 8));
                if (b.size < 64 && (v[0].k == K::DataCell || v[0].k == K::Param)) v[0] = narrow_cell(b, v[0]);
                if (b.size == 128) {
                    Val hi = at;
                    hi.v += 8;
                    v[1] = at.k == K::Unknown ? Val{} : load(hi);
                } else {
                    v[1] = {K::Imm, 0};
                }
            }
            xmm_[xa] = v;
            return true;
        }
        if (a.type != ZYDIS_OPERAND_TYPE_MEMORY) return false;
        const Val at = address(a);
        if (xb >= 0) {
            store(at, xmm_[xb][0], static_cast<u8>(std::min<u16>(a.size, 64) / 8));
            if (a.size == 128) {
                Val hi = at;
                hi.v += 8;
                if (at.k != K::Unknown) store(hi, xmm_[xb][1], 8);
            }
            return true;
        }
        Val v;
        if (is_imm(b)) v = {K::Imm, static_cast<i64>(masked(b.imm.value.u, a.size))};
        else if (is_reg(b)) v = reg(b.reg.value);
        store(at, v, width);
        return true;
    }

    // Another node's accessor inlined: `CLASS::function__(thread, buffer, inputs, get)` evaluates that node
    // into a frame buffer, then each `CLASS::output_<port>_<lane>_func(buffer, <its _offset>, out)` copies
    // one float lane to the frame. False for any other call into the class.
    bool engine_call(std::string_view name) {
        const std::size_t sep = name.find("::");
        const std::string_view cls = name.substr(0, sep), member = name.substr(sep + 2);
        if (member == "function__") {
            if (reg(ZYDIS_REGISTER_RCX).k != K::Thread || reg(ZYDIS_REGISTER_RDX).k != K::Frame) return false;
            evals_.emplace_back(cls, reg(ZYDIS_REGISTER_RDX));
            eval_bindings_.push_back(calls.size());
            return true;
        }
        constexpr std::string_view prefix = "output_", suffix = "_func";
        if (!member.starts_with(prefix) || !member.ends_with(suffix) || member.size() < prefix.size() + 3 + suffix.size()) return false;
        const std::string_view getter = member.substr(0, member.size() - suffix.size());   // output_<port>_<lane> or output_<port>
        const char lane = getter.back();
        const bool lane_getter = getter[getter.size() - 2] == '_' && (lane == 'x' || lane == 'y' || lane == 'z' || lane == 'w');
        if (!lane_getter && lift_kind_off("ext_arg_inlined_actor")) return false;
        const auto offset = body_.index.module.data_symbols().find(std::string(cls) + "::" + std::string(getter) + "_offset");
        const Val out = reg(ZYDIS_REGISTER_R8);
        if (evals_.empty() || evals_.back().first != cls || !(evals_.back().second == reg(ZYDIS_REGISTER_RCX)) || out.k != K::Frame ||
            offset == body_.index.module.data_symbols().end() || reg(ZYDIS_REGISTER_RDX) != Val{K::ImageCell, static_cast<i64>(offset->second)})
            return false;
        if (lane_getter) {
            lanes.push_back({cls, getter.substr(prefix.size(), getter.size() - prefix.size() - 2), lane, evals_.size() - 1});
            store(out, {K::OutSpan, static_cast<i64>((lanes.size() - 1) * kLaneBytes), kLaneBytes}, kLaneBytes);
            return true;
        }
        // the whole output copied to the frame: held as an actor's three words, which only an argument whose
        // kept params accessor is 24 bytes passes on
        if (eval_bindings_.back() != calls.size()) return false;
        lanes.push_back({cls, getter.substr(prefix.size()), 0, evals_.size() - 1, calls.size()});
        const i64 first = static_cast<i64>(lanes.size() - 1) * kActorWords;
        for (i64 k = 0; k < kActorWords; ++k) store(Val{K::Frame, out.v + 8 * k}, {K::OutWord, first + k}, 8);
        return true;
    }

    // The whole lanes laid end to end from frame offset `at`.
    std::vector<std::size_t> lanes_at(i64 at) const {
        std::vector<std::size_t> found;
        for (;; at += kLaneBytes) {
            const Val v = get(frame_, at, kLaneBytes);
            if (v.k != K::OutSpan || v.v % kLaneBytes != 0) return found;
            found.push_back(static_cast<std::size_t>(v.v / kLaneBytes));
        }
    }

    bool call(const Decoded& d) {
        const auto names = body_.call_symbols(d);
        std::string_view binding, input, engine;
        for (const std::string_view n : names) {
            if (n == "write_log" && !lift_kind_off("ext_trace")) {   // the node's trace, which the data lift carries
                forget_volatile();
                return true;
            }
            if (n.starts_with(kExternal)) binding = n.substr(kExternal.size());
            else if (n.starts_with(kCue)) binding = n.substr(kCue.size());
            else if (n.starts_with(own_accessor_)) input = n.substr(own_accessor_.size());
            else if (const std::size_t sep = n.find("::"); sep != std::string_view::npos && sep > 0 && n[0] >= 'A' && n[0] <= 'Z') engine = n;
        }
        Val result{K::CallResult, static_cast<i64>(calls.size() + 1)};
        if (input == "actor" && reg(ZYDIS_REGISTER_RCX).k == K::Frame && !lift_kind_off("ext_actor_accessor")) {
            // the node's own actor accessor: its 24 bytes come back through the buffer rcx points at
            result = reg(ZYDIS_REGISTER_RCX);
            for (i64 k = 0; k < kActorWords; ++k) store(Val{K::Frame, result.v + 8 * k}, {K::ActorWord, k}, 8);
            ++actor_accessor_calls;
            actor_accessor_bindings = calls.size();
        } else if (is_vector_input(input) && reg(ZYDIS_REGISTER_RCX).k == K::Frame && !lift_kind_off("ext_vector_accessor")) {
            // the node's own accessor of a vector argument: its floats come back through the buffer rcx points at
            result = reg(ZYDIS_REGISTER_RCX);
            const i64 first = static_cast<i64>(accessed.size()) * kVectorLanes;
            for (i64 k = 0; k < kVectorLanes; ++k) store(Val{K::Frame, result.v + kLaneBytes * k}, {K::ExprLane, first + k}, kLaneBytes);
            accessed.push_back(input);
        } else if (!input.empty()) {
            // the node's own accessor: an argument a setparam passes, returned in rax or xmm0
            result = {K::Expr, static_cast<i64>(accessed.size())};
            accessed.push_back(input);
        } else if (binding.empty() && !engine.empty() && !lift_kind_off("ext_arg_inlined_output")) {
            if (!engine_call(engine)) foreign_calls.push_back(calls.size());
            inputs.push_back({calls.size(), {Input::From::Call, 0, 0, names.front()}});
        } else if (binding.empty()) {
            const auto target = body_.branch_target(d);
            foreign_calls.push_back(calls.size());
            inputs.push_back({calls.size(), {Input::From::Call, target.value_or(0), 0, target || names.empty() ? std::string_view() : names.front()}});
        } else {
            Call c;
            c.name = binding;
            c.rcx = reg(ZYDIS_REGISTER_RCX);
            c.r8 = reg(ZYDIS_REGISTER_R8);
            c.r9 = reg(ZYDIS_REGISTER_R9);
            const Val actor = reg(ZYDIS_REGISTER_RDX);
            for (int i = 0; i < 3; ++i) {
                if (actor.k == K::Frame) c.actor[i] = load(Val{K::Frame, actor.v + 8 * i});
                const i64 at = reg(ZYDIS_REGISTER_RSP).v + 0x20 + 8 * i;
                const auto w = frame_width_.find(at);   // a bool argument is a byte store
                c.stack[i] = load(Val{K::Frame, at}, w == frame_width_.end() ? 8 : w->second);
            }
            if (c.stack[0].k == K::Frame) {
                c.text = text_at(c.stack[0].v);
                const auto w = frame_width_.find(c.stack[0].v);
                c.stack0_target = load(c.stack[0], w == frame_width_.end() ? 8 : w->second);
                c.stack0_target.width = w == frame_width_.end() ? 0 : w->second;
                for (int i = 0; i < 3; ++i) c.stack0_words[i] = get(frame_, c.stack[0].v + 8 * i, 8);
                for (int i = 0; i < 4; ++i) c.stack0_floats[i] = get(frame_, c.stack[0].v + 4 * i, 4);
                c.stack0_lanes = lanes_at(c.stack[0].v);
            }
            if (c.stack[0].k == K::Frame) c.constant_lanes = constant_lanes_since_last_binding(c.stack[0].v);
            calls.push_back(c);
            // reserveslot writes the slot through its last argument
            if (binding == "reserveslot" && c.stack[2].k == K::Frame) put(frame_, c.stack[2].v, kSlot, 8);
        }
        forget_volatile();
        reg(ZYDIS_REGISTER_RAX) = result;
        if (result.k == K::Expr) xmm_[0][0] = result;
        return true;
    }

    void forget_volatile() {
        for (ZydisRegister r : {ZYDIS_REGISTER_RAX, ZYDIS_REGISTER_RCX, ZYDIS_REGISTER_RDX, ZYDIS_REGISTER_R8, ZYDIS_REGISTER_R9,
                                ZYDIS_REGISTER_R10, ZYDIS_REGISTER_R11})
            reg(r) = {};
        for (int i = 0; i < 6; ++i) xmm_[i] = {};
    }

    // The constant floats laid end to end from frame offset `at`, all stored since the last binding call.
    std::vector<u64> constant_lanes_since_last_binding(i64 at) const {
        std::vector<u64> found;
        for (; found.size() < static_cast<std::size_t>(kVectorLanes); at += kLaneBytes) {
            const Val v = get(frame_, at, kLaneBytes);
            const auto stored = stored_after_.upper_bound(at);
            if (v.k != K::Imm || stored == stored_after_.begin() || std::prev(stored)->second != calls.size()) return found;
            found.push_back(static_cast<u64>(v.v));
        }
        return found;
    }

    const BodyCtx&                   body_;
    const std::string                own_accessor_;   // `expression_<id>_`
    const Decoded*                   current_ = nullptr;
    std::array<Val, 16>              gpr_{};
    std::array<std::array<Val, 2>, 16> xmm_{};
    Memory                           frame_, nb_;
    std::map<i64, u8>                frame_width_;   // the width last stored at each frame offset
    std::map<i64, std::size_t>       stored_after_;  // the binding calls made before the last store at each frame offset
    std::map<i64, u32>               frame_store_rva_;   // the instruction that last stored at each frame offset
    std::map<i64, std::string>       texts_;         // frame offset -> the text text_copy left there
    std::vector<std::pair<std::string_view, Val>> evals_;   // each inlined function__: its class and output buffer
    std::vector<std::size_t>         eval_bindings_;   // the binding calls made before each of evals_

public:
    std::optional<u32> last_store(i64 at) const {
        const auto it = frame_store_rva_.find(at);
        return it == frame_store_rva_.end() ? std::nullopt : std::optional<u32>{it->second};
    }
};

// The input of the node's params accessor for argument k (`params_<k>_<word>value`) when the image keeps
// exactly one, of `size` bytes.
std::optional<std::string> kept_params_accessor(const BodyCtx& body, std::size_t k, u32 size) {
    const std::string prefix = "expression_" + std::string(body.fn.substr(body.fn.rfind('_') + 1)) + "_";
    const auto& symbols = body.index.module.symbols();
    std::optional<std::string> found;
    for (const detail::ExternalParamKind& kind : detail::kExternalParamKinds) {
        const std::string input = detail::external_param_input(k, kind);
        if (!symbols.contains(prefix + input) || found == input) continue;
        if (found || kind.size != size) return std::nullopt;
        found = input;
    }
    return found;
}

// The same for a vector argument.
std::optional<std::string> kept_vector_accessor(const BodyCtx& body, std::size_t k) {
    const std::string prefix = "expression_" + std::string(body.fn.substr(body.fn.rfind('_') + 1)) + "_";
    std::optional<std::string> found;
    for (const VarKind kind : {VarKind::Real3, VarKind::Real4, VarKind::Rotation}) {
        const std::string input = detail::vector_param_input(k, kind);
        if (!body.index.module.symbols().contains(prefix + input)) continue;
        if (found) return std::nullopt;
        found = input;
    }
    return found;
}

// What the kept accessor `name` takes in, sorted, each once, when it is code the walk follows to its return
// or its tail jump; nullopt otherwise.
std::optional<std::vector<Input>> accessor_inputs(const BodyCtx& body, const std::string& name) {
    constexpr std::size_t kLongestAccessor = 0x400;
    const auto symbol = body.index.module.symbols().find(name);
    if (symbol == body.index.module.symbols().end()) return std::nullopt;
    const auto image = body.index.module.bytes_at_rva(symbol->second);
    if (!image) return std::nullopt;
    const std::span<const u8> bytes = image->first(std::min(image->size(), kLongestAccessor));
    BodyCtx accessor{body.index, name, 0, symbol->second, bytes, decode(bytes), nullptr};
    // the accessor ends at the first return no forward branch jumps past
    u32 furthest = 0;
    std::size_t last = 0;
    for (; last < accessor.code.size(); ++last) {
        const Decoded& d = accessor.code[last];
        const auto target = d.insn.mnemonic == ZYDIS_MNEMONIC_CALL ? std::nullopt : accessor.branch_target(d);
        const bool ends = accessor.rva_of(d) + d.insn.length > furthest;
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_JMP && ends && target && !body.index.symbols_at(*target).empty()) break;
        if (target) furthest = std::max(furthest, *target);
        if (d.insn.meta.category == ZYDIS_CATEGORY_RET && accessor.rva_of(d) + d.insn.length > furthest) break;
    }
    if (last == accessor.code.size()) return std::nullopt;
    accessor.code.resize(last + 1);
    accessor.bytes = bytes.first(accessor.code.back().offset + accessor.code.back().insn.length);
    Walker w(accessor);
    if (!w.run() || w.data_store) return std::nullopt;
    return w.inputs_after(0);
}

// The first stack argument's buffer holds the 4-byte lanes of the `size`-byte variable at data offset
// `at`, in order: a real2, real3 or real4 copied lane by lane.
bool is_whole_vector(const Call& c, i64 at, std::size_t size) {
    if (size < 8 || size > 16 || size % 4 != 0) return false;
    for (std::size_t k = 0; k < size / 4; ++k) {
        if (!(c.stack0_floats[k] == Val{K::DataCell, at + static_cast<i64>(4 * k)})) return false;
    }
    return true;
}

}  // namespace

// Fills `ext_*` fields when the body is exactly one of stock's two external-call shapes; otherwise
// leaves `out` alone and says why.
bool read_external_call(const BodyCtx& body, FlowNodeRow& out, std::string& why) {
    Walker w(body);
    if (!w.run()) return why = "an instruction the external-call reader does not follow", false;
    if (w.data_store) return why = "a store into graph data", false;
    if (!w.latched || !w.reads_endtime) return why = "no spawnedthread latch or end-time test", false;
    if (w.calls.empty()) return why = "no binding call", false;

    std::vector<std::string_view> order;
    for (const Call& c : w.calls) order.push_back(c.name);
    std::size_t at = 0;
    const auto take = [&](std::string_view name) {
        if (at < order.size() && order[at] == name) return ++at, true;
        return false;
    };
    if (!take("exists") || !take("reserveslot")) return why = "the calls do not start with exists, reserveslot", false;
    const std::size_t first_param = at;
    while (take("setparam")) {}
    const std::size_t params_end = at;
    // the waiting order ends by reading each of the call's outputs back with getparam (9b2b4c74, 4ddac101)
    std::size_t first_output = 0, outputs_end = 0;
    const bool wait = !(take("call") && at == order.size());
    if (wait) {
        at = params_end;
        if (take("shouldownthread") && take("genupdategroup") && take("call") && take("manualupdateupdategroup") &&
            take("sentinelvalue") && take("propagatecues")) {
            first_output = at;
            while (take("getparam")) {}
            outputs_end = at;
        }
        if (first_output == 0 || !take("freeslot") || at != order.size()) return why = "the binding calls are in neither stock order", false;
        if (outputs_end > first_output && lift_kind_off("ext_outputs")) {
            return why = "the wait reads " + std::to_string(outputs_end - first_output) +
                         " call output(s) back with getparam, which the reader does not carry", false;
        }
    }

    const Call& exists = w.calls[0];
    const Call& reserve = w.calls[1];
    const std::array<Val, 3> actor = exists.actor;
    if (exists.r9.k != K::Imm || reserve.r9 != exists.r9) return why = "the function is not a constant", false;
    // the target: a constant, or a whole 8-byte variable the body loads once
    const Val target = exists.r8;
    const auto target_var = target.k == K::DataCell ? body.index.data_variable_at(target.v) : std::nullopt;
    if (target.k != K::Imm && !(target_var && target_var->within == 0 && target_var->var->size == 8))
        return why = "the target is neither a constant nor an 8-byte variable", false;
    const u64 function = static_cast<u64>(exists.r9.v);
    const auto placed = actor[0].k == K::DataCell ? body.index.data_variable_at(actor[0].v) : std::nullopt;
    const bool node_form = actor[0] == Val{K::Imm, -1} && actor[1] == Val{K::Imm, static_cast<i64>(0x0000FFFFFFFFFFFFull)};
    const bool named_node = node_form && actor[2].k == K::Imm;
    // a named node whose id the body loads from a whole 8-byte variable
    const auto node_var = node_form && actor[2].k == K::DataCell && !lift_kind_off("ext_actor_node_var")
                              ? body.index.data_variable_at(actor[2].v)
                              : std::nullopt;
    const bool named_node_var = node_var && node_var->within == 0 && node_var->var->size == 8;
    const bool variable = placed && placed->within == 0 && placed->var->name.starts_with("variable_actor_") &&
                          actor[1] == Val{K::DataCell, actor[0].v + 8} && actor[2] == Val{K::DataCell, actor[0].v + 16};
    // the enclosing function's actor parameter, its three words copied in order, read by the node's kept actor accessor
    const std::string actor_accessor = "expression_" + std::string(body.fn.substr(body.fn.rfind('_') + 1)) + "_actor";
    const bool param_actor = actor[0].k == K::Param && actor[1] == Val{K::Param, actor[0].v + 8} && actor[2] == Val{K::Param, actor[0].v + 16} &&
                           body.index.module.symbols().contains(actor_accessor) && !lift_kind_off("ext_actor_fparam");
    // the node's actor accessor inlined: the three words of one output an engine evaluation copied whole before
    // the first binding; the image keeps the accessor, whose own lift must copy that same output
    const std::optional<std::size_t> actor_output = [&]() -> std::optional<std::size_t> {
        if (actor[0].k != K::OutWord || actor[0].v % kActorWords != 0 || lift_kind_off("ext_actor_output")) return std::nullopt;
        if (actor[1] != Val{K::OutWord, actor[0].v + 1} || actor[2] != Val{K::OutWord, actor[0].v + 2}) return std::nullopt;
        const std::size_t whole = static_cast<std::size_t>(actor[0].v / kActorWords);
        if (whole >= w.lanes.size() || w.lanes[whole].lane != 0 || w.lanes[whole].bindings != 0) return std::nullopt;
        if (!body.index.module.symbols().contains(actor_accessor)) return std::nullopt;
        return whole;
    }();
    // the node's actor accessor called once, its three words passed in order
    const bool own_actor = w.actor_accessor_calls == 1 && w.actor_accessor_bindings == 0 && actor[0] == Val{K::ActorWord, 0} && actor[1] == Val{K::ActorWord, 1} &&
                                actor[2] == Val{K::ActorWord, 2};
    // a named node whose id is a parameter of the enclosing function, read by the node's kept actor accessor
    const bool named_node_param = node_form && actor[2].k == K::Param && body.index.module.symbols().contains(actor_accessor) &&
                                  !lift_kind_off("ext_actor_node_fparam");
    if (!named_node && !named_node_var && !named_node_param && !variable && !param_actor && !actor_output && !own_actor)
        return why = "the actor is neither an actor variable, a named node nor the function's actor parameter", false;
    if (w.actor_accessor_calls != 0 && !own_actor)
        return why = "the node's actor accessor computes something other than the actor the call is passed", false;
    // reserveslot(thread, actor, target, function, release_when_done, flag, &slot): stock's no-wait call lets
    // the engine free the slot; the waiting one frees it itself. The flag is passed on to call as well.
    if (reserve.stack[0] != Val{K::Imm, wait ? 0 : 1} || (reserve.stack[1] != Val{K::Imm, 0} && reserve.stack[1] != Val{K::Imm, 1})) {
        return why = "reserveslot's flags are not stock's", false;
    }
    const Val flag = reserve.stack[1];
    const Val slot = kSlot;
    for (const Call& c : w.calls) {
        if (c.rcx.k != K::Thread) return why = "a binding is not passed the thread", false;
        if (c.actor != actor) return why = "the bindings are passed different actors", false;
        if (!(c.r8 == target)) return why = "the bindings are passed different targets", false;
        const bool takes_slot = c.name == "call" || c.name == "freeslot" || c.name == "sentinelvalue" || c.name == "propagatecues";
        if ((takes_slot && !(c.r9 == slot)) || (c.name == "setparam" && !(c.stack[1] == slot)) || (c.name == "getparam" && !(c.stack[0] == slot))) {
            return why = "a binding is not passed the reserved slot", false;
        }
        if (c.name == "call" && (!(c.stack[1] == flag) || (!wait && !(c.stack[0] == Val{K::Imm, -1})))) {
            return why = "call's update group or flag is not stock's", false;
        }
    }

    // The node's params accessor inlined as code the walk does not follow (a compare, a negation): the
    // argument's buffer holds a value it did not track, the image keeps the accessor, and what the body takes in
    // between the binding before this setparam and it is exactly what the accessor takes in. The accessor's own
    // lift is the argument's value.
    std::set<std::size_t> accounted;   // the binding calls after which every input belongs to one inlined accessor
    std::vector<bool> passed(w.accessed.size());
    const std::string accessor_prefix = "expression_" + std::string(body.fn.substr(body.fn.rfind('_') + 1)) + "_";
    const auto computed_by_kept_accessor = [&](std::size_t i, const Call& c) -> std::optional<std::string> {
        const Val& v = c.stack0_target;
        const bool computed = v.k == K::Unknown || (v.k == K::CallResult && v.v >= 0);
        if (c.stack[0].k != K::Frame || !computed || (v.width != 1 && v.width != 4 && v.width != 8)) return std::nullopt;
        std::optional<std::string> input = kept_params_accessor(body, i - first_param, v.width);
        if (!input || lift_kind_off("ext_param_inlined_accessor")) return std::nullopt;
        const std::size_t since = lift_kind_off("ext_param_inlined_accessor_reads") ? i - 1 : i;
        const auto taken = accessor_inputs(body, accessor_prefix + *input);
        if (!taken || taken->empty() || *taken != w.inputs_after(since)) return std::nullopt;
        accounted.insert(i);
        return input;
    };
    // A vector argument: the node's own accessor called for it, or inlined and kept.
    const auto computed_vector = [&](std::size_t i, const Call& c) -> std::optional<std::string> {
        if (c.stack[0].k != K::Frame) return std::nullopt;
        if (const Val& x = c.stack0_floats[0]; x.k == K::ExprLane && x.v % kVectorLanes == 0) {
            const std::size_t accessor = static_cast<std::size_t>(x.v / kVectorLanes);
            const std::string_view input = w.accessed[accessor];
            for (u32 lane = 1; lane < vector_input_size(input) / kLaneBytes; ++lane) {
                if (c.stack0_floats[lane] != Val{K::ExprLane, x.v + lane}) return std::nullopt;
            }
            passed[accessor] = true;
            return std::string(input);
        }
        const std::optional<std::string> input = kept_vector_accessor(body, i - first_param);
        if (!input || lift_kind_off("ext_vector_accessor")) return std::nullopt;
        const auto taken = accessor_inputs(body, accessor_prefix + *input);
        if (!taken || *taken != w.inputs_after(i)) return std::nullopt;
        accounted.insert(i);
        return input;
    };
    std::vector<bool> passed_whole(w.lanes.size());
    if (actor_output) passed_whole[*actor_output] = true;
    FactValue params = FactValue::list();
    for (std::size_t i = first_param; i < params_end; ++i) {
        const Call& c = w.calls[i];
        if (c.r9.k != K::Imm) return why = "a parameter name is not a constant", false;
        FactValue entry = FactValue::object();
        entry.add("name", FactValue::bits(static_cast<u64>(c.r9.v)));
        const Val& v = c.stack0_target;
        const Val& p = c.stack[0];
        if (c.text) {
            entry.add("text", FactValue::bytes(*c.text)).add("size", FactValue::integer(kTextLimit + 1));
        } else if (const auto vector_var = p.k == K::Frame && v.k == K::DataCell ? body.index.data_variable_at(v.v) : std::nullopt;
                   vector_var && vector_var->within == 0 && is_whole_vector(c, v.v, vector_var->var->size) && !lift_kind_off("ext_param_vector_var")) {
            // a vector variable passed whole: its lanes copied in order into the buffer setparam is given
            entry.add("var", vector_var->var->name).add("size", FactValue::integer(vector_var->var->size));
        } else if (const auto vector = c.stack0_lanes.size() < 3 ? computed_vector(i, c) : std::nullopt) {
            entry.add("expr", *vector).add("size", FactValue::integer(vector_input_size(*vector)));
        } else if (c.constant_lanes.size() > 2 && !lift_kind_off("ext_vector_constant")) {
            FactValue lanes = FactValue::list();
            for (const u64 bits : c.constant_lanes) lanes.add(FactValue::bits(bits));
            entry.add("lanes", std::move(lanes)).add("size", FactValue::integer(static_cast<i64>(kLaneBytes * c.constant_lanes.size())));
        } else if (p.k == K::Frame && v.k == K::Imm && (v.width == 1 || v.width == 4 || v.width == 8)) {
            entry.add("const", FactValue::bits(masked(static_cast<u64>(v.v), static_cast<u16>(v.width * 8)))).add("size", FactValue::integer(v.width));
        } else if (const auto actor_var = p.k == K::Frame && v.k == K::DataCell && v.width == 8 ? body.index.data_variable_at(v.v) : std::nullopt;
                   actor_var && actor_var->within == 0 && actor_var->var->size == 24 && actor_var->var->name.starts_with("variable_actor_") &&
                   c.stack0_words[1] == Val{K::DataCell, v.v + 8} && c.stack0_words[2] == Val{K::DataCell, v.v + 16}) {
            // an actor variable passed whole: its three words copied in order into the buffer setparam is given
            entry.add("var", actor_var->var->name).add("size", FactValue::integer(24));
        } else if (const Val& src = p.k == K::DataAddr ? p : (p.k == K::Frame && v.k == K::DataCell ? v : Val{}); src.k != K::Unknown) {
            const auto var = body.index.data_variable_at(src.v);
            if (!var || var->within != 0 || var->var->size > 8 || (p.k == K::Frame && v.width < 8 && var->var->size != v.width))
                return why = "a parameter is not a whole scalar variable", false;
            entry.add("var", var->var->name).add("size", FactValue::integer(var->var->size));
        } else if (p.k == K::Frame && v.k == K::Expr && (v.width == 1 || v.width == 4 || v.width == 8 || v.width == kTextLimit + 1) &&
                   !passed[v.v]) {
            passed[v.v] = true;
            entry.add("expr", std::string(w.accessed[v.v])).add("size", FactValue::integer(v.width));
        } else if (p.k == K::Frame && v.k == K::Param && (v.width == 1 || v.width == 4 || v.width == 8)) {
            // the node's params accessor inlined: it reads the enclosing function's parameter, and the image
            // keeps the accessor, whose own lift must be that same read
            const std::optional<std::string> input = kept_params_accessor(body, i - first_param, v.width);
            if (!input) return why = "a parameter read from the function's parameters has no params accessor in the image", false;
            entry.add("expr", *input).add("fparam", FactValue::integer(v.v)).add("size", FactValue::integer(v.width));
        } else if (const std::vector<std::size_t>& laid = c.stack0_lanes; p.k == K::Frame && laid.size() >= 3) {
            // the node's real3 params accessor inlined: x, y and z of one output of one evaluation, in order,
            // and the image keeps the accessor, whose lift must read that same output
            const Lane& x = w.lanes[laid[0]];
            const auto same_output = [&](std::size_t k, char lane) {
                const Lane& l = w.lanes[laid[k]];
                return l.lane == lane && l.eval == x.eval && l.cls == x.cls && l.port == x.port;
            };
            if (!same_output(0, 'x') || !same_output(1, 'y') || !same_output(2, 'z'))
                return why = "a parameter's lanes are not x, y and z of one inlined output", false;
            const std::optional<std::string> input = kept_params_accessor(body, i - first_param, 3 * kLaneBytes);
            if (!input) return why = "a parameter computed by an inlined engine output has no real3 params accessor in the image", false;
            entry.add("expr", *input).add("output", std::string(x.port)).add("size", FactValue::integer(3 * kLaneBytes));
        } else if (p.k == K::Frame && v.k == K::OutWord && v.v % kActorWords == 0) {
            // the node's actor params accessor inlined: the three words of one output an engine evaluation
            // copied whole, laid in order into setparam's buffer, evaluated after the bindings before this
            // setparam; the image keeps the accessor, whose own lift must copy that same output
            const std::size_t whole = static_cast<std::size_t>(v.v / kActorWords);
            const Lane& source = w.lanes[whole];
            // ... or the one word of a symbol output, where the kept accessor is a symbol's
            const std::optional<std::string> symbol = lift_kind_off("ext_symbol_output") ? std::nullopt : kept_params_accessor(body, i - first_param, 8);
            if (symbol && v.width == 8 && !passed_whole[whole] && source.bindings == i) {
                passed_whole[whole] = true;
                entry.add("expr", *symbol).add("output", std::string(source.port)).add("class", std::string(source.cls));
                entry.add("size", FactValue::integer(8));
                params.add(std::move(entry));
                continue;
            }
            if (c.stack0_words[1] != Val{K::OutWord, v.v + 1} || c.stack0_words[2] != Val{K::OutWord, v.v + 2} || passed_whole[whole])
                return why = "a parameter is not the three words of one inlined engine output", false;
            if (source.bindings != i) return why = "an inlined engine output is not evaluated just before the setparam that passes it", false;
            const std::optional<std::string> input = kept_params_accessor(body, i - first_param, static_cast<u32>(kActorWords * 8));
            if (!input) return why = "a parameter computed by an inlined engine output has no actor params accessor in the image", false;
            passed_whole[whole] = true;
            entry.add("expr", *input).add("output", std::string(source.port)).add("class", std::string(source.cls));
            entry.add("size", FactValue::integer(kActorWords * 8));
        } else if (const std::optional<std::string> input = computed_by_kept_accessor(i, c)) {
            entry.add("expr", *input).add("size", FactValue::integer(v.width));
        } else {
            std::string where = "argument " + std::to_string(i - first_param) + " " + foundation::id_name(static_cast<u64>(c.r9.v), foundation::IdKind::Field);
            if (const auto rva = p.k == K::Frame ? w.last_store(p.v) : std::nullopt) where += ", buffer last stored at " + std::to_string(*rva);
            if (w.text_copy_miss) where += ", an accessor text copy at " + std::to_string(*w.text_copy_miss) + " not read";
            return why = std::string("a parameter is neither a constant nor a variable (") + kind_name(p.k) + " -> " +
                         kind_name(v.k) + " width " + std::to_string(v.width) + "; " + where + ")", false;
        }
        params.add(std::move(entry));
    }
    for (const std::size_t before : w.foreign_calls) {
        if (!accounted.contains(before)) return why = "a call outside the external-function bindings", false;
    }
    if (std::find(passed.begin(), passed.end(), false) != passed.end()) return why = "an input accessor whose value no setparam passes", false;
    for (std::size_t k = 0; k < w.lanes.size(); ++k) {
        if (w.lanes[k].lane == 0 && !passed_whole[k]) return why = "an inlined engine output copied whole that no setparam passes", false;
    }
    // getparam(thread, actor, target, name, slot, &variable): the engine writes the output into a whole variable
    FactValue outputs = FactValue::list();
    for (std::size_t i = first_output; i < outputs_end; ++i) {
        const Call& c = w.calls[i];
        if (c.r9.k != K::Imm) return why = "an output name is not a constant", false;
        const std::size_t into = lift_kind_off("ext_outputs_own_variable") ? first_output : i;
        const Val& dest = w.calls[into].stack[1];
        // the first variable's address is the graph data's own
        const auto var = dest.k == K::DataAddr || dest == Val{K::Data} ? body.index.data_variable_at(dest.v) : std::nullopt;
        if (!var || var->within != 0) return why = "a call output is not read back into a whole variable", false;
        FactValue output = FactValue::object();
        output.add("name", FactValue::bits(static_cast<u64>(c.r9.v))).add("var", var->var->name).add("size", FactValue::integer(var->var->size));
        outputs.add(std::move(output));
    }
    out.fields.emplace("ext_function", FactValue::bits(function));
    if (target_var) out.fields.emplace("ext_target_var", std::string(target_var->var->name));
    else out.fields.emplace("ext_target", FactValue::bits(static_cast<u64>(target.v)));
    if (flag.v != 0) out.fields.emplace("ext_flag", "true");
    out.fields.emplace("ext_wait", wait ? "true" : "false");
    if (variable) out.fields.emplace("ext_actor", std::string(placed->var->name));
    else if (named_node_var) out.fields.emplace("ext_actor_node_var", std::string(node_var->var->name));
    else if (named_node_param) out.fields.emplace("ext_actor_node_fparam", std::to_string(actor[2].v));
    else if (param_actor) out.fields.emplace("ext_actor_fparam", std::to_string(actor[0].v));
    else if (actor_output) {
        out.fields.emplace("ext_actor_output", std::string(w.lanes[*actor_output].port));
        out.fields.emplace("ext_actor_class", std::string(w.lanes[*actor_output].cls));
    } else if (own_actor) {
        out.fields.emplace("ext_actor_accessor", "true");
    } else out.fields.emplace("ext_actor_node", FactValue::bits(static_cast<u64>(actor[2].v)));
    out.fields.emplace("ext_params", std::move(params));
    if (!outputs.items().empty()) out.fields.emplace("ext_outputs", std::move(outputs));
    return true;
}

}  // namespace echo::script::flow
