#pragma once

// CJsonResource: the balance files the rules scripts read (mp_arena_rules, <level>_map_settings, ...).
//
//   +0x000  u64 0
//   +0x008  u64 body length
//   +0x010  zeros to +0x20
//   +0x020  the source path ("rad15\json\balance\<name>.json"), NUL-padded to +0x220
//   +0x220  the UTF-8 JSON body, exactly `body length` bytes
//
// Decode refuses any byte the layout does not account for, so encode(decode(x)) == x holds for every
// file decode accepts.

#include <span>
#include <string>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::codecs {

inline constexpr std::size_t kJsonResourceHeaderSize = 0x220;
inline constexpr std::size_t kJsonResourcePathOffset = 0x20;
inline constexpr std::string_view kJsonResourceType = "CJsonResourceWin10";
// The CR table whose rows register CJsonResources by name in the game's JsonConfig registry.
inline constexpr std::string_view kJsonConfigType = "CJsonConfigCRWin10";

struct JsonResource {
    std::string source_path;
    std::string body;
};

Result<JsonResource>    decode_json_resource(std::span<const u8>);
Result<std::vector<u8>> encode_json_resource(const JsonResource&);

}  // namespace echo::codecs
