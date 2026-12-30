#pragma once
// Selectors (MCP_DESIGN 9.3): `where` objects parsed once and matched against snapshot rows. All terms AND;
// list-valued terms match any listed value; `not` and `any` combine nested wheres.
#include <functional>
#include <string_view>
#include <optional>
#include <string>
#include <vector>

#include "agent/json_util.hpp"
#include "agent/scene_index.hpp"

namespace echo::agent {

struct Where {
    std::vector<std::string> kinds;      // an ActorKind key ("static_mesh") or a role ("spawn", "goal", ...)
    std::vector<u64>         f2_kinds;
    std::vector<std::string> regions;    // named regions; a row matches when its centre is inside one
    std::vector<std::string> names;      // lower-case globs over the label (* and ?)
    u32                      tags_all{};
    std::optional<std::pair<Vec3, f32>> within;
    std::optional<Aabb>      box;
    std::optional<Aabb>      geometry_box;   // intersects_box: the row's drawn triangles cross it
    std::function<bool(const ActorRow&, const Aabb&)> geometry_test;   // null: the row's bounds decide
    std::optional<bool>      has_mesh, tilted;
    std::vector<u8>          facings, teams;
    std::optional<u8>        created_by;
    std::vector<u64>         materials;  // any slot holds one
    std::optional<std::pair<u8, u64>> slot_material;
    // `id`, `in_selection`, `component`, `in_set`, `children_of`, `uses` (a model): the row's handle is in every set.
    // Each set is sorted.
    std::vector<std::vector<std::string>> handle_sets;
    std::vector<Where>       nots;
    std::vector<Where>       any;
};

// Must-fail switches for w7_select_tests: the term parses and then matches everything.
inline bool g_mutant_where_in_set_ignored = false;
inline bool g_mutant_where_uses_ignored = false;

// The editor state some terms read: `in_selection`, `component`, `inside`, `within.around`, `in_set`, `children_of`
// and `uses`. Without it those terms refuse.
struct WhereLive {
    using Handles = std::optional<std::vector<std::string>>;   // nullopt: nothing has that name
    std::function<Handles(std::string_view)> in_set;        // the members of a set, by the set's name
    std::function<Handles(std::string_view)> children_of;   // what is directly under an object, by its handle
    std::function<Handles(std::string_view)> using_model;   // the objects placed from an imported model, by its name
    std::function<std::vector<std::string>()>                 selection;          // handles of the selected objects
    std::function<std::vector<std::string>(const std::vector<std::string>&)> named;   // handles of objects whose name, the user's or the level's, matches a glob
    std::function<std::vector<std::string>(std::string_view)> carrying_component; // handles of objects with a card matching the glob
    std::function<std::optional<Aabb>(std::string_view)>      bounds_of;          // any id find returns: its box, or its point
    std::function<bool(const ActorRow&, const Aabb&)>         geometry_in_box;    // the row's drawn triangles cross the box
};

Result<Where> parse_where(const Json&, const WhereLive* live = nullptr);
std::vector<u32> match_where(const SceneSnapshot&, const Where&);  // row indices, nodeid order
bool row_matches(const SceneSnapshot&, const ActorRow&, const Where&);
// A term naming something the snapshot does not hold (an unknown region), or empty.
std::string where_problem(const SceneSnapshot&, const Where&);
bool glob_match(std::string_view pattern_lower, std::string_view text);

// The row's kind as the agent sees it: its role when it has one, else its ActorKind key.
std::string_view row_kind_name(const ActorRow&) noexcept;

}  // namespace echo::agent
