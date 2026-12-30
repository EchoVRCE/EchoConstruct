#pragma once
// "Suggest" for the user's own visibility zones, on a worker, and choosing pairs as one undo step. No ImGui.
#include <atomic>
#include <filesystem>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <echo/assembler/vis_rooms.hpp>
#include <echo/persistence/vis_zones.hpp>
#include <ui/controller.hpp>
#include <ui/vis_preview.hpp>

namespace echo::ui {

// What the export knows about the open map's scripts. Null while the user hid no zone of their own: nothing asks then.
// Cached per edit.
std::shared_ptr<const ScriptReach> vis_scripts_of(const EditorController&);

// The game's files as the visibility build reads them: they also know which of the map's own scripts change nothing seen.
StockFileFetch vis_files(const std::filesystem::path& corpus, const model::Document&, const script::GraphStore*, std::string_view map);

struct VisRoomsRun {
    std::atomic<bool>                   cancel{false};
    VisPreviewStamp                     stamp;   // the edit it looked at: drop the report once vis_preview_stamp differs
    std::future<Result<VisRoomsReport>> report;
};
// Main thread. Null with `refused` set when fewer than two zones are drawn.
std::shared_ptr<VisRoomsRun> start_vis_rooms(const EditorController&, Status& refused);

// One undo step for every pair, both ways: hide, see, or (nullopt) back to no choice.
Result<persist::AuthoredCommand> author_vis_pairs(const model::Document&, std::span<const VisZonePair>, std::optional<model::VisSees>);

// The zones hidden from each other with a clear view between them; empty while the user hid no zone of their own. Kept
// per edit. Working it out takes about 0.1 s on a game level: `wait` does it here, otherwise a worker does, the answer
// is empty until then and open_pairs_generation() moves when it is there.
std::vector<VisZonePair> open_pairs_of(const EditorController&, bool wait);
u64                      open_pairs_generation() noexcept;

// The plain warning for a pair of VisRoomsReport::open.
std::string vis_open_pair_warning(const model::Document&, const VisZonePair&);

}  // namespace echo::ui
