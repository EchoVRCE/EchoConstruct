#pragma once
// The agent's scene index (MCP_DESIGN 9): one compact row per actor, published as immutable snapshots that worker
// threads read without touching the document. Rows live in chunks shared between snapshots, so publishing an edit
// copies only the chunks it touched (O(changed)); the BVH and the regions are derived per snapshot, once, on first use.
#include <array>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <echo_contracts.hpp>
#include <echo/document-model/scene_delta.hpp>

namespace echo::render {
class LiveScene;
}

namespace echo::agent {

struct DocVer {
    u64 gen{};
    u64 ver{};
    friend bool operator==(const DocVer&, const DocVer&) = default;
};

// ActorRow::tags bits: what an actor is for, derived from its components and name (MCP_DESIGN 9.1).
enum RowTag : u32 {
    kTagSpawn = 1u << 0, kTagGoal = 1u << 1, kTagTrigger = 1u << 2, kTagTeleport = 1u << 3, kTagLight = 1u << 4,
    kTagHasMesh = 1u << 5, kTagMarker = 1u << 6, kTagScript = 1u << 7, kTagBackdrop = 1u << 8,
};
struct RowTagName {
    RowTag           bit;
    std::string_view name;
};
inline constexpr RowTagName kRowTagNames[] = {{kTagSpawn, "spawn"},     {kTagGoal, "goal"},       {kTagTrigger, "trigger"},
                                              {kTagTeleport, "teleport"}, {kTagLight, "light"},    {kTagHasMesh, "mesh"},
                                              {kTagMarker, "marker"},     {kTagScript, "script"},  {kTagBackdrop, "backdrop"}};

enum Team : u8 { kTeamNone = 0, kTeamBlue = 1, kTeamOrange = 2 };
enum Facing : u8 { kFacingVertical = 0, kFacingUp = 1, kFacingDown = 2, kFacingMixed = 3 };
enum CreatedBy : u8 { kCreatedByUser = 0, kCreatedByAgent = 1 };
inline constexpr u16 kNoRegion = 0xFFFF;

struct ActorRow { std::string handle; u64 nodeid; ActorId id; std::string name; u8 kind; CsNameHash f2_kind;
                  u16 region; Aabb bounds; f32 yaw; u8 up_axis; bool tilted; std::optional<u32> parent; u8 team;
                  u16 scripts; u32 tags; std::vector<u64> mats; u8 mat_count; u8 facing; bool facing_estimated;
                  u8 created_by; };
// up_axis: 0 +X, 1 -X, 2 +Y, 3 -Y, 4 +Z, 5 -Z. parent: the parent's nodeid row index is not stable across
// publishes, so `parent` holds the parent's ActorId value.

std::string_view up_axis_name(u8 up_axis) noexcept;
std::string_view facing_name(u8 facing) noexcept;
std::string_view team_name(u8 team) noexcept;

// A derived region (MCP_DESIGN 9.2): a box, optionally cut by a plane (the team halves keep the side where
// dot(p - plane_point, plane_normal) has `plane_sign`).
struct Region {
    std::string name;
    Aabb        box{};
    bool        has_plane{};
    Vec3        plane_point{};
    Vec3        plane_normal{};
    f32         plane_sign{1.f};
    f32         slab_half{};   // > 0: keeps |dot(p - plane_point, plane_normal)| <= slab_half instead of one side
    u8          rank{};        // 0 goals, bases and triggers; 1 mid; 2 halves; 3 level
    bool contains(Vec3 p) const noexcept;
};

// The plane bisecting the two goals (else the two spawn centroids); `normal` is horizontal and points to orange.
struct TeamAxis {
    Vec3 center{};
    Vec3 normal{};
    f32  length{};   // distance between the two anchors
};

class Regions {
public:
    std::vector<Region>     list;
    std::optional<TeamAxis> team_axis;
    std::string             why;   // why team_axis is missing
    std::optional<u16> find(std::string_view name) const noexcept;
    // The most specific region holding `p` (bases and goals before halves and mid, halves before `level`).
    u16 primary(Vec3 p) const noexcept;
    friend bool operator==(const Regions&, const Regions&);
};

// A BVH over row bounds, leaves of up to 4 rows; built once per snapshot.
class AabbBvh {
public:
    AabbBvh() = default;
    // `drop_a_leaf` is the must-fail arm: one leaf's rows vanish from every query.
    explicit AabbBvh(std::span<const Aabb> boxes, bool drop_a_leaf = false);
    struct RayResult {
        u32  item{};
        f32  t{};
        Vec3 normal{};
    };
    // The nearest box the ray enters within t_max (`dir` need not be normalised; t is in units of |dir|).
    std::optional<RayResult> raycast(Vec3 origin, Vec3 dir, f32 t_max, const std::function<bool(u32)>& skip = {}) const;
    void overlap(const Aabb& box, std::vector<u32>& out) const;
    // The k items nearest `p` by box distance, nearest first, among those `accept` admits.
    std::vector<std::pair<u32, f32>> nearest(Vec3 p, u32 k, const std::function<bool(u32)>& accept = {}) const;
    std::size_t size() const noexcept { return boxes_.size(); }
private:
    struct Node {
        Aabb box{};
        u32  first{};   // leaf: first index into order_; inner: left child (right = first + 1)
        u32  count{};   // 0 for an inner node
    };
    u32 build(u32 begin, u32 end);
    std::vector<Aabb> boxes_;
    std::vector<u32>  order_;
    std::vector<Node> nodes_;
};

inline bool g_mutant_stale_parent = false;   // must-fail: a reparent leaves the parent's row as it was
inline bool g_mutant_no_resync = false;     // must-fail: a rebuilt snapshot starts with an empty change log

struct ChangeEntry {
    DocVer                   ver;
    std::vector<std::string> added, removed, changed;   // handles
};

// Folds a run of change entries into the one entry their net effect makes: added then removed is nothing,
// added then changed stays added, changed then removed is removed.
class ChangeMerge {
public:
    void        fold(const ChangeEntry&);
    ChangeEntry take(DocVer ver);

private:
    enum class Net : u8 { Added, Changed, Removed, Gone };
    std::vector<std::string>                     order_;
    std::unordered_map<std::string, Net>         net_;
};

// A custom material as scene reads describe it next to the rows drawing it (ui::MaterialSummary, trimmed).
struct MaterialNote {
    u64         key{};
    u64         base{};
    std::string label;
    u8          reach{};   // ui::BaseReach
    std::string note;      // the gate's sentence; empty when it assigns anywhere its pass fits
    bool operator==(const MaterialNote&) const = default;
};

// Where rows come from: the editor answers from the document and the viewport's LiveScene (main thread), a test
// from its own fixture.
struct RowSource {
    virtual ~RowSource() = default;
    // The current row of an actor, or nullopt when the actor no longer exists.
    virtual std::optional<ActorRow> row_of(ActorId) const = 0;
    // Rows of several actors at once (one slot read for all of them); a missing actor's entry is nullopt.
    virtual std::vector<std::optional<ActorRow>> rows_of(std::span<const ActorId> ids) const {
        std::vector<std::optional<ActorRow>> out;
        out.reserve(ids.size());
        for (const ActorId id : ids) out.push_back(row_of(id));
        return out;
    }
    // A row re-read because the actor moved or its children changed: `mats` may be left empty, the caller keeps
    // the old row's slots.
    virtual std::optional<ActorRow> moved_row_of(ActorId id) const { return row_of(id); }
    // The actors whose rows read resource `id` (the model they draw); nullopt when that is unknown (every row is
    // re-read).
    virtual std::optional<std::vector<ActorId>> actors_drawing(ResourceId) const { return std::vector<ActorId>{}; }
    // Whether an edit to resource `id` can change the custom material list.
    virtual bool names_material(ResourceId) const { return false; }
    // The project's custom materials, sorted by key.
    virtual std::vector<MaterialNote> materials() const { return {}; }
    // Every row (an open or a Reset delta).
    virtual std::vector<ActorRow> all_rows() const = 0;
    // The version the next publish carries.
    virtual DocVer ver() const = 0;
};

class SceneSnapshot {
public:
    static constexpr u32 kChunkRows = 64;
    struct Chunk {
        std::vector<ActorRow> rows;   // sorted by nodeid; 1..2*kChunkRows rows
    };
    // Random access over the chunked rows; usable in range-for like the span the 21.0 text names.
    class RowRange {
    public:
        explicit RowRange(const SceneSnapshot& s) : s_(&s) {}
        std::size_t size() const noexcept { return s_->size(); }
        bool empty() const noexcept { return size() == 0; }
        const ActorRow& operator[](std::size_t i) const { return s_->row(static_cast<u32>(i)); }
        class iterator {
        public:
            iterator(const SceneSnapshot* s, u32 chunk, u32 at) : s_(s), chunk_(chunk), at_(at) {}
            const ActorRow& operator*() const { return s_->chunks_[chunk_]->rows[at_]; }
            const ActorRow* operator->() const { return &**this; }
            iterator& operator++() {
                if (++at_ == s_->chunks_[chunk_]->rows.size()) ++chunk_, at_ = 0;
                return *this;
            }
            bool operator==(const iterator& o) const noexcept { return chunk_ == o.chunk_ && at_ == o.at_; }
        private:
            const SceneSnapshot* s_;
            u32                  chunk_, at_;
        };
        iterator begin() const { return {s_, 0, 0}; }
        iterator end() const { return {s_, static_cast<u32>(s_->chunks_.size()), 0}; }
    private:
        const SceneSnapshot* s_;
    };

    DocVer ver;
    RowRange rows() const { return RowRange(*this); }
    u32 size() const noexcept { return count_; }
    const ActorRow& row(u32 index) const;
    // nodeid is not unique: an actor's row is found by its sort key (nodeid, ActorId), never by nodeid alone.
    std::optional<u32> find_actor(u64 nodeid, ActorId id) const noexcept;
    std::pair<u32, u32> nodeid_rows(u64 nodeid) const noexcept;   // [first, end) of the rows sharing a nodeid
    std::optional<u32> find_handle(std::string_view handle) const noexcept;
    const Regions& regions() const noexcept { return *regions_; }
    const AabbBvh& bvh() const;   /* lazily built, thread-safe */
    std::span<const std::shared_ptr<const ChangeEntry>> changes() const noexcept { return *changes_; }
    // Chunks this snapshot holds by the same pointer as `other` (the O(changed) publish check).
    u32 chunks_shared_with(const SceneSnapshot& other) const noexcept;
    u32 chunk_count() const noexcept { return static_cast<u32>(chunks_.size()); }

    // The custom materials rows may name, sorted by key; nullptr when `key` is a game material.
    const MaterialNote* material(u64 key) const noexcept;

    // Builds from rows in any order (sorted here). Regions are derived and every row's `region` set.
    static std::shared_ptr<const SceneSnapshot> from_rows(DocVer ver, std::vector<ActorRow> rows,
                                                          std::vector<MaterialNote> materials = {});

private:
    friend std::shared_ptr<const SceneSnapshot> with_deltas_impl(const SceneSnapshot&, std::span<const model::SceneDelta>,
                                                                 const RowSource&, bool ignore_moves);
    friend std::shared_ptr<const SceneSnapshot> rebased(const SceneSnapshot&, const SceneSnapshot&, DocVer, ChangeEntry);
    void index_chunks();
    u32 first_row_at_or_after(std::pair<u64, u32> key) const noexcept;
    std::vector<std::shared_ptr<const Chunk>>                            chunks_;
    std::vector<u32>                                                     chunk_start_;   // first row index per chunk
    std::vector<std::pair<u64, u32>>                                     chunk_first_key_;
    u32                                                                  count_{};
    std::shared_ptr<const Regions>                                       regions_;
    std::shared_ptr<const std::vector<MaterialNote>>                     materials_;
    std::shared_ptr<const std::vector<std::shared_ptr<const ChangeEntry>>> changes_;
    mutable std::once_flag                                               bvh_once_;
    mutable std::unique_ptr<AabbBvh>                                     bvh_;
};

std::shared_ptr<const SceneSnapshot> with_deltas(const SceneSnapshot&, std::span<const model::SceneDelta>, const RowSource&);
// The must-fail arm of the incremental-update test: TransformChanged deltas are ignored, so the index goes stale.
std::shared_ptr<const SceneSnapshot> with_deltas_ignoring_moves(const SceneSnapshot&, std::span<const model::SceneDelta>,
                                                                const RowSource&);

// `staged`'s rows (shared, not copied) under `ver`, with `log_from`'s change log plus `merged`: a batch staged
// across frames publishes in O(chunks).
std::shared_ptr<const SceneSnapshot> rebased(const SceneSnapshot& staged, const SceneSnapshot& log_from, DocVer ver, ChangeEntry merged);

// First difference between two snapshots' rows (the from-scratch comparison), or empty when equal.
std::string first_row_difference(const SceneSnapshot& a, const SceneSnapshot& b);

// Facing from AABB proportions, used until a model's measured record exists (MCP_DESIGN 9.1).
u8 facing_from_bounds(const Aabb&) noexcept;
// Quantised world up of a rotation, and whether it is more than 10 degrees off +Y.
u8 up_axis_of(const Quat&, bool* tilted) noexcept;

struct Where;   // parsed MCP_DESIGN 9.3 grammar, where.hpp

}  // namespace echo::agent
