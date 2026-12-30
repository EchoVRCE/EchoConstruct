// The Library: one row of kinds, then tiles to drag into the map or click and place.
#include "library_part.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>
#include <echo/codecs/emitters.hpp>
#include <echo/document-model/minted_name.hpp>
#include <echo/importers/effect_catalog.hpp>
#include <echo/importers/palette_index.hpp>
#include <ui/asset_refs.hpp>
#include <ui/audio_parts.hpp>
#include <ui/content_preview.hpp>
#include <ui/gated_insert.hpp>
#include <ui/generated_content.hpp>
#include <ui/kit_catalog.hpp>
#include <ui/material_api.hpp>
#include <ui/name_rank.hpp>
#include <ui/own_piece.hpp>
#include <ui/particle_parts.hpp>
#include <ui/probe_fit.hpp>
#include <ui/prop_favourites.hpp>
#include <ui/prop_shelf.hpp>
#include <ui/quest_badges.hpp>
#include <ui/scene_groups.hpp>
#include <ui/scene_rows.hpp>
#include <ui/share_files.hpp>
#include <ui/shell_layout.hpp>
#include <ui/ux6_parts.hpp>
#include <ui/volume_kinds.hpp>

#include "add_catalog.hpp"
#include "add_popup.hpp"
#include "commands.hpp"
#include "gizmo_overlay.hpp"
#include "hierarchy_state.hpp"
#include "import_window.hpp"
#include "library_panel.hpp"
#include "material_drop.hpp"
#include "object_picture.hpp"
#include "object_templates.hpp"
#include "panels.hpp"
#include "prefab_ui.hpp"
#include "scene_part.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "viewport_tools.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

enum class Kind : u8 { Props, Shapes, Lights, Gameplay, Screens, Scripts, Sounds, Effects, Materials, Mine, Count };
struct KindInfo {
    const char* key;
    const char* label;
};
constexpr std::array<KindInfo, static_cast<std::size_t>(Kind::Count)> kKinds{{
    {"props", "Props"}, {"shapes", "Shapes"}, {"lights", "Lights"}, {"gameplay", "Gameplay"}, {"screens", "Screens"},
    {"scripts", "Scripts"}, {"sounds", "Sounds"}, {"effects", "Effects"}, {"materials", "Materials"}, {"mine", "Mine"},
}};

// What a tile places. The top byte of its key; the rest is the index in that source.
enum class Source : u8 { Prop, Set, Add, Row, Script, Sound, Effect, Material, Model, Object, Zone, Kiosk, LightVolume, Piece };
constexpr u64    tile_key(Source source, std::size_t index) { return u64{static_cast<u8>(source)} << 56 | index; }
constexpr Source source_of(u64 key) { return static_cast<Source>(key >> 56); }
constexpr std::size_t index_of(u64 key) { return static_cast<std::size_t>(key & 0x00ff'ffff'ffff'ffffull); }

struct Tile {
    u64           key{};
    std::string   name;
    std::string   tip;
    const char*   icon{};
    std::string   engine{};   // the game's own name, for search and the tooltip
    ui::PropGroup group{};    // a prop's
    bool          starred{};
    std::string   warning{};   // what isn't known to work about it
    std::string   match{};     // with a warning: the kind of match it is for
    bool          with_lights{};   // a model's: place the lights in its file too
    std::string   lines[2]{};   // the name as drawn, for lines this wide
    float         lines_width{};
};

struct AddTile {
    AddItem     item;
    const char* name;
    const char* icon;
};
constexpr AddTile kLights[] = {
    {AddItem::PointLight, "Lamp", ICON_LC_LIGHTBULB},
    {AddItem::SpotLight, "Spotlight", ICON_LC_FLASHLIGHT},
    {AddItem::SunLight, "Sun", ICON_LC_SUN},
    {AddItem::LightStrip, "Light strip", ICON_LC_LIGHTBULB},
    {AddItem::ReflectionProbe, "Reflection point", ICON_LC_APERTURE},
};
constexpr AddTile kInvisibleShapes[] = {
    {AddItem::SmoothingBox, "Invisible block", ICON_LC_BOX},
    {AddItem::SmoothingPanel, "Invisible wall", ICON_LC_SQUARE},
};
constexpr AddTile kGameplay[] = {
    {AddItem::SpawnBlue, "Blue spawn", ICON_LC_MAP_PIN},
    {AddItem::SpawnOrange, "Orange spawn", ICON_LC_MAP_PIN},
    {AddItem::Goal, "Goal", ICON_LC_GOAL},
    {AddItem::TriggerVolume, "Trigger zone", ICON_LC_BOX},
    {AddItem::KillVolume, "Kill zone", ICON_LC_SKULL},
    {AddItem::Teleport, "Teleport", ICON_LC_MAP_PIN},
    {AddItem::Checkpoint, "Checkpoint", ICON_LC_FLAG_TRIANGLE_RIGHT},
    {AddItem::CapturePoint, "Capture point", ICON_LC_FLAG},
    {AddItem::PayloadCart, "Cart and track", ICON_LC_ROUTE},
    {AddItem::TrackPoint, "Track point", ICON_LC_GIT_COMMIT_HORIZONTAL},
    {AddItem::LaunchTubes, "Launch tubes", ICON_LC_ROCKET},
    {AddItem::LaunchTubeSingle, "One launch tube", ICON_LC_ROCKET},
    {AddItem::SlidingDoor, "Sliding door", ICON_LC_DOOR_OPEN},
    {AddItem::SpawnSocial, "Lobby spawn", ICON_LC_MAP_PIN},
    {AddItem::SpawnSpectators, "Spectator spawn", ICON_LC_MAP_PIN},
    {AddItem::CullingZone, "Visibility zone", ICON_LC_SCAN_EYE},
};
constexpr AddTile kScreens[] = {
    {AddItem::NewScreen, "Blank screen", ICON_LC_MONITOR},
    {AddItem::Button, "Button to press", ICON_LC_MOUSE_POINTER_CLICK},
    {AddItem::ScreenStrip, "Screen strip", ICON_LC_MONITOR},
};
constexpr AddTile kSounds[] = {
    {AddItem::ReverbZone, "Echo area", ICON_LC_WAVES},
    {AddItem::SoundPoint, "Sound for scripts", ICON_LC_SPEAKER},
};
constexpr AddTile kEffects[] = {{AddItem::Decal, "Decal", ICON_LC_STAMP}};

// The kinds of volume_kinds.tsv that have no tile above.
struct ZoneTile {
    std::string_view key;
    const char*      name;
    const char*      icon;
    bool             arena{true};
    bool             lobby{true};
};
constexpr ZoneTile kZones[] = {
    {"out_of_bounds_respawn", "Respawn zone", ICON_LC_SKULL},
    {"out_of_bounds_return", "Send-back zone", ICON_LC_MAP_PIN},
    {"disc_reset", "Disc reset zone", ICON_LC_DISC},
    {"push", "Push zone", ICON_LC_WIND},
    {"push_path", "Push path", ICON_LC_ROUTE},
    {"player_gravity", "Gravity for players", ICON_LC_ARROW_DOWN},
    {"object_gravity", "Gravity for the disc and props", ICON_LC_ARROW_DOWN},
    {"land_zone_arena", "Arena body zone", ICON_LC_PLANE_LANDING, true, false},
    {"land_zone_combat", "Combat body zone", ICON_LC_PLANE_LANDING, false, false},
};

bool fits_map(const ZoneTile& zone, std::string_view family) { return family == "arena" ? zone.arena : family == "social" ? zone.lobby : true; }

const ui::volumes::VolumeKind* zone_kind(const ZoneTile& zone) {
    const auto& kinds = ui::volumes::volume_kinds();
    const auto  found = std::ranges::find(kinds, zone.key, &ui::volumes::VolumeKind::key);
    return found == kinds.end() ? nullptr : &*found;
}

// Which props are shown: all, those in the map, the starred ones, the ones placed last, or one group.
constexpr int kAllProps = 0, kPropsInMap = 1, kStarredProps = 2, kLastProps = 3, kFirstGroup = 4;
constexpr int kPropFilters = kFirstGroup + static_cast<int>(ui::PropGroup::SmallParts);   // the small parts are the fold at the end

// What Mine shows: tiles of everything, the table of model files, every set, or what makes an object move.
enum class OwnView : int { Tiles, Files, Sets, Moving, Count };
constexpr std::array<const char*, static_cast<std::size_t>(OwnView::Count)> kOwnViews{"Everything", "Models and files", "Sets", "Moving objects"};

constexpr std::array<const char*, 3> kLevelScopes{"All levels", "This level", "Other levels"};   // by ui::LevelScope

struct Library {
    Kind                kind{Kind::Props};
    int                 filter{kAllProps};
    OwnView             own_view{OwnView::Tiles};
    ui::LevelScope      from{ui::LevelScope::All};
    bool                small_open{};
    bool                to_top{};   // another list: show its start
    std::string         search;
    bool                focus_search{};
    std::vector<Tile>   tiles;   // of `kind`, matching `search`
    std::string         elsewhere;      // nothing here has the name searched for: the kinds that do
    std::vector<Tile>   used_last;      // the props placed last, in the row above all props
    std::size_t         small_from{};   // the tiles from here on are small parts
    std::tuple<Kind, int, std::string, u64, u64, u64> built_for{Kind::Count, 0, {}, 0, 0, 0};
    std::optional<Tile> armed;
    std::optional<std::vector<ui::SavedPiece>> pieces;   // empty: read them again
    u64                 pieces_read{}, pieces_revision{};
};
Library g_library;

const std::vector<ui::SavedPiece>& saved_pieces() {
    if (!g_library.pieces || g_library.pieces_revision != ui::own_pieces_revision()) {
        g_library.pieces_revision = ui::own_pieces_revision();
        g_library.pieces = ui::own_pieces();
        ++g_library.pieces_read;
    }
    return *g_library.pieces;
}

std::optional<Tile> g_dragged;   // the tile kTilePayload names

struct LateDrop {
    Tile                   tile;
    ImVec2                 pixel;
    bool                   dragged{};   // else a click placed it
    std::optional<ActorId> object;      // on its row in Scene, not in the map
};
std::optional<LateDrop> g_late_drop;

// The game's own lists hold things nobody could name. Those stay out: the user never sees an id.
bool has_name(std::string_view label) { return !label.empty() && label.find("0x") == std::string_view::npos; }

void add_tiles(std::vector<Tile>& out, std::span<const AddTile> rows) {
    for (const AddTile& row : rows) out.push_back({tile_key(Source::Add, static_cast<std::size_t>(row.item)), row.name, {}, row.icon});
}

// "Crate", "Crate 2": two props of one name are different models.
void number_repeats(std::vector<Tile>& tiles) {
    std::unordered_map<std::string, u32> seen;
    for (Tile& tile : tiles) {
        const u32 n = ++seen[tile.name];
        if (n > 1) tile.name += " " + std::to_string(n);
    }
}

// A set file has no owner field; save_selection_as_kit's description is what tells the user's own from the game's.
// The second wording is that of older files.
bool own_set(const StockTile& set) { return set.detail.ends_with("with Save as my own piece.") || set.detail.ends_with("with Save selection as kit."); }

// Said on the tile and while placing, because a thing for another kind of match looks right in the map and then does nothing.
void warn_of_other_match(Tile& tile, std::string_view match, std::string_view family) {
    if (match.empty() || (family != "arena" && family != "social")) return;
    tile.match = match;
    tile.warning = "It works only in a " + tile.match + " match, as far as we know. "
                 + (family == "arena" ? "This map is for Arena, so it does nothing here." : "This map is a lobby, so it does nothing here.");
}

std::string_view match_of(const StockTile& set) {
    if (set.objective == "payload") return "Payload";
    if (set.objective == "capture_point") return "Capture point";
    return set.key == "combat_match" || set.key == "combat_weapons" ? "Combat" : "";
}

std::string_view match_of(AddItem item) {
    if (item == AddItem::PayloadCart || item == AddItem::TrackPoint) return "Payload";
    return item == AddItem::CapturePoint ? "Capture point" : "";
}

std::string_view match_of(const ObjectKind& kind) {
    static const std::unordered_map<u64, std::string_view> matches{
        {static_cast<u64>(codecs::system_of_type("CR15NetPayloadCRWin10")), "Payload"},
        {static_cast<u64>(codecs::system_of_type("CR15NetTrackMoverCRWin10")), "Payload"},
        {static_cast<u64>(codecs::system_of_type("CR15TrackPointCRWin10")), "Payload"},
        {static_cast<u64>(codecs::system_of_type("CR15NetCaptureVolumeCRWin10")), "Capture point"},
    };
    const auto found = matches.find(static_cast<u64>(kind.system));
    return found != matches.end() ? found->second : "";
}

// Every set, the game's and the user's.
std::vector<Tile> set_tiles(const Shell& s) {
    std::vector<Tile> out;
    const std::string family = ui::gamemode::request_family(s.controller);
    for (std::size_t i = 0; i < set_tile_count(); ++i) {
        const StockTile set = set_tile(i);
        out.push_back({tile_key(Source::Set, i), std::string(set.name), std::string(set.detail), ICON_LC_BLOCKS});
        warn_of_other_match(out.back(), match_of(set), family);
    }
    return out;
}

std::vector<Tile> tiles_of(Shell& s, Kind kind) {
    std::vector<Tile> out;
    switch (kind) {
        case Kind::Props: {
            const std::unordered_set<u64> starred = starred_models(s);
            for (const PropListing& prop : prop_listings(s))
                out.push_back({tile_key(Source::Prop, prop.entry), prop.name, {}, ICON_LC_PACKAGE, prop.engine, prop.group, starred.contains(prop_model(prop.entry))});
            std::ranges::stable_partition(out, &Tile::starred);
            break;
        }
        case Kind::Shapes: {
            const std::span<const AddRow> rows = registered_add_rows();
            for (std::size_t i = 0; i < rows.size(); ++i) {
                if (rows[i].key.starts_with("blockout.")) out.push_back({tile_key(Source::Row, i), add_row_label(rows[i]), {}, rows[i].icon.data()});
            }
            add_tiles(out, kInvisibleShapes);
            break;
        }
        case Kind::Lights:
            add_tiles(out, kLights);
            out.push_back({tile_key(Source::LightVolume, 0), "Glowing light beam", "Light you can see in the air, like a beam through dust.", ICON_LC_SPARKLES});
            break;
        case Kind::Gameplay: {
            add_tiles(out, kGameplay);
            const std::string family = ui::gamemode::request_family(s.controller);
            for (Tile& tile : out) warn_of_other_match(tile, match_of(static_cast<AddItem>(index_of(tile.key))), family);
            for (std::size_t i = 0; i < std::size(kZones); ++i) {
                if (const ui::volumes::VolumeKind* zone = zone_kind(kZones[i]); zone != nullptr && fits_map(kZones[i], family))
                    out.push_back({tile_key(Source::Zone, i), kZones[i].name, zone->description, kZones[i].icon});
            }
            const std::span<const ObjectKind> kinds = object_kinds();
            for (std::size_t i = 0; i < kinds.size(); ++i) {
                const ObjectKind& k = kinds[i];
                const bool listed = std::ranges::any_of(out, [&](const Tile& t) { return t.name == k.name; });
                if (!k.curated || k.needs_mesh || listed || !has_name(k.name)) continue;
                out.push_back({.key = tile_key(Source::Object, i), .name = k.name, .tip = k.description, .icon = ICON_LC_LAYOUT_TEMPLATE,
                               .warning = std::string(k.why_not_alone), .match = "Combat"});
                warn_of_other_match(out.back(), match_of(k), family);
            }
            // The game's own sets are working things like a door or a goal, not scenery.
            for (std::size_t i = 0; i < set_tile_count(); ++i) {
                const StockTile set = set_tile(i);
                if (own_set(set)) continue;
                out.push_back({tile_key(Source::Set, i), std::string(set.name) + " (set)", std::string(set.detail), ICON_LC_BLOCKS});
                warn_of_other_match(out.back(), match_of(set), family);
            }
            break;
        }
        case Kind::Screens:
            add_tiles(out, kScreens);
            for (std::size_t i = 0; i < library_kiosks(s).size(); ++i) {
                const persist::LibraryKiosk& kiosk = library_kiosks(s)[i];
                out.push_back({tile_key(Source::Kiosk, i), kiosk.kiosk.title, kiosk.note, kiosk.picture ? ICON_LC_IMAGE : ICON_LC_MONITOR});
            }
            number_repeats(out);
            break;
        case Kind::Scripts: {
            out.push_back({tile_key(Source::Script, 0), "Empty script", {}, ICON_LC_FILE_CODE});
            const std::span<const ScriptStarter> starters = script_starters(s);
            for (std::size_t i = 0; i < starters.size(); ++i)
                out.push_back({tile_key(Source::Script, i + 1), starters[i].name, starters[i].hint, starters[i].icon});
            break;
        }
        case Kind::Sounds: {
            add_tiles(out, kSounds);
            const std::shared_ptr<const ui::SoundEventCatalog> sounds = ui::sound_events();
            for (const ui::SoundEvent& e : sounds->events()) {
                if (!e.name.empty()) out.push_back({tile_key(Source::Sound, e.id), e.label, {}, ICON_LC_AUDIO_LINES});
            }
            break;
        }
        case Kind::Effects: {
            add_tiles(out, kEffects);
            if (const auto effects = ui::effect_catalog()) {
                const auto               all = effects->all();
                std::vector<std::string> engine;
                for (const importers::StockEffect& effect : all) engine.push_back(effect.label);
                std::vector<std::string> names = ui::distinct_prop_names(engine);
                for (std::size_t i = 0; i < all.size(); ++i) {
                    if (has_name(engine[i])) out.push_back({tile_key(Source::Effect, i), std::move(names[i]), {}, ICON_LC_SPARKLES, std::move(engine[i])});
                }
            }
            break;
        }
        case Kind::Materials:
            for (std::size_t i = 0; i < material_tile_count(); ++i)
                out.push_back({tile_key(Source::Material, i), std::string(material_tile(i).name), {}, ICON_LC_PALETTE});
            break;
        case Kind::Mine: {
            const std::vector<std::string> models = model_tiles(s);
            for (std::size_t i = 0; i < models.size(); ++i) out.push_back({tile_key(Source::Model, i), models[i], {}, ICON_LC_BOX});
            const std::vector<ui::SavedPiece>& pieces = saved_pieces();
            for (std::size_t i = 0; i < pieces.size(); ++i) out.push_back({tile_key(Source::Piece, i), pieces[i].title, {}, ICON_LC_BLOCKS});
            for (std::size_t i = 0; i < set_tile_count(); ++i) {
                const StockTile set = set_tile(i);
                if (own_set(set)) out.push_back({tile_key(Source::Set, i), std::string(set.name), {}, ICON_LC_BLOCKS});
            }
            break;
        }
        case Kind::Count: break;
    }
    return out;
}

// What the objects of the open map draw, as prop_model has it.
std::unordered_set<u64> models_in_map(const Shell& s) {
    std::unordered_set<u64> drawn;
    for (const model::Actor& actor : s.controller.document().actors) {
        drawn.insert(static_cast<u64>(actor.nodeid));
        for (const importers::DrawnModel& model : importers::drawn_models(actor)) drawn.insert(model.asset);
    }
    return drawn;
}

// The props placed last, newest first. Two entries can draw one model.
std::vector<Tile> props_placed_last(Shell& s, std::span<const Tile> props) {
    std::vector<Tile> out;
    for (const std::size_t entry : recent_props(s)) {
        const auto tile = std::ranges::find(props, prop_model(entry), [](const Tile& t) { return prop_model(index_of(t.key)); });
        if (tile != props.end() && std::ranges::find(out, tile->key, &Tile::key) == out.end()) out.push_back(*tile);
    }
    return out;
}

void keep_filtered_props(Shell& s, std::vector<Tile>& tiles) {
    if (g_library.filter == kPropsInMap) {
        const std::unordered_set<u64> here = models_in_map(s);
        std::erase_if(tiles, [&](const Tile& t) { return !here.contains(prop_model(index_of(t.key))); });
    } else if (g_library.filter == kStarredProps) {
        std::erase_if(tiles, [](const Tile& t) { return !t.starred; });
    } else if (g_library.filter == kLastProps) {
        tiles = props_placed_last(s, tiles);
    } else if (g_library.filter >= kFirstGroup) {
        const auto group = static_cast<ui::PropGroup>(g_library.filter - kFirstGroup);
        std::erase_if(tiles, [group](const Tile& t) { return t.group != group; });
    }
}

// The kinds that list the game's own things.
constexpr bool has_levels(Kind kind) { return kind == Kind::Props || kind == Kind::Gameplay || kind == Kind::Effects; }

// What the editor makes itself comes from no level.
bool comes_from(const Tile& tile, std::string_view open, ui::LevelScope from) {
    const std::size_t i = index_of(tile.key);
    switch (source_of(tile.key)) {
        case Source::Prop: return ui::in_level_scope(prop_level(i), open, from);
        case Source::Set: return ui::in_level_scope(set_tile_level(i), open, from);
        case Source::Effect: {
            const auto effects = ui::effect_catalog();
            return effects && i < effects->all().size() && std::ranges::any_of(effects->all()[i].levels, [&](const std::string& level) { return ui::in_level_scope(level, open, from); });
        }
        default: return false;
    }
}

template <class Found>
std::string found_elsewhere(Shell& s, const Found& found) {
    std::string kinds;
    for (std::size_t i = 0; i < kKinds.size(); ++i) {
        const Kind kind = static_cast<Kind>(i);
        if (kind != g_library.kind && std::ranges::any_of(tiles_of(s, kind), found)) kinds += (kinds.empty() ? "" : ", ") + std::string(kKinds[i].label);
    }
    return kinds.empty() ? std::string() : std::string("Nothing in ") + kKinds[static_cast<std::size_t>(g_library.kind)].label + " has that name. Look under: " + kinds + ".";
}

void refresh_tiles(Shell& s) {
    // Only the map's own things change with an edit; the game's lists change once, when they have been read.
    const bool in_map = g_library.kind == Kind::Props && g_library.filter == kPropsInMap;
    const bool of_map = g_library.kind == Kind::Materials || g_library.kind == Kind::Mine || g_library.kind == Kind::Gameplay || in_map;
    const u64  changes = of_map ? s.content_revision + 1 : u64{0};
    u64        size = 0;
    switch (g_library.kind) {
        case Kind::Gameplay: size = stock_census_generation(); break;
        case Kind::Sounds: size = ui::sound_events()->events().size(); break;
        case Kind::Effects: size = ui::effect_catalog() ? ui::effect_catalog()->all().size() : 0; break;
        case Kind::Scripts: size = script_starters(s).size(); break;
        case Kind::Mine:
            (void)saved_pieces();
            size = g_library.pieces_read;
            break;
        default: size = prop_lists_taken(); break;
    }
    u64 lists = set_tile_count();
    if (g_library.kind == Kind::Props) {
        (void)ui::library_lists(s.session().project_path());   // reads another project's stars, which moves the revision
        lists = ui::library_lists_revision() + (s.session().generation() << 32);
    }
    const int  view = g_library.kind == Kind::Mine ? static_cast<int>(g_library.own_view) : g_library.filter;
    const int  part = view * static_cast<int>(kLevelScopes.size()) + (has_levels(g_library.kind) ? static_cast<int>(g_library.from) : 0);
    const bool by_map = g_library.kind == Kind::Gameplay || g_library.kind == Kind::Mine;   // some things do nothing in this kind of map
    if (by_map || (has_levels(g_library.kind) && g_library.from != ui::LevelScope::All)) lists += s.session().generation() << 32;
    const auto key = std::tie(g_library.kind, part, g_library.search, size, lists, changes);
    if (key == g_library.built_for) return;
    g_library.to_top = std::tie(g_library.kind, part, g_library.search)
                       != std::tie(std::get<0>(g_library.built_for), std::get<1>(g_library.built_for), std::get<2>(g_library.built_for));
    g_library.built_for = key;
    g_library.tiles = g_library.kind == Kind::Mine && g_library.own_view == OwnView::Sets ? set_tiles(s) : tiles_of(s, g_library.kind);
    if (g_library.kind == Kind::Props) keep_filtered_props(s, g_library.tiles);
    if (has_levels(g_library.kind) && g_library.from != ui::LevelScope::All) {
        const std::string& open = s.session().settings().level_name;
        std::erase_if(g_library.tiles, [&](const Tile& t) { return !comes_from(t, open, g_library.from); });
    }
    g_library.elsewhere.clear();
    if (!g_library.search.empty()) {
        const auto found = [](const Tile& t) { return ui::text_has_words(t.name, g_library.search) || ui::text_has_words(t.engine, g_library.search); };
        std::erase_if(g_library.tiles, [&](const Tile& t) { return !found(t); });
        const bool narrowed = (g_library.kind == Kind::Props && g_library.filter != kAllProps) || (has_levels(g_library.kind) && g_library.from != ui::LevelScope::All);
        if (g_library.tiles.empty() && !narrowed) g_library.elsewhere = found_elsewhere(s, found);
    }
    g_library.used_last.clear();
    if (g_library.kind == Kind::Props && g_library.filter == kAllProps && g_library.search.empty()) {
        g_library.used_last = props_placed_last(s, g_library.tiles);
    }
    const bool folds_small = g_library.kind == Kind::Props && g_library.filter != kLastProps;
    const auto is_small = [folds_small](const Tile& t) { return folds_small && t.group == ui::PropGroup::SmallParts && !t.starred; };
    if (!g_library.search.empty()) {
        std::ranges::stable_sort(g_library.tiles, {}, [&](const Tile& t) {
            return std::pair(is_small(t), std::min(ui::name_rank(t.name, g_library.search), ui::name_rank(t.engine, g_library.search)));
        });
    }
    const auto small = std::ranges::find_if(g_library.tiles, is_small);
    g_library.small_from = static_cast<std::size_t>(small - g_library.tiles.begin());
}

TilePicture picture_of(Shell& s, const Tile& tile) {
    switch (source_of(tile.key)) {
        case Source::Prop: return prop_tile_picture(index_of(tile.key));
        case Source::Set: return set_tile_picture(index_of(tile.key));
        case Source::Material: return material_tile_picture(s, index_of(tile.key));
        default: return {};
    }
}

void report(Shell& s, const Status& status) {
    bool said = !status.ok();   // the first one is the note below; an error in the log would bring a second note
    for (const Diagnostic& d : status.diagnostics()) {
        log(s, d.severity == Severity::Blocking && !said ? LogLevel::Error : LogLevel::Info, d.message);
        said = false;
    }
    if (!status.ok() && !status.diagnostics().empty()) message(s, status.diagnostics().front().message);
}

bool is_material(const Tile& tile) { return source_of(tile.key) == Source::Material; }

std::optional<ResourceId> material_of_tile(Shell&, const Tile& tile) {
    const std::size_t i = index_of(tile.key);
    return i < material_tile_count() ? std::optional(material_tile(i).id) : std::nullopt;
}

// Everything selected that can take the material gets it on every part, as one undo step.
bool paint_selection(Shell& s, const Tile& tile) {
    const std::optional<ResourceId> id = material_of_tile(s, tile);
    if (!id) return false;
    const DroppedMaterial      material{0, *id};
    const std::vector<ActorId> actors(s.controller.selection().actors().begin(), s.controller.selection().actors().end());
    bool                       any = false, refused = false;
    std::size_t                locked = 0;
    ui::BatchScope             step(s.controller, "Material: " + tile.name, false);
    for (const ActorId actor : actors) {
        if (actor_locked(s, actor)) {
            ++locked;
            continue;
        }
        for (const DropChoice& part : drop_choices(s.controller, actor)) {
            const Status given = assign_dropped(s.controller, actor, part.slot, material);
            if (given.ok()) any = true;
            else report(s, given), refused = true;
        }
    }
    step.commit();
    if (locked > 0) message(s, locked == 1 ? "One object is locked and kept its material." : std::to_string(locked) + " objects are locked and kept their material.");
    else if (any) message(s, tile.name + (actors.size() == 1 ? " is on the picked object now." : " is on the picked objects now."));
    return any || refused || locked == actors.size();   // after a refusal, waiting for a click would only hide the reason
}

// A set of more than one object arrives in a folder of its own name, within the same undo step.
void place_set(Shell& s, const Tile& tile, Vec3 point) {
    std::unordered_set<u32> lights_before;
    for (const model::SceneLight& light : s.controller.document().lights) lights_before.insert(static_cast<u32>(light.id));
    if (!place_set_tile(s, index_of(tile.key), point)) return;
    const std::span<const ActorId> placed = s.controller.selection().actors();
    const std::vector<ActorId>     actors(placed.begin(), placed.end());
    std::vector<LightId>           lights;
    for (const model::SceneLight& light : s.controller.document().lights) {
        if (!lights_before.contains(static_cast<u32>(light.id))) lights.push_back(light.id);
    }
    if (actors.size() + lights.size() < 2) return;
    std::string                name = tile.name;
    if (name.ends_with(" (set)")) name.resize(name.size() - 6);
    const Result<std::string> folder = ui::make_folder(s.controller, actors, lights, name, true);
    if (!folder.ok()) report(s, Status(std::vector<Diagnostic>(folder.diagnostics().begin(), folder.diagnostics().end())));
}

// The game's kiosks and buttons are many objects that belong together: they arrive picked, in a folder, as a set does.
void gather_added(Shell& s, const std::unordered_set<u32>& before, const std::string& name) {
    std::vector<ActorId> added;
    for (const model::Actor& a : s.controller.document().actors)
        if (!before.contains(static_cast<u32>(a.id))) added.push_back(a.id);
    if (added.empty()) return;
    s.controller.select(added, ui::SelectMode::Replace);
    if (added.size() < 2) return;
    const Result<std::string> folder = ui::make_folder(s.controller, added, {}, name, true);
    if (!folder.ok()) report(s, Status(std::vector<Diagnostic>(folder.diagnostics().begin(), folder.diagnostics().end())));
}

std::optional<ActorId> object_under(const Shell& s, ImVec2 pixel) {
    const ViewportView& v = s.viewport;
    const auto          hit = s.renderer->pick(render::ray_through_pixel(v.camera, pixel.x, pixel.y, v.texture_width, v.texture_height));
    return hit && hit->actor != ActorId{} ? std::optional(hit->actor) : std::nullopt;
}

std::string why_not_placed(Shell& s, const Tile& tile) {
    if (source_of(tile.key) == Source::Zone) {
        const ui::volumes::VolumeKind* zone = zone_kind(kZones[index_of(tile.key)]);
        const bool lacks = zone != nullptr && volume_lacks_target(s, *zone);
        return lacks ? tile.name + " needs a disc or a loose object to act on. Add one to the map, or select a loose object, then click this again." : std::string();
    }
    const std::size_t i = index_of(tile.key);
    const char*       why = nullptr;
    if (source_of(tile.key) == Source::Add) why = add_disabled_reason(s, static_cast<AddItem>(i));
    else if (source_of(tile.key) == Source::Row && i < registered_add_rows().size()) why = registered_add_disabled_reason(s, registered_add_rows()[i]);
    return why != nullptr ? why : "";
}

void place(Shell& s, const Tile& tile, ImVec2 pixel) {
    if (!s.renderer) return;
    if (const std::string why = why_not_placed(s, tile); !why.empty()) return message(s, why);
    const std::size_t i = index_of(tile.key);
    const Vec3        point = viewport_surface_under(s, pixel.x, pixel.y);
    AddPlace          at{point};
    if (const std::optional<ui::SurfaceHit> hit = viewport_hit_at(s, pixel)) at.normal = hit->normal;
    switch (source_of(tile.key)) {
        case Source::Prop: place_prop_tile(s, i, pixel); break;
        case Source::Set: place_set(s, tile, point); break;
        case Source::Piece: {
            if (i >= saved_pieces().size()) {
                message(s, tile.name + " is no longer in the Library, so nothing was placed.");
                break;
            }
            const Result<ui::OwnPiece> piece = ui::read_piece(saved_pieces()[i].folder);
            if (!piece.has_value()) {
                report(s, Status(std::vector<Diagnostic>(piece.diagnostics().begin(), piece.diagnostics().end())));
                break;
            }
            const Status placed = s.controller.place_piece(piece.value(), point, "Place " + tile.name);
            report(s, placed);
            if (placed.ok() && !placed.diagnostics().empty()) message(s, placed.diagnostics().front().message);
            break;
        }
        case Source::Add: run_add(s, static_cast<AddItem>(i), at); break;
        case Source::Row:
            if (i < registered_add_rows().size()) run_registered_add(s, registered_add_rows()[i], at);
            break;
        case Source::Object:
            if (i < object_kinds().size()) request_from_template(s, object_kinds()[i].system, point);
            break;
        case Source::Zone: {
            const ui::volumes::VolumeKind* zone = i < std::size(kZones) ? zone_kind(kZones[i]) : nullptr;
            if (zone == nullptr) break;
            if (const std::string why = ui::volumes::not_offered_why(*zone); !why.empty()) message(s, why);
            else if (zone->base == ui::volumes::Base::Path || zone->starter == "fw_return_zone") start_volume_points(s, zone->key, at);
            else report(s, place_volume_here(s, *zone, at));
            break;
        }
        case Source::Kiosk:
            if (i < library_kiosks(s).size()) {
                std::unordered_set<u32> before;
                for (const model::Actor& a : s.controller.document().actors) before.insert(static_cast<u32>(a.id));
                Trs where;
                where.pos = point;
                report(s, s.controller.add_library_kiosk(library_kiosks(s)[i], where));
                gather_added(s, before, tile.name);
            }
            break;
        case Source::LightVolume: {
            const Result<u32> added = s.controller.add_volumetric_light(point);
            if (!added.has_value()) report(s, Status(std::vector<Diagnostic>(added.diagnostics().begin(), added.diagnostics().end())));
            break;
        }
        case Source::Model: place_model_tile(s, tile.name, point, picture_spot_at(s, pixel), tile.with_lights); break;
        case Source::Effect:
            if (const auto effects = ui::effect_catalog(); effects && i < effects->all().size()) place_effect_tile(s, effects->all()[i].name, point);
            break;
        case Source::Sound: {
            Trs where;
            where.pos = point;
            report(s, s.controller.add_ambient_sound(static_cast<u32>(i), where));
            break;
        }
        case Source::Script: {
            const std::optional<ActorId>         object = object_under(s, pixel);
            const std::span<const ScriptStarter> starters = script_starters(s);
            if (!object) message(s, "There is no object there. Click the object that should run it.");
            else create_script_for(s, object, i == 0 || i > starters.size() ? std::string() : starters[i - 1].key);
            break;
        }
        case Source::Material: {
            if (!object_at(s, pixel)) return message(s, tile.name + " is a material and there is no object here. Drop it on an object.");
            drop_material_at(s, dropped_material(s.controller, material_of_tile(s, tile)), pixel);
            break;
        }
    }
}

void disarm(Shell& s) {
    if (!g_library.armed) return;
    g_library.armed.reset();
    set_view_banner(s, {}, {}, nullptr);
}

void start_script(Shell& s, const Tile& tile, std::optional<ActorId> object) {
    const std::size_t                    i = index_of(tile.key);
    const std::span<const ScriptStarter> starters = script_starters(s);
    create_script_for(s, object, i == 0 || i > starters.size() ? std::string() : starters[i - 1].key);
}

void run_for_whole_map(Shell& s) {
    if (!g_library.armed) return;
    const Tile tile = *g_library.armed;
    disarm(s);
    start_script(s, tile, std::nullopt);
}

// None: the tile is no imported picture, nor the material of an imported model that shows one.
std::optional<PictureSource> picture_of_tile(const Shell& s, const Tile& tile) {
    if (source_of(tile.key) == Source::Model) return picture_of_import(s, tile.name);
    if (source_of(tile.key) != Source::Material || index_of(tile.key) >= material_tile_count()) return std::nullopt;
    const model::Resource* material = model::find_resource(s.controller.document(), material_tile(index_of(tile.key)).id);
    return material != nullptr ? picture_of_material(s, static_cast<u64>(material->name)) : std::nullopt;
}

// It shows a screen and has no material of its own a picture could go on.
bool only_a_screen(Shell& s, ActorId object) { return s.controller.prop_material_slots(object).empty() && screen_target(s, object).has_value(); }

// False when nothing selected can get it: then the tile waits for a click in the map.
bool put_picture_on_selected(Shell& s, const Tile& tile) {
    std::optional<PictureSource> picture = picture_of_tile(s, tile);
    if (!picture) return false;
    const std::span<const ActorId> selected = s.controller.selection().actors();
    std::vector<ActorId>           objects(selected.begin(), selected.end());
    std::erase_if(objects, [&](ActorId id) { return actor_locked(s, id) || wears(s, id, picture->material); });
    if (objects.empty()) return false;
    if (objects.size() == 1 && only_a_screen(s, objects.front())) {
        put_picture_on_screen(s, objects.front(), std::move(*picture));
        return true;
    }
    put_picture_on(s, std::move(objects), std::nullopt, std::move(*picture));
    return true;
}

struct PictureDrop {
    PictureSource picture;
    ObjectHit     on;
    Vec3          point;
    std::optional<ui::PictureSpot> spot;
    bool          with_lights{};
};

void put_on_object(Shell&, const PictureDrop&);

void hang_picture(Shell& s, const PictureDrop& drop) {
    const std::size_t steps = s.session().commands().undo_depth();
    place_model_tile(s, drop.picture.name, drop.point, drop.spot, drop.with_lights);
    if (s.session().commands().undo_depth() == steps) return;   // refused, and said so
    say_done(s, drop.picture.name + " hangs here now.", "Put it on the object instead", [drop](Shell& shell) { put_on_object(shell, drop); });
}

void put_on_object(Shell& s, const PictureDrop& drop) {
    PictureSource picture = drop.picture;
    picture.hang = [drop](Shell& shell) { hang_picture(shell, drop); };
    put_picture_on(s, {drop.on.actor}, drop.on.part, std::move(picture));
}

// A screen of its own has no model for object_at to hit: what a click there means finds it. False: no screen is there.
bool put_picture_on_screen_at(Shell& s, const Tile& tile, ImVec2 pixel) {
    if (!s.renderer || source_of(tile.key) != Source::Model) return false;
    std::optional<PictureSource>  picture = picture_of_tile(s, tile);
    const std::optional<ClickHit> hit = picture ? click_hit(s, pixel.x, pixel.y) : std::nullopt;
    if (!hit || !hit->on_screen) return false;
    if (hit->at.actor == ActorId{}) message(s, "That screen is in another level, read-only.");
    else put_picture_on_screen(s, hit->at.actor, std::move(*picture));
    return true;
}

// An imported picture dragged onto an object goes on what the maker added and hangs on what came with the level, with
// the other way offered. False: there is no object, or it is that picture itself.
bool drop_picture(Shell& s, const Tile& tile, ImVec2 pixel) {
    if (source_of(tile.key) != Source::Model) return false;
    std::optional<PictureSource>   picture = picture_of_tile(s, tile);
    const std::optional<ObjectHit> hit = picture ? object_at(s, pixel) : std::nullopt;
    if (!hit || hit->actor == ActorId{} || wears(s, hit->actor, picture->material)) return false;
    const PictureDrop drop{std::move(*picture), *hit, viewport_surface_under(s, pixel.x, pixel.y), picture_spot_at(s, pixel), tile.with_lights};
    if (ui::wears_dropped_picture(s.controller, hit->actor)) put_on_object(s, drop);
    else hang_picture(s, drop);
    return true;
}

void put_on_row(Shell& s, const Tile& tile, ActorId object) {
    if (source_of(tile.key) == Source::Script) return start_script(s, tile, object);
    if (actor_locked(s, object)) return message(s, "That object is locked. Unlock it first.");
    if (source_of(tile.key) == Source::Model) {
        std::optional<PictureSource> picture = picture_of_tile(s, tile);
        if (!picture) return message(s, tile.name + " is no longer in this map, so nothing changed.");
        if (wears(s, object, picture->material)) return message(s, "That object has this picture already.");
        if (only_a_screen(s, object)) return put_picture_on_screen(s, object, std::move(*picture));
        return put_picture_on(s, {object}, std::nullopt, std::move(*picture));
    }
    ui::BatchScope step(s.controller, "Material: " + tile.name, false);
    if (const std::optional<ResourceId> id = material_of_tile(s, tile)) drop_material_on(s, {object, std::nullopt}, {0, *id});
    step.commit();
}

void arm(Shell& s, const Tile& tile) {
    if (const std::string why = why_not_placed(s, tile); !why.empty()) return message(s, why);
    if (put_picture_on_selected(s, tile)) return;
    if (is_material(tile) && !s.controller.selection().actors().empty() && paint_selection(s, tile)) return;
    g_library.armed = tile;
    if (source_of(tile.key) == Source::Script) {
        set_view_banner(s, "Click the object that should run it.", "Run it for the whole map", run_for_whole_map);
    } else if (source_of(tile.key) == Source::Material) {
        set_view_banner(s, "Click the object that should get " + tile.name + ".", "Stop", disarm);
    } else {
        set_view_banner(s, "Click in the map to place " + tile.name + ". " + (tile.warning.empty() ? "Hold Shift to place more." : tile.warning), "Stop", disarm);
    }
}

void delete_piece(Shell& s, const std::string& key, const std::string& name) {
    if (const Status deleted = ui::delete_own_kit(key); !deleted.ok()) message(s, name + " could not be deleted. " + deleted.diagnostics().front().message);
    disarm(s);
    reread_sets();
}

void delete_saved_piece(Shell& s, const ui::SavedPiece& piece) {
    report(s, ui::delete_own_piece(piece));
    disarm(s);
    g_library.pieces.reset();
}

// Models no object uses, then the materials nothing wears, as one undo step.
void remove_unused(Shell& s) {
    ui::BatchScope step(s.controller, "Remove what isn't used", false);
    (void)s.controller.remove_unused_imports();   // its only refusal is that every model is used
    const Status materials = ui::delete_unused_materials(s.controller);
    const bool   nothing = step.empty();
    step.commit();
    if (!materials.ok()) return report(s, materials);
    message(s, nothing ? "Everything of yours is used in this map." : "Models and materials that nothing uses are gone from this map. Undo brings them back.");
}

void ask_delete_piece(Shell& s, const std::string& name, std::function<void(Shell&)> remove) {
    AskSpec question;
    question.title = "Delete " + name + "?";
    question.text = ui_text("library_part.delete_piece");
    question.yes = "Delete";
    question.danger = true;
    question.on_yes = [remove = std::move(remove)](Shell& shell, const std::string&) { remove(shell); };
    ask(s, std::move(question));
}

void own_tile_menu(Shell& s, const Tile& tile) {
    const Source source = source_of(tile.key);
    if (source == Source::Material) {
        if (index_of(tile.key) >= material_tile_count() || !ImGui::BeginPopupContextItem("##tile_menu")) return;
        material_tile_menu(s, index_of(tile.key));
        return ImGui::EndPopup();
    }
    if (source != Source::Model && source != Source::Piece && !(source == Source::Set && g_library.kind == Kind::Mine)) return;
    if (!ImGui::BeginPopupContextItem("##tile_menu")) return;
    if (source == Source::Model) {
        const ModelFile            file = model_file(s, tile.name);
        const std::vector<ActorId> users = ui::import_users(s.controller, tile.name);
        if (kit::MenuItem("Select what uses this", nullptr, false, kit::EnabledIf{!users.empty(), "why.model.not_used"})) s.controller.select(users, ui::SelectMode::Replace);
        if (file.known) {
            if (kit::MenuItem("Place with its lights", nullptr, false, kit::EnabledIf{file.lights, "why.model.no_lights"})) {
                Tile lit = tile;
                lit.with_lights = true;
                arm(s, lit);
            }
            if (kit::MenuItem("Read the file again", nullptr, false, file.busy ? kit::EnabledIf{false, "why.model.busy"} : kit::EnabledIf{!file.missing, "why.model.file_missing"}))
                reread_model(s, tile.name);
            if (kit::MenuItem("Read it again whenever it changes", nullptr, file.auto_reimport)) set_model_auto_reimport(s, tile.name, !file.auto_reimport);
            if (kit::MenuItem("Locate the file...")) locate_model(s, tile.name);
        }
        if (kit::MenuItem("Remove from this map")) remove_model(s, tile.name);
    } else if (source == Source::Piece) {
        const std::size_t i = index_of(tile.key);
        if (i < saved_pieces().size() && kit::MenuItem("Share as a file...")) share_piece_file(s, saved_pieces()[i].folder);
        if (i < saved_pieces().size() && kit::MenuItem("Delete..."))
            ask_delete_piece(s, tile.name, [piece = saved_pieces()[i]](Shell& shell) { delete_saved_piece(shell, piece); });
    } else {   // the game's, or a piece saved before pieces kept the user's own content
        const std::string key(set_tile(index_of(tile.key)).key);
        if (kit::MenuItem("Share as a file...")) share_set_file(s, key, tile.name);
        if (own_set(set_tile(index_of(tile.key))) && kit::MenuItem("Delete...")) ask_delete_piece(s, tile.name, [key, name = tile.name](Shell& shell) { delete_piece(shell, key, name); });
    }
    ImGui::EndPopup();
}

float tile_name_height() { return 2 * ImGui::GetTextLineHeight() + px(4); }

// The name on two lines. A longer one loses words from its middle: alike names differ at the end.
void lay_out_name(Tile& tile, float width) {
    if (tile.lines_width == width) return;
    tile.lines_width = width;
    ImFont*            font = ImGui::GetFont();
    const float        size = ImGui::GetFontSize();
    const ui::UserText shown = kit::text(tile.name.c_str());
    const char*        end = shown.c_str() + shown.view().size();
    const char*        wrap = font->CalcWordWrapPositionA(size / font->FontSize, shown.c_str(), end, width);
    tile.lines[0].assign(shown.c_str(), wrap);
    while (wrap < end && *wrap == ' ') ++wrap;
    std::string&      second = tile.lines[1].assign(wrap, end);
    const std::string rest = second;
    for (std::size_t from = 0; ImGui::CalcTextSize(second.c_str()).x > width && from < rest.size();) {
        const std::size_t space = rest.find(' ', from);
        from = space != std::string::npos ? space + 1 : from + 1;
        second = "..." + rest.substr(from);
    }
}

// View options > Quest dots, for the item just drawn. The names are those of quest_badges.cpp.
void quest_dot(const Tile& tile) {
    if (!ui::quest_dots_shown() || source_of(tile.key) != Source::Add) return;
    const AddItem item = static_cast<AddItem>(index_of(tile.key));
    if (item == AddItem::TriggerVolume) quest_badge_after_item("menu.gameplay.trigger_volume");
    if (item == AddItem::Teleport) quest_badge_after_item("menu.gameplay.teleport");
    if (item == AddItem::ReflectionProbe) quest_badge_after_item("menu.file.fit_probes");
}
void quest_dot(Kind kind) {
    if (kind == Kind::Scripts) quest_badge_after_item("command.mode_script");
    if (kind == Kind::Screens) quest_badge_after_item("command.mode_screens");
}

void draw_tile(Shell& s, Tile& tile, ImVec2 size) {
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float  picture_height = size.y - tile_name_height();
    const bool   on = g_library.armed && g_library.armed->key == tile.key;
    ImDrawList*  list = ImGui::GetWindowDrawList();
    const bool   pressed = ImGui::InvisibleButton("##tile", size);
    const bool   hovered = ImGui::IsItemHovered();
    const ImVec2 star{at.x + size.x - px(22), at.y + px(4)};
    const bool   can_star = source_of(tile.key) == Source::Prop;
    const bool   on_star = can_star && hovered && ImGui::IsMouseHoveringRect({star.x - px(2), at.y}, {at.x + size.x, at.y + px(24)});
    if (pressed && on_star) star_prop(s, index_of(tile.key), !tile.starred);
    else if (pressed) on ? disarm(s) : arm(s, tile);
    if (ImGui::BeginDragDropSource()) {
        g_dragged = tile;
        ImGui::SetDragDropPayload(kTilePayload, &tile.key, sizeof tile.key);
        kit::TextUnformatted(kit::text(tile.name.c_str()));
        if (!tile.warning.empty()) kit::TextUnformatted(kit::text(tile.warning.c_str()));
        ImGui::EndDragDropSource();
    } else if (on_star) {
        kit::SetTooltip(kit::format("%s", ui_text(tile.starred ? "library_part.unstar" : "library_part.star")));
    } else if (hovered) {
        std::string tip = tile.name;
        if (!tile.tip.empty()) tip += "\n" + tile.tip;
        if (!tile.warning.empty()) tip += "\n" + tile.warning;
        if (!tile.engine.empty()) tip += "\nThe game's name: " + tile.engine.substr(0, tile.engine.find('~'));
        kit::SetTooltip(kit::format("%s", tip.c_str()));
    }
    own_tile_menu(s, tile);

    const ImVec2 bottom{at.x + size.x, at.y + picture_height};
    list->AddRectFilled(at, bottom, ImGui::GetColorU32(hovered ? ImGuiCol_FrameBgHovered : ImGuiCol_FrameBg), px(4));
    if (const TilePicture picture = picture_of(s, tile); picture.texture) {
        // The square picture holds its object in the middle 4:3; a material's ball is whole.
        const float cut = source_of(tile.key) == Source::Material ? 0.f : (picture.uv1.y - picture.uv0.y) * (1.f - 1.f / ui::kPropPictureAspect) * 0.5f;
        list->AddImageRounded(picture.texture, at, bottom, {picture.uv0.x, picture.uv0.y + cut}, {picture.uv1.x, picture.uv1.y - cut}, IM_COL32_WHITE, px(4));
    } else {
        const ImVec2 icon = ImGui::CalcTextSize(tile.icon);
        list->AddText({at.x + (size.x - icon.x) * 0.5f, at.y + (picture_height - icon.y) * 0.5f}, ImGui::GetColorU32(ImGuiCol_TextDisabled), tile.icon);
    }
    if (tile.starred || (can_star && hovered)) {
        list->AddRectFilled({star.x - px(2), at.y + px(2)}, {at.x + size.x - px(2), at.y + px(24)}, IM_COL32(0, 0, 0, 140), px(4));
        list->AddText(star, tile.starred ? ImGui::GetColorU32(tok::warn) : IM_COL32_WHITE, ICON_LC_STAR);
    }
    if (on) list->AddRect(at, bottom, ImGui::GetColorU32(tok::accent), px(4), 0, px(2));
    lay_out_name(tile, size.x);
    if (!tile.warning.empty()) tile.lines[1] = "For " + tile.match;
    const ImU32 name_colour = ImGui::GetColorU32(ImGuiCol_Text);
    for (std::size_t line = 0; line < 2; ++line) {
        const std::string& words = tile.lines[line];
        list->AddText({at.x, bottom.y + px(2) + static_cast<float>(line) * ImGui::GetTextLineHeight()}, name_colour, words.data(), words.data() + words.size());
    }
    quest_dot(tile);
}

const char* empty_text(Shell& s) {
    if (!s.session().is_open()) return ui_text("library_part.no_map");
    // Once the props are listed, only their pictures are still made: then an empty list has another reason.
    if (g_library.kind == Kind::Props && prop_listings(s).empty() && *stock_tiles_waiting() != '\0') return stock_tiles_waiting();
    if (!g_library.elsewhere.empty()) return g_library.elsewhere.c_str();
    if (has_levels(g_library.kind) && g_library.from != ui::LevelScope::All) return ui_text("library_part.none_from_there");
    if (!g_library.search.empty()) return ui_text("library_part.no_match");
    if (g_library.kind == Kind::Props && g_library.filter == kPropsInMap) return ui_text("library_part.none_in_map");
    if (g_library.kind == Kind::Props && g_library.filter == kStarredProps) return ui_text("library_part.none_starred");
    if (g_library.kind == Kind::Props && g_library.filter == kLastProps) return ui_text("library_part.none_placed");
    if (g_library.kind == Kind::Mine) return ui_text("library_part.none_mine");
    if (g_library.kind == Kind::Materials) return ui_text("library_part.none_materials");
    return ui_text("library_part.reading");
}

void draw_tile_rows(Shell& s, const char* id, std::span<Tile> tiles, int most_rows = INT_MAX) {
    const float  gap = px(8);
    const ImVec2 size{px(104), px(78) + tile_name_height()};
    const int    columns = std::max(1, static_cast<int>((ImGui::GetContentRegionAvail().x + gap) / (size.x + gap)));
    const int    all = static_cast<int>(tiles.size());
    const int    count = all / columns < most_rows ? all : columns * most_rows;
    ImGui::PushID(id);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {gap, gap});
    ImGuiListClipper rows;
    rows.Begin((count + columns - 1) / columns, size.y + gap);
    while (rows.Step()) {
        for (int row = rows.DisplayStart; row < rows.DisplayEnd; ++row) {
            const ImVec2 left = ImGui::GetCursorScreenPos();
            for (int column = 0; column < columns && row * columns + column < count; ++column) {
                const int i = row * columns + column;
                ImGui::SetCursorScreenPos({left.x + static_cast<float>(column) * (size.x + gap), left.y});
                ImGui::PushID(i);
                draw_tile(s, tiles[static_cast<std::size_t>(i)], size);
                ImGui::PopID();
            }
            ImGui::SetCursorScreenPos({left.x, left.y + size.y + gap});
            ImGui::Dummy({0, 0});
        }
    }
    ImGui::PopStyleVar();
    ImGui::PopID();
}

void draw_tiles(Shell& s) {
    if (g_library.tiles.empty() || !s.session().is_open()) {
        empty_hint(ICON_LC_LIBRARY, empty_text(s));
        return;
    }
    if (g_library.kind == Kind::Props && *stock_tiles_waiting() != '\0') kit::TextDisabled(kit::text(stock_tiles_waiting()));
    if (g_library.kind == Kind::Props && !g_library.used_last.empty()) {
        kit::TextDisabled("Used last");
        draw_tile_rows(s, "used_last", g_library.used_last, 1);
        kit::TextDisabled("All props");
    }
    const std::span<Tile> tiles = g_library.tiles;
    draw_tile_rows(s, "tiles", tiles.first(g_library.small_from));
    const std::size_t small = tiles.size() - g_library.small_from;
    if (small == 0) return;
    // A search shows what it found, folded away or not.
    const bool searching = !g_library.search.empty();
    if (!searching) {
        const char* arrow = g_library.small_open ? ICON_LC_CHEVRON_DOWN : ICON_LC_CHEVRON_RIGHT;
        if (kit::Button(kit::format("%s  %s (%zu)###small_parts", arrow, ui::prop_group_label(ui::PropGroup::SmallParts), small), kit::Kind::Tertiary, kit::Size::Sm))
            g_library.small_open = !g_library.small_open;
    }
    if (searching || g_library.small_open) draw_tile_rows(s, "small", tiles.subspan(g_library.small_from));
}

ui::UserText prop_filter_label(int filter) {
    return ui::shown_text(filter == kAllProps ? "All" : filter == kPropsInMap ? "In this map" : filter == kStarredProps ? "Favourites" : filter == kLastProps ? "Used last"
                           : ui::prop_group_label(static_cast<ui::PropGroup>(filter - kFirstGroup)));
}

bool prop_filters_fit() {
    float width = px(2);
    for (int i = 0; i < kPropFilters; ++i) width += kit::SegmentWidth(prop_filter_label(i));
    return width <= ImGui::GetContentRegionAvail().x;
}

void draw_prop_filters() {
    kit::BeginSegmented("##prop_filters", kit::Size::Sm);
    for (int i = 0; i < kPropFilters; ++i) {
        if (kit::SegmentButton(prop_filter_label(i), g_library.filter == i)) g_library.filter = i;
    }
    kit::EndSegmented();
}

void draw_prop_filter_list() {
    std::vector<ui::UserText> labels;
    for (int i = 0; i < kPropFilters; ++i) labels.push_back(prop_filter_label(i));
    kit::Combo(kit::label("##prop_filter"), &g_library.filter, labels);
}

void draw_level_list() {
    std::vector<ui::UserText> labels;
    for (const char* scope : kLevelScopes) labels.push_back(ui::shown_text(scope));
    int from = static_cast<int>(g_library.from);
    if (kit::Combo(kit::label("##from_level"), &from, labels)) g_library.from = static_cast<ui::LevelScope>(from);
}

void draw_own_views() {
    kit::BeginSegmented("##own_views", kit::Size::Sm);
    for (std::size_t i = 0; i < kOwnViews.size(); ++i)
        if (kit::SegmentButton(ui::shown_text(kOwnViews[i]), static_cast<std::size_t>(g_library.own_view) == i)) g_library.own_view = static_cast<OwnView>(i);
    kit::EndSegmented();
}

ui::UserText more_label(const char* name) { return kit::format("%s  " ICON_LC_CHEVRON_DOWN "###more_kinds", name); }

// The kinds that don't fit are behind the last tab, which carries the name of the one that is open.
void draw_kind_tabs() {
    const float space = ImGui::GetContentRegionAvail().x - px(2);
    float       all = 0, more = kit::SegmentWidth(more_label("More"));
    for (const KindInfo& kind : kKinds) {
        all += kit::SegmentWidth(ui::shown_text(kind.label));
        more = std::max(more, kit::SegmentWidth(more_label(kind.label)));
    }
    std::size_t tabs = kKinds.size();
    if (all > space) {
        float used = more;
        for (tabs = 0; tabs < kKinds.size(); ++tabs) {
            used += kit::SegmentWidth(ui::shown_text(kKinds[tabs].label));
            if (used > space) break;
        }
    }
    const std::size_t open = static_cast<std::size_t>(g_library.kind);
    bool              show_more = false;
    kit::BeginSegmented("##kinds");
    for (std::size_t i = 0; i < tabs; ++i) {
        if (kit::SegmentButton(ui::shown_text(kKinds[i].label), open == i)) g_library.kind = static_cast<Kind>(i);
        quest_dot(static_cast<Kind>(i));
    }
    if (tabs < kKinds.size()) show_more = kit::SegmentButton(more_label(open >= tabs ? kKinds[open].label : "More"), open >= tabs);
    kit::EndSegmented();
    if (show_more) ImGui::OpenPopup("##kinds_menu");
    if (!ImGui::BeginPopup("##kinds_menu")) return;
    for (std::size_t i = tabs; i < kKinds.size(); ++i) {
        if (kit::MenuItem(ui::shown_text(kKinds[i].label), nullptr, open == i)) g_library.kind = static_cast<Kind>(i);
        quest_dot(static_cast<Kind>(i));
    }
    ImGui::EndPopup();
}

void draw_library_head(Shell& s) {
    const bool filter_list = g_library.kind == Kind::Props && !prop_filters_fit();
    draw_kind_tabs();
    static constexpr char import_label[] = ICON_LC_IMPORT "  Import";
    const float gap = px(8), filter_width = px(120);
    const bool  level_list = has_levels(g_library.kind);
    const float others = gap + kit::ButtonWidth(import_label, kit::Kind::Secondary, kit::Size::Sm) + (filter_list ? filter_width + gap : 0.f)
                         + (level_list ? filter_width + gap : 0.f);
    const float line = ImGui::GetContentRegionAvail().x;
    float       search_width = std::min(px(150), line - others);
    kit::SameLineIfFits(search_width + others);
    if (ImGui::GetCursorPosX() > ImGui::GetCursorStartPos().x) {
        ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), ImGui::GetContentRegionMax().x - search_width - others));
    } else {
        search_width = line - others;
    }
    if (filter_list) {
        ImGui::SetNextItemWidth(filter_width);
        draw_prop_filter_list();
        ImGui::SameLine(0.f, gap);
    }
    if (level_list) {
        ImGui::SetNextItemWidth(filter_width);
        draw_level_list();
        ImGui::SameLine(0.f, gap);
    }
    ImGui::SetNextItemWidth(search_width);
    if (g_library.focus_search) ImGui::SetKeyboardFocusHere();
    g_library.focus_search = false;
    // The kit's search box: a field would wait for Enter.
    static char typed[128];
    if (kit::SearchField("##library_search", typed, sizeof typed, "Search")) {
        if (g_library.search.empty()) g_library.filter = kAllProps;   // a search starts with everything
        g_library.search = typed;
    }
    ImGui::SameLine(0.f, gap);
    if (kit::Button(import_label, kit::Kind::Secondary, kit::Size::Sm, "library_part.import")) open_import(s);
}

void follow_request() {
    const std::optional<std::string> asked = take_library_request();
    if (!asked) return;
    const auto found = std::ranges::find(kKinds, *asked, [](const KindInfo& k) { return std::string_view(k.key); });
    if (found != kKinds.end()) g_library.kind = static_cast<Kind>(found - kKinds.begin());
    else g_library.focus_search = true;
}

void draw_own_buttons(Shell& s) {
    if (kit::Button(ICON_LC_FOLDER_OPEN "  Open a shared piece...", kit::Kind::Secondary, kit::Size::Sm, "library_part.open_piece")) open_set_file(s);
    if (g_library.own_view == OwnView::Tiles) {
        kit::SameLineIfFits(kit::ButtonWidth("Remove what isn't used", kit::Kind::Tertiary, kit::Size::Sm));
        if (kit::Button("Remove what isn't used", kit::Kind::Tertiary, kit::Size::Sm, "library_part.remove_unused")) remove_unused(s);
    } else {
        kit::SameLineIfFits(kit::ButtonWidth("Sets and moving objects...", kit::Kind::Tertiary, kit::Size::Sm));
        draw_shared_parts(s);
    }
}

void draw_tiles_child(Shell& s) {
    if (std::exchange(g_library.to_top, false)) ImGui::SetScrollY(0.f);
    if (!s.session().is_open()) return draw_tiles(s);
    if (g_library.kind == Kind::Mine) {
        if (g_library.own_view == OwnView::Files) return draw_assets_body(s);
        draw_own_buttons(s);
        if (g_library.own_view == OwnView::Moving) return draw_prefab_tab(s);
    }
    if (g_library.kind == Kind::Sounds && kit::Button(ICON_LC_AUDIO_LINES "  My sounds...", kit::Kind::Secondary, kit::Size::Sm, "library_part.my_sounds")) open_tool(s, "sounds");
    draw_tiles(s);
}

void draw_library_part(Shell& s) {
    follow_request();
    stock_tiles_begin(s);
    refresh_stock_census(s);
    if (!s.settings.corpus.empty()) ui::request_effect_catalog(s.settings.corpus);
    if (g_library.kind == Kind::Materials) material_tiles_begin(s);
    if (g_library.armed && (!s.session().is_open() || ImGui::IsKeyPressed(ImGuiKey_Escape))) disarm(s);
    draw_library_head(s);
    if (g_library.kind == Kind::Props && prop_filters_fit()) draw_prop_filters();
    if (s.session().is_open()) refresh_tiles(s);
    if (g_library.kind == Kind::Mine) draw_own_views();
    if (ImGui::BeginChild("##tiles")) draw_tiles_child(s);
    ImGui::EndChild();
    stock_tiles_end();
}

std::optional<Tile> find_tile(Shell& s, u64 key) {
    for (std::size_t kind = 0; kind < kKinds.size(); ++kind) {
        for (Tile& tile : tiles_of(s, static_cast<Kind>(kind))) {
            if (tile.key == key) return std::move(tile);
        }
    }
    return std::nullopt;
}

void library_search_rows(Shell& s, std::vector<SearchRow>& out) {
    if (!s.session().is_open()) return;
    for (std::size_t kind = 0; kind < kKinds.size(); ++kind) {
        for (Tile& tile : tiles_of(s, static_cast<Kind>(kind)))
            out.push_back({tile.icon, std::move(tile.name), std::string("Library > ") + kKinds[kind].label, place_tile, tile.key});
    }
}

const PartRegistration kLibraryPart(Part::Library, draw_library_part);
const SearchSource     kLibrarySearch(library_search_rows);

}  // namespace

bool library_placing() { return g_library.armed.has_value(); }

void place_tile(Shell& s, u64 key) {
    if (const std::optional<Tile> tile = find_tile(s, key)) arm(s, *tile);
}

void accept_library_drop(Shell& s) {
    const ImVec2 origin = ImGui::GetItemRectMin(), mouse = ImGui::GetIO().MousePos;
    const ImVec2 pixel{mouse.x - origin.x, mouse.y - origin.y};
    const bool   clicked = ImGui::IsItemClicked(ImGuiMouseButton_Left);
    if (ImGui::BeginDragDropTarget()) {
        if (ImGui::AcceptDragDropPayload(kTilePayload) != nullptr && g_dragged) g_late_drop = {*g_dragged, pixel, true};
        else accept_material_drop_target(s, pixel);
        ImGui::EndDragDropTarget();
        accept_asset_drop(s, origin);   // a row of Mine > Models and files
        return;
    }
    if (!clicked || !g_library.armed || !s.session().is_open()) return;
    g_late_drop = {*g_library.armed, pixel};
    if (!ImGui::GetIO().KeyShift) disarm(s);
}

bool accept_look_tile(Shell& s, ActorId object, const std::string& name) {
    if (!g_dragged || !(is_material(*g_dragged) || source_of(g_dragged->key) == Source::Script || picture_of_tile(s, *g_dragged))) return false;
    const ImGuiPayload* const payload = ImGui::AcceptDragDropPayload(kTilePayload, ImGuiDragDropFlags_AcceptBeforeDelivery | ImGuiDragDropFlags_AcceptNoPreviewTooltip);
    if (payload == nullptr) return false;
    const bool dropped = payload->IsDelivery();
    ImGui::EndDragDropTarget();   // inside it the hint would be see-through
    kit::SetTooltip(kit::format("Let go to put %s on %s", g_dragged->name.c_str(), name.c_str()));
    if (dropped) g_late_drop = {*g_dragged, {}, true, object};
    return true;
}

void drop_look_tile(Shell& s, ActorId object, const std::function<bool(ResourceId)>& wear, const std::function<void(PictureSource)>& show) {
    if (!g_dragged) return;
    const Tile                   tile = *g_dragged;
    std::optional<PictureSource> picture = picture_of_tile(s, tile);
    // As in drop_material_on: an imported model's own material stays with that model.
    if (picture && (source_of(tile.key) == Source::Model || !wears(s, object, picture->material))) return show(std::move(*picture));
    if (!is_material(tile)) return message(s, tile.name + " is no material and no picture, so it can't go here.");
    ui::BatchScope                  step(s.controller, "Material: " + tile.name, false);
    const std::optional<ResourceId> material = material_of_tile(s, tile);
    if (material && wear(*material)) step.commit();
    else step.rollback();
}

void run_late_drop(Shell& s) {
    const std::optional<LateDrop> drop = std::exchange(g_late_drop, std::nullopt);
    if (drop && s.session().is_open()) {
        if (drop->object) put_on_row(s, drop->tile, *drop->object);
        else if (!put_picture_on_screen_at(s, drop->tile, drop->pixel) && (!drop->dragged || !drop_picture(s, drop->tile, drop->pixel))) place(s, drop->tile, drop->pixel);
    }
    tick_object_picture(s);
}

void save_own_piece(Shell& s) {
    const auto& selected = s.controller.selection();
    const auto  piece = std::make_shared<const ui::OwnPiece>(ui::take_piece(s.controller, selected.actors(), selected.lights()));
    AskSpec question;
    question.title = "Save as my own piece";
    question.text = ui_text("library_part.save_piece");
    if (!piece->left_out.empty()) {
        constexpr std::size_t kShown = 8;
        question.text += std::string("\n\n") + ui_text("library_part.save_piece_without");
        for (std::size_t i = 0; i < std::min(kShown, piece->left_out.size()); ++i) question.text += "\n" + piece->left_out[i];
        if (piece->left_out.size() > kShown) question.text += "\nand " + std::to_string(piece->left_out.size() - kShown) + " more";
    }
    question.yes = piece->left_out.empty() ? "Save" : "Save without these";
    question.name = std::string();
    question.refuse = [](Shell&, const std::string& name) -> std::string {
        if (name.empty()) return "Give it a name.";
        if (std::ranges::find(saved_pieces(), name, &ui::SavedPiece::title) != saved_pieces().end()) return "You already have a piece with that name.";
        return {};
    };
    question.on_yes = [piece](Shell& shell, const std::string& name) {
        const Status saved = ui::save_own_piece_as(*piece, name);
        report(shell, saved);
        g_library.pieces.reset();
        if (saved.ok()) message(shell, name + " is in the Library, under Mine.");
    };
    ask(s, std::move(question));
}

}  // namespace echo::shell
