#include <ui/own_script_copy.hpp>

#include <ui/script_export.hpp>
#include <ui/stock_scripts.hpp>

#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/script_const.hpp>
#include <echo/persistence/stock_graph_edits.hpp>
#include <echo/scripting/graph_const_edits.hpp>
#include <echo/scripting/graph_refactor.hpp>
#include <echo/scripting/script_schema.hpp>

#include <algorithm>
#include <cctype>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace echo::ui {
namespace {

using script::ExecLink;
using script::GraphNode;
using script::NodeRole;
using script::StockEdit;
using script::StockEditKind;

constexpr u64 kFirstPinHash = 0x10000;   // a pin key below it is an exit's number, else its name

struct StepEditor {
    script::AuthoredGraph&             g;
    const script::NodeCatalog&         catalog;
    std::unordered_map<u64, u32>       editor_id;   // the stock script's node id -> the graph's
    std::unordered_map<u32, GraphNode*> nodes;

    StepEditor(script::AuthoredGraph& graph, const script::NodeCatalog& c) : g(graph), catalog(c) {
        for (GraphNode& n : g.nodes) {
            editor_id.emplace(script::lowered_id(n).raw, n.id);
            nodes.emplace(n.id, &n);
        }
    }

    std::optional<u32> node_of(u64 stock) const {
        const auto it = editor_id.find(stock);
        return it == editor_id.end() ? std::nullopt : std::optional(it->second);
    }

    std::optional<u32> exit_of(u32 node, u64 pin_key) const {
        const GraphNode&            n = *nodes.at(node);
        const script::NodeTypeInfo* type = catalog.find(n.type);
        if (type == nullptr) return std::nullopt;
        for (const script::CatalogExit& x : script::node_exits(n, *type)) {
            if (pin_key < kFirstPinHash ? x.ordinal == pin_key : x.name_hash == pin_key) return x.ordinal;
        }
        return std::nullopt;
    }

    // A step the import made from part of a function call, not one of the stock script's own.
    bool part_of_call(u32 node) const { return script::stored_call_output(g, catalog, *nodes.at(node)).has_value(); }

    bool starts_by_itself(u32 node) const {
        const script::NodeTypeInfo* type = catalog.find(nodes.at(node)->type);
        if (type == nullptr) return true;
        switch (type->role) {
            case NodeRole::OnStart:
            case NodeRole::OnInitialize:
            case NodeRole::OnEvent:
            case NodeRole::OnRun:
            case NodeRole::FunctionEntry: return true;
            default: return false;
        }
    }

    // The exit leads to `to`, or ends the path.
    void set_exit(u32 node, u32 exit, std::optional<u32> to) {
        const auto same_exit = [&](const ExecLink& l) { return l.from == node && l.exit == exit; };
        std::vector<u32>& open = nodes.at(node)->open_exits;
        std::erase(open, exit);
        if (!to) {
            std::erase_if(g.links, same_exit);
            open.push_back(exit);
        } else if (const auto link = std::ranges::find_if(g.links, same_exit); link != g.links.end()) {
            link->to = *to;
        } else {
            g.links.push_back({node, exit, *to});
        }
    }

    bool change_exit(const StockEdit& edit) {
        const std::optional<u32> node = node_of(edit.node);
        const std::optional<u32> exit = node ? exit_of(*node, edit.pin_key) : std::nullopt;
        const std::optional<u32> to = edit.kind == StockEditKind::Rewire ? node_of(edit.to) : std::nullopt;
        if (!exit || (edit.kind == StockEditKind::Rewire && !to)) return false;
        const auto now = std::ranges::find_if(g.links, [&](const ExecLink& l) { return l.from == *node && l.exit == *exit; });
        if (now != g.links.end() && part_of_call(now->to)) return false;
        set_exit(*node, *exit, to);
        return true;
    }

    // Bypass and DeleteNode: what led to the step leads to the one after it.
    bool take_out(const StockEdit& edit) {
        const std::optional<u32> node = node_of(edit.node);
        if (!node) return false;
        std::vector<ExecLink> in, out;
        for (const ExecLink& l : g.links) {
            if (l.to == *node) in.push_back(l);
            if (l.from == *node) out.push_back(l);
        }
        // An event that starts the step has no exit in the stock script, so the stock edit left it alone.
        const bool by_event = std::ranges::any_of(in, [&](const ExecLink& l) { return starts_by_itself(l.from); });
        if (in.empty() || by_event || part_of_call(*node) || std::ranges::any_of(out, [&](const ExecLink& l) { return part_of_call(l.to); })) return false;
        const bool one_way = !out.empty() && std::ranges::all_of(out, [&](const ExecLink& l) { return l.to == out.front().to; }) && out.front().to != *node;
        if (edit.kind == StockEditKind::Bypass && !out.empty() && !one_way) return false;
        for (const ExecLink& l : in) set_exit(l.from, l.exit, one_way ? std::optional(out.front().to) : std::nullopt);
        if (edit.kind == StockEditKind::DeleteNode) {
            for (const ExecLink& l : out) set_exit(l.from, l.exit, std::nullopt);
        }
        return true;
    }
};

const char* words_for(StockEditKind kind) {
    switch (kind) {
        case StockEditKind::Rewire: return "a step you sent another way";
        case StockEditKind::Bypass: return "a step you skipped";
        case StockEditKind::DisableBranch: return "a way on that you cut";
        case StockEditKind::DeleteNode: return "a step you deleted";
    }
    return "a changed step";
}

std::string_view kind_words(script::VarKind kind) {
    using enum script::VarKind;
    switch (kind) {
    case Actor: return "object";
    case Flag:
    case Bool: return "switch";
    case Real: return "number";
    case Int: return "whole number";
    case Symbol: return "name";
    case String: return "text";
    case Real3: return "position";
    case Real4: return "color";
    case Real2: return "pair of numbers";
    case SoundSymbol: return "sound";
    case AssetElement: return "part of a file";
    case Rotation: return "rotation";
    }
    return "value";
}

// The copy's variables get the names the read-only view shows ("Left door" is left_door). The game still finds each by
// its key, so its value on every object stays.
void name_variables(script::AuthoredGraph& g, u64 asset) {
    for (const auto& [now, words] : lifted_variable_words(asset, g)) {
        std::string name = words;
        for (char& c : name) c = std::isalnum(static_cast<unsigned char>(c)) ? static_cast<char>(std::tolower(static_cast<unsigned char>(c))) : '_';
        if (name.empty() || std::isdigit(static_cast<unsigned char>(name[0]))) name.insert(0, "value_");
        script::Edit renamed = script::rename_variable(g, now, name);
        for (int n = 2; !renamed.graph && !renamed.unchanged && n < 10; ++n) renamed = script::rename_variable(g, now, name + "_" + std::to_string(n));
        if (renamed.graph) g = std::move(*renamed.graph);
    }
}

}  // namespace

bool is_made_up_name(std::string_view name) {
    if (name.find("unnamed id #") != std::string_view::npos) return true;
    const std::size_t at = name.rfind('_');
    return at != std::string_view::npos && name.size() - at > 6
        && std::ranges::all_of(name.substr(at + 1), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; });
}

std::map<std::string, std::string, std::less<>> lifted_variable_words(u64 asset, const script::AuthoredGraph& g) {
    std::map<std::string, std::string, std::less<>> words;
    std::map<std::string_view, int>                 count;
    const std::shared_ptr<const script::ScriptSchema> schema = script::schema_for(asset);
    for (const script::GraphVariable& v : g.variables) {
        std::string name;
        if (schema != nullptr) {
            const auto known = std::ranges::find(schema->vars, v.hash, &script::SchemaVar::name_hash);
            if (known != schema->vars.end() && !is_made_up_name(known->debug_name)) name = known->debug_name;
        }
        if (name.empty() && !is_made_up_name(v.name)) name = v.name;
        const std::string_view kind = kind_words(v.kind);
        words[v.name] = !name.empty() ? friendly_label(name) : std::string(kind) + ' ' + std::to_string(++count[kind]);
    }
    return words;
}

std::string carry_small_edits(script::AuthoredGraph& g, const script::NodeCatalog& catalog, std::span<const model::ScriptConstEdit> values,
                              std::span<const StockEdit> steps) {
    script::GraphConstEdits valued = script::apply_const_edits(std::move(g), values);
    g = std::move(valued.graph);
    if (!valued.missing.empty()) return "the new value of " + friendly_label(valued.missing.front());
    StepEditor editor(g, catalog);
    for (const StockEdit& edit : steps) {
        const bool exit_only = edit.kind == StockEditKind::Rewire || edit.kind == StockEditKind::DisableBranch;
        if (!(exit_only ? editor.change_exit(edit) : editor.take_out(edit))) return words_for(edit.kind);
    }
    return {};
}

Result<persist::AuthoredCommand> own_copy_of_stock_script(const model::Document& doc, std::shared_ptr<script::GraphStore> store, u64 asset,
                                                          std::string_view map, std::string_view graph, std::string_view lifted) {
    std::vector<model::ScriptConstEdit> values;
    std::ranges::copy_if(doc.script_const_edits, std::back_inserter(values), [&](const model::ScriptConstEdit& e) { return e.asset == asset; });
    const std::vector<StockEdit> steps = script::stock_edits_of(doc, asset);
    const script::NodeCatalog*    catalog = script_catalog();
    Result<script::AuthoredGraph> parsed = script::parse_graph(lifted);
    if (!parsed.has_value()) return std::vector<Diagnostic>(parsed.diagnostics().begin(), parsed.diagnostics().end());
    std::string lost;
    if (!values.empty() || !steps.empty()) lost = catalog != nullptr ? carry_small_edits(parsed.value(), *catalog, values, steps) : std::string("your changes");
    if (!lost.empty()) {
        return std::vector{Diagnostic{Severity::Blocking, "SCR.OWN_COPY.EDIT",
                                      "A copy can't take along " + lost + ", so nothing was changed. Undo that change first, or keep the game's script as it is.",
                                      {}, {}}};
    }
    name_variables(parsed.value(), asset);
    Result<persist::AuthoredCommand> opened = open_stock_graph_text(doc, std::move(store), asset, map, graph, script::serialize(parsed.value()));
    if (!opened.has_value() || (values.empty() && steps.empty())) return opened;

    std::vector<persist::AuthoredCommand> parts;
    parts.push_back(std::move(opened.value()));
    const std::string label = "Make my own copy with its changes";
    for (const model::ScriptConstEdit& e : values) {
        Result<persist::AuthoredCommand> cleared = persist::author_clear_script_const(doc, asset, e.node, e.port, label);
        if (!cleared.has_value()) return cleared;
        parts.push_back(std::move(cleared.value()));
    }
    if (!steps.empty()) {
        Result<persist::AuthoredCommand> cleared = persist::author_set_stock_graph_edits(doc, asset, {}, label);
        if (!cleared.has_value()) return cleared;
        parts.push_back(std::move(cleared.value()));
    }
    return persist::author_compound(std::move(parts), label);
}

}  // namespace echo::ui
