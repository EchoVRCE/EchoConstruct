#pragma once
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <echo/renderer/preview.hpp>

namespace echo::shell {

struct Shell;

// What app_main parsed for a self-registered selftest, plus its frame and input hooks.
struct SelftestArgs {
    std::string                                      level;
    std::filesystem::path                            corpus;
    std::filesystem::path                            shots;
    std::vector<std::pair<std::string, std::string>> mutants;   // every "--<name>-mutant <value>", flag without dashes
    std::function<bool()>                            frame;     // draws one frame; false once the window closed
    std::function<void(float, float)>                click;     // a real left click at a window pixel
    // Draws one frame and returns the window capture; null when the frame or the capture failed.
    std::function<const render::CapturedFrame*(const std::filesystem::path&)> shot;

    // The value of "--<name>-mutant", or "" when it was not given.
    std::string_view mutant(std::string_view name) const;
};

using SelftestRun = int (*)(Shell&, const SelftestArgs&);

// A selftest that owns its flag: `--selftest-ui-kit` registers once in its own .cpp and app_main runs it after
// its own chain of selftests, with the window hidden. A second registration of one flag is refused at startup.
struct SelftestRegistration {
    SelftestRegistration(std::string_view flag, SelftestRun run);
};

SelftestRun find_selftest(std::string_view flag);
std::vector<std::string> duplicate_selftest_flags();

// A Windows message with only an OK button. A self-test prints it and goes on: nobody is there to click.
void tell_in_box(void* owner_window, const std::wstring& text, unsigned icon);

}  // namespace echo::shell
