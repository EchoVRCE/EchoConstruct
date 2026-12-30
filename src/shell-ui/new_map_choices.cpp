#include <ui/new_map_choices.hpp>

#include <algorithm>
#include <array>
#include <map>

#include <echo/distribution/kfclvl_format.hpp>

namespace echo::ui {
namespace {

constexpr std::array kKinds{
    BlankKind{"Arena", "blank_arena", "true_blank_arena"},
    BlankKind{"Social", "blank_social", "true_blank_social"},
    BlankKind{"Combat: deathmatch", "blank_combat", "true_blank_combat"},
    BlankKind{"Combat: capture point", "combat_capture_point", "true_blank_capture_point"},
    BlankKind{"Combat: payload", "combat_payload", "true_blank_payload"},
};

}  // namespace

std::span<const BlankKind> blank_kinds() noexcept { return kKinds; }

std::string_view blank_start_label(BlankStart start) noexcept {
    return start == BlankStart::Room ? "Room" : "Open floor";
}

std::string_view blank_start_tip(BlankStart start) noexcept {
    return start == BlankStart::Room
               ? "Not from scratch: the walls and the parts the game needs are cut from the game level named here (and, for arena, its goals' surround)."
               : "From scratch: an open floor under a new sun with only what the mode needs to load and spawn. Pick a backdrop below.";
}

std::string_view blank_template_key(const BlankKind& kind, BlankStart start) noexcept {
    return start == BlankStart::Room ? kind.room : kind.open_floor;
}

std::optional<BlankPath> blank_path_of(std::string_view template_key, std::span<const BlankKind> kinds) {
    for (std::size_t i = 0; i < kinds.size(); ++i) {
        for (BlankStart start : {BlankStart::Room, BlankStart::OpenFloor}) {
            if (blank_template_key(kinds[i], start) == template_key) return BlankPath{i, start};
        }
    }
    return std::nullopt;
}

std::vector<std::string> blank_kind_problems(std::span<const BlankKind> kinds, std::span<const TemplateRecipe> recipes) {
    std::vector<std::string> problems;
    std::map<std::string_view, const TemplateRecipe*> by_key;
    for (const TemplateRecipe& r : recipes) by_key[r.key] = &r;
    std::map<std::string_view, int> offered;
    for (const BlankKind& kind : kinds) {
        const TemplateRecipe* room = nullptr;
        const TemplateRecipe* open = nullptr;
        for (BlankStart start : {BlankStart::Room, BlankStart::OpenFloor}) {
            const std::string_view key = blank_template_key(kind, start);
            ++offered[key];
            const auto it = by_key.find(key);
            if (it == by_key.end()) {
                problems.push_back(std::string(kind.label) + " offers " + std::string(key) + ", which is no template recipe");
                continue;
            }
            (start == BlankStart::Room ? room : open) = it->second;
            if (it->second->core_shell != (start == BlankStart::OpenFloor)) {
                problems.push_back(std::string(kind.label) + ": " + std::string(key) + " is offered as " + std::string(blank_start_label(start))
                                   + " but its recipe's core shell is " + (it->second->core_shell ? "on" : "off"));
            }
        }
        if (room != nullptr && open != nullptr && room->mode != open->mode) {
            problems.push_back(std::string(kind.label) + ": " + std::string(room->key) + " and " + std::string(open->key) + " run different modes");
        }
    }
    for (const TemplateRecipe& r : recipes) {
        const auto it = offered.find(r.key);
        if (it == offered.end()) problems.push_back(std::string(r.key) + " (" + std::string(r.title) + ") is offered nowhere");
        else if (it->second > 1) problems.push_back(std::string(r.key) + " is offered " + std::to_string(it->second) + " times");
    }
    return problems;
}

std::vector<NewMapTile> new_map_tiles(std::span<const MapTemplate> blanks, std::span<const MapTemplate> starters,
                                      std::span<const UserTemplate> mine,
                                      const std::function<std::string(const MapTemplate&)>& refusal) {
    std::vector<NewMapTile> tiles;
    for (const BlankKind& kind : kKinds) {
        const std::string_view key = blank_template_key(kind, BlankStart::OpenFloor);
        const auto made = std::find_if(blanks.begin(), blanks.end(), [&](const MapTemplate& t) { return t.key == key; });
        NewMapTile tile{NewMapTileKind::Blank, std::string(kind.label), std::string(key),
                        "An open floor with only what " + std::string(kind.label) + " needs to start, built new.", {}};
        tile.unavailable = made == blanks.end() ? std::string("It is made from your game files and is not ready yet.") : refusal(*made);
        tiles.push_back(std::move(tile));
    }
    for (const MapTemplate& t : starters) {
        tiles.push_back({NewMapTileKind::Starter, t.title, t.key, t.description, refusal(t)});
    }
    if (g_newmap_mutant == NewMapMutant::HideMine) return tiles;
    for (const UserTemplate& t : mine) {
        tiles.push_back({NewMapTileKind::Mine, t.name, t.name,
                         t.level_name.empty() ? std::string("One of your maps, kept as a template.") : "Your map " + t.level_name + ", kept as a template.",
                         {}});
    }
    return tiles;
}

std::size_t count_tiles(std::span<const NewMapTile> tiles, NewMapTileKind kind) {
    return static_cast<std::size_t>(std::count_if(tiles.begin(), tiles.end(), [kind](const NewMapTile& t) { return t.kind == kind; }));
}

std::string_view engine_word_in(std::string_view text) noexcept {
    static constexpr std::array<std::string_view, 12> kWords{"shell", "core", "parent level", "sub-level", "sublevel", "host",
                                                             "preset", "nodeid", "kfclvl", "PVS", "true_blank", "template key"};
    const auto letter = [](char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_'; };
    for (const std::string_view word : kWords) {
        for (std::size_t at = text.find(word); at != std::string_view::npos; at = text.find(word, at + 1)) {
            const bool starts = at == 0 || !letter(text[at - 1]);
            const std::size_t end = at + word.size();
            const bool ends = end == text.size() || !letter(text[end]) || text[end] == 's';
            if (starts && ends) return word;
        }
    }
    return {};
}

std::size_t more_options_count(bool hosted, bool in_custom_copy, bool has_submode) noexcept {
    std::size_t n = 3;
    if (hosted) n += 2 + (in_custom_copy ? 1 : 0);
    return n + (has_submode ? 1 : 0);
}

Status new_map_name_notice(std::string_view map_name, bool is_stock_level) {
    Status status;
    if (!is_stock_level) return status;
    if (g_newmap_mutant == NewMapMutant::StockCheckbox) {
        status.add({Severity::Blocking, "UI.NEW.STOCK_NAME",
                    std::string(map_name) + " is one of the game's own levels. Tick the box below to replace that level.", std::string(map_name), {}});
        return status;
    }
    status.add({Severity::Info, "UI.NEW.STOCK_NAME",
                "This map will replace " + std::string(map_name) + " when you export or play it. Export asks first and offers Save as a copy.",
                std::string(map_name), {}});
    return status;
}

bool is_room_template(const MapTemplate& t) {
    const std::optional<BlankPath> path = blank_path_of(t.key);
    return path && path->start == BlankStart::Room;
}

NewMapTemplates sort_new_map_templates(std::span<const MapTemplate> templates) {
    NewMapTemplates sorted;
    for (const MapTemplate& t : templates) {
        if (!blank_path_of(t.key)) sorted.starters.push_back(t);
        else if (is_room_template(t) && g_newmap_mutant != NewMapMutant::RoomAsBlank) sorted.rooms.push_back(t);
        else sorted.blanks.push_back(t);
    }
    return sorted;
}

std::string heal_new_map_name(std::string_view typed, Status& notices) {
    if (kfclvl::is_valid_map_name(typed)) return std::string(typed);
    const std::string as_typed(typed);
    if (g_newmap_mutant == NewMapMutant::NameRefuses) {
        notices.add({Severity::Blocking, "UI.NEW.MAP_NAME",
                     "A map name uses lower-case letters, digits and _ only, and starts with a letter.", as_typed, {}});
        return as_typed;
    }
    std::string healed = kfclvl::to_map_name(typed);
    if (healed.empty()) healed = "my_map";
    std::string why = typed.empty() ? "The map had no name, so it is called " + healed + "."
                                    : "The map name \"" + as_typed + "\" became " + healed
                                          + ": a map name uses lower-case letters, digits and _ only, and starts with a letter.";
    notices.add({Severity::Info, "UI.NEW.MAP_NAME", std::move(why), healed, {}});
    return healed;
}

}  // namespace echo::ui
