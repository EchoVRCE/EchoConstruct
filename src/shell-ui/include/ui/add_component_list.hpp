#pragma once

// The Add Component popup's list, toolkit-free so CPU tests drive the same rows the Inspector draws.
// Every component type the assembler can emit is listed: the everyday ones first, by what they do; the rest folded into
// Advanced, never hidden ("the editor shows everything").

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::ui {

struct AddableComponent {
    std::string name;    // what it does ("Players can press it"), else the friendly editor's title or the display name
    std::string lower;   // the name, its other words and its title, lower-cased, for the search
    CsNameHash  system{};
    bool        everyday{};
};

// Every cr_emitters() type: the everyday ones in their own order, then the rest by name. Built once.
const std::vector<AddableComponent>& addable_components();

struct AddComponentSection {
    std::string                           title;
    bool                                  engine_parts{};
    bool                                  starts_open{true};   // Advanced: closed, unless a search is running
    std::vector<const AddableComponent*>  items;
};

inline constexpr std::string_view kEnginePartsTitle = "Advanced";
inline constexpr std::string_view kEnginePartsWhy = "The parts the game builds objects from. The switches and the list above add the ones they need.";

// The everyday ones, then Advanced with all others. `filter_lower` (already lower-cased) keeps the items it is found
// in; empty keeps everything. With no filter, Advanced is always present.
std::vector<AddComponentSection> add_component_sections(std::string_view filter_lower);

// Where a wish that is no component is met ("break", "teleport", "glow"); empty for any other search.
std::string_view behaviour_hint(std::string_view filter_lower);

// Test-only: "hide-engine" drops Advanced; "no-fold" lists it with the everyday ones.
void set_addcomp_mutant(std::string_view mutant);

}  // namespace echo::ui
