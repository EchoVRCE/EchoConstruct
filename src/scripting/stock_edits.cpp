#include <echo/scripting/stock_edits.hpp>

#include <algorithm>
#include <cstdio>
#include <string>

namespace echo::script {
namespace {

Diagnostic block(std::string code, u64 node, std::string message) {
    char subject[24];
    std::snprintf(subject, sizeof subject, "node %016llx", static_cast<unsigned long long>(node));
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.subject = subject;
    d.message = std::move(message);
    return d;
}

bool has_incoming(const std::vector<LiftedExitEntry>& rows, u64 node) {
    return std::any_of(rows.begin(), rows.end(), [&](const LiftedExitEntry& e) { return e.to == node; });
}

// The distinct targets of `node`'s exits, at most two (enough to tell none, one and several apart).
std::vector<u64> successors(const std::vector<LiftedExitEntry>& rows, u64 node) {
    std::vector<u64> out;
    for (const LiftedExitEntry& e : rows) {
        if (e.from != node || std::find(out.begin(), out.end(), e.to) != out.end()) continue;
        out.push_back(e.to);
        if (out.size() == 2) break;
    }
    return out;
}

// Exits into `node` go to `to`, or are dropped (the exit ends) when `to` is kExitEnds.
void reroute_incoming(std::vector<LiftedExitEntry>& rows, u64 node, u64 to) {
    if (to == kExitEnds) {
        std::erase_if(rows, [&](const LiftedExitEntry& e) { return e.to == node; });
        return;
    }
    for (LiftedExitEntry& e : rows)
        if (e.to == node) e.to = to;
}

}  // namespace

Result<std::vector<LiftedExitEntry>> apply_stock_edits(std::span<const LiftedExitEntry> stock,
                                                       std::span<const StockEdit> edits) {
    std::vector<LiftedExitEntry> rows(stock.begin(), stock.end());
    for (const StockEdit& edit : edits) {
        switch (edit.kind) {
        case StockEditKind::Rewire:
        case StockEditKind::DisableBranch: {
            const auto row = std::find_if(rows.begin(), rows.end(), [&](const LiftedExitEntry& e) {
                return e.from == edit.node && e.pin_key == edit.pin_key;
            });
            if (row == rows.end())
                return std::vector{block("SCR.EDIT.NO_EXIT", edit.node, "the node has no exit on that pin.")};
            if (edit.kind == StockEditKind::DisableBranch) {
                rows.erase(row);
                break;
            }
            if (edit.to == 0 || edit.to == kExitEnds)
                return std::vector{block("SCR.EDIT.TARGET", edit.node, "a rewired exit needs a target node.")};
            row->to = edit.to;
            break;
        }
        case StockEditKind::Bypass:
        case StockEditKind::DeleteNode: {
            if (!has_incoming(rows, edit.node))
                return std::vector{block("SCR.EDIT.NO_INCOMING", edit.node,
                                         "no exit leads into this node; an event starts it, so it cannot be skipped.")};
            const std::vector<u64> next = successors(rows, edit.node);
            if (edit.kind == StockEditKind::Bypass) {
                if (next.size() > 1)
                    return std::vector{block("SCR.EDIT.FORK", edit.node,
                                             "the node branches; rewire its incoming exits to the branch you want instead.")};
                if (next.size() == 1 && next.front() == edit.node)
                    return std::vector{block("SCR.EDIT.LOOP", edit.node, "the node's only exit leads back to itself.")};
                reroute_incoming(rows, edit.node, next.empty() ? kExitEnds : next.front());
                break;
            }
            const bool one_way_on = next.size() == 1 && next.front() != edit.node;
            reroute_incoming(rows, edit.node, one_way_on ? next.front() : kExitEnds);
            std::erase_if(rows, [&](const LiftedExitEntry& e) { return e.from == edit.node; });
            break;
        }
        }
    }
    return rows;
}

Result<NextNodePatch> export_stock_edits(const ScriptModule& stock, std::span<const LiftedExitEntry> table,
                                         std::span<const StockEdit> edits) {
    auto edited = apply_stock_edits(table, edits);
    if (!edited.ok()) return std::vector<Diagnostic>(edited.diagnostics().begin(), edited.diagnostics().end());
    auto patch = patch_next_node(stock, edited.value());
    if (!patch.ok()) return patch;
    if (Status verified = verify_next_node_patch(stock.dll(), patch.value()); !verified.ok())
        return std::vector<Diagnostic>(verified.diagnostics().begin(), verified.diagnostics().end());
    return patch;
}

}  // namespace echo::script
