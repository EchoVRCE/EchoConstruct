#pragma once

#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/foundation/primitives.hpp>
#include <ui/map_builder.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace echo::test {

// A scratch corpus stands in for the game a map is installed into. The export refuses a placed or
// movable model the game does not provide, so the game's own models that the scratch level's
// static-instance tables place and its CInstanceModelCR tables draw are copied in from the corpus.
// Returns how many were copied.
// Copy also brings each placed model's GPU sidecar, which the collision importer needs to attribute
// the level's collision to its props; without it every prop imports as owning none.
enum class RenderSidecars { Skip, Copy };

inline std::optional<std::size_t> install_placed_stock_models(const std::filesystem::path& corpus, const std::filesystem::path& root,
                                                              RenderSidecars sidecars = RenderSidecars::Skip) {
    namespace fs = std::filesystem;
    const auto hash_of = [](const std::string& stem) {
        const bool hex = stem.size() >= 3 && stem[0] == '0' && (stem[1] == 'x' || stem[1] == 'X');
        return hex ? static_cast<u64>(std::strtoull(stem.c_str() + 2, nullptr, 16)) : static_cast<u64>(rad_hash(stem));
    };
    const u64 table_type = static_cast<u64>(rad_hash(codecs::static_instance_emitter().type_name));
    const u64 model_type = static_cast<u64>(rad_hash("CGInstancedModelResourceWin10"));
    const u64 movable_type = static_cast<u64>(rad_hash("CInstanceModelCRWin10"));
    std::string table_dir, model_dir, movable_dir;
    for (const auto& dir : fs::directory_iterator(corpus)) {
        const std::string name = dir.path().filename().string();
        if (hash_of(name) == table_type) table_dir = name;
        if (hash_of(name) == model_type) model_dir = name;
        if (hash_of(name) == movable_type) movable_dir = name;
    }
    if (table_dir.empty() || model_dir.empty()) return std::nullopt;

    std::unordered_set<u64> placed;
    std::error_code ec;
    for (const auto& f : fs::directory_iterator(root / table_dir, ec)) {
        std::ifstream in(f.path(), std::ios::binary);
        const std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        Result<codecs::StaticInstanceResource> table = codecs::decode_static_instance_resource(bytes);
        if (!table.has_value()) return std::nullopt;
        for (const codecs::StaticInstanceAsset& a : table.value().assets) placed.insert(a.model);
    }
    if (!movable_dir.empty()) {
        for (const auto& f : fs::directory_iterator(root / movable_dir, ec)) {
            std::ifstream in(f.path(), std::ios::binary);
            const std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            Result<std::vector<u64>> drawn = ui::instance_model_table_models(bytes);
            if (!drawn.has_value()) return std::nullopt;
            placed.insert(drawn.value().begin(), drawn.value().end());
        }
    }
    fs::create_directories(root / model_dir);
    std::size_t copied = 0;
    for (const auto& f : fs::directory_iterator(corpus / model_dir)) {
        if (!placed.contains(hash_of(f.path().stem().string()))) continue;
        fs::copy_file(f.path(), root / model_dir / f.path().filename(), fs::copy_options::overwrite_existing, ec);
        if (ec) return std::nullopt;
        ++copied;
    }
    if (sidecars == RenderSidecars::Copy) {
        const fs::path gpu_dir = corpus / "0xE7A8AB5CEAEF49CB";
        if (!fs::is_directory(gpu_dir)) return std::nullopt;
        fs::create_directories(root / gpu_dir.filename());
        for (const auto& f : fs::directory_iterator(gpu_dir)) {
            if (!placed.contains(hash_of(f.path().stem().string()))) continue;
            fs::copy_file(f.path(), root / gpu_dir.filename() / f.path().filename(), fs::copy_options::overwrite_existing, ec);
            if (ec) return std::nullopt;
        }
    }
    return copied;
}

// A real data folder holds every game level's load list, and a re-opened custom map counts a file as
// the game's only when one of them lists it (listed_by_game_levels). Copied before the map's own rows.
inline bool install_game_load_lists(const std::filesystem::path& corpus, const std::filesystem::path& root) {
    std::error_code ec;
    std::filesystem::copy(corpus / "carchiveresourceWin10", root / "carchiveresourceWin10",
                          std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing, ec);
    return !ec;
}

}  // namespace echo::test
