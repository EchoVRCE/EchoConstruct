#pragma once
// The files of one map on disk (project_parts.hpp lists them): held while they are read, written complete beside the old
// ones and swapped in together by a save, and marked while an editor has the map open.
#include <echo_contracts.hpp>

#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::ui {

bool is_map_file(const std::filesystem::path& file);   // by its ending, in any case
// Another map lies in the folder of `project`, so files without an owner in their name may be that map's.
bool another_map_beside(const std::filesystem::path& project);
// Why Windows can't keep a map with all its files at `project`; empty when it can.
std::string map_path_refusal(const std::filesystem::path& project);
// Exactly as a link names itself: a symbolic link or a junction, never what it leads to.
bool is_link(const std::filesystem::path& path);
// `wanted`, or a numbered name after it when a file with other bytes is there already.
std::filesystem::path free_file_for(const std::filesystem::path& wanted, std::span<const u8> bytes);

// Every file of a map, open for reading, so that no other program can lock one between here and its reader.
class HeldMap {
public:
    explicit HeldMap(const std::filesystem::path& project);
    ~HeldMap();
    HeldMap(const HeldMap&) = delete;
    HeldMap& operator=(const HeldMap&) = delete;
    const std::filesystem::path& unreadable() const noexcept { return unreadable_; }   // empty: all of them can be read

private:
    std::vector<void*>    handles_;
    std::filesystem::path unreadable_;
};

bool        save_cut_short(const std::filesystem::path& project);   // finish_started_save() has something to do
std::string unreadable_text(const std::filesystem::path& file);   // why the map stays closed, in one sentence

// A save in two steps: everything is written under base(), then commit() swaps it in. Until commit() has begun, the map
// on disk is untouched; once it has, a save that was cut short is finished by finish_started_save().
class StagedSave {
public:
    explicit StagedSave(std::filesystem::path project);
    ~StagedSave();   // what was not committed is removed
    StagedSave(const StagedSave&) = delete;
    StagedSave& operator=(const StagedSave&) = delete;

    const std::filesystem::path& base() const noexcept { return base_; }   // stands in for the project's path
    void owns(std::string_view suffix) { owned_.emplace_back(suffix); }    // removed from the map when base() has none
    void replaces_whole_map();                                             // every part of the map that was there goes
    Status commit();

private:
    std::filesystem::path    project_, base_;
    std::vector<std::string> owned_;
};
Status finish_started_save(const std::filesystem::path& project);

// Held while an editor has a map (or a never-saved map's autosave) open. Windows drops it when the editor ends in any way.
class MapMark;
std::shared_ptr<const MapMark> mark_map_open(const std::filesystem::path& project);   // null: open in another editor
bool                           map_open_elsewhere(const std::filesystem::path& project);

// What tells that another program wrote the map file since it was read.
struct MapStamp {
    std::uintmax_t                  size{};
    std::filesystem::file_time_type written{};
    bool operator==(const MapStamp&) const = default;
};
std::optional<MapStamp> map_stamp(const std::filesystem::path& project);

// Where a never-saved map called `name` autosaves: a name no kept autosave and no other editor has.
std::filesystem::path free_autosave_base(const std::filesystem::path& folder, const std::string& name, std::shared_ptr<const MapMark>& mark);
// When the map was saved last. A save that only renames objects writes just the .labels beside it, so that counts too.
std::filesystem::file_time_type last_saved(const std::filesystem::path& project);
// An autosave lies beside `project`, newer than the map, that this editor neither wrote nor opened: work a crash left, about
// which the user has not decided. Finishes an autosave that was cut short.
bool undecided_autosave(const std::filesystem::path& project);
void note_own_autosave(const std::filesystem::path& autosave);   // this editor wrote or opened it, as it is now
// Turns an undecided autosave into a map of its own beside `project`. The new file; empty when there was nothing to keep.
Result<std::filesystem::path> keep_undecided_autosave(const std::filesystem::path& project);
std::string                   kept_autosave_text(const std::filesystem::path& kept);
// The same, for whatever is about to write or remove the autosave of `project`. Blocking: it must not.
Status make_room_for_autosave(const std::filesystem::path& project);
// Removes the autosave of `project` and the files named after it.
void remove_autosave(const std::filesystem::path& project);
// Keeps `project` and the files named after it as "<name> (older version)". Fails without leaving half a copy under that name.
Result<std::filesystem::path> keep_older_copy(const std::filesystem::path& project);

}  // namespace echo::ui
