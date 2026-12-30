#include <ui/mover_path.hpp>
#include <ui/app_jobs.hpp>
#include <ui/duplicate_asset.hpp>
#include <ui/game_names.hpp>
#include <ui/gated_insert.hpp>
#include <ui/id_name_snapshot.hpp>
#include <ui/material_library.hpp>
#include <ui/preflight.hpp>
#include <ui/session.hpp>
#include <ui/object_names.hpp>
#include <echo/persistence/minted_name.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/material_convert_rows.hpp>
#include <echo/codecs/material_family.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/physics.hpp>
#include <echo/document-model/platform_points.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/importers/model_import.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/project.hpp>
#include <echo/scripting/graph_commands.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <utility>
#include <variant>

namespace echo::ui {
namespace {

constexpr u64 kPlatformComponentType = 0xE2821AC0E8DC978Cull;   // PlatformComponent, EnablePlatformNode's `type`

CsNameHash platform_system() {
    static const CsNameHash kPlatform = codecs::system_of_type("CPlatformCRWin10");
    return kPlatform;
}

f32 distance(Vec3 a, Vec3 b) {
    const f32 x = b.x - a.x, y = b.y - a.y, z = b.z - a.z;
    return std::sqrt(x * x + y * y + z * z);
}

bool near(Vec3 a, Vec3 b) { return distance(a, b) < 1e-3f; }

Status refusal(std::string code, std::string message) {
    return Status(std::vector{Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
}

Status status_of(std::span<const Diagnostic> diags) { return Status(std::vector<Diagnostic>(diags.begin(), diags.end())); }

f32 leg_length(const PathPlan& plan, std::size_t leg) {
    return distance(plan.points[leg], plan.points[(leg + 1) % plan.points.size()]);
}

const model::FieldValue* field_of(const model::ComponentInstance& row, std::string_view name) {
    const std::optional<FieldId> id = model::physics::field_id("CPlatformCRWin10", name);
    if (!id) return nullptr;
    const auto at = std::ranges::find(row.fields, *id, &std::pair<FieldId, model::FieldValue>::first);
    return at != row.fields.end() ? &at->second : nullptr;
}

// The object's leg rows in travel order: path_1, path_2, ... up to the first one missing.
std::vector<const model::ComponentInstance*> leg_rows(const model::Actor& a) {
    std::vector<const model::ComponentInstance*> rows;
    for (std::size_t k = 1; k <= 2 * (kPathMaxPoints - 1); ++k) {
        const model::ComponentInstance* row = model::find_component(a, platform_system(), path_leg_name(k));
        if (row == nullptr) break;
        rows.push_back(row);
    }
    return rows;
}

const script::GraphNode* enabling(const script::AuthoredGraph& g, Symbol64 row) {
    const auto at = std::ranges::find_if(g.nodes, [&](const script::GraphNode& n) {
        if (n.type != "EnablePlatformNode") return false;
        const auto component = n.literals.find("component");
        const auto enable    = n.literals.find("enable");
        return component != n.literals.end() && component->second.bits == static_cast<u64>(row) && enable != n.literals.end() &&
               enable->second.bits != 0;
    });
    return at != g.nodes.end() ? &*at : nullptr;
}

// Every object the graph names is `actor`: a mover graph this object owns alone.
bool moves_only(const model::Document& doc, const script::AuthoredGraph& g, ActorId actor) {
    return std::ranges::all_of(g.nodes, [&](const script::GraphNode& n) {
        return std::ranges::all_of(n.literals, [&](const auto& port) {
            const script::Literal& lit = port.second;
            if (lit.type != script::PinType::Actor || lit.game_none || lit.external || lit.bits == 0 || lit.bits == script::kMissingActor) return true;
            const model::Actor* target = script::referenced_actor(doc, lit);
            return target != nullptr && target->id == actor;
        });
    });
}

}  // namespace

Symbol64 path_leg_name(std::size_t k) { return rad_hash("platformcomponent_path_" + std::to_string(k)); }

std::size_t path_leg_count(const PathPlan& plan) {
    if (plan.points.size() < 2) return 0;
    return plan.points.size() - 1 + (plan.loop == PathLoop::Loop ? 1 : 0);
}

void fit_leg_times(PathPlan& plan) {
    const std::size_t legs  = path_leg_count(plan);
    const std::size_t known = std::min(legs, plan.seconds.size());
    f32 metres = 0.0f, seconds = 0.0f;
    for (std::size_t i = 0; i < known; ++i) {
        metres += leg_length(plan, i);
        seconds += plan.seconds[i];
    }
    const f32 speed = metres > 0.0f && seconds > 0.0f ? metres / seconds : 0.0f;
    plan.seconds.resize(legs, 0.0f);
    for (std::size_t i = known; i < legs; ++i) {
        plan.seconds[i] = speed > 0.0f ? std::clamp(leg_length(plan, i) / speed, kPathMinSeconds, kPathMaxSeconds) : 2.0f;
    }
}

std::size_t merge_close_points(PathPlan& plan) {
    std::size_t dropped = 0;
    for (std::size_t i = 1; i < plan.points.size();) {
        if (distance(plan.points[i - 1], plan.points[i]) >= kPathMinLeg) {
            ++i;
            continue;
        }
        plan.points.erase(plan.points.begin() + static_cast<std::ptrdiff_t>(i));
        if (i - 1 < plan.seconds.size()) plan.seconds.erase(plan.seconds.begin() + static_cast<std::ptrdiff_t>(i - 1));
        ++dropped;
    }
    // A Loop's last point on its first: the closing leg would be empty, so the leg into that point closes it.
    if (plan.loop == PathLoop::Loop && plan.points.size() > 2 && distance(plan.points.back(), plan.points.front()) < kPathMinLeg) {
        if (plan.seconds.size() == plan.points.size()) plan.seconds.pop_back();
        plan.points.pop_back();
        ++dropped;
    }
    return dropped;
}

Status path_legs(const PathPlan& plan, std::vector<PathLeg>& out) {
    out.clear();
    const std::size_t n = plan.points.size();
    if (n < 2) return refusal("UI.PATH.TOO_FEW", "A path needs at least 2 points: where the object rests and one more.");
    if (n > kPathMaxPoints) return refusal("UI.PATH.TOO_MANY", "A path holds at most " + std::to_string(kPathMaxPoints) + " points.");
    for (const Vec3& p : plan.points) {
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) return refusal("UI.PATH.ARGS", "Every point needs finite x, y and z.");
    }
    const std::size_t legs = path_leg_count(plan);
    if (plan.seconds.size() != legs) {
        return refusal("UI.PATH.ARGS", "This path needs one time per leg: " + std::to_string(legs) + ", not " + std::to_string(plan.seconds.size()) + ".");
    }
    for (const f32 t : plan.seconds) {
        if (!std::isfinite(t) || t < kPathMinSeconds || t > kPathMaxSeconds) return refusal("UI.PATH.TIME", "Each leg takes 0.1 to 600 seconds.");
    }
    for (std::size_t i = 0; i < legs; ++i) {
        const std::size_t next = (i + 1) % n;
        if (leg_length(plan, i) < kPathMinLeg) {
            return refusal("UI.PATH.SHORT_LEG", "Points " + std::to_string(i + 1) + " and " + std::to_string(next + 1) +
                                                    " are in the same place: remove one.");
        }
        out.push_back({{}, plan.points[i], plan.points[next], plan.seconds[i]});
    }
    if (plan.loop == PathLoop::BackAndForth) {
        for (std::size_t i = n - 1; i-- > 0;) out.push_back({{}, plan.points[i + 1], plan.points[i], plan.seconds[i]});
    }
    for (std::size_t k = 0; k < out.size(); ++k) out[k].name = path_leg_name(k + 1);
    return {};
}

// Begun at most this late, a round goes on at once: the spare time makes it up, a wait would last nearly a round.
static f32 most_late(f32 round) { return std::max(0.5f, 0.1f * round); }

f32 path_slack(PathLoop loop, std::size_t legs, f32 travel) {
    if (loop == PathLoop::Once || travel > kPathMaxClocked) return 0.0f;
    const f32 slack = std::max(0.1f, static_cast<f32>(legs) / 72.0f);
    const f32 round = travel + static_cast<f32>(legs) * kPathLegGuard + slack;
    return round > most_late(round) ? slack : 0.0f;
}

script::AuthoredGraph path_graph(std::span<const PathLeg> legs, PathLoop loop, ActorId object, u64 start_event) {
    using script::PinType;
    const bool repeats = loop != PathLoop::Once;
    f32        travel = 0.0f;
    for (const PathLeg& leg : legs) travel += leg.seconds;
    const f32  slack = path_slack(loop, legs.size(), travel);
    const bool clocked = slack > 0.0f;
    const f32  round = travel + static_cast<f32>(legs.size()) * kPathLegGuard + slack;
    enum : u32 { kFirstLeg = 10, kClock = 100, kKeepClock, kReadClock, kTooLate, kWithinRound, kMustWait, kIfWait, kRest, kWaitRest };
    const u32 begin_round = clocked ? kKeepClock : kFirstLeg;
    const auto node = [](u32 id, std::string_view type, int x, int y) {
        script::GraphNode n;
        n.id = id, n.type = std::string(type), n.x = static_cast<float>(x), n.y = static_cast<float>(y);
        return n;
    };
    const auto literal = [](PinType type, u64 bits) {
        script::Literal l;
        l.type = type, l.bits = bits;
        return l;
    };
    script::AuthoredGraph g;
    g.variables.push_back({"path_running", script::VarKind::Flag});
    g.nodes.push_back(node(1, "OnEvent", 0, 0));
    g.nodes.back().literals["event"] = literal(PinType::Symbol, start_event);
    g.nodes.push_back(node(2, "Branch", 220, 0));
    g.nodes.push_back(node(3, "GetVariable", 100, 150));
    g.nodes.back().variable = "path_running";
    g.nodes.push_back(node(4, "SetVariable", 440, 0));
    g.nodes.back().literals["value"] = literal(PinType::Bool, 1);
    g.nodes.back().variable = "path_running";
    g.links = {{1, 0, 2}, {2, 1, 4}, {4, 0, begin_round}};
    for (std::size_t i = 0; i < legs.size(); ++i) {
        const u32 enable = static_cast<u32>(10 + 2 * i), delay = static_cast<u32>(11 + 2 * i);
        const int x = static_cast<int>(660 + 440 * i);
        script::GraphNode& platform = g.nodes.emplace_back(node(enable, "EnablePlatformNode", x, 0));
        platform.literals["actor"] = literal(PinType::Actor, static_cast<u32>(object));
        platform.literals["component"] = literal(PinType::Symbol, static_cast<u64>(legs[i].name));
        platform.literals["enable"] = literal(PinType::Bool, 1);
        platform.literals["gamespace"] = literal(PinType::Symbol, ~u64{0});
        platform.literals["type"] = literal(PinType::Symbol, kPlatformComponentType);
        const bool last = i + 1 == legs.size();
        if (last && !repeats) continue;
        const f32 wait = legs[i].seconds + (g_path_mutant == PathMutant::NoGuard ? 0.0f : kPathLegGuard);
        g.nodes.emplace_back(node(delay, "DelayNode", x + 220, 0)).literals["time"] = literal(PinType::Real, std::bit_cast<u32>(wait));
        g.links.push_back({enable, 0, delay});
        g.links.push_back({delay, 0, last ? begin_round : static_cast<u32>(12 + 2 * i)});
    }
    g.data.push_back({3, "value", 2, "condition"});
    if (clocked) {
        const auto real = [&](f32 v) { return literal(PinType::Real, std::bit_cast<u32>(v)); };
        g.variables.push_back({"path_clock", script::VarKind::Real});
        g.nodes.emplace_back(node(kClock, "R15NetServerTimeModExpression", 660, 300)).literals["seconds"] = real(round);
        g.nodes.emplace_back(node(kKeepClock, "SetVariable", 880, 300)).variable = "path_clock";
        g.nodes.emplace_back(node(kReadClock, "GetVariable", 880, 450)).variable = "path_clock";
        g.nodes.emplace_back(node(kTooLate, "GreaterNumber", 1100, 450)).literals["b"] = real(most_late(round));
        g.nodes.emplace_back(node(kWithinRound, "LessOrEqualNumber", 1100, 600)).literals["b"] = real(round);
        g.nodes.push_back(node(kMustWait, "And", 1320, 450));
        g.nodes.push_back(node(kIfWait, "Branch", 1540, 300));
        g.nodes.emplace_back(node(kRest, "SubtractNumbers", 1540, 450)).literals["a"] = real(round);
        g.nodes.push_back(node(kWaitRest, "DelayNode", 1760, 300));
        for (const script::ExecLink& link : {script::ExecLink{kKeepClock, 0, kIfWait}, {kIfWait, 0, kWaitRest}, {kIfWait, 1, kFirstLeg}, {kWaitRest, 0, kFirstLeg}})
            g.links.push_back(link);
        for (const script::DataLink& wire : {script::DataLink{kClock, "output", kKeepClock, "value"}, {kReadClock, "value", kTooLate, "a"},
                                             {kReadClock, "value", kWithinRound, "a"}, {kTooLate, "result", kMustWait, "a"},
                                             {kWithinRound, "result", kMustWait, "b"}, {kMustWait, "result", kIfWait, "condition"},
                                             {kReadClock, "value", kRest, "b"}, {kRest, "result", kWaitRest, "time"}})
            g.data.push_back(wire);
    }
    script::GraphComment& note = g.comments.emplace_back();
    note.id = 9, note.x = -20, note.y = -120, note.w = static_cast<float>(660 + 440 * legs.size()), note.h = 90;
    note.text = "Mover path (Make it move, Path): the start event runs the object's legs in turn, each a stock platform row, "
                "waiting each leg's time plus 0.05 s so one leg has stopped before the next starts. path_running ignores a "
                "second start." + std::string(repeats ? " The last wait leads back to the first leg, so it keeps going." : "") +
                (clocked ? " Each round waits for the match's clock (path_clock), so all players see it in the same place. Only a little late, or without a match, it goes on at once." : "");
    return g;
}

bool is_fixed_game_prop(const model::Document& doc, const model::Actor& actor) {
    return importers::static_model_of(actor) && !imported_static_model(doc, actor);
}

namespace {

std::vector<Diagnostic> no_copy(const std::string& name, const std::string& why) {
    return {Diagnostic{Severity::Blocking, "UI.PATH.NO_COPY", "\"" + name + "\" can't move, and no movable copy of it could be made: " + why, {}, {}}};
}

std::vector<u64> drawn_look(const EditorController& c, const model::Actor& prop) {
    std::vector<u64> look{importers::static_model_of(prop).value_or(0)};
    for (const EditorController::PropMaterialSlot& slot : c.prop_material_slots(prop.id)) look.push_back(slot.named);
    return look;
}

// The game's fixed models carry no way to be moved, so the copy is the same mesh as an import of the map's own, with
// the game's materials linked back to it. Runs inside the caller's BatchScope, which takes a refused copy back.
Result<ActorId> replace_by_movable_copy(EditorController& c, ActorId id, const std::string& label, MovableCopy& source) {
    const model::Actor* prop = model::find_actor(c.document(), id);
    const std::string   name = shown_object_name(*prop);
    const auto          refused = [&](const std::string& why) { return no_copy(name, why); };
    if (std::ranges::any_of(c.document().actors, [&](const model::Actor& a) { return a.parent == id; }))
        return refused("other objects are attached to it. Take them off it first.");
    const Result<importers::ImportedModel>& model = source.model();
    if (!model.has_value()) return std::vector<Diagnostic>(model.diagnostics().begin(), model.diagnostics().end());

    if (prop->parent) {
        Result<persist::AuthoredCommand> alone = persist::author_reparent(c.document(), std::span(&id, 1), ActorId{0});
        if (!alone.has_value()) return refused(alone.diagnostics().front().message);
        if (const Status s = c.submit_command(std::move(alone.value()), label); !s.ok()) return refused(s.diagnostics().front().message);
        prop = model::find_actor(c.document(), id);
    }
    const Transform                 at = prop->transform;
    const importers::ImportedModel& copy = model.value();
    const Status placed = c.place_imported_model(name, copy.parts, copy.part_bounds, at, {copy.textures, copy.materials, copy.part_submesh_materials});
    if (!placed.ok()) return refused(placed.diagnostics().front().message);
    for (const Diagnostic& d : placed.diagnostics())
        if (d.code == "UI.IMPORT.RELINK") return refused(d.message);   // it would stand there without its pictures
    const ActorId made = c.selection().actors().front();
    if (const Status s = c.make_movable(made, label); !s.ok()) return refused(s.diagnostics().front().message);
    if (const Status s = c.delete_actors(std::span(&id, 1)); !s.ok()) return refused(s.diagnostics().front().message);
    if (const Status s = c.name_added_actor(made, name); !s.ok()) return refused(s.diagnostics().front().message);
    c.select(std::span(&made, 1), SelectMode::Replace);
    return made;
}

}  // namespace

MovableCopy::MovableCopy(const EditorController& c, ActorId prop) : prop_(prop) {
    const model::Actor* actor = model::find_actor(c.document(), prop);
    if (actor == nullptr) {
        model_.emplace(no_copy("The object", "it is no longer in the level."));
        return;
    }
    name_ = shown_object_name(*actor);
    look_ = drawn_look(c, *actor);
    std::error_code             ec;
    const std::filesystem::path file = std::filesystem::temp_directory_path(ec) /
                                       ("echo_movable_copy_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".glb");
    // Without the pictures: they are the game's own, and the copy draws the game's materials.
    if (const Status written = c.export_mesh_file(std::span(&prop, 1), {.maps = false}, file, {}); !written.ok()) {
        model_.emplace(no_copy(name_, written.diagnostics().front().message));
        return;
    }
    reading_ = app_async([file, doc_names = snapshot_id_names(c.document(), c.session().names()), game_names = game_name_source(c.session().names_shared())] {
        const foundation::ScopedIdNamer  namer(doc_names, game_names);
        // Its first call fills the table of every game shader's controls, which placing the copy asks.
        if (const auto families = codecs::material_families(); !families.empty()) (void)codecs::row_glows(families[0].shaderset, families[0].element);
        Result<importers::ImportedModel> read = importers::import_model({.file = file});
        std::error_code                  gone;
        std::filesystem::remove(file, gone);
        return read;
    });
}

bool MovableCopy::ready(const EditorController& c) {
    if (model_) return true;
    const bool indexed = stock_index_ready(c.session().corpus());   // its materials are marked with the files they come from
    if (!indexed || reading_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
    // Placing the copy reads the game's shaders and materials. The first read takes a while, so each gets a frame here.
    switch (warmed_++) {
        case 0: {
            const ShadersetBytes shaders = [&c](u64 shaderset, std::vector<u8>& out) { return c.shaderset_bytes(shaderset, out); };
            (void)stock_materials(c.document(), shaders, c.stock_file_reader());
            return false;
        }
        case 1: (void)c.level_materials(); return false;
        default: warmed_ = 2; return true;
    }
}

bool MovableCopy::fits(const EditorController& c) const {
    const model::Actor* actor = model::find_actor(c.document(), prop_);
    return actor != nullptr && drawn_look(c, *actor) == look_;
}

const Result<importers::ImportedModel>& MovableCopy::model() {
    if (!reading_.valid()) return *model_;
    Result<importers::ImportedModel> read = reading_.get();
    foundation::fill_names(read);
    if (!read.has_value()) model_.emplace(no_copy(name_, read.diagnostics().front().message));
    else if (read.value().parts.size() != 1) model_.emplace(no_copy(name_, "its model is too large."));
    else model_.emplace(std::move(read));
    return *model_;
}

Vec3 path_position(const PathPlan& plan, f32 seconds) {
    const std::size_t legs = std::min(path_leg_count(plan), plan.seconds.size());
    if (legs == 0) return plan.points.empty() ? Vec3{} : plan.points.front();
    f32 travel = 0.0f;
    for (std::size_t i = 0; i < legs; ++i) travel += plan.seconds[i];
    const f32 there = travel + static_cast<f32>(legs) * kPathLegGuard;
    if (plan.loop != PathLoop::Once) {
        const int trips = plan.loop == PathLoop::BackAndForth ? 2 : 1;
        seconds = std::fmod(seconds, static_cast<f32>(trips) * there + path_slack(plan.loop, trips * legs, static_cast<f32>(trips) * travel));
    }
    // The way back stops first and then travels, so its mirrored time puts each pause at the leg's end again.
    const bool back = plan.loop == PathLoop::BackAndForth && seconds > there;
    f32        left = back ? 2.0f * there - seconds : seconds;
    for (std::size_t i = 0; i < legs; ++i) {
        const Vec3 a = plan.points[i], b = plan.points[(i + 1) % plan.points.size()];
        if (left < plan.seconds[i] + kPathLegGuard) {
            const f32 t = std::clamp((back ? left - kPathLegGuard : left) / plan.seconds[i], 0.0f, 1.0f);
            return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t};
        }
        left -= plan.seconds[i] + kPathLegGuard;
    }
    return plan.points[legs % plan.points.size()];
}

Status make_path_mover(EditorController& c, const script::EventRegistry& events, ActorId id, PathPlan plan, std::string label, ActorId* moved,
                       MovableCopy* copy) {
    if (!c.session().is_open()) return refusal("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const model::Actor* actor = model::find_actor(c.document(), id);
    if (actor == nullptr) return refusal("UI.EDIT.NO_ACTOR", "The object to move is no longer in the level.");
    const std::size_t merged = merge_close_points(plan);
    std::vector<PathLeg> legs;
    if (Status bad = path_legs(plan, legs); !bad.ok()) return bad;
    if (plan.start_on != 0 && events.find(plan.start_on) == nullptr) {
        return refusal("UI.PATH.EVENT", foundation::id_name(plan.start_on, foundation::IdKind::Event) + " is no event the game or this level knows: pick one from the list.");
    }
    const std::shared_ptr<script::GraphStore>& store = c.session().graphs();
    if (store == nullptr) return refusal("UI.MOVER.DRIVE", "The level has no script graphs to add the path's graph to.");
    const std::string map = c.session().export_map_name();

    BatchScope batch(c, label, false);
    batch.publish_once();
    const bool copied = is_fixed_game_prop(c.document(), *actor);
    if (copied) {
        std::optional<MovableCopy> own;
        if (copy == nullptr || copy->prop() != id || !copy->fits(c)) copy = &own.emplace(c, id);
        const Result<ActorId> made = replace_by_movable_copy(c, id, label, *copy);
        if (!made.ok()) return status_of(made.diagnostics());
        id    = made.value();
        actor = model::find_actor(c.document(), id);
    }

    // The object's own mover graphs: its path graph is edited in place, any other (a Slide's) goes.
    std::string              old_path_graph;
    std::vector<std::string> retired;
    for (const MoverDriver& d : mover_drivers(c.document(), *store, map, id)) {
        if (d.body == nullptr) continue;
        if (!moves_only(c.document(), *d.body, id)) {
            return refusal("UI.PATH.SHARED_DRIVER", "Script graph '" + d.graph + "' also moves other objects. Take \"" + shown_object_name(*actor) +
                                                        "\" out of it first (Scripts), then make the path.");
        }
        if (old_path_graph.empty() && enabling(*d.body, path_leg_name(1)) != nullptr) old_path_graph = d.graph;
        else retired.push_back(d.graph);
    }
    if (g_path_mutant == PathMutant::KeepOldGraph) retired.clear();

    script::AuthoredGraph body = path_graph(legs, plan.loop, id, plan.start_on != 0 ? plan.start_on : kRoundStartEvent);
    std::vector<PlatformLeg> rows;
    rows.reserve(legs.size());
    for (const PathLeg& leg : legs) rows.push_back({leg.name, leg.begin, leg.end, distance(leg.begin, leg.end) / leg.seconds});
    if (g_path_mutant == PathMutant::DropLegs) rows.resize(1);
    std::vector<Symbol64> drop{kMoverOpen, kMoverClose};
    for (std::size_t k = rows.size() + 1, held = leg_rows(*actor).size(); k <= held; ++k) drop.push_back(path_leg_name(k));

    if (Status s = c.set_platform_legs(id, rows, drop, label); !s.ok()) return s;
    for (const std::string& name : retired) {
        for (const script::Attached& row : script::attached_scripts(c.document(), *store, map)) {
            if (!row.graph || *row.graph != name) continue;
            auto detach = script::ScriptAttachCommand::make(c.document(), row.actor, script::ScriptAttachCommand::Direction::Detach, map, name);
            if (!detach.has_value()) return status_of(detach.diagnostics());
            if (Status s = c.submit_command({std::move(detach.value()), persist::JournaledCommand{"script.attach", {}}}, label); !s.ok()) return s;
        }
        persist::AuthoredCommand gone{std::make_unique<script::GraphEditCommand>(store, name, store->get(name), nullptr, label),
                                      persist::JournaledCommand{std::string(kGraphEditKind), {}}};
        if (Status s = c.submit_command(std::move(gone), label); !s.ok()) return s;
    }
    if (!old_path_graph.empty()) {
        persist::AuthoredCommand edit{std::make_unique<script::GraphEditCommand>(store, old_path_graph, store->get(old_path_graph),
                                                                                 std::make_shared<const script::AuthoredGraph>(std::move(body)), label),
                                      persist::JournaledCommand{std::string(kGraphEditKind), {}}};
        if (Status s = c.submit_command(std::move(edit), label); !s.ok()) return s;
    } else {
        const model::Actor* now = model::find_actor(c.document(), id);
        if (now == nullptr) return refusal("UI.EDIT.NO_ACTOR", "The object to move is no longer in the level.");
        const Result<std::string> made = detail::store_driver_graph(c, *now, std::move(body), label);
        if (!made.ok()) return status_of(made.diagnostics());
    }
    batch.commit();
    if (moved != nullptr) *moved = id;
    Status out;
    if (copied) {
        out.add({Severity::Info, "UI.PATH.MOVABLE_COPY",
                 "The game can't move \"" + shown_object_name(*model::find_actor(c.document(), id)) + "\", so a movable copy of it took its place.", {}, {}});
    }
    if (merged > 0) {
        out.add({Severity::Info, "UI.PATH.MERGED",
                 std::to_string(merged) + (merged == 1 ? " point was" : " points were") + " in the same place as the point before and merged.", {}, {}});
    }
    return out;
}

std::optional<PathShape> path_shape(const model::Document& doc, const script::GraphStore* store, std::string_view map, const model::Actor& actor) {
    const std::vector<const model::ComponentInstance*> rows = leg_rows(actor);
    if (rows.empty()) return std::nullopt;
    PathShape            shape;
    std::vector<PathLeg> legs;
    for (std::size_t k = 0; k < rows.size(); ++k) {
        const model::FieldValue* begin = field_of(*rows[k], "update.beginpoint");
        const model::FieldValue* end   = field_of(*rows[k], "update.endpoint");
        const model::FieldValue* speed = field_of(*rows[k], "init.speed");
        const Vec3* from = begin != nullptr ? std::get_if<Vec3>(&begin->v) : nullptr;
        const Vec3* to   = end != nullptr ? std::get_if<Vec3>(&end->v) : nullptr;
        const f32*  rate = speed != nullptr ? std::get_if<f32>(&speed->v) : nullptr;
        if (from == nullptr || to == nullptr || rate == nullptr || !(*rate > 0.0f)) return std::nullopt;
        legs.push_back({rows[k]->instance_name, *from, *to, distance(*from, *to) / *rate});
        shape.rows.push_back(rows[k]->instance_name);
    }
    std::optional<bool> repeats;
    u64                 start = 0;
    if (store != nullptr) {
        for (const MoverDriver& d : mover_drivers(doc, *store, map, actor.id)) {
            const script::GraphNode* first = d.body != nullptr ? enabling(*d.body, path_leg_name(1)) : nullptr;
            if (first == nullptr) continue;
            shape.graph = d.graph;
            repeats = std::ranges::any_of(d.body->links, [&](const script::ExecLink& link) {
                const script::GraphNode* from = link.to == first->id ? d.body->node(link.from) : nullptr;
                return from != nullptr && from->type == "DelayNode";
            });
            for (const script::GraphNode& n : d.body->nodes) {
                const auto event = n.literals.find("event");
                if (n.type == "OnEvent" && event != n.literals.end()) {
                    start = event->second.bits;
                    break;
                }
            }
            break;
        }
    }
    const std::size_t r = legs.size();
    const auto mirrored = [&] {
        if (r % 2 != 0) return false;
        for (std::size_t j = 0; j < r / 2; ++j) {
            const PathLeg& back = legs[r / 2 + j];
            const PathLeg& out  = legs[r / 2 - 1 - j];
            if (!near(back.begin, out.end) || !near(back.end, out.begin) || std::fabs(back.seconds - out.seconds) > 1e-3f) return false;
        }
        return true;
    };
    const bool closed = r >= 2 && near(legs.back().end, legs.front().begin);
    PathLoop   loop   = mirrored() ? PathLoop::BackAndForth : closed ? PathLoop::Loop : PathLoop::Once;
    if (repeats && !*repeats) loop = PathLoop::Once;
    if (repeats && *repeats && loop == PathLoop::Once) loop = PathLoop::Loop;
    const std::size_t forward = loop == PathLoop::BackAndForth ? r / 2 : loop == PathLoop::Loop ? r - 1 : r;
    shape.plan.loop = loop;
    shape.plan.points.push_back(legs.front().begin);
    for (std::size_t i = 0; i < forward; ++i) shape.plan.points.push_back(legs[i].end);
    for (std::size_t i = 0; i < (loop == PathLoop::Loop ? r : forward); ++i) shape.plan.seconds.push_back(legs[i].seconds);
    shape.plan.start_on = start == kRoundStartEvent ? 0 : start;
    return shape;
}

bool is_path_mover(const model::Actor& a) { return model::find_component(a, platform_system(), path_leg_name(1)) != nullptr; }

bool is_path_leg(Symbol64 row_name) {
    static const std::array<Symbol64, 2 * (kPathMaxPoints - 1)> legs = [] {
        std::array<Symbol64, 2 * (kPathMaxPoints - 1)> out{};
        for (std::size_t k = 0; k < out.size(); ++k) out[k] = path_leg_name(k + 1);
        return out;
    }();
    return std::ranges::find(legs, row_name) != legs.end();
}

namespace {

Quat unit_quat(Quat q) {
    const f32 length = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (length < 1e-6f) return Quat{};
    return Quat{q.x / length, q.y / length, q.z / length, q.w / length};
}

Vec3 cross3(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }

Vec3 turn_by(Quat q, Vec3 v) {
    const Vec3 u{q.x, q.y, q.z};
    const Vec3 c = cross3(u, v);
    const Vec3 t{2.f * c.x, 2.f * c.y, 2.f * c.z};
    const Vec3 d = cross3(u, t);
    return {v.x + q.w * t.x + d.x, v.y + q.w * t.y + d.y, v.z + q.w * t.z + d.z};
}

bool same_quat(Quat a, Quat b) { return a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w; }

}  // namespace

Vec3 follow_point(const Transform& before, const Transform& after, Vec3 point) {
    const Vec3 offset{point.x - before.pos.x, point.y - before.pos.y, point.z - before.pos.z};
    if (g_path_mutant == PathMutant::WorldPoints) return {after.pos.x + offset.x, after.pos.y + offset.y, after.pos.z + offset.z};
    const Quat from = unit_quat(before.rot);
    const Vec3 local = turn_by(Quat{-from.x, -from.y, -from.z, from.w}, offset);
    const Vec3 turned = turn_by(unit_quat(after.rot), local);
    return {after.pos.x + turned.x, after.pos.y + turned.y, after.pos.z + turned.z};
}

std::vector<model::ComponentInstance> platform_rows_following(const model::Actor& a, const Transform& before, const Transform& after) {
    std::vector<model::ComponentInstance> moved;
    const bool still = before.pos.x == after.pos.x && before.pos.y == after.pos.y && before.pos.z == after.pos.z &&
                       same_quat(before.rot, after.rot);
    if (still) return moved;
    for (const model::ComponentInstance& row : a.components) {
        const model::PlatformPointFields* points = model::platform_point_fields_of(row.system);
        if (points == nullptr || (g_path_mutant == PathMutant::PathLegsOnly && !is_path_leg(row.instance_name))) continue;
        model::ComponentInstance next = row;
        for (auto& [field, value] : next.fields) {
            Vec3* v = field == points->begin || field == points->end ? std::get_if<Vec3>(&value.v) : nullptr;
            if (v != nullptr) *v = follow_point(before, after, *v);
        }
        moved.push_back(std::move(next));
    }
    return moved;
}

void row_point_edits(const model::Actor& a, std::span<const model::ComponentInstance> moved, std::string_view label,
                     std::vector<persist::AuthoredCommand>& out) {
    for (const model::ComponentInstance& next : moved) {
        const model::ComponentInstance* row = model::find_component(a, next.system, next.instance_name);
        if (row == nullptr || row->fields.size() != next.fields.size()) continue;
        for (std::size_t i = 0; i < next.fields.size(); ++i) {
            const auto& [field, value] = next.fields[i];
            const model::FieldValue& previous = row->fields[i].second;
            const Vec3* from = std::get_if<Vec3>(&previous.v);
            const Vec3* to   = std::get_if<Vec3>(&value.v);
            if (from == nullptr || to == nullptr || (from->x == to->x && from->y == to->y && from->z == to->z)) continue;
            Result<persist::AuthoredCommand> cmd =
                persist::author_set_field(a.id, a.nodeid, next.system, next.instance_name, field, value, previous, std::string(label));
            if (cmd.has_value()) out.push_back(std::move(cmd.value()));
        }
    }
}

Status reaim_platform_rows(EditorController& c, std::span<const ActorId> ids, std::string label) {
    std::vector<persist::AuthoredCommand> parts;
    for (const ActorId id : ids) {
        const model::Actor* a = model::find_actor(c.document(), id);
        if (a == nullptr || g_path_mutant == PathMutant::NoReaim) continue;
        row_point_edits(*a, model::platform_rows_reaimed(*a, c.import_pose(static_cast<u64>(a->nodeid))), label, parts);
    }
    if (parts.empty()) {
        return Status(std::vector{Diagnostic{Severity::Info, "UI.MOVER.ALREADY_HERE",
                                             "Its moving parts already start where it stands, so nothing changed.", {}, {}}});
    }
    Result<persist::AuthoredCommand> step = persist::author_compound(std::move(parts), label);
    if (!step.has_value()) return Status(std::vector<Diagnostic>(step.diagnostics().begin(), step.diagnostics().end()));
    return c.submit_command(std::move(step.value()), std::move(label));
}

}  // namespace echo::ui
