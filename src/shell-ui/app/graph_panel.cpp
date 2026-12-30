// The Graph panel: a visual script editor on imgui-node-editor. Every change is a pure edit on the
// authored graph (graph_commands.hpp) committed as ONE undo entry on the session's command stack, so
// Ctrl+Z walks graph edits and level edits in the order they were made.
#include "graph_panel.hpp"
#include <ui/event_xref.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/gated_insert.hpp>
#include <ui/graph_check.hpp>
#include <ui/fix_registry.hpp>
#include <ui/fixed_walls.hpp>
#include <ui/goal_flash_make.hpp>
#include <ui/object_glow.hpp>
#include <ui/object_links.hpp>
#include <ui/preflight.hpp>

#include <windows.h>
#include <commdlg.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <span>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <future>
#include <cstring>
#include <map>
#include <unordered_map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_node_editor.h>
#include <imgui_node_editor_internal.h>

#include <echo/assembler/script_stage.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/persistence/project.hpp>
#include <echo/scripting/event_registry.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/graph_layout.hpp>
#include <echo/scripting/graph_starters.hpp>
#include <echo/scripting/port_roles.hpp>
#include <echo/scripting/server_inputs.hpp>
#include <echo/scripting/user_patterns.hpp>
#include <cfloat>
#include <cctype>
#include <ui/app_jobs.hpp>
#include <ui/script_export.hpp>
#include <ui/stock_scripts.hpp>
#include <ui/symbol_choices.hpp>

#include <ui/views.hpp>

#include "commands.hpp"
#include "frame_hooks.hpp"
#include "graph_align.hpp"
#include "graph_hooks.hpp"
#include "graph_minimap.hpp"
#include "graph_page.hpp"
#include <ui/shell_layout.hpp>
#include "ui_frame_probe.hpp"
#include "alloc_counter.hpp"
#include "panels.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "wait_time.hpp"
#include "kit_imgui.hpp"
#include "validation_panel.hpp"
#include "ui_mode.hpp"
#include "node_library_panel.hpp"
#include "shell.hpp"
#include "agent/graph_files.hpp"
#include "agent/script_graphs.hpp"
#include "light_literal_widget.hpp"
#include "play_panel.hpp"

#include <ui/enum_names.hpp>
#include <ui/graph_pins.hpp>
#include <ui/map_copy.hpp>
#include <ui/inspect_setup.hpp>
#include <ui/object_ref_picker.hpp>
#include <ui/object_ref.hpp>
#include <ui/script_refs.hpp>
#include <ui/scripts_by_others.hpp>
#include <ui/object_names.hpp>
#include <echo/document-model/document.hpp>
#include <echo/persistence/minted_name.hpp>
#include <array>
#include <memory>

namespace echo::shell {
namespace {

namespace ed = ax::NodeEditor;
namespace fs = std::filesystem;
using script::AuthoredGraph;
using script::NodeTypeInfo;
using script::Edit;
using script::Literal;
using script::PinType;

// kRawIn/kRawOut: a stock-kept node's data ports. kRawWire: a stock data wire's link id, by its consumer's data_in
// index. kRerouteIn/kRerouteOut: a reroute's two pins, which share one spot.
enum PinKind : u64 { kExecIn = 1, kExecOut = 2, kDataIn = 3, kDataOut = 4, kPlays = 5, kRawIn = 6, kRawOut = 7, kRawWire = 8,
                     kRerouteIn = 9, kRerouteOut = 10 };

u64 pin_id(u32 node, PinKind kind, u32 index) { return (u64{node} << 20) | (u64{kind} << 16) | (index + 1); }
u32 pin_node(u64 id) { return static_cast<u32>(id >> 20); }
PinKind pin_kind(u64 id) { return static_cast<PinKind>((id >> 16) & 0xF); }
u32 pin_index(u64 id) { return static_cast<u32>(id & 0xFFFF) - 1; }

ImVec4 pin_colour(PinType t) {
    switch (t) {
        case PinType::Int:         return {0.35f, 0.85f, 0.75f, 1};
        case PinType::Real:        return {0.55f, 0.85f, 0.35f, 1};
        case PinType::Symbol:
        case PinType::SoundSymbol: return {0.95f, 0.55f, 0.85f, 1};
        case PinType::Bool:        return {0.90f, 0.30f, 0.30f, 1};
        case PinType::Text:
        case PinType::FixedText:   return {0.95f, 0.75f, 0.35f, 1};
        case PinType::Actor:       return {0.40f, 0.65f, 1.00f, 1};
        case PinType::Vector:
        case PinType::Real2:       return {0.95f, 0.90f, 0.40f, 1};
    }
    return {1, 1, 1, 1};
}

const char* taken_by(PinType t) {
    switch (t) {
        case PinType::Int:         return "a whole number";
        case PinType::Real:        return "a number";
        case PinType::Symbol:      return "a name";
        case PinType::SoundSymbol: return "a sound";
        case PinType::Bool:        return "yes or no";
        case PinType::Text:        return "text";
        case PinType::FixedText:   return "text of up to 63 characters";
        case PinType::Actor:       return "an object";
        case PinType::Vector:      return "a position, size or colour";
        case PinType::Real2:       return "a pair of numbers";
    }
    return "a value";
}

enum class PinShape : u8 { Flow, Circle, Diamond };

PinShape data_shape(PinType t) {
    return t == PinType::Actor || t == PinType::Symbol || t == PinType::SoundSymbol ? PinShape::Diamond : PinShape::Circle;
}

const ImVec4    kFlowColour = to_vec4(tok::wire_flow);
const ImVec4    kStockDataColour = to_vec4(tok::wire_value);   // a stock port carries no type the editor reads
constexpr float kFlowWire = 3.0f;
constexpr float kDataWire = 2.0f;
constexpr float kColumnGap = 24.0f;
constexpr float kRerouteDot = 12.0f;
constexpr float kReroutePad = 4.0f;

struct Workspace {
    std::shared_ptr<script::GraphStore> store;          // the session's; replaced when another level opens
    std::string                         catalog_error;
    std::string                         current;
    ed::EditorContext*                  editor{};
    std::map<u32, ImVec2>               placed;         // position last pushed to the canvas, per node
    u64                                 drag_key{1};
    std::string                         flash;          // the last refusal, shown under the toolbar
    char                                pattern_title[64]{};   // Save as my pattern...; empty: the graph's name
    std::vector<script::GraphRefusal>   issues;
    std::vector<script::GraphRefusal>   warnings;       // shown after the issues; never block
    bool                                checked{};
    char                                new_graph[64]{};
    char                                search[96]{};
    ImVec2                              add_at{};
    bool                                open_add{};
    u32                                 symbol_node{};  // the node whose symbol input the symbol list is open for
    std::string                         symbol_port;    // that input: "event", an On Event's "event.<k>", a case key, ...
    PinType                             symbol_type{};
    ui::SymbolKind                      symbol_kind{};
    u64                                 symbol_current{};
    bool                                open_symbols{};
    char                                symbol_filter[96]{};
    char                                symbol_new[64]{};
    std::string                         symbol_refusal;    // why the last New event minted nothing
    std::string                         symbol_searched;   // the query `symbol_rows` holds the matches of
    ui::SymbolKind                      symbol_searched_kind{};
    u64                                 symbol_searched_at = ~u64{0};   // and the symbol_choices() generation
    std::vector<u32>                    symbol_rows;
    std::map<std::string, Literal, std::less<>> editing;   // literal widgets mid-edit, by "node/port"
    std::map<std::string, LightLiteralFilter>   light_filters;   // level_light combos' filter text, by "node/port"
    const AuthoredGraph*                checked_graph{};   // the graph the issues list was made from
    std::set<std::string>               presses;        // controls a selftest pressed, taken by the next draw
    std::map<std::string, std::size_t>  starter_choice; // "<starter>/<param>": the option picked for a choice parameter
    std::map<std::string, std::set<u32>> starter_flipped;   // "<starter>/<param>": objects the author ticked off their default
    struct GlowScan {
        u64                            generation{}, revision{};
        bool                           done{};
        std::vector<ui::GlowingObject> objects;
        std::vector<std::string>       labels;   // per object, "<object>  (<parameter names>)", made once per scan
        std::vector<ui::FlashSection>  sections;   // flash_proof.tsv's sections over objects
        std::set<u32>                  ticked;     // actors ticked by default (their section's default)
        // what the ticked objects set, for summary_key's flips at this scan
        std::string                    summary_key;
        std::set<u32>                  summary_flipped;
        bool                           summary_done{};
        std::string                    summary;
    } glow_scan;   // an objects parameter's offer: the level's objects with an emissive tint
    std::string                         attach_sentence;   // as last drawn
    std::set<std::string>               laid_out;       // graphs auto layout has looked at
    std::optional<script::DragPin>      drag;           // the pin a wire was dropped from onto empty canvas
    std::vector<u32>                    add_rows;       // the Add popup's palette rows, reused every frame
    std::string                         queued_add;     // a type the Node Library asked to add
    std::vector<PresetField>            queued_fields;  // set on queued_add's ports (graph_panel_add_node)
    std::string                         queued_pattern; // a pattern the Node Library asked to insert, with its arguments
    std::vector<script::StarterArg>     queued_args;
    u32                                 queued_focus{};   // a node to select and frame on the next canvas draw
    u32                                 focus_target{};
    // The current graph's proof report (S3 5.2): the header badge is the exact placement's tier.
    bool                                proof_known{};
    std::vector<u32>                    gap_nodes;      // sorted
    std::map<u32, std::string>          gap_why;        // node -> its unproven keys, one per line

    // The background build: 1.5 s after the last edit the current graph is built as Export builds it, so a graph that
    // can't go into a map says so here.
    const AuthoredGraph*                built_graph{};
    std::string                         built_map;
    std::chrono::steady_clock::time_point edited{};
    bool                                build_due{};
    std::future<Result<CompiledScript>> build;
    std::vector<std::future<Result<CompiledScript>>> retired_builds;   // superseded; dropped once done, never waited on
    ui::MapCopy doc_copy{ui::MapCopy::After::Kept};       // the prebuild's Document copy, refreshed per build
    PrebuildState                       build_state{PrebuildState::Idle};
    std::string                         build_text;
    double                              build_began{};   // ImGui's clock
    int                                 page_frame{};    // the last frame the script page was drawn

    // What the Script toolbar and Graph details show, rebuilt only when the document, the graph or its name changes.
    struct Chrome {
        u64                                  revision{~0ull};   // the controller's edit revision
        const script::GraphStore*            store{};
        u64                                  generation{~0ull};
        std::shared_ptr<const AuthoredGraph> graph;
        std::string                          name;
        std::string                          no_table;     // why nothing can be attached, "" when it can
        std::vector<std::string>             attached;     // the objects the current graph runs on
        std::string                          runs_on;      // "Runs on: <host>", "" without a level host
        char                                 attached_chip[96]{};
    } chrome;
    int details_frame{-2};   // the last frame Graph details drew its body

    // Find (Ctrl+F): the nodes matching the query, found again when the query or the graph changes.
    struct Find {
        char                 query[96]{};
        bool                 open{};
        bool                 focus_input{};
        std::string          matched;   // the query `hits` holds the matches of
        const AuthoredGraph* graph{};   // in this graph
        std::vector<u32>     hits;      // node ids, in graph order
        std::vector<u8>      hit;       // per node index: 1 for a match
        int                  at{-1};    // the hit framed last
    } find;
    std::string      clip_text;          // the last copy; also on the OS clipboard unless a probe keeps it private
    std::vector<u32> select_after;       // nodes a paste or a probe selects once the canvas has drawn them
    int              focus_frame{-2};    // the last frame the panel had keyboard focus

    // Per-graph lookups for the canvas, built once per graph version, so a frame walks the graph without searching or
    // allocating. The canvas items are the graph's nodes in order, then the reroutes whose wire still exists.
    struct OutRow {   // one row of a node's right column: an exit, the plays pin or a data output
        u64         pin{};
        std::string label;
        PinShape    shape{};
        ImVec4      colour{};
        float       width{};   // label, gap and icon, in canvas units
    };
    enum class WireKind : u8 { Other, Exec, Data };
    struct Segment {   // one drawn piece of a wire: all of it, or the part between a pin and a reroute
        u64      id{}, from{}, to{};
        u32      a{}, b{};   // the items at its ends
        ImVec4   colour{};
        float    thickness{};
        WireKind kind{};
        u32      wire{};     // Exec: the index in links; Data: in data
        u32      before{};   // a reroute put on this piece goes before the wire's before-th reroute
    };
    struct Canvas {
        std::shared_ptr<const AuthoredGraph>          graph;
        float                                         font{};      // the font size the row widths were measured at
        std::vector<u32>                              ids;         // per item: its canvas node id
        std::unordered_map<u32, u32>                  node_at;     // node or reroute id -> item
        std::vector<u32>                              reroutes;    // per reroute item: its index in graph->reroutes
        std::vector<ImVec4>                           reroute_colour;
        std::vector<u64>                              reroute_from, reroute_to;   // the end pins of the wire it bends
        std::vector<std::vector<script::CatalogPort>> ports;       // per node, as node_ports gives them
        std::vector<std::vector<OutRow>>              outs;        // per node: its right column, top to bottom
        std::vector<u8>                               header_exit; // per node: its only exit, outs[i][0], sits in the header
        std::vector<std::vector<std::string>>         raw_in;      // per node: the stock data inputs drawn as pins
        std::vector<std::pair<u64, u32>>              read_at;     // sorted: input pin -> its index in graph->reads
        std::vector<u64>                              wired;       // sorted: every pin a wire ends at
        std::vector<Segment>                          segments;
        int                                           raw_wires{}; // segments that are stock data wires
        std::vector<ImRect>                           rects;       // per item: its canvas rect, as last drawn
        std::vector<u8>                               live;        // per item: submitted this frame
        std::vector<ed::NodeId>                       selected;    // the selected nodes, as this frame began
        std::vector<u32>                              selection;   // the selected nodes' ids, as last drawn
        std::vector<u8>                               hidden;      // per node: inside a collapsed comment
        std::vector<std::size_t>                      folded;      // per comment: the nodes it hides while collapsed
        std::vector<u8>                               measured;    // per item: its rect is a drawn node's
        PinPlaces                                     pins;        // `moved` also when a box or the wiring changed
        std::vector<std::vector<ImVec2>>              routes;      // per segment: its routed polyline
        RoutedWires                                   wires;
        std::vector<MapRect>                          map_rects;   // per node: its rect for the minimap, empty while hidden
        bool                                          hide_unwired{};      // the view switch the pins were last drawn with
    } canvas;
};

graph_probe::Counters g_counters;
bool                  g_counting = false;
graph_probe::Mutant   g_mutant = graph_probe::Mutant::None;
u32                   g_watch = 0;
bool                  g_draw_all = false;
bool                  g_recording = false;
bool                  g_private_clip = false;
std::unordered_map<u32, graph_probe::PinSide> g_pin_sides;
const NodeView*       g_body = nullptr;   // the node draw_node_body is drawing: its own pins say whether they are wired
bool                  g_hide_unwired = false;   // the current graph's "Hide unwired pins", while its canvas draws

// Find references and Search scripts: rows from the shared index, built when a query runs, never per frame.
struct RefsView {
    std::array<char, 128>      query{};
    double                     typed_at = -1.0;   // when the query last changed; -1 once it has run
    u32                        menu_node{};       // the node the context menu was opened on
    script::DataLink           menu_wire;         // the authored data wire the wire menu was opened on
    std::string                heading;
    std::vector<ui::ScriptRef> rows;
    std::vector<std::string>   labels;            // per row, as listed
};
RefsView g_refs;
constexpr double kSearchDebounce = 0.25;
constexpr int    kWireLayer = 6;   // imgui-node-editor's c_LinkChannel_Selection: over its background, under its links and nodes
constexpr float  kWirePick = 6.0f;
const ImVec4     kHiddenWire{0, 0, 0, 0};

bool mutant(graph_probe::Mutant m) { return g_mutant == m; }

Workspace& ws() {
    static Workspace w;
    return w;
}

void pin_icon(PinShape shape, ImVec4 colour, bool filled) {
    const float size = ImGui::GetTextLineHeight();
    ImGui::Dummy(ImVec2(size, size));
    const ImVec2 lo = ImGui::GetItemRectMin();
    const ImVec2 c{lo.x + size * 0.5f, lo.y + size * 0.5f};
    const float  r = size * 0.32f;
    const ImU32  col = ImGui::ColorConvertFloat4ToU32(colour);
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    switch (shape) {
    case PinShape::Flow: {
        const ImVec2 a{c.x - r, c.y - r * 1.15f}, tip{c.x + r * 1.15f, c.y}, b{c.x - r, c.y + r * 1.15f};
        if (filled) draw->AddTriangleFilled(a, tip, b, col);
        else draw->AddTriangle(a, tip, b, col, 1.5f);
        break;
    }
    case PinShape::Circle:
        if (filled) draw->AddCircleFilled(c, r, col);
        else draw->AddCircle(c, r, col, 0, 1.5f);
        break;
    case PinShape::Diamond: {
        const float  d = r * 1.25f;
        const ImVec2 top{c.x, c.y - d}, right{c.x + d, c.y}, bottom{c.x, c.y + d}, left{c.x - d, c.y};
        if (filled) draw->AddQuadFilled(top, right, bottom, left, col);
        else draw->AddQuad(top, right, bottom, left, col, 1.5f);
        break;
    }
    }
}

bool is_wired(u64 pin) {
    if (g_body != nullptr) {
        for (const std::span<const NodeViewPin> side : {g_body->inputs, g_body->outputs}) {
            for (const NodeViewPin& p : side) {
                if (p.id == pin) return p.wired;
            }
        }
        return false;
    }
    const std::vector<u64>& wired = ws().canvas.wired;
    return std::binary_search(wired.begin(), wired.end(), pin);
}

// A pin is its icon alone, pivoted on the icon's outer side: a wire leaves an output rightwards from the node's right
// edge and enters an input from the left, so it never crosses its own node.
void draw_pin(u64 id, bool output, PinShape shape, ImVec4 colour) {
    ed::BeginPin(ed::PinId(id), output ? ed::PinKind::Output : ed::PinKind::Input);
    ed::PinPivotAlignment(output ? ImVec2(1.0f, 0.5f) : ImVec2(0.0f, 0.5f));
    pin_icon(shape, colour, is_wired(id));
    ed::EndPin();
    const ImVec2 lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax();
    PinPlaces*   places = g_body != nullptr ? g_body->places : &ws().canvas.pins;
    if (places != nullptr) places->note(id, ImVec2(output ? hi.x : lo.x, (lo.y + hi.y) * 0.5f));
    if (g_body != nullptr) return;
    if (!g_recording) return;
    graph_probe::PinSide& side = g_pin_sides[pin_node(id)];
    side.node = pin_node(id);
    if (output) {
        ++side.outputs;
        side.out_left = std::min(side.out_left, ImGui::GetItemRectMin().x);
    } else {
        ++side.inputs;
        side.in_right = std::max(side.in_right, ImGui::GetItemRectMax().x);
    }
}

// Where a node's header and body start, for laying out its right column once the left one is down.
struct NodeColumns {
    ImVec2 origin;
    float  header_right{};   // where the title ends
    float  body_top{};
};

void draw_out_row(const Workspace::OutRow& row, ImVec2 at) {
    ImGui::SetCursorScreenPos(at);
    if (mutant(graph_probe::Mutant::OneColumn)) {   // the old card: the pin first, at the left edge
        draw_pin(row.pin, true, row.shape, row.colour);
        if (!row.label.empty()) {
            ImGui::SameLine();
            kit::TextUnformatted(kit::text(row.label.c_str()));
        }
        return;
    }
    if (!row.label.empty()) {
        kit::TextUnformatted(kit::text(row.label.c_str()));
        ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
    }
    draw_pin(row.pin, true, row.shape, row.colour);
}

// Draws a node's outputs once its header and left column are down (`left_max`: the left column's bottom-right): the
// only exit in the header, the other rows in a right column, every pin on the node's right edge. Sizes the node to fit.
bool out_row_hidden(const Workspace::OutRow& row) { return g_hide_unwired && pin_kind(row.pin) == kDataOut && !is_wired(row.pin); }

// A wire dragged from an input looks for an exit.
bool seeks_an_exit() {
    ed::Detail::CreateItemAction& drag = reinterpret_cast<ed::Detail::EditorContext*>(ed::GetCurrentEditor())->GetItemCreator();
    return drag.IsDragging() && drag.m_DraggedPin != nullptr && drag.m_DraggedPin->m_Kind == ed::PinKind::Input;
}

void draw_right_column(const NodeColumns& at, ImVec2 left_max, std::span<const Workspace::OutRow> rows, bool header_exit, bool* all_exits) {
    const std::span<const Workspace::OutRow> column = header_exit ? rows.subspan(1) : rows;
    const bool many = all_exits != nullptr && column.size() > kManyExits;
    const bool used_only = many && !*all_exits && !seeks_an_exit();
    const auto skipped = [&](const Workspace::OutRow& row) { return out_row_hidden(row) || (used_only && !is_wired(row.pin)); };
    const std::string more = many ? *all_exits ? std::string("Show used ones") : "Show all (" + std::to_string(column.size()) + ")" : std::string();
    float column_w = many ? ImGui::CalcTextSize(more.c_str()).x + 2.0f * ImGui::GetStyle().FramePadding.x : 0.0f;
    bool  any_row = many;
    for (const Workspace::OutRow& row : column) {
        if (skipped(row)) continue;
        column_w = std::max(column_w, row.width);
        any_row = true;
    }
    const float header_w = at.header_right - at.origin.x + (header_exit ? kColumnGap + rows[0].width : 0.0f);
    const float body_w = left_max.x - at.origin.x + (any_row ? kColumnGap + column_w : 0.0f);
    const float width = std::max(header_w, body_w);
    const float right = at.origin.x + width;
    const bool  one_column = mutant(graph_probe::Mutant::OneColumn);
    if (header_exit) draw_out_row(rows[0], {one_column ? at.origin.x : right - rows[0].width, at.origin.y});
    float y = at.body_top;
    for (const Workspace::OutRow& row : column) {
        if (skipped(row)) continue;
        draw_out_row(row, {one_column ? at.origin.x : right - row.width, y});
        y += ImGui::GetTextLineHeightWithSpacing();
    }
    if (many) {
        ImGui::SetCursorScreenPos({right - column_w, y});
        if (kit::Button(ui::shown_text(more), kit::Kind::Tertiary, kit::Size::Sm)) *all_exits = !*all_exits;
        y = ImGui::GetItemRectMax().y;
    }
    ImGui::SetCursorScreenPos({at.origin.x, std::max(left_max.y, y)});
    ImGui::Dummy({width, 0.0f});
}

// A button's click, or a selftest's press of the same control (by `key`); a disabled control
// cannot be pressed either way.
bool pressed(bool clicked, const std::string& key) {
    if ((ImGui::GetCurrentContext()->LastItemData.ItemFlags & ImGuiItemFlags_Disabled) != 0) return false;
    return ws().presses.erase(key) > 0 || clicked;
}

std::vector<std::vector<std::string>> read_tsv(const fs::path& path) {
    std::vector<std::vector<std::string>> rows;
    std::ifstream in(path);
    bool header = true;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        if (std::exchange(header, false)) continue;
        std::vector<std::string> cells;
        std::istringstream fields(line);
        for (std::string cell; std::getline(fields, cell, '\t');) cells.push_back(cell);
        rows.push_back(std::move(cells));
    }
    return rows;
}

std::optional<u64> parse_hex64(std::string_view text) {
    if (text.starts_with("0x")) text.remove_prefix(2);
    u64 v = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), v, 16);
    if (ec != std::errc{} || end != text.data() + text.size()) return std::nullopt;
    return v;
}

struct TemplateHost {
    std::string gametype;
    u64         host_nodeid{};
    std::string host_class;
    std::string rule;                // rules_actor | fallback:<class> | none
    std::string round_end_request;   // an event name, or none:<reason>
};

struct RoundEndRequest {
    std::string gametype;
    std::string name;
    std::string detail;
};

// SC9's template host census (I7) and SC0's round-end requests, from the stock
// script tables' folder.
struct ScriptUxData {
    std::vector<TemplateHost>                  hosts;
    std::map<u64, RoundEndRequest>             requests;   // by event hash
};

const ScriptUxData& ux_data() {
    static const ScriptUxData data = [] {
        ScriptUxData d;
        const std::optional<fs::path> dir = ui::find_stock_script_data();
        if (!dir) return d;
        for (const auto& row : read_tsv(*dir / "template_hosts.tsv")) {
            if (row.size() < 7) continue;
            if (const auto host = parse_hex64(row[2])) d.hosts.push_back({row[1], *host, row[3], row[5], row[6]});
        }
        for (const auto& row : read_tsv(*dir / "event_roles.tsv")) {
            if (row.size() < 6 || row[0] != "request" || !row[5].starts_with("round_end")) continue;
            if (const auto hash = parse_hex64(row[2])) d.requests[*hash] = {row[1], row[3], row[5]};
        }
        return d;
    }();
    return data;
}

std::string spaced(std::string text) {
    std::replace(text.begin(), text.end(), '-', ' ');
    std::replace(text.begin(), text.end(), ';', ',');
    return text;
}

bool g_family_from_preset = false;
bool g_play_name_keys = false;

// Attached scripts live under the session's map name, the one renames and Export move them under; the Play panel's
// field only proposes the next name.
std::string script_map(Shell& s) { return g_play_name_keys ? export_map_name(s) : s.session().export_map_name(); }

// What "Attach to level" does on this level's gametype, from the census row for its host.
std::string attach_sentence(const std::string& gametype, u64 host_nodeid, const std::string& host_label) {
    const ScriptUxData& data = ux_data();
    const TemplateHost* exact = nullptr;
    const TemplateHost* same_gametype = nullptr;
    for (const TemplateHost& h : data.hosts) {
        if (h.gametype != gametype) continue;
        if (same_gametype == nullptr) same_gametype = &h;
        if (h.host_nodeid == host_nodeid) exact = &h;
    }
    std::string out = "\"Attach to level\" puts the graph on " + host_label;
    if (exact != nullptr && exact->rule == "rules_actor") {
        out += ", the object that runs the " + gametype + " rules script.";
    } else if (exact != nullptr && exact->rule.starts_with("fallback:")) {
        out += ", the level's " + exact->rule.substr(9) + " object. The " + gametype +
               " rules script runs on another object, so reach it with Send Event Global.";
    } else {
        out += ".";
    }
    const TemplateHost* request = exact != nullptr ? exact : same_gametype;
    if (request == nullptr) return out;
    if (request->round_end_request.starts_with("none:")) {
        return out + " Ending the round from a graph is NOT AVAILABLE on " + gametype + ": " +
               spaced(request->round_end_request.substr(5)) + ".";
    }
    return out + " To end the round, send " + request->round_end_request + " with Send Event Global.";
}

const RoundEndRequest* round_end_request(u64 event_hash) {
    const auto& requests = ux_data().requests;
    const auto it = requests.find(event_hash);
    return it == requests.end() ? nullptr : &it->second;
}

const script::NodeCatalog* catalog() { return ui::script_catalog(&ws().catalog_error); }

std::shared_ptr<const AuthoredGraph> current_graph() { return ws().store ? ws().store->get(ws().current) : nullptr; }

bool commit(Shell& s, Edit edit, std::string label, CommandId coalesce = CommandId{0},
            const std::optional<model::DerivedMark>& mark = std::nullopt) {
    Workspace& w = ws();
    if (!edit.graph) {
        w.flash = edit.refusal;
        return false;
    }
    std::erase_if(edit.graph->reroutes, [&](const script::GraphReroute& r) { return !script::reroute_wire_exists(*edit.graph, r); });
    auto after = std::make_shared<const AuthoredGraph>(std::move(*edit.graph));
    std::string what = label;
    // No payload: the graph section of the project holds the graph, and the journal never replays this kind.
    persist::AuthoredCommand authored = agent::graph_edit_step(s.controller, w.store, w.current, after, std::move(label), mark, coalesce);
    // through the controller, as the Inspector edits: it publishes the edit, so dependent views refresh
    s.controller.submit_command(std::move(authored), std::move(what));
    w.flash.clear();
    w.checked = false;
    return true;
}

graph_hooks::PanelAccess panel_access(Shell& s, const AuthoredGraph& graph) {
    Workspace& w = ws();
    return {s, graph, catalog(), w.editing, w.add_at, w.canvas.selection, commit};
}

// A std::async future waits for its task when destroyed, so a superseded build is parked, not dropped.
void retire_build(Workspace& w) {
    if (w.build.valid()) w.retired_builds.push_back(std::move(w.build));
}

void sync_level(Shell& s) {
    Workspace& w = ws();
    const std::shared_ptr<script::GraphStore>& store = s.session().graphs();
    if (store == w.store) return;
    w.store = store;
    const std::vector<std::string> names = store->names();
    w.current = names.empty() ? std::string{} : names.front();
    w.placed.clear();
    w.editing.clear();
    w.issues.clear();
    w.warnings.clear();
    w.checked = false;
    w.checked_graph = nullptr;
    w.flash.clear();
    w.built_graph = nullptr;
    w.build_due = false;
    retire_build(w);
    w.build_state = PrebuildState::Idle;
    w.build_text.clear();
}

std::optional<ActorId> selected_actor(Shell& s) {
    const auto& actors = s.controller.document().actors;
    if (s.selected >= actors.size()) return std::nullopt;
    return actors[s.selected].id;
}

// Stock actors have no engine name; the Hierarchy's label is what the user knows the object by.
std::string outline_label(Shell& s, const model::Actor& actor) {
    const auto& actors = s.controller.document().actors;
    const auto index = static_cast<std::size_t>(&actor - actors.data());
    if (index < s.outline.size()) return s.outline[static_cast<u32>(index)].label;
    return ui::shown_object_name(actor);
}

bool apply_attach(Shell& s, script::ScriptAttachCommand::Direction dir, std::optional<ActorId> actor) {
    Workspace& w = ws();
    if (!actor) {
        w.flash = "Select an object in the Scene first.";
        return false;
    }
    const std::shared_ptr<const script::AuthoredGraph> graph = s.session().graphs() ? s.session().graphs()->get(w.current) : nullptr;
    auto made = script::ScriptAttachCommand::make(s.controller.document(), *actor, dir, script_map(s), w.current,
                                                  graph ? std::string_view(graph->instance) : std::string_view{});
    if (!made.has_value()) {
        w.flash = made.diagnostics().front().message;
        return false;
    }
    persist::AuthoredCommand authored{std::move(made.value()), persist::JournaledCommand{"script.attach", {}}};
    s.controller.submit_command(std::move(authored), dir == script::ScriptAttachCommand::Direction::Attach ? "Attach script" : "Detach script");
    w.flash.clear();
    if (dir == script::ScriptAttachCommand::Direction::Attach && graph && catalog() != nullptr)
        w.flash = ui::attached_but_incomplete(*graph, *catalog(), s.controller.document());
    return true;
}

// The actor holding the current graph's row, wherever it was attached (under any earlier host rule).
std::optional<ActorId> graph_host(Shell& s) {
    const std::shared_ptr<script::GraphStore>& store = s.session().graphs();
    if (!store) return std::nullopt;
    for (const script::Attached& a : script::attached_scripts(s.controller.document(), *store, script_map(s))) {
        if (a.graph == ws().current) return a.actor;
    }
    return std::nullopt;
}

// `codegen` off: only the O(n) construct checks, as run on every edit; the Check button also generates.
void run_check(const model::Document& doc, bool codegen = true) {
    Workspace& w = ws();
    const auto graph = current_graph();
    w.issues.clear();
    w.warnings.clear();
    w.checked = true;
    w.checked_graph = graph.get();
    w.proof_known = false;
    w.gap_nodes.clear();
    w.gap_why.clear();
    if (!graph || catalog() == nullptr) return;
    ui::GraphCheck check = ui::check_graph(*graph, *catalog(), doc, w.current, &ui::editor_event_registry(), codegen);
    w.issues   = std::move(check.issues);
    w.warnings = std::move(check.warnings);
    for (const ScriptProofGap& gap : check.gaps) {
        if (w.gap_nodes.empty() || w.gap_nodes.back() != gap.node) w.gap_nodes.push_back(gap.node);
        std::string& why = w.gap_why[gap.node];
        why += (why.empty() ? "" : "\n") + gap.key + " (" + gap.why + ")";
    }
    w.proof_known = check.proof_known;
}

void build_failed(std::span<const Diagnostic> diagnostics) {
    Workspace& w = ws();
    w.build_state = PrebuildState::Failed;
    w.build_text = diagnostics.empty() ? std::string("The build failed without a message.") : diagnostics.front().message;
}

constexpr auto kBuildDebounce = std::chrono::milliseconds(1500);
constexpr char kScriptBuildWait[] = "scripts";
void take_build_result();

// Edits restart the 1.5 s wait. The UI thread only refreshes its document copy and the graph list; the Ship source, the
// expansion and the program are made on start_prebuild's worker.
void tick_prebuild(Shell& s, const std::shared_ptr<const AuthoredGraph>& graph) {
    Workspace& w = ws();
    const auto now = std::chrono::steady_clock::now();
    const std::string map = script_map(s);
    std::erase_if(w.retired_builds, [](const std::future<Result<CompiledScript>>& f) {
        return f.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    });
    if (graph.get() != w.built_graph || map != w.built_map) {
        w.built_graph = graph.get();
        w.built_map = map;
        retire_build(w);
        w.build_due = graph != nullptr;
        w.edited = now;
        w.build_state = graph ? PrebuildState::Waiting : PrebuildState::Idle;
        w.build_text = graph ? "Your scripts are made ready when you stop editing." : "";
    }
    if (w.build_due && ui::scripts_wait_for_the_user(s.session())) {
        w.build_text = "Somebody else's scripts are built when you press Play or Export.";
    } else if (w.build_due && now - w.edited >= kBuildDebounce) {
        // A few milliseconds a frame: at once, the first copy of the arena is a visible hitch.
        std::shared_ptr<const model::Document> doc = w.doc_copy.next(s.controller, s.controller.edit_revision());
        if (doc == nullptr) return;
        w.build_due = false;
        // Export's own source (corpus, project events). catalog() runs here: it records its error in the workspace.
        ui::ScriptProviderSource source = ui::session_script_source(s.session(), w.store ? ui::snapshot_graphs(*w.store) : nullptr);
        w.build = ui::start_prebuild(std::move(doc), std::move(source), catalog(), map, w.current);
        w.build_state = PrebuildState::Building;
        w.build_text = "Getting your scripts ready. You can go on working.";
        w.build_began = ImGui::GetTime();
    }
    take_build_result();
}

void take_build_result() {
    Workspace& w = ws();
    if (w.build_state == PrebuildState::Building && w.build.valid() &&
        w.build.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        const Result<CompiledScript> built = w.build.get();
        if (!built.has_value()) return build_failed(built.diagnostics());
        note_wait(kScriptBuildWait, ImGui::GetTime() - w.build_began);
        w.build_state = PrebuildState::Ready;
        w.build_text = "Your scripts are ready for Play and Export.";
    }
}

void draw_build_status() {
    const Workspace& w = ws();
    if (w.build_state == PrebuildState::Idle) return;
    const ImVec4 colour = w.build_state == PrebuildState::Ready    ? to_vec4(tok::ok)
                          : w.build_state == PrebuildState::Failed ? to_vec4(tok::error)
                                                                  : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
    ImGui::PushTextWrapPos(0);
    kit::TextColored(colour, kit::format("%s", w.build_text.c_str()));
    if (w.build_state == PrebuildState::Building)
        kit::TextDisabled(kit::format("%s", wait_shown({.key = kScriptBuildWait, .seconds = ImGui::GetTime() - w.build_began}).words.c_str()));
    ImGui::PopTextWrapPos();
}

// SC8's starters: beside the editor (the build copies data/templates there), else the source checkout's.
script::StarterLibrary* mutable_starter_library(std::string* error) {
    static std::string why;
    static std::optional<script::StarterLibrary> library = []() -> std::optional<script::StarterLibrary> {
        wchar_t exe[MAX_PATH]{};
        fs::path folder;
        if (GetModuleFileNameW(nullptr, exe, MAX_PATH) != 0) folder = fs::path(exe).parent_path() / "templates" / "graphs";
        if (!fs::exists(folder / "starters.tsv")) {
            if (const auto data = ui::find_stock_script_data()) folder = data->parent_path() / "templates" / "graphs";
        }
        if (catalog() == nullptr) {
            why = ws().catalog_error;
            return std::nullopt;
        }
        Result<script::StarterLibrary> loaded = script::load_starters(folder, *catalog());
        if (!loaded.has_value()) {
            why = loaded.diagnostics().empty() ? "The starter graphs were not found." : loaded.diagnostics().front().message;
            return std::nullopt;
        }
        // SC-09: my patterns join the shipped ones, read once here and again after Save as my pattern.
        script::load_user_patterns(user_settings_file("patterns"), loaded.value());
        return std::move(loaded.value());
    }();
    if (error != nullptr) *error = why;
    return library ? &*library : nullptr;
}

const script::StarterLibrary* starter_library(std::string* error) { return mutable_starter_library(error); }

const Workspace::GlowScan& glow_scan(Shell& s) {
    Workspace::GlowScan& scan = ws().glow_scan;
    const u64 generation = s.session().generation(), revision = s.controller.content_revision();
    if (!scan.done || scan.generation != generation || scan.revision != revision) {
        std::vector<ActorId> candidates;
        for (const model::Actor& a : s.controller.document().actors) candidates.push_back(a.id);
        scan = {generation, revision, true, ui::glowing_objects(s.controller, candidates)};
        scan.labels.reserve(scan.objects.size());
        for (const ui::GlowingObject& g : scan.objects) {
            const model::Actor* actor = model::find_actor(s.controller.document(), g.actor);
            std::string label = actor != nullptr ? ui::actor_label(*actor, s.session().names()) : std::string("(object)");
            std::vector<std::string> named = g.tints;
            for (const std::string& f : g.flash)
                if (std::ranges::find(named, f) == named.end()) named.push_back(f);
            for (std::size_t i = 0; i < named.size(); ++i) label += (i == 0 ? "  (" : ", ") + named[i];
            scan.labels.push_back(label + ")");
        }
        scan.sections = ui::flash_sections(scan.objects, "can glow (currently dark)");
        for (const ui::FlashSection& section : scan.sections) {
            if (!section.ticked) continue;
            for (const u32 i : section.objects) scan.ticked.insert(static_cast<u32>(scan.objects[i].actor));
        }
    }
    return scan;
}

const std::vector<ui::GlowingObject>& glowing_objects(Shell& s) { return glow_scan(s).objects; }

// Ticked by default when its flash_proof section is (seen or stock, and glowing now or a flash_first colour); the
// author's clicks flip that.
bool object_picked(const Workspace::GlowScan& scan, const ui::GlowingObject& g, const std::set<u32>& flipped) {
    return scan.ticked.contains(static_cast<u32>(g.actor)) != flipped.contains(static_cast<u32>(g.actor));
}

// "Blinks through: layer0.emissive.tint (727 objects), ..." over the ticked objects a script can reach.
void refresh_flash_summary(Shell& s, const std::string& key) {
    glow_scan(s);
    Workspace::GlowScan& scan = ws().glow_scan;
    const std::set<u32>& flipped = ws().starter_flipped[key];
    if (scan.summary_done && scan.summary_key == key && scan.summary_flipped == flipped) return;
    std::vector<std::pair<std::string, std::size_t>> by_name;
    for (const ui::GlowingObject& g : scan.objects) {
        if (g.path == ui::ModelPath::None || !object_picked(scan, g, flipped)) continue;
        for (const std::string& name : g.flash) {
            auto named = std::ranges::find(by_name, name, &std::pair<std::string, std::size_t>::first);
            if (named == by_name.end()) named = by_name.insert(by_name.end(), {name, 0});
            ++named->second;
        }
    }
    std::string summary;
    for (const auto& [name, objects] : by_name)
        summary += (summary.empty() ? "Blinks through: " : ", ") + name + " (" + std::to_string(objects) + (objects == 1 ? " object)" : " objects)");
    scan.summary = summary.empty() ? std::string("No ticked object blinks.") : summary;
    scan.summary_key = key;
    scan.summary_flipped = flipped;
    scan.summary_done = true;
}

// An objects parameter's list: the ticked objects.
std::vector<script::Literal> picked_objects(Shell& s, const std::string& key) {
    const std::set<u32>& flipped = ws().starter_flipped[key];
    std::vector<script::Literal> out;
    for (const ui::GlowingObject& g : glowing_objects(s)) {
        if (g.path != ui::ModelPath::None && object_picked(ws().glow_scan, g, flipped)) out.push_back({PinType::Actor, static_cast<u32>(g.actor), {}});
    }
    return out;
}

void add_starter(Shell& s, const script::Starter& starter, const std::string& gametype) {
    Workspace& w = ws();
    std::string name = w.new_graph[0] != 0 ? std::string(w.new_graph) : starter.key;
    for (int n = 2; w.store->get(name); ++n) name = starter.key + "_" + std::to_string(n);
    std::vector<script::StarterArg> args;
    for (const script::StarterParam& p : starter.params) {
        const auto picked = w.starter_choice.find(starter.key + "/" + p.name);
        if (picked != w.starter_choice.end() && picked->second < p.choices.size()) args.push_back({p.name, p.choices[picked->second].value, {}});
        if (p.actors || p.rows) args.push_back({p.name, {}, {}, picked_objects(s, starter.key + "/" + p.name)});
    }
    if (!starter.parts.empty()) {
        const std::string label = "New graph from starter " + starter.title;
        Result<ui::GoalFlashMade> flash = ui::make_goal_flash(s.controller, agent::level_events(s.controller), *starter_library(nullptr), *catalog(),
                                                              starter, name, std::move(args), label);
        if (!flash.has_value()) {
            w.flash = flash.diagnostics().front().message;
            return;
        }
        w.current = flash.value().graphs.front();
        w.placed.clear();
        w.new_graph[0] = 0;
        w.flash = flash.value().status;
        for (const std::string& warning : flash.value().warnings) w.flash += " " + warning;
        return;
    }
    script::Edit made = ui::gamemode::gated_starter(*starter_library(nullptr), *catalog(), starter.key, gametype, args);
    if (!made.graph) {
        w.flash = made.refusal;
        return;
    }
    std::string warned;
    for (const script::StarterWarning& warning : script::starter_warnings(starter, args)) warned += (warned.empty() ? "" : " ") + warning.text;
    w.current = name;
    w.placed.clear();
    if (commit(s, std::move(made), "New graph from starter " + starter.title)) w.new_graph[0] = 0;
    if (!warned.empty()) w.flash = warned;
}

// "New graph from starter": the starters this level's gametype can run; the others say why not.
// The starter list: the classic panel's popup and the Script toolbar's From starter menu. With `only`, that starter's
// object lists alone, for the New script window.
void draw_starter_items(Shell& s, const script::Starter* only = nullptr) {
    Workspace& w = ws();
    std::string why;
    const script::StarterLibrary* library = starter_library(&why);
    const std::string gametype = graph_panel_gametype(s);
    const std::vector<script::StarterOffer> offers =
        library ? ui::evidence::gated_offers(false, script::starters_for(*library, gametype)) : std::vector<script::StarterOffer>{};
    if (library == nullptr) kit::TextDisabled(kit::format("%s", why.c_str()));
    if (library != nullptr && only == nullptr) {
        for (const std::string& skipped : library->problems) kit::TextDisabled(kit::format("Not offered: %s", skipped.c_str()));
    }
    for (const script::StarterOffer& offer : offers) {
        if (only != nullptr && offer.starter != only) continue;
        ImGui::PushID(offer.starter->key.c_str());
        if (only == nullptr) {
            kit::BeginDisabled(!offer.available, "why.graph.starter_unavailable");
            if (kit::Selectable(kit::label(offer.starter->title.c_str()))) add_starter(s, *offer.starter, gametype);
            kit::EndDisabled();
            ImGui::PushTextWrapPos(px(360));
            kit::TextDisabled(kit::format("%s", offer.sentence.c_str()));
            ImGui::PopTextWrapPos();
        }
        for (const script::StarterParam& p : offer.starter->params) {
            if ((!p.actors && !p.rows) || !offer.available) continue;
            const std::string key = offer.starter->key + "/" + p.name;
            const Workspace::GlowScan& scan = glow_scan(s);
            const std::vector<ui::GlowingObject>& glowing = scan.objects;
            if (glowing.empty()) {
                ImGui::TextDisabled("%s: no object in this level draws a material with an emissive tint. Make a glowing piece into "
                                    "an object (a prop) first.", p.name.c_str());
                continue;
            }
            std::set<u32>& flipped = w.starter_flipped[key];
            const std::string lights = ui::room_lights_line();
            if (!lights.empty()) ImGui::TextWrapped("%s", lights.c_str());
            bool unverified_said = false;
            for (std::size_t si = 0; si < scan.sections.size(); ++si) {
                const ui::FlashSection& section = scan.sections[si];
                if (section.proof == ui::Proof::Unverified && !section.dark && !unverified_said) {
                    unverified_said = true;
                    ImGui::SeparatorText(std::string(ui::kUnverifiedHeading).c_str());
                    ImGui::PushTextWrapPos(px(360));
                    ImGui::TextDisabled("%s", std::string(ui::kUnverifiedWhy).c_str());
                    ImGui::PopTextWrapPos();
                }
                std::size_t ticked = 0;
                for (const u32 i : section.objects) ticked += object_picked(scan, glowing[i], flipped) ? 1 : 0;
                std::string header = section.dark ? p.name + ": " + section.title : section.title;
                if (section.tickable) header += " (" + std::to_string(ticked) + " ticked)";
                header += "###section" + std::to_string(si);
                if (!ImGui::TreeNodeEx(header.c_str(), section.ticked ? ImGuiTreeNodeFlags_DefaultOpen : ImGuiTreeNodeFlags_None)) continue;
                const float row_height = ImGui::GetFrameHeightWithSpacing();
                ImGui::BeginChild("##objects", {px(360), row_height * static_cast<float>(std::min<std::size_t>(section.objects.size(), 10)) + px(4)}, ImGuiChildFlags_Borders);
                ImGuiListClipper clipper;
                clipper.Begin(static_cast<int>(section.objects.size()), row_height);
                while (clipper.Step()) {
                    for (int r = clipper.DisplayStart; r < clipper.DisplayEnd; ++r) {
                        const u32 i = section.objects[static_cast<std::size_t>(r)];
                        if (!section.tickable) {
                            ImGui::TextDisabled("%s", scan.labels[i].c_str());
                            continue;
                        }
                        const ui::GlowingObject& g = glowing[i];
                        bool on = object_picked(scan, g, flipped);
                        ImGui::PushID(static_cast<int>(g.actor));
                        if (ImGui::Checkbox(scan.labels[i].c_str(), &on)) {
                            if (on == scan.ticked.contains(static_cast<u32>(g.actor))) flipped.erase(static_cast<u32>(g.actor));
                            else flipped.insert(static_cast<u32>(g.actor));
                        }
                        ImGui::PopID();
                    }
                }
                ImGui::EndChild();
                ImGui::TreePop();
            }
            refresh_flash_summary(s, key);
            ImGui::PushTextWrapPos(px(360));
            ImGui::TextUnformatted(scan.summary.c_str());
            ImGui::PopTextWrapPos();
            const std::vector<script::StarterArg> listed{{p.name, {}, {}, picked_objects(s, key)}};
            for (const script::StarterWarning& warning : script::starter_warnings(*offer.starter, listed)) {
                ImGui::PushTextWrapPos(px(360));
                ImGui::TextColored(ImVec4(1.f, 0.75f, 0.3f, 1.f), "%s", warning.text.c_str());
                ImGui::PopTextWrapPos();
            }
        }
        for (const script::StarterParam& p : offer.starter->params) {
            if (p.choices.empty() || !offer.available || only != nullptr) continue;
            const auto fallback = std::ranges::find_if(p.choices, [&](const script::StarterChoice& c) { return p.fallback && c.value.bits == p.fallback->bits; });
            std::size_t& pick = w.starter_choice.try_emplace(offer.starter->key + "/" + p.name, std::size_t(fallback == p.choices.end() ? 0 : fallback - p.choices.begin())).first->second;
            ImGui::SetNextItemWidth(px(240));
            if (kit::BeginCombo(kit::label(p.name.c_str()), kit::opt_text(p.choices[pick].label.c_str()))) {
                // a glow parameter the picked objects' materials have says on how many of them
                const bool lists_objects = std::ranges::any_of(offer.starter->params, &script::StarterParam::actors);
                for (std::size_t i = 0; i < p.choices.size(); ++i) {
                    std::string label = p.choices[i].label;
                    if (lists_objects && p.choices[i].value.type == PinType::Symbol) {
                        const std::set<u32>& flipped = w.starter_flipped[offer.starter->key + "/objects"];
                        const auto has = [&](const ui::GlowingObject& g) {
                            return object_picked(ws().glow_scan, g, flipped) &&
                                   std::ranges::any_of(g.tints, [&](const std::string& t) { return static_cast<u64>(rad_hash(t)) == p.choices[i].value.bits; });
                        };
                        if (const auto n = std::ranges::count_if(glowing_objects(s), has); n > 0) label += "  (on " + std::to_string(n) + " objects)";
                    }
                    if (kit::Selectable(kit::label(label.c_str()), i == pick)) pick = i;
                }
                ImGui::EndCombo();
            }
        }
        ImGui::PopID();
    }
}

// A selftest's press of a starter, taken whether or not a starter list is open.
void take_starter_presses(Shell& s) {
    Workspace& w = ws();
    if (w.presses.empty()) return;
    const script::StarterLibrary* library = starter_library(nullptr);
    if (library == nullptr) return;
    const std::string gametype = graph_panel_gametype(s);
    for (const script::StarterOffer& offer : ui::evidence::gated_offers(false, script::starters_for(*library, gametype))) {
        if (offer.available && w.presses.erase("Starter/" + offer.starter->key) > 0) add_starter(s, *offer.starter, gametype);
    }
}

void refresh_chrome(Shell& s) {
    Workspace&                 w = ws();
    Workspace::Chrome&         c = w.chrome;
    const auto                 graph = current_graph();
    const u64                  generation = s.session().generation();
    const u64                  revision = s.controller.content_revision();
    if (c.generation == generation && c.revision == revision && c.store == w.store.get() && c.graph == graph && c.name == w.current) return;
    c.generation = generation;
    c.revision = revision;
    c.store = w.store.get();
    c.graph = graph;
    c.name = w.current;
    const model::Document& doc = s.controller.document();
    const std::optional<ActorId> host = s.session().level_script_host();
    c.no_table = script::attach_unavailable(doc);
    c.attached.clear();
    std::vector<Vec3> attached_at;
    for (const script::Attached& a : script::attached_scripts(doc, *w.store, script_map(s))) {
        if (!a.graph || *a.graph != w.current) continue;
        const model::Actor* actor = model::find_actor(doc, a.actor);
        c.attached.push_back(actor ? ui::script_object_label(outline_label(s, *actor), host == a.actor) : std::string("(missing object)"));
        attached_at.push_back(actor ? actor->transform.pos : Vec3{});
    }
    if (!mutant(graph_probe::Mutant::AttachedUnranked)) ui::rank_same_named(c.attached, attached_at);
    if (host) {
        const model::Actor* actor = model::find_actor(doc, *host);
        const std::string   name = actor ? ui::script_object_label(outline_label(s, *actor), true) : std::string("(missing object)");
        c.runs_on = "Runs on: " + name;
        w.attach_sentence = attach_sentence(graph_panel_gametype(s), actor ? static_cast<u64>(actor->nodeid) : 0, name);
    } else {
        c.runs_on.clear();
        w.attach_sentence.clear();
    }
    if (c.attached.empty()) {
        std::snprintf(c.attached_chip, sizeof c.attached_chip, "Not attached");
    } else if (c.attached.size() == 1) {
        std::snprintf(c.attached_chip, sizeof c.attached_chip, "Attached to %s", c.attached[0].c_str());
    } else {
        std::snprintf(c.attached_chip, sizeof c.attached_chip, "Attached to %s +%zu", c.attached[0].c_str(), c.attached.size() - 1);
    }
}

enum class GraphAction : u8 { AttachSelected, Detach, AttachLevel, DetachLevel, Check, Comment, AutoLayout };
constexpr const char* kActionKeys[] = {"Attach to selected", "Detach", "Attach to level", "Detach from level", "Check", "Comment", "Auto-arrange"};

// Why `a` cannot run now, or nullptr. Reads the chrome cache, so refresh_chrome runs first.
const char* action_unavailable(const Workspace& w, GraphAction a) {
    if (!w.chrome.graph) return "Pick or create a graph first.";
    if ((a == GraphAction::AttachSelected || a == GraphAction::AttachLevel) && !w.chrome.no_table.empty()) return w.chrome.no_table.c_str();
    return nullptr;
}

// Auto-arrange: the selected nodes when two or more are, else the whole graph in one framed lane per entry. A size
// the canvas measured wins over the layout's estimate.
AuthoredGraph arranged_as_drawn(const AuthoredGraph& g, std::span<const u32> selection) {
    Workspace& w = ws();
    std::unordered_map<u32, script::NodeExtent> measured;
    if (w.editor != nullptr) {
        ed::EditorContext* was = ed::GetCurrentEditor();
        ed::SetCurrentEditor(w.editor);
        for (const script::GraphNode& n : g.nodes) {
            const ImVec2 size = ed::GetNodeSize(ed::NodeId(n.id));
            if (size.x > 0.0f && size.y > 0.0f) measured.emplace(n.id, script::NodeExtent{size.x, size.y});
        }
        ed::SetCurrentEditor(was);
    }
    return ui::pin_arrange(g, catalog(), &measured, selection);
}

AuthoredGraph arranged(const AuthoredGraph& g) {
    Workspace& w = ws();
    return arranged_as_drawn(g, w.canvas.graph.get() == &g ? std::span<const u32>(w.canvas.selection) : std::span<const u32>{});
}

const bool kAgentArrangesAsDrawn = (ui::set_canvas_arrange(arranged_as_drawn), true);

// Align's node boxes, in node order: what the canvas measured when it shows `g`, else node_extent's estimate.
std::vector<script::NodeExtent> extents_as_drawn(const AuthoredGraph& g) {
    std::vector<script::NodeExtent> out = script::node_extents(g, catalog());
    Workspace& w = ws();
    if (w.editor == nullptr || w.canvas.graph.get() != &g) return out;
    ed::EditorContext* was = ed::GetCurrentEditor();
    ed::SetCurrentEditor(w.editor);
    for (std::size_t i = 0; i < g.nodes.size(); ++i) {
        const ImVec2 size = ed::GetNodeSize(ed::NodeId(g.nodes[i].id));
        if (size.x > 0.0f && size.y > 0.0f) out[i] = script::NodeExtent{size.x, size.y};
    }
    ed::SetCurrentEditor(was);
    return out;
}

const bool kAgentAlignsAsDrawn = (g_canvas_extents = extents_as_drawn, true);

// The node menu's Align submenu: the selected nodes line up as one undo step (graph.auto_layout {mode} for the assistant).
void draw_align_items(Shell& s) {
    Workspace& w = ws();
    const bool       enough = w.canvas.selection.size() >= 2;
    if (!kit::BeginMenu(kit::label("Align"), kit::EnabledIf{enough, "why.graph.select_two_nodes"})) {
        return;
    }
    std::optional<AlignMode> picked;
    if (kit::MenuItem("Align left")) picked = AlignMode::Left;
    if (kit::MenuItem("Align right")) picked = AlignMode::Right;
    if (kit::MenuItem("Align top")) picked = AlignMode::Top;
    if (kit::MenuItem("Align bottom")) picked = AlignMode::Bottom;
    if (kit::MenuItem("Straighten")) picked = AlignMode::Straighten;
    if (ImGui::IsItemHovered()) kit::SetTooltip("Each node moves up or down to sit level with the selected node that runs or feeds it.");
    ImGui::EndMenu();
    bool moved = false;
    if (picked && agent::submit_align(s.controller, w.store, w.current, w.canvas.selection, *picked, moved).ok() && moved) {
        w.flash.clear();
        w.checked = false;
    }
}

// imgui-node-editor has no public call that moves the view without zooming; ZoomMode::None centres it and keeps the zoom.
void centre_view_on(ed::EditorContext* editor, ImVec2 at) {
    reinterpret_cast<ed::Detail::EditorContext*>(editor)->NavigateTo(ImRect(at, ImVec2(at.x + 1.0f, at.y + 1.0f)), false, 0.0f);
}

// The node a script opens on: the topmost that starts a run, else the topmost.
const script::GraphNode* first_node(const AuthoredGraph& g) {
    const auto before = [](const script::GraphNode& n) {
        const NodeTypeInfo* type = catalog()->find(n.type);
        return std::tuple(type == nullptr || !starts_a_run(type->role), n.y, n.x);
    };
    const auto first = std::ranges::min_element(g.nodes, {}, before);
    return first == g.nodes.end() ? nullptr : &*first;
}

std::string minimap_title(const script::GraphNode& n) {
    if (n.raw) return n.raw->node.type_class;
    const NodeTypeInfo* e = catalog()->find(n.type);
    if (e == nullptr) return n.type;
    if (!n.variable.empty()) return (e->role == script::NodeRole::GetVariable ? "Get " : "Set ") + n.variable;
    return std::string(node_label(*e));
}

// The minimap, in the canvas's bottom-right corner while part of the graph lies outside the view: every node's box from
// the cached rects (no text; Find's matches in the warning colour) and the view's outline. A click or a drag there
// centres the view on that spot; hovering names the node under the mouse.
void draw_minimap(Workspace& w, Workspace::Canvas& c, const AuthoredGraph& g, ImVec2 view_at, ImVec2 view_size, ImVec2 view_lo, ImVec2 view_hi) {
    const std::size_t count = g.nodes.size();
    if (w.editor == nullptr || c.rects.size() < count || c.hidden.size() < count) return;
    c.map_rects.resize(count);
    MapRect content{1.0f, 1.0f, 0.0f, 0.0f};
    for (std::size_t i = 0; i < count; ++i) {
        const ImRect& r = c.rects[i];
        c.map_rects[i] = c.hidden[i] ? MapRect{} : MapRect{r.Min.x, r.Min.y, r.Max.x, r.Max.y};
        if (!c.map_rects[i].empty()) include(content, c.map_rects[i]);
    }
    const MapRect view{view_lo.x, view_lo.y, view_hi.x, view_hi.y};
    const ImVec2  size{px(200), px(140)};
    if (content.x0 > content.x1 || view_size.x < size.x * 2.5f || view_size.y < size.y * 2.5f) return;
    if (content.x0 >= view.x0 && content.y0 >= view.y0 && content.x1 <= view.x1 && content.y1 <= view.y1) return;
    const float   margin = px(10);
    const ImVec2  at{view_at.x + view_size.x - size.x - margin, view_at.y + view_size.y - size.y - margin};
    const Minimap map = fit_minimap(content, view, size.x, size.y);
    const ImVec2  cursor = ImGui::GetCursorScreenPos();
    ImGui::SetCursorScreenPos(at);
    ImGui::BeginChild("##minimap_box", size, ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBackground);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const auto  fill = [&](const MapRect& r, ImU32 colour) {
        const MapRect m = to_minimap(map, r);
        dl->AddRectFilled({at.x + m.x0, at.y + m.y0}, {at.x + std::max(m.x1, m.x0 + 1.0f), at.y + std::max(m.y1, m.y0 + 1.0f)}, colour);
    };
    dl->AddRectFilled(at, {at.x + size.x, at.y + size.y}, ImGui::GetColorU32(ImGuiCol_PopupBg, 0.92f), px(4));
    for (const script::GraphComment& cm : g.comments) fill({cm.x, cm.y, cm.x + cm.w, cm.y + cm.h}, ImGui::GetColorU32(ImGuiCol_Text, 0.10f));
    const bool  marking = w.find.open && w.find.graph == &g && w.find.hit.size() >= count;
    const ImU32 node_colour = ImGui::GetColorU32(ImGuiCol_Text, 0.45f);
    const ImU32 hit_colour = ImGui::GetColorU32(to_vec4(tok::warn));
    for (std::size_t i = 0; i < count; ++i) {
        if (!c.map_rects[i].empty()) fill(c.map_rects[i], marking && w.find.hit[i] ? hit_colour : node_colour);
    }
    const MapRect shown = to_minimap(map, view);
    dl->AddRect({at.x + shown.x0, at.y + shown.y0}, {at.x + shown.x1, at.y + shown.y1}, ImGui::GetColorU32(ImGuiCol_Text, 0.9f));
    ImGui::SetCursorScreenPos(at);
    ImGui::InvisibleButton("##minimap", size);
    const ImVec2   mouse = ImGui::GetMousePos();
    const MapPoint in_box{mouse.x - at.x, mouse.y - at.y};
    if (ImGui::IsItemActive()) {
        const MapPoint p = to_canvas(map, in_box);
        centre_view_on(w.editor, {p.x, p.y});
    } else if (ImGui::IsItemHovered()) {
        if (const int i = minimap_node_at(map, c.map_rects, in_box); i >= 0) kit::SetTooltip(kit::format("%s", minimap_title(g.nodes[static_cast<std::size_t>(i)]).c_str()));
    }
    ImGui::EndChild();
    ImGui::SetCursorScreenPos(cursor);
}

void run_action(Shell& s, GraphAction a) {
    Workspace&   w = ws();
    const auto   graph = current_graph();
    if (!graph) return;
    using Direction = script::ScriptAttachCommand::Direction;
    if (mutant(graph_probe::Mutant::AttachNoop) && a <= GraphAction::DetachLevel) return;
    switch (a) {
    case GraphAction::AttachSelected: apply_attach(s, Direction::Attach, selected_actor(s)); break;
    case GraphAction::Detach: apply_attach(s, Direction::Detach, selected_actor(s)); break;
    case GraphAction::AttachLevel:
        if (const std::optional<ActorId> host = s.session().level_script_host(); apply_attach(s, Direction::Attach, host)) {
            s.session().pin_level_script_host(*host);
        }
        break;
    case GraphAction::DetachLevel:
        if (const std::optional<ActorId> host = graph_host(s)) {
            apply_attach(s, Direction::Detach, host);
        } else {
            w.flash = "'" + w.current + "' is not attached to any object.";
        }
        break;
    case GraphAction::Check: run_check(s.controller.document()); break;
    case GraphAction::Comment: {
        const ui::CommentBox box;
        commit(s, script::add_comment(*graph, ui::kNewCommentText, box.x, box.y, box.w, box.h), "Add comment");
        break;
    }
    case GraphAction::AutoLayout: commit(s, {arranged(*graph), {}}, "Auto-arrange"); break;
    }
}

// A selftest's press of an action, taken whether or not its menu is open; a press of an unavailable action is dropped.
void take_action_presses(Shell& s) {
    Workspace& w = ws();
    if (w.presses.empty()) return;
    refresh_chrome(s);
    for (std::size_t i = 0; i < std::size(kActionKeys); ++i) {
        const auto a = static_cast<GraphAction>(i);
        if (w.presses.erase(kActionKeys[i]) > 0 && action_unavailable(w, a) == nullptr) run_action(s, a);
    }
}

fs::path pick_graph_file(bool save) {
    wchar_t       buffer[MAX_PATH]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner   = GetActiveWindow();
    ofn.lpstrFilter = L"Echo graph (*.ecgraph)\0*.ecgraph\0All files\0*.*\0";
    ofn.lpstrFile   = buffer;
    ofn.nMaxFile    = MAX_PATH;
    ofn.lpstrDefExt = L"ecgraph";
    ofn.Flags       = OFN_NOCHANGEDIR | (save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
    const BOOL chosen = save ? GetSaveFileNameW(&ofn) : GetOpenFileNameW(&ofn);
    return chosen ? fs::path(buffer) : fs::path{};
}

std::string first_message(const Status& status, std::string_view fallback) {
    return status.diagnostics().empty() ? std::string(fallback) : status.diagnostics().front().message;
}

// The refusal under its disabled item, readable without hovering.
void explain_refusal(const std::string& why) {
    if (why.empty()) return;
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 320.0f);
    kit::TextDisabled(kit::format("%s", why.c_str()));
    ImGui::PopTextWrapPos();
}

// What Save as my pattern saves: the selected nodes, else the whole graph.
AuthoredGraph pattern_nodes(const std::shared_ptr<const AuthoredGraph>& graph) {
    const Workspace& w = ws();
    if (!graph) return {};
    const bool picked = w.canvas.graph.get() == graph.get() && !w.canvas.selection.empty();
    return picked ? script::copy_nodes(*graph, w.canvas.selection) : *graph;
}

void save_pattern_as(Shell& s, const AuthoredGraph& nodes, const std::string& title) {
    const Status saved = agent::save_pattern(s.controller, ws().current, nodes, user_settings_file("patterns"), title);
    if (saved.ok()) reload_my_patterns();
    ws().flash = saved.ok() ? "Saved \"" + title + "\" to My patterns." : first_message(saved, "The pattern was not saved.");
}

// The export under way. The first one on a PC reads all of the game's files, to compare the script with them.
struct Exporting {
    std::future<Status>                   running;
    std::shared_ptr<dist::HashProgress>   reading;
    std::shared_ptr<std::atomic<bool>>    cancelled;
    std::chrono::steady_clock::time_point since;
    std::string                           done;   // what to say when it is written
};
Exporting g_exporting;

std::string why_no_export(Shell& s, const AuthoredGraph& graph) {
    if (g_exporting.running.valid()) return "Another script is being exported. Wait for it, or cancel it.";
    return agent::export_refusal(s.controller, ws().current, graph);
}

void export_graph_file(Shell& s, const AuthoredGraph& graph) {
    Workspace&     w = ws();
    const fs::path file = pick_graph_file(true);
    if (file.empty()) return;
    w.flash.clear();
    auto cancelled = std::make_shared<std::atomic<bool>>(false);
    auto reading = std::make_shared<dist::HashProgress>();
    reading->stopped = [cancelled] { return *cancelled || ui::app_closing; };
    g_exporting = {ui::app_async([job = agent::graph_export(s.controller, w.current, graph, file), reading] { return agent::run_graph_export(job, reading); }),
                   reading, cancelled, std::chrono::steady_clock::now(), "Exported " + w.current + " to " + echo::path_utf8(file.filename()) + "."};
}

std::string pick_again(const std::vector<std::string>& unresolved) {
    std::string names;
    for (const std::string& name : unresolved) names += (names.empty() ? "" : ", ") + name;
    return "This map has no single object named " + names + "; pick those inputs again.";
}

void import_graph_file(Shell& s, const AuthoredGraph& graph) {
    Workspace&     w = ws();
    const fs::path file = pick_graph_file(false);
    if (file.empty()) return;
    float x = 0.0f;
    for (const script::GraphNode& n : graph.nodes) x = std::max(x, n.x + 240.0f);
    Result<agent::ImportedGraph> imported = agent::import_graph(s.controller, *catalog(), graph, file, x, 0.0f);
    if (!imported.has_value()) {
        w.flash = imported.diagnostics().empty() ? std::string("The graph file was not imported.") : imported.diagnostics().front().message;
        return;
    }
    if (!commit(s, std::move(imported.value().edit), "Import graph")) return;
    w.select_after = imported.value().nodes;
    if (!imported.value().unresolved.empty()) w.flash = "Imported. " + pick_again(imported.value().unresolved);
}

// Graph file: Save as my pattern..., Export graph... and Import graph.... Runs only while the menu is open.
void draw_graph_file_items(Shell& s) {
    Workspace&                                 w     = ws();
    const std::shared_ptr<const AuthoredGraph> graph = current_graph();
    const ui::EditorController&                c     = s.controller;
    const std::string                          none  = "Open a graph first.";
    const AuthoredGraph                        selection = pattern_nodes(graph);
    ImGui::SetNextItemWidth(px(220));
    kit::InputTextWithHint(kit::label("##pattern_title"), "Pattern name", w.pattern_title, sizeof w.pattern_title);
    std::string why = graph ? agent::save_pattern_refusal(c, w.current, selection) : none;
    if (kit::MenuItem("Save as my pattern...", nullptr, false, kit::enabled_unless(ui::shown_text(why)))) {
        save_pattern_as(s, selection, w.pattern_title[0] != 0 ? std::string(w.pattern_title) : w.current);
    }
    explain_refusal(why);
    why = graph ? why_no_export(s, *graph) : none;
    if (kit::MenuItem("Export graph...", nullptr, false, kit::enabled_unless(ui::shown_text(why)))) export_graph_file(s, *graph);
    explain_refusal(why);
    why = !graph ? none : catalog() == nullptr ? w.catalog_error : std::string();
    if (kit::MenuItem("Import graph...", nullptr, false, kit::enabled_unless(ui::shown_text(why)))) import_graph_file(s, *graph);
    explain_refusal(why);
}

// Attach ▾: the classic panel's popup and the Script toolbar's menu.
void draw_attach_items(Shell& s) {
    const Workspace& w = ws();
    const char*      why = action_unavailable(w, GraphAction::AttachSelected);
    if (kit::MenuItem("Attach to selected", nullptr, false, kit::enabled_unless(ui::shown_text(why)))) run_action(s, GraphAction::AttachSelected);
    why = action_unavailable(w, GraphAction::Detach);
    if (kit::MenuItem("Detach", nullptr, false, kit::enabled_unless(ui::shown_text(why)))) run_action(s, GraphAction::Detach);
    why = action_unavailable(w, GraphAction::AttachLevel);
    if (kit::MenuItem("Attach to level", nullptr, false, kit::enabled_unless(ui::shown_text(why)))) run_action(s, GraphAction::AttachLevel);
    why = action_unavailable(w, GraphAction::DetachLevel);
    if (kit::MenuItem("Detach from level", nullptr, false, kit::enabled_unless(ui::shown_text(why)))) run_action(s, GraphAction::DetachLevel);
}

// The graph picker and New: the classic panel's toolbar row and the Script toolbar's Graph menu.
void draw_graph_choice(Shell& s) {
    Workspace& w = ws();
    ImGui::SetNextItemWidth(px(180));
    if (kit::BeginCombo(kit::label("##graph"), kit::opt_text(w.current.empty() ? "(no graph)" : w.current.c_str()))) {
        for (const std::string& name : w.store->names()) {
            if (kit::Selectable(kit::label(name.c_str()), name == w.current)) {
                w.current = name;
                w.placed.clear();
                w.checked = false;
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(px(140));
    kit::InputTextWithHint(kit::label("##newgraph"), "new graph name", w.new_graph, sizeof w.new_graph);
    ImGui::SameLine();
    if (kit::Button(ICON_LC_PLUS " New", kit::Kind::Secondary, kit::Size::Sm)) {
        const std::string name = w.new_graph;
        if (name.empty() || w.store->get(name)) {
            w.flash = name.empty() ? "Type a name for the graph." : "A graph named '" + name + "' already exists.";
        } else if (!keys::map_scoped("check", name).has_value()) {
            w.flash = "'" + name + "' cannot name a script; use letters, digits and _.";
        } else {
            w.current = name;
            AuthoredGraph start;
            start.nodes.push_back({1, std::string(script::kOnStartType), 0, 0, {}});
            commit(s, {start, {}}, "New graph " + name);
            w.new_graph[0] = 0;
        }
    }
}

// The classic panel's own toolbar row. In the new frame's Script mode the Script toolbar holds these instead.
void draw_toolbar(Shell& s) {
    Workspace& w = ws();
    draw_graph_choice(s);
    ImGui::SameLine();
    if (pressed(kit::Button(ICON_LC_PLUS " From starter", kit::Kind::Secondary, kit::Size::Sm), "From starter")) ImGui::OpenPopup("Starters");
    if (ImGui::BeginPopup("Starters")) {
        draw_starter_items(s);
        ImGui::EndPopup();
    }
    ImGui::SameLine();
    if (kit::Button(ICON_LC_LINK " Attach " ICON_LC_CHEVRON_DOWN, kit::Kind::Secondary, kit::Size::Sm, nullptr,
                    ui::shown_text(action_unavailable(w, GraphAction::Detach)))) {
        ImGui::OpenPopup("##attach");
    }
    if (ImGui::BeginPopup("##attach")) {
        draw_attach_items(s);
        ImGui::EndPopup();
    }
    ImGui::SameLine();
    if (kit::Button(ICON_LC_CIRCLE_CHECK " Check", kit::Kind::Secondary, kit::Size::Sm, nullptr, ui::shown_text(action_unavailable(w, GraphAction::Check))))
        run_action(s, GraphAction::Check);
    ImGui::SameLine();
    if (kit::Button(ICON_LC_MESSAGE_SQUARE " Comment", kit::Kind::Secondary, kit::Size::Sm, nullptr, ui::shown_text(action_unavailable(w, GraphAction::Comment))))
        run_action(s, GraphAction::Comment);
    ImGui::SameLine();
    if (kit::Button(ui::shown_text(w.canvas.selection.size() >= 2 ? ICON_LC_LAYOUT_GRID " Arrange selection" : ICON_LC_LAYOUT_GRID " Auto-arrange"), kit::Kind::Secondary, kit::Size::Sm, nullptr, ui::shown_text(action_unavailable(w, GraphAction::AutoLayout))))
        run_action(s, GraphAction::AutoLayout);
    if (!w.current.empty()) {
        ImGui::SameLine();
        bool hide = graph_view_hide_unwired(w.current);
        if (kit::Checkbox(kit::label("Hide unwired pins"), &hide)) set_graph_view_hide_unwired(w.current, hide);
    }
    if (w.chrome.graph) {
        ImGui::SameLine();
        kit::Chip(ui::shown_text(w.chrome.attached_chip), w.chrome.attached.empty() ? kit::Tone::Warn : kit::Tone::Ok);
    }
}

void draw_status_lines() {
    script_page_exporting();
    const Workspace& w = ws();
    if (!w.flash.empty()) kit::TextColored(to_vec4(tok::error), kit::format("%s", w.flash.c_str()));
    draw_build_status();
}

// The Script mode toolbar (new frame). The kit calls it twice when tools overflow into More.
void draw_script_tools(Shell& s) {
    Workspace& w = ws();
    sync_level(s);
    if (catalog() == nullptr || w.store == nullptr) return;
    const bool counting = g_counting;
    if (counting) alloc_count_begin();
    refresh_chrome(s);
    if (kit::BeginToolMenu("Graph", ICON_LC_WORKFLOW, ui::shown_text(w.current.empty() ? "none" : w.current.c_str()))) {
        draw_graph_choice(s);
        kit::EndToolMenu();
    }
    if (kit::BeginToolMenu("From starter", ICON_LC_PLUS)) {
        draw_starter_items(s);
        kit::EndToolMenu();
    }
    if (kit::BeginToolMenu("Attach", ICON_LC_LINK, ui::shown_text(w.chrome.graph ? w.chrome.attached_chip : nullptr))) {
        draw_attach_items(s);
        kit::EndToolMenu();
    }
    if (kit::BeginToolMenu("Graph file", ICON_LC_FILE_DOWN)) {
        draw_graph_file_items(s);
        kit::EndToolMenu();
    }
    kit::ToolDivider();
    if (ModeToolButton("Check", ICON_LC_CIRCLE_CHECK, nullptr, kit::Tool::Plain, action_unavailable(w, GraphAction::Check)))
        run_action(s, GraphAction::Check);
    if (ModeToolButton("Comment", ICON_LC_MESSAGE_SQUARE, nullptr, kit::Tool::Plain, action_unavailable(w, GraphAction::Comment)))
        run_action(s, GraphAction::Comment);
    if (ModeToolButton(w.canvas.selection.size() >= 2 ? "Arrange selection" : "Auto-arrange", ICON_LC_LAYOUT_GRID, nullptr, kit::Tool::Plain, action_unavailable(w, GraphAction::AutoLayout)))
        run_action(s, GraphAction::AutoLayout);
    const bool hide = graph_view_hide_unwired(w.current);
    if (ModeToolButton("Hide unwired pins", ICON_LC_EYE_OFF, nullptr, hide ? kit::Tool::On : kit::Tool::Plain, w.current.empty() ? "Open a graph first." : nullptr))
        set_graph_view_hide_unwired(w.current, !hide);
    if (mutant(graph_probe::Mutant::ChromeAllocates)) {
        const std::string wasted(64, 'x');
        ImGui::GetStateStorage()->SetInt(ImGui::GetID(wasted.c_str()), 1);
    }
    if (counting) {
        g_counters.chrome_allocations += alloc_count_end();
        ++g_counters.toolbars;
    }
}

void draw_issues(Shell& s, const std::vector<script::GraphRefusal>& found, int id_base, const ImVec4* colour) {
    Workspace& w = ws();
    std::optional<ui::PreflightFinding> fix;
    const auto graph = current_graph();
    for (std::size_t i = 0; i < found.size(); ++i) {
        const script::GraphRefusal& r = found[i];
        ImGui::PushID(id_base + static_cast<int>(i));
        if (colour) ImGui::PushStyleColor(ImGuiCol_Text, *colour);
        kit::TextWrapped(kit::format("%s", (graph ? plain_problem(*graph, r.message) : r.message).c_str()));
        if (colour) ImGui::PopStyleColor();
        if (r.node != 0 && ImGui::IsItemHovered()) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            kit::SetTooltip("Click to show this step");
        }
        if (r.node != 0 && ImGui::IsItemClicked()) w.queued_focus = r.node;   // the canvas selects and frames it, drawn or culled
        // The same one-click fix the Issues list offers for this check (fix_registry.hpp), run the same way.
        if (const ui::KnownFix* known = ui::known_fix(r.code)) {
            const std::string label = !known->label.empty() ? known->label : ui_text_or("fix." + std::string(ui::preflight_fix_id(known->fix)), "Fix");
            if (kit::Button(ui::shown_text(label.c_str()), kit::Kind::Primary, kit::Size::Sm, "issues.fix")) {
                fix.emplace();
                fix->code = r.code;
                fix->message = r.message;
                fix->graph = w.current;
                fix->node = r.node;
                fix->fix = known->fix;
                fix->fix_label = known->label;
            }
        }
        ImGui::PopID();
    }
    if (!fix) return;   // run after the loop: the fix replaces the graph the list was made from
    const Status done = apply_preflight_fix(s, *fix);
    run_check(s.controller.document());
    w.flash = done.diagnostics().empty() ? std::string() : done.diagnostics().back().message;
}

// The Variables, Attached to and Issues cards: the Graph details panel, or the in-graph sidebar while it is closed.
std::string ref_label(const ui::ScriptRef& r) {
    std::string text;
    switch (r.kind) {
    case ui::ScriptRefKind::Sender: text = "Sends: "; break;
    case ui::ScriptRefKind::Listener: text = "Hears: "; break;
    default: break;
    }
    if (!r.graph.empty()) text += r.graph + " / ";
    text += r.title + " - " + r.host_label;
    if (r.kind == ui::ScriptRefKind::Match && r.detail != r.title) text += " (" + r.detail + ")";
    return text;
}

void show_refs(std::string heading, std::vector<ui::ScriptRef> rows) {
    g_refs.heading = std::move(heading);
    g_refs.rows = std::move(rows);
    g_refs.labels.clear();
    for (const ui::ScriptRef& r : g_refs.rows) g_refs.labels.push_back(ref_label(r));
}

const ui::ScriptRefIndex* refs_index(Shell& s) {
    if (!ws().store) return nullptr;
    return &ui::script_refs_cache().get(*ws().store, s.controller.document(), s.controller.content_revision(), script_map(s));
}

void run_script_search(Shell& s, std::string_view text) {
    if (text.empty()) {
        show_refs({}, {});
        return;
    }
    const ui::ScriptRefIndex* index = refs_index(s);
    if (index == nullptr) return;
    show_refs("Matches for \"" + std::string(text) + "\" in every graph, hidden objects included", index->search(text));
}

// The node menu's Find references: an event node's senders and listeners, a variable's uses, else nodes like it.
void find_references(Shell& s, const AuthoredGraph& g, u32 node) {
    const script::GraphNode*  n = g.node(node);
    const ui::ScriptRefIndex* index = refs_index(s);
    if (n == nullptr || index == nullptr) return;
    if (const std::optional<u64> event = index->event_of(ws().current, node)) {
        show_refs("References to event " + std::string(index->event_name(*event)), index->refs_for_event(*event));
    } else if (!n->variable.empty()) {
        show_refs("Uses of " + n->variable + " in " + ws().current, index->refs_for_variable(ws().current, n->variable));
    } else {
        const NodeTypeInfo* e = n->raw ? nullptr : catalog()->find(n->type);
        const std::string title = n->raw ? n->raw->node.type_class : e != nullptr ? e->friendly : n->type;
        show_refs("Nodes like " + title, index->search(title));
    }
    ws().flash = g_refs.heading + ": " + std::to_string(g_refs.rows.size()) + " found, listed under Search scripts.";
}

void draw_script_search(Shell& s) {
    RefsView& r = g_refs;
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (kit::InputTextWithHint(kit::label("##script_search"), "Find inside the scripts", r.query.data(), r.query.size())) {
        r.typed_at = ImGui::GetTime();
    }
    if (r.typed_at >= 0.0 && ImGui::GetTime() - r.typed_at >= kSearchDebounce) {
        r.typed_at = -1.0;
        run_script_search(s, std::string_view(r.query.data()));
    }
    if (r.heading.empty()) return;
    ImGui::PushTextWrapPos(0);
    kit::TextDisabled(kit::format("%s", r.heading.c_str()));
    ImGui::PopTextWrapPos();
    if (r.rows.empty()) {
        kit::TextDisabled("Nothing found.");
        return;
    }
    ImGui::BeginChild("##refs", {0, px(180)}, ImGuiChildFlags_Borders);
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(r.rows.size()));
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const ui::ScriptRef& ref = r.rows[static_cast<std::size_t>(i)];
            ImGui::PushID(i);
            if (ref.stock) {
                kit::TextDisabled(kit::format("%s", r.labels[static_cast<std::size_t>(i)].c_str()));
            } else if (kit::Selectable(kit::label(r.labels[static_cast<std::size_t>(i)].c_str()))) {
                graph_panel_focus(ref.graph, ref.node);
            }
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
}

void draw_details_body(Shell& s) {
    Workspace& w = ws();
    if (kit::BeginCard("graph.variables", "Variables", {.default_open = true})) {
        if (w.chrome.graph) graph_hooks::draw_variables(panel_access(s, *w.chrome.graph));
    }
    kit::EndCard();
    if (w.chrome.graph) graph_hooks::draw_functions(panel_access(s, *w.chrome.graph));
    if (kit::BeginCard("graph.attached", "Attached to", {.summary = ui::shown_text(w.chrome.attached_chip), .default_open = true})) {
        for (const std::string& label : w.chrome.attached) kit::BulletText(kit::format("%s", label.c_str()));
        if (w.chrome.attached.empty()) kit::TextDisabled("Nothing yet. A graph runs only on an object it is attached to.");
        if (!w.chrome.runs_on.empty()) {
            kit::TextDisabled(kit::format("%s", w.chrome.runs_on.c_str()));
            ImGui::PushTextWrapPos(0);
            kit::TextDisabled(kit::format("%s", w.attach_sentence.c_str()));
            ImGui::PopTextWrapPos();
        } else {
            kit::TextDisabled("Level host: none (the level is empty)");
        }
    }
    kit::EndCard();
    char found[32];
    std::snprintf(found, sizeof found, "%zu found", w.issues.size() + w.warnings.size());
    const kit::Tone tone = !w.issues.empty() ? kit::Tone::Error : !w.warnings.empty() ? kit::Tone::Warn : kit::Tone::Ok;
    if (kit::BeginCard("graph.issues", "Issues", {.summary = ui::shown_text(w.checked ? found : nullptr), .summary_tone = tone, .default_open = true})) {
        if (!w.checked) {
            kit::TextDisabled("Press Check.");
        } else if (w.issues.empty()) {
            kit::TextColored(to_vec4(tok::ok), "No problems found.");
        }
        const ImVec4 warning_colour = to_vec4(tok::warn);
        draw_issues(s, w.issues, 0, nullptr);
        draw_issues(s, w.warnings, 1 << 20, &warning_colour);
    }
    kit::EndCard();
    if (w.chrome.graph) graph_hooks::draw_details_section(panel_access(s, *w.chrome.graph));
    if (kit::BeginCard("graph.search", "Search scripts", {.default_open = true})) draw_script_search(s);
    kit::EndCard();
}

void draw_graph_details(Shell& s) {
    Workspace& w = ws();
    sync_level(s);
    w.details_frame = ImGui::GetFrameCount();
    if (catalog() == nullptr) {
        kit::TextColored(to_vec4(tok::error), kit::format("%s", w.catalog_error.c_str()));
        return;
    }
    const bool counting = g_counting;
    if (counting) alloc_count_begin();
    refresh_chrome(s);
    if (w.chrome.graph) {
        draw_details_body(s);
    } else {
        kit::EmptyState(ICON_LC_WORKFLOW, "No graph open", "Open one from Library > Scripts.");
    }
    if (counting) {
        g_counters.chrome_allocations += alloc_count_end();
        ++g_counters.details_bodies;
    }
}

// An object a step names that isn't in the map: one of another level, or a deleted one.
std::string elsewhere_label(const Literal& value) {
    const ui::SymbolChoiceIndex& index = ui::symbol_choices();
    const ui::SymbolChoice*      known = index.find(ui::SymbolKind::Other, value.bits);
    const bool                   named = !value.text.empty() || (known != nullptr && known->named);
    return named ? "Not in this map: " + index.plain_of(ui::SymbolKind::Other, value.bits, value.text) : "Not in this map";
}

void open_symbol_list(u32 node, std::string_view port, PinType type, ui::SymbolKind kind, u64 current) {
    Workspace& w = ws();
    w.symbol_node = node;
    w.symbol_port = std::string(port);
    w.symbol_type = type;
    w.symbol_kind = kind;
    w.symbol_current = current;
    w.open_symbols = true;
}

std::string edit_key(u32 node, const std::string& port) { return std::to_string(node) + "/" + port; }

// A symbol input: its name (never its hash), where the level uses it on hover, and Pick, which opens the symbol list.
// The list is a popup, so it is drawn outside the node (draw_symbol_popup). `shown` overrides the name.
void symbol_row(u32 node, std::string_view port, PinType type, ui::SymbolKind kind, const Literal* lit, std::string_view shown = {}) {
    const ui::SymbolChoiceIndex& index = ui::symbol_choices();
    const u64 value = lit != nullptr ? lit->bits : 0;
    const std::string label = shown.empty() ? index.plain_of(kind, value, lit != nullptr ? std::string_view(lit->text) : std::string_view()) : std::string(shown);
    kit::TextDisabled(kit::format("%s", label.c_str()));
    if (ImGui::IsItemHovered()) {
        const ui::SymbolChoice* choice = index.find(kind, value);
        const std::string usage = choice != nullptr ? index.where_used(kind, *choice) : std::string();
        if (value == 0 || value == ui::kNoSymbol) kit::SetTooltip(kit::format("No %s set. Pick one.", std::string(ui::symbol_kind_noun(kind)).c_str()));
        else kit::SetTooltip(kit::format("%s", usage.empty() ? "Nothing else in this level uses it." : usage.c_str()));
    }
    ImGui::SameLine();
    if (kit::Button("Pick", kit::Kind::Secondary, kit::Size::Sm)) open_symbol_list(node, port, type, kind, value);
}

// The object picker's host: one for every object pin, so a Pick started on one pin is still that pin's next frame.
ui::inspect::Scope& pin_scope(Shell& s) {
    static std::unique_ptr<ui::inspect::ActorContextHost> host;
    static const void*                                    owner = nullptr;
    if (!host || owner != &s.controller) {
        host = std::make_unique<ui::inspect::ActorContextHost>(s.controller, std::span<const ActorId>{});
        owner = &s.controller;
    }
    return *host;
}

// A vector input typed as x/y/z, or taken from the camera: its three component inputs, set as one edit.
// Where an actor sits in the level. Its transform is already its world pose (renderer scene.hpp: a child's position
// measured a median 0.06 m from its parent's, not offset from it), so the chain ends at the actor's own TRS.
std::optional<std::array<float, 3>> world_position(Shell& s, ActorId id) {
    const model::Actor* a = model::find_actor(s.controller.document(), id);
    if (a == nullptr) return std::nullopt;
    return std::array<float, 3>{a->transform.pos.x, a->transform.pos.y, a->transform.pos.z};
}

// A four-number input (a real4 or a rotation) has a `<base>.w` port beside its x, y and z.
bool has_fourth_number(const AuthoredGraph& g, u32 node, const std::string& base) {
    const std::string fourth = base + ".w";
    const auto ports = script::node_ports(g, *catalog(), node);
    return std::any_of(ports.begin(), ports.end(), [&](const script::CatalogPort& p) { return !p.output && p.name == fourth; });
}

void vector_row(Shell& s, const AuthoredGraph& g, const script::GraphNode& n, const std::string& base) {
    static std::unordered_map<std::string, std::array<float, 4>> typing;
    const std::string    key = edit_key(n.id, base + ".xyzw");
    const bool           four = has_fourth_number(g, n.id, base);
    std::array<float, 4> xyzw{};
    for (int i = 0; i < (four ? 4 : 3); ++i) {
        const auto lit = n.literals.find(base + '.' + "xyzw"[i]);
        if (lit != n.literals.end()) xyzw[static_cast<std::size_t>(i)] = std::bit_cast<float>(static_cast<u32>(lit->second.bits));
    }
    if (const auto it = typing.find(key); it != typing.end()) xyzw = it->second;
    std::optional<std::array<float, 3>> set;
    std::optional<float> set_fourth;   // only typing sets it; the camera and selection buttons leave it as it is
    ImGui::PushID(key.c_str());
    ImGui::SetNextItemWidth(px(four ? 240.0f : 180.0f));
    const bool edited = four ? kit::InputFloat4(kit::label("##xyzw"), xyzw.data()) : kit::InputFloat3(kit::label("##xyz"), xyzw.data());
    if (four && ImGui::IsItemHovered()) kit::SetTooltip("Four raw numbers: x, y, z and w.");
    if (edited || ImGui::IsItemActive()) typing[key] = xyzw;
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        set = std::array<float, 3>{xyzw[0], xyzw[1], xyzw[2]};
        if (four) set_fourth = xyzw[3];
    }
    if (!ImGui::IsItemActive()) typing.erase(key);
    ImGui::SameLine();
    if (kit::Button("Camera position", kit::Kind::Secondary, kit::Size::Sm)) set = std::array<float, 3>{rendered_viewport_camera().eye.x, rendered_viewport_camera().eye.y, rendered_viewport_camera().eye.z};
    if (ImGui::IsItemHovered()) kit::SetTooltip("Where the viewport camera is now.");
    ImGui::SameLine();
    if (kit::Button("Camera direction", kit::Kind::Secondary, kit::Size::Sm)) {
        const auto f = rendered_viewport_camera().forward();
        set = std::array<float, 3>{f.x, f.y, f.z};
    }
    if (ImGui::IsItemHovered()) kit::SetTooltip("The way the viewport camera looks, one metre long.");
    ImGui::SameLine();
    const std::optional<ActorId> picked = selected_actor(s);
    kit::BeginDisabled(!picked, "why.selection.none");
    if (kit::Button("Use selected's position", kit::Kind::Secondary, kit::Size::Sm) && picked) {
        if (const auto at = world_position(s, *picked)) set = *at;
    }
    kit::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        const ui::ObjectRef* ref = picked ? ui::object_refs().by_actor(*picked) : nullptr;
        if (!picked) kit::SetTooltip("Select an object in the level first.");
        else kit::SetTooltip(kit::format("Where %s sits in the level.", ref != nullptr ? ref->label.c_str() : "the selected object"));
    }
    ImGui::PopID();
    if (!set) return;
    Edit edit = ui::pin_set_vector(g, *catalog(), n.id, base, (*set)[0], (*set)[1], (*set)[2]);
    if (edit.graph && set_fourth) {
        edit = script::set_literal(*edit.graph, *catalog(), n.id, base + ".w", Literal{PinType::Real, std::bit_cast<u32>(*set_fourth), {}});
    }
    if (!edit.graph) {
        ws().flash = edit.refusal;
        return;
    }
    commit(s, std::move(edit), "Set " + base);
}

// Draws one literal widget; returns the literal to commit when an edit finishes.
std::optional<Literal> literal_widget(Shell& s, u32 node, std::string_view node_type, const script::CatalogPort& port,
                                      const Literal* current) {
    Workspace& w = ws();
    const std::string key = edit_key(node, port.name);
    Literal value = current ? *current : Literal{port.type, 0, {}};
    if (const auto it = w.editing.find(key); it != w.editing.end()) value = it->second;
    bool changed = false;
    ImGui::PushID(key.c_str());
    ImGui::SetNextItemWidth(px(90));
    switch (port.type) {
        case PinType::Real: {
            float f = std::bit_cast<float>(static_cast<u32>(value.bits));
            changed = kit::DragFloat(kit::label("##v"), &f, 0.05f);
            value.bits = std::bit_cast<u32>(f);
            break;
        }
        case PinType::Int: {
            int i = static_cast<int>(static_cast<u32>(value.bits));
            if (const std::span<const ui::EnumValue> names = ui::enum_names().values(node_type, port.name); !names.empty()) {
                ImGui::SetNextItemWidth(px(200));
                if (const std::optional<i64> chosen = ui::enum_combo(names, i)) {
                    value.bits = static_cast<u32>(static_cast<i32>(*chosen));
                    ImGui::PopID();
                    return value;
                }
                break;
            }
            changed = kit::InputInt(kit::label("##v"), &i, 0);
            value.bits = static_cast<u32>(i);
            break;
        }
        case PinType::Bool: {
            bool b = value.bits != 0;
            if (kit::Checkbox(kit::label("##v"), &b)) {
                value.bits = b ? 1 : 0;
                ImGui::PopID();
                return value;
            }
            break;
        }
        case PinType::Symbol:
        case PinType::SoundSymbol:
            if (ui::symbol_names_object(port.name, port.type)) {
                const model::Document& doc = s.controller.document();
                if (const std::optional<u64> nodeid = ui::pin_symbol_nodeid(doc, value)) {
                    const std::string                  elsewhere = elsewhere_label(value);
                    const ui::inspect::ObjectRefPicker picker{.current = *nodeid, .spot = "graph_pin", .width = px(220), .elsewhere = elsewhere};
                    std::optional<Literal>             picked;
                    if (const std::optional<u64> chosen = ui::inspect::object_ref_picker(pin_scope(s), picker)) picked = ui::pin_object_symbol(doc, *chosen);
                    if (kit::Button("By name", kit::Kind::Tertiary, kit::Size::Sm)) {
                        open_symbol_list(node, port.name, port.type, ui::SymbolKind::Other, value.bits);
                    }
                    if (ImGui::IsItemHovered()) kit::SetTooltip("Only for what isn't in the map's list, such as Player.");
                    ImGui::PopID();
                    return picked;
                }
            }
            symbol_row(node, port.name, port.type, ui::symbol_kind_of(node_type, port.name, port.type), current);
            ImGui::PopID();
            return std::nullopt;
        case PinType::Text:
        case PinType::FixedText: {
            char buf[256]{};
            std::snprintf(buf, sizeof buf, "%s", value.text.c_str());
            ImGui::SetNextItemWidth(px(150));
            changed = kit::InputText(kit::label("##v"), buf, port.type == PinType::FixedText ? 64 : sizeof buf);
            value.text = buf;
            break;
        }
        case PinType::Actor: {
            // an object of another level is named by its id, which the level's own list cannot offer
            if (!value.external) {
                const model::Document&             doc = s.controller.document();
                const ui::inspect::ObjectRefPicker picker{.current = ui::pin_actor_nodeid(doc, value), .spot = "graph_pin", .width = px(220)};
                if (const std::optional<u64> chosen = ui::inspect::object_ref_picker(pin_scope(s), picker)) {
                    if (std::optional<Literal> picked = ui::pin_actor_literal(doc, *chosen)) {
                        ImGui::PopID();
                        return *picked;
                    }
                }
                break;
            }
            const model::Actor* actor = script::referenced_actor(s.controller.document(), value);
            const std::string label = value.game_none ? "None (game default)"
                                      : value.bits == 0 ? "(none)"
                                      : actor           ? outline_label(s, *actor)
                                                        : "(deleted object)";
            kit::TextDisabled(kit::format("%s", label.c_str()));
            ImGui::SameLine();
            if (kit::Button("Use selected", kit::Kind::Secondary, kit::Size::Sm)) {
                if (const auto id = selected_actor(s)) {
                    if (model::find_actor(s.controller.document(), *id) != nullptr) {
                        value.bits = static_cast<u64>(static_cast<u32>(*id));
                        value.game_none = false;
                        ImGui::PopID();
                        return value;
                    }
                }
                w.flash = "Select an object in the Scene first.";
            }
            if (!value.game_none) {
                ImGui::SameLine();
                if (kit::Button("None", kit::Kind::Secondary, kit::Size::Sm)) {
                    value.bits = script::kMissingActor;
                    value.game_none = true;
                    ImGui::PopID();
                    return value;
                }
                if (ImGui::IsItemHovered()) kit::SetTooltip("No object: the game's default, as the stock scripts pass it.");
            }
            break;
        }
        case PinType::Vector:
            kit::TextDisabled("(wire a vector output)");
            break;
        case PinType::Real2: {
            float xy[2];
            std::memcpy(xy, &value.bits, sizeof xy);
            ImGui::SetNextItemWidth(px(150));
            changed = kit::InputFloat2(kit::label("##v"), xy);
            std::memcpy(&value.bits, xy, sizeof xy);
            break;
        }
    }
    if (changed || ImGui::IsItemActive()) w.editing[key] = value;
    const bool done = ImGui::IsItemDeactivatedAfterEdit();
    ImGui::PopID();
    if (done) {
        w.editing.erase(key);
        return value;
    }
    if (!ImGui::IsItemActive()) w.editing.erase(key);
    return std::nullopt;
}

// Send Event Global reaches the rules script on another object; Send Event does not leave the script.
const char* send_scope(std::string_view type) {
    if (type == script::kSendEventType || type == "SendEventNode") {
        return "Send Event: only On Event nodes in this same script receive it. To reach the level's rules "
               "script (to end a round, for example), use Send Event Global.";
    }
    if (type == "SendEventGlobalNode") return "Send Event Global: every script in the level that listens for the event receives it.";
    return nullptr;
}

std::string request_note(u64 event_hash) {
    const RoundEndRequest* r = round_end_request(event_hash);
    if (r == nullptr) return {};
    return r->name + " ends the round on " + r->gametype + " (" + spaced(r->detail) + ").";
}

bool has_exec_input(const NodeTypeInfo* e) {
    return e == nullptr || !(e->is_flow || e->is_expression || e->role == script::NodeRole::Operator ||
                             e->role == script::NodeRole::GetVariable);
}

// A variable dropped on a Get/Set Variable node binds it.
void variable_target(Shell& s, const AuthoredGraph& g, const script::GraphNode& n) {
    if (!ImGui::BeginDragDropTarget()) return;
    if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload("EMK2_VAR", ImGuiDragDropFlags_AcceptBeforeDelivery)) {
        const std::string var(static_cast<const char*>(p->Data));
        Edit edit = script::set_node_variable(g, *catalog(), n.id, var);
        if (!edit.graph) {
            ed::Suspend();
            kit::SetTooltip(kit::format("%s", edit.refusal.c_str()));
            ed::Resume();
        } else if (p->IsDelivery()) {
            commit(s, std::move(edit), "Use " + var);
        }
    }
    ImGui::EndDragDropTarget();
}

// Stock constants carry no type; four bytes that read as an ordinary float are shown as one.
bool reads_as_real(u64 bits) {
    if (bits > 0xFFFFFFFFull) return false;
    const u32 exponent = (static_cast<u32>(bits) >> 23) & 0xFF;
    return exponent >= 0x60 && exponent <= 0x9F;
}

std::optional<u64> raw_value_widget(u32 node, std::size_t index, u64 stock_bits) {
    Workspace& w = ws();
    const std::string key = edit_key(node, "raw" + std::to_string(index));
    u64 bits = stock_bits;
    if (const auto it = w.editing.find(key); it != w.editing.end()) bits = it->second.bits;
    ImGui::SetNextItemWidth(px(110));
    if (reads_as_real(stock_bits)) {
        float f = std::bit_cast<float>(static_cast<u32>(bits));
        if (kit::DragFloat(kit::label("##v"), &f, 0.05f)) bits = std::bit_cast<u32>(f);
    } else {
        kit::InputScalar(kit::label("##v"), ImGuiDataType_U64, &bits);
    }
    if (ImGui::IsItemActive()) w.editing[key] = Literal{PinType::Int, bits, {}};
    const bool done = ImGui::IsItemDeactivatedAfterEdit();
    if (!ImGui::IsItemActive()) w.editing.erase(key);
    return done && bits != stock_bits ? std::optional<u64>(bits) : std::nullopt;
}

void draw_exits(const script::GraphNode&, const Workspace::Canvas&, std::size_t i, const NodeColumns&);

// A stock node the editor has no type for: kept verbatim, its values edit in place, its computed
// inputs show as text. Its type and ports cannot change.
void draw_raw_node(Shell& s, const AuthoredGraph& g, const script::GraphNode& n, const Workspace::Canvas& c, std::size_t i) {
    const script::RawNodeRecord& r = *n.raw;
    ed::PushStyleColor(ed::StyleColor_NodeBorder, ImVec4(0.45f, 0.55f, 0.85f, 1));
    ed::BeginNode(ed::NodeId(n.id));
    ImGui::PushID(static_cast<int>(n.id));
    NodeColumns cols{ImGui::GetCursorScreenPos()};
    draw_pin(pin_id(n.id, kExecIn, 0), false, PinShape::Flow, kFlowColour);
    ImGui::SameLine();
    kit::TextDisabled("stock");
    ImGui::SameLine();
    if (r.node.type_class.empty()) {
        kit::TextColored(to_vec4(tok::info), kit::format("Unknown node %s", kit::IdName(r.node.id.raw).c_str()));
    } else {
        kit::TextColored(to_vec4(tok::info), kit::format("%s", r.node.type_class.c_str()));
    }
    cols.header_right = ImGui::GetItemRectMax().x;
    if (ImGui::IsItemHovered()) {
        std::string why = "Stock node, kept exactly as the game ships it. Its values can be edited; its type and "
                          "ports cannot change.";
        for (const std::string& reason : r.reasons) why += " " + reason;
        ed::Suspend();
        kit::SetTooltip(kit::format("%s", why.c_str()));
        ed::Resume();
    }
    cols.body_top = ImGui::GetCursorScreenPos().y;
    ImGui::BeginGroup();
    ImGui::PushID("literals");
    for (std::size_t k = 0; k < r.literals.size(); ++k) {
        const auto& lit = r.literals[k];
        ImGui::PushID(static_cast<int>(k));
        kit::TextUnformatted(kit::text(lit.dst.port.c_str()));
        ImGui::SameLine();
        if (lit.value.is_rdata) {
            kit::TextDisabled("(text constant)");
        } else if (const auto bits = raw_value_widget(n.id, k, lit.value.bits)) {
            commit(s, script::set_raw_literal(g, n.id, k, *bits), "Set " + lit.dst.port);
        }
        ImGui::PopID();
    }
    ImGui::PopID();
    ImGui::PushID("computed");
    for (std::size_t k = 0; k < r.expr_roots.size(); ++k) {
        const auto& root = r.expr_roots[k];
        ImGui::PushID(static_cast<int>(k));
        kit::TextUnformatted(kit::text(root.dst.port.c_str()));
        ImGui::SameLine();
        kit::TextDisabled("computed");
        if (ImGui::IsItemHovered()) {
            ed::Suspend();
            kit::SetTooltip(kit::format("computed: %s", root.body.c_str()));
            ed::Resume();
        }
        ImGui::SameLine();
        if (pressed(kit::Button("Replace with value", kit::Kind::Secondary, kit::Size::Sm), "Replace/" + edit_key(n.id, root.dst.port))) {
            commit(s, script::replace_raw_expression(g, n.id, k, 0), "Replace " + root.dst.port + " with a value");
        }
        ImGui::PopID();
    }
    ImGui::PopID();
    for (u32 k = 0; k < c.raw_in[i].size(); ++k) {
        draw_pin(pin_id(n.id, kRawIn, k), false, PinShape::Circle, kStockDataColour);
        ImGui::SameLine();
        kit::TextUnformatted(kit::text(c.raw_in[i][k].c_str()));
    }
    ImGui::EndGroup();
    draw_exits(n, c, i, cols);
    ImGui::PopID();
    ed::EndNode();
    ed::PopStyleColor();
}

const ImVec4 kClipColour = to_vec4(tok::accent);

// A number field that keeps its value while dragged or typed and reports it once, when the edit ends.
std::optional<float> clip_field(const std::string& key, float current, float speed, const char* format) {
    static std::map<std::string, float> editing;
    float v = current;
    if (const auto it = editing.find(key); it != editing.end()) v = it->second;
    ImGui::SetNextItemWidth(px(58));
    const bool changed = kit::DragFloat(kit::label(("##" + key).c_str()), &v, speed, 0.0f, 0.0f, kit::opt_text(format));
    if (changed || ImGui::IsItemActive()) editing[key] = v;
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        editing.erase(key);
        return v;
    }
    if (!ImGui::IsItemActive()) editing.erase(key);
    return std::nullopt;
}

void commit_clip(Shell& s, const AuthoredGraph& g, u32 node, std::optional<script::NodeClip> clip, const char* label) {
    Edit edit = script::set_node_clip(g, *catalog(), node, std::move(clip));
    if (!edit.graph) ws().flash = edit.refusal;
    else commit(s, std::move(edit), label);
}

// The clip's time band: its window after the Play Timeline starts, editable in seconds.
void draw_clip_band(Shell& s, const AuthoredGraph& g, const script::GraphNode& n) {
    const script::NodeClip& clip = *n.clip;
    kit::TextColored(kClipColour, kit::format("Clip %.2f - %.2f s", static_cast<double>(clip.start_us) / 1e6, static_cast<double>(clip.end_us) / 1e6));
    if (ImGui::IsItemHovered()) {
        ed::Suspend();
        kit::SetTooltip(kit::format("Runs every frame from %.2f s to %.2f s after its Play Timeline starts; %zu curve(s) at %.0f frames per second.\n"
                          "A timeline clip has no exit: its thread ends with the clip.",
                          static_cast<double>(clip.start_us) / 1e6, static_cast<double>(clip.end_us) / 1e6, clip.curves.size(),
                          static_cast<double>(clip.fps)));
        ed::Resume();
    }
    const std::string key = std::to_string(n.id);
    kit::TextDisabled("from");
    ImGui::SameLine();
    const auto from = clip_field(key + "/start", static_cast<float>(clip.start_us) / 1e6f, 0.01f, "%.2f s");
    ImGui::SameLine();
    kit::TextDisabled("to");
    ImGui::SameLine();
    const auto until = clip_field(key + "/end", static_cast<float>(clip.end_us) / 1e6f, 0.01f, "%.2f s");
    if (from || until) {
        script::NodeClip c = clip;
        if (from) c.start_us = std::llround(static_cast<double>(*from) * 1e6);
        if (until) c.end_us = std::llround(static_cast<double>(*until) * 1e6);
        c.length_us = c.end_us - c.start_us;
        commit_clip(s, g, n.id, c, "Clip window");
    }
    ImGui::SameLine();
    if (kit::Button("Not a clip", kit::Kind::Secondary, kit::Size::Sm)) commit_clip(s, g, n.id, std::nullopt, "Not a clip");
}

// The game's curve: a cubic between keys through each key's out value and the next key's in value.
void draw_curve(Shell& s, const AuthoredGraph& g, const script::GraphNode& n, const script::ClipCurve& cv) {
    static std::set<std::string> open;
    const std::string key = edit_key(n.id, cv.port);
    const bool shown = open.count(key) != 0;
    kit::TextColored(kClipColour, kit::format("~ curve, %zu key%s", cv.keys.size(), cv.keys.size() == 1 ? "" : "s"));
    ImGui::SameLine();
    if (kit::Button(ui::shown_text(shown ? "Hide" : "Keys"), kit::Kind::Secondary, kit::Size::Sm)) shown ? (void)open.erase(key) : (void)open.insert(key);
    if (!shown) return;
    const auto change = [&](const char* label, const auto& apply) {
        script::NodeClip c = *n.clip;
        for (script::ClipCurve& target : c.curves) {
            if (target.port == cv.port) apply(target);
        }
        commit_clip(s, g, n.id, std::move(c), label);
    };
    kit::TextDisabled("frame    value    in       out");
    for (std::size_t k = 0; k < cv.keys.size(); ++k) {
        const script::CurveKey& ck = cv.keys[k];
        const std::string row = key + "/" + std::to_string(k);
        ImGui::PushID(static_cast<int>(k));
        const auto frame = clip_field(row + "/f", ck.frame, 0.1f, "%.1f");
        ImGui::SameLine();
        const auto value = clip_field(row + "/v", ck.value, 0.01f, "%.3f");
        ImGui::SameLine();
        const auto in = clip_field(row + "/i", ck.in_value, 0.01f, "%.3f");
        ImGui::SameLine();
        const auto out = clip_field(row + "/o", ck.out_value, 0.01f, "%.3f");
        if (frame) change("Key frame", [&](script::ClipCurve& c) { c.keys[k].frame = c.keys[k].in_frame = c.keys[k].out_frame = *frame; });
        if (value) change("Key value", [&](script::ClipCurve& c) { c.keys[k].value = *value; });
        if (in) change("Key in value", [&](script::ClipCurve& c) { c.keys[k].in_value = *in; });
        if (out) change("Key out value", [&](script::ClipCurve& c) { c.keys[k].out_value = *out; });
        if (cv.keys.size() > 1) {
            ImGui::SameLine();
            if (kit::Button(ICON_LC_X, kit::Kind::Tertiary, kit::Size::Sm, "graph.remove_key")) change("Remove key", [&](script::ClipCurve& c) { c.keys.erase(c.keys.begin() + static_cast<std::ptrdiff_t>(k)); });
        }
        ImGui::PopID();
    }
    if (kit::Button(ICON_LC_PLUS " key", kit::Kind::Secondary, kit::Size::Sm)) {
        change("Add key", [&](script::ClipCurve& c) {
            const script::CurveKey last = c.keys.back();
            const float at = last.frame + n.clip->fps;   // one second on
            c.keys.push_back({at, last.value, at, last.value, at, last.value});
            c.hi = std::max(c.hi, at);
        });
    }
    ImGui::SameLine();
    if (kit::Button("Linear", kit::Kind::Secondary, kit::Size::Sm)) {
        change("Linear curve", [](script::ClipCurve& c) {
            for (std::size_t k = 0; k + 1 < c.keys.size(); ++k) {
                const float step = (c.keys[k + 1].value - c.keys[k].value) / 3.0f;
                c.keys[k].out_value = c.keys[k].value + step;
                c.keys[k + 1].in_value = c.keys[k + 1].value - step;
            }
        });
    }
    ImGui::SameLine();
    if (kit::Button("Ease", kit::Kind::Secondary, kit::Size::Sm)) {
        change("Eased curve", [](script::ClipCurve& c) {
            for (script::CurveKey& k : c.keys) k.in_value = k.out_value = k.value;
        });
    }
    if (ImGui::IsItemHovered()) {
        ed::Suspend();
        kit::SetTooltip("Between two keys the game draws a cubic through this key's out value and the next key's in value.\n"
                          "Linear makes each step a straight line; Ease makes it start and stop gently.");
        ed::Resume();
    }
    kit::TextDisabled("frames");
    ImGui::SameLine();
    const auto lo = clip_field(key + "/lo", cv.lo, 0.1f, "%.1f");
    ImGui::SameLine();
    const auto hi = clip_field(key + "/hi", cv.hi, 0.1f, "%.1f");
    if (lo) change("Curve range", [&](script::ClipCurve& c) { c.lo = *lo; });
    if (hi) change("Curve range", [&](script::ClipCurve& c) { c.hi = *hi; });
}

// A Play Timeline's "plays" pin and, under it, each clip it starts with its fast-forward skip.
// The blocks a Play Timeline plays, in order; its "plays" pin is in the right column.
void draw_plays(Shell& s, const AuthoredGraph& g, const script::GraphNode& n) {
    int k = 0;
    for (const script::PlayLink& p : g.plays) {
        if (p.from != n.id) continue;
        ImGui::PushID(k++);
        const script::GraphNode* target = g.node(p.to);
        const NodeTypeInfo* te = target ? catalog()->find(target->type) : nullptr;
        kit::TextDisabled(kit::format("%d. %s", k, te ? te->friendly.c_str() : "(stock block)"));
        ImGui::SameLine();
        bool skip = p.skip_on_fast_forward;
        if (kit::Checkbox(kit::label("skip on fast-forward"), &skip)) commit(s, script::connect_play(g, *catalog(), n.id, p.to, skip), "Fast-forward skip");
        ImGui::PopID();
    }
}

// On Event's further events: each row is another stock listener starting the thread at this node.
void draw_more_events(Shell& s, const AuthoredGraph& g, const script::GraphNode& n, const NodeTypeInfo& e) {
    const script::NodeCatalog& cat = *catalog();
    const auto component_port = std::find_if(e.ports.begin(), e.ports.end(), [](const script::CatalogPort& p) { return p.name == "component"; });
    const auto limit_port = std::find_if(e.ports.begin(), e.ports.end(), [](const script::CatalogPort& p) { return p.name == "limit"; });
    const auto once_port = std::find_if(e.ports.begin(), e.ports.end(), [](const script::CatalogPort& p) { return p.name == "once"; });
    const auto actor_port = std::find_if(e.ports.begin(), e.ports.end(), [](const script::CatalogPort& p) { return p.name == "actor"; });
    const std::size_t events = script::event_count(n);
    for (std::size_t k = 1; k < events; ++k) {
        ImGui::PushID(static_cast<int>(k));
        const std::string event_port = script::listener_literal("event", k);
        const auto ev = n.literals.find(event_port);
        const bool set = ev != n.literals.end() && ev->second.bits != 0;
        const RoundEndRequest* known = set ? round_end_request(ev->second.bits) : nullptr;
        kit::TextUnformatted("or event");
        ImGui::SameLine();
        symbol_row(n.id, event_port, PinType::Symbol, ui::SymbolKind::Event, ev == n.literals.end() ? nullptr : &ev->second,
                   known ? std::string_view(known->name) : std::string_view());
        ImGui::SameLine();
        if (kit::Button(ICON_LC_X, kit::Kind::Tertiary, kit::Size::Sm, "graph.remove_event")) commit(s, script::remove_event(g, cat, n.id, k), "Remove event");
        if (component_port != e.ports.end()) {
            script::CatalogPort component = *component_port;
            component.name = script::listener_literal("component", k);
            const auto lit = n.literals.find(component.name);
            kit::TextUnformatted("  from component");
            ImGui::SameLine();
            if (auto value = literal_widget(s, n.id, n.type, component, lit == n.literals.end() ? nullptr : &lit->second)) {
                commit(s, script::set_literal(g, cat, n.id, component.name, std::move(*value)), "Set component");
            }
        }
        if (limit_port != e.ports.end()) {
            script::CatalogPort limit = *limit_port;
            limit.name = script::listener_literal("limit", k);
            const auto lit = n.literals.find(limit.name);
            kit::TextUnformatted("  at most running");
            ImGui::SameLine();
            if (auto value = literal_widget(s, n.id, n.type, limit, lit == n.literals.end() ? nullptr : &lit->second)) {
                commit(s, script::set_literal(g, cat, n.id, limit.name, std::move(*value)), "Set limit");
            }
        }
        if (once_port != e.ports.end()) {
            script::CatalogPort once = *once_port;
            once.name = script::listener_literal("once", k);
            const auto lit = n.literals.find(once.name);
            kit::TextUnformatted("  count ended ones too");
            ImGui::SameLine();
            if (auto value = literal_widget(s, n.id, n.type, once, lit == n.literals.end() ? nullptr : &lit->second)) {
                commit(s, script::set_literal(g, cat, n.id, once.name, std::move(*value)), "Set once");
            }
        }
        if (actor_port != e.ports.end()) {
            script::CatalogPort actor = *actor_port;
            actor.name = script::listener_literal("actor", k);
            kit::TextUnformatted("  sent by");
            if (ImGui::BeginDragDropTarget()) {
                if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload("EMK2_VAR")) {
                    const std::string var(static_cast<const char*>(p->Data));
                    commit(s, script::connect_variable(g, cat, var, n.id, actor.name), "Read " + var);
                }
                ImGui::EndDragDropTarget();
            }
            ImGui::SameLine();
            const auto read = std::find_if(g.reads.begin(), g.reads.end(),
                                           [&](const script::VariableRead& r) { return r.node == n.id && r.port == actor.name; });
            if (read != g.reads.end()) {
                kit::TextUnformatted(kit::text(read->variable.c_str()));
                ImGui::SameLine();
                if (kit::Button(ICON_LC_X, kit::Kind::Tertiary, kit::Size::Sm, "graph.unlink")) commit(s, script::disconnect_port(g, n.id, actor.name), "Unlink " + actor.name);
            } else {
                const auto lit = n.literals.find(actor.name);
                if (lit == n.literals.end()) {
                    kit::TextDisabled("as the first event");
                    ImGui::SameLine();
                }
                if (auto value = literal_widget(s, n.id, n.type, actor, lit == n.literals.end() ? nullptr : &lit->second)) {
                    commit(s, script::set_literal(g, cat, n.id, actor.name, std::move(*value)), "Set object");
                }
            }
        }
        ImGui::PopID();
    }
    if (kit::Button(ICON_LC_PLUS " Event", kit::Kind::Secondary, kit::Size::Sm)) commit(s, script::add_event(g, cat, n.id), "Add event");
}

// What leaves by a Switch exit: "default", "case 0, 2", or the bare exit when nothing does.
std::string switch_exit_label(const script::GraphNode& n, const script::CatalogExit& x) {
    const auto leaves_by = [&](const std::string& port) {
        const auto it = n.literals.find(port);
        return it != n.literals.end() && it->second.bits == x.name_hash;
    };
    std::string label = leaves_by("default") ? "default" : "";
    std::string cases;
    for (std::size_t k = 0, count = script::switch_case_count(n); k < count; ++k) {
        if (leaves_by(script::switch_case_port(k, "pin"))) cases += (cases.empty() ? "case " : ", ") + std::to_string(k);
    }
    if (!cases.empty()) label += (label.empty() ? "" : ", ") + cases;
    return label.empty() ? "exit " + std::to_string(x.ordinal) : label;
}

// The exit after the one `port` leaves by, in ordinal order, wrapping: one click moves a case to the next exit.
std::optional<u32> next_switch_exit(const script::GraphNode& n, std::span<const script::CatalogExit> exits, const std::string& port) {
    if (exits.empty()) return std::nullopt;
    const auto it = n.literals.find(port);
    for (std::size_t i = 0; i < exits.size(); ++i) {
        if (it != n.literals.end() && exits[i].name_hash == it->second.bits) return exits[(i + 1) % exits.size()].ordinal;
    }
    return exits.front().ordinal;
}

std::string switch_exit_button(const script::GraphNode& n, std::span<const script::CatalogExit> exits, const std::string& port) {
    const auto it = n.literals.find(port);
    for (const script::CatalogExit& x : exits) {
        if (it != n.literals.end() && x.name_hash == it->second.bits) return "-> exit " + std::to_string(x.ordinal);
    }
    return "-> (no exit)";
}

// The case table: each case's key (a symbol) and the exit it leaves by, then the default's exit.
void draw_switch_cases(Shell& s, const AuthoredGraph& g, const script::GraphNode& n, const NodeTypeInfo& e) {
    const script::NodeCatalog& cat = *catalog();
    const std::vector<script::CatalogExit>& exits = script::node_exits(n, e);
    const std::string id = std::to_string(n.id);
    const std::size_t cases = script::switch_case_count(n);
    for (std::size_t k = 0; k < cases; ++k) {
        ImGui::PushID(static_cast<int>(k));
        const std::string key_port = script::switch_case_port(k, "key");
        const std::string pin_port = script::switch_case_port(k, "pin");
        const std::string row = id + "/" + std::to_string(k);
        kit::Text(kit::format("case %zu", k));
        ImGui::SameLine();
        const script::Literal& key = n.literals.at(key_port);
        const script::CatalogPort port{key_port, 2, PinType::Symbol, false};
        if (auto value = literal_widget(s, n.id, n.type, port, &key)) {
            commit(s, script::set_literal(g, cat, n.id, key_port, std::move(*value)), "Set case key");
        }
        ImGui::SameLine();
        if (pressed(kit::Button(ui::shown_text(switch_exit_button(n, exits, pin_port).c_str()), kit::Kind::Secondary, kit::Size::Sm), "SwitchPin/" + row)) {
            if (const auto next = next_switch_exit(n, exits, pin_port)) commit(s, script::set_switch_exit(g, cat, n.id, k, *next), "Move case");
        }
        ImGui::SameLine();
        if (pressed(kit::Button(ICON_LC_X, kit::Kind::Tertiary, kit::Size::Sm, "graph.remove_case"), "SwitchRemove/" + row)) commit(s, script::remove_switch_case(g, cat, n.id, k), "Remove case");
        ImGui::PopID();
    }
    kit::TextUnformatted("default");
    ImGui::SameLine();
    if (pressed(kit::Button(ui::shown_text(switch_exit_button(n, exits, "default").c_str()), kit::Kind::Secondary, kit::Size::Sm), "SwitchDefault/" + id)) {
        if (const auto next = next_switch_exit(n, exits, "default")) commit(s, script::set_switch_exit(g, cat, n.id, std::nullopt, *next), "Move default");
    }
    if (pressed(kit::Button(ICON_LC_PLUS " Case", kit::Kind::Secondary, kit::Size::Sm), "SwitchAdd/" + id)) commit(s, script::add_switch_case(g, cat, n.id), "Add case");
}

// S3 5.2: the exact placement's tier, never the type's palette summary; the tooltip names the unproven keys.
void draw_header_badge(const script::GraphNode& n) {
    if (new_layout()) return ImGui::Dummy({0.f, ImGui::GetTextLineHeight()});
    Workspace& w = ws();
    const script::Proof tier = script::placement_badge(n, *catalog(), w.proof_known ? &w.gap_nodes : nullptr, editor_palette_ledger());
    draw_proof_badge(tier, false);
    if (!ImGui::IsItemHovered()) return;
    const script::PaletteEntry* doc = editor_palette() ? editor_palette()->find(n.type) : nullptr;
    const auto why = w.gap_why.find(n.id);
    ed::Suspend();
    ImGui::BeginTooltip();
    if (doc != nullptr) palette_entry_tooltip(*doc);
    ImGui::Separator();
    if (tier == script::Proof::Proven) {
        kit::TextUnformatted("Proven here: placed and fed this way, its code equals the game's own compiled code.");
    } else if (tier == script::Proof::Unchecked && why != w.gap_why.end()) {
        kit::Text(kit::format("Unchecked here: not compared with the game's scripts in this placement. Play-test it.\n%s", why->second.c_str()));
    }
    ImGui::EndTooltip();
    ed::Resume();
}

// The Script page draws the same canvas with calmer nodes: they show their values and Details changes them.
struct PageView {
    bool          on{};
    bool          fit{};
    bool          at_start{};   // open on the script's first event, at 100 %
    std::set<u32> opened;   // nodes whose More is open
    std::set<u32> all_exits;   // nodes that show their unused exits too
    std::string   made;     // a script just made from a starter: its nodes' sizes are only known once it is drawn
};
PageView g_page;

// The object the open script runs on, looked up again only after an edit.
std::optional<ActorId> page_host(Shell& s) {
    static u64                    generation = ~u64{0}, revision = 0;
    static std::string            graph;
    static std::optional<ActorId> host;
    if (generation != s.session().generation() || revision != s.controller.content_revision() || graph != ws().current) {
        generation = s.session().generation();
        revision = s.controller.content_revision();
        graph = ws().current;
        host = graph_host(s);
    }
    return host;
}

bool is_vector(const AuthoredGraph& g, const script::GraphNode& n, const script::CatalogPort& port) {
    return port.type == PinType::Vector || script::call_vector_param(g, n, port.name) != nullptr;
}

// One axis of a vector input, which the vector's own row already shows.
bool is_axis_port(const AuthoredGraph& g, const script::GraphNode& n, const std::vector<script::CatalogPort>& ports, std::string_view name) {
    if (name.size() < 3 || name[name.size() - 2] != '.' || std::string_view("xyzw").find(name.back()) == std::string_view::npos) return false;
    const std::string_view base = name.substr(0, name.size() - 2);
    return std::ranges::any_of(ports, [&](const script::CatalogPort& p) { return !p.output && p.name == base && is_vector(g, n, p); });
}

double axis_value(const script::GraphNode& n, const std::string& base, char axis) {
    const auto it = n.literals.find(base + '.' + axis);
    return it == n.literals.end() ? 0.0 : static_cast<double>(std::bit_cast<float>(static_cast<u32>(it->second.bits)));
}

std::string value_text(Shell& s, const AuthoredGraph& g, const script::GraphNode& n, const script::CatalogPort& port) {
    char buf[96];
    if (is_vector(g, n, port)) {
        if (!n.literals.contains(port.name + ".x") && !n.literals.contains(port.name + ".y") && !n.literals.contains(port.name + ".z")) return {};
        std::snprintf(buf, sizeof buf, "%.4g, %.4g, %.4g", axis_value(n, port.name, 'x'), axis_value(n, port.name, 'y'), axis_value(n, port.name, 'z'));
        return buf;
    }
    const auto lit = n.literals.find(port.name);
    if (lit == n.literals.end()) return {};
    const Literal& value = lit->second;
    switch (port.type) {
    case PinType::Real:
        std::snprintf(buf, sizeof buf, "%.4g", static_cast<double>(std::bit_cast<float>(static_cast<u32>(value.bits))));
        return buf;
    case PinType::Real2: {
        float xy[2];
        std::memcpy(xy, &value.bits, sizeof xy);
        std::snprintf(buf, sizeof buf, "%.4g, %.4g", static_cast<double>(xy[0]), static_cast<double>(xy[1]));
        return buf;
    }
    case PinType::Int: {
        const int number = static_cast<int>(static_cast<u32>(value.bits));
        for (const ui::EnumValue& choice : ui::enum_names().values(n.type, port.name)) {
            if (choice.value == number && choice.named) return choice.label;
        }
        return std::to_string(number);
    }
    case PinType::Bool: return value.bits != 0 ? "Yes" : "No";
    case PinType::Text:
    case PinType::FixedText: return value.text;
    case PinType::Symbol:
    case PinType::SoundSymbol: {
        if (script::port_role(n.type, port.name) == script::PortRole::LevelLight) return "A light in this map";
        if (const RoundEndRequest* known = round_end_request(value.bits)) return known->name;
        if (ui::symbol_names_object(port.name, port.type)) {
            const model::Document& doc = s.controller.document();
            if (const std::optional<u64> nodeid = ui::pin_symbol_nodeid(doc, value)) {
                if (*nodeid == 0) return "None";
                const model::Actor* actor = model::find_actor_by_nodeid(doc, ActorNameHash{*nodeid});
                if (actor == nullptr) return elsewhere_label(value);
                return page_host(s) == actor->id ? "This object" : outline_label(s, *actor);
            }
        }
        return ui::symbol_choices().plain_of(ui::symbol_kind_of(n.type, port.name, port.type), value.bits, value.text);
    }
    case PinType::Actor: {
        if (value.game_none) return "None";
        if (value.external) return "Not in this map";
        const model::Actor* actor = script::referenced_actor(s.controller.document(), value);
        if (actor == nullptr) return value.bits == 0 ? "" : "A deleted object";
        return page_host(s) == actor->id ? "This object" : outline_label(s, *actor);
    }
    case PinType::Vector: break;
    }
    return {};
}

void draw_exits(const script::GraphNode& n, const Workspace::Canvas& c, std::size_t i, const NodeColumns& cols) {
    const bool was = g_page.all_exits.contains(n.id);
    bool       all = was;
    draw_right_column(cols, ImGui::GetItemRectMax(), c.outs[i], c.header_exit[i], &all);
    if (all == was) return;
    if (all) g_page.all_exits.insert(n.id);
    else g_page.all_exits.erase(n.id);
}

void draw_node(Shell& s, const AuthoredGraph& g, const script::GraphNode& n, const Workspace::Canvas& c, std::size_t i) {
    if (g_counting && n.id == g_watch) ++g_counters.watch_frames;
    if (n.raw) return draw_raw_node(s, g, n, c, i);
    const script::NodeCatalog& cat = *catalog();
    const NodeTypeInfo* e = cat.find(n.type);
    const bool bad = e == nullptr || !e->unsupported.empty();
    const bool binds_variable = e && (e->role == script::NodeRole::GetVariable || e->role == script::NodeRole::SetVariable);
    if (bad) ed::PushStyleColor(ed::StyleColor_NodeBorder, ImVec4(0.95f, 0.3f, 0.3f, 1));
    ed::BeginNode(ed::NodeId(n.id));
    ImGui::PushID(static_cast<int>(n.id));
    NodeColumns cols{ImGui::GetCursorScreenPos()};
    if (has_exec_input(e)) {
        draw_pin(pin_id(n.id, kExecIn, 0), false, PinShape::Flow, kFlowColour);
        ImGui::SameLine();
    }
    draw_header_badge(n);
    ImGui::SameLine();
    const ImVec4 title_colour = to_vec4(bad ? tok::error : tok::text);
    if (!binds_variable) {
        kit::TextColored(title_colour, kit::format("%s", e ? node_label(*e).data() : n.type.c_str()));
    } else {
        kit::TextColored(title_colour, kit::format("%s %s", e->role == script::NodeRole::GetVariable ? "Get" : "Set",
                           n.variable.empty() ? "(drop a variable here)" : n.variable.c_str()));
    }
    const ImVec2 header_max = ImGui::GetItemRectMax();
    cols.header_right = header_max.x;
    if (binds_variable) variable_target(s, g, n);
    if (bad && ImGui::IsItemHovered()) {
        ed::Suspend();
        kit::SetTooltip(kit::format("%s", e ? e->unsupported.c_str() : "This editor does not know this node type."));
        ed::Resume();
    } else if (const char* scope = send_scope(n.type); scope != nullptr && ImGui::IsItemHovered()) {
        ed::Suspend();
        kit::SetTooltip(kit::format("%s\nThe game calls it %s.", scope, n.type.c_str()));
        ed::Resume();
    } else if (g_page.on && ImGui::IsItemHovered()) {
        ed::Suspend();
        kit::SetTooltip(kit::format("The game calls it %s.", n.type.c_str()));
        ed::Resume();
    }
    graph_hooks::node_badges(g, n, cols.origin, header_max);
    cols.body_top = ImGui::GetCursorScreenPos().y;
    ImGui::BeginGroup();
    if (n.clip) draw_clip_band(s, g, n);
    const bool played = std::any_of(g.plays.begin(), g.plays.end(), [&](const script::PlayLink& p) { return p.to == n.id; });
    if (!n.clip && played && script::can_be_clip(e) && kit::Button("Make clip", kit::Kind::Secondary, kit::Size::Sm)) {
        commit_clip(s, g, n.id, script::NodeClip{0, 1000000, 1000000, 30.0f, {}}, "Make clip");
    }
    if (e != nullptr) {
        bool rows_under_more = false;
        if (e->role == script::NodeRole::PlayTimeline) draw_plays(s, g, n);
        if (e->role == script::NodeRole::Switch) draw_switch_cases(s, g, n, *e);
        if (g_page.on) {
            if (n.delayinit) kit::TextDisabled(kit::text(script::waits_for_delayinit(g, cat, n.id) ? "Waits until everything has loaded" : "Doesn't wait for loading"));
        } else if (e->role == script::NodeRole::SetVariable || (e->role == script::NodeRole::Bind && !e->exits.empty())) {
            bool delayed = script::waits_for_delayinit(g, cat, n.id);
            if (kit::Checkbox(kit::label("Wait for delayed init"), &delayed)) {
                commit(s, script::set_delayinit(g, cat, n.id, delayed), delayed ? "Wait for delayed init" : "Run without waiting");
            }
            if (!n.delayinit) {
                ImGui::SameLine();
                kit::TextDisabled("(default)");
            }
        }
        const std::vector<script::CatalogPort>& ports = c.ports[i];
        const script::ServerInput* server_only = nullptr;
        for (u32 k = 0; k < ports.size(); ++k) {
            const script::CatalogPort& port = ports[k];
            if (port.output) continue;
            const u64 pin = pin_id(n.id, kDataIn, k);
            const auto read = std::lower_bound(c.read_at.begin(), c.read_at.end(), std::pair<u64, u32>{pin, 0});
            const bool reads = read != c.read_at.end() && read->first == pin;
            // a value set or animated stays: hiding it would hide what the node does
            if (g_hide_unwired && !reads && !is_wired(pin) && !n.literals.contains(port.name) &&
                !(n.clip && std::any_of(n.clip->curves.begin(), n.clip->curves.end(), [&](const script::ClipCurve& cv) { return cv.port == port.name; })))
                continue;
            if (g_page.on && !reads && !is_wired(pin) && is_axis_port(g, n, ports, port.name)) {
                rows_under_more = true;
                if (!g_page.opened.contains(n.id)) continue;
            }
            if (const script::ServerInput* in = script::server_input(n.type, port.name)) server_only = in;
            draw_pin(pin, false, data_shape(port.type), pin_colour(port.type));
            ImGui::SameLine();
            kit::TextUnformatted(kit::text(port_label(*e, port.name).data()));
            if (ImGui::IsItemHovered()) {
                const auto set = n.literals.find(port.name);
                const std::string note = set == n.literals.end() ? std::string() : request_note(set->second.bits);
                ed::Suspend();
                kit::SetTooltip(kit::format("Takes %s.%s%s\nThe %s calls it %s.", taken_by(port.type), note.empty() ? "" : "\n", note.c_str(),
                                            script::server_input(n.type, port.name) != nullptr ? "server" : "game", port.name.c_str()));
                ed::Resume();
            }
            if (ImGui::BeginDragDropTarget()) {
                if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload("EMK2_VAR", ImGuiDragDropFlags_AcceptBeforeDelivery)) {
                    const std::string var(static_cast<const char*>(p->Data));
                    Edit edit = script::connect_variable(g, cat, var, n.id, port.name);
                    if (!edit.graph) {
                        ed::Suspend();
                        kit::SetTooltip(kit::format("%s", edit.refusal.c_str()));
                        ed::Resume();
                    } else if (p->IsDelivery()) {
                        commit(s, std::move(edit), "Read " + var);
                    }
                }
                ImGui::EndDragDropTarget();
            }
            ImGui::SameLine();
            // a clip's inputs keep their curves and Animate; a wire the compiler ignores keeps its warning
            if (g_page.on && !n.clip && !script::text_port_wire_ignored(g, cat, n, port.name)) {
                if (reads) kit::TextDisabled(kit::format("%s", g.reads[read->second].variable.c_str()));
                else if (is_wired(pin)) ImGui::NewLine();
                else if (const std::string value = value_text(s, g, n, port); !value.empty()) kit::TextDisabled(kit::format("%.60s", value.c_str()));
                else if (e->is_expression && !n.literals.contains(port.name)) kit::TextColored(to_vec4(tok::warn), "Not set");
                else ImGui::NewLine();
                continue;
            }
            if (reads || is_wired(pin)) {
                if (reads) kit::TextColored(pin_colour(port.type), kit::format("= %s", g.reads[read->second].variable.c_str()));
                else kit::TextDisabled("(wired)");
                ImGui::SameLine();
                ImGui::PushID(port.name.c_str());
                const bool unlink = kit::Button(ICON_LC_X, kit::Kind::Tertiary, kit::Size::Sm, "graph.unlink");
                ImGui::PopID();
                if (unlink) commit(s, script::disconnect_port(g, n.id, port.name), "Unlink " + port.name);
                if (script::text_port_wire_ignored(g, cat, n, port.name)) {
                    const auto lit = n.literals.find(port.name);
                    kit::TextDisabled(ICON_LC_INFO " Info: the game's compiler uses this port's literal; the wire has no effect");
                    kit::TextDisabled("    literal:");
                    ImGui::SameLine();
                    if (auto value = literal_widget(s, n.id, n.type, port, lit == n.literals.end() ? nullptr : &lit->second)) {
                        commit(s, script::set_literal(g, cat, n.id, port.name, std::move(*value)), "Set " + port.name);
                    }
                }
                continue;
            }
            const script::ClipCurve* curve = nullptr;
            if (n.clip) {
                for (const script::ClipCurve& cv : n.clip->curves) {
                    if (cv.port == port.name) curve = &cv;
                }
            }
            if (curve != nullptr) {
                draw_curve(s, g, n, *curve);
                continue;
            }
            const auto lit = n.literals.find(port.name);
            if (n.clip && port.type == PinType::Real && e->role == script::NodeRole::Bind) {
                ImGui::PushID(port.name.c_str());
                const bool animate = kit::Button("Animate", kit::Kind::Secondary, kit::Size::Sm);
                ImGui::PopID();
                if (animate) {
                    script::NodeClip clip = *n.clip;
                    const float now = lit == n.literals.end() ? 0.0f : std::bit_cast<float>(static_cast<u32>(lit->second.bits));
                    const float last = static_cast<float>(static_cast<double>(clip.end_us - clip.start_us) * clip.fps / 1e6);
                    clip.curves.push_back({port.name, 0.0f, last, {{0.0f, now, 0.0f, now, 0.0f, now}, {last, now, last, now, last, now}}});
                    AuthoredGraph base = g;
                    base.node(n.id)->literals.erase(port.name);
                    commit_clip(s, base, n.id, std::move(clip), "Animate");
                }
                ImGui::SameLine();
            }
            if ((e->role == script::NodeRole::OnEvent || e->role == script::NodeRole::SendEvent) && port.name == "event") {
                const bool set = lit != n.literals.end() && lit->second.bits != 0;
                const RoundEndRequest* known = set ? round_end_request(lit->second.bits) : nullptr;
                symbol_row(n.id, port.name, PinType::Symbol, ui::SymbolKind::Event, lit == n.literals.end() ? nullptr : &lit->second,
                           known ? std::string_view(known->name) : std::string_view());
                continue;
            }
            if (script::port_role(n.type, port.name) == script::PortRole::LevelLight) {
                const std::string key = edit_key(n.id, port.name);
                if (std::optional<Literal> picked = light_literal_widget(("##light" + key).c_str(), s.controller.document(), g, n.id, port.name,
                                                                         ws().light_filters[key])) {
                    commit(s, script::set_literal(g, cat, n.id, port.name, *picked), "Set " + port.name);
                }
                continue;
            }
            // The engine asks an expression for every input, so an unset one blocks the build until
            // the author picks a value; "Set" commits the value stock leaves in an unused input.
            if (e->is_expression && lit == n.literals.end()) {
                kit::TextColored(to_vec4(tok::warn), "(unset)");
                ImGui::SameLine();
                ImGui::PushID(port.name.c_str());
                const bool set = pressed(kit::Button("Set", kit::Kind::Secondary, kit::Size::Sm), "Set/" + edit_key(n.id, port.name));
                ImGui::PopID();
                if (set) {
                    const u64 none = port.type == PinType::Symbol || port.type == PinType::SoundSymbol ? ~u64{0} : 0;
                    commit(s, script::set_literal(g, cat, n.id, port.name, Literal{port.type, none, {}}), "Set " + port.name);
                }
                continue;
            }
            // an unwired vector argument passes its components, each set on its own row
            if (script::call_vector_param(g, n, port.name) != nullptr) {
                vector_row(s, g, n, port.name);
                continue;
            }
            if (port.type == PinType::Vector) {
                vector_row(s, g, n, port.name);
                continue;
            }
            // a four-number input's `.w` is the fourth field of its row
            if (const std::string_view name = port.name; name.size() > 2 && name.ends_with(".w") &&
                std::any_of(ports.begin(), ports.end(), [&](const script::CatalogPort& p) {
                    return !p.output && p.name == name.substr(0, name.size() - 2) &&
                           (p.type == PinType::Vector || script::call_vector_param(g, n, p.name) != nullptr);
                })) {
                kit::TextDisabled("(the row's fourth number)");
                continue;
            }
            if (auto value = literal_widget(s, n.id, n.type, port, lit == n.literals.end() ? nullptr : &lit->second)) {
                commit(s, script::set_literal(g, cat, n.id, port.name, std::move(*value)), "Set " + port.name);
            }
        }
        // the catalogue lists these inputs last, so the note stands right under them
        if (server_only != nullptr) kit::TextDisabled(kit::format("%s", script::server_input_note(*server_only).c_str()));
        if (rows_under_more) {
            const bool open = g_page.opened.contains(n.id);
            if (kit::Button(ui::shown_text(open ? "Less" : "More"), kit::Kind::Tertiary, kit::Size::Sm)) {
                if (open) g_page.opened.erase(n.id);
                else g_page.opened.insert(n.id);
            }
        }
    }
    if (e != nullptr && e->role == script::NodeRole::OnEvent) draw_more_events(s, g, n, *e);
    ImGui::EndGroup();
    draw_exits(n, c, i, cols);
    ImGui::PopID();
    ed::EndNode();
    if (bad) ed::PopStyleColor();
}

// A reroute: a dot whose input and output pins share its middle, so a wire passes straight through it. Its ring, outside
// the pins, drags it.
void draw_reroute(const script::GraphReroute& r, ImVec4 colour) {
    ed::PushStyleVar(ed::StyleVar_NodePadding, ImVec4(kReroutePad, kReroutePad, kReroutePad, kReroutePad));
    ed::PushStyleVar(ed::StyleVar_NodeRounding, kRerouteDot);
    ed::BeginNode(ed::NodeId(r.id));
    ImGui::Dummy(ImVec2(kRerouteDot, kRerouteDot));
    const ImVec2 lo = ImGui::GetItemRectMin();
    const ImVec2 mid{lo.x + kRerouteDot * 0.5f, lo.y + kRerouteDot * 0.5f};
    ImGui::GetWindowDrawList()->AddCircleFilled(mid, kRerouteDot * 0.35f, ImGui::ColorConvertFloat4ToU32(colour));
    const ImVec2 a{mid.x - 2.0f, mid.y - 2.0f}, b{mid.x + 2.0f, mid.y + 2.0f};
    ed::BeginPin(ed::PinId(pin_id(r.id, kRerouteIn, 0)), ed::PinKind::Input);
    ed::PinRect(a, b);
    ed::PinPivotRect(mid, mid);
    ed::EndPin();
    ed::BeginPin(ed::PinId(pin_id(r.id, kRerouteOut, 0)), ed::PinKind::Output);
    ed::PinRect(a, b);
    ed::PinPivotRect(mid, mid);
    ed::EndPin();
    ed::EndNode();
    ed::PopStyleVar(2);
}

// A collapsed comment is its title bar alone; the nodes inside it are not drawn (mark_live) and move with it (commit_moves).
void draw_comment(Shell& s, const AuthoredGraph& g, const script::GraphComment& c, std::size_t folded) {
    ed::PushStyleColor(ed::StyleColor_NodeBg, ImVec4(1, 1, 1, 0.06f));
    ed::BeginNode(ed::NodeId(c.id));
    ImGui::PushID(static_cast<int>(c.id));
    if (kit::Button(ui::shown_text(c.collapsed ? ICON_LC_CHEVRON_RIGHT : ICON_LC_CHEVRON_DOWN), kit::Kind::Secondary, kit::Size::Sm)) {
        script::GraphComment next = c;
        next.collapsed = !c.collapsed;
        commit(s, script::set_comment(g, next), next.collapsed ? "Collapse comment" : "Expand comment");
    }
    ImGui::SameLine();
    char buf[256]{};
    std::snprintf(buf, sizeof buf, "%s", c.text.c_str());
    ImGui::SetNextItemWidth(std::max(c.w - (c.collapsed ? 140.0f : 48.0f), 60.0f));
    if (kit::InputText(kit::label("##c"), buf, sizeof buf, ImGuiInputTextFlags_EnterReturnsTrue) || ImGui::IsItemDeactivatedAfterEdit()) {
        script::GraphComment next = c;
        next.text = buf;
        commit(s, script::set_comment(g, next), "Edit comment");
    }
    if (c.collapsed) {
        ImGui::SameLine();
        kit::TextDisabled(kit::format("%zu nodes", folded));
    }
    ed::Group(ImVec2(c.w, c.collapsed ? 4.0f : c.h));
    ImGui::PopID();
    ed::EndNode();
    ed::PopStyleColor();
}

// GUX-01: the last placed node types, kept in the user settings and saved on each change.
std::filesystem::path recents_file() { return user_settings_file("node_recents.ini"); }

script::NodeRecents& recents() {
    static script::NodeRecents r = [] {
        std::ifstream in(recents_file());
        for (std::string line; std::getline(in, line);) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.starts_with("node_recents=")) return script::NodeRecents::load(std::string_view(line).substr(13));
        }
        return script::NodeRecents{};
    }();
    return r;
}

void note_placed(const Edit& made, std::string_view type) {
    if (!made.graph) return;
    script::NodeRecents& r = recents();
    if (!r.types().empty() && r.types().front() == type) return;
    r.note(type);
    const std::filesystem::path file = recents_file();
    if (file.empty()) return;
    std::ofstream out(file, std::ios::trunc);
    out << "node_recents=" << r.save() << "\n";
}

// The Add popup (right-click, Tab, or a wire dropped on empty canvas): the palette in its order, the F9 families
// first, or only the types a dropped wire fits, which the pick then connects (one undo step). Every type is listed:
// an Unavailable one shows its reason and is placed like any other.
void draw_add_popup(Shell& s, const AuthoredGraph& g) {
    Workspace& w = ws();
    if (w.open_add && editor_palette_reading()) return;   // opens, with the dropped wire, once the list is there
    if (w.open_add) {
        ImGui::OpenPopup("Add node");
        w.open_add = false;
        w.search[0] = 0;
    }
    const script::NodePalette* palette = editor_palette();
    if (palette == nullptr || !ImGui::BeginPopup("Add node")) {
        w.drag.reset();
        return;
    }
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(px(360));
    const bool enter = kit::InputTextWithHint(kit::label("##q"), kit::opt_text(w.drag ? "search the nodes this wire fits" : "search every node type"),
                                                w.search, sizeof w.search, ImGuiInputTextFlags_EnterReturnsTrue);
    if (mutant(graph_probe::Mutant::PopupOwnQuery)) {
        const script::PaletteQuery query{.text = w.search, .show_unavailable = false};
        if (w.drag) palette->compatible(*w.drag, query, w.add_rows);
        else palette->search(query, w.add_rows);
    } else {
        list_nodes(w.search, w.drag ? &*w.drag : nullptr, w.add_rows);
    }
    const auto entries = palette->entries();
    const script::PaletteEntry* picked = enter && !w.add_rows.empty() ? &entries[w.add_rows.front()] : nullptr;
    if (!w.drag && w.search[0] == 0 && !recents().types().empty()) {
        kit::TextDisabled("Recent");
        int at = 0;
        for (const std::string& type : recents().types()) {
            const script::PaletteEntry* e = palette->find(type);
            if (e == nullptr) continue;
            ImGui::PushID(at++);
            draw_proof_badge(e->badge);
            ImGui::SameLine();
            if (kit::Selectable(kit::label(node_label(*e->info).data())) && picked == nullptr) picked = e;
            ImGui::PopID();
        }
        ImGui::Separator();
    }
    for (auto it = w.presses.begin(); picked == nullptr && it != w.presses.end(); ++it) {
        if (!it->starts_with("Add/")) continue;
        const script::PaletteEntry* e = palette->find(std::string_view(*it).substr(4));
        if (e != nullptr) {
            picked = e;
            w.presses.erase(it);
            break;
        }
    }
    ImGui::BeginChild("##results", {px(360), px(320)});
    kit::TextDisabled(kit::format(w.drag ? "%zu nodes take this wire; the first port that fits is connected."
                               : "%zu nodes, gamemode essentials first.", w.add_rows.size()));
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(w.add_rows.size()));
    while (picked == nullptr && clipper.Step()) {
        for (int r = clipper.DisplayStart; r < clipper.DisplayEnd; ++r) {
            const script::PaletteEntry& e = entries[w.add_rows[static_cast<std::size_t>(r)]];
            ImGui::PushID(r);
            draw_proof_badge(e.badge);
            ImGui::SameLine();
            if (kit::Selectable(kit::label(node_label(*e.info).data()))) picked = &e;
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
                ImGui::BeginTooltip();
                palette_entry_tooltip(e);
                ImGui::EndTooltip();
            }
            ImGui::SameLine();
            if (e.badge == script::Proof::Unavailable) {
                const std::string_view why = script::proof_reason(e.badge);
                kit::TextDisabled(kit::format("%.*s", static_cast<int>(why.size()), why.data()));
            } else if (e.family.empty()) {
                kit::TextDisabled(kit::format("%s", e.category.c_str()));
            } else {
                kit::TextDisabled(kit::format(ICON_LC_STAR " %s", e.family.c_str()));
            }
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
    if (picked != nullptr) {
        const std::string& type = picked->info->name;
        Edit made = w.drag ? script::add_connected(g, *catalog(), type, w.add_at.x, w.add_at.y, *w.drag)
                           : script::add_node(g, *catalog(), type, w.add_at.x, w.add_at.y);
        made = script::with_receiver(std::move(made), *catalog(), g.next_id());
        note_placed(made, type);
        commit(s, std::move(made), "Add " + picked->info->friendly);
        w.drag.reset();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

// The list a symbol input's Pick opened: the level's choices of the input's kind by name, filtered by every typed
// word, its rows refiltered only when the query or the choices change. None writes stock's ~0. An event input can
// mint a new event of this level; any other symbol input but a sound takes a typed name.
void draw_symbol_popup(Shell& s, const AuthoredGraph& g) {
    Workspace& w = ws();
    if (w.open_symbols) {
        ImGui::OpenPopup("##symbols");
        w.open_symbols = false;
        w.symbol_filter[0] = 0;
        w.symbol_new[0] = 0;
        w.symbol_refusal.clear();
        w.symbol_searched_at = ~u64{0};
    }
    if (!ImGui::BeginPopup("##symbols")) return;
    const ui::SymbolChoiceIndex& index = ui::symbol_choices();
    const ui::SymbolKind kind = w.symbol_kind;
    const std::string noun(ui::symbol_kind_noun(kind));
    std::optional<Literal> chosen;
    std::string what = "Set " + noun;

    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(px(320));
    kit::InputTextWithHint(kit::label("##f"), "Search by name", w.symbol_filter, sizeof w.symbol_filter);
    if (w.symbol_searched_at != index.generation() || w.symbol_searched_kind != kind || w.symbol_searched != w.symbol_filter) {
        index.search(kind, w.symbol_filter, w.symbol_rows);
        w.symbol_searched_at = index.generation();
        w.symbol_searched_kind = kind;
        w.symbol_searched = w.symbol_filter;
    }
    if (kit::Selectable(kit::label("None"), w.symbol_current == 0 || w.symbol_current == ui::kNoSymbol)) {
        chosen = ui::cleared_symbol(w.symbol_type);
        what = "Clear " + noun;
    }
    if (ImGui::IsItemHovered()) kit::SetTooltip(kit::format("No %s: the value the game's own scripts leave in an unset input.", noun.c_str()));
    const std::span<const ui::SymbolChoice> choices = index.choices(kind);
    if (w.symbol_rows.empty()) {
        if (kind == ui::SymbolKind::Sound && choices.empty()) {
            const std::string why = ui::sound_events_unavailable();
            kit::TextDisabled(kit::format("%s", why.empty() ? "No sounds were found in the game's sound banks." : why.c_str()));
        } else {
            kit::TextDisabled(kit::format("No %s matches.", noun.c_str()));
        }
    }
    ImGui::BeginChild("##symbol_list", {px(320), px(280)});
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(w.symbol_rows.size()));
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const ui::SymbolChoice& choice = choices[w.symbol_rows[static_cast<std::size_t>(i)]];
            const std::string& label = choice.plain;
            ImGui::PushID(i);
            if (kit::Selectable(kit::gated_label(label.c_str()), choice.value == w.symbol_current)) chosen = ui::picked_symbol(w.symbol_type, choice);
            if (ImGui::IsItemHovered()) {
                const std::string usage = index.where_used(kind, choice);
                kit::SetTooltip(kit::format("%s", usage.empty() ? "Nothing in this level uses it yet." : usage.c_str()));
            }
            ImGui::PopID();
        }
    }
    ImGui::EndChild();

    if (kind == ui::SymbolKind::Event && w.symbol_current != 0 && w.symbol_current != ui::kNoSymbol) {
        if (kit::Button("Find usages", kit::Kind::Tertiary, kit::Size::Sm)) {
            follow_navigation(s, {ui::inspect::NavTarget::Kind::Event, w.symbol_current});
            show_panel("event_xref");
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::IsItemHovered()) kit::SetTooltip("Show what raises this event and what listens for it, in Event links.");
    }
    if (kind != ui::SymbolKind::Sound) {
        ImGui::Separator();
        const bool event = kind == ui::SymbolKind::Event;
        ImGui::SetNextItemWidth(px(200));
        if (kit::InputTextWithHint(kit::label("##newname"), kit::opt_text(event ? "New event name" : "Name"), w.symbol_new, sizeof w.symbol_new)) w.symbol_refusal.clear();
        ImGui::SameLine();
        kit::BeginDisabled(w.symbol_new[0] == 0, "why.name.empty");
        if (event) {
            if (kit::Button("New event", kit::Kind::Secondary, kit::Size::Sm)) {
                const u64 minted = ui::mint_project_event(s.session(), ui::editor_event_registry(), w.symbol_new, w.symbol_refusal);
                if (minted != 0) {
                    chosen = Literal{w.symbol_type, minted, {}};
                    what = "New event";
                }
            }
        } else if (kit::Button("Use name", kit::Kind::Secondary, kit::Size::Sm)) {
            chosen = ui::named_symbol(w.symbol_type, w.symbol_new);
        }
        kit::EndDisabled();
        if (!w.symbol_refusal.empty()) kit::TextColored(to_vec4(tok::error), kit::format("%s", w.symbol_refusal.c_str()));
    }
    if (chosen) {
        commit(s, script::set_literal(g, *catalog(), w.symbol_node, w.symbol_port, std::move(*chosen)), what);
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

// The index a port has in node_ports(), which is what data pin ids carry.
std::optional<u32> port_in(const std::vector<script::CatalogPort>& ports, std::string_view port, bool output) {
    for (u32 i = 0; i < ports.size(); ++i) {
        if (ports[i].name == port && ports[i].output == output) return i;
    }
    return std::nullopt;
}

std::string port_name(const AuthoredGraph& g, u64 pin) {
    const auto ports = script::node_ports(g, *catalog(), pin_node(pin));
    return pin_index(pin) < ports.size() ? ports[pin_index(pin)].name : std::string();
}

// A wire dropped on empty canvas: the pin it came from, typed as this graph types it.
std::optional<script::DragPin> drag_pin(const AuthoredGraph& g, u64 pin) {
    using Kind = script::DragPin::Kind;
    switch (pin_kind(pin)) {
    case kExecOut: return script::DragPin{.node = pin_node(pin), .kind = Kind::ExecOut, .exit = pin_index(pin)};
    case kExecIn: return script::DragPin{.node = pin_node(pin), .kind = Kind::ExecIn};
    case kDataOut:
    case kDataIn: {
        const auto ports = script::node_ports(g, *catalog(), pin_node(pin));
        if (pin_index(pin) >= ports.size()) return std::nullopt;
        const script::CatalogPort& port = ports[pin_index(pin)];
        const bool output = pin_kind(pin) == kDataOut;
        const int  numbers = port.type == script::PinType::Vector ? script::vector_numbers(g, *catalog(), pin_node(pin), port.name, output) : 0;
        return script::DragPin{.node = pin_node(pin), .kind = output ? Kind::DataOut : Kind::DataIn, .type = port.type, .port = port.name,
                               .numbers = numbers};
    }
    default: return std::nullopt;
    }
}

std::optional<WireEnd> wire_end(const AuthoredGraph& g, u64 pin) {
    switch (pin_kind(pin)) {
    case kExecIn: return WireEnd{WireEnd::Kind::ExecIn, pin_node(pin), 0, {}};
    case kExecOut: return WireEnd{WireEnd::Kind::ExecOut, pin_node(pin), pin_index(pin), {}};
    case kDataIn: return WireEnd{WireEnd::Kind::DataIn, pin_node(pin), 0, port_name(g, pin)};
    case kDataOut: return WireEnd{WireEnd::Kind::DataOut, pin_node(pin), 0, port_name(g, pin)};
    default: return std::nullopt;
    }
}

void handle_create_and_delete(Shell& s, const AuthoredGraph& g, const Workspace::Canvas& c) {
    const script::NodeCatalog& cat = *catalog();
    const auto reroute_item = [&](u64 pin) -> std::optional<std::size_t> {
        const auto it = c.node_at.find(pin_node(pin));
        if (it == c.node_at.end() || it->second < g.nodes.size()) return std::nullopt;
        return it->second - g.nodes.size();
    };
    // A reroute's pins stand for the end pins of the wire it bends.
    const auto through = [&](u64 pin) {
        if (pin_kind(pin) != kRerouteIn && pin_kind(pin) != kRerouteOut) return pin;
        const auto r = reroute_item(pin);
        if (!r) return pin;
        return pin_kind(pin) == kRerouteOut ? c.reroute_from[*r] : c.reroute_to[*r];
    };
    const auto stock = [](u64 pin) { return pin_kind(pin) == kRawIn || pin_kind(pin) == kRawOut; };
    if (ed::BeginCreate()) {
        ed::PinId a, b;
        if (ed::QueryNewLink(&a, &b)) {
            const u64 start = through(a.Get()), end = through(b.Get());
            u64 from = start, to = end;
            if (pin_kind(from) != kExecOut && pin_kind(from) != kDataOut && pin_kind(from) != kPlays && pin_kind(from) != kRawOut) std::swap(from, to);
            const bool move_end = pin_kind(start) == pin_kind(end) && ImGui::GetIO().KeyCtrl;
            Edit edit;
            if (move_end && !stock(start)) {
                const std::optional<WireEnd> was = wire_end(g, start), now = wire_end(g, end);
                edit = was && now ? move_wire_ends(g, cat, *was, *now) : Edit{};
                if (!was || !now) edit.refusal = "Only flow arrows and value dots move to another pin; delete this wire and draw it again.";
            } else if (stock(from) || stock(to)) {
                edit.refusal = "A stock-kept node keeps the game's own data wiring.";
            } else if (pin_kind(from) == kPlays && pin_kind(to) == kExecIn) {
                edit = script::connect_play(g, cat, pin_node(from), pin_node(to), false);
            } else if (pin_kind(from) == kExecOut && pin_kind(to) == kExecIn) {
                edit = script::connect_exec(g, cat, pin_node(from), pin_index(from), pin_node(to));
            } else if (pin_kind(from) == kDataOut && pin_kind(to) == kDataIn) {
                edit = script::connect_data(g, cat, pin_node(from), port_name(g, from), pin_node(to), port_name(g, to));
            } else if (pin_kind(from) == pin_kind(to)) {
                edit.refusal = std::binary_search(c.wired.begin(), c.wired.end(), start)
                                   ? "Connect an output to an input. To move this pin's wires here instead, hold Ctrl as you drop."
                                   : "Connect an output to an input.";
            } else {
                edit.refusal = "Arrows connect to arrows (what runs next); value dots connect to value dots of the same type.";
            }
            if (!edit.graph) {
                ed::RejectNewItem(ImVec4(1, 0.3f, 0.3f, 1), 2.f);
                ed::Suspend();
                kit::SetTooltip(kit::format("%s", edit.refusal.c_str()));
                ed::Resume();
            } else if (ed::AcceptNewItem()) {
                commit(s, std::move(edit), move_end ? "Move wire end" : "Connect");
            }
        }
        ed::PinId dropped;
        if (ed::QueryNewNode(&dropped)) {
            std::optional<script::DragPin> drag = drag_pin(g, through(dropped.Get()));
            if (!drag) {
                ed::RejectNewItem();
            } else if (ed::AcceptNewItem()) {
                Workspace& w = ws();
                w.drag = std::move(drag);
                w.open_add = true;
                ed::Suspend();
                w.add_at = ed::ScreenToCanvas(ImGui::GetMousePos());
                ed::Resume();
            }
        }
    }
    ed::EndCreate();
    if (ed::BeginDelete()) {
        std::vector<u32> nodes;
        ed::NodeId node;
        while (ed::QueryDeletedNode(&node)) {
            if (ed::AcceptDeletedItem()) nodes.push_back(static_cast<u32>(node.Get()));
        }
        ed::LinkId link;
        std::optional<Edit> unlink;
        // One selection may hold several pieces of one wire; the first unlink wins and a repeat changes nothing.
        const auto take = [&](Edit e) {
            if (e.graph) unlink = std::move(e);
        };
        while (ed::QueryDeletedLink(&link)) {
            const u64 id = link.Get();
            if (pin_kind(id) == kRawWire && nodes.empty()) {
                ed::RejectDeletedItem();
                ws().flash = "A stock data wire is the game's own and cannot be deleted.";
                continue;
            }
            if (!ed::AcceptDeletedItem() || !nodes.empty()) continue;
            const AuthoredGraph& base = unlink ? *unlink->graph : g;
            if (pin_kind(id) == kPlays) {
                u32 k = 0;
                for (const script::PlayLink& p : base.plays) {
                    if (p.from == pin_node(id) && k++ == pin_index(id)) take(script::disconnect_play(base, p.from, p.to));
                }
            } else if (pin_kind(id) == kRerouteIn) {
                const auto r = reroute_item(id);
                if (!r) continue;
                const script::GraphReroute& bend = g.reroutes[c.reroutes[*r]];
                take(bend.in_port.empty() ? script::disconnect_exec(base, bend.from, bend.exit)
                                          : script::disconnect_port(base, bend.to, bend.in_port));
            } else if (pin_kind(id) == kRawIn) {
                const auto at = c.node_at.find(pin_node(id));
                if (at == c.node_at.end() || at->second >= g.nodes.size() || pin_index(id) >= c.raw_in[at->second].size()) continue;
                take(script::disconnect_port(base, pin_node(id), c.raw_in[at->second][pin_index(id)]));
            } else if (pin_kind(id) == kDataIn) {
                take(script::disconnect_port(base, pin_node(id), port_name(base, id)));
            } else {
                take(script::disconnect_exec(base, pin_node(id), pin_index(id)));
            }
        }
        if (!nodes.empty()) commit(s, script::remove_nodes(g, nodes), nodes.size() == 1 ? "Delete node" : "Delete nodes");
        else if (unlink) commit(s, std::move(*unlink), "Disconnect");
    }
    ed::EndDelete();
}

// Positions: the model is the truth. A position the model changed (undo, a new node) is pushed to the
// canvas; a drag the canvas finished is committed as one move per node.
void sync_positions(const AuthoredGraph& g) {
    Workspace& w = ws();
    const auto push = [&](u32 id, float x, float y) {
        const auto it = w.placed.find(id);
        if (it == w.placed.end() || it->second.x != x || it->second.y != y) {
            ed::SetNodePosition(ed::NodeId(id), ImVec2(x, y));
            w.placed[id] = ImVec2(x, y);
        }
    };
    for (const script::GraphNode& n : g.nodes) push(n.id, n.x, n.y);
    for (const script::GraphComment& c : g.comments) push(c.id, c.x, c.y);
    for (const script::GraphReroute& r : g.reroutes) push(r.id, r.x, r.y);
    if (w.placed.size() == g.nodes.size() + g.comments.size() + g.reroutes.size()) return;
    // The canvas forgets a deleted node. Forget it here too, so undo pushes its position again.
    std::set<u32> ids;
    for (const script::GraphNode& n : g.nodes) ids.insert(n.id);
    for (const script::GraphComment& c : g.comments) ids.insert(c.id);
    for (const script::GraphReroute& r : g.reroutes) ids.insert(r.id);
    std::erase_if(w.placed, [&](const auto& entry) { return !ids.contains(entry.first); });
}

// A comment holds the nodes whose top-left lies in its box: its title line and the group area under it.
bool in_comment(const script::GraphComment& c, const script::GraphNode& n) {
    constexpr float kTitle = 48.0f;
    return n.x >= c.x && n.y >= c.y && n.x < c.x + c.w && n.y < c.y + kTitle + c.h;
}

void commit_moves(Shell& s, const AuthoredGraph& g) {
    Workspace& w = ws();
    if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) return;
    AuthoredGraph moved = g;
    bool any = false;
    for (auto& [id, placed] : w.placed) {
        const ImVec2 now = ed::GetNodePosition(ed::NodeId(id));
        if (std::abs(now.x - placed.x) < 1.0f && std::abs(now.y - placed.y) < 1.0f) continue;   // ed rounds a position down
        Edit e = script::move_node(moved, id, now.x, now.y);
        if (!e.graph) continue;
        moved = std::move(*e.graph);
        // the nodes a collapsed comment hides are not drawn, so the editor's group drag cannot carry them
        const auto folded = std::find_if(g.comments.begin(), g.comments.end(), [&](const script::GraphComment& c) { return c.id == id; });
        if (folded != g.comments.end() && folded->collapsed) {
            const float dx = now.x - folded->x, dy = now.y - folded->y;
            for (std::size_t i = 0; i < g.nodes.size(); ++i) {
                if (!in_comment(*folded, g.nodes[i])) continue;
                const auto drawn = w.placed.find(g.nodes[i].id);
                const ImVec2 seen = ed::GetNodePosition(ed::NodeId(g.nodes[i].id));
                if (drawn != w.placed.end() && (seen.x != drawn->second.x || seen.y != drawn->second.y)) continue;   // the editor carried it
                moved.nodes[i].x += dx;
                moved.nodes[i].y += dy;
            }
        }
        placed = now;
        any = true;
    }
    if (any) commit(s, {std::move(moved), {}}, "Move nodes", CommandId{0x5337'0000'0000'0000ull + ++w.drag_key});
}

// The right column of typed node `n`: its exits, a Play Timeline's plays pin, then its data outputs.
void typed_out_rows(const script::GraphNode& n, const std::vector<script::CatalogPort>& ports, std::vector<Workspace::OutRow>& rows) {
    const NodeTypeInfo* e = catalog()->find(n.type);
    if (e == nullptr) return;
    if (!n.clip) {
        const std::vector<script::CatalogExit>& exits = script::node_exits(n, *e);
        for (const script::CatalogExit& x : exits) {
            const bool  in_words = g_page.on && e->role != script::NodeRole::Switch && exits.size() > 1;
            std::string label = in_words ? exit_label(*e, x.name_hash) : std::string();
            if (label.empty()) {
                if (e->role == script::NodeRole::Branch) label = script::branch_exit_label(x);
                else if (e->role == script::NodeRole::Switch) label = switch_exit_label(n, x);
                else if (exits.size() > 1) label = "exit " + std::to_string(x.ordinal);
            }
            rows.push_back({pin_id(n.id, kExecOut, x.ordinal), std::move(label), PinShape::Flow, kFlowColour});
        }
    }
    if (e->role == script::NodeRole::PlayTimeline) rows.push_back({pin_id(n.id, kPlays, 0), "plays", PinShape::Flow, kClipColour});
    for (u32 k = 0; k < ports.size(); ++k) {
        if (ports[k].output) rows.push_back({pin_id(n.id, kDataOut, k), std::string(port_label(*e, ports[k].name)), data_shape(ports[k].type), pin_colour(ports[k].type)});
    }
}

// The pin a stock data wire leaves item `i` (node `n`) by: a typed output of that name, else a stock output row, added
// on first use.
u64 stock_source_pin(Workspace::Canvas& c, const script::GraphNode& n, std::size_t i, const std::string& port) {
    if (!n.raw) {
        if (const auto k = port_in(c.ports[i], port, true)) return pin_id(n.id, kDataOut, *k);
    }
    u32 count = 0;
    for (const Workspace::OutRow& row : c.outs[i]) {
        if (pin_kind(row.pin) != kRawOut) continue;
        if (row.label == port) return row.pin;
        ++count;
    }
    const u64 pin = pin_id(n.id, kRawOut, count);
    c.outs[i].push_back({pin, port, PinShape::Circle, kStockDataColour});
    return pin;
}

u64 stock_input_pin(Workspace::Canvas& c, const script::GraphNode& n, std::size_t i, const std::string& port) {
    std::vector<std::string>& names = c.raw_in[i];
    for (u32 k = 0; k < names.size(); ++k) {
        if (names[k] == port) return pin_id(n.id, kRawIn, k);
    }
    names.push_back(port);
    return pin_id(n.id, kRawIn, static_cast<u32>(names.size() - 1));
}

Workspace::Canvas& canvas_for(const std::shared_ptr<const AuthoredGraph>& graph) {
    Workspace::Canvas& c = ws().canvas;
    const float font = ImGui::GetFontSize();
    if (c.graph == graph && c.font == font) return c;
    c.graph = graph;
    c.font = font;
    const AuthoredGraph& g = *graph;
    const std::size_t count = g.nodes.size();
    c.ids.clear();
    c.node_at.clear();
    c.node_at.reserve(count + g.reroutes.size());
    c.reroutes.clear();
    c.reroute_colour.clear();
    c.reroute_from.clear();
    c.reroute_to.clear();
    c.ports.assign(count, {});
    c.outs.assign(count, {});
    c.header_exit.assign(count, 0);
    c.raw_in.assign(count, {});
    c.read_at.clear();
    c.wired.clear();
    c.segments.clear();
    c.raw_wires = 0;

    c.hidden.assign(count, 0);
    c.folded.assign(g.comments.size(), 0);
    for (std::size_t k = 0; k < g.comments.size(); ++k) {
        if (!g.comments[k].collapsed) continue;
        for (std::size_t i = 0; i < count; ++i) {
            if (!in_comment(g.comments[k], g.nodes[i])) continue;
            c.hidden[i] = 1;
            ++c.folded[k];
        }
    }

    std::unordered_map<u64, u32> lifted;   // a stock-kept node's game id -> its item
    for (u32 i = 0; i < count; ++i) {
        const script::GraphNode& n = g.nodes[i];
        c.ids.push_back(n.id);
        c.node_at.emplace(n.id, i);
        if (!n.raw) {
            c.ports[i] = script::node_ports(g, *catalog(), n.id);
            typed_out_rows(n, c.ports[i], c.outs[i]);
            continue;
        }
        lifted.emplace(n.raw->node.id.raw, i);
        const std::size_t exits = n.raw->exits.size();
        for (u32 k = 0; k < exits; ++k) {
            c.outs[i].push_back({pin_id(n.id, kExecOut, k), exits > 1 ? "exit " + std::to_string(k) : std::string(), PinShape::Flow, kFlowColour});
        }
    }
    const auto item_of = [&](u32 id) -> std::optional<u32> {
        const auto it = c.node_at.find(id);
        return it == c.node_at.end() ? std::nullopt : std::optional<u32>(it->second);
    };
    // The item a stock edge end names: a stock-kept node by its game id, a typed node by the slot-0 id lower() gives it.
    const auto stock_end = [&](auto id) -> std::optional<u32> {
        if (const auto it = lifted.find(id.raw); it != lifted.end()) return it->second;
        if (id.slot() != 0) return std::nullopt;
        return item_of(id.node_hash());
    };

    // Each wire's reroutes, in the order the graph lists them.
    std::vector<std::vector<u32>> exec_bends(g.links.size()), data_bends(g.data.size());
    if (!g.reroutes.empty()) {
        std::unordered_map<u64, u32> exec_at;
        for (u32 k = 0; k < g.links.size(); ++k) exec_at.emplace(u64{g.links[k].from} << 32 | g.links[k].exit, k);
        std::map<std::pair<u32, std::string_view>, u32> data_at;
        for (u32 k = 0; k < g.data.size(); ++k) data_at.emplace(std::pair<u32, std::string_view>{g.data[k].to, g.data[k].in_port}, k);
        for (u32 k = 0; k < g.reroutes.size(); ++k) {
            const script::GraphReroute& r = g.reroutes[k];
            if (r.in_port.empty()) {
                const auto it = exec_at.find(u64{r.from} << 32 | r.exit);
                if (it != exec_at.end() && g.links[it->second].to == r.to) exec_bends[it->second].push_back(k);
            } else {
                const auto it = data_at.find({r.to, r.in_port});
                if (it != data_at.end() && g.data[it->second].from == r.from) data_bends[it->second].push_back(k);
            }
        }
    }
    static const std::vector<u32> kStraight;
    // A wire from pin `from` on item a to pin `to` on item b, through `bends` in order. The last piece keeps the wire's
    // own link id; a piece ending at a reroute is named by that reroute's input pin.
    const auto add_wire = [&](u64 id, u64 from, u32 a, u64 to, u32 b, ImVec4 colour, float thickness, Workspace::WireKind kind,
                              u32 wire, const std::vector<u32>& bends) {
        c.wired.push_back(from);
        c.wired.push_back(to);
        u64 at_pin = from;
        u32 at_item = a;
        for (u32 k = 0; k < bends.size(); ++k) {
            const script::GraphReroute& r = g.reroutes[bends[k]];
            const u32 item = static_cast<u32>(c.ids.size());
            c.ids.push_back(r.id);
            c.node_at.emplace(r.id, item);
            c.reroutes.push_back(bends[k]);
            c.reroute_colour.push_back(colour);
            c.reroute_from.push_back(from);
            c.reroute_to.push_back(to);
            const u64 in = pin_id(r.id, kRerouteIn, 0);
            c.segments.push_back({in, at_pin, in, at_item, item, colour, thickness, kind, wire, k});
            at_pin = pin_id(r.id, kRerouteOut, 0);
            at_item = item;
        }
        c.segments.push_back({id, at_pin, to, at_item, b, colour, thickness, kind, wire, static_cast<u32>(bends.size())});
    };

    std::set<std::pair<u32, u32>> linked;   // (node, exit): exits a typed link draws
    for (u32 k = 0; k < g.links.size(); ++k) {
        const script::ExecLink& l = g.links[k];
        const auto a = item_of(l.from), b = item_of(l.to);
        if (!a || !b) continue;
        linked.emplace(l.from, l.exit);
        const u64 pin = pin_id(l.from, kExecOut, l.exit);
        add_wire(pin, pin, *a, pin_id(l.to, kExecIn, 0), *b, kFlowColour, kFlowWire, Workspace::WireKind::Exec, k, exec_bends[k]);
    }
    std::unordered_map<u32, u32> plays;   // node -> plays drawn so far, for each link's own id
    for (const script::PlayLink& p : g.plays) {
        const u32  slot = plays[p.from]++;
        const auto a = item_of(p.from), b = item_of(p.to);
        if (!a || !b) continue;
        add_wire(pin_id(p.from, kPlays, slot), pin_id(p.from, kPlays, 0), *a, pin_id(p.to, kExecIn, 0), *b, kClipColour, kFlowWire,
                 Workspace::WireKind::Other, 0, kStraight);
    }
    for (u32 k = 0; k < g.data.size(); ++k) {
        const script::DataLink& l = g.data[k];
        const auto a = item_of(l.from), b = item_of(l.to);
        if (!a || !b) continue;
        const script::GraphNode& src = g.nodes[*a];
        const script::GraphNode& dst = g.nodes[*b];
        u64    from = 0, to = 0;
        ImVec4 colour = kStockDataColour;
        if (dst.raw) {
            to = stock_input_pin(c, dst, *b, l.in_port);
        } else if (const auto in = port_in(c.ports[*b], l.in_port, false)) {
            to = pin_id(l.to, kDataIn, *in);
            colour = pin_colour(c.ports[*b][*in].type);
        }
        if (src.raw) from = stock_source_pin(c, src, *a, l.out_port);
        else if (const auto out = port_in(c.ports[*a], l.out_port, true)) from = pin_id(l.from, kDataOut, *out);
        if (from == 0 || to == 0) continue;   // Check names the broken wire
        add_wire(to, from, *a, to, *b, colour, kDataWire, Workspace::WireKind::Data, k, data_bends[k]);
    }
    for (u32 k = 0; k < g.reads.size(); ++k) {
        const auto b = item_of(g.reads[k].node);
        if (!b) continue;
        if (const auto in = port_in(c.ports[*b], g.reads[k].port, false)) {
            const u64 pin = pin_id(g.reads[k].node, kDataIn, *in);
            c.read_at.emplace_back(pin, k);
            c.wired.push_back(pin);
        }
    }
    std::sort(c.read_at.begin(), c.read_at.end());
    for (u32 i = 0; i < count; ++i) {
        const script::GraphNode& n = g.nodes[i];
        if (!n.raw) continue;
        for (u32 k = 0; k < n.raw->exits.size(); ++k) {
            const auto to = lifted.find(n.raw->exits[k].to.raw);
            if (to == lifted.end() || linked.contains({n.id, k})) continue;
            const u64 pin = pin_id(n.id, kExecOut, k);
            add_wire(pin, pin, i, pin_id(g.nodes[to->second].id, kExecIn, 0), to->second, kFlowColour, kFlowWire,
                     Workspace::WireKind::Other, 0, kStraight);
        }
        for (u32 k = 0; k < n.raw->data_in.size(); ++k) {
            const auto& edge = n.raw->data_in[k];
            const auto src = stock_end(edge.src.node);
            if (!src) continue;
            const u64 from = stock_source_pin(c, g.nodes[*src], *src, edge.src.port);
            add_wire(pin_id(n.id, kRawWire, k), from, *src, stock_input_pin(c, n, i, edge.dst.port), i, kStockDataColour, kDataWire,
                     Workspace::WireKind::Other, 0, kStraight);
            ++c.raw_wires;
        }
    }

    const float gap = ImGui::GetStyle().ItemInnerSpacing.x;
    const float icon = ImGui::GetTextLineHeight();
    for (u32 i = 0; i < count; ++i) {
        u32 flows = 0;
        for (Workspace::OutRow& row : c.outs[i]) {
            row.width = icon + (row.label.empty() ? 0.0f : ImGui::CalcTextSize(row.label.c_str()).x + gap);
            flows += row.shape == PinShape::Flow;
        }
        c.header_exit[i] = flows == 1 && !c.outs[i].empty() && pin_kind(c.outs[i][0].pin) == kExecOut;
    }
    std::sort(c.wired.begin(), c.wired.end());
    c.wired.erase(std::unique(c.wired.begin(), c.wired.end()), c.wired.end());
    c.routes.clear();
    c.pins.moved = true;
    return c;
}

// Marks the items to submit this frame: those in the view, both ends of any wire piece whose span crosses it, the
// selection (so a delete or drag sees every selected node) and a node about to be framed. An item never measured is
// drawn once.
void mark_live(Workspace::Canvas& c, ImVec2 lo, ImVec2 hi) {
    const std::size_t count = c.ids.size();
    c.live.assign(count, mutant(graph_probe::Mutant::NoCull) || g_draw_all ? 1 : 0);
    c.rects.resize(count);
    c.measured.resize(count);
    constexpr float kMargin = 200.0f;   // canvas units, so a node sliding in is already drawn
    lo = {lo.x - kMargin, lo.y - kMargin};
    hi = {hi.x + kMargin, hi.y + kMargin};
    const auto overlaps = [&](const ImRect& r) { return r.Min.x <= hi.x && r.Max.x >= lo.x && r.Min.y <= hi.y && r.Max.y >= lo.y; };
    for (std::size_t i = 0; i < count; ++i) {
        const ed::NodeId id(c.ids[i]);
        const ImVec2     at = ed::GetNodePosition(id);
        const ImVec2     size = ed::GetNodeSize(id);
        if (at.x == FLT_MAX || size.x <= 0.0f) {
            c.rects[i] = ImRect(lo, hi);
            c.live[i] = 1;
            c.measured[i] = 0;
            continue;
        }
        const ImRect drawn(at, ImVec2(at.x + size.x, at.y + size.y));
        const ImRect& was = c.rects[i];
        if (!c.measured[i] || drawn.Min.x != was.Min.x || drawn.Min.y != was.Min.y || drawn.Max.x != was.Max.x || drawn.Max.y != was.Max.y) {
            c.pins.moved = true;
        }
        c.measured[i] = 1;
        c.rects[i] = drawn;
        if (overlaps(c.rects[i])) c.live[i] = 1;
    }
    for (const Workspace::Segment& sg : c.segments) {
        if (c.live[sg.a] && c.live[sg.b]) continue;
        const ImRect& ra = c.rects[sg.a];
        const ImRect& rb = c.rects[sg.b];
        if (overlaps(ImRect(ImMin(ra.Min, rb.Min), ImMax(ra.Max, rb.Max)))) c.live[sg.a] = c.live[sg.b] = 1;
    }
    const auto keep = [&](u32 node) {
        if (const auto it = c.node_at.find(node); it != c.node_at.end()) c.live[it->second] = 1;
    };
    const int selected = ed::GetSelectedObjectCount();
    c.selected.resize(static_cast<std::size_t>(std::max(selected, 0)));
    c.selection.clear();
    if (selected > 0) {
        const int nodes = ed::GetSelectedNodes(c.selected.data(), selected);
        c.selected.resize(static_cast<std::size_t>(nodes));
        for (const ed::NodeId id : c.selected) {
            const u32 node = static_cast<u32>(id.Get());
            if (const auto it = c.node_at.find(node); it != c.node_at.end() && it->second < c.hidden.size()) c.selection.push_back(node);
            keep(node);
        }
    }
    for (std::size_t i = 0; i < c.hidden.size(); ++i) {
        if (c.hidden[i] && c.ids[i] != ws().queued_focus) c.live[i] = 0;
    }
    keep(ws().queued_focus);
}

bool contains_folded(std::string_view text, std::string_view needle) {
    const auto fold = [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
    };
    return std::search(text.begin(), text.end(), needle.begin(), needle.end(), fold) != text.end();
}

bool bits_match(u64 bits, std::string_view needle) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "%llu", static_cast<unsigned long long>(bits));
    if (contains_folded(buf, needle)) return true;
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(bits));
    return contains_folded(buf, needle);
}

bool literal_matches(const Literal& lit, std::string_view needle) {
    if (lit.type == PinType::Text || lit.type == PinType::FixedText) return contains_folded(lit.text, needle);
    char buf[32];
    switch (lit.type) {
    case PinType::Real:
        std::snprintf(buf, sizeof buf, "%g", static_cast<double>(std::bit_cast<float>(static_cast<u32>(lit.bits))));
        return contains_folded(buf, needle);
    case PinType::Int:
        std::snprintf(buf, sizeof buf, "%lld", static_cast<long long>(lit.bits));
        return contains_folded(buf, needle);
    case PinType::Bool: return contains_folded(lit.bits != 0 ? "true" : "false", needle);
    case PinType::Symbol:
    case PinType::SoundSymbol:
        if (const RoundEndRequest* known = round_end_request(lit.bits); known != nullptr && contains_folded(known->name, needle)) return true;
        return bits_match(lit.bits, needle);
    default: return bits_match(lit.bits, needle);
    }
}

// A node matches by its title, its type, the variable it binds, or any value set on it.
bool node_matches(const script::GraphNode& n, std::string_view needle) {
    if (contains_folded(n.type, needle) || contains_folded(n.variable, needle)) return true;
    if (const NodeTypeInfo* e = catalog()->find(n.type); e != nullptr && contains_folded(e->friendly, needle)) return true;
    for (const auto& [port, lit] : n.literals) {
        if (literal_matches(lit, needle)) return true;
    }
    if (!n.raw) return false;
    if (contains_folded(n.raw->node.type_class, needle)) return true;
    return std::any_of(n.raw->literals.begin(), n.raw->literals.end(), [&](const auto& lit) { return bits_match(lit.value.bits, needle); });
}

void refresh_find(const AuthoredGraph& g) {
    Workspace::Find& f = ws().find;
    if (f.graph == &g && f.matched == f.query) return;
    f.graph = &g;
    f.matched = f.query;
    f.hits.clear();
    f.hit.assign(g.nodes.size(), 0);
    f.at = -1;
    if (f.matched.empty()) return;
    for (std::size_t i = 0; i < g.nodes.size(); ++i) {
        if (!node_matches(g.nodes[i], f.matched)) continue;
        f.hits.push_back(g.nodes[i].id);
        f.hit[i] = 1;
    }
}

// Selects and frames the next (dir 1) or previous (-1) hit.
void step_find(int dir) {
    Workspace&       w = ws();
    Workspace::Find& f = w.find;
    if (f.hits.empty()) return;
    const int count = static_cast<int>(f.hits.size());
    f.at = f.at < 0 ? (dir > 0 ? 0 : count - 1) : ((f.at + dir) % count + count) % count;
    w.focus_target = f.hits[static_cast<std::size_t>(f.at)];
    if (!mutant(graph_probe::Mutant::FindNoFrame)) w.queued_focus = w.focus_target;
}

void draw_find_bar(const AuthoredGraph& g) {
    Workspace::Find& f = ws().find;
    if (f.focus_input) {
        ImGui::SetKeyboardFocusHere();
        f.focus_input = false;
    }
    ImGui::SetNextItemWidth(px(240));
    const bool entered = kit::InputTextWithHint(kit::label("##find"), "Find a node by name, type or value", f.query, sizeof f.query,
                                                  ImGuiInputTextFlags_EnterReturnsTrue);
    refresh_find(g);
    ImGui::SameLine();
    if (f.matched.empty()) kit::TextDisabled("Enter: next   Shift+Enter: previous");
    else if (f.hits.empty()) kit::TextColored(to_vec4(tok::warn), "No node matches");
    else if (f.at < 0) kit::Text(kit::format("%d found", static_cast<int>(f.hits.size())));
    else kit::Text(kit::format("%d of %d", f.at + 1, static_cast<int>(f.hits.size())));
    int step = 0;
    ImGui::SameLine();
    if (kit::IconButton("Previous match##find_prev", ICON_LC_CHEVRON_UP)) step = -1;
    ImGui::SameLine();
    if (kit::IconButton("Next match##find_next", ICON_LC_CHEVRON_DOWN)) step = 1;
    ImGui::SameLine();
    if (kit::IconButton("Close the find bar##find_close", ICON_LC_X)) f.open = false;
    if (entered) {
        step = ImGui::GetIO().KeyShift ? -1 : 1;
        f.focus_input = true;   // Enter ends the edit; keep typing or keep pressing Enter
    }
    if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) {
        if (ImGui::IsKeyPressed(ImGuiKey_F3, false)) step = ImGui::GetIO().KeyShift ? -1 : 1;
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) f.open = false;
    }
    if (step != 0) step_find(step);
}

// The open map among all maps this and any other editor window has had open.
std::string open_map_mark(Shell& s) {
    static const auto started = std::chrono::system_clock::now().time_since_epoch().count();
    return std::to_string(started) + "." + std::to_string(s.session().generation());
}

// Ctrl+X/C/V/D on the canvas (the library's shortcuts), or the same controls pressed by a selftest.
void handle_clipboard(Shell& s, const AuthoredGraph& g, const Workspace::Canvas& c) {
    Workspace& w = ws();
    enum class Op : u8 { None, Cut, Copy, Paste, Duplicate } op = Op::None;
    if (ed::BeginShortcut() && !ImGui::GetIO().WantTextInput) {
        if (ed::AcceptCut()) op = Op::Cut;
        else if (ed::AcceptCopy()) op = Op::Copy;
        else if (ed::AcceptPaste()) op = Op::Paste;
        else if (ed::AcceptDuplicate()) op = Op::Duplicate;
    }
    ed::EndShortcut();
    if (op == Op::None && !w.presses.empty()) {
        if (w.presses.erase("Cut") > 0) op = Op::Cut;
        else if (w.presses.erase("Copy") > 0) op = Op::Copy;
        else if (w.presses.erase("Paste") > 0) op = Op::Paste;
        else if (w.presses.erase("Duplicate") > 0) op = Op::Duplicate;
    }
    if (op == Op::None) return;
    if (op == Op::Paste) {
        const char* text = g_private_clip ? w.clip_text.c_str() : ImGui::GetClipboardText();
        const auto  clip = script::parse_clipboard(text != nullptr ? text : "", open_map_mark(s), agent::lookup_in(s.controller.document()));
        if (!clip.has_value()) {
            w.flash = "The clipboard holds no graph nodes to paste.";
            return;
        }
        // N2: nodes from a stock script carry its mark into this graph, in the paste's own undo step.
        const std::optional<model::DerivedMark> mark =
            script::paste_mark(clip.value(), w.current, g, script::graph_marked(s.controller.document(), w.current));
        ed::Suspend();   // the mouse and the window in screen units
        const ImVec2 window = ImGui::GetWindowPos(), size = ImGui::GetWindowSize();
        const ImVec2 at = ImGui::IsMousePosValid() ? ed::ScreenToCanvas(ImGui::GetMousePos())
                                                   : ed::ScreenToCanvas({window.x + size.x * 0.5f, window.y + size.y * 0.5f});
        ed::Resume();
        std::vector<u32> added;
        if (!commit(s, script::paste_nodes(g, clip.value().graph, at.x, at.y, &added), "Paste nodes", CommandId{0}, mark)) return;
        w.select_after = std::move(added);
        if (!clip.value().unresolved.empty()) w.flash = "Pasted. " + pick_again(clip.value().unresolved);
        return;
    }
    std::vector<u32> ids;
    ids.reserve(c.selected.size());
    for (const ed::NodeId id : c.selected) ids.push_back(static_cast<u32>(id.Get()));
    AuthoredGraph clip = script::copy_nodes(g, ids);
    script::name_event_literals(clip, s.session().project_events());
    if (clip.nodes.empty() && clip.comments.empty()) {
        if (!ids.empty()) w.flash = "Stock-kept nodes cannot be copied: their ids are the game's own.";
        return;
    }
    if (op == Op::Duplicate) {
        if (mutant(graph_probe::Mutant::DuplicateNoop)) return;
        float left = FLT_MAX, top = FLT_MAX;
        for (const script::GraphNode& n : clip.nodes) {
            left = std::min(left, n.x);
            top = std::min(top, n.y);
        }
        for (const script::GraphComment& cm : clip.comments) {
            left = std::min(left, cm.x);
            top = std::min(top, cm.y);
        }
        std::vector<u32> added;
        if (commit(s, script::paste_nodes(g, clip, left + 40.0f, top + 40.0f, &added), "Duplicate nodes")) w.select_after = std::move(added);
        return;
    }
    const bool from_stock = !script::graph_share_refusal(g, {}, script::StockCheck{{}, script::graph_marked(s.controller.document(), w.current)}).empty();
    w.clip_text = script::clipboard_text(clip, from_stock ? std::optional<std::string>(w.current) : std::nullopt, open_map_mark(s),
                                         agent::names_in(s.controller.document()));
    if (!g_private_clip) ImGui::SetClipboardText(w.clip_text.c_str());
    if (op != Op::Cut) return;
    std::vector<u32> copied;
    for (const script::GraphNode& n : clip.nodes) copied.push_back(n.id);
    for (const script::GraphComment& cm : clip.comments) copied.push_back(cm.id);
    commit(s, script::remove_nodes(g, copied), "Cut nodes");
}

// Double-clicking an exec or data wire drops a reroute on it under the mouse.
void add_reroute_on_double_click(Shell& s, const AuthoredGraph& g, const Workspace::Canvas& c) {
    u64 clicked = ed::GetDoubleClickedLink().Get();
    if (clicked == 0 && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) clicked = c.wires.hovered();
    if (clicked == 0) return;
    const auto sg = std::find_if(c.segments.begin(), c.segments.end(), [&](const Workspace::Segment& x) { return x.id == clicked; });
    if (sg == c.segments.end() || sg->kind == Workspace::WireKind::Other) return;
    ed::Suspend();
    const ImVec2 at = ed::ScreenToCanvas(ImGui::GetMousePos());
    ed::Resume();
    constexpr float     kHalf = kRerouteDot * 0.5f + kReroutePad;
    script::GraphReroute r;
    r.x = at.x - kHalf;
    r.y = at.y - kHalf;
    if (sg->kind == Workspace::WireKind::Exec) {
        const script::ExecLink& l = g.links[sg->wire];
        r.from = l.from;
        r.exit = l.exit;
        r.to = l.to;
    } else {
        const script::DataLink& l = g.data[sg->wire];
        r.from = l.from;
        r.to = l.to;
        r.in_port = l.in_port;
    }
    commit(s, script::add_reroute(g, std::move(r), sg->before), "Add reroute");
}

// Routes every wire piece around the drawn node boxes. Runs when a box, a pin or the wiring moved; a still frame
// reuses the routes.
void refresh_routes(const AuthoredGraph& g, Workspace::Canvas& c) {
    if (!c.pins.moved && c.routes.size() == c.segments.size()) return;
    c.pins.moved = false;
    const std::size_t nodes = g.nodes.size();
    std::vector<u32>  box_of(c.ids.size(), script::kNoRouteBox);
    std::vector<script::RouteBox> boxes;
    boxes.reserve(nodes);
    for (std::size_t i = 0; i < nodes; ++i) {
        if (!c.measured[i] || c.hidden[i]) continue;
        const ImRect& r = c.rects[i];
        const ImVec2  mid = r.GetCenter();
        u32   lane = script::kAnyLane;
        float smallest = FLT_MAX;
        for (u32 k = 0; k < g.comments.size(); ++k) {
            const script::GraphComment& f = g.comments[k];
            if (mid.x >= f.x && mid.x <= f.x + f.w && mid.y >= f.y && mid.y <= f.y + f.h && f.w * f.h < smallest) {
                smallest = f.w * f.h;
                lane = k;
            }
        }
        box_of[i] = static_cast<u32>(boxes.size());
        boxes.push_back({r.Min.x, r.Min.y, r.Max.x, r.Max.y, lane});
    }
    const auto end_at = [&](u64 pin, u32 item, bool output) {
        if (const auto it = c.pins.at.find(pin); it != c.pins.at.end()) return script::Vec2{it->second.x, it->second.y};
        const ImRect& r = c.rects[item];
        if (item >= nodes) return script::Vec2{(r.Min.x + r.Max.x) * 0.5f, (r.Min.y + r.Max.y) * 0.5f};
        return script::Vec2{output ? r.Max.x : r.Min.x, (r.Min.y + r.Max.y) * 0.5f};
    };
    std::vector<script::RouteRequest> requests;
    requests.reserve(c.segments.size());
    for (const Workspace::Segment& sg : c.segments) {
        requests.push_back({end_at(sg.from, sg.a, true), end_at(sg.to, sg.b, false), box_of[sg.a], box_of[sg.b]});
    }
    c.routes = routes_apart(boxes, requests);
}

float distance_sq_to_segment(ImVec2 p, ImVec2 a, ImVec2 b) {
    const float dx = b.x - a.x, dy = b.y - a.y;
    const float len = dx * dx + dy * dy;
    const float t = len > 0.0f ? std::clamp(((p.x - a.x) * dx + (p.y - a.y) * dy) / len, 0.0f, 1.0f) : 0.0f;
    const float ex = a.x + t * dx - p.x, ey = a.y + t * dy - p.y;
    return ex * ex + ey * ey;
}

void draw_wires(const AuthoredGraph& g, Workspace::Canvas& c, int& links_drawn, int& stock_wires) {
    refresh_routes(g, c);
    c.wires.begin();
    for (std::size_t k = 0; k < c.segments.size(); ++k) {
        const Workspace::Segment& sg = c.segments[k];
        if (!c.live[sg.a] || !c.live[sg.b]) continue;
        const bool stock = pin_kind(sg.id) == kRawWire;
        if (stock && mutant(graph_probe::Mutant::NoRawData)) continue;
        c.wires.draw(sg.id, sg.from, sg.to, c.routes[k], sg.colour, sg.thickness);
        ++links_drawn;
        stock_wires += stock;
    }
    c.wires.end();
}

// The canvas's editor, the checks and the background build for the current graph. False, after saying why, without the
// node catalogue.
bool prepare_graph(Shell& s) {
    Workspace& w = ws();
    if (catalog() == nullptr) {
        kit::TextColored(to_vec4(tok::error), kit::format("%s", w.catalog_error.c_str()));
        return false;
    }
    if (w.editor == nullptr) {
        ed::Config config;
        config.SettingsFile = nullptr;
        w.editor = ed::CreateEditor(&config);
    }
    const auto edited = current_graph();
    w.page_frame = ImGui::GetFrameCount();
    tick_prebuild(s, edited);
    if (edited && edited.get() != w.checked_graph) run_check(s.controller.document(), false);
    take_starter_presses(s);
    take_action_presses(s);
    refresh_chrome(s);
    return true;
}

void draw_canvas(Shell& s, const std::shared_ptr<const AuthoredGraph>& graph);

void draw_graph(Shell& s) {
    Workspace& w = ws();
    sync_level(s);
    if (draw_stock_view(s) || !prepare_graph(s)) return;
    if (!new_frame() || ui_mode(s) != UiMode::Script) draw_toolbar(s);
    draw_status_lines();
    const auto graph = current_graph();
    if (!graph) {
        if (!w.queued_add.empty()) w.flash = "Create a graph with New first, then add " + w.queued_add + ".";
        if (!w.queued_pattern.empty()) w.flash = "Create a graph with New first, then insert the pattern.";
        w.queued_add.clear();
        w.queued_fields.clear();
        w.queued_pattern.clear();
        kit::TextDisabled("Create a graph with New, add nodes with right-click or Tab, then attach it to an object.");
        return;
    }
    if (w.laid_out.insert(w.current).second && script::needs_layout(*graph)) {
        commit(s, {arranged(*graph), {}}, "Auto-arrange");
        return;
    }
    const bool details_shown = w.details_frame >= ImGui::GetFrameCount() - 1 && !mutant(graph_probe::Mutant::DoubleSidebar);
    if (!details_shown) {
        ImGui::BeginChild("##side", {px(240), 0}, ImGuiChildFlags_ResizeX | ImGuiChildFlags_Borders);
        draw_details_body(s);
        if (g_counting) ++g_counters.sidebar_bodies;
        ImGui::EndChild();
        ImGui::SameLine();
    }
    draw_canvas(s, graph);
}

// Everything in view, never larger than its own size: one step alone doesn't fill the window.
void fit_canvas(const AuthoredGraph& g, const Workspace::Canvas& c, ImVec2 view) {
    ImRect all(FLT_MAX, FLT_MAX, -FLT_MAX, -FLT_MAX);
    for (std::size_t i = 0; i < std::min(g.nodes.size(), c.rects.size()); ++i) all.Add(c.rects[i]);
    for (const script::GraphComment& box : g.comments) all.Add(ImRect(box.x, box.y, box.x + box.w, box.y + box.h));
    const ImVec2 size = all.GetSize();
    if (all.IsInverted() || size.x > view.x * 0.9f || size.y > view.y * 0.9f) return ed::NavigateToContent(0.0f);
    open_canvas_at(all.GetCenter().x - view.x * 0.5f + 40.0f, all.GetCenter().y - view.y * 0.5f + 60.0f, view.x, view.y);
}

void draw_canvas(Shell& s, const std::shared_ptr<const AuthoredGraph>& graph) {
    Workspace& w = ws();
    if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) {
        w.focus_frame = ImGui::GetFrameCount();
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_F)) {
            w.find.open = true;
            w.find.focus_input = true;
        }
    }
    Workspace::Canvas& c = canvas_for(graph);
    g_hide_unwired = graph_view_hide_unwired(w.current);
    if (c.hide_unwired != g_hide_unwired) {
        c.hide_unwired = g_hide_unwired;
        c.pins.moved = true;
    }
    ImGui::BeginGroup();
    if (w.find.open) draw_find_bar(*graph);
    const ImVec2 view_at = ImGui::GetCursorScreenPos();
    const ImVec2 view_size = ImGui::GetContentRegionAvail();
    refresh_event_registry(s);
    ed::SetCurrentEditor(w.editor);
    style_node_canvas();
    ed::Begin("canvas");
    if (graph->nodes.empty() && graph->comments.empty()) {
        // In screen space over the canvas, so the canvas keeps its size and a dropped first node stays where it lands.
        ed::Suspend();
        ImGui::SetCursorScreenPos(view_at);
        kit::EmptyState(ICON_LC_WORKFLOW, "This graph is empty", "Drag a node onto it from the Node Library.");
        ed::Resume();
    }
    sync_positions(*graph);
    const ImVec2 view_lo = ed::ScreenToCanvas(view_at);
    const ImVec2 view_hi = ed::ScreenToCanvas(ImVec2(view_at.x + view_size.x, view_at.y + view_size.y));
    mark_live(c, view_lo, view_hi);
    if (g_counting && g_watch != 0) {
        if (const auto it = c.node_at.find(g_watch); it != c.node_at.end()) {
            const ImRect& r = c.rects[it->second];
            const bool    measured = ed::GetNodeSize(ed::NodeId(g_watch)).x > 0.0f;
            if (measured && r.Min.x <= view_hi.x && r.Max.x >= view_lo.x && r.Min.y <= view_hi.y && r.Max.y >= view_lo.y) ++g_counters.watch_visible;
        }
    }
    for (std::size_t k = 0; k < graph->comments.size(); ++k) draw_comment(s, *graph, graph->comments[k], c.folded[k]);
    const bool marking = w.find.open && w.find.graph == graph.get() && !w.find.hits.empty();
    int nodes_drawn = 0;
    for (std::size_t i = 0; i < graph->nodes.size(); ++i) {
        if (!c.live[i]) continue;
        const bool found = marking && w.find.hit[i];
        if (found) {
            ed::PushStyleColor(ed::StyleColor_NodeBorder, to_vec4(tok::warn));
            ed::PushStyleVar(ed::StyleVar_NodeBorderWidth, 3.0f);
        }
        if (!mutant(graph_probe::Mutant::SkipBodies)) draw_node(s, *graph, graph->nodes[i], c, i);
        if (found) {
            ed::PopStyleVar();
            ed::PopStyleColor();
        }
        ++nodes_drawn;
    }
    for (std::size_t r = 0; r < c.reroutes.size(); ++r) {
        if (c.live[graph->nodes.size() + r]) draw_reroute(graph->reroutes[c.reroutes[r]], c.reroute_colour[r]);
    }
    if (!w.select_after.empty() && c.node_at.contains(w.select_after.front())) {
        ed::ClearSelection();
        for (const u32 id : w.select_after) ed::SelectNode(ed::NodeId(id), true);
        w.select_after.clear();
    }
    // ed drops a link whose pins were not submitted, so only wires between drawn items are sent.
    int links_drawn = 0;
    int stock_wires = 0;
    draw_wires(*graph, c, links_drawn, stock_wires);
    if (g_counting) {
        g_counters.nodes_total = static_cast<int>(graph->nodes.size());
        g_counters.nodes_drawn = nodes_drawn;
        g_counters.links_drawn = links_drawn;
        g_counters.stock_wires_total = c.raw_wires;
        g_counters.stock_wires_drawn = stock_wires;
    }
    if (g_recording) {
        for (std::size_t i = 0; i < graph->nodes.size(); ++i) {
            if (!c.live[i]) continue;
            graph_probe::PinSide& side = g_pin_sides[c.ids[i]];
            side.node = c.ids[i];
            side.left = c.rects[i].Min.x;
            side.right = c.rects[i].Max.x;
        }
    }
    handle_create_and_delete(s, *graph, c);
    handle_clipboard(s, *graph, c);
    add_reroute_on_double_click(s, *graph, c);
    ed::Suspend();
    if (ed::ShowBackgroundContextMenu() ||
        (ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows) && ImGui::IsKeyPressed(ImGuiKey_Tab, false))) {
        w.add_at = ed::ScreenToCanvas(ImGui::GetMousePos());
        w.open_add = true;
        w.drag.reset();
    } else if (w.presses.erase("Add node") > 0) {
        w.add_at = g_page.on ? ed::ScreenToCanvas({view_at.x + view_size.x * 0.5f, view_at.y + view_size.y * 0.5f}) : ImVec2(0.0f, 200.0f);
        w.open_add = true;
        w.drag.reset();
    }
    ed::NodeId menu_node;
    if (ed::ShowNodeContextMenu(&menu_node)) {
        g_refs.menu_node = static_cast<u32>(menu_node.Get());
        if (!ed::IsNodeSelected(menu_node)) ed::SelectNode(menu_node);   // the menu's edits work on the selection
        ImGui::OpenPopup("##node_menu");
    }
    if (ImGui::BeginPopup("##node_menu")) {
        if (kit::MenuItem(kit::label("Copy"), kit::opt_text("Ctrl+C"))) w.presses.insert("Copy");
        if (kit::MenuItem(kit::label("Cut"), kit::opt_text("Ctrl+X"))) w.presses.insert("Cut");
        if (kit::MenuItem(kit::label("Paste"), kit::opt_text("Ctrl+V"))) w.presses.insert("Paste");
        if (kit::MenuItem(kit::label("Duplicate"), kit::opt_text("Ctrl+D"))) w.presses.insert("Duplicate");
        if (kit::MenuItem(kit::label("Delete"), kit::opt_text("Del"))) {
            for (const ed::NodeId id : c.selected) ed::DeleteNode(id);
        }
        ImGui::Separator();
        if (kit::MenuItem(kit::label("Find references"))) find_references(s, *graph, g_refs.menu_node);
        if (ImGui::IsItemHovered()) kit::SetTooltip("Every graph that sends or hears this node's event, uses its variable, or has nodes like it.");
        kit::BeginDisabled(w.canvas.selection.size() < 2, "why.graph.arrange_needs_two");
        if (kit::MenuItem(kit::label("Arrange selection"))) run_action(s, GraphAction::AutoLayout);
        kit::EndDisabled();
        if (w.canvas.selection.size() < 2 && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            kit::SetTooltip("Select two or more nodes first.");
        draw_align_items(s);
        const graph_hooks::PanelAccess access = panel_access(s, *graph);
        graph_hooks::node_menu(access, g_refs.menu_node);
        if (w.canvas.selection.size() >= 2) graph_hooks::selection_menu(access);
        ImGui::EndPopup();
    }
    ed::LinkId menu_link;
    if (ed::ShowLinkContextMenu(&menu_link)) {
        // a wire through reroutes is several pieces; each names its data wire by index
        const auto piece = std::ranges::find_if(c.segments, [&](const Workspace::Segment& sg) { return sg.id == menu_link.Get(); });
        if (piece != c.segments.end() && piece->kind == Workspace::WireKind::Data && piece->wire < graph->data.size()) {
            g_refs.menu_wire = graph->data[piece->wire];
            ImGui::OpenPopup("##wire_menu");
        }
    }
    if (ImGui::BeginPopup("##wire_menu")) {
        graph_hooks::wire_menu(panel_access(s, *graph), g_refs.menu_wire);
        ImGui::EndPopup();
    }
    const ImVec2 canvas_min = ImGui::GetWindowPos();
    const ImVec2 canvas_max{canvas_min.x + ImGui::GetWindowWidth(), canvas_min.y + ImGui::GetWindowHeight()};
    if (!w.queued_add.empty()) {
        const ImVec2 at = ed::ScreenToCanvas({(canvas_min.x + canvas_max.x) * 0.5f, (canvas_min.y + canvas_max.y) * 0.5f});
        const u32 id   = graph->next_id();
        Edit      made = script::add_node(*graph, *catalog(), w.queued_add, at.x, at.y);
        made = script::with_receiver(std::move(made), *catalog(), id);
        note_placed(made, w.queued_add);
        for (const PresetField& f : w.queued_fields) {
            if (!made.graph) break;
            made = script::set_literal(*made.graph, *catalog(), id, f.port, f.value);
        }
        commit(s, std::move(made), "Add " + w.queued_add);
        w.queued_add.clear();
        w.queued_fields.clear();
    }
    if (const script::StarterLibrary* library = starter_library(nullptr); library != nullptr && !w.queued_pattern.empty()) {
        const ImVec2 at = ed::ScreenToCanvas({(canvas_min.x + canvas_max.x) * 0.5f, (canvas_min.y + canvas_max.y) * 0.5f});
        const script::Starter* pattern = library->find_pattern(w.queued_pattern);
        const std::string family = graph_panel_gametype(s);
        script::PatternInsert ins = ui::gamemode::gated_pattern(*library, *catalog(), *graph, w.queued_pattern, family, w.queued_args, at.x, at.y);
        commit(s, std::move(ins.edit), "Insert pattern " + (pattern ? pattern->title : w.queued_pattern));
        w.queued_pattern.clear();
        w.queued_args.clear();
    }
    if (ImGui::BeginDragDropTargetCustom(ImRect(canvas_min, canvas_max), ImGui::GetID("##node_library_drop"))) {
        const auto over = current_graph();
        const bool taken = over && graph_hooks::canvas_drop(panel_access(s, *over), ed::ScreenToCanvas(ImGui::GetMousePos()), ImGui::GetIO().KeyAlt);
        if (const ImGuiPayload* payload = taken ? nullptr : ImGui::AcceptDragDropPayload(kNodeTypePayload)) {
            const std::string type(static_cast<const char*>(payload->Data), static_cast<std::size_t>(payload->DataSize));
            const ImVec2 at = ed::ScreenToCanvas(ImGui::GetMousePos());
            if (const auto now = current_graph()) {
                Edit made = script::with_receiver(script::add_node(*now, *catalog(), type, at.x, at.y), *catalog(), now->next_id());
                note_placed(made, type);
                commit(s, std::move(made), "Add " + type);
            }
        }
        ImGui::EndDragDropTarget();
    }
    if (const auto now = current_graph()) draw_add_popup(s, *now);
    if (const auto now = current_graph()) draw_symbol_popup(s, *now);
    ed::Resume();
    commit_moves(s, *graph);
    ed::End();
    g_hide_unwired = false;
    draw_minimap(w, c, *graph, view_at, view_size, view_lo, view_hi);
    if (w.queued_focus != 0) {
        ed::ClearSelection();
        ed::SelectNode(ed::NodeId(w.queued_focus));
        ed::NavigateToSelection();
        w.queued_focus = 0;
    } else if (std::exchange(g_page.fit, false)) {
        fit_canvas(*graph, c, view_size);
    } else if (std::exchange(g_page.at_start, false)) {
        if (const script::GraphNode* first = first_node(*graph)) open_canvas_at(first->x, first->y, view_size.x, view_size.y);
    }
    ImGui::EndGroup();
    ed::SetCurrentEditor(nullptr);
}

const PanelRegistration kGraphPanel{{
    .id = "graph",
    .title = "Graph",
    .icon = ICON_LC_WORKFLOW,
    .slot = DockSlot::Centre,
    .order = 5,
    .body = draw_graph,
    .edge_to_edge = true,
}};

const PanelRegistration kGraphDetailsPanel{{
    .id = "GraphDetails",
    .title = "Graph details",
    .icon = ICON_LC_PANEL_RIGHT,
    .slot = DockSlot::Right,
    .order = 1,
    .body = draw_graph_details,
    .modes = mode_bit(UiMode::Script),
    .focus_in = mode_bit(UiMode::Script),
    .frames = kNewFrame,
}};

const ModeToolbarRegistration kScriptToolbar{UiMode::Script, draw_script_tools};

}  // namespace

bool graph_canvas_owns_edit_keys() { return ws().focus_frame >= ImGui::GetFrameCount() - 1; }

ui::ScriptProvider graph_scripts_for_export(Shell& s) {
    sync_level(s);
    return ui::script_provider(ui::session_script_source(s.session(), ui::snapshot_graphs(*ws().store)));
}

GraphPanelView graph_panel_view() {
    const Workspace& w = ws();
    GraphPanelView view{w.current, w.attach_sentence, w.build_state, w.build_text, {}, w.presses.size(), w.flash};
    for (const script::GraphRefusal& r : w.issues) view.issues.push_back(r.code + ": " + r.message);
    return view;
}

void graph_panel_add_type(std::string type) { graph_panel_add_node(std::move(type), {}); }

void graph_panel_add_node(std::string type, std::vector<PresetField> fields) {
    ws().queued_add    = std::move(type);
    ws().queued_fields = std::move(fields);
    show_panel("graph");
}

void graph_panel_insert_pattern(std::string key, std::vector<script::StarterArg> args) {
    ws().queued_pattern = std::move(key);
    ws().queued_args    = std::move(args);
    show_panel("graph");
}

std::string graph_panel_gametype(Shell& s) {
    return g_family_from_preset ? std::string(rules_preset(s).gametype) : ui::gamemode::request_family(s.controller);
}

void graph_panel_show(const std::string& name) {
    Workspace& w = ws();
    w.current = name;
    w.placed.clear();
    graph_panel_close_stock();
}

void graph_panel_focus(const std::string& graph, u32 node) {
    graph_panel_show(graph);
    ws().queued_focus = node;
    ws().focus_target = node;
    show_panel("graph");
}

std::pair<std::string, u32> graph_panel_focus_target() { return {ws().current, ws().focus_target}; }

namespace graph_probe {
void count(bool on) {
    if (on) g_counters = {};
    g_counting = on;
}
const Counters& counters() { return g_counters; }
void            watch(u32 node) { g_watch = node; }
const char*     attached_chip() { return ws().chrome.attached_chip; }
void            set_mutant(Mutant m) { g_mutant = m; }
void            draw_all(bool on) { g_draw_all = on; }
void select(std::vector<u32> nodes) { ws().select_after = std::move(nodes); }
void find(const std::string& query) {
    Workspace::Find& f = ws().find;
    std::snprintf(f.query, sizeof f.query, "%s", query.c_str());
    f.open = !query.empty();
}
FindView find_view() { return {ws().find.hits.size(), ws().find.at}; }
void open_add(std::optional<script::DragPin> pin) {
    Workspace& w = ws();
    w.drag = std::move(pin);
    w.add_at = {0.0f, 200.0f};
    w.open_add = true;
}
const std::vector<u32>& add_rows() { return ws().add_rows; }
}  // namespace graph_probe

std::span<const std::string> node_recents() { return recents().types(); }

// appended (W2-F9a)
const script::StarterLibrary* graph_starter_library(std::string* error) { return starter_library(error); }

void reload_my_patterns() {
    if (script::StarterLibrary* library = mutable_starter_library(nullptr)) script::load_user_patterns(user_settings_file("patterns"), *library);
}

// ---- The Script page (graph_page.hpp)

namespace {

constexpr const char* kEmptyMap = "This map has nothing in it yet. Put an object in it first.";

// The label column of the shared fields, for a row whose value is not one of them.
void setting_label(const char* label) {
    const float left = ImGui::GetCursorPosX(), room = ImGui::GetContentRegionAvail().x;
    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted(kit::text(label));
    ImGui::SameLine(left + std::min(px(kit::size::label_col), room * 0.42f));
}

void vector_setting(Shell& s, const AuthoredGraph& g, const script::GraphNode& n, const std::string& base, const char* label) {
    const std::array<double, 3> old{axis_value(n, base, 'x'), axis_value(n, base, 'y'), axis_value(n, base, 'z')};
    std::array<float, 3>        next{static_cast<float>(old[0]), static_cast<float>(old[1]), static_cast<float>(old[2])};
    int        axis = 0;
    NumberEdit edit;
    bool       set = xyz_field(kit::label(label), {old[0], old[1], old[2]}, NumberSpec{.decimals = 3}, axis, edit);
    if (set) next[static_cast<std::size_t>(axis)] = static_cast<float>(edit.on(old[static_cast<std::size_t>(axis)]));
    const auto take = [&](float x, float y, float z) {
        next = {x, y, z};
        set = true;
    };
    if (kit::Button("Where I'm looking from", kit::Kind::Tertiary, kit::Size::Sm)) {
        const auto eye = rendered_viewport_camera().eye;
        take(eye.x, eye.y, eye.z);
    }
    if (kit::Button("The way I'm looking", kit::Kind::Tertiary, kit::Size::Sm)) {
        const auto way = rendered_viewport_camera().forward();
        take(way.x, way.y, way.z);
    }
    if (const std::optional<ActorId> picked = selected_actor(s)) {
        const std::optional<std::array<float, 3>> at = world_position(s, *picked);
        if (at && kit::Button("Where the selected object is", kit::Kind::Tertiary, kit::Size::Sm)) take((*at)[0], (*at)[1], (*at)[2]);
    }
    if (set) {
        commit(s, ui::pin_set_vector(g, *catalog(), n.id, base, next[0], next[1], next[2]), std::string("Set ") + label);
        return;
    }
    if (!has_fourth_number(g, n.id, base)) return;
    const double fourth = axis_value(n, base, 'w');
    if (number_field(kit::label("Fourth number"), fourth, NumberSpec{.decimals = 3}, edit)) {
        commit(s, script::set_literal(g, *catalog(), n.id, base + ".w", Literal{PinType::Real, std::bit_cast<u32>(static_cast<float>(edit.on(fourth))), {}}),
               std::string("Set ") + label);
    }
}

// One unwired input as a field. Returns the value to set.
std::optional<Literal> port_setting(Shell& s, const AuthoredGraph& g, const script::GraphNode& n, const script::CatalogPort& port, const char* label) {
    const auto     found = n.literals.find(port.name);
    const Literal* current = found == n.literals.end() ? nullptr : &found->second;
    Literal        value = current != nullptr ? *current : Literal{port.type, 0, {}};
    NumberEdit     edit;
    switch (port.type) {
    case PinType::Real: {
        const double old = static_cast<double>(std::bit_cast<float>(static_cast<u32>(value.bits)));
        if (!number_field(kit::label(label), old, NumberSpec{.decimals = 3}, edit)) return std::nullopt;
        value.bits = std::bit_cast<u32>(static_cast<float>(edit.on(old)));
        return value;
    }
    case PinType::Real2: {
        std::array<float, 2> xy{};
        std::memcpy(xy.data(), &value.bits, sizeof xy);
        bool set = false;
        for (std::size_t i = 0; i < xy.size(); ++i) {
            const std::string name = std::string(label) + (i == 0 ? " 1" : " 2");
            if (!number_field(kit::label(name.c_str()), static_cast<double>(xy[i]), NumberSpec{.decimals = 3}, edit)) continue;
            xy[i] = static_cast<float>(edit.on(static_cast<double>(xy[i])));
            set = true;
        }
        std::memcpy(&value.bits, xy.data(), sizeof xy);
        return set ? std::optional(value) : std::nullopt;
    }
    case PinType::Int: {
        const int old = static_cast<int>(static_cast<u32>(value.bits));
        const std::span<const ui::EnumValue> choices = ui::enum_names().values(n.type, port.name);
        if (choices.empty()) {
            constexpr NumberSpec kWhole{.min = -2147483648.0, .max = 2147483647.0, .decimals = 0};
            if (!number_field(kit::label(label), static_cast<double>(old), kWhole, edit)) return std::nullopt;
            value.bits = static_cast<u32>(static_cast<i32>(std::llround(edit.on(static_cast<double>(old)))));
            return value;
        }
        std::vector<ui::UserText> names;
        std::optional<int>        at;
        for (const ui::EnumValue& choice : choices) {
            if (choice.value == old) at = static_cast<int>(names.size());
            names.push_back(ui::shown_text(choice.named ? choice.label : std::to_string(choice.value)));
        }
        int now = 0;
        if (!choice_field(kit::label(label), names, at, now)) return std::nullopt;
        value.bits = static_cast<u32>(static_cast<i32>(choices[static_cast<std::size_t>(now)].value));
        return value;
    }
    case PinType::Bool: {
        bool now = false;
        if (!switch_field(kit::label(label), value.bits != 0, now)) return std::nullopt;
        value.bits = now ? 1 : 0;
        return value;
    }
    case PinType::Text:
    case PinType::FixedText: {
        std::string text = value.text;
        if (!text_field(kit::label(label), text)) return std::nullopt;
        if (port.type == PinType::FixedText && text.size() > 63) {
            refuse_field("That's too long: 63 letters at most.");
            return std::nullopt;
        }
        value.text = std::move(text);
        return value;
    }
    case PinType::Symbol:
    case PinType::SoundSymbol:
        setting_label(label);
        if (port.name == "model" && ui::export_finds_part(s.controller.document(), g, n, page_host(s))) {
            kit::TextDisabled("The object's own model");
            return std::nullopt;
        }
        if (script::port_role(n.type, port.name) == script::PortRole::LevelLight) {
            return light_literal_widget("##light", s.controller.document(), g, n.id, port.name, ws().light_filters[edit_key(n.id, port.name)]);
        }
        if (ui::symbol_names_object(port.name, port.type)) return literal_widget(s, n.id, n.type, port, current);
        symbol_row(n.id, port.name, port.type, ui::symbol_kind_of(n.type, port.name, port.type), current, value_text(s, g, n, port));
        return std::nullopt;
    case PinType::Actor:
        kit::TextUnformatted(kit::text(label));
        if (value_text(s, g, n, port) == "This object") {
            ImGui::SameLine();
            kit::TextDisabled("This object");
        }
        return literal_widget(s, n.id, n.type, port, current);
    case PinType::Vector: break;
    }
    return std::nullopt;
}

std::string submit(Shell& s, Result<persist::AuthoredCommand> made, std::string label) {
    if (!made.has_value()) return made.diagnostics().front().message;
    const Status done = s.controller.submit_command(std::move(made.value()), std::move(label));
    return done.ok() ? std::string() : first_message(done, "That didn't work.");
}

}  // namespace

// The page shows how the build goes; once it is closed, a note says how it ended.
void tick_script_build(Shell& s) {
    Workspace& w = ws();
    if (w.build_state != PrebuildState::Building || ImGui::GetFrameCount() - w.page_frame <= 1) return;
    if (script_map(s) != w.built_map) return;   // another map was opened; its page starts anew
    take_build_result();
    if (w.build_state == PrebuildState::Building) return;
    const bool failed = w.build_state == PrebuildState::Failed;
    ending_note(s, "scripts", {.text = failed ? "Your scripts could not be built. Their page says why." : w.build_text, .failed = failed,
                               .first = failed ? ToastAction{"Show the script", [name = w.current](Shell& sh) { open_script_page(sh, name); }} : ToastAction{}});
}

bool script_page_show(Shell& s, const std::string& name) {
    sync_level(s);
    if (ws().store == nullptr || ws().store->get(name) == nullptr) return false;
    if (ws().current != name) {
        graph_panel_show(name);
        ws().flash.clear();
        g_page.opened.clear();
        g_page.all_exits.clear();
        g_page.fit = false;
        g_page.at_start = true;
    }
    return true;
}

void script_page_tidy_first(const std::string& name) { g_page.made = name; }

void open_canvas_at(float x, float y, float width, float height) {
    // NavigateTo grows what it is given by a tenth of the longer side; the rest must come out at the canvas's own size.
    constexpr float kLeft = 40.0f, kTop = 60.0f;
    const float     grown = std::max(width, height) / 1.1f * 0.05f;
    const ImVec2    from(x - kLeft + grown, y - kTop + grown);
    reinterpret_cast<ed::Detail::EditorContext*>(ed::GetCurrentEditor())
        ->NavigateTo(ImRect(from, ImVec2(from.x + width - 2.0f * grown, from.y + height - 2.0f * grown)), true, 0.0f);
}

bool starts_a_run(script::NodeRole role) noexcept {
    using enum script::NodeRole;
    return role == OnStart || role == OnInitialize || role == OnEvent || role == OnRun;
}

std::string node_value_text(Shell& s, const AuthoredGraph& g, const script::GraphNode& n, const script::CatalogPort& port) {
    return value_text(s, g, n, port);
}

ScriptPageState script_page_state() {
    const Workspace& w = ws();
    ScriptPageState  out{.graph = current_graph(), .problems = w.issues.size() + w.warnings.size(), .flash = w.flash};
    if (w.build_state == PrebuildState::Failed) out.build_error = w.build_text;
    if (out.graph && w.canvas.selection.size() == 1) out.node = out.graph->node(w.canvas.selection.front());
    return out;
}

void script_page_canvas(Shell& s) {
    sync_level(s);
    g_page.on = true;
    if (prepare_graph(s)) {
        const auto graph = current_graph();
        // Steps on top of each other are spread out for looking at. That is no change of the user's, so it is no undo step.
        if (graph && ws().laid_out.insert(ws().current).second && script::needs_layout(*graph)) {
            ws().store->set(ws().current, std::make_shared<const AuthoredGraph>(arranged(*graph)));
        } else if (graph) {
            draw_canvas(s, graph);
            if (g_page.made == ws().current && current_graph() == graph) {
                g_page.made.clear();
                g_page.at_start = true;
                ws().store->set(ws().current, std::make_shared<const AuthoredGraph>(arranged(*graph)));
            }
        }
    }
    g_page.on = false;
}

static void draw_step_in_vain(Shell& s, const AuthoredGraph& g, const script::GraphNode& n) {
    if (ui::changes_object_light(n)) {
        ImGui::PushStyleColor(ImGuiCol_Text, to_vec4(tok::warn));
        kit::TextWrapped("No object has a light of its own, so this step does nothing.");
        ImGui::PopStyleColor();
        kit::TextWrapped(kit::format("%s", std::string(ui::kLightlessHint).c_str()));
    }
    const std::optional<ui::FixedWall> wall = ui::fixed_wall_of(s.controller.document(), g, n, page_host(s));
    if (!wall || !wall->can_move) return;
    const model::Actor* object = model::find_actor(s.controller.document(), wall->object);
    ImGui::PushStyleColor(ImGuiCol_Text, to_vec4(tok::warn));
    kit::TextWrapped(kit::format("%s", ui::fixed_wall_text(outline_label(s, *object)).c_str()));
    ImGui::PopStyleColor();
    const bool pressed = kit::Button("Let scripts move it", kit::Kind::Secondary, kit::Size::Sm);
    kit::TextWrapped(kit::format("%s", std::string(ui::kFixedWallLight).c_str()));
    if (!pressed) return;
    if (const Status done = ui::let_scripts_move(s.controller, std::span(&wall->object, 1)); !done.ok())
        ws().flash = first_message(done, "That didn't work.");
}

void script_page_node_settings(Shell& s) {
    const ScriptPageState page = script_page_state();
    if (page.node == nullptr) return;
    const AuthoredGraph&      g = *page.graph;
    const script::GraphNode&  n = *page.node;
    const NodeTypeInfo* const e = n.raw ? nullptr : catalog()->find(n.type);
    if (e == nullptr) {
        kit::TextWrapped("This step is copied from one of the game's own scripts. Its values can't be changed here.");
        return;
    }
    const Workspace::Canvas&               c = ws().canvas;
    const std::vector<script::CatalogPort> ports = script::node_ports(g, *catalog(), n.id);
    bool any = false;
    for (u32 k = 0; k < ports.size(); ++k) {
        const script::CatalogPort& port = ports[k];
        if (port.output) continue;
        const u64  pin = pin_id(n.id, kDataIn, k);
        const auto read = std::lower_bound(c.read_at.begin(), c.read_at.end(), std::pair<u64, u32>{pin, 0});
        const bool reads = read != c.read_at.end() && read->first == pin && read->second < g.reads.size();
        const bool wired = reads || is_wired(pin);
        if (!wired && is_axis_port(g, n, ports, port.name)) continue;
        any = true;
        const std::string label(port_label(*e, port.name));
        ImGui::PushID(port.name.c_str());
        if (wired) {
            setting_label(label.c_str());
            if (reads) kit::TextDisabled(kit::format("%s", g.reads[read->second].variable.c_str()));
            else kit::TextDisabled("From another step");
            ImGui::SameLine();
            if (kit::Button("Unlink", kit::Kind::Tertiary, kit::Size::Sm)) commit(s, script::disconnect_port(g, n.id, port.name), "Unlink " + label);
        } else if (is_vector(g, n, port)) {
            vector_setting(s, g, n, port.name, label.c_str());
        } else if (std::optional<Literal> value = port_setting(s, g, n, port, label.c_str())) {
            commit(s, script::set_literal(g, *catalog(), n.id, port.name, std::move(*value)), "Set " + label);
        } else if (e->is_expression && !n.literals.contains(port.name)) {
            // the game asks for every input of a value step, so one left unset stops the export
            const u64 none = port.type == PinType::Symbol || port.type == PinType::SoundSymbol ? ui::kNoSymbol : 0;
            kit::TextColored(to_vec4(tok::warn), "Not set yet.");
            ImGui::SameLine();
            if (kit::Button("Use it as it is", kit::Kind::Tertiary, kit::Size::Sm))
                commit(s, script::set_literal(g, *catalog(), n.id, port.name, Literal{port.type, none, {}}), "Set " + label);
        }
        if (const script::ServerInput* in = script::server_input(n.type, port.name)) kit::TextWrapped(kit::format("%s", script::server_input_note(*in).c_str()));
        ImGui::PopID();
        if (current_graph() != page.graph) return;   // the edit replaced the graph these rows read
    }
    if (e->role == script::NodeRole::SetVariable || (e->role == script::NodeRole::Bind && !e->exits.empty())) {
        any = true;
        bool wait = false;
        if (switch_field(kit::label("Wait until everything has loaded"), script::waits_for_delayinit(g, *catalog(), n.id), wait))
            commit(s, script::set_delayinit(g, *catalog(), n.id, wait), wait ? "Wait until everything has loaded" : "Run without waiting");
    }
    if (!any) kit::TextDisabled("This step has no settings.");
    draw_step_in_vain(s, g, n);
}

void script_page_problems(Shell& s) {
    Workspace&   w = ws();
    const ImVec4 warning_colour = to_vec4(tok::warn);
    draw_issues(s, w.issues, 0, nullptr);
    draw_issues(s, w.warnings, 1 << 20, &warning_colour);
}

void script_page_search(Shell& s) { draw_script_search(s); }

void script_page_values(Shell& s) {
    if (const auto graph = current_graph()) graph_hooks::draw_variables(panel_access(s, *graph));
    if (const auto graph = current_graph()) graph_hooks::draw_functions(panel_access(s, *graph));
}

void script_page_why(Shell& s) {
    if (const auto graph = current_graph()) graph_hooks::draw_details_section(panel_access(s, *graph));
}

void script_page_add_node() { ws().presses.insert("Add node"); }
void script_page_add_type(std::string type) {
    ws().queued_add = std::move(type);
    ws().queued_fields.clear();
}
void script_page_add_part(std::string key, std::vector<script::StarterArg> args) {
    ws().queued_pattern = std::move(key);
    ws().queued_args = std::move(args);
}
void script_page_comment(Shell& s) { run_action(s, GraphAction::Comment); }
void script_page_tidy(Shell& s) { run_action(s, GraphAction::AutoLayout); }
void script_page_fit() { g_page.fit = true; }

void script_page_save_file(Shell& s) {
    const auto graph = current_graph();
    if (!graph) return;
    ws().flash = why_no_export(s, *graph);
    if (ws().flash.empty()) export_graph_file(s, *graph);
}

bool script_page_exporting() {
    Exporting& now = g_exporting;
    if (!now.running.valid()) return false;
    if (now.running.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        const Status written = now.running.get();
        ws().flash = written.ok() ? now.done : first_message(written, "The graph was not exported.");
        return false;
    }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - now.since).count();
    const u64    total = now.reading->total;
    const float  share = total == 0 ? -1.f : static_cast<float>(static_cast<double>(now.reading->read) / static_cast<double>(total));
    ImGui::AlignTextToFramePadding();
    if (*now.cancelled) {
        kit::TextDisabled("Cancelling the export...");
        return true;
    }
    kit::TextUnformatted(kit::format("Comparing the script with the game's files before it is exported. %s", wait_shown({.seconds = seconds, .share = share}).words.c_str()));
    ImGui::SameLine();
    if (kit::Button("Cancel", kit::Kind::Secondary, kit::Size::Sm)) *now.cancelled = true;
    return true;
}

void script_page_load_file(Shell& s) {
    if (const auto graph = current_graph(); graph && catalog() != nullptr) import_graph_file(s, *graph);
}

void script_page_save_part(Shell& s, const std::string& title) {
    const AuthoredGraph nodes = pattern_nodes(current_graph());
    ws().flash = agent::save_pattern_refusal(s.controller, ws().current, nodes);
    if (ws().flash.empty()) save_pattern_as(s, nodes, title);
}

void draw_starter_objects(Shell& s, const script::Starter& starter) { draw_starter_items(s, &starter); }

std::vector<script::Literal> starter_objects(Shell& s, const script::Starter& starter, const script::StarterParam& param) {
    return picked_objects(s, starter.key + "/" + param.name);
}

std::string make_script(Shell& s, std::optional<ActorId> object, const script::Starter* starter, std::vector<script::StarterArg> args,
                        std::string& why, const std::string& wanted) {
    Workspace& w = ws();
    sync_level(s);
    if (w.store == nullptr) {
        why = "Open or make a map first.";
        return {};
    }
    if (catalog() == nullptr) {
        why = w.catalog_error;
        return {};
    }
    const std::optional<ActorId> host = object ? object : s.session().level_script_host();
    if (!host) {
        why = kEmptyMap;
        return {};
    }
    if (!wanted.empty() && w.store->get(wanted) != nullptr) {
        why = "There is already a script called " + wanted + ".";
        return {};
    }
    if (!wanted.empty() && !keys::map_scoped("check", wanted).has_value()) {
        why = "A script can't have that name. Use letters, numbers and _.";
        return {};
    }
    std::string name = !wanted.empty() ? wanted : starter != nullptr ? starter->title : "Script 1";
    std::ranges::replace(name, '/', '-');   // a script's name can't hold one
    const std::string base = starter != nullptr ? name + " " : "Script ";
    for (int k = 2; w.store->get(name) != nullptr; ++k) name = base + std::to_string(k);
    const std::string label = "New script " + name;
    if (starter != nullptr && !starter->parts.empty()) {
        Result<ui::GoalFlashMade> made = ui::make_goal_flash(s.controller, agent::level_events(s.controller), *starter_library(nullptr), *catalog(),
                                                             *starter, name, std::move(args), label);
        if (made.has_value()) return made.value().graphs.front();
        why = made.diagnostics().front().message;
        return {};
    }
    AuthoredGraph graph;
    if (starter == nullptr) {
        graph.nodes.push_back({1, std::string(script::kOnStartType), 0, 0, {}});
    } else {
        Edit made = ui::gamemode::gated_starter(*starter_library(nullptr), *catalog(), starter->key, graph_panel_gametype(s), args);
        if (!made.graph) {
            why = made.refusal;
            return {};
        }
        graph = std::move(*made.graph);
    }
    // laid out here, or the first look at it would add a second undo step
    if (starter != nullptr || script::needs_layout(graph)) graph = arranged(graph);
    auto attach = script::ScriptAttachCommand::make(s.controller.document(), *host, script::ScriptAttachCommand::Direction::Attach, script_map(s), name,
                                                    graph.instance);
    if (!attach.has_value()) {
        why = attach.diagnostics().front().message;
        return {};
    }
    std::vector<persist::AuthoredCommand> parts;
    parts.push_back(agent::graph_edit_step(s.controller, w.store, name, std::make_shared<const AuthoredGraph>(std::move(graph)), label, std::nullopt));
    parts.push_back({std::move(attach.value()), persist::JournaledCommand{"script.attach", {}}});
    why = submit(s, persist::author_compound(std::move(parts), label), label);
    if (!why.empty()) return {};
    w.laid_out.insert(name);
    if (starter != nullptr) g_page.made = name;
    if (!object) s.session().pin_level_script_host(*host);
    return name;
}

std::string run_script_on(Shell& s, const std::string& name, std::optional<ActorId> object) {
    using Direction = script::ScriptAttachCommand::Direction;
    sync_level(s);
    const auto graph = ws().store ? ws().store->get(name) : nullptr;
    if (!graph) return "That script isn't in this map any more.";
    const std::optional<ActorId> target = object ? object : s.session().level_script_host();
    if (!target) return kEmptyMap;
    const model::Document&                doc = s.controller.document();
    std::vector<persist::AuthoredCommand> parts;
    std::string                           why;
    const auto add = [&](Direction direction, ActorId actor) {
        auto made = script::ScriptAttachCommand::make(doc, actor, direction, script_map(s), name, graph->instance);
        if (made.has_value()) parts.push_back({std::move(made.value()), persist::JournaledCommand{"script.attach", {}}});
        else if (why.empty()) why = made.diagnostics().front().message;
    };
    bool there = false;
    for (const script::Attached& a : script::attached_scripts(doc, *ws().store, script_map(s))) {
        if (a.graph != name) continue;
        if (a.actor == *target) there = true;
        else add(Direction::Detach, a.actor);
    }
    if (!there) add(Direction::Attach, *target);
    if (!why.empty() || parts.empty()) return why;
    // each removal is planned for the table as it is now; only a new row after them settles more than one
    if (there && parts.size() > 1) return "It runs on several objects. Take it off the others one at a time.";
    const std::string label = "Run " + name + " on something else";
    why = submit(s, persist::author_compound(std::move(parts), label), label);
    if (why.empty() && !object) s.session().pin_level_script_host(*target);
    if (why.empty() && graph && catalog() != nullptr) ws().flash = ui::attached_but_incomplete(*graph, *catalog(), s.controller.document());
    return why;
}

std::optional<ActorId> selected_object(Shell& s) { return selected_actor(s); }

std::string also_run_script_on(Shell& s, const std::string& name, ActorId object) {
    sync_level(s);
    const auto graph = ws().store ? ws().store->get(name) : nullptr;
    if (!graph) return "That script isn't in this map any more.";
    auto made = script::ScriptAttachCommand::make(s.controller.document(), object, script::ScriptAttachCommand::Direction::Attach, script_map(s), name,
                                                  graph->instance);
    if (!made.has_value()) return made.diagnostics().front().message;
    std::string why = submit(s, persist::AuthoredCommand{std::move(made.value()), persist::JournaledCommand{"script.attach", {}}}, "Run " + name + " on one more object");
    if (why.empty() && catalog() != nullptr) ws().flash = ui::attached_but_incomplete(*graph, *catalog(), s.controller.document());
    return why;
}

std::string take_script_off(Shell& s, const std::string& name, ActorId object) {
    const auto graph = s.session().graphs() ? s.session().graphs()->get(name) : nullptr;
    if (!graph) return "That script isn't in this map any more.";
    auto made = script::ScriptAttachCommand::make(s.controller.document(), object, script::ScriptAttachCommand::Direction::Detach, script_map(s), name,
                                                  graph->instance);
    if (!made.has_value()) return made.diagnostics().front().message;
    return submit(s, persist::AuthoredCommand{std::move(made.value()), persist::JournaledCommand{"script.attach", {}}}, "Take " + name + " off");
}

void PinPlaces::note(u64 pin, ImVec2 place) {
    const auto [it, fresh] = at.try_emplace(pin, place);
    if (!fresh && it->second.x == place.x && it->second.y == place.y) return;
    it->second = place;
    moved = true;
}

void style_node_canvas() {
    ed::Style& style = ed::GetStyle();
    const auto set = [&](ed::StyleColor slot, ImU32 colour) { style.Colors[slot] = to_vec4(colour); };
    set(ed::StyleColor_Bg, tok::bg_app);
    set(ed::StyleColor_Grid, tok::graph_grid);
    set(ed::StyleColor_NodeBg, tok::bg_raised);
    set(ed::StyleColor_NodeBorder, tok::graph_node_border);
    set(ed::StyleColor_HovNodeBorder, tok::accent_hover);
    set(ed::StyleColor_SelNodeBorder, tok::accent);
    for (const ed::StyleColor link : {ed::StyleColor_HovLinkBorder, ed::StyleColor_SelLinkBorder, ed::StyleColor_HighlightLinkBorder}) style.Colors[link] = kHiddenWire;
}

std::vector<std::vector<ImVec2>> routes_apart(std::span<const script::RouteBox> boxes, std::span<const script::RouteRequest> wanted) {
    struct Taken {
        float  top{}, bottom{};
        int    slot{};
        ImVec2 from;
    };
    constexpr float kApart = 8.0f;
    constexpr int   kSlots = 5;   // more would run into the steps beside the gap
    std::map<float, std::vector<Taken>> upright;   // by x: the upright parts already there
    std::vector<std::vector<ImVec2>>    routes;
    for (const script::RoutedPiece& piece : script::route_pieces(boxes, wanted)) {
        std::vector<ImVec2>& route = routes.emplace_back();
        for (const script::Vec2& p : piece.points) route.emplace_back(p.x, p.y);
        if (route.empty()) continue;
        for (std::size_t p = 1; p + 2 < route.size(); ++p) {
            if (route[p].x != route[p + 1].x || route[p].y == route[p + 1].y) continue;
            const float         top = std::min(route[p].y, route[p + 1].y), bottom = std::max(route[p].y, route[p + 1].y);
            std::vector<Taken>& there = upright[route[p].x];
            const auto          is_taken = [&](int slot) {
                return std::ranges::any_of(there, [&](const Taken& t) {
                    return t.slot == slot && t.top < bottom && top < t.bottom && (t.from.x != route[0].x || t.from.y != route[0].y);
                });
            };
            int slot = 0;
            while (slot + 1 < kSlots && is_taken(slot)) ++slot;
            there.push_back({top, bottom, slot, route[0]});
            const float aside = static_cast<float>(slot % 2 != 0 ? (slot + 1) / 2 : -slot / 2) * kApart;
            route[p].x += aside;
            route[p + 1].x += aside;
            ++p;
        }
    }
    return routes;
}

void RoutedWires::begin() {
    if (select_ != 0) ed::SelectLink(ed::LinkId(std::exchange(select_, 0)), ImGui::GetIO().KeyCtrl);
    picking_ = ImGui::IsWindowHovered() && ed::GetHoveredNode().Get() == 0 && ed::GetHoveredPin().Get() == 0;
    lit_ = std::exchange(hovered_, 0);
    nearest_ = kWirePick * kWirePick;
    ImDrawList* const list = ImGui::GetWindowDrawList();
    layer_ = list->_Splitter._Current;
    list->ChannelsSetCurrent(kWireLayer);
}

void RoutedWires::draw(u64 link, u64 from, u64 to, std::span<const ImVec2> route, const ImVec4& colour, float thickness) {
    ed::Link(ed::LinkId(link), ed::PinId(from), ed::PinId(to), kHiddenWire, thickness);
    if (picking_) {
        const ImVec2 mouse = ImGui::GetMousePos();   // canvas units inside ed::Begin
        for (std::size_t p = 1; p < route.size(); ++p) {
            const float d = distance_sq_to_segment(mouse, route[p - 1], route[p]);
            if (d >= nearest_) continue;
            nearest_ = d;
            hovered_ = link;
        }
    }
    ImDrawList* const list = ImGui::GetWindowDrawList();
    const auto line = [&](ImU32 of, float wide) { list->AddPolyline(route.data(), static_cast<int>(route.size()), of, ImDrawFlags_None, wide); };
    if (ed::IsLinkSelected(ed::LinkId(link))) line(tok::accent, thickness + 4.0f);
    else if (link == lit_) line(tok::text_dim, thickness + 3.0f);
    line(ImGui::ColorConvertFloat4ToU32(colour), thickness);
}

void RoutedWires::end() {
    ImGui::GetWindowDrawList()->ChannelsSetCurrent(layer_);
    if (hovered_ != 0 && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) select_ = hovered_;
}

void draw_node_body(const NodeView& v, NodeDrawFlags flags) {
    g_body = &v;
    ed::BeginNode(ed::NodeId(v.id));
    ImGui::PushID(static_cast<int>(v.id & 0x7FFFFFFF));
    NodeColumns cols{ImGui::GetCursorScreenPos()};
    std::size_t first_in = 0;
    if (!v.inputs.empty() && v.inputs.front().exec) {
        draw_pin(v.inputs.front().id, false, PinShape::Flow, kFlowColour);
        ImGui::SameLine();
        first_in = 1;
    }
    const int title_len = static_cast<int>(v.title.size());
    if (v.unknown) kit::TextDisabled(kit::format("%.*s", title_len, v.title.data()));
    else kit::TextColored(to_vec4(tok::text), kit::format("%.*s", title_len, v.title.data()));
    cols.header_right = ImGui::GetItemRectMax().x;
    if (flags == NodeDrawFlags::ReadOnly && ImGui::IsItemHovered()) {
        ed::Suspend();
        const std::string_view hint = v.hint.empty() ? "As the game ships it: its values are read-only here." : v.hint;
        if (v.game_name.empty()) kit::SetTooltip(kit::format("%.*s", static_cast<int>(hint.size()), hint.data()));
        else kit::SetTooltip(kit::format("The game calls it %.*s.\n%.*s", static_cast<int>(v.game_name.size()), v.game_name.data(),
                                         static_cast<int>(hint.size()), hint.data()));
        ed::Resume();
    }
    cols.body_top = ImGui::GetCursorScreenPos().y;
    ImGui::BeginGroup();
    for (std::size_t k = first_in; k < v.inputs.size(); ++k) {
        const NodeViewPin& pin = v.inputs[k];
        if (pin.id == 0) {
            kit::TextColored(to_vec4(tok::text_dim), kit::format("%.*s", static_cast<int>(pin.label.size()), pin.label.data()));
            continue;
        }
        draw_pin(pin.id, false, pin.exec ? PinShape::Flow : PinShape::Circle, pin.exec ? kFlowColour : kStockDataColour);
        if (pin.label.empty()) continue;
        ImGui::SameLine();
        kit::TextUnformatted(kit::text(pin.label.data(), pin.label.data() + pin.label.size()));
    }
    ImGui::EndGroup();
    const ImVec2 left_max = first_in < v.inputs.size() ? ImGui::GetItemRectMax() : ImVec2(cols.origin.x, cols.body_top);
    static std::vector<Workspace::OutRow> rows;   // reused: labels keep their capacity frame to frame
    rows.resize(v.outputs.size());
    const float gap = ImGui::GetStyle().ItemInnerSpacing.x;
    const float icon = ImGui::GetTextLineHeight();
    std::size_t flows = 0;
    for (std::size_t k = 0; k < v.outputs.size(); ++k) {
        const NodeViewPin& pin = v.outputs[k];
        Workspace::OutRow& row = rows[k];
        row.pin = pin.id;
        row.label.assign(pin.label);
        row.shape = pin.exec ? PinShape::Flow : PinShape::Circle;
        row.colour = pin.exec ? kFlowColour : kStockDataColour;
        row.width = icon + (row.label.empty() ? 0.0f : ImGui::CalcTextSize(row.label.c_str()).x + gap);
        flows += pin.exec;
    }
    draw_right_column(cols, left_max, rows, flows == 1 && !rows.empty() && v.outputs.front().exec, v.all_exits);
    ImGui::PopID();
    ed::EndNode();
    g_body = nullptr;
}

}  // namespace echo::shell
