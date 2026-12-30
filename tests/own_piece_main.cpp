// own_piece_tests <corpus> <roster> <templates> <assets> <scratch>: a saved piece brings the user's own content into another
// map, and placed twice it shares that content.
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include <echo/importers/model_import.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/resource_copy.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <ui/audio_parts.hpp>
#include <ui/controller.hpp>
#include <ui/custom_sounds.hpp>
#include <ui/map_templates.hpp>
#include <ui/own_piece.hpp>
#include <ui/scene_groups.hpp>
#include <ui/user_templates.hpp>

using namespace echo;
namespace fs = std::filesystem;

static int g_failed = 0;

static bool check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) ++g_failed;
    return ok;
}

template <class Answer>
static bool done(const Answer& answer, const std::string& what) {
    for (const Diagnostic& d : answer.diagnostics()) {
        if (!answer.ok() || d.code.starts_with("UI.PIECE")) std::printf("     %s %s\n", d.code.c_str(), d.message.c_str());
    }
    return check(answer.ok(), what);
}

static bool new_map(ui::EditorController& c, char** argv, const std::string& key, const std::string& name) {
    ui::HeadlessOptions options;
    options.corpus = argv[1];
    options.roster = argv[2];
    c.session().set_corpus(argv[1]);
    ui::load_headless_sources(c.session(), options);
    ui::EditOps ops;
    ops.remove = [](const model::Document& d, std::span<const ActorId> ids) { return persist::author_delete(d, ids); };
    ops.add_template = [&c](const model::Document& d, const persist::ActorTemplate& copy, const ui::Transform& at) { return persist::author_add(d, copy, at, c.session().map_name()); };
    ops.reparent = [](const model::Document& d, std::span<const ActorId> ids, ActorId parent) { return persist::author_reparent(d, ids, parent); };
    ops.compound = [](std::vector<persist::AuthoredCommand> parts, std::string label) { return persist::author_compound(std::move(parts), std::move(label)); };
    c.set_edit_ops(std::move(ops));
    for (const Result<ui::MapTemplate>& read : ui::read_templates(argv[3])) {
        if (!read.has_value() || read.value().key != key) continue;
        fs::create_directories(fs::path(argv[5]) / name);
        return done(ui::create_from_template(c, argv[1], read.value(), name, read.value().parent), name + ": a new map from " + key)
               && done(c.save_project(fs::path(argv[5]) / name / (name + ".ecproj")), name + ": saved");
    }
    return check(false, "template " + key);
}

static std::size_t own_count(const model::Document& doc) {
    return static_cast<std::size_t>(std::ranges::count_if(doc.resources, [](const model::Resource& r) { return persist::is_own_resource(r.kind); }));
}

static script::Literal actor_literal(ActorId id) {
    script::Literal out;
    out.type = script::PinType::Actor;
    out.bits = static_cast<u64>(id);
    return out;
}

int main(int argc, char** argv) {
    if (argc < 6) return 2;
    const fs::path assets = argv[4], scratch = argv[5];
    ui::set_user_template_roots_for_tests(scratch / "user" / "templates", scratch / "user" / "maps");

    // One of each kind in a first map: model, material, picture, light, sound, folder, script, name, changed size.
    ui::EditorController from;
    if (!new_map(from, argv, "blank_arena", "piece_from")) return 1;
    importers::ModelImportOptions options;
    options.file = assets / "box.obj";
    options.up = importers::UpAxis::Y;
    Result<importers::ImportedModel> box = importers::import_model(options);
    if (!done(box, "box.obj reads")) return 1;
    importers::ImportedModel& m = box.value();
    ui::ImportOrigin origin;
    origin.file = options.file;
    origin.up = importers::UpAxis::Y;
    const std::size_t stock = from.document().actors.size(), own_before = own_count(from.document());
    if (!done(from.place_imported_model("box", m.parts, m.part_bounds, ui::Transform{}, {m.textures, m.materials, m.part_submesh_materials}, origin), "the box is placed")) return 1;
    const ActorId crate = from.document().actors.back().id;
    ui::Transform big = from.document().actors.back().transform;
    big.scale = {2, 3, 2};
    done(from.move_actors(std::span(&crate, 1), std::span(&big, 1)), "its size changes");
    done(from.rename_actor(crate, "My crate"), "its name changes");
    const std::size_t own_used = own_count(from.document()) - own_before;
    std::printf("     %zu objects and %zu own resources from the box\n", from.document().actors.size() - stock, own_used);
    check(own_used >= 3, "the box has a mesh, a material and a picture");

    const Result<LightId> lamp = from.add_light(LightKind::Point, model::LightUse::Both, Trs{});
    if (!done(lamp, "a light")) return 1;
    done(from.attach_light(lamp.value(), crate), "the light is attached to the crate");
    ui::SoundEvent hum;   // a sound can be imported once the game's own are known
    hum.id = 0x0da43843u;
    hum.name = "mp_lobby_hum";
    hum.bank = "mp_lobby";
    Result<ui::SoundEventCatalog> game_sounds = ui::SoundEventCatalog::from_events({hum});
    if (!done(game_sounds, "the game's sounds")) return 1;
    ui::install_sound_events(std::move(game_sounds.value()));
    const Result<const ui::CustomSound*> horn = from.import_custom_sound(assets / "horn.wav", "horn");
    if (!done(horn, "a sound")) return 1;
    const u32 horn_event = horn.value()->ids.event;

    const std::shared_ptr<script::GraphStore>& store = from.session().graphs();
    auto graph = std::make_shared<script::AuthoredGraph>();
    script::GraphNode play;
    play.id = 1;
    play.type = "PlaySoundNode";
    play.literals.emplace("sound", script::Literal{script::PinType::SoundSymbol, horn_event, {}});
    play.literals.emplace("actor", actor_literal(crate));
    graph->nodes.push_back(play);
    const bool scripted = from.session().apply(Result<persist::AuthoredCommand>(persist::AuthoredCommand{
        std::make_unique<script::GraphEditCommand>(store, "crate_script", nullptr, graph, "New script"), persist::JournaledCommand{"script.graph_edit", {}}}));
    check(scripted, "a script");
    auto attach = script::ScriptAttachCommand::make(from.document(), crate, script::ScriptAttachCommand::Direction::Attach, from.session().export_map_name(), "crate_script");
    if (!done(attach, "the script goes on the crate")) return 1;
    check(from.session().apply(Result<persist::AuthoredCommand>(persist::AuthoredCommand{std::move(attach.value()), persist::JournaledCommand{"script.attach", {}}})), "and is attached");
    const LightId lamp_id = lamp.value();
    done(ui::make_folder(from, std::span(&crate, 1), std::span(&lamp_id, 1), "Crates"), "a folder");

    const ui::OwnPiece taken = ui::take_piece(from, std::span(&crate, 1), {});
    for (const std::string& line : taken.left_out) std::printf("     left out: %s\n", line.c_str());
    if (!done(ui::save_own_piece_as(taken, "Loud crate"), "the piece is saved")) return 1;
    const std::vector<ui::SavedPiece> saved = ui::own_pieces();
    if (!check(saved.size() == 1 && saved[0].title == "Loud crate", "it is in the Library")) return 1;

    // 1. Into an empty project.
    ui::EditorController to;
    if (!new_map(to, argv, "true_blank_arena", "piece_to")) return 1;
    const Result<ui::OwnPiece> piece = ui::read_piece(saved[0].folder);
    if (!done(piece, "the piece reads back")) return 1;
    const std::size_t actors = to.document().actors.size(), own = own_count(to.document()), lights = to.document().lights.size();
    const std::size_t depth = to.session().commands().undo_depth();
    const auto        place = [&](f32 x) { return to.place_piece(piece.value(), Vec3{x, 1, 5}, "Place Loud crate"); };
    if (!done(place(10), "round trip: placed")) return 1;
    check(to.session().commands().undo_depth() == depth + 1, "round trip: one undo step");
    check(to.document().actors.size() == actors + 1, "round trip: one object");
    check(own_count(to.document()) == own + own_used, "round trip: its mesh, material and picture came along");
    const model::Actor first = to.document().actors.back();
    check(first.transform.scale.x == 2 && first.transform.scale.y == 3 && first.transform.pos.x == 10, "round trip: its size, at the new place");
    check(to.document().lights.size() == lights + 1 && to.document().lights.back().attached_to == first.id, "round trip: its light is attached to it");
    const auto label = to.editor_labels().find(static_cast<u64>(first.nodeid));
    check(label != to.editor_labels().end() && label->second == "My crate", "round trip: its name");
    check(ui::folder_of(to, first.id) == "Crates", "round trip: its folder");
    const ui::CustomSound* sound = to.session().custom_sounds().find("horn");
    check(sound != nullptr && fs::exists(to.session().custom_sounds().wav_path(*sound)), "round trip: its sound");
    const auto plays = [&](const std::string& name, ActorId actor) {
        const auto held = to.session().graphs()->get(name);
        if (held == nullptr || held->nodes.empty() || sound == nullptr) return false;
        const auto& literals = held->nodes[0].literals;
        return static_cast<u32>(literals.at("sound").bits) == sound->ids.event && literals.at("actor").bits == static_cast<u64>(actor);
    };
    check(plays("crate_script", first.id), "round trip: its script plays that sound at the new object");
    const auto runs = [&](ActorId actor, const std::string& name) {
        return std::ranges::any_of(script::attached_scripts(to.document(), *to.session().graphs(), to.session().export_map_name()),
                                   [&](const script::Attached& row) { return row.actor == actor && row.graph == name; });
    };
    check(runs(first.id, "crate_script"), "round trip: the object runs it");
    check(to.import_sources().size() == 1, "round trip: the model's file is known");

    // 2. The same piece again.
    if (!done(place(20), "twice: placed")) return 1;
    const model::Actor second = to.document().actors.back();
    check(own_count(to.document()) == own + own_used && to.session().custom_sounds().sounds.size() == 1, "twice: content is shared");
    check(second.id != first.id && to.document().lights.size() == lights + 2 && to.document().lights.back().attached_to == second.id, "twice: its own light");
    check(plays("crate_script", first.id) && plays("crate_script_2", second.id) && runs(second.id, "crate_script_2"), "twice: each script names its own object");
    check(done(to.save_project(scratch / "piece_to" / "piece_to.ecproj"), "twice: saved"), "twice: the map saves");
    to.undo();
    to.undo();
    check(to.document().actors.size() == actors && own_count(to.document()) == own && to.document().lights.size() == lights
              && to.session().custom_sounds().sounds.empty() && to.session().graphs()->get("crate_script") == nullptr && to.import_sources().empty(),
          "two undos take everything out");
    std::printf("%d failed\n", g_failed);
    return g_failed == 0 ? 0 : 1;
}
