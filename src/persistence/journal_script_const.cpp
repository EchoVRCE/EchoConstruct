// S4P: the SetScriptConst command kind (design step 2).
#include <echo/persistence/script_const.hpp>
#include <echo/document-model/commands.hpp>
#include <echo/foundation/primitives.hpp>
#include <algorithm>
#include <array>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "journal_entry.hpp"
#include "script_const_codec.hpp"

namespace echo::persist {
namespace {

constexpr std::string_view kSetScriptConst = "SetScriptConst";
using Row = std::optional<model::ScriptConstEdit>;

Diagnostic refuse(std::string code, std::string subject, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.subject = std::move(subject);
    d.message = std::move(message);
    return d;
}

class SetScriptConstCommand final : public model::Command {
public:
    SetScriptConstCommand(u64 asset, std::string node, std::string port, Row next, Row previous, std::string label)
        : asset_(asset), node_(std::move(node)), port_(std::move(port)), next_(std::move(next)),
          previous_(std::move(previous)), label_(std::move(label)) {}
    void apply(model::DocumentEditor& e) override { put(e, next_); }
    void revert(model::DocumentEditor& e) override { put(e, previous_); }
    std::string label() const override { return label_; }
    // Keyed by the use as well as the label: two uses edited under one label are two steps.
    CommandId coalesce_key() const override {
        const std::string key = std::string(kSetScriptConst) + '|' + std::to_string(asset_) + '|' + node_ + '|' + port_ + '|' + label_;
        return static_cast<CommandId>(static_cast<u64>(rad_hash(key)) | 1u);
    }
    std::size_t approx_bytes() const override {
        return sizeof(*this) + node_.size() + port_.size() + label_.size() + 2 * (node_.size() + port_.size()) +
               (next_ ? next_->site.size() : 0) + (previous_ ? previous_->site.size() : 0);
    }

private:
    void put(model::DocumentEditor& e, const Row& row) const {
        if (row) e.set_script_const_edit(*row);
        else e.clear_script_const_edit(asset_, node_, port_);
    }

    u64         asset_;
    std::string node_;
    std::string port_;
    Row         next_;
    Row         previous_;
    std::string label_;
};

void write_row(ByteWriter& w, const Row& row) {
    w.boolv(row.has_value());
    if (row) write_script_const(w, *row);
}

bool read_row(ByteReader& r, Row& row) {
    if (!r.boolv()) return r.ok();
    model::ScriptConstEdit e;
    if (!read_script_const(r, e)) return false;
    row = std::move(e);
    return true;
}

AuthoredCommand make_set_script_const(u64 asset, std::string node, std::string port, Row next, Row previous,
                                      std::string label) {
    ByteWriter w;
    w.u64v(asset);
    w.str(node);
    w.str(port);
    write_row(w, next);
    write_row(w, previous);
    w.str(label);
    AuthoredCommand out;
    out.entry.kind = std::string(kSetScriptConst);
    out.entry.payload = w.take();
    out.command = std::make_unique<SetScriptConstCommand>(asset, std::move(node), std::move(port), std::move(next),
                                                          std::move(previous), std::move(label));
    return out;
}

bool names_use(const Row& row, u64 asset, const std::string& node, const std::string& port) {
    return !row || (row->asset == asset && row->node == node && row->port == port);
}

AuthoredCommand read_set_script_const(ByteReader& r, const model::Document*, bool*) {
    const u64   asset = r.u64v();
    std::string node = r.str();
    std::string port = r.str();
    Row next, previous;
    if (!r.ok() || node.empty() || port.empty() || !read_row(r, next) || !read_row(r, previous)) return {};
    std::string label = r.str();
    if (!r.ok() || !names_use(next, asset, node, port) || !names_use(previous, asset, node, port)) return {};
    return make_set_script_const(asset, std::move(node), std::move(port), std::move(next), std::move(previous),
                                 std::move(label));
}

AuthoredCommand sample_set_script_const() {
    model::ScriptConstEdit next{0x1122334455667788ull, "node_00ab", "targetpos.x", 0x3F800000ull, {1, 1, 2, 3}};
    return make_set_script_const(next.asset, next.node, next.port, next, std::nullopt, "Script constant");
}

Row row_of(const model::Document& doc, u64 asset, std::string_view node, std::string_view port) {
    for (const model::ScriptConstEdit& e : doc.script_const_edits) {
        if (e.asset == asset && e.node == node && e.port == port) return e;
    }
    return std::nullopt;
}

}  // namespace

Result<AuthoredCommand> author_set_script_const(const model::Document& doc, model::ScriptConstEdit next, std::string label) {
    if (next.node.empty() || next.port.empty() || next.site.empty()) {
        return std::vector<Diagnostic>{refuse("PRJ.SCRIPT_CONST.KEY", next.node + "." + next.port,
                                              "The editor sent a script value change without saying which value. Nothing was changed; copy details and report it.")};
    }
    Row previous = row_of(doc, next.asset, next.node, next.port);
    const u64   asset = next.asset;
    std::string node = next.node;
    std::string port = next.port;
    return make_set_script_const(asset, std::move(node), std::move(port), std::move(next), std::move(previous), std::move(label));
}

Result<AuthoredCommand> author_clear_script_const(const model::Document& doc, u64 asset, std::string_view node,
                                                  std::string_view port, std::string label) {
    Row previous = row_of(doc, asset, node, port);
    if (!previous) {
        return std::vector<Diagnostic>{refuse("PRJ.SCRIPT_CONST.NONE", std::string(node) + "." + std::string(port),
                                              "This script value has no change of yours to remove; it already has the game's value.")};
    }
    return make_set_script_const(asset, std::string(node), std::string(port), std::nullopt, std::move(previous), std::move(label));
}

namespace journal {
std::span<const Entry> script_const_journal_entries() noexcept {
    static const std::array<Entry, 1> kEntries{{
        {kSetScriptConst, &read_set_script_const, &sample_set_script_const},
    }};
    return kEntries;
}
}  // namespace journal

}  // namespace echo::persist
