#pragma once

// Moving-platform rows (CPlatformCR, CR15PlatformCR) hold their path as WORLD points, update.beginpoint and
// update.endpoint: when a row runs, the game puts the object on its begin point and slides it to its end point. A
// row is not tied to its object's place, so an object moved without its rows snaps back to where they say.

#include <echo_contracts.hpp>

#include <optional>
#include <span>
#include <vector>

namespace echo::model {

struct PlatformPointFields {
    CsNameHash system{};
    FieldId    begin{}, end{};
};
// One entry per moving-platform row type whose layout the registry knows.
std::span<const PlatformPointFields> platform_point_fields();
const PlatformPointFields*           platform_point_fields_of(CsNameHash system) noexcept;   // nullptr: not a platform row
bool                                 has_platform_rows(const Actor&) noexcept;

// A row's begin or end within this of the object's place counts as starting where the object stands.
inline constexpr f32 kPlatformAnchorTolerance = 0.02f;   // m

// An object whose platform rows were left behind: none of its travelling rows (begin != end) starts or ends where
// it stands, so the first row that runs snaps it away. `stock` is its imported pose, when the level has one. If a
// travelling row still starts or ends there, the rows are where the import left them: `stock_pose` is set and `home`
// is its place, so the re-aim is exactly the object's move since. Otherwise `home` is a guess at the row it rests on
// (the open row of a door, the first leg of a path, else the first travelling row) and the re-aim needs checking.
struct RowsLeftBehind {
    Vec3               home{};
    Vec3               at{};       // where the object stands
    std::size_t        rows{};     // travelling rows
    std::optional<Trs> stock_pose;
};
std::optional<RowsLeftBehind> platform_rows_left_behind(const Actor&, const Trs* stock = nullptr);

// The object's travelling rows re-aimed to start where it stands: carried rigidly from `stock_pose` to its pose when
// that is known, else moved by (at - home), keeping their length and direction. Empty when the rows are not left behind.
std::vector<ComponentInstance> platform_rows_reaimed(const Actor&, const Trs* stock = nullptr);

// `point` carried with an object moved from `before` to `after` (rotation and position; scale is not applied).
Vec3 carried_point(Vec3 point, const Trs& before, const Trs& after);

// Every platform row's begin and end point carried with an object placed at `after` from `before`.
void carry_platform_rows(std::span<ComponentInstance> rows, const Trs& before, const Trs& after);

}  // namespace echo::model
