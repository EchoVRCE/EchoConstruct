#pragma once

// Import of a stock level (07 §2). What decodes is replayed into the Document; every other file the
// level ships is CARRIED byte-for-byte (importers/carry.hpp) and named in the
// report, so the carried count is a published number that shrinks as decoding lands.

#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/codecs/emitters.hpp>
#include <echo/document-model/carried.hpp>
#include <echo/document-model/command_stack.hpp>

namespace echo::importers {

// The corpus file of `level_name` for `type_name`: <corpus>/<type>/<name>.bin when the extract names it,
// else <corpus>/<type>/0x<HASH>.bin. The path is returned whether or not that file exists.
std::filesystem::path corpus_file(const std::filesystem::path& corpus_root, std::string_view type_name,
                                  std::string_view level_name);

struct StockLevelSource {
    std::filesystem::path corpus_root;   // the extract's manifest directory
    std::string           level_name;    // e.g. "mpl_arena_a" — the ONE identity variable
    std::string           parent_name;   // empty for a root gamespace
    bool                  model_collision = true;  // false carries the collision files as stock bytes
    // A level the game does not ship (a custom map's package laid out as a data folder) also carries
    // every file its load list names that none of the game's levels loads: its models, baked and sky
    // textures, named by their own hashes. A stock level leaves those files to the game.
    bool                  carry_own_files = false;
    // The roster's level hashes, sorted. Only these levels' load lists (and the lists they name) say
    // what the game ships; another custom map in the data folder does not, whatever it is called.
    std::vector<u64>      game_levels;
    // false leaves Document::lights empty (codecs::fill_scene_lights skipped): the import tests' must-fail.
    bool                  fill_lights = true;
    // The corpus's folder suffix: "Win10" or "Android". The Document keeps the Win10 type names; each file
    // lookup swaps a trailing "Win10" for this suffix, and the extract's folder names are read back the other way.
    // On any suffix but Win10 the collision files are carried, never decoded (they differ on Quest).
    std::string           type_suffix = "Win10";
    // Where the level's own files are read (a Quest import's stage, in PC extract layout); empty = corpus_root.
    // The level-named files come from here only; the files its load list names are read here first, then from
    // the corpus. Their carried locators are absolute. The game's load lists and collision's shared reads stay
    // on corpus_root.
    std::filesystem::path files_root;
};

// The two halves of the import's not-own test, kept apart so "the PC game ships it" is never confused with
// "another import owns it". Every (type, name) the roster's levels load, sorted; any unreadable game load list
// refuses (IMP.OWN.ARCHIVE), since a missed list would count a shipped file as the level's own.
Result<std::vector<std::pair<u64, u64>>> game_shipped_keys(const StockLevelSource&);
// Script resources, "<level>_map_settings" and "<level>_arena_rules": the script and rules imports write them.
bool other_import_owns(const StockLevelSource&, std::pair<u64, u64> key);

// One row per file the level ships, so coverage is a published fraction and a gap is named.
struct ImportTypeRow {
    std::string type_name;
    std::size_t bytes{};
    bool        decoded{false};
    bool        carried{false};
    std::string blocked_by;   // why this type is a tracked gap, when it is one
};

struct ImportReport {
    std::vector<ImportTypeRow> types;
    std::size_t files_present{};
    std::size_t files_decoded{};
    std::size_t bytes_present{};
    std::size_t bytes_decoded{};
    std::size_t actors{};
    std::size_t components{};
    model::CarriedSet carried;   // one file per row with `carried` set, sorted by type name
};

// Decodes the level and replays it into the document through a time-sliced BulkTransaction, so an
// import cannot install a Document wholesale (04 §5.2), then gives each stored scene-block actor its node
// (persist::migrate_scene_nodes), the same fill a project open makes. `stack` must edit `doc`. The report
// is filled once the transaction has run to completion.
Result<ImportReport> import_stock_level(model::Document& doc, model::CommandStack& stack, const StockLevelSource&);

// Writes a table that a project still carries as bytes into the Document as the import writes it: its
// rows on their actors and its table resource. Writes nothing and returns false when the bytes do not
// decode, a row names an actor the document lacks or a name its system already holds, or the table
// resource already exists.
bool model_carried_table(model::DocumentEditor&, const model::Document&, const codecs::CrEmitter&, std::span<const u8> bytes);

}  // namespace echo::importers
