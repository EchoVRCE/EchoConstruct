#pragma once
// The Quest twin of const_overlay.hpp for a script's points (three number inputs of one node). A step's compiled function
// fills its inputs with one 4-byte store per number. A changed number's store becomes a jump to new code in the unused
// tail of the module's code segment, which stores the new number in the same place and jumps back.
#include <echo_contracts.hpp>

#include <echo/document-model/document.hpp>

#include <array>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::quest {

struct PointChange {
    u64                node{};         // the step's id, as in "node_53712a76"
    std::array<u32, 3> from{}, to{};   // the bits of x, y and z
};

// The module with each point moved. Refuses QUEST.SCRIPT.VALUE, changing nothing, unless the step's function stores the
// three old numbers side by side in exactly one place, before any branch.
Result<std::vector<u8>> move_points_arm64(std::vector<u8> elf, std::span<const PointChange>, std::string_view subject);

// Refuses unless each step's function in `after` stores what it does in `before` except the moved points, and no other
// byte differs but the redirected stores, the unused tail and that segment's size.
Status check_moved_points_arm64(std::span<const u8> before, std::span<const u8> after, std::span<const PointChange>, std::string_view subject);

// One script's value edits as point changes, read from its stock PC container. Refuses an edit that is not one number of
// a point.
Result<std::vector<PointChange>> point_changes(std::span<const u8> pc_container, std::span<const model::ScriptConstEdit>, std::string_view subject);

// The Quest game's module of a stock script with the edits made in it. The two containers are the stock ones; they must
// carry the same module id, which both builds take from the same script source.
Result<std::vector<u8>> edited_quest_module(std::span<const u8> pc_container, std::span<const u8> quest_container,
                                            std::span<const model::ScriptConstEdit>, std::string_view subject);

}  // namespace echo::quest
