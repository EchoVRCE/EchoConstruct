#include <ui/preflight.hpp>
#include <ui/map_programs.hpp>
#include <ui/names.hpp>
#include <ui/fix_registry.hpp>
#include <ui/fixed_walls.hpp>
#include <ui/finding_producers.hpp>
#include <ui/stock_scripts.hpp>
#include <ui/gated_insert.hpp>
#include <ui/quest_report_view.hpp>

#include <algorithm>

#include <echo/persistence/minted_name.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/assembler/script_stage.hpp>
#include <echo/assembler/visibility_policy.hpp>
#include <echo/persistence/vis_zones.hpp>
#include <ui/vis_zone_gizmos.hpp>
#include <ui/vis_zone_panel.hpp>
#include <ui/zone_actions.hpp>
#include <cctype>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <unordered_map>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/graph_heals.hpp>
#include <atomic>
#include <chrono>
#include <future>
#include <ui/app_jobs.hpp>
#include <echo/scripting/build.hpp>
#include <echo/scripting/proof_ledger.hpp>
#include <echo/scripting/save_budget.hpp>
#include <unordered_set>

#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/scene_graph.hpp>
#include <echo/document-model/gameplay.hpp>
#include <cstring>
#include <echo/distribution/install_detect.hpp>
#include <echo/distribution/kfclvl_format.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/importers/palette_index.hpp>
#include <ui/stock_lift_service.hpp>
#include <ui/script_export.hpp>
#include <ui/vis_rooms.hpp>
#include <ui/audio_parts.hpp>
#include <ui/finding_text.hpp>
#include <echo/bakes/chart_plan.hpp>
#include <ui/game_rules.hpp>
#include <ui/gamemode_checks.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/gamemode_view.hpp>
#include <ui/map_mistakes.hpp>
#include <ui/map_copy.hpp>
#include <ui/map_templates.hpp>
#include <ui/session.hpp>
#include <ui/graph_check.hpp>
#include <ui/object_names.hpp>
#include <ui/stock_level_cache.hpp>

namespace echo::ui {
namespace {

struct RememberedCheck {
    VisCheckStamp               stamp;
    std::vector<VisShipFinding> rows;
};
std::mutex      g_check_mutex;
RememberedCheck g_check;

std::shared_ptr<const VisShipReport> shipped_pvs_of(const EditorController& c, bool wait);

int severity_rank(Severity s) {
    switch (s) {
        case Severity::Blocking: return 0;
        case Severity::Warning: return 1;
        case Severity::Info: return 2;
    }
    return 2;
}

void take(std::vector<PreflightFinding>& out, std::span<const Diagnostic> diagnostics) {
    for (const Diagnostic& d : diagnostics) {
        PreflightFinding& f = out.emplace_back(PreflightFinding{d.severity, d.code, d.message, {}, {}, PreflightFix::None, {}, {}});
        // The script stage's subject is the graph's name: a click on the finding opens that graph.
        if (d.code.starts_with("SCR.") && !d.subject.empty() && d.subject.find(':') == std::string::npos) f.graph = d.subject;
    }
}

std::string label_of(const model::Actor& actor, const PreflightSources& sources);

bool sends_an_event(const model::FieldValue& v) {
    u64 bits = 0;
    if (const auto* s = std::get_if<Symbol64>(&v.v)) bits = static_cast<u64>(*s);
    else if (const auto* u = std::get_if<u64>(&v.v)) bits = *u;
    return bits != 0 && bits != ~0ull;   // CEventCR's "no event" is 0 or all ones
}

// The first trigger volume whose Enter event is unset; its index among the actor's components.
std::optional<std::pair<const model::Actor*, int>> free_trigger(const model::Document& doc) {
    const CsNameHash             system = codecs::system_of_type("CEventCRWin10");
    const std::optional<FieldId> enter = codecs::record_field_id(system, "enterevent");
    if (!enter) return std::nullopt;
    for (const model::Actor& actor : doc.actors) {
        for (std::size_t i = 0; i < actor.components.size(); ++i) {
            const model::ComponentInstance& c = actor.components[i];
            if (c.system != system) continue;
            const auto field = std::ranges::find_if(c.fields, [&](const auto& f) { return f.first == *enter; });
            if (field == c.fields.end() || !sends_an_event(field->second)) return std::pair{&actor, static_cast<int>(i)};
        }
    }
    return std::nullopt;
}

// F9 G4: the gamemode checks' fixes (F9_FULL_DESIGN 4.5), read from the finding's code and subject.
void take_mode(std::vector<PreflightFinding>& out, std::span<const Diagnostic> diagnostics, const model::Document& doc,
               const PreflightSources& sources) {
    static constexpr std::string_view kRemovable[] = {"MODE.PART.UNKNOWN", "MODE.PART.FAMILY", "MODE.PART.DUPLICATE",
                                                      "MODE.NET.WRITES", "MODE.SOCIAL.LOGIC"};
    static constexpr std::string_view kBuildable[] = {"MODE.GRAPH.STALE", "MODE.GRAPH.MISSING", "MODE.GRAPH.LEGACY"};
    static constexpr std::string_view kNamed[] = {"MODE.NAME", "MODE.GAMETYPE"};
    static constexpr std::string_view kClamped[] = {"MODE.SETTING.RANGE", "RULES.RANGE"};
    const bool heals = gamemode::detail::g_mode_heal_mutant != gamemode::detail::ModeHealMutant::FindingsNoFix;
    for (const Diagnostic& d : diagnostics) {
        PreflightFinding& f = out.emplace_back(PreflightFinding{d.severity, d.code, d.message, {}, {}, PreflightFix::None, {}, {}});
        const std::optional<u32> part = gamemode::part_of_subject(d.subject);
        if (part && std::ranges::find(kRemovable, d.code) != std::end(kRemovable)) {
            f.fix = PreflightFix::RemovePart;
            f.part = *part;
        } else if (std::ranges::find(kBuildable, d.code) != std::end(kBuildable) ||
                   (d.code == "MODE.NET.UNGATED" && d.subject.starts_with("mode:"))) {
            f.fix = PreflightFix::BuildModeGraph;
        } else if (d.code == "MODE.GRAPH.ORPHAN") {
            f.fix = PreflightFix::UnbuildModeGraph;
        } else if (heals && std::ranges::find(kNamed, d.code) != std::end(kNamed)) {
            f.fix = PreflightFix::GiveModeName;
            f.fix_label = "Make the name legal";
        } else if (heals && std::ranges::find(kClamped, d.code) != std::end(kClamped)) {
            f.fix = PreflightFix::ClampRuleValue;
            f.fix_label = "Bring into range";
        } else if (d.code == "MODE.NET.UNGATED" && d.subject.starts_with("graph:")) {
            f.fix = PreflightFix::GateGraph;
            f.graph = d.subject.substr(6);
        } else if (const std::optional<std::string> event = gamemode::unsent_event_of(d)) {
            if (const auto trigger = free_trigger(doc)) {
                f.fix = PreflightFix::SendEvent;
                f.actors = {trigger->first->id};
                f.event_key = d.subject_id;
                if (gamemode::part_event_hash(*event) == d.subject_id) f.event = *event;   // else it has no name to keep
                f.fix_label = "Make " + label_of(*trigger->first, sources) + " send '" + *event + "'";
            }
        }
    }
}

// `event` is the literal a finding quoted, or empty when the finding holds only the event's hash (row 90).
Status send_event_fix(EditorController& c, ActorId trigger_id, const std::string& event, u64 event_key) {
    const std::optional<u64> hash = event.empty() ? (event_key != 0 ? std::optional<u64>(event_key) : std::nullopt) : gamemode::part_event_hash(event);
    const std::string shown = event.empty() ? foundation::id_name(event_key, foundation::IdKind::Event) : event;
    const auto refuse = [&](std::string why) {
        return Status(std::vector{Diagnostic{Severity::Blocking, "PRE.FIX.SEND_EVENT", std::move(why), shown, {}}});
    };
    const auto trigger = free_trigger(c.document());
    if (!hash || !trigger || trigger->first->id != trigger_id) return refuse("The trigger volume this fix named now sends another event or was deleted, so nothing sends '" + shown
                                                      + "' yet. Run the check again: it offers the next free trigger volume, or add one.");
    const std::string map = c.session().export_map_name();
    // Code generation spells a listened event only by a shipped name or one the project keeps.
    const bool kept_by_name = !event.empty() && !event.starts_with("0x") && !script::event_has_name(*hash, nullptr);
    if (kept_by_name && !c.session().add_project_event(event, *hash)) {
        return refuse("The project cannot keep \"" + event + "\": " + c.session().project_events().last_refusal());
    }
    const model::ComponentInstance& component = trigger->first->components[static_cast<std::size_t>(trigger->second)];
    const FieldId enter = *codecs::record_field_id(component.system, "enterevent");
    const auto held = std::ranges::find_if(component.fields, [&](const auto& f) { return f.first == enter; });
    model::FieldValue value = held != component.fields.end() ? held->second : model::FieldValue{};
    value.v = Symbol64{*hash};
    const FieldWrite write{trigger_id, trigger->second, enter, std::move(value)};
    return c.commit_component_fields(std::span(&write, 1), "Make '" + shown_object_name(*trigger->first) + "' send '" + shown + "'");
}

Status build_mode_fix(EditorController& c) {
    if (gamemode::detail::checks_mutant() == gamemode::detail::ChecksMutant::FixBuildNoop) return {};
    std::string why;
    const script::StarterLibrary* library = gamemode::mode_starter_library(&why);
    const script::NodeCatalog*    catalog = script_catalog(&why);
    script::GraphStore*           store = c.session().graphs().get();
    if (library == nullptr || catalog == nullptr || store == nullptr) {
        return Status(std::vector{Diagnostic{Severity::Blocking, "PRE.FIX.MODE_GRAPH", "The mode's rules can't be made here: " + why, {}, {}}});
    }
    Result<gamemode::BuildPlan> plan = gamemode::plan_mode_graph(c.mode(), c.document(), *library, *catalog, gamemode::event_roles_text());
    if (!plan.has_value()) return Status(std::vector<Diagnostic>(plan.diagnostics().begin(), plan.diagnostics().end()));
    return gamemode::build_mode_graph(c, *store, plan.value(), false);
}

Status gate_graph_fix(EditorController& c, const std::string& graph) {
    if (gamemode::detail::checks_mutant() == gamemode::detail::ChecksMutant::FixGateNoop) return {};
    std::string why;
    const script::NodeCatalog* catalog = script_catalog(&why);
    script::GraphStore*        store = c.session().graphs().get();
    if (catalog == nullptr || store == nullptr) {
        return Status(std::vector{Diagnostic{Severity::Blocking, "PRE.FIX.GATE", "The server check cannot be added here: " + why, {}, {}}});
    }
    return gamemode::gate_graph(c, *store, *catalog, graph);
}

Status remove_script_node_fix(EditorController& c, const std::string& graph, u32 node) {
    const auto refuse = [](std::string text) { return Status(std::vector{Diagnostic{Severity::Blocking, "PRE.FIX.SCRIPT_NODE", std::move(text), {}, {}}}); };
    const std::shared_ptr<script::GraphStore>& store = c.session().graphs();
    const std::shared_ptr<const script::AuthoredGraph> before = store ? store->get(graph) : nullptr;
    // The fix's whole aim is that the node is gone; when it already is, there is nothing to refuse.
    if (!perf::mutant("script-node-refuse") && (before == nullptr || before->node(node) == nullptr)) {
        return Status(std::vector{Diagnostic{Severity::Info, "PRE.FIX.SCRIPT_NODE",
                                             "Node " + std::to_string(node) + " of " + graph + " is already gone, so there is nothing to remove.",
                                             graph, {}}});
    }
    if (before == nullptr) return refuse("There is no graph '" + graph + "' to remove the node from.");
    if (before->node(node) == nullptr) return refuse("Graph '" + graph + "' has no node " + std::to_string(node) + " any more.");
    script::Edit edit = script::remove_nodes(*before, std::span(&node, 1));
    if (!edit.graph) return refuse(edit.refusal);
    const std::string label = "Remove node " + std::to_string(node) + " from " + graph;
    persist::AuthoredCommand authored{
        std::make_unique<script::GraphEditCommand>(store, graph, before, std::make_shared<const script::AuthoredGraph>(std::move(*edit.graph)), label),
        persist::JournaledCommand{std::string(kGraphEditKind), {}}};
    return c.submit_command(std::move(authored), label);
}

Status unbuild_mode_fix(EditorController& c) {
    if (gamemode::detail::checks_mutant() == gamemode::detail::ChecksMutant::FixUnbuildNoop) return {};
    script::GraphStore* store = c.session().graphs().get();
    if (store == nullptr) return Status(std::vector{Diagnostic{Severity::Blocking, "PRE.FIX.MODE_GRAPH", "Open a level first.", {}, {}}});
    return gamemode::unbuild_mode_graph(c, *store, false);
}

std::string label_of(const model::Actor& actor, const PreflightSources& sources) {
    if (sources.label) return sources.label(actor);
    return "'" + shown_object_name(actor) + "'";
}

}  // namespace

std::string_view preflight_fix_id(PreflightFix fix) noexcept {
    switch (fix) {
        case PreflightFix::None: return {};
        case PreflightFix::AddSpawns: return "add_spawns";
        case PreflightFix::RestoreKit: return "restore_kit";
        case PreflightFix::AddComponents: return "add_components";
        case PreflightFix::PropCollision: return "prop_collision";
        case PreflightFix::ReloadTexture: return "reload_texture";
        case PreflightFix::DeleteUnusedMaterials: return "delete_unused_materials";
        case PreflightFix::AudioDistance: return "audio_distance";
        case PreflightFix::BuildModeGraph: return "build_mode_graph";
        case PreflightFix::UnbuildModeGraph: return "unbuild_mode_graph";
        case PreflightFix::RemovePart: return "remove_part";
        case PreflightFix::GateGraph: return "add_server_gate";
        case PreflightFix::MoveToTop: return "move_to_top";
        case PreflightFix::GiveFreeSpawnIds: return "give_free_spawn_ids";
        case PreflightFix::SendEvent: return "send_event";
        case PreflightFix::VisMakeAlways: return "vis_make_always";
        case PreflightFix::VisTieNewZone: return "vis_tie_new_zone";
        case PreflightFix::VisSwitchToRules: return "vis_switch_to_rules";
        case PreflightFix::VisSeeZone: return "vis_see_zone";
        case PreflightFix::VisResetSees: return "vis_reset_sees";
        case PreflightFix::VisAddZone: return "vis_add_zone";
        case PreflightFix::RemoveScriptNode: return "remove_script_node";
        case PreflightFix::MakeMovable: return "make_movable";
        case PreflightFix::RestoreTemplate: return "restore_template";
        case PreflightFix::UseLitShader: return "use_lit_shader";
        case PreflightFix::UseTextureAlpha: return "use_texture_alpha";
        case PreflightFix::UseFileValues: return "use_file_values";
        case PreflightFix::MakeMatte: return "make_matte";
        case PreflightFix::DriveMover: return "drive_mover";
        case PreflightFix::InstallCompiler: return "install_compiler";
        case PreflightFix::AddDiscSpawn: return "add_disc_spawn";
        case PreflightFix::AddGoals: return "add_goals";
        case PreflightFix::AddCartPath: return "add_cart_path";
        case PreflightFix::CloseTrack: return "close_track";
        case PreflightFix::ReparentObjective: return "reparent_objective";
        case PreflightFix::GiveModeName: return "give_mode_name";
        case PreflightFix::ClampRuleValue: return "clamp_rule_value";
        case PreflightFix::GateNetworkNode: return "gate_network_node";
        case PreflightFix::MakeTintable: return "make_tintable";
        case PreflightFix::LocateSource: return "locate_source";
        case PreflightFix::OpenGraphNode: return "open_graph_node";
        case PreflightFix::SelectAndFrame: return "select_and_frame";
        case PreflightFix::OpenPreferences: return "open_preferences";
        case PreflightFix::UseStockGametype: return "use_stock_gametype";
        case PreflightFix::FillTeamSpawns: return "fill_team_spawns";
        case PreflightFix::SetParentLevel: return "set_parent_level";
        case PreflightFix::FitReflectionProbes: return "fit_reflection_probes";
        case PreflightFix::AddCanvasReceiver: return "add_canvas_receiver";
        case PreflightFix::UseWholeModel: return "use_whole_model";
        case PreflightFix::QuestHide: return "quest_hide";
        case PreflightFix::QuestReplaceModel: return "quest_replace_model";
        case PreflightFix::QuestKeepRaw: return "quest_keep_raw";
        case PreflightFix::QuestTakeSuggestion: return "quest_take_suggestion";
        case PreflightFix::QuestTextureCap: return "quest_texture_cap";
        case PreflightFix::QuestRemoveOverride: return "quest_remove_override";
        case PreflightFix::OpenScriptCompilerSettings: return "open_script_compiler_settings";
        case PreflightFix::QuestKeepAllLights: return "quest_keep_all_lights";
        case PreflightFix::LightUseBoth: return "light_use_both";
        case PreflightFix::EvenScale: return "even_scale";
        case PreflightFix::RestoreScale: return "restore_scale";
        case PreflightFix::ActorFreshNodeid: return "actor_fresh_nodeid";
        case PreflightFix::LightFreshId: return "light_fresh_id";
        case PreflightFix::MakePrimarySpawn: return "make_primary_spawn";
        case PreflightFix::ScriptCreateVariable: return "script_create_variable";
        case PreflightFix::ScriptInsertWait: return "script_insert_wait";
        case PreflightFix::ScriptPickActor: return "script_pick_actor";
        case PreflightFix::ScriptAttachGraph: return "script_attach_graph";
        case PreflightFix::InstallAndroidToolchain: return "install_android_toolchain";
        case PreflightFix::ReaimPlatformRows: return "reaim_platform_rows";
        case PreflightFix::ReaimPlatformRowsGuess: return "reaim_platform_rows_guess";
        case PreflightFix::HelperRemoveWire: return "helper_remove_wire";
        case PreflightFix::NeedFix: return "need_fix";
        case PreflightFix::NeedPick: return "need_pick";
        case PreflightFix::OwnValueDeclare: return "own_value_declare";
        case PreflightFix::OwnCopyConvertedMaterial: return "own_copy_converted_material";
        case PreflightFix::RebuildOriginRecords: return "rebuild_origin_records";
        case PreflightFix::SendEndEvent: return "send_end_event";
        case PreflightFix::RepairRulesGap: return "repair_rules_gap";
        case PreflightFix::ZoneOnObject: return "zone_on_object";
        case PreflightFix::AllZonesOnObjects: return "all_zones_on_objects";
        case PreflightFix::FinishForMovers: return "finish_for_movers";
        case PreflightFix::LimitRound: return "limit_round";
        case PreflightFix::RemoveOldScripts: return "remove_old_scripts";
    }
    return {};
}

bool fix_is_safe(PreflightFix fix) noexcept {
    switch (fix) {
        case PreflightFix::AddSpawns:
        case PreflightFix::RestoreKit:
        case PreflightFix::AddComponents:
        case PreflightFix::PropCollision:
        case PreflightFix::ReloadTexture:
        case PreflightFix::AudioDistance:
        case PreflightFix::GateGraph:
        case PreflightFix::MoveToTop:
        case PreflightFix::GiveFreeSpawnIds:
        case PreflightFix::SendEvent:   // fills an empty Enter event only
        case PreflightFix::VisMakeAlways:   // drawing more never hides anything
        case PreflightFix::VisSeeZone:
        case PreflightFix::VisResetSees:   // offered on Hide overrides only
        case PreflightFix::MakePrimarySpawn:   // ticks Primary on a spawn point the user placed; deletes nothing
        case PreflightFix::LimitRound:         // only where the limit is off
        // build_mode_fix passes discard_edits=false, so Build refuses a hand-edited graph (MODE.GRAPH.EDITED).
        case PreflightFix::BuildModeGraph: return true;
        case PreflightFix::RemovePart:
        case PreflightFix::DeleteUnusedMaterials:
        case PreflightFix::UnbuildModeGraph:
        case PreflightFix::VisTieNewZone:      // a tie hides the object outside the new zone's reach
        case PreflightFix::VisSwitchToRules:   // Rules can hide what the stock culling showed
        case PreflightFix::VisAddZone:         // adds a zone the user did not draw
        case PreflightFix::RemoveOldScripts:   // the map plays without what they did
        case PreflightFix::RemoveScriptNode:   // deletes a node the user placed
        case PreflightFix::HelperRemoveWire:   // deletes a wire the user drew
        case PreflightFix::MakeMovable:        // drops the baked lighting and static collision
        case PreflightFix::RestoreTemplate:    // may bring back a stock object the user deleted
        case PreflightFix::UseLitShader:       // changes the shader of materials the user imported
        case PreflightFix::UseTextureAlpha:    // changes the material's pass from the file's
        case PreflightFix::UseFileValues:      // drops values the user edited
        case PreflightFix::MakeMatte:          // replaces the Metal and Roughness the user chose
        case PreflightFix::DriveMover:         // only opens the pickers: the user chooses the events
        case PreflightFix::InstallCompiler:    // a 3-4 GB install the user approves; never part of Fix all safe
        case PreflightFix::QuestHide:          // the Quest fixes change what the Quest export ships
        case PreflightFix::QuestReplaceModel:
        case PreflightFix::QuestKeepRaw:
        case PreflightFix::QuestTakeSuggestion:
        case PreflightFix::QuestTextureCap:
        case PreflightFix::QuestRemoveOverride:
        case PreflightFix::OpenScriptCompilerSettings:
        case PreflightFix::QuestKeepAllLights:
        case PreflightFix::None: return false;
        case PreflightFix::AddDiscSpawn:
        case PreflightFix::AddGoals:
        case PreflightFix::AddCartPath:
        case PreflightFix::CloseTrack:
        case PreflightFix::ReparentObjective:
        case PreflightFix::GiveModeName:
        case PreflightFix::ClampRuleValue:
        case PreflightFix::GateNetworkNode:
        case PreflightFix::MakeTintable:
        case PreflightFix::LocateSource:
        case PreflightFix::OpenGraphNode:
        case PreflightFix::SelectAndFrame:
        case PreflightFix::OpenPreferences:
        case PreflightFix::UseStockGametype:
        case PreflightFix::FillTeamSpawns:
        case PreflightFix::SetParentLevel:
        case PreflightFix::FitReflectionProbes:
        case PreflightFix::AddCanvasReceiver:
        case PreflightFix::UseWholeModel:
        case PreflightFix::LightUseBoth:
        case PreflightFix::EvenScale:
        case PreflightFix::RestoreScale:
        case PreflightFix::ActorFreshNodeid:
        case PreflightFix::LightFreshId:
        case PreflightFix::ReaimPlatformRows:
        case PreflightFix::ReaimPlatformRowsGuess: return registered_fix_is_safe(fix);
    }
    // A fix this switch does not list is a registered one: its registration says whether it is safe.
    return registered_fix_is_safe(fix);
}

bool blocks(const PreflightFinding& finding) noexcept { return finding.severity == Severity::Blocking; }

bool PreflightGate::holds(std::span<const PreflightFinding> findings) {
    if (pass_once_) {
        pass_once_ = detail::g_unchecked_mutant == detail::UncheckedMutant::GateRemembersPass;
        return false;
    }
    if (std::ranges::any_of(findings, blocks)) return false;
    const bool ignores_acknowledge = detail::g_unchecked_mutant == detail::UncheckedMutant::GateIgnoresAcknowledge;
    return std::ranges::any_of(findings, [&](const PreflightFinding& f) {
        return (f.acknowledge && !ignores_acknowledge) || (f.severity == Severity::Warning && f.fix != PreflightFix::None);
    });
}

std::vector<const PreflightFinding*> gate_rows(std::span<const PreflightFinding> findings, std::size_t others) {
    std::vector<const PreflightFinding*> out;
    for (const PreflightFinding& f : findings) {
        if (f.acknowledge) out.push_back(&f);
    }
    for (const PreflightFinding& f : findings) {
        if (f.acknowledge || f.severity == Severity::Info) continue;
        if (others == 0) break;
        out.push_back(&f);
        --others;
    }
    return out;
}

std::vector<PreflightFinding> unchecked_findings(std::span<const UncheckedPart> parts) {
    std::vector<PreflightFinding> out;
    for (std::size_t first = 0; first < parts.size();) {
        std::size_t end = first;
        while (end < parts.size() && parts[end].graph == parts[first].graph) ++end;
        PreflightFinding& f = out.emplace_back();
        f.severity    = Severity::Warning;
        f.code        = "SCR.UNCHECKED_PARTS";
        f.acknowledge = true;
        f.graph       = parts[first].graph;
        f.node        = parts[first].node;
        // The lead only adds plain words in front: every fact after it is the gate's required warning, unchanged.
        f.message     = "Check this before Play or Export: Script '" + graph_display_name(parts[first].graph) + "' has " + std::to_string(end - first) + " unchecked part" +
                    (end - first == 1 ? "" : "s") + " (no proof they run as the game's own scripts do):";
        for (std::size_t i = first; i < end; ++i) {
            f.message += "\n  node " + std::to_string(parts[i].node) + " " + parts[i].type + " (" + parts[i].why + ")";
            for (const std::string& key : parts[i].keys) {
                if (!key.starts_with("save_bound=") || detail::g_unchecked_mutant == detail::UncheckedMutant::DropSaveBound) continue;
                f.message += "\n    its saved state can reach " + key.substr(11) + " bytes, over the game's " +
                             std::to_string(script::kSaveBufferBytes) +
                             "-byte save buffer: the game refuses a save that big at a checkpoint or a rejoin";
            }
        }
        f.hint = "It still exports and plays, at your risk: test it in game, or rebuild those nodes from proven ones.";
        first  = end;
    }
    return out;
}

std::vector<UncheckedPart> preview_unchecked(const model::Document& doc, const script::GraphStore* graphs, const script::EventRegistry* events,
                                             std::string_view map_name) {
    const script::NodeCatalog* catalog = script_catalog();
    if (graphs == nullptr || catalog == nullptr) return {};
    ScriptStageInput in{&doc, graphs, catalog, std::string(map_name)};
    in.events = events;
    in.proof = editor_script_proof();
    return unchecked_parts(in);
}

namespace {
ScriptProof g_editor_proof;
}  // namespace

ScriptProof editor_script_proof() { return g_editor_proof; }
void        set_editor_script_proof(ScriptProof proof) { g_editor_proof = std::move(proof); }

ScriptProof ledger_script_proof(const script::ProofLedger& ledger) {
    return [&ledger](const script::AuthoredGraph&, const script::GeneratedModule& module) {
        std::vector<ScriptProofGap> gaps;
        for (script::ProofGap& gap : script::proof_report(module, ledger).gaps) gaps.push_back({gap.node, std::move(gap.key), std::move(gap.why)});
        return gaps;
    };
}

std::vector<Diagnostic> preflight_script_checks(const model::Document& doc, const script::GraphStore* graphs, std::string_view map_name) {
    std::vector<Diagnostic> out;
    if (graphs == nullptr) return out;
    for (const Status& status : {verify_script_hosts(doc, graphs, map_name), verify_script_rows(doc, graphs, map_name)}) {
        out.insert(out.end(), status.diagnostics().begin(), status.diagnostics().end());
    }
    const std::span<const Diagnostic> catalog_warnings = script_catalog_warnings();
    out.insert(out.end(), catalog_warnings.begin(), catalog_warnings.end());
    return out;
}

namespace {

// W3-F4: a static prop draws a model, and one drawing an imported model is expected to collide.
void prop_findings(const model::Document& doc, const PreflightSources& sources, std::vector<PreflightFinding>& out) {
    const std::optional<FieldId> asset_field = codecs::record_field_id(codecs::static_instance_system(), "asset");
    if (!asset_field) return;
    std::unordered_set<u64> imported;
    for (const model::Resource& r : doc.resources) {
        if (r.kind == model::ResourceKind::Mesh) imported.insert(static_cast<u64>(r.name));
    }
    for (const model::Actor& actor : doc.actors) {
        for (const model::ComponentInstance& comp : actor.components) {
            if (comp.system != codecs::static_instance_system()) continue;
            u64 drawn = 0;
            for (const auto& [field, value] : comp.fields) {
                if (field != *asset_field) continue;
                if (const Symbol64* model = std::get_if<Symbol64>(&value.v)) drawn = static_cast<u64>(*model);
            }
            if (drawn == 0) {
                out.push_back({Severity::Warning, "PRE.PROP.NO_MODEL",
                               label_of(actor, sources) + " is a static prop that draws no model, so the game shows nothing there.",
                               "Pick its model in Details, or delete the object.", {actor.id}, PreflightFix::None, {}, {}});
                continue;
            }
            const std::optional<codecs::ImportedCollision> collision = codecs::imported_collision_of(comp);
            if (!imported.contains(drawn) || !collision || collision->preset != codecs::CollisionPreset::None) continue;
            out.push_back({Severity::Info, "PRE.PROP.NO_COLLISION",
                           label_of(actor, sources) + " draws an imported model with no collision, so players and discs pass through it.",
                           "Give it Block everything collision, or leave it if it is decoration.", {actor.id},
                           PreflightFix::PropCollision, {}, {}});
        }
    }
}

}  // namespace

// W4-F15a: ambient sounds that play nothing in game (audio_parts.hpp).
static void audio_findings(const model::Document& doc, const PreflightSources& sources, std::vector<PreflightFinding>& out) {
    for (const AudioIssue& issue : audio_issues(doc, *sound_events())) {
        const auto actor = std::ranges::find_if(doc.actors, [&](const model::Actor& a) { return a.id == issue.actor; });
        if (actor == doc.actors.end()) continue;
        PreflightFinding& f = out.emplace_back();
        f.severity = Severity::Warning;
        f.code = audio_problem_code(issue.problem);
        f.actors = {issue.actor};
        const std::string who = label_of(*actor, sources);
        switch (issue.problem) {
            case AudioProblem::NoSound:
                f.message = who + " is an ambient sound with no sound chosen, so it is silent in game.";
                f.hint = "Choose a sound in its Ambient sound card.";
                break;
            case AudioProblem::UnknownSound:
                f.message = who + " plays a sound that is neither a game sound nor a sound of this project, so it is silent in game.";
                f.hint = "Choose a sound from the list in its Ambient sound card.";
                break;
            case AudioProblem::NeverAudible:
                f.message = who + " is an ambient sound with no audible distance, so no one hears it.";
                if (issue.fixed_distance > 0.f) {
                    f.hint = "Fix sets the audible distance stock levels use for this sound.";
                    f.fix = PreflightFix::AudioDistance;
                } else {
                    f.hint = "Set its Audible distance above 0 m.";
                }
                break;
        }
    }
}

// What the editor itself checks, before the registered producers.
static std::vector<PreflightFinding> own_findings(const model::Document& doc, PreflightIntent intent, const PreflightSources& sources, bool own_scripts) {
    std::vector<PreflightFinding> out;
    for (const model::ValidationIssue& issue : sources.level) {
        PreflightFinding& f = out.emplace_back();
        f.severity = issue.severity;
        f.code = issue.code;
        f.message = issue.message;
        f.hint = issue.fix;
        f.actors = issue.actors;
        f.details = issue.details;
        if (own_scripts && issue.severity == Severity::Warning && (issue.code.starts_with("VAL.MODE.") || issue.code == "VAL.DISC.MISSING")) {
            f.hint = "That's fine if your own script does this. If not: " + f.hint;
        }
        if (issue.adds_spawns) {
            f.fix = PreflightFix::AddSpawns;
        } else if (!issue.restores_kit.empty()) {
            f.fix = PreflightFix::RestoreKit;
            f.kit = issue.restores_kit;
            if (issue.code == "VAL.COMBAT.NO_OBJECTIVE" || issue.code == "VAL.COMBAT.OBJECTIVE_TO_PLACE") f.fix_label = "Add a capture point";
            else if (issue.code == "VAL.MODE.ARENA.TUBES" && issue.severity == Severity::Info) f.fix_label = "Add the tubes";
        } else if (issue.quick_fix == model::IssueFix::MoveToTop) {
            f.fix = PreflightFix::MoveToTop;
        } else if (issue.quick_fix == model::IssueFix::GiveFreeSpawnIds) {
            f.fix = PreflightFix::GiveFreeSpawnIds;
        } else if (issue.quick_fix == model::IssueFix::MakeMovable && !detail::g_mutant_movable_no_fix) {
            f.fix       = PreflightFix::MakeMovable;
            f.fix_label = "Make movable";
        } else if (issue.quick_fix == model::IssueFix::MakePrimarySpawn) {
            f.fix = PreflightFix::MakePrimarySpawn;
            f.fix_label = "Make one the primary spawn";
        } else if (!issue.adds_components.empty()) {
            f.fix = PreflightFix::AddComponents;
            f.components = issue.adds_components;
        }
    }
    const bool no_objective = std::ranges::any_of(sources.level, [](const model::ValidationIssue& issue) {
        return issue.code == "VAL.COMBAT.NO_OBJECTIVE" || issue.code == "VAL.COMBAT.OBJECTIVE_TO_PLACE";
    });
    if (no_objective && sources.context != nullptr && sources.context->graphs != nullptr
        && nothing_ends_combat_round(doc, *sources.context->graphs, sources.map_name)) {
        PreflightFinding& f = out.emplace_back();
        f.severity = Severity::Warning;
        f.code = "PRE.COMBAT.NO_END";
        f.message = "Nothing ends this match: when the clock reaches 0:00 it stays in play.";
        f.hint = "Click Let the clock end it: the team with more kills then wins. You don't need it if a script of your own ends the match.";
        f.fix = PreflightFix::RestoreKit;
        f.fix_label = "Let the clock end it";
        f.kit = "combat_match";
    }
    take(out, sources.scripts);
    out.insert(out.end(), sources.script_proof.begin(), sources.script_proof.end());
    take_mode(out, sources.mode, doc, sources);
    for (const Issue& issue : sources.bake) {
        PreflightFinding& f = out.emplace_back();
        f.severity = issue.severity;
        f.code = issue.code;
        f.message = issue.message;
        f.details = issue.details;
        if (issue.actor) f.actors.push_back(*issue.actor);
        const model::Actor* actor = issue.actor ? model::find_actor(doc, *issue.actor) : nullptr;
        if (issue.code == bakes::kUnbakedInGameCode && actor != nullptr && bakes::unbaked_for_shader(issue.message)
            && imported_static_model(doc, *actor)) {
            f.hint = "Give its materials a look that uses finished lighting, then finish the lighting again.";
            f.fix = PreflightFix::UseLitShader;
            f.fix_label = "Use a lit shader";
        }
    }
    if (!kfclvl::is_valid_map_name(sources.map_name)) {
        const std::string suggested = kfclvl::to_map_name(sources.map_name);
        const char* what = intent == PreflightIntent::Play ? "Play" : "Export";
        out.push_back({Severity::Blocking, "PLAY.MAP_NAME",
                       "'" + std::string(sources.map_name) + "' cannot be a map name, so " + what + " would stop.",
                       suggested.empty() ? std::string("Type a map name: lowercase letters, digits and _, starting with a letter.")
                                         : "Type '" + suggested + "' as the map's name in Map settings > General.", {}, PreflightFix::None, {}, {}});
    }
    for (const model::Actor& actor : doc.actors) {
        if (!actor.scene_node || actor.scene_node->owned_shapes <= actor.scene_node->shapes.size()) continue;
        const std::size_t lost = actor.scene_node->owned_shapes - actor.scene_node->shapes.size();
        out.push_back({Severity::Blocking, "SCN.CHECK.SHAPE_OWNER",
                       label_of(actor, sources) + " has lost " + std::to_string(lost) + " of the volume shapes it brought, so Export would stop.",
                       "Undo the edit that removed the shape, or delete the object.", {actor.id}, PreflightFix::None, {}, {}});
    }
    // The export's own placement of each moved or scaled owner's shapes, so Export never stops on what shows green.
    for (const model::Actor& actor : doc.actors) {
        if (!actor.scene_node || actor.scene_node->shapes.empty()) continue;
        const Trs& captured = actor.scene_node->ref_pose;
        if (std::memcmp(&actor.transform.pos, &captured.pos, sizeof(Vec3)) == 0 && std::memcmp(&actor.transform.rot, &captured.rot, sizeof(Quat)) == 0
            && std::memcmp(&actor.transform.scale, &captured.scale, sizeof(Vec3)) == 0) {
            continue;
        }
        const Result<std::vector<codecs::ShapeRef>> placed = codecs::place_owned_shapes(actor);
        for (const Diagnostic& d : placed.diagnostics()) {
            if (d.severity == Severity::Blocking) {
                out.push_back({Severity::Blocking, d.code, label_of(actor, sources) + "'s volume shapes cannot follow it, so Export would stop: " + d.message + ".",
                               "Move it back to where it was imported, or re-import it.", {actor.id}, PreflightFix::None, {}, {}});
            } else if (d.severity == Severity::Warning) {
                out.push_back({Severity::Warning, d.code, label_of(actor, sources) + " has a zone or point that can't fully follow how it was stretched.",
                               "Give it the same scale on x, y and z, or restore its scale.", {actor.id}, PreflightFix::RestoreScale, {}, {}});
                break;
            }
        }
    }
    // A goal's spheres and scoring box carry one size, which grows by the largest axis of an uneven scale (PlacementPoses).
    for (const model::gameplay::Goal& goal : model::gameplay::read_gameplay(doc).goals) {
        const model::Actor* actor = model::find_actor(doc, goal.actor);
        if (actor == nullptr) continue;
        const Vec3& s = actor->transform.scale;
        if (s.x == s.y && s.x == s.z) continue;
        out.push_back({Severity::Warning, "PRE.GOAL.UNEVEN_SCALE",
                       label_of(*actor, sources) + " is a goal scaled unevenly; its score spheres and scoring box grow by its largest axis.",
                       "Give it the same scale on x, y and z, or size the volumes with the Goal's fields.", {actor->id}, PreflightFix::None, {}, {}});
    }
    prop_findings(doc, sources, out);
    out.insert(out.end(), sources.materials.begin(), sources.materials.end());
    audio_findings(doc, sources, out);
    if (sources.missing_components) {
        for (const model::Actor& actor : doc.actors) {
            std::optional<MissingComponents> missing = sources.missing_components(actor);
            if (!missing || missing->systems.empty()) continue;
            std::string names;
            for (const std::string& name : missing->names) names += (names.empty() ? "" : ", ") + name;
            out.push_back({missing->networked ? Severity::Warning : Severity::Info, "PRE.OBJECT.MISSING_COMPONENT",
                           label_of(actor, sources) + " is a " + missing->kind + " without " + names
                               + ", which stock objects of its kind carry.",
                           "Add the missing components.", {actor.id}, PreflightFix::AddComponents, {}, std::move(missing->systems)});
        }
    }
    if (!sources.screen_scripts.empty()) {
        for (const model::Actor& actor : doc.actors) {
            if (!is_screen_actor(actor)) continue;
            for (const ScreenScript& script : sources.screen_scripts) {
                if (script.editable || script.pending || !(script.actor == actor.id)) continue;
                out.push_back({Severity::Info, "PRE.SCREEN.SCRIPT_NOT_EDITABLE",
                               label_of(actor, sources) + " is a screen that runs " + screen_script_label(doc, actor.id, script.asset)
                                   + ", whose logic is not editable yet: " + script.why + ".",
                               "The screen still runs the stock script in game. Edit its text and pictures on the Screen page; "
                               "its logic becomes editable once the script's lift is verified.",
                               {actor.id}, PreflightFix::None, {}, {}});
            }
        }
    }
    if (sources.visibility != nullptr) {
        add_visibility_findings(doc, *sources.visibility, out);
    } else {
        add_visibility_findings(doc, plan_shipped_pvs(doc), out);
    }
    return out;
}

// FW fold order (design 2.0 item 2): producers see only the built-ins, so registration order cannot change results.
static void add_produced(std::vector<PreflightFinding>& out, std::vector<PreflightFinding> produced) {
    out.insert(out.end(), std::make_move_iterator(produced.begin()), std::make_move_iterator(produced.end()));
    std::stable_sort(out.begin(), out.end(), [](const PreflightFinding& a, const PreflightFinding& b) {
        return severity_rank(a.severity) < severity_rank(b.severity);
    });
    if (detail::any_finding_producer()) attach_registered_fixes(out);
}

std::vector<PreflightFinding> validate(const model::Document& doc, PreflightIntent intent, const PreflightSources& sources) {
    const bool own_scripts = sources.context != nullptr && has_attached_scripts(doc, sources.context->graphs, sources.map_name);
    std::vector<PreflightFinding> out = own_findings(doc, intent, sources, own_scripts);
    std::vector<PreflightFinding> produced;
    if (detail::any_finding_producer()) {
        const ProducerContext empty;
        detail::run_finding_producers(doc, intent, sources, sources.context ? *sources.context : empty, out, produced);
    }
    add_produced(out, std::move(produced));
    return out;
}

// ": Goal, Trigger zone and 3 more", or nothing while the game's level isn't read (map_mistakes_wiring.cpp reads it on a worker).
static std::string missing_piece_names(const std::vector<u64>& missing, const model::Document* stock, const NameTable& names) {
    if (stock == nullptr) return {};
    constexpr std::size_t    kNamed = 4;
    std::vector<std::string> named;
    for (const model::Actor& actor : stock->actors) {
        if (named.size() == kNamed) break;
        if (!std::ranges::binary_search(missing, static_cast<u64>(actor.nodeid))) continue;
        const std::string name = engine_name(actor, names);
        if (name.empty()) continue;
        if (std::string plain = plain_object_name(name); std::ranges::find(named, plain) == named.end()) named.push_back(std::move(plain));
    }
    if (named.empty()) return {};
    std::string text = ": " + named.front();
    const std::size_t more = missing.size() - named.size();
    for (std::size_t i = 1; i < named.size(); ++i) text += (more == 0 && i + 1 == named.size() ? " and " : ", ") + named[i];
    if (more > 0) text += " and " + std::to_string(more) + " more";
    return text;
}

// One Restore puts back both kinds (EditorController::restore_template_pieces).
static void template_findings(const EditorController::TemplateGap& gap, const std::string& missing_names, std::vector<PreflightFinding>& out) {
    if (!gap.missing.empty()) {
        PreflightFinding& f = out.emplace_back();
        f.severity  = Severity::Warning;
        f.code      = "TEMPLATE.PIECES_MISSING";
        f.message   = std::to_string(gap.missing.size()) + (gap.missing.size() == 1 ? " object" : " objects") + " that every new map from \""
                      + gap.template_title + "\" has " + (gap.missing.size() == 1 ? "is" : "are") + " not in this map" + missing_names
                      + ". What they do, such as a goal's explosion, does not happen.";
        f.hint      = "Restore puts them back with their components, beside the goals as they now stand. Your own objects are not changed.";
        f.fix       = PreflightFix::RestoreTemplate;
        f.fix_label = "Restore";
    }
    if (!gap.silent_sounds.empty()) {
        PreflightFinding& f = out.emplace_back();
        f.severity  = Severity::Warning;
        f.code      = "TEMPLATE.SOUND_EMPTY_POSITION";
        f.message   = "Sound with an empty position: " + std::to_string(gap.silent_sounds.size())
                      + " object(s) have a Sound whose orientation or scale is zero, so what it plays (such as the countdown voice) is not heard.";
        f.hint      = "Restore gives each Sound its stock position.";
        f.actors    = gap.silent_sounds;
        f.fix       = PreflightFix::RestoreTemplate;
        f.fix_label = "Restore";
    }
}

std::vector<PreflightFinding> script_target_miss_findings(const std::filesystem::path& corpus, const model::Document& source,
                                                          const model::Document& made, ScriptTargetCache& cache) {
    std::vector<PreflightFinding> out;
    const Result<std::vector<ScriptTargetMiss>> misses = script_target_misses(corpus, source, made, cache);
    if (!misses.has_value()) {
        PreflightFinding& f = out.emplace_back();
        f.severity = Severity::Warning;
        f.code     = "VAL.SCRIPT.TARGET_MISSING";
        f.message  = "Script targets not checked: the stock scripts' names did not read ("
                     + (misses.diagnostics().empty() ? std::string("no reason given") : misses.diagnostics().front().message) + ").";
        f.hint     = "Check that the game files are set in Settings, then run the check again.";
        return out;
    }
    if (misses.value().empty()) return out;
    std::unordered_map<u64, ActorId> made_id;
    made_id.reserve(made.actors.size());
    for (const model::Actor& a : made.actors) made_id.emplace(static_cast<u64>(a.nodeid), a.id);
    PreflightFinding& f = out.emplace_back();
    f.severity = Severity::Warning;
    f.code     = "VAL.SCRIPT.TARGET_MISSING";
    f.message  = "The game's scripts in this map use " + std::to_string(misses.value().size())
                 + (misses.value().size() == 1 ? " thing that isn't" : " things that aren't") + " in it any more, so those parts of them do nothing.";
    f.hint     = "Put the named object or component back (Undo, or Restore for a template piece), or switch the script off on its object.";
    const DisplayRefs refs = display_refs();
    const NameTable   no_names;
    const NameTable&  names = refs.names ? *refs.names : no_names;
    // The missing object and component are named by the source map that still holds them, the host by the made one.
    const auto in_made   = [&](auto v) { return display_symbol(names, &made, static_cast<u64>(v)); };
    const auto in_source = [&](auto v) { return display_symbol(names, &source, static_cast<u64>(v)); };
    std::unordered_set<u64> hosts;
    for (const ScriptTargetMiss& m : misses.value()) {
        std::string line = "script " + in_made(m.asset) + " on " + in_made(m.host) + " names ";
        if (m.component != Symbol64{}) line += "component " + in_source(m.component) + " of ";
        f.details.push_back(line + "object " + in_source(m.actor));
        if (const auto host = made_id.find(m.host); host != made_id.end() && hosts.insert(m.host).second) f.actors.push_back(host->second);
    }
    return out;
}

// A map made from a template, checked against the template's source. The cache is per source document, which
// donor_level keeps for the process, so a refresh after the first reads no DLL again.
static void template_script_target_findings(const EditorController& c, const std::string& source, std::vector<PreflightFinding>& out) {
    if (source.empty() || c.session().corpus().empty()) return;
    const model::Document* source_doc = c.donor_level(source);
    if (source_doc == nullptr) {
        PreflightFinding& f = out.emplace_back();
        f.severity = Severity::Warning;
        f.code     = "VAL.SCRIPT.TARGET_MISSING";
        f.message  = "Script targets not checked: the template's source level " + source + " did not open.";
        f.hint     = "Check that the game files are set in Settings, then run the check again.";
        return;
    }
    static std::mutex mutex;
    static std::unordered_map<const model::Document*, ScriptTargetCache> caches;
    std::lock_guard lock(mutex);
    std::vector<PreflightFinding> found = script_target_miss_findings(c.session().corpus(), *source_doc, c.document(), caches[source_doc]);
    out.insert(out.end(), std::make_move_iterator(found.begin()), std::make_move_iterator(found.end()));
}

struct PreflightRun::State {
    const EditorController&       c;
    const script::GraphStore*     graphs;
    PreflightIntent               intent;
    std::string                   map_name;
    std::vector<Issue>            bake;
    std::vector<ActorId>          unbaked_imports;
    bool                          wait_for_visibility;
    std::vector<Diagnostic>       scripts{}, mode{};
    std::vector<ScreenScript>     screens{};
    std::vector<PreflightFinding> materials{}, unchecked{};
    std::shared_ptr<const VisShipReport> shipped{};
    PreflightSources              sources{};
    std::string                   template_source{};
    std::vector<PreflightFinding> out{};
    int                           next = 0;
    MaterialCheckPlace            material_place{};
    ProducerContext                  context{};
    std::optional<ActorFindingIndex> by_actor{};   // of `out`
    std::vector<PreflightFinding>    produced{};
    detail::ProducerPlace            producer_place{};
    std::string                      crash{};   // what a part threw: the others still run, and the map is not called ready

    // Scripts are keyed by the session's name; a game level that was never saved exports under another one (map_name),
    // and Play and Export move the scripts to it first.
    std::string script_map() const { return c.session().export_map_name(); }
    bool read_visibility();   // true once the map is copied for its worker
    void check_document();
    bool ask_producers();   // true once all have answered
    void add_template_findings();
    void add_script_targets();
    void finish();
};

bool PreflightRun::State::read_visibility() {
    shipped = shipped_pvs_of(c, wait_for_visibility);
    if (shipped == nullptr) return false;
    {
        std::lock_guard lock(g_check_mutex);
        if (shipped->kind == VisShipKind::Built && !g_check.rows.empty() && g_check.stamp == vis_check_stamp(c)) {
            auto merged = std::make_shared<VisShipReport>(*shipped);
            merged->findings.insert(merged->findings.end(), g_check.rows.begin(), g_check.rows.end());
            shipped = std::move(merged);
        }
    }
    if (shipped->kind == VisShipKind::Built) {
        if (const std::vector<VisZonePair> open = open_pairs_of(c, wait_for_visibility); !open.empty()) {
            auto merged = std::make_shared<VisShipReport>(*shipped);
            for (const VisZonePair& p : open)
                merged->findings.push_back({Severity::Warning, "VIS.HIDE_OPEN", vis_open_pair_warning(c.document(), p), {}, {p.a, p.b}, {}, "vis_see_zone", {}, {}});
            shipped = std::move(merged);
        }
    }
    return true;
}

void PreflightRun::State::check_document() {
    sources.level = c.validation().issues();
    sources.scripts = scripts;
    sources.mode = mode;
    sources.bake = bake;
    sources.map_name = map_name;
    sources.screen_scripts = screens;
    sources.materials = materials;
    sources.script_proof = unchecked;
    sources.visibility = shipped.get();
    context = producer_context(c);
    sources.context = &context;
    out = own_findings(c.document(), intent, sources, has_attached_scripts(c.document(), context.graphs, script_map()));
    if (const std::optional<double> seconds = unlimited_clock_round(c)) {
        PreflightFinding& f = out.emplace_back();
        f.severity = Severity::Warning;
        f.code = "PRE.COMBAT.NO_LIMIT";
        f.message = "Nobody can win before the clock runs out, and it is set to " + std::to_string(std::lround(*seconds / 60)) + " minutes.";
        f.hint = "Click Set 10 minutes, or set Time limit in Map settings > Game mode.";
        f.fix = PreflightFix::LimitRound;
        f.fix_label = "Set 10 minutes";
    }
    by_actor.emplace(out);
}

bool PreflightRun::State::ask_producers() {
    if (!detail::step_finding_producers({c.document(), intent, sources, context, out, *by_actor}, producer_place, produced)) return false;
    add_produced(out, std::move(produced));
    return true;
}

void PreflightRun::State::add_template_findings() {
    const EditorController::TemplateGap gap = c.template_gap();
    const model::Document* stock = gap.missing.empty() ? nullptr : kit_source_if_read(c.session().corpus(), gap.source);
    template_findings(gap, missing_piece_names(gap.missing, stock, c.session().names()), out);
    if (!gap.source.empty() || template_unread(c.session())) {   // a blank map keeps the zones of the level it was cut from: nobody who starts one can act on that
        for (PreflightFinding& f : out)
            if (f.code == "VIS.FILL_OPENS") f.severity = Severity::Info;
    }
    if (const std::span<const std::string> skipped = skipped_starter_steps(c); !skipped.empty()) {
        PreflightFinding& f = out.emplace_back();
        f.severity = Severity::Warning;
        f.code     = "TEMPLATE.STEPS_SKIPPED";
        f.message  = "This map was made without a part of \"" + gap.template_title + "\": " + skipped.front();
        for (const std::string& step : skipped.subspan(1)) f.message += ", " + step;
        f.message += ".";
        f.hint     = "Make the map again from File, New map. If it is still missing, add it by hand.";
    }
    template_source = gap.source;
}

void PreflightRun::State::add_script_targets() {
    template_script_target_findings(c, template_source, out);
    if (graphs == nullptr) return;
    std::vector<PreflightFinding> targets = script_target_findings(c.document(), *graphs, script_map(), &c.session().project_events());
    out.insert(out.end(), std::make_move_iterator(targets.begin()), std::make_move_iterator(targets.end()));
    std::stable_sort(out.begin(), out.end(), [](const PreflightFinding& a, const PreflightFinding& b) {
        return severity_rank(a.severity) < severity_rank(b.severity);
    });
}

void PreflightRun::State::finish() {
    zones::tell_lost_objects(c, out);
    if (const std::vector<u64> old = old_script_dlls(c.document(), c.session().corpus(), c.session().quest_stage()); !old.empty()) {
        PreflightFinding f;
        Diagnostic       refused = old_script_refusal(old);
        f.code    = std::move(refused.code);
        f.message = std::move(refused.message);
        out.insert(out.begin(), std::move(f));
    }
    apply_finding_text(out);
    for (PreflightFinding& f : out) name_objects(f, c.document());
    attach_registered_fixes(out);
    attach_known_fixes(out, c.document());
}

PreflightRun::PreflightRun(const EditorController& c, const script::GraphStore* graphs, PreflightIntent intent, std::string map_name,
                           std::vector<Issue> bake, MissingComponentsOf missing_components, std::vector<ActorId> unbaked_imports,
                           bool wait_for_visibility)
    : state_(new State{c, graphs, intent, std::move(map_name), std::move(bake), std::move(unbaked_imports), wait_for_visibility}) {
    state_->sources.missing_components = std::move(missing_components);
}

PreflightRun::~PreflightRun() = default;
PreflightRun::PreflightRun(PreflightRun&&) noexcept = default;
PreflightRun& PreflightRun::operator=(PreflightRun&&) noexcept = default;

bool PreflightRun::step() {
    State& s = *state_;
    try {
        switch (s.next++) {
        case 0: s.scripts = preflight_script_checks(s.c.document(), s.graphs, s.script_map()); break;
        case 1: s.mode = s.c.mode_checks(); break;
        case 2: s.screens = screen_scripts(s.c.document(), stock_lift_results()); break;
        case 3:
            if (!material_findings_step(s.c, s.unbaked_imports, s.material_place, s.materials)) s.next = 3;
            break;
        case 4:
            if (detail::g_unchecked_mutant != detail::UncheckedMutant::PreviewOmitsProof)
                s.unchecked = unchecked_findings(preview_unchecked(s.c.document(), s.graphs, &s.c.session().project_events(), s.script_map()));
            break;
        case 5:
            if (!s.read_visibility()) s.next = 5;
            break;
        case 6: s.check_document(); break;
        case 7:
            if (!s.ask_producers()) s.next = 7;
            break;
        case 8: s.add_template_findings(); break;
        case 9: s.add_script_targets(); break;
        case 10: s.finish(); break;
        }
    } catch (const std::exception& e) {
        s.crash = "Check map, part " + std::to_string(s.next) + ": " + e.what();
    }
    if (s.next < 11) return false;
    if (!s.crash.empty()) {
        s.out.insert(s.out.begin(), PreflightFinding{Severity::Warning, "MAP.CHECK.FAILED", s.crash, {}, {}, PreflightFix::None, {}, {}});
        apply_finding_text(s.out);
    }
    return true;
}

std::vector<PreflightFinding> PreflightRun::take() { return std::move(state_->out); }

std::vector<PreflightFinding> preflight(const EditorController& c, const script::GraphStore* graphs, PreflightIntent intent,
                                        std::string_view map_name, std::span<const Issue> bake,
                                        MissingComponentsOf missing_components, std::span<const ActorId> unbaked_imports,
                                        bool wait_for_visibility) {
    PreflightRun run(c, graphs, intent, std::string(map_name), {bake.begin(), bake.end()}, std::move(missing_components),
                     {unbaked_imports.begin(), unbaked_imports.end()}, wait_for_visibility);
    while (!run.step()) {
    }
    return run.take();
}

static void mover_findings(const model::Document& doc, const script::GraphStore& graphs, std::string_view map_name,
                           std::vector<PreflightFinding>& out) {
    static const CsNameHash kPlatform = codecs::system_of_type("CPlatformCRWin10");
    const auto label_of = [&doc](const model::Actor& a) {
        return a.name.empty() ? shown_symbol(static_cast<u64>(a.nodeid), &doc) : a.name;
    };
    bool                  stock_scripts = false;
    std::set<std::string> attached;
    for (const script::Attached& a : script::attached_scripts(doc, graphs, map_name)) {
        if (a.graph) attached.insert(*a.graph);
        else stock_scripts = true;
    }
    std::unordered_set<u32> driven;
    for (const std::string& name : attached) {
        const std::shared_ptr<const script::AuthoredGraph> graph = graphs.get(name);
        if (!graph) continue;
        for (const script::GraphNode& node : graph->nodes) {
            const bool enables = node.type == "EnablePlatformNode";
            if (!enables && !node.type.starts_with("TransformSetPosition")) continue;
            for (const auto& [port, literal] : node.literals) {
                if (literal.type != script::PinType::Actor || literal.game_none || literal.external) continue;
                const model::Actor* target = script::referenced_actor(doc, literal);
                if (target == nullptr) continue;
                if (enables) {
                    driven.insert(static_cast<u32>(target->id));
                    continue;
                }
                const bool mover = model::find_component(*target, kPlatform, kMoverOpen) != nullptr ||
                                   model::find_component(*target, kPlatform, kMoverClose) != nullptr;
                if (!mover || detail::g_mover_rule_mutant == detail::MoverRuleMutant::SnappedOff) continue;
                PreflightFinding& f = out.emplace_back();
                f.severity  = Severity::Warning;
                f.code      = "VAL.MOVER.SNAPPED";
                f.message   = "The script '" + name + "' sets the position of " + label_of(*target) +
                              ", which already slides by itself. The two fight, so it jumps away or seems to vanish.";
                f.hint      = "Remove the snap node and drive the mover with events (Movement in Details, Open on).";
                f.fix       = PreflightFix::RemoveScriptNode;
                f.fix_label = "Remove snap node";
                f.actors    = {target->id};
                f.graph     = name;
                f.node      = node.id;
            }
        }
    }
    if (detail::g_mover_rule_mutant == detail::MoverRuleMutant::UndrivenOff) return;
    for (const model::Actor& a : doc.actors) {
        if (model::find_component(a, kPlatform, kMoverOpen) == nullptr || driven.contains(static_cast<u32>(a.id))) continue;
        if (stock_scripts && !imported_movable_model(doc, a)) continue;
        PreflightFinding& f = out.emplace_back();
        f.severity  = Severity::Warning;
        f.code      = "VAL.MOVER.UNDRIVEN";
        f.message   = label_of(a) + " can open or move, but nothing in the map makes it, so it stays shut.";
        f.hint      = "Pick the events that open and close it (Drive with events..., or mover.make with open_on and close_on): the same "
                      "step builds the mover graph on the level host.";
        f.fix       = PreflightFix::DriveMover;
        f.fix_label = "Drive with events...";
        f.actors    = {a.id};
    }
}

// The events the game itself raises, round events and state entries first, for a hint.
static std::string known_event_names(const script::EventRegistry& events) {
    constexpr std::size_t kShown = 8;
    std::vector<std::pair<int, std::string_view>> named;
    for (const script::EventRef& e : events.all()) {
        const bool game_sent = std::ranges::any_of(e.sources, [](const script::EventSource& s) {
            return s.kind == script::EventSourceKind::Engine || s.kind == script::EventSourceKind::ModePhase ||
                   (s.kind == script::EventSourceKind::ScriptSend && s.asset == 0);
        });
        if (!game_sent) continue;
        const int rank = e.name.starts_with("nevt_round_") ? 0 : e.name.ends_with("_enter") ? 1 : 2;
        named.emplace_back(rank, e.name);
    }
    std::ranges::sort(named);
    std::string out;
    std::size_t shown = 0, of_rank = 0;
    for (std::size_t i = 0; i < named.size() && shown < kShown; ++i) {
        of_rank = i > 0 && named[i].first == named[i - 1].first ? of_rank + 1 : 0;
        if (of_rank >= kShown / 2 && named[i].first < 2) continue;
        out += (shown++ == 0 ? "" : ", ") + std::string(named[i].second);
    }
    return out;
}

static void event_sender_findings(const model::Document& doc, const script::GraphStore& graphs, std::string_view map_name,
                                  const std::set<std::string>& attached, const script::EventRegistry* project,
                                  std::vector<PreflightFinding>& out) {
    if (detail::g_mutant_no_sender_off) return;
    std::optional<script::EventRegistry> events;
    std::string                          known;
    for (const std::string& name : attached) {
        const std::shared_ptr<const script::AuthoredGraph> graph = graphs.get(name);
        if (!graph) continue;
        std::set<u64> flagged;
        for (const script::GraphNode& node : graph->nodes) {
            if (node.type != script::kOnEventType) continue;
            for (std::size_t k = 0; k < script::event_count(node); ++k) {
                const auto lit = node.literals.find(script::listener_literal("event", k));
                if (lit == node.literals.end() || lit->second.bits == 0 || lit->second.bits == ~0ull) continue;
                const u64 hash = lit->second.bits;
                if (!events) {
                    events = gamemode::mode_events(doc, &graphs, map_name, project);
                    // Without the tables of the game's own events, each of them would look like one nobody sends.
                    if (std::ranges::none_of(events->all(), &script::EventRef::stock)) return;
                    known = known_event_names(*events);
                }
                const script::EventRef* e = events->find(hash);
                if ((e != nullptr && script::event_has_sender(*e)) || !flagged.insert(hash).second) continue;
                const std::string label = e != nullptr ? script::event_shown_name(*e) : shown_symbol(hash, &doc);
                PreflightFinding& f = out.emplace_back();
                f.severity = Severity::Warning;
                f.code     = "VAL.EVENT.NO_SENDER";
                f.message  = "The script '" + name + "' waits for '" + label + "', but no button, trigger or script in the map ever sends it, "
                            "so that part never runs.";
                f.hint     = "Listen to an event the game sends" + (known.empty() ? std::string() : ", such as " + known) +
                            " (the Open on picker and the Events list show them all), or add a sender: a trigger's enter event, a "
                            "button, or a Send Event node.";
                f.graph    = name;
                f.node     = node.id;
                if (const auto trigger = free_trigger(doc)) {
                    f.fix       = PreflightFix::SendEvent;
                    f.actors    = {trigger->first->id};
                    f.event_key = hash;
                    f.fix_label = "Make '" + shown_object_name(*trigger->first) + "'"
                                + " send '" + label + "'";
                }
            }
        }
    }
}

static void fixed_wall_findings(const model::Document& doc, const std::string& script, const script::AuthoredGraph& graph, std::span<const ActorId> hosts,
                                std::vector<PreflightFinding>& out) {
    PreflightFinding repairable;
    for (const FixedWall& wall : fixed_walls(doc, graph, hosts)) {
        if (wall.can_move) {
            if (repairable.actors.empty()) repairable.node = wall.node;
            repairable.actors.push_back(wall.object);
            continue;
        }
        PreflightFinding& f = out.emplace_back();
        f.severity  = wall.moves ? Severity::Warning : Severity::Info;   // hiding the picture alone may be all he wants
        f.code      = "VAL.SCRIPT.TARGET_GAME";
        f.message   = "The script '" + script + "' opens or moves " + shown_object_name(*model::find_actor(doc, wall.object)) +
                      ", a fixed model of the game's. It won't move in the game, and if it has a wall, the wall stays solid.";
        f.hint      = "Put a model you imported in its place, or remove the step.";
        f.fix       = PreflightFix::RemoveScriptNode;
        f.fix_label = "Remove step";
        f.actors    = {wall.object};
        f.graph     = script;
        f.node      = wall.node;
    }
    if (repairable.actors.empty()) return;
    const std::size_t count = repairable.actors.size();
    const std::string first = shown_object_name(*model::find_actor(doc, repairable.actors.front()));
    repairable.severity  = Severity::Warning;
    repairable.code      = "VAL.SCRIPT.TARGET";
    repairable.message   = "The script '" + script + "': " + fixed_wall_text(count == 1 ? first : first + " and " + std::to_string(count - 1) + " more");
    repairable.hint      = std::string(kFixedWallLight);
    repairable.fix       = PreflightFix::MakeMovable;
    repairable.fix_label = count == 1 ? "Let scripts move it" : "Let scripts move all " + std::to_string(count);
    repairable.graph     = script;
    if (count == 1) {
        repairable.alt_fix       = PreflightFix::RemoveScriptNode;
        repairable.alt_fix_label = "Remove step";
    }
    out.push_back(std::move(repairable));
}

// The button of each script's finding repairs the objects of all of them.
static void let_one_click_move_all(std::vector<PreflightFinding>& findings) {
    std::set<ActorId> all;
    for (const PreflightFinding& f : findings)
        if (f.fix == PreflightFix::MakeMovable) all.insert(f.actors.begin(), f.actors.end());
    if (all.size() < 2) return;
    for (PreflightFinding& f : findings) {
        if (f.fix != PreflightFix::MakeMovable) continue;
        f.actors.assign(all.begin(), all.end());
        f.fix_label = "Let scripts move all " + std::to_string(all.size());
    }
}

static void object_light_findings(const std::string& script, const script::AuthoredGraph& graph, std::vector<PreflightFinding>& out) {
    for (const u32 node : object_light_steps(graph)) {
        PreflightFinding& f = out.emplace_back();
        f.severity  = Severity::Warning;
        f.code      = "VAL.SCRIPT.NO_LIGHT";
        f.message   = "The script '" + script + "' changes the light of an object, but no object has a light of its own, so the step does nothing.";
        f.hint      = std::string(kLightlessHint);
        f.fix       = PreflightFix::RemoveScriptNode;
        f.fix_label = "Remove step";
        f.graph     = script;
        f.node      = node;
    }
}

static void missing_part_findings(const model::Document& doc, const std::string& script, const script::AuthoredGraph& graph, std::span<const ActorId> hosts,
                                  std::vector<PreflightFinding>& out) {
    for (const MissingPart& missing : missing_parts(doc, graph, hosts)) {
        const std::string object = shown_object_name(*model::find_actor(doc, missing.object));
        PreflightFinding& f = out.emplace_back();
        f.severity  = Severity::Warning;
        f.code      = "VAL.SCRIPT.NO_PART";
        f.fix       = PreflightFix::RemoveScriptNode;
        f.fix_label = "Remove step";
        f.actors    = {missing.object};
        f.graph     = script;
        f.node      = missing.node;
        switch (missing.why) {
        case MissingPart::Why::Fixed:
            f.message       = "The script '" + script + "' shows or hides " + object + ", but it is fixed scenery, so the step does nothing.";
            f.hint          = std::string(kFixedWallLight);
            f.fix           = PreflightFix::MakeMovable;
            f.fix_label     = "Let scripts move it";
            f.alt_fix       = PreflightFix::RemoveScriptNode;
            f.alt_fix_label = "Remove step";
            break;
        case MissingPart::Why::OtherKind:
            f.message = "The script '" + script + "' has a step that doesn't work on the kind of model " + object + " has, so it does nothing.";
            f.hint    = "Pick another object in that step, or remove the step.";
            break;
        case MissingPart::Why::NoSuchName:
            f.message = "The script '" + script + "' names a model that " + object + " doesn't have, so the step does nothing.";
            f.hint    = "Clear the model in that step: it then takes the object's own.";
            break;
        }
    }
}

std::vector<PreflightFinding> script_target_findings(const model::Document& doc, const script::GraphStore& graphs, std::string_view map_name,
                                                     const script::EventRegistry* project) {
    std::vector<PreflightFinding> out;
    std::set<std::string> attached;
    std::map<std::string, std::vector<ActorId>> hosts;
    for (const script::Attached& a : script::attached_scripts(doc, graphs, map_name)) {
        if (!a.graph) continue;
        attached.insert(*a.graph);
        hosts[*a.graph].push_back(a.actor);
    }
    for (const auto& [name, on] : hosts) {
        const std::shared_ptr<const script::AuthoredGraph> graph = graphs.get(name);
        if (!graph) continue;
        fixed_wall_findings(doc, name, *graph, on, out);
        object_light_findings(name, *graph, out);
        missing_part_findings(doc, name, *graph, on, out);
    }
    let_one_click_move_all(out);
    if (const script::NodeCatalog* catalog = script_catalog()) {
        for (const std::string& name : attached) {
            const std::shared_ptr<const script::AuthoredGraph> graph = graphs.get(name);
            if (!graph) continue;
            for (script::GraphRefusal& r : script::unsupported_constructs(*graph, *catalog, doc)) {
                PreflightFinding& f = out.emplace_back();
                f.severity = Severity::Blocking;
                f.code     = std::move(r.code);
                f.message  = "The script '" + graph_display_name(name) + "': " + r.message;
                f.graph    = name;
                f.node     = r.node;
            }
        }
    }
    mover_findings(doc, graphs, map_name, out);
    event_sender_findings(doc, graphs, map_name, attached, project, out);
    const std::vector<script::Attached> rows = script::attached_scripts(doc, graphs, map_name);
    for (const std::string& name : script::graphs_on_no_object(graphs, attached)) {
        // An objective's script takes the blank's round out of its slot (gamemode_script). It rests there for an Undo.
        const std::shared_ptr<const script::AuthoredGraph> graph = graphs.get(name);
        if (!graph->instance.empty() && std::ranges::find(rows, script::graph_component_name(name, *graph), &script::Attached::instance) != rows.end()) continue;
        PreflightFinding& f = out.emplace_back();
        f.severity = Severity::Info;   // a spare graph is allowed: said, with the fix, but never in the way of Play
        f.code     = "SCR.GRAPH.ON_NO_OBJECT";
        f.message  = "The script '" + name + "' is on no object of the level, so the game never runs it.";
        f.hint     = "Attach it to an object; the object that runs the level's scripts is the usual choice.";
        f.graph    = name;
    }
    return out;
}

bool imported_static_model(const model::Document& doc, const model::Actor& actor) {
    const std::optional<u64> mesh = importers::static_model_of(actor);
    return mesh && std::ranges::any_of(doc.resources, [&](const model::Resource& r) {
        return r.kind == model::ResourceKind::Mesh && static_cast<u64>(r.name) == *mesh;
    });
}

std::optional<u64> imported_movable_model(const model::Document& doc, const model::Actor& actor) {
    static const CsNameHash              drawn = codecs::system_of_type("CInstanceModelCRWin10");
    static const std::optional<FieldId> asset = codecs::record_field_id(drawn, "asset");
    if (!asset) return std::nullopt;
    for (const model::ComponentInstance& row : actor.components) {
        if (row.system != drawn) continue;
        for (const auto& [field, value] : row.fields) {
            const Symbol64* model = field == *asset ? std::get_if<Symbol64>(&value.v) : nullptr;
            if (model == nullptr) continue;
            const bool imported = std::ranges::any_of(doc.resources, [&](const model::Resource& r) {
                return r.kind == model::ResourceKind::Mesh && r.name == static_cast<ResourceNameHash>(static_cast<u64>(*model));
            });
            if (imported) return static_cast<u64>(*model);
        }
    }
    return std::nullopt;
}

namespace {

Status make_always_visible(EditorController& c, std::span<const ActorId> actors) {
    std::vector<persist::VisRuleChange> changes;
    for (const model::Actor& actor : c.document().actors) {
        if (std::ranges::find(actors, actor.id) == actors.end()) continue;
        changes.push_back({actor.nodeid, model::VisObjectRule{actor.nodeid, model::VisRuleKind::Always, {}}});
    }
    std::ranges::sort(changes, {}, [](const persist::VisRuleChange& ch) { return static_cast<u64>(ch.actor); });
    Result<persist::AuthoredCommand> cmd = persist::author_set_vis_rules(c.document(), changes, "Make always visible");
    if (!cmd.has_value()) return Status(std::vector<Diagnostic>(cmd.diagnostics().begin(), cmd.diagnostics().end()));
    return c.submit_command(std::move(cmd.value()), "Make always visible");
}

Status submitted(EditorController& c, Result<persist::AuthoredCommand> cmd, const char* label) {
    if (!cmd.has_value()) return Status(std::vector<Diagnostic>(cmd.diagnostics().begin(), cmd.diagnostics().end()));
    return c.submit_command(std::move(cmd.value()), label);
}

// One undo step: the override from -> to becomes See, or goes (the derived value returns).
Status set_sees(EditorController& c, u64 from, u64 to, bool see) {
    model::VisZoneModel next = c.document().vis_zones;
    std::erase_if(next.sees, [&](const model::VisSeesOverride& o) { return static_cast<u64>(o.from) == from && static_cast<u64>(o.to) == to; });
    if (see) next.sees.push_back({static_cast<model::VisZoneId>(from), static_cast<model::VisZoneId>(to), model::VisSees::See});
    const char* label = see ? "See this zone" : "Reset to derived";
    return submitted(c, persist::author_set_vis_zones(c.document(), std::move(next), label), label);
}

Status tie_to_new_zone(EditorController& c, std::span<const ActorId> actors) {
    std::vector<ActorNameHash> nodeids;
    for (const model::Actor& actor : c.document().actors) {
        if (std::ranges::find(actors, actor.id) != actors.end()) nodeids.push_back(actor.nodeid);
    }
    std::optional<Obb> area = vis_relations_now(c)->reach;
    // A metre over the tested area, so float rounding in the zone's stored box cannot leave an edge outside it.
    if (area) area->half = {area->half.x + 1.f, area->half.y + 1.f, area->half.z + 1.f};
    if (!area) return Status(std::vector{Diagnostic{Severity::Blocking, "VIS.FIX.NO_AREA", "The level's reachable area is not known, so no zone can cover it.", {}, {}}});
    return submitted(c, author_tie_to_new_zone(c.document(), nodeids, *area), "Add area as zone and tie");
}

std::string as_sentence(std::string text) {
    if (!text.empty()) text[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(text[0])));
    if (!text.empty() && text.back() != '.') text += '.';
    return text;
}

struct ShippedPvs {
    std::mutex                           mutex;   // guards all but `generation`
    std::optional<VisCheckStamp>         stamp;   // the edit `report` was made for
    std::shared_ptr<const VisShipReport> report;
    u64                                  document{};   // the document_generation of `report`
    u64                                  asked{}, answered{};   // a slow worker must not replace a newer answer
    MapCopy                              copy{MapCopy::After::Kept};
    std::future<void>                    job;
    std::atomic<u64>                     generation{0};
};
ShippedPvs g_shipped;

std::shared_ptr<const VisShipReport> shipped_report(const model::Document& doc, const std::filesystem::path& corpus, const script::GraphStore* graphs,
                                                    const std::string& map, const ScriptReach* scripts) {
    const StockFileFetch files = vis_files(corpus, doc, graphs, map);
    VisShipReport        report = plan_shipped_pvs(doc, corpus.empty() ? nullptr : &files, scripts);
    report.pvs.reset();
    return std::make_shared<const VisShipReport>(std::move(report));
}

// What the export ships for this edit. `wait` works it out here; otherwise a worker does, the map's last answer (or
// one that says nothing) stands in until then, and shipped_pvs_generation() moves when it is there. Null while the
// worker's copy of the map is being taken: ask again in the next frame.
std::shared_ptr<const VisShipReport> shipped_pvs_of(const EditorController& c, bool wait) {
    static const std::shared_ptr<const VisShipReport> not_known = std::make_shared<const VisShipReport>();
    const VisCheckStamp                               now = vis_check_stamp(c);
    const std::shared_ptr<script::GraphStore>&        graphs = c.session().graphs();
    ShippedPvs&                                       g = g_shipped;
    std::lock_guard                                   lock(g.mutex);
    if (g.report != nullptr && g.stamp == now) return g.report;
    if (wait) {
        g.report = shipped_report(c.document(), c.session().corpus(), graphs.get(), c.session().export_map_name(), vis_scripts_of(c).get());
        g.stamp = now;
        g.document = c.document_generation();
        g.answered = ++g.asked;
        return g.report;
    }
    const std::shared_ptr<const VisShipReport> last = g.report != nullptr && g.document == c.document_generation() ? g.report : not_known;
    if (g.job.valid() && g.job.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return last;
    if (!c.session().is_open()) return last;
    std::optional<EditorController::ShippedCollisionInput> input = g.copy.next_input(c, c.edit_revision());
    if (!input) return nullptr;
    g.job = app_async([doc = std::move(input->document), corpus = input->corpus, scripts = vis_scripts_of(c), map = std::string(c.session().export_map_name()),
                       graphs = graphs ? snapshot_graphs(*graphs) : nullptr, now, document = c.document_generation(), serial = ++g.asked]() mutable {
        std::shared_ptr<const VisShipReport> report = shipped_report(*doc, corpus, graphs.get(), map, scripts.get());
        doc.reset();   // so the next copy is written over this one
        std::lock_guard done(g_shipped.mutex);
        if (serial > g_shipped.answered) {
            g_shipped.report = std::move(report);
            g_shipped.stamp = now;
            g_shipped.document = document;
            g_shipped.answered = serial;
        }
        ++g_shipped.generation;
    });
    return last;
}

}  // namespace

u64 shipped_pvs_generation() noexcept { return g_shipped.generation; }
bool shipped_pvs_known(const EditorController& c) {
    std::lock_guard lock(g_shipped.mutex);
    return g_shipped.report != nullptr && g_shipped.document == c.document_generation();
}

VisCheckStamp vis_check_stamp(const EditorController& c) {
    const EditorController::Counters& now = c.counters();
    return {&c.document(), now.publishes, now.side_edits, c.session().graphs() ? c.session().graphs()->revision() : 0};
}

void remember_vis_check(VisCheckStamp stamp, std::vector<VisShipFinding> rows) {
    std::lock_guard lock(g_check_mutex);
    g_check = {stamp, std::move(rows)};
}

void add_visibility_findings(const model::Document& doc, const VisShipReport& shipped, std::vector<PreflightFinding>& out) {
    if (shipped.kind == VisShipKind::AllVisible) {
        out.push_back({vis_hides_drawn_zone(doc.vis_zones) ? Severity::Warning : Severity::Info, "PRE.VIS.NO_CULLING",
                       "This map ships without the level's precomputed culling because " + shipped.why
                           + ", so every object is drawn from everywhere: nothing goes missing, but it costs frame rate.",
                       "Nothing goes missing. Undo or fix what the reason names to get culling back.", {}, PreflightFix::None, {}, {}});
        return;
    }
    if (shipped.kind != VisShipKind::Built) return;
    std::unordered_map<u64, ActorId> by_nodeid;
    for (const model::Actor& actor : doc.actors) by_nodeid.emplace(static_cast<u64>(actor.nodeid), actor.id);
    for (const VisShipFinding& f : shipped.findings) {
        PreflightFinding row{f.severity, f.code, as_sentence(f.text), "Nothing to fix.", {}, PreflightFix::None, {}, {}};
        for (ActorNameHash a : f.actors) {
            if (const auto it = by_nodeid.find(static_cast<u64>(a)); it != by_nodeid.end()) row.actors.push_back(it->second);
        }
        if (f.code == "VIS.VACATED") {
            row.hint = "Nothing goes missing there. To hide those places again, let the zones decide what is drawn there.";
            if (!f.zones.empty()) {
                row.fix = PreflightFix::VisSwitchToRules;
                row.fix_label = f.zones.size() == 1 ? "Let the zone decide" : "Let the " + std::to_string(f.zones.size()) + " zones decide";
                row.zones = f.zones;
            }
        } else if (f.code == "VIS.DYNAMIC_ESCAPES") {
            row.hint = "Make it always visible, or grow its zones to hold everywhere it can go.";
            if (!row.actors.empty()) {
                row.fix = PreflightFix::VisMakeAlways;
                row.fix_label = "Make always visible";
                row.alt_fix = PreflightFix::VisTieNewZone;
                row.alt_fix_label = "Add area as zone and tie";
            }
        } else if (f.code == "VIS.BUDGET") {
            row.hint = "Fewer or larger zones keep the culling finer.";
        } else if (f.code == "VIS.ZONE_COARSE" || f.code == "VIS.HIDE_INSIDE" || f.code == "VIS.HIDE_OVERRULED" || f.code == "VIS.FILL_OPENS") {
            row.hint = "You can export as it is. To change it, click a visibility zone and look at Areas in Details.";
        }
        if (!f.suggestion.empty()) row.hint = f.suggestion + ".";
        row.details = f.details;
        if (row.fix != PreflightFix::None) {
            // the code's own fix (and its alt) above stands
        } else if (f.fix == "vis_make_always" && !row.actors.empty()) {
            row.fix = PreflightFix::VisMakeAlways;
            row.fix_label = "Make always visible";
        } else if ((f.fix == "vis_see_zone" || f.fix == "vis_reset_sees") && f.zones.size() == 2) {
            row.fix = f.fix == "vis_see_zone" ? PreflightFix::VisSeeZone : PreflightFix::VisResetSees;
            row.fix_label = f.fix == "vis_see_zone" ? "See this zone" : "Reset to derived";
            row.zones = f.zones;
        } else if (f.fix == "vis_add_zone") {
            row.fix = PreflightFix::VisAddZone;
            row.fix_label = "Add a zone here";
            row.area = f.area;
        }
        out.push_back(std::move(row));
    }
}

PreflightFinding as_alt_fix(const PreflightFinding& finding) {
    PreflightFinding alt = finding;
    alt.fix = finding.alt_fix;
    alt.fix_label = finding.alt_fix_label;
    alt.alt_fix = PreflightFix::None;
    alt.alt_fix_label.clear();
    return alt;
}

namespace {
std::atomic<bool> g_toolchain_install_request{false};
}  // namespace

Status apply_fix(EditorController& c, const PreflightFinding& finding, Vec3 near) {
    switch (finding.fix) {
        case PreflightFix::AddSpawns: return c.add_missing_spawns(near);
        case PreflightFix::RestoreKit: return c.restore_from_kit(finding.kit, near);
        case PreflightFix::AddComponents:
            if (finding.actors.empty() || finding.components.empty()) break;
            return c.add_components(finding.actors.front(), finding.components, "Add missing components");
        case PreflightFix::PropCollision:
            if (finding.actors.empty()) break;
            return c.set_collision(finding.actors, codecs::CollisionPreset::BlockAll);
        case PreflightFix::ReloadTexture:
            if (finding.texture == 0) break;
            return reload_texture_source(c, finding.texture);
        case PreflightFix::DeleteUnusedMaterials: return delete_unused_materials(c);
        case PreflightFix::AudioDistance:
            if (finding.actors.empty()) break;
            return c.fix_ambient_sound_distance(finding.actors.front());
        case PreflightFix::BuildModeGraph: return build_mode_fix(c);
        case PreflightFix::UnbuildModeGraph: return unbuild_mode_fix(c);
        case PreflightFix::GateGraph:
            if (finding.graph.empty()) break;
            return gate_graph_fix(c, finding.graph);
        case PreflightFix::RemoveScriptNode:
            if (finding.graph.empty() || finding.node == 0) break;
            return remove_script_node_fix(c, finding.graph, finding.node);
        case PreflightFix::RemovePart:
            if (finding.part == 0) break;
            return gamemode::remove_part(c, finding.part);
        case PreflightFix::MoveToTop:
            if (finding.actors.empty()) break;
            return c.reparent(finding.actors, ActorId{});
        case PreflightFix::GiveFreeSpawnIds:
            if (finding.actors.empty()) break;
            return c.give_free_spawn_ids(finding.actors);
        case PreflightFix::MakePrimarySpawn: {
            Status made = default_primary_spawn(c);
            if (made.ok() && made.diagnostics().empty()) {
                made.add({Severity::Blocking, "VAL.SPAWN.PRIMARY",
                          "Nothing changed: the Play settings' mode is not Arena, or the map already has its primary spawn point.", {}, {}});
            }
            return made;
        }
        case PreflightFix::SendEvent:
            if (finding.actors.empty() || (finding.event.empty() && finding.event_key == 0)) break;
            return send_event_fix(c, finding.actors.front(), finding.event, finding.event_key);
        case PreflightFix::VisMakeAlways:
            if (finding.actors.empty()) break;
            return make_always_visible(c, finding.actors);
        case PreflightFix::VisTieNewZone:
            if (finding.actors.empty()) break;
            return tie_to_new_zone(c, finding.actors);
        case PreflightFix::VisSwitchToRules:
            if (finding.zones.empty()) break;
            return submitted(c, author_vis_zone_mode(c.document(), finding.zones, model::VisZoneMode::Rules, "Switch zone to Rules"), "Switch zone to Rules");
        case PreflightFix::VisSeeZone:
        case PreflightFix::VisResetSees:
            if (finding.zones.size() != 2) break;
            return set_sees(c, finding.zones[0], finding.zones[1], finding.fix == PreflightFix::VisSeeZone);
        case PreflightFix::VisAddZone: {
            const std::array<f32, 6>& a = finding.area;
            return add_vis_zone(c, Obb{{a[0], a[1], a[2]}, {}, {a[3], a[4], a[5]}});
        }
        case PreflightFix::MakeMovable:
            if (finding.actors.empty()) break;
            return let_scripts_move(c, finding.actors);
        case PreflightFix::DriveMover:
            if (finding.actors.empty()) break;
            c.select(std::span(&finding.actors.front(), 1), SelectMode::Replace);
            g_mover_drive_request = finding.actors.front();
            return {};
        case PreflightFix::InstallCompiler:
            g_toolchain_install_request = true;
            return {};
        case PreflightFix::RestoreTemplate: return c.restore_template_pieces();
        case PreflightFix::UseLitShader:
            if (finding.actors.empty()) break;
            return c.use_lit_shader(finding.actors.front());
        case PreflightFix::UseTextureAlpha:
            if (finding.material == 0) break;
            return c.use_texture_alpha(finding.material);
        case PreflightFix::UseFileValues:
            if (finding.material == 0) break;
            return c.use_file_values(finding.material);
        case PreflightFix::MakeMatte:
            if (finding.material == 0) break;
            return make_matte(c, finding.material);
        case PreflightFix::QuestHide:
        case PreflightFix::QuestReplaceModel:
        case PreflightFix::QuestKeepRaw:
        case PreflightFix::QuestTakeSuggestion:
        case PreflightFix::QuestTextureCap:
        case PreflightFix::QuestRemoveOverride:
        case PreflightFix::OpenScriptCompilerSettings:
        case PreflightFix::QuestKeepAllLights: return apply_quest_finding_fix(c, finding);
        case PreflightFix::LimitRound: return limit_clock_round(c);
        case PreflightFix::None: break;
        default:
            if (const FixHandler handler = fix_handler(finding.fix);
                handler != nullptr && detail::g_fix_registry_mutant != detail::FixRegistryMutant::NoDispatch) {
                return handler(c, finding);
            }
            return Status(std::vector{Diagnostic{Severity::Blocking, "PRE.FIX.UNREGISTERED",
                                                 "The editor can't fix this one by itself. Change it by hand, or undo the edit that caused it.",
                                                 finding.code, {}}});
    }
    return Status(std::vector{Diagnostic{Severity::Blocking, "PRE.FIX.NONE", "\"" + finding.code + "\" has no one-click fix. Do what its hint says, then run the check again.", finding.code, {}}});
}

std::optional<MissingComponents> missing_by_kinds(const model::Actor& actor, std::span<const CensusKind> kinds) {
    const auto carries = [&actor](CsNameHash system) {
        return std::ranges::any_of(actor.components, [system](const model::ComponentInstance& c) { return c.system == system; });
    };
    std::optional<MissingComponents> out;
    std::string first_kind;
    for (const CensusKind& kind : kinds) {
        if (!carries(kind.system)) continue;
        if (!out) {
            out.emplace();
            first_kind = kind.name;
        } else if (!kind.networked) {
            continue;
        }
        bool adds = false;
        for (std::size_t i = 0; i < kind.required.size(); ++i) {
            const CsNameHash system = kind.required[i];
            if (carries(system) || std::ranges::find(out->systems, system) != out->systems.end()) continue;
            out->systems.push_back(system);
            out->names.push_back(kind.names[i]);
            adds = true;
        }
        if (adds) {
            out->kind += (out->kind.empty() ? "" : " and ") + kind.name;
            out->networked = out->networked || kind.networked;
        }
        if (detail::g_census_first_kind_only) break;
    }
    if (out && out->kind.empty()) out->kind = first_kind;
    return out;
}

bool not_an_error(std::string_view code) noexcept {
    static constexpr std::string_view kNeutral[] = {"KIT.ALREADY_HAS", "KIT.NOTHING_TO_ADD", "TEMPLATE.NOTHING_MISSING",
                                                    "E1.REPARENT.UNCHANGED", "SCR.GRAPH.EMPTY", "PLAY.EXITED"};
    if (detail::g_every_outcome_an_error) return false;
    return code.ends_with("CANCELLED") || std::ranges::find(kNeutral, code) != std::end(kNeutral);
}

PreflightFinding install_compiler_finding() {
    PreflightFinding f;
    f.severity = Severity::Blocking;
    f.code     = "SCR.TOOLCHAIN.MISSING";
    f.message  = "Building this map's scripts for Quest needs Microsoft's free C++ compiler, which this PC does not have yet.";
    f.hint     = "The button looks for it first and, if it is still missing, installs it once you approve. PC maps and "
                 "everything else in the editor work without it.";
    f.fix       = PreflightFix::InstallCompiler;
    f.fix_label = "Install the script tools";
    return f;
}

bool has_attached_scripts(const model::Document& doc, const script::GraphStore* graphs, std::string_view map_name) {
    if (graphs == nullptr) return false;
    return std::ranges::any_of(script::attached_scripts(doc, *graphs, map_name),
                               [](const script::Attached& a) { return a.graph.has_value(); });
}

bool take_toolchain_install_request() noexcept { return g_toolchain_install_request.exchange(false); }

bool networked_component_type(std::string_view type_name) {
    return type_name.starts_with("CR15Net") || type_name == "CR15SyncGrabCR";
}

std::string attached_but_incomplete(const script::AuthoredGraph& graph, const script::NodeCatalog& catalog, const model::Document& doc) {
    const std::vector<script::GraphRefusal> missing = script::unsupported_constructs(graph, catalog, doc);
    if (missing.empty()) return {};
    std::string out = "It is attached, but the map can't be exported until this is fixed: " + missing.front().message;
    if (missing.size() > 1) out += " Check map lists " + std::to_string(missing.size() - 1) + " more.";
    return out;
}

GraphCheck check_graph(const script::AuthoredGraph& graph, const script::NodeCatalog& catalog, const model::Document& doc,
                       std::string_view graph_name, const script::EventRegistry* events, bool codegen) {
    GraphCheck out;
    out.warnings = script::graph_warnings(graph, &catalog);
    out.issues   = script::unsupported_constructs(graph, catalog, doc);
    const ScriptProof proof = editor_script_proof();
    if (!out.issues.empty() || (!codegen && !proof)) return out;
    const Result<script::GeneratedModule> gen = script::generate(graph, catalog, doc, graph_name, events);
    if (codegen) {
        for (const Diagnostic& d : gen.diagnostics()) {
            if (d.severity == Severity::Blocking) out.issues.push_back({script::diagnostic_node(graph, d), d.code, d.message});
        }
    }
    if (!proof || !gen.has_value()) return out;
    out.gaps = proof(graph, gen.value());
    std::stable_sort(out.gaps.begin(), out.gaps.end(), [](const ScriptProofGap& a, const ScriptProofGap& b) { return a.node < b.node; });
    out.proof_known = true;
    return out;
}

}  // namespace echo::ui
