#include "arbitration.hpp"

#include <algorithm>
#include <unordered_set>
#include <utility>

namespace echo::maploader {
namespace {

struct KeyHash {
    std::size_t operator()(const std::pair<std::uint64_t, std::uint64_t>& k) const noexcept {
        return std::hash<std::uint64_t>{}(k.first * 0x9E3779B97F4A7C15ull ^ k.second);
    }
};

// The same for every type, so a resource's parts (a texture and its GPU bytes) still share one name.
std::uint64_t own_name(std::uint64_t name, std::uint64_t package) {
    std::uint64_t h = name ^ (package * 0x9E3779B97F4A7C15ull);
    h = (h ^ (h >> 30)) * 0xBF58476D1CE4E5B9ull;
    h = (h ^ (h >> 27)) * 0x94D049BB133111EBull;
    return h ^ (h >> 31);
}

}  // namespace

Arbitration::Arbitration(const std::vector<InstalledMap>& maps) : add_accepted_(maps.size(), false), own_names_(maps.size()) {
    std::unordered_map<std::pair<std::uint64_t, std::uint64_t>, const std::string*, KeyHash> added;   // key -> sha256
    std::unordered_map<std::uint64_t, const std::string*>                                    scripts;
    std::unordered_set<std::uint64_t> taken, contested_names, contested_scripts;

    for (std::size_t m = 0; m < maps.size(); ++m) {
        const MapManifest& mf = maps[m].manifest;
        if (mf.adds) {
            if (const auto it = packages_.find(mf.adds->hash); it != packages_.end()) {
                refusals_.push_back({m, "package id " + hash16(mf.adds->hash) + " is also used by " + maps[it->second].file_name});
                continue;
            }
            packages_.emplace(mf.adds->hash, m);
            add_order_.push_back(m);
            for (const ResourceRow& row : mf.adds->rows) {
                taken.insert(row.name);
                const auto [it, first] = added.emplace(std::pair{row.type, row.name}, &row.sha256);
                if (!first && *it->second != row.sha256) contested_names.insert(row.name);
            }
        }
        add_accepted_[m] = true;
        for (const ScriptInfo& s : mf.scripts) {
            if (s.is_override) continue;
            const auto [it, first] = scripts.emplace(s.asset, &s.sha256);
            if (!first && *it->second != s.sha256) contested_scripts.insert(s.asset);
        }
    }

    for (std::size_t m = 0; m < maps.size(); ++m) {
        if (!add_accepted_[m]) continue;
        const MapManifest& mf = maps[m].manifest;
        if (mf.adds) {
            for (const ResourceRow& row : mf.adds->rows) {
                if (!contested_names.contains(row.name)) continue;
                std::uint64_t own = own_name(row.name, mf.adds->hash);
                while (own == 0 || taken.contains(own)) ++own;
                own_names_[m].push_back({row.type, row.name, own});
            }
        }
        for (const ScriptInfo& s : mf.scripts) {
            if (s.is_override || contested_scripts.contains(s.asset)) {
                live_scripts_[s.asset].push_back(m);
            } else {
                add_scripts_.emplace(s.asset, m);
            }
        }
    }
}

bool Arbitration::has_live_scripts(const MapManifest& map) const {
    return std::ranges::any_of(map.scripts, [&](const ScriptInfo& s) { return live_scripts_.contains(s.asset); });
}

std::optional<std::size_t> Arbitration::package_owner(std::uint64_t package) const {
    const auto it = packages_.find(package);
    return it == packages_.end() ? std::nullopt : std::optional(it->second);
}

std::optional<std::size_t> Arbitration::add_script_owner(std::uint64_t asset) const {
    const auto it = add_scripts_.find(asset);
    return it == add_scripts_.end() ? std::nullopt : std::optional(it->second);
}

std::span<const std::size_t> Arbitration::live_script_claims(std::uint64_t asset) const {
    const auto it = live_scripts_.find(asset);
    return it == live_scripts_.end() ? std::span<const std::size_t>() : std::span<const std::size_t>(it->second);
}

}  // namespace echo::maploader
