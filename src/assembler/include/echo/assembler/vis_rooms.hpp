#pragma once
// The user's own visibility zones as rooms: which pairs the walls would let them hide, and which pairs they hid although
// one looks into the other.
#include <atomic>
#include <span>
#include <string>
#include <vector>

#include <echo/assembler/script_reach.hpp>
#include <echo/assembler/stock_files.hpp>
#include <echo_contracts.hpp>

namespace echo {

struct VisZonePair {
    model::VisZoneId a{}, b{};
    bool operator==(const VisZonePair&) const = default;
};
struct VisRoomsReport {
    std::vector<VisZonePair> hideable;   // walls close off every straight line between them, and the user chose nothing yet
    std::vector<VisZonePair> open;       // the user hid b from a, but a clearly looks into b
    std::string              note;       // why `hideable` is empty; empty otherwise
};
// Takes seconds on a large level: run it on a worker. `scripts`: objects_scripts_change. `triangles`: the level's
// collision, three corners each, for `open`; empty: nothing is reported there. Once `cancel` is true it soon returns, and
// its answer means nothing.
VisRoomsReport vis_rooms_report(const model::Document&, const StockFileFetch* files, const ScriptReach& scripts,
                                std::span<const Vec3> triangles, const std::atomic<bool>* cancel = nullptr);

// VisRoomsReport::open alone, for the warning before an export. `triangles` as above; the walls of the user's own objects
// are read here.
std::vector<VisZonePair> vis_open_pairs(const model::Document&, const StockFileFetch* files, const ScriptReach& scripts,
                                        std::span<const Vec3> triangles);

}  // namespace echo
