#pragma once
// How a finding reads to the user: its tone, its words, and whether it offers [Reopen map] (WAVE5 3.2, carried by
// WAVE6 4.2 S0; W6-UI implements it). Until then the tone follows the severity and the producer's words stand.
#include <string>

#include <echo/foundation/primitives.hpp>

namespace echo::ui {

enum class Tone : u8 { Error, Warning, Info, Neutral };
Tone tone_of(const Diagnostic&);                   // finding_text flags, then the *_CANCELLED suffix rule, then severity
std::string presented_message(const Diagnostic&);  // shipped_data -> family wording + code; producer text kept as detail
bool offers_reopen(const Diagnostic&);             // flag `reopen`: [Reopen map]

namespace detail {
// ui6_tests --tone-mutant severity-only: the tone ignores the flags and the suffix rule.
inline bool g_tone_severity_only = false;
}

}  // namespace echo::ui
