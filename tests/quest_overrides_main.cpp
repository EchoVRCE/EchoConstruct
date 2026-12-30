// QO1: the Quest override layer. Persistence (snapshot and journal), undo, apply on a Quest export only, the
// empty layer as a no-op, LOD bias onto budget meshes and a budget suggestion taken as one undo step.
#include <echo/document-model/command_stack.hpp>
#include <echo/document-model/document.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/persistence/feature_origins.hpp>
#include <echo/persistence/project.hpp>
#include <echo/persistence/quest_overrides.hpp>
#include <echo/quest/apply_overrides.hpp>
#include "../src/persistence/bytes.hpp"
#include "../src/persistence/journal_entry.hpp"
#include "../src/persistence/snapshot.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace echo;
using Kind = model::QuestActorOverride::Kind;

namespace {

int g_pass = 0, g_fail = 0;

void check(bool ok, const std::string& what) {
    (ok ? g_pass : g_fail)++;
    std::printf("  %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
}

int finish() {
    std::printf("quest_overrides_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}

std::vector<u8> save(const model::Document& doc, const persist::ProjectSettings& settings) {
    const Result<std::vector<u8>> bytes = persist::write_snapshot(doc, settings);
    return bytes.ok() ? bytes.value() : std::vector<u8>{};
}

bool rebinds(const persist::JournaledCommand& entry) {
    const Result<persist::AuthoredCommand> again = persist::rebind(entry);
    return again.ok() && again.value().entry.kind == entry.kind && again.value().entry.payload == entry.payload;
}

quest::QuestExportPlan unwrap(Result<quest::QuestExportPlan> r) {
    for (const Diagnostic& d : r.diagnostics()) std::printf("  refused: %s %s\n", d.code.c_str(), d.message.c_str());
    return r.has_value() ? std::move(r.value()) : quest::QuestExportPlan{};
}

std::size_t count_rule(const quest::ConversionReport& report, std::string_view rule) {
    std::size_t n = 0;
    for (const quest::ConversionEntry& e : report.entries()) n += e.rule == rule;
    return n;
}

bool has_warning(const Result<persist::Snapshot>& r, std::string_view code) {
    for (const Diagnostic& d : r.diagnostics())
        if (d.severity == Severity::Warning && d.code == code) return true;
    return false;
}

// Naming an actor re-keys its nodeid to rad_hash(name), so main() reads them back after naming.
ActorNameHash kCrate{}, kLamp{}, kBulb{}, kRock{};
constexpr ActorNameHash kGone{0x99};
constexpr u64 kRockAsset = 0xABC;
const quest::AssetKey kMeshA{1, 0xA}, kMeshB{1, 0xB};

}  // namespace

int main(int argc, char** argv) {
    const std::string mutant = argc > 2 && std::strcmp(argv[1], "--mutant") == 0 ? argv[2] : "";
    perf::set_mutants(mutant);

    model::Document     doc;
    model::CommandStack stack(doc);
    model::DocumentEditor& ed = stack.editor();
    ed.set_level_name("qo1_overrides");
    std::vector<ActorId> ids;
    for (const auto& [nodeid, name] : {std::pair{ActorNameHash{0x10}, "crate"}, {ActorNameHash{0x20}, "lamp"}, {ActorNameHash{0x30}, "bulb"}, {ActorNameHash{0x40}, "rock"}}) {
        ids.push_back(ed.create_actor(nodeid));
        ed.set_actor_name(ids.back(), name);
    }
    kCrate = model::find_actor(doc, ids[0])->nodeid, kLamp = model::find_actor(doc, ids[1])->nodeid;
    kBulb = model::find_actor(doc, ids[2])->nodeid, kRock = model::find_actor(doc, ids[3])->nodeid;
    ed.set_actor_parent(ids[2], ids[1]);
    ed.set_kept_bakes({kBulb, kRock});
    const model::VisObjectRule lamp_rule{kLamp, model::VisRuleKind::Always, {}};
    ed.set_vis_rules_delta(std::span(&lamp_rule, 1), {});
    persist::ProjectSettings settings;
    settings.level_name = "qo1_overrides";

    // An old project (no layer) re-saves byte-identically.
    const std::vector<u8> pristine = save(doc, settings);
    const Result<persist::Snapshot> old_project = persist::read_snapshot(pristine);
    model::Document reopened = old_project.ok() ? old_project.value().doc : model::Document{};
    if (mutant == "empty-writes") reopened.quest_overrides.keep_full_size = true;
    check(!pristine.empty() && old_project.ok() && save(reopened, old_project.value().settings) == pristine,
          "RT0: a project without Quest overrides re-saves byte-identically");

    // One gesture, one undo step.
    model::QuestOverrides layer;
    layer.actors = {{kRock, Kind::ReplaceAsset, kRockAsset, 0}, {kLamp, Kind::Hide, 0, 0}, {kCrate, Kind::LodBias, 0, -1},
                    {kGone, Kind::Hide, 0, 0}, {kLamp, Kind::LodBias, 0, -2}};
    if (mutant == "hide-sibling") layer.actors[1].actor = kRock;
    layer.texture_max_dim = 1024;
    layer.keep_full_size = true;
    layer.world = model::QuestWorld::Lowspec;
    layer.textures = {{"rock_d", "6x6", 512}, {"auto_row", "", 0}};
    stack.apply(persist::author_set_quest_overrides(doc, layer, "Quest overrides").command);
    model::QuestOverrides expected = layer;
    persist::normalize_quest_overrides(expected);
    check(expected.actors.size() == 4 && expected.textures.size() == 1, "N1: Hide drops the actor's other overrides; an automatic texture row is dropped");
    check(doc.quest_overrides == expected, "U1: the layer is set, normalized");
    stack.undo();
    check(doc.quest_overrides.empty(), "U2: one undo clears the whole layer");
    stack.redo();
    check(doc.quest_overrides == expected, "U3: redo restores it");

    // Snapshot and journal round trips.
    model::Document to_save = doc;
    if (mutant == "drop-section") to_save.quest_overrides = {};
    const std::vector<u8> saved = save(to_save, settings);
    const Result<persist::Snapshot> reloaded = persist::read_snapshot(saved);
    check(reloaded.ok() && reloaded.value().doc.quest_overrides == doc.quest_overrides && save(reloaded.value().doc, settings) == saved,
          "RT1: save and reload keep the layer, and the reload re-saves byte-identically");
    const Result<persist::AuthoredCommand> sample = persist::sample_of_kind("SetQuestOverrides");
    check(sample.ok() && rebinds(sample.value().entry), "RT2: SetQuestOverrides is a registered journal kind that rebinds byte for byte");
    check(rebinds(persist::author_set_quest_overrides(doc, layer, "again").entry), "RT3: an authored entry rebinds byte for byte");
    {
        model::QuestOverrides lights;
        lights.keep_all_lights = true;
        persist::ByteWriter lights_bytes;
        persist::journal::write_quest_overrides(lights_bytes, lights);
        persist::ByteWriter plain_bytes;
        persist::journal::write_quest_overrides(plain_bytes, model::QuestOverrides{});
        persist::ByteReader      reader(lights_bytes.bytes());
        model::QuestOverrides    lights_back;
        const bool               read = persist::journal::read_quest_overrides(reader, lights_back);
        check(!lights.empty() && read && reader.exhausted() && lights_back == lights && lights_bytes.bytes().size() == plain_bytes.bytes().size(),
              "RT5: Keep all lights alone is a non-empty layer that round-trips in the layout-1 size");
    }

    {   // An editor that reads up to 4.m would drop this data at its next save, so the file must say 5.m.
        model::Document     merge_doc = doc;
        model::CommandStack merge_stack(merge_doc);
        merge_doc.quest_overrides.keep_full_size = true;
        merge_doc.quest_overrides.actors.push_back({ActorNameHash{~0ull}, Kind::KeepSeparate, 0, 0});
        persist::normalize_quest_overrides(merge_doc.quest_overrides);
        model::VisZoneModel zones;
        zones.automatic = false;
        merge_stack.editor().set_vis_zones(zones);
        model::ModelEditBody levels;
        levels.lod_bands = {{0.f, 8.f, 1.f}, {8.f, 40.f, 0.25f}};
        const ResourceId model_edit = merge_stack.editor().create_resource(model::ResourceKind::ModelEdit, ResourceNameHash{0x77});
        merge_stack.editor().set_resource_body(model_edit, levels);
        const Result<persist::Snapshot> back = persist::read_snapshot(save(merge_doc, settings));
        const model::Resource* model_back = nullptr;
        if (back.has_value())
            for (const model::Resource& r : back.value().doc.resources)
                if (r.name == ResourceNameHash{0x77}) model_back = &r;
        const auto* bands = model_back != nullptr ? std::get_if<model::ModelEditBody>(&model_back->body) : nullptr;
        check(bands != nullptr && bands->lod_bands.size() == 2 && bands->lod_bands[1].to == 40.f && bands->lod_bands[1].ratio == 0.25f &&
                  back.value().doc.quest_overrides == merge_doc.quest_overrides && back.value().doc.vis_zones == merge_doc.vis_zones,
              "M1: Keep separate, Keep full size, the automatic zone choice and own detail levels survive a save");
        model::Document older = doc;
        older.quest_overrides.keep_full_size = false;
        model::Document only_zones = older, only_levels = older, only_overrides = older;
        only_zones.vis_zones = merge_doc.vis_zones;
        only_levels.resources = merge_doc.resources;
        only_overrides.quest_overrides = merge_doc.quest_overrides;
        bool stamped = persist::written_schema(older, {}).major == persist::kCurrentSchema.major;
        for (const model::Document* d : {&only_zones, &only_levels, &only_overrides})
            stamped = stamped && persist::written_schema(*d, {}).major > persist::kOriginSchemaMajor;
        check(stamped, "M2: each of them stamps the file so that an older editor refuses it, and nothing else does");
    }

    persist::ByteWriter section;
    persist::journal::write_quest_overrides(section, doc.quest_overrides);
    std::vector<u8> corrupt = saved;
    if (corrupt.size() > section.bytes().size()) corrupt[corrupt.size() - section.bytes().size()] = 9;   // the layout version
    const Result<persist::Snapshot> refused = persist::read_snapshot(corrupt);
    check(refused.ok() && refused.value().doc.quest_overrides.empty() && has_warning(refused, "PRJ.QUEST.REFUSED") &&
              refused.value().doc.actors.size() == 4,
          "RT4: an invalid layer is refused alone with a warning; the project still loads");

    // Apply on a Quest export.
    const std::vector<u8> before_export = save(doc, settings);
    quest::ConversionReport quest_report;
    const quest::QuestExportPlan plan = unwrap(quest::plan_platform_export(doc, platform::Platform::Android, quest_report));
    model::Document     twin = doc;
    model::CommandStack twin_stack(twin);
    twin_stack.editor().remove_actor(ids[2]);
    twin_stack.editor().remove_actor(ids[1]);
    twin_stack.editor().set_kept_bakes({kRock});
    twin_stack.editor().set_vis_rules_delta({}, std::span(&kLamp, 1));
    twin_stack.editor().set_quest_overrides({});
    check(save(plan.doc, settings) == save(twin, settings),
          "A1: the Quest export copy differs only by the hidden actor, its child, their pins and rules");
    check(save(doc, settings) == before_export, "A2: the user's document is unmutated by the export");
    check(count_rule(quest_report, "QS.OVERRIDE.HIDE") == 1 && count_rule(quest_report, "QS.OVERRIDE.REPLACE_ASSET") == 1 &&
              count_rule(quest_report, "QS.OVERRIDE.LOD_BIAS") == 1 && count_rule(quest_report, "QS.OVERRIDE.TEXTURE_CAP") == 1 &&
              count_rule(quest_report, "QS.OVERRIDE.KEEP_FULL_SIZE") == 1 && count_rule(quest_report, "QS.OVERRIDE.TEXTURE") == 1 &&
              count_rule(quest_report, "QS.OVERRIDE.LOWSPEC_WORLD") == 1 && quest_report.entries().size() == 8,
          "A3: each applied override writes exactly one Override entry");
    check(count_rule(quest_report, "QS.OVERRIDE.MISSING_ACTOR") == 1, "A4: an override on a missing actor writes one Info entry");
    bool hide_names_child = false;
    for (const quest::ConversionEntry& e : quest_report.entries())
        if (e.rule == "QS.OVERRIDE.HIDE") hide_names_child = e.subject == "lamp" && e.reason.find("1 child") != std::string::npos;
    check(hide_names_child, "A5: the Hide entry names the actor and the child it takes along");
    const auto replaced = plan.replaced_assets.find(static_cast<u64>(kRock));
    const auto biased = plan.lod_bias.find(static_cast<u64>(kCrate));
    const auto rock_texture = plan.textures.find("rock_d");
    check(replaced != plan.replaced_assets.end() && replaced->second == kRockAsset && biased != plan.lod_bias.end() &&
              biased->second == -1 && plan.lod_bias.size() == 1 && plan.budget.texture_max_dim == 1024u &&
              plan.budget.mode == quest::BudgetMode::Report && rock_texture != plan.textures.end() &&
              rock_texture->second.footprint == quest::Footprint{6, 6} && rock_texture->second.max_size == 512 &&
              plan.world == model::QuestWorld::Lowspec,
          "A6: replace, LOD bias, cap, full size, texture row and world reach the export plan");

    // Nothing on a PC export.
    quest::ConversionReport pc_report;
    const platform::Platform pc_target = mutant == "apply-on-pc" ? platform::Platform::Android : platform::Platform::Win10;
    const quest::QuestExportPlan pc = unwrap(quest::plan_platform_export(doc, pc_target, pc_report));
    check(save(pc.doc, settings) == save(doc, settings) && pc_report.entries().empty() && pc.replaced_assets.empty() &&
              pc.lod_bias.empty() && !pc.budget.texture_max_dim && pc.textures.empty(),
          "PC1: a PC export applies nothing and reports nothing");

    // Keep all lights reaches the plan, which the emitter hands to the graphics step, with its Override entry.
    model::Document keep_lights_doc = doc;
    keep_lights_doc.quest_overrides = {};
    keep_lights_doc.quest_overrides.keep_all_lights = true;
    quest::ConversionReport            keep_lights_report;
    const quest::QuestExportPlan keep_lights = unwrap(quest::plan_platform_export(keep_lights_doc, platform::Platform::Android, keep_lights_report));
    check(keep_lights.keep_all_lights && keep_lights_report.entries().size() == 1 &&
              count_rule(keep_lights_report, "QS.OVERRIDE.KEEP_ALL_LIGHTS") == 1 && keep_lights_report.entries()[0].subject == "this level",
          "K2: Keep all lights reaches the Quest export plan with one Override entry");

    model::Document separate_doc = doc;
    separate_doc.quest_overrides = {};
    separate_doc.quest_overrides.actors = {{kRock, Kind::KeepSeparate, 0, 0}};
    quest::ConversionReport      separate_report;
    const quest::QuestExportPlan separate = unwrap(quest::plan_platform_export(separate_doc, platform::Platform::Android, separate_report));
    check(separate.keep_separate == std::vector<u64>{static_cast<u64>(kRock)} && count_rule(separate_report, "QS.OVERRIDE.KEEP_SEPARATE") == 1 &&
              separate_report.entries()[0].actor == static_cast<u64>(kRock),
          "K3: Keep separate reaches the export plan with one Override entry that names its object");

    // LOD bias onto the budget's meshes: a mesh several actors draw takes the strongest bias.
    quest::QuestExportPlan lod_plan;
    lod_plan.lod_bias = {{static_cast<u64>(kCrate), std::int8_t{-1}}, {static_cast<u64>(kRock), std::int8_t{-2}}};
    std::vector<quest::BudgetMesh> meshes{{kMeshA, "a", 100, std::nullopt}, {kMeshB, "b", 100, std::nullopt}};
    const quest::ActorModel models[] = {{kCrate, kMeshA}, {kRock, kMeshA}, {kBulb, kMeshB}};
    quest::apply_lod_bias(meshes, lod_plan, models);
    check(meshes[0].lod_bias == std::int8_t{-2} && !meshes[1].lod_bias, "L1: LodBias reaches the budget meshes of its actors only");

    // Taking a budget suggestion writes the overrides in one undo step.
    quest::BudgetPlan budget;
    budget.texture_bytes = 2;
    budget.suggested_texture_bytes = 1;
    budget.suggested_meshes = {{kMeshA, "a", 0.5f, 100, 50}, {kMeshB, "b", 0.5f, 100, 50}, {kMeshB, "b", 0.25f, 50, 25}};
    const quest::ActorModel drawn[] = {{kCrate, kMeshA}, {kLamp, kMeshB}, {kRock, kMeshB}};
    const model::QuestOverrides before_suggestion = doc.quest_overrides;
    stack.apply(persist::author_set_quest_overrides(doc, quest::with_budget_suggestion(doc.quest_overrides, budget, drawn),
                                                    "Take the Quest budget suggestion").command);
    const std::string rock_text = persist::quest_actor_text(doc.quest_overrides, kRock);
    check(before_suggestion.keep_full_size && !doc.quest_overrides.keep_full_size && persist::quest_actor_text(doc.quest_overrides, kCrate) == "lod-1" &&
              rock_text == "asset:0x0000000000000abc,lod-2" && persist::quest_actor_text(doc.quest_overrides, kLamp) == "hide",
          "S1: the suggestion lets textures fit and sets LOD bias; a hidden actor stays hidden (" + rock_text + ")");
    stack.undo();
    check(doc.quest_overrides == before_suggestion, "S2: one undo takes the whole suggestion back");

    // The assistant's text forms.
    const auto parsed = persist::parse_quest_actor_text("lod-2, asset:0xabc", kRock);
    check(parsed && parsed->size() == 2 && !persist::parse_quest_actor_text("hide,lod-1", kRock) &&
              !persist::parse_quest_actor_text("lod-3", kRock) && !persist::parse_quest_actor_text("lod-1,lod-2", kRock) &&
              persist::parse_quest_actor_text("auto", kRock)->empty(),
          "T1: actor text parses the valid forms and refuses Hide with others, unknown and repeated kinds");
    const auto rows = persist::parse_quest_textures_text("sky=raw@256; rock_d=6x6;big=@1024");
    model::QuestOverrides textured;
    if (rows) textured.textures = *rows;
    persist::normalize_quest_overrides(textured);
    check(rows && rows->size() == 3 && persist::quest_textures_text(textured) == "big=@1024;rock_d=6x6;sky=raw@256" &&
              !persist::parse_quest_textures_text("a=7x7") && !persist::parse_quest_textures_text("a=") &&
              !persist::parse_quest_textures_text("=6x6"),
          "T2: texture text round-trips and refuses unknown blocks and empty rows");

    // An empty layer is a no-op on a Quest export.
    stack.undo();
    check(doc.quest_overrides.empty(), "E0: undo back to the empty layer");
    quest::ConversionReport empty_report;
    const quest::QuestExportPlan empty_plan = unwrap(quest::plan_platform_export(doc, platform::Platform::Android, empty_report));
    check(save(empty_plan.doc, settings) == save(doc, settings) && empty_report.entries().empty() && empty_plan.textures.empty() &&
              !empty_plan.budget.texture_max_dim && empty_plan.budget.mode == quest::BudgetMode::Fit,
          "E1: an empty layer gives a byte-identical Quest export document, no entries, and textures that fit the headset");
    return finish();
}
