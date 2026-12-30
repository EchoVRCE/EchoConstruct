#pragma once

#include <echo/foundation/error_text.hpp>

#include <string>
#include <string_view>

namespace echo::ui {

// The shell's names for foundation's error words (FWR-83, FWR-86): an HRESULT in words, never its number.
inline std::string error_text(HRESULT hr) { return foundation::error_text(hr); }
inline std::string failure_text(std::string_view kind, HRESULT hr) { return foundation::failure_text(kind, hr); }
inline std::string with_cause(std::string_view sentence, std::string_view context, HRESULT hr) {
    return foundation::with_cause(sentence, context, hr);
}

}  // namespace echo::ui
