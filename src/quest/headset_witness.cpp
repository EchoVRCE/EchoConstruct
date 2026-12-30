#include <echo/foundation/work_counters.hpp>
#include <echo/quest/rules.hpp>

#include "evidence_tables.hpp"

#include <algorithm>
#include <cstdio>
#include <set>

namespace echo::quest {

namespace {

// A vector, not an array: the table ships empty and a zero-length array is ill-formed.
const std::vector<HeadsetWitness>& witnesses() {
    static const std::vector<HeadsetWitness> rows = {
#include "quest_headset_witness.inc"
    };
    return rows;
}

std::span<const HeadsetWitness> g_seeded;

bool carried_part(u64 win10_type) noexcept {
    const auto types = quest_family_types();
    const auto it = std::ranges::find_if(types, [&](const FamilyType& t) { return t.win10 == win10_type; });
    return it != types.end() && !it->sidecar && (it->family == Family::F2 || it->family == Family::F3);
}

bool well_formed(const HeadsetWitness& w) noexcept { return !w.date.empty() && !w.build.empty() && !w.evidence.empty(); }

}  // namespace

std::span<const HeadsetWitness> shipped_headset_witnesses() noexcept { return witnesses(); }

std::vector<std::string> lint_headset_witnesses(std::span<const HeadsetWitness> rows) {
    std::vector<std::string> defects;
    std::set<u64>            seen;
    for (const HeadsetWitness& w : rows) {
        const auto types = quest_family_types();
        const auto it = std::ranges::find_if(types, [&](const FamilyType& t) { return t.win10 == w.win10_type; });
        char hex[24];
        std::snprintf(hex, sizeof hex, "0x%016llX", static_cast<unsigned long long>(w.win10_type));
        const std::string label = it != types.end() ? std::string(it->name) : std::string("a type the family table lacks (") + hex + ")";
        if (w.date.empty()) defects.push_back(label + ": no date");
        if (w.build.empty()) defects.push_back(label + ": no build");
        if (w.evidence.empty()) defects.push_back(label + ": no evidence");
        if (!carried_part(w.win10_type)) defects.push_back(label + ": not an F2 or F3 carried part");
        if (!seen.insert(w.win10_type).second) defects.push_back(label + ": listed twice");
    }
    return defects;
}

void seed_headset_witnesses(std::span<const HeadsetWitness> rows) noexcept { g_seeded = rows; }

std::optional<HeadsetWitness> headset_witness(u64 win10_type) noexcept {
    if (perf::mutant("witness-ignored")) return std::nullopt;
    const std::span<const HeadsetWitness> rows = g_seeded.empty() ? shipped_headset_witnesses() : g_seeded;
    const auto it = std::ranges::find_if(rows, [&](const HeadsetWitness& w) { return w.win10_type == win10_type && well_formed(w); });
    if (it == rows.end()) return std::nullopt;
    return *it;
}

}  // namespace echo::quest
