#include <echo/quest/sound_refs.hpp>

#include <algorithm>
#include <bitset>
#include <cstring>
#include <iterator>
#include <memory>
#include <unordered_map>
#include <unordered_set>

#include <echo/quest/steps_carry.hpp>
#include "steps_common.hpp"

namespace echo::quest {
namespace {

bool name_char(u8 c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }

constexpr u32 kFnvBasis = 2166136261u, kFnvPrime = 16777619u;
u32 fnv_step(u32 h, u8 c) { return (h * kFnvPrime) ^ static_cast<u8>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c); }

// Every defined event `bytes` names. The 64 Kbit filter on the low half rejects almost every offset before the set
// lookup: a level's rows run to tens of megabytes.
void scan(std::span<const u8> bytes, const std::unordered_set<u32>& defined, const std::bitset<65536>& low, std::unordered_set<u32>& named) {
    const auto hit = [&](u32 v) {
        if (low.test(v & 0xffff) && defined.contains(v)) named.insert(v);
    };
    for (std::size_t i = 0; i + 4 <= bytes.size(); ++i) {
        u32 v;
        std::memcpy(&v, bytes.data() + i, 4);
        hit(v);
    }
    u32         h = kFnvBasis;
    std::size_t run = 0;
    for (const u8 c : bytes) {
        if (name_char(c)) {
            h = fnv_step(h, c);
            ++run;
            continue;
        }
        if (run >= 2) hit(h);
        h = kFnvBasis;
        run = 0;
    }
    if (run >= 2) hit(h);
}

}  // namespace

u32 wwise_name_id(std::string_view name) {
    u32 h = kFnvBasis;
    for (const char c : name) h = fnv_step(h, static_cast<u8>(c));
    return h;
}

std::function<std::vector<u32>(u64 bank)> level_referenced_events(std::span<const EmitRow* const> rows, const RowBytesVisitor& more) {
    const u64 bank_type = detail::family_type_hash("CWWiseSoundBankResource");
    auto by_bank = std::make_shared<std::unordered_map<u64, std::vector<u32>>>();
    std::unordered_set<u32> defined;
    std::bitset<65536>      low;
    for (const EmitRow* row : rows) {
        if (row->type != bank_type) continue;
        std::vector<u32>& events = (*by_bank)[row->name];
        events = wwise_bank_events(row->bytes);
        for (const u32 e : events) {
            defined.insert(e);
            low.set(e & 0xffff);
        }
    }
    std::unordered_set<u32> named;
    if (!defined.empty()) {
        for (const EmitRow* row : rows)
            if (row->type != bank_type) scan(row->bytes, defined, low, named);
        if (more) more([&](std::span<const u8> bytes) { scan(bytes, defined, low, named); });
    }
    for (auto& [bank, events] : *by_bank) {
        std::vector<u32> played;
        std::ranges::copy_if(events, std::back_inserter(played), [&](u32 e) { return named.contains(e); });
        if (!played.empty()) events = std::move(played);
    }
    return [by_bank](u64 bank) {
        const auto it = by_bank->find(bank);
        return it == by_bank->end() ? std::vector<u32>{} : it->second;
    };
}

}  // namespace echo::quest
