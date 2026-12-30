#include <ui/stock_lift_service.hpp>

#include <ui/app_jobs.hpp>
#include <ui/hidden_job.hpp>
#include <ui/script_export.hpp>
#include <ui/session.hpp>

#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/stream_sinks.hpp>
#include <echo/distribution/install_detect.hpp>
#include <echo/scripting/build.hpp>
#include <echo/scripting/lift_stop.hpp>
#include <echo/scripting/recompile_oracle.hpp>
#include <echo/scripting/script_fingerprint.hpp>

#include <windows.h>

#include <cassert>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <functional>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <stop_token>
#include <thread>
#include <utility>
#include <unordered_map>

namespace echo::ui {
namespace {

namespace fs = std::filesystem;

script::StockLift refused(u64 asset, std::string reason) {
    script::StockLift out;
    out.asset = asset;
    out.reason = std::move(reason);
    return out;
}

// `mod_load --lift-oracle` for one script: the editor's recompile of its lift, built and run against the
// stock DLL. It files the verdict under `verdicts`; the return is empty when it ran to the end, else why not.
// Its own line about the script lands in `oracle_line`. mod_load and the compiler and linker it starts run
// in one job, so a timeout or a stop request ends all of them; a stop is answered within about a second.
std::string run_lift_oracle(const fs::path& corpus, u64 asset, const ScriptCatalogFiles& files, const fs::path& verdicts,
                            const fs::path& work, std::string& oracle_line, std::stop_token stop) {
    const fs::path exe = executable_dir() / "mod_load.exe";
    if (!fs::is_regular_file(exe)) return "the recompile verifier (mod_load.exe) is not beside the editor; the installation is incomplete";
    std::error_code ec;
    fs::create_directories(work, ec);
    const foundation::HexKey key(asset);
    const fs::path log = work / foundation::HexKey(asset, foundation::kOracleTxt);
    const auto add_args = [&](foundation::CommandLine& line) {
        line.add(L"--lift-oracle");
        line.add(corpus);
        line.add(files.catalog_dir);
        line.add(files.exit_pins);
        line.add(work);
        line.add(L"--only");
        line.add(key);
        line.add(L"--verdicts");
        line.add(verdicts);
        line.add(L"--judge-raw");
    };
    // A build and one differential take about half a second; a cold compiler start can take far longer.
    constexpr auto kTimeout = std::chrono::seconds(180);
    const HiddenJobRun run = run_hidden_job(exe, add_args, log, stop, kTimeout);
    if (!run.error.empty()) return run.error;

    std::ifstream in(log);
    constexpr std::string_view kVerdict = "ORACLE ";
    for (std::string line; std::getline(in, line);) {
        // A built script's own output can precede the verdict line without a newline.
        for (std::size_t at = line.find(kVerdict); at != std::string::npos; at = line.find(kVerdict, at + 1)) {
            const std::size_t id = at + kVerdict.size(), end = line.find(' ', id);
            if (end != std::string::npos && key.spells(std::string_view(line).substr(id, end - id))) {
                oracle_line = line.substr(end + 1);
                break;
            }
        }
    }
    if (run.stopped) return std::string(kVerifyStopped);
    if (!run.finished) return "the verification did not finish within " + std::to_string(kTimeout.count()) + " s";
    return {};
}

// The committed census's `differs` rows (asset -> its first difference), read once per version of the file.
// Without a census the per-script oracle verdict alone decides.
std::optional<std::string> census_differs(const fs::path& census, u64 asset) {
    if (census.empty()) return std::nullopt;
    std::error_code ec;
    const fs::file_time_type stamp = fs::last_write_time(census, ec);
    if (ec) return std::nullopt;
    struct Loaded {
        fs::file_time_type                   stamp;
        std::unordered_map<u64, std::string> differs;
    };
    static std::mutex                 mutex;
    static std::map<fs::path, Loaded> loaded;
    const std::lock_guard lock(mutex);
    auto it = loaded.find(census);
    if (it == loaded.end() || it->second.stamp != stamp) {
        Loaded fresh{stamp, {}};
        std::ifstream in(census, std::ios::binary);
        std::optional<std::size_t> verdict_at, reason_at;
        for (std::string line; std::getline(in, line);) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty() || line[0] == '#') continue;
            std::vector<std::string> cells;
            for (std::size_t at = 0; at <= line.size();) {
                const std::size_t tab = (std::min)(line.find('\t', at), line.size());
                cells.push_back(line.substr(at, tab - at));
                at = tab + 1;
            }
            if (!verdict_at) {
                for (std::size_t i = 0; i < cells.size(); ++i) {
                    if (cells[i] == "verdict") verdict_at = i;
                    if (cells[i] == "reason") reason_at = i;
                }
                if (!verdict_at) break;
                continue;
            }
            if (*verdict_at < cells.size() && cells[*verdict_at] == "differs") {
                fresh.differs[std::strtoull(cells[0].c_str(), nullptr, 16)] =
                    reason_at && *reason_at < cells.size() ? cells[*reason_at] : std::string();
            }
        }
        it = loaded.insert_or_assign(census, std::move(fresh)).first;
    }
    const auto found = it->second.differs.find(asset);
    if (found == it->second.differs.end()) return std::nullopt;
    return found->second;
}

// The verdicts shipped beside the census, read once per process. Without them each script is checked on this PC.
const script::LiftVerdicts& shipped_verdicts(const fs::path& file) {
    static std::mutex                               mutex;
    static std::map<fs::path, script::LiftVerdicts> loaded;
    const std::lock_guard lock(mutex);
    const auto [at, first_use] = loaded.try_emplace(file);
    if (first_use) {
        std::string problem;
        at->second = script::LiftVerdicts::load(file, &problem);
        if (!problem.empty()) std::fprintf(stderr, "data/scripts/lift_verdicts.tsv: %s\n", problem.c_str());
    }
    return at->second;
}

}  // namespace

script::StockLift lift_for_editing(std::vector<u8> container, u64 asset, const script::NodeCatalog& catalog) {
    script::StockLift lift = script::lift_stock_script(std::move(container), asset, catalog, true);
    if (!lift.graph.empty()) lift.reason.clear();   // kept only when its sole gap is Raw parts
    return lift;
}

script::StockLift verify_stock_lift(script::StockLift lift, std::string_view stock_sha256, const fs::path& corpus,
                                    const script::NodeCatalog& catalog, const fs::path& data_root, const ScriptCatalogFiles& files,
                                    const std::function<void()>& on_oracle_start, std::stop_token stop, std::string_view stock_dll_sha256, bool shipped_only) {
    if (!lift.complete()) return lift;
    const auto refuse = [&](std::string reason) {
        lift.reason = std::move(reason);
        lift.look = std::exchange(lift.graph, {});
        return lift;
    };
    // The comparison's detail is raw bytes, so it goes to the log.
    const auto differs = [&](const std::string& detail) {
        if (!detail.empty()) std::fprintf(stderr, "stock script %016llx: %s\n", static_cast<unsigned long long>(lift.asset), detail.c_str());
        return refuse("rebuilt, it does not work the same as the game's script");
    };
    if (const std::optional<std::string> detail = census_differs(files.census, lift.asset)) return differs(*detail);
    if (stock_sha256.empty()) return refuse("its recompile cannot be verified: the game's script file could not be hashed");
    const Result<script::AuthoredGraph> graph = script::parse_graph(lift.graph);
    if (!graph.has_value()) return refuse("its lifted graph does not read back: " + graph.diagnostics().front().message);
    const Result<script::GeneratedModule> source = script::recompile_source(graph.value(), catalog, lift.asset);
    if (!source.has_value()) return refuse("its graph does not generate C++: " + source.diagnostics().front().message);

    if (!stock_dll_sha256.empty() && !files.census.empty()) {
        const std::optional<script::LiftOutcome> shipped =
            shipped_verdicts(files.census.parent_path() / "lift_verdicts.tsv")
                .find(lift.asset, stock_dll_sha256, script::generated_cpp_sha256(source.value().cpp));
        if (shipped == script::LiftOutcome::Equivalent) return lift;
        if (shipped == script::LiftOutcome::Differs) return differs({});
        if (shipped == script::LiftOutcome::Refused) return refuse("a rebuilt copy of it could not be shown to work the same as the game's script");
    }
    if (shipped_only) return refuse(std::string(kNoShippedVerdict));

    const Result<script::MsvcToolset> toolset = script::find_script_toolset();
    if (!toolset.has_value()) return refuse(std::string(kNeedsCompiler));
    const std::optional<std::string> harness = script::oracle_harness_version(executable_dir() / "mod_load.exe");
    if (!harness) return refuse("the recompile verifier (mod_load.exe) is not beside the editor; the installation is incomplete");
    const fs::path verdicts = data_root / "recompile_verdicts";
    const fs::path verdict_file = script::recompile_verdict_file(
        verdicts, script::recompile_key(lift.asset, source.value().cpp, stock_sha256, toolset.value().version, *harness));
    std::optional<script::RecompileVerdict> verdict = script::read_recompile_verdict(verdict_file);
    std::string oracle_line;
    if (!verdict || verdict->asset != lift.asset) {
        // A check without a verdict files none, and can take minutes: this session doesn't try the same script again.
        static std::mutex                      unchecked_mutex;
        static std::map<fs::path, std::string> unchecked;
        std::string                            failed;
        {
            const std::lock_guard lock(unchecked_mutex);
            if (const auto before = unchecked.find(verdict_file); before != unchecked.end()) failed = before->second;
        }
        if (failed.empty()) {
            if (on_oracle_start) on_oracle_start();
            failed = run_lift_oracle(corpus, lift.asset, files, verdicts, data_root / "recompile_work", oracle_line, stop);
            if (!failed.empty() && failed != kVerifyStopped) {
                const std::lock_guard lock(unchecked_mutex);
                unchecked.emplace(verdict_file, failed);
            }
        }
        if (!failed.empty()) return refuse("its recompile could not be verified: " + failed);
        verdict = script::read_recompile_verdict(verdict_file);
    }
    if (verdict && verdict->asset == lift.asset && verdict->identical) return lift;
    if (verdict && verdict->asset == lift.asset) return differs(verdict->detail);
    if (oracle_line.empty()) return refuse("its recompile could not be verified");
    return refuse("its recompile could not be verified: the verifier reported \"" + oracle_line
                  + "\" but no verdict is filed under this editor's key");
}

namespace {

// The editor's decision: verify_stock_lift with its own data folder and catalogue files.
script::StockLift verify_recompile(script::StockLift lift, std::string_view stock_sha256, std::string_view stock_dll_sha256, const fs::path& corpus,
                                   const script::NodeCatalog& catalog, const std::function<void()>& on_oracle_start, std::stop_token stop, bool shipped_only) {
    if (!lift.complete()) return lift;
    const Result<fs::path> data_root = dist::editor_data_root();
    const std::optional<ScriptCatalogFiles> files = find_script_catalog_files();
    if (!data_root.has_value() || !files) {
        lift.reason = !files ? "its recompile cannot be verified: the script node catalogue files were not found"
                             : "its recompile cannot be verified: the editor's data folder is unavailable";
        lift.look = std::exchange(lift.graph, {});
        return lift;
    }
    return verify_stock_lift(std::move(lift), stock_sha256, corpus, catalog, data_root.value(), *files, on_oracle_start, stop,
                             stock_dll_sha256, shipped_only);
}

script::StockLift lift_through_cache(const fs::path& corpus, u64 asset, const std::function<void()>& on_oracle_start,
                                     std::stop_token stop, bool shipped_only = false) {
    if (corpus.empty()) return refused(asset, "the game install was not found, so its scripts cannot be read");
    // The corpus names a container by its resource name where the editor knows one, else by its hash.
    const fs::path folder = corpus / "StreamingScriptWin10";
    const fs::path named = folder / dist::corpus_file_name(asset);
    std::ifstream in(fs::exists(named) ? named : folder / foundation::HexKey(asset, foundation::kStemBin), std::ios::binary);
    if (!in) return refused(asset, "the game files hold no StreamingScriptWin10 container for this script");
    std::vector<u8> container{std::istreambuf_iterator<char>(in), {}};

    const auto version = script::stock_lift_version();
    const Result<fs::path> data_root = dist::editor_data_root();
    const std::string sha = script::container_sha256(container), dll_sha = script::stock_dll_sha256(container);
    std::optional<fs::path> cache_file;
    if (data_root.has_value() && !sha.empty()) cache_file = script::stock_lift_cache_file(data_root.value() / "stock_lifts", sha, asset);
    std::string catalog_error;
    const script::NodeCatalog* catalog = script_catalog(&catalog_error);
    if (catalog == nullptr) return refused(asset, catalog_error);
    if (cache_file) {
        if (std::optional<script::StockLift> hit = script::read_stock_lift_cache(*cache_file, version); hit && hit->asset == asset) {
            return verify_recompile(std::move(*hit), sha, dll_sha, corpus, *catalog, on_oracle_start, stop, shipped_only);
        }
    }
    script::StockLift lift;
    try {
        lift = lift_for_editing(std::move(container), asset, *catalog);
    } catch (const script::LiftStopped&) {
        return refused(asset, std::string(kVerifyStopped));   // the script was not judged, so nothing is cached
    }
    // A failed cache write costs a relift next session, nothing else.
    if (cache_file) script::write_stock_lift_cache(*cache_file, version, lift);
    return verify_recompile(std::move(lift), sha, dll_sha, corpus, *catalog, on_oracle_start, stop, shipped_only);
}

class LiftWorker {
public:
    void set_corpus(fs::path corpus) {
        std::lock_guard lock(mutex_);
        if (corpus == corpus_) return;
        corpus_ = std::move(corpus);
        ++generation_;
        queue_.clear();
        queued_.clear();
        done_.clear();
        ++finished_;
    }

    bool settled_or_queued(u64 asset) {
        std::lock_guard lock(mutex_);
        return done_.contains(asset) || queued_.contains(asset);
    }

    void request(u64 asset, foundation::IdNamerSources names) {
        std::lock_guard lock(mutex_);
        if (done_.contains(asset) || queued_.contains(asset)) return;
        if (names.document == nullptr && names.game == nullptr) {
            // The worker would name every part of this lift "unnamed" (FWR-140).
            assert(false && "a stock lift was requested with no namer sources (FWR-140)");
            done_[asset] = std::make_shared<const script::StockLift>(refused(asset, std::string(kLiftUnnamed)));
            ++finished_;
            return;
        }
        queued_.insert(asset);
        queue_.push_back({asset, std::move(names)});
        if (!thread_.joinable()) start();
        wake_.notify_one();
    }

    StockLifts results() {
        std::lock_guard lock(mutex_);
        return done_;
    }

    u64 finished() {
        std::lock_guard lock(mutex_);
        return finished_;
    }

    std::size_t queued() {
        std::lock_guard lock(mutex_);
        return queued_.size();
    }

    bool verifying(u64 asset) {
        std::lock_guard lock(mutex_);
        return verifying_ == asset;
    }

    void shutdown() {
        std::jthread stopping;
        {
            std::lock_guard lock(mutex_);
            stopping = std::move(thread_);
            queue_.clear();
            queued_.clear();
        }
        stopping.request_stop();
        if (stopping.joinable()) stopping.join();
    }

private:
    void start() {
        thread_ = std::jthread([this](std::stop_token stop) {
            // Lifting and verifying are background work: the UI thread keeps its frame rate while they run.
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            const script::ScopedLiftStop stoppable(app_closing);
            std::unique_lock lock(mutex_);
            while (!stop.stop_requested()) {
                if (!wake_.wait(lock, stop, [this] { return !queue_.empty(); })) return;
                const auto [asset, names] = std::move(queue_.front());
                queue_.pop_front();
                const fs::path corpus = corpus_;
                const u64 generation = generation_;
                lock.unlock();
                const foundation::ScopedIdNamer scope(names);
                auto lift = std::make_shared<const script::StockLift>(lift_through_cache(
                    corpus, asset,
                    [&] {
                        std::lock_guard verify_lock(mutex_);
                        verifying_ = asset;
                    },
                    stop));
                lock.lock();
                verifying_.reset();
                if (generation != generation_) continue;
                queued_.erase(asset);
                done_[asset] = std::move(lift);
                ++finished_;
            }
        });
    }

    // Each request carries its caller's namer: the worker names what one request reads with that request's
    // snapshot, never another's (plan 2.1).
    struct Request {
        u64                        asset{};
        foundation::IdNamerSources names;
    };

    std::mutex                  mutex_;
    std::condition_variable_any wake_;
    fs::path                    corpus_;
    u64                         generation_{};
    std::deque<Request>         queue_;
    std::set<u64>               queued_;
    StockLifts                  done_;
    u64                         finished_{};
    std::optional<u64>          verifying_;   // the script whose recompile the oracle is running
    std::jthread                thread_;   // last member: joins before the state it reads is destroyed
};

LiftWorker& worker() {
    static LiftWorker w;
    return w;
}

}  // namespace

void set_stock_lift_corpus(fs::path corpus) { worker().set_corpus(std::move(corpus)); }
void request_stock_lift(u64 asset) {
    // Panels ask every frame while a lift is pending; only a request that will be queued takes the namer sources.
    if (worker().settled_or_queued(asset)) return;
    worker().request(asset, foundation::ScopedIdNamer::current());
}
StockLifts stock_lift_results() { return worker().results(); }
u64 stock_lift_generation() { return worker().finished(); }

script::StockLift lift_stock_script_now(const fs::path& corpus, u64 asset, std::stop_token stop, const std::function<void()>& on_oracle_start) {
    return lift_through_cache(corpus, asset, on_oracle_start, stop);
}
script::StockLift lift_stock_script_shipped(const fs::path& corpus, u64 asset) { return lift_through_cache(corpus, asset, {}, {}, true); }
bool stock_lift_verifying(u64 asset) { return worker().verifying(asset); }
void shutdown_stock_lifts() { worker().shutdown(); }
bool stock_lift_needs_compiler(const script::StockLift& lift) { return lift.reason == kNeedsCompiler; }

}  // namespace echo::ui
