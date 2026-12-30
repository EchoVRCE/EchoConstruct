#include <echo/foundation/primitives.hpp>
#include <ui/bake_eta.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <system_error>

namespace echo::ui {
namespace {

namespace fs = std::filesystem;

// kStageQuestTextures runs first though it is numbered last (bake_job.hpp).
constexpr BakeStage kRunOrder[] = {kStageQuestTextures, kStageGather, kStageCharts, kStageLighting, kStageEncoding, kStageReflections};

bool g_ignore_history = false;

std::optional<double> parse_seconds(std::string_view text) {
    double value = 0.0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || end != text.data() + text.size() || !std::isfinite(value) || value < 0.0) return std::nullopt;
    return value;
}

std::optional<u32> parse_stage(std::string_view text) {
    u32 value = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || end != text.data() + text.size() || value >= kStageDone) return std::nullopt;
    return value;
}

}  // namespace

std::string bake_times_key(std::string_view scope, std::string_view quality) {
    std::string key(scope);
    key += "/stages/";   // rows without it counted the whole bake as its first stage
    key += quality;
    return key;
}

fs::path bake_times_path(const fs::path& project) {
    if (project.empty()) return {};
    fs::path file = project;
    file += ".bake_times.tsv";
    return file;
}

StageTimes load_stage_times(const fs::path& file) {
    StageTimes times;
    if (file.empty()) return times;
    std::ifstream in(file, std::ios::binary);
    std::string   line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        const std::size_t first = line.find('\t');
        const std::size_t second = first == std::string::npos ? std::string::npos : line.find('\t', first + 1);
        if (first == 0 || second == std::string::npos || line.find('\t', second + 1) != std::string::npos) continue;
        const std::string_view row(line);
        const std::optional<u32>    stage = parse_stage(row.substr(first + 1, second - first - 1));
        const std::optional<double> seconds = parse_seconds(row.substr(second + 1));
        if (!stage || !seconds) continue;
        times.by_key[std::string(row.substr(0, first))][*stage] = *seconds;
    }
    return times;
}

bool save_stage_times(const fs::path& file, const StageTimes& times, std::string* why) {
    fs::path temporary = file;
    temporary += ".tmp";
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        out << "# bake times: scope/quality\tstage\tseconds (the last finished bake of each)\n";
        for (const auto& [key, seconds] : times.by_key)
            for (u32 stage = 0; stage < kStageDone; ++stage)
                if (seconds[stage] > 0.0) out << key << '\t' << stage << '\t' << seconds[stage] << '\n';
        out.flush();
        if (!out) {
            if (why) *why = "could not write " + echo::path_utf8(temporary);
            return false;
        }
    }
    std::error_code ec;
    fs::rename(temporary, file, ec);
    if (ec) {
        if (why) *why = "could not replace " + echo::path_utf8(file) + ": " + ec.message();
        fs::remove(temporary, ec);
        return false;
    }
    return true;
}

double seconds_left(const StageSeconds& last, BakeStage stage, f32 fraction, double stage_elapsed) {
    if (stage >= kStageDone) return 0.0;
    const double expected = last[stage];
    double left = fraction > 0.f ? expected * (1.0 - std::clamp(static_cast<double>(fraction), 0.0, 1.0))
                                 : std::max(expected - stage_elapsed, 0.0);
    const auto at = std::find(std::begin(kRunOrder), std::end(kRunOrder), stage);
    for (auto later = at == std::end(kRunOrder) ? at : at + 1; later != std::end(kRunOrder); ++later) left += last[*later];
    return left;
}

void BakeClock::start(std::string key, Clock::time_point now) {
    key_ = std::move(key);
    running_ = true;
    stage_.reset();
    stage_start_ = now;
    fraction_ = 0.f;
    took_ = {};
    start_ = now;
    done_so_far_ = 0.f;
}

void BakeClock::observe(std::optional<BakeStage> stage, f32 fraction, Clock::time_point now) {
    if (!running_ || !stage) return;   // "Waiting for the GPU" and "Showing the bake" name no stage
    if (stage != stage_) {
        if (stage_ && *stage_ < kStageDone) took_[*stage_] += std::chrono::duration<double>(now - stage_start_).count();
        stage_ = stage;
        stage_start_ = now;
    }
    fraction_ = fraction;
}

std::optional<double> BakeClock::seconds_left(const StageTimes& times, Clock::time_point now) const {
    if (!running_ || key_.empty() || g_ignore_history) return std::nullopt;
    const auto last = times.by_key.find(key_);
    if (last == times.by_key.end()) return std::nullopt;
    if (!stage_) {
        double total = 0.0;
        for (const double s : last->second) total += s;
        return total;
    }
    return ui::seconds_left(last->second, *stage_, fraction_, std::chrono::duration<double>(now - stage_start_).count());
}

double BakeClock::seconds_running(Clock::time_point now) const {
    return running_ ? std::chrono::duration<double>(now - start_).count() : 0.0;
}

f32 BakeClock::done_so_far(const StageTimes& times, Clock::time_point now) {
    if (!running_ || !stage_ || *stage_ >= kStageDone) return done_so_far_;
    constexpr StageSeconds kUsual{4, 3, 30, 6, 10, 0};   // by BakeStage; only their proportions count
    const auto             last = times.by_key.find(key_);
    const StageSeconds&    expected = last == times.by_key.end() ? kUsual : last->second;
    double before = 0.0, total = 0.0;
    bool   passed = false;
    for (const BakeStage stage : kRunOrder) {
        passed |= stage == *stage_;
        if (!passed) before += expected[stage];
        total += expected[stage];
    }
    if (total <= 0.0) return done_so_far_;
    // A stage that can't count what it does moves with the time it takes, ever slower.
    const double in_stage = std::chrono::duration<double>(now - stage_start_).count();
    const double part = fraction_ > 0.f ? static_cast<double>(fraction_) : 1.0 - std::exp(-in_stage / std::max(expected[*stage_], 1.0));
    done_so_far_ = std::max(done_so_far_, static_cast<f32>(std::min((before + expected[*stage_] * std::min(part, 1.0)) / total, 0.98)));
    return done_so_far_;
}

bool BakeClock::finish(bool completed, Clock::time_point now, StageTimes& times) {
    if (!running_) return false;
    const bool timed = stage_.has_value();   // a bake refused before its first stage has nothing to keep
    observe(kStageDone, 1.f, now);
    running_ = false;
    if (!completed || key_.empty() || !timed) return false;
    times.by_key[key_] = took_;
    return true;
}

long long time_left_shown(std::optional<double> seconds) {
    if (!seconds) return -1;
    const double s = std::max(*seconds, 0.0);
    if (s < 5.0) return 0;
    if (s < 60.0) return static_cast<long long>(std::ceil(s / 5.0)) * 5;
    return static_cast<long long>(std::ceil(s / 60.0)) * 60;
}

std::string time_left_text(std::optional<double> seconds) {
    const long long shown = time_left_shown(seconds);
    if (shown < 0) return "estimating\xE2\x80\xA6";
    if (shown == 0) return "almost done";
    if (shown < 60) return "about " + std::to_string(shown) + " s left";
    return "about " + std::to_string(shown / 60) + " min left";
}

void set_eta_mutant(std::string_view arm) { g_ignore_history = arm == "ignore-history"; }

}  // namespace echo::ui
