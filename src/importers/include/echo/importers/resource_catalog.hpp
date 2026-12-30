#pragma once
// XLEVEL X2: what every roster level draws, for the pickers' "All levels" scope.
//
// Read raw from the corpus (each level's static-instance table, its models' draws and its CModelCR
// rows), never by importing a Document, and cached in one file keyed by everything the read touched.
// Immutable once built, so one instance is shared between the index task and the UI.
#include <echo/importers/resource_closure.hpp>

#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::importers {

struct CatalogShaderRow {
    ShadersetRow row;
    u32          levels{};   // roster levels whose static props draw the material with this row
    u8           gi_k{};     // codecs::row_gi_slices: GI slices per lightmap set, 0 when the row reads no GI
    bool operator==(const CatalogShaderRow&) const = default;
};

struct CatalogMaterial {
    u64                           material{};
    std::vector<CatalogShaderRow> rows;     // most levels first, then ascending signed (shaderset, element)
    std::vector<u16>              levels;   // roster indices whose static props draw it, ascending
    bool operator==(const CatalogMaterial&) const = default;
};

struct CatalogModel {
    u64              model{};
    u64              skeleton_key{};   // skeleton_key of CSkeletonResourceWin10\<model>; 0 when it has none (rigid)
    std::vector<u16> levels;           // roster indices whose CModelCR rows name it, ascending
    bool operator==(const CatalogModel&) const = default;
};

class ResourceCatalog {
public:
    struct BuildStats {
        double      ms{};
        double      key_ms{};
        bool        from_cache{};
        std::size_t levels{};
        std::size_t failed{};          // levels whose tables did not decode; named in the diagnostics
        std::size_t models_unread{};   // static models whose file is absent or does not decode
    };

    // `roster` holds plain level names (sorted and deduplicated here, as the palette does). Reads
    // `cache_file` when its key matches; otherwise reads the corpus and rewrites the cache, unless a
    // level failed. An empty `cache_file` never caches.
    static Result<std::shared_ptr<const ResourceCatalog>> build(const CorpusResources&, std::vector<std::string> roster,
                                                                const std::filesystem::path& cache_file, BuildStats* stats = nullptr);

    std::span<const std::string>     levels() const noexcept { return levels_; }
    std::span<const CatalogMaterial> materials() const noexcept { return materials_; }   // ascending signed key
    std::span<const CatalogModel>    models() const noexcept { return models_; }         // ascending signed key
    const CatalogMaterial*           material(u64) const;
    const CatalogModel*              model(u64) const;
    // The roster index of `level`, or -1.
    int level_index(std::string_view level) const;

    bool operator==(const ResourceCatalog&) const = default;

private:
    std::vector<std::string>     levels_;
    std::vector<CatalogMaterial> materials_;
    std::vector<CatalogModel>    models_;
};

// The cache key: palette_cache_key's inputs, the name, size and write time of every file in the
// directories the catalog reads, and `build` (running_build_identity()).
u64 resource_catalog_key(const std::filesystem::path& corpus, std::vector<std::string> roster, std::string_view build);

}  // namespace echo::importers
