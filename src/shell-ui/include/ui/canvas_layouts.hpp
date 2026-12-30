#pragma once
// UICANVAS: the laid-out canvases the viewport draws, with the project's canvas edits applied. A canvas is laid out
// again only when its stock source or its edits change; otherwise the same CanvasQuads object comes back, and the
// raster keys its RT on that object, so an unchanged canvas is never rendered twice.

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include <echo/document-model/document.hpp>
#include <echo/renderer/canvas_layout.hpp>
#include <ui/screen_start.hpp>

namespace echo::ui {

struct CanvasLayoutSources {
    std::function<std::optional<std::vector<u8>>(u64 canvas)> bytes;   // a stock canvas file from the user's install
    render::CanvasFonts    fonts;
    render::CanvasChildren children;
};

// Which elements a layout leaves out, by name. `out_of_view` is sorted.
struct CanvasParts {
    std::vector<u64> stacked;       // stacked_panels: the layout shows at most one of them
    std::vector<u64> out_of_view;
};

struct CanvasLayout {
    std::shared_ptr<const render::CanvasQuads> quads;            // nullptr -> a plate for `reason`
    render::PlateReason                        reason{render::PlateReason::Count};
    bool                                       starts_hidden{};  // its script hides it at the start; drawn as its file leaves it
    std::shared_ptr<const CanvasParts>         parts;            // nullptr when the canvas could not be read
};

class CanvasLayoutCache {
public:
    explicit CanvasLayoutCache(CanvasLayoutSources sources) : sources_(std::move(sources)) {}

    // `canvas` is a CCanvasUICR uiasset: a stock canvas, or a per-actor copy whose stock source and edits the
    // Document holds (U1a2).
    // As the level starts: with a `start`, as its actor's scripts leave it, and with none of its stacked panels unless
    // `start.show` or the scripts ask for one. kScreenEverything gives the file as it is.
    CanvasLayout get(const model::Document&, u64 canvas, const ScreenStart& start = {});

    std::uint64_t layouts() const noexcept { return layouts_; }   // layout_canvas calls so far
    void          set_ignore_edits_for_test(bool on) { ignore_edits_ = on; }   // canvas_layouts_stale must-fail

private:
    struct Entry {
        u64                                 source{};
        std::vector<model::CanvasFieldEdit> edits;
        ScreenStart                         start;
        CanvasLayout                        result;
    };
    CanvasLayout lay_out(u64 canvas, u64 source, std::span<const model::CanvasFieldEdit> edits, const ScreenStart& start);

    CanvasLayoutSources   sources_;
    std::map<u64, std::vector<Entry>> entries_;   // one per start the canvas was asked with
    std::uint64_t         layouts_{};
    bool                  ignore_edits_{};
};

}  // namespace echo::ui
