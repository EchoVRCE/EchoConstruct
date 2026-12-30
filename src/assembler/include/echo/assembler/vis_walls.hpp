#pragma once
// What automatic culling reads from a level (Q5): the wall triangles that may hide things, and the objects placed for
// good. Everything uncertain is left out, so it hides nothing and stays visible.
#include <string>
#include <unordered_set>
#include <vector>

#include <echo/assembler/script_reach.hpp>
#include <echo/assembler/stock_files.hpp>
#include <echo/visbuild/segment_oracle.hpp>

namespace echo {

struct VisScenery {
    std::vector<visbuild::OracleTriangle> walls;   // world space
    std::unordered_set<u64>               still;   // nodeids: no script, physics, animation or parent moves or hides them
    u32                                   wall_objects{};
    std::string                           why_none;   // not empty: a script could reach anything, so nothing was read
};

enum class VisWallSource : u8 { None, UsersObjects, AllObjects };
// UsersObjects leaves a stock level's own walls out: its culling already accounts for them.
// `scripts` null: what the scripts reach is unknown, and nothing is read. `files` null: stock models hide nothing.
VisScenery vis_scenery(const model::Document&, const StockFileFetch* files, const ScriptReach* scripts,
                       VisWallSource = VisWallSource::UsersObjects);

}  // namespace echo
