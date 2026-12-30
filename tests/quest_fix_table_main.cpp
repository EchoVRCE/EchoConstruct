// QUEST_EXPORT_DESIGN §6.3, §7 (P6): every Quest rule code has a fix row or an explicit none; each fix is one undo step
// through persist::author_set_quest_overrides; the report's counts, groups and Checks findings; the lowspec world stays
// hidden; the runtime-light cap offers Keep all lights. Modes: --mutant fix-table-row-missing | fix-two-journal-entries |
// lowspec-world-visible | quest-lights-generic-code.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include <echo/codecs/irradiance_volumes.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/volumetric_lights.hpp>
#include <echo/document-model/document.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/persistence/quest_overrides.hpp>
#include <echo/quest/rules.hpp>
#include <echo/quest/steps_graphics.hpp>
#include <ui/controller.hpp>
#include <ui/quest_report_view.hpp>

using namespace echo;
namespace fs = std::filesystem;

namespace {

int         g_failed = 0;
std::string g_mutant;

// Undone steps stay listed until the next edit drops them, so count only the done ones.
std::size_t done_steps(ui::EditorController& c) {
    const std::vector<ui::EditorController::HistoryStep> steps = c.history_steps();
    return static_cast<std::size_t>(std::ranges::count_if(steps, [](const ui::EditorController::HistoryStep& h) { return h.done; }));
}

void check(bool ok, const std::string& what) {
    if (!ok) ++g_failed;
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
}

quest::ConversionEntry entry(std::string rule, std::string family, quest::Step step, Severity severity, u64 actor = 0) {
    quest::ConversionEntry e;
    e.rule = std::move(rule);
    e.family = std::move(family);
    e.step = step;
    e.severity = severity;
    e.unverified = step == quest::Step::Same;
    e.actor = actor;
    e.subject = "crate_01";
    e.original = "tex_crate_d";
    e.reason = "the Quest shaderset has no emissive pulse";
    return e;
}

void fix_table() {
    std::vector<ui::QuestFix> table(ui::quest_fix_table().begin(), ui::quest_fix_table().end());
    if (g_mutant == "fix-table-row-missing") std::erase_if(table, [](const ui::QuestFix& f) { return f.code == "QS.TEX.UNREADABLE"; });
    const std::vector<std::string> defects = ui::check_quest_fix_table(table);
    for (const std::string& d : defects) std::printf("FAIL fix-table: %s\n", d.c_str());
    g_failed += static_cast<int>(defects.size());
    check(defects.empty(), "fix-table: a row for every one of the " + std::to_string(quest::quest_rule_codes().size()) + " rule codes");

    // Each of the six Quest fix kinds is offered somewhere, and lookups find rows by code.
    for (const ui::PreflightFix kind : {ui::PreflightFix::QuestHide, ui::PreflightFix::QuestReplaceModel, ui::PreflightFix::QuestKeepRaw,
                                        ui::PreflightFix::QuestTakeSuggestion, ui::PreflightFix::QuestTextureCap,
                                        ui::PreflightFix::QuestRemoveOverride}) {
        bool offered = false;
        for (const ui::QuestFix& f : ui::quest_fix_table()) offered |= f.kind == kind;
        check(offered, "fix-table: offers " + std::string(ui::preflight_fix_id(kind)));
    }
    check(ui::quest_fixes_for("QS.MAT.NEAREST").size() == 2 && ui::find_quest_fix("QS.MAT.NEAREST", "replace_model") != nullptr,
          "fix-table: QS.MAT.NEAREST offers Hide and Replace model");
    check(ui::quest_fixes_for("QS.NOT.A.CODE").empty(), "fix-table: an unknown code has no rows");
    const quest::ConversionEntry nearest = entry("QS.MAT.NEAREST", "F6", quest::Step::Converted, Severity::Info, 7);
    check(ui::quest_fix_hint(*ui::find_quest_fix("QS.MAT.NEAREST", "hide"), nearest).ends_with("Lost: the Quest shaderset has no emissive pulse."),
          "fix-table: the hint fills {reason}");
}

void layer_fixes() {
    const model::QuestOverrides empty;
    const quest::ConversionEntry particle = entry("QS.PARTICLE.DROPPED", "F10", quest::Step::Dropped, Severity::Warning, 0x42);
    const Result<model::QuestOverrides> hidden = ui::quest_fix_layer(empty, particle, *ui::find_quest_fix(particle.rule, "hide"));
    check(hidden.has_value() && hidden.value().actors.size() == 1 && hidden.value().actors[0].actor == ActorNameHash{0x42} &&
              hidden.value().actors[0].kind == model::QuestActorOverride::Kind::Hide,
          "layer: Hide on Quest adds the actor's Hide override");
    if (hidden.has_value()) {
        const Result<model::QuestOverrides> again = ui::quest_fix_layer(hidden.value(), particle, *ui::find_quest_fix(particle.rule, "hide"));
        check(!again.has_value() && again.diagnostics().front().code == "QUEST.FIX.STALE", "layer: a second Hide is refused as stale");
        quest::ConversionEntry applied = entry("QS.OVERRIDE.HIDE", "", quest::Step::Override, Severity::Info, 0x42);
        const Result<model::QuestOverrides> removed =
            ui::quest_fix_layer(hidden.value(), applied, *ui::find_quest_fix(applied.rule, "remove_override"));
        check(removed.has_value() && removed.value().empty(), "layer: Remove this override takes the Hide back out");
    }
    quest::ConversionEntry no_actor = particle;
    no_actor.actor = 0;
    const Result<model::QuestOverrides> nobody = ui::quest_fix_layer(empty, no_actor, *ui::find_quest_fix(particle.rule, "hide"));
    check(!nobody.has_value() && nobody.diagnostics().front().code == "QUEST.FIX.NO_SUBJECT", "layer: Hide needs an object");

    quest::ConversionEntry astc = entry("QS.F7.ASTC", "F7", quest::Step::Same, Severity::Info);
    astc.name = 0xabc;
    astc.original = "BC7 2048x2048";
    const Result<model::QuestOverrides> raw = ui::quest_fix_layer(empty, astc, *ui::find_quest_fix(astc.rule, "keep_raw"));
    check(raw.has_value() && raw.value().textures.size() == 1 && raw.value().textures[0].texture == "0x0000000000000abc" &&
              raw.value().textures[0].footprint == "raw",
          "layer: Keep raw writes the texture's raw row");

    const ActorNameHash chosen[] = {ActorNameHash{7}, ActorNameHash{5}};
    model::QuestOverrides layer;
    layer.actors = {{ActorNameHash{5}, model::QuestActorOverride::Kind::LodBias, 0, -1}};
    const model::QuestOverrides apart = ui::with_keep_separate(layer, chosen, true);
    check(ui::keeps_separate(apart, chosen[0]) && ui::keeps_separate(apart, chosen[1]) && apart.actors.size() == 3 &&
              ui::with_keep_separate(apart, chosen, false) == layer,
          "layer: Keep separate covers a whole selection and leaves its other settings");

    const quest::ConversionEntry suggest = entry("QS.BUDGET.SUGGEST", "F16", quest::Step::Converted, Severity::Warning);
    model::QuestOverrides full_size;
    full_size.keep_full_size = true;
    const Result<model::QuestOverrides> fit = ui::quest_fix_layer(full_size, suggest, *ui::find_quest_fix(suggest.rule, "take_suggestion"));
    check(fit.has_value() && fit.value().empty(), "layer: Make it fit turns Keep full size textures off");
    const ui::QuestFix& cap = *ui::find_quest_fix(suggest.rule, "texture_cap");
    const Result<model::QuestOverrides> odd = ui::quest_fix_layer(empty, suggest, cap, {.texture_cap = 300});
    const Result<model::QuestOverrides> capped = ui::quest_fix_layer(empty, suggest, cap, {.texture_cap = 1024});
    check(!odd.has_value() && capped.has_value() && capped.value().texture_max_dim == 1024u, "layer: the cap takes only the offered sizes");

    const quest::ConversionEntry nearest = entry("QS.MAT.NEAREST", "F6", quest::Step::Converted, Severity::Info, 9);
    const ui::QuestFix& replace = *ui::find_quest_fix(nearest.rule, "replace_model");
    check(!ui::quest_fix_layer(empty, nearest, replace).has_value(), "layer: Replace model needs a model");
    const Result<model::QuestOverrides> swapped = ui::quest_fix_layer(empty, nearest, replace, {.asset = 0xabc});
    check(swapped.has_value() && swapped.value().actors.size() == 1 && swapped.value().actors[0].asset == 0xabc,
          "layer: Replace model sets the actor's model");

    const quest::ConversionEntry cosmetic = entry("QS.COSMETIC.UNVERIFIED", "F1", quest::Step::Same, Severity::Warning);
    const Result<model::QuestOverrides> none = ui::quest_fix_layer(empty, cosmetic, ui::quest_fixes_for(cosmetic.rule).front());
    check(!none.has_value() && none.diagnostics().front().code == "QUEST.FIX.NONE", "layer: a none row refuses and says what to do");
    const quest::ConversionEntry script = entry("QS.F4.SCRIPT_DROPPED", "F4", quest::Step::Dropped, Severity::Warning);
    const ui::QuestFix opens_settings{"QS.F4.SCRIPT_DROPPED", "open_script_compiler_settings", "", "", ui::PreflightFix::OpenScriptCompilerSettings};
    const Result<model::QuestOverrides> page = ui::quest_fix_layer(empty, script, opens_settings);
    check(!page.has_value() && page.diagnostics().front().code == "QUEST.FIX.NOT_LAYER", "layer: the script compiler fix only opens settings");
}

std::shared_ptr<quest::ConversionReport> canned_report(u64 actor) {
    auto report = std::make_shared<quest::ConversionReport>();
    for (quest::ConversionEntry e : {entry("QS.PARTICLE.DROPPED", "F10", quest::Step::Dropped, Severity::Warning, actor),
                                     entry("QS.MAT.NEAREST", "F6", quest::Step::Converted, Severity::Info, actor),
                                     entry("QS.OVERRIDE.HIDE", "", quest::Step::Override, Severity::Info, actor),
                                     entry("QS.COSMETIC.UNVERIFIED", "F1", quest::Step::Same, Severity::Warning),
                                     entry("QS.F9.KEPT", "F9", quest::Step::Same, Severity::Info)}) {
        const Status added = report->add(e);
        check(added.ok(), "report: the canned " + e.rule + " entry is accepted" +
                              (added.ok() ? std::string() : ": " + added.diagnostics().front().message));
    }
    report->assign_ids();
    return report;
}

void report_view() {
    const std::shared_ptr<quest::ConversionReport> report = canned_report(0);
    const ui::QuestReportCounts n = ui::count_quest_report(*report);
    check(n.dropped == 1 && n.converted == 1 && n.overrides == 1 && n.cosmetics == 1 && n.unverified == 1 && n.warnings == 2,
          "summary: counts by step, cosmetics apart");
    const std::string summary = ui::quest_report_summary(n);
    check(summary == "1 dropped \xC2\xB7 1 converted \xC2\xB7 1 cosmetic unverified \xC2\xB7 1 unverified \xC2\xB7 1 override",
          "summary: " + summary);
    check(ui::quest_report_summary({}) == "Nothing changes on Quest", "summary: an empty report says so");
    const std::vector<u32> order = ui::quest_report_order(*report);
    std::vector<ui::QuestReportGroup> groups;
    for (const u32 i : order) groups.push_back(ui::quest_report_group(report->entries()[i]));
    check(std::ranges::is_sorted(groups) && groups.front() == ui::QuestReportGroup::Dropped && groups.back() == ui::QuestReportGroup::Override,
          "groups: Dropped first, your overrides last");

}

void lowspec() {
    ui::detail::g_quest_world_lowspec_shown = g_mutant == "lowspec-world-visible";
    const std::span<const model::QuestWorld> worlds = ui::quest_world_choices();
    const bool hidden = worlds.size() == 1 && worlds[0] == model::QuestWorld::Project;
    if (!hidden) std::printf("FAIL lowspec: the Quest export page offers the lowspec world, which no exporter reads yet\n");
    check(hidden, "lowspec: only the project's own world is offered");
    ui::detail::g_quest_world_lowspec_shown = false;
}

void journal(const fs::path& corpus) {
    ui::EditorController c;
    check(c.open_stock_level(corpus, "mpl_arena_a").ok(), "fixture: mpl_arena_a opens");
    if (c.document().actors.empty()) return;
    const model::Actor& actor = c.document().actors.front();
    const u64           nodeid = static_cast<u64>(actor.nodeid);
    const model::QuestOverrides before = c.document().quest_overrides;
    const std::size_t steps = done_steps(c);

    ui::detail::g_quest_fix_two_entries = g_mutant == "fix-two-journal-entries";
    const quest::ConversionEntry particle = entry("QS.PARTICLE.DROPPED", "F10", quest::Step::Dropped, Severity::Warning, nodeid);
    const Status done = ui::apply_quest_fix(c, particle, *ui::find_quest_fix(particle.rule, "hide"));
    ui::detail::g_quest_fix_two_entries = false;
    check(done.ok(), "journal: Hide on Quest applies");
    const std::size_t added = done_steps(c) - steps;
    if (added != 1) std::printf("FAIL journal: one fix is one undo step (%zu steps)\n", added);
    check(added == 1, "journal: the fix added " + std::to_string(added) + " undo step(s)");
    check(persist::quest_actor_text(c.document().quest_overrides, actor.nodeid) == "hide", "journal: the actor is hidden on Quest");
    c.undo();
    check(c.document().quest_overrides == before, "journal: one Undo restores the layer");

    // The Checks panel's path: the published report's warning as a finding, fixed through ui::apply_fix.
    ui::publish_quest_report(canned_report(nodeid), ui::QuestReportKind::Export, "mpl_arena_a", {});
    const std::vector<ui::PreflightFinding> findings = ui::quest_report_findings(*ui::last_quest_report().report, c.document());
    check(findings.size() == 2, "checks: the report's two warnings become findings");
    const auto dropped = std::ranges::find(findings, std::string("QS.PARTICLE.DROPPED"), &ui::PreflightFinding::code);
    check(dropped != findings.end() && dropped->fix == ui::PreflightFix::QuestHide && dropped->actors.size() == 1 && dropped->actors[0] == actor.id,
          "checks: the dropped particle names its object and offers Hide on Quest");
    if (dropped != findings.end()) {
        check(ui::quest_entry_of(*dropped) != nullptr, "checks: the finding leads back to its report entry");
        const std::size_t at = done_steps(c);
        check(ui::apply_fix(c, *dropped, {}).ok() && done_steps(c) == at + 1, "checks: apply_fix runs the Quest fix as one step");
        c.undo();
        ui::clear_quest_report();
        check(ui::quest_entry_of(*dropped) == nullptr && !ui::apply_fix(c, *dropped, {}).ok(), "checks: a fix from a replaced report is refused");
    }
}

const quest::EmitContext& no_context() {   // the graphics rules never read the context
    alignas(quest::EmitContext) static unsigned char storage[sizeof(quest::EmitContext)]{};
    return *reinterpret_cast<const quest::EmitContext*>(storage);
}

std::vector<u8> scene_with(int shafts, int runtime_lights) {
    codecs::SceneResource s;   // the verbatim members hold their serialized empty forms
    s.irradiance_volumes = codecs::encode_irradiance_volumes(codecs::IrradianceVolumesData{}).value();
    s.shape_lists.assign(6 * (2 * 8 + 4), 0);
    s.sound_volumes.assign(4, 0);
    s.sound_portal_groups.assign(4, 0);
    for (int i = 0; i < shafts; ++i) {
        codecs::VolumetricLight v;
        v.name = 0x5000 + i;
        v.intensity = 1.0f + static_cast<f32>(i);
        s.volumes_56.push_back(codecs::volumetric_row_of(v));
    }
    for (int i = 0; i < runtime_lights; ++i) {
        codecs::SceneLight l{};
        l.intensity = 1.0f + static_cast<f32>(i);
        l.usage = 7;   // runtime
        l.shadow_vis_index = i;
        s.lights.push_back(l);
    }
    Result<std::vector<u8>> bytes = codecs::encode_scene_resource(s);
    return bytes.has_value() ? bytes.value() : std::vector<u8>{};
}

// NOTE 60: the report offers "Keep all lights" exactly on the runtime-light cap, never on a light-shaft reduction.
void light_cap_fix() {
    const auto evidence = [](u64 pc, u64 low, double pc_light, double low_light) {
        return quest::TwinEvidence{"x", {pc, pc_light, 1}, {low, low_light, 2}};
    };
    std::vector<quest::FeatureCensus> census;
    census.push_back({quest::GraphicsFeature::RuntimeLights, {evidence(4, 2, 8, 2)}, {}});   // keep 2 of 4 at 50%
    census.push_back({quest::GraphicsFeature::LightShafts, {evidence(4, 2, 0, 0)}, {}});     // keep 2 of 4
    const quest::GraphicsPolicy policy = quest::graphics_policy_from(std::move(census));
    const u64 scene_type = quest::graphics_type_hash(quest::graphics_feature_info(quest::GraphicsFeature::RuntimeLights), platform::Platform::Win10);
    quest::EmitGroup        group = {{scene_type, 0xA2, scene_with(4, 4)}};
    quest::ConversionReport report;
    const Status            s = quest::run_graphics_steps(group, no_context(), report, policy, "fixture_map");
    const quest::ConversionEntry* lights = nullptr;
    const quest::ConversionEntry* shafts = nullptr;
    for (const quest::ConversionEntry& e : report.entries()) {
        if (e.original.ends_with("runtime lights")) lights = &e;
        if (e.original.ends_with("volumetric light shafts")) shafts = &e;
    }
    check(s.ok() && lights != nullptr && shafts != nullptr, "light-cap: the fixture reduces both its runtime lights and its light shafts");
    if (lights == nullptr || shafts == nullptr) return;
    check(ui::find_quest_fix(lights->rule, "keep_all_lights") != nullptr,
          "light-cap: the runtime-light reduction offers Keep all lights (its code: " + lights->rule + ")");
    check(ui::find_quest_fix(shafts->rule, "keep_all_lights") == nullptr,
          "light-cap: the light-shaft reduction does not offer Keep all lights (its code: " + shafts->rule + ")");
}

}  // namespace

int main(int argc, char** argv) {
    fs::path corpus;
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--mutant") == 0) g_mutant = argv[++i];
        else if (std::strcmp(argv[i], "--corpus") == 0) corpus = argv[++i];
    }
    perf::set_mutants(g_mutant);
    fix_table();
    layer_fixes();
    report_view();
    light_cap_fix();
    lowspec();
    if (corpus.empty()) {
        std::printf("FAIL usage: quest_fix_table_tests --corpus <dir> [--mutant ...]\n");
        return 2;
    }
    journal(corpus);
    std::printf("%s (%d failed)\n", g_failed == 0 ? "QUEST FIX TABLE TESTS PASS" : "QUEST FIX TABLE TESTS FAIL", g_failed);
    return g_failed == 0 ? 0 : 1;
}
