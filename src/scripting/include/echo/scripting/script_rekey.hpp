#pragma once
// A stock level exported under a new name (X7) still runs its stock scripts, and some of them hold
// the stock level's own hash as a constant: dyson's e9a57ec3de8f10ac hands LOADLEVELNODE a level
// list naming stock dyson, whose apply unloads the renamed level, and the shared combat script
// d7c76b8bfc8f839c compares the match's level name against it. Such a script ships as a copy whose
// constants name the new level, under a map-scoped asset the level's CScriptCR rows are re-pointed
// to. Only immediates are re-keyed; a hash anywhere else in a script refuses the export.
#include <echo/document-model/document.hpp>

#include <filesystem>
#include <optional>
#include <span>
#include <utility>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace echo::script {

// CScriptResourceWin10: one 4-byte zero stub per script, which the load list names under the
// script's asset so the engine builds "/scripts/<asset>.dll" from that name.
inline constexpr u64 kScriptResourceType = 0x991421B41DE58370ull;

// StreamingScriptWin10: the script itself, as id, size and the DLL (on Quest the ELF).
inline constexpr u64 kStreamingScriptType = 0x06EACE9F64204FD0ull;

// Where `level_hash` sits in a PE32+ image: as the imm64 of a `mov r64, imm64` in an executable
// section, or anywhere else.
struct LevelHashScan {
    std::vector<std::size_t> immediates;   // file offsets of the 8 immediate bytes
    std::vector<std::size_t> elsewhere;
};
Result<LevelHashScan> scan_level_hash(std::span<const u8> dll, u64 level_hash, std::string_view subject);

// The DLL of stock script `asset`, from the corpus's StreamingScriptWin10 container. nullopt when
// the corpus holds no container for it (a script this map authors).
Result<std::optional<std::vector<u8>>> stock_script_dll(const std::filesystem::path& corpus, u64 asset);

// Every distinct scriptasset the document's CScriptCR rows name, ascending.
std::vector<u64> script_assets(const model::Document&);

// Points every CScriptCR row naming a key of `to` at its value. Returns the rows changed.
std::size_t repoint_script_rows(model::Document&, const std::unordered_map<u64, u64>& to);

// Where a corpus laid out from an exported map holds a script the map shipped: the name the engine
// loads it by, "/scripts/<asset>.dll".
std::filesystem::path carried_script_path(const std::filesystem::path& corpus, u64 asset);

struct LevelScriptDll {
    std::vector<u8> dll;
    bool            carried{};   // shipped by an exported map, not the game's own
};

// The DLL a level's rows run for `asset`: the game's own, else one a map shipped. nullopt when the
// corpus holds neither (a script this map authors, or a stock one this corpus does not hold).
Result<std::optional<LevelScriptDll>> level_script_dll(const std::filesystem::path& corpus, u64 asset);

struct ShippedScript {
    u64             source_asset{};   // what the level's rows name
    u64             asset{};          // what the map ships: source_asset when re-shipped unchanged
    std::vector<u8> dll;
    std::size_t     constants{};      // immediates re-keyed; 0 when re-shipped unchanged
};

// The scripts the map ships for `level` exported as `map_name`, other than those it compiles:
//   - under a new name, each script the rows name that holds the level's hash, copied with every
//     such immediate replaced by the map's hash, under map_scoped(map_name, "rekeyed/<source hex>");
//   - every other carried script (a reopened map's own), unchanged under its own asset.
// Under its own name a carried script names this level already, so a second export of a reopened
// map ships the first export's scripts byte for byte. Refuses, Blocking:
//   SCR.REKEY.UNPLACED   the hash also sits somewhere that is not an immediate
//   SCR.REKEY.CONTAINER  a stock script's container does not open
Result<std::vector<ShippedScript>> level_scripts_for_export(const model::Document&, const std::filesystem::path& corpus,
                                                            std::string_view level, std::string_view map_name);
// The same with the source levels of the kits the map holds (K4, FROMSCRATCH_PLAN §10.5): a script
// whose immediates name a kit's source level is copied with each replaced by the map's hash, under
// map_scoped(map_name, "kit/<source hex>") ("rekeyed/" when it also names `level`). Same refusals.
Result<std::vector<ShippedScript>> level_scripts_for_export(const model::Document&, const std::filesystem::path& corpus,
                                                            std::string_view level, std::string_view map_name,
                                                            std::span<const std::string> kit_sources);
// The same with a stock family renamed (stock name -> copy name): an immediate naming a renamed level takes its
// copy's hash, so a copy of a level whose scripts stream its sub-levels streams the copies' (stock_copy_companions).
Result<std::vector<ShippedScript>> level_scripts_for_export(const model::Document&, const std::filesystem::path& corpus,
                                                            std::string_view level, std::string_view map_name,
                                                            std::span<const std::string> kit_sources,
                                                            std::span<const std::pair<std::string, std::string>> level_renames);
namespace detail {
// ShipsStockUnchanged: a renamed level also ships every stock script its rows run unchanged, under its own asset.
enum class RekeyMutant : u8 { None, ShipsStockUnchanged };
void set_rekey_mutant(RekeyMutant) noexcept;
}  // namespace detail

// The export check for a renamed level: no script shipped beside the map (`shipped`, asset -> DLL)
// and no stock or carried script its rows run may hold the level's hash. Refuses SCR.REKEY.STOCK_SELF
// naming the script and the count.
Status check_no_stock_self(const model::Document&, const std::unordered_map<u64, std::span<const u8>>& shipped,
                           const std::filesystem::path& corpus, std::string_view stock_level);
// The same over several stock levels: the renamed level's own and every kit source the map holds.
Status check_no_stock_self(const model::Document&, const std::unordered_map<u64, std::span<const u8>>& shipped,
                           const std::filesystem::path& corpus, std::span<const std::string> stock_levels);

// The null actor: what 493 stock actordata rows name, and what CScriptInstance::RefreshActors resolves an
// actor the level does not hold to ({-1, 0xFFFF}), so a row naming it binds the same without a failed lookup.
inline constexpr u64 kNoActor = ~0ull;

// Script actordata rows naming an actor of the source level that the document deleted.
std::size_t deleted_actor_refs(const model::Document&);
// Points each such row at kNoActor. Returns the rows changed.
std::size_t retarget_deleted_actor_refs(model::Document&);

}  // namespace echo::script
