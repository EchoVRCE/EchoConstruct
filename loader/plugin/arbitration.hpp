#pragma once

// Which installed map may put what into the engine.
//
//   ADD sets (the adds package + role "add" scripts) of every installed map can mount, so a
//   multiplayer client can load whichever map a server picks; each mounts when its own level first
//   loads (MapLoader::on_level_load). A name that several maps add with the same bytes is a shared asset.
//   With different bytes it is contested: each map's package holds it under a name of its own, and the
//   lookup redirect leads the original name there while that map is live. Only a second map with the
//   same package id loses its ADD set (maps are taken in the order given, sorted by file name).
//   Role "override" scripts replace a stock script hash. They, and added scripts that are contested, are
//   claims only: the loader serves one while its map is live in the level session.
//
// Built once before any hook is armed and immutable afterwards, so lookups need no lock.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "map_manifest.hpp"
#include "package_names.hpp"

namespace echo::maploader {

struct InstalledMap {
    std::string file_name;   // "<name>.kfclvl", the arbitration order key
    MapManifest manifest;
};

class Arbitration {
public:
    struct Refusal {
        std::size_t map;
        std::string why;
    };

    Arbitration() = default;
    explicit Arbitration(const std::vector<InstalledMap>& maps);

    // Maps with an accepted adds package, in mount order.
    const std::vector<std::size_t>& add_order() const noexcept { return add_order_; }
    bool add_accepted(std::size_t map) const noexcept { return map < add_accepted_.size() && add_accepted_[map]; }
    const std::vector<Refusal>& refusals() const noexcept { return refusals_; }

    // The map's contested adds rows, sorted by (type, name).
    std::span<const OwnName> own_names(std::size_t map) const noexcept { return own_names_[map]; }

    // The accepted map whose adds package has this id / which adds this script for good, if any.
    std::optional<std::size_t> package_owner(std::uint64_t package) const;
    std::optional<std::size_t> add_script_owner(std::uint64_t asset) const;
    // Accepted maps that bring this script only while they are live, in map order.
    std::span<const std::size_t> live_script_claims(std::uint64_t asset) const;
    bool has_live_scripts(const MapManifest& map) const;

private:
    std::vector<std::size_t>                                       add_order_;
    std::vector<bool>                                              add_accepted_;
    std::vector<std::vector<OwnName>>                              own_names_;
    std::vector<Refusal>                                           refusals_;
    std::unordered_map<std::uint64_t, std::size_t>                 packages_;
    std::unordered_map<std::uint64_t, std::size_t>                 add_scripts_;
    std::unordered_map<std::uint64_t, std::vector<std::size_t>>    live_scripts_;
};

}  // namespace echo::maploader
