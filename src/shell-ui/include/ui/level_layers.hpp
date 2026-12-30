#pragma once

// The composite view (WEEK_PLAN_1016 D2): an open level is seen with its family (dist::level_family) --
// the parent chain, the host, the host's other sub-levels and the levels it hosts itself -- each loaded as
// a read-only layer. A layer owns its Document: no command stack outlives its import, so nothing journals
// it, and the export reads only the session's Document, so nothing of a layer ships.

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/document-model/carried.hpp>
#include <echo/document-model/document.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo_contracts.hpp>

namespace echo::ui {

enum class LayerRole : u8 { Parent, Host, Sibling, Child };

std::string_view layer_role_word(LayerRole) noexcept;

struct LayerPlan {
    u64       level{};
    LayerRole role{};
    // The layer the stock lightmap solve had loaded: the parent whose roster role is `parent` (the war room
    // under every combat map, stock or custom). Bakes include it until the user turns it off.
    bool in_bake{};
};

// Nearest parent first (up to the root), then the host, its other sub-levels, and the levels `level_hash`
// hosts; each level once and never `level_hash` itself. Refused when level_family refuses the level.
// A level the open one hosts is shown only when it is in `loaded_children` (EditorSession::loaded_children): the
// sub-levels the game loads with the level as it ships, not every roster child of the level it was made from.
Result<std::vector<LayerPlan>> plan_layers(u64 level_hash, std::span<const u64> loaded_children);

// The sub-levels level `level_hash` brings in, ascending: its roster children and the stock sub-levels its own
// scripts stream (dist::stock_script_streams), such as gauss's celebration rooms. A copy ships a copy of each
// (stock_copy_renames) and the editor shows them from that list. Empty when level_family refuses the level.
std::vector<u64> stock_sublevels(u64 level_hash);

// One ask for the layers of `level`. Every open, parent change and close moves `generation`, so a load
// started for an earlier ask (an earlier parent, or an earlier open of the same level) is never adopted.
struct LayerRequest {
    u64 level{};
    u64 generation{};
    friend bool operator==(const LayerRequest&, const LayerRequest&) = default;
};

struct LevelLayer {
    u64                                    level{};
    std::string                            name;
    LayerRole                              role{};
    std::shared_ptr<const model::Document> doc;
    bool                                   visible{true};   // editor only: the bake and the game ignore it
    bool                                   in_bake{};
    model::CarriedSet                      carried;   // the layer's own level files (its import's), read by a bake
    bool                                   planned_in_bake{};   // LayerPlan::in_bake: what the stock solve had loaded
};

// Tests only: ECHO_LAYER_MUTANT names one product regression to plant for a must-fail run (composite_layers,
// composite_bake). Read once per process; empty in the editor.
bool layer_mutant(std::string_view arm);

struct LayerLoad {
    std::vector<LevelLayer> layers;
    std::vector<Diagnostic> notes;   // Warnings: a planned level the corpus lacks or that does not import
};

// Imports each planned level of `level_hash` out of the corpus extract. `game_levels` is the roster's level
// hashes, sorted (importers::StockLevelSource::game_levels).
LayerLoad load_layers(const std::filesystem::path& corpus, std::span<const u64> game_levels, u64 level_hash,
                      std::vector<u64> loaded_children);

// The name Play and Export write the map under. A level hosted by a stock level (ProjectSettings::host_level_name)
// ships keyed to the host's sub-level it replaces, so the host's own load of that sub-level picks it up; refused
// (PLAY.HOST_NO_SUBLEVEL) when the project names a host but no sub-level, or (PLAY.HOST_SUBLEVEL) one the host
// does not load. Any other level keeps `map_name`.
Result<std::string> hosted_play_name(const persist::ProjectSettings& settings, std::string_view map_name);

// What Play and Export write for `map_name`, and the R4 acknowledgement that needs. `replaces` is set when the
// written name is a stock level's (`is_stock`): the Play panel shows `warning` and a tick labelled `ack_label`,
// and the export carries force_replace_stock only when the tick names `written`. A hosted level always
// replaces the host's sub-level, so its tick names that sub-level, not the name the user typed.
struct ExportTarget {
    std::string                written;
    std::optional<std::string> replaces;
    std::string                warning;
    std::string                ack_label;
    bool acknowledged_by(std::string_view tick) const { return replaces && tick == *replaces; }
};
using StockNameTest = std::function<bool(std::string_view)>;
Result<ExportTarget> export_target(const persist::ProjectSettings& settings, std::string_view map_name, const StockNameTest& is_stock);
// Replacing a stock level is the user's choice, so Export and Play say so and never refuse. The sentence
// names the stock level `target` replaces; Play's says only its test launch loads it. Empty when it replaces none.
std::string stock_replacement_message(const ExportTarget& target, bool play);
// Save as a copy: the map name that leaves `target`'s stock level as it is, the stock name plus
// "_copy" (then "_copy2", ...) and never one `is_stock` knows. Empty when it replaces none, and for a hosted level,
// which is always written under the sub-level it replaces.
std::string stock_copy_name(const persist::ProjectSettings& settings, const ExportTarget& target, const StockNameTest& is_stock);

// A custom host family (ProjectSettings::host_copy_suffix): the map ships under its own name, and beside it a copy
// of the stock host and of each of the host's other sub-levels, every copy named <stock name><suffix>. Each copy's
// files re-point the family's stock names to the copies (`renames`, the replaced sub-level -> the map), so the
// family is self-contained and the stock levels stay untouched. Play starts `host_copy`.
struct HostCopyPlan {
    std::string                                      host;        // the stock host
    std::string                                      host_copy;
    std::vector<std::pair<std::string, std::string>> siblings;    // the host's other sub-levels: stock -> copy
    std::vector<std::pair<std::string, std::string>> renames;     // host, the replaced sub-level, then siblings
};
std::string host_copy_name(std::string_view stock, std::string_view suffix);
// Refused when the project is not a custom host copy, its sub-level is not one the host loads, or a copy's
// name is invalid, a stock level's, or shared by two members.
Result<HostCopyPlan> host_copy_plan(const persist::ProjectSettings& settings, std::string_view map_name);

// The parent a level hosted in place of stock sub-level `replaces` must have: that sub-level's own parent.
// Unset when the roster records none.
std::optional<std::string> hosted_parent(std::string_view replaces);

// A stock level that loads sub-levels of its own (level_session_roles.tsv), with them by name.
struct HostChoice {
    std::string              host;
    std::vector<std::string> sublevels;
};
// The hosts among `levels` (stock level names), in their order.
std::vector<HostChoice> stock_hosts(std::span<const std::string> levels);

// The layers a bake includes: those whose bake toggle is on, shown or hidden, by name.
bool                     layer_in_bake(const LevelLayer&);
std::vector<std::string> bake_layer_names(std::span<const LevelLayer>);
// The bake toggles that differ from the stock solve's, hashed: 0 while every layer bakes as stock did. It is
// LightingFingerprints::layers, so turning a layer's bake toggle marks the lighting out of date.
u64 bake_layer_edits(std::span<const LevelLayer>);

// LAYERS.LOADING while the open level's layers are still loading (EditorSession::layer_load_in_flight): a
// bake, Play or Export started then would leave them (the war room under a combat map) out of the lighting.
std::optional<Diagnostic> layers_loading(std::optional<LayerRequest> pending, std::string_view what);

}  // namespace echo::ui
