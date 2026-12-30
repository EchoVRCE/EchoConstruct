#pragma once

// The lighting fit's own code lives in light_fit_stages.cpp, hashed into kFitCode (cmake/fit_sources.txt).
// These are the helpers it shares with the lookup code in lighting_derivation.cpp.

#include <string>
#include <vector>

#include <ui/lighting_fit.hpp>

namespace echo::ui {

template <class T>
std::vector<Diagnostic> diagnostics_of(const Result<T>& result) {
    return {result.diagnostics().begin(), result.diagnostics().end()};
}

Diagnostic refusal(std::string message, std::string subject = {});

}  // namespace echo::ui
