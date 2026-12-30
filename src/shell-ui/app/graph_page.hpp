#pragma once
// What the Script page (bar_script.cpp) takes from the graph editor: its canvas, its checks and its edits. The page
// shows one graph by name; the panels of the old layout use the same state.
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/graph_starters.hpp>
#include <echo/scripting/node_palette.hpp>
#include <echo_contracts.hpp>
#include <ui/stock_scripts.hpp>

namespace echo::shell {

struct Shell;

// ---- graph_labels.cpp: plain names for nodes and inputs. Shown only: files, generated code and the agent keep the real
// names, and so does every tooltip.
std::string_view node_label(const script::NodeTypeInfo&);
std::string_view port_label(const script::NodeTypeInfo&, std::string_view port);
// What an exit's own name says: "Yes", "Anything else"; empty when it has none or says no more than "it is done".
std::string exit_label(u64 name_hash);
std::string exit_label(const script::NodeTypeInfo&, u64 name_hash);   // a loop's "Yes" is "Each time"
// A message of the graph's checks with the names the canvas shows: 'Play Sound' (node 7) -> 'subtitleactor' is
// 'Play a sound on an object': 'Subtitle actor'.
std::string plain_problem(const script::AuthoredGraph&, std::string_view message);
// The palette rows for a search, plain names included, the nodes that can't be used yet last. `wire` keeps only the
// types that wire fits.
void list_nodes(std::string_view text, const script::DragPin* wire, std::vector<u32>& rows);

// ---- bar_script.cpp: the page of the map's own script `name`. False when the map has none by that name.
bool open_script_page(Shell&, const std::string& name);
void open_events_page(Shell&);

// ---- graph_panel.cpp

void tick_script_build(Shell&);   // every frame: a build that ends while the page is closed
// Makes `name` the graph the canvas shows. False when the map has no such script.
bool script_page_show(Shell&, const std::string& name);
void script_page_tidy_first(const std::string& name);   // its first look is laid out by the sizes its steps are drawn with

// Turns the current canvas to 100 %, with canvas point (x, y) near its upper left corner. `width` and `height` are the
// canvas's own, in pixels.
void open_canvas_at(float x, float y, float width, float height);
// Where a run starts by itself: On Start, On Event and the like. A script opens on the first of these.
bool starts_a_run(script::NodeRole) noexcept;
// What an input is set to, as its row on the node says it; empty when nothing is set.
std::string node_value_text(Shell&, const script::AuthoredGraph&, const script::GraphNode&, const script::CatalogPort&);

struct ScriptPageState {
    std::shared_ptr<const script::AuthoredGraph> graph;
    const script::GraphNode* node{};       // the one selected node
    std::size_t              problems{};
    std::string_view         build_error;  // why the script can't be made into a game file; empty while it can
    std::string_view         flash;        // why the last action did nothing
};
ScriptPageState script_page_state();
void script_page_canvas(Shell&);
void script_page_node_settings(Shell&);   // the selected node's inputs
void script_page_problems(Shell&);        // each problem with its fix; a click selects its node
void script_page_search(Shell&);          // finds words in every script of the map, and what "Find references" found
void script_page_values(Shell&);          // the values the script remembers, and its functions
void script_page_why(Shell&);             // why the selected node didn't run

void script_page_add_node();                        // opens the node search at the middle of the canvas
void script_page_add_type(std::string type);        // puts it there straight away
void script_page_add_part(std::string key, std::vector<script::StarterArg> args);
void script_page_comment(Shell&);
void script_page_tidy(Shell&);
void script_page_fit();
void script_page_save_file(Shell&);
bool script_page_exporting();   // draws one line with Cancel while a script's file is made; false: nothing drawn
void script_page_load_file(Shell&);
void script_page_save_part(Shell&, const std::string& title);   // the selection, else the whole script

// The objects a "flash these objects" starter works on: the lists to tick, and what is ticked.
void draw_starter_objects(Shell&, const script::Starter&);
std::vector<script::Literal> starter_objects(Shell&, const script::Starter&, const script::StarterParam&);

// Makes a script and attaches it to `object`, or to the whole map, as one undo step. `wanted` is its name; empty picks one.
// Returns its name, or "" and `why`.
std::string make_script(Shell&, std::optional<ActorId> object, const script::Starter* starter, std::vector<script::StarterArg> args,
                        std::string& why, const std::string& wanted = {});
// Moves the script to `object`, or to the whole map, as one undo step. Returns why it can't, or "".
std::string run_script_on(Shell&, const std::string& name, std::optional<ActorId> object);
std::optional<ActorId> selected_object(Shell&);   // the one Details shows
// Runs the script on `object` too. Returns why it can't, or "".
std::string also_run_script_on(Shell&, const std::string& name, ActorId object);
std::string take_script_off(Shell&, const std::string& name, ActorId object);

// ---- stock_graph_view.cpp: the game's own script, with skip, switch off and rewire as small edits. False, with `why`,
// when it can't be drawn.
bool draw_stock_script(Shell&, u64 asset, std::string& why);
void fit_stock_script();
void draw_stock_loose_toggle(Shell&, u64 asset);   // shows the values no step leads to; nothing when there are none

// ---- stock_scripts_panel.cpp

// Null when the map doesn't run it. Reading the script starts with the first call; the pointer is good until the next.
const ui::StockScriptEntry* stock_script_entry(Shell&, u64 asset);
// The game's script as the user's own graph, in its place on every object, as one undo step. Returns its name, or "" and `why`.
std::string own_copy_of_stock(Shell&, u64 asset, std::string& why);
std::string switch_stock_script(Shell&, u64 asset, bool on);                          // returns why it can't, or ""
std::string replace_stock_with(Shell&, u64 asset, const std::string& script);         // the same

// ---- event_xref_hookup.cpp: who sends and who hears each event.
void draw_events_list(Shell&);

}  // namespace echo::shell
