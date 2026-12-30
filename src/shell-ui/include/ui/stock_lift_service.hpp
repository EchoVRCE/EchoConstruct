#pragma once
// Runtime stock lifts for the Scripts panel: each requested script is lifted from the game install's
// own container on one worker thread, cached on disk under the app-data dir keyed by the container's
// SHA-256 plus script::stock_lift_version(), and handed back without the UI ever waiting.
#include <echo/scripting/stock_lift.hpp>
#include <ui/script_export.hpp>

#include <filesystem>
#include <functional>
#include <memory>
#include <stop_token>
#include <string_view>
#include <unordered_map>

namespace echo::ui {

using StockLifts = std::unordered_map<u64, std::shared_ptr<const script::StockLift>>;

// The game data folder that holds StreamingScriptWin10. Changing it drops the finished lifts.
void set_stock_lift_corpus(std::filesystem::path corpus);

// Queues `asset` unless it is finished or already queued. Never blocks. The request carries the calling thread's
// namer sources (ScopedIdNamer::current()); a request with none is refused with kLiftUnnamed (and asserts in debug).
void request_stock_lift(u64 asset);
inline constexpr std::string_view kLiftUnnamed = "it was not lifted: the editor had no names to give its parts";

// The finished lifts, by asset. A requested script absent here is still being lifted. A whole lift is
// offered (complete()) only when the recompile oracle proved its recompile identical to the stock script:
// from a shipped or filed verdict, else by running mod_load --lift-oracle for that script on the worker.
StockLifts stock_lift_results();

// The same decision as stock_lift_results gives, made on the calling thread: read from the disk cache or
// lifted, then verified by a filed verdict or a run of the recompile oracle. For an export, which must wait.
script::StockLift lift_stock_script_now(const std::filesystem::path& corpus, u64 asset, std::stop_token stop = {},
                                        const std::function<void()>& on_oracle_start = {});

// The same, decided by the shipped verdicts alone, so every PC gets the same answer. Never runs the oracle.
script::StockLift lift_stock_script_shipped(const std::filesystem::path& corpus, u64 asset);

inline constexpr std::string_view kNoShippedVerdict = "this version of the game's script isn't in the editor's list of checked scripts";

// The lift the editor offers for verification: a whole one, or one refused only for its Raw parts, whose nodes
// are edited through their generic property sheet. verify_stock_lift keeps either only on an `identical` verdict.
script::StockLift lift_for_editing(std::vector<u8> container, u64 asset, const script::NodeCatalog&);

// True while the worker runs the recompile oracle for `asset`.
bool stock_lift_verifying(u64 asset);

// Moves whenever a lift finishes or the corpus changes: what stock_lift_results() said is stale once it moves.
u64 stock_lift_generation();

// Stops the worker and joins it, so no lift outlives the editor's teardown or reads the static tables
// (the catalogue) after they are destroyed. Later requests start it again.
void shutdown_stock_lifts();

inline constexpr std::string_view kNeedsCompiler =
    "it hasn't been checked with this version of the game and editor, and checking it on this PC needs the script compiler. "
    "You can still change its values in the object's Details, and skip, delete or rewire its steps";
// True when the lift was refused only because no script compiler is installed to verify it.
bool stock_lift_needs_compiler(const script::StockLift&);

inline constexpr std::string_view kVerifyStopped = "the verification was stopped before it was done";

// The editability decision for one lift. The verdict we ship for exactly its C++ and `stock_dll_sha256`
// (script_fingerprint.hpp, lift_verdicts.tsv beside `files.census`) decides without a compiler; an empty
// `stock_dll_sha256` or `files.census` matches none. Otherwise it is checked on this PC: a whole lift stays whole
// only for an `identical` verdict filed under <data_root>/recompile_verdicts for its C++ and the SHA-256 of the stock
// container it was lifted from, running mod_load.exe (beside the executable) to file one when none is; any other
// outcome refuses it with the reason. `on_oracle_start` runs just before the oracle does; a stop request ends the
// oracle run. A script the committed census (`files.census`) marks `differs` is refused before any verdict is read.
// `shipped_only`: a lift the shipped verdicts don't know is refused with kNoShippedVerdict, whatever this PC has checked.
script::StockLift verify_stock_lift(script::StockLift, std::string_view stock_sha256, const std::filesystem::path& corpus,
                                    const script::NodeCatalog&, const std::filesystem::path& data_root, const ScriptCatalogFiles&,
                                    const std::function<void()>& on_oracle_start = {}, std::stop_token stop = {},
                                    std::string_view stock_dll_sha256 = {}, bool shipped_only = false);

}  // namespace echo::ui
