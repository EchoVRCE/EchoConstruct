// --selftest-window-shot [--level <stock level | blank:<key>>] --shots <dir>: opens the level, waits until its lighting and layers
// are read, and saves the whole editor window as window.png. Works in every layout.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <thread>

#include <ui/bake_job.hpp>
#include <ui/generated_content.hpp>

#include "commands.hpp"
#include "selftest_registry.hpp"
#include "shell.hpp"

namespace echo::shell {
namespace {

int run_window_shot(Shell& s, const SelftestArgs& args) {
    if (!args.level.empty()) {
        if (args.level.starts_with("blank:")) {
            // An installed editor makes the templates from the game files, or checks the ones it made, after it has started.
            while (ui::generated_content_status().state < ui::GeneratedState::Ready && args.frame()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            const Status made = create_new_map(s, args.level, "blank_shot");
            for (const Diagnostic& d : made.diagnostics()) std::printf("      %s %s\n", d.code.c_str(), d.message.c_str());
        }
        else if (!s.session().is_open()) open_level(s, args.level);
        // The new layout opens a map on a worker and shows it some frames later.
        for (int i = 0; i < 6000 && !s.session().is_open() && args.frame(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (!s.session().is_open()) return std::printf("FAIL  %s did not open\n", args.level.c_str()), 1;
    }
    const auto start = std::chrono::steady_clock::now();
    const auto waited = [&start] { return std::chrono::steady_clock::now() - start; };
    // Models, textures and thumbnails keep streaming in after the level is open.
    while (waited() < std::chrono::seconds(20) ||
           ((s.session().layer_load_in_flight() || (s.bake && s.bake->prewarming())) && waited() < std::chrono::minutes(3))) {
        if (!args.frame()) return 1;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    std::error_code ec;
    std::filesystem::create_directories(args.shots, ec);
    const bool saved = args.shot(args.shots / "window.png") != nullptr;
    std::printf("%s  %s\n", saved ? "PASS" : "FAIL", (args.shots / "window.png").string().c_str());
    return saved ? 0 : 1;
}

const SelftestRegistration kWindowShot{"--selftest-window-shot", run_window_shot};

}  // namespace
}  // namespace echo::shell
