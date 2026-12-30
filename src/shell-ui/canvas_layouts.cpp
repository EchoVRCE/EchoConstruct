#include <ui/canvas_layouts.hpp>

#include <algorithm>

#include <echo/assembler/canvas_stage.hpp>
#include <echo/codecs/ui_canvas.hpp>
#include <echo/document-model/ui_canvas_edits.hpp>

namespace echo::ui {
namespace {

bool shows_something(const render::CanvasQuads& quads) {
    return std::ranges::any_of(quads.quads, [](const render::gui::GuiQuad& q) {
        return std::ranges::any_of(q.corners, [](const render::gui::GuiVertex& v) { return (v.color >> 24) != 0; });
    });
}

}  // namespace

CanvasLayout CanvasLayoutCache::get(const model::Document& doc, u64 canvas, const ScreenStart& start) {
    const u64                                source = model::canvas_source(doc, canvas);
    const std::span<const model::CanvasFieldEdit> edits = model::canvas_edits_of(doc, canvas);
    std::vector<Entry>& entries = entries_[canvas];
    const auto it = std::ranges::find(entries, start, &Entry::start);
    if (it != entries.end() && it->source == source && (ignore_edits_ || std::ranges::equal(it->edits, edits))) return it->result;

    Entry entry{source, {edits.begin(), edits.end()}, start, lay_out(canvas, source, edits, start)};
    CanvasLayout result = entry.result;
    if (it != entries.end()) *it = std::move(entry);
    else entries.push_back(std::move(entry));
    return result;
}

CanvasLayout CanvasLayoutCache::lay_out(u64 canvas, u64 source, std::span<const model::CanvasFieldEdit> edits, const ScreenStart& start) {
    std::optional<std::vector<u8>> bytes = sources_.bytes ? sources_.bytes(source) : std::nullopt;
    if (!bytes) return {nullptr, render::PlateReason::MissingAsset};
    if (!edits.empty()) {
        Result<std::vector<u8>> edited = apply_canvas_edits(*bytes, source, edits, sources_.bytes);
        if (!edited.ok()) return {nullptr, render::PlateReason::DecodeFailed};
        bytes = std::move(edited.value());
    }
    Result<codecs::UiCanvas> decoded = codecs::decode_ui_canvas(*bytes);
    if (!decoded.ok()) return {nullptr, render::PlateReason::DecodeFailed};
    ++layouts_;
    const codecs::UiCanvas& file = decoded.value();
    const auto lay = [&](const codecs::UiCanvas& c) { return render::layout_canvas(c, sources_.fonts, sources_.children, render::SampleNames::Yes); };
    Result<render::CanvasQuads> laid = lay(file);
    if (!laid.ok()) return {nullptr, render::PlateReason::Unsupported};
    const std::vector<std::size_t> stacked = stacked_panels(file);
    bool             starts_hidden = start.off;
    codecs::UiCanvas shown = file;
    if (start.show != kScreenEverything && (!start.steps.empty() || !stacked.empty())) {
        apply_screen_start(shown, start, edits);
        show_stacked_panel(shown, stacked, start.show != kScreenAtStart ? start.show : panel_shown_at_start(file, stacked, start));
        Result<render::CanvasQuads> started = lay(shown);
        if (started.ok() && shows_something(started.value())) {
            laid = std::move(started);
        } else {
            starts_hidden = starts_hidden || !start.steps.empty();
            shown = file;
            if (!stacked.empty()) {   // nothing but the panels: the first one stands for the screen
                show_stacked_panel(shown, stacked, file.prims[stacked.front()].name);
                if (Result<render::CanvasQuads> first = lay(shown); first.ok()) laid = std::move(first);
            }
        }
    }
    auto parts = std::make_shared<CanvasParts>();
    for (const std::size_t i : stacked) parts->stacked.push_back(file.prims[i].name);
    parts->out_of_view = elements_out_of_view(shown);
    if (laid.value().quads.empty() && !laid.value().missing.empty()) {
        const bool font = laid.value().missing.front().starts_with("font");
        return {nullptr, font ? render::PlateReason::FontMissing : render::PlateReason::ChildMissing, starts_hidden, std::move(parts)};
    }
    auto quads = std::make_shared<render::CanvasQuads>(std::move(laid.value()));
    quads->canvas = canvas;
    return {std::move(quads), render::PlateReason::Count, starts_hidden, std::move(parts)};
}

}  // namespace echo::ui
