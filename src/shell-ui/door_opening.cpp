#include <ui/door_opening.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <unordered_set>

#include <echo/document-model/document.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/persistence/project.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/graph_starters.hpp>
#include <ui/blockout.hpp>
#include <ui/controller.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/gated_insert.hpp>
#include <ui/handle_math.hpp>
#include <ui/object_links.hpp>
#include <ui/place_tools.hpp>
#include <ui/prefabs.hpp>
#include <ui/script_export.hpp>
#include <ui/session.hpp>
#include <ui/zone_actions.hpp>

namespace echo::ui {
namespace {

std::vector<Diagnostic> refuse(std::string why) { return {Diagnostic{Severity::Blocking, "UI.DOOR.OPENING", std::move(why), {}, {}}}; }

template <class Answer>
std::vector<Diagnostic> why(const Answer& answer) {
    return {answer.diagnostics().begin(), answer.diagnostics().end()};
}

script::StarterArg symbol_arg(std::string name, u64 bits) {
    script::StarterArg arg{std::move(name), {}};
    arg.value.type = script::PinType::Symbol;
    arg.value.bits = bits;
    return arg;
}

script::StarterArg real_arg(std::string name, f32 value) {
    script::StarterArg arg{std::move(name), {}};
    u32                bits{};
    std::memcpy(&bits, &value, sizeof bits);
    arg.value.type = script::PinType::Real;
    arg.value.bits = bits;
    return arg;
}

std::vector<MoverDriver> drivers_of(const EditorController& c, ActorId id) {
    const std::shared_ptr<script::GraphStore>& store = c.session().graphs();
    return store != nullptr ? mover_drivers(c.document(), *store, c.session().export_map_name(), id) : std::vector<MoverDriver>{};
}

// The script is `key`'s: it has the starter's steps and no others. One from before 0.3.1 lacks those that keep its state.
bool made_from(const script::AuthoredGraph& body, const script::Starter& starter) {
    std::size_t found = 0, state_found = 0;
    for (const script::GraphNode& step : starter.graph.nodes) {
        const bool keeps_state = std::ranges::find(starter.state_steps, step.id) != starter.state_steps.end();
        const auto mine = std::ranges::find(body.nodes, step.id, &script::GraphNode::id);
        if (mine == body.nodes.end() && keeps_state) continue;
        if (mine == body.nodes.end() || mine->type != step.type) return false;
        ++found;
        state_found += keeps_state ? 1 : 0;
    }
    return found == body.nodes.size() && (state_found == 0 || state_found == starter.state_steps.size());
}

u64 bits_of(const script::AuthoredGraph& body, const script::Starter& starter, std::string_view param) {
    const auto held = std::ranges::find(starter.params, param, &script::StarterParam::name);
    if (held == starter.params.end() || held->targets.empty()) return 0;
    const auto node = std::ranges::find(body.nodes, held->targets.front().node, &script::GraphNode::id);
    if (node == body.nodes.end()) return 0;
    const auto value = node->literals.find(held->targets.front().port);
    return value != node->literals.end() ? value->second.bits : 0;
}

f32 real_of(const script::AuthoredGraph& body, const script::Starter& starter, std::string_view param) {
    const u32 bits = static_cast<u32>(bits_of(body, starter, param));
    f32       value{};
    std::memcpy(&value, &bits, sizeof value);
    return value;
}

// The one script that moves the object, when it was made from this starter.
std::shared_ptr<const script::AuthoredGraph> body_from(const std::vector<MoverDriver>& drivers, const script::Starter* starter) {
    if (starter == nullptr || drivers.size() != 1 || drivers.front().body == nullptr || !made_from(*drivers.front().body, *starter)) return nullptr;
    return drivers.front().body;
}

const script::Starter* starter_named(std::string_view key) {
    const script::StarterLibrary* library = gamemode::mode_starter_library(nullptr);
    return library != nullptr ? library->find(key) : nullptr;
}

f32 metres_between(const Vec3& a, const Vec3& b) { return std::hypot(a.x - b.x, a.y - b.y, a.z - b.z); }

// The zones that send `event`, the nearest to `at` first: a copied zone sends its original's events until it gets its own.
std::vector<ActorId> zones_sending(const model::Document& doc, u64 event, const Vec3& at) {
    std::vector<const model::Actor*> found;
    for (const model::Actor& actor : doc.actors) {
        const std::vector<u64> sends = zones::zone_events(actor);
        if (event != 0 && std::ranges::find(sends, event) != sends.end()) found.push_back(&actor);
    }
    std::ranges::sort(found, {}, [&](const model::Actor* zone) { return metres_between(zone->transform.pos, at); });
    std::vector<ActorId> out;
    for (const model::Actor* zone : found) out.push_back(zone->id);
    return out;
}

Vec3 zone_scale(f32 distance) { return {distance / kTriggerVolumeHalf.x, distance / kTriggerVolumeHalf.y, distance / kTriggerVolumeHalf.z}; }

Status drop_scripts(EditorController& c, ActorId door, const std::string& label) {
    const std::shared_ptr<script::GraphStore>& store = c.session().graphs();
    const std::string                          map = c.session().export_map_name();
    for (const MoverDriver& driver : drivers_of(c, door)) {
        if (!only_moves(*driver.body, {static_cast<u64>(door)})) return Status(refuse("The script '" + driver.graph + "' does more than move this object. Change it in the script."));
        for (const script::Attached& on : script::attached_scripts(c.document(), *store, map)) {
            if (!on.graph || *on.graph != driver.graph) continue;
            auto detach = script::ScriptAttachCommand::make(c.document(), on.actor, script::ScriptAttachCommand::Direction::Detach, map, driver.graph, driver.body->instance);
            if (!detach.has_value()) return Status(why(detach));
            if (Status off = c.submit_command({std::move(detach.value()), persist::JournaledCommand{"script.attach", {}}}, label); !off.ok()) return off;
            break;
        }
        if (Status gone = c.submit_command({std::make_unique<script::GraphEditCommand>(store, driver.graph, driver.body, nullptr, label),
                                            persist::JournaledCommand{std::string(kGraphEditKind), {}}}, label); !gone.ok()) return gone;
    }
    return {};
}

// A door slides by about its own size, so half the way is its middle, wherever the model's own zero point is.
Vec3 door_middle(const Vec3& at, const model::Actor& door) {
    const std::optional<MoverShape> shape = mover_shape(door);
    const Vec3                      slide = shape ? shape->offset : Vec3{};
    return {at.x + slide.x / 2.f, at.y + slide.y / 2.f, at.z + slide.z / 2.f};
}

Result<ActorId> add_zone(EditorController& c, const model::Actor& door) {
    Trs at{};
    at.rot = door.transform.rot;
    at.pos = door_middle(door.transform.pos, door);
    const std::size_t before = c.document().actors.size();
    if (Status placed = c.add_trigger_volume(at); !placed.ok()) return why(placed);
    if (c.document().actors.size() == before) return refuse("The zone around the door was not placed.");
    return c.document().actors[before].id;
}

f32 zone_distance(const model::Actor& zone) { return zone.transform.scale.z * kTriggerVolumeHalf.z; }

// The zone was made for the door. One the maker placed elsewhere to open it stays where it is, whatever the door does.
bool stands_around(const model::Actor& zone, const Vec3& middle) {
    const Vec3 in = inspect::world_to_local(zone.transform, middle);
    return std::abs(in.x) <= kTriggerVolumeHalf.x && std::abs(in.y) <= kTriggerVolumeHalf.y && std::abs(in.z) <= kTriggerVolumeHalf.z;
}

bool names_object(const script::AuthoredGraph& graph, ActorId object, ActorNameHash nodeid) {
    bool found = false;
    visit_object_links(graph, [&](u64 id) { found = found || id == static_cast<u64>(object); });
    return found || std::ranges::any_of(graph.nodes, [&](const script::GraphNode& node) {
        return std::ranges::any_of(node.literals, [&](const auto& held) {
            return symbol_names_object(held.first, held.second.type) && held.second.bits == static_cast<u64>(nodeid);
        });
    });
}

Status resize_zone(EditorController& c, ActorId zone, f32 distance, const std::string& label) {
    const model::Actor& actor = *model::find_actor(c.document(), zone);
    Trs                 next = actor.transform;
    next.scale = zone_scale(distance);
    Result<persist::AuthoredCommand> sized = persist::author_set_transform(zone, actor.nodeid, next, actor.transform);
    if (!sized.has_value()) return Status(why(sized));
    return c.submit_command(std::move(sized.value()), label);
}

// `zone`: the one to use; none makes a new one. `fresh_events`: it still sends another zone's.
Status write_near(EditorController& c, ActorId door, const DoorOpening& want, std::optional<ActorId> zone, bool fresh_events, const std::string& label) {
    const MoverShape shape = *mover_shape(*model::find_actor(c.document(), door));
    const bool       make_zone = !zone;
    if (make_zone) {
        Result<ActorId> made = add_zone(c, *model::find_actor(c.document(), door));
        if (!made.has_value()) return Status(why(made));
        zone = made.value();
        fresh_events = true;
    }
    // A zone the maker shaped himself keeps its shape until another distance is asked for.
    if (make_zone || std::abs(zone_distance(*model::find_actor(c.document(), *zone)) - want.distance) > 1e-3f) {
        if (Status sized = resize_zone(c, *zone, want.distance, label); !sized.ok()) return sized;
    }
    if (fresh_events) {
        if (Status own = zones::give_fresh_events(c, *zone, label); !own.ok()) return own;
    }
    const std::vector<u64> events = zones::zone_events(*model::find_actor(c.document(), *zone));
    if (events.size() != 2) return Status(refuse("The door's zone can't tell when a player comes or goes."));

    const script::StarterLibrary* library = gamemode::mode_starter_library(nullptr);
    const script::NodeCatalog*    catalog = script_catalog();
    if (library == nullptr || catalog == nullptr) return Status(refuse("This editor has no scripts for doors."));
    const Result<std::vector<script::StarterArg>> args = near_door_args(c, events[0], events[1], want.stays_open, shape.duration);
    if (!args.has_value()) return Status(why(args));
    const Result<std::string> made = detail::add_driver_graph(c, *library, *catalog, kNearDoor, *model::find_actor(c.document(), door), args.value(), label);
    return made.has_value() ? Status{} : Status(why(made));
}

Status write_on_events(EditorController& c, const script::EventRegistry& events, ActorId door, const DoorOpening& want, const std::string& label) {
    const bool round = want.opens == DoorOpens::RoundStart;
    std::vector<script::StarterArg> args;
    if (round) args.push_back(real_arg("open_after", std::max(want.wait, 0.1f)));
    else args.push_back(real_arg("auto_close", want.stays_open));
    for (const auto& [name, picked, usual] : {std::tuple{"open_on", round ? 0 : want.open_on, "nevt_round_start"},
                                              std::tuple{"close_on", round ? 0 : want.close_on, "nevt_round_restart"},
                                              std::tuple{"also_close_on", u64{0}, "nevt_round_reset"}}) {
        const std::optional<u64> event = picked != 0 ? std::optional(picked) : parse_event_arg(usual, events);
        if (!event) return Status(refuse(std::string("This map has no ") + usual + " event."));
        args.push_back(symbol_arg(name, *event));
    }
    script::StarterArg passable{"collision_off_while_open", {}};
    passable.value.type = script::PinType::Bool;   // 0 is the starter's "on": the body is switched off
    args.push_back(passable);

    const script::StarterLibrary* library = gamemode::mode_starter_library(nullptr);
    const script::NodeCatalog*    catalog = script_catalog();
    if (library == nullptr || catalog == nullptr) return Status(refuse("This editor has no scripts for doors."));
    const Result<std::string> made = detail::add_driver_graph(c, *library, *catalog, round ? "door_timed" : "door_stock",
                                                              *model::find_actor(c.document(), door), args, label);
    return made.has_value() ? Status{} : Status(why(made));
}

}  // namespace

Result<std::vector<script::StarterArg>> near_door_args(const EditorController& c, u64 enter, u64 exit, f32 stays_open, f32 slide_time) {
    std::vector<script::StarterArg> args{symbol_arg("enter", enter), symbol_arg("exit", exit), real_arg("stays_open", stays_open), real_arg("slide_time", slide_time)};
    for (const auto& [param, name] : {std::pair{"shared_flag", "door_flag_" + std::to_string(enter)}, std::pair{"server_flag", std::string("server_runs_doors")}}) {
        const Result<keys::MapScopedKey> flag = keys::map_scoped(c.session().export_map_name(), name);
        if (!flag.has_value()) return why(flag);
        args.push_back(symbol_arg(param, static_cast<u64>(flag.value().hash)));
    }
    return args;
}

NearStep near_step(const script::AuthoredGraph& graph, u32 node) {
    const script::Starter* near = starter_named(kNearDoor);
    if (near == nullptr || !made_from(graph, *near)) return NearStep::None;
    for (const auto& [param, step] : {std::pair{"enter", NearStep::Comes}, std::pair{"exit", NearStep::Goes}}) {
        const auto held = std::ranges::find(near->params, param, &script::StarterParam::name);
        if (held != near->params.end() && !held->targets.empty() && held->targets.front().node == node) return step;
    }
    return NearStep::None;
}

std::optional<ActorId> door_zone(const EditorController& c, ActorId door) {
    const model::Actor* actor = model::find_actor(c.document(), door);
    if (actor == nullptr || !is_mover(*actor)) return std::nullopt;
    const script::Starter* near = starter_named(kNearDoor);
    const auto             body = body_from(drivers_of(c, door), near);
    if (body == nullptr) return std::nullopt;
    const std::vector<ActorId> zones = zones_sending(c.document(), bits_of(*body, *near, "enter"), actor->transform.pos);
    return zones.empty() ? std::nullopt : std::optional(zones.front());
}

std::optional<ActorId> zone_only_for(const EditorController& c, ActorId door, std::span<const ActorId> going) {
    const std::optional<ActorId> zone = door_zone(c, door);
    if (!zone) return std::nullopt;
    const model::Actor& slides = *model::find_actor(c.document(), door);
    const model::Actor& around = *model::find_actor(c.document(), *zone);
    if (!stands_around(around, door_middle(slides.transform.pos, slides))) return std::nullopt;

    const script::GraphStore& store = *c.session().graphs();
    std::unordered_set<u64>   objects{static_cast<u64>(door)};
    for (const ActorId id : going) objects.insert(static_cast<u64>(id));
    for (const zones::When when : {zones::When::Enter, zones::When::Leave}) {
        for (const zones::Wired& does : zones::wired_actions(c, *zone, when)) {
            const auto graph = store.get(does.graph);
            if (graph == nullptr || !only_moves(*graph, objects)) return std::nullopt;
        }
    }
    // A script can also ask the zone itself, "How many players are in a zone".
    for (const script::Attached& on : script::attached_scripts(c.document(), store, c.session().export_map_name())) {
        const auto graph = on.graph ? store.get(*on.graph) : nullptr;
        if (graph != nullptr && names_object(*graph, *zone, around.nodeid)) return std::nullopt;
    }
    return zone;
}

void door_zones_follow(const EditorController& c, std::span<const inspect::ActorMove> moves, std::vector<persist::AuthoredCommand>& extra) {
    for (const inspect::ActorMove& move : moves) {
        const std::optional<ActorId> id = door_zone(c, move.id);
        if (!id || std::ranges::find(moves, *id, &inspect::ActorMove::id) != moves.end()) continue;
        const model::Actor& zone = *model::find_actor(c.document(), *id);
        if (!stands_around(zone, door_middle(move.before.pos, *model::find_actor(c.document(), move.id)))) continue;
        const Quat&        was = move.before.rot;
        Trs                 next = zone.transform;
        next.pos = inspect::local_to_world(move.after, inspect::world_to_local(move.before, zone.transform.pos));
        next.rot = inspect::quat_mul(inspect::quat_mul(move.after.rot, Quat{-was.x, -was.y, -was.z, was.w}), zone.transform.rot);
        if (Result<persist::AuthoredCommand> moved = persist::author_set_transform(*id, zone.nodeid, next, zone.transform); moved.has_value()) extra.push_back(std::move(moved.value()));
    }
}

std::optional<DoorOpening> door_opening(const EditorController& c, ActorId door) {
    const model::Actor* actor = model::find_actor(c.document(), door);
    if (actor == nullptr || !mover_shape(*actor)) return std::nullopt;
    const std::vector<MoverDriver> drivers = drivers_of(c, door);
    DoorOpening                    out;
    if (const script::Starter* near = starter_named(kNearDoor); const auto body = body_from(drivers, near)) {
        out.stays_open = real_of(*body, *near, "stays_open");
        out.zone = door_zone(c, door);
        if (out.zone) out.distance = zone_distance(*model::find_actor(c.document(), *out.zone));
        // Several zones open it: this describes only one, so its script is shown instead.
        const bool one_zone = std::ranges::all_of(body->nodes, [](const script::GraphNode& node) { return node.type != script::kOnEventType || script::event_count(node) == 1; });
        return one_zone ? std::optional(out) : std::nullopt;
    }
    if (const script::Starter* timed = starter_named("door_timed"); const auto body = body_from(drivers, timed)) {
        out.opens = DoorOpens::RoundStart;
        out.wait = real_of(*body, *timed, "open_after");
        if (bits_of(*body, *timed, "open_on") != static_cast<u64>(rad_hash("nevt_round_start"))) return std::nullopt;
        return out;
    }
    if (const script::Starter* stock = starter_named("door_stock"); const auto body = body_from(drivers, stock)) {
        out.opens = DoorOpens::ByObject;
        out.stays_open = real_of(*body, *stock, "auto_close");
        out.open_on = bits_of(*body, *stock, "open_on");
        out.close_on = bits_of(*body, *stock, "close_on");
        return out;
    }
    return std::nullopt;
}

Status write_door_opening(EditorController& c, const script::EventRegistry& events, ActorId door, const DoorOpening& want, const std::string& label) {
    const model::Actor* actor = model::find_actor(c.document(), door);
    if (actor == nullptr) return Status(refuse("That object is gone."));
    if (!mover_shape(*actor)) return Status(refuse("This object doesn't slide yet. Make it a door first."));
    const auto in_range = [](f32 v, f32 low, f32 high) { return std::isfinite(v) && v >= low && v <= high; };
    if (!in_range(want.distance, 0.5f, 100.f) || !in_range(want.stays_open, 0.f, 3600.f) || !in_range(want.wait, 0.f, 3600.f))
        return Status(refuse("Give a distance from 0.5 to 100 m, and times from 0 to 3600 s."));

    const std::optional<ActorId> zone = door_zone(c, door), left_over = zone_only_for(c, door);
    if (Status dropped = drop_scripts(c, door, label); !dropped.ok()) return dropped;
    if (want.opens == DoorOpens::Near) return write_near(c, door, want, zone, false, label);
    if (Status made = write_on_events(c, events, door, want, label); !made.ok() || !left_over) return made;
    const ActorId gone[] = {*left_over};
    return c.delete_actors(gone);
}

Status set_door_opening(EditorController& c, const script::EventRegistry& events, ActorId door, const DoorOpening& want, std::string label) {
    BatchScope step(c, label, false);
    if (Status written = write_door_opening(c, events, door, want, label); !written.ok()) return written;
    step.commit();
    const ActorId shown[] = {door};
    c.select(shown, SelectMode::Replace);
    return {};
}

std::vector<ActorId> with_door_frames(const EditorController& c, std::span<const ActorId> picked) {
    std::vector<ActorId> out(picked.begin(), picked.end());
    const auto same_place = [](const Trs& a, const Trs& b) {
        const f32 turned = a.rot.x * b.rot.x + a.rot.y * b.rot.y + a.rot.z * b.rot.z + a.rot.w * b.rot.w;
        return std::abs(a.pos.x - b.pos.x) < 0.01f && std::abs(a.pos.y - b.pos.y) < 0.01f && std::abs(a.pos.z - b.pos.z) < 0.01f && std::abs(turned) > 0.9999f;
    };
    const auto shape = [&](ActorId id) {
        const std::optional<PlacedBlockout> made = blockout_of(c, id);
        return made ? std::optional(made->params.shape) : std::nullopt;
    };
    for (const ActorId id : picked) {
        const model::Actor* door = model::find_actor(c.document(), id);
        if (door == nullptr || !is_mover(*door) || shape(id) != BlockoutShape::Box) continue;
        std::vector<ActorId> frames;   // several when a copy still stands in its original
        for (const model::Actor& a : c.document().actors) {
            if (a.id != id && same_place(a.transform, door->transform) && shape(a.id) == BlockoutShape::Arch) frames.push_back(a.id);
        }
        const auto taken = [&](ActorId frame) { return std::ranges::find(out, frame) != out.end(); };
        if (!frames.empty() && std::ranges::none_of(frames, taken)) out.push_back(frames.front());
    }
    return out;
}

Status separate_copied_door(EditorController& c, ActorId copy, std::span<const ActorId> copies, const std::string& label) {
    const std::optional<DoorOpening> opening = door_opening(c, copy);
    if (!opening || opening->opens != DoorOpens::Near) return {};
    const script::Starter& near = *starter_named(kNearDoor);
    const u64              enter = bits_of(*drivers_of(c, copy).front().body, near, "enter");
    std::optional<ActorId> own;
    for (const ActorId zone : zones_sending(c.document(), enter, model::find_actor(c.document(), copy)->transform.pos)) {
        if (!own && std::ranges::find(copies, zone) != copies.end()) own = zone;
    }
    if (Status dropped = drop_scripts(c, copy, label); !dropped.ok()) return dropped;
    return write_near(c, copy, *opening, own, true, label);
}

}  // namespace echo::ui
