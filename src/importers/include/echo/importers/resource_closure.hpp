#pragma once
// XLEVEL: every stock resource a map names, and the files the game must load for it.
//
// Stock meshes, materials, shadersets and textures are global assets keyed by (type, name); a map
// reaches one from another level only through its load list. The closure of a root is what the
// donor's list names that the root's files reference, walked byte-wise (closure_of). The donor is a
// function of the key alone (the longest stock list naming it), so a Document stores keys and never
// provenance, and the same Document always exports the same list.
//
// CorpusResources indexes the corpus and parses the 298 stock lists once; it is immutable after
// open() except for the closure memo, which a mutex guards, so one instance is shared across threads.
#include <echo/importers/palette_index.hpp>

#include <filesystem>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace echo::importers {

using Entry = std::pair<u64, u64>;   // (type, name)

// Signed type, then signed name: the order the stock lists keep their entries in.
bool entry_less(const Entry& a, const Entry& b);
struct EntryLess {
    bool operator()(const Entry& a, const Entry& b) const { return entry_less(a, b); }
};
struct EntryHash {
    std::size_t operator()(const Entry& e) const noexcept { return static_cast<std::size_t>(e.first * 0x9E3779B97F4A7C15ull ^ e.second); }
};
using EntrySet = std::set<Entry, EntryLess>;

struct StockList {
    u64      level{};
    LoadList list;
};

struct ClosureFiles {
    u64                donor{};            // the level whose list the walk ran over
    std::vector<Entry> entries;            // sorted by entry_less; the root's own entries included
    u32                files_scanned{};
    u32                files_missing{};    // listed by the donor, absent from the extract or unreadable
};

class CorpusResources {
public:
    static Result<std::shared_ptr<const CorpusResources>> open(const std::filesystem::path& corpus);
    // One instance per corpus per process. Reopened when a type directory's or a stock list's write
    // time moves, so a test that writes into a scratch corpus never reads a stale index.
    static Result<std::shared_ptr<const CorpusResources>> shared(const std::filesystem::path& corpus);

    const std::filesystem::path& root() const noexcept { return root_; }
    const std::filesystem::path* find(u64 type, u64 name) const;
    // Header plus gpu sidecar bytes, from the directory listing; 0 when absent.
    u64 file_bytes(u64 type, u64 name) const;
    std::size_t file_count() const noexcept { return file_count_; }

    std::span<const StockList> stock_lists() const noexcept { return lists_; }
    const StockList*           stock_list(u64 level) const;
    // The longest stock list naming (type, name); type 0 = under any type, ignoring a list's entries
    // under its own level name. Ties go to the list met first in the load-list directory's order, as
    // every export before this index did.
    const StockList* donor(u64 type, u64 name) const;
    // Entries the archives `list` depends on load (transitively) before the list itself.
    Result<std::vector<Entry>> dependency_entries(const LoadList& list) const;
    // Memoized by key. Refuses CB.LOADLIST.NO_DONOR when no stock list names the key.
    Result<std::shared_ptr<const ClosureFiles>> closure(u64 type, u64 name) const;

private:
    struct File {
        std::filesystem::path path;
        u64                   bytes{};
    };
    using NameTypes = std::unordered_map<u64, std::vector<u64>>;
    std::shared_ptr<const ClosureFiles> walk(const StockList& donor, u64 root) const;
    std::shared_ptr<const NameTypes>    name_types(const StockList& donor) const;

    std::filesystem::path                                        root_;
    std::unordered_map<u64, std::unordered_map<u64, File>>       files_;       // type -> name -> file
    std::unordered_map<u64, u64>                                 gpu_type_;    // header type -> sidecar type
    std::size_t                                                  file_count_{};
    std::vector<StockList>                                       lists_;       // load-list directory order
    std::unordered_map<u64, u32>                                 list_of_level_;
    std::unordered_map<Entry, u32, EntryHash>                    typed_donor_;
    std::unordered_map<u64, u32>                                 any_donor_;

    mutable std::mutex                                                          memo_mutex_;
    mutable std::unordered_map<Entry, std::shared_ptr<const ClosureFiles>, EntryHash> memo_;   // (donor level, root)
    mutable std::unordered_map<u64, std::shared_ptr<const NameTypes>>          name_types_;
};

// What a level loads before its own additions: its list and its dependency archives'.
class LoadedSet {
public:
    static Result<LoadedSet> of(const CorpusResources&, const LoadList& level);
    bool contains(const Entry& e) const { return own_.contains(e) || inherited_.contains(e); }
    bool listed(const Entry& e) const { return own_.contains(e); }
    bool names(u64 name) const { return names_.contains(name); }   // under any type

private:
    std::unordered_set<Entry, EntryHash> own_, inherited_;
    std::unordered_set<u64>              names_;
};

// Every channel through which a Document names a stock resource. Exhaustive: Document-authored
// resources (meshes, materials, textures, edits' copies, CR tables, shipped files) are listed under
// their own keys by extend_load_list and are not stock roots.
enum class RootChannel : u8 {
    StaticModel,          // a static-instance table asset that is neither stock-listed nor a Document mesh
    ModelEditBase,        // a placed ModelEdit's stock root model
    Shaderset,            // a static-instance table shaderset row
    FieldValue,           // an actor field value no opened level held (any type)
    Seed,                 // a load_list_seed_values value (any type)
    StockTexture,         // a material's stock texture binding: listed directly, no closure
    ModelEditMaterial,    // a placed ModelEdit's slot remapped to a stock material
    MaterialEditBase,     // a MaterialEdit's stock base material
    BackdropMaterial,     // a backdrop piece's swapped material and its shaderset
    ParticleEffectEditBase,   // a placed effect fork's stock base, its GPU half, swapped graphs and stock textures
};
const char* root_channel_name(RootChannel);

struct ResourceRoot {
    u64         type{};   // 0 = by name under any type
    u64         name{};
    RootChannel channel{};
    bool operator==(const ResourceRoot&) const = default;
};

// Every stock root the Document names, one row per (channel, key), in the order export walks them.
// Pure over the Document; refuses CB.LOADLIST.SI_RUN when a placed model's shaderset rows run past the
// static-instance table.
Result<std::vector<ResourceRoot>> document_resource_roots(const model::Document&, std::span<const u64> opened_values);

// The roots the level does not already load, each with the list its closure walks. A typed root no
// list names keeps donor == nullptr (export refuses it); a field value or seed no list names, or one
// the level, its dependencies or its parent name, is not a root. StockTexture roots carry no donor.
struct PlannedRoot {
    ResourceRoot     root;
    const StockList* donor{};
};
Result<std::vector<PlannedRoot>> plan_document_roots(const CorpusResources&, const LoadedSet& stock, u64 parent_level,
                                                     const model::Document&, std::span<const u64> opened_values);

// One root's cost against what a map loads: its closure minus `loaded` minus `already`.
struct ClosureCost {
    std::vector<Entry> additions;   // sorted by entry_less
    u64                load_bytes{};
    u32                files_missing{};
};
Result<ClosureCost> resource_closure(const CorpusResources&, const LoadedSet& loaded, const ResourceRoot& root,
                                     const EntrySet* already = nullptr);

// The round-trip check: every closure entry of every root the Document names that `exported` (with
// its dependency archives) does not load. `stock_level` names the stock list the map was made from,
// whose names decide which field values are roots, as at export.
Result<std::vector<Entry>> missing_closure_entries(const CorpusResources&, const LoadList& exported, u64 stock_level,
                                                   u64 parent_level, const model::Document&, std::span<const u64> opened_values);

Result<LoadListReport> extend_load_list(std::vector<model::CarriedBlob>& blobs, std::unique_ptr<model::CarriedFile>& storage,
                                        const model::Document&, const CorpusResources& corpus, std::string_view level_name,
                                        std::string_view parent_name, std::span<const u64> opened_values,
                                        std::span<const std::pair<u64, u64>> shipped = {},
                                        std::span<const std::pair<u64, u64>> withdrawn = {});

// FNV-1a over a skeleton's bytes: two models share a skeleton exactly when their keys are equal.
u64 skeleton_key(std::span<const u8> skeleton_bytes);
std::unordered_map<u64, u64> listed_model_skeletons(const model::CarriedSet&, const CorpusResources&);

}  // namespace echo::importers
