#include <ui/script_export.hpp>
#include <ui/app_jobs.hpp>
#include <ui/target_source.hpp>
#include <ui/preflight.hpp>

#include <echo/distribution/install_detect.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/scripting/event_registry.hpp>
#include <echo/scripting/node_docs.hpp>
#include <echo/scripting/proof_ledger.hpp>
#include <echo/scripting/target_sets.hpp>
#include <ui/stock_scripts.hpp>

#include <windows.h>

#include <atomic>

#include <chrono>
#include <deque>
#include <mutex>
#include <system_error>

namespace echo::ui {

namespace fs = std::filesystem;

std::optional<ScriptCatalogFiles> find_script_catalog_files() {
    wchar_t exe[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH) != 0) {
        const fs::path beside = fs::path(exe).parent_path() / "script";
        if (fs::exists(beside / "catalog") && fs::exists(beside / "script_exit_pins.tsv")) {
            const fs::path census = beside / "scripts" / "lift_census.tsv";
            return ScriptCatalogFiles{beside / "catalog", beside / "script_exit_pins.tsv", fs::exists(census) ? census : fs::path()};
        }
    }
    fs::path dir = fs::current_path();
    for (int up = 0; up < 6 && !dir.empty(); ++up, dir = dir.parent_path()) {
        if (fs::exists(dir / "data" / "script_exit_pins.tsv") && fs::exists(dir / "tools" / "script-harness" / "catalog")) {
            const fs::path census = dir / "data" / "scripts" / "lift_census.tsv";
            return ScriptCatalogFiles{dir / "tools" / "script-harness" / "catalog", dir / "data" / "script_exit_pins.tsv",
                                      fs::exists(census) ? census : fs::path()};
        }
        if (dir == dir.parent_path()) break;
    }
    return std::nullopt;
}

ScriptCatalogLoad load_script_catalog(const ScriptCatalogFiles& files) {
    ScriptCatalogLoad out;
    Result<script::NodeCatalog> loaded = script::NodeCatalog::load(files.catalog_dir, files.exit_pins);
    if (!loaded.has_value()) {
        out.why = loaded.diagnostics().front().message;
        return out;
    }
    for (const Diagnostic& d : loaded.diagnostics()) {
        if (d.severity != Severity::Blocking) out.warnings.push_back(d);
    }
    out.catalog = std::move(loaded.value());
    return out;
}

namespace {
const ScriptCatalogLoad& process_catalog() {
    static const ScriptCatalogLoad load = [] {
        const std::optional<ScriptCatalogFiles> files = find_script_catalog_files();
        if (files) return load_script_catalog(*files);
        ScriptCatalogLoad missing;
        missing.why = "The script node catalogue was not found. The editor reads script/catalog, script/scripts and "
                      "script/script_exit_pins.tsv beside EchoConstruct.exe, and the build copies them there: rebuild the "
                      "editor, or copy tools/script-harness/catalog, data/scripts and data/script_exit_pins.tsv from the "
                      "checkout into that script folder.";
        return missing;
    }();
    return load;
}
}  // namespace

const script::NodeCatalog* script_catalog(std::string* error) {
    const ScriptCatalogLoad& load = process_catalog();
    if (error != nullptr) *error = load.why;
    return load.catalog ? &*load.catalog : nullptr;
}

std::span<const Diagnostic> script_catalog_warnings() { return process_catalog().warnings; }

std::shared_ptr<const script::NodeDocs> script_node_docs() {
    static const std::shared_ptr<const script::NodeDocs> docs = []() -> std::shared_ptr<const script::NodeDocs> {
        const script::NodeCatalog* catalog = script_catalog();
        if (catalog == nullptr) return nullptr;
        return std::make_shared<const script::NodeDocs>(script::NodeDocs::load(find_stock_script_data().value_or(fs::path()), *catalog));
    }();
    return docs;
}

namespace {
std::mutex g_proof_mutex;
fs::path   g_proof_corpus;
}  // namespace

void set_proof_corpus(const fs::path& corpus) {
    std::lock_guard lock(g_proof_mutex);
    g_proof_corpus = corpus;
}

const script::ProofLedger& script_proof_ledger(std::string* status) {
    struct Generation {
        std::optional<fs::file_time_type> mtime;   // nullopt: no file
        fs::path                          corpus;
        script::ProofLedger               ledger = script::ProofLedger::none();
        std::string                       why;
    };
    static std::deque<Generation>                generations;   // never popped: callers keep references
    static std::chrono::steady_clock::time_point checked;
    static std::optional<fs::path>               file;
    static fs::path                              digest_cache;
    static script::LedgerStamp                   expected;
    std::lock_guard lock(g_proof_mutex);
    if (generations.empty()) {
        const std::optional<ScriptCatalogFiles> files = find_script_catalog_files();
        const Result<fs::path> data_root = dist::editor_data_root();
        if (files && data_root.has_value()) {
            file = script::proven_features_file(data_root.value());
            digest_cache = script::proof_corpus_digest_cache_file(data_root.value());
            expected = {std::string(script::codegen_fingerprint()), std::string(script::oracle_fingerprint()),
                        script::proof_catalog_digest(files->catalog_dir, files->exit_pins), {}};
        }
    }
    const auto now = std::chrono::steady_clock::now();
    if (generations.empty() || now - checked >= std::chrono::seconds(1)) {
        checked = now;
        std::optional<fs::file_time_type> mtime;
        std::error_code ec;
        if (file) {
            const fs::file_time_type t = fs::last_write_time(*file, ec);
            if (!ec) mtime = t;
        }
        if (generations.empty() || mtime != generations.back().mtime || g_proof_corpus != generations.back().corpus) {
            Generation& g = generations.emplace_back(Generation{mtime, g_proof_corpus});
            if (!file) {
                g.why = "no proof data: the script catalogue or the editor's data folder is missing";
            } else if (g.corpus.empty()) {
                g.why = "no proof data: no game files are open to check the census against";
            } else {
                expected.corpus_digest = script::proof_corpus_digest(g.corpus / "StreamingScriptWin10", digest_cache);
                Result<script::ProofLedger> loaded = script::ProofLedger::load(*file, expected);
                if (!loaded.has_value()) {
                    g.why = loaded.diagnostics().front().message;
                } else {
                    g.ledger = std::move(loaded.value());
                    g.why = g.ledger.stale() ? "proof data out of date (" + g.ledger.stale_reason() + "): run the census again (" +
                                                   echo::path_utf8(*file) + ")"
                            : g.ledger.empty() ? "no proof data yet: the census writes " + echo::path_utf8(*file)
                                               : "proof data loaded from " + echo::path_utf8(*file);
                }
            }
        }
    }
    if (status != nullptr) *status = generations.back().why;
    return generations.back().ledger;
}

bool script_proof_known() {
    const script::ProofLedger& ledger = script_proof_ledger();
    return !ledger.stale() && !ledger.empty();
}

std::shared_ptr<script::GraphStore> snapshot_graphs(const script::GraphStore& store) {
    auto copy = std::make_shared<script::GraphStore>();
    for (const std::string& name : store.names()) copy->set(name, store.get(name));
    return copy;
}

fs::path script_work_dir() {
    return fs::temp_directory_path() / ("echo_editor_scripts_" + std::to_string(GetCurrentProcessId()));
}

namespace {
std::atomic<echo::detail::ScriptStageMutant> g_export_mutant{echo::detail::ScriptStageMutant::None};
}

void set_script_export_mutant(echo::detail::ScriptStageMutant mutant) { g_export_mutant = mutant; }
echo::detail::ScriptStageMutant script_export_mutant() { return g_export_mutant; }

std::shared_ptr<const script::EventRegistry> snapshot_events(const script::EventRegistry& events) {
    return std::make_shared<const script::EventRegistry>(events);
}

ScriptProviderSource session_script_source(const EditorSession& session, std::shared_ptr<const script::GraphStore> graphs) {
    const bool drop_corpus = script::detail::target_set_mutant() == script::detail::TargetSetMutant::PlayProviderNoCorpus;
    return {std::move(graphs), snapshot_events(session.project_events()), drop_corpus ? std::filesystem::path() : session.corpus()};
}

ScriptProvider script_provider(ScriptProviderSource source) {
    return [source = std::move(source), work = script_work_dir()](const model::Document& doc, std::string_view map) -> Result<std::vector<CompiledScript>> {
        if (source.graphs == nullptr || source.graphs->names().empty()) return std::vector<CompiledScript>{};
        std::string why;
        const script::NodeCatalog* catalog = script_catalog(&why);
        if (catalog == nullptr) {
            return std::vector{Diagnostic{Severity::Blocking, "SCR.GRAPH.CATALOG_MISSING",
                                          "The level's scripts cannot be compiled: " + why, {}, {}}};
        }
        return build_script_programs(provider_stage_input(doc, source, catalog, map, work));
    };
}

ScriptStageInput provider_stage_input(const model::Document& doc, const ScriptProviderSource& source, const script::NodeCatalog* catalog,
                                      std::string_view map, const std::filesystem::path& work_dir) {
    ScriptStageInput in{&doc, source.graphs.get(), catalog, std::string(map), work_dir, {}, nullptr, {},
                        script_export_mutant(), source.events.get(), editor_script_proof()};
    in.game_script = is_game_script;
    if (!source.corpus.empty()) in.targets = make_target_source(doc, source.corpus);
    return in;
}

std::future<Result<CompiledScript>> start_prebuild(std::shared_ptr<const model::Document> doc, ScriptProviderSource source,
                                                   const script::NodeCatalog* catalog, std::string map, std::string graph) {
    auto stage = [doc = std::move(doc), source = std::move(source), catalog, map = std::move(map), graph = std::move(graph)] {
        return build_script_program(provider_stage_input(*doc, source, catalog, map, {}), graph);
    };
    if (perf::mutant("prebuild_on_caller")) {   // must-fail goal_flash_scan_prebuild_on_caller: the old, blocking prebuild
        std::promise<Result<CompiledScript>> staged;
        staged.set_value(stage());
        return staged.get_future();
    }
    return app_async(std::move(stage));
}

}  // namespace echo::ui
