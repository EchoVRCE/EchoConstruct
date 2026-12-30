#pragma once
#include <string>
#include <string_view>

namespace echo::shell {

struct Shell;

inline constexpr std::size_t kDiagnosticLogLines = 50;

// Help > Copy diagnostics: version, build, GPU, game files, the map and the last log lines, for a bug report.
// Every copy of the user's home folder reads "<home>". Nothing is written to disk or sent anywhere.
std::string diagnostics_text(Shell&, std::string_view home);
std::string redact_home(std::string_view text, std::string_view home);
std::string user_home();   // %USERPROFILE% as UTF-8; empty when unset
void        copy_diagnostics(Shell&);   // to the clipboard, with a toast

}  // namespace echo::shell
