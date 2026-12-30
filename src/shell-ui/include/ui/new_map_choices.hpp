#pragma once
// File > New Map's blank levels (UIX1): one choice per game mode, each with two starts, the stock level's room
// or an open floor. Every blank template (map_templates' recipes) is one (kind, start) pair.
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo_contracts.hpp>
#include <ui/map_templates.hpp>
#include <ui/user_templates.hpp>

namespace echo::ui {

enum class BlankStart : u8 { Room, OpenFloor };

struct BlankKind {
    std::string_view label;        // "Combat: capture point"
    std::string_view room;         // the template that keeps the source's shell, in a room
    std::string_view open_floor;   // the true blank (TemplateRecipe::core_shell)
};
std::span<const BlankKind> blank_kinds() noexcept;

std::string_view blank_start_label(BlankStart) noexcept;
std::string_view blank_start_tip(BlankStart) noexcept;
std::string_view blank_template_key(const BlankKind&, BlankStart) noexcept;

struct BlankPath {
    std::size_t kind{};
    BlankStart  start{};
};
// Where the dialog offers `template_key`, nullopt when no kind names it.
std::optional<BlankPath> blank_path_of(std::string_view template_key, std::span<const BlankKind> kinds = blank_kinds());

// Empty when `kinds` offers every recipe exactly once, a kind's two templates run one mode, and the open floor
// is the recipe's core shell; otherwise one line per problem.
std::vector<std::string> blank_kind_problems(std::span<const BlankKind> kinds, std::span<const TemplateRecipe> recipes);


// "What do you want to make?" (UX-13): one tile per thing a person can start from, by its plain name. Blanks are
// the from-scratch open floors only; a room cut from a game level is a copy of that level, not a blank (design decision).
enum class NewMapTileKind : u8 { Blank, Starter, Mine };
struct NewMapTile {
    NewMapTileKind kind{};
    std::string    title;         // "Arena", "Starter arena", "Night shift"
    std::string    key;           // the template key (Blank, Starter) or the user template's name (Mine)
    std::string    detail;        // one plain sentence under the title
    std::string    unavailable;   // why it cannot be picked; empty when it can
};
// `refusal` says why a template cannot be used ("" when it can). Blanks in blank_kinds() order, then the starters,
// then the user's own templates newest first.
std::vector<NewMapTile> new_map_tiles(std::span<const MapTemplate> blanks, std::span<const MapTemplate> starters,
                                      std::span<const UserTemplate> mine,
                                      const std::function<std::string(const MapTemplate&)>& refusal);
std::size_t count_tiles(std::span<const NewMapTile>, NewMapTileKind);

// The words a tile must never show; they live under "More options". The first one found in `text`, or "".
std::string_view engine_word_in(std::string_view text) noexcept;
// The rows "More options (n)" folds: game mode, parent level and where it loads; then, when it loads inside another
// level, what it replaces and how; the copy's suffix; and the no-loader name of a combat sub-mode.
std::size_t more_options_count(bool hosted, bool in_custom_copy, bool has_submode) noexcept;

// The wizard's templates by the page that offers them: the from-scratch blanks (open floors) and the starters on the
// Blank page; the rooms, which keep a game level's walls, under "Copy of a game level" (design decision).
struct NewMapTemplates {
    std::vector<MapTemplate> blanks, starters, rooms;
};
bool            is_room_template(const MapTemplate&);
NewMapTemplates sort_new_map_templates(std::span<const MapTemplate>);

// A new map's name check: a stock level's name is accepted with the one Info S0's project_menu shows (design decision).
Status new_map_name_notice(std::string_view map_name, bool is_stock_level);
// The name a typed map name gets: unchanged when it is a map name, else the nearest one (kfclvl::to_map_name), or
// my_map when nothing usable was typed. A change adds one UI.NEW.MAP_NAME Info to `notices` saying what it became
// (an invalid typed name is healed, never refused).
std::string heal_new_map_name(std::string_view typed, Status& notices);

enum class NewMapMutant : u8 { None, HideMine, StockCheckbox, RoomAsBlank, NameRefuses };
inline NewMapMutant g_newmap_mutant = NewMapMutant::None;

}  // namespace echo::ui
