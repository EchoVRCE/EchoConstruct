#pragma once
// Mutant arms' planted text (FWR-112 Q3 option A): a test registers the planter, so no hex is spelled under src/.

#include <span>
#include <string>
#include <string_view>

#include <echo_contracts.hpp>

namespace echo::foundation {

struct PlantInput {
    u64                 value = 0;
    std::span<const u8> bytes{};   // rows 94/95's 32-byte seeds
};
using Planter = std::string (*)(const PlantInput&);
void set_planter(std::string_view mutant, Planter) noexcept;   // tests/ only (rule E6: red anywhere under src/)
// The registered planter's text. With none registered it returns "planter missing for <mutant>" and writes that line
// to stderr. It never spells hex, so the arm's gate passes, its MUSTFAIL goes red, and the gap is named.
std::string planted_text(std::string_view mutant, const PlantInput&);

}  // namespace echo::foundation
