#pragma once
// F11 v2.1 P1 (MATERIALS_DESIGN §5.1, §5.3, §10): what each (base, pass) can draw, why a material can't draw what is
// wanted, and the drawable fixes. Every offer is a real stock (base, pass) the game ships (P-1).
#include <ui/material_api.hpp>

#include <echo/renderer/material_scene.hpp>

#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace echo::ui {

enum MaterialCap : u32 { kCapColour = 1u << 0, kCapBaseMap = 1u << 1, kCapNormalMap = 1u << 2, kCapBump = 1u << 3,
    kCapMetal = 1u << 4, kCapRough = 1u << 5, kCapSurfaceMap = 1u << 6, kCapGlow = 1u << 7, kCapGlowMap = 1u << 8,
    kCapCutoff = 1u << 9, kCapSeeThrough = 1u << 10, kCapOpacityMap = 1u << 11, kCapPreviewExact = 1u << 12,
    kCapTiling = 1u << 13 };   // MATED S0: a uvtransform group the base compiles (P1 sets it from tiling_facts)
constexpr u32 kCapCount = 14;
const char* cap_name(u32 single_bit) noexcept;   // "glow", "normal_map", ...: the agent's spelling
inline bool g_mutant_caps_tex_on_engine_input = false;   // must-fail: a map socket opens on an engine-bound input

// A stock material drawn with one shaderset row: this level's first (weight 2^32 + users), then the catalog's (levels).
// `caps` is filled only when a caller ranks by it (pick_template with a non-zero want).
struct RowMaterial {
    u64          key{};
    MaterialPass pass{MaterialPass::Other};
    u64          weight{};
    u32          caps{};
};

// Stock bytes for the index's worker: its own corpus reader, never the controller's (material_scene.hpp:87-90).
class StockBytes {
public:
    explicit StockBytes(std::filesystem::path corpus) : corpus_(std::move(corpus)) {}
    std::shared_ptr<const std::vector<u8>> get(u64 key) const;

private:
    std::filesystem::path                                                    corpus_;
    mutable std::mutex                                                       mutex_;
    mutable std::unique_ptr<render::MaterialProvider>                        provider_;
    mutable std::unordered_map<u64, std::shared_ptr<const std::vector<u8>>> cache_;
};

struct IndexInputs {   // UI-thread snapshot; the worker reads only this
    struct Base {
        u64                     key{};
        importers::ShadersetRow row;    // its display row: this level's, else the catalog's first
        BaseReach               reach{};
        u32                     uses{};
    };
    std::vector<Base>                                                       bases;   // this level's first
    std::vector<std::pair<importers::ShadersetRow, std::vector<RowMaterial>>> row_materials;   // pass unset (worker reads it)
    std::vector<std::pair<importers::ShadersetRow, std::vector<codecs::ShaderInputInfo>>> row_inputs;
    std::shared_ptr<StockBytes>                                             stock;
    std::string                                                             level;   // "<corpus>|<level>": staleness key

    const Base*                                  base(u64 key) const;
    std::span<const RowMaterial>                 materials_on(const importers::ShadersetRow&) const;
    const std::vector<codecs::ShaderInputInfo>*  inputs_of(const importers::ShadersetRow&) const;
};
std::shared_ptr<const IndexInputs> capture_index_inputs(const EditorController&);   // UI thread only
std::string capability_index_key(const EditorController&);   // the level and catalog an index was built for
MaterialPass stock_pass(const IndexInputs&, u64 key);

struct CapEntry { u64 base{}; MaterialPass pass{}; u64 landing{};   // landing = the stock material the pass rebase lands on
                  u32 caps{}; BaseReach reach{}; u32 uses{}; std::optional<importers::ShadersetRow> row; };
class MaterialCapabilityIndex {
public:
    static std::shared_ptr<const MaterialCapabilityIndex> build(const IndexInputs&);   // any thread
    std::span<const CapEntry> entries() const noexcept { return entries_; }
    const CapEntry* find(u64 base, MaterialPass) const noexcept;
    double build_ms() const noexcept { return build_ms_; }

private:
    std::vector<CapEntry> entries_;   // sorted by (base, pass)
    double                build_ms_{};
};
// Null until built; the first call per level and catalog starts the worker. Never blocks.
std::shared_ptr<const MaterialCapabilityIndex> capability_index(const EditorController&);

u32 caps_of_graph(const MaterialGraph&);   // bit set iff the socket is enabled (pass-gated: Cutoff, SeeThrough)
u32 caps_in_use(const MaterialGraph&);     // enabled and set by the material itself (Socket::edited)
u32 caps_of_socket(const Socket&, MaterialPass);
const RowMaterial* pick_template(std::span<const RowMaterial> row_materials, MaterialPass, u32 want_or_in_use);   // shared with rebase_material
Result<MaterialGraph> base_graph(const IndexInputs&, u64 stock_base, MaterialPass);

struct Drawability { u32 missing{}; std::vector<std::string> sentences; bool drawable() const { return missing == 0; } };
Drawability drawability(const MaterialGraph&, u32 wanted);

struct SuggestedSocket { EditedSocket id; std::string label; };   // label: the current material's name for it
struct Suggestion { u64 base{}; MaterialPass pass{}; std::string name; BaseReach reach{};
                    std::vector<SuggestedSocket> carried, dropped; };   // dropped never intersects want | in_use
std::vector<Suggestion> suggest(const EditorController&, ResourceId, u32 want, std::size_t limit);
Result<Suggestion> rebase_preview(const EditorController&, ResourceId, u64 base, MaterialPass);   // pure
Status rebase_material_to(EditorController&, ResourceId, u64 base, MaterialPass);                 // one undo entry

}  // namespace echo::ui
