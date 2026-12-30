#pragma once

// Who owns each record of a component-record (CR) file, for the files the model carries as stock
// bytes as well as the ones it authors.
//
// The engine binds every CR record to its owner actor when the level loads: it looks the owner
// nodeid at record+8 up in the level's actor table and, on a miss, logs "Missing actor with nodeid"
// (ccomponentresource.h:179) and fails the whole level. So a level ships only records whose owner
// is in its actor table.
//
// A carried file is read by shape, not by a per-type class: a 56-byte descriptor, its rows, then
// each row's nested tables element-major (the order cr_table.cpp documents). Most carried types
// are closed arrays with no nested tables; the few that nest are listed by shape in the .cpp and
// proven byte-exact on the stock corpus by cr_ownership_tests.

#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::codecs {

// One table row's bytes moved from `from` to `to` when its file was pruned.
struct MovedSpan {
    u32 from{};
    u32 size{};
    u32 to{};
};

struct PrunedCr {
    std::vector<u8>        bytes;
    std::vector<MovedSpan> moved;      // the kept bytes, in output order
    std::size_t            removed{};  // records dropped
    std::size_t            kept{};     // records left
    std::size_t            copied{};   // records added for a CarriedCopy
};

// The owner of every top-level record, in file order; nullopt when the bytes do not decode as the
// shape this type has (the file then cannot be pruned or checked).
std::optional<std::vector<u64>> carried_cr_owners(std::string_view type_name, std::span<const u8> bytes);

// Drops every top-level record (with its nested tables) whose owner `keep` rejects. Only the count
// changes in the header: capacity and size are the file's own state, and a smaller count fits them.
// nullopt when the file does not decode, or when its tables are aligned past 8 bytes, where moving a
// row would need padding this does not model.
template <class Keep>
std::optional<PrunedCr> prune_carried_cr(std::string_view type_name, std::span<const u8> bytes, Keep&& keep);

// Where a byte of the original file landed; nullopt when its record was dropped.
std::optional<u32> moved_offset(std::span<const MovedSpan> moved, u32 from);

// Every place a byte of the original file landed: once per kept record, and once per copy of it.
std::vector<u32> moved_offsets(std::span<const MovedSpan> moved, u32 from);

// An actor that carries every record of `source` (a duplicate and the stock actor it was copied from).
struct CarriedCopy {
    u64 source{};
    u64 copy{};
};

// prune_carried_cr, then a copy of every record (with its nested tables) whose owner is a copy's
// source, owned by that copy and appended after the kept records, the way the authored tables place a
// duplicate's row. Inside a copy, the source's nodeid becomes the copy's. Capacity and size grow with
// the count when it outgrows them. nullopt when the file does not decode, cannot move, or the result
// does not decode back to the records it was built from.
std::optional<PrunedCr> reshape_carried_cr(std::string_view type_name, std::span<const u8> bytes,
                                           const std::function<bool(u64)>& keep, std::span<const CarriedCopy> copies);

// Decodes then re-encodes with every record kept; true when that reproduces `bytes` exactly.
bool carried_cr_round_trips(std::string_view type_name, std::span<const u8> bytes);

// A component-record file as the export wrote it. `type_name` is required for a carried file; for a
// type the model authors it may be empty and the registry supplies it.
struct WrittenCr {
    ResourceTypeHash       type{};
    std::string            type_name;
    std::span<const u8>    bytes;
};

// The engine's level-load rule, on the bytes written: every record's owner must be an actor in
// `actor_table` (the written CActorDataResource). Blocking EXP.CR.ORPHAN_OWNER per type that breaks
// it. EXP.CR.UNCHECKED per file whose records could not be read: Blocking when `deleted_actors` (the
// source level's actors the document no longer holds) is nonzero, since one of them may own a record
// the export could not prune; a Warning otherwise.
std::vector<Diagnostic> check_component_owners(std::span<const WrittenCr> files, std::span<const u8> actor_table,
                                               std::size_t deleted_actors);

// A record the engine pairs at init with a record of another system on the same actor, looked up under the
// dependent's own instance name, or under the partner's system name when the dependent carries its own system's.
// `alternative`, when set, is a second system that pairs as well (a static's occlusion cull pairs with its level
// box, a movable's with its bounding sphere).
struct RecordDependency {
    std::string_view dependent;   // CR type names
    std::string_view required;
    std::string_view alternative;
    std::string_view evidence;    // where the engine fails the load
};
std::span<const RecordDependency> record_dependencies() noexcept;

// The engine's pairing rule on the bytes written: Blocking EXP.CR.UNPAIRED per dependency some record breaks
// ("Failed to find BoundingSphere component ... for OcclusionCull component ...", then the level does not load).
std::vector<Diagnostic> check_component_dependencies(std::span<const WrittenCr> files);

// The engine's streaming rule on the bytes written: it requests every table the component space
// declares and stops loading at the first one the package lacks ("Cannot find resource T:L",
// cresourcemanager.cpp:1040). Blocking EXP.CS.UNBACKED per declared table not in `files` (every CR
// table written), and EXP.CS.UNDECLARED per shipped *CRWin10 table the space does not declare.
std::vector<Diagnostic> check_component_space(std::span<const u8> space_bytes, std::span<const WrittenCr> files);

// The CR tables whose records the engine fails when a connected actor they name is missing
// (cr15uipagecs.cpp:62).
inline constexpr std::string_view kConnectedActorTables[] = {"CR15UIPageCRWin10", "CR15UIPage2CRWin10"};

// No written file may name an actor the document deleted (`deleted`, ascending): a nodeid of one in
// any 8-aligned word is a reference the engine cannot resolve. Blocking EXP.REF.DELETED_ACTOR for the
// kConnectedActorTables; a Warning, same code with a _LOGGED suffix, where the engine only logs the miss.
std::vector<Diagnostic> check_deleted_actor_references(std::span<const WrittenCr> files, std::span<const u64> deleted);

// A written component-record file the export may still repair before the checks above read it.
struct HealableCr {
    ResourceTypeHash type{};
    std::string      type_name;
    std::vector<u8>* bytes{};
    std::vector<std::vector<MovedSpan>> prunes;   // each prune's moves, in the order applied
};

// The export's repairs on the bytes written, run before the checks, each with an Info: what the game
// would refuse is fixed the way the game treats that data at best.
// - EXP.CR.ORPHAN_DROPPED: a record whose owner is not in `actors` (the written actor table, ascending)
//   is left out; it cannot load.
// - EXP.REF.DELETED_ACTOR_DROPPED: a kConnectedActorTables record naming a `deleted` actor (ascending) is
//   left out; the engine fails that page on the missing actor whether it names it or None.
// - Any other record naming a deleted actor is left as written; the _LOGGED Warning names it. Clearing it
//   needs the record's typed actor-reference fields (registry actor_reference_decls), not an 8-byte value scan.
// - EXP.CR.UNPAIRED_DROPPED (when `drop_unpaired`): a record_dependencies() dependent with no partner on
//   its actor is left out, so that object is drawn without occlusion culling.
// A file whose records cannot be read, or whose pruned bytes would not read back, is left as written,
// and the checks report it. The test switch export-no-heal turns every repair off.
std::vector<Diagnostic> heal_written_records(std::span<HealableCr> files, std::span<const u64> actors,
                                             std::span<const u64> deleted, bool drop_unpaired = true);

// The nodeids each record of a CR file names in its fixed bytes and nested tables besides its owner,
// appended by owner: the references that bind with the record. A file whose shape is unknown adds none.
void collect_record_references(std::string_view type_name, std::span<const u8> bytes,
                               std::unordered_map<u64, std::vector<u64>>& by_owner);

// "CSoundCRWin10" -> "Sound", for messages a map author reads.
std::string friendly_cr_name(std::string_view type_name);

// ── implementation detail of prune_carried_cr ──
struct CrRecordSpans {
    std::vector<u64>                        owners;
    std::vector<std::pair<u32, u32>>        rows;     // [begin, end) of each record's fixed bytes
    std::vector<std::pair<u32, u32>>        nested;   // [begin, end) of each record's nested tables
    u32                                     rows_at{};
    bool                                    movable{};
};
std::optional<CrRecordSpans> decode_record_spans(std::string_view type_name, std::span<const u8> bytes);
PrunedCr assemble_pruned(std::span<const u8> bytes, const CrRecordSpans& spans, const std::vector<bool>& kept);

template <class Keep>
std::optional<PrunedCr> prune_carried_cr(std::string_view type_name, std::span<const u8> bytes, Keep&& keep) {
    std::optional<CrRecordSpans> spans = decode_record_spans(type_name, bytes);
    if (!spans || !spans->movable) return std::nullopt;
    std::vector<bool> kept(spans->owners.size());
    for (std::size_t i = 0; i < kept.size(); ++i) kept[i] = keep(spans->owners[i]);
    return assemble_pruned(bytes, *spans, kept);
}

}  // namespace echo::codecs
