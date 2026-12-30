// The game's saved form of a running script, the same bytes a compiled script writes.
#include "runtime.hpp"

namespace script_host {
namespace {

constexpr u8  kSavedKinds[] = {kReal, kReal2, kReal3, kReal4, kRotation, kInt, kSymbol, kSoundSymbol, kFlag, kString, kActor};
constexpr u64 kNone = ~0ull;

bool saved_thread(const Thread& t) { return t.currentnode != -1 && t.timeline_sentinel == nullptr; }

// The thread whose call a thread belongs to.
i64 caller_of(const Program& p, Graph* g, const int* sentinel) {
    for (int k = 0; k < p.threads && sentinel; ++k)
        if (g->threads[k].nodebuffer == sentinel) return k;
    return -1;
}
i64 giver_of(const Program& p, Graph* g, const void* arguments) {
    for (int k = 0; k < p.threads && arguments && p.argument_bytes != 0; ++k)
        if (arguments_of(p, g->threads[k]) == arguments) return k;
    return -1;
}

// A script with a function that has a second start writes its variables by name; the others as declared.
const std::vector<Variable>& save_order(const Program& p) {
    for (const Function& f : p.functions)
        if (f.full_running != 0) return p.setters;
    return p.variables;
}

const Step* step_of(const Program& p, const Thread& t) {
    const u32 step = t.currentnode == -1 ? kNoStep : p.find_step(t.currentnode);
    return step == kNoStep ? nullptr : &p.steps[step];
}

void put_counters(char*& out, const std::vector<Counter>& counters, void* base) {
    put_i32(out, static_cast<int>(counters.size()));
    for (const Counter& c : counters) {
        put_u64(out, c.key);
        put_i32(out, counter_at(base, c.at));
    }
}

void put_groups(char*& out, const std::vector<CounterGroup>& groups, void* base) {
    put_i32(out, static_cast<int>(groups.size()));
    for (const CounterGroup& group : groups) {
        put_u64(out, group.group);
        put_counters(out, group.counters, base);
    }
}

u64 key_of(const std::vector<Counter>& counters, const int* sentinel, void* base) {
    u64 key = kNone;
    if (base != nullptr)
        for (const Counter& c : counters)
            if (sentinel == &counter_at(base, c.at)) key = c.key;
    return key;
}

void put_arguments(char*& out, const Function& f, const char* block) {
    put_u64(out, f.params.size());
    for (const Parameter& param : f.params) {
        put_u64(out, param.name);
        put_u64(out, param.type);
        put_bytes(out, block + param.at, kKinds[param.kind].size);
    }
}

}  // namespace

void save(const Program& p, Graph* g, char* buffer, int* size) {
    char* out = buffer;
    *out++ = 1;
    put_i32(out, g->seed);
    put_counters(out, p.events, g->data);
    put_groups(out, p.event_groups, g->data);
    put_groups(out, p.variable_groups, g->data);
    put_i32(out, static_cast<int>(p.functions.size()));
    for (const Function& f : p.functions) {
        put_u64(out, f.names.front());
        put_i32(out, counter_at(g->data, f.counter));
        if (f.full_running == 0) continue;
        put_u64(out, f.names.front());
        put_i32(out, counter_at(g->data, f.full_counter));
    }
    put_counters(out, p.limits, g->data);
    put_i32(out, static_cast<int>(p.shuffles.size()));
    for (const ShuffledStep& s : p.shuffles) {
        const int dealt = s.count < 2 ? 0 : counter_at(g->data, s.index);
        put_u64(out, s.step);
        put_i32(out, dealt);
        for (int i = 0; i < dealt; ++i) put_i32(out, (&counter_at(g->data, s.order))[i]);
        put_i32(out, s.count < 2 ? 0 : counter_at(g->data, s.state));
    }
    const std::vector<Variable>& variables = save_order(p);
    for (const u8 kind : kSavedKinds) {
        int n = 0;
        for (const Variable& v : variables) n += v.kind == kind;
        put_i32(out, n);
        for (const Variable& v : variables) {
            if (v.kind != kind) continue;
            put_u64(out, v.name);
            if (kind == kString) put_text(out, g->data + v.at);
            else put_bytes(out, g->data + v.at, kKinds[kind].size);
        }
    }

    int live = 0;
    for (int i = 0; i < p.threads; ++i) live += saved_thread(g->threads[i]);
    put_i32(out, live);
    for (int i = 0; i < p.threads; ++i) {
        const Thread& t = g->threads[i];
        if (!saved_thread(t)) continue;
        int data = 0;
        for (int k = 0; k < p.thread_data; ++k) {
            const ThreadData* own = thread_data_at(p, g, k);
            if (own->refcount == 0) continue;
            if (t.data == own) break;
            ++data;
        }
        u64 event = key_of(p.events, t.event_sentinel, g->data), delegate_event = kNone;
        for (const auto* groups : {&p.event_groups, &p.variable_groups})
            for (const CounterGroup& group : *groups)
                if (const u64 key = key_of(group.counters, t.event_sentinel, g->data); key != kNone) {
                    event = group.group;
                    delegate_event = key;
                }
        u64 semaphore = kNone, full_semaphore = kNone;
        for (const Function& f : p.functions) {
            if (t.function_semaphor_sentinel == &counter_at(g->data, f.counter)) semaphore = f.names.front();
            if (f.full_running != 0 && t.function_semaphor_sentinel == &counter_at(g->data, f.full_counter)) full_semaphore = f.names.front();
        }
        put_i32(out, i);
        put_i32(out, data);
        put_i64(out, t.currentnode);
        put_i64(out, g->gametime - t.spawntime);
        put_i64(out, g->gametime - t.timelinestarttime);
        put_i64(out, g->gametime - t.starttime);
        put_u64(out, event);
        put_u64(out, delegate_event);
        put_u64(out, key_of(p.whiles, t.while_sentinel, t.data));
        put_u64(out, key_of(p.for_loops, t.forloop_sentinel, t.data));
        put_u64(out, key_of(p.repeats, t.repeat_sentinel, t.data));
        for (int k = 0; k < 2; ++k) put_i64(out, -1);
        put_u64(out, semaphore);
        put_u64(out, full_semaphore);
        put_i64(out, caller_of(p, g, t.function_complete_sentinel));
        put_i64(out, giver_of(p, g, t.functioncalldata));
        put_i64(out, t.rootexternalfunctioncallmemslot);
        // a thread that outlived its call must not get the call's memory back when the game is loaded
        put_i64(out, extra_of(p, t).held ? -1 : t.externalfunctioncallmemslot);
        put_i64(out, t.updategroup);
        put_bytes(out, &t.manualupdate, 1);
        put_i64(out, t.spawnedthread);
        if (const Step* step = step_of(p, t); step && step->parks) {
            put_i32(out, *static_cast<const int*>(t.nodebuffer));
            put_i64(out, t.nodestate);
        }
    }

    int kept = 0;
    for (int k = 0; k < p.thread_data; ++k) kept += thread_data_at(p, g, k)->refcount != 0;
    put_i32(out, kept);
    for (int k = 0; k < p.thread_data; ++k) {
        ThreadData* data = thread_data_at(p, g, k);
        if (data->refcount == 0) continue;
        put_u64(out, reinterpret_cast<u64>(data->userdata));
        int refs = data->refcount;
        for (int i = 0; i < p.threads; ++i)
            if (g->threads[i].data == data && g->threads[i].timeline_sentinel) --refs;
        put_i32(out, refs);
        put_counters(out, p.whiles, data);
        put_counters(out, p.for_loops, data);
        put_counters(out, p.repeats, data);
        put_counters(out, p.joins, data);
        for (int s = 0; s < 4; ++s) put_i32(out, 0);
    }
    for (int i = 0; i < p.threads; ++i) {
        const Step* step = step_of(p, g->threads[i]);
        if (step == nullptr || !step->calls) continue;
        const char* nb = static_cast<const char*>(g->threads[i].nodebuffer);
        put_i32(out, read_i32(nb));
        put_u64(out, read_u64(nb + 8));
        if (const Function* f = p.function_named(read_u64(nb + 8))) put_arguments(out, *f, arguments_of(p, g->threads[i]));
    }
    for (int i = 0; i < p.threads; ++i) {
        const Step* step = step_of(p, g->threads[i]);
        if (step && step->calls_outside) put_bytes(out, g->threads[i].nodebuffer, 56);
    }
    *size = static_cast<int>(out - buffer);
}

}  // namespace script_host
