#pragma once
// Helper classes in stock scripts (HELPER_CLASS_DESIGN 4.1, 4.2): the editor-authored description table
// HELPER_CLASSES.tsv, the generated execution ledger HELPER_LEDGER.tsv beside it, and the one export
// decision both feed. Frozen by H0; later packets fill the bodies, never the signatures.

#include <echo/scripting/graph_commands.hpp>

#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::script {

inline constexpr std::string_view kHelperClassesFile = "HELPER_CLASSES.tsv";
inline constexpr std::string_view kHelperLedgerFile = "HELPER_LEDGER.tsv";
inline constexpr std::string_view kHelperClassesHeader =
    "class\tkind\tfriendly\tcategory\tinputs\toutputs\tsteps\talias\ttemplate\tdomain\tmissing\tnote";
inline constexpr std::string_view kHelperLedgerHeader =
    "class\tkind\tkey\tmodules_with_body\tmodules_run\tvectors\texec\tstructure\twrites\twhy";

// A saved wire into a member a helper row computes itself (4.4): kept as stored, this finding, Fix id below.
inline constexpr std::string_view kHelperPortOutputCode = "SCR.GRAPH.HELPER_PORT_OUTPUT";
inline constexpr std::string_view kHelperRemoveWireFix = "helper.remove_wire";
std::string helper_port_output_text(std::string_view friendly, std::string_view member);
// A ledger whose seal does not match its lines (warning, never blocking): every helper is then refused.
inline constexpr std::string_view kHelperLedgerSealCode = "SCR.GRAPH.HELPER_LEDGER_SEAL";
std::string helper_ledger_seal_text(std::string_view file);

struct HelperPort   { std::string member; char type{}; };                  // "a.x", 'f'; type in f i b q s a
struct HelperOutput { std::string member; char type{}; std::string ref; };  // "#n" step n | "n" input n (identity) | "?" (missing only)
enum class HelperKind : u8 { Row, Routine, Data, InlineOnly };
struct HelperClass {
    std::string cls, friendly, category, alias, domain, missing, note;
    HelperKind kind{};
    u64 key = 0;                         // helper_row_key(*this), filled by the loader (4.1); no hand-written version
    bool templ = false;
    std::vector<HelperPort>   inputs;    // operand order
    std::vector<HelperOutput> outputs;   // empty only for a pass-through row
    std::vector<std::string>  steps;     // empty iff missing set, all outputs identity, pass-through, or kind Data / InlineOnly
};
bool is_checked(const HelperClass&);     // kind Row|Routine and missing empty: THE checked set (RA2), every consumer calls this
struct HelperTable {
    std::vector<HelperClass> rows;
    const HelperClass* find(std::string_view cls, HelperKind kind = HelperKind::Row) const;   // nullptr: none
};
// Missing file = empty table. H0 reads the header only: a file with rows is refused until H1's parser lands.
Result<HelperTable> load_helper_table(const std::filesystem::path& catalog_dir);
u64 helper_row_key(const HelperClass&);  // FNV-1a 64, 4.1; hex in files (H1)

// CannotConfirm (ledger letter C, R-H2-1): the game's own body could not be trusted to run (an unbound import, a contained
// fault). It is not a Pass, so export refuses it, but it is no claim that our node differs, so the check's run does not fail.
enum class HelperVerdictKind : u8 { Pass, Fail, NotRun, CannotConfirm };
struct HelperVerdict {
    std::string cls; HelperKind kind{}; u64 key = 0;
    u32 modules_with_body = 0, modules_run = 0, vectors = 0;
    HelperVerdictKind exec{}, structure{};   // both must be Pass
    std::vector<std::string> writes;          // measured written set: member names only (4.6.2)
    std::string why;   // our words; names a vector index, member or module stem, never a stock value
};
struct HelperLedger {
    std::vector<HelperVerdict> rows;
    bool sealed = false;   // false: the file's seal did not match its lines; find() then returns nullptr for everything
    const HelperVerdict* find(std::string_view cls, HelperKind kind, u64 key) const;
};
// Missing file = empty ledger; a seal mismatch = empty ledger plus warning finding SCR.GRAPH.HELPER_LEDGER_SEAL (never
// blocking). H0 reads the seal and header only: a ledger with verdict rows is refused until H2's parser lands.
Result<HelperLedger> load_helper_ledger(const std::filesystem::path& catalog_dir);
std::string ledger_seal(std::span<const std::string> data_lines);   // FNV-1a 64 hex over the lines joined by '\n'
// The export decision for one row, shared by the catalogue, the agent docs and the tests: empty = compiles (H1).
std::string helper_refusal(const HelperClass&, const HelperLedger&);
// The one place a row becomes a catalogue entry, used by NodeCatalog::load (4.4) and the harness (4.6.1) (H1).
NodeTypeInfo make_helper_entry(const HelperClass&, std::string unsupported);

}  // namespace echo::script
