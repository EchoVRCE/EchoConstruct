// LIGHTFIX29: the kept-bake list's command and byte layout, which the snapshot's kept-bake section shares.
#include <echo/persistence/kept_bakes.hpp>

#include <echo/document-model/commands.hpp>

#include <algorithm>
#include <array>
#include <memory>
#include <string>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "journal_entry.hpp"

namespace echo::persist {
namespace {

constexpr std::string_view kSetKeptBakes = "SetKeptBakes";

class SetKeptBakesCommand final : public model::Command {
public:
    SetKeptBakesCommand(std::vector<ActorNameHash> next, std::vector<ActorNameHash> previous, std::string label)
        : next_(std::move(next)), previous_(std::move(previous)), label_(std::move(label)) {}
    void        apply(model::DocumentEditor& e) override { e.set_kept_bakes(next_); }
    void        revert(model::DocumentEditor& e) override { e.set_kept_bakes(previous_); }
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return CommandId{0}; }   // every toggle is its own undo step
    std::size_t approx_bytes() const override {
        return sizeof(*this) + (next_.size() + previous_.size()) * sizeof(ActorNameHash) + label_.size();
    }

private:
    std::vector<ActorNameHash> next_;
    std::vector<ActorNameHash> previous_;
    std::string                label_;
};

AuthoredCommand make_step(std::vector<ActorNameHash> next, std::vector<ActorNameHash> previous, std::string label) {
    std::sort(next.begin(), next.end());
    next.erase(std::unique(next.begin(), next.end()), next.end());
    ByteWriter w;
    journal::write_kept_bakes(w, next);
    journal::write_kept_bakes(w, previous);
    w.str(label);
    AuthoredCommand out;
    out.entry.kind = std::string(kSetKeptBakes);
    out.entry.payload = w.take();
    out.command = std::make_unique<SetKeptBakesCommand>(std::move(next), std::move(previous), std::move(label));
    return out;
}

AuthoredCommand read_step(ByteReader& r, const model::Document*, bool*) {
    std::vector<ActorNameHash> next, previous;
    if (!journal::read_kept_bakes(r, next) || !journal::read_kept_bakes(r, previous)) return {};
    std::string label = r.str();
    if (!r.ok()) return {};
    return make_step(std::move(next), std::move(previous), std::move(label));
}

AuthoredCommand sample_step() {
    return make_step({ActorNameHash{0x1122334455667788ull}, ActorNameHash{0x8877665544332211ull}},
                     {ActorNameHash{0x1122334455667788ull}}, "Keep original bake");
}

}  // namespace

namespace journal {

void write_kept_bakes(ByteWriter& w, const std::vector<ActorNameHash>& nodeids) {
    w.u32v(static_cast<u32>(nodeids.size()));
    for (const ActorNameHash n : nodeids) w.u64v(static_cast<u64>(n));
}

// Refuses a list that is not sorted and unique, the only form Document::kept_bakes holds.
bool read_kept_bakes(ByteReader& r, std::vector<ActorNameHash>& nodeids) {
    const u32 count = r.u32v();
    if (!r.plausible(count, 8)) return false;
    nodeids.clear();
    nodeids.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        const ActorNameHash n{r.u64v()};
        if (!nodeids.empty() && !(nodeids.back() < n)) return false;
        nodeids.push_back(n);
    }
    return r.ok();
}

std::span<const Entry> kept_bake_journal_entries() noexcept {
    static const std::array<Entry, 1> kEntries{{{kSetKeptBakes, &read_step, &sample_step}}};
    return kEntries;
}

}  // namespace journal

AuthoredCommand author_set_kept_bakes(const model::Document& doc, std::vector<ActorNameHash> next, std::string label) {
    return make_step(std::move(next), doc.kept_bakes, std::move(label));
}

Result<AuthoredCommand> author_delete_and_unpin(const model::Document& doc, std::span<const ActorId> ids) {
    Result<AuthoredCommand> removed = author_delete(doc, ids);
    if (!removed.ok() || doc.kept_bakes.empty()) return removed;
    // A deleted actor takes its descendants with it: walk each actor's parent chain to a deleted one.
    std::unordered_set<u64> deleted(ids.size());
    for (const ActorId id : ids) deleted.insert(static_cast<u64>(id));
    std::unordered_map<u64, std::optional<ActorId>> parent_of;
    parent_of.reserve(doc.actors.size());
    for (const model::Actor& a : doc.actors) parent_of.emplace(static_cast<u64>(a.id), a.parent);
    const auto goes = [&](const model::Actor& a) {
        std::optional<ActorId> at = a.id;
        for (std::size_t depth = 0; at && depth <= doc.actors.size(); ++depth) {
            if (deleted.contains(static_cast<u64>(*at))) return true;
            const auto it = parent_of.find(static_cast<u64>(*at));
            at = it == parent_of.end() ? std::nullopt : it->second;
        }
        return false;
    };
    std::unordered_set<u64> gone_nodeids;
    for (const model::Actor& a : doc.actors) {
        if (goes(a)) gone_nodeids.insert(static_cast<u64>(a.nodeid));
    }
    std::vector<ActorNameHash> kept;
    for (const ActorNameHash n : doc.kept_bakes) {
        if (!gone_nodeids.contains(static_cast<u64>(n))) kept.push_back(n);
    }
    if (kept.size() == doc.kept_bakes.size()) return removed;
    const std::string label = removed.value().command->label();
    std::vector<AuthoredCommand> parts;
    parts.push_back(std::move(removed.value()));
    parts.push_back(make_step(std::move(kept), doc.kept_bakes, label));
    return author_compound(std::move(parts), label);
}

}  // namespace echo::persist
