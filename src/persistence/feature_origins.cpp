// FW-ORIGIN (2.7): the schema stamp and the ModeGraph key. The journal step and author_set_feature_origins are in
// journal_feature_origins.cpp.
#include <echo/persistence/feature_origins.hpp>

#include <algorithm>
#include <cstddef>
#include <unordered_map>
#include <unordered_set>

#include "journal_entry.hpp"

#include <algorithm>
#include <functional>

namespace echo::persist {

namespace journal {
namespace {
OriginMutant g_origin_mutant = OriginMutant::None;
}  // namespace

void set_origin_mutant(OriginMutant mutant) noexcept { g_origin_mutant = mutant; }
OriginMutant origin_mutant() noexcept { return g_origin_mutant; }
}  // namespace journal

namespace {
bool holds_merge_data(const model::Document& doc) {
    if (doc.vis_zones.automatic || journal::quest_overrides_need_newer_editor(doc.quest_overrides)) return true;
    return std::ranges::any_of(doc.resources, [](const model::Resource& r) {
        const auto* edit = std::get_if<model::ModelEditBody>(&r.body);
        return edit != nullptr && !edit->lod_bands.empty();
    });
}
}  // namespace

SchemaVersion written_schema(const model::Document& doc, std::span<const JournaledCommand> kept_journal) {
    if (holds_merge_data(doc)) return {kMergeSchemaMajor, kCurrentSchema.minor};
    const SchemaVersion with_records{kOriginSchemaMajor, kCurrentSchema.minor};
    const journal::OriginMutant mutant = journal::origin_mutant();
    if (mutant == journal::OriginMutant::StampAlways4) return with_records;
    // Kept damaged records may hold uses, so 0.2.x must refuse the file honestly too.
    if (!doc.feature_origins.empty() || !doc.damaged_feature_origins.empty()) return with_records;
    if (mutant == journal::OriginMutant::StampIgnoresJournal) return kCurrentSchema;
    for (const JournaledCommand& entry : kept_journal) {
        if (journal::holds_feature_origin_step(entry)) return with_records;
    }
    return kCurrentSchema;
}

u64 mode_graph_origin_key(std::string_view graph_name) noexcept {
    u64 hash = 0xcbf29ce484222325ull;
    for (const char c : graph_name) {
        hash ^= static_cast<u8>(c);
        hash *= 0x100000001b3ull;
    }
    return hash;
}

std::optional<Diagnostic> damaged_origins_refusal(const model::Document& doc, std::string_view what) {
    if (journal::origin_mutant() == journal::OriginMutant::DamagedExports) return std::nullopt;
    if (doc.damaged_feature_origins.empty()) return std::nullopt;
    return Diagnostic{Severity::Blocking, "PRJ.ORIGINS.DAMAGED",
                      std::string(what) + " stopped: this map's record of which features made its objects "
                          "is damaged, and without it the copy could hold objects 0.2 cannot read. Use "
                          "Settings > Advanced > Repair the notes on objects (or Fix on this problem): it restores them from the "
                          "map's history, or finds what those features made, and Undo takes it back. Or open a backup "
                          "copy saved before the damage. Saving keeps the damaged record until then.",
                      {}, {}};
}

}  // namespace echo::persist

// ── FW-ORIGIN F: persist::v02_copy and the ResourceRemover table (2.7 J2, K3, K5; rev 7 L3) ──────────────────────
#include <algorithm>
#include <unordered_set>

#include <echo/document-model/command_stack.hpp>
#include <echo/persistence/kept_bakes.hpp>

#include "bytes.hpp"

namespace echo::persist {
namespace {

constexpr std::string_view kCompoundEntryKind = "Compound";

detail::V02CopyMutant g_v02_copy_mutant = detail::V02CopyMutant::None;

struct RemoverRow {
    std::string     gate;
    ResourceRemover remove{};
};

std::vector<RemoverRow>& remover_rows() {
    static std::vector<RemoverRow> rows;
    return rows;
}

ResourceRemover remover_for(std::string_view gate) {
    for (const RemoverRow& row : remover_rows())
        if (row.gate == gate) return row.remove;
    return nullptr;
}

bool holds_unknown_kind(std::string_view kind, std::span<const u8> payload) {
    if (kind != kCompoundEntryKind) return std::ranges::find(kPreFwJournalKinds, kind) == kPreFwJournalKinds.end();
    ByteReader r(payload);
    r.str();
    const u32 count = r.u32v();
    if (!r.plausible(count, 4 + 8)) return true;
    for (u32 i = 0; i < count; ++i) {
        const std::string     part_kind = r.str();
        const std::vector<u8> part = r.blob();
        if (!r.ok() || holds_unknown_kind(part_kind, part)) return true;
    }
    return false;   // a compound 0.2.1 cannot parse is not one it can replay, so a bad one counts as FW above
}

// The same "FW entry" test the stamp uses (journal::holds_feature_origin_step), plus any kind 0.2.1 does not know.
bool is_fw_entry(const JournaledCommand& entry) {
    return journal::holds_feature_origin_step(entry) || holds_unknown_kind(entry.kind, entry.payload);
}

std::string entry_label(const JournaledCommand& entry) {
    if (entry.kind == kCompoundEntryKind) {
        ByteReader r(entry.payload);
        if (std::string label = r.str(); r.ok() && !label.empty()) return label;
    }
    if (Result<AuthoredCommand> bound = rebind(entry); bound.has_value() && bound.value().command)
        return bound.value().command->label();
    return entry.kind;
}

// The subject is the gate, so the ui layer can put the feature's real name in place of the key.
Result<V02Copy> refused(const char* code, std::string text, std::string gate) {
    return Result<V02Copy>(std::vector<Diagnostic>{{Severity::Blocking, code, std::move(text), std::move(gate), {}}});
}

std::string gate_of(const model::Document& doc, model::FeatureOrigin::Subject subject, u64 key) {
    for (const model::FeatureOrigin& r : doc.feature_origins)
        if (r.subject == subject && r.key == key) return r.gate;
    return {};
}

bool has_resource(const model::Document& doc, u64 key) {
    return std::ranges::any_of(doc.resources, [&](const model::Resource& r) { return static_cast<u64>(r.name) == key; });
}

bool has_actor(const model::Document& doc, u64 nodeid) {
    return std::ranges::any_of(doc.actors, [&](const model::Actor& a) { return static_cast<u64>(a.nodeid) == nodeid; });
}

std::vector<Diagnostic> diagnostics_of(const Result<AuthoredCommand>& r) {
    return std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end());
}

}  // namespace

namespace detail {
void set_v02_copy_mutant(V02CopyMutant m) noexcept { g_v02_copy_mutant = m; }
}  // namespace detail

std::string journal_entry_label(const JournaledCommand& entry) { return entry_label(entry); }

ResourceRemoverRegistration::ResourceRemoverRegistration(std::string_view gate, ResourceRemover remove) {
    remover_rows().push_back({std::string(gate), remove});
}

Result<V02Copy> v02_copy(const model::Document& doc, std::span<const JournaledCommand> journal,
                         std::span<const u64> leave_out_actors, std::span<const u64> leave_out_resources) {
    V02Copy out;
    out.doc = doc;
    out.dropped_records = doc.feature_origins;
    model::CommandStack stack(out.doc);

    if (!leave_out_actors.empty()) {
        const std::unordered_set<u64> leaving(leave_out_actors.begin(), leave_out_actors.end());
        std::vector<ActorId>          ids;
        for (const model::Actor& a : out.doc.actors)
            if (leaving.contains(static_cast<u64>(a.nodeid))) ids.push_back(a.id);
        if (g_v02_copy_mutant == detail::V02CopyMutant::DeleteOneAtATime) {
            for (const ActorId id : ids) {
                Result<AuthoredCommand> removed = author_delete_and_unpin(out.doc, std::span<const ActorId>(&id, 1));
                if (!removed.has_value()) return Result<V02Copy>(diagnostics_of(removed));
                stack.apply(std::move(removed.value().command));
            }
        } else if (!ids.empty()) {
            // K5: one call over the whole set, so a parent and its child close as one delete and their pins go with them.
            Result<AuthoredCommand> removed = author_delete_and_unpin(out.doc, ids);
            if (!removed.has_value()) return Result<V02Copy>(diagnostics_of(removed));
            stack.apply(std::move(removed.value().command));
        }
    }

    for (const u64 key : leave_out_resources) {
        if (!has_resource(out.doc, key)) continue;
        const std::string     gate = gate_of(out.doc, model::FeatureOrigin::Subject::Resource, key);
        const ResourceRemover remove = remover_for(gate);
        if (remove == nullptr) {
            return refused("PRJ.V02COPY.NO_REMOVER",
                           "The copy cannot leave out a resource of the feature '" + gate
                               + "': that feature has no way to remove it yet.",
                           gate);
        }
        Result<AuthoredCommand> removed = remove(out.doc, key);
        if (!removed.has_value()) {
            if (g_v02_copy_mutant == detail::V02CopyMutant::IgnoreRemoverRefusal) continue;
            std::string why = removed.diagnostics().empty() ? "The remove step of the feature '" + gate + "' declined."
                                                            : removed.diagnostics().front().message;
            return refused("PRJ.V02COPY.REMOVER", std::move(why), gate);
        }
        stack.apply(std::move(removed.value().command));
    }

    // K3: a delete body or remover that reported success but left its subject in place.
    if (g_v02_copy_mutant != detail::V02CopyMutant::NoLeftInCheck) {
        for (const u64 nodeid : leave_out_actors) {
            if (!has_actor(out.doc, nodeid)) continue;
            const std::string gate = gate_of(doc, model::FeatureOrigin::Subject::Actor, nodeid);
            return refused("PRJ.V02COPY.LEFT_IN",
                           "An object of the feature '" + gate + "' is still in the copy. Delete it, then save the copy.", gate);
        }
        for (const u64 key : leave_out_resources) {
            if (!has_resource(out.doc, key)) continue;
            const std::string gate = gate_of(doc, model::FeatureOrigin::Subject::Resource, key);
            return refused("PRJ.V02COPY.LEFT_IN",
                           "A resource of the feature '" + gate + "' is still in the copy: its remove step left it in place.",
                           gate);
        }
    }

    // History kept: the entries after the last FW entry, or none once anything was left out (its undo would bring an
    // FW object back into a 3.12 file).
    std::size_t keep_from = 0;
    for (std::size_t i = journal.size(); i-- > 0;) {
        if (is_fw_entry(journal[i])) {
            keep_from = i + 1;
            break;
        }
    }
    if (!leave_out_actors.empty() || !leave_out_resources.empty()) keep_from = journal.size();
    if (g_v02_copy_mutant == detail::V02CopyMutant::KeepWholeHistory) keep_from = 0;
    out.keep_from = keep_from;
    if (keep_from > 0) out.history_cut = entry_label(journal[keep_from - 1]);
    return Result<V02Copy>(std::move(out));
}

}  // namespace echo::persist

// ---- FW-ORIGIN E: the carriers (carried_origins, origins_keyed_on). C's and F's regions come before this one.
namespace echo::persist {
namespace {
bool g_carry_ignores_flag = false;

// The Actor records of one nodeid: a contiguous run, because the table is sorted by (subject, key, gate).
std::span<const model::FeatureOrigin> actor_records(const model::Document& doc, u64 nodeid) {
    const auto subject_key = [](const model::FeatureOrigin& r) { return std::pair(r.subject, r.key); };
    const auto run = std::ranges::equal_range(doc.feature_origins, std::pair(model::FeatureOrigin::Subject::Actor, nodeid),
                                              std::ranges::less{}, subject_key);
    return {run.begin(), run.end()};
}
}  // namespace

std::vector<model::FeatureOrigin> carried_origins(const model::Document& doc,
                                                  std::span<const std::pair<ActorNameHash, ActorNameHash>> copies) {
    std::vector<model::FeatureOrigin> out;
    if (doc.feature_origins.empty()) return out;
    for (const auto& [source, copy] : copies) {
        for (const model::FeatureOrigin& held : actor_records(doc, static_cast<u64>(source))) {
            if (!held.carry && !g_carry_ignores_flag) continue;
            model::FeatureOrigin carried = held;
            carried.key = static_cast<u64>(copy);
            carried.group = 0;
            carried.index = 0;
            out.push_back(std::move(carried));
        }
    }
    return out;
}

std::vector<model::FeatureOrigin> origins_keyed_on(const model::Document& doc, std::span<const u64> nodeids) {
    std::vector<model::FeatureOrigin> out;
    if (doc.feature_origins.empty()) return out;
    std::vector<u64> wanted(nodeids.begin(), nodeids.end());
    std::ranges::sort(wanted);
    const auto repeats = std::ranges::unique(wanted);
    wanted.erase(repeats.begin(), repeats.end());
    for (const u64 nodeid : wanted) {
        const std::span<const model::FeatureOrigin> held = actor_records(doc, nodeid);
        out.insert(out.end(), held.begin(), held.end());
    }
    return out;
}

namespace testing {
// origin-carry-move-whole: a copy carries every record, `carry` or not.
void carry_ignores_flag_for_test(bool on) noexcept { g_carry_ignores_flag = on; }
}  // namespace testing
}  // namespace echo::persist
