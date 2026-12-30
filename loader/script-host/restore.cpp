// Reads the saved form back. A save can be old, damaged or edited: every read ends at its end, every number is looked
// up in the program, and a save that doesn't fit leaves the script as new.
#include "runtime.hpp"

#include <algorithm>

namespace script_host {
namespace {

constexpr u8  kSavedKinds[] = {kReal, kReal2, kReal3, kReal4, kRotation, kInt, kSymbol, kSoundSymbol, kFlag, kString, kActor};
constexpr u64 kNone = ~0ull;

struct Reader {
    const char* at;
    const char* end;
    bool        bad = false;

    // Null when so much isn't left.
    const char* take(i64 size) {
        if (bad || size < 0 || size > end - at) {
            bad = true;
            return nullptr;
        }
        const char* here = at;
        at += size;
        return here;
    }
    template <class T> T number() {
        T value{};
        if (const char* from = take(sizeof value)) std::memcpy(&value, from, sizeof value);
        return value;
    }
    void bytes(void* to, u32 size) {
        if (const char* from = take(size)) std::memcpy(to, from, size);
    }
    void text(char* to) {
        const char* stop = std::find(at, end, '\0');
        const char* from = take(stop - at + 1);
        if (from) copy_text(to, from);
    }
    int count() {
        const int n = number<int>();
        if (n < 0) bad = true;
        return bad ? 0 : n;
    }
    void skip_rows(int size) { take(static_cast<i64>(count()) * size); }
};

const Step* step_of(const Program& p, const Thread& t) {
    const u32 step = t.currentnode == -1 ? kNoStep : p.find_step(t.currentnode);
    return step == kNoStep ? nullptr : &p.steps[step];
}

void read_counters(Reader& in, const std::vector<Counter>& counters, void* base) {
    for (int n = in.count(); n > 0 && !in.bad; --n) {
        const u64 key = in.number<u64>();
        const int value = in.number<int>();
        for (const Counter& c : counters)
            if (c.key == key) counter_at(base, c.at) = value;
    }
}

void read_groups(Reader& in, const std::vector<CounterGroup>& groups, void* base) {
    static const std::vector<Counter> none;
    for (int n = in.count(); n > 0 && !in.bad; --n) {
        const u64 group = in.number<u64>();
        const std::vector<Counter>* counters = &none;
        for (const CounterGroup& own : groups)
            if (own.group == group) counters = &own.counters;
        read_counters(in, *counters, base);
    }
}

void read_functions(Reader& in, const Program& p, Graph* g) {
    for (int n = in.count(); n > 0 && !in.bad; --n) {
        const Function* f = p.function_named(in.number<u64>());
        const int running = in.number<int>();
        if (f == nullptr) continue;
        counter_at(g->data, f->counter) = running;
        if (f->full_running == 0) continue;
        in.number<u64>();
        counter_at(g->data, f->full_counter) = in.number<int>();
    }
}

void read_shuffles(Reader& in, const Program& p, Graph* g) {
    for (int n = in.count(); n > 0 && !in.bad; --n) {
        const u64 key = in.number<u64>();
        const int dealt = in.count();
        const char* const saved = in.take(4ll * dealt);
        const int state = in.number<int>();
        if (in.bad) return;
        for (const ShuffledStep& s : p.shuffles) {
            if (s.step != key || s.count < 2) continue;
            int* const order = &counter_at(g->data, s.order);
            int placed = 0;
            for (int k = 0; k < dealt && placed < s.count; ++k) {
                const int exit = read_i32(saved + 4 * k);
                for (int j = 0; j < s.count; ++j) {
                    if (order[j] != exit) continue;
                    order[j] = order[placed];
                    order[placed] = exit;
                    if (++placed >= s.count) break;
                }
            }
            counter_at(g->data, s.index) = placed;
            if (state) counter_at(g->data, s.state) = state;
        }
    }
}

void read_variables(Reader& in, const Program& p, Graph* g, u8 kind) {
    if (kind == kRotation) return in.skip_rows(24);   // a saved rotation is never read back
    const u32 size = kKinds[kind].size;
    for (int n = in.count(); n > 0 && !in.bad; --n) {
        const u64 key = in.number<u64>();
        alignas(8) char value[64] = {};
        if (kind == kString) in.text(value);
        else in.bytes(value, size);
        if (kind == kFlag) value[0] = value[0] != 0;
        if (in.bad) return;
        for (const Variable& v : p.variables) {
            if (v.kind != kind || v.name != key) continue;
            if (kind == kString) copy_text(g->data + v.at, value);
            else std::memcpy(g->data + v.at, value, size);
        }
    }
}

int* sentinel_of(const std::vector<Counter>& counters, u64 key, void* base, int* otherwise) {
    for (const Counter& c : counters)
        if (c.key == key) otherwise = &counter_at(base, c.at);
    return otherwise;
}

// The thread the save names when it is free, else the first free one.
Thread* restore_thread(const Program& p, Graph* g, int at) {
    if (at < 0 || at >= p.threads || g->threads[at].currentnode != -1) return arm_thread(p, g);
    Thread&      t = g->threads[at];
    const Thread before = t;
    t = Thread{};
    t.graph = before.graph;
    t.nodebuffer = before.nodebuffer;
    t.sourceactor = before.sourceactor;
    t.sourcecomponent = before.sourcecomponent;
    t.currentnode = t.overridetime = t.spawnedthread = t.updategroup = -1;
    t.rootexternalfunctioncallmemslot = t.externalfunctioncallmemslot = -1;
    t.spawntime = t.timelinestarttime = t.starttime = g->gametime;
    t.threadindex = at;
    return &t;
}

// Whose call buffer a thread belongs to; set when all threads are there.
struct Caller { Thread* t; i64 complete, calldata; };

void read_thread(Reader& in, const Program& p, Graph* g, std::vector<Caller>& callers) {
    const int at = in.number<int>(), data = in.number<int>();
    const i64 id = in.number<i64>();
    const u32 step = p.find_step(id);
    Thread* t = in.bad ? nullptr : restore_thread(p, g, at);
    // a clip's thread belongs to a timeline and is never saved
    const bool known = step == kNoStep ? id == p.nowhere : p.steps[step].clip < 0;
    if (t == nullptr || !known || data < 0 || data >= p.thread_data) {
        in.bad = true;
        return;
    }
    t->data = thread_data_at(p, g, data);
    t->currentnode = id;
    t->spawntime = g->gametime - in.number<i64>();
    t->timelinestarttime = g->gametime - in.number<i64>();
    t->starttime = g->gametime - in.number<i64>();
    const u64 event = in.number<u64>(), delegate_event = in.number<u64>();
    const u64 loop = in.number<u64>(), for_loop = in.number<u64>(), repeat = in.number<u64>();
    in.take(16);
    const Function* running = p.function_named(in.number<u64>());
    const Function* full = p.function_named(in.number<u64>());
    const i64 complete = in.number<i64>(), calldata = in.number<i64>();
    t->rootexternalfunctioncallmemslot = in.number<i64>();
    t->externalfunctioncallmemslot = in.number<i64>();
    t->updategroup = in.number<i64>();
    t->manualupdate = in.number<u8>() != 0;
    t->spawnedthread = in.number<i64>();
    if (step != kNoStep && p.steps[step].parks) {
        in.bytes(t->nodebuffer, 4);
        t->nodestate = in.number<i64>();
    }
    if (delegate_event == kNone) t->event_sentinel = sentinel_of(p.events, event, g->data, nullptr);
    for (const auto* groups : {&p.event_groups, &p.variable_groups})
        for (const CounterGroup& group : *groups)
            if (group.group == event) t->event_sentinel = sentinel_of(group.counters, delegate_event, g->data, t->event_sentinel);
    t->while_sentinel = sentinel_of(p.whiles, loop, t->data, nullptr);
    t->forloop_sentinel = sentinel_of(p.for_loops, for_loop, t->data, nullptr);
    t->repeat_sentinel = sentinel_of(p.repeats, repeat, t->data, nullptr);
    if (running) t->function_semaphor_sentinel = &counter_at(g->data, running->counter);
    if (full && full->full_running != 0) t->function_semaphor_sentinel = &counter_at(g->data, full->full_counter);
    callers.push_back({t, complete, calldata});
}

void join_callers(Reader& in, const Program& p, Graph* g, const std::vector<Caller>& callers) {
    const auto caller = [&](i64 thread) -> Thread* {
        if (thread == -1) return nullptr;
        const Step* step = thread >= 0 && thread < p.threads ? step_of(p, g->threads[thread]) : nullptr;
        in.bad = in.bad || step == nullptr || !step->calls;
        return in.bad ? nullptr : &g->threads[thread];
    };
    for (const Caller& own : callers) {
        const Thread* const waits = caller(own.complete);
        const Thread* const gave = caller(own.calldata);
        own.t->function_complete_sentinel = waits ? static_cast<int*>(waits->nodebuffer) : nullptr;
        hold_arguments(p, *own.t, gave ? arguments_of(p, *gave) : nullptr, gave ? extra_of(p, *gave).arguments : nullptr);
    }
}

void read_arguments(Reader& in, const Function& f, char* block) {
    for (u64 count = in.number<u64>(); count != 0 && !in.bad; --count) {
        const u64 name = in.number<u64>(), type = in.number<u64>();
        const char* const value = in.take(argument_size(type));
        if (value == nullptr) return;
        for (const Parameter& param : f.params) {
            if (param.name != name || param.type != type) continue;
            if (param.kind == kString) copy_text(block + param.at, value);
            else std::memcpy(block + param.at, value, kKinds[param.kind].size);
        }
    }
}

void read_all(Reader& in, const Program& p, Graph* g) {
    if (in.number<u8>() != 1) in.bad = true;
    const int seed = in.number<int>();
    if (in.bad) return;
    g->seed = seed;
    read_counters(in, p.events, g->data);
    read_groups(in, p.event_groups, g->data);
    read_groups(in, p.variable_groups, g->data);
    read_functions(in, p, g);
    read_counters(in, p.limits, g->data);
    read_shuffles(in, p, g);
    for (const u8 kind : kSavedKinds) read_variables(in, p, g, kind);

    std::vector<Caller> callers;
    int n = in.count();
    if (n > p.threads) in.bad = true;
    for (; n > 0 && !in.bad; --n) read_thread(in, p, g, callers);
    if (!in.bad) join_callers(in, p, g, callers);

    n = in.count();
    if (n > p.thread_data) in.bad = true;
    for (int k = 0; k < n && !in.bad; ++k) {
        ThreadData* data = thread_data_at(p, g, k);
        data->userdata = reinterpret_cast<void*>(in.number<u64>());
        data->refcount = in.number<int>();
        read_counters(in, p.whiles, data);
        read_counters(in, p.for_loops, data);
        read_counters(in, p.repeats, data);
        read_counters(in, p.joins, data);
        for (int s = 0; s < 3; ++s) in.skip_rows(12);
        in.skip_rows(9);
    }
    for (int i = 0; i < p.threads && !in.bad; ++i) {
        const Step* step = step_of(p, g->threads[i]);
        if (step == nullptr || !step->calls) continue;
        char* nb = static_cast<char*>(g->threads[i].nodebuffer);
        in.bytes(nb, 4);
        in.bytes(nb + 8, 8);
        char* const arguments = arguments_of(p, g->threads[i]);
        clear_arguments(p.functions[step->function], arguments);
        // the name is the last call's: none of the script's when the step hasn't run yet
        if (const Function* f = in.bad ? nullptr : p.function_named(read_u64(nb + 8))) read_arguments(in, *f, arguments);
    }
    for (int i = 0; i < p.threads && !in.bad; ++i) {
        const Step* step = step_of(p, g->threads[i]);
        if (step && step->calls_outside) in.bytes(g->threads[i].nodebuffer, 56);
    }
}

}  // namespace

void load(const Program& p, Graph* g, char* buffer, int* size) {
    if (g->data == nullptr || stopped(p, g)) return;
    Reader in{buffer, buffer + std::clamp(*size, 0, static_cast<int>(kLargestSave) + 2)};
    const int seed = g->seed;
    read_all(in, p, g);
    if (in.bad) {
        write_log(g->name, 8, "The saved state of the map's script doesn't fit the script; it starts as new.");
        g->seed = seed;
        for (int i = 0; i < p.threads; ++i)
            if (g->threads[i].currentnode != -1) end_thread(p, g->threads[i]);
        start_as_new(p, g);
        return;
    }
    g->loadedsave = true;
    *size = static_cast<int>(in.at - buffer);
}

}  // namespace script_host
