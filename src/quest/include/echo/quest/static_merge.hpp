#pragma once
// The Quest map simplifier (QUEST-PLAN 3.3): joins the level's plain static scenery into few meshes, on the finished PC
// package and before emit_quest. Only an actor proven to be plain scenery is merged; every other actor is left as it is.
#include <atomic>
#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <echo_contracts.hpp>

#include <echo/quest/closure.hpp>

namespace echo::codecs {
struct VisibilityResource;
}

namespace echo::quest {

enum class KeptReason : u8 {
    UserKept, Physics, Moves, Scripted, Networked, Trigger, Animated, Parented, Referenced,
    Overridden, Transparent, UnknownComponent, Undecodable, NothingToMergeWith,
    StartsHidden,   // placed switched off
    OwnDetail,      // draws only at some detail settings, or is the near half of a far model
    OwnLighting,    // has no baked light, and joined it would get the light of the wrong place
    Mirrored,       // no stock level shows how the game draws a mirrored object
    SharesMesh,     // joined, its copies would take too much memory
    Unlit           // an import without finished lighting, which ships as a movable object: the caller names these
};

struct MergeOptions {
    std::span<const u64> keep_separate, script_objects;             // actor ids, sorted
    const std::unordered_map<u64, std::int8_t>* lod_bias{};
    std::function<std::optional<std::vector<u8>>(AssetKey)> read;   // package first, then the PC game files; called from several threads
    // The game's own zones of this level. An edit adds zones around them that show the whole level; those count towards
    // the draws and triangles only where one of `placed` stands. Null: every cell counts.
    const codecs::VisibilityResource* game_zones{};
    std::span<const u64>              placed;   // actor ids of the objects the user added or moved: they keep detail longer than scenery
    // Not empty: a script can reach objects nobody can list, so nothing is merged and report.discarded says this.
    std::string scripts_unbounded;
    u32 max_vertices = 30000, triangles_per_draw = 3000, cell_triangle_target = 200000, cell_draw_target = 110;
    u32 cell_draw_limit = 407;   // the most a stock Quest level draws: only above it does an object nearby lose detail for draws
    u64 max_scenery_bytes = u64{30} << 20;   // vertices and indices: the heaviest stock Quest level holds 28.1 MB (mpl_tutorial_arena); 2 more save combustion 17 draws
    // An object without baked light joins only where it looks at most this much brighter or darker than on PC, in stops.
    float max_light_error = 0.5f;
    u32   max_light_volumes = 17;   // the merge may add some up to this many: stock Quest levels hold 17 (mpl_lobby_b2)
    const std::atomic<bool>* cancel{};
};

struct MergedGroup {
    std::string      name;
    u64              host{};
    std::vector<u64> members;   // sorted, the host included
    u32              vertices{}, triangles{};
};

// One of the user's models, drawn with fewer triangles than a player beside it would need to see no difference.
struct SimplerModel {
    u64 actor{};   // one of its copies
    u32 copies{}, triangles{}, triangles_now{};   // of one copy: on PC, and in the simplest one
    u32 simpler{};                                // copies that lost some
};

struct MergeReport {
    std::vector<MergedGroup> groups;
    std::vector<std::pair<u64, KeptReason>> kept;   // sorted by actor id
    u32 busiest_cell{}, draws_before{}, draws_after{};
    u64 triangles_before{}, triangles_after{};
    u32 lost_detail{};                              // members drawn at a coarser level than their finest
    u32 lost_detail_nearby{};                       // of those, the ones a player can get nearer to than PC shows them so
    std::vector<SimplerModel> simpler;              // the user's own, heaviest first
    u64 triangles_limit{};                          // for one spot
    u64 bytes_before{}, bytes_after{}, bytes_limit{};   // vertices and indices of the static objects' models
    bool joined_see_through{};                      // done to bring the draws down
    // Members without baked light that get another light than in the PC game, and how far off it is, in stops.
    std::vector<std::pair<u64, float>> relit;
    u32         new_volumes{};                      // light volumes added for them
    std::string discarded;                          // non-empty: the merge was dropped and the input returned
};

struct MergeOutput {
    Package               package;
    std::vector<AssetKey> load_list;
    MergeReport           report;
};

// Pure and deterministic. Refuses only when cancelled; any other failure returns the input with report.discarded set.
Result<MergeOutput> merge_static(const Package&, std::span<const AssetKey> load_list, u64 level, const MergeOptions&);

}  // namespace echo::quest
