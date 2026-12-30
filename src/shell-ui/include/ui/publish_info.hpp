#pragma once
// What a map says about itself when it is shared (W2-PUBLISH): its title, author, version, description, tags and
// picture. Kept beside the map as <map file>.publish.tsv and <map file>.thumbnail.png; an Export or Play writes them into the map file
// (manifest author and version, info.json, thumbnail.png). Only what the person typed or chose is stored.

#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/distribution/play.hpp>
#include <echo/foundation/primitives.hpp>

namespace echo::ui {

inline constexpr std::string_view kPublishInfoFile = "publish.tsv";
inline constexpr std::string_view kThumbnailFile = "thumbnail.png";

struct PublishInfo {
    std::string              title;
    std::string              author;
    std::string              version{"1"};
    std::string              description;
    std::vector<std::string> tags;
    bool                     auto_bump{true};   // each finished Export moves the next one to the next version
    std::string              last_exported;     // the version the last finished Export shipped; "" = none yet
    bool operator==(const PublishInfo&) const = default;
};

// What an Export writes about the map besides its author (ExportOptions::publish).
struct ExportPublish {
    std::string              title;
    std::string              version;   // "" = the map file's default
    std::string              description;
    std::vector<std::string> tags;
    std::vector<u8>          thumbnail_png;
};

// Must-fail arms for publish_meta_tests (--publish-mutant).
extern bool g_publish_mutant_drop_thumbnail;   // apply_export_publish ships no picture
extern bool g_publish_mutant_version_stuck;    // version_for_export never moves on

// `project` is the map's file; empty for a map never saved. A map without its own info reads the folder's publish.tsv
// and thumbnail.png, which older versions kept for all maps in it; its first change gives it its own, and the shared
// files are never written. UI.PUBLISH.READ on a file it cannot read.
Result<PublishInfo> read_publish_info(const std::filesystem::path& project);
Status              write_publish_info(const std::filesystem::path& project, const PublishInfo&);
PublishInfo         new_map_info();
// Gives a map that still reads the shared files its own copy; nothing to do when it has one.
Status own_publish_info(const std::filesystem::path& project);
// After a save of `from` as `to` (`from` empty: a new map): `to` gets a copy of its info and picture, or a new map's.
// What fails is a Warning, UI.SAVE.INFO: the map itself is saved.
Status carry_publish_info(const std::filesystem::path& from, const std::filesystem::path& to);
bool   is_publish_file(const std::filesystem::path& project, const std::filesystem::path& file);
// The file's text and back; parse_publish_info skips unknown keys, so a later editor's file still opens.
std::string serialize_publish_info(const PublishInfo&);
PublishInfo parse_publish_info(std::string_view text);

// "1" -> "2", "1.9" -> "1.10", "v3" -> "v4"; a version that does not end in a number gains ".1"; "" -> "1".
std::string next_version(std::string_view version);
// The version the next Export ships: with auto_bump, one past last_exported while version still equals it.
std::string version_for_export(const PublishInfo&);

// "arena, Race ,  fun" -> {"arena", "Race", "fun"}: trimmed, empty entries dropped, a repeat (any case) kept once.
std::vector<std::string> parse_tags(std::string_view text);
std::string              join_tags(std::span<const std::string> tags);

// Plain-language notes on what is missing or too long, for the Map info panel and the agent read. `blocking` marks
// what Export would refuse (dist::validate's limits); the rest is advice (no picture, no author).
struct PublishNote {
    std::string field;   // "title", "author", "version", "description", "tags", "thumbnail"
    std::string text;
    bool        blocking{};
};
std::vector<PublishNote> publish_notes(const PublishInfo&, bool has_thumbnail);

// Copies a PNG the person picked into the project as its thumbnail. UI.PUBLISH.THUMBNAIL_NOT_PNG or _TOO_BIG when
// the file cannot be the map's picture; the picked path itself is never stored.
Status set_thumbnail_from_file(const std::filesystem::path& project, const std::filesystem::path& picked);
// The map's picture; empty when there is none or it cannot be read.
std::vector<u8>       read_thumbnail(const std::filesystem::path& project);
std::filesystem::path thumbnail_path(const std::filesystem::path& project);       // the one read_thumbnail reads; empty: none
std::filesystem::path own_thumbnail_path(const std::filesystem::path& project);   // where a new one goes, after own_publish_info

// The ExportPublish an Export of `info` carries, its version as it stands (the caller settles version_for_export).
ExportPublish export_publish(const PublishInfo&, std::vector<u8> thumbnail_png);
// Fills the map file's metadata from `publish`; `thumbnail` is storage that outlives `map` (BuiltMap's own).
void apply_export_publish(dist::MapFile& map, const ExportPublish& publish, std::span<const u8> thumbnail);

// Bumped by every write of a map's info or picture, so the Map info panel re-reads what the agent changed.
u64  publish_generation() noexcept;
void note_publish_changed() noexcept;

// The app's "Use this view" capture for the open project (app/publish_meta.cpp); unset in a headless rig.
std::function<Status()>& publish_view_capture();

}  // namespace echo::ui
