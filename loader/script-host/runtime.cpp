#include "runtime.hpp"

#include <atomic>
#include <chrono>
#include <mutex>
#include <new>

namespace script_host {

LogFn                write_log = nullptr;
thread_local Work    work;
thread_local Passing passing;

namespace {

constexpr i64 kFarFuture = 0xFFFFFFFFLL;

// Which object parameters were passed for a call that hasn't begun; the parameters lie in the game's memory.
struct Given { const void* block; u64 function; u32 objects; };
std::mutex         given_lock;
std::vector<Given> given_objects;

Given take_given(const void* block) {
    const bool fresh = std::exchange(passing.opened, false);   // what is noted belongs to a call that never came
    const std::lock_guard lock(given_lock);
    const auto at = std::ranges::find(given_objects, block, &Given::block);
    if (at == given_objects.end()) return {};
    const Given found = *at;
    *at = given_objects.back();
    given_objects.pop_back();
    return fresh ? Given{} : found;
}

void note_given(const void* block, u64 function, int object) {
    Given given = take_given(block);
    if (given.function != function) given = {block, function, 0};
    given.objects |= 1u << object;
    const std::lock_guard lock(given_lock);
    given_objects.push_back(given);
}

void clear_objects_left_out(const Function& f, void* block, const Given& given) {
    int object = 0;
    for (const Parameter& param : f.params) {
        if (param.kind != kActor) continue;
        if (given.function != f.names.front() || (given.objects >> object & 1) == 0) std::memcpy(static_cast<char*>(block) + param.at, &kNobody, sizeof kNobody);
        ++object;
    }
}

// Whether the two scripts of a call mean the same kind of value. A real may come as a whole number's bits.
bool same_type(u8 kind) {
    const char own = kKindTypes[kind];
    const bool same = passing.type == 0 || passing.type == own || (passing.type == 'i' && own == 'f');
    passing.refused = passing.refused || !same;
    return same;
}

ArgumentBlock* home_block(const Program& p, Graph* g, int thread) {
    char* const blocks = g->data + p.arguments_at + static_cast<u64>(p.threads) * sizeof(ThreadExtra);
    return reinterpret_cast<ArgumentBlock*>(blocks + static_cast<u64>(thread) * (sizeof(ArgumentBlock) + p.argument_bytes));
}

// The threads a step started may outlive it. The step buffer they count in belongs to the thread's next step then.
void leave_step(const Program& p, Thread& t, const Step& step) {
    int* const running = static_cast<int*>(t.nodebuffer);
    if ((!step.calls && !step.spawns) || *running <= 0) return;
    ThreadExtra& extra = extra_of(p, t);
    for (int i = 0; i < p.threads; ++i) {
        Thread& child = t.graph->threads[i];
        if (child.function_complete_sentinel == running) child.function_complete_sentinel = nullptr;
        if (child.timeline_sentinel != running) continue;
        child.timeline_sentinel = &extra.left_running;
        ++extra.left_running;
        std::memcpy(&extra.left_result, running + 1, 8);
        if (child.timeline_result == reinterpret_cast<i64*>(running + 1)) child.timeline_result = &extra.left_result;
    }
}

void clear_sentinels(Thread& t) {
    t.timeline_sentinel = t.event_sentinel = t.function_complete_sentinel = nullptr;
    t.function_semaphor_sentinel = t.while_sentinel = t.forloop_sentinel = nullptr;
    t.repeat_sentinel = t.r15playcinobjective_sentinel = nullptr;
}

const Function* function_named(const Program& p, u64 name) {
    for (const Function& f : p.functions)
        if (f.names.front() == name) return &f;
    return nullptr;
}

bool component_matches(const Program& p, const Condition& condition, Thread& s, i64 component) {
    alignas(8) u8 value[64];
    switch (condition.kind) {
    case Match::Any: return true;
    case Match::Constant: return static_cast<u64>(component) == condition.of;
    case Match::Variable: return std::memcmp(&component, s.graph->data + condition.of, 8) == 0;
    case Match::Value: break;
    }
    return run_value(p, s, p.values[condition.of], value) && std::memcmp(&component, value, 8) == 0;
}

bool actor_matches(const Program& p, const Condition& condition, Graph* g, Thread* s, const GraphEvent& ev) {
    switch (condition.kind) {
    case Match::Any: return true;
    case Match::Constant: return static_cast<u64>(ev.actor.nodeid) == condition.of || static_cast<u64>(ev.actorname) == condition.of;
    case Match::Variable: {
        const actor_var_t& own = *reinterpret_cast<const actor_var_t*>(g->data + condition.of);
        return same_actor(ev.actor, own) || ev.actorname == own.nodeid;
    }
    case Match::Value: break;
    }
    alignas(8) u8 value[64];
    return s && run_value(p, *s, p.values[condition.of], value) && same_actor(ev.actor, *reinterpret_cast<const actor_var_t*>(value));
}

bool gate_open(const Program& p, const Condition& condition, Thread& s) {
    if (condition.kind != Match::Value) return true;
    alignas(8) u8 value[64];
    const Block& gate = p.values[condition.of];
    return run_value(p, s, gate, value) && is_true(value, gate.result_type);
}

void start_all(const Program& p, Graph* g, const std::vector<i64>& steps) {
    for (const i64 step : steps) start_thread(p, g, step);
}

i64 run_steps(const Program& p, Thread& t) {
    Graph* g = t.graph;
    const bool& ended = stopped(p, g);
    u32 step = p.find_step(t.currentnode);
    for (;;) {
        const i64 pin = step == kNoStep ? 0 : run_step(p, t, step);
        if (pin == -1 || ended) return -1;
        if (step != kNoStep) leave_step(p, t, p.steps[step]);
        i64 next = -1;
        if (step != kNoStep) {
            const Exit* exit = p.exits.data() + p.steps[step].first_exit;
            const Exit* const end = exit + p.steps[step].exits;
            while (exit != end && exit->pin != static_cast<u64>(pin)) ++exit;
            if (exit != end) {
#ifdef SCRIPT_HOST_COUNTS_EXITS
                exits_taken[static_cast<std::size_t>(exit - p.exits.data())] = true;
#endif
                next = exit->to;
                step = exit->to_step;
            }
        }
        t.currentnode = next;
        t.nodestate = 0;
        t.timelinestarttime = g->gametime;
        t.spawnedthread = -1;
        t.endtime = 0;
        t.starttime = g->gametime;
        if (next == -1) {
            end_thread(p, t);
            return pin;
        }
    }
}

// Parameters no thread holds, beside each thread's first ones. Null: there is no memory.
ArgumentBlock* spare_block(const Program& p, Graph* g) {
    ArgumentBlock*& blocks = behind(p, g).more;
    for (ArgumentBlock* block = blocks; block; block = block->next)
        if (!block->taken && block->holders == 0) return block;
    u8* const memory = new (std::nothrow) u8[sizeof(ArgumentBlock) + p.argument_bytes]{};
    if (memory) blocks = new (memory) ArgumentBlock{blocks, 0, false};
    return memory ? blocks : nullptr;
}

// With its last thread that counts, a call from another script is over, and the game uses the parameters' memory again without
// a word. Timelines that still run go on with a copy.
void leave_outside_call(const Program& p, Thread& t) {
    Graph* const g = t.graph;
    int* const open = t.function_complete_sentinel;
    if (open == nullptr || t.functioncalldata == nullptr || extra_of(p, t).held || *open != 1 || stopped(p, g)) return;
    spend(p, g, static_cast<u64>(p.threads) / 8);
    ArgumentBlock* copy = nullptr;
    for (int i = 0; i < p.threads; ++i) {
        Thread& other = g->threads[i];
        if (&other == &t || other.currentnode == -1 || other.functioncalldata != t.functioncalldata) continue;
        if (other.function_complete_sentinel && other.function_complete_sentinel != open) continue;   // of a call that still runs
        if (copy == nullptr) {
            copy = spare_block(p, g);
            if (copy == nullptr) {
                stop_script(p, g, "there is no memory for its calls");
                return;
            }
            std::memcpy(copy + 1, t.functioncalldata, p.argument_bytes);
        }
        hold_arguments(p, other, copy + 1, copy);
        other.function_complete_sentinel = nullptr;
    }
}

}  // namespace

bool may_log() {
    static std::atomic<i64> current{};
    static std::atomic<u32> lines{};
    const i64 second = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (current.exchange(second) != second) lines = 0;
    return lines++ < log_lines_per_second;
}

void end_thread(const Program& p, Thread& t) {
    const u32 step = t.currentnode == -1 ? kNoStep : p.find_step(t.currentnode);
    if (step != kNoStep) leave_step(p, t, p.steps[step]);
    leave_outside_call(p, t);
    hold_arguments(p, t, nullptr, nullptr);
    free_thread(t);
}

// Another call's threads can still write into the last one's parameters.
bool another_block(const Program& p, Thread& t) {
    Graph* const g = t.graph;
    ArgumentBlock*& own = extra_of(p, t).arguments;
    ArgumentBlock* block = home_block(p, g, static_cast<int>(&t - g->threads));
    if (block->holders != 0) block = spare_block(p, g);
    if (block == nullptr) return false;
    own->taken = false;
    block->taken = true;
    own = block;
    return true;
}

Thread* arm_thread(const Program& p, Graph* g) {
    for (int i = 0; i < p.threads; ++i) {
        Thread& t = g->threads[i];
        if (t.currentnode != -1) continue;
        spend(p, g, static_cast<u64>(i) / 8);
        ThreadExtra& extra = extra_of(p, t);
        extra.result = 0;
        t.timeline_result = &extra.result;
        t.spawntime = t.timelinestarttime = t.starttime = g->gametime;
        t.endtime = 0;
        t.overridetime = -1;
        t.nodestate = 0;
        t.spawnedthread = -1;
        clear_sentinels(t);
        t.iteratorcount = 0;
        t.rootexternalfunctioncallmemslot = t.externalfunctioncallmemslot = -1;
        t.functioncalldata = nullptr;
        t.manualupdate = t.fastforward = t.initializeinprogress = t.needsdelayinit = false;
        t.updategroup = -1;
        t.threadindex = i;
        return &t;
    }
    spend(p, g, static_cast<u64>(p.threads) / 8);
    return nullptr;
}

Thread* start_thread(const Program& p, Graph* g, i64 step) {
    Thread* t = arm_thread(p, g);
    if (t == nullptr) return nullptr;
    t->currentnode = step;
    t->data = nullptr;
    for (int k = 0; k < p.thread_data; ++k) {
        ThreadData* data = thread_data_at(p, g, k);
        if (data->refcount != 0) continue;
        data->userdata = reinterpret_cast<void*>(static_cast<i64>(-1));
        data->refcount = 1;
        t->data = data;
        spend(p, g, static_cast<u64>(k) / 8);
        return t;
    }
    spend(p, g, static_cast<u64>(p.thread_data) / 8);
    end_thread(p, *t);
    return nullptr;
}

void stop_script(const Program& p, Graph* g, const char* why) {
    if (stopped(p, g)) return;
#ifdef SCRIPT_HOST_COUNTS_EXITS
    if (on_fault) on_fault(why);
#endif
    stopped(p, g) = true;
    for (int i = 0; i < p.threads; ++i)
        if (g->threads[i].currentnode != -1) end_thread(p, g->threads[i]);
    write_log(g->name, 8, "The map's script was stopped: %s.", why);
}

i64 execute_thread(const Program& p, Thread& t) {
    if (t.currentnode == -1) return 0;
    if (work.depth >= kNesting) {
        stop_script(p, t.graph, "its calls go too deep");
        return -1;
    }
    ++work.depth;
    const i64 pin = run_steps(p, t);
    --work.depth;
    return pin;
}

i64 next_step(const Program& p, i64 from, u64 pin) {
    const u32 step = p.find_step(from);
    if (step == kNoStep) return -1;
    for (u32 k = 0; k < p.steps[step].exits; ++k) {
        const Exit& exit = p.exits[p.steps[step].first_exit + k];
        if (exit.pin == pin) return exit.to;
    }
    return -1;
}

void start_listener(const Program& p, Graph* g, const Listener& listener, const GraphEvent& ev) {
    int& running = counter_at(g->data, listener.counter);
    if (running >= listener.limit) return;
    Thread* s = start_thread(p, g, listener.step);
    if (s == nullptr) return;
    s->data->userdata = reinterpret_cast<void*>(ev.userdata);
    s->sourceactor = ev.actor.nodeid;
    s->sourcecomponent = ev.component;
    const bool heard = actor_matches(p, listener.actor, g, s, ev) && component_matches(p, listener.component, *s, ev.component) && gate_open(p, listener.gate, *s);
    if (stopped(p, g)) return;
    if (!heard) {
        end_thread(p, *s);
        return;
    }
    ++running;
    if (!listener.once) s->event_sentinel = &running;
}

bool start_watch(const Program& p, Graph* g, const Watch& watch, const void* value, u8 kind) {
    int& running = counter_at(g->data, watch.counter);
    if (running >= watch.limit) return false;
    const char* own = g->data + watch.variable;
    if (kind == kReal) {
        float now, then;
        std::memcpy(&now, value, 4);
        std::memcpy(&then, own, 4);
        if (now == then) return false;
    } else if (std::memcmp(own, value, kKinds[kind].size) == 0) {
        return false;
    }
    Thread* s = start_thread(p, g, watch.step);
    if (s == nullptr) return true;
    ++running;
    s->event_sentinel = &running;
    return true;
}

void send_event(const Program& p, Graph* g, void* raw) {
    if (!enter(p, g)) return;
    const GraphEvent& ev = *static_cast<const GraphEvent*>(raw);
    const auto affords = [&](u64 instructions) {
        const bool enough = behind(p, g).left >= instructions;
        spend(p, g, instructions);
        if (!enough) stop_script(p, g, "it did too much in one frame");
        return enough;
    };
    if (!affords((p.waits.size() + p.listeners.size()) / 8)) return;
    for (const Wait& wait : p.waits) {
        if (wait.event != static_cast<u64>(ev.name) || !actor_matches(p, wait.actor, g, nullptr, ev)) continue;
        if (!affords(static_cast<u64>(p.threads))) return;
        for (int i = 0; i < p.threads; ++i)
            if (g->threads[i].currentnode == wait.step) ++counter_at(g->data, wait.counter);
    }
    for (const Listener& listener : p.listeners) {
        if (listener.direct || listener.event != static_cast<u64>(ev.name)) continue;
        start_listener(p, g, listener, ev);
        if (stopped(p, g)) return;
    }
}

void start_as_new(const Program& p, Graph* g) {
    std::memcpy(g->data, p.initial.data(), p.data_size);
    std::memset(g->threaddata, 0, static_cast<u64>(p.thread_data) * p.thread_data_size);
    for (const ShuffledStep& s : p.shuffles) {
        if (s.count < 2) continue;
        int* order = &counter_at(g->data, s.order);
        for (int i = 0; i < s.count; ++i) order[i] = i;
        ShuffleRandom random{counter_at(g->data, s.state)};
        const unsigned seed = static_cast<unsigned>(g->seed) ^ static_cast<unsigned>(s.step);
        random.state = seed ? static_cast<int>(seed) : 1;
        Shuffle(order, s.count, random);
    }
}

void allocate(const Program& p, Graph* g) {
    const AllocFn alloc = reinterpret_cast<AllocFn>(g->alloc);
    const u64 bytes = p.arguments_at + static_cast<u64>(p.threads) * (sizeof(ThreadExtra) + sizeof(ArgumentBlock) + p.argument_bytes);
    g->data = static_cast<char*>(alloc(g->context, bytes));
    std::memset(g->data + p.stopped_at, 0, (old_arguments_stay ? p.arguments_at + static_cast<u64>(p.threads) * sizeof(ThreadExtra) : bytes) - p.stopped_at);
    behind(p, g).time = g->gametime;
    behind(p, g).left = budget;
    g->threads = static_cast<Thread*>(alloc(g->context, static_cast<u64>(p.threads) * sizeof(Thread)));
    g->threaddata = alloc(g->context, static_cast<u64>(p.thread_data) * p.thread_data_size);
    for (int i = 0; i < p.threads; ++i) {
        Thread& t = g->threads[i];
        t.graph = g;
        t.data = nullptr;
        t.currentnode = -1;
        t.nodestate = 0;
        t.spawntime = t.timelinestarttime = t.starttime = g->gametime;
        t.endtime = 0;
        t.spawnedthread = -1;
        clear_sentinels(t);
        t.timeline_result = nullptr;
        ArgumentBlock* const home = home_block(p, g, i);
        *home = {nullptr, 0, true};
        extra_of(p, t).arguments = home;
        t.iteratorcount = 0;
        t.nodebuffer = alloc(g->context, static_cast<u64>(static_cast<unsigned>(g->nodesize)));
    }
    g->aborting = false;
    g->loadedsave = false;
    g->initstarted = false;
    start_as_new(p, g);
    if (g->nodesize < p.node_bytes) stop_script(p, g, "its steps need more room than the game gives");
}

i64 initialize(const Program& p, Graph* g) {
    if (!enter(p, g)) return 0;
    if (!g->initstarted) {
        for (const i64 step : p.on_initialize)
            if (Thread* t = start_thread(p, g, step)) t->initializeinprogress = true;
            else compiled_script_crashes();
        g->initstarted = true;
    }
    i64 delayed = 0;
    for (int i = 0; i < p.threads; ++i) {
        Thread& t = g->threads[i];
        if (!t.initializeinprogress) continue;
        t.needsdelayinit = false;
        if (t.currentnode == -1) continue;
        t.endtime = g->gametime / 2;
        if (execute_thread(p, t) == -1 && t.needsdelayinit) delayed = 1;
        else if (t.currentnode != -1) write_log(g->name, 8, "Blocking node (%%08x) used in Initialize thread", t.currentnode);
        if (stopped(p, g)) return 0;
    }
    return delayed;
}

void checkpoint(const Program& p, Graph* g, i64 name) {
    if (!enter(p, g) || g->loadedsave) return;
    for (const auto& [checkpoint, step] : p.on_checkpoint)
        if (checkpoint == static_cast<u64>(name))
            if (Thread* t = start_thread(p, g, step)) execute_thread(p, *t);
}

void autorun(const Program& p, Graph* g) {
    if (enter(p, g)) start_all(p, g, p.on_autorun);
}

void run(const Program& p, Graph* g) {
    if (enter(p, g)) start_all(p, g, p.on_run);
}

void stop(const Program& p, Graph* g) {
    const i64 now = g->gametime;
    g->aborting = true;
    g->gametime = now + kFarFuture;
    for (int i = 0; i < p.threads; ++i) {
        Thread& t = g->threads[i];
        t.endtime = now + kFarFuture;
        if (t.currentnode != -1) end_thread(p, t);
    }
    g->gametime = now;
    g->aborting = false;
}

void shutdown(const Program& p, Graph* g) {
    g->shuttingdown = true;
    stop(p, g);
    const FreeFn release = reinterpret_cast<FreeFn>(g->free_);
    for (int i = 0; i < p.threads; ++i) {
        release(g->context, g->threads[i].nodebuffer);
        g->threads[i].nodebuffer = nullptr;
    }
    release(g->context, g->threaddata);
    g->threaddata = nullptr;
    release(g->context, g->threads);
    g->threads = nullptr;
    for (ArgumentBlock* block = behind(p, g).more; block != nullptr;) delete[] reinterpret_cast<u8*>(std::exchange(block, block->next));
    release(g->context, g->data);
    g->data = nullptr;
    g->shuttingdown = false;
}

int update(const Program& p, Graph* g) {
    if (!enter(p, g)) return 0;
    int ran = 0;
    for (int i = 0; i < p.threads; ++i) {
        Thread& t = g->threads[i];
        if (t.manualupdate || t.updategroup != -1 || t.currentnode == -1) continue;
        ++ran;
        execute_thread(p, t);
    }
    return ran;
}

int get_variable(const Program& p, Graph* g, i64 name, i64 type, void* value) {
    for (const Variable& v : p.variables) {
        if (v.name != static_cast<u64>(name) || kKinds[v.kind].type != static_cast<u64>(type)) continue;
        if (v.kind == kString) *static_cast<char**>(value) = g->data + v.at;
        else std::memcpy(value, g->data + v.at, kKinds[v.kind].size);
        return 1;
    }
    return 0;
}

int set_variable(const Program& p, Graph* g, i64 name, i64 type, void* value, bool* delegated, i64 id) {
    const bool runs = enter(p, g);
    for (const Variable& v : p.setters) {
        if (kKinds[v.kind].type != static_cast<u64>(type) || !(v.name == static_cast<u64>(name) || (v.has_id && v.id == static_cast<u64>(id)))) continue;
        char* own = g->data + v.at;
        if (v.kind == kString) {
            copy_text(own, *static_cast<const char* const*>(value));
            return 1;
        }
        u8 flag = 0;
        if (v.kind == kFlag) {
            flag = *static_cast<const u8*>(value) != 0;
            value = &flag;
        }
        if (runs)
            for (const Watch& watch : p.watches)
                if (watch.from_outside && watch.variable == v.at && start_watch(p, g, watch, value, v.kind)) *delegated = true;
        std::memcpy(own, value, kKinds[v.kind].size);
        return 1;
    }
    return 0;
}

bool function_exists(const Program& p, u64 name) { return function_named(p, name) != nullptr; }

u64 function_num_params(const Program& p, u64 name) {
    const Function* f = function_named(p, name);
    return f ? f->params.size() : 0;
}

u64 function_param_name(const Program& p, u64 name, u64 k) {
    const Function* f = function_named(p, name);
    return f && k < f->params.size() ? f->params[k].name : ~0ull;
}

u64 function_param_type(const Program& p, u64 name, u64 k) {
    const Function* f = function_named(p, name);
    return f && k < f->params.size() ? f->params[k].type : ~0ull;
}

void function_get_param(const Program& p, Graph*, u64 name, u64 param, const void* block, void* output) {
    const Function* f = function_named(p, name);
    if (f == nullptr) return;
    for (const Parameter& own : f->params) {
        if (own.name != param || !same_type(own.kind)) continue;
        const char* from = static_cast<const char*>(block) + own.at;
        if (own.kind == kString) copy_text(static_cast<char*>(output), from);
        else std::memcpy(output, from, kKinds[own.kind].size);
    }
}

void function_set_param(const Program& p, u64 name, u64 param, void* value, void* block) {
    const Function* f = function_named(p, name);
    if (f == nullptr) return;
    int object = -1;
    for (const Parameter& own : f->params) {
        object += own.kind == kActor;
        if (own.name != param || !same_type(own.kind)) continue;
        char* to = static_cast<char*>(block) + own.at;
        if (own.kind == kString) copy_text(to, static_cast<const char*>(value));
        else if (own.kind == kFlag) *to = *static_cast<const u8*>(value) != 0;
        else std::memcpy(to, value, kKinds[own.kind].size);
        if (own.kind == kActor) note_given(block, name, object);
    }
}

bool function_call(const Program& p, Graph* g, u64 name, int* sentinel, void* block, i64 memslot, u64 group, i64, u64, bool silent) {
    const Given given = take_given(block);
    if (!enter(p, g)) {
        *sentinel = 0;
        return false;
    }
    for (const Function& f : p.functions) {
        bool named = false;
        for (const u64 own : f.names) named = named || own == name;
        if (!named) continue;
        const bool full = f.full_running != 0 && counter_at(g->data, f.counter) >= f.running;
        int& running = counter_at(g->data, full ? f.full_counter : f.counter);
        if (running < (full ? f.full_running : f.running)) {
            Thread* t = start_thread(p, g, full ? f.full_start : f.start);
            if (t == nullptr) {
                if (f.full_running != 0) compiled_script_crashes();
                return false;
            }
            t->function_complete_sentinel = sentinel;
            ++*sentinel;
            if (!old_arguments_stay) clear_objects_left_out(f, block, given);
            hold_arguments(p, *t, block, nullptr);
            t->rootexternalfunctioncallmemslot = t->externalfunctioncallmemslot = memslot;
            if (!full) t->updategroup = static_cast<i64>(group);
            t->function_semaphor_sentinel = &running;
            ++running;
            return true;
        }
        if (!silent) {
            if (may_log())
                write_log(g->name, 8, "Tried to call function %s externally but concurrent calls were set too low. Increase on FunctionDef node.",
                      f.display.c_str());
            return false;
        }
        *sentinel = 0;
    }
    return true;
}

void function_rebind(const Program& p, Graph* g, void* sentinel, void* block, i64 memslot) {
    if (!g->threads || p.functions.empty()) return;
    for (int i = 0; i < p.threads; ++i) {
        Thread& t = g->threads[i];
        if (t.externalfunctioncallmemslot != memslot || extra_of(p, t).held) continue;   // held: it outlived the call
        t.function_complete_sentinel = static_cast<int*>(sentinel);
        hold_arguments(p, t, block, nullptr);
    }
}

void function_shutdown_threads(const Program& p, Graph* g, i64 memslot) {
    if (!g->threads) return;
    if (!enter(p, g)) return;
    const i64 now = g->gametime;
    g->aborting = true;
    g->gametime = now + kFarFuture;
    bool again = true;
    for (int pass = 0; again && pass < 16 && !stopped(p, g); ++pass) {
        again = false;
        for (int i = 0; i < p.threads; ++i) {
            Thread& t = g->threads[i];
            if (t.rootexternalfunctioncallmemslot != memslot) continue;
            t.endtime = g->gametime;
            const u32 step = p.functions.empty() || t.currentnode == -1 ? kNoStep : p.find_step(t.currentnode);
            if (step != kNoStep && run_step(p, t, step) == -1) again = true;
            else end_thread(p, t);
        }
    }
    for (int i = 0; again && i < p.threads; ++i)
        if (g->threads[i].rootexternalfunctioncallmemslot == memslot) end_thread(p, g->threads[i]);
    g->gametime = now;
    g->aborting = false;
}

void jump_threads_to_time(const Program& p, Graph* g, i64 time, i64 group) {
    if (!g->threads) return;
    for (int i = 0; i < p.threads; ++i) {
        Thread& t = g->threads[i];
        if (t.updategroup != group) continue;
        t.endtime = -1;
        t.starttime = -1;
        t.timelinestarttime = g->gametime - time;
    }
}

void short_circuit_timelines(const Program& p, Graph* g, i64 group) {
    if (!g->threads) return;
    for (int i = 0; i < p.threads; ++i) {
        Thread& t = g->threads[i];
        if (t.updategroup != group) continue;
        t.fastforward = true;
        t.endtime = g->gametime;
    }
}

void manual_update_function_thread(const Program& p, Graph* g, void* sentinel) {
    if (!g->threads) return;
    if (!enter(p, g)) return;
    for (int i = 0; i < p.threads; ++i) {
        Thread& t = g->threads[i];
        if (t.function_complete_sentinel != sentinel) continue;
        if (!p.functions.empty()) {
            execute_thread(p, t);
        } else if (t.currentnode != -1) {
            t.nodestate = 0;
            t.timelinestarttime = t.starttime = g->gametime;
            t.spawnedthread = -1;
            t.endtime = 0;
            end_thread(p, t);
        }
        return;
    }
}

void manual_update_update_group(const Program& p, Graph* g, i64 group) {
    if (!g->threads) return;
    if (!enter(p, g)) return;
    for (int i = 0; i < p.threads; ++i) {
        Thread& t = g->threads[i];
        if (t.updategroup == group && !t.manualupdate) execute_thread(p, t);
    }
}

void clear_update_group(const Program& p, Graph* g, i64 group) {
    if (!g->threads) return;
    for (int i = 0; i < p.threads; ++i)
        if (g->threads[i].updategroup == group) g->threads[i].updategroup = -1;
}

int thread_count(const Program& p) { return p.threads; }
int thread_data_count(const Program& p) { return p.thread_data; }
u64 global_data_len(const Program& p) { return p.data_size; }
u64 thread_data_len(const Program& p) { return p.thread_data_size; }

void state_names(const Program&, i64, i64** names, i64**, int* count) { *names = nullptr; *count = 0; }
void state_components(const Program&, i64** names, int* count) { *names = nullptr; *count = 0; }

int debug_names(const Program& p, i64 type, char*** names, int* count) {
    static char* none[1];
    for (const NameList& list : p.names) {
        if (list.type != static_cast<u64>(type)) continue;
        *names = const_cast<char**>(list.names.data());
        *count = static_cast<int>(list.names.size());
        return 1;
    }
    *names = none;
    *count = 0;
    return 0;
}

int metadata(const Program&, i64 name, i64 type, void* value) {
    if (static_cast<u64>(type) != kKinds[kInt].type) return 0;
    if (static_cast<u64>(name) != 0x1757E34CFEE649ull && static_cast<u64>(name) != 0x3A836AFE4672AF48ull) return 0;
    *static_cast<int*>(value) = 0;
    return 1;
}

bool bind(Program& p, const Bindings& game) {
    const LookupStepFn step = reinterpret_cast<LookupStepFn>(game.slot[kSlotLookupStep]);
    const LookupExpressionFn expression = reinterpret_cast<LookupExpressionFn>(game.slot[kSlotLookupExpression]);
    std::memcpy(p.game, game.slot, sizeof p.game);
    write_log = reinterpret_cast<LogFn>(game.slot[kSlotLog]);
    bool all = true;
    p.step_functions.clear();
    p.expression_functions.clear();
    for (const u64 type : p.step_types) all = (p.step_functions.emplace_back(step(static_cast<i64>(type))) != nullptr) && all;
    for (const u64 type : p.expression_types) {   // behind the program's own: those only a guard asks
        const bool own = p.expression_functions.size() < p.expression_limit.size();
        all = (p.expression_functions.emplace_back(expression(static_cast<i64>(type))) != nullptr || !own) && all;
    }
    for (Port& port : p.ports) {
        if (!port.present || (port.expression && !port.output)) continue;   // the game asks for those itself
        const BindFn callback = reinterpret_cast<BindFn>(game.slot[port.expression ? kSlotBindExpression : kSlotBindStep]);
        callback(static_cast<i64>(port.type), port.name, port.value_type, &port.offset, &port.set);
        all = all && port.set != nullptr;
    }
    return all;
}

}  // namespace script_host
