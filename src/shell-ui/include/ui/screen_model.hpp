#pragma once
// SCREENUI P1: one screen (a CCanvasUICR uiasset) laid out with the project's edits, built once per edit state and
// shared by the Screen card and the Screens page. Stock bytes come from memory, so a lookup never reads disk.

#include <array>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include <echo/codecs/ui_canvas.hpp>
#include <echo/document-model/document.hpp>

namespace echo::ui {

// A stock canvas's file bytes, or nullptr when the install has none. The pointer stays valid while the store lives.
using CanvasBytesView = std::function<const std::vector<u8>*(u64 canvas)>;

struct ScreenButton {
    u32 element;   // index into ScreenView::doc.elements
    u32 behaviour; // index of its R15PointerInteractBehavior among the canvas's behaviours
};

struct ScreenView {
    u64                              shown{};    // the uiasset: stock canvas or a per-actor copy
    u64                              source{};   // the stock canvas the copy starts from
    codecs::CanvasDoc                doc;        // stock plus edits; stock alone when the edits no longer fit
    bool                             edits_fit{true};
    std::vector<std::array<f32, 4>>  rects_px;   // one per element; empty when the layout is unreadable
    std::vector<ScreenButton>        buttons;    // pressable elements, in behaviour order
    std::vector<i32>                 parents;    // per element: its parent element, -1 at a root; a loop or a bad
                                                 // index reads as a root, as the layout treats it
    std::vector<std::vector<u32>>    children;   // per element, in element order
    std::vector<u32>                 roots;
    std::vector<Diagnostic>          problems;   // CANVAS.NO_STOCK, the edit or layout refusal
};

// What a map maker calls each element, by index: the words it shows, else what the game's own name for it says ("Team
// score, orange"), else its picture or its kind with a number. `game_name` gives an id's name in the game, or "".
std::vector<std::string> plain_element_names(const ScreenView&, const std::function<std::string(u64)>& game_name);

u64 r15_pointer_interact_type() noexcept;

// Views keyed by the shown canvas and a fingerprint of its edit rows, so a frame that changes nothing is a hash
// of that canvas's few edits, and an edit to another screen rebuilds nothing. Bounded LRU.
class ScreenModelCache {
public:
    explicit ScreenModelCache(CanvasBytesView bytes, std::size_t capacity = 32);

    std::shared_ptr<const ScreenView> view(const model::Document&, u64 shown);

    std::uint64_t builds() const noexcept { return builds_; }
    void          clear();
    void          set_ignore_edits_for_test(bool on) { ignore_edits_ = on; }   // screen_cache_stale must-fail
    void          set_always_rebuild_for_test(bool on) { always_rebuild_ = on; }   // screen_cache_rebuild must-fail
    void          set_parent_off_for_test(bool on) { parent_off_ = on; }   // screen_tree_parent_off must-fail

private:
    struct Entry {
        u64                               fingerprint{};
        std::shared_ptr<const ScreenView> view;
        std::list<u64>::iterator          age;
    };
    std::shared_ptr<const ScreenView> build(const model::Document&, u64 shown, u64 source);

    CanvasBytesView                bytes_;
    std::size_t                    capacity_;
    std::unordered_map<u64, Entry> entries_;
    std::list<u64>                 ages_;   // most recent first
    std::uint64_t                  builds_{};
    bool                           ignore_edits_{};
    bool                           always_rebuild_{};
    bool                           parent_off_{};
};

}  // namespace echo::ui
