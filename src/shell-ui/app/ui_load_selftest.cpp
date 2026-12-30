// --selftest-ui-load --layout new --level <map>: how long opening a map holds the window,
// then what each part of the new layout costs per idle frame with 10,000 objects, first with nothing selected and then
// with everything selected. It prints milliseconds and heap allocations per part, for a person; it fails only when the
// map doesn't open or can't be filled.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <echo/importers/palette_index.hpp>

#include "alloc_counter.hpp"
#include "commands.hpp"
#include "selftest_registry.hpp"
#include "shell.hpp"
#include "stage_timer.hpp"

namespace echo::shell {
namespace {

using Clock = std::chrono::steady_clock;

constexpr std::size_t kObjects = 10'000;
constexpr int         kSettleFrames = 120;   // the lists and the problem check catch up over the first frames
constexpr int         kFrames = 60;

double ms_since(Clock::time_point start) { return std::chrono::duration<double, std::milli>(Clock::now() - start).count(); }

bool settle(const SelftestArgs& args) {
    double worst = 0;
    for (int i = 0; i < kSettleFrames; ++i) {
        const auto start = Clock::now();
        if (!args.frame()) return false;
        worst = std::max(worst, ms_since(start));
    }
    std::printf("LOAD settling, slowest frame %.1f ms\n", worst);
    return true;
}

void measure(const char* state, const SelftestArgs& args) {
    struct Part {
        std::vector<double> ms;
        std::uint64_t       allocations{};
    };
    std::map<std::string, Part> parts;
    stage_timing_enabled() = true;
    alloc_count_begin();
    for (int i = 0; i < kFrames; ++i) {
        stage_samples().clear();
        const auto start = Clock::now();
        if (!args.frame()) break;
        parts["whole frame"].ms.push_back(ms_since(start));
        for (const StageSample& sample : stage_samples()) {
            Part& part = parts[sample.name];
            part.ms.push_back(sample.ms);
            part.allocations += sample.allocations;
        }
    }
    alloc_count_end();
    stage_timing_enabled() = false;
    for (auto& [name, part] : parts) {
        std::ranges::sort(part.ms);
        const double median = part.ms[part.ms.size() / 2];
        if (median < 0.005 && part.allocations == 0) continue;
        std::printf("LOAD %-18s %-28s median %7.3f ms  worst %7.3f ms  allocations/frame %.1f\n", state, name.c_str(), median, part.ms.back(),
                    static_cast<double>(part.allocations) / kFrames);
    }
    std::fflush(stdout);
}

// What runs behind the card leaves the window free; everything else, and each slow frame after it, holds the window.
bool open_timed(Shell& s, const SelftestArgs& args) {
    stage_samples().clear();
    stage_timing_enabled() = true;
    const auto start = Clock::now();
    open_level(s, args.level.empty() ? std::string("mpl_arena_a") : args.level);
    const double total = ms_since(start);
    double       behind = 0;
    for (const StageSample& sample : stage_samples()) {
        std::printf("LOAD %-28s %8.1f ms\n", sample.name, sample.ms);
        if (std::string_view(sample.name) == "open: behind the card") behind += sample.ms;
    }
    std::printf("LOAD opening took %.0f ms, %.0f ms of it on the window's thread\n", total, total - behind);
    for (int i = 0; i < 120; ++i) {
        stage_samples().clear();
        const auto frame_start = Clock::now();
        if (!args.frame()) return false;
        const double ms = ms_since(frame_start);
        if (ms < 50) continue;
        std::printf("LOAD frame %d after opening: %.0f ms:", i, ms);
        for (const StageSample& sample : stage_samples()) {
            if (sample.ms > 5) std::printf(" %s %.0f", sample.name, sample.ms);
        }
        std::printf("\n");
    }
    stage_timing_enabled() = false;
    return s.session().is_open();
}

int run_ui_load_selftest(Shell& s, const SelftestArgs& args) {
    if (!open_timed(s, args) || !settle(args)) return 1;
    measure("map as it is", args);
    const auto objects = [&s] { return s.session().document().actors.size(); };
    // Only what a mapper places in numbers: copying everything is refused once it holds copies of the map's own rules.
    while (objects() < kObjects) {
        std::vector<ActorId> props;
        for (const model::Actor& actor : s.session().document().actors) {
            if (importers::static_model_of(actor)) props.push_back(actor.id);
        }
        props.resize(std::min(props.size(), kObjects - objects()));
        const auto   start = Clock::now();
        const Status copied = s.controller.duplicate(props);
        std::printf("LOAD duplicated %zu props: %zu objects, %.0f ms\n", props.size(), objects(), ms_since(start));
        if (!copied.ok() || props.empty()) {
            if (!copied.diagnostics().empty()) std::printf("LOAD refused: %s\n", copied.diagnostics().front().message.c_str());
            return 1;
        }
        if (!args.frame()) return 1;
    }
    run_command(s, Command::Deselect);
    if (objects() < kObjects || !settle(args)) return 1;
    measure("nothing selected", args);
    run_command(s, Command::SelectAll);
    if (!settle(args)) return 1;
    measure("all selected", args);
    return 0;
}

const SelftestRegistration kUiLoadSelftest("--selftest-ui-load", run_ui_load_selftest);

}  // namespace
}  // namespace echo::shell
