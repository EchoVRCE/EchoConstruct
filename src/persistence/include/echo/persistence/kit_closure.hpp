#pragma once
// The kit closure (FROMSCRATCH_PLAN §10.4; K1 builds it).
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <echo/document-model/carried.hpp>
#include <echo/document-model/kit.hpp>
#include <echo_contracts.hpp>

namespace echo::kits {

struct ClosureRoot {
    u64  nodeid{};
    Role role{Role::Spawn};
    bool reparent{false};   // K-5: the closure does not walk this root's parent chain
    bool placed{false};     // the recipe says the root is spatial where the pose rule cannot see it (a teleport destination)
};
struct ClosureMember {
    u64                        nodeid{};
    Naming                     naming{Naming::Mint};
    Pose                       pose{Pose::Fixed};
    Why                        why;
    std::optional<std::string> identity;   // model::gameplay_identity, when it has one
};
// A table a member owns that has no layout and emitter (KR11, KIT.CARRIED_ROW): make_kits fails on any.
struct CarriedRow { u64 owner{}; std::string table; };
// An out-of-kit reference that is not a member, an identity, parent-provided or a declared drop.
struct UnclassifiedRef { u64 from{}; std::string field; u64 target{}; };
// One row of a table the importer carried instead of modelling (no layout): the Document does not hold
// these, so the closure takes them from persist::carried_source_rows. `table` drops the CRWin10 suffix.
struct CarriedSourceRow {
    u64                              owner{};
    std::string                      table;
    std::vector<std::pair<u32, u64>> refs;    // (offset, nodeid) at the measured K-3 offsets only
    std::vector<u64>                 files;   // CR15NetBalanceSettings: the JsonConfig hashes the row lists
};
struct ClosureOptions {
    // Per-host allow-list (K-4): a host named here carries only its listed assets; any other host carries
    // all its script rows, so an empty list carries every row. Steps 3-4 follow only the rows carried.
    std::vector<std::pair<u64, u64>>         scripts;           // (asset, host)
    std::vector<u64>                         parent_provided;   // nodeids the declared parent level supplies
    std::vector<std::pair<u64, std::string>> declared_drops;    // `drop <nodeid> <evidence>` from the kit recipe
    std::vector<CarriedSourceRow>            carried;           // the source's carried rows (step 6, K-3 refs, K-5 stops)
};
struct Closure {
    std::vector<ClosureMember>               members;        // roots first, then in discovery order
    std::vector<std::pair<u64, u64>>         aliases;
    std::vector<Script>                      scripts;
    std::vector<std::pair<u64, std::string>> drops;          // declared drops + objective-kit stops
    std::vector<u64>                         scene_rows;     // members owning CGSceneResource prop rows
    std::vector<u64>                         root_shapes;    // capture zones no actor parents: the shape node travels itself
    std::vector<BalanceOwner>                balance_owners;
    std::vector<CarriedRow>                  carried_rows;   // must be empty for make_kits to pass
    std::vector<UnclassifiedRef>             unclassified;   // must be empty for make_kits to pass
    u32                                      table_count{};  // distinct CR tables the members own (kits_census.tsv)
};

}  // namespace echo::kits

namespace echo::persist {

// (1) subtree, (2) parent chain unless `reparent`, (3) stored actor references (classify_source_value,
// script params, gameplay_references incl. the typed Sym fields of FS_SEAMS1 §7), (4) script actordata refs
// for carried scripts only, (5) aliases, (6) table census, (7) stop at objective roles (roots too, unless the root's role is the objective), (8) classify every
// out-of-kit ref. O(members + references), hash maps keyed by nodeid.
// The rows of the source's carried CR files (ImportReport::carried), read from `corpus`. A file whose shape
// does not decode refuses KIT.CARRIED.DECODE: a row the closure cannot see is a row it would drop silently.
Result<std::vector<kits::CarriedSourceRow>> carried_source_rows(const model::CarriedSet&, const std::filesystem::path& corpus);
// The same read, file by file: an unreadable file lands in `unread` (one KIT.CARRIED.DECODE each) and the
// other files' rows are kept. For the validator, which reports the one file and still counts the rest.
struct CarriedSourceRead {
    std::vector<kits::CarriedSourceRow> rows;
    std::vector<Diagnostic>             unread;
    std::vector<std::string>            unread_types;   // the type name of each `unread` file, in the same order
};
CarriedSourceRead read_carried_source_rows(const model::CarriedSet&, const std::filesystem::path& corpus);

Result<kits::Closure> kit_closure(const model::Document& source, std::span<const kits::ClosureRoot> roots,
                                  const kits::ClosureOptions&);
// The source actors named by the actordata of `asset`'s script rows on `host` (step 4's read), in row
// order without repeats. A recipe roots them when the host is left behind (K-5) but what it drives travels.
std::vector<u64> script_actordata_targets(const model::Document& source, u64 host, u64 asset);

}  // namespace echo::persist
