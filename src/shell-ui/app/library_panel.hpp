#pragma once
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include <imgui.h>

#include <echo_contracts.hpp>
#include <ui/picture_panel.hpp>
#include <ui/prop_shelf.hpp>

namespace echo::shell {

struct Shell;
struct PictureSource;   // object_picture.hpp

// The Library's tabs, in order; the old Content, Assets and ProjectMaterials ids alias to them in the new frame.
// Prefabs sits before Count so no stored tab value shifts; it is drawn right after Kits.
enum class LibraryTab : u8 { Props, Kits, Effects, Imported, Materials, Prefabs, Count };

// The existing panel bodies. The classic panels and the Library's tabs both draw them.
void draw_content_body(Shell&, LibraryTab);   // Props, Kits or Effects
void draw_assets_body(Shell&);
void draw_project_materials_body(Shell&);
// The Content panel's light and screen strips; Add › Content strips draws them too.
void draw_content_light_strip(Shell&);
void draw_content_screen_strip(Shell&);
// Classic: the Content panel switches to Props, Kits or Effects.
void set_content_tab(LibraryTab);

// New frame: the Library at `tab`. Classic: the old panel that holds it.
void show_library(Shell&, LibraryTab);

struct LibraryStats {
    int        frame{-1};        // the ImGui frame the body last drew in
    LibraryTab tab{};
    float      body_height{};    // what the tab body laid out; 0 means it drew nothing
    u64        allocations{};    // heap allocations inside the body that frame
};

// ---- For the new Library part (library_part.cpp): what the old panels list and place, without their widgets.

struct TilePicture {
    ImTextureID texture{};   // none: being made, or nothing to picture
    ImVec2      uv0, uv1;
};
struct StockTile {
    std::string_view name;
    std::string_view detail;   // the level a prop is from; what a set is
    std::string_view key;      // a set's
    std::string_view objective;   // the only kind of match a set does something in; empty when it isn't tied to one
};

// content_panel.cpp: props, ready-made sets, effects and lights. Between the two frame calls the pictures asked for are
// made first; waiting() says why there is nothing yet, "" when the props are listed.
void        stock_tiles_begin(Shell&);
void        stock_tiles_end();
const char* stock_tiles_waiting();
struct PropListing {
    std::size_t   entry{};   // what the other prop calls take
    std::string   name;      // no other prop has it
    std::string   engine;    // the game's name; empty when it is not known
    ui::PropGroup group{};
};
const std::vector<PropListing>& prop_listings(Shell&);   // each model once, in the order the Library shows them
std::size_t prop_lists_taken();                          // moves when the list of props is replaced; 0: not read yet
u64         prop_model(std::size_t entry);               // the model it draws, or the object it is a copy of
std::string_view prop_level(std::size_t entry);          // the level it is from: the open one when that has it
std::string_view set_tile_level(std::size_t);
TilePicture prop_tile_picture(std::size_t entry);
std::unordered_set<u64> starred_models(Shell&);          // by prop_model
void                    star_prop(Shell&, std::size_t entry, bool on);
std::vector<std::size_t> recent_props(Shell&);           // the entries placed last, newest first
std::size_t set_tile_count();
StockTile   set_tile(std::size_t);
TilePicture set_tile_picture(std::size_t);
void        reread_sets();   // one was saved, added or deleted
bool        place_prop_tile(Shell&, std::size_t, ImVec2 viewport_pixel);
bool        place_set_tile(Shell&, std::size_t, Vec3 point);
void        place_effect_tile(Shell&, u64 effect, Vec3 point);

// assets_panel.cpp: the map's imported models.
std::vector<std::string> model_tiles(Shell&);
std::optional<ui::PictureSpot> picture_spot_at(const Shell&, ImVec2 viewport_pixel);   // none on the sky
// A picture hangs flat at `spot`; any other model stands at `point`, and so does a picture without a spot.
void                     place_model_tile(Shell&, const std::string& name, Vec3 point, const std::optional<ui::PictureSpot>& spot, bool with_lights);
void                     reread_model(Shell&, const std::string& name);   // its file again
void                     remove_model(Shell&, const std::string& name);
struct ModelFile {
    bool known{};   // it came from a file
    bool missing{}, busy{}, auto_reimport{};
    bool lights{};   // it brought lights along, or an older version of the editor didn't note whether it did
};
ModelFile model_file(Shell&, const std::string& name);
void      set_model_auto_reimport(Shell&, const std::string& name, bool);
bool      locate_model(Shell&, const std::string& name);   // asks where the file is now and reads it; false: nothing picked

// material_list.cpp: the map's own and imported materials.
struct MaterialTile {
    ResourceId       id{};
    std::string_view name;
    u32              users{};
};
void        material_tiles_begin(Shell&);
std::size_t material_tile_count();
MaterialTile material_tile(std::size_t);
TilePicture material_tile_picture(Shell&, std::size_t);
void        material_tile_menu(Shell&, std::size_t);   // the items of its right-click menu

// library_part.cpp: a material or picture tile dragged over an object's row in Scene. Call it inside the row's
// BeginDragDropTarget; true: the tile is taken, and the target is ended.
bool accept_look_tile(Shell&, ActorId, const std::string& name);
// The tile let go on a part's material of `object`: `wear` gets its material and says whether the part took it, `show`
// its picture. At most one undo step; a message when the tile is neither.
void drop_look_tile(Shell&, ActorId object, const std::function<bool(ResourceId)>& wear, const std::function<void(PictureSource)>& show);

// library_panel.cpp
void share_set_file(Shell&, const std::string& key, const std::string& title);   // asks where to write it
void share_piece_file(Shell&, const std::filesystem::path& piece);   // a saved piece's folder; says first what the file can't hold
void draw_shared_parts(Shell&);   // a button: the game's sets and the saved moving objects, to use, save, send or open as files
void open_set_file(Shell&, const std::filesystem::path& file = {});             // a set or behaviour somebody shared; no file: asks for it
// --selftest-add: while held the kit shelf's read is not committed; holding a committed shelf reads it again.
void hold_kit_shelf(bool held);

}  // namespace echo::shell
