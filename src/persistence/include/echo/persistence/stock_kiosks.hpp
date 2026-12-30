#pragma once
// U2: a stock canvas kiosk (its canvas actor, buttons and script) as an in-memory kit, so it enters any
// level verbatim through author_add_kit.
#include <cstddef>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <echo/codecs/ui_canvas.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/kit.hpp>
#include <echo_contracts.hpp>

namespace echo::persist {

struct StockKiosk {
    std::string level;     // the roster level the kiosk stands in
    u64         actor{};   // the actor owning the canvas and the buttons
    std::size_t buttons{};
    std::string title;     // "Kiosk 2 (3 buttons)", numbered within its level
    std::string companions;   // buttons only: the wiring's census, its companion CR types comma-separated
};

// The canvas kiosks of kiosk_wiring.tsv (button rows whose actor also owns a CCanvasUICR), one per actor,
// on the levels `level_names` holds. Grouped by level, in the file's order within a level.
Result<std::vector<StockKiosk>> read_stock_kiosks(const std::filesystem::path& wiring, std::span<const std::string> level_names);

// The kiosk actor's closure as a kit: its subtree, the scripts it or its subtree hosts, and any script host
// whose actordata names only kiosk actors. Refuses when a piece names something outside the kiosk.
Result<kits::Kit> stock_kiosk_kit(const model::Document& source, const StockKiosk&);

// The same kiosk with everything that drives it, so it works in another map: the object above it that runs its script,
// the hosts of every script that names a piece of it, and the parts those scripts name. Every copy gets its own names.
Result<kits::Kit> working_kiosk_kit(const model::Document& source, const StockKiosk&);
// The kiosk's subtree without any script, for a screen whose scripts need its own level.
Result<kits::Kit> kiosk_picture_kit(const model::Document& source, const StockKiosk&);

// One row of data/ui/library_kiosks.tsv: a kiosk the Library offers, one per kind, checked to work in another map.
struct LibraryKiosk {
    StockKiosk  kiosk;       // its title is the plain name
    bool        picture{};   // only its look: it does nothing in another map
    std::string note;        // what it does in the user's map
};
Result<std::vector<LibraryKiosk>> read_library_kiosks(const std::filesystem::path& table, std::span<const std::string> level_names);

// U1b: the stock buttons "Add Button" may copy. The CR15ButtonInteractCR rows of kiosk_wiring.tsv on
// `level_names` whose companion set is the commonest one among those rows, one per actor, in file order.
Result<std::vector<StockKiosk>> read_stock_button_templates(const std::filesystem::path& wiring,
                                                            std::span<const std::string> level_names);
// Add Button surveys the levels of the first templates, in file order, up to this many.
inline constexpr std::size_t kButtonSurveyLevels = 6;
struct StockButtonPick {
    StockKiosk  button;
    std::size_t group_size{};   // surveyed buttons with its exact component-type multiset
    std::size_t surveyed{};     // templates found on a readable level
    bool        own_script{};   // the pick hosts a script of its own; the copy keeps it
};
// Groups the templates by the exact multiset of their component types and returns a member of the commonest
// group, preferring one with no wired event whose own scripts name no other actor. `level_of` gives nullptr for an
// unread level.
Result<StockButtonPick> pick_stock_button(std::span<const StockKiosk> templates,
                                          const std::function<const model::Document*(const std::string&)>& level_of);
// The template button and its subtree as a kit, with the script the button hosts itself (a reference to the stock
// script resource). The kiosk's script stays behind; a button whose events are wired is refused.
Result<kits::Kit> stock_button_kit(const model::Document& source, const StockKiosk& button);

// R-SCREEN: the stock screen "New screen" copies, picked the way Add Button picks: among the canvas actors
// (CCanvasUICR) of `levels` that take button presses (codecs::actor_takes_button_presses) and whose subtree holds
// no physical button, a member of the commonest group by the subtree's component-type multiset that has at least
// one insertable member (its kit builds: no script outside it names its pieces, and kit_frames_known by `frames`:
// every position in it can be moved), preferring an insertable member whose canvas `addable` accepts (its layout
// is decoded, so elements can be added). Groups whose subtree runs no script rank before any that does
// (own_script). Groups with no insertable member are skipped; refuses when every group is, naming the first
// reason. The pick's kit is stock_kiosk_kit: the screen's subtree, verbatim.
Result<StockButtonPick> pick_stock_screen(std::span<const std::string> levels,
                                          const std::function<const model::Document*(const std::string&)>& level_of,
                                          const std::function<bool(u64 canvas)>& addable,
                                          std::span<const kits::FrameRow> frames);

// GM-P4: the stock canvases of the install a donor is picked from, decoded (codecs::decode_ui_canvas, honest only).
struct ScreenSurvey {
    std::vector<std::pair<u64, codecs::UiCanvas>> canvases;
};
struct ButtonDonorPick {
    u64 canvas{};
    u32 prim{};
    u64 element{};   // the prim's name symbol: the element a script answers
};
// The first surveyed prim, in survey order, that an R15PointerInteractBehavior drives and that `answered` (true when
// a script of this level answers that element; the caller asks script::stock_button_branches) does not claim.
// KIOSK.BUTTON_DONOR when no prim qualifies. Persistence sits below scripting, so the level's scripts come in as the
// predicate.
Result<ButtonDonorPick> pick_canvas_button_donor(const ScreenSurvey&, const std::function<bool(u64 element)>& answered);

}  // namespace echo::persist
