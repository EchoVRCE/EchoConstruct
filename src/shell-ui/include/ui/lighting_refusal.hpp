#pragma once

// Kept out of ui/lighting_derivation.hpp: bake_job.cpp includes that header, so every byte of it is in the baker's
// build fingerprint (cmake/baker_fingerprint.cmake), and an edit there re-keys every shipped fit's gather digest.

#include <string>
#include <string_view>

namespace echo::ui {

// A fit's refusal as the notice shows it: without the level id the fit prefixes it with, in plain words.
std::string plain_refusal_reason(std::string_view level, std::string_view refusal);

}  // namespace echo::ui
