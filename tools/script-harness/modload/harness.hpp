#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <echo_contracts.hpp>
#include <echo/scripting/build.hpp>
#include <echo/scripting/codegen.hpp>
#include <echo/scripting/flow_facts.hpp>
#include <echo/scripting/graph.hpp>
#include <echo/scripting/graph_commands.hpp>

#include <functional>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <vector>

// The text values of 4.6.3's `s` corpus. The helper ledger and the boundary text pass both start from
// this list, so the corpus 4.7 cites cannot drift from the one the ledger runs.
inline constexpr const char* kBoundaryTexts[] = {"", "a", "z", "`", "{", "A", "Z", "@", "[", "abc", "aZ9_",
                                                 "Ab9_xYz", "\xC3\xA9", "\xFF"};

// n bytes cycling a..z; 4.6.3 uses 62 and 63, one short of a full text slot and exactly full.
inline std::string boundary_text_of_length(std::size_t n) {
    std::string s;
    for (std::size_t k = 0; k < n; ++k) s += static_cast<char>('a' + k % 26);
    return s;
}

// `mod_load --toolchain`: discovery, the no-toolchain controls, pe_validate on the stock corpus and
// its must-fail controls, and a freestanding build.
int run_toolchain_check(int argc, char** argv);

// `mod_load --differential`: stock next_node vs ours, both executed on the CPU.
int run_differential(int argc, char** argv);

// `mod_load --literals`: S2's literals and variables, stock vs ours, executed on the CPU.
int run_literal_differential(int argc, char** argv);

// `mod_load --authored`: SV2 graphs built through the editor's edit API, run against hand-written
// expectations, with one ablation per new channel.
int run_authored_check(int argc, char** argv);

// `mod_load --drive`: one graph DLL under the engine's start-up, per-frame update gates and clock.
int run_drive(int argc, char** argv);
// `mod_load --drive-graph`: --drive on a DLL built at run time from a checked-in graph file.
int run_drive_graph(int argc, char** argv);

// `mod_load --expr-sweep` (I2's class sweep) and `mod_load --host-check` (I8's acceptance).
int run_expr_sweep(int argc, char** argv);
int run_host_check(int argc, char** argv);
namespace echo::script { class ScriptModule; }
// The value stock leaves in an input it does not use: ~0 for a symbol, an empty string an author typed for
// text (codegen reads absent text, the zeroed member, as an unset input), zero otherwise.
inline echo::script::Literal neutral_literal(echo::script::PinType t) {
    using echo::script::PinType;
    echo::script::Literal l{t, t == PinType::Symbol || t == PinType::SoundSymbol ? ~echo::u64{0} : 0, {}};
    l.empty_text = t == PinType::Text || t == PinType::FixedText;
    return l;
}

// A placed expression starts with its number and true/false inputs set (add_node), and set_literal refuses a
// value the node already holds.
inline bool holds_literal(const echo::script::AuthoredGraph& g, echo::u32 node, const std::string& port,
                          const echo::script::Literal& value) {
    const echo::script::GraphNode* n = g.node(node);
    if (n == nullptr) return false;
    const auto held = n->literals.find(port);
    return held != n->literals.end() && held->second == value;
}

// `mod_load --import-all`: every proven script imported as a graph, lowered, built and run against stock.
int run_import_all(int argc, char** argv);
// The catalogue at catalog_dir with these classes' helper rows and verdicts left out, written to dir with the ledger
// resealed over the verdicts it keeps. Prints a FAIL line and returns false when it cannot.
bool write_catalog_without(const std::filesystem::path& catalog_dir, const std::set<std::string>& without,
                           const std::filesystem::path& dir);
int run_script_points(int argc, char** argv);
int run_cross_keys(int argc, char** argv);
int run_const_sites(int argc, char** argv);
int run_const_store(int argc, char** argv);
int run_point_drag(int argc, char** argv);
int run_next_node(int argc, char** argv);
// `mod_load --stock-edits`: X1b's rewire, bypass, disable-branch and delete exported through X1a.
int run_stock_edits(int argc, char** argv);
// `mod_load --node-spec`: S3 P0's slice: one stock node rebuilt through the edit functions, run beside stock's body.
int run_node_spec(int argc, char** argv);
// `mod_load --class-spec`: C4. Our Bind and Get for every placeable game class against the shipped ones.
int run_class_spec(int argc, char** argv);
// `mod_load --f9-families`: S3 P7. Node slices over the F9 family types' stock placements, merged into the
// ledger, and the SC3 table: each family type's tier, proven forms and what keeps the rest unproven.
int run_f9_families(int argc, char** argv);

// This executable run with `args`, its output written to `log`; nullopt when it could not start or
// ran past the timeout (and was killed), else its exit code.
std::optional<unsigned long> run_self(const std::vector<std::wstring>& args, const std::filesystem::path& log,
                                      unsigned long timeout_ms);

struct DriveLog {
    std::vector<std::string> behaviour;   // the lines two modules must print identically
    std::string verdict;                  // the "DRIVE PASS|FAIL ..." line
    std::size_t traces = 0, snapshots = 0;
};
DriveLog read_drive_log(const std::filesystem::path& log);
int run_schema_all(int argc, char** argv);
int run_view_graph(int argc, char** argv);
// The --literals differential on each asset, compiling `rebuild(asset, lifted)` in place of the lifted graph.
// The lifted graph's `asset` is the script's shown name; `asset` here is its key.
// `verdict` gets "equal" when every node record, the graph entries and the variables match stock.
using LiftedRebuild = std::function<echo::Result<echo::script::ScriptGraph>(echo::u64 asset, const echo::script::ScriptGraph&)>;
using RebuiltVerdict = std::function<void(echo::u64 asset, const std::string& status, const std::string& first_difference,
                                          std::size_t nodes_compared)>;
// The lifted graph is the runtime lift (lift_stock_graph), the one producer the editor and stock_lift use;
// `plant_flow` is passed through to it.
bool rebuilt_differentials(const std::filesystem::path& corpus, const echo::script::NodeCatalog& catalog,
                           const std::filesystem::path& catalog_dir, const std::filesystem::path& work,
                           const std::vector<echo::u64>& assets, const LiftedRebuild&, const RebuiltVerdict&, std::string& why,
                           void (*plant_flow)(echo::script::FlowFacts&) = nullptr);
// An engine input whose member is not its value type's natural width (a real2/3/4 under the float type,
// a 4-byte rtpc id under the sound type): the type it holds and the bytes its shipped Get copies.
struct InputWidth { int valtype; int width; };
std::map<echo::u64, InputWidth> input_widths(const echo::script::TypeSchema& s);
// `cls`'s `Get` in a loaded module of ours (`module` is its HMODULE), asked for every key the shipped
// `Get` dispatches on: empty when each key answers its own slot's bytes and every other name in
// `vocabulary` is left alone, otherwise the first difference.
std::string get_round_trip_problem(void* module, const echo::script::ScriptModule& m, const std::string& cls,
                                   const std::vector<echo::u64>& keys, const std::vector<echo::u64>& vocabulary,
                                   const std::map<echo::u64, InputWidth>& widths = {});
// `mod_load --chain`: a lifted script generated, built through the SC6 cache, host-checked and driven
// beside stock under the same scenarios.
int run_chain(int argc, char** argv);
// --lift-oracle's subject: the C++ lift of a stock script, which drives both modules, and the C++ the
// editor recompiles its imported graph to, which is what ours is built from.
struct OracleLift {
    echo::script::ScriptGraph lifted;
    echo::script::FlowApplied applied;
    std::string               cpp;
    // stock's node id -> ours, where the recompiled graph numbers a node differently
    std::map<echo::u64, echo::u64> our_ids;
    // Non-empty: a node slice (--node-spec). Only these stock nodes' records are compared; the rest of
    // the module (variables, routing, entries, save) is the slice's scaffold, not stock's.
    std::set<echo::u64> only_nodes;
};
// What stock's save held, the sites a save/load mutant can break: running threads, and the variables
// saved with a value other than a freshly allocated graph's. threads -1: no save was made.
struct SaveSites {
    int                     threads = -1;
    std::vector<echo::u64>  changed;
    int                     shutdown_logged = 0;   // script functions whose stock shutdown step logged a call
};
// With --interpret: `frames` frames of the whole script beside stock's (--frames), and both sides' time (--speed).
void set_long_run(std::size_t frames, bool speed);
struct OracleOutcome {
    std::string status;   // "equal", "differs", or why nothing was compared
    std::string first_difference;
    bool        defaults_gap{};
    std::size_t nodes_compared{}, routes_compared{}, stock_faults{}, masked_chars{};
    SaveSites   save_sites;
};
// The --literals differential of `lift.cpp`, built with `toolset`, against the stock DLL in `container`.
OracleOutcome oracle_differential(const echo::script::MsvcToolset&, const echo::script::SchemaTable&, echo::u64 asset,
                                  const std::filesystem::path& container, const std::filesystem::path& work, const OracleLift&);
echo::script::SchemaTable load_harness_schema(const std::filesystem::path& catalog);
// --text-corpus boundary (HELPER_CLASS_DESIGN 4.7): every text input also runs over the boundary text corpus.
void set_text_corpus_boundary(bool on);
// --assume-pure <CLASS>: a harness row treats a pure-call table entry as proven though its engine function is
// unread there. False for a class the table does not list.
bool assume_pure_call(std::string_view name);
// The calls of a pure class this process sorted into a compared record or boundary pass (--expect-pure-reads).
std::size_t pure_calls_compared();
int run_pure_order_selftest();
// Harness must-fails, each handing a body too short a parameter block: `short_rebind_block` gives a script
// function's rebind 128 bytes (59d6fe10 has eight texts), `short_node_block` gives node bodies 256 bytes.
// `pure_unwired` hands every class the unmarked engine function, so no call is compared as pure.
// `cut_early` cuts a loop without end after 500 calls, too few to judge its script by.
// `lost_loop_counters` sets the rebuilt script's loop counters to 0 after each load.
// False for any other name.
bool set_harness_mutant(const std::string& name);
// `mod_load --lift-oracle`: the C++ lift of every stock script, recompiled the editor's way and run
// against the stock DLL.
int run_lift_oracle(int argc, char** argv);
// `mod_load --lift-blockers`: every reason each stock script's lift is not whole, one row per script.
int run_lift_blockers(int argc, char** argv);
// HELPER_CLASS_DESIGN 4.6: the helper execution check and the ledger it writes; helper_exec.cpp
int run_helper_exec(int argc, char** argv);
int run_helper_ledger_current(int argc, char** argv);
// One --lift-blockers row's list for a script: `class=count,...`, sorted; empty when the lift is whole.
std::string lift_blocker_list(std::vector<echo::u8> container, echo::u64 asset, const echo::script::NodeCatalog& catalog);
struct LiftedScript {
    std::string cpp;
    std::vector<std::string> types;          // every class the module binds, for the host check
    std::filesystem::path stock_dll;         // the shipped module, written under the work dir
    std::vector<std::string> variables;      // "<name hash> <type hash> <size> <name>", hex hashes
};
// The script lifted and generated as the --literals census does it, with the exits of `flip_node` (a
// branch or exit stub) swapped first when it is not 0.
bool lift_for_chain(const std::filesystem::path& corpus, const std::filesystem::path& recon,
                    const std::filesystem::path& catalog, const std::filesystem::path& work, echo::u64 asset,
                    echo::u64 flip_node, LiftedScript& out, std::string& why);
// Containers by asset hash, and the scripts the gamemode levels' CScriptCRWin10 rows reference.
std::map<echo::u64, std::filesystem::path> index_containers(const std::filesystem::path& dir);
bool gamemode_assets(const std::filesystem::path& corpus, std::set<echo::u64>& out, std::string& why);

inline std::vector<echo::u8> read_bytes(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::vector<echo::u8>((std::istreambuf_iterator<char>(in)),
                                 std::istreambuf_iterator<char>());
}

// The StreamingScriptWin10 container the shipped scripts arrive in, built around our own module so
// the SAME stage-1 reader that scans the shipped DLLs can be pointed at ours. That is what makes
// an emitted-vs-shipped comparison a diff of one instrument's output rather than two.
inline std::vector<echo::u8> package(const std::filesystem::path& dll,
                                     const std::filesystem::path& pdb) {
    std::vector<echo::u8> c;
    const auto put64 = [&](echo::u64 v) {
        for (int i = 0; i < 8; ++i) c.push_back(static_cast<echo::u8>(v >> (8 * i)));
    };
    const auto put32 = [&](echo::u32 v) {
        for (int i = 0; i < 4; ++i) c.push_back(static_cast<echo::u8>(v >> (8 * i)));
    };
    const std::vector<echo::u8> db = read_bytes(dll), pb = read_bytes(pdb);
    put64(0x1111111122222222ULL);
    put64(0xaaaaaaaabbbbbbbbULL);
    put32(static_cast<echo::u32>(db.size()));
    c.insert(c.end(), db.begin(), db.end());
    put32(static_cast<echo::u32>(pb.size()));
    c.insert(c.end(), pb.begin(), pb.end());
    return c;
}
