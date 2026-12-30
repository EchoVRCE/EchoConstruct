#pragma once
// The export's file for game servers, <level>.server.json: what the shipped levels hold, their scripts as programs, and
// in plain words what a server can't do yet. An export worker keeps a ServerLevel of each level it built, writes this
// file after the map's, and then only its hash into those.
#include <atomic>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <echo/document-model/document.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/server_program.hpp>
#include <echo/scripting/stock_edits.hpp>

namespace echo::ui {

struct BuiltMap;
struct ExportSnapshot;
struct RulesRow;
class NameTable;

inline constexpr std::string_view kServerFileEnding = ".server.json";
// The note of a file without the start values that only the installed game has.
inline constexpr std::string_view kNoStartValues =
    "The start values of private matches, such as the minutes, aren't in the server file, because the editor couldn't read them from Echo VR's folder. Choose that folder in Settings and export again.";

// A sentence for the maker, and what a click on it shows.
struct ServerFileNote {
    std::string      text;
    std::vector<u64> objects;   // level node ids
    std::string      graph;     // one of the map's own scripts ...
    u32              node{};    // ... and the step in it
    bool             of_objects{};   // the text says "this object": it needs their names
    bool             of_the_game{};  // about the game's own scripts: the maker can do nothing about it
};
// The sentence with the names its objects have in the map.
std::string server_note_text(const model::Document&, const ServerFileNote&);

struct ServerFile {
    std::filesystem::path       path;   // empty: it wasn't written, and `why` says so
    std::string                 why;
    std::vector<ServerFileNote> notes;
    std::vector<std::string>    game_notes;        // for the log: what the notes' single line about the game's own scripts stands for
    bool                        about_players{};   // the first note says who can't join, or may not be able to
};

// Where a script the level runs has its steps.
struct ServerLevelScript {
    std::string                                  name;    // the map's own script; empty: one of the game's
    std::shared_ptr<const script::AuthoredGraph> graph;   // the map's own, its objects by level node id
    u64                                          stock{};   // the game's script it is or came from
    std::vector<model::ScriptConstEdit>          values;    // what the maker changed in the game's script
    std::vector<script::StockEdit>               steps;
    std::string                                  lost;      // why its steps can't be had
};

// All the server file needs of one built level, copied so that the level itself can go.
struct ServerLevel {
    std::string                      name;    // as it ships
    std::string                      stock;   // the game's level it was made from; empty: none
    std::map<u64, std::vector<u8>>   files;   // by the type's hash
    std::map<u64, ServerLevelScript> scripts;   // by the hash the level's rows name
    std::map<u64, std::vector<u8>>   walls;     // the export's walls for single models, by file name
};
ServerLevel server_level(const BuiltMap&, const ExportSnapshot&, const std::string& name);

// The settings documents the map ships, each reduced to what differs from the game's own. A combat map under a new name always
// has one for its map settings, if only an empty one: its name tells the server which level's rules they are. A map opened
// again from its exported files doesn't know that level any more, so that document is there whole, under the map's name.
struct ServerSettings {
    std::string name, json;
};
// `left_out`: a sentence for changes a server can't be given.
std::vector<ServerSettings> server_settings(std::span<const RulesRow> rows, const std::filesystem::path& corpus, const NameTable& names, const std::string& level,
                                            std::vector<std::string>& left_out);

// A built Quest level, of which only the lists of objects and ids count.
struct ServerQuestLevel {
    std::string                    name;
    std::map<u64, std::vector<u8>> files;   // by the PC type's hash
};

// The kinds of match (the server's names) that a map's own scripts run on a server when the maker didn't choose, provided they hold
// the rules, end the match, and use no step a server lacks. Known kinds: "arena", "combat_capture", "combat_payload";
// "several_discs", goals and a disc the maker added, which the server's own rules never count; "own_winner", a combat map without
// an objective whose own script names the winner when the time is up, where the server's rules know only a draw; "own_rules", where none of the game's
// rules run. A kind of the game's joins once whole matches went the same both ways; docs/creator/share.md says who runs a match.
inline constexpr std::initializer_list<std::string_view> kRunByScripts = {"several_discs", "own_winner", "own_rules", "combat_payload"};

struct ServerFileRequest {
    std::string                   title, author, version{"1"}, made_with, gametype, submode;
    std::string                   objective;     // what the maker's combat mode is about, capture_point or payload; empty: nothing chosen
    u32                           team_size{};   // 0: the maker didn't set it
    std::filesystem::path         corpus;
    std::filesystem::path         game;     // the installed game: its settings pages aren't in the corpus
    std::vector<ServerLevel>      levels;   // the level a server loads first, then those that load with it
    std::vector<ServerQuestLevel> quest;    // in the same order, up to the first room Quest lacks; empty: no Quest map
    std::string                   no_quest;     // why there is none, a sentence
    std::string                   pc_not_made;  // only the Quest map was made this time: what to do, a sentence
    std::filesystem::path         other_folder; // an export of other targets may have put its file there
    std::vector<ServerSettings>   settings;
    std::optional<bool>           server_rules;   // the server's built-in rules run the match where they can, not the map's scripts; empty: the maker didn't choose
    std::vector<std::string_view> run_by_scripts = kRunByScripts;
    std::unordered_map<u64, u64>  renames;   // level hash -> the hash it ships under
    std::string                   cannot;    // why no file may be made, and the way out; empty: it can
    std::vector<std::string>      left_out;  // sentences for the result
};

// Adds the rooms that load with a level of the game, or says in `cannot` why it can't name them all.
void add_stock_rooms(ServerFileRequest&, const std::string& level, const NameTable&);

// For a level of the game as it is, straight from the game's files. Nothing for a level no server hosts.
std::optional<ServerFileRequest> stock_server_request(const std::filesystem::path& corpus, const std::string& level, const NameTable&, bool by_scripts);

// The level files the server file is made from, by the type's hash.
std::vector<u64> server_level_types();

// Once a map file is new, the server file of an earlier export doesn't fit it. Gives those in `folder` and other_folder another
// ending, so that no server takes them. Empty, or what the maker has to do himself.
std::string set_old_server_files_aside(const ServerFileRequest&, const std::filesystem::path& folder);

// Writes <folder>/<level>.server.json, whole or not at all, and removes the earlier ones set aside.
ServerFile write_server_file(const ServerFileRequest&, const std::filesystem::path& folder, const std::atomic<bool>& cancel, std::atomic<float>* share = nullptr);

// The steps in which the server half of `sender` sends an event that a server half of `receiver` waits for.
std::vector<u32> server_sends_to(const script::ServerScript& sender, const script::ServerScript& receiver, const script::NodeCatalog&,
                                 const script::ServerContext&);

// The steps the newest Echo-RS has: rows of `version, step, output, inputs`, as its --script-steps prints them.
struct ServerSteps {
    std::string           version;   // empty: no released version runs scripts yet
    std::set<std::string> steps;     // "Type" or "Type.output"
    std::set<std::string> unanswered;   // of these, the questions about a player's own game (inputs "*")
};
ServerSteps parse_server_steps(std::string_view tsv);

}  // namespace echo::ui
