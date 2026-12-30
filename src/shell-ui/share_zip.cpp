#include <ui/share_zip.hpp>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <system_error>

#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/nevr_layout.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/publish/publish.hpp>
#include <echo/quest/quest_content_pack.hpp>
#include <miniz.h>
#include <ui/share_files.hpp>
#include <ui/share_info.hpp>

namespace echo::ui {
namespace fs = std::filesystem;
namespace {

Diagnostic refusal(std::string code, std::string message, const fs::path& path = {}) {
    return {Severity::Blocking, std::move(code), std::move(message), path_utf8(path), {}};
}

template <typename T, typename From>
Result<T> refused(const From& from) {
    return std::vector<Diagnostic>(from.diagnostics().begin(), from.diagnostics().end());
}

std::string day_of(std::string_view saved_utc) { return std::string(saved_utc.substr(0, 10)); }

bool is_pc_map(std::string_view name) { return name.ends_with(kfclvl::kExtension); }
bool is_quest_map(std::string_view name) { return name.ends_with(".zip"); }

Status not_a_map(const std::string& name) {
    return Status(std::vector{refusal("SHARE.ZIP.NOT_A_MAP", "The package was not written: " + name +
                                                                 " is not a map that Export made. Export the map again and share that file.")});
}

Status holds_game_package(const std::string& name) {
    return Status(std::vector{refusal("SHARE.ZIP.GAME_DATA", "The package was not written: " + name +
                                                                 " holds a whole package of the game, not only what the map needs.")});
}

struct OpenZip {
    mz_zip_archive zip{};
    bool           open;

    explicit OpenZip(std::span<const u8> bytes) : open(mz_zip_reader_init_mem(&zip, bytes.data(), bytes.size(), 0) != 0) {}
    ~OpenZip() {
        if (open) mz_zip_reader_end(&zip);
    }
    OpenZip(const OpenZip&) = delete;
    OpenZip& operator=(const OpenZip&) = delete;

    std::vector<std::string> names() {
        std::vector<std::string> out;
        for (mz_uint i = 0; open && i < mz_zip_reader_get_num_files(&zip); ++i) {
            mz_zip_archive_file_stat stat{};
            out.emplace_back(mz_zip_reader_file_stat(&zip, i, &stat) ? stat.m_filename : "");
        }
        return out;
    }
};

// Export names a map's package after the map, so one named like a manifest of the game is the game's.
Status check_pc_map(const PlayerZipMember& map) {
    const auto of_a_map = [](std::string_view name) {
        return name == kfclvl::kManifestMember || name == kfclvl::kThumbnailMember || name == kfclvl::kInfoMember ||
               name.starts_with(kfclvl::kOverlayPlatformDir) || name.starts_with(kfclvl::kOverlayScriptsDir);
    };
    const std::string main = std::format("{:016x}", kfclvl::kStockManifestMain), aux = std::format("{:016x}", kfclvl::kStockManifestAux);
    const auto        of_the_game = [&](std::string_view name) {
        const std::string_view file = name.substr(name.rfind('/') + 1);
        return file.starts_with(main) || file.starts_with(aux);
    };
    const std::vector<std::string> names = OpenZip(map.bytes).names();
    if (names.empty() || names.front() != kfclvl::kManifestMember || !std::ranges::all_of(names, of_a_map)) return not_a_map(map.name);
    return std::ranges::any_of(names, of_the_game) ? holds_game_package(map.name) : Status{};
}

// Export numbers a map's packages after the game's own, so number 0 of a manifest of the game is the game's.
Status check_quest_map(const PlayerZipMember& map) {
    OpenZip           zip(map.bytes);
    const std::string index(quest::kContentIndex);
    std::size_t       size = 0;
    void*             json = zip.open ? mz_zip_reader_extract_file_to_heap(&zip.zip, index.c_str(), &size, 0) : nullptr;
    if (json == nullptr) return not_a_map(map.name);
    const Result<quest::ContentPack> pack = quest::parse_content_pack(std::string_view(static_cast<const char*>(json), size));
    mz_free(json);
    if (!pack.ok() || !std::ranges::all_of(zip.names(), [&](const std::string& name) { return name == index || pack.value().files.contains(name); }))
        return not_a_map(map.name);
    const bool of_the_game = std::ranges::any_of(pack.value().files, [&](const auto& file) {
        return std::ranges::any_of(pack.value().base_manifests, [&](const auto& base) { return file.first == quest::package_member(std::stoull(base.first, nullptr, 16), 0); });
    });
    return of_the_game ? holds_game_package(map.name) : Status{};
}

Result<std::vector<u8>> read_file(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return std::vector{refusal("SHARE.ZIP.NO_MAP", "The exported map is no longer where the export wrote it: " + path_utf8(file) +
                                                                ". Export the map again.", file)};
    return std::vector<u8>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// For somebody without the editor: everything from a plain Echo VR to standing in the map, and back out.
std::string how_to_play(const ExportedMap& map) {
    const std::string level = path_utf8(map.pc.stem());
    std::string       files = level + ".kfclvl";
    for (const std::string& name : map.beside) files += ", " + name + ".kfclvl";
    const bool        replaces = dist::stock_level_name(static_cast<u64>(rad_hash(level))).has_value();
    const std::string last_step = is_social_lobby(level) ? std::string("3. ") + kLobbyOnlyForYou + "\r\n"
                                  : replaces ? "3. This map takes the place of a level of the game. Every match on that level shows it while the file is in the folder.\r\n"
                                             : "3. Start Echo VR and join the match of the person who sent you this map. The server has to run the level " + level + ".\r\n";
    return "How to play this map\r\n"
           "This is for Echo VR on a PC. Everybody in the match needs steps 1 and 2. Close Echo VR first.\r\n" +
           (map.quest_pack.empty() ? std::string() : "On a Quest headset, follow " + std::string(kQuestReadme) + " instead.\r\n") +
           "\r\n"
           "1. Install EVR-Runtime. It is a free community add-on that lets Echo VR load custom maps:\r\n"
           "   https://github.com/echo-vrce/EVR-Runtime/releases\r\n"
           "   If you have EchoConstruct, it can do this for you: Settings, Game, EVR-Runtime.\r\n"
           "\r\n"
           "2. Open your Echo VR folder and put " + files + " in\r\n"
           "   " + kPlayerMapsFolder + "\r\n"
           "   Make the folders if they aren't there. Don't write over a file that is already there."
           + (map.beside.empty() ? " Keep the file name. A renamed map isn't loaded.\r\n"
                                 : " The map needs all of these files. Keep their names. A renamed file isn't loaded.\r\n") +
           "\r\n" + last_step +
           "\r\n"
           "To take the map out again, close Echo VR and delete " + files + " from that folder.\r\n"
           "\r\n"
           "It doesn't load? Everybody needs the same version of the map, and EVR-Runtime can't run beside nEVR.\r\n";
}

std::string map_name(const ExportedMap& map) {
    static constexpr std::string_view kHeadsetPrefix = "content-";
    std::string                       name = path_utf8((map.pc.empty() ? map.quest_pack : map.pc).stem());
    if (map.pc.empty() && name.starts_with(kHeadsetPrefix)) name.erase(0, kHeadsetPrefix.size());
    return name;
}

std::vector<u8> bytes_of(std::string_view text) { return std::vector<u8>(text.begin(), text.end()); }

}  // namespace

std::string player_readme(const PublishInfo& info, const ExportedMap& map) {
    std::string text = (info.title.empty() ? map_name(map) : info.title) + "\r\n";
    if (!info.author.empty()) text += "by " + info.author + "\r\n";
    const std::string& version = info.last_exported.empty() ? info.version : info.last_exported;
    if (!version.empty()) text += "Version " + version + "\r\n";
    if (!info.description.empty()) text += "\r\n" + info.description + "\r\n";
    if (!info.tags.empty()) text += "\r\nTags: " + join_tags(info.tags) + "\r\n";
    return text + "\r\n" + (map.pc.empty() ? "This map is for Quest headsets. " + std::string(kQuestReadme) + " says how to put it on.\r\n" : how_to_play(map));
}

std::string player_changelog(std::span<const persist::VersionInfo> versions) {
    std::string text;
    for (const persist::VersionInfo& v : versions) {
        if (v.kind == persist::VersionKind::BeforeRestore) continue;
        text += day_of(v.saved_utc) + (v.saved_utc.empty() ? "" : "  ") + v.label + "\r\n";
        if (!v.note.empty()) text += "    " + v.note + "\r\n";
    }
    return text;
}

Result<std::vector<PlayerZipMember>> player_zip_members(const ExportedMap& map, const PublishInfo& info, std::span<const persist::VersionInfo> versions) {
    std::vector<std::pair<std::string, fs::path>> files;
    if (!map.pc.empty()) files.emplace_back(path_utf8(map.pc.filename()), map.pc);
    for (const std::string& level : map.beside) {
        const std::string name = level + std::string(kfclvl::kExtension);
        files.emplace_back(name, fs::path(map.pc).replace_filename(path_from_utf8(name)));
    }
    if (!map.quest_pack.empty()) {
        files.emplace_back(path_utf8(map.quest_pack.filename()), map.quest_pack);
        files.emplace_back(kQuestReadme, fs::path(map.quest_pack).replace_filename(L"INSTALL.txt"));
    }
    std::vector<PlayerZipMember> members;
    for (auto& [name, file] : files) {
        Result<std::vector<u8>> bytes = read_file(file);
        if (!bytes.ok()) return refused<std::vector<PlayerZipMember>>(bytes);
        members.push_back({std::move(name), std::move(bytes.value())});
    }
    members.push_back({std::string(kPlayerReadme), bytes_of(player_readme(info, map))});
    if (const std::string changelog = player_changelog(versions); !changelog.empty()) {
        members.push_back({std::string(kPlayerChangelog), bytes_of(changelog)});
    }
    return members;
}

bool holds_game_bytes(std::span<const u8> bytes, const publish::StockList& stock) {
    if (bytes.empty()) return false;
    const Result<model::Sha256> hash = persist::sha256(bytes);
    if (!hash.ok()) return true;   // not hashed is not checked
    publish::Sha256 sha{};
    std::memcpy(sha.data(), hash.value().data(), sha.size());
    return stock.has_bytes(sha) || stock.find_stock_block(bytes).has_value();
}

Status check_player_zip(std::span<const PlayerZipMember> members) {
    if (g_mutant_zip_skips_map_check) return {};
    for (const PlayerZipMember& member : members) {
        const Status checked = is_pc_map(member.name) ? check_pc_map(member) : is_quest_map(member.name) ? check_quest_map(member) : Status{};
        if (!checked.ok()) return checked;
    }
    return {};
}

Result<PlayerZip> write_player_zip(std::span<const PlayerZipMember> members, const fs::path& out) {
    if (const Status checked = check_player_zip(members); !checked.ok()) return refused<PlayerZip>(checked);

    mz_zip_archive zip{};
    if (!mz_zip_writer_init_heap(&zip, 0, 0)) return std::vector{refusal("SHARE.ZIP.WRITE", "The package could not be started.", out)};
    bool ok = true;
    // A map file is a compressed archive already: stored as it is.
    for (const PlayerZipMember& m : members) {
        const bool map = is_pc_map(m.name) || is_quest_map(m.name);
        ok = ok && mz_zip_writer_add_mem(&zip, m.name.c_str(), m.bytes.data(), m.bytes.size(), map ? MZ_NO_COMPRESSION : MZ_DEFAULT_LEVEL);
    }
    void*       archive = nullptr;
    std::size_t archive_size = 0;
    ok = ok && mz_zip_writer_finalize_heap_archive(&zip, &archive, &archive_size);
    mz_zip_writer_end(&zip);
    const fs::path staged = fs::path(out) += ".part";
    std::error_code ec;
    if (ok) {
        std::ofstream file(staged, std::ios::binary | std::ios::trunc);
        file.write(static_cast<const char*>(archive), static_cast<std::streamsize>(archive_size));
        file.flush();
        ok = static_cast<bool>(file);
    }
    mz_free(archive);
    if (ok) fs::rename(staged, out, ec);
    if (!ok || ec) {
        std::error_code ignored;
        fs::remove(staged, ignored);
        return std::vector{refusal("SHARE.ZIP.WRITE", "The package could not be written to " + path_utf8(out) +
                                                          "; the disk may be full or the file open in another program.", out)};
    }
    PlayerZip written;
    written.file = out;
    written.bytes = archive_size;
    for (const PlayerZipMember& m : members) written.members.push_back(m.name);
    return written;
}

Status agent_write_target(const fs::path& out, std::string_view extension, std::string_view code, std::string_view what, bool replace) {
    std::string kind = path_utf8(out.extension());
    for (char& ch : kind) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    std::string not_kind = std::string(code) + ".NOT_";
    for (const char ch : extension.substr(1)) not_kind += static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    const std::string head = std::string(what) + " was not written: ";
    if (kind != extension) {
        return Status(std::vector{refusal(not_kind, head + "it is a " + std::string(extension) + ", and " + path_utf8(out) +
                                                        " names another kind of file.", out)});
    }
    std::error_code ec;
    const fs::file_status there = fs::status(out, ec);
    if (ec && there.type() != fs::file_type::not_found) {
        return Status(std::vector{refusal(std::string(code) + ".WRITE", head + path_utf8(out) + " could not be looked at.", out)});
    }
    if (fs::is_directory(there)) return Status(std::vector{refusal(not_kind, head + path_utf8(out) + " is a folder.", out)});
    if (fs::exists(there) && !replace) {
        return Status(std::vector{refusal(std::string(code) + ".EXISTS", head + path_utf8(out) +
                                                                             " already exists and was left as it is. Pick another file, or write over it "
                                                                             "only when the user asks (replace).", out)});
    }
    return {};
}

Status player_zip_target(const fs::path& out, bool replace) {
    if (g_mutant_zip_overwrites) return {};
    return agent_write_target(out, ".zip", "SHARE.ZIP", "The package", replace);
}

Status share_file_target(const fs::path& out, bool replace) {
    if (g_mutant_share_export_overwrites) return {};
    return agent_write_target(out, kShareExtension, "SHARE.FILE", "The share file", replace);
}

fs::path player_zip_path(const ExportedMap& map) {
    const fs::path& file = map.pc.empty() ? map.quest_pack : map.pc;
    return file.parent_path() / path_from_utf8(map_name(map) + "_for_players.zip");
}

Result<PlayerZip> package_for_players(const fs::path& project, const ExportedMap& map, const fs::path& out) {
    const Result<PublishInfo> info = read_publish_info(project);
    if (!info.ok()) return refused<PlayerZip>(info);
    const Result<std::vector<PlayerZipMember>> members = player_zip_members(map, info.value(), persist::list_versions(project));
    if (!members.ok()) return refused<PlayerZip>(members);
    return write_player_zip(members.value(), out);
}

ReleaseSession& release_session() {
    static ReleaseSession session;
    return session;
}

std::string_view release_step_key(ReleaseStep step) {
    switch (step) {
        case ReleaseStep::Problems: return "problems";
        case ReleaseStep::Thumbnail: return "thumbnail";
        case ReleaseStep::Name: return "name";
        case ReleaseStep::Played: return "played";
        case ReleaseStep::Version: return "version";
        case ReleaseStep::Exported: return "exported";
    }
    return "";
}

std::vector<ReleaseRow> release_checklist(const ReleaseFacts& f) {
    std::vector<ReleaseRow> rows;
    const auto row = [&](ReleaseStep step, bool done, std::string text, std::string action) {
        rows.push_back({step, done, std::move(text), done ? std::string{} : std::move(action)});
    };
    row(ReleaseStep::Problems, f.problems == 0,
        f.problems == 0 ? "Nothing blocks the export" : std::to_string(f.problems) + (f.problems == 1 ? " problem blocks" : " problems block") + " the export",
        "Show");
    row(ReleaseStep::Name, !f.title.empty(), f.title.empty() ? "The map has no title yet" : "Title: " + f.title, "Use the map's name");
    row(ReleaseStep::Thumbnail, f.has_thumbnail, f.has_thumbnail ? "The map has a picture" : "The map has no picture yet", "Use this view");
    row(ReleaseStep::Played, f.played && !f.changed_since_play,
        !f.played ? "Not played yet" : f.changed_since_play ? "Changed since it was last played" : "Played as it is now", "Play");
    row(ReleaseStep::Version, f.has_version && !f.changed_since_version,
        !f.has_version ? "No version is saved yet" : f.changed_since_version ? "Changed since the last saved version" : "This state is saved as a version",
        "Save version");
    row(ReleaseStep::Exported, !f.exported_file.empty(),
        f.exported_file.empty() ? "Not exported yet in this session" : "Exported: " + path_utf8(f.exported_file.filename()), "Export");
    return rows;
}

}  // namespace echo::ui
