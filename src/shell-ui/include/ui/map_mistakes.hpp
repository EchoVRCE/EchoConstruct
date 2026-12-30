#pragma once
// Mistakes that make a map fail in the game without anything else saying so: a link to an object that was deleted, and
// a spawn point, goal or disc in a place that can't work. Pure reads of a Document, for a worker; naming the objects is
// the caller's job. An object the game placed itself is never reported while it stands where the game put it.
#include <functional>
#include <memory>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <echo/codecs/collision_slabs.hpp>
#include <echo_contracts.hpp>
#include <ui/controller.hpp>

namespace echo::script { struct AuthoredGraph; }

namespace echo::ui {

// How an object used one that is gone.
enum class LinkUse : u8 { Script, List, Button, Screen, MovesWith, Other };

struct LostLink {
    u64     gone{};     // the deleted object's nodeid
    ActorId user{};     // the object that still names it
    LinkUse use{};
    friend bool operator==(const LostLink&, const LostLink&) = default;
};

using GraphOnObject = std::pair<ActorId, std::shared_ptr<const script::AuthoredGraph>>;

// What names one of `objects` (nodeids) and is not one of them: by object, each user once. Asked before a delete.
std::vector<LostLink> links_to(const model::Document&, const std::unordered_set<u64>& objects, std::span<const GraphOnObject> graphs);
// The same for objects that are gone already. A delete empties most of the fields that named them, so `stock`, the game's
// level this map started as, tells who did; null leaves those out. A script also counts when it names an object the user
// made and deleted. A map from a starting map never had most of `stock`: then `deleted` (ascending) says what it lost.
std::vector<LostLink> lost_links(const model::Document&, const model::Document* stock, std::span<const GraphOnObject> graphs, std::span<const u64> deleted = {});
// The map is from a template whose file isn't here, or not yet: the first start still makes them. What such a map never
// had can't be told from what its maker deleted.
bool template_unread(const EditorSession&);
// The game's level lost_links compares the map with; null when nothing of it is gone or `unread` (template_unread).
const model::Document* stock_to_compare(const model::Document&, const std::filesystem::path& corpus, const std::string& level,
                                        const EditorController::TemplateGap&, bool unread);

enum class Piece : u8 { Spawn, Goal, Disc };
enum class PlaceMistake : u8 { OutsideLevel, InWall, KillZone, SamePlace, FacesAway };

struct Misplaced {
    PlaceMistake mistake{};
    Piece        piece{};
    ActorId      actor{};
    ActorId      other{};   // KillZone: the zone. SamePlace: the other spawn point.
};

struct PlaceFacts {
    // Where the game had each object, by nodeid; null: not known, and nothing is checked.
    const std::unordered_map<u64, Trs>* stock{};
    bool                                blank{};   // a blank map's level is whatever the user builds, not the game's
    // The collision the export ships; asked only when a moved or added piece needs it.
    std::function<std::vector<codecs::Triangle>()> walls;
};
std::vector<Misplaced> misplaced(const model::Document&, const PlaceFacts&);

// Only the backs of walls can be seen from there: inside something solid, or behind the level's shell.
bool inside_solid(Vec3, std::span<const codecs::Triangle> walls);

}  // namespace echo::ui
