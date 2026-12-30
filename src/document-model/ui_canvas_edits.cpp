#include <echo/document-model/ui_canvas_edits.hpp>

#include <algorithm>
#include <cstring>

namespace echo::model {

std::span<const CanvasFieldEdit> canvas_edits_of(const Document& doc, u64 asset) {
    const std::vector<CanvasFieldEdit>& rows = doc.canvas_edits;
    const auto first = std::lower_bound(rows.begin(), rows.end(), asset,
                                        [](const CanvasFieldEdit& e, u64 a) { return e.asset < a; });
    const auto last = std::upper_bound(first, rows.end(), asset,
                                       [](u64 a, const CanvasFieldEdit& e) { return a < e.asset; });
    return {rows.data() + (first - rows.begin()), static_cast<std::size_t>(last - first)};
}

const CanvasFieldEdit* find_canvas_edit(const Document& doc, u64 asset, u64 element, std::string_view path) {
    for (const CanvasFieldEdit& e : canvas_edits_of(doc, asset)) {
        if (e.element == element && e.path == path) return &e;
    }
    return nullptr;
}

std::vector<u64> edited_canvas_assets(std::span<const CanvasFieldEdit> edits) {
    std::vector<u64> out;
    for (const CanvasFieldEdit& e : edits) out.push_back(e.asset);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::vector<u8> canvas_text_bytes(std::string_view text) { return {text.begin(), text.end()}; }

std::vector<u8> canvas_f32_bytes(std::span<const f32> lanes) {
    std::vector<u8> out(lanes.size() * sizeof(f32));
    if (!lanes.empty()) std::memcpy(out.data(), lanes.data(), out.size());
    return out;
}

std::optional<std::array<f32, 4>> canvas_f32x4(std::span<const u8> bytes) {
    if (bytes.size() != 4 * sizeof(f32)) return std::nullopt;
    std::array<f32, 4> out{};
    std::memcpy(out.data(), bytes.data(), bytes.size());
    return out;
}

u64 canvas_source(const Document& doc, u64 asset) {
    const std::span<const CanvasFieldEdit> edits = canvas_edits_of(doc, asset);
    return !edits.empty() && edits.front().source != 0 ? edits.front().source : asset;
}

}  // namespace echo::model
