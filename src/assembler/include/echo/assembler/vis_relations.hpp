#pragma once
// VZ5b (VISZONES_DESIGN 5.4, 5.5): the planner's view of the zone model, for the Visibility panel and the Inspector.
// The sees relation with each pair's source, how each actor resolved, and the reachable area the escape fix covers.
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <echo/assembler/stock_files.hpp>
#include <echo_contracts.hpp>

namespace echo::model { struct Document; }

namespace echo {

struct ScriptReach;

enum class VisSeesSource : u8 { Self, Override, StockBits, Adjacent, Default, Computed };   // same order as visbuild::SeesSource
enum class VisResolved : u8 { Baked, Always, Zones };

struct VisRelations {
    bool                                              pending{};   // nothing is worked out yet; every other member is empty
    std::string                                       why;      // why there is no plan; empty when planned
    std::vector<model::VisZoneId>                     zones;    // live stock zones in carried order, then user zones by id
    std::vector<u8>                                   sees;     // zones.size()², [from * n + to]
    std::vector<VisSeesSource>                        source;
    std::vector<std::pair<ActorNameHash, VisResolved>> resolved;   // sorted by actor; across rows Always beats Zones beats Baked
    // The still objects standing wholly inside the user's zones, with those zones; sorted by actor. Filled only when
    // the user hid one of their zones and `scripts` was given.
    std::vector<std::pair<ActorNameHash, std::vector<model::VisZoneId>>> in_rooms;
    std::optional<Obb>                                reach;   // the area a free mover can reach, as VIS.DYNAMIC_ESCAPES tests it
};
// Plans without coverage: fill boxes do not change the sees relation between zones or how objects resolve.
// `files` and `scripts` (objects_scripts_change) as the export takes them; without them no object is placed in a zone.
VisRelations vis_relations(const model::Document&, const StockFileFetch* files = nullptr, const ScriptReach* scripts = nullptr);

}  // namespace echo
