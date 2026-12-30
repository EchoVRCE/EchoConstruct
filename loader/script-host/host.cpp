#include "host.hpp"

#include "platform.hpp"
#include "runtime.hpp"

#include <algorithm>
#include <mutex>
#include <utility>

namespace script_host {
namespace {

constexpr int kNothingSet = kSets - 1;

struct Served { u64 script = 0; std::unique_ptr<Program> program; std::vector<const Bindings*> tables; };

std::mutex     lock;
Served         served[kNothingSet];
const Program* program_of_set[kSets];

const Program& nothing() {
    static const Program empty = [] {
        Program p;
        p.step_at.resize(1);
        p.arguments_at = sizeof(Behind);
        return p;
    }();
    return empty;
}

// The game calls some entries without saying which script it means, so every script has functions of its own.
template <int Set> struct Entries {
#define ENTRY(name, slot, result, ...) \
    template <class... A> static result name(A... args) { return script_host::name(*program_of_set[Set], args...); }
    SCRIPT_ENTRIES(ENTRY)
#undef ENTRY
};

template <int Set> void hand_over(Bindings& table) {
#define ENTRY(name, slot_, result, ...) \
    table.slot[slot_] = reinterpret_cast<void*>(static_cast<result (*)(__VA_ARGS__)>(&Entries<Set>::name));
    SCRIPT_ENTRIES(ENTRY)
#undef ENTRY
}

template <int... Set> void hand_over_set(int set, Bindings& table, std::integer_sequence<int, Set...>) {
    static constexpr void (*kHandOver[])(Bindings&) = {&hand_over<Set>...};
    kHandOver[set](table);
}

// The script's hash, or 0 when the memory around the table isn't the game's record of a script of this module.
u64 script_of(const Bindings* table) {
    const char* record = reinterpret_cast<const char*>(table) - kRecordToBindings;
    void* module = nullptr;
    u64 script = 0;
    if (!platform::read_memory(record + kRecordToModule, &module, sizeof module) || module != platform::own_module()) return 0;
    return platform::read_memory(record + kRecordToHash, &script, sizeof script) ? script : 0;
}

}  // namespace

bool offer(u64 script, std::unique_ptr<Program> program) {
    const std::lock_guard guard(lock);
    if (script == 0) return false;
    for (int set = 0; set < kNothingSet; ++set) {
        if (served[set].script != 0 && served[set].script != script) continue;
        if (served[set].script == script) return false;
        served[set] = {script, std::move(program), {}};
        program_of_set[set] = served[set].program.get();
        return true;
    }
    return false;
}

std::unique_ptr<Program> take_back(u64 script) {
    const std::lock_guard guard(lock);
    for (int set = 0; set < kNothingSet && script != 0; ++set) {
        if (served[set].script != script) continue;
        program_of_set[set] = &nothing();
        return std::exchange(served[set], {}).program;
    }
    return nullptr;
}

bool in_use(u64 script) {
    const std::lock_guard guard(lock);
    for (const Served& one : served)
        if (one.script == script && script != 0)
            return std::ranges::any_of(one.tables, [&](const Bindings* table) { return script_of(table) == script; });
    return false;
}

void clear() {
    const std::lock_guard guard(lock);
    for (int set = 0; set < kNothingSet; ++set) {
        program_of_set[set] = &nothing();
        served[set] = {};
    }
}

void setup(Bindings* table) {
    const std::lock_guard guard(lock);
    program_of_set[kNothingSet] = &nothing();
    const u64 script = script_of(table);
    int set = kNothingSet;
    for (int k = 0; k < kNothingSet && script != 0; ++k)
        if (served[k].script == script) set = k;
    if (set != kNothingSet) {
        Served& one = served[set];
        std::erase_if(one.tables, [&](const Bindings* old) { return old == table || script_of(old) != script; });
        one.tables.push_back(table);
        if (!bind(*one.program, *table)) {
            write_log("map script", 8, "A map's script needs something this game doesn't have; it does nothing.");
            set = kNothingSet;
        }
    }
    hand_over_set(set, *table, std::make_integer_sequence<int, kSets>{});
}

}  // namespace script_host
