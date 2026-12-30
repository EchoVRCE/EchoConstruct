#pragma once
// The Quest budget ladder (QUEST_PLAN §4.8, family F16). The budget is the heaviest stock Quest `_lowspec` level,
// measured at run time from the Quest extract, in texture bytes and triangles. Instance count is reported, never
// reduced.
//
// An export fits its textures to that budget unless the project keeps full size textures (BudgetMode::Report). Stronger
// compression comes before a smaller size, only plain surface textures are touched, and every reduced texture is in the
// report. What stays over is a Warning with the heaviest textures by name; it never stops an export.
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

#include <echo/platform/platform.hpp>
#include <echo/quest/closure.hpp>
#include <echo/quest/map_weight.hpp>
#include <echo/quest/quest_source.hpp>
#include <echo/quest/report.hpp>
#include <echo/quest/texture_quest_encode.hpp>

namespace echo::quest {

// What another level of the same map already did to a texture they share: one Quest map holds one copy of it.
struct ShippedTexture {
    std::optional<Footprint> recompressed;   // unset: as first encoded
    u32                      dim{};          // the larger side it shipped at
    u64                      bytes{};
    std::string              name;
};
using ShippedTextures = std::map<AssetKey, ShippedTexture>;

// What the Quest map uses a texture for, the least protected first. Fitting reduces them in this order.
enum class TextureUse : u8 {
    Surface,     // every use is a plain input of an opaque material
    Material,    // a glow, a sign or a see-through material
    Elsewhere,   // something besides a material names it (a screen, text, a light, a script), or its use is not known
};

struct BudgetTexture {
    AssetKey              key{};
    std::string           name;
    u32                   width{}, height{};   // level 0 of `level_bytes`
    std::vector<u64>      level_bytes;         // the full chain, largest first; a downscale drops leading levels
    bool                  user_sized{};        // the user set its format or size, or it must ship as it is: never stepped
    Footprint             footprint{4, 4};     // the encoding `level_bytes` is at
    u32                   block_bytes = 16;    // raw: bytes per texel
    TextureRole           role = TextureRole::Color;
    Footprint             sparsest{8, 8};      // the most compression fitting uses: what stock Quest gives its PC format
    TextureUse            use = TextureUse::Elsewhere;
    float                 pixels_per_metre{};  // where the map shows it largest; 0: unknown
    std::optional<ShippedTexture> shipped;
};

struct BudgetMesh {
    AssetKey          key{};
    std::string       name;
    u64               triangles{};
    std::optional<std::int8_t> lod_bias;   // set by the owner's LodBias override: never simplified again
};

struct CostItem {
    std::string name;
    u64         amount{};
};
inline constexpr std::size_t kHeaviestItems = 10;
std::vector<CostItem> heaviest_items(std::vector<CostItem>);   // the kHeaviestItems largest, largest first, then by name

// What a level of the map that is not exported yet will hold, as emit_quest's Plan mode measures it.
struct LevelDemand {
    std::vector<BudgetTexture> textures;
    u64                        probe_bytes{}, mesh_bytes{};
    std::vector<u64>           shared_names;   // of its models and materials, which another level of the map may ship too
};

struct BudgetInput {
    std::vector<BudgetTexture> textures;
    std::vector<BudgetMesh>    meshes;
    u64                        instances{};
    u64                        probe_bytes{};   // the probe sets' Quest size (quest_probe_set_bytes_estimate)
    u64                        mesh_bytes{};    // vertices and indices of the models and mesh lists
    // Columns no step reduces; over a measured reference they get a QS.BUDGET.HEAVY. 0: not counted.
    u64                        draws{}, live_lights{}, audio_bytes{};
    // The map's other levels are in memory too: what the exported ones hold that this one does not, and what only the levels
    // still to come bring, their probe sets and models as one sum. The fit shares the limit with those.
    u64                        family_bytes{};
    std::vector<BudgetTexture> later;
    u64                        later_fixed_bytes{};
};
// Adds the demand of the levels still to come. A texture this level holds too keeps the more protected use and the larger
// size on screen of the two; one an exported level already ships is counted there.
void add_later_levels(BudgetInput&, std::span<const LevelDemand> later, const ShippedTextures* shipped);

struct LevelLoad {
    std::string level;
    u64         texture_bytes{}, triangles{};
    u32         textures{}, meshes{};
    u32         undecoded{};          // walked assets whose header did not decode; they count zero
    u32         undecoded_meshes{};   // the models and mesh lists among them
    // Submeshes, placed instanced-model rows, light rows, sound bank resource bytes and probe set sidecar bytes.
    u64         draws{}, instances{}, live_lights{}, audio_bytes{}, probe_bytes{};
    u64         mesh_bytes{};   // vertex and index bytes of its models and mesh lists
    // Textures, probe sets and models, without what kParentLevel holds in memory beside every level.
    u64         memory() const noexcept { return texture_bytes + probe_bytes + mesh_bytes; }
};

// The level every multiplayer level nests in. The game keeps it loaded, and its load list holds the player bodies, so a
// level's own list repeats some of it: 24.4 MB in mpl_lobby_b2's.
inline constexpr std::string_view kParentLevel = "r14_glb_global_mp_lowspec";

struct QuestBudget {
    // The export's limit on a whole map's textures, probe sets and models, the one place it is defined: what the heaviest
    // stock Quest level adds to kParentLevel. Measured from the user's own Quest files; 291.5 MB, mpl_lobby_b2, in the last
    // version of the game. No tested hardware limit is known.
    u64 memory_limit() const noexcept { return texture_bytes + probe_bytes + mesh_bytes; }

    u64                    texture_bytes{}, triangles{};
    std::string            texture_level, triangle_level;   // the level that set each maximum
    // Maxima, as LevelLoad. Memory is one sum: texture_level is the level with the most LevelLoad::memory(), and
    // texture_bytes, probe_bytes and mesh_bytes are that level's.
    u64                    draws{}, instances{}, live_lights{}, audio_bytes{}, probe_bytes{}, mesh_bytes{};
    std::vector<LevelLoad> levels;                          // every stock _lowspec level, by name
    std::set<AssetKey>     parent_assets;                   // kParentLevel's load list: never counted for a map either
};

// The project's own numbers in the QuestBudget columns, for the preflight (map_cost fills it; probe sets at the
// ASTC 4x4 rate, since the preflight decodes no probes).
struct QuestLoadEstimate {
    u64 texture_bytes{}, triangles{}, draws{}, instances{}, live_lights{}, audio_bytes{}, probe_bytes{};
    u64 memory_bytes{};   // the whole map as the export will write it (plan_map_memory); 0: not measured
};

enum class BudgetMode : u8 {
    Report,   // the project keeps full size textures: owner caps apply, the rest is only suggested
    Fit,      // an export's default
};

struct BudgetOptions {
    BudgetMode         mode = BudgetMode::Report;
    std::optional<u32> texture_max_dim;   // the user's Quest texture cap
};

inline constexpr u32   kTextureFitFloor = 512;   // fitting makes no texture smaller than this on its larger side
inline constexpr float kMeshLodRatios[] = {0.5f, 0.25f};

struct TextureStep {
    AssetKey    key{};
    std::string name;
    u32         from_dim{}, to_dim{};   // the larger side
    u64         from_bytes{}, to_bytes{};
    bool        user_cap{};             // from the user's cap, not the fit
    bool        family{};               // as another level of the map ships it
    Footprint   from_footprint{}, to_footprint{};
    bool recompressed() const noexcept { return !(from_footprint == to_footprint); }
};

struct MeshStep {
    AssetKey    key{};
    std::string name;
    float       ratio{};
    u64         from_triangles{}, to_triangles{};
};

struct BudgetPlan {
    BudgetMode               mode = BudgetMode::Report;
    u64                      instances{};
    u64                      texture_bytes_before{}, triangles_before{};
    u64                      texture_bytes{}, triangles{};   // after the applied steps
    u32                      texture_count{};
    std::vector<std::string> largest;                        // the heaviest textures as shipped, at most 3 names
    std::vector<TextureStep> textures;                       // applied steps
    std::vector<MeshStep>    meshes;                         // applied steps
    // Report mode: what fitting would reach.
    std::vector<MeshStep>    suggested_meshes;
    u64                      suggested_texture_bytes{}, suggested_triangles{};
    u64                      draws{}, live_lights{}, audio_bytes{}, probe_bytes{}, mesh_bytes{}, family_bytes{};   // the input's, never reduced
    u64                      later_bytes{};       // kept free for the levels still to come
    bool                     more_levels{};       // the map's last level judges the whole map

    // The map's textures, probe sets and models, its other levels included.
    u64  memory() const noexcept { return texture_bytes + probe_bytes + mesh_bytes + family_bytes + later_bytes; }
    bool over_memory(const QuestBudget& b) const noexcept { return memory() > b.memory_limit(); }
    bool over_triangles(const QuestBudget& b) const noexcept { return triangles > b.triangles; }
};

// Textures one at a time, the one with the most pixels per metre first, until the memory fits. First compression up to
// `sparsest`, as the game does it itself: surfaces, then glows and see-through materials, each first where a step frees a
// megabyte, then everything else. Then sizes are halved in rounds: every texture down to 2048 px (8x8 instead for one with a single level), surfaces and glows to
// 1024, then to kTextureFitFloor; a glow only when twice as sharp as any surface left. High range textures are never touched.
// What the limit did not need after all is undone, the smallest savings first. The levels still to come take part, so no level
// gives more than its share. Then mesh LOD (0.5, then 0.25, largest meshes first). Pure and deterministic: input order does not change the plan.
BudgetPlan plan_budget(const BudgetInput&, const QuestBudget&, const BudgetOptions& = {});

// A map's memory before it is exported: `levels` are its stock levels (stock_level_demand), `added` what the user put in.
// The export measures and fits the levels it has still to write the same way.
BudgetPlan plan_map_memory(std::span<const LevelDemand> levels, const LevelDemand& added, const QuestBudget&, const BudgetOptions&);

std::string stock_level_text(std::string_view lowspec_level);   // "mpl_lobby_b2_lowspec" as "mpl_lobby_b2"

// One entry per applied step and one QS.BUDGET.FITTED with their count and total; QS.BUDGET.SUGGEST per dimension over
// budget when the project keeps full size, else QS.BUDGET.OVER; QS.BUDGET.HEAVY per column no step can reduce. Whole-map
// triangles, mesh parts and placed objects are no warning: hidden rooms are not drawn (QuestMapWeight carries them).
Status report_budget(const BudgetPlan&, const QuestBudget&, std::string_view level, ConversionReport&);

// The whole map's weight from its levels' plans, in export order; the last one's memory is the map's.
QuestMapWeight map_weight(std::span<const BudgetPlan* const> levels, const QuestBudget&);

// Reads a texture header (the layout is shared by the PC and Quest files): the whole chain from the per-level
// byte table, streamed levels included. A texture whose payload sits in the GPU stream has no table; its resident
// levels share the stated payload size by texel count. Nothing when the header is short or inconsistent.
std::optional<BudgetTexture> budget_texture_from_header(std::span<const u8> header);
// The same chain, every layer of it, at Quest ASTC 4x4, the finest footprint Q4b keeps before raw: the planning
// estimate for a PC texture before it is encoded.
std::optional<BudgetTexture> budget_texture_from_pc_header_astc4x4(std::span<const u8> header);

// What a level costs: the closure of its load-list entries in `graph`, textures from their headers (Android:
// as stored; Win10: the 4x4 estimate), triangles of each model's near tier and each mesh list's draws, and their
// vertex and index bytes.
// Assets in `held_elsewhere` are left out.
Result<BudgetInput> measure_level_input(const AssetGraph& graph, std::span<const AssetKey> list_entries, platform::Platform,
                                        LevelLoad* load = nullptr,
                                        const std::set<AssetKey>* held_elsewhere = nullptr);

// One emitted row (Win10 type) as the budget counts it.
struct BudgetRow {
    u64                    type{};
    const std::vector<u8>* bytes{};   // never null
};
// Adds one export unit's rows to the columns no step reduces: the draws of its model and mesh list rows (the near
// tier, as triangles count), the runtime light rows of a scene row and the bytes of a sound bank row.
void count_budget_rows(BudgetInput&, std::span<const BudgetRow> unit_rows);
// Must-fail seam (quest_budget_tests --mutant count-misses-models): count_budget_rows skips model rows.
std::atomic<bool>& budget_rows_miss_models_for_tests() noexcept;

// The maximum over every `<name>_lowspec` load list in the Quest extract. A missing extract or no lowspec list
// is QUEST.CORPUS.MISSING.
Result<QuestBudget> derive_quest_budget(const std::filesystem::path& quest_extract);
// The same over Quest rows; a load list's level name comes from `level_names` (production: roster_level_names()).
Result<QuestBudget> derive_quest_budget(std::shared_ptr<const RowSource> quest, const NameOf& level_names);

// The (Win10 type, name) entries of a load list file of either platform.
Result<std::vector<AssetKey>> read_load_list(const std::filesystem::path& list_file, platform::Platform);

// meshopt_simplify of an indexed triangle list to about `ratio` of its triangles, borders locked.
// Deterministic; returns the input when it cannot simplify.
std::vector<u32> simplify_triangle_list(std::span<const float> positions_xyz, std::span<const u32> indices, float ratio);

}  // namespace echo::quest
