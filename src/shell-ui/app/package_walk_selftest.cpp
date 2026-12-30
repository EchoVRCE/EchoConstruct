// --selftest-package-walk --corpus <game levels> --shots <empty folder> [--quest <Quest data>]: what a new user does first,
// in the shipped program. A blank arena, a shape, save, and at once the Export window's button, for PC and with --quest for
// Quest too. tools\verify_package.ps1 runs it on the finished package.
#include <chrono>
#include <cstdio>
#include <thread>

#include <ui/blockout.hpp>
#include <ui/generated_content.hpp>
#include <ui/play_job.hpp>

#include "commands.hpp"
#include "play_export.hpp"
#include "play_panel.hpp"
#include "selftest_registry.hpp"
#include "shell.hpp"

namespace echo::shell {
namespace {

namespace fs = std::filesystem;

struct Walk {
    Shell&                                s;
    const SelftestArgs&                   args;
    std::chrono::steady_clock::time_point began = std::chrono::steady_clock::now();

    template <class Until>
    bool wait(double seconds, Until until) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
        while (!until()) {
            if (std::chrono::steady_clock::now() > end || !args.frame()) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return true;
    }

    bool check(bool ok, const char* what, const std::string& why = {}) const {
        std::printf("%s  package walk: %s (%.0f s)%s%s\n", ok ? "PASS" : "FAIL", what,
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count(), ok || why.empty() ? "" : ": ", ok ? "" : why.c_str());
        std::fflush(stdout);
        return ok;
    }

    static std::string reason(const Status& status) { return status.diagnostics().empty() ? std::string() : status.diagnostics().front().message; }

    // The user doesn't wait for the map to finish opening, so neither does this.
    bool export_map(const fs::path& out) {
        const fs::path file = ui::pc_export_file(out, "package_walk");
        const bool     quest = !s.settings.quest_packages.empty();
        project_prompts().choose_export_file = nullptr;   // Export picks the place itself, as for a user, also when it starts later
        play_settings().maps = out / "maps";   // never the game's own maps folder
        if (!start_export_to(s, {.pc = true, .quest = quest})) return check(false, "Export starts", job_view(s).refusal);
        if (const JobView job = job_view(s); job.waiting) std::printf("      %s\n", job.doing.c_str());
        const bool      ended = wait(400, [&] { return job_view(s).over; });
        const JobView   job = job_view(s);
        std::error_code ec;
        const bool      pc = check(ended && job.pc.status == ui::TargetStatus::Written && fs::exists(file, ec) && fs::file_size(file, ec) > 0,
                                   "the map is exported for PC", ended ? job.why + " " + job.pc.why : "it took longer than 400 s: " + job.doing);
        if (!quest) return pc;
        return check(ended && job.quest.status == ui::TargetStatus::Written, "the map is exported for Quest", job.quest.why) && pc;
    }
};

int run_package_walk(Shell& s, const SelftestArgs& args) {
    Walk walk{s, args};
    if (args.corpus.empty() || args.shots.empty()) return walk.check(false, "needs --corpus and --shots"), 1;
    const auto starts = [] { return ui::generated_content_status(); };
    walk.wait(400, [&] { return starts().state != ui::GeneratedState::Working && starts().state != ui::GeneratedState::NotStarted; });
    if (!walk.check(starts().state == ui::GeneratedState::Ready, "kits and starting maps are made", starts().message)) return 1;

    if (const Status made = create_new_map(s, "blank:true_blank_arena", "Package walk"); !walk.check(made.ok(), "a blank arena opens", Walk::reason(made))) return 1;

    const std::size_t before = s.controller.document().actors.size();
    const Status      placed = ui::add_blockout(s.controller, {}, Trs{.pos = {0, 2, -20}});
    if (!walk.check(placed.ok() && s.controller.document().actors.size() > before, "a shape is placed", Walk::reason(placed))) return 1;

    const Status saved = s.controller.save_project(args.shots / "package_walk.emk2");
    if (!walk.check(saved.ok(), "the map is saved", Walk::reason(saved))) return 1;
    if (!walk.export_map(args.shots)) return 1;
    return walk.check(args.shot(args.shots / "package_walk.png") != nullptr, "the map is drawn") ? 0 : 1;
}

const SelftestRegistration kPackageWalk{"--selftest-package-walk", run_package_walk};

}  // namespace
}  // namespace echo::shell
