#pragma once
// The proof ledger on the user's machine (S3): the census of the installed game's own scripts and then the
// class-spec merge, run by the shipped census engine (mod_load.exe, the same exe and flags the dev census
// uses) into <app data>\proof\proven_features.tsv. The game folder is only read. A background job keeps
// that ledger current: it rebuilds whenever the ledger's stamp no longer matches this editor and game.
#include <echo/scripting/proof_ledger.hpp>
#include <ui/script_export.hpp>

#include <filesystem>
#include <functional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace echo::ui {

struct ProofCensusInputs {
    std::filesystem::path    census_exe;   // mod_load.exe
    std::filesystem::path    corpus;       // the game data folder that holds StreamingScriptWin10
    ScriptCatalogFiles       catalog;
    std::filesystem::path    data_root;    // everything is written under <data_root>/proof
    unsigned                 jobs = 0;     // census processes; 0: three quarters of the processors, at least one
    std::string              only_script;  // tests: the census of this one script (16 hex digits)
    std::vector<std::string> only_classes; // tests: the class spec of these classes only
};

struct ProofCensusProgress {
    int         percent = 0;
    std::string phase;   // "game scripts" or "node classes"
};

enum class ProofCensusEnd { Current, Written, Stopped, Failed };

struct ProofCensusResult {
    ProofCensusEnd end = ProofCensusEnd::Failed;
    std::string    message;
    double         seconds = 0;
};

// What a ledger must carry to be fresh for this editor and these game files. `count`: the corpus digest's file counts.
script::LedgerStamp proof_census_stamp(const ProofCensusInputs&, script::CorpusDigestCount* count = nullptr);

// Empty when `ledger` loads fresh for `expected`; else why it has to be built again.
std::string proof_ledger_rebuild_reason(const std::filesystem::path& ledger, const script::LedgerStamp& expected);

// The census then the class-spec merge, written over proven_features_file(data_root) only when both finished
// and the result loads back fresh. A stop ends it within about a second and leaves the old ledger; the
// census cache under <data_root>/proof keeps every verdict already filed, so the next run resumes from there.
ProofCensusResult run_proof_census(const ProofCensusInputs&, std::stop_token,
                                   const std::function<void(const ProofCensusProgress&)>& progress = {});

// run_proof_census only when proof_ledger_rebuild_reason says the ledger needs it; otherwise Current.
ProofCensusResult ensure_proof_ledger(const ProofCensusInputs&, std::stop_token,
                                      const std::function<void(const ProofCensusProgress&)>& progress = {});

// The editor's background job.
struct ProofCensusStatus {
    enum class State { Idle, Checking, Running, Current, Stopped, Failed } state = State::Idle;
    int         percent = 0;
    std::string text;   // one line for the status bar
    std::string detail; // the tooltip
};

// Starts the job for `corpus` when it has not looked at this corpus yet and the script compiler is ready.
// Cheap: call it every frame.
void request_proof_census(const std::filesystem::path& corpus, bool compiler_ready);
void cancel_proof_census();
void restart_proof_census();   // a stopped or failed job runs again on the next request
// Copies into `into`: assigning over the caller's last copy reuses its buffers, so a per-frame caller allocates nothing.
void proof_census_status(ProofCensusStatus& into);
void shutdown_proof_census();

// tests: "ignore_corpus" makes the freshness check compare the corpus digest against the ledger's own;
// "corpus_size_only" stamps the corpus by file names and sizes only.
void set_proof_census_mutant(std::string_view);

}  // namespace echo::ui
