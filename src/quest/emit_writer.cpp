// F15, the ledger and the retype of the Quest emitter (QUEST_EXPORT_DESIGN §4 C1 steps 6 and 7).
#include "emit_detail.hpp"

#include <algorithm>
#include <iterator>
#include <map>

#include <echo/codecs/component_space_keys.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/tables.hpp>
#include <echo/foundation/work_counters.hpp>

#include "steps_common.hpp"

namespace echo::quest::emit {

namespace {

std::vector<Diagnostic> refuse(std::string code, std::string message, detail::IdSubject subject) {
    return {detail::stop_about(std::move(code), std::move(message), subject)};
}

using detail::IdSubject;

bool no_swap_stops() noexcept { return perf::mutant("f3-no-swap-stops"); }

// Plain words for the types whose loss a player notices; any other type gets the generic reason.
constexpr std::pair<std::string_view, std::string_view> kLeftOutReasons[] = {
    {"CDecalCR", "Decals are PC-only on Quest: the Quest game turns decals off"},
    {"CGParticleEffectResource", "Particle effects are PC-only on Quest: Quest ships no particle effect assets; stock Quest levels keep their particle components without them"},
    {"CGParticleGraphResource", "Particle effects are PC-only on Quest: Quest ships no particle effect assets; stock Quest levels keep their particle components without them"},
};

// The F2 types libr15.so registers with the PC data layout (record size, loader, Version constant): QUEST-Q9.md,
// section "X-1 (QF8)". The Quest export carries them under their derived type.
constexpr std::string_view kF2PcLayoutOnQuest[] = {
    "CR15NetDebugDrawCR", "CR15CollisionCR", "CR15TriggerCR", "CComponentLODZoneCR",
    "CR15TrackPointCR", "CR15PlatformCR", "CR15NetFollowPlayerCR", "CR15NetBitFieldCR",
};

bool has_derived_type(const FamilyType& row) noexcept {
    switch (row.family) {
        case Family::F2:
            return !perf::mutant("f2-pc-only-stops") && !perf::mutant("f2-layout-carry-off") &&
                   std::ranges::find(kF2PcLayoutOnQuest, row.name) != std::end(kF2PcLayoutOnQuest);
        case Family::F3: return !no_swap_stops();
        default: return false;
    }
}

std::optional<u64> derived_type(u64 win10_type) noexcept {
    const FamilyType* row = family_type_row(win10_type);
    if (row == nullptr || row->sidecar || !has_derived_type(*row)) return std::nullopt;
    // rad_hash(<name>Android): the fold continued past <name>, so no string is built.
    return rad_hash_seeded(rad_hash_seeded(~0ull, row->name), "Android");
}

std::optional<AssetKey> android_key(const AssetKey& k) {
    const std::optional<u64> t = quest_type(k.first);
    if (!t) return std::nullopt;
    return AssetKey{*t, k.second};
}

bool signed_less(u64 a, u64 b) { return static_cast<std::int64_t>(a) < static_cast<std::int64_t>(b); }

// A table and its GPU sidecar.
bool same_table(u64 a, u64 b) {
    if (a == b) return true;
    const FamilyType* ra = family_type_row(a);
    const FamilyType* rb = family_type_row(b);
    return ra != nullptr && rb != nullptr && ra->name == rb->name;
}

}  // namespace

Result<PackagingResult> rebuild_packaging(std::vector<Unit>& units, const std::set<AssetKey>& dropped, ConversionReport& report,
                                          std::string_view level_subject, std::span<const AssetKey> stock_rows) {
    const u64 archive_type = win10_type("carchiveresource");
    const u64 space_type = win10_type("CComponentSpaceResource");

    // What the Quest package will hold, by Win10 key, and the component tables among it.
    std::set<AssetKey> kept;
    std::set<u64> cr_types;
    for (const Unit& u : units) {
        if (u.reference) continue;
        for (const EmitRow& r : u.rows) {
            kept.emplace(r.type, r.name);
            if (codecs::cr_emitter_for_type(static_cast<ResourceTypeHash>(r.type)) != nullptr) cr_types.insert(r.type);
        }
        for (const EmitRow& r : u.quest_rows)
            if (const std::optional<Win10Key> w = to_win10(AndroidKey{r.type, r.name})) kept.emplace(w->type, w->name);
    }

    PackagingResult out;
    std::set<AssetKey> listed;
    std::set<AssetKey> left_list;   // stock references with no Quest type: one entry each, however many lists name them
    for (Unit& u : units) {
        if (u.family != Family::F15) continue;
        for (EmitRow& row : u.rows) {
            if (row.type == archive_type) {
                std::optional<ArchiveList> list = decode_archive_list(row.bytes);
                if (!list) return refuse("QUEST.EMIT.REPORT.DEFECT", "a load list does not decode, so dropped rows cannot leave it", detail::IdSubject{row.name, IdKind::Asset});
                std::size_t removed = 0;
                std::vector<std::pair<u64, u64>> entries;
                std::set<AssetKey> present;
                for (const auto& [type, name] : list->entries) {
                    if (dropped.contains({type, name})) {
                        ++removed;
                        continue;
                    }
                    const std::optional<u64> t = quest_type(type);
                    // A package row with no Quest type left with leave_out_typeless; only a stock reference gets here.
                    if (!t && kept.contains({type, name}))
                        return refuse("QUEST.EMIT.NO_SWAP", "load-list type " + detail::family_type_name(type) + " has no Android swap row", detail::IdSubject{name, IdKind::Asset});
                    if (!t) {
                        ++removed;
                        if (!left_list.insert({type, name}).second) continue;
                        const EmitRow listed_row{type, name, {}};
                        ConversionEntry e = detail::make_entry("QS.TYPE.PC_ONLY", quest_family_of(type).value_or(Family::F15), level_subject, listed_row,
                                                               detail::family_type_name(type), "", left_out_reason(type), false);
                        if (Status s = report.add(std::move(e)); !s.ok()) return std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end());
                        continue;
                    }
                    entries.emplace_back(*t, name);
                    present.emplace(type, name);
                }
                // Rows the emitter created (AS_DYNAMIC tables, script modules) are listed where the level loads them.
                std::size_t added = 0;
                for (const AssetKey& k : kept)
                    if (!present.contains(k) && k.first != archive_type && dropped.find(k) == dropped.end()) {
                        bool produced = false;
                        for (const Unit& p : units)
                            if (!p.cause.empty() && std::ranges::find(p.inputs, k) == p.inputs.end())
                                for (const EmitRow& r : p.rows) produced |= r.type == k.first && r.name == k.second;
                        for (const Unit& p : units)
                            for (const EmitRow& r : p.quest_rows)
                                if (const std::optional<Win10Key> w = to_win10(AndroidKey{r.type, r.name}); w && w->type == k.first && w->name == k.second)
                                    produced |= p.cause == "SCRIPT" || p.cause == "AS_DYNAMIC";
                        if (!produced) continue;
                        const std::optional<u64> t = quest_type(k.first);
                        if (!t) return refuse("QUEST.EMIT.NO_SWAP", "type " + detail::family_type_name(k.first) + " has no Android swap row", detail::IdSubject{k.second, IdKind::Asset});
                        entries.emplace_back(*t, k.second);
                        ++added;
                    }
                for (const AssetKey& k : stock_rows)
                    if (const std::optional<u64> t = quest_type(k.first); t && !present.contains(k)) {
                        entries.emplace_back(*t, k.second);
                        ++added;
                    }
                std::ranges::stable_sort(entries, [](const auto& a, const auto& b) { return signed_less(a.first, b.first); });
                for (ArchiveStamp& s : list->stamps)
                    if (const std::optional<u64> t = quest_type(s.type)) s.type = *t;
                std::ranges::stable_sort(list->stamps, [](const ArchiveStamp& a, const ArchiveStamp& b) { return signed_less(a.type, b.type); });
                list->entries = std::move(entries);
                row.bytes = encode_archive_list(*list);
                for (const auto& e : list->entries)
                    if (listed.emplace(e).second) out.quest_load_list.push_back(e);
                ConversionEntry e = detail::make_entry("QS.F15.REBUILT", Family::F15, level_subject, row, "load list " + id_name(row.name, IdKind::Asset), "",
                                                       std::to_string(removed) + " dropped entries removed, " + std::to_string(added) +
                                                           " created or Quest rows added, every type moved to its Android hash",
                                                       true);
                if (Status s = report.add(std::move(e)); !s.ok()) return std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end());
            } else if (row.type == space_type) {
                Result<codecs::ComponentSpace> space = codecs::decode_component_space(row.bytes);
                if (!space.ok()) return refuse("QUEST.EMIT.REPORT.DEFECT", "the component space does not decode, so dropped tables cannot leave it", detail::IdSubject{row.name, IdKind::Asset});
                std::set<u64> systems;
                for (const Symbol64 s : space.value().systems) systems.insert(static_cast<u64>(s));
                // The space names each system by its load callback, not by its table type; the game ends the load on any other name.
                const auto declared = [](u64 win10_table) -> std::optional<u64> {
                    const codecs::CrEmitter* e = codecs::cr_emitter_for_type(static_cast<ResourceTypeHash>(win10_table));
                    const codecs::ComponentSpaceKey* key = e != nullptr ? codecs::component_space_key(e->system) : nullptr;
                    return key != nullptr ? std::optional<u64>(key->key) : std::nullopt;
                };
                std::set<u64> wanted;
                for (const u64 t : cr_types)
                    if (const std::optional<u64> system = declared(t)) wanted.insert(*system);
                // Systems without a table in this package (engine-side systems) stay; only a system whose table left goes.
                std::set<u64> left;
                for (const AssetKey& k : dropped)
                    if (const std::optional<u64> system = declared(k.first); system && !cr_types.contains(k.first)) left.insert(*system);
                std::set<u64> next;
                for (const u64 s : systems)
                    if (!left.contains(s)) next.insert(s);
                next.insert(wanted.begin(), wanted.end());
                if (next == systems) continue;
                std::vector<Symbol64> ordered;
                for (const u64 s : next) ordered.push_back(static_cast<Symbol64>(s));
                std::ranges::sort(ordered, [](Symbol64 a, Symbol64 b) { return signed_less(static_cast<u64>(a), static_cast<u64>(b)); });
                const std::size_t before = space.value().systems.size();
                // Added systems can outgrow the PC row's reserved slots; the table then grows to hold them, as a
                // repooled CR table does (cr_ownership.cpp).
                u64& capacity = space.value().meta.capacity;
                capacity = std::max<u64>(capacity, ordered.size());
                space.value().systems = std::move(ordered);
                std::vector<u32> identity_slots;
                Result<std::vector<u8>> bytes = codecs::author_component_space(space.value(), identity_slots);
                if (!bytes.ok()) return std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end());
                // The identity is the level's own, already sealed into the PC row at +0; every slot takes the same value.
                if (row.bytes.size() < 8) return refuse("QUEST.EMIT.REPORT.DEFECT", "the component space is shorter than its identity", detail::IdSubject{row.name, IdKind::Asset});
                for (const u32 at : identity_slots) {
                    if (u64{at} + 8 > bytes.value().size()) return refuse("QUEST.EMIT.REPORT.DEFECT", "a component-space identity slot is out of range", detail::IdSubject{row.name, IdKind::Asset});
                    std::copy_n(row.bytes.begin(), 8, bytes.value().begin() + at);
                }
                row.bytes = std::move(bytes.value());
                ConversionEntry e = detail::make_entry("QS.F15.REBUILT", Family::F15, level_subject, row, "component space " + id_name(row.name, IdKind::Asset), "",
                                                       std::to_string(before) + " component systems became " + std::to_string(next.size()) +
                                                           " to match the tables the Quest level ships",
                                                       true);
                if (Status s = report.add(std::move(e)); !s.ok()) return std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end());
            }
        }
    }
    if (out.quest_load_list.empty())
        for (const AssetKey& k : kept)
            if (const std::optional<AssetKey> a = android_key(k)) out.quest_load_list.push_back(*a);
    return out;
}

Status report_left_out_companions(std::span<const Unit> units, const std::set<AssetKey>& written, ConversionReport& report) {
    std::multimap<u64, ConversionEntry> dropped;
    for (const ConversionEntry& e : report.entries())
        if (e.step == Step::Dropped) dropped.emplace(e.name, e);
    for (const Unit& u : units) {
        if (u.native || u.reference) continue;
        for (const AssetKey& k : u.inputs) {
            if (written.contains(k)) continue;
            const ConversionEntry* companion = nullptr;
            bool                   named = false;
            const auto [lo, hi] = dropped.equal_range(k.second);
            for (auto it = lo; it != hi; ++it) {
                const ConversionEntry& e = it->second;
                named |= e.type == k.first;
                const bool together = u.family == Family::F4 || same_table(e.type, k.first);   // F4: a script's stub and its module
                if (companion == nullptr && together && e.family == family_name(u.family)) companion = &e;
            }
            if (named || companion == nullptr) continue;
            ConversionEntry own = *companion;
            own.type = k.first;
            if (Status s = report.add(std::move(own)); !s.ok()) return s;
        }
    }
    return {};
}

// The rule behind a row whose bytes changed without a report entry of their own. Draw rows of every other family
// change only where they name a material or its shader.
static std::string_view rewrite_rule(Family family) {
    switch (family) {
        case Family::F4: return "QS.F4.SCRIPT_MODULE";
        case Family::F7: return "QS.F7.ASTC";
        case Family::F8: return "QS.F8.LIGHTING";
        case Family::F10: return "QS.PARTICLE.REWRITE";
        case Family::F11: return "QS.F11.PHYSICS";
        case Family::F12: return "QS.F12.CANVAS";
        case Family::F15: return "QS.F15.REBUILT";
        default: return "QS.F6.MATERIAL";
    }
}

Result<std::vector<LedgerRow>> build_ledger(std::span<const Unit> units, std::span<const CarryItem> outside_package, const ConversionReport& report,
                                            const LedgerFacts& facts) {
    // Entries name the CPU row; a sidecar row shares its CPU row's name and family.
    std::multimap<std::pair<u64, std::string>, const ConversionEntry*> by_name;
    for (const ConversionEntry& e : report.entries()) by_name.emplace(std::pair{e.name, e.family}, &e);
    const auto entry_for = [&](u64 name, Family f, std::initializer_list<Step> steps) -> const ConversionEntry* {
        const auto [lo, hi] = by_name.equal_range({name, std::string(family_name(f))});
        for (Step s : steps)
            for (auto it = lo; it != hi; ++it)
                if (it->second->step == s) return it->second;
        return nullptr;
    };
    // A Dropped entry speaks for its own row and that row's GPU sidecar, never for a sibling table: a level's tables
    // share its name hash, so a name match alone would label a table some step lost silently as dropped.
    const bool drop_by_name = perf::mutant("ledger-drop-by-name");
    const auto dropped_entry_for = [&](const AssetKey& k, Family f, std::span<const AssetKey> siblings) -> const ConversionEntry* {
        const auto [lo, hi] = by_name.equal_range({k.second, std::string(family_name(f))});
        for (auto it = lo; it != hi; ++it) {
            const ConversionEntry& e = *it->second;
            if (e.step != Step::Dropped) continue;
            if (drop_by_name || same_table(e.type, k.first) ||
                std::ranges::none_of(siblings, [&](const AssetKey& s) { return s.second == e.name && same_table(e.type, s.first); }))
                return &e;
        }
        return nullptr;
    };
    const auto converted_or_dropped = [&](const AssetKey& k, const Unit& u) {
        const ConversionEntry* converted = entry_for(k.second, u.family, {Step::Converted});
        return converted != nullptr ? converted : dropped_entry_for(k, u.family, u.inputs);
    };

    // The texture step moves each streamed level (an input of its own RawTexturePackfile unit) into its texture's unit.
    std::set<AssetKey> all_inputs;
    for (const Unit& u : units) all_inputs.insert(u.inputs.begin(), u.inputs.end());
    std::map<AssetKey, const Unit*> moved_to;
    for (const Unit& u : units)
        for (const EmitRow& r : u.rows)
            if (const AssetKey k{r.type, r.name}; all_inputs.contains(k) && std::ranges::find(u.inputs, k) == u.inputs.end()) moved_to.emplace(k, &u);

    std::vector<LedgerRow> ledger;
    std::vector<Diagnostic> defects;
    for (const Unit& u : units) {
        std::set<AssetKey> now;
        for (const EmitRow& r : u.rows) now.emplace(r.type, r.name);
        std::vector<AssetKey> quest_now;
        for (const EmitRow& r : u.quest_rows) quest_now.emplace_back(r.type, r.name);
        // A carried CPU row brings its PC GPU sidecar along under the same name without making it an input.
        const auto carried_sidecar = [&](const AssetKey& k) {
            return is_sidecar_type(k.first) && std::ranges::find(u.inputs, k) == u.inputs.end() &&
                   std::ranges::any_of(u.inputs, [&](const AssetKey& i) { return i.second == k.second && !is_sidecar_type(i.first) && now.contains(i); });
        };
        std::vector<AssetKey> fresh;   // Android keys of rows the unit gained
        for (const AssetKey& k : now)
            if (std::ranges::find(u.inputs, k) == u.inputs.end() && !moved_to.contains(k))
                if (const std::optional<AssetKey> a = android_key(k)) fresh.push_back(*a);

        for (const AssetKey& k : u.inputs) {
            LedgerRow row{k.first, k.second, u.family, LedgerOutcome::Same, {}, {}, {}};
            if (u.native) {
                row.outcome = LedgerOutcome::Native;
                row.outputs = quest_now;
            } else if (u.reference) {
                row.outcome = LedgerOutcome::Reference;
                if (const std::optional<AssetKey> a = android_key(k)) row.outputs.push_back(*a);
            } else if (now.contains(k)) {
                const std::optional<AssetKey> a = android_key(k);
                if (a) row.outputs.push_back(*a);
                for (const AssetKey& r : now)
                    if (r.second == k.second && carried_sidecar(r))
                        if (const std::optional<AssetKey> sidecar = android_key(r)) row.outputs.push_back(*sidecar);
                if (const ConversionEntry* e = entry_for(k.second, u.family, {Step::Converted})) {
                    row.outcome = LedgerOutcome::Converted;
                    row.rule = e->rule;
                } else if (u.changed != LedgerOutcome::Same) {
                    row.outcome = u.changed;
                    row.rule = u.changed_rule;
                } else if (facts.rewritten && std::ranges::any_of(u.rows, [&](const EmitRow& r) {
                               const AssetKey at{r.type, r.name};
                               return (at == k || (r.name == k.second && carried_sidecar(at))) && facts.rewritten(r);
                           })) {
                    row.outcome = LedgerOutcome::Converted;
                    row.rule = rewrite_rule(u.family);
                } else if (const ConversionEntry* same = entry_for(k.second, u.family, {Step::Same})) {
                    row.rule = same->rule;
                }
            } else if (const auto moved = moved_to.find(k); moved != moved_to.end()) {
                const Unit& into = *moved->second;
                if (const std::optional<AssetKey> a = android_key(k)) row.outputs.push_back(*a);
                if (const ConversionEntry* e = into.inputs.empty() ? nullptr : entry_for(into.inputs.front().second, into.family, {Step::Converted})) {
                    row.outcome = LedgerOutcome::Converted;
                    row.rule = e->rule;
                } else if (facts.rewritten) {
                    row.outcome = LedgerOutcome::Converted;
                    row.rule = rewrite_rule(into.family);
                }
            } else if (const ConversionEntry* e = converted_or_dropped(k, u)) {
                row.outcome = e->step == Step::Dropped ? LedgerOutcome::Dropped : LedgerOutcome::Converted;
                row.rule = e->rule;
                row.outputs = fresh;
                row.outputs.insert(row.outputs.end(), quest_now.begin(), quest_now.end());
                if (row.outcome == LedgerOutcome::Converted && row.outputs.empty() && u.folded_into)
                    if (const std::optional<AssetKey> a = android_key(*u.folded_into)) row.outputs.push_back(*a);   // a level the cap left out
                if (row.outcome == LedgerOutcome::Converted && row.outputs.empty())
                    for (const Unit& other : units)   // AS_DYNAMIC: the props moved into the level's CModelCR table
                        if (other.cause == "AS_DYNAMIC" || other.changed_rule == e->rule)
                            for (const EmitRow& r : other.rows)
                                if (const std::optional<AssetKey> a = android_key({r.type, r.name})) row.outputs.push_back(*a);
                if (row.outcome == LedgerOutcome::Converted && row.outputs.empty())   // converted earlier, then left out for its type
                    if (const ConversionEntry* dropped = dropped_entry_for(k, u.family, u.inputs)) {
                        row.outcome = LedgerOutcome::Dropped;
                        row.rule = dropped->rule;
                    }
                if (row.outcome == LedgerOutcome::Dropped && !quest_now.empty()) row.cause = u.cause;
                if (row.outcome == LedgerOutcome::Converted && row.outputs.empty())
                    defects.push_back({Severity::Blocking, "QUEST.EMIT.REPORT.DEFECT",
                                       "a converted row has no output to point at; report it as dropped instead", detail::family_type_name(k.first) + " " + id_name(k.second, IdKind::Asset), std::nullopt, k.second, IdKind::Asset});
            } else {
                defects.push_back({Severity::Blocking, "QUEST.EMIT.REPORT.DEFECT",
                                   "the row left the Quest export without a report entry (a silent drop)", detail::family_type_name(k.first) + " " + id_name(k.second, IdKind::Asset), std::nullopt, k.second, IdKind::Asset});
                continue;
            }
            if (facts.copies.contains(k)) {
                if (row.outcome == LedgerOutcome::Dropped) continue;
                row.outcome = LedgerOutcome::Produced;
                row.rule.clear();
                row.cause = "COPY";
            }
            ledger.push_back(std::move(row));
        }

        // Rows nobody asked for: they exist because of `cause`.
        const bool explained_by_input = !u.inputs.empty() && !u.native;
        for (const AssetKey& k : now)
            if (std::ranges::find(u.inputs, k) == u.inputs.end() && !carried_sidecar(k) && !moved_to.contains(k) &&
                !(explained_by_input && entry_for(k.second, u.family, {Step::Converted}) != nullptr)) {
                const std::optional<AssetKey> a = android_key(k);
                if (!a) continue;
                if (u.cause.empty()) {
                    defects.push_back({Severity::Blocking, "QUEST.EMIT.REPORT.DEFECT", "the emitter created a row without naming its cause",
                                       detail::family_type_name(k.first) + " " + id_name(k.second, IdKind::Asset), std::nullopt, k.second, IdKind::Asset});
                    continue;
                }
                ledger.push_back(LedgerRow{k.first, k.second, u.family, LedgerOutcome::Produced, {}, {*a}, u.cause});
            }
        if (u.inputs.empty() && !u.native)
            for (const AssetKey& q : quest_now)
                if (const std::optional<Win10Key> w = to_win10(AndroidKey{q.first, q.second}))
                    ledger.push_back(LedgerRow{w->type, w->name, u.family, LedgerOutcome::Produced, {}, {q}, u.cause});
    }

    std::vector<AssetKey> outside_keys;
    for (const CarryItem& item : outside_package) outside_keys.push_back(item.key);
    for (const CarryItem& item : outside_package) {
        LedgerRow row{item.key.first, item.key.second, item.family, LedgerOutcome::Reference, std::string(item.rule), {}, {}};
        if (item.outcome == CarryOutcome::Dropped) {
            row.outcome = LedgerOutcome::Dropped;
        } else if (const std::optional<AssetKey> a = android_key(item.key)) {
            row.outputs.push_back(*a);
        } else if (const ConversionEntry* e = dropped_entry_for(item.key, item.family, outside_keys)) {   // left its load lists
            row.outcome = LedgerOutcome::Dropped;
            row.rule = e->rule;
        }
        ledger.push_back(std::move(row));
    }

    if (!defects.empty()) return defects;
    std::ranges::sort(ledger, [](const LedgerRow& a, const LedgerRow& b) { return std::pair{a.type, a.name} < std::pair{b.type, b.name}; });
    for (std::size_t i = 1; i < ledger.size(); ++i)
        if (ledger[i].type == ledger[i - 1].type && ledger[i].name == ledger[i - 1].name)
            return std::vector<Diagnostic>{{Severity::Blocking, "QUEST.EMIT.REPORT.DEFECT", "two ledger rows share one key",
                                            detail::family_type_name(ledger[i].type) + " " + id_name(ledger[i].name, IdKind::Asset), std::nullopt, ledger[i].name, IdKind::Asset}};
    return ledger;
}

bool left_out_of_quest(u64 win10_type, TargetRuntime runtime) noexcept {
    if (is_sidecar_type(win10_type) || android_type(win10_type)) return false;
    const FamilyType* row = family_type_row(win10_type);
    if (row == nullptr) return false;   // no family: QUEST.EMIT.NO_RULE, decided before any type question
    switch (row->family) {
        case Family::F2: return !perf::mutant("f2-pc-only-stops") && !derived_type(win10_type);
        case Family::F3: return runtime == TargetRuntime::Stock && !no_swap_stops();
        default: return !perf::mutant("no-quest-type-stops");
    }
}

std::string left_out_reason(u64 win10_type) {
    const std::string name = detail::family_type_name(win10_type);
    for (const auto& [type, reason] : kLeftOutReasons)
        if (name == type) return std::string(reason);
    if (const FamilyType* row = family_type_row(win10_type); row != nullptr && row->family == Family::F2)
        return "no evidence shows the Quest game reads " + name + " with the PC data layout";
    return "no Quest game file names an Android " + name + " type";
}

Status leave_out_typeless(std::vector<Unit>& units, TargetRuntime runtime, ConversionReport& report, std::string_view level_subject) {
    std::vector<std::string_view> gone;   // census names of the left-out CPU types: their GPU sidecars go along
    for (Unit& u : units) {
        if (u.native || u.reference) continue;
        gone.clear();
        for (const EmitRow& r : u.rows) {
            if (!left_out_of_quest(r.type, runtime)) continue;
            gone.push_back(family_type_row(r.type)->name);
            ConversionEntry e = detail::make_entry("QS.TYPE.PC_ONLY", u.family, level_subject, r, detail::family_type_name(r.type), "",
                                                   left_out_reason(r.type), false);
            if (Status s = report.add(std::move(e)); !s.ok()) return s;
        }
        if (gone.empty()) continue;
        std::erase_if(u.rows, [&](const EmitRow& r) {
            const FamilyType* row = family_type_row(r.type);
            return row != nullptr && std::ranges::find(gone, row->name) != gone.end();
        });
    }
    return {};
}

Status leave_out_missing_script_rows(std::vector<Unit>& units, const std::function<bool(u64)>& on_quest) {
    const u64 scripts = win10_type("CScriptCR");
    const codecs::CrEmitter* emitter = codecs::cr_emitter_for_type(static_cast<ResourceTypeHash>(scripts));
    const std::optional<FieldId> asset = emitter != nullptr ? codecs::record_field_id(emitter->system, "scriptasset") : std::nullopt;
    if (!asset) return detail::blocking("QUEST.EMIT.REPORT.DEFECT", "CScriptCR has no table codec, so scripts the headset lacks cannot be taken out", "CScriptCR");
    const auto gone = [&](const codecs::ComponentRecord& r) {
        const auto at = std::ranges::find(r.fields, *asset, [](const auto& f) { return f.first; });
        if (at == r.fields.end()) return false;
        const auto* symbol = std::get_if<Symbol64>(&at->second.v);
        const auto* number = std::get_if<u64>(&at->second.v);
        const u64   script = symbol != nullptr ? static_cast<u64>(*symbol) : number != nullptr ? *number : 0;
        return script != 0 && script != ~0ull && !on_quest(script);
    };
    for (Unit& u : units) {
        if (u.native || u.reference) continue;
        for (EmitRow& row : u.rows) {
            if (row.type != scripts) continue;
            Result<codecs::CrTable> table = codecs::decode_cr_table(*emitter, row.bytes);
            if (!table.ok()) return Status(std::vector<Diagnostic>(table.diagnostics().begin(), table.diagnostics().end()));
            std::vector<codecs::ComponentRecord>& records = table.value().records;
            if (std::erase_if(records, gone) == 0) continue;
            for (std::size_t i = 0; i < records.size(); ++i) records[i].slot = static_cast<u32>(i);
            Result<std::vector<u8>> bytes = codecs::author_cr_table(*emitter, table.value());
            if (!bytes.ok()) return Status(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
            row.bytes = std::move(bytes.value());
            u.changed = LedgerOutcome::Converted;
            u.changed_rule = "QS.F4.SCRIPT_MISSING";
        }
    }
    return {};
}

Status leave_out_shaders(std::vector<Unit>& units, ConversionReport& report, const std::function<std::string(u64)>& name_of) {
    const std::array types{win10_type("CGShaderSetResource"), win10_type("CGStandaloneShaderResource")};
    const std::array gpu{detail::family_type_hash("CGShaderSetResource", true), detail::family_type_hash("CGStandaloneShaderResource", true)};
    for (Unit& u : units) {
        if (u.native || u.reference) continue;
        for (const EmitRow& r : u.rows)
            if (std::ranges::find(types, r.type) != types.end())
                if (Status s = report.add(detail::make_entry("QS.MAT.PC_SHADER", Family::F6, row_label(r.type, r.name, name_of), r, id_name(r.name, IdKind::Shaderset), "",
                                                             "its materials draw with Quest shaders", false));
                    !s.ok())
                    return s;
        std::erase_if(u.rows, [&](const EmitRow& r) { return std::ranges::find(types, r.type) != types.end() || std::ranges::find(gpu, r.type) != gpu.end(); });
    }
    return {};
}

std::optional<u64> quest_type(u64 win10_type) noexcept {
    if (const std::optional<u64> t = android_type(win10_type)) return t;
    return derived_type(win10_type);
}

bool quest_type_derived(u64 win10_type) noexcept { return !android_type(win10_type) && derived_type(win10_type); }

Result<std::vector<EmitRow>> retype_units(std::vector<Unit> units) {
    std::vector<EmitRow> out;
    for (Unit& u : units) {
        if (u.reference) continue;
        for (EmitRow& r : u.rows) {
            const std::optional<u64> t = quest_type(r.type);
            if (!t)
                return std::vector<Diagnostic>{{Severity::Blocking, "QUEST.EMIT.NO_SWAP",
                                                detail::family_type_name(r.type) + " has no Android type in the swap table, so the row cannot be written for Quest",
                                                id_name(r.name, IdKind::Asset), std::nullopt, r.name, IdKind::Asset}};
            out.push_back(EmitRow{*t, r.name, std::move(r.bytes)});
        }
        std::ranges::move(u.quest_rows, std::back_inserter(out));
    }
    std::ranges::sort(out, [](const EmitRow& a, const EmitRow& b) { return std::pair{a.type, a.name} < std::pair{b.type, b.name}; });
    for (std::size_t i = 1; i < out.size(); ++i)
        if (out[i].type == out[i - 1].type && out[i].name == out[i - 1].name)
            return std::vector<Diagnostic>{{Severity::Blocking, "QUEST.EMIT.REPORT.DEFECT", "two Quest rows share one key", id_name(out[i].name, IdKind::Asset), std::nullopt, out[i].name, IdKind::Asset}};
    return out;
}

}  // namespace echo::quest::emit
