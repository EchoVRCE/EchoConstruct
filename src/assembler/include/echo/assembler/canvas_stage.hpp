#pragma once
// U1a: the export stage for canvas edits. Each edited canvas is the stock file with the project's edits written
// through codecs::set_field and re-encoded, so every byte the edits do not name is carried verbatim.
#include <filesystem>
#include <map>
#include <span>
#include <string_view>
#include <vector>

#include <echo/codecs/ui_canvas_add.hpp>
#include <echo/document-model/document.hpp>

namespace echo {

Result<std::vector<u8>> apply_canvas_edits(std::span<const u8> stock, std::span<const model::CanvasFieldEdit> edits);
// R-SCREEN: with added elements; `donors` reads the stock canvases the adds copy from (stock_id is `stock` itself).
Result<std::vector<u8>> apply_canvas_edits(std::span<const u8> stock, u64 stock_id, std::span<const model::CanvasFieldEdit> edits,
                                           const codecs::CanvasBytesLookup& donors);

// The corpus's canvas files keyed by resource id (the file stem, hex).
std::map<u64, std::filesystem::path> canvas_files(const std::filesystem::path& corpus);

// Writes every canvas the document edits to out_dir/CUICanvasResourceWin10/<stock file name> and returns how many.
// mutant "ignore-edits" writes the stock bytes instead (canvas_edits_ignored must fail on it).
Result<u32> write_edited_canvases(const model::Document&, const std::filesystem::path& corpus,
                                  const std::filesystem::path& out_dir, std::string_view mutant = {});

// U1a2: a canvas copy as the map ships it.
struct EditedCanvas {
    u64             asset{};
    std::vector<u8> bytes;
};

u64 canvas_resource_type();

// The canvas copies an export ships: every edited copy that `shown` (the canvases the level's CCanvasUICR rows
// name, sorted) holds, as its source's stock bytes with the copy's edits. A copy no row names any more (its actor
// was deleted) is left out. mutant "ignore-edits" ships the stock bytes (stock_kiosk_canvas_ignored must fail on it).
Result<std::vector<EditedCanvas>> edited_canvas_copies(const model::Document&, const std::filesystem::path& corpus,
                                                       std::span<const u64> shown, std::string_view mutant = {});

// The stock canvases the document edits under their own id (source == asset, such as a game-menu canvas), as stock
// bytes with the edits. They keep the stock key, so the package writer ships each as a map-scoped override row.
Result<std::vector<EditedCanvas>> edited_stock_canvases(const model::Document&, const std::filesystem::path& corpus,
                                                        std::string_view mutant = {});

}  // namespace echo
