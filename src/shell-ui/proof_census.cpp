#include <ui/proof_census.hpp>

#include <ui/hidden_job.hpp>
#include <ui/session.hpp>

#include <echo/distribution/install_detect.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/scripting/graph_commands.hpp>

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <mutex>
#include <thread>

namespace echo::ui {

namespace {

namespace fs = std::filesystem;

std::atomic<bool> g_ignore_corpus_mutant{false};
std::atomic<bool> g_corpus_size_only_mutant{false};

// The census took 1.6 of the full run's 4.1 minutes on the dev machine (6 census processes); the class spec the rest.
constexpr int kCensusShare = 40;

std::string fresh_or_why(const fs::path& ledger, const script::LedgerStamp& expected) {
    std::error_code ec;
    if (!fs::is_regular_file(ledger, ec)) return "no proof data yet";
    const Result<script::ProofLedger> loaded = script::ProofLedger::load(ledger, expected);
    if (!loaded.has_value()) return "the proof data does not read: " + loaded.diagnostics().front().message;
    if (loaded.value().stale()) return "the proof data is out of date (" + loaded.value().stale_reason() + ")";
    if (loaded.value().empty()) return "the proof data has no rows";
    return {};
}

std::size_t files_in(const fs::path& dir) {
    std::error_code ec;
    std::size_t n = 0;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) n += it->is_regular_file(ec);
    return n;
}

std::string last_line_starting(const fs::path& log, std::string_view prefix) {
    std::ifstream in(log);
    std::string found;
    for (std::string line; std::getline(in, line);) {
        if (line.starts_with(prefix)) found = line;
    }
    return found;
}

// Classes the class spec has built so far: the sum of its "class_spec_<n>: <k> class(es) built" lines.
std::size_t classes_built(const fs::path& log) {
    std::ifstream in(log);
    std::size_t n = 0;
    for (std::string line; std::getline(in, line);) {
        if (!line.starts_with("class_spec_")) continue;
        const std::size_t colon = line.find(": ");
        if (colon == std::string::npos || line.find(" class(es) built", colon) == std::string::npos) continue;
        n += std::strtoul(line.c_str() + colon + 2, nullptr, 10);
    }
    return n;
}

std::wstring wide(std::string_view s) { return {s.begin(), s.end()}; }

}  // namespace

script::LedgerStamp proof_census_stamp(const ProofCensusInputs& in, script::CorpusDigestCount* count) {
    const auto mutant = g_corpus_size_only_mutant ? script::detail::ProofMutant::CorpusSizeOnly : script::detail::ProofMutant::None;
    return {std::string(script::codegen_fingerprint()), std::string(script::oracle_fingerprint()),
            script::proof_catalog_digest(in.catalog.catalog_dir, in.catalog.exit_pins),
            script::proof_corpus_digest(in.corpus / "StreamingScriptWin10", script::proof_corpus_digest_cache_file(in.data_root), count,
                                        mutant)};
}

std::string proof_ledger_rebuild_reason(const fs::path& ledger, const script::LedgerStamp& expected) {
    script::LedgerStamp want = expected;
    if (g_ignore_corpus_mutant) {
        if (const auto own = script::ProofLedger::stamp_of_file(ledger)) want.corpus_digest = own->corpus_digest;
    }
    return fresh_or_why(ledger, want);
}

ProofCensusResult run_proof_census(const ProofCensusInputs& in, std::stop_token stop,
                                   const std::function<void(const ProofCensusProgress&)>& progress) {
    const auto started = std::chrono::steady_clock::now();
    const auto finish = [&](ProofCensusEnd end, std::string message) {
        return ProofCensusResult{end, std::move(message), std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count()};
    };
    const fs::path proof = in.data_root / "proof";
    const fs::path work = proof / "census_work";
    const fs::path cache = proof / "census_cache";
    const fs::path class_work = proof / "class_spec_work";
    const fs::path census_ledger = work / "census_ledger.tsv";
    const fs::path ledger = script::proven_features_file(in.data_root);
    fs::path partial = ledger;
    partial += ".partial";
    std::error_code ec;
    for (const fs::path& dir : {work, cache, class_work}) {
        fs::create_directories(dir, ec);
        if (ec) return finish(ProofCensusEnd::Failed, "could not create " + echo::path_utf8(dir) + ": " + ec.message());
    }
    fs::remove(census_ledger, ec);
    fs::remove(partial, ec);
    if (!fs::is_regular_file(in.census_exe, ec)) {
        return finish(ProofCensusEnd::Failed, "the census engine (" + echo::path_utf8(in.census_exe) + ") is missing; the installation is incomplete");
    }
    const script::LedgerStamp stamp = proof_census_stamp(in);
    const auto report = [&](int percent, const char* phase) {
        if (progress) progress({std::clamp(percent, 0, 99), phase});
    };

    std::vector<std::wstring> census{L"--lift-oracle",   in.corpus.wstring(), in.catalog.catalog_dir.wstring(), in.catalog.exit_pins.wstring(),
                                     work.wstring(),     L"--census-cache",   cache.wstring(),
                                     L"--ledger-out",    census_ledger.wstring()};
    if (in.only_script.empty()) {
        // A quarter of the processors stays free for whoever uses the PC meanwhile.
        const unsigned cores = (std::max)(1u, std::thread::hardware_concurrency());
        const unsigned jobs = in.jobs != 0 ? in.jobs : (std::max)(1u, cores * 3 / 4);
        census.insert(census.end(), {L"--jobs", std::to_wstring(jobs)});
    } else {
        census.insert(census.end(), {L"--only", wide(in.only_script)});
    }
    const std::size_t scripts = in.only_script.empty() ? files_in(in.corpus / "StreamingScriptWin10") : 1;
    auto last_poll = std::chrono::steady_clock::now();
    const auto census_poll = [&] {
        const auto now = std::chrono::steady_clock::now();
        if (now - last_poll < std::chrono::seconds(1)) return;
        last_poll = now;
        // Each census process claims a script before it judges it; the claims are the scripts started.
        const std::size_t claimed = files_in(work / "claims");
        report(static_cast<int>(claimed * kCensusShare / (std::max<std::size_t>)(1, scripts)), "game scripts");
    };
    report(0, "game scripts");
    const fs::path census_log = proof / "census.log";
    const HiddenJobRun census_run = run_hidden_job(in.census_exe, census, census_log, stop, {}, census_poll);
    if (!census_run.error.empty()) return finish(ProofCensusEnd::Failed, census_run.error);
    if (census_run.stopped) return finish(ProofCensusEnd::Stopped, "stopped; the next run resumes from the verdicts already filed");
    if (const std::string why = fresh_or_why(census_ledger, stamp); !why.empty()) {
        std::string fail = last_line_starting(census_log, "PROOF-LEDGER FAIL");
        if (fail.empty()) fail = last_line_starting(census_log, "FAIL");
        return finish(ProofCensusEnd::Failed, "the census of the game's scripts wrote no usable ledger (" + why + ")" +
                                                  (fail.empty() ? std::string() : ": " + fail) + "; see " + echo::path_utf8(census_log));
    }

    std::vector<std::wstring> class_spec{L"--class-spec",   in.catalog.catalog_dir.wstring(), in.catalog.exit_pins.wstring(),
                                         class_work.wstring(), (class_work / "class_spec.tsv").wstring(),
                                         L"--ledger-in",    census_ledger.wstring(),
                                         L"--ledger-out",   partial.wstring()};
    for (const std::string& c : in.only_classes) class_spec.insert(class_spec.end(), {L"--class", wide(c)});
    std::size_t classes = in.only_classes.size();
    if (classes == 0) {
        const Result<script::NodeCatalog> catalog = script::NodeCatalog::load(in.catalog.catalog_dir, in.catalog.exit_pins);
        // The classes the class spec takes up: every placeable execution node and expression.
        for (const script::NodeTypeInfo& t : catalog.has_value() ? catalog.value().entries() : std::span<const script::NodeTypeInfo>{}) {
            classes += (t.role == script::NodeRole::Bind || t.role == script::NodeRole::Expression) && t.unsupported.empty();
        }
    }
    const fs::path class_log = proof / "class_spec.log";
    const auto class_poll = [&] {
        const auto now = std::chrono::steady_clock::now();
        if (now - last_poll < std::chrono::seconds(1)) return;
        last_poll = now;
        const std::size_t built = classes_built(class_log);
        report(kCensusShare + static_cast<int>(built * (100 - kCensusShare) / (std::max<std::size_t>)(1, classes)), "node classes");
    };
    report(kCensusShare, "node classes");
    // Classes that fail their spec only stay unproven: its exit code counts them, the merged ledger is the product.
    const HiddenJobRun class_run = run_hidden_job(in.census_exe, class_spec, class_log, stop, {}, class_poll);
    if (!class_run.error.empty()) return finish(ProofCensusEnd::Failed, class_run.error);
    if (class_run.stopped) return finish(ProofCensusEnd::Stopped, "stopped; the next run resumes from the verdicts already filed");
    if (const std::string why = fresh_or_why(partial, stamp); !why.empty()) {
        const std::string fail = last_line_starting(class_log, "CLASS-SPEC FAIL");
        return finish(ProofCensusEnd::Failed, "the class-spec merge wrote no usable ledger (" + why + ")" +
                                                  (fail.empty() ? std::string() : ": " + fail) + "; see " + echo::path_utf8(class_log));
    }
    // One rename: the editor, which reloads the ledger when its time stamp moves, never reads half a file.
    fs::rename(partial, ledger, ec);
    if (ec) return finish(ProofCensusEnd::Failed, "could not put the proof data in place at " + echo::path_utf8(ledger) + ": " + ec.message());
    fs::remove_all(work, ec);
    fs::remove_all(class_work, ec);
    return finish(ProofCensusEnd::Written, "proof data written to " + echo::path_utf8(ledger));
}

ProofCensusResult ensure_proof_ledger(const ProofCensusInputs& in, std::stop_token stop,
                                      const std::function<void(const ProofCensusProgress&)>& progress) {
    const fs::path ledger = script::proven_features_file(in.data_root);
    const std::string why = proof_ledger_rebuild_reason(ledger, proof_census_stamp(in));
    if (why.empty()) return {ProofCensusEnd::Current, "proof data is current: " + echo::path_utf8(ledger), 0};
    ProofCensusResult result = run_proof_census(in, stop, progress);
    if (result.end == ProofCensusEnd::Written) result.message += " (rebuilt: " + why + ")";
    return result;
}

void set_proof_census_mutant(std::string_view mutant) {
    g_ignore_corpus_mutant = mutant == "ignore_corpus";
    g_corpus_size_only_mutant = mutant == "corpus_size_only";
}

namespace {

struct CensusJob {
    std::mutex        mutex;
    ProofCensusStatus status;
    fs::path          corpus;          // the game folder the job last ran for
    bool              rerun = false;   // restart_proof_census: run again for the same folder
    std::atomic<bool> running{false};
    std::jthread      worker;
};

CensusJob& census_job() {
    static CensusJob job;
    return job;
}

void set_status(ProofCensusStatus::State state, int percent, std::string text, std::string detail) {
    CensusJob& job = census_job();
    std::lock_guard lock(job.mutex);
    job.status = {state, percent, std::move(text), std::move(detail)};
}

void census_worker(const fs::path& corpus, std::stop_token stop) {
    using State = ProofCensusStatus::State;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    set_status(State::Checking, 0, "Checking game scripts...", "Checking that the editor's notes on the game scripts match this editor and these game files.");
    ProofCensusInputs in;
    in.census_exe = executable_dir() / "mod_load.exe";
    in.corpus = corpus;
    const std::optional<ScriptCatalogFiles> files = find_script_catalog_files();
    const Result<fs::path> data_root = dist::editor_data_root();
    if (!files || !data_root.has_value()) {
        set_status(State::Failed, 0, "Game script check failed",
                   !files ? "The script catalogue is missing; the installation is incomplete." : data_root.diagnostics().front().message);
        return;
    }
    in.catalog = *files;
    in.data_root = data_root.value();
    const ProofCensusResult result = ensure_proof_ledger(in, stop, [](const ProofCensusProgress& p) {
        set_status(State::Running, p.percent, "Checking game scripts... " + std::to_string(p.percent) + "%",
                   "Proving which script parts rebuild exactly as the game's own (" + p.phase +
                       "). Until it finishes, every script part is exported with the unchecked warning. Click to stop.");
    });
    switch (result.end) {
        case ProofCensusEnd::Current: set_status(State::Current, 100, "Game scripts checked", result.message); break;
        case ProofCensusEnd::Written:
            set_status(State::Current, 100, "Game scripts checked",
                       result.message + " in " + std::to_string(static_cast<int>(result.seconds / 60)) + " min");
            break;
        case ProofCensusEnd::Stopped: set_status(State::Stopped, 0, "Game script check stopped", result.message + ". Click to resume."); break;
        case ProofCensusEnd::Failed: set_status(State::Failed, 0, "Game script check failed", result.message + ". Click to try again."); break;
    }
}

}  // namespace

void request_proof_census(const fs::path& corpus, bool compiler_ready) {
    CensusJob& job = census_job();
    std::lock_guard lock(job.mutex);
    if (job.running) {
        if (corpus != job.corpus) job.worker.request_stop();   // the next request after it ends starts the new folder
        return;
    }
    if (corpus.empty()) return;
    if (!compiler_ready) {
        if (job.status.state == ProofCensusStatus::State::Idle) {
            job.status.text = "Game scripts unchecked";
            job.status.detail = "Checking the game's scripts needs the script compiler. Until then every script part is exported with the unchecked warning.";
        }
        return;
    }
    if (corpus == job.corpus && !job.rerun) return;
    job.corpus = corpus;
    job.rerun = false;
    if (job.worker.joinable()) job.worker.join();   // it has already returned
    job.running = true;
    job.status = {ProofCensusStatus::State::Checking, 0, "Checking game scripts...", {}};
    job.worker = std::jthread([corpus](std::stop_token stop) {
        census_worker(corpus, stop);
        census_job().running = false;
    });
}

void cancel_proof_census() {
    CensusJob& job = census_job();
    std::lock_guard lock(job.mutex);
    if (job.running) job.worker.request_stop();
}

void restart_proof_census() {
    CensusJob& job = census_job();
    std::lock_guard lock(job.mutex);
    if (!job.running) job.rerun = true;
}

void proof_census_status(ProofCensusStatus& into) {
    CensusJob& job = census_job();
    std::lock_guard lock(job.mutex);
    into = job.status;
}

void shutdown_proof_census() {
    CensusJob& job = census_job();
    std::jthread worker;
    {
        std::lock_guard lock(job.mutex);
        worker = std::move(job.worker);
    }
    worker = {};   // requests a stop and joins
}

}  // namespace echo::ui
