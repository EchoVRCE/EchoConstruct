#pragma once
// The map writer's view of its target platform (QUEST follow-up F2, the A0 seam). One writer produces the map file
// for PC and for Quest: the platform supplies its stock (what the writer asks of it) and its package layout.
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/play.hpp>
#include <echo/distribution/stock_index.hpp>

namespace echo::dist {

// What the map writer asks of the target platform's stock.
class MapStock {
public:
    virtual ~MapStock() = default;
    virtual bool contains(u64 type, u64 name) const noexcept = 0;
    virtual Result<bool> same_bytes(u64 type, u64 name, std::span<const u8> bytes) const = 0;
    virtual bool session_held(u64 type, u64 name) const noexcept = 0;
    virtual std::optional<StockLevelInfo> level(std::string_view name) const = 0;
    virtual std::optional<u64> stock_parent(u64 level_hash) const noexcept = 0;
};

// The zip member, ADDS row and built-package shapes the writer passes its platform's package builder.
struct Member {
    std::string     path;
    std::vector<u8> bytes;
};
struct ShippedRow {   // a new key, or a changed stock resource under its alias
    u64                 type{};
    u64                 name{};
    std::span<const u8> bytes;
};
struct PackageRow {
    u64         type_hash{};
    u64         resource_hash{};
    std::size_t size{};
    std::string sha256;
};
struct BuiltPackage {
    u64                     package_hash{};
    u32                     parts{};
    std::vector<PackageRow> rows;
};

struct MapPlatformOps {   // win10_map_platform() gives today's values
    kfclvl::MapPlatform platform;
    std::string_view    overlay_dir;   // "overlay/pkg/rad15/win10/" | "overlay/pkg/rad15/android/"
    u64                 packfile_type, packfile_cache_type, texture_type;
    // Builds the ADDS manifest and parts into `stage`; Win10 is today's build_package (write_engine_mount).
    std::function<Result<BuiltPackage>(std::span<const ShippedRow>, u64 package_hash, const std::filesystem::path& stage,
                                       std::vector<Member>& overlay)>
        build_package;
};
const MapPlatformOps& win10_map_platform();

// The core. build_map_file/write_map_file over a StockIndex (play.hpp) forward here with a StockIndex adapter and
// win10_map_platform(), so every PC caller and every PC byte stays the same. write_map_file streams for Android.
Result<std::vector<u8>> build_map_file(const MapFile&, const MapStock&, const MapPlatformOps&, const std::filesystem::path& scratch);
Status write_map_file(const MapFile&, const MapStock&, const MapPlatformOps&, const std::filesystem::path& out_file);

}  // namespace echo::dist
