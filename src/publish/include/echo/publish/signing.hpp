#pragma once
#include <array>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <echo/publish/publish.hpp>

// Which key signs a channel (CDN_UPLOAD_DESIGN Rev 3a R3.9.1-R3.9.2), from the per-user ini's key and channel records.
// Pure: no file, registry or Credential Manager access.
namespace echo::publish {

struct KeyRecord { std::array<u8, 8> id{}; std::string public_line; enum class Store : u8 { Credman, File, Public } store{};
                   std::filesystem::path file; enum class Class : u8 { Official, Test, Own } cls{};
                   std::string label; };   // the name the user gave the key, else empty (FWR-102)
struct ChannelRecord { std::string name; std::optional<std::array<u8, 8>> key, previous; bool players = false; };
struct SigningView { std::vector<KeyRecord> keys; std::vector<ChannelRecord> channels; std::filesystem::path legacy_key_file, settings_root; };
// Signer with key == nullptr is the legacy key_file (view.legacy_key_file), class own. `key` points into the view.
struct ResolvedSigning { enum class State : u8 { Signer, PublicOnly, Waiting } state{}; const KeyRecord* key = nullptr;
                         std::optional<std::string> rotate_from; std::filesystem::path floor_file; std::vector<Diagnostic> findings; };

// findings: Blocking PUBLISH.KEY_NOT_OFFICIAL (a non-official signer on a players' channel), Blocking PUBLISH.FLOOR_PATH
// (the floor would not be absolute; floor_file is then empty), Blocking PUBLISH.KEY_UNKNOWN (bound to a key with no
// record; state Waiting), Info PUBLISH.KEY_OWN (a non-official signer on any other channel).
ResolvedSigning resolve_signing_key(const SigningView&, std::string_view channel);

// <settings root>\publish_floors\<16 hex id>.<channel>.floor: the floor of a key kept in the Credential Manager.
std::filesystem::path credman_floor_file(const std::filesystem::path& settings_root, const std::array<u8, 8>& key_id, std::string_view channel);

}  // namespace echo::publish
