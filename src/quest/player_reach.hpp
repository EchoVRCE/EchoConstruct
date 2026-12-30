#pragma once
// Where in a level a player can get to: the free space joined to the places players start at, as far as the level's zones
// go. The static merge keeps full detail near it (static_merge.cpp).
#include <array>
#include <span>
#include <vector>

#include <echo/codecs/collision_slabs.hpp>
#include <echo/codecs/visibility_resource.hpp>
#include <echo_contracts.hpp>

namespace echo::quest {

class PlayerReach {
public:
    // Nothing known: a player may be anywhere.
    PlayerReach() = default;
    // Without a start in the open, all free space in the zones counts. The walls are taken as thick as a step of the search.
    PlayerReach(std::span<const codecs::Triangle> walls, std::span<const Vec3> starts, std::span<const codecs::VisibilityBox> zones);

    // Metres from the nearest place a player can get to: at most the true distance, and up to two blocks less.
    double distance(const std::array<double, 3>& point) const;

    // Whether a player can be there: false inside a solid object that stops players.
    bool        reaches(const std::array<double, 3>& point) const;
    bool        from_starts() const { return from_starts_; }
    std::size_t edge_blocks() const { return edge_.size(); }

private:
    bool holds(std::array<i64, 3> block) const;

    std::array<double, 3>              origin_{};
    double                             block_{};   // metres
    std::array<i64, 3>                 blocks_{};
    std::vector<bool>                  reached_;   // per block
    std::vector<std::array<double, 3>> edge_;      // the low corners of the reached blocks beside one that isn't
    bool                               from_starts_{};
};

// Whether a wall with this filter stops players at all times. One that only stops the disc or a team doesn't.
bool stops_players(const codecs::BodyFilter&);

}  // namespace echo::quest
