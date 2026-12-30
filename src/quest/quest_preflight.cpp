#include <echo/quest/quest_preflight.hpp>

#include <algorithm>
#include <cstdio>
#include <iterator>
#include <unordered_map>
#include <unordered_set>

#include <echo/codecs/emitters.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/quest/combat_port.hpp>
#include <echo/quest/emit_quest.hpp>
#include <echo/quest/export_context.hpp>
#include <echo/quest/missing_scripts.hpp>
#include <echo/quest/rules.hpp>
#include <echo/quest/steps_graphics.hpp>
#include <echo/quest/steps_script.hpp>

#include "emit_detail.hpp"

namespace echo::quest {
namespace {

constexpr const char* kSoundIdRoles[6] = {"sound", "media", "event", "action", "attenuation", "bank"};

std::string megabytes(u64 bytes) {
    char text[32];
    std::snprintf(text, sizeof text, "%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    return text;
}

std::string size_text(u64 bytes) { return bytes < (1u << 20) ? std::to_string((bytes + 1023) / 1024) + " KB" : megabytes(bytes); }

std::string hex_name(u64 type) {
    char text[24];
    std::snprintf(text, sizeof text, "0x%016llx", static_cast<unsigned long long>(type));
    return text;
}

// The census name, as the Quest report's entries print it; else the emitter's, without its platform suffix.
// Built once: both tables are linear to search and the predictor names up to thousands of types per run.
const std::unordered_map<u64, std::string_view>& type_names() {
    static const std::unordered_map<u64, std::string_view> names = [] {
        std::unordered_map<u64, std::string_view> out;
        for (const FamilyType& t : quest_family_types())
            if (!t.sidecar) out.try_emplace(t.win10, t.name);
        for (const codecs::CrEmitter& e : codecs::cr_emitters()) {
            std::string_view name = e.type_name;
            if (name.ends_with("Win10")) name.remove_suffix(5);
            if (!name.empty()) out.try_emplace(static_cast<u64>(e.type), name);
        }
        return out;
    }();
    return names;
}

const std::unordered_set<u64>& graphics_component_types() {
    static const std::unordered_set<u64> types = [] {
        std::unordered_set<u64> out;
        for (const GraphicsFeatureInfo& info : graphics_features())
            if (info.source == FeatureSource::ComponentTable) out.insert(graphics_type_hash(info, Platform::Win10));
        return out;
    }();
    return types;
}

std::string type_name(u64 win10_type, bool hex_names) {
    if (hex_names) return hex_name(win10_type);
    const auto it = type_names().find(win10_type);
    return it != type_names().end() ? std::string(it->second) : std::string("a component type this build has no name for");
}

std::string used_text(const TypeUse& use) {
    return use.count == 1 ? "1 in the map" : std::to_string(use.count) + " in the map";
}

QuestPreflightLine line(Severity severity, std::string_view code, std::string message, std::string hint = {}, std::vector<u64> nodeids = {}) {
    return QuestPreflightLine{severity, std::string(code), std::move(message), std::move(hint), std::move(nodeids)};
}

void add_type_lines(const QuestPreflightInput& in, bool hex_names, std::vector<QuestPreflightLine>& out) {
    std::vector<const TypeUse*> types;
    types.reserve(in.types.size());
    for (const TypeUse& use : in.types) types.push_back(&use);
    std::ranges::sort(types, [](const TypeUse* a, const TypeUse* b) { return a->win10_type < b->win10_type; });

    std::vector<QuestPreflightLine> f2, f3, dropped;
    for (const TypeUse* use : types) {
        const std::string name = "'" + type_name(use->win10_type, hex_names) + "' (" + used_text(*use) + ")";
        const std::optional<Family> family = quest_family_of(use->win10_type);
        // A combat type no Quest file names predicts Dropped, but under nevr the export carries it with its derived type.
        const bool left_out = emit::left_out_of_quest(use->win10_type, in.runtime);
        const bool derived_carry = !left_out && emit::quest_type_derived(use->win10_type);
        if (left_out || (!derived_carry && predict_component(use->win10_type, in.ctx->graphics) == Predicted::Dropped)) {
            // A type with no Quest type (the export's own call) and a graphics table the policy drops are left out before
            // the rows are retyped; any other "dropped" row stops the export (QUEST.EMIT.NO_RULE), so its line is red.
            if (left_out && family == Family::F3)
                dropped.push_back(line(Severity::Warning, "QP.DROPPED",
                                       name + " is a combat component: it needs Echo Combat on the headset, so this Quest build leaves it out",
                                       "choose the Quest runtime With Echo Combat in Quest export settings to keep it", use->nodeids));
            else if (left_out)
                dropped.push_back(line(Severity::Warning, "QP.DROPPED",
                                       name + " works on PC only, so the Quest level leaves it out (" + emit::left_out_reason(use->win10_type) + ")",
                                       "it stays in the PC level", use->nodeids));
            else if (graphics_component_types().contains(use->win10_type))
                dropped.push_back(line(Severity::Warning, "QP.DROPPED", name + " is left out of the Quest level: the Quest graphics policy drops it",
                                       "it stays in the PC level", use->nodeids));
            else if (!family)
                dropped.push_back(line(Severity::Blocking, "QP.DROPPED", name + " has no Quest export rule, so the Quest export stops on it",
                                       "remove it from the map, or export the PC level only", use->nodeids));
            else
                dropped.push_back(line(Severity::Blocking, "QP.DROPPED", name + " has no Quest type, so the Quest export stops on it",
                                       "remove it from the map, or export the PC level only", use->nodeids));
            continue;
        }
        if (!family) continue;
        if (*family == Family::F2) {
            f2.push_back(line(Severity::Info, "QP.F2",
                              name + (derived_carry ? " is carried; not yet verified on the headset: the Quest game registers it with the PC data "
                                                      "layout (its Quest type is derived from its name)"
                                                    : " is carried, unverified: the Quest engine has the code, but no Quest stock level uses it"),
                              "check it on the headset", use->nodeids));
        } else if (*family == Family::F3) {
            const CombatPortProvider* port = in.runtime == persist::QuestRuntime::Nevr ? combat_ports().find(use->win10_type) : nullptr;
            if (port != nullptr)
                f3.push_back(line(Severity::Info, "QP.F3", name + " is ported for the runtime with Echo Combat by '" + std::string(port->name()) + "'", "",
                                  use->nodeids));
            else if (in.runtime == persist::QuestRuntime::Stock)
                f3.push_back(line(Severity::Info, "QP.F3", name + " is carried, unverified: the stock Quest game has no combat in custom levels",
                                  "choose the Quest runtime With Echo Combat in Quest export settings", use->nodeids));
            else
                f3.push_back(line(Severity::Info, "QP.F3",
                                  name + " is carried, unverified: Echo Combat on the headset has no headset proof for this part" +
                                      (derived_carry ? ", and no Quest game file names its type (its Quest type is derived from its name)" : ""),
                                  "it recognises only the stock combat levels by name", use->nodeids));
        }
    }
    for (std::vector<QuestPreflightLine>* group : {&f2, &f3, &dropped})
        std::ranges::move(*group, std::back_inserter(out));
}

void add_sound_id_lines(const QuestPreflightInput& in, std::vector<QuestPreflightLine>& out) {
    if (in.quest_ids.empty() || perf::mutant("preflight-no-sound-id")) return;
    for (const PreflightSound& s : in.sounds) {
        for (std::size_t role = 0; role < std::size(kSoundIdRoles); ++role) {
            if (s.ids[role] == 0 || !std::ranges::binary_search(in.quest_ids, s.ids[role])) continue;
            out.push_back(line(Severity::Blocking, "QP.SOUND_ID", "'" + s.name + "' clashes with a Quest game sound id; use Regenerate sound ids",
                               std::string("its ") + kSoundIdRoles[role] + " id is also a Quest stock sound's"));
            break;
        }
    }
}

// Live lights are no line here: the export brings them down itself (the arena's 138 become 14).
void add_budget_lines(const QuestPreflightInput& in, std::vector<QuestPreflightLine>& out) {
    const QuestBudget& b = in.ctx->budget;
    if (b.memory_limit() != 0 && in.load.memory_bytes > b.memory_limit())
        out.push_back(line(Severity::Warning, "QP.OVER_BUDGET",
                           "The map needs " + megabytes(in.load.memory_bytes) + " of memory on Quest after the export shrinks its pictures, more than the heaviest Quest level, " +
                               stock_level_text(b.texture_level) + " (" + megabytes(b.memory_limit()) + "). Use fewer or smaller pictures and models.",
                           "turn off Keep full size pictures, or use fewer or smaller pictures and models"));
    if (b.audio_bytes != 0 && in.load.audio_bytes > b.audio_bytes)
        out.push_back(line(Severity::Warning, "QP.OVER_BUDGET",
                           "The map's sounds take " + megabytes(in.load.audio_bytes) + ", more than those of any Quest level (" + megabytes(b.audio_bytes) + "). Use fewer or shorter sounds.",
                           "shorter or fewer project sounds; the export never reduces them on its own"));
}

}  // namespace

std::vector<QuestPreflightLine> quest_preflight(const QuestPreflightInput& in) {
    std::vector<QuestPreflightLine> out;
    if (!in.quest_target) return out;
    const bool hex_names = perf::mutant("preflight-hex-names");
    // No Quest game file is needed to say this, so it shows before the Quest data is read.
    if (is_combat_map(in.script_assets))
        out.push_back(line(Severity::Warning, "QP.COMBAT_WALK_ONLY", std::string(kCombatUnfinished),
                           "you can still export it; " + std::string(kCombatUnfinishedWhy)));
    if (!in.quest_data)
        out.push_back(line(Severity::Warning, "QP.NO_QUEST_DATA", "No Quest data folder is set, so the Quest export has nothing to convert against",
                           "choose the Quest files in Settings > Game"));
    else if (in.ctx == nullptr)
        out.push_back(line(Severity::Info, "QP.NO_QUEST_DATA", "Quest data loading: the carry, drop and budget lines follow once it has loaded"));

    for (const PcOnlyLine& own : in.pc_only) {
        std::string       message = own.message;
        const NeededStep* missing = own.steps.empty() || in.ctx == nullptr ? nullptr : missing_step(own.steps, *in.ctx);
        if (!own.steps.empty() && missing == nullptr) continue;
        if (const std::size_t at = message.find("{step}"); missing != nullptr && at != std::string::npos) message.replace(at, 6, missing->label);
        out.push_back(line(Severity::Warning, "QP.PC_ONLY_SCRIPT", std::move(message),
                           missing != nullptr ? std::string(kMissingStepHint) : "scripts on Quest need Google's Android tools: Settings > Game gets them"));
        out.back().nodeids = own.nodeids;
    }
    if (in.ctx != nullptr) {
        for (ScriptLoss& loss : script_losses(scripts_missing_on_quest(in.script_assets, *in.ctx)))
            out.push_back(line(Severity::Warning, "QP.SCRIPT_MISSING", loss.what + " (" + loss.names + ")",
                               "the Quest game does not have the scripts for this; the PC version keeps it"));
        add_type_lines(in, hex_names, out);
    }
    add_sound_id_lines(in, out);
    if (in.ctx != nullptr) add_budget_lines(in, out);
    if (!in.sounds.empty()) {
        u64 pcm = 0;
        for (const PreflightSound& s : in.sounds) pcm += s.pcm_bytes;
        const std::string count = in.sounds.size() == 1 ? std::string("1 project sound goes") : std::to_string(in.sounds.size()) + " project sounds go";
        out.push_back(line(Severity::Info, "QP.SOUNDS", count + " into the Quest level's own sound bank (" + size_text(pcm) + " of sound data)",
                           "Quest custom sounds are unverified until a headset run plays them"));
    }
    return out;
}

PreflightPanelList preflight_panel_lines(std::span<const QuestPreflightLine> lines, std::size_t max) {
    PreflightPanelList list;
    list.shown.reserve(std::min(max, lines.size()));
    for (const Severity severity : {Severity::Blocking, Severity::Warning, Severity::Info})
        for (const QuestPreflightLine& l : lines) {
            if (list.shown.size() == max) break;
            if (l.severity == severity) list.shown.push_back(&l);
        }
    list.more = lines.size() - list.shown.size();
    return list;
}

std::string preflight_more_text(std::size_t more) { return "and " + std::to_string(more) + " more (see quest_report preflight)"; }

std::string_view quest_runtime_name(persist::QuestRuntime runtime) noexcept {
    return runtime == persist::QuestRuntime::Nevr ? "nevr" : "stock";
}

std::optional<persist::QuestRuntime> parse_quest_runtime(std::string_view name) noexcept {
    if (name == "stock") return persist::QuestRuntime::Stock;
    if (name == "nevr") return persist::QuestRuntime::Nevr;
    return std::nullopt;
}

}  // namespace echo::quest
