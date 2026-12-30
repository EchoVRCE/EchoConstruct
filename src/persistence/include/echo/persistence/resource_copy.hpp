#pragma once
// The user's own models, materials, pictures and effects, and their changes to the game's, taken from one map into
// another: what a set of objects needs, and how it enters a map that may already hold some of it.
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <echo/persistence/project.hpp>

namespace echo::persist {

// A kind a map holds only because the user imported, made or changed something.
bool is_own_resource(model::ResourceKind) noexcept;
// The resource changes the game's own asset under the game's name, so it shows everywhere the asset is used.
bool changes_game_asset(const model::Resource&) noexcept;

// Adds to `found` every name of `known` that the component's values or the bytes hold.
void collect_names(const model::ComponentInstance&, const std::unordered_set<u64>& known, std::unordered_set<u64>& found);
void collect_names(std::span<const u8>, const std::unordered_set<u64>& known, std::unordered_set<u64>& found);
void rename_in(model::ComponentInstance&, const std::unordered_map<u64, u64>& renamed);
void rename_in(std::span<u8>, const std::unordered_map<u64, u64>& renamed);

// The own resources of `doc` that `names` need, each after the ones it refers to.
std::vector<const model::Resource*> own_resources(const model::Document& doc, const std::unordered_set<u64>& names);

struct ResourceCopies {
    std::optional<AuthoredCommand>  command;   // nullopt: the target holds all of it already
    std::vector<model::DerivedMark> marks;     // of the added copies of game assets
    std::unordered_map<u64, u64>    renamed;   // a name the target uses for something else -> the name it entered under
    std::vector<u64>                kept;      // game assets the target already changed its own way; those changes stay
    std::vector<u64>                changed;   // game assets that now look changed everywhere in the target
};
// Brings `source`'s own resources into `target`. What the target holds with the same content is shared; what it holds
// under the same name with other content is never touched, and the source's enters under a new name. The new name
// follows from the old one, so placing the same thing again finds the copy it made the first time.
Result<ResourceCopies> author_resource_copies(const model::Document& target, const model::Document& source, std::string label);

}  // namespace echo::persist
