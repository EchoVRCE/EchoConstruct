#pragma once
// The two evidence tables behind combat_port.hpp and headset_witness() (quest_combat_port.inc,
// quest_headset_witness.inc), opened for quest_report_tests. Not a public header.
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <echo/quest/combat_port.hpp>
#include <echo/quest/rules.hpp>

namespace echo::quest {

std::span<const CombatEvidenceRow> shipped_combat_evidence() noexcept;
// One line per defect: a row that is not an F3 combat type, a type listed twice, a Proven row without evidence or
// runtime, an F3 type with no row.
std::vector<std::string> lint_combat_evidence(std::span<const CombatEvidenceRow>);
// The provider register_evidence_combat_port() adds, over any rows: it lists the well-formed Proven F3 rows only.
std::unique_ptr<CombatPortProvider> make_evidence_combat_port(std::span<const CombatEvidenceRow>);

std::span<const HeadsetWitness> shipped_headset_witnesses() noexcept;
// One line per defect: an empty date, build or evidence, a type that is not an F2 or F3 carried part, a type twice.
std::vector<std::string> lint_headset_witnesses(std::span<const HeadsetWitness>);
// Tests only: headset_witness() reads `rows` instead of the shipped table until called again with {}.
void seed_headset_witnesses(std::span<const HeadsetWitness> rows) noexcept;

}  // namespace echo::quest
