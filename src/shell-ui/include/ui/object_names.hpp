#pragma once
// The one place that turns an engine name into words a map maker reads: "fx_mpl_arena_a_launch_orange_tube_smoke_rig"
// is "Launch tube smoke, orange". ActorOutline (views.hpp) calls it and numbers the alike ones, and every list, message
// and report takes its label from there.
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <ui/names.hpp>

namespace echo::ui {

std::string plain_object_name(std::string_view engine_name);

// The Library's title for each prop by its engine name, where alike props say what tells them apart ("Wall A (Dyson)").
// plain_object_name answers with these on any thread, so the Scene list, Details and messages use the Library's words.
struct NameHash {
    using is_transparent = void;
    std::size_t operator()(std::string_view name) const noexcept { return std::hash<std::string_view>{}(name); }
};
using PropTitles = std::unordered_map<std::string, std::string, NameHash, std::equal_to<>>;
bool publish_prop_titles(PropTitles);   // true when they changed: labels made before are out of date

// The words of an engine name alone, whatever the Library calls it.
std::string words_of_engine_name(std::string_view engine_name);

// A drawn effect by the game's own naming ("fx_..."), whatever component draws it.
bool names_an_effect(std::string_view engine_name) noexcept;

// What an object's stored name is called on screen: a copy of a game object by its plain name, any other as written.
std::string plain_stored_name(std::string_view stored, const NameTable&);

// The number in the stored name of an object the user made: 1 for "blockout_box", 3 for "blockout_box_(3)". It stays the
// object's own, so the first box is "Box" and the third "Box 3" whatever is added or deleted. 0: a game object.
u64 own_name_number(std::string_view stored, const NameTable&);

// What a message calls an object of the open map: the words the Scene list has for it. A worker thread, which may not
// name objects, and a map that is not open get the stored name.
std::string shown_object_name(const model::Actor&);

// The game's name for the object, or for the model it draws; empty when neither is known. For search and Advanced.
std::string engine_name(const model::Actor&, const NameTable&);

// "Blue diamond 12" -> {"Blue diamond", 12} and "Prop 4 (3)" -> {"Prop 4", 3}. No number: 0 and the whole name.
struct NumberedName {
    std::string_view base;
    u64              number{};
};
NumberedName numbered_name(std::string_view label) noexcept;

// A light the game never named: "Spot 27" is "Spotlight 27", "Sun 0" is "Sun", "Directional 1" is "Sunlight 1". A name somebody gave stays as it is.
std::string plain_light_name(std::string_view stored);

// Letters without case, runs of digits by their value: "Crate 2" before "Crate 10".
bool natural_less(std::string_view a, std::string_view b) noexcept;

// What a tab too narrow for its title shows. Titles that start alike keep the part that differs: "...goal 1".
std::vector<std::string> telling_titles(std::span<const std::string> titles);

}  // namespace echo::ui
