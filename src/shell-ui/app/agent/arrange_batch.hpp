#pragma once
// The editor's Arrange menu (app/arrange_menu.cpp) as ec_edit batches. Each entry builds the ops the assistant
// calls, so the GUI and the agent share one implementation, and a click is one batch: one undo step.
#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "agent/json_util.hpp"

namespace echo::agent {

inline bool g_mutant_arrange_mirror_wrong_axis = false;   // must-fail: Mirror across X reflects across Z

struct ArrangeItem {
    std::string handle;   // "a:<id>"
    Aabb        bounds;   // world
};
// The selection's top-level objects, the most recently selected last (the target of "on top of", "beside" and
// "replace with").
using ArrangeTargets = std::vector<ArrangeItem>;

Aabb arrange_bounds(const ArrangeTargets&) noexcept;

enum class MirrorKind : u8 { OtherSide, MirrorImage, AcrossX, AcrossZ, TurnedCopies };
enum class MirrorPivot : u8 { LevelCentre, SelectionCentre, WorldOrigin };
struct MirrorChoice {
    MirrorKind  kind{MirrorKind::OtherSide};
    MirrorPivot pivot{MirrorPivot::LevelCentre};
    bool        swap_team{true};
    u32         copies{3};   // TurnedCopies: evenly round a full turn, the original included
    std::optional<Vec3> centre;   // set: used instead of `pivot`
};
std::string mirror_batch(const ArrangeTargets&, const MirrorChoice&);

struct ArrayChoice {
    u32  count{3};   // the original included
    Vec3 step{};
    f32  turn{};     // degrees about +Y, added per copy
    bool drop_to_floor{};
};
Vec3        default_array_step(const ArrangeTargets&) noexcept;   // side by side along X, a 0.25 m gap
std::string array_batch(const ArrangeTargets&, const ArrayChoice&);

struct ScatterChoice {
    u32  count{8};   // per selected object
    f32  radius{6.f};
    f32  spacing{2.f};
    bool random_turn{true};
    bool random_size{};
    f32  size_lo{0.8f}, size_hi{1.25f};
    u32  seed{1};
};
std::string scatter_batch(const ArrangeTargets&, const ScatterChoice&);

// ---- Copies whose places are known before they are made, so a preview can show them (app/row_tool.cpp)

// What gets copied: an object with its parts and the lights that move with it, or a light.
struct CopySource {
    std::string handle;   // "a:<id>" or "l:<id>"
    Vec3        pos{};
    f32         heading{};   // degrees about +Y
    Aabb        bounds;      // world
    bool        light{};
};
// One copy of sources[source]: moved, turned about its own origin, sized.
struct CopyPlace {
    std::size_t source{};
    Vec3        move{};
    f32         turn{};      // degrees about +Y
    f32         size{1.f};
    Vec3        mirror{};    // the normal of the plane a mirror image is reflected in; zero for any other copy
};
// Where the copy has the point `p` of its source.
Vec3 copied_point(const CopyPlace&, const CopySource&, Vec3 p) noexcept;
Aabb copy_bounds(std::span<const CopySource>) noexcept;

struct RowChoice {
    std::array<u32, 3> count{3, 1, 1};   // along x, y and z, the original included
    Vec3               gap{0.25f, 0.25f, 0.25f};   // metres; below zero the row goes the other way
    bool               between_edges{true};        // false: `gap` is from middle to middle
    f32                turn{};                     // degrees, added per copy
    bool               drop_to_floor{};
};
f32 row_step(f32 gap, f32 size, bool between_edges) noexcept;
f32 row_gap(f32 step, f32 size, bool between_edges) noexcept;   // row_step's inverse
// Round by round: one copy of every source, then the next. `size` is the sources' together.
std::vector<CopyPlace> row_places(std::size_t sources, Vec3 size, const RowChoice&);
// `centre` stands for the choice's pivot; `normal` is the plane's for a mirror image to the other side.
std::vector<CopyPlace> mirror_places(std::span<const CopySource>, const MirrorChoice&, Vec3 centre, Vec3 normal);
Vec3                   mirror_normal(MirrorKind, Vec3 team_normal) noexcept;

struct CopyBatch {
    std::string              json;        // empty: nothing to do
    std::vector<std::size_t> source_of;   // per op: the source it copies; kNoSource for an op that makes no copy of one
};
inline constexpr std::size_t kNoSource = static_cast<std::size_t>(-1);
// For a trial run: one op per place that is no light's, whose value is where that copy lands on the floor.
std::string landing_batch(std::span<const CopySource>, std::span<const CopyPlace>);
// The objects go through the mirror op, which swaps teams and turns a model that has no mirror image; `places` are the
// lights' (mirror_places).
CopyBatch mirror_copies_batch(std::span<const CopySource>, std::span<const CopyPlace> places, const MirrorChoice&, Vec3 centre);
// The new handles in a reply to such a batch, one list per source, in the order they were made.
std::vector<std::vector<std::string>> copies_made(const Json& reply, const CopyBatch&, std::span<const CopySource>);

std::string line_up_batch(const ArrangeTargets&, int axis, int side);   // axis 0 x, 1 y, 2 z; side -1 min, 0 centre, 1 max
std::string spread_batch(const ArrangeTargets&, int axis);
std::string grid_batch(const ArrangeTargets&, f32 grid_m);
std::string drop_batch(const ArrangeTargets&);
std::string on_top_batch(const ArrangeTargets&);
std::string beside_batch(const ArrangeTargets&);
std::string replace_batch(const ArrangeTargets&);

enum class QuestChange : u8 { Hide, Show, FullDetail, LowerDetail, LowestDetail, Automatic };
// The actor field quest (entity_adapters.cpp) after `change`: "auto", "hide" alone, or "lod-1"/"lod-2" and "asset:<hex>".
std::string quest_text_after(std::string_view current, QuestChange change);
// One set_fields per object; `current` holds each item's quest text, in order.
std::string quest_batch(const ArrangeTargets&, const std::vector<std::string>& current, QuestChange change);

// What the menu tells the user after a batch that ran: what each op settled for (a mirror that turned a copy instead
// of mirroring it, a scatter that placed fewer than asked), each line once.
std::vector<std::string> arrange_notices(const Json& reply);

}  // namespace echo::agent
