#include <ui/quest_value_reach.hpp>

#include <ui/app_jobs.hpp>
#include <ui/stock_lift_service.hpp>

#include <echo/foundation/data_overlay.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/platform/platform.hpp>
#include <echo/quest/quest_source.hpp>
#include <echo/quest/script_values_arm64.hpp>
#include <echo/quest/steps_script.hpp>
#include <echo/scripting/data_edges.hpp>
#include <echo/scripting/script_const_export.hpp>
#include <echo/scripting/script_module.hpp>
#include <echo/scripting/script_points.hpp>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <future>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace echo::ui {
namespace {

namespace fs = std::filesystem;

struct ScriptOnQuest {
    bool                                             pc{}, quest{};
    std::vector<std::pair<std::string, std::string>> places;   // node and input of each point the Quest module can hold a new value for
};

using Source = std::shared_ptr<const quest::QuestSource>;

struct Known {
    std::mutex                                                          mutex;
    fs::path                                                            data;
    std::shared_future<Source>                                          source;
    std::map<std::pair<fs::path, u64>, std::shared_future<ScriptOnQuest>> scripts;
};
Known& known() {
    static Known k;
    return k;
}

Source open_quest(const fs::path& data) {
    fs::path        android = data;
    std::error_code ec;
    for (const fs::path& candidate : {data, data / "android", data / "rad15" / "android"})
        if (fs::is_directory(candidate / "manifests", ec)) android = candidate;
    Result<quest::QuestSource> source = quest::QuestSource::open(android);
    return source.has_value() ? std::make_shared<const quest::QuestSource>(std::move(source.value())) : nullptr;
}

ScriptOnQuest look_up(const fs::path& corpus, u64 asset, const Source& source) {
    constexpr u64 kPcScript = 0x06EACE9F64204FD0ull;   // StreamingScriptWin10
    ScriptOnQuest out;
    std::ifstream in(data_file(corpus, "StreamingScriptWin10", {}, asset), std::ios::binary);
    const std::vector<u8> pc{std::istreambuf_iterator<char>(in), {}};
    out.pc = !pc.empty();
    const quest::AndroidKey key{*platform::retype(kPcScript, platform::Platform::Android), asset};
    out.quest = source->has(key);
    if (!out.pc || !out.quest) return out;
    const Result<std::vector<u8>>      stock = source->read(key);
    const Result<script::ScriptModule> module = script::ScriptModule::open(pc, "script");
    if (!stock.has_value() || !module.has_value()) return out;
    const script::LiftFacts facts = script::lift_constants(module.value());
    for (const script::ScriptPoint& p : script::script_points(facts, module.value().dll())) {
        if (!p.why_not.empty()) continue;
        // Any other number answers for all of them: the Quest module takes every value the same way.
        std::vector<model::ScriptConstEdit> edits;
        for (std::size_t lane = 0; lane < 3; ++lane) edits.push_back({asset, p.node, p.port + "." + "xyz"[lane], u64{p.bits[lane]} ^ 1, {}});
        if (quest::edited_quest_module(pc, stock.value(), edits, "script").has_value()) out.places.emplace_back(p.node, p.port);
    }
    return out;
}

// Nothing while it is being read, or without Quest game data.
std::optional<ScriptOnQuest> script_on_quest(const fs::path& corpus, u64 asset) {
    using namespace std::chrono_literals;
    Known&                k = known();
    const std::lock_guard lock(k.mutex);
    if (corpus.empty() || k.data.empty()) return std::nullopt;
    if (!k.source.valid()) k.source = app_async(open_quest, k.data).share();
    if (k.source.wait_for(0s) != std::future_status::ready || k.source.get() == nullptr) return std::nullopt;
    auto& script = k.scripts[{corpus, asset}];
    if (!script.valid()) script = app_async(look_up, corpus, asset, k.source.get()).share();
    if (script.wait_for(0s) != std::future_status::ready) return std::nullopt;
    return script.get();
}

}  // namespace

void set_quest_value_data(const fs::path& quest_data) {
    Known&                     k = known();
    std::shared_future<Source> dropped;   // waits for a read in progress, so not under the lock
    std::optional<decltype(k.scripts)> dropped_scripts;   // an empty map allocates, and this is asked every frame
    const std::lock_guard      lock(k.mutex);
    if (k.data == quest_data) return;
    k.data = quest_data;
    dropped = std::exchange(k.source, {});
    dropped_scripts = std::exchange(k.scripts, {});
}

QuestValueReach quest_value_reach(const fs::path& corpus, u64 asset, std::string_view node, std::string_view port) {
    const std::optional<ScriptOnQuest> script = script_on_quest(corpus, asset);
    if (!script || !script->pc) return {};
    if (!quest::app_runs_map_scripts()) return {QuestReach::PcOnly, "Quest maps are exported without scripts now."};
    const std::string_view input = port.substr(0, port.rfind('.'));
    if (std::ranges::any_of(script->places, [&](const auto& p) { return p.first == node && p.second == input; })) return {QuestReach::Reaches, {}};

    const StockLifts lifts = stock_lift_results();
    const auto       lift = lifts.find(asset);
    if (lift == lifts.end()) {
        request_stock_lift(asset);
        return {};
    }
    if (lift->second->complete())
        return {QuestReach::Rebuilt, "The Quest export rebuilds this script for a new value. The export report says so if that doesn't work."};
    return {QuestReach::PcOnly, script->quest ? "A new value stays on PC: the editor can't change it in the Quest game's script yet."
                                              : "A new value stays on PC: the Quest game doesn't have this script."};
}

QuestValueReach quest_object_value_reach(const fs::path& corpus, u64 asset) {
    const std::optional<ScriptOnQuest> script = script_on_quest(corpus, asset);
    if (!script) return {};
    if (!script->pc && quest::app_runs_map_scripts()) return {QuestReach::Rebuilt, "The Quest export builds your script for the headset. The export report says so if that doesn't work."};
    if (!script->pc) return {QuestReach::PcOnly, "Quest maps are exported without scripts now."};
    if (script->quest) return {QuestReach::Reaches, {}};
    return {QuestReach::PcOnly, "The Quest game doesn't have this script, so its values do nothing there."};
}

}  // namespace echo::ui
