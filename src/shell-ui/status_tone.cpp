#include <ui/status_tone.hpp>

#include <string_view>

#include <ui/finding_text.hpp>

namespace echo::ui {
namespace {

Tone tone_of_severity(Severity severity) {
    switch (severity) {
        case Severity::Blocking: return Tone::Error;
        case Severity::Warning: return Tone::Warning;
        case Severity::Info: return Tone::Info;
    }
    return Tone::Info;
}

}  // namespace

Tone tone_of(const Diagnostic& d) {
    if (detail::g_tone_severity_only) return tone_of_severity(d.severity);
    // Both spellings occur: BAKE.CANCELLED and BAKE.LIGHTING.DERIVE_CANCELLED.
    const std::string_view code = d.code;
    if (finding_text(code).neutral || code.ends_with(".CANCELLED") || code.ends_with("_CANCELLED")) return Tone::Neutral;
    return tone_of_severity(d.severity);
}

std::string presented_message(const Diagnostic& d) {
    if (!finding_text(d.code).shipped_data) return d.message;
    return "The game's own files have something the editor cannot use here; your map is fine and nothing needs fixing ("
           + d.code + "). Details: " + d.message;
}

bool offers_reopen(const Diagnostic& d) { return finding_text(d.code).reopen; }

}  // namespace echo::ui
