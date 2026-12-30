#pragma once
// The game's 81 particle effects (CGParticleEffectResourceWin10), read once per corpus: labels, where stock levels
// place them, the inputs each takes with defaults (D4), its graph/texture/mesh references (D1-D3), the draw kind and a
// donor row for fresh placements. Immutable and shared across threads. PARTICLES §3.2 (frozen contract).
#include <echo_contracts.hpp>
#include <echo/document-model/particle_params.hpp>

#include <array>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace echo::importers {

enum class EffectDraw : u8 { Billboard, Ribbon, Mesh, Mixed, Unknown };   // from its graphs' third entry name

struct EffectParamName {
    Symbol64                  name{};
    std::string               label;
    model::particle::ParamType type{};
    bool                      colour{};
    u32                       seen{};
};

struct DonorRow {   // non-placement fields source
    std::string     level;
    u32             actor{};
    u32             component{};
    std::vector<u8> props;
};

struct StockEffect {
    u64                                       name{};
    std::string                               label;   // from data/echo_symbols.tsv, else "effect 0x<hex>"
    std::vector<std::string>                  levels;
    u32                                       placed{};
    std::vector<EffectParamName>              params;
    std::vector<model::particle::EffectParam> defaults;
    std::optional<std::array<f32, 3>>         base_colour, end_colour;   // linear
    std::vector<u64>                          graphs, textures, meshes;  // D1/D2/D3, in row order (A1 patch indices)
    EffectDraw                                draw{EffectDraw::Unknown};
    std::optional<DonorRow>                   donor;   // most-placed stock row; nullopt for global-only effects
    bool                                      d4_verified{};
    bool                                      pc_only{true};
    std::array<bool, 4>                       table_verified{};   // D1, D2, D3, D4: located by a unique validating window
    std::array<u32, 4>                        table_offset{};     // located data start per table; meaningful only when verified
};

// What the build met that the contract's rows cannot show. Every count is of tables or rows left out, never guessed.
struct EffectCatalogStats {
    std::string        unavailable;         // why the catalog is empty (no corpus, no effect folder), else empty
    u32                unreadable{};        // effect files whose seven root descriptors do not parse
    std::array<u32, 4> refs_unverified{};   // D1-D4 tables with zero or several validating windows (D4 = d4_unverified)
    u32                rows_missing{};      // stock emitter rows naming an effect with no file
    std::vector<u64>   missing;             // those effects, distinct, in the order met
    u32                tables_unread{};     // stock emitter tables that do not parse
    double             build_ms{};
};

class EffectCatalog {
public:
    static Result<std::shared_ptr<const EffectCatalog>> shared(const std::filesystem::path& corpus);
    std::span<const StockEffect>      all() const noexcept;                          // placed desc, then label
    const StockEffect*                find(u64 name) const noexcept;                 // O(1)
    const StockEffect*                find_label(std::string_view) const noexcept;   // O(1), case-insensitive
    std::vector<const StockEffect*>   search(std::string_view q, std::size_t limit) const;
    const DonorRow&                   fallback_donor(EffectDraw) const;              // M2: global-only effects
    const EffectCatalogStats&         stats() const noexcept;

private:
    static std::shared_ptr<const EffectCatalog> build(const std::filesystem::path& corpus);

    std::vector<StockEffect>             effects_;
    std::vector<std::string>             search_keys_;   // per effect: lower-case label, then " 0x<hex>"
    std::unordered_map<u64, u32>         by_name_;
    std::unordered_map<std::string, u32> by_label_;      // lower-case label
    std::array<DonorRow, 5>              fallback_{};    // by EffectDraw
    EffectCatalogStats                   stats_;
};

std::optional<std::array<f32, 3>> effective_colour(const StockEffect*, std::span<const model::particle::EffectParam>);

// Test-only mutants (one per check, each must turn its check red).
inline bool g_mutant_effect_delta0_only = false;          // the locator tries only the walk's own offset
inline bool g_mutant_effect_first_window = false;         // the locator takes the first validating window
inline bool g_mutant_effect_ignore_spawn_colour = false;  // effective_colour drops the SpawnColor multiplier

}  // namespace echo::importers
