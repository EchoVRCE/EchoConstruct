// FW 3.10, export without a game folder: the "nogame" Problems producer (EXPORT.NO_GAME_DATA when the export has
// neither the game folder nor a readable copy of the game's files) and --selftest-fw-nogame. The stock index falls
// back to the extract itself (dist::StockIndex::load); this file asks the index's own layout question up front.
// tests/fw_nogame_main.cpp compiles this file with FW_NOGAME_PRODUCER_ONLY, so it tests the shipped producer.
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include <echo/distribution/stock_index.hpp>
#include <ui/finding_producers.hpp>
#include <ui/preflight.hpp>

#ifndef FW_NOGAME_PRODUCER_ONLY
#include <process.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <unordered_map>
#include <unordered_set>

#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/play.hpp>
#include <echo/foundation/primitives.hpp>
#include <ui/controller.hpp>
#include <ui/play_job.hpp>
#include <ui/session.hpp>

#include "commands.hpp"
#include "play_panel.hpp"
#include "selftest_registry.hpp"
#include "shell.hpp"
#include "validation_panel.hpp"
#endif

namespace echo::shell {
namespace nogame {

namespace fs = std::filesystem;

inline constexpr const char* kNoGameData = "EXPORT.NO_GAME_DATA";

// Must-fail nogame-stale-after-settings: the producer's inputs ignore the game folder and the corpus.
inline bool g_mutant_stale_after_settings = false;

// The export's own question: with no game folder, can the stock index read the corpus the export loads?
std::optional<Diagnostic> missing_game_data(const ui::ProducerContext& context) {
    if (!context.install_root.empty()) return std::nullopt;
    return dist::StockIndex::extract_layout_problem(context.corpus);
}

std::optional<ui::PreflightFinding> finding(const ui::ProducerContext& context, ui::PreflightIntent intent) {
    if (intent != ui::PreflightIntent::Export) return std::nullopt;
    std::optional<Diagnostic> missing = missing_game_data(context);
    if (!missing) return std::nullopt;
    ui::PreflightFinding f;
    f.severity = Severity::Blocking;
    f.code     = kNoGameData;
    f.message  = std::move(missing->message);
    f.hint     = "Set the Echo VR folder in Settings, or let the editor read the game's files (Settings > Game) and open the level from them, "
                 "then export again.";
    f.fix      = ui::PreflightFix::OpenPreferences;
    return f;
}

void produce(const ui::ProducerInput& in, std::vector<ui::PreflightFinding>& add) {
    if (std::optional<ui::PreflightFinding> f = finding(in.context, in.intent)) add.push_back(std::move(*f));
}

u64 inputs_generation(const ui::ProducerContext& context) {
    if (g_mutant_stale_after_settings) return 0;
    u64 h = 0xcbf29ce484222325ULL;
    for (const fs::path* p : {&context.install_root, &context.corpus}) {
        h = (h ^ std::hash<std::wstring>{}(p->native())) * 0x100000001b3ULL;
    }
    // A corpus deleted or moved keeps its path, so whether it still reads is an input too.
    return (h ^ static_cast<u64>(missing_game_data(context).has_value())) * 0x100000001b3ULL;
}

const ui::FindingProducerRegistration kProducer{"nogame", produce, inputs_generation};

}  // namespace nogame

#ifndef FW_NOGAME_PRODUCER_ONLY
namespace {

namespace fs = std::filesystem;

}  // namespace

#endif

}  // namespace echo::shell
