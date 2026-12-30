// From the checked program (client_script.h) to the host's own form. Names, places and sizes are worked out here, once.
#include "../script-check/client_script.h"

#include "host.hpp"
#include "runtime.hpp"

#include <algorithm>
#include <cstring>
#include <map>

namespace script_host {
namespace {

struct Refused { std::string why; };

constexpr u16 kNoValue = 0xFFFF;
constexpr u32 kAnswerBytes = 768;     // an expression's answers
constexpr u32 kBlockLimit = 768;      // the game's room for one call's parameters
constexpr actor_var_t kNoActor{-1, -1, 0xFFFF, -1};

u32 round_up(u32 n, u32 to) { return (n + to - 1) / to * to; }

u8 size_of(char type) {
    switch (type) {
    case 'b': return 1;
    case 'f':
    case 'i': return 4;
    case 'q':
    case '2': return 8;
    case '3': return 12;
    case '4': return 16;
    case 'a': return 24;
    case 'e': return 32;
    default: return 64;
    }
}

struct Place { u32 at; u8 size; };

Place part_of_variable(u8 kind, u64 part) {
    if (part == CLIENT_SCRIPT_WHOLE) return {0, kKinds[kind].size};
    if (part < 4) return {static_cast<u32>(part) * 4, 4};
    if (part == 4) return {16, 8};
    return {static_cast<u32>(part - 5) * 8, 8};
}

struct Builder {
    const client_script_program& in;
    Program& p;
    std::map<std::string, const u8*> kept;
    std::map<u64, u32> single_constants;
    std::vector<u32> toggles, limits, waits, joins, whiles, for_loops, repeats, shuffles;   // by step: its place + 1
    u32 data = 0, thread_data = kThreadDataCounters;

    Builder(const client_script_program& in_, Program& p_) : in(in_), p(p_) {}

    u32 take(u32& size, u32 bytes, u32 align) {
        const u32 at = round_up(size, align);
        size = at + bytes;
        return at;
    }

    // Bytes that stay, with zeros behind them up to 64.
    const u8* keep(const void* bytes, u32 size) {
        const std::string key(static_cast<const char*>(bytes), size);
        const u8*& found = kept[key];
        if (found == nullptr) {
            auto& memory = p.memory.emplace_back(std::make_unique<u8[]>(std::max(size + 1, 64u)));
            std::memcpy(memory.get(), bytes, size);
            found = memory.get();
        }
        return found;
    }
    const u8* keep(u64 at) { return keep(in.bytes[at].at, in.bytes[at].size); }

    u32 constant(u64 value) {
        const auto [found, fresh] = single_constants.try_emplace(value, static_cast<u32>(p.constants.size()));
        if (fresh) p.constants.push_back(value);
        return found->second;
    }
    u32 constants(const void* bytes, u32 size) {
        const u32 first = static_cast<u32>(p.constants.size());
        p.constants.resize(first + round_up(size, 8) / 8);
        std::memcpy(&p.constants[first], bytes, size);
        return first;
    }

    i64 step_id(u32 step) const { return step == CLIENT_SCRIPT_NO_STEP ? p.nowhere : static_cast<i64>(in.steps[step].id); }

    Condition condition(const client_script_condition& c) const {
        const Match kind = static_cast<Match>(c.kind);
        return {kind, kind == Match::Variable ? p.variables[c.of].at : c.of};
    }

    void build();
    void lay_out_data();
    void lay_out_steps();
    void saved_counters();
    void lists();
    void steps_and_exits();
    void types();
    u64 largest_save() const;
};

// One step or value block. Constants are made where they are first used; what a call's first turn made isn't there later.
struct BlockBuilder {
    struct Value { char type; u16 at; const u8* fixed; bool made; bool first_turn; };
    struct Fill { u32 at; u16 value; u8 size; };
    // An input on its way: known bytes, values over parts of them, or one value as it is.

struct Filled { u8 bytes[64] = {}; std::vector<Fill> fills; u16 whole = kNoValue; const u8* pointed = nullptr; const u8* text = nullptr; };   // text: a buffer the step fills
    struct Asking { u32 type; std::vector<Filled> inputs; u16 answers = 0; std::size_t last_use = 0; };

    Builder& b;
    const client_script_program& in;
    Program& p;
    Block& out;
    Step* step;
    u32 step_number;

    std::vector<Value> values;
    std::vector<Asking> asks;
    std::vector<std::pair<u16, std::size_t>> answer_buffers;   // where, busy until
    std::vector<std::pair<u16, char>> trace_values;
    std::vector<std::pair<u64, u64>> cases;
    std::vector<SpawnRow> rows;
    std::vector<Filled> ports;
    u32 step_type = 0;
    const client_script_function* called = nullptr;
    bool waits = false, own_flag = false, first_turn = false, outside_ran = false;
    std::size_t here = 0;

    BlockBuilder(Builder& b_, Block& out_, Step* step_, u32 number) : b(b_), in(b_.in), p(b_.p), out(out_), step(step_), step_number(number) {}

    Op& emit(Code code) {
        Op& op = out.ops.emplace_back();
        op = {};
        op.code = code;
        return op;
    }
    u16 room(u32 size, u32 align = 8) {
        const u32 at = round_up(out.frame, align);
        out.frame = at + round_up(size, 8);
        if (out.frame > kLargestFrame) throw Refused{"a step needs more memory than a step may have"};
        return static_cast<u16>(at / 8);
    }
    u16 make(char type) {
        const u16 at = room(size_of(type));
        values.push_back({type, at, nullptr, true, first_turn});
        return at;
    }
    void make_constant(char type, const void* bytes, u32 size) { values.push_back({type, kNoValue, b.keep(bytes, size), false, false}); }

    void fill_constant(u16 at, const u8* bytes, u32 size) {
        for (u32 done = 0; done < size; done += 64) {
            Op& op = emit(Code::Const);
            op.dst = static_cast<u16>(at + done / 8);
            op.size = static_cast<u8>(round_up(std::min(size - done, 64u), 8));
            op.x = op.size == 8 ? b.constant(word(bytes + done)) : b.constants(bytes + done, op.size);
        }
    }
    static u64 word(const u8* bytes) {
        u64 v;
        std::memcpy(&v, bytes, 8);
        return v;
    }

    u16 use(u64 number) {
        Value& v = values[number];
        if (v.fixed && !v.made) {
            if (v.at == kNoValue) v.at = room(size_of(v.type));
            fill_constant(v.at, v.fixed, size_of(v.type));
            v.made = true;
            v.first_turn = first_turn;
        }
        if (v.first_turn && !first_turn) throw Refused{"a step uses a value of its first turn later"};
        return v.at;
    }
    char type_of(u64 number) const { return values[number].type; }

    void end_first_turn() {
        first_turn = false;
        for (Value& v : values) {
            if (v.fixed && v.first_turn) {
                v.made = false;
                v.first_turn = false;
            }
        }
    }

    void fill_bytes(Filled& to, u32 at, const u8* bytes, u32 size) {
        if (size > 64 - at) size = 64 - at;
        if (to.whole != kNoValue) unfold(to);
        std::erase_if(to.fills, [&](const Fill& f) { return f.at >= at && f.at + f.size <= at + size; });
        std::memcpy(to.bytes + at, bytes, size);
    }
    void unfold(Filled& to) {
        to.fills.assign(1, Fill{0, to.whole, size_of(type_at(to.whole))});
        to.whole = kNoValue;
    }
    char type_at(u16 at) const {
        for (const Value& v : values)
            if (v.made && v.at == at) return v.type;
        return 'q';
    }
    // `symbol`: the input is a 64-bit number, and a 32-bit one keeps its sign there
    void fill_value(Filled& to, u64 part, u64 number, bool symbol) {
        const Value v = values[number];
        if (symbol && v.type == 'i') {
            to = {};
            if (v.fixed) {
                int whole;
                std::memcpy(&whole, v.fixed, 4);
                const i64 wide = whole;
                std::memcpy(to.bytes, &wide, 8);
                return;
            }
            const u16 from = use(number);
            to.whole = room(8);
            Op& op = emit(Code::IntToLong);
            op.dst = to.whole, op.a = from;
            return;
        }
        const u8 size = size_of(v.type);
        if (part == CLIENT_SCRIPT_WHOLE) {
            to.fills.clear();
            to.whole = kNoValue;
            if (v.fixed) std::memcpy(to.bytes, v.fixed, 64);
            else to.whole = use(number);
            return;
        }
        const u32 at = static_cast<u32>(part) * 4;
        if (v.fixed) return fill_bytes(to, at, v.fixed, size);
        if (to.whole != kNoValue) unfold(to);
        to.fills.push_back({at, use(number), size});
    }

    u8 input_type(u32 type, u64 k) const { return in.inputs[in.expression_types[type].inputs.first + k].type; }

    // Where the game reads the input: bytes that never change, or a place in the frame.
    std::pair<const u8*, u32> settle(const Filled& f, u32 size, bool own_copy) {
        if (f.pointed) return {f.pointed, 0};
        if (f.whole == kNoValue && f.fills.empty()) return {b.keep(f.bytes, 64), 0};
        if (f.whole != kNoValue && !own_copy) return {nullptr, f.whole * 8u};
        const u16 at = room(size);
        if (f.whole != kNoValue) {
            put(at * 8u, f.whole, static_cast<u8>(round_up(size, 8)));
            return {nullptr, at * 8u};
        }
        fill_constant(at, f.bytes, size);
        for (const Fill& fill : f.fills)   // a value may be wider than the input
            if (fill.at < size) put(at * 8u + fill.at, fill.value, static_cast<u8>(std::min<u32>(fill.size, size - fill.at)));
        return {nullptr, at * 8u};
    }
    void put(u32 to, u16 value, u8 size) {
        Op& op = emit(Code::Fill);
        op.x = to;
        op.a = value;
        op.size = size;
    }
    void checks(std::vector<GuardCheck>& list, const client_script_port& port, const Filled& filled, const u8* fixed, u32 at) const {
        for (u32 k = 0; k < port.guards.count; ++k) {
            const client_script_guard& guard = in.guards[port.guards.first + k];
            if (guard.what == kPlaceGuard) list.push_back({at, fixed, kPlaceGuard, port.size, false, 0, 0, 0});
            if (guard.what == kPlaceGuard || (fixed && filled.text == nullptr)) continue;   // the checker has seen a fixed value
            list.push_back({at, filled.text, guard.what, port.size, port.type == 1, guard.low, guard.high,
                            guard.what == kCountGuard ? counted(guard) : 0});
        }
    }
    u32 counted(const client_script_guard& guard) const {
        u64 type;
        std::memcpy(&type, &guard.low, 8);
        return expression_of(type);
    }
    // How long the list is that this step changes.
    u32 list_length(const StepRun& run) const {
        constexpr u64 kList = 0x0fc72bcb01b3ca8c;   // ListExpression
        Ask ask{expression_of(kList), 0, kNoLimit, {}, {}};
        for (const Push& push : run.pushes) {
            const u64 name = in.ports[push.port].name;
            if (name == 0xba12176650c3ed56 || name == 0xe32dc7dbda9b4ba2) ask.inputs.push_back({name, push.fixed, push.at, 2, 8});   // component, actor
        }
        if (ask.inputs.size() != 2) throw Refused{"a step for a list names no list"};
        if (p.list_length == 0) {
            p.list_length = static_cast<u32>(p.ports.size());
            p.ports.push_back({kList, "size", 0, true, true, true, 0, nullptr});
        }
        p.asks.push_back(std::move(ask));
        return static_cast<u32>(p.asks.size() - 1);
    }
    u32 expression_of(u64 type) const {
        const auto found = std::ranges::find(p.expression_types, type);
        if (found != p.expression_types.end()) return static_cast<u32>(found - p.expression_types.begin());
        p.expression_types.push_back(type);
        return static_cast<u32>(p.expression_types.size() - 1);
    }
    bool may_change(const client_script_port& port) const {
        for (u32 k = 0; k < port.guards.count; ++k)
            if (in.guards[port.guards.first + k].what == 3) return true;
        return false;
    }

    void run_ask(Asking& asking) {
        const client_script_expression_type& type = in.expression_types[asking.type];
        Ask ask{asking.type, 0, p.expression_limit[asking.type], {}, {}};
        for (u32 k = 0; k < type.inputs.count; ++k) {
            const client_script_input& input = in.inputs[type.inputs.first + k];
            const client_script_port& port = in.ports[type.ports.first + k];
            const auto [fixed, at] = settle(asking.inputs[k], std::max<u32>(input.width, 8), input.type == 4 || may_change(port));
            ask.inputs.push_back({input.name, fixed, at, input.type, input.width});
            if (input.type == 4 && fixed == nullptr) ask.guards.push_back({at, nullptr, kFlagGuard, 1, false, 0, 0, 0});   // the game's scripts answer 0 or 1
            checks(ask.guards, port, asking.inputs[k], fixed, at);
        }
        auto buffer = std::ranges::find_if(answer_buffers, [&](const auto& one) { return one.second < here; });
        if (buffer == answer_buffers.end()) buffer = answer_buffers.emplace(buffer, room(kAnswerBytes, 16), 0u);
        buffer->second = asking.last_use;
        asking.answers = buffer->first;
        ask.out = asking.answers * 8u;
        emit(Code::AskRun).x = static_cast<u32>(p.asks.size());
        p.asks.push_back(std::move(ask));
    }

    void run_game_step(Code code) {
        const client_script_step_type& type = in.step_types[step_type];
        StepRun run{step_type, p.step_limit[step_type], {}, {}};
        for (u32 k = 0; k < type.ports.count; ++k) {
            const u32 number = type.ports.first + k;
            const client_script_port& port = in.ports[number];
            if (!port.present || port.output) continue;
            const auto [fixed, at] = settle(ports[k], std::max<u32>(port.size, 8), may_change(port));
            run.pushes.push_back({number, fixed, at});
            checks(run.guards, port, ports[k], fixed, at);
        }
        for (GuardCheck& check : run.guards)
            if (check.what == kPlaceGuard) check.count = list_length(run);
        emit(code).x = static_cast<u32>(p.runs.size());
        p.runs.push_back(std::move(run));
    }

    void start_step_type(u32 type) {
        step_type = type;
        ports.assign(in.step_types[type].ports.count, {});
        for (u32 k = 0; k < ports.size(); ++k)
            if (in.ports[in.step_types[type].ports.first + k].type == 7) std::memcpy(ports[k].bytes, &kNoActor, sizeof kNoActor);
    }

    // The game takes a text as 64 bytes or as a pointer to them.
    void set_text(u64 k, const u8* text) {
        Filled& to = ports[k];
        to = {};
        if (in.ports[in.step_types[step_type].ports.first + k].type == 5) std::memcpy(to.bytes, &text, sizeof text);
        else std::memcpy(to.bytes, text, 63);
    }

    void find_last_uses(const client_script_range& code) {
        std::vector<std::size_t> last;
        for (u32 k = 0; k < code.count; ++k) {
            const client_script_instruction& one = in.instructions[code.first + k];
            if (one.op == CLIENT_SCRIPT_OP_ASK) last.push_back(0);
            if (one.op == CLIENT_SCRIPT_OP_ASK_RUN || one.op == CLIENT_SCRIPT_OP_OUT) last[in.operands[one.first]] = k;
        }
        for (const std::size_t use : last) asks.push_back({0, {}, 0, use});
    }

    void build(const client_script_range& code) {
        find_last_uses(code);
        std::size_t next_ask = 0;
        bool outside = false;
        for (u32 k = 0; k < code.count; ++k) {
            const client_script_instruction& one = in.instructions[code.first + k];
            if (one.op != CLIENT_SCRIPT_OP_XCALL) continue;
            outside = true;
            waits = in.operands[one.first + 3] != 0;
            own_flag = in.operands[one.first + 4] != 0;
        }
        for (u32 k = 0; k < code.count; ++k) {
            const client_script_instruction& one = in.instructions[code.first + k];
            // what stands before the call is worked out on every turn, as the game's scripts do
            if (outside && one.op == CLIENT_SCRIPT_OP_XCALL) {
                emit(Code::ExternalBegin).size = waits;
                outside = false;
                first_turn = true;
            }
            here = k;
            if (one.op == CLIENT_SCRIPT_OP_ASK) {
                Asking& asking = asks[next_ask++];
                asking.type = static_cast<u32>(in.operands[one.first]);
                asking.inputs.resize(in.expression_types[asking.type].inputs.count);
                continue;
            }
            instruction(one, reinterpret_cast<const u64*>(in.operands + one.first));
        }
        out.frame = round_up(out.frame, 16);
    }

    void plain(Code code, const client_script_instruction& one, const u64* o) {
        u16 used[4] = {};
        for (u32 k = 0; k < one.count; ++k) used[k] = use(o[k]);
        Op op{};
        op.code = code;
        op.dst = make(static_cast<char>(one.type));
        op.a = used[0], op.b = used[1], op.c = used[2], op.d = used[3];
        out.ops.push_back(op);
    }
    Op& load(Code code, char type, u32 x, u8 size) {
        const u16 dst = make(type);
        Op& op = emit(code);
        op.dst = dst, op.x = x, op.size = size;
        return op;
    }
    static void set_wide(Op& op, u32 value) { op.c = static_cast<u16>(value), op.d = static_cast<u16>(value >> 16); }

    void store(Code code, u32 x, u16 value, u8 size) {
        Op& op = emit(code);
        op.x = x, op.a = value, op.size = size;
    }
    void leave(Code code, u64 pin) { emit(code).x = b.constant(pin); }

    void instruction(const client_script_instruction& one, const u64* o);
};

void BlockBuilder::instruction(const client_script_instruction& one, const u64* o) {
    const auto from = [&](int first, Code code) { return static_cast<Code>(one.op - first + static_cast<int>(code)); };
    static_assert(CLIENT_SCRIPT_OP_THREAD_LOOP - CLIENT_SCRIPT_OP_GAME_TIME == static_cast<int>(Code::ThreadLoop) - static_cast<int>(Code::GameTime));
    static_assert(CLIENT_SCRIPT_OP_ASSET - CLIENT_SCRIPT_OP_F_ADD == static_cast<int>(Code::Asset) - static_cast<int>(Code::AddF));
    const char type = static_cast<char>(one.type);

    if (one.op >= CLIENT_SCRIPT_OP_GAME_TIME && one.op <= CLIENT_SCRIPT_OP_THREAD_LOOP) return plain(from(CLIENT_SCRIPT_OP_GAME_TIME, Code::GameTime), one, o);
    if (one.op == CLIENT_SCRIPT_OP_SELECT) {
        const char asked = type_of(o[0]);
        plain(Code::Select, one, o);
        out.ops.back().x = static_cast<u32>(asked);
        out.ops.back().size = static_cast<u8>(round_up(size_of(type), 8));
        return;
    }
    if (one.op >= CLIENT_SCRIPT_OP_F_ADD && one.op <= CLIENT_SCRIPT_OP_ASSET) return plain(from(CLIENT_SCRIPT_OP_F_ADD, Code::AddF), one, o);

    switch (one.op) {
    case CLIENT_SCRIPT_OP_CONST_F:
    case CLIENT_SCRIPT_OP_CONST_I:
    case CLIENT_SCRIPT_OP_CONST_B:
    case CLIENT_SCRIPT_OP_CONST_Q: make_constant(type, &o[0], size_of(type)); break;
    case CLIENT_SCRIPT_OP_CONST_S: {
        const client_script_bytes& text = in.bytes[in.texts[o[0]]];
        make_constant('s', text.at, std::min(text.size, 63u));
        break;
    }
    case CLIENT_SCRIPT_OP_CONST_A: {
        actor_var_t actor = kNoActor;
        actor.nodeid = static_cast<i64>(o[0]);
        make_constant('a', &actor, sizeof actor);
        break;
    }
    case CLIENT_SCRIPT_OP_VAR:
    case CLIENT_SCRIPT_OP_VAR_PART: {
        const Variable& v = p.variables[o[0]];
        const Place place = part_of_variable(v.kind, one.op == CLIENT_SCRIPT_OP_VAR ? u64{CLIENT_SCRIPT_WHOLE} : o[1]);
        load(Code::LoadVariable, type, v.at + place.at, place.size);
        break;
    }
    case CLIENT_SCRIPT_OP_PARAM:
    case CLIENT_SCRIPT_OP_PARAM_PART: {
        const u32 at = p.functions[o[0]].params[o[1]].at + (one.op == CLIENT_SCRIPT_OP_PARAM ? 0 : static_cast<u32>(o[2]) * 4);
        load(type == 's' ? Code::LoadText : Code::LoadParameter, type, at, size_of(type));
        break;
    }
    case CLIENT_SCRIPT_OP_LANE: {
        const u16 a = use(o[0]);
        if (one.type == 'q') load(Code::Lane, 'q', static_cast<u32>(o[1] - 5) * 8, 8).a = a;   // a number of an asset
        else load(Code::Lane, 'f', static_cast<u32>(o[1]) * 4, 4).a = a;
        break;
    }
    case CLIENT_SCRIPT_OP_IN: fill_value(asks[o[0]].inputs[o[1]], o[2], o[3], input_type(asks[o[0]].type, o[1]) == 2); break;
    case CLIENT_SCRIPT_OP_IN_BYTES: {
        const client_script_bytes& bytes = in.bytes[o[3]];
        fill_bytes(asks[o[0]].inputs[o[1]], o[2] == CLIENT_SCRIPT_WHOLE ? 0 : static_cast<u32>(o[2]) * 4, bytes.at, bytes.size);
        break;
    }
    case CLIENT_SCRIPT_OP_IN_TEXT: {
        const client_script_bytes& text = in.bytes[in.texts[o[2]]];
        Filled& to = asks[o[0]].inputs[o[1]];
        to = {};
        std::memcpy(to.bytes, text.at, std::min(text.size, 63u));
        break;
    }
    case CLIENT_SCRIPT_OP_ASK_RUN: run_ask(asks[o[0]]); break;
    case CLIENT_SCRIPT_OP_OUT: {
        const u32 number = in.expression_types[asks[o[0]].type].ports.first + static_cast<u32>(o[1]);
        const client_script_port& port = in.ports[number];
        const u16 dst = room(std::max<u32>(port.size, size_of(type)));
        values.push_back({type, dst, nullptr, true, first_turn});
        Op& op = emit(port.present ? Code::Out : Code::Clear);
        op.size = static_cast<u8>(round_up(std::max<u32>(port.size, size_of(type)), 8));
        op.dst = dst;
        op.a = asks[o[0]].answers;
        op.x = port.present ? number : dst * 8u;
        break;
    }
    case CLIENT_SCRIPT_OP_RET:
        out.result = use(o[0]);
        out.result_type = type_of(o[0]);
        out.result_size = size_of(out.result_type);
        emit(Code::Return);
        break;
    case CLIENT_SCRIPT_OP_TRACE_ARG: {
        const u16 value = use(o[0]);
        trace_values.emplace_back(value, type_of(o[0]));
        break;
    }
    case CLIENT_SCRIPT_OP_TRACE:
        if (trace_values.size() > kTraceValues) throw Refused{"a line for the log has too many values"};
        emit(Code::Trace).x = static_cast<u32>(p.traces.size());
        p.traces.push_back({static_cast<int>(o[0]), reinterpret_cast<const char*>(b.keep(in.texts[o[1]])), std::move(trace_values)});
        trace_values.clear();
        break;

    case CLIENT_SCRIPT_OP_VALUE: load(Code::CallValue, type, static_cast<u32>(o[0]), 0); break;
    case CLIENT_SCRIPT_OP_CURVE: load(Code::Curve, 'f', static_cast<u32>(o[0]), 4); break;
    case CLIENT_SCRIPT_OP_DELAY: emit(Code::Delay); break;
    case CLIENT_SCRIPT_OP_NEW: start_step_type(static_cast<u32>(o[0])); break;
    case CLIENT_SCRIPT_OP_SET: fill_value(ports[o[0]], o[1], o[2], in.ports[in.step_types[step_type].ports.first + o[0]].type == 2); break;
    case CLIENT_SCRIPT_OP_SET_BYTES: {
        const client_script_bytes& bytes = in.bytes[o[2]];
        fill_bytes(ports[o[0]], o[1] == CLIENT_SCRIPT_WHOLE ? 0 : static_cast<u32>(o[1]) * 4, bytes.at, bytes.size);
        break;
    }
    case CLIENT_SCRIPT_OP_SET_TEXT: set_text(o[0], b.keep(in.texts[o[1]])); break;
    case CLIENT_SCRIPT_OP_SET_TEXT_VALUE: {
        const u16 value = use(o[1]);
        Op& op = emit(Code::FillBuffer);
        op.a = value;
        op.x = static_cast<u32>(p.memory.size());
        const u8* buffer = p.memory.emplace_back(std::make_unique<u8[]>(64)).get();
        if (in.ports[in.step_types[step_type].ports.first + o[0]].type == 5) {
            set_text(o[0], buffer);
        } else {
            ports[o[0]] = {};
            ports[o[0]].pointed = buffer;
        }
        ports[o[0]].text = buffer;
        break;
    }
    case CLIENT_SCRIPT_OP_RUN: run_game_step(Code::RunStep); break;
    case CLIENT_SCRIPT_OP_RUN_CLIP: run_game_step(Code::RunClip); break;

    case CLIENT_SCRIPT_OP_STORE: {
        const Variable& v = p.variables[o[0]];
        const Place place = part_of_variable(v.kind, o[1]);
        store(Code::StoreVariable, v.at + place.at, use(o[2]), place.size);
        break;
    }
    case CLIENT_SCRIPT_OP_STORE_BYTES: {
        const Variable& v = p.variables[o[0]];
        const Place place = part_of_variable(v.kind, o[1]);
        const client_script_bytes& bytes = in.bytes[o[2]];
        const u16 at = room(place.size);
        fill_constant(at, b.keep(bytes.at, std::min<u32>(bytes.size, place.size)), place.size);
        store(Code::StoreVariable, v.at + place.at, at, place.size);
        break;
    }
    case CLIENT_SCRIPT_OP_STORE_PARAM: {
        const Parameter& param = p.functions[o[0]].params[o[1]];
        const bool whole = o[2] == CLIENT_SCRIPT_WHOLE;
        const u16 value = use(o[3]);
        store(type_of(o[3]) == 's' ? Code::StoreText : Code::StoreParameter, param.at + (whole ? 0 : static_cast<u32>(o[2]) * 4), value, size_of(type_of(o[3])));
        break;
    }
    case CLIENT_SCRIPT_OP_STORE_NAME: store(Code::StoreName, p.variables[o[0]].at, use(o[1]), 8); break;
    case CLIENT_SCRIPT_OP_FLAG_BY_NAME: store(Code::FlagByName, o[1] != 0, use(o[0]), 1); break;
    case CLIENT_SCRIPT_OP_WATCH: {
        const u8 kind = in.variables[in.watches[o[0]].variable].kind;
        const u32 value = b.constants(b.keep(o[1]), kKinds[kind].size);
        Op& op = emit(Code::Watch);
        op.x = static_cast<u32>(o[0]), op.size = kind;
        set_wide(op, value);
        break;
    }

    case CLIENT_SCRIPT_OP_LEAVE:
        if (outside_ran && waits) emit(Code::ExternalEnd);
        leave(Code::Leave, o[0]);
        break;
    case CLIENT_SCRIPT_OP_LEAVE_PAST: leave(Code::LeavePast, o[0]); break;
    case CLIENT_SCRIPT_OP_LEAVE_ENDING: leave(Code::LeaveEnding, o[0]); break;
    case CLIENT_SCRIPT_OP_PICK: store(Code::Pick, b.constants(&o[1], 16), use(o[0]), static_cast<u8>(type_of(o[0]))); break;
    case CLIENT_SCRIPT_OP_HOLD_UNTIL: store(Code::HoldUntil, b.constant(o[1]), use(o[0]), static_cast<u8>(type_of(o[0]))); break;
    case CLIENT_SCRIPT_OP_WAIT_EVENT: emit(Code::WaitEvent).x = b.waits[step_number]; break;
    case CLIENT_SCRIPT_OP_CASE: cases.emplace_back(o[0], o[1]); break;
    case CLIENT_SCRIPT_OP_SWITCH: {
        const u16 key = use(o[0]);
        Op& op = emit(Code::Switch);
        op.a = key, op.x = b.constants(&o[1], 16);
        set_wide(op, static_cast<u32>(p.cases.size()));
        p.cases.push_back(std::move(cases));
        break;
    }
    case CLIENT_SCRIPT_OP_RANDOM: emit(Code::Random).x = static_cast<u32>(o[0]); break;
    case CLIENT_SCRIPT_OP_TOGGLE: emit(Code::Toggle).x = b.toggles[step_number]; break;
    case CLIENT_SCRIPT_OP_LIMIT:
    case CLIENT_SCRIPT_OP_JOIN: {
        const bool limit = one.op == CLIENT_SCRIPT_OP_LIMIT;
        Op& op = emit(limit ? Code::Limit : Code::Join);
        op.x = (limit ? b.limits : b.joins)[step_number];
        set_wide(op, static_cast<u32>(o[0]));
        break;
    }
    case CLIENT_SCRIPT_OP_SHUFFLE: store(Code::Shuffle, b.shuffles[step_number], 0, o[1] != 0); break;
    case CLIENT_SCRIPT_OP_FORK: leave(Code::Fork, o[0]); break;
    case CLIENT_SCRIPT_OP_WHILE: emit(Code::While).x = b.whiles[step_number]; break;
    case CLIENT_SCRIPT_OP_WHILE_IF: store(Code::WhileIf, b.whiles[step_number], use(o[0]), static_cast<u8>(type_of(o[0]))); break;
    case CLIENT_SCRIPT_OP_FOR:
        step->parks = true;
        store(Code::For, b.for_loops[step_number], use(o[0]), 4);
        break;
    case CLIENT_SCRIPT_OP_REPEAT_BEGIN:
        step->parks = true;
        emit(Code::RepeatBegin).x = b.repeats[step_number];
        break;
    case CLIENT_SCRIPT_OP_REPEAT: store(Code::Repeat, b.repeats[step_number], use(o[0]), 4); break;
    case CLIENT_SCRIPT_OP_REPEAT_EVER: emit(Code::RepeatEver).x = b.repeats[step_number]; break;
    case CLIENT_SCRIPT_OP_SPAWN: rows.push_back({b.step_id(static_cast<u32>(o[0])), o[1] != 0, o[2] != 0}); break;
    case CLIENT_SCRIPT_OP_SPAWN_RUN:
        step->spawns = true;
        emit(Code::Spawn).x = static_cast<u32>(p.spawns.size());
        p.spawns.push_back(std::move(rows));
        p.node_bytes = std::max(p.node_bytes, 12);
        break;

    case CLIENT_SCRIPT_OP_SEND:
    case CLIENT_SCRIPT_OP_SEND_ONE: {
        const bool to_one = one.op == CLIENT_SCRIPT_OP_SEND_ONE;
        const u64* v = o + to_one;
        const u16 name = use(v[0]), actor = use(v[1]), component = use(v[2]);
        Op& op = emit(to_one ? Code::SendOne : Code::Send);
        op.a = name, op.b = actor, op.c = component;
        op.d = to_one ? static_cast<u16>(o[0]) : u16{0};
        op.x = b.constant(v[3]);
        break;
    }
    case CLIENT_SCRIPT_OP_CALL:
        step->calls = true;
        called = &in.functions[o[0]];
        step->function = static_cast<u32>(o[0]);
        p.node_bytes = std::max(p.node_bytes, 16);
        emit(Code::CallFunction).x = static_cast<u32>(o[0]);
        first_turn = true;
        break;
    case CLIENT_SCRIPT_OP_ARG: {
        const Parameter& param = p.functions[static_cast<std::size_t>(called - in.functions)].params[o[0]];
        const u32 at = param.at + (o[1] == CLIENT_SCRIPT_WHOLE ? 0 : static_cast<u32>(o[1]) * 4);
        const u16 value = use(o[2]);
        store(type_of(o[2]) == 's' ? Code::StoreArgumentText : Code::StoreArgument, at, value, size_of(type_of(o[2])));
        break;
    }
    case CLIENT_SCRIPT_OP_CALL_RUN:
        emit(Code::CallRun);
        end_first_turn();
        break;
    case CLIENT_SCRIPT_OP_RESULT: {
        const u32 at = p.functions[o[0]].params[o[1]].at + (o[2] == CLIENT_SCRIPT_WHOLE ? 0 : static_cast<u32>(o[2]) * 4);
        load(type == 's' ? Code::LoadResultText : Code::LoadResult, type, at, size_of(type));
        break;
    }

    case CLIENT_SCRIPT_OP_XCALL: {
        step->calls_outside = true;
        p.node_bytes = std::max(p.node_bytes, 56);
        const u16 target = use(o[1]), actor = use(o[2]);
        Op& op = emit(Code::External);
        op.a = target, op.b = actor, op.x = b.constant(o[0]);
        op.size = static_cast<u8>((o[3] != 0) | (o[4] != 0) << 1);
        break;
    }
    case CLIENT_SCRIPT_OP_XARG: {
        const char passed = type_of(o[1]);
        const u16 value = use(o[1]);
        Op& op = emit(Code::ExternalArgument);
        op.a = value, op.b = static_cast<u16>(passed), op.size = size_of(passed), op.x = b.constant(o[0]);
        break;
    }
    case CLIENT_SCRIPT_OP_XCALL_RUN:
        emit(Code::ExternalRun).size = static_cast<u8>((waits ? 1 : 0) | (own_flag ? 2 : 0));
        end_first_turn();
        outside_ran = true;
        break;
    case CLIENT_SCRIPT_OP_XRESULT: {
        const Variable& v = p.variables[o[1]];
        const u32 name = b.constant(o[0]);
        Op& op = emit(Code::ExternalResult);
        op.x = v.at, op.size = kKinds[v.kind].size, op.b = static_cast<u16>(kKindTypes[v.kind]);
        set_wide(op, name);
        break;
    }
    case CLIENT_SCRIPT_OP_MISSING: emit(Code::Missing); break;
    default: throw Refused{"it has an instruction this host doesn't know"};
    }
}

void Builder::lay_out_data() {
    for (u32 k = 0; k < in.variable_count; ++k) {
        const client_script_variable& v = in.variables[k];
        const Kind& kind = kKinds[v.kind];
        const u32 at = take(data, kind.size, kind.align);
        p.variables.push_back({v.kind, v.has_id != 0, at, v.name, v.id});
        p.initial.resize(data);
        u8* start = p.initial.data() + at;
        if (v.kind == kSymbol) std::memset(start, 0xFF, kind.size);
        if (v.kind == kActor) {
            actor_var_t actor = kNoActor;
            actor.nodeid = static_cast<i64>(v.name);
            std::memcpy(start, &actor, sizeof actor);
        }
        if (v.initial == ~0u) continue;
        const client_script_bytes& bytes = in.bytes[v.initial];
        std::memcpy(start + (v.kind == kActor ? 16 : 0), bytes.at, bytes.size);
    }
    p.setters = p.variables;
    std::ranges::stable_sort(p.setters, {}, [](const Variable& v) { return static_cast<i64>(v.name); });
    for (const Variable& v : p.variables)
        if (v.kind == kFlag) p.flags.push_back(v);

    for (u32 k = 0; k < in.function_count; ++k) {
        const client_script_function& f = in.functions[k];
        Function& own = p.functions.emplace_back();
        own.names.assign(in.function_names + f.names.first, in.function_names + f.names.first + f.names.count);
        own.display = reinterpret_cast<const char*>(in.bytes[f.display].at);
        own.running = static_cast<int>(f.running);
        own.full_running = static_cast<int>(f.full_running);
        own.start = step_id(f.start);
        own.full_start = step_id(f.full_start);
        own.counter = take(data, 4, 4);
        if (own.full_running != 0) own.full_counter = take(data, 4, 4);
        u32 align = 1;
        for (u32 i = 0; i < f.params.count; ++i) {
            const client_script_param& param = in.params[f.params.first + i];
            const Kind& kind = kKinds[param.kind];
            own.params.push_back({param.kind, take(own.block, kind.size, kind.align), param.name, param.actor_name ? kActorNameType : kind.type});
            align = std::max<u32>(align, kind.align);
        }
        own.block = round_up(own.block, align);
        if (own.block > kBlockLimit) throw Refused{"a function's parameters need more than 768 bytes"};
    }
}

void Builder::lay_out_steps() {
    for (std::vector<u32>* list : {&toggles, &limits, &waits, &joins, &whiles, &for_loops, &repeats, &shuffles}) list->resize(in.step_count);
    const auto each = [&](auto&& found) {
        for (u32 step = 0; step < in.step_count; ++step)
            for (u32 k = 0; k < in.steps[step].code.count; ++k) found(step, in.instructions[in.steps[step].code.first + k]);
    };
    each([&](u32 step, const client_script_instruction& one) {
        const u64 id = in.steps[step].id;
        if (one.op == CLIENT_SCRIPT_OP_TOGGLE) toggles[step] = take(data, 1, 1);
        if (one.op == CLIENT_SCRIPT_OP_LIMIT) p.limits.push_back({id, limits[step] = take(data, 4, 4)});
        if (one.op == CLIENT_SCRIPT_OP_SHUFFLE) {
            const int count = static_cast<int>(in.operands[one.first]);
            ShuffledStep s{id, count, 0, 0, 0};
            if (count > 1) {
                s.index = take(data, 4, 4);
                s.state = take(data, 4, 4);
                s.order = take(data, static_cast<u32>(count) * 4, 4);
            }
            shuffles[step] = static_cast<u32>(p.shuffles.size());
            p.shuffles.push_back(s);
        }
    });
    const auto in_thread = [&](std::initializer_list<int> ops, std::vector<u32>& places, std::vector<Counter>& counters) {
        each([&](u32 step, const client_script_instruction& one) {
            if (std::ranges::find(ops, static_cast<int>(one.op)) == ops.end()) return;
            places[step] = take(thread_data, 4, 4);
            counters.push_back({in.steps[step].id, places[step]});
        });
    };
    in_thread({CLIENT_SCRIPT_OP_JOIN}, joins, p.joins);
    in_thread({CLIENT_SCRIPT_OP_WHILE, CLIENT_SCRIPT_OP_WHILE_IF}, whiles, p.whiles);
    in_thread({CLIENT_SCRIPT_OP_FOR}, for_loops, p.for_loops);
    in_thread({CLIENT_SCRIPT_OP_REPEAT, CLIENT_SCRIPT_OP_REPEAT_EVER}, repeats, p.repeats);
    if (thread_data == kThreadDataCounters) thread_data += 4;
    p.thread_data_size = round_up(thread_data, 8);
}

// The counters of listeners, waits and watches, and the order in which a save holds them.
void Builder::saved_counters() {
    for (u32 k = 0; k < in.listener_count; ++k) {
        const client_script_listener& l = in.listeners[k];
        // a listener some step also sends straight to stands there once more; it counts once
        const auto same = std::ranges::find_if(p.listeners, [&](const Listener& one) { return one.step == step_id(l.step) && one.event == l.event && (one.direct || l.direct); });
        const u32 counter = same != p.listeners.end() ? same->counter : take(data, 4, 4);
        p.listeners.push_back({l.event, step_id(l.step), static_cast<int>(l.limit), counter, l.direct != 0, l.once != 0,
                               condition(l.actor), condition(l.component), condition(l.gate)});
    }
    std::vector<bool> placed(in.step_count);
    const auto place_wait = [&](u32 step) {
        if (!placed[step]) waits[step] = take(data, 4, 4);
        placed[step] = true;
        return waits[step];
    };
    std::vector<u32> watched(in.watch_count, ~0u);
    const auto place_watch = [&](u32 k) {
        if (watched[k] == ~0u) watched[k] = take(data, 4, 4);
        return watched[k];
    };
    for (u32 k = 0; k < in.saved_count; ++k) {
        const client_script_saved& s = in.saved[k];
        u32 at = 0;
        if (s.of == 1) {
            at = p.listeners[s.index].counter;
        } else if (s.of == 2) {
            at = place_watch(s.index);
        } else {
            const u32 step = p.find_step(static_cast<i64>(s.key));
            at = step == kNoStep ? take(data, 4, 4) : place_wait(step);
        }
        if (s.in == 0) {
            p.events.push_back({s.key, at});
            continue;
        }
        std::vector<CounterGroup>& groups = s.in == 1 ? p.event_groups : p.variable_groups;
        if (groups.empty() || groups.back().group != s.group) groups.push_back({s.group, {}});
        groups.back().counters.push_back({s.key, at});
    }
    for (u32 step = 0; step < in.step_count; ++step)
        for (u32 k = 0; k < in.steps[step].code.count; ++k)
            if (in.instructions[in.steps[step].code.first + k].op == CLIENT_SCRIPT_OP_WAIT_EVENT) place_wait(step);
    for (u32 k = 0; k < in.wait_count; ++k)
        p.waits.push_back({in.waits[k].event, step_id(in.waits[k].step), place_wait(in.waits[k].step), condition(in.waits[k].actor)});
    for (u32 k = 0; k < in.watch_count; ++k) {
        const client_script_watch& w = in.watches[k];
        p.watches.push_back({step_id(w.step), static_cast<int>(w.limit), place_watch(k), p.variables[w.variable].at, w.from_outside != 0});
    }
    if (data == 0) data = 4;
    p.data_size = p.stopped_at = round_up(data, 8);
    p.initial.resize(p.data_size);
}

void Builder::steps_and_exits() {
    std::size_t room = 1;
    while (room < in.step_count * 2u + 1) room *= 2;
    p.step_at.resize(room);
    p.steps.resize(in.step_count);
    for (u32 k = 0; k < in.step_count; ++k) {
        p.steps[k].id = static_cast<i64>(in.steps[k].id);
        std::size_t at = Program::hash_of(p.steps[k].id) & (room - 1);
        while (p.step_at[at] != 0) at = (at + 1) & (room - 1);
        p.step_at[at] = k + 1;
    }
    if (p.find_step(p.nowhere) != kNoStep) p.nowhere = -2;
    while (p.find_step(p.nowhere) != kNoStep) --p.nowhere;
    for (u32 k = 0; k < in.exit_count; ++k) {
        const client_script_exit& exit = in.exits[k];
        p.exits.push_back({exit.pin, step_id(exit.to), exit.to == CLIENT_SCRIPT_NO_STEP ? kNoStep : exit.to});
    }
    for (u32 k = 0; k < in.step_count; ++k) {
        p.steps[k].first_exit = in.steps[k].exits.first;
        p.steps[k].exits = in.steps[k].exits.count;
    }
    for (u32 k = 0; k < in.clip_count; ++k) {
        p.clips.push_back({in.clips[k].start_us, in.clips[k].end_us, in.clips[k].length_us});
        p.steps[in.clips[k].step].clip = static_cast<int>(k);
    }
}

void Builder::types() {
    p.ports.resize(in.port_count);
    const auto take_ports = [&](u64 hash, const client_script_range& range, bool expression) {
        for (u32 k = 0; k < range.count; ++k) {
            const client_script_port& port = in.ports[range.first + k];
            const char* name = reinterpret_cast<const char*>(keep(port.text));
            p.ports[range.first + k] = {hash, name, port.type, expression, port.output != 0, port.present != 0, 0, nullptr};
        }
    };
    const auto limit = [&](u32 per_frame, u32 per_script) {
        if (per_frame == 0 && per_script == 0) return kNoLimit;
        p.type_limits.push_back({per_frame, per_script});
        return static_cast<u32>(p.type_limits.size() - 1);
    };
    for (u32 k = 0; k < in.step_type_count; ++k) {
        const client_script_step_type& type = in.step_types[k];
        p.step_types.push_back(type.hash);
        p.step_limit.push_back(limit(type.per_frame, type.per_script));
        take_ports(type.hash, type.ports, false);
    }
    for (u32 k = 0; k < in.expression_type_count; ++k) {
        const client_script_expression_type& type = in.expression_types[k];
        p.expression_types.push_back(type.hash);
        p.expression_limit.push_back(limit(type.per_frame, type.per_script));
        take_ports(type.hash, type.ports, true);
    }
}

void Builder::lists() {
    for (u32 k = 0; k < in.name_list_count; ++k) {
        const client_script_name_list& list = in.name_lists[k];
        NameList& own = p.names.emplace_back();
        own.type = list.type;
        for (u32 i = 0; i < list.names.count; ++i)
            own.names.push_back(const_cast<char*>(reinterpret_cast<const char*>(keep(in.names[list.names.first + i]))));
    }
    for (u32 k = 0; k < in.curve_count; ++k) {
        const client_script_curve& curve = in.curves[k];
        Curve& own = p.curves.emplace_back();
        std::memcpy(&own.fps, &curve.fps, 4);
        std::memcpy(&own.start, &curve.start, 4);
        std::memcpy(&own.end, &curve.end, 4);
        own.keys.resize(curve.keys.count);
        std::memcpy(own.keys.data(), in.curve_keys + curve.keys.first, curve.keys.count * sizeof(float));
    }
    for (u32 k = 0; k < in.entry_count; ++k) {
        const client_script_entry& entry = in.entries[k];
        const i64 step = step_id(entry.step);
        if (entry.when == 3) p.on_checkpoint.emplace_back(entry.checkpoint, step);
        else (entry.when == 0 ? p.on_initialize : entry.when == 1 ? p.on_autorun : p.on_run).push_back(step);
    }
}

void Builder::build() {
    p.threads = static_cast<int>(in.threads);
    p.thread_data = static_cast<int>(in.thread_data);
    p.node_bytes = 4;
    steps_and_exits();
    types();
    lay_out_data();
    lay_out_steps();
    saved_counters();
    lists();
    p.values.resize(in.value_count);
    for (u32 k = 0; k < in.value_count; ++k) BlockBuilder(*this, p.values[k], nullptr, 0).build(in.values[k].code);
    for (u32 k = 0; k < in.step_count; ++k) {
        Step& step = p.steps[k];
        BlockBuilder(*this, step.block, &step, k).build(in.steps[k].code);
        step.needs_data = std::any_of(step.block.ops.begin(), step.block.ops.end(), [](const Op& op) {
            return (op.code >= Code::Join && op.code <= Code::Spawn) || op.code == Code::CallFunction;
        });
    }

    p.arguments_at = static_cast<u32>(p.stopped_at + sizeof(Behind) + p.type_limits.size() * sizeof(TypeCount));
    if (std::ranges::any_of(p.steps, &Step::calls))
        p.argument_bytes = 8;   // a thread's place tells who called, parameters or not
        for (const Function& f : p.functions) p.argument_bytes = std::max(p.argument_bytes, round_up(f.block, 8));
    if (largest_save() > kLargestSave) throw Refused{"its saved state could be larger than the game's room for it"};
}

// Follows save(): the bytes it writes when every thread is taken.
u64 Builder::largest_save() const {
    constexpr u64 kCounter = 12, kNamed = 16;
    const auto counters = [](const std::vector<Counter>& list) { return 4 + list.size() * kCounter; };
    u64 bytes = 5 + counters(p.events) + 4 + 4 + 4 + p.functions.size() * 2 * kCounter + counters(p.limits) + 4;
    for (const auto* groups : {&p.event_groups, &p.variable_groups})
        for (const CounterGroup& group : *groups) bytes += 8 + counters(group.counters);
    for (const ShuffledStep& s : p.shuffles) bytes += kNamed + 4 * static_cast<u64>(s.count);
    bytes += 11 * 4;
    for (const Variable& v : p.variables) bytes += 8 + kKinds[v.kind].size;
    u64 call = 56;
    for (const Function& f : p.functions) {
        u64 arguments = 20;
        for (const Parameter& param : f.params) arguments += kNamed + kKinds[param.kind].size;
        call = std::max(call, arguments);
    }
    constexpr u64 kThread = 2 * 4 + 18 * 8 + 1 + 8 + 12;
    const u64 loops = 12 + counters(p.whiles) + counters(p.for_loops) + counters(p.repeats) + counters(p.joins) + 16;
    return bytes + 8 + static_cast<u64>(p.threads) * (kThread + call) + static_cast<u64>(p.thread_data) * loops;
}

}  // namespace

std::unique_ptr<Program> build_program(const client_script_program& in, std::string& why) {
    if (in.interface_version != CLIENT_SCRIPT_INTERFACE) {
        why = "the checker and the host are of different versions";
        return nullptr;
    }
    auto program = std::make_unique<Program>();
    try {
        Builder(in, *program).build();
    } catch (const Refused& refused) {
        why = refused.why;
        return nullptr;
    }
    return program;
}

}  // namespace script_host
