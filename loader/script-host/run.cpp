// Runs the instructions of one step or one value block. A step's answer is the exit the thread leaves by, -1 to stay.
#include "link.hpp"
#include "runtime.hpp"

#include <algorithm>
#include <climits>
#include <new>
#include <string_view>

namespace script_host {
namespace {

using ExistsFn = bool (*)(Thread*, actor_var_t, i64, i64);
using GroupFn = i64 (*)(Thread*, actor_var_t, i64);
using ReserveFn = void (*)(Thread*, actor_var_t, i64, i64, bool, bool, memslot_t*);
using FreeSlotFn = void (*)(Thread*, actor_var_t, i64, memslot_t);
using GetParamFn = void (*)(Thread*, actor_var_t, i64, i64, memslot_t, void*);
using SetParamFn = void (*)(Thread*, actor_var_t, i64, i64, void*, memslot_t);
using CallFn = void (*)(Thread*, actor_var_t, i64, memslot_t, i64, bool);
using UpdateGroupFn = void (*)(Thread*, actor_var_t, i64, i64);
using SentinelFn = int (*)(Thread*, actor_var_t, i64, memslot_t);
using OwnThreadFn = bool (*)(Thread*, actor_var_t, i64);
using CuesFn = void (*)(Thread*, actor_var_t, i64, memslot_t);

template <class T> T game(const Program& p, GameSlot slot) { return reinterpret_cast<T>(p.game[slot]); }

struct Frame {
    u8* at;
    u8* raw(u16 value) const { return at + value * 8u; }
    template <class T> T get(u16 value) const {
        T v;
        std::memcpy(&v, at + value * 8u, sizeof v);
        return v;
    }
    float f(u16 value) const { return get<float>(value); }
    u32   i(u16 value) const { return get<u32>(value); }
    int   s(u16 value) const { return get<int>(value); }
    u64   q(u16 value) const { return get<u64>(value); }
    u8    b(u16 value) const { return get<u8>(value); }
    const string_t&    text(u16 value) const { return *reinterpret_cast<const string_t*>(raw(value)); }
    const actor_var_t& actor(u16 value) const { return *reinterpret_cast<const actor_var_t*>(raw(value)); }

    void put(u16 value, u64 v) const { std::memcpy(at + value * 8u, &v, 8); }
    void put(u16 value, float v) const { put(value, static_cast<u64>(xf_raw(v))); }
    void put(u16 value, u32 v) const { put(value, static_cast<u64>(v)); }
    void put(u16 value, bool v) const { put(value, static_cast<u64>(v)); }
    template <class T> void put_whole(u16 value, const T& v) const { std::memcpy(at + value * 8u, &v, sizeof v); }
};

// What the game gets as an expression's inputs, and how it reads one of them.
struct Asked { const Ask* ask; const u8* frame; };

void answer(void* inputs, i64 name, int type, void* dest) {
    const Asked& asked = *static_cast<const Asked*>(inputs);
    for (const Input& in : asked.ask->inputs) {
        if (in.name != static_cast<u64>(name)) continue;
        if (in.value_type != type) return;
        const u8* from = in.fixed ? in.fixed : asked.frame + in.at;
        if (type == 4) *static_cast<u8*>(dest) = *from != 0;
        else if (type == 5) *static_cast<const void**>(dest) = from;
        else if (type == 6) copy_text(static_cast<char*>(dest), reinterpret_cast<const char*>(from));
        else std::memcpy(dest, from, in.width);
        return;
    }
}

// The log takes its values as a C call does, so each keeps its own type.
template <class... A> void write_trace(const Program& p, Graph* g, const TraceCall& trace, const Frame& frame, A... values) {
    constexpr std::size_t made = sizeof...(A);
    static_assert(made <= kTraceValues);
    if (made == trace.values.size()) {
        reinterpret_cast<LogFn>(p.game[kSlotLog])(g->name, trace.level, trace.text, values...);
    } else if constexpr (made < kTraceValues) {
        const auto [slot, type] = trace.values[made];
        if (type == 'f') write_trace(p, g, trace, frame, values..., static_cast<double>(frame.f(slot)));
        else if (type == 's') write_trace(p, g, trace, frame, values..., reinterpret_cast<u64>(frame.raw(slot)));
        else write_trace(p, g, trace, frame, values..., frame.q(slot));
    }
}

// A thread that goes on with what `t` holds.
Thread* child_of(const Program& p, Thread& t) {
    Thread* c = arm_thread(p, t.graph);
    if (c == nullptr) return nullptr;
    c->data = t.data;
    ++c->data->refcount;
    hold_arguments(p, *c, t.functioncalldata, extra_of(p, t).held);
    c->externalfunctioncallmemslot = t.externalfunctioncallmemslot;
    c->rootexternalfunctioncallmemslot = t.rootexternalfunctioncallmemslot;
    return c;
}

// Null, and the script stopped, when a save game named a thread that can't be.
Thread* spawned_by(const Program& p, Thread& t) {
    if (t.spawnedthread >= 0 && t.spawnedthread < p.threads) return &t.graph->threads[t.spawnedthread];
    stop_script(p, t.graph, "a step lost its thread");
    return nullptr;
}

void hold(int*& sentinel, int* counter) {
    sentinel = counter;
    if (counter) ++*counter;
}

bool passes(const GuardCheck& check, u8* at) {
    float reals[4] = {};
    i64 whole = 0;
    if (check.real) {
        std::memcpy(reals, at, check.size < 16 ? check.size : 16);
    } else if (check.size == 4) {
        int narrow;
        std::memcpy(&narrow, at, 4);
        whole = narrow;
    } else {
        std::memcpy(&whole, at, check.size < 8 ? check.size : 8);
    }
    const double value = check.real ? reals[0] : static_cast<double>(whole);
    const bool inside = value >= check.low && value <= check.high;
    switch (check.what) {
    case 1:
    case 5: return inside;
    case 2:
        for (const float real : reals)
            if ((xf_raw(real) & 0x7f800000u) == 0x7f800000u) return false;
        return true;
    case 3:
        if (!inside) std::memset(at, 0xFF, check.size);
        return true;
    case 4: return reals[0] * reals[0] + reals[1] * reals[1] + reals[2] * reals[2] + reals[3] * reals[3] > 0.0f;
    case 6: return value == check.low || value == check.high;
    }
    return false;
}

bool below_count(const Program& p, Thread& t, const GuardCheck& check, const u8* at) {
    alignas(16) u8 answer[768] = {};
    const ExpressionFn count = p.expression_functions[check.count];
    if (count == nullptr) return false;
    count(t, answer, nullptr, [](auto...) {});
    int index, most;
    std::memcpy(&index, at, 4);
    std::memcpy(&most, answer, 4);
    return index >= 0 && index < most;
}

bool in_list(const Program& p, Thread& t, const GuardCheck& check, const u8* at, const u8* frame) {
    const Ask& ask = p.asks[check.count];
    const ExpressionFn list = p.expression_functions[ask.function];
    if (list == nullptr) return false;
    alignas(16) u8 answers[768] = {};
    Asked asked{&ask, frame};
    list(t, answers, &asked, &answer);
    const Port& length = p.ports[p.list_length];
    int place, entries = 0;
    std::memcpy(&place, at, 4);
    length.set(answers, length.offset, &entries);
    return place >= 0 && place <= entries;
}

bool longer_than(const u8* text, double most) {
    u32 length = 0;
    while (length < 64 && text[length] != 0) ++length;
    return length > most;
}

bool within(const TypeLimit& limit, TypeCount& count, i64 now) {
    if (count.time != now) count = {now, 0, count.in_all};
    if ((limit.per_frame && count.in_frame >= limit.per_frame) || (limit.per_script && count.in_all >= limit.per_script)) return false;
    ++count.in_frame;
    ++count.in_all;
    return true;
}

// False: the game's function isn't called this time.
template <class Call> bool allowed(const Program& p, Thread& t, const Call& call, bool starts, u8* frame) {
    Graph* const g = t.graph;
    bool good = !starts || call.limit == kNoLimit || within(p.type_limits[call.limit], type_count(p, g, call.limit), g->gametime);
    for (const GuardCheck& check : call.guards) {
        const u8* const text = check.text ? check.text : frame + check.at;
        if (check.what == kLinkGuard) {
            good = good && is_link(text_input(text));
        } else if (check.what == kFlagGuard) {
            frame[check.at] = frame[check.at] != 0;
        } else if (check.what == kCountGuard) {
            good = good && below_count(p, t, check, frame + check.at);
        } else if (check.what == kPlaceGuard) {
            good = good && in_list(p, t, check, text, frame);
        } else if (check.what != kTextGuard) {
            good = good && passes(check, frame + check.at);
        } else if (longer_than(text, check.high)) {
            stop_script(p, g, "it made a text too long for the game");
            return false;
        }
    }
    if (!good && !behind(p, g).warned) {
        behind(p, g).warned = true;
        write_log(g->name, 8, "The map's script left out a step: a value the game can't take, or too often.");
    }
    return good;
}

i64 run_game_step(const Program& p, Thread& t, const StepRun& run, u8* frame) {
    const StepFn step = p.step_functions[run.function];
    if (t.nodestate <= 0 && step(t, nullptr) >= 0) return 0;
    if (!allowed(p, t, run, t.nodestate <= 0, frame)) return 0;
    for (const Push& push : run.pushes) {
        const Port& port = p.ports[push.port];
        port.set(t.nodebuffer, port.offset, const_cast<u8*>(push.fixed ? push.fixed : frame + push.at));
    }
#ifdef _WIN32
    if (p.step_types[run.function] == kOpenLinkStep) before_link_step(&t);
#endif
    return step(t, nullptr);
}

i64 loop_while(const Program& p, Thread& t, u32 counter, bool loops) {
    Graph* g = t.graph;
    if (t.spawnedthread == -1) {
        if (!loops) return 1;
        if (Thread* c = child_of(p, t)) {
            c->currentnode = next_step(p, t.currentnode, 0);
            hold(c->function_complete_sentinel, t.function_complete_sentinel);
            c->manualupdate = true;
            c->updategroup = t.updategroup;
            hold(c->while_sentinel, &counter_at(t.data, counter));
            t.spawnedthread = c - g->threads;
        }
    }
    if (t.spawnedthread != -1) {
        Thread* c = spawned_by(p, t);
        if (c == nullptr) return -1;
        execute_thread(p, *c);
        if (!stopped(p, g) && counter_at(t.data, counter) == 0) t.spawnedthread = -1;
    }
    return -1;
}

i64 loop_for(const Program& p, Thread& t, u32 counter, int bound) {
    Graph* g = t.graph;
    int* index = static_cast<int*>(t.nodebuffer);
    if (t.nodestate == 0) {
        *index = 0;
        t.nodestate = 1;
    }
    while (*index < bound) {
        if (t.spawnedthread == -1) {
            Thread* c = child_of(p, t);
            if (c == nullptr) return -1;
            c->currentnode = next_step(p, t.currentnode, 0);
            c->manualupdate = true;
            c->updategroup = t.updategroup;
            c->iteratorcount = *index;
            hold(c->forloop_sentinel, &counter_at(t.data, counter));
            t.spawnedthread = c - g->threads;
        }
        Thread* c = spawned_by(p, t);
        if (c == nullptr) return -1;
        execute_thread(p, *c);
        if (stopped(p, g) || counter_at(t.data, counter) != 0) return -1;
        t.spawnedthread = -1;
        ++*index;
    }
    return 1;
}

i64 start_round(const Program& p, Thread& t, u32 counter, const int* bound) {
    int* run = static_cast<int*>(t.nodebuffer);
    if (bound) {
        if (t.nodestate == 0) {
            *run = 0;
            t.nodestate = 1;
        }
        if (*run >= *bound) return 1;
    }
    if (Thread* c = child_of(p, t)) {
        hold(c->function_complete_sentinel, t.function_complete_sentinel);
        hold(c->repeat_sentinel, &counter_at(t.data, counter));
        c->currentnode = next_step(p, t.currentnode, 0);
        if (bound) c->iteratorcount = (*run)++;
    }
    return -1;
}

i64 spawn_timeline(const Program& p, Thread& t, const std::vector<SpawnRow>& rows) {
    int* running = static_cast<int*>(t.nodebuffer);
    i64* result = reinterpret_cast<i64*>(running + 1);
    i64 kept = 0;
    if (t.nodestate != 0) {
        std::memcpy(&kept, result, 8);
        return t.nodestate == 1 && *running > 0 ? -1 : kept;
    }
    *running = 0;
    std::memcpy(result, &kept, 8);
    for (const SpawnRow& row : rows) {
        if (t.fastforward && row.skipped) continue;
        Thread* c = child_of(p, t);
        if (c == nullptr) continue;
        ++*running;
        c->currentnode = row.step;
        c->timeline_sentinel = running;
        c->timeline_result = result;
        c->spawntime = t.graph->gametime;
        c->starttime = row.clip ? -1 : t.graph->gametime;
        c->timelinestarttime = t.starttime;
        c->endtime = row.clip ? -1 : 0;
        c->updategroup = t.updategroup;
    }
    t.nodestate = 1;
    return -1;
}

void fork(const Program& p, Thread& t, u64 pin) {
    Thread* c = child_of(p, t);
    if (c == nullptr) return;
    c->currentnode = next_step(p, t.currentnode, pin);
    c->updategroup = t.updategroup;
    static constexpr int* Thread::* kSentinels[] = {
        &Thread::event_sentinel, &Thread::function_complete_sentinel, &Thread::function_semaphor_sentinel, &Thread::timeline_sentinel,
        &Thread::while_sentinel, &Thread::forloop_sentinel, &Thread::repeat_sentinel, &Thread::r15playcinobjective_sentinel};
    for (int* Thread::* s : kSentinels) hold(c->*s, t.*s);
}

// `call` hands a value to another script or gets one from it. False: that script holds another kind there.
template <class Call> bool pass(const Program& p, Graph* g, char type, const Call& call) {
    passing.type = type;
    passing.refused = false;
    call();
    passing.type = 0;
    if (passing.refused && !behind(p, g).mismatched) {
        behind(p, g).mismatched = true;
        write_log(g->name, 8, "The map's script and the one it calls don't mean the same kind of value; it isn't passed.");
    }
    return !passing.refused;
}

i64 deal(Graph* g, const ShuffledStep& s, bool again) {
    int& index = counter_at(g->data, s.index);
    int* order = &counter_at(g->data, s.order);
    if (index >= s.count) {
        index = 0;
        if (again) {   // the round's last exit doesn't open the next one
            ShuffleRandom random{counter_at(g->data, s.state)};
            const unsigned opener = random() % static_cast<unsigned>(s.count - 1);
            const int first = order[opener];
            order[opener] = order[0];
            order[0] = first;
            Shuffle(order + 1, s.count - 1, random);
        }
    }
    return order[index++];
}

void copy_sized(void* to, const void* from, u8 size) {
    switch (size) {
    case 1: std::memcpy(to, from, 1); break;
    case 4: std::memcpy(to, from, 4); break;
    case 8: std::memcpy(to, from, 8); break;
    case 24: std::memcpy(to, from, 24); break;
    default: std::memcpy(to, from, size);
    }
}

// Into a value, whose first 8 bytes are zero-extended.
void load_sized(const Frame& frame, u16 value, const void* from, u8 size) {
    if (size < 8) frame.put(value, u64{0});
    copy_sized(frame.raw(value), from, size);
}

u32 wide(const Op& op) { return op.c | static_cast<u32>(op.d) << 16; }

struct OutsideCall { actor_var_t actor; i64 target; memslot_t slot; };

// The processor stops a compiled script there; the host answers 0, or the lowest number.
bool no_quotient(int a, int b) {
    const bool none = b == 0 || (b == -1 && a == INT_MIN);
    if (none) compiled_script_crashes();
    return none;
}

i64 run_ops(const Program& p, Thread& t, const Block& block, const Frame v) {
    Graph* const g = t.graph;
    char* const d = g->data;
    const bool& ended = stopped(p, g);
    Thread* called = nullptr;
    OutsideCall outside{};
    // a call that already runs passes over its arguments
    const auto before = [](const Op* op, Code code) {
        while (op->code != code) ++op;
        return op - 1;
    };

    for (const Op* op = block.ops.data();; ++op) {
        const u16 dst = op->dst, a = op->a, b = op->b;
        switch (op->code) {
        case Code::Const: copy_sized(v.raw(dst), &p.constants[op->x], op->size); break;
        case Code::LoadVariable: load_sized(v, dst, d + op->x, op->size); break;
        case Code::LoadParameter:
        case Code::LoadText:
            if (t.functioncalldata == nullptr) {
                // a loop whose body runs doesn't use its condition, and a compiled one doesn't read it then
                const u32 step = p.find_step(t.currentnode);
                if (op->code == Code::LoadParameter && t.spawnedthread != -1 && step != kNoStep && p.steps[step].block.ops.back().code == Code::WhileIf) {
                    v.put(dst, u64{0});
                    break;
                }
                stop_script(p, g, "it reads a parameter outside a function");
                return -1;
            }
            if (op->code == Code::LoadParameter) {
                load_sized(v, dst, static_cast<const char*>(t.functioncalldata) + op->x, op->size);
            } else {
                std::memset(v.raw(dst), 0, 64);
                copy_text(reinterpret_cast<char*>(v.raw(dst)), static_cast<const char*>(t.functioncalldata) + op->x);
            }
            break;
        case Code::GameTime: v.put(dst, static_cast<u64>(g->gametime)); break;
        case Code::GameDelta: v.put(dst, static_cast<u64>(g->deltatime)); break;
        case Code::GameSeed: v.put(dst, static_cast<u32>(g->seed)); break;
        case Code::GameClosing: v.put(dst, g->shuttingdown); break;
        case Code::ThreadStart: v.put(dst, static_cast<u64>(t.starttime)); break;
        case Code::ThreadSpawn: v.put(dst, static_cast<u64>(t.spawntime)); break;
        case Code::ThreadTimeline: v.put(dst, static_cast<u64>(t.timelinestarttime)); break;
        case Code::ThreadEnd: v.put(dst, static_cast<u64>(t.endtime)); break;
        case Code::ThreadActor: v.put(dst, static_cast<u64>(t.sourceactor)); break;
        case Code::ThreadLoop: v.put(dst, static_cast<u32>(t.iteratorcount)); break;

        case Code::AddF: v.put(dst, v.f(a) + v.f(b)); break;
        case Code::SubF: v.put(dst, v.f(a) - v.f(b)); break;
        case Code::MulF: v.put(dst, v.f(a) * v.f(b)); break;
        case Code::DivF: v.put(dst, v.f(a) / v.f(b)); break;
        case Code::DivZeroF: v.put(dst, v.f(b) == 0.0f && !may_log() ? v.f(a) : xf_realdiv(t, v.f(a), v.f(b))); break;   // it logs
        case Code::RoundF: v.put(dst, xf_round(v.f(a), v.i(b))); break;
        case Code::PowF: v.put(dst, xf_powi(v.f(a), v.i(b))); break;
        case Code::LerpF: v.put(dst, (1.0f - v.f(op->c)) * v.f(a) + v.f(op->c) * v.f(b)); break;
        case Code::SinF: v.put(dst, xf_sin(v.f(a))); break;
        case Code::InvSqrtF: v.put(dst, xf_invsqrt(v.f(a))); break;
        case Code::AcosF: v.put(dst, xf_invcos(v.f(a))); break;
        case Code::AtanF: v.put(dst, xf_invtan(v.f(a))); break;
        case Code::MinF: v.put(dst, v.f(a) < v.f(b) ? v.f(a) : v.f(b)); break;
        case Code::MaxF: v.put(dst, v.f(a) > v.f(b) ? v.f(a) : v.f(b)); break;
        case Code::AbsF: v.put(dst, v.i(a) & 0x7fffffffu); break;
        case Code::NegF: v.put(dst, v.i(a) ^ 0x80000000u); break;
        case Code::GtF: v.put(dst, v.f(a) > v.f(b)); break;
        case Code::GeF: v.put(dst, v.f(a) >= v.f(b)); break;
        case Code::NeF: v.put(dst, v.f(a) != v.f(b)); break;
        case Code::UnorderedF: v.put(dst, v.f(a) != v.f(a) || v.f(b) != v.f(b)); break;
        case Code::EqUnorderedF: v.put(dst, !(v.f(a) < v.f(b) || v.f(a) > v.f(b))); break;

        case Code::Not: v.put(dst, v.b(a) == 0); break;
        case Code::Select: copy_sized(v.raw(dst), v.raw(is_true(v.raw(a), static_cast<char>(op->x)) ? b : op->c), op->size); break;
        case Code::BoolToInt: v.put(dst, static_cast<u32>(v.b(a))); break;

        case Code::AddI: v.put(dst, v.i(a) + v.i(b)); break;
        case Code::SubI: v.put(dst, v.i(a) - v.i(b)); break;
        case Code::MulI: v.put(dst, v.i(a) * v.i(b)); break;
        case Code::AndI: v.put(dst, v.i(a) & v.i(b)); break;
        case Code::OrI: v.put(dst, v.i(a) | v.i(b)); break;
        case Code::XorI: v.put(dst, v.i(a) ^ v.i(b)); break;
        case Code::ShlI: v.put(dst, v.i(a) << (v.i(b) & 31u)); break;
        case Code::ShrI: v.put(dst, v.i(a) >> (v.i(b) & 31u)); break;
        case Code::SarI: v.put(dst, static_cast<u32>(v.s(a) >> (v.i(b) & 31u))); break;
        case Code::MulHighI: v.put(dst, static_cast<u32>((static_cast<i64>(v.s(a)) * v.s(b)) >> 32)); break;
        case Code::DivI: v.put(dst, no_quotient(v.s(a), v.s(b)) && v.i(b) == 0 ? 0u : static_cast<u32>(static_cast<i64>(v.s(a)) / v.s(b))); break;
        case Code::RemI: v.put(dst, no_quotient(v.s(a), v.s(b)) && v.i(b) == 0 ? 0u : static_cast<u32>(static_cast<i64>(v.s(a)) % v.s(b))); break;
        case Code::EqI: v.put(dst, v.i(a) == v.i(b)); break;
        case Code::NeI: v.put(dst, v.i(a) != v.i(b)); break;
        case Code::UgtI: v.put(dst, v.i(a) > v.i(b)); break;
        case Code::UgeI: v.put(dst, v.i(a) >= v.i(b)); break;
        case Code::UltI: v.put(dst, v.i(a) < v.i(b)); break;
        case Code::UleI: v.put(dst, v.i(a) <= v.i(b)); break;
        case Code::GtI: v.put(dst, v.s(a) > v.s(b)); break;
        case Code::GeI: v.put(dst, v.s(a) >= v.s(b)); break;
        case Code::LtI: v.put(dst, v.s(a) < v.s(b)); break;
        case Code::LeI: v.put(dst, v.s(a) <= v.s(b)); break;
        case Code::IntToF: v.put(dst, static_cast<float>(v.s(a))); break;
        case Code::UnsignedToF: v.put(dst, static_cast<float>(v.i(a))); break;
        case Code::FToInt: v.put(dst, static_cast<u32>(static_cast<int>(v.f(a)))); break;
        case Code::LongToF: v.put(dst, static_cast<float>(static_cast<i64>(v.q(a)))); break;
        case Code::LongLow: v.put(dst, v.i(a)); break;
        case Code::IntToLong: v.put(dst, static_cast<u64>(static_cast<i64>(v.s(a)))); break;
        case Code::SubQ: v.put(dst, v.q(a) - v.q(b)); break;
        case Code::EqQ: v.put(dst, v.q(a) == v.q(b)); break;
        case Code::NeQ: v.put(dst, v.q(a) != v.q(b)); break;

        case Code::ActorSpace: v.put(dst, static_cast<u64>(v.actor(a).gamespace)); break;
        case Code::ActorIndex: v.put(dst, static_cast<u32>(static_cast<u16>(v.actor(a).idx))); break;
        case Code::ActorIndexHigh: v.put(dst, static_cast<u32>(v.actor(a).idx) >> 16); break;
        case Code::ActorGeneration: v.put(dst, static_cast<u32>(static_cast<u16>(v.actor(a).genidx))); break;
        case Code::ActorName: v.put(dst, static_cast<u64>(v.actor(a).nodeid)); break;
        case Code::ActorJoin: v.put_whole(dst, actor_var_t{static_cast<i64>(v.q(a)), v.s(b), v.s(op->c), static_cast<i64>(v.q(op->d))}); break;
        case Code::ActorNamed: v.put_whole(dst, actor_var_t{-1, -1, 0xFFFF, static_cast<i64>(v.q(a))}); break;

        case Code::TextFirst: v.put(dst, static_cast<u32>(v.b(a))); break;
        case Code::TextJoin: v.put_whole(dst, xs_concat(v.text(a), v.text(b))); break;
        case Code::TextCompare: v.put(dst, xs_compare(v.text(a), v.text(b), true)); break;
        case Code::TextCompareNoCase: v.put(dst, xs_compare(v.text(a), v.text(b), false)); break;
        case Code::TextLength: v.put(dst, xs_length(v.text(a))); break;
        case Code::TextPart: v.put_whole(dst, xs_substring(v.text(a), v.i(b), v.i(op->c))); break;
        case Code::TextUpper: v.put_whole(dst, xs_upper(v.text(a))); break;

        case Code::Vec2: v.put_whole(dst, real2_t{v.f(a), v.f(b)}); break;
        case Code::Vec3: v.put_whole(dst, real3_t{v.f(a), v.f(b), v.f(op->c)}); break;
        case Code::Vec4: v.put_whole(dst, real4_t{v.f(a), v.f(b), v.f(op->c), v.f(op->d)}); break;
        case Code::Asset: v.put_whole(dst, assetelement_t{static_cast<i64>(v.q(a)), static_cast<i64>(v.q(b)), static_cast<i64>(v.q(op->c)), static_cast<i64>(v.q(op->d))}); break;
        case Code::Lane: load_sized(v, dst, v.raw(a) + op->x, op->size); break;

        case Code::Clear: std::memset(v.at + op->x, 0, op->size); break;
        case Code::Fill: copy_sized(v.at + op->x, v.raw(a), op->size); break;
        case Code::AskRun: {
            const Ask& ask = p.asks[op->x];
            if (!allowed(p, t, ask, true, v.at)) {
                if (ended) return -1;
                std::memset(v.at + ask.out, 0, 768);
                break;
            }
            Asked asked{&ask, v.at};
            p.expression_functions[ask.function](t, v.at + ask.out, &asked, &answer);
            if (ended) return -1;
            break;
        }
        case Code::Out: {
            const Port& port = p.ports[op->x];
            std::memset(v.raw(dst), 0, op->size);
            port.set(v.raw(a), port.offset, v.raw(dst));
            if (op->size == 64) v.raw(dst)[63] = 0;
            break;
        }
        case Code::Return: return 0;
        case Code::Trace:
            if (may_log()) write_trace(p, g, p.traces[op->x], v);
            break;

        case Code::CallValue:
            v.put(dst, u64{0});
            if (!run_value(p, t, p.values[op->x], v.raw(dst))) return -1;
            break;
        case Code::Curve: {
            const Curve& curve = p.curves[op->x];
            spend(p, g, curve.keys.size() / 8);
            const float frame = static_cast<float>(g->gametime - t.timelinestarttime) * curve.fps / 1e6f;
            v.put(dst, sample_curve(curve.keys.data(), static_cast<int>(curve.keys.size()), curve.start, curve.end, frame));
            break;
        }
        case Code::Delay:
            if (t.needsdelayinit) return -1;
            break;
        case Code::FillBuffer: copy_text(reinterpret_cast<char*>(p.memory[op->x].get()), v.text(a).data); break;
        case Code::RunStep: return run_game_step(p, t, p.runs[op->x], v.at);
        case Code::RunClip: {
            const i64 r = run_game_step(p, t, p.runs[op->x], v.at);
            if (r == -1 || ended) return -1;
            if (r != 0 && t.timeline_sentinel && *t.timeline_result == 0) *t.timeline_result = r;
            break;
        }

        case Code::StoreVariable: copy_sized(d + op->x, v.raw(a), op->size); break;
        case Code::StoreParameter:
        case Code::StoreText:
            if (t.functioncalldata == nullptr) {
                stop_script(p, g, "it writes a parameter outside a function");
                return -1;
            }
            if (op->code == Code::StoreParameter) copy_sized(static_cast<char*>(t.functioncalldata) + op->x, v.raw(a), op->size);
            else copy_text(static_cast<char*>(t.functioncalldata) + op->x, v.text(a).data);
            break;
        case Code::StoreName:
            std::memcpy(d + op->x + 16, v.raw(a), 8);
            std::memset(d + op->x + 8, 0xFF, 6);
            break;
        case Code::FlagByName:
            spend(p, g, p.flags.size() / 8);
            for (const Variable& flag : p.flags)
                if (flag.name == v.q(a)) d[flag.at] = static_cast<char>(op->x);
            break;
        case Code::Watch: start_watch(p, g, p.watches[op->x], &p.constants[wide(*op)], op->size); break;

        case Code::Leave: return static_cast<i64>(p.constants[op->x]);
        case Code::LeavePast:
            if (t.endtime > 0 && t.endtime <= g->gametime) return static_cast<i64>(p.constants[op->x]);
            break;
        case Code::LeaveEnding:
            if (t.endtime > 0) return static_cast<i64>(p.constants[op->x]);
            break;
        case Code::Pick: return static_cast<i64>(p.constants[op->x + !is_true(v.raw(a), static_cast<char>(op->size))]);
        case Code::HoldUntil: return is_true(v.raw(a), static_cast<char>(op->size)) ? static_cast<i64>(p.constants[op->x]) : -1;
        case Code::WaitEvent: {
            if (t.endtime > 0) return 0;
            int& heard = counter_at(d, op->x);
            if (!t.nodestate) {
                heard = 0;
                t.nodestate = 1;
            }
            if (!heard) return -1;
            --heard;
            return 0;
        }
        case Code::Switch: {
            const u64 key = v.q(a);
            if (key == ~0ull) return static_cast<i64>(p.constants[op->x + 1]);
            spend(p, g, p.cases[wide(*op)].size() / 8);
            for (const auto& [value, pin] : p.cases[wide(*op)])
                if (value == key) return static_cast<i64>(pin);
            return static_cast<i64>(p.constants[op->x]);
        }
        case Code::Random: return t.starttime % static_cast<i64>(op->x);
        case Code::Toggle:
            d[op->x] = !d[op->x];
            return d[op->x] ? 0 : 1;
        case Code::Limit: {
            int& runs = counter_at(d, op->x);
            if (runs >= static_cast<int>(wide(*op))) return 1;
            ++runs;
            return 0;
        }
        case Code::Shuffle:
            spend(p, g, static_cast<u64>(p.shuffles[op->x].count) / 4);
            return p.shuffles[op->x].count < 2 ? 0 : deal(g, p.shuffles[op->x], op->size != 0);
        case Code::Join: {
            int& arrived = counter_at(t.data, op->x);
            if (++arrived != static_cast<int>(wide(*op))) return 1;
            arrived = 0;
            return 0;
        }

        case Code::Fork: fork(p, t, p.constants[op->x]); break;
        case Code::While: return loop_while(p, t, op->x, true);
        case Code::WhileIf: return loop_while(p, t, op->x, is_true(v.raw(a), static_cast<char>(op->size)));
        case Code::For: return loop_for(p, t, op->x, v.s(a));
        case Code::RepeatBegin:
            if (counter_at(t.data, op->x) > 0) return -1;
            break;
        case Code::Repeat: {
            const int bound = v.s(a);
            return start_round(p, t, op->x, &bound);
        }
        case Code::RepeatEver: return start_round(p, t, op->x, nullptr);
        case Code::Spawn: return spawn_timeline(p, t, p.spawns[op->x]);

        case Code::Send:
        case Code::SendOne: {
            GraphEvent ev{static_cast<i64>(v.q(a)), v.actor(b), v.actor(b).nodeid, static_cast<i64>(v.q(op->c)), p.constants[op->x]};
            if (op->code == Code::SendOne) start_listener(p, g, p.listeners[op->d], ev);
            else if (p.send) p.send(g, &ev);
            else send_event(p, g, &ev);
            if (ended) return -1;
            break;
        }

        case Code::CallFunction: {
            const Function& f = p.functions[op->x];
            char* nb = static_cast<char*>(t.nodebuffer);
            std::memcpy(nb + 8, &f.names.front(), 8);
            if (t.spawnedthread != -1) {
                op = before(op, Code::CallRun);
                break;
            }
            if (!room_for_arguments(p, t)) return -1;
            called = child_of(p, t);
            if (called == nullptr) return -1;
            called->currentnode = f.start;
            called->function_complete_sentinel = reinterpret_cast<int*>(nb);
            *reinterpret_cast<int*>(nb) = 1;
            hold_arguments(p, *called, nullptr, nullptr);
            called->rootexternalfunctioncallmemslot = called->externalfunctioncallmemslot = -1;
            clear_arguments(f, arguments_of(p, t));
            break;
        }
        case Code::StoreArgument: copy_sized(arguments_of(p, t) + op->x, v.raw(a), op->size); break;
        case Code::StoreArgumentText: copy_text(arguments_of(p, t) + op->x, v.text(a).data); break;
        case Code::CallRun:
            if (called) {
                hold_arguments(p, *called, arguments_of(p, t), extra_of(p, t).arguments);
                called->manualupdate = true;
                called->updategroup = t.updategroup;
                called->rootexternalfunctioncallmemslot = t.rootexternalfunctioncallmemslot;
                t.spawnedthread = called - g->threads;
            }
            if (t.spawnedthread != -2) {
                Thread* c = spawned_by(p, t);
                if (c == nullptr) return -1;
                execute_thread(p, *c);
                if (ended) return -1;
                if (c->currentnode == -1) t.spawnedthread = -2;
            }
            if (*static_cast<const int*>(t.nodebuffer) > 0) return -1;
            break;
        case Code::LoadResult: load_sized(v, dst, arguments_of(p, t) + op->x, op->size); break;
        case Code::LoadResultText:
            std::memset(v.raw(dst), 0, 64);
            copy_text(reinterpret_cast<char*>(v.raw(dst)), arguments_of(p, t) + op->x);
            break;

        case Code::ExternalBegin:
            if (t.spawnedthread == -1) break;
            if (op->size == 0) return 0;
            op = before(op, Code::ExternalRun);
            break;
        case Code::External: {
            const i64 function = static_cast<i64>(p.constants[op->x]);
            const bool waits = (op->size & 1) != 0;
            outside.target = static_cast<i64>(v.q(a));
            outside.actor = v.actor(b);
            outside.slot = {-1, -1};
            if (!game<ExistsFn>(p, kSlotExists)(&t, outside.actor, outside.target, function)) return 0;
            game<ReserveFn>(p, kSlotReserve)(&t, outside.actor, outside.target, function, !waits, (op->size & 2) != 0, &outside.slot);
            if (outside.slot.a == -1 || outside.slot.b == -1) return 0;
            passing.opened = true;
            char* nb = static_cast<char*>(t.nodebuffer);
            std::memcpy(nb, &function, 8);
            std::memcpy(nb + 8, &outside.slot, 8);
            std::memcpy(nb + 0x18, &outside.actor, 24);
            std::memcpy(nb + 0x30, &outside.target, 8);
            break;
        }
        case Code::ExternalArgument: {
            alignas(8) u8 value[64] = {};
            copy_sized(value, v.raw(a), op->size);
            pass(p, g, static_cast<char>(op->b), [&] {
                game<SetParamFn>(p, kSlotSetParam)(&t, outside.actor, outside.target, static_cast<i64>(p.constants[op->x]), value, outside.slot);
            });
            break;
        }
        case Code::ExternalRun: {
            const bool waits = (op->size & 1) != 0;
            char* nb = static_cast<char*>(t.nodebuffer);
            i64 group = -1;
            if (t.spawnedthread == -1) {
                if (waits) {
                    const bool own = game<OwnThreadFn>(p, kSlotOwnThread)(&t, outside.actor, outside.target);
                    if (t.updategroup != -1 || own) group = game<GroupFn>(p, kSlotGroup)(&t, outside.actor, outside.target);
                    std::memcpy(nb + 0x10, &group, 8);
                }
                game<CallFn>(p, kSlotCall)(&t, outside.actor, outside.target, outside.slot, group, (op->size & 2) != 0);
                passing.opened = false;
                if (ended) return -1;
                t.spawnedthread = 1;
            }
            if (!waits) break;
            std::memcpy(&outside.slot, nb + 8, 8);
            std::memcpy(&group, nb + 0x10, 8);
            std::memcpy(&outside.actor, nb + 0x18, 24);
            std::memcpy(&outside.target, nb + 0x30, 8);
            if (group != -1) game<UpdateGroupFn>(p, kSlotUpdateGroup)(&t, outside.actor, outside.target, group);
            const int pending = game<SentinelFn>(p, kSlotSentinel)(&t, outside.actor, outside.target, outside.slot);
            game<CuesFn>(p, kSlotCues)(&t, outside.actor, outside.target, outside.slot);
            if (pending > 0 || ended) return -1;
            break;
        }
        case Code::ExternalResult: {
            alignas(8) u8 value[64] = {};
            copy_sized(value, d + op->x, op->size);
            const bool passed = pass(p, g, static_cast<char>(op->b), [&] {
                game<GetParamFn>(p, kSlotGetParam)(&t, outside.actor, outside.target, static_cast<i64>(p.constants[wide(*op)]), outside.slot, value);
            });
            if (!passed) break;
            if (op->size == 64) value[63] = 0;
            if (op->size == 1) value[0] = value[0] != 0;
            copy_sized(d + op->x, value, op->size);
            break;
        }
        case Code::ExternalEnd: game<FreeSlotFn>(p, kSlotFreeSlot)(&t, outside.actor, outside.target, outside.slot); break;

        case Code::Missing: stop_script(p, g, "it needs a step the game doesn't have"); return -1;
        }
    }
}

// `result` is null for a step.
i64 run_block(const Program& p, Thread& t, const Block& block, void* result) {
    Work& own = work;
    Behind& limits = behind(p, t.graph);
    const u32 instructions = static_cast<u32>(block.ops.size());
    if (own.memory == nullptr) own.memory = new (std::nothrow) u8[kFrameMemory];   // kept: the game's threads stay
    if (limits.left < instructions || own.memory == nullptr || own.used + block.frame > kFrameMemory) {
        stop_script(p, t.graph, limits.left < instructions ? "it did too much in one frame" : "its calls go too deep");
        return -1;
    }
    limits.left -= instructions;
    const Frame frame{own.memory + own.used};
    own.used += block.frame;
    const i64 pin = run_ops(p, t, block, frame);
    if (result) copy_sized(result, frame.raw(block.result), block.result_size);
    own.used -= block.frame;
    return pin;
}

}  // namespace

bool is_true(const void* value, char type) {
    if (type == 'f') {
        float f;
        std::memcpy(&f, value, 4);
        return f != 0.0f;
    }
    if (type == 'b') return *static_cast<const u8*>(value) != 0;
    u64 q = 0;
    std::memcpy(&q, value, type == 'q' ? 8 : 4);
    return q != 0;
}

bool run_value(const Program& p, Thread& t, const Block& block, void* result) {
    run_block(p, t, block, result);
    return !stopped(p, t.graph);
}

i64 run_step_inside(const Program& p, Thread& t, u32 step) {
    if (t.data == nullptr && p.steps[step].needs_data) {
        stop_script(p, t.graph, "a thread lost its data");
        return -1;
    }
    return run_block(p, t, p.steps[step].block, nullptr);
}

i64 run_step(const Program& p, Thread& t, u32 step) {
    if (p.steps[step].clip < 0) return run_step_inside(p, t, step);
    const Clip& clip = p.clips[static_cast<u32>(p.steps[step].clip)];
    Graph* g = t.graph;
    if (t.endtime == -1) t.endtime = t.timelinestarttime + clip.end;
    if (t.starttime == -1) t.starttime = t.timelinestarttime + clip.start;
    if (t.fastforward) {
        t.overridetime = clip.length;
        run_step_inside(p, t, step);
        return 0;
    }
    if (t.timeline_result == nullptr) {
        stop_script(p, g, "a clip runs outside a timeline");
        return -1;
    }
    if (t.nodestate == 0 && (g->aborting || t.spawntime > t.endtime)) {
        *t.timeline_result = 0;
        return 0;
    }
    const i64 r = *t.timeline_result;
    if ((r == 0 || r == -1) && g->gametime < t.starttime) return g->gametime >= t.endtime ? 0 : -1;
    if ((t.timeline_sentinel && *t.timeline_sentinel <= 0) || !(r == 0 || r == -1)) {
        t.endtime = g->gametime;
        if (g->gametime < t.starttime) return 0;
    }
    const i64 ret = run_step_inside(p, t, step);
    return t.endtime > 0 && g->gametime < t.endtime ? -1 : ret;
}

}  // namespace script_host
