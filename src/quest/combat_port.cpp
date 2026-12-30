#include <echo/quest/combat_port.hpp>

#include "evidence_tables.hpp"

#include <algorithm>
#include <cstdio>
#include <set>

namespace echo::quest {

void CombatPortRegistry::add(std::unique_ptr<CombatPortProvider> provider) {
    if (provider) providers_.push_back(std::move(provider));
}

const CombatPortProvider* CombatPortRegistry::find(u64 win10_type) const noexcept {
    for (const auto& provider : providers_)
        if (std::ranges::find(provider->win10_types(), win10_type) != provider->win10_types().end()) return provider.get();
    return nullptr;
}

namespace {

constexpr CombatEvidenceRow kCombatEvidence[] = {
#include "quest_combat_port.inc"
};

const FamilyType* family_type(u64 win10_type) noexcept {
    const auto types = quest_family_types();
    const auto it = std::ranges::find_if(types, [&](const FamilyType& t) { return t.win10 == win10_type; });
    return it == types.end() ? nullptr : &*it;
}

std::string type_label(u64 win10_type) {
    if (const FamilyType* t = family_type(win10_type)) return std::string(t->name);
    char hex[24];
    std::snprintf(hex, sizeof hex, "0x%016llX", static_cast<unsigned long long>(win10_type));
    return std::string("a type the family table lacks (") + hex + ")";
}

bool is_f3_part(u64 win10_type) noexcept {
    const FamilyType* t = family_type(win10_type);
    return t != nullptr && t->family == Family::F3 && !t->sidecar;
}

bool proven(const CombatEvidenceRow& row) noexcept {
    return row.proof == CombatProof::Proven && !row.evidence.empty() && !row.runtime.empty() && is_f3_part(row.win10_type);
}

// A Proven row's PC bytes are the form the nevr runtime was seen running on a headset, so the port keeps them.
class EvidenceCombatPort final : public CombatPortProvider {
public:
    explicit EvidenceCombatPort(std::span<const CombatEvidenceRow> rows) {
        for (const CombatEvidenceRow& row : rows)
            if (proven(row)) proven_types_.push_back(row.win10_type);
    }
    std::string_view     name() const noexcept override { return "nevr-runtime combat (evidence table)"; }
    std::span<const u64> win10_types() const noexcept override { return proven_types_; }
    std::optional<Result<EmitGroup>> port(const EmitGroup& group, const EmitContext&) const override { return Result<EmitGroup>(group); }

private:
    std::vector<u64> proven_types_;
};

}  // namespace

std::span<const CombatEvidenceRow> shipped_combat_evidence() noexcept { return kCombatEvidence; }

std::vector<std::string> lint_combat_evidence(std::span<const CombatEvidenceRow> rows) {
    std::vector<std::string> defects;
    std::set<u64>            seen;
    for (const CombatEvidenceRow& row : rows) {
        const std::string label = type_label(row.win10_type);
        if (!is_f3_part(row.win10_type)) defects.push_back(label + ": not an F3 combat type");
        if (!seen.insert(row.win10_type).second) defects.push_back(label + ": listed twice");
        if (row.proof == CombatProof::Proven && row.evidence.empty()) defects.push_back(label + ": Proven without evidence");
        if (row.proof == CombatProof::Proven && row.runtime.empty()) defects.push_back(label + ": Proven without the runtime build");
    }
    for (const FamilyType& t : quest_family_types())
        if (t.family == Family::F3 && !t.sidecar && !seen.contains(t.win10)) defects.push_back(std::string(t.name) + ": no row");
    return defects;
}

std::unique_ptr<CombatPortProvider> make_evidence_combat_port(std::span<const CombatEvidenceRow> rows) {
    return std::make_unique<EvidenceCombatPort>(rows);
}

void register_evidence_combat_port() {
    static const bool registered = (combat_ports().add(make_evidence_combat_port(kCombatEvidence)), true);
    (void)registered;
}

CombatPortRegistry& combat_ports() {
    static CombatPortRegistry registry;
    return registry;
}

}  // namespace echo::quest
