#pragma once
// QUEST-QS1: the carry families of QUEST_PLAN rev 3 §3.2.
//   F2  engine-present, corpus-absent logic: retype-carry, one unverified (a) entry per row. (c) only for a type
//       libr15_check shows the Quest engine lacks ("dropped <comp>: the Quest engine lacks it").
//   F3  combat: retype-carry as-is, one entry per row, unverified until the combat port (QC). QC owns (b).
//   F5s static instances: QUEST_QT1 proved the layout on both platforms, so a table the PC codec re-encodes
//       byte-identical is (a). Otherwise QS.STATIC.AS_DYNAMIC: each static prop becomes a dynamic placement (a
//       CModelCR row naming the same model on the same actor, whose CTransformCR row is kept).
//   F13 audio: a sound bank with a Quest twin holding every event the level uses is swapped for it (a); a bank
//       without one takes the nearest Quest bank by event id when that bank holds every event (b); otherwise the
//       bank is left out with one "sound <event> silent on Quest" entry per event no Quest bank supplies (c).
//   F14 animation: an animset with a Quest twin is swapped for it (a); a PC-only animset keeps its PC bytes,
//       listed unverified (b), since 25 of the 40 stock twins are byte-identical.
// Component tables of these families (CSoundCR, CAnimationCR, ...) are layout-identical and retype.
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <echo/quest/rules.hpp>

namespace echo::quest {

// The event ids (Wwise HIRC type 4) a sound bank resource defines, ascending; empty when it is not a bank.
std::vector<u32> wwise_bank_events(std::span<const u8> bank_resource);

// The Quest stock files the F13 and F14 swaps read, by resource name.
struct QuestStockTwins {
    std::unordered_map<u64, std::vector<u8>> banks;
    std::map<u64, std::vector<u32>>          bank_events;   // ordered, so the nearest-bank pick is deterministic
    std::unordered_map<u64, std::vector<u8>> animsets;

    void add_bank(u64 name, std::vector<u8> bytes);
    void add_animset(u64 name, std::vector<u8> bytes) { animsets[name] = std::move(bytes); }
};

// The Quest export's target runtime, carried per request (JobRequest::quest_runtime), never from the shared context.
using TargetRuntime = persist::QuestRuntime;

// A sound bank the project imported (custom sounds), carried for Quest by the F13 rule.
struct ProjectBank {
    u64         name{};                                // data_name_key(bank_seed), the Win10 row's name
    std::string label;                                 // bank_seed, e.g. "my_arena_sounds"
    std::vector<std::pair<u32, std::string>> owners;   // every id the bank owns -> its sound's name; the BKHD id -> "" (the bank)
    std::vector<std::string> sounds;                   // sound names, for per-sound entries
    // The PC map's own bank row (Win10 record), written beside the package (map_builder: BuiltMap::custom_bank), so
    // the PC package never holds it; empty when the bank was not built.
    std::span<const u8> resource;
};

struct DynamicPlacement {
    u64  actor{};
    u64  model{};
    bool operator==(const DynamicPlacement&) const = default;
};

struct CarryInputs {
    const QuestStockTwins* twins{};
    std::unordered_set<u64> engine_absent;   // PC types libr15_check shows the Quest engine lacks; empty today
    bool static_layout_proven = true;        // QUEST_QT1: CGStaticInstanceResource is (a) on PC and Quest
    // The model a static instance draws: its actor's row `model_slot` in the level's CStaticInstanceModelCR.
    std::function<std::optional<u64>(u64 actor, u32 model_slot)> static_model_of;
    // The events the level plays from a bank; null means every event the PC bank defines.
    std::function<std::vector<u32>(u64 bank)> referenced_events;
    std::vector<DynamicPlacement>* placements{};   // out: the AS_DYNAMIC props, for Q9's CModelCR rows
    std::span<const ProjectBank> project_banks;    // the project's own banks, by Win10 row name
    std::span<const u32>         quest_wwise_ids;  // every id the Quest stock banks own, sorted; empty while unknown
    TargetRuntime                runtime = TargetRuntime::Stock;
};

// F2, F3, F5s, F13 or F14; nullptr for any other family.
std::unique_ptr<StepRule> make_carry_rule(Family, const CarryInputs&, std::string subject);

// run_steps for the group's family, then the unverified (a) entries of the F2 and F3 rows that were carried.
Status run_carry_steps(EmitGroup&, const EmitContext&, ConversionReport&, const CarryInputs&, std::string_view subject);

}  // namespace echo::quest
