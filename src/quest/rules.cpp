#include <echo/quest/rules.hpp>

#include <algorithm>
#include <set>
#include <unordered_map>

namespace echo::quest {
namespace {

#include "quest_families.inc"

constexpr std::array<std::string_view, kFamilyCount> kFamilyNames = {
    "F1", "F2", "F3", "F4", "F5", "F5s", "F6", "F7", "F8", "F9", "F10", "F11", "F12", "F13", "F14", "F15", "F16"};

using enum Step;
constexpr Severity kInfo = Severity::Info;
constexpr Severity kWarn = Severity::Warning;

// Same entries are written only for unverified carries, so every (a) template reads as an "unverified" note.
// Textures follow Q4b: full PC size, the most compact ASTC footprint that passes the detail gate (6x6, 5x5, 4x4),
// raw when none does; 8x8 is never chosen automatically.
constexpr RuleCode kRuleCodes[] = {
    {"QS.F1.RETYPE", Same, kInfo, "{subject}: {original} carried unchanged; unverified on Quest ({reason})"},
    {"QS.COSMETIC.UNVERIFIED", Same, kWarn,
     "{subject}: cosmetic {original} carried unchanged; no Quest level shows cosmetics placed in a level, so it is unverified ({reason})"},
    {"QS.F2.ENGINE_CARRY", Same, kWarn,
     "{subject}: {original} carried; not yet verified on the headset ({reason})"},
    {"QS.F2.ENGINE_ABSENT", Dropped, kWarn, "dropped {original} on {subject}: the Quest engine lacks it ({reason})"},
    {"QS.F2.PC_ONLY", Dropped, kWarn, "{subject}: {original} is left out of the Quest level and kept in the PC level ({reason})"},
    {"QS.TYPE.PC_ONLY", Dropped, kWarn, "{subject}: {original} works on PC only, so the Quest level leaves it out and the PC level keeps it ({reason})"},
    {"QS.CARRY.UNREADABLE", Dropped, kWarn,
     "{subject}: this {original} could not be read from the PC game files ({reason}), so the Quest level leaves it out"},
    {"QS.F3.COMBAT_CARRY", Same, kWarn, "{subject}: combat {original} carried as-is; unverified until the combat port (QC)"},
    {"QS.F3.NEEDS_NEVR", Dropped, kWarn,
     "{subject}: combat {original} needs Echo Combat on the headset, so this Quest build leaves it out ({reason})"},
    {"QS.F3.COMBAT_PORT", Converted, kInfo, "{subject}: combat {original} replaced with the proven Quest form {replacement} ({reason})"},
    {"QS.F4.SCRIPT_MODULE", Same, kInfo, "{subject}: script {original} built as the Android module {replacement}; unverified on Quest ({reason})"},
    {"QS.F4.PORT_UNWITNESSED", Same, kWarn,
     "{subject}: script {original} binds port {replacement}, which no Quest level was seen using; unverified on the headset ({reason})"},
    {"QS.F4.COMBAT_WALK_ONLY", Dropped, kWarn, "{original} ({reason})"},
    {"QS.F4.SCRIPT_MISSING", Dropped, kWarn, "{subject}: {original} ({reason}). The Quest game does not have the scripts for this"},
    {"QS.F4.SCRIPT_DROPPED", Dropped, kWarn, "{subject}: the Quest map runs without this: {original} ({reason})"},
    {"QS.F4.SCRIPT_TIMED_OUT", Dropped, kWarn,
     "{subject}: the script {original} ran out of time while the export built it, so Quest runs without {replacement}. Export again"},
    {"QS.F4.EDIT_PC_ONLY", Converted, kWarn,
     "{subject}: Quest runs the script {original} without {replacement} ({reason})"},
    {"QS.F5.RETYPE", Same, kInfo, "{subject}: geometry {original} carried unchanged; unverified on Quest ({reason})"},
    {"QS.BUDGET.MESH_LOD", Converted, kInfo, "{subject}: mesh {original} simplified to {replacement} to fit the Quest budget ({reason})"},
    {"QS.MERGE.GROUPED", Converted, kInfo, "{subject}: {original} were combined into {replacement} ({reason})"},
    {"QS.MERGE.KEPT", Converted, kInfo, "{subject}: {original} stayed separate on Quest. {reason}"},
    {"QS.MERGE.SIMPLER", Converted, kWarn, "{subject}: {original} is drawn with {replacement} on Quest. {reason}"},
    {"QS.MERGE.DISCARDED", Converted, kWarn, "{subject}: {original} were not combined, so {replacement}. {reason}"},
    {"QS.F5S.RETYPE", Same, kInfo, "{subject}: static instance table {original} carried unchanged; unverified on Quest ({reason})"},
    {"QS.STATIC.AS_DYNAMIC", Converted, kInfo,
     "{subject}: static instance {original} exported as a CModelCR plus CTransformCR with the same model and transform ({reason})"},
    {"QS.F6.MATERIAL", Same, kInfo, "{subject}: material {original} rewritten for the Quest shaderset as {replacement}; unverified on Quest ({reason})"},
    {"QS.MAT.NEAREST", Converted, kInfo, "{subject}: material {original} replaced with the nearest Quest material {replacement} ({reason})"},
    {"QS.MAT.FALLBACK", Converted, kWarn,
     "{subject}: material {original} replaced with the common Quest opaque material {replacement}; lost: {reason}"},
    {"QS.MAT.PC_SHADER", Dropped, kInfo, "left out shader {original}: it runs on PC only ({reason})"},
    {"QS.F7.ASTC", Same, kInfo, "{subject}: texture {original} encoded as {replacement} at full PC size; unverified on Quest ({reason})"},
    {"QS.TEX.BELOW_GATE", Converted, kWarn,
     "{subject}: texture {original} kept at {replacement} below the detail gate; Quest has no raw format for it ({reason})"},
    {"QS.BUDGET.TEXTURE_CAP", Converted, kInfo, "{subject}: texture {original} reduced to {replacement} ({reason})"},
    {"QS.BUDGET.FITTED", Converted, kInfo, "{subject}: {original} were reduced to fit the headset, {replacement} ({reason})"},
    {"QS.TEX.OVERRIDE_BAKED", Converted, kInfo, "{subject}: texture override {original} baked into the material binding {replacement}"},
    {"QS.TEX.OVERRIDE_DROPPED", Dropped, kWarn, "dropped texture override {original} on {subject}: {reason}"},
    {"QS.TEX.UNREADABLE", Dropped, kWarn,
     "dropped texture {original} on {subject}: it could not be read ({reason}); its bindings use the Quest default texture"},
    {"QS.TEX.UNUSED", Dropped, kInfo, "left out texture {original}: nothing on the Quest map shows it ({reason})"},
    {"QS.TEX.OVERRIDE_KEPT", Same, kInfo, "{subject}: {original} carried unchanged; unverified on Quest ({reason})"},
    {"QS.TEX.OVERRIDE_REDUCED", Converted, kWarn, "{subject}: {original} reduced to {replacement}, as the Quest lowspec levels do ({reason})"},
    {"QS.F8.LIGHTING", Same, kInfo, "{subject}: baked lighting {original} converted by the Quest rules; unverified on Quest ({reason})"},
    {"QS.BUDGET.LIGHTMAP_CAP", Converted, kInfo, "{subject}: lightmap {original} downscaled to {replacement} ({reason})"},
    {"QS.F8.PROBE_TRANSCODED", Converted, kInfo, "{subject}: reflection probes {original} transcoded to {replacement} for Quest ({reason})"},
    {"QS.F8.PROBE_CLIPPED", Converted, kWarn,
     "{subject}: reflection probes {original} transcoded to {replacement}; the brightest light was clipped ({reason})"},
    {"QS.F8.PROBE_RAW", Converted, kWarn,
     "{subject}: reflection probes {original} kept uncompressed ({replacement}) to keep their brightness above 1; they use {reason} of headset memory"},
    {"QS.F9.KEPT", Same, kInfo, "{subject}: {original} kept as on PC; unverified on Quest ({reason})"},
    {"QS.FX.REDUCED", Converted, kWarn, "{subject}: {original} reduced to {replacement}, as the Quest lowspec levels do ({reason})"},
    {"QS.FX.DROPPED", Dropped, kWarn, "dropped {original} on {subject}: not rendered on Quest ({reason})"},
    {"QS.F10.RETYPE", Same, kWarn, "{subject}: effect {original} carried unchanged; unverified on the headset ({reason})"},
    {"QS.PARTICLE.REWRITE", Converted, kInfo, "{subject}: particle effect {original} rewritten to the Quest layout ({reason})"},
    {"QS.PARTICLE.REDUCED", Converted, kWarn, "{subject}: {original} reduced to {replacement}, as the Quest lowspec levels do ({reason})"},
    {"QS.PARTICLE.DROPPED", Dropped, kWarn, "dropped {original} on {subject}: the Quest game ships no particle effects and turns decals off ({reason})"},
    {"QS.F11.PHYSICS", Same, kInfo, "{subject}: physics {original} converted by the Quest flag rules; unverified on Quest ({reason})"},
    {"QS.KEEP_PC_ROW", Converted, kWarn, "{subject}: kept the PC {original} row unchanged because no Quest rule matched ({reason})"},
    {"QS.F12.CANVAS", Same, kInfo, "{subject}: UI {original} converted by the Quest canvas rules; unverified on Quest ({reason})"},
    {"QS.F13.STOCK_SWAP", Same, kInfo, "{subject}: sound bank {original} swapped for its Quest twin {replacement}; unverified on Quest ({reason})"},
    {"QS.AUDIO.NEAREST_BANK", Converted, kInfo, "{subject}: sound bank {original} replaced with the Quest bank {replacement} ({reason})"},
    {"QS.AUDIO.PROJECT_SOUND", Converted, kInfo,
     "{subject}: your imported sound carried for Quest in {replacement} (PCM, same sound); unverified on a headset ({reason})"},
    {"QS.AUDIO.PROJECT_BUS", Converted, kWarn, "{subject}: imported sounds routed to {replacement} on Quest; the Quest game has no {original} ({reason})"},
    {"QS.AUDIO.SILENT", Dropped, kWarn, "sound {original} silent on Quest: {reason}"},
    {"QS.F14.STOCK_SWAP", Same, kInfo, "{subject}: animation set {original} swapped for its Quest twin {replacement}; unverified on Quest ({reason})"},
    {"QS.ANIM.CARRY_PC", Converted, kWarn, "{subject}: animation set {original} has no Quest twin; the PC bytes are carried, unverified ({reason})"},
    {"QS.F15.REBUILT", Same, kInfo, "{subject}: {original} rebuilt for Quest by the writer; unverified on Quest ({reason})"},
    {"QS.F15.STOCK_REPLACED", Converted, kWarn,
     "{subject}: the headset pack replaces the stock Quest level {replacement}; that level plays as yours until you restore it ({reason})"},
    {"QS.BUDGET.OVER", Converted, kWarn,
     "{subject}: uses {original} after everything the export can safely reduce, more than any stock Quest level ({reason}). It may run badly or "
     "not load; what would help most is reducing {replacement}"},
    {"QS.BUDGET.SUGGEST", Converted, kWarn,
     "{subject}: uses {original}, more than any stock Quest level ({reason}); nothing was reduced. What would help: {replacement}"},
    {"QS.BUDGET.HEAVY", Converted, kWarn,
     "{subject}: has {original}; stock Quest levels have {reason}. The export does not reduce these; what would help: {replacement}"},
    {"QS.OVERRIDE.HIDE", Override, kInfo, "{subject}: hidden on Quest by your override"},
    {"QS.OVERRIDE.REPLACE_ASSET", Override, kInfo, "{subject}: {original} replaced with {replacement} by your override"},
    {"QS.OVERRIDE.LOD_BIAS", Override, kInfo, "{subject}: LOD bias {replacement} set by your override"},
    {"QS.OVERRIDE.TEXTURE_CAP", Override, kInfo, "{subject}: textures capped at {replacement} by your override"},
    {"QS.OVERRIDE.LOWSPEC_WORLD", Override, kInfo, "{subject}: the Quest lowspec world {replacement} used by your override"},
    {"QS.OVERRIDE.MISSING_ACTOR", Override, kInfo, "override for {subject} ignored: no such actor in the project"},
    {"QS.OVERRIDE.TEXTURE", Override, kInfo, "{subject}: {replacement} on Quest by your override"},
    {"QS.OVERRIDE.KEEP_FULL_SIZE", Override, kInfo, "{subject}: textures kept at full size by your choice, even when they do not fit the headset"},
    {"QS.OVERRIDE.KEEP_SEPARATE", Override, kInfo, "{subject}: never combined with other objects on Quest, by your choice"},
    {"QS.TEX.PROJECT_PIXELS", Same, kInfo,
     "{subject}: {original} use the project's own pixels at full size ({replacement}); Quest's own copies are not used ({reason})"},
    {"QS.FX.LIGHTS_REDUCED", Converted, kWarn, "{subject}: {original} reduced to {replacement}, as the Quest lowspec levels do ({reason})"},
    {"QS.OVERRIDE.KEEP_ALL_LIGHTS", Override, kWarn, "{subject}: all {replacement} kept at PC brightness by your choice ({reason})"},
    {"QS.F15.ENGINE_LIMITS_OMITTED", Dropped, kInfo, "{subject}: the PC engine limits {original} are not written for Quest ({reason})"},
    {"QS.F15.FAMILY_PC_ONLY", Dropped, kWarn, "{subject}: the host family copy {original} is written for PC only, not for Quest ({reason})"},
    {"QS.F15.QUEST_COPY", Converted, kInfo, "{subject}: differs from the PC map, because {reason}"},
    {"QS.F15.GONE_WITH_OBJECT", Dropped, kInfo, "{subject}: not in the Quest map, because {reason}"},
    {"QS.F15.LEVEL_COUNTERPART", Converted, kWarn, "{subject}: the {reason}, {original}, isn't on Quest; used {replacement}"},
    {"QS.F15.CLONE_SOURCE_PC_ONLY", Dropped, kWarn,
     "{subject}: the level it was cloned from, {original}, isn't on Quest, so the Quest map is written as an original map ({reason})"},
    {"QS.F15.RULES_PC_ONLY", Dropped, kWarn,
     "{subject}: the map's rules file {original} is not in the Quest level, so the headset plays with the game's own rules for it ({reason})"},
};

using Cell = std::span<const std::string_view>;
constexpr std::string_view kNa[] = {kNotApplicable};

// A carried stock row the PC game files cannot give back, and a row whose type has no Quest version, are left out of
// the Quest level, whatever the family.
constexpr std::string_view kUnreadable[] = {"QS.CARRY.UNREADABLE", "QS.TYPE.PC_ONLY"};
constexpr std::string_view kF1a[] = {"QS.F1.RETYPE", "QS.COSMETIC.UNVERIFIED"};
constexpr std::string_view kF2a[] = {"QS.F2.ENGINE_CARRY"};
constexpr std::string_view kF2c[] = {"QS.F2.ENGINE_ABSENT", "QS.F2.PC_ONLY", "QS.CARRY.UNREADABLE", "QS.TYPE.PC_ONLY"};
constexpr std::string_view kF3a[] = {"QS.F3.COMBAT_CARRY"};
constexpr std::string_view kF3b[] = {"QS.F3.COMBAT_PORT"};
constexpr std::string_view kF3c[] = {"QS.F3.NEEDS_NEVR", "QS.CARRY.UNREADABLE", "QS.TYPE.PC_ONLY"};
constexpr std::string_view kF4a[] = {"QS.F4.SCRIPT_MODULE", "QS.F4.PORT_UNWITNESSED"};
constexpr std::string_view kF4b[] = {"QS.F4.EDIT_PC_ONLY"};
constexpr std::string_view kF4c[] = {"QS.F4.COMBAT_WALK_ONLY", "QS.F4.SCRIPT_MISSING", "QS.F4.SCRIPT_DROPPED", "QS.F4.SCRIPT_TIMED_OUT", "QS.CARRY.UNREADABLE", "QS.TYPE.PC_ONLY"};
constexpr std::string_view kF5a[] = {"QS.F5.RETYPE"};
constexpr std::string_view kF5b[] = {"QS.BUDGET.MESH_LOD", "QS.MERGE.GROUPED", "QS.MERGE.KEPT", "QS.MERGE.DISCARDED", "QS.MERGE.SIMPLER"};
constexpr std::string_view kF5sa[] = {"QS.F5S.RETYPE"};
constexpr std::string_view kF5sb[] = {"QS.STATIC.AS_DYNAMIC"};
constexpr std::string_view kF6a[] = {"QS.F6.MATERIAL"};
constexpr std::string_view kF6b[] = {"QS.MAT.NEAREST", "QS.MAT.FALLBACK"};
constexpr std::string_view kF6c[] = {"QS.MAT.PC_SHADER", "QS.CARRY.UNREADABLE", "QS.TYPE.PC_ONLY"};
constexpr std::string_view kF7a[] = {"QS.F7.ASTC", "QS.TEX.OVERRIDE_KEPT", "QS.TEX.PROJECT_PIXELS"};
constexpr std::string_view kF7b[] = {"QS.TEX.BELOW_GATE", "QS.BUDGET.TEXTURE_CAP", "QS.TEX.OVERRIDE_BAKED", "QS.TEX.OVERRIDE_REDUCED"};
constexpr std::string_view kF7c[] = {"QS.TEX.OVERRIDE_DROPPED", "QS.TEX.UNREADABLE", "QS.TEX.UNUSED", "QS.CARRY.UNREADABLE", "QS.TYPE.PC_ONLY"};
constexpr std::string_view kF8a[] = {"QS.F8.LIGHTING"};
constexpr std::string_view kF8b[] = {"QS.BUDGET.LIGHTMAP_CAP", "QS.KEEP_PC_ROW", "QS.F8.PROBE_TRANSCODED", "QS.F8.PROBE_CLIPPED",
                                    "QS.F8.PROBE_RAW"};
constexpr std::string_view kF9a[] = {"QS.F9.KEPT"};
constexpr std::string_view kF9b[] = {"QS.FX.REDUCED", "QS.FX.LIGHTS_REDUCED"};
constexpr std::string_view kF9c[] = {"QS.FX.DROPPED", "QS.CARRY.UNREADABLE", "QS.TYPE.PC_ONLY"};
constexpr std::string_view kF10a[] = {"QS.F10.RETYPE"};
constexpr std::string_view kF10b[] = {"QS.PARTICLE.REWRITE", "QS.PARTICLE.REDUCED"};
constexpr std::string_view kF10c[] = {"QS.PARTICLE.DROPPED", "QS.CARRY.UNREADABLE", "QS.TYPE.PC_ONLY"};
constexpr std::string_view kF11a[] = {"QS.F11.PHYSICS"};
constexpr std::string_view kKeepPcRow[] = {"QS.KEEP_PC_ROW"};
constexpr std::string_view kF12a[] = {"QS.F12.CANVAS"};
constexpr std::string_view kF13a[] = {"QS.F13.STOCK_SWAP"};
constexpr std::string_view kF13b[] = {"QS.AUDIO.NEAREST_BANK", "QS.AUDIO.PROJECT_SOUND", "QS.AUDIO.PROJECT_BUS"};
constexpr std::string_view kF13c[] = {"QS.AUDIO.SILENT", "QS.CARRY.UNREADABLE", "QS.TYPE.PC_ONLY"};
constexpr std::string_view kF14a[] = {"QS.F14.STOCK_SWAP"};
constexpr std::string_view kF14b[] = {"QS.ANIM.CARRY_PC"};
constexpr std::string_view kF15a[] = {"QS.F15.REBUILT"};
constexpr std::string_view kF15b[] = {"QS.F15.STOCK_REPLACED", "QS.F15.QUEST_COPY", "QS.F15.LEVEL_COUNTERPART"};
constexpr std::string_view kF15c[] = {"QS.F15.ENGINE_LIMITS_OMITTED", "QS.F15.FAMILY_PC_ONLY", "QS.F15.RULES_PC_ONLY",
                                     "QS.F15.CLONE_SOURCE_PC_ONLY", "QS.F15.GONE_WITH_OBJECT",
                                     "QS.CARRY.UNREADABLE", "QS.TYPE.PC_ONLY"};
constexpr std::string_view kF16b[] = {"QS.BUDGET.TEXTURE_CAP", "QS.BUDGET.FITTED", "QS.BUDGET.MESH_LOD", "QS.BUDGET.OVER", "QS.BUDGET.SUGGEST",
                                     "QS.BUDGET.HEAVY"};

constexpr FamilyRules kRulesTable[] = {
    {Family::F1, "Gameplay and logic components", kF1a, kNa, kUnreadable},
    {Family::F2, "Engine-present, corpus-absent logic", kF2a, kNa, kF2c},
    {Family::F3, "Combat", kF3a, kF3b, kF3c},
    {Family::F4, "Scripts", kF4a, kF4b, kF4c},
    {Family::F5, "Geometry", kF5a, kF5b, kUnreadable},
    {Family::F5s, "Static-instance table", kF5sa, kF5sb, kUnreadable},
    {Family::F6, "Materials and shaders", kF6a, kF6b, kF6c},
    {Family::F7, "Textures", kF7a, kF7b, kF7c},
    {Family::F8, "Baked lighting", kF8a, kF8b, kUnreadable},
    {Family::F9, "Atmosphere and real-time effects", kF9a, kF9b, kF9c},
    {Family::F10, "Particles and decals", kF10a, kF10b, kF10c},
    {Family::F11, "Physics and collision", kF11a, kKeepPcRow, kUnreadable},
    {Family::F12, "UI", kF12a, kKeepPcRow, kUnreadable},
    {Family::F13, "Audio", kF13a, kF13b, kF13c},
    {Family::F14, "Animation", kF14a, kF14b, kUnreadable},
    {Family::F15, "Level packaging", kF15a, kF15b, kF15c},
    {Family::F16, "Budget", kNa, kF16b, kNa},
};

constexpr std::string_view kPlaceholders[] = {"{subject}", "{original}", "{replacement}", "{reason}"};

void check_cell(const FamilyRules& row, Cell cell, Step column, std::span<const RuleCode> codes,
                std::vector<std::string>& out, std::set<std::string_view>& referenced) {
    const std::string where = std::string(family_name(row.f)) + " (" + std::string(step_name(column)) + ")";
    if (cell.empty()) {
        out.push_back(where + ": empty cell; list its codes or n/a");
        return;
    }
    if (std::ranges::find(cell, kNotApplicable) != cell.end()) {
        if (cell.size() != 1) out.push_back(where + ": n/a listed together with codes");
        return;
    }
    for (std::string_view code : cell) {
        const auto rule = std::ranges::find(codes, code, &RuleCode::code);
        if (rule == codes.end()) {
            out.push_back(where + ": code " + std::string(code) + " has no template");
            continue;
        }
        referenced.insert(code);
        if (rule->step != column)
            out.push_back(where + ": code " + std::string(code) + " is a " + std::string(step_name(rule->step)) + " code");
    }
}

}  // namespace

std::string_view family_name(Family f) noexcept {
    const auto i = static_cast<std::size_t>(f);
    return i < kFamilyCount ? kFamilyNames[i] : std::string_view{};
}

std::optional<Family> family_from_name(std::string_view name) noexcept {
    const auto it = std::ranges::find(kFamilyNames, name);
    if (it == kFamilyNames.end()) return std::nullopt;
    return static_cast<Family>(it - kFamilyNames.begin());
}

std::span<const FamilyType> quest_family_types() noexcept { return kFamilyTypes; }

std::optional<Family> quest_family_of(u64 win10_type) noexcept {
    static const std::unordered_map<u64, Family> by_hash = [] {
        std::unordered_map<u64, Family> map;
        map.reserve(std::size(kFamilyTypes));
        for (const FamilyType& row : kFamilyTypes) map.emplace(row.win10, row.family);
        return map;
    }();
    const auto it = by_hash.find(win10_type);
    if (it == by_hash.end()) return std::nullopt;
    return it->second;
}

std::span<const FamilyRules> quest_rules_table() noexcept { return kRulesTable; }
std::span<const RuleCode>    quest_rule_codes() noexcept { return kRuleCodes; }

const RuleCode* find_rule_code(std::string_view code) noexcept {
    static const std::unordered_map<std::string_view, const RuleCode*> by_code = [] {
        std::unordered_map<std::string_view, const RuleCode*> map;
        for (const RuleCode& rule : kRuleCodes) map.emplace(rule.code, &rule);
        return map;
    }();
    const auto it = by_code.find(code);
    return it == by_code.end() ? nullptr : it->second;
}

bool family_has_code(Family f, std::string_view code) noexcept {
    const auto i = static_cast<std::size_t>(f);
    if (i >= std::size(kRulesTable) || code == kNotApplicable) return false;
    const FamilyRules& row = kRulesTable[i];
    for (Cell cell : {row.same, row.converted, row.dropped})
        if (std::ranges::find(cell, code) != cell.end()) return true;
    return false;
}

std::vector<std::string> check_rules_table(std::span<const FamilyRules> table, std::span<const RuleCode> codes) {
    std::vector<std::string> out;
    std::set<std::string_view> referenced;
    std::array<int, kFamilyCount> rows_per_family{};
    for (const FamilyRules& row : table) {
        const auto i = static_cast<std::size_t>(row.f);
        if (i >= kFamilyCount) {
            out.push_back("a row names family " + std::to_string(i) + ", which does not exist");
            continue;
        }
        ++rows_per_family[i];
        check_cell(row, row.same, Step::Same, codes, out, referenced);
        check_cell(row, row.converted, Step::Converted, codes, out, referenced);
        check_cell(row, row.dropped, Step::Dropped, codes, out, referenced);
    }
    for (std::size_t i = 0; i < kFamilyCount; ++i)
        if (rows_per_family[i] != 1)
            out.push_back(std::string(kFamilyNames[i]) + ": " + std::to_string(rows_per_family[i]) + " rows in the table, not 1");

    std::set<std::string_view> seen;
    for (const RuleCode& rule : codes) {
        const std::string code(rule.code);
        if (!seen.insert(rule.code).second) out.push_back(code + ": listed twice");
        if (rule.severity == Severity::Blocking) out.push_back(code + ": Blocking; only hard stops block");
        if (rule.report_template.empty()) {
            out.push_back(code + ": no report template");
        } else {
            for (std::size_t at = rule.report_template.find('{'); at != std::string_view::npos;
                 at = rule.report_template.find('{', at + 1)) {
                const std::string_view rest = rule.report_template.substr(at);
                if (std::ranges::none_of(kPlaceholders, [&](std::string_view p) { return rest.starts_with(p); }))
                    out.push_back(code + ": unknown placeholder in its template");
            }
        }
        const bool used = referenced.contains(rule.code);
        if (rule.step == Step::Override && used) out.push_back(code + ": an Override code inside a family cell");
        if (rule.step != Step::Override && !used) out.push_back(code + ": orphan; no family cell lists it");
    }
    return out;
}

Status run_steps(const StepRule& rule, EmitGroup& group, const EmitContext& ctx, ConversionReport& report) {
    if (std::ranges::all_of(group, [&](const EmitRow& row) { return rule.same(row, ctx); }))
        return rule.apply_same(group, ctx);
    if (std::optional<Status> converted = rule.convert(group, ctx, report)) return std::move(*converted);
    return rule.drop(group, ctx, report);
}

}  // namespace echo::quest
