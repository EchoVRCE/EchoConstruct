// copy_objects_tests <corpus> <roster> <templates> <assets> <scratch>: a button whose script opens a door, and a lamp with
// its light, are mirrored and put in a row; every copy works on its own door. Then the time to copy 1,000 objects.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <random>
#include <string>
#include <tuple>
#include <unordered_set>
#include <vector>

#include <echo/bakes/colour_sources.hpp>
#include <echo/document-model/document.hpp>
#include <echo/importers/model_import.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/mcp/json.hpp>
#include <echo/mcp/main_queue.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <ui/controller.hpp>
#include <ui/door_opening.hpp>
#include <ui/gated_insert.hpp>
#include <ui/map_builder.hpp>
#include <ui/map_mistakes.hpp>
#include <ui/map_templates.hpp>
#include <ui/mover_path.hpp>
#include <ui/object_links.hpp>
#include <ui/object_names.hpp>
#include <ui/prefabs.hpp>
#include <ui/zone_actions.hpp>
#include "agent/bridge.hpp"
#include "agent/row_source.hpp"
#include "agent/tools.hpp"

using namespace echo;
namespace fs = std::filesystem;

namespace {

int g_failed = 0;

bool check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++g_failed;
    return ok;
}

template <class Answer>
bool done(const Answer& answer, const std::string& what) {
    if (!answer.ok()) {
        for (const Diagnostic& d : answer.diagnostics()) std::printf("     %s %s\n", d.code.c_str(), d.message.c_str());
    }
    return check(answer.ok(), what);
}

struct Rig {
    ui::EditorController c;
    ActorId              button{}, door{}, lamp{};

    const model::Document& doc() const { return c.document(); }

    template <class Command>
    bool apply(std::unique_ptr<Command> command,const char* kind) {
        return c.session().apply(Result<persist::AuthoredCommand>(persist::AuthoredCommand{std::move(command), persist::JournaledCommand{kind, {}}}));
    }

    bool open(char** argv) {
        ui::HeadlessOptions options;
        options.corpus = argv[1];
        options.roster = argv[2];
        c.session().set_corpus(argv[1]);
        ui::load_headless_sources(c.session(), options);
        ui::EditOps ops;
        ops.remove = [](const model::Document& d, std::span<const ActorId> ids) { return persist::author_delete(d, ids); };
        ops.duplicate = [this](const model::Document& d, std::span<const ActorId> ids) { return persist::author_duplicate(d, ids, c.session().map_name()); };
        ops.add_template = [this](const model::Document& d, const persist::ActorTemplate& copy, const ui::Transform& at) { return persist::author_add(d, copy, at, c.session().map_name()); };
        ops.reparent = [](const model::Document& d, std::span<const ActorId> ids, ActorId parent) { return persist::author_reparent(d, ids, parent); };
        ops.compound = [](std::vector<persist::AuthoredCommand> parts, std::string label) { return persist::author_compound(std::move(parts), std::move(label)); };
        c.set_edit_ops(std::move(ops));
        const fs::path scratch = fs::path(argv[5]) / "copy_map";
        fs::create_directories(scratch);
        for (const Result<ui::MapTemplate>& read : ui::read_templates(argv[3])) {
            if (!read.has_value() || read.value().key != "blank_arena") continue;
            return done(ui::create_from_template(c, argv[1], read.value(), "copy_map", read.value().parent), "a new map")
                   && done(c.save_project(scratch / "copy_map.ecproj"), "saved");
        }
        return check(false, "the blank arena template");
    }

    bool furnish(const fs::path& assets) {
        importers::ModelImportOptions options;
        options.file = assets / "box.obj";
        options.up = importers::UpAxis::Y;
        Result<importers::ImportedModel> box = importers::import_model(options);
        if (!done(box, "box.obj reads")) return false;
        importers::ImportedModel& m = box.value();
        ui::ImportOrigin origin;
        origin.file = options.file;
        origin.up = importers::UpAxis::Y;
        const std::pair<ActorId*, const char*> things[] = {{&button, "Button 1"}, {&door, "Door 1"}, {&lamp, "Lamp 1"}};
        f32                                    x = 5;
        for (const auto& [id, name] : things) {
            Trs at;
            at.pos = {x++, 1, 7};
            if (id == &button) {
                if (!done(c.place_imported_model("box", m.parts, m.part_bounds, at, {m.textures, m.materials, m.part_submesh_materials}, origin), "a box")) return false;
            } else if (!done(c.duplicate(std::span(&button, 1)), "another box")) return false;
            *id = doc().actors.back().id;
            if (!c.move_actors(std::span(id, 1), std::span(&at, 1)).ok() || !c.rename_actor(*id, name).ok()) return check(false, name);
        }
        Trs above;
        above.pos = {7, 3, 7};
        const Result<LightId> light = c.add_light(LightKind::Point, model::LightUse::Both, above);
        if (!done(light, "a light") || !done(c.attach_light(light.value(), lamp), "on the lamp")) return false;

        auto              graph = std::make_shared<script::AuthoredGraph>();
        script::GraphNode show;
        show.id = 1;
        show.type = "SetActorVisibilityNode";
        script::Literal link;
        link.type = script::PinType::Actor;
        link.bits = static_cast<u64>(door);
        show.literals.emplace("actor", link);
        graph->nodes.push_back(show);
        apply(std::make_unique<script::GraphEditCommand>(c.session().graphs(), "button_script", nullptr, graph, "New script"), "script.graph_edit");
        auto attach = script::ScriptAttachCommand::make(doc(), button, script::ScriptAttachCommand::Direction::Attach, c.session().export_map_name(), "button_script");
        return done(attach, "a script") && check(apply(std::move(attach.value()), "script.attach"), "on the button");
    }

    // The object the script on `host` names.
    ActorId opens(ActorId host) const {
        for (const script::Attached& row : script::attached_scripts(doc(), *c.session().graphs(), c.session().export_map_name())) {
            if (row.actor != host || !row.graph) continue;
            if (const auto graph = c.session().graphs()->get(*row.graph)) return static_cast<ActorId>(static_cast<u32>(graph->nodes[0].literals.at("actor").bits));
        }
        return {};
    }

    bool lit(ActorId host) const {
        return std::ranges::count(doc().lights, std::optional(host), &model::SceneLight::attached_to) == 1;
    }

    f32 x_of(ActorId id) const { return model::find_actor(doc(), id)->transform.pos.x; }
};

std::vector<ActorId> added(const Rig& r, const std::string& reply) {
    std::vector<std::string> handles;
    const mcp::Json          read = mcp::Json::parse(reply).value_or(mcp::Json::object());
    for (const mcp::Json& handle : read["added"].items()) handles.push_back(handle.as_string());
    return agent::actors_of_handles(r.doc(), handles);
}

// Each copy adds a button, a door and a lamp, in that order.
void check_copies(const Rig& r, const std::vector<ActorId>& made, std::size_t copies, const std::string& what) {
    if (!check(made.size() == 3 * copies, what + ": every object is copied")) return;
    for (std::size_t i = 0; i < made.size(); i += 3) {
        check(r.opens(made[i]) == made[i + 1], what + ": the button's script works on the door beside it");
        check(r.lit(made[i + 2]), what + ": the lamp has its light");
    }
    check(r.opens(r.button) == r.door && r.lit(r.lamp), what + ": the originals are as they were");
}

// The scripts on objects, each naming objects by the id a map file uses.
std::vector<ui::GraphOnObject> graphs_on_objects(const Rig& r) {
    std::vector<ui::GraphOnObject> out;
    for (const script::Attached& on : script::attached_scripts(r.doc(), *r.c.session().graphs(), r.c.session().export_map_name())) {
        const auto graph = on.graph ? r.c.session().graphs()->get(*on.graph) : nullptr;
        if (!graph) continue;
        auto by_nodeid = std::make_shared<script::AuthoredGraph>(*graph);
        ui::visit_object_links(*by_nodeid, [&](u64& bits) {
            if (const model::Actor* actor = model::find_actor(r.doc(), static_cast<ActorId>(static_cast<u32>(bits)))) bits = static_cast<u64>(actor->nodeid);
        });
        out.emplace_back(on.actor, std::move(by_nodeid));
    }
    return out;
}

std::string path_script(const Rig& r, ActorId id) {
    const auto shape = ui::path_shape(r.doc(), r.c.session().graphs().get(), r.c.session().export_map_name(), *model::find_actor(r.doc(), id));
    return shape ? shape->graph : std::string();
}

// A copy works without its original: "Box 2 needs Box" was said of every copy, for a note only the lighting reads.
void check_original_can_go(Rig& r) {
    const auto box = [&](const char* name) {
        const std::vector<ui::EditorController::CopySet> one{{.objects = {r.door}}};
        done(r.c.copy_objects(one, "Duplicate"), name);
        const ActorId id = r.doc().actors.back().id;
        done(r.c.rename_actor(id, name), name);
        return id;
    };
    const ActorId plain = box("Plain"), solid = box("Solid"), mover = box("Mover"), parent = box("Parent"), child = box("Child");
    done(r.c.set_collision(std::span(&solid, 1), codecs::CollisionPreset::DiscOnly), "collision of its own");
    done(r.c.reparent(std::span(&child, 1), parent), "a group");
    const Vec3 at = model::find_actor(r.doc(), mover)->transform.pos;
    done(ui::make_path_mover(r.c, {}, mover, {.points = {at, {at.x, at.y + 2, at.z}}, .seconds = {2.f}}, "Path"), "a path");
    check(!path_script(r, mover).empty(), "the path has its script");

    const std::pair<std::string, std::vector<ActorId>> sets[] = {
        {"plain box", {plain}}, {"box with collision", {solid}}, {"box with a path", {mover}}, {"group", {parent, child}},{"button with its door", {r.button, r.door}}};
    for (const auto& [name, originals] : sets) {
        for (const bool by_paste : {false, true}) {
            const std::string what = name + (by_paste ? ", pasted" : ", duplicated");
            const std::size_t before = r.doc().actors.size();
            if (by_paste) {
                r.c.select_box(originals, {}, ui::SelectMode::Replace);
                if (!done(r.c.copy_selection(), what) || !done(r.c.paste(), what)) continue;
            } else {
                const ui::EditorController::CopySet set{.objects = originals};
                if (!done(r.c.copy_objects(std::span(&set, 1), "Duplicate"), what)) continue;
            }
            check(r.doc().actors.size() == before + originals.size(), what + ": every object is copied");
            const ActorId copy = r.doc().actors[before].id;
            if (originals.front() == mover) check(!path_script(r, copy).empty() && path_script(r, copy) != path_script(r, mover), what + ": the copy's path has its own script");

            std::unordered_set<u64> nodeids;
            for (const ActorId id : originals) nodeids.insert(static_cast<u64>(model::find_actor(r.doc(), id)->nodeid));
            for (const ui::LostLink& link : ui::links_to(r.doc(), nodeids, graphs_on_objects(r)))
                check(false, what + ": object " + std::to_string(static_cast<u32>(link.user)) + " still needs the original, use " + std::to_string(static_cast<int>(link.use)));
            done(r.c.delete_actors(originals), what + ": the original is deleted");
            check(model::find_actor(r.doc(), copy) != nullptr && ui::lost_links(r.doc(), nullptr, graphs_on_objects(r)).empty(), what + ": the copy stays and misses nothing");
            r.c.undo();
            r.c.undo();
            check(r.doc().actors.size() == before, what + ": undone");
        }
    }
    const std::string path = path_script(r, mover);
    done(r.c.delete_actors(std::span(&mover, 1)), "the box with a path is deleted");
    check(r.c.session().graphs()->get(path) == nullptr, "its path's script went with it");
    r.c.undo();
    r.c.select_box({{mover}}, {}, ui::SelectMode::Replace);
    if (done(r.c.cut_selection(), "it is cut") && done(r.c.paste(), "and pasted"))
        check(path_script(r, r.doc().actors.back().id) == path, "cut and paste: the same script moves it");
    r.c.undo();
    r.c.undo();
    check(path_script(r, mover) == path, "undone: the path is as it was");
    // One step each: five boxes and their names, the collision, the group and the path.
    for (int step = 0; step < 13; ++step) r.c.undo();
}

// Everything a deletion can take along: the objects, and each script with its steps and the objects it is on.
struct MapParts {
    std::set<u32>                                              objects;
    std::map<std::string, std::vector<u32>>                    hosts;
    std::map<std::string, script::AuthoredGraph>               scripts;
    bool operator==(const MapParts&) const = default;
};

MapParts parts_of(const Rig& r) {
    MapParts    out;
    const auto& store = *r.c.session().graphs();
    for (const model::Actor& actor : r.doc().actors) out.objects.insert(static_cast<u32>(actor.id));
    for (const std::string& name : store.names()) out.scripts.emplace(name, *store.get(name));
    for (const script::Attached& on : script::attached_scripts(r.doc(), store, r.c.session().export_map_name())) {
        if (on.graph) out.hosts[*on.graph].push_back(static_cast<u32>(on.actor));
    }
    return out;
}

script::GraphNode step_for(u32 id, const char* type, ActorId object) {
    script::GraphNode node{id, type, 0, 0, {}};
    node.literals["actor"] = {script::PinType::Actor, static_cast<u32>(object), {}};
    return node;
}

// A path's or a door's script goes with its object, in every way an object can be deleted. A script that does more stays.
void check_scripts_go_along(Rig& r) {
    const std::size_t depth = r.c.session().commands().undo_depth();
    const auto        copy = [&] {
        const ui::EditorController::CopySet one{.objects = {r.door}};
        done(r.c.copy_objects(std::span(&one, 1), "Duplicate"), "another box");
        return r.doc().actors.back().id;
    };
    const auto deleted = [&](std::vector<ActorId> ids, const std::string& what, const auto& then) {
        const MapParts before = parts_of(r);
        if (!done(r.c.delete_actors(ids), what)) return;
        then(before, parts_of(r));
        r.c.undo();
        check(parts_of(r) == before, what + ": undone, everything is back");
    };
    const ActorId box = copy(), other = copy();

    for (const ui::PathLoop loop : {ui::PathLoop::Once, ui::PathLoop::BackAndForth, ui::PathLoop::Loop}) {
        const std::vector<ui::PathLeg> legs{{ui::path_leg_name(1), {}, {0, 2, 0}, 2.f}, {ui::path_leg_name(2), {0, 2, 0}, {}, 2.f}};
        check(ui::only_moves(ui::path_graph(legs, loop, box, ui::kRoundStartEvent), {static_cast<u64>(box)}), "a path's script only moves its object, way " + std::to_string(static_cast<int>(loop)));
    }

    for (const ActorId id : {box, other}) {
        const Vec3 at = model::find_actor(r.doc(), id)->transform.pos;
        done(ui::make_path_mover(r.c, {}, id, {.points = {at, {at.x, at.y + 2, at.z}}, .seconds = {2.f}}, "Path"), "a repeating path");
    }
    deleted({box, other}, "two boxes, each with its path", [&](const MapParts& before, const MapParts& after) {
        check(after.scripts.size() + 2 == before.scripts.size(), "both scripts go");
    });
    r.c.undo();
    r.c.undo();

    // One script that moves two boxes in turn.
    const std::string both = "moves_two";
    script::AuthoredGraph graph;
    graph.nodes.push_back({1, "OnEvent", 0, 0, {}});
    graph.nodes.back().literals["event"] = {script::PinType::Symbol, ui::kRoundStartEvent, {}};
    for (const auto& [id, object] : {std::pair{2u, box}, {3u, box}, {4u, other}, {6u, box}}) graph.nodes.push_back(step_for(id, "EnablePlatformNode", object));
    graph.nodes.push_back({5, "DelayNode", 0, 0, {}});
    graph.links = {{1, 0, 2}, {2, 0, 3}, {3, 0, 4}, {4, 0, 5}, {5, 0, 6}};
    const auto attach = [&](const std::string& name, script::AuthoredGraph body) {
        r.apply(std::make_unique<script::GraphEditCommand>(r.c.session().graphs(), name, nullptr, std::make_shared<const script::AuthoredGraph>(std::move(body)), "New script"), "script.graph_edit");
        auto on = script::ScriptAttachCommand::make(r.doc(), *script::level_script_owner(r.doc()), script::ScriptAttachCommand::Direction::Attach, r.c.session().export_map_name(), name);
        return done(on, name) && check(r.apply(std::move(on.value()), "script.attach"), name + " runs");
    };
    if (!attach(both, graph)) return;
    deleted({box}, "one of two moved boxes", [&](const MapParts& before, const MapParts& after) {
        if (!check(after.scripts.contains(both) && after.hosts == before.hosts, "the other box keeps its script")) return;
        const script::AuthoredGraph& left = after.scripts.at(both);
        check(left.nodes.size() == 3 && left.links == std::vector<script::ExecLink>{{1, 0, 4}, {4, 0, 5}}, "without the steps for the deleted one, the rest in the same order");
        check(ui::lost_links(r.doc(), nullptr, graphs_on_objects(r)).empty(), "and misses nothing");
    });
    deleted({box, other}, "both moved boxes", [&](const MapParts&, const MapParts& after) {
        check(!after.scripts.contains(both) && !after.hosts.contains(both), "the script goes when both go");
    });
    script::AuthoredGraph more = graph;
    more.nodes.push_back(step_for(7, "SetActorVisibilityNode", other));
    if (!attach("more", more)) return;
    deleted({box, other}, "boxes in a script with a step of the maker's", [&](const MapParts& before, const MapParts& after) {
        check(after.scripts.contains("more") && after.scripts.at("more") == before.scripts.at("more") && after.hosts.contains("more"), "a script that does more stays as it is");
    });

    const auto door = ui::add_sliding_door(r.c, {}, Trs{.pos = {20, 1, 20}}, {});
    if (!done(door, "a door that opens when somebody comes near")) return;
    const ActorId slides = door.value()[1], zone = ui::door_zone(r.c, slides).value_or(ActorId{});
    const auto    script_of = [&](ActorId id) { return ui::mover_drivers(r.doc(), *r.c.session().graphs(), r.c.session().export_map_name(), id).front().graph; };
    const std::string near = script_of(slides);
    const auto        zone_and_script_go = [&](const MapParts& before, const MapParts& after) {
        check(!after.objects.contains(static_cast<u32>(zone)) && !after.scripts.contains(near) && !after.hosts.contains(near), "its zone and its script go too");
        check(after.scripts.size() < before.scripts.size() && after.scripts.contains(both), "and no other script");
    };
    done(r.c.reparent(std::span(&slides, 1), box), "the door in a group");
    deleted({slides}, "a door", [&](const MapParts& before, const MapParts& after) { zone_and_script_go(before, after); });
    deleted({box}, "a group with a door in it", [&](const MapParts& before, const MapParts& after) { zone_and_script_go(before, after); });

    const ActorId second = copy();
    if (!done(ui::zones::add_action(r.c, zone, ui::zones::When::Enter, {.does = ui::zones::Does::OpenDoor, .object = second}), "the zone opens a second door")) return;
    const std::string seconds = script_of(second);
    deleted({slides}, "one of a zone's two doors", [&](const MapParts&, const MapParts& after) {
        check(after.objects.contains(static_cast<u32>(zone)) && !after.scripts.contains(near) && after.scripts.contains(seconds), "the zone stays for the other door");
    });
    deleted({slides, second}, "a zone's two doors", [&](const MapParts& before, const MapParts& after) {
        zone_and_script_go(before, after);
        check(!after.scripts.contains(seconds), "with the second door's script");
    });
    script::AuthoredGraph asks;
    asks.nodes.push_back(step_for(1, "SetActorVisibilityNode", zone));
    if (!attach("asks_zone", asks)) return;
    deleted({slides, second}, "doors whose zone another script uses", [&](const MapParts&, const MapParts& after) {
        check(after.objects.contains(static_cast<u32>(zone)) && !after.scripts.contains(near), "the zone stays for that script");
    });
    while (r.c.session().commands().undo_depth() > depth) r.c.undo();
    done(r.c.remove_unused_imports(), "the undone door's models are removed");   // an undone shape keeps its model
}

// What the document's own check says of the map, or of the map as an export ships it: empty when both pass.
std::string complaint(const Rig& r) {
    const auto shipped = importers::without_unplaced_models(r.doc(), {});
    if (!shipped.has_value()) return shipped.diagnostics().front().message;
    for (const model::Document* doc : {&r.doc(), shipped.value() ? &*shipped.value() : nullptr}) {
        const Status status = doc ? model::validate(*doc) : Status();
        if (!status.ok()) return (doc == &r.doc() ? "map: " : "export: ") + status.diagnostics().front().message;
    }
    return {};
}

std::size_t meshes(const Rig& r) { return static_cast<std::size_t>(std::ranges::count(r.doc().resources, model::ResourceKind::Mesh, &model::Resource::kind)); }

bool path_on(Rig& r, ActorId id) {
    const Vec3 at = model::find_actor(r.doc(), id)->transform.pos;
    return ui::make_path_mover(r.c, {}, id, {.points = {at, {at.x, at.y + 2, at.z}}, .seconds = {2.f}}, "Path").ok();
}

ActorId copy_of(Rig& r, ActorId id) {
    const ui::EditorController::CopySet one{.objects = {id}};
    return r.c.copy_objects(std::span(&one, 1), "Duplicate").has_value() ? r.doc().actors.back().id : ActorId{};
}

// A box with a model of its own, not a copy of any other.
ActorId new_box(Rig& r, const fs::path& assets) {
    static int serial = 0;
    importers::ModelImportOptions options;
    options.file = assets / "box.obj";
    options.up = importers::UpAxis::Y;
    Result<importers::ImportedModel> box = importers::import_model(options);
    if (!box.has_value()) return {};
    importers::ImportedModel& m = box.value();
    ui::ImportOrigin origin;
    origin.file = options.file;
    origin.up = importers::UpAxis::Y;
    Trs at;
    at.pos = {3, 1, 3};
    const Status placed = r.c.place_imported_model("own_box_" + std::to_string(++serial), m.parts, m.part_bounds, at, {m.textures, m.materials, m.part_submesh_materials}, origin);
    return placed.ok() ? r.doc().actors.back().id : ActorId{};
}

// Notes an original no mesh of the map has, as a map file of an older editor can.
struct LoseOriginal final : model::Command {
    ResourceId copy{};
    explicit LoseOriginal(ResourceId id) : copy(id) {}
    void note(model::DocumentEditor& e, ResourceId original) const {
        model::ModelFragment body = e.resource(copy)->body;
        std::get<model::MeshBody>(body).split_root = original;
        e.set_resource_body(copy, std::move(body));
    }
    void apply(model::DocumentEditor& e) override { note(e, ResourceId{999999}); }
    void revert(model::DocumentEditor&) override {}
    std::string label() const override { return "Lose the original"; }
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override { return sizeof *this; }
};

// A copy with its own colours outlives the box it was made from: "A mesh copy's split_root must name another mesh".
void check_original_model_can_go(Rig& r, const fs::path& assets, const fs::path& map) {
    const std::size_t before = meshes(r);
    const ActorId     original = new_box(r, assets);
    if (!check(original != ActorId{}, "a box with a model of its own")) return;
    const ActorId copies[] = {copy_of(r, original), copy_of(r, original)};
    for (const ActorId copy : copies) done(r.c.make_props_unique(std::span(&copy, 1)), "a copy with its own colours");
    check(path_on(r, copies[0]), "the first copy moves");
    done(r.c.delete_actors(std::span(&original, 1)), "the original is deleted");
    check(complaint(r).empty(), "without the original the map exports: " + complaint(r));
    done(r.c.remove_unused_imports(), "its unused model is removed");
    check(complaint(r).empty(), "without its model too: " + complaint(r));
    r.c.undo();
    r.c.undo();
    check(complaint(r).empty() && model::find_actor(r.doc(), original) != nullptr, "undone: the original is back");
    r.c.redo();
    r.c.redo();
    check(complaint(r).empty(), "redone: " + complaint(r));
    done(r.c.delete_actors(copies), "the copies are deleted");
    done(r.c.remove_unused_imports(), "their models are removed");
    check(complaint(r).empty() && meshes(r) == before, "no model of theirs is left over");

    const ActorId last = copy_of(r, r.door);
    done(r.c.make_props_unique(std::span(&last, 1)), "a copy with its own colours");
    r.apply(std::make_unique<LoseOriginal>(r.doc().resources.back().id), "test.lose_original");
    check(!complaint(r).empty(), "an older map: a copy whose original is gone");
    if (!done(r.c.save_project(map), "saved")) return;
    const auto written = fs::last_write_time(map);
    done(r.c.open_project(map), "opened");
    check(complaint(r).empty(), "opening repairs it: " + complaint(r));
    check(std::ranges::count(r.c.session().diagnostics(), "PRJ.MESH.COPIES_REPAIRED", &Diagnostic::code) == 1, "and says so");
    check(fs::last_write_time(map) == written, "the file is as it was");
}

// 200 random sequences of what a maker does with boxes. The map and its export pass the document's check after every step.
void check_random_edits(Rig& r, const fs::path& assets, const fs::path& map) {
    std::mt19937            random(25122026);
    std::unordered_set<u64> furniture;
    for (const model::Actor& a : r.doc().actors) furniture.insert(static_cast<u64>(a.nodeid));
    const auto start = std::chrono::steady_clock::now();
    static constexpr const char* kSteps[] = {"copy", "colours", "path", "delete", "unused", "undo", "redo", "save", "new box"};
    int steps[std::size(kSteps)] = {};
    for (int sequence = 0; sequence < 200; ++sequence) {
        std::string told;
        for (int step = 0; step < 5; ++step) {
            std::vector<ActorId> boxes;
            for (const model::Actor& a : r.doc().actors)
                if (!furniture.contains(static_cast<u64>(a.nodeid))) boxes.push_back(a.id);
            const ActorId id = boxes.empty() ? ActorId{} : boxes[random() % boxes.size()];
            unsigned      what = step == 4 && sequence % 20 == 0 ? 7 : random() % 7;
            if (boxes.empty() && what < 4) what = 8;
            bool ok = true;
            switch (what) {
                case 0: ok = copy_of(r, id) != ActorId{}; break;
                case 1: ok = r.c.make_props_unique(std::span(&id, 1)).ok(); break;
                case 2: ok = path_on(r, id); break;
                case 3: ok = r.c.delete_actors(std::span(&id, 1)).ok(); break;
                case 4: r.c.remove_unused_imports(); break;   // refused when nothing is unused
                case 5: r.c.undo(); break;
                case 6: r.c.redo(); break;
                case 8: ok = new_box(r, assets) != ActorId{}; break;
                default: ok = r.c.save_project(map).ok() && r.c.open_project(map).ok();
            }
            told += std::string(told.empty() ? "" : ", ") + kSteps[what];
            steps[what] += ok;
            if (const std::string wrong = complaint(r); !wrong.empty()) {
                check(false, "sequence " + std::to_string(sequence) + " (" + told + "): " + wrong);
                return;
            }
        }
        std::vector<ActorId> made;
        for (const model::Actor& a : r.doc().actors)
            if (!furniture.contains(static_cast<u64>(a.nodeid))) made.push_back(a.id);
        if (made.size() > 12) r.c.delete_actors(made);
    }
    std::string counts;
    for (std::size_t i = 0; i < std::size(kSteps); ++i) counts += " " + std::string(kSteps[i]) + " " + std::to_string(steps[i]);
    check(*std::ranges::min_element(steps) > 0, "200 random sequences pass the check after every step:" + counts);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    check(seconds < 60, "in " + std::to_string(seconds) + " s");
}

}  // namespace

// Check map's answer for a broken map is the export's own: PC and Quest both start with build_map_file.
void check_refuses_as_export(const ui::EditorSession& session) {
    struct Broken {
        const char* code;
        void (*damage)(model::Document&);
    };
    static constexpr Broken kBroken[] = {
        {"DM.ACTOR.DUP_ID", [](model::Document& d) { d.actors.push_back(d.actors.back()); }},
        {"DM.ACTOR.RESERVED_ID", [](model::Document& d) { d.actors.back().id = ActorId{}; }},
        {"DM.ACTOR.DANGLING_PARENT", [](model::Document& d) { d.actors.back().parent = static_cast<ActorId>(4000000000u); }},
        {"DM.ACTOR.PARENT_CYCLE", [](model::Document& d) { d.actors.back().parent = d.actors.back().id; }},
        {"DM.RESOURCE.DUP_ID", [](model::Document& d) { d.resources.push_back(d.resources.back()); }},
    };
    const auto codes = [](std::span<const Diagnostic> diagnostics) {
        std::vector<std::string> out;
        for (const Diagnostic& d : diagnostics)
            if (d.severity == Severity::Blocking) out.push_back(d.code + " " + d.subject);
        return out;
    };
    const auto start = std::chrono::steady_clock::now();
    const auto whole = codes(ui::export_refusals(ui::export_check_input(session, std::make_shared<const model::Document>(session.document()))));
    std::printf("     the check took %lld ms\n", static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count()));
    check(whole.empty(), "a sound map has nothing that stops its export" + (whole.empty() ? std::string() : ": " + whole.front()));
    for (const Broken& broken : kBroken) {
        ui::ExportSnapshot snapshot = ui::snapshot_for_export(session);
        broken.damage(snapshot.document);
        const auto said = codes(ui::export_refusals(ui::export_check_input(session, std::make_shared<const model::Document>(snapshot.document))));
        ui::ExportOptions options;
        options.map_name = session.export_map_name();
        const auto built = ui::build_map_file(snapshot, options, "test");
        check(std::ranges::any_of(said, [&](const std::string& s) { return s.starts_with(broken.code); }), std::string(broken.code) + ": Check map says it");
        check(!built.has_value() && said == codes(built.diagnostics()), std::string(broken.code) + ": the export says the same");
    }
}

// A picked door is copied with its frame, its zone and its script, and the copy opens by itself.
void check_door_brings_its_frame(Rig& r) {
    const std::size_t depth = r.c.session().commands().undo_depth();
    const auto        door = ui::add_sliding_door(r.c, {}, Trs{.pos = {40, 1, 40}}, {});
    if (!done(door, "a door to copy")) return;
    const ActorId              frame = door.value()[0], slides = door.value()[1];
    const std::vector<ActorId> whole = ui::with_door_frames(r.c, std::span(&slides, 1));
    check(whole == std::vector<ActorId>{slides, frame}, "the door brings its frame");
    check(ui::with_door_frames(r.c, std::span(&frame, 1)).size() == 1, "the frame alone stays alone");
    r.c.select(whole, ui::SelectMode::Replace);
    const std::size_t objects = r.doc().actors.size(), steps = r.c.session().commands().undo_depth();
    done(r.c.copy_selection(), "copy the door");
    done(r.c.paste(), "paste it");
    const std::vector<ActorId> made(r.c.selection().actors().begin(), r.c.selection().actors().end());
    const auto                 copy = std::ranges::find_if(made, [&](ActorId id) { return ui::door_zone(r.c, id).has_value(); });
    check(r.doc().actors.size() == objects + 3 && made.size() == 2 && r.c.session().commands().undo_depth() == steps + 1, "door, frame and zone in one undo step");
    check(copy != made.end() && ui::door_zone(r.c, *copy) != ui::door_zone(r.c, slides), "the copy has a zone of its own");
    check(ui::with_door_frames(r.c, made).size() == 2, "a copy standing in its original takes no second frame");
    while (r.c.session().commands().undo_depth() > depth) r.c.undo();
    done(r.c.remove_unused_imports(), "the undone doors' models are removed");
}

// CRASH1: a pick that is empty, or whose object was deleted meanwhile, changes nothing. A script's colour used to land.
void check_nothing_picked(Rig& r) {
    ui::EditorController& c = r.c;
    const std::vector<ui::EditorController::CopySet> one{{.objects = {r.button}}};
    if (!done(c.copy_objects(one, "Duplicate"), "a copy to delete")) return;
    const ActorId gone = r.doc().actors.back().id;
    if (!done(c.delete_actors(std::span(&gone, 1)), "the copy is deleted")) return;

    bakes::ColourSource script{.kind = bakes::ColourSourceKind::ScriptTeam}, tint{.kind = bakes::ColourSourceKind::InstanceColour};
    for (const model::ComponentInstance& row : model::find_actor(r.doc(), r.button)->components)
        if (row.system == codecs::system_of_type("CScriptCRWin10")) script.script_var = bakes::ScriptVarRef{r.button, row.instance_name, 0x1234};
    check(script.script_var.has_value(), "the button has a script to colour");

    const LightId no_light{0xFFFFFF};
    const auto    unchanged = [&](const std::string& what, const auto& edit) {
        const auto state = [&] { return std::tuple(c.session().commands().undo_depth(), c.edit_revision(), r.doc().actors.size(), r.doc().lights.size()); };
        const auto before = state();
        std::printf("     %s\n", what.c_str());
        std::fflush(stdout);   // a crash names its command
        edit();
        check(state() == before, what + " changes nothing");
    };
    for (const std::span<const ActorId> ids : {std::span<const ActorId>{}, std::span(&gone, 1)}) {
        const std::string who = ids.empty() ? "nothing picked: " : "deleted object: ";
        const std::vector<Trs> places(ids.size());
        unchanged(who + "script colour", [&] { (void)c.set_colour_source(ids, script, {1.f, 0.f, 0.f, 1.f}); });
        unchanged(who + "tint", [&] { (void)c.set_colour_source(ids, tint, {1.f, 0.f, 0.f, 1.f}); });
        unchanged(who + "materials read", [&] { (void)c.panel_materials_by_actor(ids); (void)c.prop_material_slots(ids); });
        unchanged(who + "material", [&] { (void)c.swap_prop_material(ids, 0, 1, codecs::EditScope::OnlySelected); });
        unchanged(who + "own copies", [&] { (void)c.make_props_unique(ids); });
        unchanged(who + "collision", [&] { (void)c.set_collision(ids, codecs::CollisionPreset::None); });
        unchanged(who + "move", [&] { (void)c.move_actors(ids, places); });
        unchanged(who + "delete", [&] { (void)c.delete_actors(ids); });
        unchanged(who + "duplicate", [&] { (void)c.duplicate(ids); });
        unchanged(who + "parent", [&] { (void)c.reparent(ids, r.door); });
        unchanged(who + "mover", [&] { (void)c.make_mover(ids, {0, 1, 0}, 1.f, "Move"); });
        unchanged(who + "grab", [&] { (void)c.set_grabbable(ids, true); });
        unchanged(who + "moves when hit", [&] { (void)c.set_moves_when_hit(ids, true); });
        unchanged(who + "physics", [&] { (void)c.set_physics(ids, model::physics::Knob::Mass, 2.f); });
    }
    unchanged("deleted object: name", [&] { (void)c.rename_actor(gone, "Gone"); });
    unchanged("deleted object: movable", [&] { (void)c.make_movable(gone, "Movable"); });
    unchanged("deleted object: part", [&] { (void)c.remove_component(gone, 0, "Remove"); });
    unchanged("deleted light: name", [&] { (void)c.rename_light(no_light, "Gone"); });
    unchanged("deleted light: fields", [&] { (void)c.set_light_fields(no_light, {}); });
    unchanged("deleted light: owner", [&] { (void)c.attach_light(no_light, r.door); });
    unchanged("deleted light: delete", [&] { (void)c.delete_lights(std::span(&no_light, 1)); });
    c.undo();
    c.undo();
}

int main(int argc, char** argv) {
    if (argc < 6) return 2;
    Rig r;
    if (!r.open(argv) || !r.furnish(argv[4])) return 1;
    check_nothing_picked(r);
    check_refuses_as_export(r.c.session());
    check_door_brings_its_frame(r);
    mcp::MainQueue   queue;
    agent::Bridge     bridge(r.c, queue);
    const std::size_t objects = r.doc().actors.size(), lights = r.doc().lights.size(), scripts = r.c.session().graphs()->names().size();
    const auto        run = [&](const std::string& op, const std::string& what) {
        std::string ids;
        for (const ActorId id : {r.button, r.door, r.lamp}) ids += (ids.empty() ? "\"" : ",\"") + agent::handle_of(*model::find_actor(r.doc(), id)) + "\"";
        const std::size_t     depth = r.c.session().commands().undo_depth();
        const mcp::ToolResult reply = agent::run_edit(bridge, R"({"label":"Copy","return":"full","ops":[{"ids":[)" + ids + "]," + op + "}]}");
        if (!check(!reply.is_error && r.c.session().commands().undo_depth() == depth + 1, what + ": one undo step")) std::printf("     %s\n", reply.json.c_str());
        return reply.json;
    };
    const auto undone = [&](const std::string& what) {
        r.c.undo();
        check(r.doc().actors.size() == objects && r.doc().lights.size() == lights && r.c.session().graphs()->names().size() == scripts, what + ": one undo takes it all out");
    };

    const std::string mirrored = run(R"("op":"mirror","mode":"rotate_180","center":[0,0,0])", "mirror");
    check_copies(r, added(r, mirrored), 1, "mirror");
    check(std::abs(r.x_of(added(r, mirrored).back()) + 7) < 0.01f, "mirror: the lamp stands on the other side");
    check(mirrored.find("The copy got its own script, because this one works on Door 1.") != std::string::npos, "mirror: it says so");
    undone("mirror");

    const std::string row = run(R"("op":"array","n":3,"step":[0,0,4])", "row of three");
    check_copies(r, added(r, row), 2, "row of three");
    check(row.find("2 copies got their own scripts, because the original's works on Door 1.") != std::string::npos, "row of three: it says so once, with the count");
    undone("row of three");
    // The same rule for the clipboard: a paste beside the original gets its own script, a cut one keeps its script.
    const auto pasted = [&](const std::string& what) {
        const std::vector<ActorId> made(r.c.selection().actors().begin(), r.c.selection().actors().end());
        const auto button = std::ranges::find_if(made, [&](ActorId id) { return r.opens(id) != ActorId{}; });
        check(made.size() == 3 && button != made.end() && std::ranges::find(made, r.opens(*button)) != made.end(), what + ": the button works on the door pasted with it");
    };
    r.c.select_box({{r.button, r.door, r.lamp}}, {}, ui::SelectMode::Replace);
    done(r.c.copy_selection(), "copy");
    const Status paste = r.c.paste();
    if (done(paste, "paste")) pasted("paste");
    check(ui::copy_note(paste.diagnostics()) == "The copy got its own script, because this one works on Door 1." && r.opens(r.button) == r.door, "paste: it says so, and the original is as it was");
    undone("paste");
    r.c.select_box({{r.button, r.door, r.lamp}}, {}, ui::SelectMode::Replace);
    if (done(r.c.cut_selection(), "cut") && done(r.c.paste(), "cut and paste")) pasted("cut and paste");
    check(r.c.session().graphs()->names().size() == scripts, "cut and paste: still one script");
    r.c.undo();
    undone("cut and paste");
    check_original_can_go(r);
    check_scripts_go_along(r);

    std::vector<ActorId> thousand(1000, r.door);
    std::vector<ui::EditorController::CopySet> singles(1000, {.objects = {r.door}});
    if (!done(r.c.copy_objects(singles, "Fill"), "1,000 boxes")) return 1;
    for (std::size_t i = 0; i < thousand.size(); ++i) thousand[i] = r.doc().actors[objects + i].id;
    const ui::EditorController::CopySet all{.objects = thousand};
    const auto                          start = std::chrono::steady_clock::now();
    const bool                          copied = r.c.copy_objects(std::span(&all, 1), "Duplicate").has_value();
    const double                        ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    check(copied && ms < 300, "1,000 objects duplicated in " + std::to_string(ms) + " ms (100 on an idle PC)");
    r.c.undo();
    // Every publish validates the whole map.
    const auto paste_publishes = [&](std::span<const ActorId> picked) {
        const std::string what = "paste of " + std::to_string(picked.size());
        r.c.select(picked, ui::SelectMode::Replace);
        done(r.c.copy_selection(), "copy for a " + what);
        const std::size_t before = r.doc().actors.size(), depth = r.c.session().commands().undo_depth();
        const auto        publishes = r.c.counters().publishes;
        done(r.c.paste(), what);
        const auto published = r.c.counters().publishes - publishes;
        check(r.doc().actors.size() == before + picked.size() && r.c.session().commands().undo_depth() == depth + 1, what + ": every object, in one undo step");
        r.c.undo();
        check(r.doc().actors.size() == before, what + ": one undo takes it all out");
        return published;
    };
    const auto one_paste = paste_publishes(std::span(&r.door, 1)), all_pastes = paste_publishes(thousand);
    check(one_paste == all_pastes, "1,000 pasted objects publish as often as one (" + std::to_string(all_pastes) + ", " + std::to_string(one_paste) + ")");
    r.c.undo();
    const fs::path map = fs::path(argv[5]) / "copy_map" / "copies.ecproj";
    check_original_model_can_go(r, argv[4], map);
    check_random_edits(r, argv[4], map);
    std::printf("%d failed\n", g_failed);
    return g_failed == 0 ? 0 : 1;
}
