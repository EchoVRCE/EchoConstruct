#include "map_manifest.hpp"

#include "level_session.hpp"

// Apart from map_manifest.cpp so the manifest reader builds without the engine pins (engine_limits_tests).
namespace echo::maploader {

bool check_stock_levels(const MapManifest& m, std::span<const StockLevel> stock, std::string& error) {
    const auto find = [&](std::uint64_t hash) -> const StockLevel* {
        for (const StockLevel& level : stock) {
            if (level.hash == hash) return &level;
        }
        return nullptr;
    };
    const StockLevel* own = find(m.level_hash);
    if (m.replaces_stock && own == nullptr) {
        error = "\"replaces_stock\" is true, but " + m.name + " is not a stock level";
        return false;
    }
    if (!m.replaces_stock && own != nullptr) {
        error = m.name + " is a stock level, but \"replaces_stock\" is false";
        return false;
    }
    const bool root_replacement = own != nullptr && own->parent == 0 && m.parent_hash == 0;
    if (!root_replacement && find(m.parent_hash) == nullptr) {
        error = "\"parent_hash\" " + hash16(m.parent_hash) + " is not a stock level";
        return false;
    }
    if (m.clone_source_hash != 0 && find(m.clone_source_hash) == nullptr) {
        error = "\"clone_source_hash\" " + hash16(m.clone_source_hash) + " is not a stock level";
        return false;
    }
    return true;
}

}  // namespace echo::maploader
