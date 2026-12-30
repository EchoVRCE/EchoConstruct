#pragma once
// GM-P4: the screen edits the canvas card, the Screens page and the screen.* agent ops share. ImGui-free; each
// call is one undo step.
#include <echo_contracts.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <echo/codecs/ui_canvas.hpp>
#include <echo/importers/texture_import.hpp>
#include <echo/persistence/canvas_edits.hpp>
#include <echo/persistence/stock_kiosks.hpp>
#include <echo/scripting/screen_nodes.hpp>

namespace echo::ui {
class EditorController;
struct ScreenView;
}

namespace echo::codecs {
// Defined in ui_canvas_add.cpp; they move to ui_canvas_add.hpp when that file can be edited.
// A canvas written field by field, with no stock file read. A project stores it as one canvas edit whose path is
// canvas_authored_path() and whose value is encode_authored_canvas: apply_canvas_edits_doc then starts from
// author_canvas instead of the stock bytes. An add whose donor_canvas is kAuthoredDonor is written the same way.
inline constexpr u64 kAuthoredDonor = ~u64{0};
// An added element's name as its maker typed it, stored beside its add record: the canvas keeps only the name's hash.
inline constexpr std::string_view kGivenNamePath = "+name";
// A text's wrap (one byte, 0 or 1) and an element's place among the elements that share its parent (u32, 0 draws
// first). Applied to the canvas before its fields, so the view and the export read the same bytes.
inline constexpr std::string_view kWrapPath = "+wrap", kOrderPath = "+order";
inline constexpr u32 kAuthoredMaxSide = 16384, kAuthoredMaxMode = 4;   // the largest stock side and header mode
// Pixels; mode is header +28 (how the game shows it). pivot is +68 / +72, the point of the canvas that sits on the
// object (0..1, y from the top); facing is +32, 1 turns the canvas to the camera. Stock canvases use both.
struct AuthoredCanvas {
    u32 width{}, height{}, mode{};
    f32 pivot_x{0.5f}, pivot_y{0.5f};
    u32 facing{};
    u64 header_tag{};   // 0: the tag 269 of 277 stock canvases carry; else the stock canvas's own
    u32 header_36{};    // header +36, copied from the stock canvas: its meaning is not read, so it is kept, never chosen
};
std::string_view canvas_authored_path() noexcept;
std::vector<u8> encode_authored_canvas(const AuthoredCanvas&);
Result<AuthoredCanvas> decode_authored_canvas(std::span<const u8>);
UiCanvas author_canvas(const AuthoredCanvas&);
const model::CanvasFieldEdit* authored_marker(std::span<const model::CanvasFieldEdit>);
// The record for a canvas of this stock file's size and mode, when the file's other header settings are the ones
// author_canvas writes; nullopt otherwise (another header tag, or a value at +36, which the editor does not write).
std::optional<AuthoredCanvas> authored_like(std::span<const u8> stock);
void set_authored_pivot_mutant_for_test(bool drop) noexcept;   // author_canvas forgets the pivot and the facing
void set_authored_header_mutant_for_test(bool drop) noexcept;  // author_canvas forgets the kept tag and +36
// Writes the header counts a canvas of text, panels and images has: roots (+8), drawables (+40), vertices (+44),
// indices (+48) and each table's reserved room.
void author_header_counts(UiCanvas&);
}  // namespace echo::codecs

namespace echo::ui::screen_edits {

enum class ElementKind : u8 { Text, Panel, Image };
struct ButtonDonor { u64 canvas{}; u32 prim{}; };
struct ElementSpec {
    ElementKind                kind{};
    std::array<f32, 4>         rect{};        // canvas px x0 y0 x1 y1
    std::string                name;          // "" = "emk2_<kind>_<n>"
    std::string                text;          // Text
    u32                        text_size{};   // Text; 0 = 48
    std::optional<u32>         colour;        // RGBA8, 0xRRGGBBAA
    u64                        texture{};     // Image; 0 = donor's
    std::optional<ButtonDonor> donor;         // copy this prim (button or not) from any stock canvas
    bool                       stock_button{};// pick_canvas_button_donor; ignored when donor is set
};
// The added elements, as screen_elements lists them: each by its name symbol and the name it was given. A key, so it
// cannot reach a Json or a string as a number or as text (FWR-152 N6).
struct Added { std::vector<script::ScreenKey> names; };

// Appends every spec to the screen's canvas row (the row screen_canvas_row picks) as ONE command, checked against
// the canvas exactly as the export applies it. Refusals are the CANVAS.ADD.* codes; nothing changes on a refusal.
Result<Added>   add(EditorController&, ActorId screen, std::span<const ElementSpec>, std::string_view undo_label);
Result<Added>   add(EditorController&, ActorId screen, u32 canvas_row, std::span<const ElementSpec>, std::string_view undo_label);
// Moves `element` (a canvas element name) so the game lays it out at `rect`; its children follow. E_RANGE when the
// rect leaves the canvas, CANVAS.LAYOUT.UNREAD when the canvas layout cannot be read.
Status          layout(EditorController&, ActorId screen, u64 element, std::array<f32, 4> rect);
Status          layout(EditorController&, ActorId screen, u32 canvas_row, u64 element, std::array<f32, 4> rect,
                       std::string_view undo_label = "Move screen element");
// The Screens page's "Copy this button": the stock button with its behaviours, below it (above when it would leave
// the canvas), named "button_copy_<n>". At export the scripts answering the donor answer the copy too.
Result<Added>   copy_button(EditorController&, ActorId screen, u32 canvas_row, u64 element);
// add()'s canvas values for the specs on that row, checked as add() checks them but not submitted, so a caller can
// join them with other edits in one undo step (persist::author_actor_canvas_edits, then author_compound).
struct PlannedAdd { Added added; std::vector<persist::CanvasValue> values; };
Result<PlannedAdd> plan_add(const EditorController&, ActorId screen, u32 canvas_row, std::span<const ElementSpec>);
// The value that draws `element`, the `nth` new one of an edit, over everything on the screen `shown`, which holds
// `elements` elements now, and over the new ones before it.
persist::CanvasValue on_top(const model::Document&, u64 shown, std::size_t elements, u64 element, std::size_t nth);
// The prim add() copies for `stock_button`: the first surveyed pressable prim no script of this level answers.
Result<ButtonDonor> stock_button_donor(const EditorController&);
// The dark panel a blank screen starts with.
inline constexpr const char* kBlankBackground = "Background";
// E_BUSY while the level the screen is copied from loads (new_screen_ready). The screen is named "Screen <n>".
// It is at least two metres on its longer side.
Result<ActorId> new_screen(EditorController&, const Trs& at, bool blank);
// A size "New screen" offers: a stock screen with a canvas of that many pixels that the game draws in the level by itself (it takes button presses, or it is a free canvas placed in the world),
// holds no physical button and can be emptied (every element has a colour, and the emptied canvas keeps no whole
// 4 KiB block of the game's file, which the publisher refuses to upload). Sizes under kShapeMinSide are left out.
inline constexpr u32 kShapeMinSide = 64;
struct ScreenShape {
    u32         px_w{}, px_h{};
    std::string key;        // "1920x1080": what screen.new's `shape` takes
    std::string label;      // "Billboard"; no two shapes share one
    u64         canvas{};   // the stock canvas the screen starts from
    u32         elements{}; // the stock elements a blank screen hides; 0 when the blank canvas is written from nothing
    bool        buttons{};  // the screen takes button presses, so buttons can be added to it
    // Empty for a size of W7's checked set (the levels up to the pick); feature_keys::kScreensMoreShapes for a size
    // only the levels past them give. Its screens carry an Actor record (design 2.7, 3.3).
    std::string gate;
};
// The checked sizes widest first, then the more_shapes sizes widest first, from the shipped list; reads no level. A
// gated size is listed while not offered, so the page and the assistant can say why.
std::span<const ScreenShape> shapes();
bool        shape_offered(const ScreenShape&);
std::string shape_not_offered_why(const ScreenShape&);   // empty when offered
bool        shape_filled_in_play(const ScreenShape&);    // the game's own screen in it holds next to nothing until a match writes on it
// The donors New screen copies for an offered `key`, in the order it tries them; empty for any other key.
std::span<const persist::StockButtonPick> shape_donors(std::string_view key);
// New screen of an offered shape (its `key`): SCREEN.SHAPE names the offered keys when it is not one of them.
Result<ActorId> new_screen(EditorController&, const Trs& at, bool blank, std::string_view shape);
// What Add > New screen and create's `screen` source start from: a blank screen at `at`; `shape` is an offered key,
// "" the widest offered. Both make it with new_screen(NewScreen), so the menu and the assistant add the same screen.
// What `at` places: the object itself (a stock screen's picture may hang off to one side of it), the picture's middle,
// or the middle of its lower edge.
enum class ScreenAt : u8 { Object, Middle, LowerEdge };
struct NewScreen {
    Trs         at;
    bool        blank{true};
    std::string shape;
    ScreenAt    place{};
};
NewScreen       add_menu_screen(const Trs& at);
// An upright screen at `at` that is read from `reader`, a level direction from it. A screen's readable side is its own
// +z (canvas_bind.hpp); whoever places one asks here.
Trs             screen_facing(Vec3 at, Vec3 reader);
Result<ActorId> new_screen(EditorController&, const NewScreen&);
// Hide: the element draws at alpha 0 and keeps its name, place and text. Show gives it back the game's alpha (1 for
// an added element). One undo step each. hidden_elements lists what Show can bring back: elements drawn at alpha 0
// that the game's own canvas draws, and added ones.
Status           set_hidden(EditorController&, ActorId screen, u32 canvas_row, u64 element, bool hidden);
std::vector<u32> hidden_elements(const ScreenView&);
bool             is_hidden(const ScreenView&, std::size_t element);
// How a text is drawn. `size` is the font size in canvas pixels (the game's own texts use kTextSizeMin to
// kTextSizeMax); align is where the text sits in its box: 0 left or top, 0.5 the middle, 1 right or bottom; `font`
// is one of stock_fonts(). `wraps` is read only: the game breaks the text at the box's width when it is set, and
// otherwise draws a longer text past the box's edges; it never cuts a text to its box.
struct TextStyle {
    u32  size{};
    f32  align_x{}, align_y{};
    u64  font{};
    bool wraps{};
};
inline constexpr u32 kTextSizeMin = 8, kTextSizeMax = 400;
// nullopt for an element that is not a text.
std::optional<TextStyle> text_style(const codecs::CanvasDoc&, const codecs::CanvasElement&);
// One undo step for whatever differs from the element's style now. A size or an alignment out of range is brought
// into it. SCREEN.FONT for a font that is not one of the game's.
Status set_text_style(EditorController&, ActorId screen, u32 canvas_row, u64 element, const TextStyle&);
// One undo step. E_FIELD_UNKNOWN for an element that is not a text.
Status set_wrap(EditorController&, ActorId screen, u32 canvas_row, u64 element, bool wraps);
// An element's place among the elements that share its parent; the game draws them in that order.
struct DrawOrder {
    u32 place{}, of{};
};
// nullopt for an element that holds others (it keeps its place) or whose parent does not read.
std::optional<DrawOrder> draw_order(const codecs::CanvasDoc&, std::size_t element);
// One undo step; a place past the last is the last. SCREEN.ORDER.PARENT for an element that holds others.
Status set_order(EditorController&, ActorId screen, u32 canvas_row, u64 element, u32 place);
// The size at which `text` fills about two thirds of the canvas's width, or most of its height if that comes first.
u32 fitting_text_size(const codecs::CanvasDoc&, std::string_view text);
// The size at which `text` fills a box of its own, with a tenth of the width left free.
u32 box_text_size(f32 box_w, f32 box_h, std::string_view text);
// The canvas values that give a text its new words. A text at its fitting size keeps filling the screen; one whose
// size the user chose keeps it.
std::vector<persist::CanvasValue> text_values(const codecs::CanvasDoc&, const codecs::CanvasElement&, std::string_view text);
// The canvas values that take a text from its style now to `to`, brought into range; empty when nothing differs.
std::vector<persist::CanvasValue> text_style_values(const codecs::CanvasDoc&, const codecs::CanvasElement&, const TextStyle& to);
// The stored font size word for `size`: the game reads the size from the low half and the editor keeps the rest.
u32 font_size_word(u32 stored, u32 size) noexcept;
// The fonts the game's own screens use, most used first, and the name the editor shows for each ("Game font 1").
struct StockFont { u64 font{}; u32 uses{}; };
std::span<const StockFont> stock_fonts();
std::string                font_label(u64 font);
std::optional<u64>         font_of_label(std::string_view label);
// Whether `element` was added by the project (Remove deletes it) rather than a stock element (Hide only).
bool             is_added(const model::Document&, const ScreenView&, std::size_t element);
Status           remove_added(EditorController&, ActorId screen, u32 canvas_row, u64 element);
// The spec the Screens page's Add buttons submit: centred, a text large enough to read, named by free_name.
ElementSpec      default_spec(const ScreenView&, ElementKind);
// Whether `edited` still holds a whole 4 KiB block of `stock` at the same offset (blocks the publisher's index
// leaves out, those equal to themselves shifted by 8 bytes, do not count).
bool             keeps_stock_block(std::span<const u8> stock, std::span<const u8> edited);
enum class Mutant : u8 { None, LayoutNoShift, BlankSkipsElements, DropBehaviours, OneCommandPerSpec, SubmitUnchecked,
                         BlankKeepsStockBlock, HideDeletes, RectFieldIgnored, TextStyleIgnored, OwnImageUnpackaged, AddMenuStockContent, GivenNameDropped, NamesAsKeys,
                         BlankNoteDropped, PictureUnrecorded, PictureLeftOnScreen, PictureRecordOffKey,
                         ButtonDonorOffered, ShapeUnrecorded, WrapIgnored, OrderIgnored, OrderMovedOnly, LiteralGateIgnored,
                         RuntimeAsLiteral, LiteralNotRedrawn, HostMoveIgnored, PictureUsersIgnored, UnclaimedUnmatched };
void   set_mutant_for_test(Mutant) noexcept;
Mutant mutant_for_test() noexcept;

// The host's stock canvas files, by id (the install's canvas store); `catalog` lists every id in it. Drops the
// decoded catalog, so donors and images are found again from the new files.
using CanvasBytesSource = std::function<std::optional<std::vector<u8>>(u64 canvas)>;
void set_canvas_source(CanvasBytesSource, std::vector<u64> catalog);
std::optional<std::vector<u8>> stock_canvas_bytes(u64 canvas);
// Every honest-decoding stock canvas of the install, decoded once: the survey donors are picked from.
const persist::ScreenSurvey& canvas_survey();

// A stock image an added image can show: a stock sprite showing `texture` is its donor. Most used first.
struct StockImage {
    u64 texture{};
    u64 canvas{};
    u32 prim{};
    f32 w{}, h{};
    u32 uses{};
};
std::span<const StockImage> stock_images();
// The map maker's own picture on a screen. The file becomes a project texture the way a material's imported
// texture does (the same encoder, a "tex/<file name>/<n>" key of this map), so the export's texture stage ships it
// with the map; the image element names that texture and shows all of it. Nothing of the game's files is used.
struct OwnImage {
    std::filesystem::path          file;
    importers::TextureImportResult texture;
};
// Decodes and encodes the file. Reads nothing from the editor, so the Screens page runs it off the UI thread.
Result<OwnImage> encode_own_image(const std::filesystem::path& file);
// The texture and the new image element are one undo step. An empty `spec.rect` centres the picture at its own
// size, made smaller to fit the canvas; an empty `spec.name` names the element after the file. A picture the map
// already holds is not stored twice.
Result<Added> add_own_image(EditorController&, ActorId screen, u32 canvas_row, ElementSpec spec, OwnImage);
// Gives an image element another picture, keeping its name, place, size, tint and opacity. One undo step.
Status replace_image(EditorController&, ActorId screen, u32 canvas_row, u64 element, OwnImage);
// "Game image 3" for a picture of the game's screens, "Your own picture" for a texture the map holds.
std::string image_label(const model::Document&, u64 texture);

// FW-SCREENS3 (design 2.7 rule 3, 3.3). A picture added from now on is stored under
// keys::map_scoped(map, "fw_screens3/<n>") and writes a screens.own_pictures Resource record in the same undo step.
// A picture already in the map with that record is reused; any other texture with the same bytes is not, so a
// removal never takes a texture something else of the map uses.
inline constexpr std::string_view kOwnPictureCategory = "fw_screens3/";
struct PictureUse {
    ActorId     screen{};
    u32         canvas_row{};
    u64         shown{};   // the canvas the row shows (given_name's `shown`)
    u64         element{};   // the canvas element's name symbol
};
// What else of the map uses a texture besides the screens' image elements: the materials that sample it and the
// objects whose properties name it.
struct TextureUsers {
    u32         materials{};
    u32         objects{};
    std::string first_material;   // the first material's own name; empty when it has none
    bool any() const noexcept { return materials != 0 || objects != 0; }
};
struct OwnPicture {
    u64                     texture{};
    std::string             label;        // "Your own picture 2"
    bool                    recorded{};   // holds a screens.own_pictures record
    std::vector<PictureUse> uses;
    TextureUsers            others;
    u32                     number{};     // the number the label shows; 0 when it names the picture by its element
};
// Every own picture of the map, in resource order: each texture of the map an image element of a screen shows, and
// each texture holding a screens.own_pictures record whether shown or not. `unread` counts the screen canvases that
// could not be read, so a picture they show may be missing from `pictures`.
struct OwnPictures {
    std::vector<OwnPicture> pictures;
    u32                     unread{};
    std::vector<u64>        unclaimed;   // textures no screen shows, no record holds and nothing else uses
};
OwnPictures own_pictures(const model::Document&);
// The key of the screens.own_pictures record that holds the highest picture number ever given (no texture is named 0),
// so a removed picture's number is not given again (FWR-79).
inline constexpr u64 kPictureNumberMark = 0;
// Each screens.own_pictures record's fixed picture number (FeatureOrigin::index), by texture, and the mark under
// kPictureNumberMark; 0 for a record written before pictures were numbered. Kept by the rebuild, so a picture's name
// never depends on which others the map holds. The step that adds or removes a picture stores every number a label
// shows that no record holds yet (FWR-79).
std::unordered_map<u64, u32> picture_numbers(const model::Document&);
// The pictures removed and taken off every screen that shows them, with their records, as one command: an added
// image element showing one is removed; a game element given one goes back to its own picture. Refused, saying why,
// for a texture that is not an own picture of the map, one a material or an object also uses, or while a screen's canvas
// cannot be read. The body behind
// Remove picture, Remove unused, the agent's screen.picture_remove and the 0.2 copy's remover.
Result<persist::AuthoredCommand> picture_removal(const model::Document&, std::span<const u64> textures, std::string label);
Status remove_pictures(EditorController&, std::span<const u64> textures);

// The donor prim an added element of `kind` copies: from `source` itself first (its fonts and style), else the first
// stock canvas of the install that has one.
std::optional<ButtonDonor> find_donor(u64 source, ElementKind);

// The first free "<word>_<n>" on `doc` (the engine finds elements by the hash of their name).
std::string free_name(const codecs::CanvasDoc& doc, std::string_view word);

// The inspector's float fields of a screen element, which screen.set_field also writes: a lane of a 16-byte field.
struct FloatField {
    std::string_view key;      // the op's field name
    std::string_view label;    // the inspector's
    std::string_view tooltip;
    std::string_view path;     // the canvas field
    u32              lane{};
    f32              min{}, max{};
};
std::span<const FloatField> float_fields() noexcept;
Status set_float(EditorController&, ActorId screen, u32 canvas_row, u64 element, const FloatField&, f32 value);

// Whether new_screen can place `shape` ("" the widest offered) without waiting. Its screen is copied from one level of
// the game: the first call starts loading that level on a worker, and later calls say when it is there.
bool new_screen_ready(EditorController&, std::string_view shape = {});
void start_survey(EditorController&, const std::filesystem::path& roster);   // new_screen_ready, not waited for
bool survey_running();                                                       // a level still loads for New screen
inline constexpr std::chrono::milliseconds kSurveyRetry{500};
void wait_for_survey();   // shutdown and tests

// data/ui/new_screens.tsv: the screens New screen copies. Every install holds the same levels, so the list ships.
struct NewScreenList {
    persist::StockButtonPick                           pick;         // "New screen" with the game's content and no shape
    std::vector<ScreenShape>                           shapes;
    std::vector<std::vector<persist::StockButtonPick>> donors;       // one list per shape, in the order they are tried
};
Result<NewScreenList> read_new_screens(const std::filesystem::path& table);
// Makes the list again: reads every level of the roster, which takes minutes. For stock_kiosk_tests --make-new-screens.
Result<NewScreenList> survey_new_screens(const EditorController&, const std::filesystem::path& roster);
void                  write_new_screens(const NewScreenList&, std::ostream&);
// Empties a screen's canvas row as one command. The canvas becomes one this editor writes by itself, of the stock
// canvas's size, holding nothing of the game's file. Where that cannot be done (the stock canvas has header
// settings the editor does not write, or the copy already has changes) it falls back to hiding: text "" on every
// text element and alpha 0 on every element; CANVAS.BLANK.FIELD when an element exposes no colour field.
Status blank_screen(EditorController&, ActorId screen, u32 canvas_row);
// Takes the script that came along with the game's canvas off blank screens an older editor made. One undo step; says which.
Status drop_borrowed_scripts(EditorController&);
// Whether the canvas `shown` holds nothing of the game's canvas files: it was emptied to a written canvas and every
// element added since was written too (a copied stock button or a game image brings its stock row).
bool   from_scratch(const model::Document&, u64 shown);
// Shown once above the shapes in the New screen chooser, and given to the assistant with a blank screen it makes and with each
// element it describes on one: the game has not yet loaded a canvas this editor writes (W7-SCREENS' game probe).
// Delete it here when the probe passes; every use goes with it.
inline constexpr std::string_view kBlankScreenUnconfirmed = "New screens haven't been tried in the game yet.";
// kBlankScreenUnconfirmed for the assistant's results; "" under Mutant::BlankNoteDropped.
std::string_view blank_screen_note();
// The name an added element was given ("score"), for labels; "" for an element of the game's, known only by its key.
// A script's screen argument takes either: the name hashes to the key.
std::string given_name(const model::Document&, u64 shown, u64 element);
// What an element is called wherever it is listed or picked (the mode page, the assistant): the name it was added
// with, else the game's own name, else its key, said to be one. `element` is as gamemode::ScreenText carries it.
struct ElementLabel {
    std::string name;
    u64         sym{};      // the element's name symbol
    bool        is_key{};   // no name is known: shown() names sym
    std::string shown() const;
};
ElementLabel element_label(const model::Document&, u64 shown, u64 element);
// The labels of one screen object's elements: which canvas each of its components shows is read once.
class ElementNames {
public:
    ElementNames(const model::Document&, const model::Actor& screen);
    ElementLabel of(u64 component, u64 element) const;   // component: its instance name; element: its symbol

private:
    const model::Document*                   doc_;
    std::vector<std::pair<u64, u64>>         shown_;   // (component instance name, the canvas it shows)
};

}  // namespace echo::ui::screen_edits
