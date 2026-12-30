#include <echo/scripting/stock_structure.hpp>

#include <echo/foundation/data_overlay.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/scripting/lift.hpp>
#include <echo/scripting/script_module.hpp>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <unordered_map>

namespace echo::script {
namespace {

namespace fs = std::filesystem;

Diagnostic refusal(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    return d;
}

std::vector<Diagnostic> copy_diagnostics(std::span<const Diagnostic> d) { return {d.begin(), d.end()}; }

bool read_file(const fs::path& path, std::vector<u8>& bytes) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return false;
    bytes.resize(static_cast<std::size_t>(in.tellg()));
    in.seekg(0);
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(in);
}

// Why X1a cannot rebuild this script's next_node, in words for the tooltip; empty when it can.
std::string patch_refusal(const ScriptModule& module, const LiftFacts& facts, const LiftStats& stats) {
    if (stats.open_paths || !facts.default_exits.empty())
        return "Read-only: some of this script's exits depend on values the patcher cannot rebuild yet.";
    const auto stock = export_stock_edits(module, facts.exit_table, {});
    if (stock.ok()) return {};
    const Diagnostic& d = stock.diagnostics().front();
    if (d.code.rfind("SCR.NEXTNODE.NO_REFERENCE", 0) == 0)
        return "Read-only: this script only holds values. It has no next-node step to change.";
    return "Read-only: the patcher cannot rebuild this script (" + d.code + ": " + d.message + ").";
}

}  // namespace

Result<StockStructure> open_stock_structure(const fs::path& corpus, u64 asset, const NodeClassTable& fallback) {
    auto view = view_graph(corpus, asset, fallback);
    if (!view.ok()) return copy_diagnostics(view.diagnostics());

    const fs::path file = echo::data_file(corpus, "StreamingScriptWin10", foundation::deployed_game_name(asset).value_or(std::string()), asset);
    std::vector<u8> container;
    if (!read_file(file, container)) return std::vector{refusal("SCR.VIEW.NO_SCRIPT", "cannot read the game's script " + echo::path_utf8(file.filename()))};
    auto module = ScriptModule::open(std::move(container), hex64(asset));
    if (!module.ok()) return copy_diagnostics(module.diagnostics());
    LiftFacts facts;
    facts.asset = hex64(asset);
    const auto lifted = lift_next_node(module.value(), facts);
    if (!lifted.ok()) return copy_diagnostics(lifted.diagnostics());

    StockStructure s;
    s.asset = asset;
    s.view = view.value();
    s.stock = facts.exit_table;
    std::sort(s.stock.begin(), s.stock.end(), [](const LiftedExitEntry& a, const LiftedExitEntry& b) {
        return a.from != b.from ? a.from < b.from : a.pin_key < b.pin_key;
    });
    s.not_editable = patch_refusal(module.value(), facts, lifted.value());
    if (s.not_editable.empty()) s.module = std::make_shared<const ScriptModule>(std::move(module.value()));
    return s;
}

StockView stock_view(const StockStructure& s, std::span<const StockEdit> edits) {
    StockView out;
    std::unordered_map<u64, std::size_t> index;
    const ScriptGraph& g = s.view->graph;
    out.nodes.reserve(g.nodes.size());
    for (std::size_t i = 0; i < g.nodes.size(); ++i) {
        const NodeInstance& n = g.nodes[i];
        StockViewNode node;
        node.id = n.id.raw;
        node.label = node_label(n, i + 1);
        node.unknown = n.type_class.empty();
        if (i < s.view->positions.size()) node.at = s.view->positions[i];
        index.emplace(node.id, out.nodes.size());
        out.nodes.push_back(std::move(node));
    }
    // An exit endpoint the view has no node for still gets one, so no exit is hidden.
    const auto node_for = [&](u64 id) -> StockViewNode& {
        auto [it, added] = index.emplace(id, out.nodes.size());
        if (added) {
            const float row = static_cast<float>(out.nodes.size());
            out.nodes.push_back({id, "Unknown node #" + std::to_string(out.nodes.size() + 1), true, {-400.0f, row * 80.0f}, {}});
        }
        return out.nodes[it->second];
    };
    for (const LiftedExitEntry& e : s.stock) {
        node_for(e.from).exits.push_back(e.pin_key);
        if (e.to != kExitEnds) node_for(e.to);
    }

    std::vector<LiftedExitEntry> edited = s.stock;
    if (!edits.empty()) {
        // The panel only stores lists add_stock_edit accepted, so a refusal here means a stale store.
        if (auto applied = apply_stock_edits(s.stock, edits); applied.ok()) edited = std::move(applied.value());
    }
    for (const LiftedExitEntry& e : edited) {
        if (e.to == kExitEnds) continue;
        node_for(e.to);
        out.links.push_back({e.from, e.pin_key, e.to});
    }
    return out;
}

Result<std::vector<StockEdit>> add_stock_edit(const StockStructure& s, std::span<const StockEdit> made, StockEdit edit) {
    if (!s.not_editable.empty()) return std::vector{refusal("SCR.EDIT.READ_ONLY", s.not_editable)};
    std::vector<StockEdit> next(made.begin(), made.end());
    next.push_back(edit);
    if (auto applied = apply_stock_edits(s.stock, next); !applied.ok()) return copy_diagnostics(applied.diagnostics());
    return next;
}

std::string stock_exit_label(u64 pin_key) {
    if (pin_key < 0x10000) return "exit " + std::to_string(pin_key);
    return foundation::id_name(pin_key, foundation::IdKind::Pin);
}

}  // namespace echo::script
