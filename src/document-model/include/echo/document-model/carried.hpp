#pragma once

// Carried level files.
//
// A level ships ~90 files and the model decodes about half. The rest travel byte-for-byte: each is
// addressed by the sha256 of its stock bytes, read back from the corpus at export, and re-keyed to
// the project's level name at the offsets where the file embeds its own level hash. Those offsets
// are measured from the file's own bytes at import, never assumed per type.
//
// The carried set shrinks as decoding lands; every entry is a resource kind the editor cannot edit
// yet, and `stale_on_edit` names the ones an edit makes wrong until a packet derives them.

#include <array>
#include <string>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::model {

using Sha256 = std::array<u8, 32>;

struct CarriedFile {
    std::string      type_name;         // engine type name, or "0x<hash>" when the name is unknown
    ResourceTypeHash type{};
    Sha256           sha256{};          // of the stock bytes, before any re-key
    u64              size{};
    std::string      locator;           // corpus-relative path the bytes are read from
    std::string      not_read_from;     // the path a project names outside the map and the game files: kept, never opened
    std::vector<u32> identity_offsets;  // where the stock bytes hold their own level hash (u64 LE)
    std::vector<u32> parent_offsets;    // where they hold their parent level's hash
    std::string      stale_on_edit;     // empty, or which edit makes it wrong and who derives it
    u64              name{};            // 0: named after the level. Else the file's own resource name
                                        // (a custom map's texture), shipped under it, never re-keyed
};

struct CarriedSet {
    std::vector<CarriedFile> files;     // sorted by (type_name, name)
};

// What a carried file drives in game, as the Issues panel names it.
enum class CarriedRole : u8 { None, Lighting, Reflections, Navigation, Collision, Visibility, Placement, ObjectSettings };

// The edits that make a carried file wrong. Look and Lighting mark the bake's products: once the bake
// controller has compared the document with what ships, its verdict replaces the layout triggers.
enum StaleTrigger : u8 {
    kStaleOnMove = 1,
    kStaleOnAdd = 2,
    kStaleOnDelete = 4,
    kStaleOnLook = 8,
    kStaleOnLighting = 16,
};

struct CarriedRule {
    CarriedRole role{CarriedRole::None};
    u8          triggers{};
};

// A carried file with its bytes in hand, as the export consumes it.
// Another level's hash inside a carried file, re-pointed at export: a custom host copy's sub-level list
// names the custom sub-level, and the custom sub-level names the custom host back.
struct LevelLink {
    u32        offset{};   // in the stock bytes
    LevelToken target;
};

struct CarriedBlob {
    const CarriedFile*     file{};
    std::vector<u8>        bytes;
    std::vector<LevelLink> links;
};

}  // namespace echo::model
