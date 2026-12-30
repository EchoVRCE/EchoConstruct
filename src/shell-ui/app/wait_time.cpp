#include "wait_time.hpp"

#include <algorithm>
#include <fstream>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include <imgui.h>

#include <ui/bake_eta.hpp>

#include "kit_imgui.hpp"
#include "panels.hpp"
#include "play_export.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"

namespace echo::shell {
namespace {

constexpr std::size_t kKept = 200;
constexpr double      kWorthKeeping = 1.0;   // seconds
constexpr float       kShareToGuessFrom = 0.1f;
constexpr double      kOverdue = 1.3;   // times the last one: the guess was wrong

struct Taken {
    std::string key;
    double      seconds{};
};

std::mutex g_taken_mutex;   // the card over an opening map asks from its own thread

// The newest last. One line each in the file: seconds, tab, key.
std::vector<Taken>& taken() {
    static std::vector<Taken> all = [] {
        std::vector<Taken> read;
        std::ifstream      in(user_settings_file("wait_times.txt"));
        Taken              t;
        while (in >> t.seconds && in.get() == '\t' && std::getline(in, t.key)) read.push_back(t);
        return read;
    }();
    return all;
}

std::optional<double> last_time(std::string_view key) {
    const std::lock_guard lock(g_taken_mutex);
    const auto            found = std::ranges::find(taken(), key, &Taken::key);
    return found == taken().end() || found->seconds <= 0 ? std::nullopt : std::optional(found->seconds);
}

}  // namespace

void note_wait(std::string_view key, double seconds) {
    if (key.empty() || seconds < kWorthKeeping) return;
    const std::lock_guard lock(g_taken_mutex);
    std::vector<Taken>&   all = taken();
    std::erase_if(all, [key](const Taken& t) { return t.key == key; });
    all.push_back({std::string(key), seconds});
    if (all.size() > kKept) all.erase(all.begin());
    std::ofstream out(user_settings_file("wait_times.txt"));   // a lost file only costs the guess
    for (const Taken& t : all) out << t.seconds << '\t' << t.key << '\n';
}

WaitShown wait_shown(const Wait& wait) {
    if (wait.share >= 0.f) {
        const float share = std::min(wait.share, 1.f);
        if (wait.seconds > 0 && share >= kShareToGuessFrom) return {share, ui::time_left_text(wait.seconds / share - wait.seconds)};
        return {share, std::to_string(static_cast<int>(share * 100.f)) + "% done"};
    }
    const std::optional<double> last = wait.key.empty() ? std::nullopt : last_time(wait.key);
    if (last && wait.seconds >= 0 && wait.seconds < *last * kOverdue)
        return {static_cast<float>(std::min(wait.seconds / *last, 0.95)), ui::time_left_text(*last - wait.seconds)};
    return {-1.f, wait.seconds >= 2.0 ? std::to_string(static_cast<int>(wait.seconds)) + " s so far" : std::string()};
}

void draw_wait(const ui::UserText& what, const Wait& wait) {
    const WaitShown shown = wait_shown(wait);
    kit::TextWrapped(what);
    kit::ProgressBar(shown.progress >= 0.f ? shown.progress : -static_cast<float>(ImGui::GetTime()) * 0.5f, ImVec2(-1.f, px(4)), kit::opt_text(""));
    kit::TextDisabled(kit::format("%s", shown.words.c_str()));   // an empty line too: nothing below may jump
    ImGui::Spacing();
}

Wait job_wait(const JobView& job, bool for_quest) {
    static std::string step;
    static double      since = 0;
    const double       now = ImGui::GetTime();
    std::string        key = job.running && !job.cancelling && !job.in_game ? "job " + job.doing + (for_quest ? " quest" : "") : std::string();
    if (key != step) {
        const bool stopped = job.cancelling || job.stage == ui::JobStage::Failed || job.stage == ui::JobStage::Cancelled;
        if (!stopped && !job.waiting) note_wait(step, now - since);
        step = key;
        since = now;
    }
    return {.key = std::move(key), .seconds = step.empty() ? -1.0 : now - since, .share = step.empty() ? -1.f : job.share};
}

}  // namespace echo::shell
