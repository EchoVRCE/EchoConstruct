// X1c: the stock graph edit kind (one asset's ordered StockGraphEdit list) and its byte layout, which the
// snapshot's stock graph section shares.
#include <echo/persistence/stock_graph_edits.hpp>

#include <echo/document-model/commands.hpp>

#include <algorithm>
#include <array>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "journal_entry.hpp"

namespace echo::persist {
namespace {

constexpr std::string_view kSetStockGraphEdits = "SetStockGraphEdits";
constexpr u8               kLastStockEditKind = 3;   // script::StockEditKind::DeleteNode
constexpr std::size_t      kOpBytes = 1 + 8 + 8 + 8;

class SetStockGraphEditsCommand final : public model::Command {
public:
    SetStockGraphEditsCommand(u64 asset, std::vector<model::StockGraphEdit> next,
                              std::vector<model::StockGraphEdit> previous, std::string label)
        : asset_(asset), next_(std::move(next)), previous_(std::move(previous)), label_(std::move(label)) {}
    void        apply(model::DocumentEditor& e) override { e.set_stock_graph_edits(asset_, next_); }
    void        revert(model::DocumentEditor& e) override { e.set_stock_graph_edits(asset_, previous_); }
    std::string label() const override { return label_; }
    // Every gesture is its own undo step.
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override {
        return sizeof(*this) + (next_.size() + previous_.size()) * sizeof(model::StockGraphEdit) + label_.size();
    }

private:
    u64                                asset_;
    std::vector<model::StockGraphEdit> next_;
    std::vector<model::StockGraphEdit> previous_;
    std::string                        label_;
};

bool known_kinds(const std::vector<model::StockGraphEdit>& ops) {
    return std::all_of(ops.begin(), ops.end(), [](const model::StockGraphEdit& op) { return op.kind <= kLastStockEditKind; });
}

AuthoredCommand make_step(u64 asset, std::vector<model::StockGraphEdit> next, std::vector<model::StockGraphEdit> previous,
                          std::string label) {
    ByteWriter w;
    w.u64v(asset);
    journal::write_stock_graph_ops(w, next);
    journal::write_stock_graph_ops(w, previous);
    w.str(label);
    AuthoredCommand out;
    out.entry.kind = std::string(kSetStockGraphEdits);
    out.entry.payload = w.take();
    out.command = std::make_unique<SetStockGraphEditsCommand>(asset, std::move(next), std::move(previous), std::move(label));
    return out;
}

AuthoredCommand read_step(ByteReader& r, const model::Document*, bool*) {
    const u64                          asset = r.u64v();
    std::vector<model::StockGraphEdit> next;
    std::vector<model::StockGraphEdit> previous;
    if (!journal::read_stock_graph_ops(r, next) || !journal::read_stock_graph_ops(r, previous)) return {};
    std::string label = r.str();
    if (!r.ok()) return {};
    return make_step(asset, std::move(next), std::move(previous), std::move(label));
}

AuthoredCommand sample_step() {
    return make_step(0x08317e89cc3ae611ull, {{1, 0x1234, 0, 0}, {0, 0x5678, 2, 0x9abc}}, {}, "Bypass");
}

}  // namespace

namespace journal {

void write_stock_graph_ops(ByteWriter& w, const std::vector<model::StockGraphEdit>& ops) {
    w.u32v(static_cast<u32>(ops.size()));
    for (const model::StockGraphEdit& op : ops) {
        w.u8v(op.kind);
        w.u64v(op.node);
        w.u64v(op.pin_key);
        w.u64v(op.to);
    }
}

bool read_stock_graph_ops(ByteReader& r, std::vector<model::StockGraphEdit>& ops) {
    const u32 count = r.u32v();
    if (!r.plausible(count, kOpBytes)) return false;
    ops.clear();
    ops.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        model::StockGraphEdit op;
        op.kind = r.u8v();
        op.node = r.u64v();
        op.pin_key = r.u64v();
        op.to = r.u64v();
        ops.push_back(op);
    }
    return r.ok() && known_kinds(ops);
}

std::span<const Entry> stock_graph_journal_entries() noexcept {
    static const std::array<Entry, 1> kEntries{{{kSetStockGraphEdits, &read_step, &sample_step}}};
    return kEntries;
}

}  // namespace journal

Result<AuthoredCommand> author_set_stock_graph_edits(const model::Document& doc, u64 asset,
                                                     std::vector<model::StockGraphEdit> next, std::string label) {
    if (!known_kinds(next)) {
        Diagnostic d;
        d.severity = Severity::Blocking;
        d.code = "PRJ.STOCK_EDIT.KIND";
        d.message = "This change to a game script is of a kind this version of the editor does not know, so it was not made. Copy details and report it.";
        return Result<AuthoredCommand>(std::vector<Diagnostic>{std::move(d)});
    }
    std::vector<model::StockGraphEdit> previous;
    if (const model::StockGraphEdits* row = model::find_stock_graph_edits(doc, asset)) previous = row->ops;
    return Result<AuthoredCommand>(make_step(asset, std::move(next), std::move(previous), std::move(label)));
}

}  // namespace echo::persist
