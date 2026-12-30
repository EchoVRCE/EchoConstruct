#pragma once
// The Inspector's card chrome as its selftest (inspector_cards_selftest.cpp) drives it. Each action is the one its
// ⋯ menu row or banner button runs, on the selected object.
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace echo::shell {

struct Shell;

namespace inspector_probe {

std::uint64_t allocations();

enum class Mutant : std::uint8_t {
    None,
    Flat,         // sections drawn as plain headings, not cards
    NoLookLink,   // the Look card has no material line and Edit material... opens nothing
};
void set_mutant(Mutant);

// W2-INSPECT card groups (one card per concept).
enum class GroupMutant : std::uint8_t {
    None,
    NoGroups,             // every component keeps its own card, the old layout
    DropTitleOverrides,   // card_title_override is ignored
    DropFoldedMembers,    // a folded group draws none of its members
};
// The last built Inspector: the member cards (id, title) of the group card named `group`; empty when it is not drawn.
std::vector<std::pair<std::string, std::string>> group_members(std::string_view group);

bool        paste_values(Shell&, int component_index);
bool        remove_component(Shell&, int component_index);
bool        reset_to_defaults(Shell&, int component_index);
std::size_t users(Shell&, int component_index);           // what Select users would select
const std::string& look_material();   // the selected object's Look card material line; empty without a model

}  // namespace inspector_probe
}  // namespace echo::shell
