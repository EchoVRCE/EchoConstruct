// GUI actions the assistant reached last (AIP_E's gap rows): volumetric light rows, the level's own reflection
// probes, removing unused imports, physics and collision, inherited sounds and the Keep original bake pin. Each op is the panel's own controller call, so the batch holds it as one undo
// step and the controller's refusals are the op's.

#include <charconv>
#include <cmath>
#include <string>
#include <vector>
#include <echo/bakes/probe_set.hpp>
#include <echo/codecs/matbvh_resource.hpp>
#include <echo/codecs/physics_resource.hpp>
#include <echo/document-model/kit.hpp>
#include <echo/document-model/physics_tunables.hpp>
#include <echo/persistence/inherited.hpp>
#include <echo/persistence/kept_bakes.hpp>
#include <ui/controller.hpp>
#include <ui/kit_catalog.hpp>
#include <ui/map_builder.hpp>
#include <ui/model_lods.hpp>
#include <ui/prop_models.hpp>
#include <ui/payload_track.hpp>
#include <ui/split_job.hpp>
#include <ui/stock_scripts.hpp>
#include <ui/tube_assembly.hpp>
#include <echo/persistence/stock_graph_edits.hpp>
#include <echo/persistence/stock_scripts.hpp>
#include <ui/probe_fit.hpp>
#include <echo/codecs/box_cut.hpp>
#include <ui/handle_math.hpp>
#include <ui/json_config_choice.hpp>
#include <ui/project_assets.hpp>
#include "collision_entities.hpp"
#include "content.hpp"
#include "entity_registry.hpp"
#include "faces.hpp"
#include "json_util.hpp"
#include "op_registry.hpp"

namespace echo::agent {
namespace {

Result<u32> row_handle(const Json& id, std::string_view prefix, std::size_t rows, const std::string& op, std::string_view none_why) {
    const std::string text = id.is_string() ? id.as_string() : std::string{};
    u32               row  = 0;
    const char*       from = text.data() + std::min(prefix.size(), text.size());
    const char*       end  = text.data() + text.size();
    if (!text.starts_with(prefix) || from == end || std::from_chars(from, end, row).ptr != end) {
        return Result<u32>(std::vector<Diagnostic>{agent_error("E_ARGS", op + ": `id` is " + std::string(prefix) + "<row>, as find lists them")});
    }
    if (row >= rows) {
        const std::string why = rows == 0 ? std::string(none_why) : "the level has " + std::to_string(rows) + " (" + std::string(prefix) + "0 to " + std::string(prefix) + std::to_string(rows - 1) + ")";
        return Result<u32>(std::vector<Diagnostic>{agent_error("E_TARGET_UNKNOWN", op + ": " + text + " is not a row; " + why)});
    }
    return row;
}

Result<Vec3> vec_arg(const Json& args, const char* key, const std::string& op) {
    Vec3 v{};
    if (!read_vec3(args[key], v)) return Result<Vec3>(std::vector<Diagnostic>{agent_error("E_ARGS", op + ": `" + key + "` is [x,y,z] in metres")});
    return v;
}

std::string vol_handle(u32 row) { return "vol:" + std::to_string(row); }
std::string probe_handle(u32 row) { return "probe:" + std::to_string(row); }

constexpr std::string_view kNoVolumetrics = "the level has no volumetric light rows; volumetric.add makes one";
constexpr std::string_view kStockProbes   = "the level ships its stock probes, which have no editable rows; probe.add or ec_job probe_fit gives it its own set";

bakes::ProbeSet own_probes(const model::Document& doc) {
    const model::ProbeSetBody* body = bakes::document_probe_set(doc);
    return body ? bakes::probe_set_from_body(*body) : bakes::ProbeSet{};
}

Result<OpResult> one_changed(const Status& status, std::string handle) {
    OpResult result;
    result.changed  = {std::move(handle)};
    result.resolved = 1;
    return settle(status, std::move(result));
}

Result<OpResult> one_added(const Result<u32>& row, std::string (*handle)(u32)) {
    if (!row.ok()) return failed_from(row);
    OpResult result;
    result.added = {handle(row.value())};
    return settle(Status{}, std::move(result));
}

Result<OpResult> run_volumetric_add(OpContext& ctx, const Json& args) {
    const Result<Vec3> at = vec_arg(args, "at", "volumetric.add");
    if (!at.ok()) return failed_from(at);
    return one_added(ctx.shell.add_volumetric_light(at.value()), vol_handle);
}

Result<OpResult> run_volumetric_duplicate(OpContext& ctx, const Json& args) {
    const Result<u32> row = row_handle(args["id"], "vol:", ctx.shell.volumetric_lights().size(), "volumetric.duplicate", kNoVolumetrics);
    if (!row.ok()) return failed_from(row);
    return one_added(ctx.shell.duplicate_volumetric_light(row.value()), vol_handle);
}

Result<OpResult> run_volumetric_delete(OpContext& ctx, const Json& args) {
    const Result<u32> row = row_handle(args["id"], "vol:", ctx.shell.volumetric_lights().size(), "volumetric.delete", kNoVolumetrics);
    if (!row.ok()) return failed_from(row);
    return one_changed(ctx.shell.delete_volumetric_light(row.value()), vol_handle(row.value()));
}

Result<OpResult> run_probe_add(OpContext& ctx, const Json& args) {
    const Result<Vec3> at = vec_arg(args, "at", "probe.add");
    if (!at.ok()) return failed_from(at);
    // The panel offsets its surface hit along the normal; a zero normal places the probe at `at` itself.
    const Status added = ui::add_reflection_probe_here(ctx.shell, ui::snapshot_for_export(ctx.shell.session()), ui::SurfaceHit{at.value(), Vec3{}});
    if (!added.ok()) return settle(added, {});
    OpResult result;
    result.added = {probe_handle(static_cast<u32>(own_probes(ctx.shell.document()).probes.size() - 1))};
    return settle(added, std::move(result));
}

Result<OpResult> run_probe_move(OpContext& ctx, const Json& args) {
    const Result<u32> row = row_handle(args["id"], "probe:", own_probes(ctx.shell.document()).probes.size(), "probe.move", kStockProbes);
    if (!row.ok()) return failed_from(row);
    const Result<Vec3> at = vec_arg(args, "at", "probe.move");
    if (!at.ok()) return failed_from(at);
    return one_changed(ctx.shell.move_reflection_probe(row.value(), at.value()), probe_handle(row.value()));
}

Result<OpResult> run_probe_extent(OpContext& ctx, const Json& args) {
    const Result<u32> row = row_handle(args["id"], "probe:", own_probes(ctx.shell.document()).probes.size(), "probe.extent", kStockProbes);
    if (!row.ok()) return failed_from(row);
    const Result<Vec3> half = vec_arg(args, "half", "probe.extent");
    if (!half.ok()) return failed_from(half);
    return one_changed(ctx.shell.set_reflection_probe_extent(row.value(), half.value()), probe_handle(row.value()));
}

Result<OpResult> run_probe_delete(OpContext& ctx, const Json& args) {
    const Result<u32> row = row_handle(args["id"], "probe:", own_probes(ctx.shell.document()).probes.size(), "probe.delete", kStockProbes);
    if (!row.ok()) return failed_from(row);
    return one_changed(ctx.shell.delete_reflection_probe(row.value()), probe_handle(row.value()));
}

Result<OpResult> run_probe_reset(OpContext& ctx, const Json&) {
    if (bakes::document_probe_set(ctx.shell.document()) == nullptr) {
        return failed("E_NOTHING_TO_DO", "probe.reset: the level already ships its stock reflection probes");
    }
    return one_changed(ctx.shell.remove_reflection_probes(), "probes");
}

Result<OpResult> run_remove_unused(OpContext& ctx, const Json&) {
    OpResult result;
    result.changed = {"imports"};
    return settle(ctx.shell.remove_unused_imports(), std::move(result));
}

Result<std::vector<ActorId>> target_actors(OpContext& ctx, const Json& args, const std::string& op) {
    if (targets_of(args).is_null()) return Result<std::vector<ActorId>>(std::vector<Diagnostic>{agent_error("E_ARGS", op + ": `id` or `ids` names the objects")});
    const Result<std::vector<std::string>> targets = resolve_targets(ctx, targets_of(args));
    if (!targets.ok()) return Result<std::vector<ActorId>>(std::vector<Diagnostic>(targets.diagnostics().begin(), targets.diagnostics().end()));
    if (targets.value().empty()) return Result<std::vector<ActorId>>(std::vector<Diagnostic>{agent_error("E_ARGS", op + ": `id` or `ids` names the objects")});
    return live_actors(ctx, targets.value());
}

namespace physics = model::physics;

struct KnobName {
    std::string_view name;
    physics::Knob    knob;
};
constexpr KnobName kKnobs[] = {{"bounciness", physics::Knob::Bounciness},       {"mass_override", physics::Knob::MassOverride},
                               {"mass", physics::Knob::Mass},                   {"grip_break", physics::Knob::GripBreak},
                               {"grip_break_angle", physics::Knob::GripBreakAngle}, {"returns_when_idle", physics::Knob::ReturnsWhenIdle},
                               {"idle_reset", physics::Knob::IdleReset}};

// The Inspector's Physics section: each knob is its own controller call (as each drag is), all in this batch's step.
Result<OpResult> run_physics_set(OpContext& ctx, const Json& args) {
    const Result<std::vector<ActorId>> actors = target_actors(ctx, args, "physics.set");
    if (!actors.ok()) return failed_from(actors);
    const Json& fields = args["fields"];
    if (!fields.is_object() || fields.size() == 0) return failed("E_ARGS", "physics.set: `fields` is an object {knob: value|null}");
    std::vector<std::function<Status()>> calls;
    for (std::size_t i = 0; i < fields.keys().size(); ++i) {
        const std::string& name  = fields.keys()[i];
        const Json&        value = fields.items()[i];
        if (name == "grabbable") {
            if (!value.is_bool()) return failed("E_FIELD_TYPE", "physics.set: grabbable takes true or false");
            calls.push_back([&ctx, ids = actors.value(), on = value.as_bool()] { return ctx.shell.set_grabbable(ids, on); });
            continue;
        }
        const auto knob = std::find_if(std::begin(kKnobs), std::end(kKnobs), [&](const KnobName& k) { return k.name == name; });
        if (knob == std::end(kKnobs)) {
            return failed("E_FIELD_UNKNOWN", "physics.set: no knob \"" + name + "\"; knobs are bounciness, mass_override, mass, grip_break, "
                                             "grip_break_angle, returns_when_idle, idle_reset, grabbable");
        }
        if (value.is_null()) {
            calls.push_back([&ctx, ids = actors.value(), k = knob->knob] { return ctx.shell.reset_physics(ids, k); });
            continue;
        }
        const bool  is_switch = physics::spec(knob->knob).flag_bit != 0;
        if (is_switch ? !value.is_bool() : !value.is_number()) {
            return failed("E_FIELD_TYPE", "physics.set: " + name + (is_switch ? " takes true or false" : " takes a number") + ", or null for the stock value");
        }
        const f32 number = is_switch ? (value.as_bool() ? 1.f : 0.f) : static_cast<f32>(value.as_number());
        // The controller lists an out-of-range value in Issues and changes nothing; the op refuses it instead.
        if (const std::optional<std::string> problem = physics::range_problem(knob->knob, number)) return failed("E_FIELD_RANGE", "physics.set: " + *problem);
        calls.push_back([&ctx, ids = actors.value(), k = knob->knob, number] { return ctx.shell.set_physics(ids, k, number); });
    }
    OpResult result;
    result.resolved = static_cast<u32>(actors.value().size());
    for (ActorId id : actors.value()) {
        if (const model::Actor* a = model::find_actor(ctx.shell.document(), id)) result.changed.push_back(handle_of(*a));
    }
    for (const auto& call : calls) {
        const Status status = call();
        if (!status.ok()) return settle(status, {});
        for (const Diagnostic& d : status.diagnostics()) result.warnings.push_back(d.code + ": " + d.message);
    }
    return result;
}

std::string snake(std::string_view label) {
    std::string out;
    for (char c : label) out += c == ' ' || c == '-' ? '_' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

struct PresetName {
    std::string_view          name;
    codecs::CollisionPreset   preset;
};
constexpr PresetName kPresets[] = {{"block_all", codecs::CollisionPreset::BlockAll},       {"none", codecs::CollisionPreset::None},
                                   {"overlap_grabbable", codecs::CollisionPreset::OverlapGrabbable}, {"players_pass", codecs::CollisionPreset::PlayersPass},
                                   {"disc_only", codecs::CollisionPreset::DiscOnly},       {"teamed_players_only", codecs::CollisionPreset::TeamedPlayersOnly},
                                   {"blue_team_passes", codecs::CollisionPreset::BlueTeamPasses}, {"orange_team_passes", codecs::CollisionPreset::OrangeTeamPasses},
                                   {"shots_only", codecs::CollisionPreset::ShotsOnly}};
#define ECHO_PRESET_WORDS "block_all, none, overlap_grabbable, players_pass, disc_only, teamed_players_only, blue_team_passes, orange_team_passes or shots_only"

struct GroupName {
    std::string_view                 name;
    bool codecs::CollisionMatrix::*group;
};
constexpr GroupName kGroups[] = {{"blue_team", &codecs::CollisionMatrix::blue_team}, {"orange_team", &codecs::CollisionMatrix::orange_team},
                                 {"no_team", &codecs::CollisionMatrix::no_team},     {"disc", &codecs::CollisionMatrix::disc},
                                 {"hands_and_shots", &codecs::CollisionMatrix::hands_and_shots}};

// Make grabbable / Make not grabbable on level surfaces: the stock twin word across bit19 (codecs::plan_grab_edit).
Result<OpResult> run_surface_grab(OpContext& ctx, const Json& args) {
    const Result<std::vector<ActorId>> actors = target_actors(ctx, args, "surface.grab");
    if (!actors.ok()) return failed_from(actors);
    const Json& on = args["grabbable"];
    if (!on.is_bool()) return failed("E_FIELD_TYPE", "surface.grab: grabbable takes true or false");
    OpResult result;
    for (ActorId id : actors.value()) {
        if (const model::Actor* a = model::find_actor(ctx.shell.document(), id)) result.changed.push_back(handle_of(*a));
    }
    return settle(ctx.shell.set_surface_grabbable(actors.value(), on.as_bool()), std::move(result));
}

// The Inspector's Collision section for imported and carried models: preset, surface type, collision mesh.
Result<OpResult> run_collision_set(OpContext& ctx, const Json& args) {
    const Result<std::vector<ActorId>> actors = target_actors(ctx, args, "collision.set");
    if (!actors.ok()) return failed_from(actors);
    const std::vector<ActorId>& ids = actors.value();
    std::vector<std::function<Status()>> calls;
    if (const Json& preset = args["preset"]; !preset.is_null()) {
        const auto row = std::find_if(std::begin(kPresets), std::end(kPresets), [&](const PresetName& p) { return preset.is_string() && p.name == preset.as_string(); });
        if (row == std::end(kPresets)) return failed("E_FIELD_RANGE", "collision.set: preset is " ECHO_PRESET_WORDS);
        calls.push_back([&ctx, &ids, p = row->preset] { return ctx.shell.set_collision(ids, p); });
    }
    if (const Json& stops = args["stops"]; !stops.is_null()) {
        codecs::CollisionMatrix matrix;
        for (const GroupName& g : kGroups) {
            const Json& cell = stops[std::string(g.name)];
            if (!stops.is_object() || !cell.is_bool()) return failed("E_FIELD_TYPE", "collision.set: stops is {blue_team, orange_team, no_team, disc, hands_and_shots}, all five true or false");
            matrix.*g.group = cell.as_bool();
        }
        const codecs::CollisionPresetSpec spec = codecs::collision_spec_of(matrix);
        calls.push_back([&ctx, &ids, spec] {
            return spec.preset == codecs::CollisionPreset::Custom ? ctx.shell.set_collision_custom(ids, spec.filter) : ctx.shell.set_collision(ids, spec.preset);
        });
    }
    if (const Json& custom = args["custom"]; !custom.is_null()) {
        const auto word = [&custom](std::string_view key) -> std::optional<u32> {
            const Json& v = custom[std::string(key)];
            if (!v.is_number() || v.as_number() < 0 || v.as_number() > 4294967295.0 || v.as_number() != std::floor(v.as_number())) return std::nullopt;
            return static_cast<u32>(v.as_number());
        };
        const std::optional<u32> flags = word("flags"), type_mask = word("type_mask"), exclusion = word("exclusion");
        if (!custom.is_object() || !flags || !type_mask || !exclusion) {
            return failed("E_FIELD_TYPE", "collision.set: custom is {flags, type_mask, exclusion}, each a u32 (the Custom preset's words)");
        }
        calls.push_back([&ctx, &ids, f = codecs::BodyFilter{*flags, *type_mask, *exclusion}] { return ctx.shell.set_collision_custom(ids, f); });
    }
    if (const Json& surface = args["surface"]; !surface.is_null()) {
        std::optional<u64> symbol;
        std::string        names;
        for (const codecs::SurfaceType& t : codecs::stock_surface_types()) {
            const std::string name = t.name.empty() ? "default" : snake(t.name);
            names += (names.empty() ? "" : ", ") + name;
            if (surface.is_string() && surface.as_string() == name) symbol = t.symbol;
        }
        if (!symbol) return failed("E_FIELD_RANGE", "collision.set: surface is one of " + names);
        calls.push_back([&ctx, &ids, s = *symbol] { return ctx.shell.set_collision_surface(ids, s); });
    }
    if (const Json& shape = args["shape"]; !shape.is_null()) {
        const std::string word = shape.is_string() ? shape.as_string() : std::string{};
        if (word == "visible_faces" || word == "cut") {
            // A split part's collision (the face tool): its own render triangles, or cut from its root's stock soup.
            if (ids.size() != 1) return failed("E_SELECTOR_NOT_SINGLE", "collision.set: a split part's shape names one part");
            calls.push_back([&ctx, id = ids.front(), visible = word == "visible_faces"] { return ctx.shell.set_collision_shape(id, visible); });
        } else {
            const std::optional<codecs::CollisionShape> s = word == "exact" ? std::optional{codecs::CollisionShape::Exact}
                                                            : word == "convex" ? std::optional{codecs::CollisionShape::ConvexHull}
                                                            : word == "simplified" ? std::optional{codecs::CollisionShape::Simplified}
                                                                                   : std::nullopt;
            if (!s) return failed("E_FIELD_RANGE", "collision.set: shape is exact, convex or simplified (a model's collision mesh), or visible_faces or cut (a split part)");
            calls.push_back([&ctx, &ids, s = *s] { return ctx.shell.set_collision_shape(ids, s); });
        }
    }
    if (calls.empty()) return failed("E_ARGS", "collision.set: give preset, surface or shape");
    OpResult result;
    result.resolved = static_cast<u32>(ids.size());
    for (ActorId id : ids) {
        if (const model::Actor* a = model::find_actor(ctx.shell.document(), id)) result.changed.push_back(handle_of(*a));
    }
    for (const auto& call : calls) {
        const Status status = call();
        if (!status.ok()) return settle(status, {});
        for (const Diagnostic& d : status.diagnostics()) result.warnings.push_back(d.code + ": " + d.message);
    }
    return result;
}

Result<OpResult> run_sound_remove_inherited(OpContext& ctx, const Json& args) {
    const std::string which = args["sound"].is_string() ? args["sound"].as_string() : std::string{};
    if (which != "emitters" && which != "ambient") return failed("E_ARGS", "sound.remove_inherited: `sound` is \"emitters\" or \"ambient\"");
    OpResult result;
    result.changed = {"sounds"};
    const persist::InheritedSound sound = which == "emitters" ? persist::InheritedSound::Emitters : persist::InheritedSound::Ambient;
    return settle(ctx.shell.remove_inherited_sound(sound, ui::installed_kits()), std::move(result));
}

Result<OpResult> run_sound_remove_volumes(OpContext& ctx, const Json&) {
    OpResult result;
    result.changed = {"sounds"};
    return settle(ctx.shell.remove_sound_volumes(), std::move(result));
}

// The Inspector's "Keep original bake" checkbox: selective rebakes leave a pinned static's lighting as it is.
Result<OpResult> run_bake_keep(OpContext& ctx, const Json& args) {
    const Result<std::vector<ActorId>> actors = target_actors(ctx, args, "bake.keep");
    if (!actors.ok()) return failed_from(actors);
    if (!args["on"].is_bool()) return failed("E_ARGS", "bake.keep: `on` is true (keep the original bake) or false");
    const bool                  keep = args["on"].as_bool();
    const model::Document&      doc  = ctx.shell.document();
    std::vector<ActorNameHash>  pins = doc.kept_bakes;
    OpResult                    result;
    for (ActorId id : actors.value()) {
        const model::Actor* a = model::find_actor(doc, id);
        const bool is_static = std::any_of(a->components.begin(), a->components.end(), [](const model::ComponentInstance& c) { return c.system == codecs::static_instance_system(); });
        if (!is_static) return failed("E_NOT_STATIC", "bake.keep: " + handle_of(*a) + " is not a static prop; only statics keep a bake");
        const auto at = std::find(pins.begin(), pins.end(), a->nodeid);
        if (keep && at == pins.end()) pins.push_back(a->nodeid);
        if (!keep && at != pins.end()) pins.erase(at);
        result.changed.push_back(handle_of(*a));
    }
    result.resolved = static_cast<u32>(result.changed.size());
    if (pins == doc.kept_bakes) return result;
    const std::string label = keep ? "Keep original lighting" : "Stop keeping original lighting";
    return settle(ctx.shell.submit_command(persist::author_set_kept_bakes(doc, std::move(pins), label), label), std::move(result));
}

std::optional<u64> key_arg(const Json& v) {
    if (v.is_number() && v.as_number() >= 0 && v.as_number() < 9007199254740992.0 && v.as_number() == std::floor(v.as_number())) return static_cast<u64>(v.as_number());
    if (!v.is_string()) return std::nullopt;
    std::string_view s = v.as_string();
    if (s.starts_with("mat:")) s.remove_prefix(4);
    if (s.starts_with("0x") || s.starts_with("0X")) s.remove_prefix(2);
    u64 out = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), out, 16);
    if (s.empty() || ec != std::errc{} || end != s.data() + s.size()) return std::nullopt;
    return out;
}

KeyText short_key(u64 v) { return KeyText({}, HexKey(v, foundation::k0xHexShort), IdKind::Asset); }

Result<ActorId> one_actor(OpContext& ctx, const Json& id, const std::string& op, std::string_view key) {
    Json args = Json::object();
    args.set("id", id);
    const Result<std::vector<ActorId>> actors = id.is_null() ? Result<std::vector<ActorId>>(std::vector<Diagnostic>{agent_error("E_ARGS", op + ": `" + std::string(key) + "` names one object")})
                                                             : target_actors(ctx, args, op);
    if (!actors.ok()) return Result<ActorId>(std::vector<Diagnostic>(actors.diagnostics().begin(), actors.diagnostics().end()));
    if (actors.value().size() != 1) return Result<ActorId>(std::vector<Diagnostic>{agent_error("E_SELECTOR_NOT_SINGLE", op + ": `" + std::string(key) + "` names one object")});
    return actors.value().front();
}

Result<OpResult> submit(OpContext& ctx, Result<persist::AuthoredCommand> authored, const std::string& label, OpResult result) {
    if (!authored.ok()) return settle(Status(std::vector<Diagnostic>(authored.diagnostics().begin(), authored.diagnostics().end())), {});
    return settle(ctx.shell.submit_command(std::move(authored.value()), label), std::move(result));
}

// Level & Rules' host row. The panel records it in the project, outside the undo history, and so does this op.
Result<OpResult> run_level_host(OpContext& ctx, const Json& args) {
    if (!args["host"].is_string()) return failed("E_ARGS", "level.host: `host` is a stock host level, or \"\" for the map's own level");
    const std::string host     = args["host"].as_string();
    const std::string replaces = args["replaces"].is_string() ? args["replaces"].as_string() : std::string{};
    if (!host.empty() && replaces.empty()) return failed("E_ARGS", "level.host: `replaces` names the host's sub-level the map loads in place of");
    OpResult result;
    result.changed = {"level"};
    result.warnings.push_back("level.host is a project setting: Undo does not revert it, as in Level");
    if (ctx.dry_run) return result;
    return settle(ctx.shell.session().change_host(host, replaces), std::move(result));
}

// The refusal of anything else lists the points: no read shows their order.
Result<ActorId> track_point(OpContext& ctx, const Json& id, const std::string& op, const std::string& key) {
    const model::Document&         doc   = ctx.shell.document();
    const Result<ui::PayloadTrack> track = ui::payload_track(doc);
    if (!track.has_value()) return Result<ActorId>(std::vector<Diagnostic>(track.diagnostics().begin(), track.diagnostics().end()));
    if (const Result<ActorId> named = one_actor(ctx, id, op, key); named.ok()) {
        if (std::ranges::any_of(track.value().points, [&](const ui::TrackPoint& p) { return p.id == named.value(); })) return named;
    }
    std::string points;
    for (const ui::TrackPoint& p : track.value().points) points += " " + handle_of(*model::find_actor(doc, p.id));
    return Result<ActorId>(std::vector<Diagnostic>{agent_error("E_TARGET_UNKNOWN", op + ": `" + key + "` is one point of the cart's track; from start to end they are" + points)});
}

Result<OpResult> run_track_insert(OpContext& ctx, const Json& args) {
    const Result<Vec3> at = vec_arg(args, "at", "track.insert");
    if (!at.ok()) return failed_from(at);
    const Result<ActorId> after = track_point(ctx, args["after"], "track.insert", "after");
    if (!after.ok()) return failed_from(after);
    OpResult result;
    result.changed = {"track"};
    return submit(ctx, ui::author_insert_track_point(ctx.shell.document(), after.value(), at.value(), ctx.shell.session().map_name()), "Add track point", std::move(result));
}

Result<OpResult> run_track_delete(OpContext& ctx, const Json& args) {
    const Result<ActorId> point = track_point(ctx, args["id"], "track.delete", "id");
    if (!point.ok()) return failed_from(point);
    OpResult result;
    result.changed = {"track"};
    return submit(ctx, ui::author_delete_track_point(ctx.shell.document(), point.value()), "Delete track point", std::move(result));
}

Result<OpResult> run_track_move(OpContext& ctx, const Json& args) {
    const Json& to = args["to"];
    if (!to.is_number() || to.as_number() < 0 || to.as_number() != std::floor(to.as_number())) return failed("E_ARGS", "track.move: `to` is the point's new position, 0 = start");
    const Result<ActorId> point = track_point(ctx, args["id"], "track.move", "id");
    if (!point.ok()) return failed_from(point);
    OpResult result;
    result.changed = {"track"};
    return submit(ctx, ui::author_move_track_point(ctx.shell.document(), point.value(), static_cast<std::size_t>(to.as_number())), "Reorder track", std::move(result));
}

std::string backdrop_listing(const ui::EditorController& c) {
    std::string out;
    std::size_t n = 0;
    for (const model::BackdropPiece& p : c.backdrop_pieces()) {
        if (n++ == 24) return out + " ...";
        out += " {\"mesh_row\":" + std::to_string(p.mesh_row) + ",\"first_index\":" + std::to_string(p.first_index) + "}";
    }
    return out.empty() ? " none (the level's backdrop list is unread)" : out;
}

std::optional<model::BackdropPiece> backdrop_piece(const ui::EditorController& c, const Json& v) {
    if (!v.is_object() || !v["mesh_row"].is_number() || !v["first_index"].is_number()) return std::nullopt;
    const model::BackdropPiece piece{static_cast<u32>(v["mesh_row"].as_number()), static_cast<u32>(v["first_index"].as_number())};
    const std::vector<model::BackdropPiece> all = c.backdrop_pieces();
    if (std::find(all.begin(), all.end(), piece) == all.end()) return std::nullopt;
    return piece;
}

Result<OpResult> run_backdrop_delete(OpContext& ctx, const Json& args) {
    std::vector<model::BackdropPiece> pieces;
    for (const Json& p : args["pieces"].items()) {
        const std::optional<model::BackdropPiece> piece = backdrop_piece(ctx.shell, p);
        if (!piece) return failed("E_TARGET_UNKNOWN", "backdrop.delete: " + p.dump() + " is not a piece; the pieces are" + backdrop_listing(ctx.shell));
        pieces.push_back(*piece);
    }
    if (pieces.empty()) return failed("E_ARGS", "backdrop.delete: `pieces` lists {mesh_row, first_index}; the pieces are" + backdrop_listing(ctx.shell));
    OpResult result;
    result.changed = {"backdrop"};
    return settle(ctx.shell.delete_backdrop_pieces(std::move(pieces)), std::move(result));
}

// The Inspector's Hide piece / Show piece, for any number of pieces in one undo step.
Result<OpResult> run_backdrop_hide(OpContext& ctx, const Json& args) {
    if (!args["hidden"].is_bool()) return failed("E_ARGS", "backdrop.hide: `hidden` is true (hide the pieces) or false (show them)");
    std::vector<model::BackdropPiece> pieces;
    for (const Json& p : args["pieces"].items()) {
        const std::optional<model::BackdropPiece> piece = backdrop_piece(ctx.shell, p);
        if (!piece) return failed("E_TARGET_UNKNOWN", "backdrop.hide: " + p.dump() + " is not a piece; the pieces are" + backdrop_listing(ctx.shell));
        pieces.push_back(*piece);
    }
    if (pieces.empty()) return failed("E_ARGS", "backdrop.hide: `pieces` lists {mesh_row, first_index}; the pieces are" + backdrop_listing(ctx.shell));
    OpResult result;
    result.changed = {"backdrop"};
    return settle(ctx.shell.set_backdrop_pieces_hidden(pieces, args["hidden"].as_bool()), std::move(result));
}

// The tube section's Move selected object: one object moved alone (no tubes record).
Result<OpResult> run_tube_move_one(OpContext& ctx, const Json& args) {
    const Result<ActorId> id = one_actor(ctx, args["id"], "tube.move_one", "id");
    if (!id.ok()) return failed_from(id);
    Vec3 by{};
    if (!read_vec3(args["by"], by) || !std::isfinite(by.x) || !std::isfinite(by.y) || !std::isfinite(by.z)) {
        return failed("E_ARGS", "tube.move_one: `by` is [x,y,z] in metres");
    }
    const Json& turn = args["turn"];
    if (!turn.is_null() && (!turn.is_number() || !std::isfinite(turn.as_number()))) return failed("E_ARGS", "tube.move_one: `turn` is degrees about world up");
    const ui::tubes::Tube* found = ui::tubes::tube_for(ui::tubes::tube_assembly(ctx.shell), id.value());
    if (found == nullptr) {
        return failed("E_TARGET_KIND", "tube.move_one: " + ui::tubes::member_name(ctx.shell.document(), id.value()) +
                                           " is not part of a launch tube (ec_read launch_tube lists the tubes)");
    }
    const ui::tubes::Tube tube = *found;
    OpResult              result;
    result.changed = {"launch_tube"};
    return settle(ui::tubes::move_one_object(ctx.shell, tube, id.value(), by, turn.is_number() ? static_cast<f32>(turn.as_number()) : 0.f), std::move(result));
}

Result<OpResult> run_backdrop_restore(OpContext& ctx, const Json&) {
    if (ctx.shell.document().deleted_backdrop.empty()) return failed("E_NOTHING_TO_DO", "backdrop.restore: no backdrop piece is deleted");
    OpResult result;
    result.changed = {"backdrop"};
    return settle(ctx.shell.restore_deleted_backdrop(), std::move(result));
}

Result<OpResult> run_backdrop_material(OpContext& ctx, const Json& args) {
    const std::optional<model::BackdropPiece> piece = backdrop_piece(ctx.shell, args["piece"]);
    if (!piece) return failed("E_TARGET_UNKNOWN", "backdrop.material: `piece` is one of" + backdrop_listing(ctx.shell));
    const Json& material = args["material"];
    const std::optional<u64> key = material.is_null() || (material.is_string() && material.as_string() == "own") ? std::optional<u64>{0} : key_arg(material);
    if (!key) return failed("E_ARGS", "backdrop.material: `material` is a material key (0x<hex>), or \"own\" for the piece's own");
    OpResult result;
    result.changed = {"backdrop"};
    return settle(ctx.shell.swap_backdrop_material(*piece, *key), std::move(result));
}

std::optional<codecs::EditScope> scope_arg(const Json& v) {
    const std::string name = v.is_string() ? v.as_string() : v.is_null() ? "only_selected" : "";
    if (name == "everywhere") return codecs::EditScope::Everywhere;
    if (name == "only_selected") return codecs::EditScope::OnlySelected;
    return std::nullopt;
}

OpResult changed_actors(OpContext& ctx, std::span<const ActorId> ids) {
    OpResult result;
    result.resolved = static_cast<u32>(ids.size());
    for (ActorId id : ids) {
        if (const model::Actor* a = model::find_actor(ctx.shell.document(), id)) result.changed.push_back(handle_of(*a));
    }
    return result;
}

// The Material panel's Convert to standard, on a stock material the selected props draw.
Result<OpResult> run_material_convert(OpContext& ctx, const Json& args) {
    const Result<std::vector<ActorId>> actors = target_actors(ctx, args, "material.convert");
    if (!actors.ok()) return failed_from(actors);
    const std::optional<u64> key = key_arg(args["material"]);
    if (!key) return failed("E_ARGS", "material.convert: `material` is the stock material key the props draw (0x<hex>)");
    const std::optional<codecs::EditScope> scope = scope_arg(args["scope"]);
    if (!scope) return failed("E_ARGS", "material.convert: scope is everywhere or only_selected");
    if ((!args["glow"].is_null() && !args["glow"].is_bool()) || (!args["drop_maps"].is_null() && !args["drop_maps"].is_bool())) {
        return failed("E_FIELD_TYPE", "material.convert: glow and drop_maps take true or false");
    }
    const bool glow = args["glow"].is_bool() && args["glow"].as_bool(), drop_maps = args["drop_maps"].is_bool() && args["drop_maps"].as_bool();
    return settle(ctx.shell.convert_material_to_standard(actors.value(), codecs::MaterialRef{*key, std::nullopt}, *scope, glow, drop_maps), changed_actors(ctx, actors.value()));
}

// The Material panel's slot picker: swap prop material.
Result<OpResult> run_material_swap_slot(OpContext& ctx, const Json& args) {
    const Result<std::vector<ActorId>> actors = target_actors(ctx, args, "material.swap_slot");
    if (!actors.ok()) return failed_from(actors);
    const Json& slot = args["slot"];
    if (!slot.is_number() || slot.as_number() < 0 || slot.as_number() != std::floor(slot.as_number())) return failed("E_ARGS", "material.swap_slot: `slot` is the model's material slot index");
    const std::optional<u64> key = key_arg(args["material"]);
    if (!key || *key == 0) return failed("E_ARGS", "material.swap_slot: `material` is the material key to draw (0x<hex>)");
    const std::optional<codecs::EditScope> scope = scope_arg(args["scope"]);
    if (!scope) return failed("E_ARGS", "material.swap_slot: scope is everywhere or only_selected");
    return settle(ctx.shell.swap_prop_material(actors.value(), static_cast<u32>(slot.as_number()), *key, *scope), changed_actors(ctx, actors.value()));
}

Result<OpResult> run_stock_script_set(OpContext& ctx, const Json& args) {
    const std::optional<u64> asset = key_arg(args["asset"]);
    if (!asset || !args["on"].is_bool()) return failed("E_ARGS", "stock_script.set: `asset` is the stock script's asset key (0x<hex>), `on` true or false");
    const bool on = args["on"].as_bool();
    OpResult result;
    result.changed = {"scripts"};
    return submit(ctx, persist::author_set_stock_script(ctx.shell.document(), *asset, on), on ? "Switch stock script back on" : "Switch off stock script", std::move(result));
}

Result<OpResult> run_stock_script_replace(OpContext& ctx, const Json& args) {
    const std::optional<u64> asset = key_arg(args["asset"]);
    if (!asset || !args["graph"].is_string()) return failed("E_ARGS", "stock_script.replace: `asset` is the stock script's asset key (0x<hex>), `graph` one of the map's own scripts");
    const std::string graph = args["graph"].as_string();
    const auto&       own = ctx.shell.session().graphs();
    if (!own || !own->get(graph)) return failed("E_NOT_FOUND", "stock_script.replace: the map has no script \"" + graph + "\"");
    OpResult result;
    result.changed = {"scripts"};
    return submit(ctx, ui::replace_stock_script(ctx.shell.document(), *asset, ctx.shell.session().export_map_name(), graph), "Replace script with " + graph, std::move(result));
}

Result<OpResult> run_sound_zone_delete(OpContext& ctx, const Json& args) {
    const Json&  zone = args["zone"];
    const double index = zone.is_number() ? zone.as_number() : -1;
    if (index < 0 || index > 1e6 || index != std::floor(index)) return failed("E_ARGS", R"(sound_zone.delete: `zone` is an index from {"k":"catalog","domain":"sound_zones"})");
    return settle(ctx.shell.delete_sound_zone(static_cast<u32>(index)), {});
}

// {"levels":[...]} as Details > Detail levels lists them.
Json lods_json(const ui::ModelLods& lods) {
    Json levels = Json::array();
    for (const ui::LodLevel& level : lods.levels) {
        Json row = Json::object();
        row.set("from", level.from);
        row.set("to", level.to);
        row.set("ratio", level.ratio);
        row.set("triangles", static_cast<u64>(level.triangles));
        levels.push(std::move(row));
    }
    Json out = Json::object();
    out.set("model", id_json(HexKey(lods.model)));
    out.set("levels", std::move(levels));
    return out;
}

Result<OpResult> run_model_lods(OpContext& ctx, const Json& args) {
    // An own model by its name, every part of it; any model by its key.
    const std::optional<ui::PropModel> own = args["model"].is_string() ? ui::find_prop_model(ctx.shell, args["model"].as_string()) : std::nullopt;
    const std::optional<u64>           key = own ? std::nullopt : key_arg(args["model"]);
    if (!own && !key) return failed("E_NOT_FOUND", R"(model.lods: `model` is an own model's name ({"k":"catalog","domain":"models"} lists them) or a model key (0x<hex>))");
    const std::vector<u64> parts = own ? own->meshes : std::vector<u64>{*key};
    const Json& wanted = args["levels"];
    ui::LodAsk  ask;
    if (wanted.is_string() && wanted.as_string() == "auto") {
        ask.kind = ui::LodAsk::Kind::Defaults;
    } else if (wanted.is_string() && wanted.as_string() == "original") {
        ask.kind = ui::LodAsk::Kind::Original;
    } else if (wanted.is_array() && wanted.size() > 0 && wanted.size() <= ui::kMostLods) {
        ask.kind = ui::LodAsk::Kind::Bands;
        for (std::size_t i = 0; i < wanted.size(); ++i) {
            const Json& level = wanted[i];
            if (!level["to"].is_number() || !level["ratio"].is_number()) return failed("E_ARGS", "model.lods: each level is {to: metres, ratio: 0 to 1}, near to far");
            const f32 from = ask.bands.empty() ? 0.0f : ask.bands.back().to;
            ask.bands.push_back({from, static_cast<f32>(level["to"].as_number()), static_cast<f32>(level["ratio"].as_number())});
        }
    } else if (!wanted.is_null()) {
        return failed("E_ARGS", "model.lods: `levels` is \"auto\", \"original\" or one to five {to, ratio}, near to far");
    }
    Json           made = Json::array();
    Status         notes;
    ui::BatchScope batch(ctx.shell, "Detail levels", false);
    for (const u64 part : parts) {
        const auto inputs = ui::start_lods(ctx.shell, part, ask);
        if (!inputs.ok()) return failed_from(inputs);
        const auto plan = ui::work_out_lods(*inputs.value());
        if (!plan.ok()) return failed_from(plan);
        made.push(lods_json(ui::planned_lods(*plan.value())));
        if (ctx.dry_run) continue;
        const Status applied = ui::apply_lods(ctx.shell, *plan.value());
        for (const Diagnostic& d : applied.diagnostics()) notes.add(d);
        if (!applied.ok()) return settle(notes, {});
    }
    batch.commit();
    Json value = Json::object();
    if (parts.size() == 1) value = made[std::size_t{0}];
    else value.set("parts", std::move(made));
    OpResult result;
    result.value_json = value.dump();
    return settle(notes, std::move(result));
}

// The stock graph view's edit list for one asset, replaced whole as the view replaces it.
Result<OpResult> run_stock_graph_set(OpContext& ctx, const Json& args) {
    const std::optional<u64> asset = key_arg(args["asset"]);
    if (!asset || !args["edits"].is_array()) return failed("E_ARGS", "stock_graph.set: `asset` is the stock script's asset key, `edits` a list ([] removes every edit)");
    constexpr std::string_view kinds[] = {"rewire", "bypass", "disable_branch", "delete_node"};
    std::vector<model::StockGraphEdit> edits;
    for (const Json& e : args["edits"].items()) {
        const auto kind = std::find(std::begin(kinds), std::end(kinds), e["kind"].is_string() ? e["kind"].as_string() : std::string{});
        const std::optional<u64> node = key_arg(e["node"]);
        if (kind == std::end(kinds) || !node) return failed("E_ARGS", "stock_graph.set: each edit is {kind: rewire|bypass|disable_branch|delete_node, node, pin?, to?}");
        model::StockGraphEdit edit;
        edit.kind = static_cast<u8>(kind - std::begin(kinds));
        edit.node = *node;
        if (!e["pin"].is_null()) {
            const std::optional<u64> pin = key_arg(e["pin"]);
            if (!pin) return failed("E_ARGS", "stock_graph.set: `pin` is the exit's pin key (0x<hex>)");
            edit.pin_key = *pin;
        }
        if (!e["to"].is_null()) {
            const std::optional<u64> to = key_arg(e["to"]);
            if (!to) return failed("E_ARGS", "stock_graph.set: `to` is the node the exit goes to (0x<hex>)");
            edit.to = *to;
        }
        edits.push_back(edit);
    }
    const std::vector<persist::ScriptRow> scripts = persist::script_rows(ctx.shell.document());
    if (!edits.empty() && std::ranges::none_of(scripts, [&](const persist::ScriptRow& row) { return row.asset == *asset; })) {
        return failed("E_TARGET_UNKNOWN", "stock_graph.set: this level runs no stock script " + args["asset"].dump() + "; {\"k\":\"script\",\"op\":\"list_graphs\"} lists them under `stock`");
    }
    OpResult result;
    result.changed = {"scripts"};
    return submit(ctx, persist::author_set_stock_graph_edits(ctx.shell.document(), *asset, std::move(edits), "Stock graph edit"), "Stock graph edit", std::move(result));
}

// The rotation that turns +z onto the unit vector `n`.
Quat rotation_from_z(const Vec3& n) {
    if (n.z < -0.999999f) return Quat{1.f, 0.f, 0.f, 0.f};   // half a turn about x
    const f32 w      = 1.f + n.z;
    const f32 length = std::sqrt(n.x * n.x + n.y * n.y + w * w);
    return Quat{-n.y / length, n.x / length, 0.f, w / length};
}

struct PlaneCut {
    Obb                box;
    std::optional<Obb> piece_box;   // keep "both": the other half's cut box
};

// The face tool's Slice on a plane, from `plane` {at, normal, keep} in world space: its cut box, in the prop's model
// space, covering the model's points on the removed side (codecs::slice_box, as the tool's Slice makes it).
Result<PlaneCut> plane_cut_box(OpContext& ctx, ActorId prop, const Json& plane, const std::string& handle) {
    const auto refuse = [](std::string code, std::string message) {
        return Result<PlaneCut>(std::vector<Diagnostic>{agent_error(std::move(code), std::move(message))});
    };
    Vec3 at, normal;
    const std::string keep = plane.is_object() && plane["keep"].is_string() ? plane["keep"].as_string() : std::string("front");
    if (!plane.is_object() || !read_vec3(plane["at"], at) || !read_vec3(plane["normal"], normal) || (keep != "front" && keep != "back" && keep != "both")) {
        return refuse("E_ARGS", "face.split: plane is {at:[x,y,z], normal:[x,y,z], keep?:\"front\"|\"back\"|\"both\"} in world space; front keeps the side the normal "
                              "points into, and both keeps the front as the prop and the back as a new prop");
    }
    const model::Actor* actor = model::find_actor(ctx.shell.document(), prop);
    if (actor == nullptr) return refuse("E_TARGET_GONE", "face.split: " + handle + " is gone");
    const Trs& pose = actor->transform;
    // A normal maps by the inverse transpose: back through the rotation, then times the scale.
    Vec3 n = ui::inspect::rotate(Quat{-pose.rot.x, -pose.rot.y, -pose.rot.z, pose.rot.w}, normal);
    n = {n.x * pose.scale.x, n.y * pose.scale.y, n.z * pose.scale.z};
    const f32 length = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
    if (!(length > 1e-6f)) return refuse("E_ARGS", "face.split: plane.normal is a direction; it cannot be zero");
    n = {n.x / length, n.y / length, n.z / length};

    std::vector<Vec3> points;
    if (const std::optional<std::pair<u64, bool>> drawn = ctx.shell.drawn_import_of(prop)) {
        for (const model::Resource& r : ctx.shell.document().resources) {
            const auto* mesh = r.kind == model::ResourceKind::Mesh && static_cast<u64>(r.name) == drawn->first ? std::get_if<model::MeshBody>(&r.body) : nullptr;
            if (mesh == nullptr) continue;
            points = mesh->positions;
            break;
        }
    } else if (ctx.live != nullptr) {
        std::string why;
        const std::optional<PropFaces> faces = prop_faces(*ctx.live, prop, why);
        if (!faces) return refuse("E_ARGS", "face.split: " + handle + " " + why);
        const u32 triangles = faces->faces->triangle_count();
        points.reserve(std::size_t{triangles} * 3);
        for (u32 t = 0; t < triangles; ++t) {
            const std::array<Vec3, 3> c = faces->faces->corners(t);
            points.insert(points.end(), c.begin(), c.end());
        }
    }
    if (points.empty()) {
        return refuse("E_NO_VIEWPORT", "face.split: a plane on a game model reads the viewport's triangles; slice it with the level open in the editor");
    }
    const bool keep_front = keep != "back" || g_mutant_ops6_slice_keep_ignored;
    const Obb plane_box{ui::inspect::world_to_local(pose, at), rotation_from_z(n), {}};
    PlaneCut cut{codecs::slice_box(plane_box, keep_front, points), std::nullopt};
    if (keep == "both") cut.piece_box = codecs::slice_box(plane_box, !keep_front, points);
    return cut;
}

// The face tool's Split off and Delete faces, on faces named by (mesh_row, triangle).
Result<OpResult> run_face_split(OpContext& ctx, const Json& args) {
    const Result<ActorId> prop = one_actor(ctx, args["id"], "face.split", "id");
    if (!prop.ok()) return failed_from(prop);
    ui::SplitRequest request;
    request.actor = prop.value();
    u32 selected = 0;
    if (args["faces"].is_object()) {
        if (ctx.live == nullptr) return failed("E_NO_VIEWPORT", "face.split: a face selector reads the viewport's triangles; pass faces:[[mesh_row, triangle]]");
        Result<FaceSelector> selector = parse_face_selector(args["faces"], "face.split");
        if (!selector.has_value()) return failed_from(selector);
        std::string why;
        const std::optional<PropFaces> faces = prop_faces(*ctx.live, request.actor, why);
        if (!faces) return failed("E_ARGS", "face.split: " + args["id"].as_string() + " " + why);
        Result<std::vector<u32>> picked = select_faces(*faces, selector.value(), "face.split");
        if (!picked.has_value()) return failed_from(picked);
        if (picked.value().empty()) {
            return failed("E_NO_MATCH", "face.split: the selector matched none of the " + std::to_string(faces->faces->triangle_count()) + " triangles of " + args["id"].as_string());
        }
        for (const u32 t : picked.value()) {
            const render::RowTriangle row = faces->faces->row_triangle(t);
            request.faces.push_back({row.mesh_row, row.triangle});
        }
        selected = static_cast<u32>(request.faces.size());
    }
    for (const Json& f : args["faces"].is_array() ? args["faces"].items() : std::vector<Json>{}) {
        if (!f.is_array() || f.size() != 2 || !f[std::size_t{0}].is_number() || !f[std::size_t{1}].is_number()) {
            return failed("E_ARGS", "face.split: each face is [mesh_row, triangle]");
        }
        request.faces.push_back({static_cast<u32>(f[std::size_t{0}].as_number()), static_cast<u32>(f[std::size_t{1}].as_number())});
    }
    if (const Json& plane = args["plane"]; !plane.is_null()) {
        if (!args["faces"].is_null()) return failed("E_ARGS", "face.split: give `faces` or `plane`, not both");
        if (!args["caps"].is_null() && !args["caps"].is_bool()) return failed("E_FIELD_TYPE", "face.split: caps takes true or false");
        const Result<PlaneCut> box = plane_cut_box(ctx, request.actor, plane, args["id"].as_string());
        if (!box.has_value()) return failed_from(box);
        request.box  = box.value().box;
        request.piece_box = box.value().piece_box;
        request.caps = !args["caps"].is_bool() || args["caps"].as_bool();
    }
    if (request.faces.empty() && !request.box) {
        return failed("E_ARGS", "face.split: `faces` lists [mesh_row, triangle] pairs or is a selector {box, facing, material, seed}; `plane` slices instead");
    }
    for (const char* flag : {"delete", "every_copy", "cut_collision"}) {
        if (!args[flag].is_null() && !args[flag].is_bool()) return failed("E_FIELD_TYPE", std::string("face.split: ") + flag + " takes true or false");
    }
    request.delete_faces  = request.box.has_value() || (args["delete"].is_bool() && args["delete"].as_bool());
    request.every_copy    = args["every_copy"].is_bool() && args["every_copy"].as_bool();
    request.cut_collision = !args["cut_collision"].is_bool() || args["cut_collision"].as_bool();
    const bool deleting = request.delete_faces;
    OpResult result = changed_actors(ctx, std::span<const ActorId>(&request.actor, 1));
    if (selected > 0) result.warnings.push_back("the selector picked " + std::to_string(selected) + " triangles");
    const Status split = ctx.shell.split_faces(std::move(request));
    if (split.ok() && !deleting) {
        for (ActorId id : ctx.shell.selection().actors()) {
            if (const model::Actor* a = model::find_actor(ctx.shell.document(), id)) result.added.push_back(handle_of(*a));
        }
    }
    return settle(split, std::move(result));
}

std::optional<codecs::BodyFilter> filter_arg(const Json& args, std::string& why) {
    if (const Json& preset = args["preset"]; preset.is_string()) {
        const auto row = std::find_if(std::begin(kPresets), std::end(kPresets), [&](const PresetName& p) { return p.name == preset.as_string(); });
        const codecs::CollisionPresetSpec* spec = row == std::end(kPresets) ? nullptr : codecs::collision_preset_spec(static_cast<u32>(row->preset));
        if (spec == nullptr || row->preset == codecs::CollisionPreset::None) {
            why = "preset is " ECHO_PRESET_WORDS ", but not none";
            return std::nullopt;
        }
        return spec->filter;
    }
    const Json& custom = args["custom"];
    const auto word = [&custom](const char* key) { const Json& v = custom[key]; return v.is_number() && v.as_number() >= 0 && v.as_number() <= 4294967295.0; };
    if (!custom.is_object() || !word("flags") || !word("type_mask") || !word("exclusion")) {
        why = "give preset, or custom {flags, type_mask, exclusion}";
        return std::nullopt;
    }
    return codecs::BodyFilter{static_cast<u32>(custom["flags"].as_number()), static_cast<u32>(custom["type_mask"].as_number()), static_cast<u32>(custom["exclusion"].as_number())};
}

std::optional<Obb> box_arg(const Json& args) {
    Obb box;
    if (!read_vec3(args["at"], box.pos) || !read_vec3(args["half"], box.half) || box.half.x <= 0 || box.half.y <= 0 || box.half.z <= 0) return std::nullopt;
    if (const Json& rot = args["rot"]; !rot.is_null()) {
        if (!rot.is_array() || rot.size() != 4) return std::nullopt;
        box.rot = Quat{static_cast<f32>(rot[std::size_t{0}].as_number()), static_cast<f32>(rot[std::size_t{1}].as_number()),
                       static_cast<f32>(rot[std::size_t{2}].as_number()), static_cast<f32>(rot[std::size_t{3}].as_number())};
    }
    return box;
}

Result<u64> smoothing_key(OpContext& ctx, const Json& v, const std::string& op) {
    const std::optional<u64> key = v.is_string() && v.as_string().starts_with("col:") ? collision_piece_key(v.as_string()) : key_arg(v);
    if (key && ctx.shell.smoothing_record(*key)) return *key;
    return Result<u64>(std::vector<Diagnostic>{
        agent_error("E_TARGET_UNKNOWN", op + ": `key` is a collision piece's id (col:<n>); find {kinds:[\"collision\"]} lists every one the collision view shows")});
}

// The collision overlay's smoothing shapes: Add box / panel, move or resize, the filter, delete.
Result<OpResult> run_smoothing_add(OpContext& ctx, const Json& args) {
    const std::string kind = args["kind"].is_string() ? args["kind"].as_string() : "box";
    if (kind != "box" && kind != "panel") return failed("E_ARGS", "smoothing.add: kind is box or panel");
    const std::optional<Obb> box = box_arg(args);
    if (!box) return failed("E_ARGS", "smoothing.add: `at` and `half` (positive) place it; `rot` is an optional [x,y,z,w]");
    std::string why;
    std::optional<codecs::BodyFilter> filter = args["preset"].is_null() && args["custom"].is_null()
                                                   ? std::optional{codecs::collision_preset_spec(static_cast<u32>(codecs::CollisionPreset::BlockAll))->filter}
                                                   : filter_arg(args, why);
    if (!filter) return failed("E_ARGS", "smoothing.add: " + why);
    const Result<u64> key = ctx.shell.add_smoothing_shape(kind == "box" ? codecs::SmoothingKind::Box : codecs::SmoothingKind::Panel, *box, *filter);
    if (!key.ok()) return failed_from(key);
    OpResult result;
    result.added = {short_key(key.value())};
    return result;
}

Result<OpResult> run_smoothing_box(OpContext& ctx, const Json& args) {
    const Result<u64> key = smoothing_key(ctx, args["key"], "smoothing.box");
    if (!key.ok()) return failed_from(key);
    const std::optional<Obb> box = box_arg(args);
    if (!box) return failed("E_ARGS", "smoothing.box: `at` and `half` (positive) place it; `rot` is an optional [x,y,z,w]");
    OpResult result;
    result.changed = {short_key(key.value())};
    return settle(ctx.shell.set_smoothing_box(key.value(), *box), std::move(result));
}

Result<OpResult> run_smoothing_filter(OpContext& ctx, const Json& args) {
    const Result<u64> key = smoothing_key(ctx, args["key"], "smoothing.filter");
    if (!key.ok()) return failed_from(key);
    std::string why;
    const std::optional<codecs::BodyFilter> filter = filter_arg(args, why);
    if (!filter) return failed("E_ARGS", "smoothing.filter: " + why);
    OpResult result;
    result.changed = {short_key(key.value())};
    return settle(ctx.shell.set_smoothing_filter(key.value(), *filter), std::move(result));
}

Result<OpResult> run_smoothing_delete(OpContext& ctx, const Json& args) {
    const Result<u64> key = smoothing_key(ctx, args["key"], "smoothing.delete");
    if (!key.ok()) return failed_from(key);
    OpResult result;
    result.removed = {short_key(key.value())};
    return settle(ctx.shell.delete_smoothing(key.value()), std::move(result));
}

class ProbeAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "probe"; }
    std::string_view summary() const override {
        return "The level's own reflection probes (probe:<row>): capture position and parallax box. A level on its stock probes lists none.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        auto vec = [](std::string label, std::string why) {
            FieldDescriptor d;
            d.label = std::move(label), d.type = FieldType::Vec3, d.units = "m", d.why_readonly = std::move(why);
            return d;
        };
        return {vec("pos", "probe.move"), vec("box_centre", "moves with the probe"), vec("half", "probe.extent")};
    }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr) return;
        const bakes::ProbeSet set = own_probes(scope.shell->document());
        for (u32 row = 0; row < set.probes.size(); ++row) {
            const Vec3 pos = set.probes[row].position;
            if (!scope.unscoped && !scope.has_point(pos)) continue;
            Entity e;
            e.id = probe_handle(row), e.pos = pos, e.key[0] = row;
            if (!emit(std::move(e))) return;
        }
    }
    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        const bakes::ProbeSet set = own_probes(scope.shell->document());
        if (e.key[0] >= set.probes.size()) return {};
        const Obb& box = set.parallax[e.key[0]];
        if (d.label == "pos") return {vec_json(set.probes[e.key[0]].position, 3)};
        if (d.label == "box_centre") return {vec_json(box.pos, 3)};
        if (d.label == "half") return {vec_json(box.half, 3)};
        return {};
    }
};

constexpr std::string_view kImportPrefix   = "src:";
constexpr std::string_view kAlwaysReimport = "Always for this model";

const ui::ImportSource* import_source_named(const ui::EditorController& c, std::string_view name) {
    for (const ui::ImportSource& s : c.import_sources())
        if (s.name == name) return &s;
    return nullptr;
}

// The imported models' records (src:<name>), as the source watcher keeps them. "Always for this model" is the watcher
// chip's switch. It is saved with the map's import records and is not an undo step, as the chip's is not.
class ImportSourceAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "import_source"; }
    std::string_view summary() const override {
        return "Each imported model (src:<name>): its name, the file it was imported from, and \"Always for this model\" "
               "(auto_reimport), the source watcher chip's switch: a change to the file then reimports the model without asking. "
               "Saved with the map; Undo does not revert it. Reimport now with ec_job start model_reimport {name}.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        FieldDescriptor name, file, always;
        name.label = "name", name.type = FieldType::Text, name.why_readonly = "the name the model was placed under";
        file.label = "file", file.type = FieldType::Text, file.why_readonly = "ec_job start model_reimport {name, file} imports it from another file";
        always.label = std::string(kAlwaysReimport), always.type = FieldType::Bool, always.editable = true, always.aliases = {"auto_reimport"};
        return {name, file, always};
    }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (scope.shell == nullptr || !scope.unscoped) return;
        for (const ui::ImportSource& s : scope.shell->import_sources()) {
            Entity e;
            e.id = std::string(kImportPrefix) + s.name;
            if (!emit(std::move(e))) return;
        }
    }
    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        const ui::ImportSource* s = nullptr;
        if (const auto id = e.id.text_form())   // "<prefix><source name>"
            if (scope.shell && id->starts_with(kImportPrefix)) s = import_source_named(*scope.shell, id->substr(kImportPrefix.size()));
        if (s == nullptr) return {};
        if (d.label == "name") return {Json(s->name)};
        if (d.label == "file") return {Json(path_utf8(s->origin.named_file()))};
        if (d.label == kAlwaysReimport) return {Json(s->auto_reimport)};
        return {};
    }
    Status write(OpContext& ctx, const Entity& e, const Json& fields) const override {
        Status              status;
        std::optional<bool> always;
        for (std::size_t i = 0; fields.is_object() && i < fields.keys().size(); ++i) {
            const std::string& key = fields.keys()[i];
            if (key.starts_with('$')) continue;
            if (key != kAlwaysReimport && key != "auto_reimport") {
                status.add(agent_error("E_FIELD_READONLY", "import_source: " + key + " is read-only; set_fields sets \"Always for this model\"", {}));
            } else if (!fields.items()[i].is_bool()) {
                status.add(agent_error("E_FIELD_TYPE", "import_source: \"Always for this model\" is true or false", {}));
            } else {
                always = fields.items()[i].as_bool();
            }
        }
        if (!status.ok() || !always || ctx.dry_run || g_mutant_ops6_import_auto_off) return status;   // not a document edit: no rollback reverts it
        if (const auto id = e.id.text_form())
            if (id->starts_with(kImportPrefix)) ctx.shell.set_import_auto_reimport(id->substr(kImportPrefix.size()), *always);
        return status;
    }
    std::vector<std::string_view> written_labels() const override { return {kAlwaysReimport}; }
};

// create's settings_copy source, the settings-file picker's "Make my copy...": the one stock settings file the objects
// load becomes the map's own copy and every row loads it, in one undo step (ui::make_json_config_copy).
Result<OpResult> run_settings_copy(OpContext& ctx, const Json& from, const Trs&) {
    const Result<std::vector<ActorId>> actors = target_actors(ctx, from, "settings_copy");
    if (!actors.ok()) return failed_from(actors);
    const Status made   = g_mutant_ops6_settings_copy_off ? Status{} : ui::make_json_config_copy(ctx.shell, actors.value());
    OpResult     result = changed_actors(ctx, actors.value());
    if (made.ok()) {
        for (const ui::JsonConfigOption& o : ui::json_config_options(ctx.shell, actors.value())) {
            if (o.current) {
                Json value = Json::object();
                value.set("file", Json(o.label));
                value.set("resource", id_json(short_key(o.resource)));
                result.value_json = value.dump();
            }
        }
    }
    return settle(made, std::move(result));
}

void add_op(std::string name, std::string signature, std::string summary, std::string example,
            Result<OpResult> (*run)(OpContext&, const Json&), bool deletes = false) {
    OpDef op;
    op.name      = std::move(name);
    op.signature = std::move(signature);
    op.summary   = std::move(summary);
    op.examples  = {std::move(example)};
    op.deletes   = deletes;
    op.run       = run;
    register_op(std::move(op));
}

const bool registered = [] {
    register_entity_adapter(std::make_unique<ProbeAdapter>());
    register_entity_adapter(std::make_unique<ImportSourceAdapter>());
    {
        CreateSource copy;
        copy.key       = "settings_copy";
        copy.signature = "settings_copy: {ids}";
        copy.summary   = "The settings-file picker's Make my copy...: the stock settings file the objects load becomes the map's own copy, "
                         "\"<file> (my copy)\", and every object loads it; one undo step. `at` is not used. The game's file is never written.";
        copy.examples  = {R"({"op":"create","from":{"settings_copy":{"ids":["<handle>","<handle 2>"]}}})"};
        copy.run       = run_settings_copy;
        register_create_source(std::move(copy));
    }
    add_op("volumetric.add", "volumetric.add {at}", "Adds a volumetric light row (air glow) centred at `at`, as the Volumetric panel's Add does.",
           R"({"op":"volumetric.add","at":[0,4,12]})", run_volumetric_add);
    add_op("volumetric.duplicate", "volumetric.duplicate {id}", "Copies a volumetric light row (vol:<row>); the copy is the last row.",
           R"({"op":"volumetric.duplicate","id":"vol:2"})", run_volumetric_duplicate);
    add_op("volumetric.delete", "volumetric.delete {id}", "Deletes a volumetric light row; later rows renumber.",
           R"({"op":"volumetric.delete","id":"vol:2"})", run_volumetric_delete, true);
    add_op("probe.add", "probe.add {at}",
           "Adds a reflection probe at `at` (Add reflection probe here); a level on its stock probes gets its own set with them plus this one.",
           R"({"op":"probe.add","at":[0,3,20]})", run_probe_add);
    add_op("probe.move", "probe.move {id, at}", "Moves one of the level's own probes (probe:<row>); its parallax box moves with it.",
           R"({"op":"probe.move","id":"probe:4","at":[0,3,22]})", run_probe_move);
    add_op("probe.extent", "probe.extent {id, half}", "Sets a probe's parallax box half size about its centre, in metres.",
           R"({"op":"probe.extent","id":"probe:4","half":[12,6,12]})", run_probe_extent);
    add_op("probe.delete", "probe.delete {id}", "Deletes one of the level's own probes; later rows renumber.",
           R"({"op":"probe.delete","id":"probe:4"})", run_probe_delete, true);
    add_op("probe.reset", "probe.reset {}", "Drops the level's own probe set, so it ships the original reflections again.",
           R"({"op":"probe.reset"})", run_probe_reset, true);
    add_op("model.remove_unused", "model.remove_unused {}", "Removes the imported models no object places (Library > Mine, Remove what isn't used).",
           R"({"op":"model.remove_unused"})", run_remove_unused, true);
    add_op("physics.set", "physics.set {id|ids, fields:{knob: value|null}}",
           "Sets Details' Physics knobs (bounciness, mass_override, mass, grip_break, grip_break_angle, returns_when_idle, idle_reset, grabbable); null puts the stock value back.",
           R"({"op":"physics.set","ids":"$balls","fields":{"bounciness":0.8,"grabbable":true}})", run_physics_set);
    add_op("collision.set", "collision.set {id|ids, preset?, stops?:{blue_team,orange_team,no_team,disc,hands_and_shots}, custom?:{flags,type_mask,exclusion}, surface?, shape?}",
           "Sets imported or carried collision. preset: " ECHO_PRESET_WORDS ". stops: who it stops, group by group (true stops, false passes; disc includes loose props, "
           "hands_and_shots is grabs, bullets and cameras together); the actor field `stops` reads it back. Or Custom words, surface type, collision mesh shape; split parts take shape visible_faces|cut.",
           R"({"op":"collision.set","id":"<handle>","preset":"overlap_grabbable","surface":"metal"})", run_collision_set);
    add_op("surface.grab", "surface.grab {id|ids, grabbable}",
           "Make grabbable / Make not grabbable on level surfaces: writes the stock twin of each object's collision word "
           "(solid 0x800EF0C4 <-> 0x8006F0C4, walk-through 0x800EE0C4 <-> 0x8006E0C4), one undo step; describe's grab field reads it.",
           R"({"op":"surface.grab","ids":"$walls","grabbable":false})", run_surface_grab);
    add_op("sound.remove_inherited", "sound.remove_inherited {sound}", "Removes the sound emitters or ambient sounds the level inherited from its parent (Level).",
           R"({"op":"sound.remove_inherited","sound":"ambient"})", run_sound_remove_inherited, true);
    add_op("sound.remove_volumes", "sound.remove_volumes {}", "Removes the level's sound volumes (Level).",
           R"({"op":"sound.remove_volumes"})", run_sound_remove_volumes, true);
    add_op("bake.keep", "bake.keep {id|ids, on}", "Pins static props' original bake, so selective rebakes leave their lighting (Keep original lighting).",
           R"({"op":"bake.keep","ids":"$walls","on":true})", run_bake_keep);
    add_op("track.insert", "track.insert {after, at}", "Adds a combat payload track point after the point `after`, at `at` (the track tool's Insert).",
           R"({"op":"track.insert","after":"<handle>","at":[0,0,12]})", run_track_insert);
    add_op("track.delete", "track.delete {id}", "Deletes a combat payload track point.", R"({"op":"track.delete","id":"<handle>"})", run_track_delete, true);
    add_op("track.move", "track.move {id, to}", "Moves a track point to position `to` along the track (0 = start).",
           R"({"op":"track.move","id":"<handle>","to":2})", run_track_move);
    add_op("backdrop.delete", "backdrop.delete {pieces:[{mesh_row, first_index}]}", "Deletes backdrop pieces (the backdrop tool's Delete); a bad piece lists the pieces.",
           R"({"op":"backdrop.delete","pieces":[{"mesh_row":3,"first_index":0}]})", run_backdrop_delete, true);
    add_op("backdrop.restore", "backdrop.restore {}", "Puts every deleted backdrop piece back.", R"({"op":"backdrop.restore"})", run_backdrop_restore);
    add_op("backdrop.hide", "backdrop.hide {pieces:[{mesh_row, first_index}], hidden}",
           "Hides (hidden:true) or shows backdrop pieces, as Hide piece / Show piece in Details: a hidden piece is not drawn or exported. "
           "One undo step; a bad piece lists the pieces.",
           R"({"op":"backdrop.hide","pieces":[{"mesh_row":3,"first_index":0}],"hidden":true})", run_backdrop_hide);
    add_op("tube.move_one", "tube.move_one {id, by:[x,y,z], turn?}",
           "Moves one object of a launch tube alone by `by` metres and `turn` degrees about world up (the tube section's Move selected "
           "object, for a tube that cannot move as one); no tubes record. launch_tube's position and yaw move the whole tube.",
           R"({"op":"tube.move_one","id":"<handle>","by":[0,0,1.5]})", run_tube_move_one);
    add_op("backdrop.material", "backdrop.material {piece, material}", "Draws a backdrop piece with a material key, or \"own\" for its own material.",
           R"({"op":"backdrop.material","piece":{"mesh_row":3,"first_index":0},"material":"0x1a2b"})", run_backdrop_material);
    add_op("material.convert", "material.convert {id|ids, material, scope?, glow?, drop_maps?}",
           "Converts a stock material the props draw to a standard one (the Materials window's Convert to standard); scope only_selected|everywhere.",
           R"({"op":"material.convert","id":"<handle>","material":"0x1a2b","scope":"only_selected"})", run_material_convert);
    add_op("material.swap_slot", "material.swap_slot {id|ids, slot, material, scope?}", "Draws a model's material slot with another material (Swap prop material).",
           R"({"op":"material.swap_slot","id":"<handle>","slot":0,"material":"0x1a2b"})", run_material_swap_slot);
    add_op("stock_script.set", "stock_script.set {asset, on}", "Switches one of the level's stock scripts off, or back on (the Level scripts panel).",
           R"({"op":"stock_script.set","asset":"0x1a2b","on":false})", run_stock_script_set);
    add_op("stock_script.replace", "stock_script.replace {asset, graph}", "Switches a stock script off and runs one of the map's own scripts on its object instead (Replace it with my script).",
           R"({"op":"stock_script.replace","asset":"0x1a2b","graph":"door"})", run_stock_script_replace);
    add_op("sound_zone.delete", "sound_zone.delete {zone}", "Deletes an echo area; the zones after it move up one index.", R"({"op":"sound_zone.delete","zone":0})", run_sound_zone_delete, true);
    add_op("model.lods", "model.lods {model, levels?}",
           "A model's detail levels. `model` is an own model's name, as catalog models lists it (every part of it changes), or a model key. \"auto\" makes simpler ones for far away, \"original\" puts the first ones back, a list of {to: metres, ratio: share of the triangles} sets them. "
           "Without `levels` it only reads them.",
           R"({"op":"model.lods","model":"crate","levels":"auto"})", run_model_lods);
    add_op("stock_graph.set", "stock_graph.set {asset, edits:[{kind, node, pin?, to?}]}",
           "Replaces a stock script's graph edits (rewire, bypass, disable_branch, delete_node) as the stock graph view writes them; [] removes them all.",
           R"({"op":"stock_graph.set","asset":"0x1a2b","edits":[{"kind":"bypass","node":"0x77"}]})", run_stock_graph_set);
    add_op("face.split", "face.split {id, faces:[[mesh_row, triangle]] | {box?, facing?, within_deg?, material?, seed?, spread?} | plane:{at, normal, keep?}, delete?, every_copy?, cut_collision?, caps?}",
           "Splits faces off a prop into a new object, or deletes them (the face tool). `plane` is Slice on a plane (world space): keep \"front\" "
           "(the arrow's side, the side `normal` points into) or \"back\"; the rest of the model is cut away, capped unless caps is false.", R"({"op":"face.split","id":"<handle>","faces":[[0,4],[0,5]]})", run_face_split, true);
    add_op("smoothing.add", "smoothing.add {kind?, at, half, rot?, preset?|custom?}", "Places a smoothing collision box or panel (the collision overlay); the result names its key.",
           R"({"op":"smoothing.add","kind":"panel","at":[0,1,4],"half":[2,1,0.05]})", run_smoothing_add);
    add_op("smoothing.box", "smoothing.box {key, at, half, rot?}", "Moves or resizes a smoothing collision shape.", R"({"op":"smoothing.box","key":"0x51","at":[0,1,4],"half":[2,1,0.1]})", run_smoothing_box);
    add_op("smoothing.filter", "smoothing.filter {key, preset?|custom?}", "Sets what a smoothing collision shape blocks.", R"({"op":"smoothing.filter","key":"0x51","preset":"disc_only"})", run_smoothing_filter);
    add_op("smoothing.delete", "smoothing.delete {key}", "Deletes a smoothing collision shape.", R"({"op":"smoothing.delete","key":"0x51"})", run_smoothing_delete, true);
    {
        OpDef host;
        host.name      = "level.host";
        host.signature = "level.host {host, replaces}";
        host.summary   = "Loads the map inside a stock host level, in place of its sub-level `replaces` (Level); \"\" for the map's own. A project setting: Undo does not revert it.";
        host.examples  = {R"({"op":"level.host","host":"mpl_lobby_b2","replaces":"mpl_lobby_b2_sub"})"};
        host.undoable  = false;
        host.batchable = false;
        host.run       = run_level_host;
        register_op(std::move(host));
    }
    return true;
}();

}  // namespace
}  // namespace echo::agent
