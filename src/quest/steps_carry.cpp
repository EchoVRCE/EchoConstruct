#include <echo/quest/steps_carry.hpp>

#include <algorithm>
#include <cstring>
#include <set>

#include <echo/codecs/static_instance_resource.hpp>
#include <echo/codecs/wwise_bank_write.hpp>
#include <echo/foundation/work_counters.hpp>

#include "emit_detail.hpp"
#include "steps_common.hpp"

namespace echo::quest {

namespace {

using detail::IdSubject;

u64 static_type() {
    static const u64 hash = detail::family_type_hash("CGStaticInstanceResource");
    return hash;
}
u64 static_sidecar_type() {
    static const u64 hash = detail::family_type_hash("CGStaticInstanceResource", true);
    return hash;
}
u64 bank_type() {
    static const u64 hash = detail::family_type_hash("CWWiseSoundBankResource");
    return hash;
}
u64 animset_type() {
    static const u64 hash = detail::family_type_hash("canimsetresource");
    return hash;
}

constexpr std::size_t kMaxBankPad = 4096;

u32 read_u32(std::span<const u8> bytes, std::size_t at) {
    u32 v;
    std::memcpy(&v, bytes.data() + at, 4);
    return v;
}

std::string event_text(u32 event) {
    char text[11];
    std::snprintf(text, sizeof text, "0x%08X", event);
    return text;
}

std::size_t covered(std::span<const u32> wanted, std::span<const u32> have) {
    return static_cast<std::size_t>(std::ranges::count_if(wanted, [&](u32 e) { return std::ranges::binary_search(have, e); }));
}

constexpr u8 kHircBus = 8;
constexpr u8 kHircAuxBus = 20;
constexpr std::size_t kSoundBusOffset = 17;   // the output bus in a Sound body the bank writer produced

// Calls visit(type, id, body) for each HIRC object of a bare bank, without copying; stops at the first damaged object.
template <class Visit>
void for_each_hirc_object(std::span<const u8> bank, Visit&& visit) {
    for (std::size_t at = 0; at + 8 <= bank.size();) {
        const u32 size = read_u32(bank, at + 4);
        if (size > bank.size() - at - 8) return;
        if (std::memcmp(bank.data() + at, "HIRC", 4) == 0 && size >= 4) {
            const std::size_t end = at + 8 + size;
            const u32 count = read_u32(bank, at + 8);
            std::size_t o = at + 12;
            for (u32 i = 0; i < count && end - o >= 9; ++i) {
                const u32 object_size = read_u32(bank, o + 1);
                if (object_size < 4 || object_size > end - o - 5) return;
                visit(bank[o], read_u32(bank, o + 5), bank.subspan(o + 9, object_size - 4));
                o += 5 + object_size;
            }
        }
        at += 8 + size;
    }
}

// The buses a custom sound can name, each with the bus it falls back to on Quest. The two sub-bus ids are SND-P2's
// kSfxSpatialSoundBus and kSfx2dSoundBus.
struct ProjectBus {
    u32              id;
    std::string_view name;
    u32              parent;
};
constexpr ProjectBus kProjectBuses[] = {
    {0x1433EF17u, "sfx_spatial sub-bus", codecs::wwise::kSfxSpatialBus},
    {0x00DBD33Bu, "sfx_2d sub-bus", codecs::wwise::kSfx2dBus},
    {codecs::wwise::kSfxSpatialBus, "sfx_spatial", codecs::wwise::kMasterAudioBus},
    {codecs::wwise::kSfx2dBus, "sfx_2d", codecs::wwise::kMasterAudioBus},
    {codecs::wwise::kMasterAudioBus, "Master Audio Bus", 0},
};

const ProjectBus* project_bus(u32 id) {
    const auto it = std::ranges::find(kProjectBuses, id, &ProjectBus::id);
    return it == std::end(kProjectBuses) ? nullptr : &*it;
}

std::string bus_name(u32 id) {
    const ProjectBus* bus = project_bus(id);
    return bus != nullptr ? std::string(bus->name) : "output bus the PC game defines";
}

std::string with_regenerate(std::string what) {
    return what +
           " shares a sound id with the Quest game's own sounds, so it would play the wrong sound on Quest. Use Regenerate sound ids "
           "(select the sound, then Details), then export again. Only the Quest level stops.";
}

class CarryRule : public StepRule {
public:
    CarryRule(Family f, const CarryInputs& in, std::string subject) : family_(f), in_(in), subject_(std::move(subject)) {}
    Family family() const noexcept override { return family_; }
    Status apply_same(EmitGroup&, const EmitContext&) const override { return {}; }
    std::optional<Status> convert(EmitGroup&, const EmitContext&, ConversionReport&) const override { return std::nullopt; }
    Status drop(EmitGroup&, const EmitContext&, ConversionReport&) const override { return detail::no_dropped_step(family_, subject_); }

protected:
    Family             family_;
    const CarryInputs& in_;
    std::string        subject_;
};

class EngineCarryRule final : public CarryRule {
public:
    using CarryRule::CarryRule;
    bool same(const EmitRow& row, const EmitContext&) const override { return !left_out(row.type); }
    Status drop(EmitGroup& group, const EmitContext&, ConversionReport& report) const override {
        for (const EmitRow& row : group) {
            const bool absent = in_.engine_absent.contains(row.type);
            if (!absent && !pc_only(row.type)) continue;
            ConversionEntry e = absent ? detail::make_entry("QS.F2.ENGINE_ABSENT", family_, subject_, row, detail::family_type_name(row.type), "",
                                                            "libr15_check finds no Quest engine code for it", false)
                                       : detail::make_entry("QS.F2.PC_ONLY", family_, subject_, row, detail::family_type_name(row.type), "",
                                                            emit::left_out_reason(row.type), false);
            if (Status s = report.add(std::move(e)); !s.ok()) return s;
        }
        std::erase_if(group, [&](const EmitRow& row) { return left_out(row.type); });
        return {};
    }

private:
    bool pc_only(u64 type) const { return !perf::mutant("f2-pc-only-stops") && emit::left_out_of_quest(type, in_.runtime); }
    bool left_out(u64 type) const { return in_.engine_absent.contains(type) || pc_only(type); }
};

class CombatCarryRule final : public CarryRule {
public:
    using CarryRule::CarryRule;
    bool same(const EmitRow& row, const EmitContext&) const override { return !emit::left_out_of_quest(row.type, in_.runtime); }
    Status drop(EmitGroup& group, const EmitContext&, ConversionReport& report) const override {
        for (const EmitRow& row : group) {
            if (!emit::left_out_of_quest(row.type, in_.runtime)) continue;
            ConversionEntry e = detail::make_entry("QS.F3.NEEDS_NEVR", family_, subject_, row, detail::family_type_name(row.type), "",
                                                   "choose the Quest runtime With Echo Combat in Quest export settings to keep it", false);
            if (Status s = report.add(std::move(e)); !s.ok()) return s;
        }
        std::erase_if(group, [&](const EmitRow& row) { return emit::left_out_of_quest(row.type, in_.runtime); });
        return {};
    }
};

bool static_round_trips(std::span<const u8> bytes) {
    Result<codecs::StaticInstanceResource> table = codecs::decode_static_instance_resource(bytes);
    if (!table.ok()) return false;
    Result<std::vector<u8>> again = codecs::encode_static_instance_resource(table.value());
    return again.ok() && std::ranges::equal(again.value(), bytes);
}

class StaticRule final : public CarryRule {
public:
    using CarryRule::CarryRule;

    bool same(const EmitRow& row, const EmitContext&) const override {
        return row.type != static_type() || (in_.static_layout_proven && static_round_trips(row.bytes));
    }

    std::optional<Status> convert(EmitGroup& group, const EmitContext&, ConversionReport& report) const override {
        if (!in_.static_model_of) return std::nullopt;
        std::vector<std::pair<const EmitRow*, DynamicPlacement>> props;
        for (const EmitRow& row : group) {
            if (row.type != static_type()) continue;
            Result<codecs::StaticInstanceResource> table = codecs::decode_static_instance_resource(row.bytes);
            if (!table.ok()) return std::nullopt;
            for (const codecs::StaticInstance& instance : table.value().instances) {
                const std::optional<u64> model = in_.static_model_of(instance.actor, instance.model_slot);
                if (!model) return std::nullopt;
                props.emplace_back(&row, DynamicPlacement{instance.actor, *model});
            }
        }
        const std::string reason = in_.static_layout_proven ? "the PC codec does not re-encode this static table byte-identical"
                                                            : "the static-instance layout is not proven on Quest";
        for (const auto& [row, prop] : props) {
            ConversionEntry e = detail::make_entry("QS.STATIC.AS_DYNAMIC", family_, subject_, *row, "static prop on actor " + id_name(prop.actor, IdKind::Actor),
                                                   "CModelCR + CTransformCR, model " + id_name(prop.model, IdKind::Model), reason, false);
            if (Status s = report.add(std::move(e)); !s.ok()) return s;
            if (in_.placements != nullptr) in_.placements->push_back(prop);
        }
        std::erase_if(group, [](const EmitRow& row) { return row.type == static_type() || row.type == static_sidecar_type(); });
        return Status{};
    }
};

class AudioRule final : public CarryRule {
public:
    using CarryRule::CarryRule;

    bool same(const EmitRow& row, const EmitContext&) const override {
        if (row.type != bank_type()) return true;
        if (in_.twins == nullptr || project_bank(row) != nullptr) return false;
        const auto twin = in_.twins->bank_events.find(row.name);
        return twin != in_.twins->bank_events.end() && covered(referenced(row), twin->second) == referenced(row).size();
    }

    Status apply_same(EmitGroup& group, const EmitContext&) const override {
        for (EmitRow& row : group)
            if (row.type == bank_type()) row.bytes = in_.twins->banks.at(row.name);
        return {};
    }

    std::optional<Status> convert(EmitGroup& group, const EmitContext&, ConversionReport& report) const override {
        std::vector<std::pair<EmitRow*, u64>> swaps;
        for (EmitRow& row : group) {
            if (row.type != bank_type() || project_bank(row) != nullptr) continue;
            const std::vector<u32> wanted = referenced(row);
            const std::optional<u64> bank = nearest_bank(row, wanted);
            if (!bank || covered(wanted, in_.twins->bank_events.at(*bank)) != wanted.size()) return std::nullopt;
            swaps.emplace_back(&row, *bank);
        }
        if (Status s = carry_project_banks(group, report); !s.ok()) return s;
        for (auto& [row, bank] : swaps) {
            const std::size_t events = referenced(*row).size();
            ConversionEntry e = detail::make_entry("QS.AUDIO.NEAREST_BANK", family_, subject_, *row, id_name(row->name, IdKind::Sound), id_name(bank, IdKind::Sound),
                                                   "it holds all " + std::to_string(events) + " events the level plays from the PC bank", false);
            if (Status s = report.add(std::move(e)); !s.ok()) return s;
            row->bytes = in_.twins->banks.at(bank);
        }
        return Status{};
    }

    Status drop(EmitGroup& group, const EmitContext&, ConversionReport& report) const override {
        if (Status s = carry_project_banks(group, report); !s.ok()) return s;
        for (const EmitRow& row : group) {
            if (row.type != bank_type() || project_bank(row) != nullptr) continue;
            const std::vector<u32> wanted = referenced(row);
            const std::optional<u64> bank = nearest_bank(row, wanted);
            const std::string left_out = "no Quest bank holds it, so bank " + id_name(row.name, IdKind::Sound) + " is left out";
            std::size_t missing = 0;
            for (const u32 event : wanted) {
                if (bank && std::ranges::binary_search(in_.twins->bank_events.at(*bank), event)) continue;
                ++missing;
                ConversionEntry e = detail::make_entry("QS.AUDIO.SILENT", family_, subject_, row, "event " + event_text(event), "", left_out, false);
                if (Status s = report.add(std::move(e)); !s.ok()) return s;
            }
            if (missing == 0) {
                ConversionEntry e = detail::make_entry("QS.AUDIO.SILENT", family_, subject_, row, "bank " + id_name(row.name, IdKind::Sound), "",
                                                       "it names no event any Quest bank shares, so it is left out", false);
                if (Status s = report.add(std::move(e)); !s.ok()) return s;
            }
        }
        std::erase_if(group, [&](const EmitRow& row) { return row.type == bank_type() && project_bank(row) == nullptr; });
        return {};
    }

private:
    const ProjectBank* project_bank(const EmitRow& row) const {
        if (row.type != bank_type()) return nullptr;
        const auto it = std::ranges::find(in_.project_banks, row.name, &ProjectBank::name);
        return it == in_.project_banks.end() ? nullptr : &*it;
    }

    // The project's own banks: never swapped or dropped. A Quest id collision stops the export; a bus the Quest
    // banks lack is rerouted to its nearest present parent; the bank then ships in the Android record.
    Status carry_project_banks(EmitGroup& group, ConversionReport& report) const {
        for (EmitRow& row : group) {
            const ProjectBank* project = project_bank(row);
            if (project == nullptr) continue;
            const std::span<const u8> bank = codecs::wwise::bank_in_any_resource(row.bytes);
            if (bank.empty())
                return detail::blocking("QUEST.EMIT.REPORT.DEFECT",
                                        "the project's sound bank is not a sound bank record; import its sounds again", project->label);
            if (Status s = check_quest_ids(*project, bank); !s.ok()) return s;

            std::vector<std::pair<u32, u32>> reroutes = quest_bus_reroutes(bank);
            std::vector<u8> rewritten = reroutes.empty() ? std::vector<u8>(bank.begin(), bank.end())
                                                         : codecs::wwise::rewrite_sound_output_buses(bank, reroutes);
            const bool rerouted = !rewritten.empty();
            for (const auto& [from, to] : reroutes) {
                const std::string reason = rerouted ? "the nearest parent bus the Quest game has"
                                                    : "the bank could not be rewritten, so its sounds still name the PC bus and may be silent";
                ConversionEntry e = detail::make_entry("QS.AUDIO.PROJECT_BUS", family_, project->label, row, bus_name(from), bus_name(to), reason, true);
                if (Status s = report.add(std::move(e)); !s.ok()) return s;
            }
            row.bytes = codecs::wwise::wrap_resource_android(rerouted ? std::span<const u8>(rewritten) : bank);

            const std::string replacement = "the Quest sound bank " + project->label;
            const std::string reason = "the PC bank's sounds in the Android bank record";
            std::vector<std::string_view> subjects(project->sounds.begin(), project->sounds.end());
            if (subjects.empty()) subjects.push_back(project->label);
            for (const std::string_view sound : subjects) {
                ConversionEntry e = detail::make_entry("QS.AUDIO.PROJECT_SOUND", family_, sound, row, project->label, replacement, reason, true);
                if (Status s = report.add(std::move(e)); !s.ok()) return s;
            }
        }
        return {};
    }

    // One QUEST.EMIT.SOUND_ID stop per sound (or the bank itself) owning an id the Quest stock banks own.
    Status check_quest_ids(const ProjectBank& project, std::span<const u8> bank) const {
        Status stop;
        std::set<std::string_view> named;
        for (const u32 id : codecs::wwise::ids_in_bank(bank)) {
            if (!std::ranges::binary_search(in_.quest_wwise_ids, id)) continue;
            const auto owner = std::ranges::find(project.owners, id, &std::pair<u32, std::string>::first);
            const std::string_view sound = owner == project.owners.end() ? std::string_view() : std::string_view(owner->second);
            if (!named.insert(sound).second) continue;
            if (sound.empty()) stop.add({Severity::Blocking, "QUEST.EMIT.SOUND_ID", with_regenerate("The project's sound bank"), project.label, std::nullopt});
            else stop.add({Severity::Blocking, "QUEST.EMIT.SOUND_ID", with_regenerate("'" + std::string(sound) + "'"), std::string(sound), std::nullopt});
        }
        return stop;
    }

    // (from, to) for each Sound output bus no Quest stock bank defines: to its parent, then Master Audio Bus.
    std::vector<std::pair<u32, u32>> quest_bus_reroutes(std::span<const u8> bank) const {
        std::vector<u32> used;
        for_each_hirc_object(bank, [&](u8 type, u32, std::span<const u8> body) {
            if (type == codecs::wwise::kHircSound && body.size() >= kSoundBusOffset + 4) used.push_back(read_u32(body, kSoundBusOffset));
        });
        std::ranges::sort(used);
        used.erase(std::unique(used.begin(), used.end()), used.end());
        if (used.empty() || in_.twins == nullptr) return {};

        std::set<u32> wanted(used.begin(), used.end());
        for (const ProjectBus& bus : kProjectBuses) wanted.insert(bus.id);
        std::set<u32> present;
        for (const auto& [name, record] : in_.twins->banks) {
            for_each_hirc_object(codecs::wwise::bank_in_any_resource(record), [&](u8 type, u32 id, std::span<const u8>) {
                if ((type == kHircBus || type == kHircAuxBus) && wanted.contains(id)) present.insert(id);
            });
        }

        std::vector<std::pair<u32, u32>> reroutes;
        for (const u32 bus : used) {
            if (present.contains(bus)) continue;
            u32 to = codecs::wwise::kMasterAudioBus;
            const ProjectBus* known = project_bus(bus);
            for (u32 parent = known != nullptr ? known->parent : 0; parent != 0;) {
                if (present.contains(parent)) {
                    to = parent;
                    break;
                }
                const ProjectBus* up = project_bus(parent);
                parent = up != nullptr ? up->parent : 0;
            }
            if (to != bus) reroutes.emplace_back(bus, to);
        }
        return reroutes;
    }

    std::vector<u32> referenced(const EmitRow& row) const {
        std::vector<u32> events = in_.referenced_events ? in_.referenced_events(row.name) : wwise_bank_events(row.bytes);
        std::ranges::sort(events);
        events.erase(std::unique(events.begin(), events.end()), events.end());
        return events;
    }

    // The Quest bank holding the most of the wanted events; ties go to the bank sharing the most of the PC bank's
    // own events, then to the lower name. nullopt when no bank shares any event.
    std::optional<u64> nearest_bank(const EmitRow& row, std::span<const u32> wanted) const {
        if (in_.twins == nullptr) return std::nullopt;
        const std::vector<u32> own = wwise_bank_events(row.bytes);
        std::optional<u64> best;
        std::size_t best_wanted = 0, best_own = 0;
        for (const auto& [name, events] : in_.twins->bank_events) {
            const std::size_t w = covered(wanted, events), o = covered(own, events);
            if (w + o == 0) continue;
            if (!best || w > best_wanted || (w == best_wanted && o > best_own)) {
                best = name;
                best_wanted = w;
                best_own = o;
            }
        }
        return best;
    }
};

class AnimRule final : public CarryRule {
public:
    using CarryRule::CarryRule;

    bool same(const EmitRow& row, const EmitContext&) const override {
        return row.type != animset_type() || (in_.twins != nullptr && in_.twins->animsets.contains(row.name));
    }

    Status apply_same(EmitGroup& group, const EmitContext&) const override {
        for (EmitRow& row : group)
            if (row.type == animset_type()) row.bytes = in_.twins->animsets.at(row.name);
        return {};
    }

    std::optional<Status> convert(EmitGroup& group, const EmitContext&, ConversionReport& report) const override {
        for (const EmitRow& row : group) {
            if (row.type != animset_type()) continue;
            ConversionEntry e = detail::make_entry("QS.ANIM.CARRY_PC", family_, subject_, row, id_name(row.name, IdKind::Asset), "",
                                                   "25 of the 40 stock animsets with a Quest twin are byte-identical", true);
            if (Status s = report.add(std::move(e)); !s.ok()) return s;
        }
        return Status{};
    }
};

}  // namespace

std::vector<u32> wwise_bank_events(std::span<const u8> bytes) {
    std::vector<u32> events;
    // The resource heads the bank with a u64 size and pads it to an alignment: 16 bytes on PC, 256 on Quest.
    std::size_t at = 16;
    while (at + 8 <= bytes.size() && at <= kMaxBankPad && std::memcmp(bytes.data() + at, "BKHD", 4) != 0) at += 16;
    if (at > kMaxBankPad || at + 8 > bytes.size()) return events;
    while (at + 8 <= bytes.size()) {
        const u32 size = read_u32(bytes, at + 4);
        const std::size_t body = at + 8;
        if (size > bytes.size() - body) break;
        if (std::memcmp(bytes.data() + at, "HIRC", 4) == 0 && size >= 4) {
            const std::size_t end = body + size;
            const u32 count = read_u32(bytes, body);
            std::size_t item = body + 4;
            for (u32 i = 0; i < count && item + 9 <= end; ++i) {
                const u8 kind = bytes[item];
                const u32 item_size = read_u32(bytes, item + 1);
                if (item_size < 4 || item_size > end - item - 5) break;
                if (kind == 4) events.push_back(read_u32(bytes, item + 5));
                item += 5 + item_size;
            }
        }
        at = body + size;
    }
    std::ranges::sort(events);
    events.erase(std::unique(events.begin(), events.end()), events.end());
    return events;
}

void QuestStockTwins::add_bank(u64 name, std::vector<u8> bytes) {
    bank_events[name] = wwise_bank_events(bytes);
    banks[name] = std::move(bytes);
}

std::unique_ptr<StepRule> make_carry_rule(Family f, const CarryInputs& in, std::string subject) {
    switch (f) {
        case Family::F2: return std::make_unique<EngineCarryRule>(f, in, std::move(subject));
        case Family::F3: return std::make_unique<CombatCarryRule>(f, in, std::move(subject));
        case Family::F5s: return std::make_unique<StaticRule>(f, in, std::move(subject));
        case Family::F13: return std::make_unique<AudioRule>(f, in, std::move(subject));
        case Family::F14: return std::make_unique<AnimRule>(f, in, std::move(subject));
        default: return nullptr;
    }
}

Status run_carry_steps(EmitGroup& group, const EmitContext& ctx, ConversionReport& report, const CarryInputs& in, std::string_view subject) {
    if (group.empty()) return {};
    const std::optional<Family> family = quest_family_of(group.front().type);
    std::unique_ptr<StepRule> rule = family ? make_carry_rule(*family, in, std::string(subject)) : nullptr;
    if (!rule)
        return detail::blocking("QUEST.EMIT.NO_RULE", "no QS1 carry rule for type " + detail::family_type_name(group.front().type), std::string(subject));
    if (Status s = run_steps(*rule, group, ctx, report); !s.ok()) return s;
    if (*family != Family::F2 && *family != Family::F3) return {};
    for (const EmitRow& row : group) {
        const bool combat = *family == Family::F3;
        std::string reason;
        if (!combat && emit::quest_type_derived(row.type))
            reason = "the Quest game registers it with the PC data layout; its Quest type " + detail::family_type_name(row.type) +
                     "Android is derived from its name";
        else if (!combat) reason = "the Quest engine has the code, but no Quest stock level uses it";
        else if (in.runtime == TargetRuntime::Stock)
            reason = "carried, unverified: the stock Quest game has no combat in custom levels; choose the Quest runtime With Echo Combat in Quest export settings";
        else reason = "carried, unverified: the nevr-runtime Quest combat plugin has no headset proof for this part, and it recognises only the stock combat levels by name";
        if (combat && emit::quest_type_derived(row.type))
            reason += "; no Quest game file names this type, so its Quest type is derived from its name the way every Quest type swap is";
        if (const std::optional<HeadsetWitness> seen = headset_witness(row.type)) {
            reason += "; a Quest headset run on " + std::string(seen->date) + " (" + std::string(seen->build) + ") saw this part work: " +
                      std::string(seen->evidence);
        }
        ConversionEntry e = detail::make_entry(combat ? "QS.F3.COMBAT_CARRY" : "QS.F2.ENGINE_CARRY", *family, subject, row,
                                               detail::family_type_name(row.type), "", std::move(reason), true);
        if (Status s = report.add(std::move(e)); !s.ok()) return s;
    }
    return {};
}

}  // namespace echo::quest
