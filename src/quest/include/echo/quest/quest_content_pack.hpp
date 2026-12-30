#pragma once
// The headset pack as EVR-Runtime reads it: one zip, content-<id>.zip, with pack.json, the game's manifest holding our rows,
// our package parts, and one library for each script of the map. The runtime leaves out a whole pack that breaks one of its
// rules, so the writer and the reader here both hold a pack to them.
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo_contracts.hpp>
#include <echo/quest/closure.hpp>

namespace echo::quest {

inline constexpr std::string_view kContentIndex = "pack.json";
inline constexpr u32              kContentOrder = 900000;   // of 1,000,000: a later pack lies over an earlier one

// A key of the game whose entry leads to a row the pack also holds under another name.
struct SwappedRow {
    AssetKey stock, ours;
    auto     operator<=>(const SwappedRow&) const = default;
};

// The combat pack a combat map was made over; without that one on the headset the map doesn't work.
struct NeedsCombat {
    std::string version, pack_json_sha256;
};

struct ContentPack {
    struct File {
        std::string sha256;
        u64         size{};
    };
    std::string                        id, version;
    u32                                order{kContentOrder};
    std::map<std::string, std::string> base_manifests;   // name -> sha256 of the game's manifest the pack was made from
    std::map<std::string, File>        files;            // every member but pack.json
    // Ours alone, under "echoconstruct": the runtime skips keys it doesn't know.
    std::optional<std::string> replaces_level;
    std::vector<SwappedRow>    swapped;
    std::optional<NeedsCombat> needs_combat;
    std::string                server_file_sha256;   // kfclvl::kServerFileKey; empty: exported without a server file
};

struct ContentMember {
    std::string         name;
    std::span<const u8> bytes;
};

// "my_map" for "My map"; the runtime's own pack names are never used.
std::string content_pack_id(std::string_view map_name);
std::string content_pack_file_name(std::string_view map_name);

std::string manifest_member(u64 manifest);
std::string package_member(u64 manifest, u32 part);
std::string library_member(u64 script);
// The script a member is the library of.
std::optional<u64> library_script(std::string_view member);
// A script as a checked program, "scripts/<16 hex>.ecsp". A pack holds libraries or programs, never both.
std::string        program_member(u64 script);
std::optional<u64> program_script(std::string_view member);

std::string         content_pack_json(const ContentPack&);
Result<ContentPack> parse_content_pack(std::string_view json);

// A look at the finished file before it takes its name; a failure throws the file away.
using PackFileCheck = std::function<Status(const std::filesystem::path& file)>;
// Fills `pack.files` from the members. The same input gives the same bytes. A file at `zip`, and the INSTALL.txt beside it,
// which says how to put it on a headset by hand (headset_link.hpp), are replaced only by a whole one that passed `check`.
Status write_content_pack(const std::filesystem::path& zip, ContentPack pack, std::span<const ContentMember> members, const PackFileCheck& check = {});
// Writes server_file_sha256 into a finished pack, and the INSTALL.txt that fits it. On failure both stay as they were.
Status put_server_file_hash(const std::filesystem::path& zip, const std::string& sha256);
// Unpacks into `folder`, which must not exist yet, and checks every member against pack.json. On failure `folder` is gone.
Result<ContentPack> unpack_content_pack(const std::filesystem::path& zip, const std::filesystem::path& folder);

}  // namespace echo::quest
