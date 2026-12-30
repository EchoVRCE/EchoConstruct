#pragma once
// The Quest output: the headset pack (QUEST_EXPORT_DESIGN §5.5, §12.4). P5 implements.
#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include <echo/quest/emit_quest.hpp>
#include <echo/quest/quest_content_pack.hpp>

namespace echo::quest {

// A level of the family the export could not build for Quest.
struct LevelLeftOut {
    std::string name, why;
};
struct QuestPackRequest {
    std::filesystem::path out_file;         // <dir>/content-<id>.zip (content_pack_file_name)
    std::string           pack_id, version;   // content_pack_id(map)
    std::span<const u8>   stock_manifest;   // ctx.quest_manifest
    std::span<const QuestEmitOutput> levels;          // one, or every level of a host family; keys de-duplicated
    std::optional<std::string>       replace_level;   // the Quest level replaced; nullopt = the map's own level, <level>_lowspec
    std::string                      level_name;      // the map's PC level: its rows named by it are re-keyed to replace_level,
                                                      // or to quest_load_name without one; empty = rows as emitted
    bool                             acknowledged{};  // required with replace_level (the Replace / Cancel answer)
    std::span<const std::filesystem::path> forbidden_roots;   // game install + Quest data roots (§9.3)
    u64                              stock_manifest_id{};   // the stock manifest's file name hash; 0 refuses STOCK_MISMATCH
    std::string                      stock_manifest_name;   // as messages name it, e.g. "the Quest game's main manifest"; never hex
    QuestPresence                    stock_holds;   // every stock manifest of the Quest data: a level loads rows of any of them
    std::span<const std::string>     level_names;   // the headset's name of each of `levels`; else its place
    std::function<std::string(u64)>  name_of;       // the report's row names; "" for a hash it cannot name
    std::span<const LevelLeftOut>    left_out;      // any: the pack is refused, as the map would lead to a level that is not there
    PackFileCheck                    check;         // write_content_pack's
    std::span<const u64>             game_scripts;  // scripts made from the Quest game's own modules; any other exports setup_bindings alone
    std::map<u64, std::vector<u8>>   programs;      // scripts that go in as checked programs instead, by name (scripts_as_programs)
};
// QUEST.PACK.{TOO_MANY_PARTS, STOCK_MISMATCH, KEY_CONFLICT, REPLACE_NEEDS_ACK, REPLACES_NOTHING, REPLACE_FAMILY, LEVELS_LEFT_OUT, WRITE,
// PC_LEVEL_HASH},
// QUEST.WRITE.INSIDE_QUEST_DATA
Status write_quest_pack(const QuestPackRequest&);
// The card's amber line, the agent warning and the job log line; one sentence source.
std::string quest_stock_replacement_message(std::optional<std::string_view> replaced_level, std::size_t stock_rows);

}  // namespace echo::quest
