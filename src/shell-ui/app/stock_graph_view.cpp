// The game's own script on the Script page, as the game ships it: its steps, exits and values in words, with small edits
// where the script takes them (skip a step, switch a branch off, delete, rewire by dragging an exit).
#include "graph_page.hpp"
#include "graph_panel.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"
#include "editors/script_component_editor.hpp"

#include <algorithm>
#include <cctype>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_node_editor.h>

#include <echo/foundation/id_name.hpp>
#include <echo/persistence/stock_graph_edits.hpp>
#include <echo/persistence/project.hpp>
#include <echo/scripting/script_schema.hpp>
#include <echo/scripting/stock_lift.hpp>
#include <echo/scripting/stock_structure.hpp>
#include <ui/script_export.hpp>
#include <ui/session.hpp>
#include <ui/own_script_copy.hpp>
#include <ui/stock_scripts.hpp>
#include <ui/symbol_choices.hpp>

namespace echo::shell {
namespace {

namespace ed = ax::NodeEditor;
using script::StockEdit;
using script::StockEditKind;

// Canvas ids by node index: the node, its input pin, and per exit an output pin and the link leaving it.
constexpr u64 kInPin = 1ull << 48;
constexpr u64 kOutPin = 2ull << 48;
constexpr u64 kLink = 3ull << 48;
constexpr u64 kKindMask = 0xFFFFull << 48;

u64 node_id(std::size_t i) { return i + 1; }
u64 in_pin(std::size_t i) { return kInPin | i; }
u64 out_pin(std::size_t i, std::size_t k) { return kOutPin | (static_cast<u64>(i) << 16) | k; }
u64 link_id(std::size_t i, std::size_t k) { return kLink | (static_cast<u64>(i) << 16) | k; }
std::size_t exit_node(u64 id) { return static_cast<std::size_t>((id & ~kKindMask) >> 16); }
std::size_t exit_index(u64 id) { return static_cast<std::size_t>(id & 0xFFFF); }

// One way out of a step. The game files most exits twice, by number and by name; both pins are one exit here.
struct ShownExit {
    std::string                label;
    std::vector<u64>           pins;
    std::optional<std::size_t> to;   // the node it runs next, after the edits
};

struct ShownNode {
    std::string              title;
    std::string              game_name;   // what the game calls it, "" when it doesn't say
    bool                     unread{};    // nothing says what it is
    bool                     starts{};    // a run starts here
    bool                     loose{};     // nothing runs it and it runs nothing: a value, or a part of another step
    bool                     wired_in{};
    std::vector<std::string> values;      // "Speed: 3.5"
    std::vector<ShownExit>   exits;
    bool                     all_exits{};   // the unused exits of a node with many show too
    u32                      lane{};        // the steps one run can reach share a lane: a wire back stays under it
    ImVec2                   at, size;      // the size it was last drawn at, before that a guess
};

struct ShownWire {
    std::size_t         from{}, exit{}, to{};
    std::vector<ImVec2> route;
};

// The script as the canvas shows it: made again only when the script, the edits or what is known about it change.
struct Shown {
    u64                                      asset{};
    std::vector<StockEdit>                   made;
    std::shared_ptr<const script::StockLift> lift;
    script::StockView                        view;
    std::vector<ShownNode>                   nodes;   // by index in `view`
    std::vector<ShownWire>                   wires;
    PinPlaces                                pins;
    std::size_t                              loose{};
    std::size_t                              first{};   // the node the canvas opens on
};

struct StockViewState {
    std::optional<u64>                                             asset;
    std::optional<Shown>                                           shown;
    bool                                                           show_loose{};
    bool                                                           fit{};
    std::map<u64, std::shared_ptr<const script::StockStructure>>  opened;
    std::map<u64, std::string>                                     open_errors;
    std::optional<script::NodeClassTable>                          classes;
    ed::EditorContext*                                             editor{};
    RoutedWires                                                    lines;
    std::optional<u64>                                             placed;   // the asset whose layout the canvas holds
    std::string                                                    flash;
    std::size_t                                                    menu_node{};
    u64                                                            menu_link{};
};

StockViewState& sv() {
    static StockViewState state;
    return state;
}

const script::StockStructure* structure(Shell& s, u64 asset, std::string& error) {
    StockViewState& st = sv();
    if (const auto it = st.opened.find(asset); it != st.opened.end()) return it->second.get();
    if (const auto it = st.open_errors.find(asset); it != st.open_errors.end()) {
        error = it->second;
        return nullptr;
    }
    if (s.settings.corpus.empty()) {
        error = "Choose the game's extracted files in Settings first: stock scripts are read from there.";
        return nullptr;
    }
    if (!st.classes) {
        st.classes.emplace();
        if (const auto dir = ui::find_stock_script_data()) {
            if (auto table = script::NodeClassTable::load(*dir / "node_classes.tsv"); table.ok()) st.classes = std::move(table.value());
        }
    }
    auto opened = script::open_stock_structure(s.settings.corpus, asset, *st.classes);
    if (!opened.ok()) {
        error = opened.diagnostics().front().message;
        st.open_errors.emplace(asset, error);
        return nullptr;
    }
    auto held = std::make_shared<const script::StockStructure>(std::move(opened.value()));
    return st.opened.emplace(asset, std::move(held)).first->second.get();
}

void commit(Shell& s, u64 asset, std::vector<StockEdit> after, std::string label) {
    Result<persist::AuthoredCommand> made =
        persist::author_set_stock_graph_edits(s.controller.document(), asset, script::stored_stock_edits(after), label);
    if (!made.has_value()) {
        sv().flash = made.diagnostics().front().message;
        return;
    }
    s.controller.submit_command(std::move(made.value()), std::move(label));
    sv().flash.clear();
}

std::optional<std::vector<StockEdit>> try_edit(const script::StockStructure& ss, std::span<const StockEdit> made,
                                               StockEdit edit, std::string& why) {
    auto next = script::add_stock_edit(ss, made, edit);
    if (next.ok()) return std::move(next.value());
    why = next.diagnostics().front().message;
    return std::nullopt;
}

// The same edit on every pin of one exit.
std::optional<std::vector<StockEdit>> try_exit_edit(const script::StockStructure& ss, std::vector<StockEdit> made, StockEditKind kind, u64 node,
                                                    const ShownExit& exit, u64 to, std::string& why) {
    for (const u64 pin : exit.pins) {
        auto next = try_edit(ss, made, {kind, node, pin, to}, why);
        if (!next) return std::nullopt;
        made = std::move(*next);
    }
    return made;
}

// ---- Words

std::string capital(std::string text) {
    if (!text.empty()) text[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(text[0])));
    return text;
}

// The node type of a compiled class ("FADELEVELLIGHTSNODE"); null when the catalogue has none.
const script::NodeTypeInfo* type_of_class(std::string_view wanted) {
    static const std::unordered_map<std::string, const script::NodeTypeInfo*> by_class = [] {
        std::unordered_map<std::string, const script::NodeTypeInfo*> out;
        if (const script::NodeCatalog* catalog = ui::script_catalog())
            for (const script::NodeTypeInfo& type : catalog->entries())
                for (const std::string& name : {type.bind_class, type.module_class})
                    if (!name.empty()) out.emplace(name, &type);
        return out;
    }();
    const auto it = by_class.find(std::string(wanted));
    return it != by_class.end() ? it->second : nullptr;
}

// The classes a script keeps its values in, which are no node of ours.
std::string_view value_class_words(std::string_view name) {
    constexpr std::pair<std::string_view, std::string_view> kWords[] = {
        {"FLAGVAR", "A switch"},          {"REALVAR", "A number"},           {"INTVAR", "A whole number"},     {"SYMBOLVAR", "A name"},
        {"STRINGVAR", "A text"},          {"STRINGCONST", "A fixed text"},   {"STRINGOUTPUT", "A made text"},  {"REAL2VAR", "A pair of numbers"},
        {"REAL3VAR", "A position"},       {"REAL4VAR", "A color"},           {"ACTORVAR", "An object"},        {"ROTATIONVAR", "A rotation"},
        {"SOUNDSYMBOLVAR", "A sound"},    {"STRINGCONCAT", "Join texts"},    {"STRINGCONDITION", "Pick a text"}, {"STRINGINPUTVAR", "A text it is given"},
        {"REAL2CONDITION", "Pick a pair of numbers"}, {"REAL3CONDITION", "Pick a position"}, {"REAL4CONDITION", "Pick a color"},
        {"ACTORCONDITION", "Pick an object"}, {"SYMBOLCONDITION", "Pick a name"}, {"INCLUDENODE", "A shared part"},
    };
    const auto it = std::ranges::find(kWords, name, &std::pair<std::string_view, std::string_view>::first);
    return it != std::end(kWords) ? it->second : std::string_view();
}

// "Enters the volume", or empty when nothing names the event.
std::string event_words(u64 event, std::string_view written) {
    if (event == 0 || event == ui::kNoSymbol) return {};
    if (const ui::SymbolChoice* choice = ui::symbol_choices().find(ui::SymbolKind::Event, event); choice != nullptr && choice->named) return choice->plain;
    const std::string name = written.empty() ? foundation::deployed_game_name(event).value_or(std::string()) : std::string(written);
    return name.empty() ? name : ui::plain_event_name(name);
}

// ---- The script in words

struct Lifted {
    script::AuthoredGraph                               graph;
    std::unordered_map<u64, const script::GraphNode*>   by_id;       // by the game's own id
    std::map<std::string, std::string, std::less<>>     variables;
    std::unordered_map<u32, std::string>                titles;
};

std::string lifted_title(const Lifted& lifted, const script::GraphNode& n) {
    if (n.raw) return {};
    const script::NodeCatalog* catalog = ui::script_catalog();
    const script::NodeTypeInfo* type = catalog != nullptr ? catalog->find(n.type) : nullptr;
    if (type == nullptr) return {};
    const auto variable = lifted.variables.find(n.variable);
    const std::string named = variable != lifted.variables.end() ? variable->second : std::string();
    switch (type->role) {
    case script::NodeRole::SetVariable: return named.empty() ? std::string(node_label(*type)) : "Set " + named;
    case script::NodeRole::GetVariable: return named.empty() ? std::string(node_label(*type)) : capital(named);
    case script::NodeRole::OnEvent: {
        const auto event = n.literals.find("event");
        const std::string words = event != n.literals.end() ? event_words(event->second.bits, event->second.text) : std::string();
        return words.empty() ? std::string(node_label(*type)) : "When: " + words;
    }
    case script::NodeRole::CallFunction:
        return n.variable.empty() || ui::is_made_up_name(n.variable) ? std::string(node_label(*type)) : "Run: " + ui::friendly_label(n.variable);
    case script::NodeRole::FunctionEntry: {
        const auto f = std::ranges::find(lifted.graph.functions, n.id, &script::GraphFunction::entry);
        return f == lifted.graph.functions.end() || ui::is_made_up_name(f->name) ? std::string(node_label(*type)) : "To run: " + ui::friendly_label(f->name);
    }
    default: return std::string(node_label(*type));
    }
}

std::optional<Lifted> read_lift(u64 asset, const script::StockLift* lift) {
    if (lift == nullptr) return std::nullopt;
    const std::string& text = lift->graph.empty() ? lift->look : lift->graph;
    auto               parsed = script::parse_graph(text);
    if (!parsed.ok()) return std::nullopt;
    std::optional<Lifted> out(std::in_place);
    out->graph = std::move(parsed.value());
    out->variables = ui::lifted_variable_words(asset, out->graph);
    for (const script::GraphNode& n : out->graph.nodes) {
        out->by_id.emplace(script::lowered_id(n).raw, &n);
        out->titles.emplace(n.id, lifted_title(*out, n));
    }
    return out;
}

std::string shortened(std::string text) {
    constexpr std::size_t kLongest = 28;
    return text.size() > kLongest ? text.substr(0, kLongest) + "..." : text;
}

// "Round time is at least 3" for a comparison, empty for any other node. `input` gives the words of one of its inputs.
template <class Input>
std::string comparison_words(const script::NodeTypeInfo& type, const std::vector<script::CatalogPort>& ports, Input input) {
    const std::string_view label = node_label(type);
    if (type.category != "Compare" || !label.starts_with("Is ")) return {};
    std::vector<std::string> sides;
    for (const script::CatalogPort& port : ports)
        if (!port.output) sides.push_back(shortened(input(port)));
    if (sides.size() != 2) return {};
    if (sides[0].empty()) sides[0] = "a value";
    if (sides[1].empty()) sides[1] = "another value";
    std::string words(label.substr(3, label.find(" (") - 3));   // "Is at least (any number)"
    if (const std::size_t same = words.find("the same "); same != std::string::npos) words.replace(same, std::string::npos, "the same as");   // "Is the same object"
    return capital(sides[0]) + " is " + words + " " + sides[1];
}

// Each step's inputs as lines of text: what is set, or the value that comes in.
void write_values(Shell& s, const Lifted& lifted, const std::unordered_map<u64, std::size_t>& index, std::vector<ShownNode>& nodes) {
    const script::NodeCatalog& catalog = *ui::script_catalog();
    std::map<std::pair<u32, std::string>, std::string> comes_in;
    for (const script::DataLink& l : lifted.graph.data)
        if (const auto from = lifted.titles.find(l.from); from != lifted.titles.end() && !from->second.empty()) comes_in[{l.to, l.in_port}] = from->second;
    for (const script::VariableRead& r : lifted.graph.reads)
        if (const auto name = lifted.variables.find(r.variable); name != lifted.variables.end()) comes_in[{r.node, r.port}] = capital(name->second);
    const auto words_of = [&](const script::GraphNode& n, const script::CatalogPort& port) -> std::string {
        const auto  source = comes_in.find({n.id, port.name});
        std::string value = source != comes_in.end() ? source->second : node_value_text(s, lifted.graph, n, port);
        return value == "None" || value.starts_with("Unnamed ") || ui::shows_raw_hash(value) ? std::string() : value;
    };
    const auto type_of = [&](u32 node) {
        const script::GraphNode* n = lifted.graph.node(node);
        return n != nullptr ? catalog.find(n->type) : nullptr;
    };
    std::set<std::pair<u32, std::string>> calculated;
    for (const script::DataLink& l : lifted.graph.data)
        if (const script::NodeTypeInfo* type = type_of(l.from); type != nullptr && type->category == "Math") calculated.emplace(l.to, l.in_port);
    std::map<std::pair<u32, std::string>, std::string> compared;
    for (const script::DataLink& l : lifted.graph.data) {
        const script::GraphNode*    from = lifted.graph.node(l.from);
        const script::NodeTypeInfo* type = type_of(l.from);
        if (type == nullptr) continue;
        std::string words = comparison_words(*type, script::node_ports(lifted.graph, catalog, from->id), [&](const script::CatalogPort& port) {
            return calculated.contains({from->id, port.name}) ? std::string("a calculated value") : words_of(*from, port);
        });
        if (!words.empty()) compared[{l.to, l.in_port}] = std::move(words);
    }
    for (const auto& [id, n] : lifted.by_id) {
        const auto at = index.find(id);
        const script::NodeTypeInfo* type = catalog.find(n->type);
        if (at == index.end() || type == nullptr) continue;
        for (const script::CatalogPort& port : script::node_ports(lifted.graph, catalog, n->id)) {
            if (port.output || (type->role == script::NodeRole::OnEvent && port.name == "event")) continue;
            const auto        comparison = compared.find({n->id, port.name});
            const std::string value = comparison != compared.end() ? comparison->second : shortened(words_of(*n, port));
            if (value.empty()) continue;
            nodes[at->second].values.push_back(std::string(port_label(*type, port.name)) + ": " + value);
        }
    }
}

std::vector<ShownExit> shown_exits(const script::StockViewNode& n, const std::map<std::pair<u64, u64>, std::size_t>& leads_to, const script::GraphNode* lifted) {
    const auto to = [&](u64 pin) {
        const auto it = leads_to.find({n.id, pin});
        return it != leads_to.end() ? std::optional(it->second) : std::nullopt;
    };
    constexpr u64 kNumbers = 0x10000;   // below: the exit's number; above: its name
    std::vector<u64> names;
    std::ranges::copy_if(n.exits, std::back_inserter(names), [](u64 pin) { return pin >= kNumbers; });
    const script::NodeTypeInfo* type = lifted != nullptr && !lifted->raw && ui::script_catalog() != nullptr ? ui::script_catalog()->find(lifted->type) : nullptr;
    const auto name_of = [&](u64 number) -> u64 {
        if (type != nullptr)
            for (const script::CatalogExit& x : script::node_exits(*lifted, *type))
                if (x.ordinal == number) return x.name_hash;
        const auto same = std::ranges::find(names, to(number), to);
        return same != names.end() ? *same : 0;
    };
    const auto label_of = [&](u64 name) { return type != nullptr ? exit_label(*type, name) : exit_label(name); };
    std::vector<ShownExit> out;
    for (const u64 pin : n.exits) {
        if (pin >= kNumbers) continue;
        const u64 name = name_of(pin);
        ShownExit exit{label_of(name), {pin}, to(pin)};
        if (const auto twin = std::ranges::find(names, name); twin != names.end() && to(name) == exit.to) {
            exit.pins.push_back(name);
            names.erase(twin);
        }
        out.push_back(std::move(exit));
    }
    for (const u64 pin : names) out.push_back({label_of(pin), {pin}, to(pin)});
    if (out.size() > 1)
        for (std::size_t k = 0; k < out.size(); ++k)
            if (out[k].label.empty()) out[k].label = k == 0 ? "Next" : "Next, " + std::to_string(k + 1);
    return out;
}

// The script's own layout keeps its rows and columns; each is as wide and as tall as what stands in it, so nothing
// overlaps. The loose values stand in rows of their own below.
void lay_out(std::vector<ShownNode>& nodes) {
    const float line = ImGui::GetTextLineHeightWithSpacing(), pad = 2.0f * line;
    std::map<float, float> columns, rows;   // the layout's x and y, and the most room a node there takes
    for (ShownNode& n : nodes) {
        float wide = ImGui::CalcTextSize(n.title.c_str()).x + 2.0f * pad, values = 0.0f, exits = 0.0f;
        for (const std::string& value : n.values) values = std::max(values, ImGui::CalcTextSize(value.c_str()).x);
        for (const ShownExit& exit : n.exits) exits = std::max(exits, ImGui::CalcTextSize(exit.label.c_str()).x + pad);
        std::size_t ways_out = n.exits.size() > 1 ? n.exits.size() : 0;
        if (ways_out > kManyExits) ways_out = 1 + static_cast<std::size_t>(std::ranges::count_if(n.exits, [](const ShownExit& e) { return e.to.has_value(); }));
        const std::size_t lines = std::max(n.values.size(), ways_out);
        n.size = {std::max(wide, values + exits + pad), line * static_cast<float>(lines + 2)};
        if (n.loose) continue;
        columns[n.at.x] = std::max(columns[n.at.x], n.size.x);
        rows[n.at.y] = std::max(rows[n.at.y], n.size.y);
    }
    constexpr float kLane = 100.0f;   // the layout's rows of one event are closer together than this
    const auto spread = [](std::map<float, float>& places, float near_gap, float far_gap) {
        float next = 0.0f;
        for (auto it = places.begin(); it != places.end(); ++it) {
            const float room = it->second;
            it->second = next;
            const auto after = std::next(it);
            next += room + (after != places.end() && after->first - it->first > kLane ? far_gap : near_gap);
        }
        return next;
    };
    (void)spread(columns, 3.0f * line, 3.0f * line);
    const float below = spread(rows, line, 3.0f * line);
    constexpr std::size_t kPerRow = 6;
    std::size_t           loose = 0;
    for (ShownNode& n : nodes) {
        if (!n.loose) {
            n.at = {columns[n.at.x], rows[n.at.y]};
            continue;
        }
        n.at = {static_cast<float>(loose % kPerRow) * 16.0f * line, below + 2.0f * line + static_cast<float>(loose / kPerRow) * 8.0f * line};
        ++loose;
    }
}

// One wire per used exit, and each group of joined steps in its own lane.
void join_up(Shown& script) {
    std::vector<u32> lane(script.nodes.size());
    std::iota(lane.begin(), lane.end(), 0u);
    const auto root = [&](u32 i) {
        while (lane[i] != i) i = lane[i] = lane[lane[i]];
        return i;
    };
    for (std::size_t i = 0; i < script.nodes.size(); ++i) {
        const ShownNode& n = script.nodes[i];
        for (std::size_t k = 0; k < n.exits.size(); ++k) {
            if (!n.exits[k].to) continue;
            script.wires.push_back({i, k, *n.exits[k].to, {}});
            lane[root(static_cast<u32>(i))] = root(static_cast<u32>(*n.exits[k].to));
        }
    }
    for (std::size_t i = 0; i < script.nodes.size(); ++i) script.nodes[i].lane = root(static_cast<u32>(i));
}

Shown make_shown(Shell& s, const script::StockStructure& ss, std::vector<StockEdit> made, std::shared_ptr<const script::StockLift> lift) {
    Shown out{.asset = ss.asset, .made = std::move(made), .lift = std::move(lift)};
    out.view = script::stock_view(ss, out.made);
    out.nodes.resize(out.view.nodes.size());
    std::unordered_map<u64, std::size_t> index;
    for (std::size_t i = 0; i < out.view.nodes.size(); ++i) index.emplace(out.view.nodes[i].id, i);
    std::map<std::pair<u64, u64>, std::size_t> leads_to;
    for (const script::StockViewLink& l : out.view.links) {
        leads_to[{l.from, l.pin_key}] = index.at(l.to);
        out.nodes[index.at(l.to)].wired_in = true;
    }
    const std::optional<Lifted> lifted = read_lift(ss.asset, out.lift.get());
    for (std::size_t i = 0; i < out.nodes.size(); ++i) {
        const script::StockViewNode& n = out.view.nodes[i];
        ShownNode&                   shown = out.nodes[i];
        const script::GraphNode*     known = nullptr;
        if (lifted)
            if (const auto it = lifted->by_id.find(n.id); it != lifted->by_id.end()) known = it->second;
        shown.at = {n.at.x, n.at.y};
        shown.exits = shown_exits(n, leads_to, known);
        shown.loose = !shown.wired_in && shown.exits.empty();
        out.loose += shown.loose;
        const script::NodeTypeInfo* type = known != nullptr && ui::script_catalog() != nullptr ? ui::script_catalog()->find(known->type) : nullptr;
        shown.starts = type != nullptr ? starts_a_run(type->role) : !shown.wired_in && !shown.exits.empty();
        shown.game_name = type != nullptr ? type->name : n.unknown ? std::string() : n.label;
        if (known != nullptr) shown.title = lifted->titles.at(known->id);
        if (known != nullptr && known->type == script::kEndType && std::ranges::any_of(shown.exits, [](const ShownExit& e) { return e.to.has_value(); })) {
            shown.title = "Go on";   // the game ends a thread and joins two ways with the same node
        }
        if (shown.title.empty() && !n.unknown) {
            if (const script::NodeTypeInfo* of_class = type_of_class(n.label)) shown.title = node_label(*of_class);
            else shown.title = value_class_words(n.label);
        }
        // the lift leaves out the step that only ends a run
        if (shown.title.empty() && lifted && known == nullptr && shown.wired_in && shown.exits.empty()) shown.title = "End";
        shown.unread = shown.title.empty();
        if (shown.unread) shown.title = shown.loose ? "A value we can't read yet" : "A step we can't read yet";
    }
    if (lifted && ui::script_catalog() != nullptr) write_values(s, *lifted, index, out.nodes);
    lay_out(out.nodes);
    join_up(out);
    const auto first = std::ranges::min_element(out.nodes, {}, [](const ShownNode& n) { return std::tuple(n.loose, !n.starts, n.at.y, n.at.x); });
    out.first = static_cast<std::size_t>(first - out.nodes.begin());
    return out;
}

Shown& shown_script(Shell& s, const script::StockStructure& ss) {
    std::optional<Shown>&       held = sv().shown;
    std::vector<StockEdit>      made = script::stock_edits_of(s.controller.document(), ss.asset);
    const ui::StockScriptEntry* entry = stock_script_entry(s, ss.asset);
    std::shared_ptr<const script::StockLift> lift = entry != nullptr ? entry->lifted : nullptr;
    const auto parts = [](const StockEdit& e) { return std::tuple(e.kind, e.node, e.pin_key, e.to); };
    if (held && held->asset == ss.asset && held->lift == lift && std::ranges::equal(held->made, made, {}, parts, parts)) return *held;
    Shown next = make_shown(s, ss, std::move(made), std::move(lift));
    if (held && held->asset == ss.asset && held->lift == next.lift && held->nodes.size() == next.nodes.size()) {
        for (std::size_t i = 0; i < next.nodes.size(); ++i) {
            next.nodes[i].at = held->nodes[i].at;   // where the user dragged them
            next.nodes[i].all_exits = held->nodes[i].all_exits;
        }
    } else {
        sv().placed.reset();
    }
    held = std::move(next);
    return *held;
}

// A refused gesture stays visible but disabled, and its tooltip says why.
void gesture_item(Shell& s, const script::StockStructure& ss, const std::string& label, std::optional<std::vector<StockEdit>> next, const std::string& why,
                  const char* undo_label) {
    if (kit::MenuItem(kit::gated_label(label.c_str()), nullptr, false, kit::EnabledIf{next.has_value(), nullptr, ui::shown_text(why)})) commit(s, ss.asset, std::move(*next), undo_label);
}

// Which nodes are drawn this frame: those in the view, and both ends of a wire that crosses it.
std::vector<char> nodes_in(const Shown& script, ImRect view) {
    view.Expand(200.0f);   // a node sliding in is already drawn
    const auto box = [&](const ShownNode& n) {
        const ImVec2 size = n.size.x > 0.0f ? n.size : ImVec2(320.0f, 160.0f);
        return ImRect(n.at, ImVec2(n.at.x + size.x, n.at.y + size.y));
    };
    std::vector<char> out(script.nodes.size());
    for (std::size_t i = 0; i < out.size(); ++i) {
        const ShownNode& n = script.nodes[i];
        const ImRect     here = box(n);
        if (view.Overlaps(here)) out[i] = 1;
        for (const ShownExit& exit : n.exits) {
            if (!exit.to) continue;
            ImRect wire = here;
            wire.Add(box(script.nodes[*exit.to]));
            if (view.Overlaps(wire)) out[i] = out[*exit.to] = 1;
        }
    }
    return out;
}

void draw_nodes(Shown& script, const std::vector<char>& drawn) {
    std::vector<NodeViewPin> ins, outs;
    for (std::size_t i = 0; i < script.nodes.size(); ++i) {
        if (!drawn[i]) continue;
        ShownNode& n = script.nodes[i];
        ins.assign(1, {in_pin(i), {}, true, n.wired_in});
        for (const std::string& value : n.values) ins.push_back({0, value, false, false});
        const ImVec2 was_at = n.at, was_size = n.size;
        outs.clear();
        for (std::size_t k = 0; k < n.exits.size(); ++k) outs.push_back({out_pin(i, k), n.exits[k].label, true, n.exits[k].to.has_value()});
        NodeView node{.id = node_id(i), .title = n.title, .unknown = n.unread, .inputs = ins, .outputs = outs, .game_name = n.game_name,
                      .places = &script.pins, .all_exits = &n.all_exits};
        if (n.unread) {
            node.hint = script.lift == nullptr ? "Still reading this script from the game."
                                               : "The game's file doesn't say what this is. It still works the way it always has.";
        }
        draw_node_body(node, NodeDrawFlags::ReadOnly);
        n.at = ed::GetNodePosition(ed::NodeId(node_id(i)));
        n.size = ed::GetNodeSize(ed::NodeId(node_id(i)));
        script.pins.moved |= n.at.x != was_at.x || n.at.y != was_at.y || n.size.x != was_size.x || n.size.y != was_size.y;
    }
}

// The wires run between the steps, never through one. Routed again only when something moved.
void route_wires(Shown& script) {
    if (!std::exchange(script.pins.moved, false)) return;
    std::vector<script::RouteBox>     boxes;
    std::vector<u32>                  box_of(script.nodes.size(), script::kNoRouteBox);
    std::vector<script::RouteRequest> wanted;
    for (std::size_t i = 0; i < script.nodes.size(); ++i) {
        const ShownNode& n = script.nodes[i];
        if (n.loose) continue;
        box_of[i] = static_cast<u32>(boxes.size());
        boxes.push_back({n.at.x, n.at.y, n.at.x + n.size.x, n.at.y + n.size.y, n.lane});
    }
    const auto place = [&](u64 pin, ImVec2 guess) {
        const auto it = script.pins.at.find(pin);
        return it != script.pins.at.end() ? script::Vec2{it->second.x, it->second.y} : script::Vec2{guess.x, guess.y};
    };
    const float half = ImGui::GetTextLineHeightWithSpacing();
    for (const ShownWire& w : script.wires) {
        const ShownNode &from = script.nodes[w.from], &to = script.nodes[w.to];
        wanted.push_back({place(out_pin(w.from, w.exit), {from.at.x + from.size.x, from.at.y + half}), place(in_pin(w.to), {to.at.x, to.at.y + half}),
                          box_of[w.from], box_of[w.to]});
    }
    std::vector<std::vector<ImVec2>> routes = routes_apart(boxes, wanted);
    for (std::size_t k = 0; k < routes.size(); ++k) script.wires[k].route = std::move(routes[k]);
}

void draw_wires(Shown& script, const std::vector<char>& drawn, RoutedWires& lines) {
    route_wires(script);
    const ImVec4 colour = to_vec4(tok::wire_flow);
    lines.begin();
    for (const ShownWire& w : script.wires)
        if (drawn[w.from] && drawn[w.to]) lines.draw(link_id(w.from, w.exit), out_pin(w.from, w.exit), in_pin(w.to), w.route, colour, 2.0f);
    lines.end();
}

void handle_rewire(Shell& s, const script::StockStructure& ss, const Shown& script) {
    if (ed::BeginCreate()) {
        ed::PinId a, b;
        if (ed::QueryNewLink(&a, &b)) {
            u64 from = a.Get(), to = b.Get();
            if ((from & kKindMask) != kOutPin) std::swap(from, to);
            std::string why;
            std::optional<std::vector<StockEdit>> next;
            if ((from & kKindMask) != kOutPin || (to & kKindMask) != kInPin) {
                why = "Drag from a node's exit to the input of the node it should run next.";
            } else {
                const std::size_t node = exit_node(from);
                const u64 target = script.view.nodes[static_cast<std::size_t>(to & ~kKindMask)].id;
                next = try_exit_edit(ss, script.made, StockEditKind::Rewire, script.view.nodes[node].id, script.nodes[node].exits[exit_index(from)], target, why);
            }
            if (!next) {
                ed::RejectNewItem(ImVec4(1, 0.3f, 0.3f, 1), 2.f);
                ed::Suspend();
                kit::SetTooltip(kit::format("%s", why.c_str()));
                ed::Resume();
            } else if (ed::AcceptNewItem()) {
                commit(s, ss.asset, std::move(*next), "Rewire exit");
            }
        }
    }
    ed::EndCreate();
}

void handle_delete(Shell& s, const script::StockStructure& ss, const Shown& script, std::vector<StockEdit> made) {
    if (ed::BeginDelete()) {
        std::size_t nodes = 0, branches = 0;
        std::string why;
        ed::NodeId node;
        while (ed::QueryDeletedNode(&node)) {
            const script::StockViewNode& n = script.view.nodes[static_cast<std::size_t>(node.Get() - 1)];
            if (auto next = try_edit(ss, made, {StockEditKind::DeleteNode, n.id, 0, 0}, why); next && ed::AcceptDeletedItem()) {
                made = std::move(*next);
                ++nodes;
            } else {
                ed::RejectDeletedItem();
            }
        }
        ed::LinkId link;
        while (ed::QueryDeletedLink(&link)) {
            // A deleted node's own wires come along with it; Delete already re-routes them.
            if (nodes > 0) {
                ed::AcceptDeletedItem();
                continue;
            }
            const std::size_t from = exit_node(link.Get());
            const ShownExit&  exit = script.nodes[from].exits[exit_index(link.Get())];
            if (auto next = try_exit_edit(ss, made, StockEditKind::DisableBranch, script.view.nodes[from].id, exit, 0, why); next && ed::AcceptDeletedItem()) {
                made = std::move(*next);
                ++branches;
            } else {
                ed::RejectDeletedItem();
            }
        }
        if (nodes > 0) commit(s, ss.asset, std::move(made), nodes == 1 ? "Delete node" : "Delete nodes");
        else if (branches > 0) commit(s, ss.asset, std::move(made), "Disable branch");
        else if (!why.empty()) sv().flash = why;
    }
    ed::EndDelete();
}

void draw_menus(Shell& s, const script::StockStructure& ss, const Shown& script) {
    StockViewState& st = sv();
    ed::NodeId menu_node;
    ed::LinkId menu_link;
    if (ed::ShowNodeContextMenu(&menu_node)) {
        st.menu_node = static_cast<std::size_t>(menu_node.Get() - 1);
        ImGui::OpenPopup("Stock node");
    } else if (ed::ShowLinkContextMenu(&menu_link)) {
        st.menu_link = menu_link.Get();
        ImGui::OpenPopup("Stock exit");
    }
    const auto branch_item = [&](const std::string& label, std::size_t node, std::size_t k) {
        std::string why;
        auto        next = try_exit_edit(ss, script.made, StockEditKind::DisableBranch, script.view.nodes[node].id, script.nodes[node].exits[k], 0, why);
        gesture_item(s, ss, label, std::move(next), why, "Disable branch");
    };
    if (ImGui::BeginPopup("Stock node")) {
        if (st.menu_node < script.nodes.size()) {
            const ShownNode& n = script.nodes[st.menu_node];
            const auto       node_item = [&](const char* label, StockEditKind kind, const char* undo_label) {
                std::string why;
                auto        next = try_edit(ss, script.made, {kind, script.view.nodes[st.menu_node].id, 0, 0}, why);
                gesture_item(s, ss, label, std::move(next), why, undo_label);
            };
            kit::TextDisabled(kit::format("%s", n.title.c_str()));
            node_item("Skip this step", StockEditKind::Bypass, "Skip step");
            if (kit::BeginMenu(kit::label("Switch off a branch"), kit::EnabledIf{!n.exits.empty(), "why.menu.no_branches"})) {
                for (std::size_t k = 0; k < n.exits.size(); ++k) {
                    ImGui::PushID(static_cast<int>(k));
                    branch_item(n.exits[k].label.empty() ? "Next" : n.exits[k].label, st.menu_node, k);
                    ImGui::PopID();
                }
                ImGui::EndMenu();
            }
            node_item("Delete", StockEditKind::DeleteNode, "Delete step");
        }
        ImGui::EndPopup();
    }
    if (ImGui::BeginPopup("Stock exit")) {
        const std::size_t i = exit_node(st.menu_link), k = exit_index(st.menu_link);
        if (i < script.nodes.size() && k < script.nodes[i].exits.size()) branch_item("Switch off this branch", i, k);
        ImGui::EndPopup();
    }
}

void draw_canvas(Shell& s, const script::StockStructure& ss, Shown& script);

}  // namespace

bool draw_stock_script(Shell& s, u64 asset, std::string& why) {
    const script::StockStructure* ss = structure(s, asset, why);
    if (ss == nullptr) return false;
    if (!sv().flash.empty()) kit::TextColored(to_vec4(tok::warn), kit::format("%s", sv().flash.c_str()));
    draw_canvas(s, *ss, shown_script(s, *ss));
    return true;
}

void fit_stock_script() { sv().fit = true; }

void draw_stock_loose_toggle(Shell& s, u64 asset) {
    std::string                   why;
    const script::StockStructure* ss = structure(s, asset, why);
    if (ss == nullptr) return;
    const Shown& script = shown_script(s, *ss);
    if (script.loose == 0) return;
    const std::string label = "Show its loose values (" + std::to_string(script.loose) + ")###loose";
    kit::Checkbox(kit::gated_label(label.c_str()), &sv().show_loose);
    if (ImGui::IsItemHovered()) kit::SetTooltip("Values that no step leads to. They stand below the steps.");
}

void graph_panel_open_stock(u64 asset) {
    StockViewState& st = sv();
    st.asset = asset;
    st.placed.reset();
    st.flash.clear();
}

void graph_panel_close_stock() { sv().asset.reset(); }
std::optional<u64> graph_panel_stock() { return sv().asset; }

bool draw_stock_view(Shell& s) {
    StockViewState& st = sv();
    if (!st.asset) return false;
    const u64 asset = *st.asset;
    if (kit::Button("Back to graphs", kit::Kind::Secondary, kit::Size::Sm)) {
        graph_panel_close_stock();
        return true;
    }
    ImGui::SameLine();
    std::string error;
    const script::StockStructure* ss = structure(s, asset, error);
    if (ss == nullptr) {
        kit::Text(kit::format("Stock script: %s", ui::script_level_title(s.controller, asset).c_str()));
        kit::TextColored(to_vec4(tok::error), kit::format("%s", error.c_str()));
        return true;
    }
    Shown& script = shown_script(s, *ss);
    const std::vector<StockEdit>& made = script.made;
    kit::Text(kit::format("Stock script: %s, %zu steps", ui::script_level_title(s.controller, asset).c_str(), script.nodes.size() - script.loose));
    if (ss->not_editable.empty()) {
        kit::TextDisabled("Right-click a node to bypass it or disable a branch. Delete removes the selection. "
                            "Drag from an exit to another node to rewire it. Ctrl+Z undoes.");
        if (!made.empty()) {
            kit::Text(kit::format("%zu structural edit%s this session", made.size(), made.size() == 1 ? "" : "s"));
            ImGui::SameLine();
            kit::TextDisabled("(saved with the project and written into the exported map)");
        }
    } else {
        kit::TextColored(to_vec4(tok::warn), kit::format("%s", ss->not_editable.c_str()));
    }
    if (!st.flash.empty()) kit::TextColored(to_vec4(tok::error), kit::format("%s", st.flash.c_str()));
    draw_canvas(s, *ss, script);
    return true;
}

namespace {

void draw_canvas(Shell& s, const script::StockStructure& ss, Shown& script) {
    StockViewState& st = sv();
    const u64       asset = ss.asset;
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const ImVec2 size = ImGui::GetContentRegionAvail();
    if (st.editor == nullptr) {
        ed::Config config;
        config.SettingsFile = nullptr;
        st.editor = ed::CreateEditor(&config);
    }
    ed::SetCurrentEditor(st.editor);
    style_node_canvas();
    ed::Begin("stock canvas");
    const bool   place = st.placed != asset && !script.nodes.empty();
    const bool   fit = std::exchange(st.fit, false);
    const ImVec2 first = script.nodes.empty() ? ImVec2() : script.nodes[script.first].at;
    if (place)
        for (std::size_t i = 0; i < script.nodes.size(); ++i) ed::SetNodePosition(ed::NodeId(node_id(i)), script.nodes[i].at);
    const ImRect in_view = place ? ImRect(first, ImVec2(first.x + size.x, first.y + size.y))
                                 : ImRect(ed::ScreenToCanvas(origin), ed::ScreenToCanvas(ImVec2(origin.x + size.x, origin.y + size.y)));
    std::vector<char> drawn = fit ? std::vector<char>(script.nodes.size(), 1) : nodes_in(script, in_view);
    for (std::size_t i = 0; i < drawn.size(); ++i)
        if (script.nodes[i].loose && !st.show_loose) drawn[i] = 0;
    draw_nodes(script, drawn);
    draw_wires(script, drawn, st.lines);
    if (place) {
        open_canvas_at(first.x, first.y, size.x, size.y);
        st.placed = asset;
    } else if (fit) {
        ed::NavigateToContent(0.0f);
    }
    handle_rewire(s, ss, script);
    handle_delete(s, ss, script, script::stock_edits_of(s.controller.document(), asset));   // a rewire this frame changed the list
    ed::Suspend();
    draw_menus(s, ss, script);
    ed::Resume();
    ed::End();
    ed::SetCurrentEditor(nullptr);
}

}  // namespace

}  // namespace echo::shell
