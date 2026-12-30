#include <ui/prop_shelf.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <unordered_map>
#include <unordered_set>

#include <ui/object_names.hpp>

namespace echo::ui {
namespace {

std::vector<std::string> split_words(std::string_view text) {
    std::vector<std::string> words;
    std::string              word;
    for (const char c : text) {
        if (std::isalnum(static_cast<unsigned char>(c)) != 0) {
            word += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        } else if (!word.empty()) {
            words.push_back(std::move(word));
            word.clear();
        }
    }
    if (!word.empty()) words.push_back(std::move(word));
    return words;
}

struct GroupWords {
    PropGroup                          group;
    std::span<const std::string_view> words;
};
constexpr std::string_view kSmall[] = {"effect", "backplate", "canvas", "display", "backing", "emitter", "label", "decal", "plug", "minimap", "mini", "clock", "pointline",
                                       "nameplate", "button", "scripted", "utility", "lever", "harness", "bubble", "booster", "projector", "nametag", "scoreboard", "detail"};
constexpr std::string_view kGrips[] = {"grip", "grips", "handrail", "handrails", "rail", "railing"};
constexpr std::string_view kLights[] = {"light", "lights", "glow", "lamp", "lightfixture", "strip"};
constexpr std::string_view kDoors[] = {"door", "doors", "doorway"};
constexpr std::string_view kWindows[] = {"window", "windows", "windowframes", "glass", "skylight"};
constexpr std::string_view kWalls[] = {"wall", "walls", "backwall"};
constexpr std::string_view kFloors[] = {"floor", "ceiling", "platform", "ramp", "roof", "balcony"};
constexpr std::string_view kDiamonds[] = {"diamond", "pyramid", "crystal", "wedge"};
constexpr std::string_view kBarriers[] = {"barrier", "cover", "crate", "block", "divider", "obstacle", "bunker", "pylon"};
constexpr std::string_view kTubes[] = {"tube", "tunnel", "tunnels", "launch"};
constexpr std::string_view kBuildings[] = {"column", "pillar", "pillars", "panel", "shell", "corner"};

// The first that has one of the name's words: a "tunnel wall" is a wall, a "wall light" is a light.
constexpr GroupWords kGroups[] = {
    {PropGroup::SmallParts, kSmall}, {PropGroup::Grips, kGrips},       {PropGroup::Lights, kLights},     {PropGroup::Doors, kDoors}, {PropGroup::Windows, kWindows},
    {PropGroup::Walls, kWalls},      {PropGroup::Floors, kFloors},   {PropGroup::Diamonds, kDiamonds}, {PropGroup::Barriers, kBarriers}, {PropGroup::Tubes, kTubes}, {PropGroup::Walls, kBuildings},
};

struct Told {
    std::string_view engine, plain;
};
// What a plain name leaves out of the engine's, for when it is the only difference. "1u" is one metre.
constexpr Told kVariants[] = {{"mirror", "mirrored"}, {"1u", "1 m"}, {"025u", "0.25 m"}, {"nofade", "always visible"}, {"farfade", "visible from far"}};
constexpr Told kPlaces[] = {{"dyson", "Dyson"}, {"combustion", "Combustion"}, {"comustion", "Combustion"}, {"fission", "Fission"},
                            {"gauss", "Gauss"}, {"arena", "Arena"},           {"lobby", "Lobby"},          {"tutorial", "Tutorial"}};

std::string variant_of(const std::vector<std::string>& engine_words) {
    std::string out;
    for (const std::string& word : engine_words) {
        const auto told = std::ranges::find(kVariants, word, &Told::engine);
        if (told == std::end(kVariants)) continue;
        if (!out.empty()) out += ", ";
        out += told->plain;
    }
    return out;
}

// "Gauss 1a" for "mpl_cbt_gauss_s01a_...": two sections of a level have walls of their own.
std::string place_of(const std::vector<std::string>& engine_words) {
    for (std::size_t i = 0; i < engine_words.size(); ++i) {
        const auto place = std::ranges::find(kPlaces, engine_words[i], &Told::engine);
        if (place == std::end(kPlaces)) continue;
        std::string out(place->plain);
        if (place->plain == "Gauss" && i + 1 < engine_words.size()) {
            const std::string_view section = std::string_view(engine_words[i + 1]).substr(engine_words[i + 1][0] == 's' ? 1 : 0);
            if (section.size() >= 2 && section[0] == '0') out += " " + std::string(section.substr(1));
        }
        return out;
    }
    return {};
}

}  // namespace

const char* prop_group_label(PropGroup group) noexcept {
    static constexpr std::array<const char*, static_cast<std::size_t>(PropGroup::Count)> kLabels{
        "Walls", "Floors", "Diamonds", "Tubes", "Barriers", "Grips", "Lights", "Doors", "Windows", "More", "Small parts and effects"};
    return group < PropGroup::Count ? kLabels[static_cast<std::size_t>(group)] : "";
}

PropGroup prop_group(std::string_view name, std::string_view engine_name) {
    if (engine_name.empty()) return PropGroup::SmallParts;
    for (const std::string_view prefix : {"ui_", "fx_", "tst_"}) {
        if (engine_name.starts_with(prefix)) return PropGroup::SmallParts;
    }
    const std::vector<std::string> words = split_words(name);
    for (const GroupWords& row : kGroups) {
        if (std::ranges::any_of(words, [&](const std::string& word) { return std::ranges::find(row.words, word) != row.words.end(); })) return row.group;
    }
    return PropGroup::More;
}

std::vector<std::string> distinct_prop_names(std::span<const std::string> engine_names) {
    std::vector<std::string>                                  names;
    std::unordered_map<std::string, std::vector<std::size_t>> alike;
    names.reserve(engine_names.size());
    for (std::size_t i = 0; i < engine_names.size(); ++i) alike[names.emplace_back(words_of_engine_name(engine_names[i]))].push_back(i);

    for (const auto& [name, members] : alike) {
        if (members.size() == 1) continue;
        std::vector<std::string> variants, places, both;
        for (const std::size_t i : members) {
            const std::vector<std::string> words = split_words(engine_names[i]);
            const std::string&             variant = variants.emplace_back(variant_of(words));
            const std::string&             place = places.emplace_back(place_of(words));
            both.push_back(place + (place.empty() || variant.empty() ? "" : ", ") + variant);
        }
        const auto tells_all = [](const std::vector<std::string>& said) { return std::unordered_set<std::string>(said.begin(), said.end()).size() == said.size(); };
        const std::vector<std::string>& said = tells_all(variants) ? variants : tells_all(places) ? places : both;
        std::unordered_map<std::string, u32> used;
        for (std::size_t m = 0; m < members.size(); ++m) {
            std::string& own = names[members[m]];
            if (!said[m].empty()) own += " (" + said[m] + ")";
            if (const u32 n = ++used[said[m]]; n > 1) own += " " + std::to_string(n);
        }
    }
    return names;
}

}  // namespace echo::ui
