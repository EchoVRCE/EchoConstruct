#pragma once
// What a map changes against its base (the game level or New map template it started from), as a list, and that list
// applied to the base again. Local only: nothing here writes a file or sends anything.
//
// Every value is a delta from the base's own value, so an entry holds the bytes that differ and names the rest by
// where they are in the base. All functions read only their arguments and may run on any thread.
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/document-model/carried.hpp>
#include <echo/persistence/project.hpp>

namespace echo::persist {

// The parts of an open map a list covers. Finished lighting is not one of them: it is made again.
struct MapContent {
    model::Document              doc;
    ProjectSettings              settings;
    model::CarriedSet            carried;
    std::vector<ScriptGraphText> graphs;
    std::optional<u64>           level_script_host;
    std::vector<MintedEvent>     minted_events;
};

// Another game level the map took objects from, such as a kit's. Read from this PC's game, like the base.
struct OtherLevel {
    std::string name;
    MapContent  content;
};

enum class ChangeArea : u8 {
    Object,         // object: nodeid
    ObjectPart,     // field: ObjectPart
    Component,      // object, part: the component system, item: the instance name
    Field,          // the same, field: FieldId
    Resource,       // object: resource name, part: ResourceKind
    Table,          // one raw field of an opaque resource; field: FieldId
    Light,          // this and the areas below are rows, named by `key`
    ScriptValue,    // a value of a game script
    ScriptStep,     // a game script's rewired steps
    ScreenField,    // a field of a game screen
    ZoneRule,       // an object's visibility rule
    Level,          // one group of level facts: "facts", "zones", "settings", ...
    Script,         // an own script, by name
    Event,          // an own event
    Import,         // a file that ships beside the level
};
enum class ObjectPart : u8 { Name, Parent, Pose, Visible, SceneRows, SceneNode };

// Place: the row keeps its value and stands at `at` in its order; rows no entry places keep the base's order.
enum class ChangeOp : u8 { Add, Change, Remove, Place };

struct MapChange {
    ChangeArea  area{};
    ChangeOp    op{};
    u64         object{};
    u64         part{};
    u64         item{};
    u32         field{};
    std::string key;
    u32         at{};
    // Add: starts as a copy of this object, component, resource or light of the base (or of `from_level`) instead of empty.
    bool        copies{};
    std::string from_level;    // an OtherLevel's name; empty: the base
    u64         from_object{};
    u64         from_item{};
    std::string from_key;
    bool        from_game{};   // on an object of a game level that is neither the base nor an OtherLevel
    // Rebuilds the new value from the base's (or the copied) one; literals are the bytes neither holds.
    model::ByteDelta value;
};

struct ChangeList {
    u64                    base_hash{};     // content_hash of the base it was made against
    u64                    result_hash{};   // and of the map
    std::vector<u64>       loose_systems;   // component systems whose slots are plain fields, not a dense order
    std::vector<MapChange> changes;
};

enum class ChangeSource : u8 {
    User,     // holds a value the base has not
    Game,     // holds a value of another game level, brought in with a kit or an object
    Base,     // only points at the base: a copied object, a removal
    Order,    // where a row stands
    Table,    // bytes of a raw table the editor worked out from the edit
};
ChangeSource change_source(const MapChange&) noexcept;

// Of everything a list covers; equal for two maps that would save the same.
Result<u64> content_hash(const MapContent&);

// Refused with a plain reason: duplicated or edited game assets (CHANGES.GAME_ASSET), level files from elsewhere, such
// as a Quest level's (CHANGES.LEVEL_FILES), another game level's surroundings (CHANGES.BACKDROP), and damaged records
// (CHANGES.DAMAGED).
// A marked copy of a game picture may be listed with its picture taken out (no mips); whoever applies the list makes it
// again. A copy that still holds game content is refused, and so is a mark whose copy the map doesn't hold.
Result<ChangeList> compare_maps(const MapContent& base, const MapContent& map, std::span<const OtherLevel> others = {});
// Refuses another base (CHANGES.OTHER_BASE), and a list that does not give the map it was made from (CHANGES.RESULT).
// The list may come from a stranger: whatever it holds, this returns, and builds at most kMaxBuiltBytes.
Result<MapContent> apply_changes(const MapContent& base, const ChangeList&, std::span<const OtherLevel> others = {});
inline constexpr u64 kMaxBuiltBytes = 1ull << 30;

// Per entry, how many of its literal bytes repeat raw data of the base or the other levels. A repeated stretch of 63
// bytes is always found. Anything but 0 means the list carries the game's data instead of pointing at it.
// `own_shapes`: models the editor generates from a few sizes. What a model in the list shares with them is the user's, even
// where the game's tables hold the same numbers.
std::vector<u64> repeated_base_bytes(const MapContent& base, const ChangeList&, std::span<const OtherLevel> others = {},
                                     std::span<const model::MeshBody> own_shapes = {});

// Refuses a list that carries game data (CHANGES.GAME_DATA, which names the object or table): an added object of a game
// level that is not in `others`, or an entry that repeats what the base or `others` hold.
Status check_origin(const MapContent& base, const ChangeList&, std::span<const OtherLevel> others = {}, std::span<const model::MeshBody> own_shapes = {});

// A list as bytes for a file. Field numbers can differ between versions of the editor, so the bytes name each field.
struct FieldNames {
    std::function<std::string(u64 system, u32 field)>                    name_of;    // "" when the field has none
    std::function<std::optional<u32>(u64 system, std::string_view name)> field_of;   // nullopt: no such field here
};
std::vector<u8> write_change_list(const ChangeList&, const FieldNames&);
// CHANGES.NEWER for a field this editor lacks, CHANGES.TOO_BIG, CHANGES.DAMAGED. `from_game` reads as false.
Result<ChangeList> read_change_list(std::span<const u8>, const FieldNames&);

}  // namespace echo::persist
