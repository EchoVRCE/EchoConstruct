#include "help_diagnostics.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <iterator>

#include <imgui.h>

#include <echo/foundation/primitives.hpp>

#include "commands.hpp"
#include "frame_hooks.hpp"
#include "shell.hpp"

namespace echo::shell {
namespace {

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

bool starts_with_ci(std::string_view text, std::string_view prefix) {
    return text.size() >= prefix.size()
           && std::equal(prefix.begin(), prefix.end(), text.begin(), [](char a, char b) { return lower(a) == lower(b); });
}

std::string_view level_word(LogLevel level) {
    switch (level) {
        case LogLevel::Warning: return "warning";
        case LogLevel::Error:   return "error";
        case LogLevel::Success: return "done";
        case LogLevel::Info:    break;
    }
    return "info";
}

}  // namespace

std::string redact_home(std::string_view text, std::string_view home) {
    if (menus6_mutant("no-redact")) return std::string(text);
    std::string back(home), forward(home);
    std::ranges::replace(back, '/', '\\');
    std::ranges::replace(forward, '\\', '/');
    while (!back.empty() && back.back() == '\\') back.pop_back();
    while (!forward.empty() && forward.back() == '/') forward.pop_back();
    if (back.size() < 3) return std::string(text);   // "C:" alone would eat every drive path
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size();) {
        const std::string_view rest = text.substr(i);
        if (starts_with_ci(rest, back) || starts_with_ci(rest, forward)) {
            out += "<home>";
            i += back.size();
        } else {
            out += text[i++];
        }
    }
    return out;
}

std::string user_home() {
    wchar_t*    value = nullptr;
    std::size_t size = 0;
    if (_wdupenv_s(&value, &size, L"USERPROFILE") != 0 || value == nullptr) return {};
    std::string home = path_utf8(std::filesystem::path(value));
    std::free(value);
    return home;
}

std::string diagnostics_text(Shell& s, std::string_view home) {
    std::string text = "EchoConstruct diagnostics\n";
    text += "Version: " ECHO_VERSION "\n";
#ifdef ECHO_BUILD_SHA
    text += "Build: " ECHO_BUILD_SHA "\n";
#else
    text += "Build: not recorded in this build\n";
#endif
    if (s.renderer) text += std::format("GPU: {}\n", s.renderer->adapter_name());
    else text += "GPU: no 3D preview\n";
    if (needs_first_run(s)) text += "Game files: not set up\n";
    else text += std::format("Game files: {}\n", path_utf8(s.settings.corpus));
    const std::string& map = s.session().map_name();
    text += std::format("Map: {}\n", s.session().is_open() ? (map.empty() ? std::string("(unnamed)") : map) : std::string("(none open)"));
    const std::size_t shown = std::min(s.log.size(), kDiagnosticLogLines);
    text += std::format("Last {} log lines:\n", shown);
    for (auto line = std::next(s.log.begin(), static_cast<std::ptrdiff_t>(s.log.size() - shown)); line != s.log.end(); ++line) {
        text += std::format("[{}] {}: {}\n", level_word(line->level), line->source, line->text);
    }
    return redact_home(text, home);
}

void copy_diagnostics(Shell& s) {
    const std::string text = diagnostics_text(s, user_home());
    ImGui::SetClipboardText(text.c_str());
    toast(s, LogLevel::Success, "Copied the diagnostics to the clipboard. Your home folder reads <home>; paste them into your report.");
}

}  // namespace echo::shell
