#pragma once
// The Quest "Before export" list (QUEST-PARITY §3.5): what a Quest export of the open map will carry, convert, drop
// or stop on, predicted from the cost meter's walk without exporting. The lines never feed a gate; the export's own
// hard stops are the enforcement.

#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/quest/budget.hpp>
#include <echo/quest/emit.hpp>

namespace echo::quest {

struct QuestExportContext;   // export_context.hpp

struct TypeUse {
    u64              win10_type{};
    u32              count{};
    std::vector<u64> nodeids;   // first 8
};
struct PreflightSound {
    std::string name;
    u32         ids[6]{};   // sound, media, event, action, attenuation, bank
    u64         pcm_bytes{};
};
// A step of a script: its node class and the name a person knows it by.
struct NeededStep {
    u64         typehash{};
    std::string label;
};
struct PcOnlyLine {
    std::string             message;   // {step}: the step the Quest game doesn't have
    std::vector<u64>        nodeids;
    std::vector<NeededStep> steps;     // given: said only when the Quest game lacks one of them
};
struct QuestPreflightInput {
    bool                      quest_target{}, quest_data{};
    const QuestExportContext* ctx{};          // null while loading
    std::span<const u32>      quest_ids;      // quest_wwise_ids_ready(); empty while unknown
    persist::QuestRuntime     runtime = persist::QuestRuntime::Stock;
    std::span<const TypeUse>        types;
    std::span<const PreflightSound> sounds;
    std::span<const u64> script_assets;   // the scripts the map's objects run
    std::span<const PcOnlyLine> pc_only;   // the user's own scripts and script changes
    QuestLoadEstimate load;
};
struct QuestPreflightLine {
    Severity         severity{};
    std::string      code, message, hint;
    std::vector<u64> nodeids;
};

// The hint of a QP.PC_ONLY_SCRIPT line about a script the Quest game lacks a step for.
inline constexpr std::string_view kMissingStepHint = "use another step for it";

inline constexpr std::array<std::string_view, 10> kPreflightCodes = {
    "QP.COMBAT_WALK_ONLY", "QP.NO_QUEST_DATA", "QP.PC_ONLY_SCRIPT", "QP.SCRIPT_MISSING", "QP.F2", "QP.F3", "QP.DROPPED", "QP.SOUND_ID", "QP.OVER_BUDGET", "QP.SOUNDS"};

// Pure; the same input gives the same lines in the same order. Real names only.
std::vector<QuestPreflightLine> quest_preflight(const QuestPreflightInput&);

// The panel's "Before export" list: Blocking, then Warning, then Info lines, each kept in predictor order, up to `max`.
struct PreflightPanelList {
    std::vector<const QuestPreflightLine*> shown;
    std::size_t                            more{};   // the lines left out
};
PreflightPanelList preflight_panel_lines(std::span<const QuestPreflightLine>, std::size_t max = 8);
std::string        preflight_more_text(std::size_t more);   // "and N more (see quest_report preflight)"

// The runtime's name in the quest.targets.set op and settings_json: "stock" or "nevr".
std::string_view                     quest_runtime_name(persist::QuestRuntime) noexcept;
std::optional<persist::QuestRuntime> parse_quest_runtime(std::string_view) noexcept;

}  // namespace echo::quest
