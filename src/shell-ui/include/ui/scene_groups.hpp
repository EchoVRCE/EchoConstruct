#pragma once
// W2 SCENE: the Scene list's filters, Select similar, named groups and camera bookmarks.
// Groups and bookmarks are editor-side: they live beside the project as "<project>.scene", never in the
// level, so export and Quest never see them and no engine meaning is assumed. Members are kept by
// nodeid, which survives save and reopen; ActorIds do not.
#include <array>
#include <filesystem>
#include <iosfwd>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <ui/controller.hpp>
#include <ui/views.hpp>

namespace echo::ui {

enum class GizmoKind : u8;   // ui/gizmo_model.hpp

inline bool g_mutant_scene_unsaved = false;   // must-fail: the sidecar is never written
inline bool g_mutant_sets_lost_on_undo = false;   // must-fail: deleting a member takes it out of its sets for good

struct SceneGroup {
    std::string      name;
    std::vector<u64> members;   // nodeids
    bool operator==(const SceneGroup&) const = default;
};

struct CameraPose {
    Vec3 eye{};
    f32  yaw{};
    f32  pitch{};
    f32  speed{8.f};
    bool operator==(const CameraPose&) const = default;
};

inline constexpr std::size_t kBookmarkSlots = 9;   // Ctrl+1..9 save, 1..9 recall
struct CameraBookmark {
    std::string name;
    CameraPose  pose;
    bool        set{};
    bool operator==(const CameraBookmark&) const = default;
};

// A folder of the Scene list: a named list of objects and lights to select, show and lock together. An object can be
// in several, and a folder can be empty. A deleted member stays listed, so undoing the delete brings it back.
// The assistant calls a folder a `set`.
inline constexpr std::array<std::string_view, 8> kSetColours{"red", "orange", "yellow", "green", "teal", "blue", "purple", "grey"};
inline constexpr u8 kPlainSetColour = 7;   // grey: a new folder, until the user picks a colour
struct SceneSet {
    std::string      name;
    u8               colour{};   // index into kSetColours
    std::vector<u64> members;    // nodeids, sorted
    std::vector<std::string> light_names;   // how the file knows its lights: a LightId does not survive a reopen
    std::vector<LightId>     lights;        // the same lights in the open level
    bool operator==(const SceneSet&) const = default;
};

struct SceneProjectData {
    std::vector<SceneGroup>                    groups;   // the folders again, for the assistant's group reads
    std::vector<SceneSet>                      sets;
    std::array<CameraBookmark, kBookmarkSlots> bookmarks{};
    bool operator==(const SceneProjectData&) const = default;
};

void                  write_scene_data(std::ostream&, const SceneProjectData&);
SceneProjectData      parse_scene_data(std::string_view text);   // malformed lines are skipped
std::filesystem::path scene_data_path(const std::filesystem::path& project);
// A never-saved map's folders and camera places, beside its autosave and back.
void write_scene_beside(EditorController&, const std::filesystem::path& autosave);
void read_scene_beside(EditorController&, const std::filesystem::path& autosave);

// The open project's groups and bookmarks. Every call follows the controller first: a replaced document
// loads its project's file (members no longer in the level dropped); a first save or Save As writes it.
// A change is written at once when the project has a file, so a reopen never loses one.
const SceneProjectData& scene_data(EditorController&);
// For a controller made for one job, on any thread: without this it can start with the folders of an earlier one that
// lay at the same address.
void forget_scene_data(const EditorController&);

// The assistant's groups are the folders. Makes one of `ids`, which leave the folder they were in.
Result<std::string>  make_group(EditorController&, std::span<const ActorId> ids, std::string_view name = {});
Status               remove_group(EditorController&, std::string_view name);
std::vector<ActorId> group_members(EditorController&, std::string_view name);   // live members, document order
std::string          group_of(EditorController&, ActorId);                        // "" when in none

// A set as the Sets strip and the `set` entity show it. Shown and locked are read from the Hide / Lock store:
// shown while any member's own eye is on, locked when every member is locked.
struct SetView {
    std::string name;
    u8          colour{};
    u32         members{};   // the objects in the level now; lights are not counted
    bool        shown{true};   // false when every member is hidden, lights included
    bool        locked{};      // when every member is
};
// Rebuilt only after an edit, a hide or lock change, or a change to a set.
std::span<const SetView> scene_sets(EditorController&);
// Folder edits are undo steps. `join` makes one part of the document step just made (a duplicate, a placed set).
// Makes a folder of `ids` (none is fine) and returns its name: `name`, or "Folder N" when empty.
Result<std::string>  make_set(EditorController&, std::span<const ActorId> ids, std::string_view name = {});
Result<std::string>  make_folder(EditorController&, std::span<const ActorId>, std::span<const LightId>, std::string_view name = {},
                                 bool join = false);
// Moves them into `folder` and out of every other; "" only takes them out.
Status               move_to_folder(EditorController&, std::string_view folder, std::span<const ActorId>, std::span<const LightId>,
                                    bool join = false);
// The first keeps them in their other folders too, the second takes them out of this one only.
Status               add_to_folder(EditorController&, std::string_view folder, std::span<const ActorId>, std::span<const LightId>);
Status               take_from_folder(EditorController&, std::string_view folder, std::span<const ActorId>, std::span<const LightId>);
// `copies[i]` goes where `originals[i % originals.size()]` is, as part of the step that made the copies.
Status               file_copies(EditorController&, std::span<const ActorId> originals, std::span<const ActorId> copies,
                                 std::span<const LightId> light_originals, std::span<const LightId> light_copies);
// The folders a placed piece brings, as part of the step that placed it. A taken name is numbered.
Status               add_folders(EditorController&, std::vector<SceneSet> added);
std::string          folder_of(EditorController&, ActorId);   // the first one; "" when in none
std::string          folder_of(EditorController&, LightId);
u64                  folders_revision(EditorController&);     // changes with every folder edit, undo and opened level
// What opening an older map changed (its groups and sets became folders), once, for the Log.
std::vector<std::string> take_folder_notes(EditorController&);
Status               remove_set(EditorController&, std::string_view name);   // the objects stay
Status               rename_set(EditorController&, std::string_view name, std::string_view to);
Status               set_set_colour(EditorController&, std::string_view name, u8 colour);
Status               add_to_set(EditorController&, std::string_view name, std::span<const ActorId> ids);
Status               remove_from_set(EditorController&, std::string_view name, std::span<const ActorId> ids);
std::vector<ActorId> set_members(EditorController&, std::string_view name);   // live members, document order
// The live members of every set one of `ids` is in, document order: Edit > Select > Select all in set.
std::vector<ActorId> set_mates(EditorController&, std::span<const ActorId> ids);
// Through set_objects_hidden / set_objects_locked: the same store the Scene list's eye and lock use.
Status               show_set(EditorController&, std::string_view name, bool shown);
Status               lock_set(EditorController&, std::string_view name, bool locked);

Status set_bookmark(EditorController&, std::size_t slot, const CameraPose&, std::string_view name = {});
Status rename_bookmark(EditorController&, std::size_t slot, std::string_view name);
// The agent's jump: the viewport takes it on its next frame.
Status                    request_bookmark_jump(EditorController&, std::size_t slot);
// The agent's view.frame and its chip's Back: the viewport takes `pose` on its next frame, as it takes a bookmark jump.
Status                    request_camera_pose(EditorController&, const CameraPose&);
std::optional<CameraPose> take_camera_jump(EditorController&);
// The viewport's camera, mirrored every frame it draws, so the agent can bookmark "this view".
void                      note_viewport_camera(EditorController&, const CameraPose&);
std::optional<CameraPose> viewport_camera(EditorController&);

// ── Filters and Select similar: cached per edit generation (document generation and published changes).
enum SceneRole : u8 { kRoleGameplay = 1u << 0, kRoleLight = 1u << 1, kRoleSound = 1u << 2 };
std::span<const u8> scene_roles(EditorController&);   // per actor index
std::span<const GizmoKind> scene_gizmos(EditorController&);   // per actor index

struct MaterialUse {
    u64 material{};
    u32 actors{};
};
// Every material the level's objects draw with, most used first. Decoded on first use after an edit.
std::span<const MaterialUse> level_materials(EditorController&);
bool                         actor_uses_material(EditorController&, u32 actor_index, u64 material);

enum class SimilarBy : u8 { Type, Material };
// Type: the same kind and the same model (or, for markers, the same gizmo kind). Material: shares any material.
std::vector<ActorId> similar_actors(EditorController&, std::span<const ActorId> of, SimilarBy);

struct SceneQuery {
    u8                       roles{};      // any of these roles; 0 = no role filter
    u64                      material{};   // 0 = any
    std::optional<ActorKind> kind;
};
std::vector<ActorId> find_actors(EditorController&, const SceneQuery&);

}  // namespace echo::ui
