#pragma once
// The rows of the Scene list: folders first, then everything in no folder by kind. No ImGui and no document in it, so
// the rules of folding, search and Shift ranges are tested without either.
#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <echo/foundation/primitives.hpp>

namespace echo::ui {

enum class SceneKind : u8 { Gameplay, Props, Lights, Screens, Sounds, Effects, Scripts, Helpers, BakeHelpers, Count };
inline constexpr std::size_t kSceneKindCount = static_cast<std::size_t>(SceneKind::Count);
inline constexpr std::array<const char*, kSceneKindCount> kSceneKindNames{"Gameplay", "Props", "Lights", "Screens", "Sounds", "Effects", "Scripts", "Helpers",
                                                                             "Extra lights for baking"};

inline constexpr u32 kNoFolder = ~0u;
inline constexpr u32 kAlikeRows = 4;     // as many of one name in a row become one row with a count
inline constexpr u32 kFewMatches = 40;   // a search with no more shows each match, also inside such a row

enum class SceneItemType : u8 { Object, Light, Script };
struct SceneItem {
    std::string_view name;    // both names are read while the rows are built, not kept
    std::string_view also;    // the engine's name: searched, not shown
    std::string_view scripts; // the names of the scripts on it, searched too
    SceneItemType    type{};
    SceneKind        kind{};
    u32              index{};             // the caller's: which object, light or script
    u32              folder{kNoFolder};   // an index into the folders
    u32              alike{};             // equal for names that differ only in their number; the items are in that order
    bool             found{};             // the search keeps it whatever its name is: it draws a material that matches
    bool             left_out{};          // the caller's filter hides it: no row, no count, and an empty group has none either
};

// Why a search shows an item: the first typed word its name lacks was found there. Group is the header above it.
enum class SceneMatch : u8 { Name, Group, Kind, GameName, Script, Material };

struct SceneRow {
    enum class Type : u8 { Folder, Kind, Alike, Item } type{};
    u32  value{};   // the folder, the SceneKind or the item (Alike: its first one)
    u32  count{};   // a header's items, those a search hides not counted
    bool open{};
    bool inner{};   // an item under an Alike row
    u32  first{};   // Alike: where its items start in SceneRows::shown
    SceneMatch why{};   // an item's; Alike: its first one's
    bool operator==(const SceneRow&) const = default;
};
struct SceneRows {
    std::vector<SceneRow> rows;
    std::vector<u32>      shown;   // the items in the order of the list, those in closed groups included
};

// What the user opened. A group nobody touched is closed.
struct SceneFolds {
    std::unordered_set<std::string>   folders;   // by name
    std::array<bool, kSceneKindCount> kinds{};
    std::unordered_set<std::string>   alike;     // alike_key()
};
std::string alike_key(const SceneItem&, std::span<const std::string> folders);

inline const std::array<std::string, kSceneKindCount> kNoKindWords{};

// The order names are listed in, letters without case and numbers by value, and for each name the group it is alike with.
struct NameOrder {
    std::vector<u32> order;   // indices into the names
    std::vector<u32> alike;   // per name
};
NameOrder order_names(std::span<const std::string> names);

// Every word of `search` must be in an item's names, in those of its scripts, or in the name of its folder or kind. A search
// shows its matches with every folder and kind open and no empty one; without one, every folder and every kind the user can
// fill has its row. `kind_words`: other words for each kind ("kiosk" for Screens), which count for a kind no item of which
// was found otherwise.
void build_scene_rows(std::span<const SceneItem>, std::span<const std::string> folders, const SceneFolds&, std::string_view search,
                      SceneRows& out, std::span<const std::string, kSceneKindCount> kind_words = kNoKindWords);

bool text_has_words(std::string_view text, std::string_view words);   // ignoring case

// The items from one row to another, both included and either way round, over folder and kind headers. Empty when a
// row is not an item's.
std::vector<u32> scene_range(std::span<const SceneRow>, std::size_t from, std::size_t to);

}  // namespace echo::ui
