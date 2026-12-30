#pragma once
// Everything a Quest export reads besides the level, loaded once per Quest data folder (QUEST_EXPORT_DESIGN §12.2).
// P2 implements the loader and the cache; P7 implements open_overlay_source.
#include <array>
#include <atomic>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include <echo/distribution/stock_index.hpp>
#include <echo/quest/budget.hpp>
#include <echo/quest/byte_source.hpp>
#include <echo/quest/closure.hpp>
#include <echo/quest/combat_layer.hpp>
#include <echo/quest/draw_rows.hpp>
#include <echo/quest/emit.hpp>
#include <echo/quest/material_quest.hpp>
#include <echo/quest/platform_corpus.hpp>
#include <echo/quest/quest_source.hpp>
#include <echo/quest/roster.hpp>
#include <echo/quest/row_source.hpp>
#include <echo/quest/steps_carry.hpp>
#include <echo/quest/steps_graphics.hpp>
#include <echo/quest/steps_material.hpp>

namespace echo::quest {

// P7: stock parts read-only from `stock_data`; part indices at or above the stock part count from `our_parts`.
// Never links, never copies, works across drives.
Result<QuestSource> open_overlay_source(const std::filesystem::path& stock_data, std::span<const u8> our_manifest,
                                        const std::filesystem::path& our_parts, const SourceLimits& = {});

// Quest data an EchoConstruct pack was installed into, read as the stock game: manifest `replaced` reads from
// `stock_manifest` (the install's stock copy), so the pack's parts beside the stock parts are never named.
Result<QuestSource> open_stock_under_pack(const std::filesystem::path& installed_data, u64 replaced, std::span<const u8> stock_manifest,
                                          const SourceLimits& = {});

// The combat pack's rows over the game's, as EVR-Runtime lays them: a row the pack ships takes the place of the game's of
// that key. Our own pack's rows, when `game` came from open_overlay_source, stay on top. Changes `game`, so pass one just
// opened, and only for a map made from a combat level (combat_layer_for).
Result<QuestSource> lay_combat_over(QuestSource game, const CombatLayer&);

// The folder of manifests and packages in a copy of the headset's data: `quest_data` itself, or android or rad15\android in it.
std::optional<std::filesystem::path> quest_packages_root(const std::filesystem::path& quest_data);

struct QuestExportPaths {
    std::filesystem::path      quest_data, pc_extract, cache_dir;
    std::optional<CombatLayer> combat{};   // what combat_layer_for says for the map
};

struct QuestExportContext;
class QuestContextCache {                        // owned by the controller (P2)
public:
    QuestContextCache();
    ~QuestContextCache();                        // cancels a running load and waits for it
    QuestContextCache(const QuestContextCache&) = delete;
    QuestContextCache& operator=(const QuestContextCache&) = delete;

    void request(const QuestExportPaths&);       // starts or restarts the background load; never blocks
    std::shared_ptr<const QuestExportContext> ready() const noexcept;   // nullptr while loading; UI-thread safe
    Result<std::shared_ptr<const QuestExportContext>> wait();           // worker threads only

private:
    struct State;                                // P2's, in export_context.cpp
    std::unique_ptr<State> state_;
};

struct TypeClassTable {
    std::unordered_map<u64, TypeClass> by_win10;
    TypeClass of(u64 win10_type) const noexcept;   // E0 for a type the table lacks: never allowed
};


struct QuestExportContext {
    // With `combat`, quest and quest_stock are the game with the combat pack over it. quest_corpus and quest_manifest stay the
    // game's own: our pack is made from them.
    std::optional<CombatLayer>                     combat;
    std::shared_ptr<const RowSource>               quest, pc;
    std::shared_ptr<const dist::StockIndex>        pc_stock, quest_stock;   // quest_stock: contains/size only
    std::shared_ptr<const PlatformCorpus>          quest_corpus;            // rad15/android root
    std::shared_ptr<const AssetGraph>              pc_graph;
    std::shared_ptr<const LevelRoster>             roster;
    TypeClassTable                                 classes;
    GraphicsPolicy                                 graphics;
    QuestBudget                                    budget;
    std::shared_ptr<const QuestMaterialCapability> materials;
    // Every PC stock draw by the material it draws with: a host family's levels decide a shared material over them.
    std::shared_ptr<const MaterialDraws>           stock_material_draws;
    std::shared_ptr<const QuestDrawRows>           quest_rows;        // what the stock Quest levels draw with
    std::unordered_map<u64, DrawSite>              pc_shader_sites;   // the place each PC stock shader set is built for
    std::shared_ptr<const QuestMaterialLayouts>    layouts;
    QuestStockTwins                                twins;
    std::unordered_map<u64, std::vector<std::string>> quest_ports;   // node class hash -> witnessed port names
    std::vector<u32>                               quest_wwise_ids;          // quest_stock_wwise_ids(twins); in memory only
    u64                                            quest_default_texture{};   // rebinding target for dropped textures
    std::array<u8, 32>                             quest_manifest_sha{};
    std::vector<u8>                                quest_manifest;            // stock manifest file bytes (headset form)
    Scope                                          scope = Scope::D2;
    TargetRuntime                                  runtime = TargetRuntime::Stock;   // not used; the runtime travels per request
    std::optional<std::string>                     combat_runtime_version;
    // Both need pc_stock, quest_stock, quest_corpus and roster set.
    EmitContext emit_context() const;              // Platform::Android
    QuestPresence presence() const;                // quest_stock->contains
};

struct ContextProgress { std::atomic<u8> step{0}; std::atomic<bool> cancel{false}; };
// Cold: builds and caches; warm: reads the cache. Refuses QUEST.CORPUS.MISSING, QUEST.SRC.*.
Result<std::shared_ptr<const QuestExportContext>> load_quest_export_context(const QuestExportPaths&,
                                                                            ContextProgress* = nullptr);
// The Quest stock sound banks and animation sets alone (open_quest + the twins), for a caller that needs no full context.
Result<QuestStockTwins> load_quest_stock_twins(const QuestExportPaths&);

inline constexpr u32 kQuestExportContextVersion = 2;   // 2: budget.bin carries the QUEST-PARITY columns

}  // namespace echo::quest
