#pragma once
// FW-LITERALS (FEATURES_MASTER_DESIGN 2.6): what a graph does with literal inputs alone, read without running it.
// FW-TUBES reads which actors a tube's scripts name; FW-SCREENS3 reads where a start-up chain places an actor.
#include <echo/scripting/graph_commands.hpp>
#include <echo_contracts.hpp>

#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace echo::ui::literals {

struct LiteralActorRef { u64 node{}; std::string port; u64 actor_name{}; };   // an input that names an actor by literal
struct LiteralPlacement {
    u64  child{};                     // actor name hash the chain places
    u64  parent{};                    // 0: world
    Vec3 local_position{};
    std::optional<Quat> local_rotation;
};

// Every Actor literal on a node input that is not wired, in node order. The game's "no object", a deleted object's
// reference and an empty one name no actor and are left out; a name that resolves to no actor is kept.
std::vector<LiteralActorRef> literal_actor_refs(const script::AuthoredGraph&);

// Placements made by TransformSetParentNode / TransformSetPositionNode (/ SetRotation) chains whose every input is a
// literal and that run on start with no branch on run-time data (a DelayNode is allowed). Anything else: not listed.
// A child is listed only when its chain parents it in the one shape decoded (a named parent, no joint, no reference
// point, every offset type 0) and every later step on it is decoded too; a rotation step, or a transform node anywhere
// else in the graph naming the same child, leaves it out. A transform step anywhere whose actor is wired or names no
// actor could move any child, so the graph then lists nothing.
std::vector<LiteralPlacement> literal_placements(const script::AuthoredGraph&);

// A stock script's graph only when lift_census.tsv says it is equivalent (stock_lift_results / lift_stock_script_now).
// script::StockLift carries the graph as TEXT; this parses it with script::parse_graph once and caches the result per
// (corpus, asset) (FW-LITERALS.md amendment A1). nullptr when not equivalent, refused, or the text does not parse
// (logged LIT.LIFT.UNPARSED with the asset's real name). Worker thread only: it may lift and verify the script on the
// calling thread. A stop ends a running lift; a lift the stop cut short answers nullptr and is not cached.
std::shared_ptr<const script::AuthoredGraph> equivalent_stock_graph(const std::filesystem::path& corpus, u64 asset,
                                                                    std::stop_token stop = {});

// The LIT.LIFT.UNPARSED line for a lift that does not parse, on stderr and as the Problems finding's message; the
// script is named by ui::script_display_name.
std::string unparsed_lift_line(u64 asset, std::string_view why);

// Records a lift that did not parse, once per corpus and asset: writes unparsed_lift_line to stderr, and the
// registered finding producer shows it in Problems as an Info finding LIT.LIFT.UNPARSED for that corpus (FWR-28).
// equivalent_stock_graph calls it; any thread.
void note_unparsed_lift(const std::filesystem::path& corpus, u64 asset, std::string_view why);

// Whether every lift `equivalent_stock_graph` would need for `assets` has arrived (no worker request outstanding).
// Main-thread safe, O(assets): a script that is not equivalent needs no lift and counts as arrived.
bool lifts_ready(const std::filesystem::path& corpus, std::span<const u64> assets);

}  // namespace echo::ui::literals
