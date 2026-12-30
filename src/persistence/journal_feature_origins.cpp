// FW-ORIGIN (2.7): Document::feature_origins, its journal step (which the snapshot's records section shares) and the
// one authoring call that writes it.
#include <echo/persistence/feature_origins.hpp>

#include <algorithm>
#include <array>
#include <memory>
#include <cstddef>
#include <optional>
#include <cstring>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "journal_entry.hpp"

namespace echo::persist {
namespace {

constexpr std::string_view kSetFeatureOrigins = "SetFeatureOrigins";
constexpr std::string_view kCompoundKind      = "Compound";   // project.cpp's compound entry
constexpr std::size_t      kMinOriginBytes    = 1 + 8 + 4 + 4 + 8 + 4 + 1;

bool triple_less(const model::FeatureOrigin& a, const model::FeatureOrigin& b) {
    return std::tie(a.subject, a.key, a.gate) < std::tie(b.subject, b.key, b.gate);
}

// The order and uniqueness DocumentEditor::set_feature_origins gives, so a step's `next` is exactly what it stores.
std::vector<model::FeatureOrigin> canonical(std::vector<model::FeatureOrigin> rows) {
    std::stable_sort(rows.begin(), rows.end(), triple_less);
    std::vector<model::FeatureOrigin> out;
    out.reserve(rows.size());
    for (model::FeatureOrigin& row : rows) {
        if (!out.empty() && !triple_less(out.back(), row)) out.back() = std::move(row);
        else out.push_back(std::move(row));
    }
    return out;
}

class SetFeatureOriginsCommand final : public model::Command {
public:
    SetFeatureOriginsCommand(std::vector<model::FeatureOrigin> next, std::vector<model::FeatureOrigin> previous,
                             std::string label)
        : next_(std::move(next)), previous_(std::move(previous)), label_(std::move(label)) {}

    void        apply(model::DocumentEditor& e) override { e.set_feature_origins(next_); }
    void        revert(model::DocumentEditor& e) override {
        e.set_feature_origins(journal::origin_mutant() == journal::OriginMutant::UndoKeeps ? next_ : previous_);
    }
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override {
        std::size_t bytes = sizeof(*this) + label_.size();
        for (const auto* rows : {&next_, &previous_})
            for (const model::FeatureOrigin& row : *rows) bytes += sizeof(row) + row.gate.size() + row.graph.size();
        return bytes;
    }

private:
    std::vector<model::FeatureOrigin> next_;
    std::vector<model::FeatureOrigin> previous_;
    std::string                       label_;
};

// FWR-30 R2 (R6-1): the byte after the label of a step written while Document::damaged_feature_origins is non-empty.
// Such a step's `previous` lacks the rows only the damaged bytes hold, so it never proves the history complete. It is
// part of the journaled step, so it survives Save and reopen; an undamaged map's step has no tail, as before.
constexpr u8 kWrittenWhileDamaged = 1;

AuthoredCommand make_step(std::vector<model::FeatureOrigin> next, std::vector<model::FeatureOrigin> previous,
                          std::string label, bool written_while_damaged) {
    ByteWriter w;
    journal::write_feature_origins(w, next);
    journal::write_feature_origins(w, previous);
    w.str(label);
    if (written_while_damaged) w.u8v(kWrittenWhileDamaged);
    AuthoredCommand out;
    out.entry.kind    = std::string(kSetFeatureOrigins);
    out.entry.payload = w.take();
    out.command       = std::make_unique<SetFeatureOriginsCommand>(std::move(next), std::move(previous), std::move(label));
    return out;
}

bool read_payload(ByteReader& r, std::vector<model::FeatureOrigin>& next, std::vector<model::FeatureOrigin>& previous) {
    return journal::read_feature_origins(r, next) && journal::read_feature_origins(r, previous);
}

// What follows a SetFeatureOrigins label: nothing, or the damaged mark. nullopt: anything else, so the step does not read.
std::optional<bool> read_damaged_mark(ByteReader& r) {
    if (!r.ok()) return std::nullopt;
    if (r.exhausted()) return false;
    const u8 mark = r.u8v();
    if (!r.ok() || !r.exhausted() || mark != kWrittenWhileDamaged) return std::nullopt;
    return true;
}

AuthoredCommand read_step(ByteReader& r, const model::Document*, bool*) {
    std::vector<model::FeatureOrigin> next, previous;
    if (!read_payload(r, next, previous)) return {};
    std::string label = r.str();
    const std::optional<bool> damaged = read_damaged_mark(r);
    if (!damaged) return {};
    return make_step(std::move(next), std::move(previous), std::move(label), *damaged);
}

AuthoredCommand sample_step() {
    model::FeatureOrigin zone;
    zone.subject = model::FeatureOrigin::Subject::Actor;
    zone.key     = 0x0123456789ABCDEFull;
    zone.gate    = "volume:push";
    zone.graph   = "fw_push_zone";
    zone.group   = 7;
    zone.index   = 2;
    model::FeatureOrigin mode;
    mode.subject = model::FeatureOrigin::Subject::ModeGraph;
    mode.graph   = "sample_mode";
    mode.key     = mode_graph_origin_key(mode.graph);
    mode.gate    = "parts.score_while_held";
    mode.carry   = false;
    return make_step(canonical({zone, mode}), {}, "Place push zone", false);
}

// FWR-11: the step "Rebuild origin records" journals. Its payload starts like SetFeatureOrigins' (next, previous), so
// the history walk reads both kinds alike, then holds the damaged bodies it retires, so Undo brings them back.
constexpr std::string_view kRebuildFeatureOrigins = "RebuildFeatureOrigins";

class RebuildFeatureOriginsCommand final : public model::Command {
public:
    RebuildFeatureOriginsCommand(std::vector<model::FeatureOrigin> next, std::vector<model::FeatureOrigin> previous,
                                 std::vector<std::vector<u8>> damaged, std::string label)
        : next_(std::move(next)), previous_(std::move(previous)), damaged_(std::move(damaged)), label_(std::move(label)) {}

    void apply(model::DocumentEditor& e) override {
        e.set_feature_origins(next_);
        e.set_damaged_feature_origins({});
    }
    void revert(model::DocumentEditor& e) override {
        if (journal::origin_mutant() == journal::OriginMutant::RebuildUndoKeeps) return;
        e.set_feature_origins(previous_);
        e.set_damaged_feature_origins(damaged_);
    }
    std::string label() const override { return label_; }
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override {
        std::size_t bytes = sizeof(*this) + label_.size();
        for (const auto* rows : {&next_, &previous_})
            for (const model::FeatureOrigin& row : *rows) bytes += sizeof(row) + row.gate.size() + row.graph.size();
        for (const std::vector<u8>& body : damaged_) bytes += body.size();
        return bytes;
    }

private:
    std::vector<model::FeatureOrigin> next_;
    std::vector<model::FeatureOrigin> previous_;
    std::vector<std::vector<u8>>      damaged_;
    std::string                       label_;
};

AuthoredCommand make_rebuild_step(std::vector<model::FeatureOrigin> next, std::vector<model::FeatureOrigin> previous,
                                  std::vector<std::vector<u8>> damaged, std::string label) {
    ByteWriter w;
    journal::write_feature_origins(w, next);
    journal::write_feature_origins(w, previous);
    w.u32v(static_cast<u32>(damaged.size()));
    for (const std::vector<u8>& body : damaged) w.blob(body);
    w.str(label);
    AuthoredCommand out;
    out.entry.kind    = std::string(kRebuildFeatureOrigins);
    out.entry.payload = w.take();
    out.command       = std::make_unique<RebuildFeatureOriginsCommand>(std::move(next), std::move(previous),
                                                                       std::move(damaged), std::move(label));
    return out;
}

AuthoredCommand read_rebuild_step(ByteReader& r, const model::Document*, bool*) {
    std::vector<model::FeatureOrigin> next, previous;
    if (!read_payload(r, next, previous)) return {};
    const u32 count = r.u32v();
    if (!r.plausible(count, 4)) return {};
    std::vector<std::vector<u8>> damaged;
    damaged.reserve(count);
    for (u32 i = 0; i < count && r.ok(); ++i) damaged.push_back(r.blob());
    std::string label = r.str();
    if (!r.ok()) return {};
    return make_rebuild_step(std::move(next), std::move(previous), std::move(damaged), std::move(label));
}

AuthoredCommand sample_rebuild_step() {
    model::FeatureOrigin kept;
    kept.subject = model::FeatureOrigin::Subject::Actor;
    kept.key     = 0x0123456789ABCDEFull;
    kept.gate    = "volume:push";
    model::FeatureOrigin unproven = kept;
    unproven.key  = 0x00FEDCBA98765432ull;
    unproven.gate = std::string(kUnprovenOriginGate);
    return make_rebuild_step(canonical({kept, unproven}), {}, {{0x01, 0x02, 0x03}}, "Rebuild origin records");
}

// Every records table the kept journal holds, at any depth. `proves`: the first records step is an ordinary one whose
// `previous` is empty, so the history reaches back past the first record ever made.
struct HistoryTables {
    std::vector<model::FeatureOrigin> rows;
    bool                              seen_first{};
    bool                              proves{};
    bool                              unreadable{};
};

void collect_tables(const JournaledCommand& entry, HistoryTables& out) {
    ByteReader r(entry.payload);
    if (entry.kind == kSetFeatureOrigins || entry.kind == kRebuildFeatureOrigins) {
        std::vector<model::FeatureOrigin> next, previous;
        if (!read_payload(r, next, previous)) {
            out.unreadable = true;
            return;
        }
        bool written_while_damaged = false;
        if (entry.kind == kSetFeatureOrigins) {
            r.str();
            const std::optional<bool> damaged = read_damaged_mark(r);
            if (!damaged) out.unreadable = true;
            written_while_damaged = damaged.value_or(true)
                                    && journal::origin_mutant() != journal::OriginMutant::RebuildDamagedStepProves;
        }
        if (!out.seen_first) {
            out.seen_first = true;
            out.proves     = entry.kind == kSetFeatureOrigins && previous.empty() && !written_while_damaged;
        }
        out.rows.insert(out.rows.end(), next.begin(), next.end());
        out.rows.insert(out.rows.end(), previous.begin(), previous.end());
        return;
    }
    if (entry.kind != kCompoundKind) return;
    r.str();
    const u32 count = r.u32v();
    if (!r.plausible(count, 4 + 8)) {
        out.unreadable = true;
        return;
    }
    for (u32 i = 0; i < count; ++i) {
        JournaledCommand part;
        part.kind    = r.str();
        part.payload = r.blob();
        if (!r.ok()) {
            out.unreadable = true;
            return;
        }
        collect_tables(part, out);
    }
}

}  // namespace

namespace journal {

void write_feature_origins(ByteWriter& w, const std::vector<model::FeatureOrigin>& rows) {
    w.u32v(static_cast<u32>(rows.size()));
    for (const model::FeatureOrigin& row : rows) {
        w.u8v(static_cast<u8>(row.subject));
        w.u64v(row.key);
        w.str(row.gate);
        w.str(row.graph);
        w.u64v(row.group);
        w.u32v(row.index);
        w.boolv(row.carry);
    }
}

bool read_feature_origins(ByteReader& r, std::vector<model::FeatureOrigin>& out) {
    out.clear();
    const u32 count = r.u32v();
    if (!r.plausible(count, kMinOriginBytes)) return false;
    out.reserve(count);
    for (u32 i = 0; i < count && r.ok(); ++i) {
        model::FeatureOrigin row;
        const u8 subject = r.u8v();
        if (subject > static_cast<u8>(model::FeatureOrigin::Subject::ModeGraph)) return false;
        row.subject = static_cast<model::FeatureOrigin::Subject>(subject);
        row.key     = r.u64v();
        row.gate    = r.str();
        row.graph   = r.str();
        row.group   = r.u64v();
        row.index   = r.u32v();
        const u8 carry = r.u8v();
        if (!r.ok() || carry > 1 || row.gate.empty()) return false;
        row.carry = carry == 1;
        if (row.subject == model::FeatureOrigin::Subject::ModeGraph
            && (row.graph.empty() || row.key != mode_graph_origin_key(row.graph))) {
            return false;
        }
        if (!out.empty() && !triple_less(out.back(), row)) return false;   // sorted and unique on the triple
        out.push_back(std::move(row));
    }
    return r.ok();
}

bool holds_feature_origin_step(const JournaledCommand& entry) {
    ByteReader r(entry.payload);
    if (entry.kind == kSetFeatureOrigins) {
        std::vector<model::FeatureOrigin> next, previous;
        return !read_payload(r, next, previous) || next != previous;
    }
    if (entry.kind == kRebuildFeatureOrigins) return true;   // it always retires a damaged body
    if (entry.kind != kCompoundKind) return false;
    r.str();
    const u32 count = r.u32v();
    if (!r.plausible(count, 4 + 8)) return true;
    for (u32 i = 0; i < count; ++i) {
        JournaledCommand part;
        part.kind    = r.str();
        part.payload = r.blob();
        if (!r.ok() || holds_feature_origin_step(part)) return true;
    }
    return false;
}

std::span<const Entry> feature_origin_journal_entries() noexcept {
    static const std::array<Entry, 2> kEntries{{{kSetFeatureOrigins, &read_step, &sample_step},
                                                {kRebuildFeatureOrigins, &read_rebuild_step, &sample_rebuild_step}}};
    return kEntries;
}

}  // namespace journal

std::optional<AuthoredCommand> author_set_feature_origins(const model::Document& doc,
                                                          std::span<const model::FeatureOrigin> added,
                                                          std::span<const model::FeatureOrigin> removed,
                                                          std::string label) {
    const bool keep_empty = journal::origin_mutant() == journal::OriginMutant::EmptyStepJournaled;
    if (!keep_empty && added.empty() && removed.empty()) return std::nullopt;
    std::vector<model::FeatureOrigin> gone(removed.begin(), removed.end());
    std::sort(gone.begin(), gone.end(), triple_less);
    std::vector<model::FeatureOrigin> next;
    next.reserve(doc.feature_origins.size() + added.size());
    for (const model::FeatureOrigin& row : doc.feature_origins) {
        if (!std::binary_search(gone.begin(), gone.end(), row, triple_less)) next.push_back(row);
    }
    next.insert(next.end(), added.begin(), added.end());
    next = canonical(std::move(next));
    if (!keep_empty && next == doc.feature_origins) return std::nullopt;   // J1: an FW entry always changes a record
    return make_step(std::move(next), doc.feature_origins, std::move(label), !doc.damaged_feature_origins.empty());
}


namespace {

HistoryTables read_history(std::span<const JournaledCommand> kept_journal) {
    HistoryTables history;
    for (const JournaledCommand& entry : kept_journal) collect_tables(entry, history);
    return history;
}

bool complete(const HistoryTables& history) {
    if (journal::origin_mutant() == journal::OriginMutant::RebuildHistoryDistrusted) return false;
    return history.proves && !history.unreadable;
}

}  // namespace

bool origin_history_complete(std::span<const JournaledCommand> kept_journal) { return complete(read_history(kept_journal)); }

std::optional<OriginRebuild> author_rebuild_feature_origins(const model::Document& doc,
                                                            std::span<const JournaledCommand> kept_journal,
                                                            std::span<const std::string> graph_names,
                                                            std::span<const model::FeatureOrigin> recognised,
                                                            std::string label) {
    using Subject = model::FeatureOrigin::Subject;
    if (doc.damaged_feature_origins.empty()) return std::nullopt;
    const bool drops_gates = journal::origin_mutant() == journal::OriginMutant::RebuildDropsGates;

    // R1. Recogniser rows go first, so that for a triple a kept row's fields win, and the current row's last of all.
    HistoryTables history;
    if (!drops_gates) history = read_history(kept_journal);
    const bool history_complete = drops_gates || complete(history);
    std::vector<model::FeatureOrigin> rows;
    if (!history_complete) rows.assign(recognised.begin(), recognised.end());
    const std::size_t first_kept = rows.size();
    for (const std::vector<u8>& body : doc.damaged_feature_origins) {
        ByteReader r(body);
        std::vector<model::FeatureOrigin> before_damage;
        (void)journal::read_feature_origins(r, before_damage);   // a failed read keeps the rows before the damage
        rows.insert(rows.end(), before_damage.begin(), before_damage.end());
    }
    rows.insert(rows.end(), history.rows.begin(), history.rows.end());
    rows.insert(rows.end(), doc.feature_origins.begin(), doc.feature_origins.end());
    std::vector<model::FeatureOrigin> kept(rows.begin() + static_cast<std::ptrdiff_t>(first_kept), rows.end());
    std::ranges::sort(kept, triple_less);
    std::vector<model::FeatureOrigin> from_recognisers(rows.begin(), rows.begin() + static_cast<std::ptrdiff_t>(first_kept));
    std::ranges::sort(from_recognisers, triple_less);

    // R3b: a live subject the damaged bytes still name, with no row from any source, is a use of an unknown gate.
    if (!history_complete) {
        std::set<std::pair<Subject, u64>> covered;
        for (const model::FeatureOrigin& row : rows) covered.emplace(row.subject, row.key);
        struct Candidate {
            Subject     subject;
            u64         key;
            std::string graph;
        };
        std::vector<Candidate> candidates;
        candidates.reserve(doc.actors.size() + doc.resources.size() + graph_names.size());
        for (const model::Actor& a : doc.actors) candidates.push_back({Subject::Actor, static_cast<u64>(a.nodeid), {}});
        for (const model::Resource& res : doc.resources) candidates.push_back({Subject::Resource, static_cast<u64>(res.name), {}});
        for (const std::string& name : graph_names) candidates.push_back({Subject::ModeGraph, mode_graph_origin_key(name), name});

        std::unordered_multimap<u64, std::size_t> by_key;
        by_key.reserve(candidates.size());
        for (std::size_t i = 0; i < candidates.size(); ++i) by_key.emplace(candidates[i].key, i);
        std::vector<bool> named(candidates.size(), false);
        for (const std::vector<u8>& body : doc.damaged_feature_origins) {
            for (std::size_t at = 0; at + sizeof(u64) <= body.size(); ++at) {
                u64 value;
                std::memcpy(&value, body.data() + at, sizeof value);
                const auto [first, last] = by_key.equal_range(value);
                for (auto it = first; it != last; ++it) named[it->second] = true;
            }
        }
        const bool every_actor = journal::origin_mutant() == journal::OriginMutant::RebuildGatesEveryActor;
        for (std::size_t i = 0; i < candidates.size(); ++i) {
            Candidate& candidate = candidates[i];
            if (!named[i] && !(every_actor && candidate.subject == Subject::Actor)) continue;
            if (!covered.emplace(candidate.subject, candidate.key).second) continue;
            model::FeatureOrigin row;
            row.subject = candidate.subject;
            row.key     = candidate.key;
            row.gate    = std::string(kUnprovenOriginGate);
            row.graph   = std::move(candidate.graph);
            row.carry   = true;
            rows.push_back(std::move(row));
        }
    }

    // canonical(), except that a copy keeps carrying when any source says it does.
    std::stable_sort(rows.begin(), rows.end(), triple_less);
    std::vector<model::FeatureOrigin> next;
    next.reserve(rows.size());
    for (model::FeatureOrigin& row : rows) {
        if (!next.empty() && !triple_less(next.back(), row)) {
            const bool carry = next.back().carry || row.carry;
            next.back()       = std::move(row);
            next.back().carry = carry;
        } else {
            next.push_back(std::move(row));
        }
    }

    OriginRebuild out;
    out.history_complete = history_complete;
    for (const model::FeatureOrigin& row : next) {
        if (std::binary_search(doc.feature_origins.begin(), doc.feature_origins.end(), row, triple_less)) continue;
        out.added.push_back(row);
        if (std::binary_search(kept.begin(), kept.end(), row, triple_less)) {
            out.reasons.push_back(RebuildReason::Kept);
        } else if (std::binary_search(from_recognisers.begin(), from_recognisers.end(), row, triple_less)) {
            out.reasons.push_back(RebuildReason::Recognised);
        } else {
            out.reasons.push_back(RebuildReason::Damaged);
        }
    }
    out.step = make_rebuild_step(std::move(next), doc.feature_origins, doc.damaged_feature_origins, std::move(label));
    return out;
}

}  // namespace echo::persist
