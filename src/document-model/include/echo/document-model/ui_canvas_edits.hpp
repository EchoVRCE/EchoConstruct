#pragma once
// U1a: reading a project's canvas edits (Document::canvas_edits) and building their values.
#include <array>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include <echo/document-model/document.hpp>

namespace echo::model {

std::span<const CanvasFieldEdit> canvas_edits_of(const Document&, u64 asset);   // contiguous: the list is sorted
const CanvasFieldEdit*           find_canvas_edit(const Document&, u64 asset, u64 element, std::string_view path);
std::vector<u64>                 edited_canvas_assets(std::span<const CanvasFieldEdit>);   // distinct, ascending
u64                              canvas_source(const Document&, u64 asset);   // the stock canvas `asset` copies, else asset

std::vector<u8>                   canvas_text_bytes(std::string_view text);
std::vector<u8>                   canvas_f32_bytes(std::span<const f32> lanes);
std::optional<std::array<f32, 4>> canvas_f32x4(std::span<const u8> bytes);   // nullopt unless exactly 16 B

}  // namespace echo::model
