// --bench: times the controller's edit path on a real level and prints one line per measurement,
//   BENCH <id> median=<ms> p95=<ms> counters=<k=v,...>
// Ids follow FASTTRACK_PLAN §2. The viewport's share of B2/B3 is measured by the renderer's own
// edit_latency test; these lines cover the document, journal, hierarchy and delta fan-out.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>

#include <ui/controller.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <ostream>
#include <string>
#include <vector>

namespace echo::ui {

namespace {

using Clock = std::chrono::steady_clock;

double ms_since(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

double percentile(std::vector<double> samples, double p) {
    if (samples.empty()) return 0.0;
    std::sort(samples.begin(), samples.end());
    const auto rank = static_cast<std::size_t>(p * static_cast<double>(samples.size() - 1) + 0.5);
    return samples[std::min(rank, samples.size() - 1)];
}

double rss_mb() {
    PROCESS_MEMORY_COUNTERS counters{};
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters))) return 0.0;
    return static_cast<double>(counters.WorkingSetSize) / (1024.0 * 1024.0);
}

void print(std::ostream& out, const char* id, const std::vector<double>& samples,
           const std::string& counters) {
    out << "BENCH " << id << " median=" << percentile(samples, 0.5) << " p95=" << percentile(samples, 0.95)
        << " counters=n=" << samples.size() << (counters.empty() ? "" : ",") << counters << "\n";
}

std::string path_counters(const EditorController& c, std::size_t listener_deltas) {
    const EditorController::Counters& k = c.counters();
    return "delta_batches=" + std::to_string(k.delta_batches) + ",deltas=" + std::to_string(k.deltas) +
           ",listener_deltas=" + std::to_string(listener_deltas) + ",resets=" + std::to_string(k.resets) +
           ",hierarchy_rebuilds=" + std::to_string(k.hierarchy_rebuilds);
}

Transform nudged(Transform t, std::size_t step) {
    t.pos.x += 0.25f * static_cast<f32>((step % 8) + 1);
    return t;
}

// Moves `ids` as one drag of `frames` preview steps, then commits. Returns (per-frame ms, commit ms).
std::pair<std::vector<double>, double> drag(EditorController& c, std::span<const ActorId> ids,
                                            std::size_t frames, std::size_t step) {
    std::vector<Transform> start;
    for (ActorId id : ids) start.push_back(c.session().commands().editor().actor(id)->transform);
    c.begin_transform_preview(ids);
    std::vector<double> frame_ms;
    for (std::size_t f = 0; f < frames; ++f) {
        const Clock::time_point t0 = Clock::now();
        for (std::size_t i = 0; i < ids.size(); ++i) c.preview_transform(ids[i], nudged(start[i], step + f));
        frame_ms.push_back(ms_since(t0));
    }
    const Clock::time_point t0 = Clock::now();
    c.commit_transform();
    return {std::move(frame_ms), ms_since(t0)};
}

std::vector<ActorId> first_actors(const EditorController& c, std::size_t n) {
    std::vector<ActorId> ids;
    for (const model::Actor& a : c.document().actors) {
        if (ids.size() == n) break;
        ids.push_back(a.id);
    }
    return ids;
}

bool wants(const std::string& script, const char* name) {
    return script == "all" || script == name;
}

}  // namespace

int run_bench(const HeadlessOptions& options, std::ostream& out) {
    const std::string& script = options.bench_script;
    static constexpr const char* kScripts[] = {"all", "open", "edit", "drag", "memory"};
    if (std::find(std::begin(kScripts), std::end(kScripts), script) == std::end(kScripts)) {
        out << "BENCH refused: unknown script '" << script << "' (all, open, edit, drag, memory)\n";
        return 2;
    }

    EditorController c;
    load_headless_sources(c.session(), options);
    std::size_t listener_deltas = 0;
    c.subscribe([&](std::span<const SceneDelta> d) { listener_deltas += d.size(); });

    std::vector<double> open_ms;
    const std::size_t opens = wants(script, "open") ? 3 : 1;
    for (std::size_t i = 0; i < opens; ++i) {
        const Clock::time_point t0 = Clock::now();
        const Status opened = c.open_stock_level(options.corpus, options.level);
        open_ms.push_back(ms_since(t0));
        if (!c.session().is_open()) {
            for (const Diagnostic& d : opened.diagnostics()) out << d.code << ": " << d.message << "\n";
            out << "BENCH refused: " << options.level << " did not open\n";
            return 1;
        }
    }
    out << "BENCH level=" << options.level << " actors=" << c.document().actors.size() << "\n";
    if (wants(script, "open")) print(out, "B5.open_document", open_ms, "");

    const std::size_t n = std::max<std::size_t>(options.iterations, 1);
    const std::vector<ActorId> one = first_actors(c, 1);
    const std::vector<ActorId> group = first_actors(c, 500);

    if (wants(script, "drag")) {
        std::vector<double> frames1;
        std::vector<double> commits1;
        for (std::size_t i = 0; i < n; ++i) {
            auto [frames, commit] = drag(c, one, 10, i);
            frames1.insert(frames1.end(), frames.begin(), frames.end());
            commits1.push_back(commit);
        }
        print(out, "B2.drag_frame_1", frames1, path_counters(c, listener_deltas));
        print(out, "B2.drag_commit_1", commits1, path_counters(c, listener_deltas));

        std::vector<double> frames500;
        std::vector<double> commits500;
        for (std::size_t i = 0; i < std::min<std::size_t>(n, 20); ++i) {
            auto [frames, commit] = drag(c, group, 10, i);
            frames500.insert(frames500.end(), frames.begin(), frames.end());
            commits500.push_back(commit);
        }
        print(out, "B2.drag_frame_500", frames500, "group=" + std::to_string(group.size()));
        print(out, "B2.drag_commit_500", commits500, path_counters(c, listener_deltas));
    }

    if (wants(script, "edit")) {
        std::vector<double> undo_ms;
        std::vector<double> redo_ms;
        for (std::size_t i = 0; i < n; ++i) {
            drag(c, one, 1, i);
            Clock::time_point t0 = Clock::now();
            c.undo();
            undo_ms.push_back(ms_since(t0));
            t0 = Clock::now();
            c.redo();
            redo_ms.push_back(ms_since(t0));
        }
        print(out, "B3.undo", undo_ms, path_counters(c, listener_deltas));
        print(out, "B3.redo", redo_ms, path_counters(c, listener_deltas));
    }

    if (wants(script, "memory")) {
        const double before = rss_mb();
        std::vector<double> edit_ms;
        for (std::size_t i = 0; i < 1000; ++i) {
            edit_ms.push_back(drag(c, one, 1, i).second);
        }
        const double after = rss_mb();
        print(out, "B6.edit_1000", edit_ms,
              "rss_mb=" + std::to_string(after) + ",growth_mb=" + std::to_string(after - before) +
                  ",undo_bytes=" + std::to_string(c.session().commands().undo_bytes()));
    }
    return 0;
}

void load_headless_sources(EditorSession& session, const HeadlessOptions& options) {
    session.set_corpus(options.corpus);
    if (!options.symbol_pool.empty()) session.load_names(options.symbol_pool);
    if (!options.level_names.empty()) session.add_level_roster(options.level_names);
    if (!options.recovered_names.empty()) session.add_recovered_names(options.recovered_names);
    if (options.roster.empty()) return;
    Result<std::vector<persist::RosterEntry>> roster = persist::read_level_roster(options.roster);
    if (roster.has_value() && !roster.value().empty()) persist::install_level_roster(roster.value());
}

std::optional<HeadlessCommand> parse_headless(std::span<const std::string> args) {
    HeadlessCommand command;
    bool            found = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& flag = args[i];
        const bool has_value = i + 1 < args.size();
        if (flag == "--selftest") {
            command.mode = HeadlessMode::Selftest;
            found = true;
        } else if (flag == "--bench" && has_value) {
            command.mode = HeadlessMode::Bench;
            command.options.bench_script = args[++i];
            found = true;
        } else if (flag == "--corpus" && has_value) {
            command.options.corpus = args[++i];
        } else if (flag == "--names" && has_value) {
            command.options.symbol_pool = args[++i];
        } else if (flag == "--roster" && has_value) {
            command.options.roster = args[++i];
        } else if (flag == "--levels" && has_value) {
            command.options.level_names = args[++i];
        } else if (flag == "--level" && has_value) {
            command.options.level = args[++i];
        } else if (flag == "--iterations" && has_value) {
            command.options.iterations = static_cast<std::size_t>(std::strtoull(args[++i].c_str(), nullptr, 10));
        }
    }
    if (!found) return std::nullopt;

    std::error_code ec;
    HeadlessOptions& o = command.options;
    if (o.corpus.empty()) {
        char*       value = nullptr;
        std::size_t length = 0;
        if (_dupenv_s(&value, &length, "ECHO_CORPUS") == 0 && value != nullptr) o.corpus = value;
        std::free(value);
    }
    if (o.symbol_pool.empty() && std::filesystem::exists("recon/name_recovery/symbol_pool.txt", ec)) {
        o.symbol_pool = "recon/name_recovery/symbol_pool.txt";
    }
    if (o.level_names.empty() && std::filesystem::exists("recon/name_recovery/level_names.json", ec)) {
        o.level_names = "recon/name_recovery/level_names.json";
    }
    if (o.roster.empty() && std::filesystem::exists("registry/level_roster.tsv", ec)) {
        o.roster = "registry/level_roster.tsv";
    }
    return command;
}

int run_headless(const HeadlessCommand& command, std::ostream& out) {
    if (command.options.corpus.empty()) {
        out << "HEADLESS refused: no corpus. Pass --corpus <dir> or set ECHO_CORPUS.\n";
        return 2;
    }
    return command.mode == HeadlessMode::Selftest ? run_selftest(command.options, out)
                                                  : run_bench(command.options, out);
}

}  // namespace echo::ui
