#pragma once
// S3 P1: proof keys (grammar S3_DESIGN 4.3), the recorder that names the keys a graph's code is made of, the
// per-node code fragments the sufficiency check compares, and the ledger of keys proven equal to the game's own
// compiled code (data/scripts/proven_features.tsv, I-S3).
//
// N1 (design decision 2): a wired input's accessor inlines its upstream operator and expression DAG, so a
// consumer's fragment holds its producers' code. The consumer's `in:` key names only the source form; the
// producers' keys are attributed to the consumer as well (a multiset, so Add(Add(a,b),c) differs from
// Add(a,b)), and values never enter a key. A correct wire from proven producers therefore matches.

#include <echo/scripting/codegen.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo_contracts.hpp>

#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::script {

namespace detail {
// Must-fail arms (proof_tests). DropAxis* writes `*` for that axis; NoClosure stops attributing producers' keys
// to their consumer; KeyIncludesLiteralValue puts the literal's bits in an `in:` key; ProvenOnType tiers a node
// by its class's `node:` key alone; the Ledger* arms skip one freshness digest; GetVariableAsWire keys a Get Variable
// wired into an engine node as `plain` instead of the variable read it lowers to; DropShape drops the `shape:` keys;
// DropOrder, DropParamName, DropGet and DropLane drop one axis each: the `order=` and `param=` shapes, the
// producer class `get:` keys and a read's lane in a `tree:` body; PlantUnkeyedBranch gives the first node of each class one more statement, code that no key records.
enum class ProofMutant : u8 {
    None, DropSrc, DropTc, DropYld, DropDelay, DropRowform, DropPos, NoClosure, KeyIncludesLiteralValue,
    ProvenOnType, LedgerIgnoresFingerprint, LedgerIgnoresCatalogDigest, GetVariableAsWire, DropOutPort,
    LedgerIgnoresOracle, LedgerIgnoresCorpus, DropTree, DropSave, CorpusSizeOnly, DropShape, PlantUnkeyedBranch,
    DropOrder, DropParamName, DropGet, DropLane
};
}  // namespace detail

// One parsed key: the family (`node`, `in`, ...) and its `:`-separated fields. print(parse(k)) == k.
struct FeatureKey {
    std::string              family;
    std::vector<std::string> fields;
};
Result<FeatureKey> parse_feature_key(std::string_view key);
std::string        print_feature_key(const FeatureKey&);

// The keys of every node of `g` (id 0: the module), interned into the module's tables.
void record_features(const AuthoredGraph& g, const NodeCatalog& c, GeneratedModule& out,
                     detail::ProofMutant mutant = detail::ProofMutant::None);

// fragment(n) of S3 4.3: `execute_node_<id>`'s body, the accessors of its inputs and its next_node rows. Id 0 holds
// the module's save_graph and load_graph.
std::map<u32, std::string> node_fragments(std::string_view cpp);
// The module fragment (id 0) normalized further: its counts and repeated per-entry rows are values, not axes.
std::string normalize_module_fragment(std::string_view fragment);
u64 fragment_hash(std::string_view normalized);

// S3 4.3 sufficiency: within each group of nodes with equal key multisets, one normalized fragment. Each sample is
// one node of one generated module.
struct SufficiencySample { std::string label; u32 node{}; std::vector<std::string> keys; std::string fragment; };
std::vector<SufficiencySample> sufficiency_samples(std::string_view label, const GeneratedModule&);
struct SufficiencyConflict { std::string keys; const SufficiencySample* a{}; const SufficiencySample* b{}; };
std::vector<SufficiencyConflict> sufficiency_conflicts(std::span<const SufficiencySample>);

enum class Proof : u8 { Proven, Unchecked, EngineRead, Unavailable };
std::string_view proof_name(Proof) noexcept;

// What a ledger was proven against. A ledger whose stamp differs from the reader's in any field is stale.
struct LedgerStamp {
    std::string codegen_fingerprint, oracle_fingerprint, catalog_digest, corpus_digest;
};

class ProofLedger {
public:
    // Header `## codegen_fingerprint <hex> oracle_fingerprint <hex> catalog_digest <hex> corpus_digest <hex>`, then
    // `key<TAB>sources<TAB>first_source` rows, sources comma-separated. A missing file is `none()`'s state with
    // the reason; a malformed row refuses SCR.PROOF.LEDGER.
    static Result<ProofLedger> load(const std::filesystem::path& tsv, const LedgerStamp& expected,
                                    detail::ProofMutant mutant = detail::ProofMutant::None);
    static Result<ProofLedger> parse(std::string_view text, const LedgerStamp& expected,
                                     detail::ProofMutant mutant = detail::ProofMutant::None);
    // The stamp a ledger's header names; nullopt without a complete header.
    static std::optional<LedgerStamp> stamp_of(std::string_view text);
    static std::optional<LedgerStamp> stamp_of_file(const std::filesystem::path& tsv);
    static ProofLedger none();

    bool stale() const noexcept { return stale_; }
    // Which stamp fields moved, e.g. "the oracle and the game's scripts changed"; empty when fresh.
    const std::string& stale_reason() const noexcept { return stale_reason_; }
    bool empty() const noexcept { return sources_.empty(); }
    // Distinct per parse or load, shared by copies: what a cache judged by this ledger keys on.
    u64  generation() const noexcept { return generation_; }
    bool proven(std::string_view key) const noexcept;
    std::span<const std::string> sources(std::string_view key) const;
    // Every proven key that starts with `prefix`, in order.
    std::vector<std::string_view> keys_with_prefix(std::string_view prefix) const;
    // The proven keys of one complete-form part (complete_form_prefixes): `|`-separated alternatives, each a
    // prefix ending at a field boundary (`:`) or a whole key.
    std::vector<std::string_view> keys_of_form(std::string_view part) const;
    // `key<TAB>sources<TAB>first_source` rows under a header; parse(text(...)) round-trips.
    static std::string text(const LedgerStamp& stamp, const std::map<std::string, std::vector<std::string>, std::less<>>& sources);

private:
    std::map<std::string, std::vector<std::string>, std::less<>> sources_;
    bool        stale_{};
    std::string stale_reason_;
    u64         generation_ = next_generation();

    static u64 next_generation() noexcept;
};

struct ProofGap { u32 node; std::string key; std::string why; };   // why: no_proof | stale | raw
struct ProofReport { Proof tier{Proof::Unchecked}; std::vector<ProofGap> gaps; std::size_t features{}; };
ProofReport proof_report(const GeneratedModule&, const ProofLedger&, detail::ProofMutant mutant = detail::ProofMutant::None);

// The palette summary (never a gate): Proven when one complete form is proven (the class's `node:`/`get:` key,
// an `in:` key for every input port and, with exits, its first exit's row), Unavailable when the catalogue
// cannot place the type, else Unchecked.
Proof node_type_proof(const NodeTypeInfo&, const ProofLedger&);
// The parts a complete form needs, each matched by at least one proven key (ProofLedger::keys_of_form): the class
// key, every input port's fill and, with exits, the first exit's row.
std::vector<std::string> complete_form_prefixes(const NodeTypeInfo&);
// "<port>: <src>,<src>" per input port with at least one proven source form.
std::vector<std::string> proven_forms(const NodeTypeInfo&, const ProofLedger&);

std::string_view codegen_fingerprint();
// The lift oracle's source fingerprint (cmake/oracle_fingerprint.cmake), the one the census stamps.
std::string_view oracle_fingerprint();

// The census door (I-S3). A stock script whose recompile the oracle judged equivalent proves every key its module
// is made of. The ledger is game-derived, so it is generated from the user's own corpus into the editor's data
// folder and never shipped.
//
// One `<asset hex16><TAB><node><TAB><key>` row per distinct (node, key) of an equivalent module.
std::string census_feature_rows(u64 asset, const GeneratedModule&);
// key -> `census:<asset hex16>` sources, from census feature rows; a malformed row refuses SCR.PROOF.LEDGER.
Result<std::map<std::string, std::vector<std::string>, std::less<>>> census_ledger_sources(std::string_view rows);
// One `<asset hex16><TAB><node><TAB><fragment hash hex16>` row per fragment of an equivalent module.
std::string census_fragment_rows(u64 asset, const GeneratedModule&);
// S3 4.3 over the census: nodes are grouped by their key set (node 0, the module: its save:/global: keys), and a
// group whose members' fragments differ is a conflict. Every key of a conflicting set is dropped: none is proven.
struct CensusConflict { std::string keys; std::string a, b; };   // a, b: `<asset hex16>:<node>`
struct CensusSufficiency {
    std::vector<CensusConflict> conflicts;
    std::set<std::string>       dropped;
    std::size_t                 samples{}, shared_sets{};
};
Result<CensusSufficiency> census_sufficiency(std::string_view feature_rows, std::string_view fragment_rows);
// The ledger's catalog_digest: the catalogue directory's files by relative path and the exit pins by file name, so
// the editor's copy beside its executable and the source checkout's agree.
std::string proof_catalog_digest(const std::filesystem::path& catalog_dir, const std::filesystem::path& exit_pins);
// One proof_corpus_digest call: the files it saw, and those whose bytes it read because the cache had no row for
// their path, size and write time.
struct CorpusDigestCount { std::size_t files{}, hashed{}; std::uintmax_t bytes_hashed{}; };
// The ledger's corpus_digest: the game's script containers (`StreamingScriptWin10`, the census's only game input) by
// file name and SHA-256 of their bytes, so a patch that keeps every size still moves it. `cache_file`, when given,
// keeps each file's SHA-256 under its path, size and write time: an unchanged folder (about 200 MB) is not read again.
// CorpusSizeOnly digests names and sizes only (the stamp before content hashing).
std::string proof_corpus_digest(const std::filesystem::path& scripts_dir, const std::filesystem::path& cache_file = {},
                                CorpusDigestCount* count = nullptr, detail::ProofMutant mutant = detail::ProofMutant::None);
// <editor data root>\proof\corpus_digests.tsv, proof_corpus_digest's cache for the editor.
std::filesystem::path proof_corpus_digest_cache_file(const std::filesystem::path& data_root);
// <editor data root>\proof\proven_features.tsv, the file the editor loads and the census writes.
std::filesystem::path proven_features_file(const std::filesystem::path& data_root);

}  // namespace echo::script
