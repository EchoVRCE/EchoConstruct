#include <echo/quest/rules_import.hpp>

namespace echo::quest {
namespace {

constexpr Step     Same = Step::Same;
constexpr Step     Converted = Step::Converted;
constexpr Step     Dropped = Step::Dropped;
constexpr Severity kInfo = Severity::Info;
constexpr Severity kWarn = Severity::Warning;

// QUEST_IMPORT_DESIGN §6, Quest to PC. Visibility (F15v) and rules and gamemode (F17) ride in the F15 row:
// Family is shared with the export table, whose checker requires exactly one row per family.
constexpr RuleCode kRuleCodes[] = {
    {"QI.SAME.PC_ORIGINAL", Same, kInfo, "{subject} uses its PC original"},
    {"QI.SAME.LEVEL_DATA", Same, kInfo, "{subject} is the level's own data, kept in the project"},
    {"QI.SAME.RETYPE", Same, kInfo, "{subject} is kept under its PC type; the layout is the same on both platforms"},
    {"QI.SAME.UNVERIFIED", Same, kWarn, "{subject} is kept under its PC type; its PC layout is not proven yet ({reason})"},
    {"QI.SAME.INVERSE_RULE", Same, kInfo, "{subject}: {original} rewritten to the PC form by the inverse of a twin-proven rule"},
    {"QI.SAME.SIDECAR", Same, kInfo, "{subject}: the gpu stream is written with its CPU row"},
    {"QI.TYPE.NO_FAMILY", Same, kWarn, "{subject} is kept under its PC type, which no family row lists ({reason})"},
    {"QI.TEX.TO_PC", Same, kInfo, "{subject}: the Quest texture is re-encoded in its PC format ({replacement})"},
    {"QI.MAT.RELAYOUT", Same, kInfo, "{subject}: the Quest material is laid out for the PC shaderset {replacement}"},
    {"QI.BANK.FOREIGN", Same, kWarn, "{subject}: a sound bank PC does not ship is carried in its Quest form"},
    {"QI.SCR.FOREIGN", Converted, kWarn, "{subject}: a script module PC does not ship is carried in its Quest form; its component is kept"},
    {"QI.MAT.NEAREST", Converted, kInfo, "{subject}: material {original} retargeted to the nearest PC material {replacement}"},
    {"QI.MAT.FALLBACK", Converted, kWarn, "{subject} draws with the fallback PC shaderset row {replacement} in place of the Quest-only {original} ({reason})"},
    {"QI.MAT.SHADERSET_QUEST", Converted, kInfo, "{subject}: a Quest-only shaderset is not staged; its materials are retargeted"},
    {"QI.MAT.PC_ROW", Converted, kInfo, "{subject} draws with the PC shaderset {replacement} in place of the Quest-only {original}, as that row's stock materials do"},
    {"QI.KEEP_QUEST_ROW", Converted, kWarn, "{subject}: no inverse rule matches {original}, so the Quest row is kept ({reason})"},
    {"QI.TEX.STREAMING", Converted, kInfo, "{subject}: the texture streaming lists are regenerated for the PC models"},
    {"QI.BANK.PC_EVENTS", Converted, kInfo, "{subject}: PC plays {original} from the PC bank {replacement}, which holds every event it uses"},
    {"QI.VIS.COUNTS", Converted, kWarn, "{subject}: the level's PVS counts disagree with the scene ({reason}), so PC draws everything"},
    {"QI.MODE.INFERRED", Converted, kInfo, "{subject} has no PC twin, so its game mode is inferred ({replacement})"},
    {"QI.MAT.DROPPED", Dropped, kWarn, "dropped {original} from {subject}: no PC material can draw it ({reason})"},
    {"QI.MAT.UNDRAWABLE", Dropped, kWarn, "{subject}: {original} has no PC shaderset that can draw it ({reason})"},
    {"QI.MAT.NO_PC_ROW", Dropped, kWarn, "{subject} keeps {original}, which no PC shaderset draws as Quest does, so those draws are missing on PC ({reason})"},
    {"QI.MAT.CONFORM", Converted, kWarn, "{subject} is re-authored for PC row {replacement} by the editor's material path ({reason})"},
    {"QI.MAT.VARIANT", Converted, kWarn, "{subject} is also drawn on PC row {replacement}, so a copy {original} is made for that row ({reason})"},
    {"QI.MAT.TEXTURE_LOST", Converted, kWarn, "{subject}: {original} of the project's textures are not drawn on PC row {replacement}; the row's stand-in textures draw there ({reason})"},
    {"QI.MAT.SCENE_ROW", Converted, kWarn, "{subject} is drawn by scene rows on PC row {replacement} with the layout for {original}; its constants may read wrong"},
    {"QI.MAT.CONFORM_LEFT", Converted, kWarn, "{subject} could not be converted for PC row {replacement}; the PC export will refuse it ({reason})"},
    {"QI.MAT.QUEST_ROW_LEFT", Dropped, kWarn, "{subject} still names the Quest-only shaderset {original} at {replacement}, which the PC game cannot load; the PC export will refuse it"},
    {"QI.MODEL.MESH_FLAGS", Converted, kWarn, "{subject}: mesh flag word {original}, which no PC mesh of its kind carries, is rewritten to {replacement} ({reason})"},
    {"QI.MODEL.REAUTHOR", Converted, kWarn, "{subject} is rebuilt from its own vertices by the editor's model path ({reason})"},
    {"QI.MODEL.STAND_IN", Converted, kWarn, "{subject} draws as a box stand-in on PC; its placement, collision and materials are kept ({reason})"},
    {"QI.MODEL.LEFT", Converted, kWarn, "{subject} could not be made PC-readable; the PC export will refuse it ({reason})"},
    {"QI.STATIC.PC_LAYOUT", Dropped, kWarn, "dropped {original} from {subject}: PC cannot read its static-instance layout"},
    {"QI.TEXOVR.PC_LAYOUT", Dropped, kWarn, "dropped {original} from {subject}: PC cannot read its texture override"},
    {"QI.PARTICLE.UNREADABLE", Dropped, kWarn, "dropped {original} from {subject}'s PC package: the effect does not decode on PC ({reason})"},
    {"QI.BANK.PC_SILENT", Dropped, kWarn, "{subject}: {original} is silent on PC; no PC bank holds its events"},
    {"QI.TYPE.PC_ABSENT", Dropped, kWarn, "dropped {subject}: {reason}"},
};

constexpr std::string_view kNa[] = {kNotApplicable};
constexpr std::string_view kF1a[] = {"QI.SAME.LEVEL_DATA", "QI.SAME.RETYPE"};
constexpr std::string_view kUnverified[] = {"QI.SAME.UNVERIFIED"};
constexpr std::string_view kF4a[] = {"QI.SAME.LEVEL_DATA", "QI.SAME.PC_ORIGINAL"};
constexpr std::string_view kF4b[] = {"QI.SCR.FOREIGN"};
constexpr std::string_view kF5a[] = {"QI.SAME.PC_ORIGINAL", "QI.SAME.RETYPE"};
constexpr std::string_view kMatDropped[] = {"QI.MAT.DROPPED"};
constexpr std::string_view kF5sc[] = {"QI.STATIC.PC_LAYOUT"};
constexpr std::string_view kF6a[] = {"QI.SAME.PC_ORIGINAL", "QI.MAT.RELAYOUT"};
constexpr std::string_view kF5b[] = {"QI.MODEL.MESH_FLAGS", "QI.MODEL.REAUTHOR", "QI.MODEL.STAND_IN", "QI.MODEL.LEFT"};
constexpr std::string_view kF6b[] = {"QI.MAT.NEAREST", "QI.MAT.FALLBACK", "QI.MAT.SHADERSET_QUEST", "QI.MAT.PC_ROW", "QI.MAT.CONFORM",
                                     "QI.MAT.VARIANT", "QI.MAT.TEXTURE_LOST", "QI.MAT.SCENE_ROW", "QI.MAT.CONFORM_LEFT"};
constexpr std::string_view kF6c[] = {"QI.MAT.DROPPED", "QI.MAT.NO_PC_ROW", "QI.MAT.QUEST_ROW_LEFT", "QI.MAT.UNDRAWABLE"};
constexpr std::string_view kF7a[] = {"QI.SAME.PC_ORIGINAL", "QI.TEX.TO_PC", "QI.SAME.SIDECAR", "QI.SAME.UNVERIFIED"};
constexpr std::string_view kF7b[] = {"QI.TEX.STREAMING"};
constexpr std::string_view kF7c[] = {"QI.TEXOVR.PC_LAYOUT"};
constexpr std::string_view kF8a[] = {"QI.SAME.INVERSE_RULE", "QI.SAME.SIDECAR"};
constexpr std::string_view kKeepQuest[] = {"QI.KEEP_QUEST_ROW"};
constexpr std::string_view kRetype[] = {"QI.SAME.RETYPE"};
constexpr std::string_view kF10c[] = {"QI.PARTICLE.UNREADABLE"};
constexpr std::string_view kInverse[] = {"QI.SAME.INVERSE_RULE"};
constexpr std::string_view kF12a[] = {"QI.SAME.PC_ORIGINAL", "QI.SAME.INVERSE_RULE", "QI.SAME.LEVEL_DATA"};
constexpr std::string_view kF13a[] = {"QI.SAME.PC_ORIGINAL", "QI.BANK.FOREIGN"};
constexpr std::string_view kF13b[] = {"QI.BANK.PC_EVENTS"};
constexpr std::string_view kF13c[] = {"QI.BANK.PC_SILENT"};
constexpr std::string_view kF14a[] = {"QI.SAME.PC_ORIGINAL", "QI.SAME.UNVERIFIED"};
constexpr std::string_view kF15a[] = {"QI.SAME.LEVEL_DATA", "QI.SAME.RETYPE", "QI.TYPE.NO_FAMILY"};
constexpr std::string_view kF15b[] = {"QI.VIS.COUNTS", "QI.MODE.INFERRED"};
constexpr std::string_view kF15c[] = {"QI.TYPE.PC_ABSENT"};

constexpr FamilyRules kRulesTable[] = {
    {Family::F1, "Gameplay and logic components", kF1a, kNa, kNa},
    {Family::F2, "Engine-present, corpus-absent logic", kUnverified, kNa, kNa},
    {Family::F3, "Combat", kUnverified, kNa, kNa},
    {Family::F4, "Scripts", kF4a, kF4b, kNa},
    {Family::F5, "Geometry", kF5a, kF5b, kMatDropped},
    {Family::F5s, "Static instances", kUnverified, kNa, kF5sc},
    {Family::F6, "Materials and shadersets", kF6a, kF6b, kF6c},
    {Family::F7, "Textures, streaming lists and overrides", kF7a, kF7b, kF7c},
    {Family::F8, "Baked lighting", kF8a, kKeepQuest, kNa},
    {Family::F9, "Atmosphere", kRetype, kNa, kNa},
    {Family::F10, "Particles and decals", kUnverified, kNa, kF10c},
    {Family::F11, "Physics", kInverse, kKeepQuest, kNa},
    {Family::F12, "UI", kF12a, kKeepQuest, kNa},
    {Family::F13, "Audio", kF13a, kF13b, kF13c},
    {Family::F14, "Animation", kF14a, kNa, kNa},
    {Family::F15, "Packaging, visibility, rules and gamemode", kF15a, kF15b, kF15c},
    {Family::F16, "Budget", kNa, kNa, kNa},
};

}  // namespace

std::span<const FamilyRules> quest_import_rules_table() noexcept { return kRulesTable; }

std::span<const RuleCode> quest_import_rule_codes() noexcept { return kRuleCodes; }

const RuleCode* find_import_rule_code(std::string_view code) noexcept {
    for (const RuleCode& rule : kRuleCodes)
        if (rule.code == code) return &rule;
    return nullptr;
}

bool import_family_has_code(Family f, std::string_view code) noexcept {
    for (const FamilyRules& row : kRulesTable) {
        if (row.f != f) continue;
        for (std::span<const std::string_view> cell : {row.same, row.converted, row.dropped})
            for (std::string_view c : cell)
                if (c == code && c != kNotApplicable) return true;
    }
    return false;
}

}  // namespace echo::quest
