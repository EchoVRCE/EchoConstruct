#pragma once
// U1a: the canvas card reads stock canvases from a store of their bytes the host fills once per install.
#include <echo_contracts.hpp>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <memory>
#include <ui/screen_model.hpp>

namespace echo::ui::inspect::canvas {

using CanvasByteStore = std::map<u64, std::vector<u8>>;   // every stock canvas file of the install, by id
// Also lists the store's ids as the catalog added elements copy their donors from, and drops every cached canvas.
void set_canvas_store(std::shared_ptr<const CanvasByteStore>);
// The install's stock canvas files under `corpus`, read once per corpus: the store the editor installs at start.
std::shared_ptr<const CanvasByteStore> stock_canvas_store(const std::filesystem::path& corpus);
// The card's own cache: a view builds once per canvas and edit fingerprint (SCREENUI P1); the Screens page shares it.
std::shared_ptr<const ScreenView> screen_view(const model::Document&, u64 shown);
// A stock Text prim an added text copies: from `source` itself first (its fonts and style), else the first stock
// canvas of the install that has one. (canvas, prim); nullopt when none has one.
std::optional<std::pair<u64, u32>> text_donor(u64 source);
// A stock canvas file's bytes from the store; nullopt when the install has no such canvas.
std::optional<std::vector<u8>> stock_canvas_bytes(u64 canvas);

}  // namespace echo::ui::inspect::canvas
