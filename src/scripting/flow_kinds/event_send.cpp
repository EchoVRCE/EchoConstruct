#include "recognizer.hpp"
#include <echo/scripting/lift_switches.hpp>

#include <algorithm>
#include <array>
#include <map>
#include <utility>

namespace echo::script::flow {
namespace {

// codegen.cpp's actor_var_t: gamespace, idx, genidx, nodeid (8+4+4+8).
constexpr i64 kActorSize   = 0x18;
constexpr i64 kActorNodeId = 0x10;

// The event_t that event_handler takes: name, actor, actorname, component, userdata.
constexpr i64 kEventName      = 0x00;
constexpr i64 kEventActor     = 0x08;
constexpr i64 kEventActorName = kEventActor + kActorSize;
constexpr i64 kEventComponent = kEventActorName + 8;
constexpr i64 kEventUserdata  = kEventComponent + 8;
constexpr i64 kEventSize      = kEventUserdata + 8;

struct Value {
    enum class Kind : u8 { Unknown, Imm, Data, NameAccessor } kind = Kind::Unknown;
    u64                 imm = 0;
    const DataVariable* var = nullptr;
    i64                 within = 0;
};

bool is_data(const Value& v, const DataVariable* var, i64 within) {
    return v.kind == Value::Kind::Data && v.var == var && v.within == within;
}

bool writes_gpr(const Decoded& d, int gpr) {
    for (u8 i = 0; i < d.insn.operand_count; ++i) {
        const ZydisDecodedOperand& op = d.ops[i];
        if (is_reg(op) && (op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) && gpr_index(op.reg.value) == gpr) return true;
    }
    return false;
}

bool calls_event_handler(const BodyCtx& body, const Decoded& call) {
    for (std::string_view s : body.call_symbols(call)) {
        if (s.find("event_handler") != std::string_view::npos) return true;
    }
    return false;
}

bool calls_own_name_accessor(const BodyCtx& body, const Decoded& call) {
    const std::string accessor = "expression_" + std::string(body.fn.substr(std::string_view("execute_node_").size())) + "_name";
    return std::ranges::find(body.call_symbols(call), std::string_view(accessor)) != body.call_symbols(call).end();
}

bool is_volatile_gpr(int gpr) { return gpr <= 2 || (gpr >= 8 && gpr <= 11); }   // rax rcx rdx r8-r11

}  // namespace

// flow_facts.py's EVENT_SEND: an event_t built on the stack from an immediate name, a graph-data actor
// copied whole (its nodeid again as actorname) and immediate component and userdata, passed to
// event_handler; then `return <pin>;`. The name may instead be what the node's own `name` accessor
// returns, called first (b7d10bcf: a symbol built from text).
bool recognize_event_send(const BodyCtx& body, FlowNodeRow& out) {
    if (body.node_class) return false;
    const auto is_call = [](const Decoded& d) { return d.insn.meta.category == ZYDIS_CATEGORY_CALL; };
    auto call = std::ranges::find_if(body.code, is_call);
    std::optional<std::size_t> accessor_at;
    if (call != body.code.end() && !lift_kind_off("event_send_name_accessor") && calls_own_name_accessor(body, *call)) {
        accessor_at = static_cast<std::size_t>(call - body.code.begin());
        call = std::find_if(call + 1, body.code.end(), is_call);
    }
    if (call == body.code.end() || !calls_event_handler(body, *call)) return false;
    const std::size_t call_at = static_cast<std::size_t>(call - body.code.begin());

    std::map<std::size_t, const ChainAccess*> data_load_at;
    const std::vector<ChainAccess> accesses = body.chain_accesses();
    for (const ChainAccess& a : accesses) {
        switch (a.base) {
        case ChainBase::Data:
            if (a.store || !a.var || a.width != 8) return false;
            data_load_at.emplace(a.at, &a);
            break;
        case ChainBase::Thread:
            if (a.store || a.disp != 0) return false;
            break;
        case ChainBase::Graph:
            if (a.store || a.disp != kGraphDataDisp) return false;
            break;
        case ChainBase::Other: break;
        }
    }

    std::array<Value, 16> regs{};
    std::map<std::pair<int, i64>, Value> slots;   // (base gpr, disp) of each qword stack store
    std::optional<std::pair<int, i64>> event;     // the address base + disp handed to the call
    const int rdx = gpr_index(ZYDIS_REGISTER_RDX);
    for (std::size_t i = 0; i < call_at; ++i) {
        const Decoded& d = body.code[i];
        if (d.insn.meta.category == ZYDIS_CATEGORY_COND_BR || d.insn.meta.category == ZYDIS_CATEGORY_UNCOND_BR) return false;
        if (i == accessor_at) {
            for (int g = 0; g < 16; ++g) {
                if (!is_volatile_gpr(g)) continue;
                regs[g] = {};
                std::erase_if(slots, [g](const auto& s) { return s.first.first == g; });
            }
            regs[gpr_index(ZYDIS_REGISTER_RAX)] = {Value::Kind::NameAccessor};
            event.reset();
            continue;
        }

        const ZydisDecodedOperand& dst = d.ops[0];
        const ZydisDecodedOperand& src = d.ops[1];
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && dst.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            const int base = gpr_index(dst.mem.base);
            if (base < 0 || dst.mem.index != ZYDIS_REGISTER_NONE || dst.size != 64) continue;
            Value v;
            if (is_imm(src)) v = {Value::Kind::Imm, masked(src.imm.value.u, 64)};
            else if (is_reg(src) && gpr_index(src.reg.value) >= 0) v = regs[gpr_index(src.reg.value)];
            slots[{base, dst.mem.disp.value}] = v;
            continue;
        }

        for (int g = 0; g < 16; ++g) {
            if (!writes_gpr(d, g)) continue;
            Value v;
            if (d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && is_reg(dst) && dst.size == 64) {
                if (is_imm(src)) {
                    v = {Value::Kind::Imm, masked(src.imm.value.u, 64)};
                } else if (const auto load = data_load_at.find(i); load != data_load_at.end()) {
                    v = {Value::Kind::Data, 0, load->second->var, load->second->within};
                }
            }
            regs[g] = v;
            std::erase_if(slots, [g](const auto& s) { return s.first.first == g; });
            if (event && (event->first == g || g == rdx)) event.reset();
        }
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_LEA && gpr_index(dst.reg.value) == rdx) {
            const int base = gpr_index(src.mem.base);
            if (base >= 0 && src.mem.index == ZYDIS_REGISTER_NONE) event = std::pair{base, src.mem.disp.value};
        }
    }
    if (!event) return false;
    // returned_constant's shape once the frame is released
    // (and the registers the prologue saved restored: the accessor call keeps the thread in rbx)
    std::array<bool, 16> pushed{};
    for (std::size_t i = 0; i < call_at && body.code[i].insn.mnemonic == ZYDIS_MNEMONIC_PUSH; ++i) {
        if (is_reg(body.code[i].ops[0]) && gpr_index(body.code[i].ops[0].reg.value) >= 0) pushed[gpr_index(body.code[i].ops[0].reg.value)] = true;
    }
    std::vector<Decoded> tail;
    for (std::size_t i = call_at + 1; i < body.code.size(); ++i) {
        const Decoded& d = body.code[i];
        const bool release = d.insn.mnemonic == ZYDIS_MNEMONIC_ADD && is_reg(d.ops[0]) &&
                             d.ops[0].reg.value == ZYDIS_REGISTER_RSP && is_imm(d.ops[1]);
        const bool restore = d.insn.mnemonic == ZYDIS_MNEMONIC_POP && is_reg(d.ops[0]) && gpr_index(d.ops[0].reg.value) >= 0 &&
                             pushed[gpr_index(d.ops[0].reg.value)];
        if (!release && !restore) tail.push_back(d);
    }
    const std::optional<u64> pin = returned_constant(tail);
    if (!pin) return false;

    const auto [base, at] = *event;
    std::size_t on_base = 0;
    for (const auto& [key, v] : slots) on_base += key.first == base;
    const auto slot = [&](i64 off) {
        const auto s = slots.find({base, at + off});
        return s == slots.end() ? Value{} : s->second;
    };
    const Value name = slot(kEventName), component = slot(kEventComponent), userdata = slot(kEventUserdata);
    const Value actor = slot(kEventActor);
    const Value::Kind name_kind = accessor_at ? Value::Kind::NameAccessor : Value::Kind::Imm;
    if (on_base != kEventSize / 8 || name.kind != name_kind || component.kind != Value::Kind::Imm ||
        userdata.kind != Value::Kind::Imm || !is_data(actor, actor.var, 0) || actor.var->size != kActorSize) {
        return false;
    }
    for (i64 off = 8; off < kActorSize; off += 8) {
        if (!is_data(slot(kEventActor + off), actor.var, off)) return false;
    }
    if (!is_data(slot(kEventActorName), actor.var, kActorNodeId)) return false;

    FactValue fields = FactValue::object();
    fields.add("actor", "data->" + actor.var->name).add("actorname", "event.actor.nodeid").add("component", FactValue::bits(component.imm));
    fields.add("name", accessor_at ? FactValue("accessor") : FactValue::bits(name.imm)).add("userdata", FactValue::bits(userdata.imm));
    out.fields.emplace("fields", std::move(fields));
    out.fields.emplace("pin", FactValue::bits(*pin));
    return true;
}

namespace {

// codegen.cpp's EXECUTION_THREAD fields an event_handler dispatch writes on the thread it starts, and
// EXECUTION_THREAD_DATA's userdata__ at 0.
constexpr i64 kThreadGraph           = 0x00;
constexpr i64 kThreadData            = 0x08;
constexpr i64 kThreadSourceActor     = 0x50;
constexpr i64 kThreadSourceComponent = 0x58;
constexpr i64 kThreadEventSentinel   = 0x70;

struct Tracked {
    enum class Kind : u8 { Unknown, Thread, Graph, Data, Load, Imm, Started, StartedData, Frame, ActorEq } kind = Kind::Unknown;
    i64 disp = 0;   // Data: graph->data + disp; Load: the qword at graph->data + disp; Frame: entry rsp + disp
    u64 imm = 0;
};

// A listener's actor-variable filter as event_handler runs it after the start, on the event the body built
// in its frame: `if (operator==(&event.actor, &data->V) || event.actorname == V.nodeid) { count } else
// free_thread(s);`. The steps in body order; MSVC places the free_thread path before the count.
enum class FilterStep : u8 { None, Compared, Tested, EqBranched, NameCompared, NameBranched, Freed, Jumped, Passed, Joined };

struct ActorFilter {
    FilterStep            step = FilterStep::None;
    i64                   var = 0;        // graph-data displacement of V
    i64                   event_actor = 0;   // graph-data displacement of the actor copied into the event
    u32                   pass = 0, join = 0;
    std::array<Tracked, 16> pass_regs{};
};

struct InlineStart {
    i64                counter = 0;   // graph-data displacement of the listener's running-thread counter
    u64                limit = 0;
    u32                skip = 0;      // body offset the `jge` past the dispatch lands on
    std::optional<u64> node, userdata, component;
    std::optional<i64> actor_load;    // displacement of the graph-data qword sent as the actor's nodeid
    std::optional<i64> sentinel;      // graph-data displacement whose address becomes the event sentinel
    int                increments = 0;
    std::array<bool, 16> written{};
    ActorFilter        filter;
};

bool is_volatile(int gpr) { return gpr <= 2 || (gpr >= 8 && gpr <= 11); }   // rax rcx rdx r8-r11

}  // namespace

// Stock's event_handler dispatch for one event name, inlined by MSVC into a Send Event body: per listener
// of that name, in event_handler's order, `if (counter < limit) { s = start_thread(g, node);
// s->data->userdata__ = U; s->sourceactor = A; s->sourcecomponent = C; ++counter; s->event_sentinel =
// &counter; }`, then `return <pin>;`. The constant name test folds away, so the name is not in the body;
// apply_flow_facts recovers it from the listeners the body starts. A listener's actor-variable filter
// (ActorFilter) is read too, on the event the body copies into its frame; any other filter refuses.
bool recognize_event_send_inlined(const BodyCtx& body, FlowNodeRow& out) {
    if (body.node_class) return false;
    std::array<Tracked, 16> regs{};
    regs[gpr_index(BodyCtx::thread_reg)].kind = Tracked::Kind::Thread;
    const int rax = gpr_index(ZYDIS_REGISTER_RAX), rcx = gpr_index(ZYDIS_REGISTER_RCX), rdx = gpr_index(ZYDIS_REGISTER_RDX);
    const int rsp = gpr_index(ZYDIS_REGISTER_RSP);

    std::vector<InlineStart> starts;
    std::optional<InlineStart> open;
    std::optional<std::pair<i64, u64>> compared;   // (counter disp, limit) of a `cmp` the next `jge` tests
    std::optional<u64> pin;
    bool returned = false;
    const bool read_filters = !lift_kind_off("inlined_send_actor_filter");
    i64 rsp_at = 0;                  // rsp relative to its value at entry
    std::map<i64, Tracked> frame;    // qwords the body stored in its frame, by entry-rsp offset

    const auto value_of = [&](const ZydisDecodedOperand& op) -> Tracked {
        if (is_imm(op)) return {Tracked::Kind::Imm, 0, masked(op.imm.value.u, 64)};
        if (is_reg(op) && op.reg.value == ZYDIS_REGISTER_RSP) return {Tracked::Kind::Frame, rsp_at};
        if (is_reg(op) && op.size == 64 && gpr_index(op.reg.value) >= 0) return regs[gpr_index(op.reg.value)];
        return {};
    };
    const auto frame_addr = [&](const ZydisDecodedOperand& op) -> std::optional<i64> {
        if (op.type != ZYDIS_OPERAND_TYPE_MEMORY || op.mem.index != ZYDIS_REGISTER_NONE) return std::nullopt;
        if (op.mem.base == ZYDIS_REGISTER_RSP) return rsp_at + op.mem.disp.value;
        const int b = gpr_index(op.mem.base);
        if (b < 0 || regs[b].kind != Tracked::Kind::Frame) return std::nullopt;
        return regs[b].disp + op.mem.disp.value;
    };
    const auto forget = [&](i64 at, i64 bytes) {
        std::erase_if(frame, [&](const auto& slot) { return slot.first < at + bytes && slot.first + 8 > at; });
    };
    const auto set_reg = [&](int g, Tracked v) {
        regs[g] = v;
        if (open) open->written[g] = true;
    };
    const auto close = [&]() {
        const InlineStart& s = *open;
        if (!s.node || !s.userdata || !s.component || !s.actor_load || s.sentinel != s.counter || s.increments != 1) return false;
        if (s.filter.step != FilterStep::None && s.filter.step != FilterStep::Joined) return false;
        for (int g = 0; g < 16; ++g) {
            if (s.written[g] || is_volatile(g)) regs[g] = {};
        }
        starts.push_back(s);
        open.reset();
        return true;
    };

    for (const Decoded& d : body.code) {
        if (returned) {
            if (d.insn.mnemonic != ZYDIS_MNEMONIC_INT3 && d.insn.mnemonic != ZYDIS_MNEMONIC_NOP) return false;
            continue;
        }
        if (open && open->filter.step == FilterStep::Jumped) {
            if (d.offset != open->filter.pass) return false;
            regs = open->filter.pass_regs;
            open->filter.step = FilterStep::Passed;
        }
        if (open && open->filter.step == FilterStep::Passed && d.offset == open->filter.join) {
            for (int g = 0; g < 16; ++g) {
                if (is_volatile(g)) set_reg(g, {});   // free_thread's path joins here
            }
            open->filter.step = FilterStep::Joined;
        }
        if (open && d.offset == open->skip && !close()) return false;
        if (open && d.offset > open->skip) return false;
        const ZydisDecodedOperand& dst = d.ops[0];
        const ZydisDecodedOperand& src = d.ops[1];
        const int dst_reg = is_reg(dst) ? gpr_index(dst.reg.value) : -1;
        const auto mem_base = [&](const ZydisDecodedOperand& op) -> std::optional<Tracked> {
            const int b = gpr_index(op.mem.base);
            if (b < 0 || op.mem.index != ZYDIS_REGISTER_NONE || b == rsp) return std::nullopt;
            return regs[b];
        };
        // The count and the sentinel, on a filtered start, belong to the filter's pass path only.
        const bool counting = open && (open->filter.step == FilterStep::None || open->filter.step == FilterStep::Passed);
        const auto forward_target = [&]() -> std::optional<u32> {
            const std::optional<u32> target = body.branch_target(d);
            if (!open || !target || *target <= body.rva_of(d) || *target - body.rva > open->skip) return std::nullopt;
            return *target - body.rva;
        };
        if (d.insn.mnemonic != ZYDIS_MNEMONIC_MOV && d.insn.mnemonic != ZYDIS_MNEMONIC_LEA && d.insn.mnemonic != ZYDIS_MNEMONIC_JNL) compared.reset();

        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_PUSH:
            rsp_at -= 8;
            forget(rsp_at, 8);
            break;
        case ZYDIS_MNEMONIC_NOP:
            break;
        case ZYDIS_MNEMONIC_POP:
            if (dst_reg < 0) return false;
            set_reg(dst_reg, {});
            rsp_at += 8;
            break;
        case ZYDIS_MNEMONIC_SUB:
        case ZYDIS_MNEMONIC_ADD:
            if (dst_reg == rsp && is_imm(src)) {
                const i64 by = static_cast<i64>(src.imm.value.s);
                rsp_at += d.insn.mnemonic == ZYDIS_MNEMONIC_ADD ? by : -by;
                break;
            }
            if (d.insn.mnemonic == ZYDIS_MNEMONIC_ADD && dst.type == ZYDIS_OPERAND_TYPE_MEMORY && is_imm(src) && src.imm.value.u == 1) {
                const auto b = mem_base(dst);
                if (!counting || !b || b->kind != Tracked::Kind::Data || b->disp + dst.mem.disp.value != open->counter) return false;
                ++open->increments;
                break;
            }
            return false;
        case ZYDIS_MNEMONIC_INC: {
            const auto b = dst.type == ZYDIS_OPERAND_TYPE_MEMORY ? mem_base(dst) : std::nullopt;
            if (!counting || !b || b->kind != Tracked::Kind::Data || b->disp + dst.mem.disp.value != open->counter) return false;
            ++open->increments;
            break;
        }
        case ZYDIS_MNEMONIC_TEST:
            if (!open || open->filter.step != FilterStep::Compared || !is_reg(dst) || !is_reg(src) || dst.reg.value != ZYDIS_REGISTER_AL ||
                src.reg.value != ZYDIS_REGISTER_AL || regs[rax].kind != Tracked::Kind::ActorEq) {
                return false;
            }
            open->filter.step = FilterStep::Tested;
            break;
        case ZYDIS_MNEMONIC_JNZ: {
            const auto target = forward_target();
            if (!target || open->filter.step != FilterStep::Tested) return false;
            open->filter.pass = *target;
            open->filter.step = FilterStep::EqBranched;
            break;
        }
        case ZYDIS_MNEMONIC_JZ: {
            const auto target = forward_target();
            if (!target || open->filter.step != FilterStep::NameCompared || *target != open->filter.pass) return false;
            open->filter.pass_regs = regs;
            open->filter.step = FilterStep::NameBranched;
            break;
        }
        case ZYDIS_MNEMONIC_JMP: {
            const auto target = forward_target();
            if (!target || open->filter.step != FilterStep::Freed || *target <= open->filter.pass) return false;
            open->filter.join = *target;
            open->filter.step = FilterStep::Jumped;
            break;
        }
        case ZYDIS_MNEMONIC_XOR:
            if (dst_reg < 0 || !is_reg(src) || src.reg.value != dst.reg.value) return false;
            set_reg(dst_reg, {Tracked::Kind::Imm, 0, 0});
            break;
        case ZYDIS_MNEMONIC_LEA: {
            if (dst_reg < 0) return false;
            if (const auto at = frame_addr(src)) { set_reg(dst_reg, {Tracked::Kind::Frame, *at}); break; }
            const auto b = mem_base(src);
            if (!b || b->kind != Tracked::Kind::Data) return false;
            set_reg(dst_reg, {Tracked::Kind::Data, b->disp + src.mem.disp.value});
            break;
        }
        case ZYDIS_MNEMONIC_MOV:
            if (dst_reg >= 0) {
                if (src.type == ZYDIS_OPERAND_TYPE_MEMORY) {
                    if (frame_addr(src)) { set_reg(dst_reg, {}); break; }
                    const auto b = mem_base(src);
                    if (!b || dst.size != 64) return false;
                    const i64 at = src.mem.disp.value;
                    if (b->kind == Tracked::Kind::Thread && at == kThreadGraph) set_reg(dst_reg, {Tracked::Kind::Graph});
                    else if (b->kind == Tracked::Kind::Graph && at == kGraphDataDisp) set_reg(dst_reg, {Tracked::Kind::Data, 0});
                    else if (b->kind == Tracked::Kind::Data) set_reg(dst_reg, {Tracked::Kind::Load, b->disp + at});
                    else if (b->kind == Tracked::Kind::Started && at == kThreadData) set_reg(dst_reg, {Tracked::Kind::StartedData});
                    else return false;
                } else if (is_imm(src)) {
                    set_reg(dst_reg, {Tracked::Kind::Imm, 0, masked(src.imm.value.u, dst.size)});
                } else if (is_reg(src) && dst.size == 64) {
                    set_reg(dst_reg, value_of(src));
                } else {
                    return false;
                }
                break;
            }
            if (dst.type != ZYDIS_OPERAND_TYPE_MEMORY) return false;
            if (const auto at = frame_addr(dst)) {
                forget(*at, dst.size / 8);
                if (dst.size == 64) frame[*at] = value_of(src);
                break;
            }
            {
                const auto b = mem_base(dst);
                const Tracked v = value_of(src);
                if (!b || !open || dst.size != 64) return false;
                const i64 at = dst.mem.disp.value;
                if (b->kind == Tracked::Kind::StartedData && at == 0 && v.kind == Tracked::Kind::Imm) open->userdata = v.imm;
                else if (b->kind != Tracked::Kind::Started) return false;
                else if (at == kThreadSourceActor && v.kind == Tracked::Kind::Load) open->actor_load = v.disp;
                else if (at == kThreadSourceComponent && v.kind == Tracked::Kind::Imm) open->component = v.imm;
                else if (at == kThreadEventSentinel && v.kind == Tracked::Kind::Data && counting) open->sentinel = v.disp;
                else return false;
            }
            break;
        case ZYDIS_MNEMONIC_CMP: {
            if (open) {   // the filter's `event.actorname == V.nodeid`; an inlined send's actorname is its actor's nodeid
                const bool reg_first = is_reg(dst);
                const ZydisDecodedOperand& name = reg_first ? dst : src;
                const ZydisDecodedOperand& field = reg_first ? src : dst;
                if (open->filter.step != FilterStep::EqBranched || !is_reg(name) || name.size != 64 ||
                    field.type != ZYDIS_OPERAND_TYPE_MEMORY || field.size != 64) {
                    return false;
                }
                const Tracked actorname = value_of(name);
                const auto b = mem_base(field);
                if (actorname.kind != Tracked::Kind::Load || actorname.disp != open->filter.event_actor + kActorNodeId || !b ||
                    b->kind != Tracked::Kind::Data || b->disp + field.mem.disp.value != open->filter.var + kActorNodeId) {
                    return false;
                }
                open->filter.step = FilterStep::NameCompared;
                break;
            }
            if (dst.type != ZYDIS_OPERAND_TYPE_MEMORY || dst.size != 32 || !is_imm(src)) return false;
            const auto b = mem_base(dst);
            if (!b || b->kind != Tracked::Kind::Data) return false;
            compared = std::pair{b->disp + dst.mem.disp.value, masked(src.imm.value.u, 32)};
            break;
        }
        case ZYDIS_MNEMONIC_JNL: {   // jge
            const std::optional<u32> target = body.branch_target(d);
            if (!compared || open || !target || *target <= body.rva_of(d) || *target - body.rva >= body.bytes.size()) return false;
            open = InlineStart{compared->first, compared->second, *target - body.rva};
            compared.reset();
            break;
        }
        case ZYDIS_MNEMONIC_CALL: {
            const auto symbols = body.call_symbols(d);
            const bool start_thread = std::ranges::find(symbols, std::string_view("start_thread")) != symbols.end();
            const bool free_thread = std::ranges::find(symbols, std::string_view("free_thread")) != symbols.end();
            const bool actor_eq = calls_actor_eq(symbols);
            Tracked result;
            if (actor_eq) {
                // operator==(&event.actor, &data->V), the event's actor a whole copy of one graph-data actor
                if (!read_filters || !open || !open->node || open->filter.step != FilterStep::None ||
                    regs[rcx].kind != Tracked::Kind::Frame || regs[rdx].kind != Tracked::Kind::Data) {
                    return false;
                }
                const auto word = [&](i64 k) {
                    const auto it = frame.find(regs[rcx].disp + k);
                    return it == frame.end() ? Tracked{} : it->second;
                };
                const Tracked first_word = word(0);
                if (first_word.kind != Tracked::Kind::Load) return false;
                for (i64 k = 8; k < kActorSize; k += 8) {
                    const Tracked w = word(k);
                    if (w.kind != Tracked::Kind::Load || w.disp != first_word.disp + k) return false;
                }
                open->filter.var = regs[rdx].disp;
                open->filter.event_actor = first_word.disp;
                open->filter.step = FilterStep::Compared;
                result = {Tracked::Kind::ActorEq};
            } else if (free_thread) {
                if (!open || open->filter.step != FilterStep::NameBranched || regs[rcx].kind != Tracked::Kind::Started) return false;
                open->filter.step = FilterStep::Freed;
            } else {
                if (!start_thread || !open || open->node || regs[rcx].kind != Tracked::Kind::Graph || regs[rdx].kind != Tracked::Kind::Imm) return false;
                open->node = regs[rdx].imm;
                result = {Tracked::Kind::Started};
            }
            for (int g = 0; g < 16; ++g) {
                if (is_volatile(g)) set_reg(g, {});
            }
            forget(rsp_at, 0x20);   // the callee's home space
            set_reg(rax, result);
            break;
        }
        case ZYDIS_MNEMONIC_RET:
            if (open || regs[rax].kind != Tracked::Kind::Imm) return false;
            pin = regs[rax].imm & 0xffffffffu;
            returned = true;
            break;
        default:
            return false;
        }
    }
    if (!returned || starts.empty()) return false;

    const InlineStart& first = starts.front();
    const auto actor = body.index.data_variable_at(*first.actor_load);
    if (!actor || actor->within != kActorNodeId || actor->var->size != kActorSize) return false;
    FactValue list = FactValue::list();
    for (const InlineStart& s : starts) {
        if (s.userdata != first.userdata || s.component != first.component || s.actor_load != first.actor_load) return false;
        const auto counter = body.index.data_variable_at(s.counter);
        if (!counter || counter->within != 0) return false;
        FactValue start = FactValue::object();
        start.add("counter", counter->var->name).add("limit", FactValue::bits(s.limit)).add("node", FactValue::bits(*s.node));
        if (s.filter.step != FilterStep::None) {
            const auto var = body.index.data_variable_at(s.filter.var);
            if (!var || var->within != 0 || var->var->size != kActorSize || s.filter.event_actor + kActorNodeId != *s.actor_load) return false;
            start.add("actor_var", var->var->name);
        }
        list.add(std::move(start));
    }
    FactValue fields = FactValue::object();
    fields.add("actor", "data->" + actor->var->name).add("component", FactValue::bits(*first.component)).add("userdata", FactValue::bits(*first.userdata));
    out.fields.emplace("fields", std::move(fields));
    out.fields.emplace("pin", FactValue::bits(*pin));
    out.fields.emplace("starts", std::move(list));
    return true;
}

}  // namespace echo::script::flow
